#include "png.hpp"
#include "codec.hpp"
#include "deflate_ops.hpp"
#include "internal_error.hpp"
#include "pidb.h"
#include "unfilter.hpp"
#include "worker.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pibp
{
namespace
{
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

// Parallel decoding only pays for itself once each worker has enough data.
constexpr size_t MIN_PARALLEL_DECODE = 256ULL * 1024U;
// Total filtered buffers held by the parallel piBP decoder.
constexpr size_t MAX_PARALLEL_DECODE_BYTES = 128ULL * 1024U * 1024U;
// Bound compressed APNG frame data held while parallel stream decoding.
constexpr size_t MAX_APNG_FRAME_DECODE_BYTES = 512ULL * 1024U * 1024U;
// Bound compressed input plus concurrently allocated raw frame buffers.
constexpr size_t MAX_APNG_FRAME_DECODE_WORK_BYTES = 768ULL * 1024U * 1024U;
// Chunk/IDAT streaming read buffer.  Kept on the heap so reads also work on
// threads with small stacks (musl defaults to a 128 KiB thread stack).
constexpr size_t READ_BUFFER_BYTES = 64ULL * 1024U;

uint8_t
channels_for(uint8_t colorType)
{
    const uint8_t channels = png_channels(colorType);
    if (channels == 0) {
        pibp::raise(PIBP_UNSUPPORTED_FEATURE, "unsupported PNG color type");
    }
    return channels;
}

bool
valid_depth(uint8_t colorType, uint8_t bitDepth)
{
    return png_valid_depth(colorType, bitDepth);
}

bool
is_critical(const std::array<char, 4>& type)
{
    return type[0] >= 'A' && type[0] <= 'Z';
}

bool
is_safe_to_copy(const std::array<char, 4>& type)
{
    // An uppercase fourth letter means the chunk is unsafe to copy when the
    // image data changes.  pibp re-encodes the image, so only chunks it
    // explicitly understands may bypass this check.
    return type[3] >= 'a' && type[3] <= 'z';
}

// Standard unsafe-to-copy color chunks whose meaning depends only on the
// decoded samples, color type, and bit depth, all of which pibp preserves.
// They stay valid after a lossless re-encode and are kept by default.
bool
is_standard_chunk_safe_to_keep(const std::array<char, 4>& type)
{
    static constexpr std::array<std::array<char, 4>, 6> TYPES{ {
        { 'c', 'H', 'R', 'M' },
        { 'g', 'A', 'M', 'A' },
        { 'i', 'C', 'C', 'P' },
        { 's', 'B', 'I', 'T' },
        { 's', 'R', 'G', 'B' },
        { 'c', 'I', 'C', 'P' },
    } };
    for (const std::array<char, 4>& candidate : TYPES) {
        if (candidate == type) {
            return true;
        }
    }
    return false;
}

bool
chunk_in_list(const pibp::Vector<std::array<char, 4>>& list,
              const std::array<char, 4>& type)
{
    for (const std::array<char, 4>& candidate : list) {
        if (candidate == type) {
            return true;
        }
    }
    return false;
}

bool
should_keep_chunk(const ReadOptions& options,
                  const std::array<char, 4>& type)
{
    const bool safe = is_safe_to_copy(type);
    const bool standard = is_standard_chunk_safe_to_keep(type);
    switch (options.chunkMode) {
        case ChunkMode::Default:
            return safe || standard;
        case ChunkMode::StripSafe:
            return standard;
        case ChunkMode::StripAll:
            return false;
        case ChunkMode::Strip:
            return (safe || standard) && !chunk_in_list(options.chunkList, type);
        case ChunkMode::Keep:
            return chunk_in_list(options.chunkList, type);
        default:
            return false;
    }
}

bool
valid_chunk_type(const std::array<char, 4>& type)
{
    for (char c : type) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            return false;
        }
    }
    // The reserved bit is the third character's lowercase bit.
    return type[2] >= 'A' && type[2] <= 'Z';
}

bool
type_is(const std::array<char, 4>& type, const char* name)
{
    return std::memcmp(type.data(), name, 4) == 0;
}

pibp::String
type_string(const std::array<char, 4>& type)
{
    return pibp::String(type.data(), sizeof(type));
}

// Chunk types whose handlers consume the payload bytes.  fdAT has a separate
// streaming path, IDAT is read in its own branch, and IEND has no payload.
bool
chunk_needs_payload(const std::array<char, 4>& type)
{
    return type_is(type, "IHDR") || type_is(type, "PLTE")
        || type_is(type, "tRNS") || type_is(type, "piBP")
        || type_is(type, "acTL") || type_is(type, "fcTL");
}

template <size_t PixelBytes>
void
scatter_pixels_raw(const uint8_t* passRaw,
                   const PassLayout& pass,
                   uint32_t firstRow,
                   uint32_t rowCount,
                   size_t rowBytes,
                   uint8_t* raw)
{
    const size_t step = static_cast<size_t>(pass.dx) * PixelBytes;
    const size_t first = static_cast<size_t>(pass.x0) * PixelBytes;
    for (uint32_t r = 0; r < rowCount; ++r) {
        const uint32_t py = firstRow + r;
        const uint8_t* src = passRaw
            + static_cast<size_t>(r) * pass.rowBytes;
        const uint32_t y = pass.y0 + py * pass.dy;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes + first;
        for (uint32_t px = 0; px < pass.width; ++px) {
            std::memcpy(dst, src, PixelBytes);
            src += PixelBytes;
            dst += step;
        }
    }
}

void
clear_interlaced_padding(uint8_t* raw,
                         uint32_t width,
                         uint32_t height,
                         size_t rowBytes,
                         uint8_t bitDepth,
                         uint8_t channels)
{
    if (bitDepth >= 8 || rowBytes == 0) {
        return;
    }
    const uint64_t rowBits = static_cast<uint64_t>(width) * channels
        * bitDepth;
    const unsigned usedBits = static_cast<unsigned>(rowBits % 8U);
    if (usedBits == 0) {
        return;
    }
    const uint8_t mask = static_cast<uint8_t>(0xFFU << (8U - usedBits));
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = raw + static_cast<size_t>(y) * rowBytes;
        row[rowBytes - 1] = static_cast<uint8_t>(row[rowBytes - 1] & mask);
    }
}

void
scatter_pass_rows_raw(const uint8_t* passRaw,
                      const PassLayout& pass,
                      uint32_t firstRow,
                      uint32_t rowCount,
                      uint8_t bitDepth,
                      size_t pixelBytes,
                      size_t rowBytes,
                      uint8_t* raw)
{
    if (rowCount == 0) {
        return;
    }
    if (bitDepth >= 8) {
        if (pass.dx == 1) {
            for (uint32_t r = 0; r < rowCount; ++r) {
                const uint32_t py = firstRow + r;
                const uint32_t y = pass.y0 + py * pass.dy;
                std::memcpy(raw + static_cast<size_t>(y) * rowBytes,
                            passRaw + static_cast<size_t>(r) * pass.rowBytes,
                            static_cast<size_t>(pass.width) * pixelBytes);
            }
            return;
        }
        switch (pixelBytes) {
            case 1:
                scatter_pixels_raw<1>(passRaw, pass, firstRow, rowCount,
                                      rowBytes, raw);
                return;
            case 2:
                scatter_pixels_raw<2>(passRaw, pass, firstRow, rowCount,
                                      rowBytes, raw);
                return;
            case 3:
                scatter_pixels_raw<3>(passRaw, pass, firstRow, rowCount,
                                      rowBytes, raw);
                return;
            case 4:
                scatter_pixels_raw<4>(passRaw, pass, firstRow, rowCount,
                                      rowBytes, raw);
                return;
            case 6:
                scatter_pixels_raw<6>(passRaw, pass, firstRow, rowCount,
                                      rowBytes, raw);
                return;
            default:
                scatter_pixels_raw<8>(passRaw, pass, firstRow, rowCount,
                                      rowBytes, raw);
                return;
        }
    }

    if (pass.dx == 1) {
        for (uint32_t r = 0; r < rowCount; ++r) {
            const uint32_t py = firstRow + r;
            const uint32_t y = pass.y0 + py * pass.dy;
            std::memcpy(raw + static_cast<size_t>(y) * rowBytes,
                        passRaw + static_cast<size_t>(r) * pass.rowBytes,
                        pass.rowBytes);
        }
        return;
    }

    // Sub-byte pixels (grayscale or palette) are packed MSB first.  The
    // destination raster is zeroed before scattering because these samples
    // are ORed into shared bytes across passes.
    const unsigned mask = (1U << bitDepth) - 1U;
    for (uint32_t r = 0; r < rowCount; ++r) {
        const uint32_t py = firstRow + r;
        const uint8_t* src = passRaw
            + static_cast<size_t>(r) * pass.rowBytes;
        const uint32_t y = pass.y0 + py * pass.dy;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        for (uint32_t px = 0; px < pass.width; ++px) {
            const size_t srcBit = static_cast<size_t>(px) * bitDepth;
            const unsigned shift =
                8U - bitDepth - static_cast<unsigned>(srcBit % 8U);
            const unsigned value = (src[srcBit / 8U] >> shift) & mask;
            const uint32_t x = pass.x0 + px * pass.dx;
            const size_t dstBit = static_cast<size_t>(x) * bitDepth;
            const unsigned dstShift =
                8U - bitDepth - static_cast<unsigned>(dstBit % 8U);
            dst[dstBit / 8U] |= static_cast<uint8_t>(value << dstShift);
        }
    }
}

void
scatter_pass_raw(const uint8_t* passRaw,
                 const PassLayout& pass,
                 uint8_t bitDepth,
                 size_t pixelBytes,
                 size_t rowBytes,
                 uint8_t* raw)
{
    scatter_pass_rows_raw(passRaw, pass, 0, pass.height, bitDepth, pixelBytes,
                          rowBytes, raw);
}

// Inflate and unfilter one image or frame incrementally.  Rows are produced
// into filtered-row block buffers, unfiltered against the previous output row,
// and never retained as a whole filtered raster.  Large non-interlaced streams
// double-buffer 2 MiB blocks so inflation overlaps a background unfilter using
// the persistent strip wavefront workers; other streams process each block
// synchronously.  For Adam7 data the current pass is collected in one pass
// buffer and scattered when complete.
class RowInflate
{
public:
    RowInflate() = default;
    ~RowInflate()
    {
        shutdownPipeline();
    }
    RowInflate(const RowInflate&) = delete;
    RowInflate& operator=(const RowInflate&) = delete;

    void init(uint32_t width,
              uint32_t height,
              uint8_t bitDepth,
              uint8_t channels,
              uint8_t interlace,
              uint8_t* raw,
              size_t threads = 1)
    {
        shutdownPipeline();
        done_ = false;
        failed_ = false;
        trailing_ = false;
        filled_ = 0;
        total_out_ = 0;
        height_ = height;
        bitDepth_ = bitDepth;
        interlace_ = interlace;
        raw_ = raw;
        const uint64_t bitsPerPixel =
            static_cast<uint64_t>(channels) * bitDepth;
        rowBytes_ = static_cast<size_t>((static_cast<uint64_t>(width)
                                         * bitsPerPixel + 7U) / 8U);
        pixelBytes_ = static_cast<size_t>(bitsPerPixel) / 8U;
        bpp_ = static_cast<uint8_t>(
            std::max<uint64_t>(1, (bitsPerPixel + 7U) / 8U));
        if (interlace_ != 0 && bitDepth_ < 8) {
            // Adam7 pass scatter ORs sub-byte samples into the shared raster.
            std::memset(raw_, 0, rowBytes_ * static_cast<size_t>(height_));
        }

        const size_t rowStride = rowBytes_ + 1;
        size_t maxRowLimit = rowStride;
        passIndex_ = 0;
        py_ = 0;
        rowLimit_ = 0;
        if (interlace_ != 0) {
            passes_ = adam7_layout(width, height, bitDepth, channels);
            size_t maxPass = 0;
            expected_ = 0;
            for (const PassLayout& pass : passes_) {
                if (pass.width == 0 || pass.height == 0) {
                    continue;
                }
                maxRowLimit = std::max(maxRowLimit, pass.rowBytes + 1);
                maxPass = std::max(
                    maxPass, pass.rowBytes * static_cast<size_t>(pass.height));
                expected_ += static_cast<uint64_t>(pass.height)
                    * (static_cast<uint64_t>(pass.rowBytes) + 1U);
            }
            if (maxPass > passRawCapacity_) {
                passRaw_ = pibp::make_array_unique<uint8_t>(maxPass);
                passRawCapacity_ = maxPass;
            }
            advancePass();
        } else {
            expected_ = static_cast<uint64_t>(height)
                * (static_cast<uint64_t>(rowBytes_) + 1U);
            rowLimit_ = rowStride;
        }
        if (expected_ > MAX_FILTERED_BYTES) {
            pibp::raise(PIBP_INVALID_PNG, "PNG image data is too large");
        }
        if (maxRowLimit > std::numeric_limits<uint32_t>::max()) {
            pibp::raise(PIBP_INVALID_PNG, "PNG row is too large");
        }
        // For large non-interlaced streams inflate one block ahead while a
        // worker thread unfilters the previous block into the raster.
        pipeline_ = interlace_ == 0 && threads > 1 && height_ > 1
            && expected_ >= PIPELINE_MIN_BYTES
            && rowBytes_ <= PIPELINE_MAX_ROW_BYTES;
        blockBytes_ = pipeline_ ? PIPELINE_BLOCK_BYTES : BLOCK_BYTES;
        const size_t rowSize = std::max<size_t>(blockBytes_, maxRowLimit);
        if (rowBuffers_[0].size() < rowSize) {
            rowBuffers_[0].resize(rowSize);
        }
        if (pipeline_) {
            if (rowBuffers_[1].size() < rowSize) {
                rowBuffers_[1].resize(rowSize);
            }
            startPipeline(threads);
        }
        activeRow_ = 0;
        if (!decompressor_) {
            decompressor_.reset(pibp::allocate_object<StreamDecompressor>(
                format::zlib, deflate::cap_stream_finish));
        } else {
            const result reset = decompressor_->reset();
            if (reset == result::out_of_memory) {
                throw std::bad_alloc();
            }
            if (reset != result::ok) {
                pibp::raise(PIBP_ERROR,
                    "cannot initialize decompression backend");
            }
        }
    }

    void feed(const uint8_t* data, size_t size)
    {
        if (failed_) {
            return;
        }
        if (size == 0) {
            return;
        }
        if (done_) {
            trailing_ = true;
            return;
        }
        size_t input_offset = 0;
        while (input_offset < size) {
            size_t cap = blockCapacity();
            if (cap != 0) {
                if (filled_ == cap) {
                    processBlock();
                    cap = blockCapacity();
                    if (cap == 0) {
                        continue;
                    }
                }
                size_t consumed = 0;
                size_t written = 0;
                const result status = decompressor_->decompress(
                    data + input_offset, size - input_offset, &consumed,
                    currentRow() + filled_, cap - filled_, &written, false);
                input_offset += consumed;
                filled_ += written;
                total_out_ += written;
                if (filled_ == cap) {
                    processBlock();
                }
                if (status == result::end_of_stream) {
                    done_ = true;
                    if (input_offset != size) {
                        trailing_ = true;
                    }
                    return;
                }
                if (status == result::need_output) {
                    if (consumed == 0 && written == 0) {
                        fail();
                        return;
                    }
                    continue;
                }
                if (status == result::need_input) {
                    if (input_offset != size) {
                        fail();
                    }
                    return;
                }
                if (status == result::ok) {
                    if (consumed == 0 && written == 0) {
                        fail();
                        return;
                    }
                    continue;
                }
                if (status == result::out_of_memory) {
                    throw std::bad_alloc();
                }
                fail();
                return;
            }

            // All rows have been produced.  Consume any trailing end-of-stream
            // bits without accepting more output.
            uint8_t discard[256];
            size_t consumed = 0;
            size_t written = 0;
            const result status = decompressor_->decompress(
                data + input_offset, size - input_offset, &consumed,
                discard, sizeof(discard), &written, false);
            input_offset += consumed;
            if (written != 0) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "PNG image data is larger than IHDR declares");
            }
            if (status == result::end_of_stream) {
                done_ = true;
                if (input_offset != size) {
                    trailing_ = true;
                }
                return;
            }
            if (status == result::need_output) {
                if (consumed == 0) {
                    fail();
                    return;
                }
                continue;
            }
            if (status == result::need_input) {
                if (input_offset != size) {
                    fail();
                }
                return;
            }
            if (status == result::ok) {
                if (consumed == 0) {
                    fail();
                    return;
                }
                continue;
            }
            if (status == result::out_of_memory) {
                throw std::bad_alloc();
            }
            fail();
            return;
        }
    }

    void finish()
    {
        if (failed_) {
            pibp::raise(PIBP_INVALID_PNG, "corrupt PNG image data");
        }
        while (!done_) {
            size_t cap = blockCapacity();
            uint8_t discard[256];
            if (cap == 0) {
                size_t consumed = 0;
                size_t written = 0;
                const result status = decompressor_->decompress(
                    nullptr, 0, &consumed, discard, sizeof(discard), &written,
                    true);
                if (written != 0) {
                    pibp::raise(PIBP_INVALID_PNG, 
                        "PNG image data is larger than IHDR declares");
                }
                if (status == result::end_of_stream) {
                    done_ = true;
                    break;
                }
                if (status == result::need_output) {
                    if (consumed == 0 && written == 0) {
                        fail();
                        break;
                    }
                    continue;
                }
                if (status == result::ok) {
                    if (consumed == 0 && written == 0) {
                        fail();
                        break;
                    }
                    continue;
                }
                if (status == result::out_of_memory) {
                    throw std::bad_alloc();
                }
                fail();
                break;
            }
            if (filled_ == cap) {
                processBlock();
                cap = blockCapacity();
                if (cap == 0) {
                    continue;
                }
            }
            size_t consumed = 0;
            size_t written = 0;
            const result status = decompressor_->decompress(
                nullptr, 0, &consumed, currentRow() + filled_, cap - filled_,
                &written, true);
            filled_ += written;
            total_out_ += written;
            if (filled_ == cap) {
                processBlock();
            }
            if (status == result::end_of_stream) {
                done_ = true;
                break;
            }
            if (status == result::need_output) {
                if (consumed == 0 && written == 0) {
                    fail();
                    break;
                }
                continue;
            }
            if (status == result::ok) {
                if (consumed == 0 && written == 0) {
                    fail();
                    break;
                }
                continue;
            }
            if (status == result::out_of_memory) {
                throw std::bad_alloc();
            }
            fail();
            break;
        }
        if (failed_) {
            pibp::raise(PIBP_INVALID_PNG, "corrupt PNG image data");
        }
        if (!done_) {
            pibp::raise(PIBP_INVALID_PNG, "corrupt PNG image data");
        }
        if (trailing_) {
            pibp::raise(PIBP_INVALID_PNG, "trailing data after PNG image data");
        }
        if (filled_ != 0) {
            if (rowLimit_ == 0 || filled_ % rowLimit_ != 0) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "PNG image data size does not match IHDR");
            }
            processBlock();
        }
        if (interlace_ != 0) {
            if (passIndex_ < passes_.size()) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "PNG image data size does not match IHDR");
            }
        } else if (py_ < height_) {
            pibp::raise(PIBP_INVALID_PNG, 
                "PNG image data size does not match IHDR");
        }
        if (total_out_ != expected_) {
            pibp::raise(PIBP_INVALID_PNG, "PNG image data size does not match IHDR");
        }
        finishPipeline();
    }

private:
    static constexpr size_t BLOCK_BYTES = 256ULL * 1024U;
    // Larger blocks amortize waking the persistent strip workers.
    static constexpr size_t PIPELINE_BLOCK_BYTES = 2ULL * 1024U * 1024U;
    // Below this filtered size spawning an unfilter thread costs more than
    // the overlap saves.
    static constexpr uint64_t PIPELINE_MIN_BYTES = 8ULL * 1024U * 1024U;
    // Do not duplicate very wide row buffers just to overlap one row.
    static constexpr size_t PIPELINE_MAX_ROW_BYTES = 4ULL * 1024U * 1024U;

    struct PipelineJob
    {
        const uint8_t* data{ nullptr };
        uint32_t rows{ 0 };
        uint32_t startRow{ 0 };
        size_t slot{ 0 };
    };

    uint8_t* currentRow()
    {
        return rowBuffers_[activeRow_].data();
    }

    void startPipeline(size_t threads)
    {
        jobs_.clear();
        busy_ = { false, false };
        error_ = nullptr;
        stop_ = false;
        pipelineStrips_.reset();
        size_t strips = threads > 1 ? threads - 1U : 1U;
        strips = std::min(strips, MAX_UNFILTER_STRIPS);
        strips = std::min(strips, rowBytes_
            / std::max<size_t>(64U, bpp_));
        const size_t rowsPerBlock = std::max<size_t>(
            1U, blockBytes_ / std::max<size_t>(1U, rowLimit_));
        strips = std::min(strips, rowsPerBlock);
        if (strips >= 2) {
            pipelineStrips_.reset(pibp::allocate_object<UnfilterStripWorkers>(
                strips, rowBytes_, bpp_));
        }
        try {
            pipelineWorker_ = spawn_worker(
                [this]() { runPipeline(); });
        } catch (...) {
            pipelineStrips_.reset();
            throw;
        }
    }

    void runPipeline()
    {
        try {
            std::unique_lock<std::mutex> lock(pipelineMutex_);
            for (;;) {
                pipelineWorkCv_.wait(lock, [this]() {
                    return stop_ || !jobs_.empty();
                });
                if (error_ != nullptr) {
                    return;
                }
                if (jobs_.empty()) {
                    if (stop_) {
                        return;
                    }
                    continue;
                }
                const PipelineJob job = jobs_.front();
                jobs_.pop_front();
                lock.unlock();
                try {
                    const uint8_t* prev = job.startRow == 0 ? nullptr
                        : raw_
                            + (static_cast<size_t>(job.startRow) - 1U)
                                * rowBytes_;
                    uint8_t* dst =
                        raw_ + static_cast<size_t>(job.startRow) * rowBytes_;
                    if (pipelineStrips_) {
                        pipelineStrips_->run(job.data, job.rows, dst, prev);
                    } else {
                        unfilter_rows(job.data, rowBytes_, job.rows, dst, bpp_,
                                      prev);
                    }
                } catch (...) {
                    lock.lock();
                    error_ = std::current_exception();
                    pipelineDoneCv_.notify_all();
                    return;
                }
                lock.lock();
                busy_[job.slot] = false;
                pipelineDoneCv_.notify_all();
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(pipelineMutex_);
            if (error_ == nullptr) {
                error_ = std::current_exception();
            }
            pipelineDoneCv_.notify_all();
        }
    }

    void submitPipelineBlock(size_t rows)
    {
        const size_t slot = activeRow_;
        const size_t nextSlot = slot ^ 1U;
        const uint32_t startRow = py_;
        if (static_cast<uint64_t>(startRow) + rows > height_) {
            pibp::raise(PIBP_INVALID_PNG, 
                "PNG image data is larger than IHDR declares");
        }
        {
            std::lock_guard<std::mutex> lock(pipelineMutex_);
            if (error_ != nullptr) {
                const std::exception_ptr error = error_;
                std::rethrow_exception(error);
            }
            jobs_.push_back(PipelineJob{
                currentRow(), static_cast<uint32_t>(rows), startRow, slot });
            busy_[slot] = true;
        }
        pipelineWorkCv_.notify_one();
        py_ += static_cast<uint32_t>(rows);
        filled_ = 0;
        activeRow_ = nextSlot;
        // Do not overwrite the other block until its unfilter has finished.
        std::unique_lock<std::mutex> lock(pipelineMutex_);
        pipelineDoneCv_.wait(lock, [this, nextSlot]() {
            return !busy_[nextSlot] || error_ != nullptr;
        });
        if (error_ != nullptr) {
            const std::exception_ptr error = error_;
            lock.unlock();
            std::rethrow_exception(error);
        }
    }

    void finishPipeline()
    {
        if (!pipelineWorker_.joinable()) {
            return;
        }
        std::exception_ptr error;
        {
            std::unique_lock<std::mutex> lock(pipelineMutex_);
            pipelineDoneCv_.wait(lock, [this]() {
                return (!busy_[0] && !busy_[1] && jobs_.empty())
                    || error_ != nullptr;
            });
            error = error_;
            stop_ = true;
        }
        pipelineWorkCv_.notify_all();
        pipelineWorker_.join();
        {
            std::lock_guard<std::mutex> lock(pipelineMutex_);
            jobs_.clear();
            busy_ = { false, false };
            error_ = nullptr;
            stop_ = false;
        }
        pipeline_ = false;
        pipelineStrips_.reset();
        if (error != nullptr) {
            std::rethrow_exception(error);
        }
    }

    void shutdownPipeline()
    {
        if (pipelineWorker_.joinable()) {
            {
                std::lock_guard<std::mutex> lock(pipelineMutex_);
                stop_ = true;
                jobs_.clear();
            }
            pipelineWorkCv_.notify_all();
            pipelineDoneCv_.notify_all();
            pipelineWorker_.join();
        }
        pipelineStrips_.reset();
        {
            std::lock_guard<std::mutex> lock(pipelineMutex_);
            jobs_.clear();
            busy_ = { false, false };
            error_ = nullptr;
            stop_ = false;
        }
        pipeline_ = false;
    }

    void fail()
    {
        failed_ = true;
    }

    size_t remainingRows() const
    {
        if (interlace_ != 0) {
            if (passIndex_ >= passes_.size()) {
                return 0;
            }
            return passes_[passIndex_].height - py_;
        }
        return height_ - py_;
    }

    size_t blockCapacity() const
    {
        const size_t remaining = remainingRows();
        if (remaining == 0 || rowLimit_ == 0) {
            return 0;
        }
        size_t rows = std::max<size_t>(1, blockBytes_ / rowLimit_);
        rows = std::min(rows, remaining);
        return rows * rowLimit_;
    }

    void advancePass()
    {
        while (passIndex_ < passes_.size()) {
            const PassLayout& pass = passes_[passIndex_];
            if (pass.width != 0 && pass.height != 0) {
                rowLimit_ = pass.rowBytes + 1;
                py_ = 0;
                return;
            }
            ++passIndex_;
        }
    }

    void processBlock()
    {
        if (filled_ == 0) {
            return;
        }
        if (rowLimit_ == 0 || filled_ % rowLimit_ != 0) {
            failed_ = true;
            return;
        }
        const size_t rows = filled_ / rowLimit_;
        if (pipeline_) {
            submitPipelineBlock(rows);
            return;
        }
        if (interlace_ != 0) {
            if (passIndex_ >= passes_.size()) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "PNG image data is larger than IHDR declares");
            }
            const PassLayout& pass = passes_[passIndex_];
            if (py_ + rows > pass.height) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "PNG image data is larger than IHDR declares");
            }
            uint8_t* dst = passRaw_.get()
                + static_cast<size_t>(py_) * pass.rowBytes;
            const uint8_t* firstPrev = py_ == 0 ? nullptr
                : passRaw_.get()
                    + static_cast<size_t>(py_ - 1) * pass.rowBytes;
            unfilter_rows(currentRow(), pass.rowBytes,
                          static_cast<uint32_t>(rows), dst, bpp_, firstPrev);
            py_ += static_cast<uint32_t>(rows);
            if (py_ == pass.height) {
                scatter_pass_raw(passRaw_.get(), pass, bitDepth_, pixelBytes_,
                                 rowBytes_, raw_);
                ++passIndex_;
                advancePass();
            }
        } else {
            if (py_ + rows > height_) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "PNG image data is larger than IHDR declares");
            }
            uint8_t* dst = raw_ + static_cast<size_t>(py_) * rowBytes_;
            const uint8_t* firstPrev = py_ == 0 ? nullptr
                : raw_ + static_cast<size_t>(py_ - 1) * rowBytes_;
            unfilter_rows(
                currentRow(), rowBytes_, static_cast<uint32_t>(rows), dst,
                bpp_, firstPrev);
            py_ += static_cast<uint32_t>(rows);
        }
        filled_ = 0;
    }

    pibp::UniquePtr<StreamDecompressor> decompressor_;
    uint64_t total_out_{ 0 };
    bool done_{ false };
    bool failed_{ false };
    bool trailing_{ false };
    uint32_t height_{ 0 };
    size_t rowBytes_{ 0 };
    size_t pixelBytes_{ 0 };
    uint8_t bitDepth_{ 8 };
    uint8_t bpp_{ 1 };
    uint8_t interlace_{ 0 };
    uint8_t* raw_{ nullptr };
    std::array<PassLayout, 7> passes_{};
    size_t passIndex_{ 0 };
    uint32_t py_{ 0 };
    uint64_t expected_{ 0 };
    size_t rowLimit_{ 0 };
    size_t filled_{ 0 };
    size_t blockBytes_{ BLOCK_BYTES };
    std::array<RawBuffer, 2> rowBuffers_;
    size_t activeRow_{ 0 };
    bool pipeline_{ false };
    std::array<bool, 2> busy_{ false, false };
    pibp::Deque<PipelineJob> jobs_;
    std::mutex pipelineMutex_;
    std::condition_variable pipelineWorkCv_;
    std::condition_variable pipelineDoneCv_;
    std::thread pipelineWorker_;
    pibp::UniquePtr<UnfilterStripWorkers> pipelineStrips_;
    std::exception_ptr error_;
    bool stop_{ false };
    pibp::UniqueArray<uint8_t> passRaw_;
    size_t passRawCapacity_{ 0 };
};

struct FrameDecoderState
{
    RawDecompressor decompressor;
    RowInflate inflate;
};

struct PibpInfo
{
    const uint8_t* entries{ nullptr };
    size_t entryCount{ 0 };
    uint64_t total{ 0 };
    uint32_t chunkSize{ 0 };
};

bool
parse_pibp(const pibp::Vector<uint8_t>& data, PibpInfo& info)
{
    if (data.size() < 24 || data[0] != 1) {
        return false;
    }
    // Only the three defined flags are accepted; all others must be zero.
    if (data[1] != 0x07U || data[2] != 0 || data[3] != 0) {
        return false;
    }
    if (data[20] != 2 || data[21] != 4 || data[22] != 0 || data[23] != 0) {
        return false;
    }
    const size_t count = load_be32(data.data() + 8);
    if (count < 2 || count > MAX_PIBP_ENTRIES
        || data.size() != 24 + count * 16) {
        return false;
    }
    info.chunkSize = load_be32(data.data() + 4);
    if (info.chunkSize < 4096 || info.chunkSize > MAX_BLOCK_BYTES) {
        return false;
    }
    info.total = load_be64(data.data() + 12);
    info.entries = data.data() + 24;
    info.entryCount = count;
    return true;
}

void
decode_frame_rectangle(const RawBuffer& compressed,
                       uint32_t width,
                       uint32_t height,
                       uint8_t bitDepth,
                       uint8_t channels,
                       uint8_t interlace,
                       RawBuffer& raw,
                       FrameDecoderState& state)
{
    const uint64_t bitsPerPixel = static_cast<uint64_t>(channels) * bitDepth;
    const uint64_t rowBits = static_cast<uint64_t>(width) * bitsPerPixel;
    const size_t rowBytes = static_cast<size_t>((rowBits + 7U) / 8U);
    const size_t compressedSize = compressed.size();

    size_t filteredSize = 0;
    if (interlace != 0) {
        const std::array<PassLayout, 7> passes =
            adam7_layout(width, height, bitDepth, channels);
        for (const PassLayout& pass : passes) {
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            filteredSize += static_cast<size_t>(pass.height)
                * (pass.rowBytes + 1U);
        }
    } else {
        filteredSize = static_cast<size_t>(height) * (rowBytes + 1U);
    }
    if (filteredSize > MAX_FILTERED_BYTES
        || compressedSize > MAX_COMPRESSED_BYTES) {
        pibp::raise(PIBP_INVALID_PNG, "APNG frame is too large");
    }

    const bool bufferedFrame = interlace == 0 && compressedSize != 0
        && static_cast<uint64_t>(compressedSize) * 16U
            <= static_cast<uint64_t>(filteredSize) * 15U;
    if (bufferedFrame) {
        // Decode genuinely compressed frame streams in place, like the
        // buffered default image path.  Stored/weakly compressed frames have
        // less memory traffic through the streaming row decoder.
        RawBuffer buffer;
        buffer.resize(filteredSize);
        size_t actualIn = 0;
        size_t actualOut = 0;
        const RawDecompressor::ZlibStatus status =
            state.decompressor.decompress_zlib(
                compressed.data(), compressedSize, buffer.data(),
                filteredSize, actualIn, actualOut);
        if (status == RawDecompressor::ZlibStatus::InsufficientSpace) {
            pibp::raise(PIBP_INVALID_PNG, 
                "PNG image data is larger than IHDR declares");
        }
        if (status != RawDecompressor::ZlibStatus::Ok) {
            pibp::raise(PIBP_INVALID_PNG, "corrupt PNG image data");
        }
        if (actualOut != filteredSize) {
            pibp::raise(PIBP_INVALID_PNG, "PNG image data size does not match IHDR");
        }
        if (actualIn != compressedSize) {
            pibp::raise(PIBP_INVALID_PNG, "trailing data after PNG image data");
        }
        const uint8_t bpp = static_cast<uint8_t>(
            std::max<uint64_t>(1, (bitsPerPixel + 7U) / 8U));
        unfilter_rows(buffer.data(), rowBytes, height, buffer.data(), bpp);
        buffer.resize(rowBytes * static_cast<size_t>(height));
        raw = std::move(buffer);
        return;
    }

    raw.resize(rowBytes * static_cast<size_t>(height));
    state.inflate.init(width, height, bitDepth, channels, interlace,
                       raw.data());
    state.inflate.feed(compressed.data(), compressedSize);
    state.inflate.finish();
    if (interlace != 0) {
        clear_interlaced_padding(raw.data(), width, height, rowBytes,
                                 bitDepth, channels);
    }
}

struct FrameDecodeTask
{
    size_t index{ 0 };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint8_t bitDepth{ 8 };
    uint8_t channels{ 0 };
    uint8_t interlace{ 0 };
    size_t rawBytes{ 0 };
    RawBuffer compressed;
};

// Decode independent APNG frame rectangles on worker threads.  Compressed
// input is queued with a byte budget so streaming input cannot buffer an
// unbounded number of frames ahead of the decoders.
class FrameDecodePool
{
public:
    FrameDecodePool(size_t workers,
                    pibp::Vector<RawBuffer>& outputs,
                    size_t maxPending,
                    size_t compressedBudget,
                    size_t workBudget)
        : outputs_(&outputs),
          maxPending_(std::max<size_t>(1, maxPending)),
          budget_(compressedBudget),
          workBudget_(workBudget)
    {
        workers = std::max<size_t>(1, workers);
        threads_.reserve(workers);
        try {
            for (size_t i = 0; i < workers; ++i) {
                threads_.push_back(
                    spawn_worker([this]() { run(); }));
            }
        } catch (...) {
            stop();
            throw;
        }
    }

    ~FrameDecodePool() { stop(); }

    FrameDecodePool(const FrameDecodePool&) = delete;
    FrameDecodePool& operator=(const FrameDecodePool&) = delete;

    // Wait until reading `moreBytes` more compressed frame input cannot push
    // the active compressed buffers over the budget.  A lone oversized frame
    // is still allowed when no other tasks are pending.
    void wait_for_read_budget(size_t currentBytes, size_t moreBytes)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&]() {
            if (stop_ || failed_) {
                return true;
            }
            if (pendingCount_ == 0) {
                return true;
            }
            if (pendingCount_ >= maxPending_) {
                return false;
            }
            return activeBytes_ + currentBytes + moreBytes <= budget_;
        });
    }

    void submit(FrameDecodeTask task)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&]() {
            return stop_ || failed_ || pendingCount_ < maxPending_;
        });
        if (stop_ || failed_) {
            return;
        }
        activeBytes_ += task.compressed.size();
        ++pendingCount_;
        queue_.push_back(std::move(task));
        lock.unlock();
        condition_.notify_one();
    }

    void finish()
    {
        std::exception_ptr error;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [&]() {
                return stop_ || pendingCount_ == 0;
            });
            error = error_;
        }
        if (error) {
            std::rethrow_exception(error);
        }
    }

private:
    void run()
    {
        pibp::UniquePtr<FrameDecoderState> decoder;
        for (;;) {
            FrameDecodeTask task;
            bool decodeTask = false;
            bool rawCounted = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait(lock, [&]() {
                    return stop_ || !queue_.empty();
                });
                if (stop_) {
                    break;
                }
                task = std::move(queue_.front());
                queue_.pop_front();
                condition_.wait(lock, [&]() {
                    return stop_ || failed_ || activeRawBytes_ == 0
                        || activeRawBytes_ + activeBytes_
                            + task.rawBytes <= workBudget_;
                });
                if (stop_) {
                    break;
                }
                if (!failed_) {
                    activeRawBytes_ += task.rawBytes;
                    rawCounted = true;
                    decodeTask = true;
                }
            }
            if (decodeTask) {
                try {
                    if (!decoder) {
                        decoder.reset(pibp::allocate_object<FrameDecoderState>());
                    }
                    decode_frame_rectangle(
                        task.compressed, task.width, task.height,
                        task.bitDepth, task.channels, task.interlace,
                        (*outputs_)[task.index], *decoder);
                } catch (...) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!error_) {
                        error_ = std::current_exception();
                    }
                    failed_ = true;
                }
            }
            const size_t bytes = task.compressed.size();
            task.compressed = RawBuffer();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (rawCounted) {
                    activeRawBytes_ -= task.rawBytes;
                }
                activeBytes_ -= bytes;
                --pendingCount_;
            }
            condition_.notify_all();
        }
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        condition_.notify_all();
        for (std::thread& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        threads_.clear();
    }

    pibp::Vector<RawBuffer>* outputs_;
    size_t maxPending_;
    size_t budget_;
    size_t workBudget_;
    std::mutex mutex_;
    std::condition_variable condition_;
    pibp::Deque<FrameDecodeTask> queue_;
    pibp::Vector<std::thread> threads_;
    size_t pendingCount_{ 0 };
    size_t activeBytes_{ 0 };
    size_t activeRawBytes_{ 0 };
    bool stop_{ false };
    bool failed_{ false };
    std::exception_ptr error_;
};

void
decode_animation_frames(Image& image,
                        pibp::Vector<RawBuffer>& frameData,
                        uint8_t interlace,
                        uint64_t& totalRaw,
                        size_t threads)
{
    // The caller seeds totalRaw with the default image's raw size.
    pibp::Vector<size_t> indices;
    indices.reserve(image.frames.size());
    pibp::Vector<size_t> rawSizes(image.frames.size(), 0);
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    for (size_t i = 0; i < image.frames.size(); ++i) {
        AnimationFrame& frame = image.frames[i];
        if (frame.defaultImage) {
            continue;
        }
        if (i >= frameData.size() || frameData[i].empty()) {
            pibp::raise(PIBP_INVALID_PNG, "missing APNG frame data");
        }
        const uint64_t rowBits = static_cast<uint64_t>(frame.width)
            * bitsPerPixel;
        const uint64_t rowBytes = (rowBits + 7U) / 8U;
        const uint64_t rawSize = rowBytes * frame.height;
        if (rawSize > MAX_APNG_FRAME_BYTES
            || totalRaw + rawSize > MAX_RAW_BYTES) {
            pibp::raise(PIBP_INVALID_PNG, "APNG frames are too large");
        }
        totalRaw += rawSize;
        rawSizes[i] = static_cast<size_t>(rawSize);
        indices.push_back(i);
    }
    if (indices.empty()) {
        return;
    }
    const size_t workers = std::min(threads, indices.size());
    if (workers <= 1) {
        FrameDecoderState decoder;
        for (size_t i : indices) {
            AnimationFrame& frame = image.frames[i];
            decode_frame_rectangle(
                frameData[i], frame.width, frame.height, image.bitDepth,
                image.channels, interlace, frame.raw, decoder);
            // The compressed frame is no longer needed once its pixels are
            // decoded.
            frameData[i].clear();
            frameData[i].shrink_to_fit();
        }
        return;
    }
    pibp::Vector<RawBuffer> decoded(image.frames.size());
    FrameDecodePool pool(workers, decoded, workers * 2U,
                         MAX_APNG_FRAME_DECODE_BYTES,
                         MAX_APNG_FRAME_DECODE_WORK_BYTES);
    for (size_t i : indices) {
        AnimationFrame& frame = image.frames[i];
        FrameDecodeTask task;
        task.index = i;
        task.width = frame.width;
        task.height = frame.height;
        task.bitDepth = image.bitDepth;
        task.channels = image.channels;
        task.interlace = interlace;
        task.rawBytes = rawSizes[i];
        task.compressed = std::move(frameData[i]);
        pool.submit(std::move(task));
    }
    pool.finish();
    for (size_t i : indices) {
        image.frames[i].raw = std::move(decoded[i]);
    }
}

void
validate_palette_row(const uint8_t* row,
                     uint32_t width,
                     uint8_t bitDepth,
                     uint32_t paletteEntries)
{
    if (bitDepth == 8) {
        uint8_t maxValue = 0;
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t value = row[x];
            maxValue = value > maxValue ? value : maxValue;
        }
        if (maxValue >= paletteEntries) {
            pibp::raise(PIBP_INVALID_PNG, "PNG palette index out of range");
        }
        return;
    }
    const unsigned mask = (1U << bitDepth) - 1U;
    uint8_t maxValue = 0;
    for (uint32_t x = 0; x < width; ++x) {
        const size_t bit = static_cast<size_t>(x) * bitDepth;
        const unsigned shift = 8U - bitDepth
            - static_cast<unsigned>(bit % 8U);
        const unsigned value = (row[bit / 8U] >> shift) & mask;
        maxValue = value > maxValue ? static_cast<uint8_t>(value) : maxValue;
    }
    if (maxValue >= paletteEntries) {
        pibp::raise(PIBP_INVALID_PNG, "PNG palette index out of range");
    }
}

void
validate_palette_indices(const Image& image, uint32_t paletteEntries)
{
    if (image.colorType != 3) {
        return;
    }
    // Every sample value is valid when the palette fills the bit depth.
    if (paletteEntries >= (1U << image.bitDepth)) {
        return;
    }
    for (uint32_t y = 0; y < image.height; ++y) {
        validate_palette_row(
            image.raw.data() + static_cast<size_t>(y) * image.rowBytes,
            image.width, image.bitDepth, paletteEntries);
    }
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    for (const AnimationFrame& frame : image.frames) {
        if (frame.defaultImage) {
            continue;
        }
        const uint64_t bits =
            static_cast<uint64_t>(frame.width) * bitsPerPixel;
        const size_t rowBytes = static_cast<size_t>((bits + 7U) / 8U);
        for (uint32_t y = 0; y < frame.height; ++y) {
            validate_palette_row(
                frame.raw.data() + static_cast<size_t>(y) * rowBytes,
                frame.width, image.bitDepth, paletteEntries);
        }
    }
}

struct PidbDecodeContext
{
    const pibp::Vector<pidb_block>* blocks{ nullptr };
    uint32_t* adlers{ nullptr };
    const uint8_t* rawBase{ nullptr };
    size_t rowBytes{ 0 };
    uint8_t bytesPerPixel{ 1 };
    size_t maxGroupSize{ 0 };
    // Allocator captured from the decoding operation so pidb worker scratch
    // buffers use the same context allocator as the rest of the decode.
    pibp::AllocatorCallbacks allocator{};
    // 0 = none, 1 = allocation failure in worker_init, 2 = exception while
    // decoding a group.  Read after pidb_run() returns.
    std::atomic<int> failureKind{ 0 };
};

enum class DecodeChunkedStatus
{
    ok,
    invalidMetadata,
    outOfMemory,
    runtimeError
};

struct PidbDecodeState
{
    RawDecompressor decoder;
    pibp::UniqueArray<uint8_t> filtered;
};

struct PidbContextDeleter
{
    void operator()(pidb_context* context) const
    {
        if (context != nullptr) {
            pidb_context_destroy(context);
        }
    }
};

int
pidb_decode_worker_init(void** state, uint32_t workerIndex, void* userdata)
{
    (void)workerIndex;
    PidbDecodeContext* context =
        static_cast<PidbDecodeContext*>(userdata);
    pibp::AllocatorScope allocator_scope(context->allocator);
    try {
        pibp::UniquePtr<PidbDecodeState> value =
            pibp::make_unique_custom<PidbDecodeState>();
        value->filtered =
            pibp::make_array_unique<uint8_t>(context->maxGroupSize);
        *state = value.release();
        return 0;
    } catch (...) {
        context->failureKind.store(1, std::memory_order_relaxed);
        return -1;
    }
}

void
pidb_decode_worker_free(void* state, uint32_t workerIndex, void* userdata)
{
    (void)workerIndex;
    const PidbDecodeContext* context =
        static_cast<const PidbDecodeContext*>(userdata);
    pibp::AllocatorScope allocator_scope(context->allocator);
    pibp::destroy_object(static_cast<PidbDecodeState*>(state));
}

int
pidb_decode_inflate_impl(const void* input,
                         size_t inputSize,
                         void* output,
                         size_t outputSize,
                         size_t* actualOutput,
                         void* workerState,
                         void* userdata)
{
    const PidbDecodeContext* context =
        static_cast<const PidbDecodeContext*>(userdata);
    PidbDecodeState* state = static_cast<PidbDecodeState*>(workerState);
    const pibp::Vector<pidb_block>& blocks = *context->blocks;
    const uintptr_t outputAddress =
        reinterpret_cast<uintptr_t>(static_cast<uint8_t*>(output));
    const uintptr_t baseAddress =
        reinterpret_cast<uintptr_t>(context->rawBase);
    if (outputAddress < baseAddress) {
        return 1;
    }
    const uint64_t outputOffset = outputAddress - baseAddress;
    if (outputOffset % context->rowBytes != 0) {
        return 2;
    }
    const uint64_t row = outputOffset / context->rowBytes;
    size_t lo = 0;
    size_t hi = blocks.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const uint64_t blockRow = blocks[mid].output.offset
            / context->rowBytes;
        if (blockRow <= row) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return 3;
    }
    const size_t index = lo - 1;
    const pidb_block& block = blocks[index];
    const uint64_t groupRows = block.output.size / context->rowBytes;
    if (row < block.output.offset / context->rowBytes
        || row >= block.output.offset / context->rowBytes + groupRows) {
        return 4;
    }
    if (outputSize != static_cast<size_t>(block.output.size)) {
        return 5;
    }
    // block.output.size is rows * rowBytes; filtered bytes add one filter
    // byte per row.
    const size_t filteredSize = static_cast<size_t>(
        block.output.size + groupRows);
    if (!state->decoder.decompress(static_cast<const uint8_t*>(input),
                                   inputSize, state->filtered.get(),
                                   filteredSize)) {
        return 6;
    }
    // Every chunk after the first must start with None or Sub so it does not
    // depend on the previous chunk's last row.
    if (index != 0 && state->filtered[0] > 1U) {
        return 7;
    }
    // The unfilter kernels throw on invalid filter bytes, so validate every
    // row before entering them; throwing from a pidb worker would terminate.
    const size_t stride = context->rowBytes + 1U;
    const uint8_t* filtered = state->filtered.get();
    for (uint64_t r = 0; r < groupRows; ++r) {
        if (filtered[static_cast<size_t>(r) * stride] > 4U) {
            return 8;
        }
    }
    context->adlers[index] = adler32_bytes(
        0, state->filtered.get(), filteredSize);
    unfilter_rows(state->filtered.get(), context->rowBytes,
                  static_cast<uint32_t>(groupRows),
                  static_cast<uint8_t*>(output), context->bytesPerPixel);
    *actualOutput = outputSize;
    return 0;
}

int
pidb_decode_inflate(const void* input,
                    size_t inputSize,
                    void* output,
                    size_t outputSize,
                    size_t* actualOutput,
                    void* workerState,
                    void* userdata)
{
    PidbDecodeContext* context =
        static_cast<PidbDecodeContext*>(userdata);
    pibp::AllocatorScope allocator_scope(context->allocator);
    try {
        return pidb_decode_inflate_impl(input, inputSize, output, outputSize,
                                        actualOutput, workerState, userdata);
    } catch (const std::bad_alloc&) {
        context->failureKind.store(1, std::memory_order_relaxed);
        return 9;
    } catch (const internal_error& error) {
        context->failureKind.store(
            error.code() == PIBP_OUT_OF_MEMORY ? 1 : 2,
            std::memory_order_relaxed);
        return 9;
    } catch (...) {
        context->failureKind.store(2, std::memory_order_relaxed);
        return 9;
    }
}

// Decode a piBP-tagged IDAT stream chunk by chunk.  Non-final chunks end at a
// Z_SYNC_FLUSH boundary; pidb appends an empty final block to each one so every
// group can be inflated and unfiltered independently.  Returns invalidMetadata
// when the metadata does not exactly match the image; resource failures are
// reported separately so callers do not classify them as corrupt input.
DecodeChunkedStatus
decode_chunked(const Image& image,
               const RawBuffer& compressed,
               pibp::Vector<uint32_t>& chunkSizes,
               pibp::Vector<uint8_t>& pibpData,
               size_t filteredSize,
               size_t threadLimit,
               RawBuffer& raw,
               size_t& chunkCount)
{
    const uint32_t height = image.height;
    const size_t rowBytes = image.rowBytes;
    const uint8_t bitDepth = image.bitDepth;
    const uint8_t channels = image.channels;
    PibpInfo info;
    if (!parse_pibp(pibpData, info) || info.total != filteredSize) {
        return DecodeChunkedStatus::invalidMetadata;
    }
    const size_t compressedSize = compressed.size();
    if (compressedSize < 6) {
        return DecodeChunkedStatus::invalidMetadata;
    }
    // The standard zlib header is still at the start of the IDAT payload.
    // FDICT would require a preset dictionary outside this chunk layout.
    if ((compressed[0] & 0x0FU) != 8U
        || (compressed[0] >> 4U) > 7U
        || (compressed[1] & 0x20U) != 0U
        || ((static_cast<unsigned>(compressed[0]) << 8U)
            + static_cast<unsigned>(compressed[1])) % 31U != 0U) {
        return DecodeChunkedStatus::invalidMetadata;
    }
    // The metadata is IDAT-aligned: each entry must correspond to exactly one
    // IDAT chunk, with the zlib wrapper on the outer ends.
    if (chunkSizes.size() != info.entryCount) {
        return DecodeChunkedStatus::invalidMetadata;
    }
    for (size_t i = 0; i < chunkSizes.size(); ++i) {
        const uint8_t* entry = info.entries + i * 16U;
        uint64_t expected = load_be32(entry + 8);
        if (i == 0) {
            expected += 2;
        }
        if (i + 1 == chunkSizes.size()) {
            expected += 4;
        }
        if (chunkSizes[i] != expected) {
            return DecodeChunkedStatus::invalidMetadata;
        }
    }
    chunkSizes.clear();
    chunkSizes.shrink_to_fit();

    const size_t stride = rowBytes + 1;
    pibp::Vector<pidb_block> blocks;
    blocks.reserve(info.entryCount);
    pibp::Vector<uint32_t> adlers;
    adlers.reserve(info.entryCount);
    uint64_t rows = 0;
    size_t filteredOffset = 0;
    size_t maxGroupSize = 0;
    uint64_t compressedOffset = 2;
    const uint64_t maxGroup =
        std::max<uint64_t>(info.chunkSize, stride) + GROUP_MERGE_SLACK;
    for (size_t i = 0; i < info.entryCount; ++i) {
        const uint8_t* entry = info.entries + i * 16U;
        const uint64_t entryOffset = load_be64(entry);
        const uint32_t entryCompressed = load_be32(entry + 8);
        const uint32_t entryUncompressed = load_be32(entry + 12);
        if (entryOffset != compressedOffset || entryCompressed == 0) {
            return DecodeChunkedStatus::invalidMetadata;
        }
        if (entryUncompressed == 0
            || entryUncompressed % stride != 0) {
            return DecodeChunkedStatus::invalidMetadata;
        }
        // A group may be one unsplittable oversized row, or a merged trailing
        // group, so accept up to the row size or chunk size plus the merge
        // slack that make_groups() uses.
        if (entryUncompressed > maxGroup) {
            return DecodeChunkedStatus::invalidMetadata;
        }
        const uint64_t groupRows = entryUncompressed / stride;
        if (groupRows > static_cast<uint64_t>(height) - rows) {
            return DecodeChunkedStatus::invalidMetadata;
        }
        const uint64_t end = entryOffset + entryCompressed;
        if (end > compressedSize
            || filteredOffset + entryUncompressed > filteredSize) {
            return DecodeChunkedStatus::invalidMetadata;
        }
        pidb_block block{};
        block.input.offset = entryOffset;
        block.input.size = entryCompressed;
        block.output.offset = rows * rowBytes;
        block.output.size = groupRows * rowBytes;
        if (i + 1 < info.entryCount) {
            block.flags = PIDB_BLOCK_SYNC_FLUSH;
        }
        blocks.push_back(block);
        adlers.push_back(0);
        maxGroupSize = std::max(maxGroupSize,
                                static_cast<size_t>(entryUncompressed));
        rows += groupRows;
        filteredOffset += entryUncompressed;
        compressedOffset = end;
    }
    if (rows != height || filteredOffset != filteredSize
        || compressedOffset + 4 != compressedSize) {
        return DecodeChunkedStatus::invalidMetadata;
    }
    // The raw metadata chunk payload is no longer needed.
    pibpData.clear();
    pibpData.shrink_to_fit();

    size_t workers = filteredSize >= MIN_PARALLEL_DECODE
        ? std::min(threadLimit, blocks.size()) : 1;
    // Keep the total per-worker filtered buffers bounded even when a single
    // group is very large; otherwise workers * maxGroupSize can dwarf the
    // raster itself.
    if (maxGroupSize != 0) {
        const size_t budget = std::max<size_t>(
            1, MAX_PARALLEL_DECODE_BYTES / maxGroupSize);
        workers = std::min(workers, budget);
    }
    const uint8_t bytesPerPixel = static_cast<uint8_t>(
        std::max<size_t>(1, (static_cast<size_t>(channels) * bitDepth
                             + 7U) / 8U));
    raw.resize(rowBytes * static_cast<size_t>(height));
    if (workers > 1) {
        raw.prefault();
    }

    PidbDecodeContext decodeContext;
    decodeContext.blocks = &blocks;
    decodeContext.adlers = adlers.data();
    decodeContext.rawBase = raw.data();
    decodeContext.rowBytes = rowBytes;
    decodeContext.bytesPerPixel = bytesPerPixel;
    decodeContext.maxGroupSize = maxGroupSize;
    decodeContext.allocator = pibp::current_allocator();

    pidb_config config;
    std::memset(&config, 0, sizeof(config));
    config.backend.capabilities = static_cast<uint32_t>(
        PIDB_BACKEND_CAP_INFLATE | PIDB_BACKEND_CAP_WORKER_STATE);
    config.backend.inflate = pidb_decode_inflate;
    config.backend.worker_init = pidb_decode_worker_init;
    config.backend.worker_free = pidb_decode_worker_free;
    config.backend.userdata = &decodeContext;
    config.worker_count = static_cast<uint32_t>(workers);
    pidb_context* pidbContext = nullptr;
    const pidb_result createResult =
        pidb_context_create(&config, &pidbContext);
    if (createResult != PIDB_OK) {
        return createResult == PIDB_ERR_NO_MEMORY
            ? DecodeChunkedStatus::outOfMemory
            : DecodeChunkedStatus::runtimeError;
    }
    std::unique_ptr<pidb_context, PidbContextDeleter> pidbGuard(pidbContext);
    const pidb_result decodeResult = pidb_run(
        pidbContext, compressed.data(), compressedSize,
        raw.data(), raw.size(), blocks.data(), blocks.size());
    if (decodeResult != PIDB_OK) {
        const int failureKind =
            decodeContext.failureKind.load(std::memory_order_relaxed);
        if (decodeResult == PIDB_ERR_NO_MEMORY
            || (decodeResult == PIDB_ERR_BACKEND && failureKind == 1)) {
            return DecodeChunkedStatus::outOfMemory;
        }
        if (decodeResult == PIDB_ERR_THREAD
            || (decodeResult == PIDB_ERR_BACKEND && failureKind == 2)) {
            return DecodeChunkedStatus::runtimeError;
        }
        return DecodeChunkedStatus::invalidMetadata;
    }

    uint32_t adler = adler32_bytes(0, nullptr, 0);
    for (size_t i = 0; i < blocks.size(); ++i) {
        const uint64_t groupRows = blocks[i].output.size / rowBytes;
        const uint64_t uncompressedSize =
            blocks[i].output.size + groupRows;
        adler = adler32_combine_bytes(adler, adlers[i], uncompressedSize);
    }
    if (adler != load_be32(compressed.data() + compressedSize - 4)) {
        return DecodeChunkedStatus::invalidMetadata;
    }

    chunkCount = blocks.size();
    return DecodeChunkedStatus::ok;
}


#ifdef _WIN32
using FileOffset = int64_t;

int
file_seek(FILE* stream, FileOffset offset, int origin)
{
    return _fseeki64(stream, static_cast<long long>(offset), origin);
}

FileOffset
file_tell(FILE* stream)
{
    return static_cast<FileOffset>(_ftelli64(stream));
}
#else
using FileOffset = off_t;

int
file_seek(FILE* stream, FileOffset offset, int origin)
{
    return ::fseeko(stream, offset, origin);
}

FileOffset
file_tell(FILE* stream)
{
    return static_cast<FileOffset>(::ftello(stream));
}
#endif

struct FileReader
{
    explicit FileReader(const uint8_t* data, size_t size)
    {
        if (size != 0 && data == nullptr) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "null input buffer");
        }
        if (size > MAX_INPUT_BYTES) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "input is too large");
        }
        memory = data;
        memorySize = size;
        memoryPos = 0;
        isMemory = true;
        remaining = size;
        fileSize = size;
        sourceName = "input buffer";
    }

    explicit FileReader(const fs::path& path)
    {
        const std::string displayName = path.u8string();
        sourceName = displayName.c_str();
#ifdef _WIN32
        std::error_code error;
        const fs::file_status status = fs::symlink_status(path, error);
        if (error || !fs::is_regular_file(status)) {
            pibp::raise(PIBP_IO_ERROR, "'" + displayName
                                     + "' is not a regular file");
        }
        const uint64_t size = fs::file_size(path, error);
        if (error) {
            pibp::raise(PIBP_IO_ERROR, "cannot stat '" + displayName + "': "
                                     + error.message());
        }
        if (size > MAX_INPUT_BYTES) {
            pibp::raise(PIBP_IO_ERROR, "input is too large");
        }
        file = _wfopen(path.wstring().c_str(), L"rb");
        if (file == nullptr) {
            pibp::raise(PIBP_IO_ERROR, "cannot open '" + displayName + "': "
                                     + std::strerror(errno));
        }
        remaining = size;
        fileSize = size;
#else
        // Open without following symlinks and verify the opened descriptor so
        // the path cannot be swapped between the check and the open.
        int flags = O_RDONLY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        // Do not block on a FIFO before fstat() can reject it as non-regular.
#ifdef O_NONBLOCK
        flags |= O_NONBLOCK;
#endif
        const int descriptor = ::open(sourceName.c_str(), flags);
        if (descriptor < 0) {
            if (errno == ELOOP) {
                pibp::raise(PIBP_IO_ERROR, "'" + sourceName
                                         + "' is not a regular file (symlink)");
            }
            pibp::raise(PIBP_IO_ERROR, "cannot open '" + sourceName + "': "
                                     + std::strerror(errno));
        }
        struct stat info{};
        if (fstat(descriptor, &info) != 0) {
            const int saved = errno;
            ::close(descriptor);
            pibp::raise(PIBP_IO_ERROR, "cannot stat '" + sourceName + "': "
                                     + std::strerror(saved));
        }
        if (!S_ISREG(info.st_mode)) {
            ::close(descriptor);
            pibp::raise(PIBP_IO_ERROR, "'" + sourceName
                                     + "' is not a regular file");
        }
        if (info.st_size < 0
            || static_cast<uint64_t>(info.st_size) > MAX_INPUT_BYTES) {
            ::close(descriptor);
            pibp::raise(PIBP_IO_ERROR, "input is too large");
        }
#ifdef O_NONBLOCK
        // The descriptor was opened non-blocking only so a FIFO cannot hang
        // before fstat().  Restore blocking semantics for regular-file reads.
        const int status_flags = ::fcntl(descriptor, F_GETFL);
        if (status_flags >= 0) {
            (void)::fcntl(descriptor, F_SETFL, status_flags & ~O_NONBLOCK);
        }
#endif
        file = ::fdopen(descriptor, "rb");
        if (file == nullptr) {
            const int saved = errno;
            ::close(descriptor);
            pibp::raise(PIBP_IO_ERROR, "cannot open '" + sourceName + "': "
                                     + std::strerror(saved));
        }
        remaining = static_cast<uint64_t>(info.st_size);
        fileSize = remaining;
#endif
    }

    explicit FileReader(StreamInput& input)
    {
        stream = &input;
        isStream = true;
        sourceName = "input callback";
        streamBuffer = pibp::make_array_unique<uint8_t>(READ_BUFFER_BYTES);
    }

    bool is_stream() const noexcept { return isStream; }

    ~FileReader()
    {
        if (file != nullptr) {
            // Close errors cannot be reported from a destructor.
            const int closed = std::fclose(file);
            (void)closed;
        }
    }

    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    // Valid piBP metadata sits immediately before IEND, and its entry count
    // is bounded by the image height.  Check the tail first so ordinary PNGs
    // do not pay for a chunk-header scan on every IDAT chunk; only a candidate
    // piBP falls back to the full header scan.
    bool tail_has_pibp(uint32_t height, uint32_t interlace)
    {
        if (isStream) {
            return false;
        }
        if (fileSize < 24) {
            return false;
        }
        const uint64_t maxEntries = interlace != 0
            ? static_cast<uint64_t>(MAX_PIBP_ENTRIES)
            : std::min<uint64_t>(MAX_PIBP_ENTRIES, height);
        const uint64_t maxPayload = 24ULL + 16ULL * maxEntries;
        const uint64_t window = std::min<uint64_t>(fileSize, maxPayload + 24ULL);
        if (window < 16) {
            return false;
        }
        const size_t windowSize = static_cast<size_t>(window);
        const uint8_t* tail = nullptr;
        pibp::Vector<uint8_t> fileTail;
        if (isMemory) {
            if (memory == nullptr) {
                pibp::raise(PIBP_IO_ERROR, "cannot read input");
            }
            tail = memory + (memorySize - windowSize);
        } else {
            const FileOffset start = file_tell(file);
            if (start < 0) {
                pibp::raise(PIBP_IO_ERROR, "cannot seek input");
            }
            fileTail.resize(windowSize);
            if (file_seek(file, static_cast<FileOffset>(fileSize - window),
                          SEEK_SET) != 0) {
                pibp::raise(PIBP_IO_ERROR, "cannot seek input");
            }
            const size_t got = std::fread(fileTail.data(), 1, fileTail.size(),
                                          file);
            const bool readError = std::ferror(file) != 0;
            if (file_seek(file, start, SEEK_SET) != 0) {
                pibp::raise(PIBP_IO_ERROR, "cannot rewind input");
            }
            if (got != fileTail.size()) {
                if (readError) {
                    pibp::raise(PIBP_IO_ERROR, "cannot read input");
                }
                return false;
            }
            tail = fileTail.data();
        }
        // If the input does not end with a normal IEND, retain the full header
        // scan so malformed/trailing-data errors stay exactly as before.
        if (windowSize < 12
            || load_be32(tail + windowSize - 12) != 0
            || std::memcmp(tail + windowSize - 8, "IEND", 4) != 0) {
            return true;
        }
        const uint64_t base = fileSize - window;
        const uint64_t iendStart = fileSize - 12;
        for (size_t i = 4; i + 4 <= windowSize; ++i) {
            if (std::memcmp(tail + i, "piBP", 4) != 0) {
                continue;
            }
            const uint64_t typePosition = base + i;
            const uint64_t length = load_be32(tail + i - 4);
            if (typePosition - 4 + 12 + length == iendStart) {
                return true;
            }
        }
        return false;
    }

    // Scan chunk headers to find a trailing piBP without reading chunk data.
    // The input is a regular file, so the position can be restored exactly.
    bool has_pibp(uint32_t height,
                  uint32_t interlace,
                  uint64_t* idatBytes = nullptr)
    {
        if (!tail_has_pibp(height, interlace)) {
            if (idatBytes != nullptr) {
                *idatBytes = 0;
            }
            return false;
        }
        if (isMemory) {
            if (memory == nullptr) {
                pibp::raise(PIBP_IO_ERROR, "cannot read input");
            }
            size_t pos = memoryPos;
            uint64_t left = remaining;
            uint64_t idatTotal = 0;
            bool found = false;
            while (left >= 12) {
                if (pos + 8 > memorySize) {
                    break;
                }
                const uint8_t* header = memory + pos;
                const uint32_t length = load_be32(header);
                pos += 8;
                left -= 8;
                if (left < static_cast<uint64_t>(length) + 4U) {
                    break;
                }
                if (std::memcmp(header + 4, "piBP", 4) == 0) {
                    found = true;
                    break;
                }
                if (std::memcmp(header + 4, "IDAT", 4) == 0) {
                    idatTotal += length;
                }
                const uint64_t advance = static_cast<uint64_t>(length) + 4U;
                if (advance > memorySize - pos) {
                    break;
                }
                pos += static_cast<size_t>(advance);
                left -= advance;
            }
            if (idatBytes != nullptr) {
                *idatBytes = idatTotal;
            }
            return found;
        }
        const FileOffset start = file_tell(file);
        if (start < 0) {
            pibp::raise(PIBP_IO_ERROR, "cannot seek input");
        }
        uint64_t left = remaining;
        uint64_t idatTotal = 0;
        bool found = false;
        while (left >= 12) {
            uint8_t header[8];
            if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) {
                if (std::ferror(file)) {
                    pibp::raise(PIBP_IO_ERROR, "cannot read input");
                }
                break;
            }
            left -= sizeof(header);
            const uint32_t length = load_be32(header);
            if (left < static_cast<uint64_t>(length) + 4U) {
                break;
            }
            if (std::memcmp(header + 4, "piBP", 4) == 0) {
                found = true;
                break;
            }
            if (std::memcmp(header + 4, "IDAT", 4) == 0) {
                idatTotal += length;
            }
            if (file_seek(file, static_cast<FileOffset>(length) + 4,
                          SEEK_CUR) != 0) {
                pibp::raise(PIBP_IO_ERROR, "cannot seek input");
            }
            left -= static_cast<uint64_t>(length) + 4U;
        }
        if (file_seek(file, start, SEEK_SET) != 0) {
            pibp::raise(PIBP_IO_ERROR, "cannot rewind input");
        }
        if (idatBytes != nullptr) {
            *idatBytes = idatTotal;
        }
        return found;
    }

    uint64_t total_size() const
    {
        return isStream ? MAX_INPUT_BYTES : fileSize;
    }

    void read_stream_exact(void* data, size_t size, const char* what)
    {
        auto* out = static_cast<uint8_t*>(data);
        while (size != 0) {
            if (streamPos == streamLength) {
                if (streamEof) {
                    pibp::raise(PIBP_INVALID_PNG,
                                pibp::String("truncated PNG ") + what);
                }
                if (streamConsumed > MAX_INPUT_BYTES) {
                    pibp::raise(PIBP_IO_ERROR, "input is too large");
                }
                const size_t got = stream->read(
                    streamBuffer.get(), READ_BUFFER_BYTES);
                if (got > READ_BUFFER_BYTES) {
                    pibp::raise(PIBP_IO_ERROR, "cannot read input");
                }
                if (got > MAX_INPUT_BYTES - streamConsumed) {
                    pibp::raise(PIBP_IO_ERROR, "input is too large");
                }
                streamConsumed += got;
                if (got == 0) {
                    streamEof = true;
                    continue;
                }
                streamPos = 0;
                streamLength = got;
                continue;
            }
            const size_t available = streamLength - streamPos;
            const size_t take = std::min(available, size);
            std::memcpy(out, streamBuffer.get() + streamPos, take);
            streamPos += take;
            out += take;
            size -= take;
        }
    }

    void check_no_trailing_data()
    {
        if (!isStream) {
            if (remaining != 0) {
                pibp::raise(PIBP_INVALID_PNG,
                            "trailing data after PNG IEND");
            }
            return;
        }
        if (streamPos != streamLength) {
            pibp::raise(PIBP_INVALID_PNG, "trailing data after PNG IEND");
        }
        if (streamEof) {
            return;
        }
        if (streamConsumed > MAX_INPUT_BYTES) {
            pibp::raise(PIBP_IO_ERROR, "input is too large");
        }
        const size_t got = stream->read(streamBuffer.get(), READ_BUFFER_BYTES);
        if (got > READ_BUFFER_BYTES) {
            pibp::raise(PIBP_IO_ERROR, "cannot read input");
        }
        if (got > MAX_INPUT_BYTES - streamConsumed) {
            pibp::raise(PIBP_IO_ERROR, "input is too large");
        }
        streamConsumed += got;
        if (got != 0) {
            pibp::raise(PIBP_INVALID_PNG, "trailing data after PNG IEND");
        }
        streamEof = true;
    }

    void read_exact(void* data, size_t size, const char* what)
    {
        if (isStream) {
            read_stream_exact(data, size, what);
            return;
        }
        if (size > remaining) {
            pibp::raise(PIBP_INVALID_PNG, pibp::String("truncated PNG ") + what);
        }
        if (size != 0) {
            if (isMemory) {
                if (memory == nullptr || memoryPos > memorySize
                    || size > memorySize - memoryPos) {
                    pibp::raise(PIBP_IO_ERROR, 
                        pibp::String("cannot read PNG ") + what);
                }
                std::memcpy(data, memory + memoryPos, size);
                memoryPos += size;
            } else if (std::fread(data, 1, size, file) != size) {
                pibp::raise(PIBP_IO_ERROR, pibp::String("cannot read PNG ")
                                         + what);
            }
        }
        remaining -= size;
    }

    FILE* file{ nullptr };
    uint64_t remaining{ 0 };
    uint64_t fileSize{ 0 };
    const uint8_t* memory{ nullptr };
    size_t memorySize{ 0 };
    size_t memoryPos{ 0 };
    bool isMemory{ false };
    bool isStream{ false };
    StreamInput* stream{ nullptr };
    pibp::UniqueArray<uint8_t> streamBuffer;
    size_t streamPos{ 0 };
    size_t streamLength{ 0 };
    bool streamEof{ false };
    uint64_t streamConsumed{ 0 };
    pibp::String sourceName;
};

}  // namespace

Image
read_png_from_reader(FileReader& reader, const ReadOptions& options)
{
    std::array<uint8_t, 8> signature{};
    reader.read_exact(signature.data(), signature.size(), "signature");
    if (!std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), signature.begin())) {
        pibp::raise(PIBP_INVALID_PNG, "not a PNG file: " + reader.sourceName);
    }
    const uint64_t inputSize = reader.total_size();

    Image image;
    bool haveHeader = false;
    bool havePalette = false;
    bool haveTrns = false;
    bool sawIdat = false;
    bool afterIdat = false;
    bool sawEnd = false;
    bool sawPibp = false;
    bool animated = false;
    bool haveDefaultFctl = false;
    uint32_t nextSequence = 0;
    uint32_t frameControlCount = 0;
    uint32_t paletteEntries = 0;
    pibp::Vector<uint32_t> idatSizes;
    RawBuffer compressed;
    pibp::Vector<uint8_t> pibpData;
    pibp::Vector<RawBuffer> frameData;
    constexpr size_t NO_FRAME = std::numeric_limits<size_t>::max();
    size_t currentFrame = NO_FRAME;
    bool currentFrameHasData = false;
    uint64_t ancillaryBytes = 0;
    size_t chunkCount = 0;
    uint64_t filteredSize = 0;
    uint64_t imageBitsPerPixel = 0;

    // piBP lives after IDAT, so detect it before decoding to decide whether
    // the IDAT stream must be buffered for parallel decoding.  The IHDR block
    // performs the tail check once the image height is known.
    uint64_t scannedIdatBytes = 0;
    bool bufferedPibp = false;
    pibp::UniquePtr<RowInflate> streamDecoder;
    bool bufferedDecodeCandidate = false;
    bool bufferedDecode = false;
    // IDAT setup is delayed until the first IDAT chunk so APNG metadata and
    // the header memory estimate select buffered or streaming decode.
    uint64_t idatBytes = 0;
    uint64_t animationRawBytes = 0;
    uint64_t animationCompressedBytes = 0;
    const size_t decodeThreads = thread_count(options.threads);
    // decodedFrames must outlive framePool because workers write into it.
    pibp::Vector<RawBuffer> decodedFrames;
    pibp::UniquePtr<FrameDecodePool> framePool;
    size_t framePoolWorkers = 0;
    pibp::UniquePtr<FrameDecoderState> singleFrameDecoder;
    pibp::UniqueArray<uint8_t> readBuffer =
        pibp::make_array_unique<uint8_t>(READ_BUFFER_BYTES);

    auto read_discard = [&](size_t size, uint32_t& crc) {
        while (size != 0) {
            const size_t count = std::min<size_t>(size, READ_BUFFER_BYTES);
            reader.read_exact(readBuffer.get(), count, "chunk data");
            crc = crc32_bytes(crc, readBuffer.get(), count);
            size -= count;
        }
    };

    auto start_stream_decoder = [&]() {
        const size_t rawBytes = image.rowBytes * image.height;
        image.raw.resize(rawBytes);
        if (!image.animated && image.interlace == 0 && decodeThreads > 1
            && image.height > 1
            && static_cast<uint64_t>(image.height)
                    * (static_cast<uint64_t>(image.rowBytes) + 1U)
                >= 8ULL * 1024U * 1024U
            && image.rowBytes <= 4ULL * 1024U * 1024U) {
            image.raw.prefault();
        }
        animationRawBytes = rawBytes;
        streamDecoder.reset(pibp::allocate_object<RowInflate>());
        // Animated input parallelizes across frames in the frame pool, so
        // keep the default image stream on one thread.
        streamDecoder->init(image.width, image.height, image.bitDepth,
                            image.channels, image.interlace, image.raw.data(),
                            image.animated ? 1U : decodeThreads);
    };

    auto submit_pending_frame = [&](size_t index) {
        AnimationFrame& frame = image.frames[index];
        const uint64_t rowBits =
            static_cast<uint64_t>(frame.width) * imageBitsPerPixel;
        const uint64_t frameRowBytes = (rowBits + 7U) / 8U;
        const uint64_t rawSize = frameRowBytes * frame.height;
        if (rawSize > MAX_APNG_FRAME_BYTES
            || animationRawBytes + rawSize > MAX_RAW_BYTES) {
            pibp::raise(PIBP_INVALID_PNG, "APNG frames are too large");
        }
        animationRawBytes += rawSize;
        if (decodeThreads <= 1) {
            if (!singleFrameDecoder) {
                singleFrameDecoder.reset(
                    pibp::allocate_object<FrameDecoderState>());
            }
            decode_frame_rectangle(
                frameData[index], frame.width, frame.height,
                image.bitDepth, image.channels, image.interlace,
                frame.raw, *singleFrameDecoder);
            frameData[index].clear();
            frameData[index].shrink_to_fit();
            return;
        }
        if (!framePool) {
            decodedFrames.resize(image.animationFrames);
            size_t expectedFrames = image.animationFrames;
            if (haveDefaultFctl && expectedFrames != 0) {
                --expectedFrames;
            }
            expectedFrames = std::max<size_t>(1, expectedFrames);
            framePoolWorkers = std::min(decodeThreads, expectedFrames);
            framePool.reset(pibp::allocate_object<FrameDecodePool>(
                framePoolWorkers, decodedFrames, framePoolWorkers * 2U,
                MAX_APNG_FRAME_DECODE_BYTES,
                MAX_APNG_FRAME_DECODE_WORK_BYTES));
        }
        FrameDecodeTask task;
        task.index = index;
        task.width = frame.width;
        task.height = frame.height;
        task.bitDepth = image.bitDepth;
        task.channels = image.channels;
        task.interlace = image.interlace;
        task.rawBytes = static_cast<size_t>(rawSize);
        task.compressed = std::move(frameData[index]);
        frameData[index].clear();
        framePool->submit(std::move(task));
    };

    while (!sawEnd) {
        if (++chunkCount > MAX_PNG_CHUNKS) {
            pibp::raise(PIBP_INVALID_PNG, "PNG has too many chunks");
        }
        std::array<uint8_t, 8> header{};
        reader.read_exact(header.data(), header.size(), "chunk header");
        const uint32_t length = load_be32(header.data());
        if (length > MAX_PNG_CHUNK_BYTES) {
            pibp::raise(PIBP_INVALID_PNG, "PNG chunk is too large");
        }
        Chunk chunk;
        std::memcpy(chunk.type.data(), header.data() + 4, 4);
        if (!valid_chunk_type(chunk.type)) {
            pibp::raise(PIBP_INVALID_PNG, "invalid PNG chunk type");
        }
        if (sawPibp && !type_is(chunk.type, "IEND")) {
            pibp::raise(PIBP_INVALID_PNG, "PNG chunk after piBP");
        }
        uint32_t crc = crc32_bytes(0, chunk.type.data(), chunk.type.size());
        bool fdatStored = false;
        bool fdatHasSequence = false;
        uint32_t fdatSequence = 0;
        // If streaming decode throws while consuming IDAT bytes, finish
        // hashing the chunk first so a bad CRC is reported as the chunk error
        // instead of a misleading decompression diagnostic.
        std::exception_ptr pendingDecodeError;

        if (type_is(chunk.type, "IDAT")) {
            if (!haveHeader) {
                pibp::raise(PIBP_INVALID_PNG, "PNG IDAT before IHDR");
            }
            if (afterIdat) {
                pibp::raise(PIBP_INVALID_PNG, "non-consecutive PNG IDAT chunks");
            }
            sawIdat = true;
            if (!bufferedPibp && !streamDecoder && !bufferedDecode) {
                // acTL must precede IDAT, so image.animated is final here.
                if (bufferedDecodeCandidate && !image.animated) {
                    bufferedDecode = true;
                    compressed.reserve(static_cast<size_t>(
                        std::min<uint64_t>(inputSize,
                                           MAX_COMPRESSED_BYTES)));
                } else {
                    start_stream_decoder();
                }
            }
            if (streamDecoder) {
                if (idatBytes + static_cast<uint64_t>(length)
                    > MAX_COMPRESSED_BYTES) {
                    pibp::raise(PIBP_INVALID_PNG, "PNG compressed data is too large");
                }
                idatBytes += length;
                idatSizes.push_back(length);
                size_t left = length;
                while (left != 0) {
                    const size_t count =
                        std::min<size_t>(left, READ_BUFFER_BYTES);
                    reader.read_exact(readBuffer.get(), count, "IDAT data");
                    crc = crc32_bytes(crc, readBuffer.get(), count);
                    if (!pendingDecodeError) {
                        try {
                            streamDecoder->feed(readBuffer.get(), count);
                        } catch (...) {
                            pendingDecodeError = std::current_exception();
                        }
                    }
                    left -= count;
                }
            } else {
                if (static_cast<uint64_t>(compressed.size()) + length
                    > MAX_COMPRESSED_BYTES) {
                    pibp::raise(PIBP_INVALID_PNG, "PNG compressed data is too large");
                }
                if (bufferedPibp) {
                    idatSizes.push_back(length);
                }
                const size_t start = compressed.size();
                compressed.resize(start + length);
                // Read straight into the destination buffer; a staging copy
                // would only add a full-image memcpy.
                size_t left = length;
                size_t offset = start;
                while (left != 0) {
                    const size_t count = std::min<size_t>(left, 1024ULL * 1024U);
                    reader.read_exact(compressed.data() + offset, count,
                                      "IDAT data");
                    crc = crc32_bytes(crc, compressed.data() + offset, count);
                    offset += count;
                    left -= count;
                }
            }
        } else {
            const bool isFdat = type_is(chunk.type, "fdAT");
            // fdAT carries compressed frame pixels, not ancillary metadata.
            // The assembled frame is bounded by MAX_COMPRESSED_BYTES below,
            // so the per-chunk and aggregate ancillary limits do not apply.
            if (isFdat) {
                if (static_cast<uint64_t>(length) > MAX_COMPRESSED_BYTES) {
                    pibp::raise(PIBP_INVALID_PNG, 
                        "APNG frame data is too large");
                }
                const uint64_t payload =
                    length >= 4 ? static_cast<uint64_t>(length) - 4U : 0U;
                if (animationCompressedBytes + payload
                    > MAX_APNG_COMPRESSED_BYTES) {
                    pibp::raise(PIBP_INVALID_PNG, 
                        "APNG compressed data is too large");
                }
            } else {
                if (length > MAX_ANCILLARY_CHUNK) {
                    pibp::raise(PIBP_INVALID_PNG, "PNG chunk is too large");
                }
                if (ancillaryBytes + static_cast<uint64_t>(length)
                    > MAX_ANCILLARY_BYTES) {
                    pibp::raise(PIBP_INVALID_PNG, 
                        "PNG ancillary data is too large");
                }
                ancillaryBytes += length;
            }
            if (isFdat) {
                if (streamDecoder && framePool
                    && currentFrame != NO_FRAME
                    && currentFrame < frameData.size()) {
                    const size_t payload = length >= 4U
                        ? static_cast<size_t>(length) - 4U : 0U;
                    framePool->wait_for_read_budget(
                        frameData[currentFrame].size(), payload);
                }
                if (length >= 4U) {
                    uint8_t sequenceBytes[4];
                    reader.read_exact(sequenceBytes, sizeof(sequenceBytes),
                                      "chunk data");
                    crc = crc32_bytes(crc, sequenceBytes,
                                      sizeof(sequenceBytes));
                    fdatSequence = load_be32(sequenceBytes);
                    fdatHasSequence = true;
                    const size_t payload =
                        static_cast<size_t>(length) - 4U;
                    const bool appendable = animated && sawIdat
                        && currentFrame != NO_FRAME
                        && currentFrame < frameData.size()
                        && frameData[currentFrame].size()
                            <= MAX_COMPRESSED_BYTES - payload;
                    if (appendable) {
                        RawBuffer& target = frameData[currentFrame];
                        const size_t start = target.size();
                        const size_t needed = start + payload;
                        if (needed > target.capacity()) {
                            const size_t maxCapacity =
                                static_cast<size_t>(MAX_COMPRESSED_BYTES);
                            const size_t grown = std::min(
                                maxCapacity,
                                std::max(needed, target.capacity() * 2U));
                            target.reserve(grown);
                        }
                        target.resize(needed);
                        if (payload != 0) {
                            reader.read_exact(target.data() + start, payload,
                                              "chunk data");
                            crc = crc32_bytes(crc, target.data() + start,
                                              payload);
                        }
                        fdatStored = true;
                    } else {
                        read_discard(payload, crc);
                    }
                } else {
                    read_discard(length, crc);
                }
            } else {
                const bool keepPayload = chunk_needs_payload(chunk.type)
                    || (!is_critical(chunk.type)
                        && should_keep_chunk(options, chunk.type));
                if (keepPayload) {
                    chunk.data.resize(length);
                    if (length != 0) {
                        reader.read_exact(chunk.data.data(), length,
                                          "chunk data");
                    }
                    crc = crc32_bytes(crc, chunk.data.data(),
                                      chunk.data.size());
                } else {
                    // Dropped ancillary payloads and rejected critical/IEND
                    // payloads still need their CRC checked, but no heap copy.
                    read_discard(length, crc);
                }
            }
        }

        uint8_t crcBytes[4];
        reader.read_exact(crcBytes, sizeof(crcBytes), "chunk CRC");
        if (crc != load_be32(crcBytes)) {
            pibp::raise(PIBP_INVALID_PNG, "bad CRC in PNG chunk " + type_string(chunk.type));
        }
        if (pendingDecodeError) {
            std::rethrow_exception(pendingDecodeError);
        }

        if (!haveHeader && !type_is(chunk.type, "IHDR")) {
            pibp::raise(PIBP_INVALID_PNG, "PNG IHDR must be the first chunk");
        }
        if (type_is(chunk.type, "IHDR")) {
            if (haveHeader || sawIdat) {
                pibp::raise(PIBP_INVALID_PNG, "misplaced PNG IHDR");
            }
            if (chunk.data.size() != 13) {
                pibp::raise(PIBP_INVALID_PNG, "invalid PNG IHDR length");
            }
            image.width = load_be32(chunk.data.data());
            image.height = load_be32(chunk.data.data() + 4);
            image.bitDepth = chunk.data[8];
            image.colorType = chunk.data[9];
            image.compression = chunk.data[10];
            image.filterMethod = chunk.data[11];
            image.interlace = chunk.data[12];
            if (image.width == 0 || image.height == 0) {
                pibp::raise(PIBP_INVALID_PNG, "PNG dimensions must be non-zero");
            }
            if (image.width > MAX_IMAGE_DIMENSION
                || image.height > MAX_IMAGE_DIMENSION) {
                pibp::raise(PIBP_INVALID_PNG, "PNG dimensions exceed the supported limit");
            }
            if (!valid_depth(image.colorType, image.bitDepth)) {
                pibp::raise(PIBP_INVALID_PNG, "invalid PNG bit depth for color type");
            }
            if (image.compression != 0 || image.filterMethod != 0) {
                pibp::raise(PIBP_UNSUPPORTED_FEATURE, "unsupported PNG compression or filter method");
            }
            if (image.interlace > 1) {
                pibp::raise(PIBP_UNSUPPORTED_FEATURE, "unsupported PNG interlace method");
            }
            image.channels = channels_for(image.colorType);
            imageBitsPerPixel =
                static_cast<uint64_t>(image.channels) * image.bitDepth;
            const uint64_t rowBits =
                static_cast<uint64_t>(image.width) * imageBitsPerPixel;
            const uint64_t rowBytes = (rowBits + 7U) / 8U;
            if (rowBytes > MAX_RAW_BYTES / image.height) {
                pibp::raise(PIBP_INVALID_PNG, "PNG pixel data is too large");
            }
            if (image.interlace == 1) {
                // Adam7 transmits seven reduced images.  Their total size is
                // close to, but normally slightly larger than, one raster.
                const std::array<PassLayout, 7> passes = adam7_layout(
                    image.width, image.height, image.bitDepth, image.channels);
                filteredSize = 0;
                for (const PassLayout& pass : passes) {
                    if (pass.width == 0 || pass.height == 0) {
                        continue;
                    }
                    filteredSize += static_cast<uint64_t>(pass.height)
                        * (static_cast<uint64_t>(pass.rowBytes) + 1U);
                }
            } else {
                filteredSize =
                    static_cast<uint64_t>(image.height) * (rowBytes + 1U);
            }
            if (filteredSize > MAX_FILTERED_BYTES) {
                pibp::raise(PIBP_INVALID_PNG, "PNG filtered data is too large");
            }
            image.rowBytes = static_cast<size_t>(rowBytes);
            haveHeader = true;
            bufferedPibp = reader.has_pibp(image.height, image.interlace,
                                           &scannedIdatBytes);
            if (bufferedPibp) {
                // piBP is decoded after the whole IDAT stream is read.
                compressed.reserve(static_cast<size_t>(
                    std::min<uint64_t>(scannedIdatBytes,
                                       MAX_COMPRESSED_BYTES)));
            } else {
                const uint64_t rawBytes = static_cast<uint64_t>(image.rowBytes)
                    * image.height;
                // Buffered libdeflate decode gives the whole compressed stream
                // and filtered raster separate full-image passes.  Keep it for
                // genuinely compressed small images; stored or weakly
                // compressed inputs are faster through the streaming decoder.
                // Buffered decoders are chosen at the first IDAT, after any
                // acTL chunk has fixed image.animated; streaming decode is
                // also started there so the frame/thread budget is final.
                if (inputSize * 16U <= rawBytes * 15U
                    && rawBytes + filteredSize + inputSize
                        <= MAX_BUFFERED_DECODE_BYTES) {
                    bufferedDecodeCandidate = true;
                }
            }
        } else if (type_is(chunk.type, "PLTE")) {
            if (!haveHeader || sawIdat || havePalette || haveTrns) {
                pibp::raise(PIBP_INVALID_PNG, "misplaced or duplicate PNG PLTE");
            }
            // Grayscale images must not carry a palette.  Truecolor images may
            // carry an optional suggested palette, which is preserved as-is.
            if (image.colorType == 0 || image.colorType == 4) {
                pibp::raise(PIBP_INVALID_PNG, "PNG PLTE is not allowed for grayscale");
            }
            if (chunk.data.empty() || chunk.data.size() % 3 != 0
                || chunk.data.size() > 256ULL * 3U) {
                pibp::raise(PIBP_INVALID_PNG, "invalid PNG palette");
            }
            paletteEntries = static_cast<uint32_t>(chunk.data.size() / 3);
            if (image.colorType == 3
                && paletteEntries > (1U << image.bitDepth)) {
                pibp::raise(PIBP_INVALID_PNG, "PNG palette exceeds the bit depth");
            }
            havePalette = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "tRNS")) {
            if (!haveHeader || sawIdat || haveTrns) {
                pibp::raise(PIBP_INVALID_PNG, "misplaced or duplicate PNG tRNS");
            }
            switch (image.colorType) {
                case 0:
                case 2:
                    if (!png_valid_trns(image.colorType, image.bitDepth,
                                        chunk.data.data(), chunk.data.size())) {
                        pibp::raise(PIBP_INVALID_PNG, "invalid PNG tRNS");
                    }
                    break;
                case 3:
                    if (!havePalette || chunk.data.empty()
                        || chunk.data.size() > paletteEntries) {
                        pibp::raise(PIBP_INVALID_PNG, "invalid PNG tRNS");
                    }
                    break;
                default:
                    pibp::raise(PIBP_INVALID_PNG, "PNG tRNS is not allowed for this color type");
            }
            haveTrns = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "IDAT")) {
            // The data was streamed directly into `compressed` above.
        } else if (type_is(chunk.type, "piBP")) {
            // The header scan should have selected the buffered path for
            // seekable inputs.  Streaming callbacks decode the IDAT stream
            // incrementally and validate the piBP layout after IDAT instead.
            if (!bufferedPibp && !reader.is_stream()) {
                pibp::raise(PIBP_INVALID_PNG,
                    "misplaced PNG piBP chunk (it must immediately precede IEND)");
            }
            // The private layout chunk is only valid after IDAT and only once.
            if (!sawIdat || sawPibp) {
                pibp::raise(PIBP_INVALID_PNG, "misplaced or duplicate PNG piBP");
            }
            sawPibp = true;
            pibpData = std::move(chunk.data);
        } else if (type_is(chunk.type, "acTL")) {
            if (!haveHeader || sawIdat) {
                pibp::raise(PIBP_INVALID_PNG, "misplaced APNG acTL");
            }
            if (animated || chunk.data.size() != 8) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG acTL");
            }
            const uint32_t frames = load_be32(chunk.data.data());
            if (frames == 0 || frames > MAX_ANIMATION_FRAMES) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG frame count");
            }
            animated = true;
            image.animated = true;
            image.animationFrames = frames;
            image.animationPlays = load_be32(chunk.data.data() + 4);
            image.frames.reserve(frames);
            frameData.reserve(frames);
        } else if (type_is(chunk.type, "fcTL")) {
            if (!animated) {
                pibp::raise(PIBP_INVALID_PNG, "APNG fcTL without acTL");
            }
            if (chunk.data.size() != 26) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG fcTL");
            }
            if (load_be32(chunk.data.data()) != nextSequence++) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG sequence number");
            }
            ++frameControlCount;
            if (frameControlCount > image.animationFrames) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG frame count");
            }
            AnimationFrame frame;
            frame.width = load_be32(chunk.data.data() + 4);
            frame.height = load_be32(chunk.data.data() + 8);
            frame.x = load_be32(chunk.data.data() + 12);
            frame.y = load_be32(chunk.data.data() + 16);
            frame.delayNum = static_cast<uint16_t>(
                (static_cast<unsigned>(chunk.data[20]) << 8U)
                | chunk.data[21]);
            frame.delayDen = static_cast<uint16_t>(
                (static_cast<unsigned>(chunk.data[22]) << 8U)
                | chunk.data[23]);
            frame.disposeOp = chunk.data[24];
            frame.blendOp = chunk.data[25];
            if (frame.disposeOp > 2 || frame.blendOp > 1) {
                pibp::raise(PIBP_INVALID_PNG, 
                    "invalid APNG fcTL dispose or blend operation");
            }
            if (frame.width == 0 || frame.height == 0
                || frame.x > image.width || frame.y > image.height
                || frame.width > image.width - frame.x
                || frame.height > image.height - frame.y) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG frame bounds");
            }
            if (!sawIdat) {
                if (haveDefaultFctl || frame.width != image.width
                    || frame.height != image.height
                    || frame.x != 0 || frame.y != 0) {
                    pibp::raise(PIBP_INVALID_PNG, "invalid APNG default frame");
                }
                haveDefaultFctl = true;
                frame.defaultImage = true;
                image.frames.push_back(std::move(frame));
                frameData.emplace_back();
            } else {
                afterIdat = true;
                if (currentFrame != NO_FRAME && !currentFrameHasData) {
                    pibp::raise(PIBP_INVALID_PNG, "APNG frame has no data");
                }
                if (streamDecoder && currentFrame != NO_FRAME) {
                    submit_pending_frame(currentFrame);
                }
                image.frames.push_back(std::move(frame));
                frameData.emplace_back();
                currentFrame = image.frames.size() - 1;
                currentFrameHasData = false;
            }
        } else if (type_is(chunk.type, "fdAT")) {
            if (!animated) {
                pibp::raise(PIBP_INVALID_PNG, "APNG fdAT without acTL");
            }
            if (!sawIdat || length < 4U || !fdatHasSequence
                || currentFrame == NO_FRAME
                || currentFrame >= frameData.size()) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG fdAT");
            }
            if (fdatSequence != nextSequence++) {
                pibp::raise(PIBP_INVALID_PNG, "invalid APNG sequence number");
            }
            afterIdat = true;
            if (!fdatStored) {
                pibp::raise(PIBP_INVALID_PNG, "APNG frame data is too large");
            }
            const uint64_t payload =
                static_cast<uint64_t>(length) - 4U;
            animationCompressedBytes += payload;
            currentFrameHasData = true;
        } else if (type_is(chunk.type, "IEND")) {
            if (!sawIdat) {
                pibp::raise(PIBP_INVALID_PNG, "PNG has no image data");
            }
            if (length != 0) {
                pibp::raise(PIBP_INVALID_PNG, "invalid PNG IEND");
            }
            if (currentFrame != NO_FRAME && !currentFrameHasData) {
                pibp::raise(PIBP_INVALID_PNG, "APNG frame has no data");
            }
            if (streamDecoder && currentFrame != NO_FRAME) {
                submit_pending_frame(currentFrame);
            }
            sawEnd = true;
            break;
        } else {
            if (is_critical(chunk.type)) {
                pibp::raise(PIBP_UNSUPPORTED_FEATURE, "unsupported critical PNG chunk "
                                         + type_string(chunk.type));
            }
            if (sawIdat) {
                afterIdat = true;
            }
            // PLTE, tRNS, acTL, fcTL, and fdAT are handled above because pibp
            // understands them and must retain them.  Other ancillary chunks
            // follow the selected keep/strip policy.
            if (!should_keep_chunk(options, chunk.type)) {
                continue;
            }
            if (!sawIdat) {
                image.before.push_back(std::move(chunk));
            } else {
                image.after.push_back(std::move(chunk));
            }
        }
    }

    if (!haveHeader || !sawIdat || !sawEnd) {
        pibp::raise(PIBP_INVALID_PNG, "incomplete PNG file");
    }
    reader.check_no_trailing_data();
    if (image.colorType == 3 && !havePalette) {
        pibp::raise(PIBP_INVALID_PNG, "palette PNG without PLTE");
    }
    if (animated && (nextSequence == 0
                     || frameControlCount != image.animationFrames
                     || image.frames.size() != image.animationFrames)) {
        pibp::raise(PIBP_INVALID_PNG, "invalid APNG frame count");
    }
    if (!streamDecoder && compressed.empty()) {
        pibp::raise(PIBP_INVALID_PNG, "PNG has empty IDAT data");
    }
    const size_t filteredBytes = static_cast<size_t>(filteredSize);
    const uint8_t frameInterlace = image.interlace;

    if (streamDecoder) {
        // The IDAT stream was inflated and unfiltered while it was read, and
        // any APNG frames were decoded as soon as their fdAT data ended.
        streamDecoder->finish();
        if (framePool) {
            framePool->finish();
            framePool.reset();
            for (size_t i = 0; i < image.frames.size(); ++i) {
                if (!image.frames[i].defaultImage) {
                    image.frames[i].raw = std::move(decodedFrames[i]);
                }
            }
        }
        image.deinterlaced = image.interlace == 1;
        if (image.deinterlaced) {
            clear_interlaced_padding(image.raw.data(), image.width,
                                     image.height, image.rowBytes,
                                     image.bitDepth, image.channels);
        }
        image.interlace = 0;
        streamDecoder.reset();
        frameData.clear();
        frameData.shrink_to_fit();
        if (sawPibp) {
            if (frameInterlace != 0) {
                pibp::raise(PIBP_UNSUPPORTED_FEATURE,
                    "piBP metadata on an interlaced image is not supported");
            }
            if (pibpData.empty()) {
                pibp::raise(PIBP_INVALID_PNG, "empty piBP metadata");
            }
            PibpInfo info;
            if (!parse_pibp(pibpData, info) || info.entryCount < 2
                || info.total != filteredSize
                || idatSizes.size() != info.entryCount) {
                pibp::raise(PIBP_INVALID_PNG,
                            "invalid or corrupt piBP metadata");
            }
            const size_t stride = image.rowBytes + 1U;
            const uint64_t maxGroup =
                std::max<uint64_t>(info.chunkSize, stride)
                + GROUP_MERGE_SLACK;
            uint64_t rows = 0;
            uint64_t filteredOffset = 0;
            uint64_t compressedOffset = 2;
            for (size_t i = 0; i < info.entryCount; ++i) {
                const uint8_t* entry = info.entries + i * 16U;
                const uint64_t offset = load_be64(entry);
                const uint32_t compressedSize = load_be32(entry + 8);
                const uint32_t uncompressedSize = load_be32(entry + 12);
                uint64_t expectedChunk = compressedSize;
                if (i == 0) {
                    expectedChunk += 2;
                }
                if (i + 1 == info.entryCount) {
                    expectedChunk += 4;
                }
                if (i < idatSizes.size()
                    && idatSizes[i] != expectedChunk) {
                    pibp::raise(PIBP_INVALID_PNG,
                                "invalid or corrupt piBP metadata");
                }
                if (offset != compressedOffset || compressedSize == 0
                    || uncompressedSize == 0
                    || uncompressedSize % stride != 0
                    || uncompressedSize > maxGroup) {
                    pibp::raise(PIBP_INVALID_PNG,
                                "invalid or corrupt piBP metadata");
                }
                const uint64_t groupRows = uncompressedSize / stride;
                if (groupRows > static_cast<uint64_t>(image.height) - rows
                    || filteredOffset + uncompressedSize > filteredSize) {
                    pibp::raise(PIBP_INVALID_PNG,
                                "invalid or corrupt piBP metadata");
                }
                const uint64_t end = offset + compressedSize;
                if (end > idatBytes) {
                    pibp::raise(PIBP_INVALID_PNG,
                                "invalid or corrupt piBP metadata");
                }
                rows += groupRows;
                filteredOffset += uncompressedSize;
                compressedOffset = end;
            }
            if (rows != image.height || filteredOffset != filteredSize
                || compressedOffset + 4 != idatBytes) {
                pibp::raise(PIBP_INVALID_PNG,
                            "invalid or corrupt piBP metadata");
            }
            image.pibpChunks = info.entryCount;
        }
        validate_palette_indices(image, paletteEntries);
        return image;
    }

    if (sawPibp) {
        if (pibpData.empty()) {
            pibp::raise(PIBP_INVALID_PNG, "empty piBP metadata");
        }
        if (image.interlace != 0) {
            pibp::raise(PIBP_UNSUPPORTED_FEATURE, 
                "piBP metadata on an interlaced image is not supported");
        }
        RawBuffer decoded;
        size_t decodedChunks = 0;
        const DecodeChunkedStatus decodeStatus =
            decode_chunked(image, compressed, idatSizes, pibpData,
                           filteredBytes, decodeThreads,
                           decoded, decodedChunks);
        if (decodeStatus == DecodeChunkedStatus::outOfMemory) {
            pibp::raise(PIBP_OUT_OF_MEMORY, "out of memory");
        }
        if (decodeStatus == DecodeChunkedStatus::runtimeError) {
            pibp::raise(PIBP_ERROR, "piBP decode failed");
        }
        if (decodeStatus != DecodeChunkedStatus::ok) {
            pibp::raise(PIBP_INVALID_PNG, "invalid or corrupt piBP metadata");
        }
        image.raw = std::move(decoded);
        image.pibpChunks = decodedChunks;
        animationRawBytes = image.raw.size();
        // The compressed IDAT stream is no longer needed once the default
        // image is decoded; release it before decoding APNG frames.
        compressed.clear();
        compressed.shrink_to_fit();
        if (image.animated) {
            decode_animation_frames(image, frameData, frameInterlace,
                                    animationRawBytes, decodeThreads);
            frameData.clear();
            frameData.shrink_to_fit();
        }
        validate_palette_indices(image, paletteEntries);
        return image;
    }

    // The event loop selects one of the three decode paths above: streaming
    // decode, piBP chunked decode, or buffered one-shot decode.  Only the
    // buffered path reaches here.
    // The header check bounded raw + filtered + input file size, so the
    // complete stream can be inflated with one-shot decompression within the
    // small-image memory budget.  Decode into a filtered buffer and unfilter into
    // a separate raster; separate buffers let the parallel wavefront run
    // without staging an overlapping source.
    const uint8_t bytesPerPixel = static_cast<uint8_t>(
        std::max<size_t>(1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U) / 8U));
    RawBuffer buffer;
    buffer.resize(filteredBytes);
    RawDecompressor decompressor;
    size_t actualIn = 0;
    size_t actualOut = 0;
    const RawDecompressor::ZlibStatus status = decompressor.decompress_zlib(
        compressed.data(), compressed.size(), buffer.data(),
        filteredBytes, actualIn, actualOut);
    if (status == RawDecompressor::ZlibStatus::InsufficientSpace) {
        pibp::raise(PIBP_INVALID_PNG, 
            "PNG image data is larger than IHDR declares");
    }
    if (status != RawDecompressor::ZlibStatus::Ok) {
        pibp::raise(PIBP_INVALID_PNG, "corrupt PNG image data");
    }
    if (actualOut != filteredBytes) {
        pibp::raise(PIBP_INVALID_PNG, "PNG image data size does not match IHDR");
    }
    if (actualIn != compressed.size()) {
        pibp::raise(PIBP_INVALID_PNG, "trailing data after PNG image data");
    }
    compressed.clear();
    compressed.shrink_to_fit();
    const size_t rawBytes = image.rowBytes * static_cast<size_t>(image.height);
    if (image.interlace == 0
        && (decodeThreads <= 1
            || rawBytes < UNFILTER_PARALLEL_MIN_BYTES)) {
        // Small or single-threaded rasters can unfilter in place without
        // staging; the serial kernels move rows forward safely.
        unfilter_rows_parallel(buffer.data(), image.rowBytes, image.height,
                               buffer.data(), bytesPerPixel, nullptr,
                               decodeThreads);
        buffer.resize(rawBytes);
        image.raw = std::move(buffer);
        validate_palette_indices(image, paletteEntries);
        return image;
    }
    RawBuffer output;
    output.resize(rawBytes);
    if (image.interlace != 0 && image.bitDepth < 8) {
        // Adam7 pass scatter ORs sub-byte samples into the shared raster.
        std::memset(output.data(), 0, rawBytes);
    }
    if (image.interlace == 0) {
        output.prefault();
        unfilter_rows_parallel(buffer.data(), image.rowBytes, image.height,
                               output.data(), bytesPerPixel, nullptr,
                               decodeThreads);
    } else {
        const std::array<PassLayout, 7> passes = adam7_layout(
            image.width, image.height, image.bitDepth, image.channels);
        const size_t pixelBytes = static_cast<size_t>(image.channels)
            * image.bitDepth / 8U;
        size_t offset = 0;
        RawBuffer passRaw;
        RawBuffer prevRow;
        for (const PassLayout& pass : passes) {
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            const size_t passStride = pass.rowBytes + 1U;
            const size_t passBytes = static_cast<size_t>(pass.height)
                * passStride;
            const size_t blockRows = std::max<size_t>(1, std::min<size_t>(
                pass.height,
                (UNFILTER_PARALLEL_MIN_BYTES + pass.rowBytes - 1U)
                    / std::max<size_t>(1, pass.rowBytes)));
            uint32_t first = 0;
            while (first < pass.height) {
                const uint32_t rows = static_cast<uint32_t>(std::min<size_t>(
                    blockRows, pass.height - first));
                const size_t blockRawBytes = static_cast<size_t>(rows)
                    * pass.rowBytes;
                passRaw.resize(blockRawBytes);
                if (decodeThreads > 1
                    && blockRawBytes >= UNFILTER_PARALLEL_MIN_BYTES) {
                    passRaw.prefault();
                }
                const uint8_t* prev = first == 0 ? nullptr : prevRow.data();
                unfilter_rows_parallel(
                    buffer.data() + offset
                        + static_cast<size_t>(first) * passStride,
                    pass.rowBytes, rows, passRaw.data(), bytesPerPixel, prev,
                    decodeThreads);
                scatter_pass_rows_raw(
                    passRaw.data(), pass, first, rows, image.bitDepth,
                    pixelBytes, image.rowBytes, output.data());
                if (first + rows < pass.height) {
                    prevRow.resize(pass.rowBytes);
                    std::memcpy(
                        prevRow.data(),
                        passRaw.data() + static_cast<size_t>(rows - 1U)
                            * pass.rowBytes,
                        pass.rowBytes);
                }
                first += rows;
            }
            offset += passBytes;
        }
        clear_interlaced_padding(output.data(), image.width, image.height,
                                 image.rowBytes, image.bitDepth,
                                 image.channels);
        image.deinterlaced = true;
        image.interlace = 0;
    }
    image.raw = std::move(output);
    validate_palette_indices(image, paletteEntries);
    return image;
}

Image
read_png(const fs::path& path, const ReadOptions& options)
{
    initialize_backends();
    FileReader reader(path);
    return read_png_from_reader(reader, options);
}

Image
read_png_memory(const uint8_t* data,
                size_t size,
                const ReadOptions& options)
{
    initialize_backends();
    FileReader reader(data, size);
    return read_png_from_reader(reader, options);
}

Image
read_png_stream(StreamInput& input, const ReadOptions& options)
{
    initialize_backends();
    FileReader reader(input);
    return read_png_from_reader(reader, options);
}

}  // namespace pibp
