#include "unfilter.hpp"
#include "internal_error.hpp"
#include "worker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "allocator.hpp"
namespace pibp
{
namespace
{
// Row sets smaller than this decode faster on the serial path.
constexpr uint64_t MIN_PARALLEL_BYTES = UNFILTER_PARALLEL_MIN_BYTES;
// Measurements saturate at four to eight strips (memory bandwidth and
// per-row handoff latency); more strips do not reduce time.
constexpr size_t MAX_STRIPS = MAX_UNFILTER_STRIPS;
// Filtered source rows are staged in bounded blocks when the caller decodes
// in place (in-place row shifting would race with the other strips).
constexpr size_t STAGING_BYTES = 2ULL * 1024U * 1024U;
// Minimum strip width in bytes; narrower rows use fewer strips.
constexpr size_t MIN_STRIP_BYTES = 64;

struct alignas(64) ProgressFlag
{
    std::atomic<uint32_t> value{ 0 };
};

bool
ranges_overlap(const void* a,
               size_t aBytes,
               const void* b,
               size_t bBytes)
{
    if (a == nullptr || b == nullptr || aBytes == 0 || bBytes == 0) {
        return false;
    }
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(a);
    const uintptr_t b0 = reinterpret_cast<uintptr_t>(b);
    return a0 < b0 + bBytes && b0 < a0 + aBytes;
}

class SpinBarrier
{
public:
    explicit SpinBarrier(size_t threads)
        : threads_(threads)
    {
    }

    bool wait(const std::atomic<bool>& abort)
    {
        if (abort.load(std::memory_order_acquire)) {
            return false;
        }
        const unsigned generation =
            generation_.load(std::memory_order_acquire);
        if (arrived_.fetch_add(1, std::memory_order_acq_rel) + 1U
            == threads_) {
            arrived_.store(0, std::memory_order_relaxed);
            generation_.fetch_add(1, std::memory_order_release);
            return true;
        }
        unsigned spins = 0;
        while (generation_.load(std::memory_order_acquire) == generation) {
            if (abort.load(std::memory_order_acquire)) {
                return false;
            }
            if (++spins == 1024U) {
                spins = 0;
                std::this_thread::yield();
            }
        }
        return !abort.load(std::memory_order_acquire);
    }

private:
    size_t threads_;
    alignas(64) std::atomic<size_t> arrived_{ 0 };
    alignas(64) std::atomic<unsigned> generation_{ 0 };
};

bool
wait_progress(const ProgressFlag& flag,
              uint32_t target,
              const std::atomic<bool>& abort)
{
    unsigned spins = 0;
    while (flag.value.load(std::memory_order_acquire) < target) {
        if (abort.load(std::memory_order_acquire)) {
            return false;
        }
        if (++spins == 1024U) {
            spins = 0;
            std::this_thread::yield();
        }
    }
    return true;
}

// One strip worker's pass over `rows` block rows.  `blockFiltered` has
// `stride` bytes per row, `blockRaw` points at the first destination row, and
// `firstPrev` (when non-null) is the row above block row 0.
bool
wavefront_block_strip(size_t k,
                      size_t x0,
                      size_t width,
                      const uint8_t* blockFiltered,
                      size_t stride,
                      uint32_t rows,
                      uint8_t* blockRaw,
                      size_t rowBytes,
                      uint8_t bpp,
                      const uint8_t* firstPrev,
                      ProgressFlag* progress,
                      const std::atomic<bool>& abort)
{
    for (uint32_t r = 0; r < rows; ++r) {
        if (abort.load(std::memory_order_acquire)) {
            return false;
        }
        const uint8_t* rowFiltered =
            blockFiltered + static_cast<size_t>(r) * stride;
        const uint8_t filter = rowFiltered[0];
        if (k != 0 && filter != 0 && filter != 2) {
            if (!wait_progress(progress[k - 1], r + 1U, abort)) {
                return false;
            }
        }
        const uint8_t* src = rowFiltered + 1U + x0;
        uint8_t* dst = blockRaw + static_cast<size_t>(r) * rowBytes + x0;
        const uint8_t* prev = nullptr;
        if (r != 0) {
            prev = blockRaw + static_cast<size_t>(r - 1U) * rowBytes + x0;
        } else if (firstPrev != nullptr) {
            prev = firstPrev + x0;
        }
        const uint8_t* left = x0 != 0
            ? blockRaw + static_cast<size_t>(r) * rowBytes + x0 - bpp
            : nullptr;
        const uint8_t* upLeft = x0 != 0 && prev != nullptr
            ? prev - bpp : nullptr;
        unfilter_row_strip(filter, src, prev, dst, width, bpp, left, upLeft);
        progress[k].value.store(r + 1U, std::memory_order_release);
    }
    return true;
}
}  // namespace

void
unfilter_rows_parallel(const uint8_t* filtered,
                       size_t rowBytes,
                       uint32_t rows,
                       uint8_t* raw,
                       uint8_t bpp,
                       const uint8_t* prevRow,
                       size_t threads)
{
    const uint64_t rawBytes =
        static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(rows);
    if (threads <= 1 || rows < 2 || rowBytes == 0 || bpp == 0
        || rowBytes % bpp != 0 || rawBytes < MIN_PARALLEL_BYTES) {
        unfilter_rows(filtered, rowBytes, rows, raw, bpp, prevRow);
        return;
    }

    const size_t stride = rowBytes + 1;
    // Validate filter bytes before starting workers: the row kernels throw on
    // an invalid filter, which must not escape a worker thread.
    for (uint32_t y = 0; y < rows; ++y) {
        if (filtered[static_cast<size_t>(y) * stride] > 4U) {
            pibp::raise(PIBP_INVALID_PNG, "invalid PNG row filter");
        }
    }

    const size_t filteredBytes = static_cast<size_t>(rows) * stride;
    const bool staged = ranges_overlap(filtered, filteredBytes, raw,
                                       static_cast<size_t>(rawBytes));

    size_t blockRows = rows;
    if (staged) {
        blockRows = std::max<size_t>(
            1, std::min<size_t>(rows, STAGING_BYTES / stride));
        if (blockRows < 2) {
            // A single row has no cross-strip parallelism (strips depend on
            // the left pixel in order), and oversized rows are not worth a
            // multi-row staging buffer.
            unfilter_rows(filtered, rowBytes, rows, raw, bpp, prevRow);
            return;
        }
    }

    size_t strips = std::min<size_t>(threads, MAX_STRIPS);
    strips = std::min<size_t>(strips, rows);
    strips = std::min<size_t>(strips, blockRows);
    const size_t widthLimit =
        rowBytes / std::max<size_t>(MIN_STRIP_BYTES, bpp);
    strips = std::min(strips, widthLimit);
    if (strips < 2) {
        unfilter_rows(filtered, rowBytes, rows, raw, bpp, prevRow);
        return;
    }

    // Snapshot an external previous row if writing `raw` could overwrite it.
    pibp::Vector<uint8_t> prevCopy;
    if (prevRow != nullptr
        && ranges_overlap(prevRow, rowBytes, raw,
                          static_cast<size_t>(rawBytes))) {
        prevCopy.assign(prevRow, prevRow + rowBytes);
        prevRow = prevCopy.data();
    }

    size_t stripStart[MAX_STRIPS + 1]{};
    for (size_t k = 0; k <= strips; ++k) {
        if (k == strips) {
            stripStart[k] = rowBytes;
        } else {
            stripStart[k] = ((rowBytes * k) / strips) / bpp * bpp;
        }
    }

    pibp::UniqueArray<uint8_t> scratch;
    if (staged) {
        scratch = pibp::make_array_unique<uint8_t>(blockRows * stride);
    }

    std::array<ProgressFlag, MAX_STRIPS> progress;
    SpinBarrier barrier(strips);
    std::atomic<bool> go{ false };
    std::atomic<bool> abortFlag{ false };
    std::mutex errorMutex;
    std::exception_ptr firstError;
    const auto record_error = [&](std::exception_ptr error) {
        {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (!firstError) {
                firstError = error;
            }
        }
        abortFlag.store(true, std::memory_order_release);
    };

    const auto run_strip = [&](size_t k) {
        const size_t x0 = stripStart[k];
        const size_t x1 = stripStart[k + 1];
        const size_t width = x1 - x0;
        for (uint32_t y0 = 0; y0 < rows; y0 += blockRows) {
            if (abortFlag.load(std::memory_order_acquire)) {
                return;
            }
            const uint32_t count = static_cast<uint32_t>(
                std::min<size_t>(blockRows, rows - y0));
            const uint8_t* blockFiltered = filtered
                + static_cast<size_t>(y0) * stride;
            if (staged) {
                const size_t blockBytes = static_cast<size_t>(count) * stride;
                const size_t chunk = (blockBytes + strips - 1U) / strips;
                const size_t begin = std::min(blockBytes, chunk * k);
                const size_t end = std::min(blockBytes, begin + chunk);
                if (end > begin) {
                    std::memcpy(scratch.get() + begin,
                                blockFiltered + begin, end - begin);
                }
                progress[k].value.store(0, std::memory_order_relaxed);
                if (!barrier.wait(abortFlag)) {
                    return;
                }
                blockFiltered = scratch.get();
            }
            uint8_t* blockRaw =
                raw + static_cast<size_t>(y0) * rowBytes;
            const uint8_t* firstPrev = y0 == 0 ? prevRow
                : raw + (static_cast<size_t>(y0) - 1U) * rowBytes;
            if (!wavefront_block_strip(k, x0, width, blockFiltered, stride,
                                       count, blockRaw, rowBytes, bpp,
                                       firstPrev, progress.data(), abortFlag)) {
                return;
            }
            if (staged && !barrier.wait(abortFlag)) {
                return;
            }
        }
    };

    std::array<std::thread, MAX_STRIPS> workers;
    size_t workerCount = 0;
    try {
        for (size_t k = 1; k < strips; ++k) {
            workers[workerCount++] = spawn_worker([&, k]() {
                unsigned spins = 0;
                while (!go.load(std::memory_order_acquire)) {
                    if (abortFlag.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (++spins == 1024U) {
                        spins = 0;
                        std::this_thread::yield();
                    }
                }
                try {
                    run_strip(k);
                } catch (...) {
                    record_error(std::current_exception());
                }
            });
        }
    } catch (...) {
        abortFlag.store(true, std::memory_order_release);
        for (size_t i = 0; i < workerCount; ++i) {
            if (workers[i].joinable()) {
                workers[i].join();
            }
        }
        throw;
    }
    go.store(true, std::memory_order_release);
    try {
        run_strip(0);
    } catch (...) {
        record_error(std::current_exception());
    }
    for (size_t i = 0; i < workerCount; ++i) {
        if (workers[i].joinable()) {
            workers[i].join();
        }
    }
    if (firstError) {
        std::rethrow_exception(firstError);
    }
}

struct UnfilterStripWorkers::Impl
{
    size_t strips{ 0 };
    size_t rowBytes{ 0 };
    size_t stride{ 0 };
    uint8_t bpp{ 0 };
    size_t stripStart[MAX_STRIPS + 1]{};
    pibp::UniqueArray<ProgressFlag> progress;
    pibp::Vector<std::thread> workers;
    std::mutex mutex;
    std::condition_variable workCv;
    size_t generation{ 0 };
    bool stop{ false };
    const uint8_t* jobFiltered{ nullptr };
    uint32_t jobRows{ 0 };
    uint8_t* jobRaw{ nullptr };
    const uint8_t* jobPrevRow{ nullptr };
    std::atomic<bool> abort{ false };
    std::atomic<size_t> finished{ 0 };
    std::exception_ptr error;

    void run_strip(size_t k)
    {
        const size_t x0 = stripStart[k];
        const size_t width = stripStart[k + 1U] - x0;
        (void)wavefront_block_strip(k, x0, width, jobFiltered, stride, jobRows,
                                    jobRaw, rowBytes, bpp, jobPrevRow,
                                    progress.get(), abort);
    }

    void worker_loop(size_t k)
    {
        size_t seen = 0;
        for (;;) {
            const uint8_t* filtered = nullptr;
            uint32_t rows = 0;
            uint8_t* raw = nullptr;
            const uint8_t* prevRow = nullptr;
            {
                std::unique_lock<std::mutex> lock(mutex);
                workCv.wait(lock, [this, seen]() {
                    return stop || generation != seen;
                });
                if (stop) {
                    return;
                }
                seen = generation;
                filtered = jobFiltered;
                rows = jobRows;
                raw = jobRaw;
                prevRow = jobPrevRow;
            }
            const size_t x0 = stripStart[k];
            const size_t width = stripStart[k + 1U] - x0;
            try {
                (void)wavefront_block_strip(k, x0, width, filtered, stride,
                                            rows, raw, rowBytes, bpp, prevRow,
                                            progress.get(), abort);
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!error) {
                        error = std::current_exception();
                    }
                }
                abort.store(true, std::memory_order_release);
            }
            finished.fetch_add(1U, std::memory_order_acq_rel);
        }
    }
};

UnfilterStripWorkers::UnfilterStripWorkers(size_t strips,
                                           size_t rowBytes,
                                           uint8_t bpp)
    : impl_(pibp::allocate_object<Impl>())
{
    impl_->strips = std::max<size_t>(1, std::min(strips, MAX_STRIPS));
    impl_->rowBytes = rowBytes;
    impl_->stride = rowBytes + 1U;
    impl_->bpp = bpp;
    for (size_t k = 0; k <= impl_->strips; ++k) {
        impl_->stripStart[k] = k == impl_->strips
            ? rowBytes
            : ((rowBytes * k) / impl_->strips) / bpp * bpp;
    }
    impl_->progress =
        pibp::make_array_unique<ProgressFlag>(impl_->strips);
    try {
        impl_->workers.reserve(impl_->strips - 1U);
        for (size_t k = 1; k < impl_->strips; ++k) {
            impl_->workers.push_back(spawn_worker([this, k]() {
                try {
                    impl_->worker_loop(k);
                } catch (...) {
                    std::lock_guard<std::mutex> lock(impl_->mutex);
                    if (!impl_->error) {
                        impl_->error = std::current_exception();
                    }
                    impl_->abort.store(true, std::memory_order_release);
                    impl_->finished.fetch_add(1U, std::memory_order_acq_rel);
                }
            }));
        }
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->stop = true;
            ++impl_->generation;
        }
        impl_->workCv.notify_all();
        for (std::thread& worker : impl_->workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        throw;
    }
}

UnfilterStripWorkers::~UnfilterStripWorkers()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stop = true;
        ++impl_->generation;
    }
    impl_->workCv.notify_all();
    for (std::thread& worker : impl_->workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

void
UnfilterStripWorkers::run(const uint8_t* filtered,
                          uint32_t rows,
                          uint8_t* raw,
                          const uint8_t* prevRow)
{
    Impl& impl = *impl_;
    if (rows == 0) {
        return;
    }
    for (uint32_t r = 0; r < rows; ++r) {
        if (filtered[static_cast<size_t>(r) * impl.stride] > 4U) {
            pibp::raise(PIBP_INVALID_PNG, "invalid PNG row filter");
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.jobFiltered = filtered;
        impl.jobRows = rows;
        impl.jobRaw = raw;
        impl.jobPrevRow = prevRow;
        impl.error = nullptr;
        impl.abort.store(false, std::memory_order_release);
        impl.finished.store(0, std::memory_order_relaxed);
        ++impl.generation;
    }
    impl.workCv.notify_all();
    try {
        impl.run_strip(0);
    } catch (...) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (!impl.error) {
            impl.error = std::current_exception();
        }
        impl.abort.store(true, std::memory_order_release);
    }
    const size_t expected = impl.strips - 1U;
    unsigned spins = 0;
    while (impl.finished.load(std::memory_order_acquire) < expected) {
        if (++spins == 1024U) {
            spins = 0;
            std::this_thread::yield();
        }
    }
    std::exception_ptr error;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        error = impl.error;
    }
    for (size_t k = 0; k < impl.strips; ++k) {
        impl.progress[k].value.store(0, std::memory_order_relaxed);
    }
    if (error) {
        std::rethrow_exception(error);
    }
}
}  // namespace pibp
