#include "png.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include <zlib.h>

namespace pibp
{
namespace
{
constexpr size_t MAX_THREADS = 64;
constexpr size_t MAX_CHUNK = 128U * 1024U * 1024U;
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

struct RowGroup
{
    uint32_t startRow{ 0 };
    uint32_t rows{ 0 };
    size_t filteredSize{ 0 };
};

struct CompressedGroup
{
    std::vector<uint8_t> data;
    uint32_t adler{ 0 };
    size_t uncompressedSize{ 0 };
};

struct PibpEntry
{
    uint64_t offset{ 0 };
    uint32_t compressedSize{ 0 };
    uint32_t uncompressedSize{ 0 };
};

size_t
thread_count(size_t requested)
{
    const size_t hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t value = requested == 0 ? hardware : requested;
    return std::min(MAX_THREADS, std::max<size_t>(1, value));
}

void
write_chunk(FILE* out, const char type[4], const uint8_t* data, size_t size)
{
    if (size > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("PNG chunk is too large");
    }
    uint8_t header[8];
    store_be32(header, static_cast<uint32_t>(size));
    std::memcpy(header + 4, type, 4);
    write_all(out, header, sizeof(header));
    if (size != 0) {
        write_all(out, data, size);
    }
    uint32_t crc = crc32_bytes(0, type, 4);
    crc = crc32_bytes(crc, data, size);
    uint8_t trailer[4];
    store_be32(trailer, crc);
    write_all(out, trailer, sizeof(trailer));
}

void
write_chunk(FILE* out, const char type[4], const std::vector<uint8_t>& data)
{
    write_chunk(out, type, data.data(), data.size());
}

uint8_t
zlib_header(int level)
{
    // CMF: deflate, 32 KiB window.  FLEVEL is advisory; FCHECK makes the
    // two-byte header a multiple of 31.
    const uint8_t cmf = 0x78;
    const uint8_t flevel = level <= 1 ? 0 : (level <= 5 ? 1 : (level == 6 ? 2 : 3));
    uint16_t header = static_cast<uint16_t>(cmf) << 8U;
    header |= static_cast<uint16_t>(flevel) << 6U;
    header |= static_cast<uint16_t>((31U - (header % 31U)) % 31U);
    return static_cast<uint8_t>(header & 0xFFU);
}

size_t
bytes_per_pixel(const Image& image)
{
    return std::max<size_t>(
        1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U) / 8U);
}

uint8_t
paeth(uint8_t a, uint8_t b, uint8_t c)
{
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = p >= static_cast<int>(a) ? p - static_cast<int>(a) : static_cast<int>(a) - p;
    const int pb = p >= static_cast<int>(b) ? p - static_cast<int>(b) : static_cast<int>(b) - p;
    const int pc = p >= static_cast<int>(c) ? p - static_cast<int>(c) : static_cast<int>(c) - p;
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

int
filter_cost(uint8_t filter,
            const uint8_t* row,
            const uint8_t* previous,
            size_t rowBytes,
            size_t bpp)
{
    int cost = 0;
    for (size_t x = 0; x < rowBytes; ++x) {
        const uint8_t left = x >= bpp ? row[x - bpp] : 0;
        const uint8_t up = previous != nullptr ? previous[x] : 0;
        const uint8_t upLeft = (previous != nullptr && x >= bpp)
            ? previous[x - bpp] : 0;
        uint8_t value = row[x];
        switch (filter) {
            case 0:
                break;
            case 1:
                value = static_cast<uint8_t>(row[x] - left);
                break;
            case 2:
                value = static_cast<uint8_t>(row[x] - up);
                break;
            case 3:
                value = static_cast<uint8_t>(row[x]
                    - static_cast<uint8_t>((static_cast<unsigned>(left)
                                            + static_cast<unsigned>(up)) / 2U));
                break;
            case 4:
                value = static_cast<uint8_t>(row[x] - paeth(left, up, upLeft));
                break;
            default:
                throw std::runtime_error("invalid PNG filter");
        }
        // Treat the filtered byte as a signed magnitude, as libpng does.
        cost += value < 128 ? value : 256 - value;
    }
    return cost;
}

uint8_t
choose_filter(const uint8_t* row,
              const uint8_t* previous,
              size_t rowBytes,
              size_t bpp,
              int mode,
              bool boundary)
{
    if (mode >= 0 && mode <= 4 && (!boundary || mode <= 1)) {
        // A fixed None/Sub filter is already independent of the previous row.
        // Fixed Up/Average/Paeth must fall back to None/Sub at chunk starts.
        return static_cast<uint8_t>(mode);
    }
    const uint8_t maxFilter = boundary ? 1 : 4;
    uint8_t best = 0;
    int bestCost = filter_cost(0, row, previous, rowBytes, bpp);
    for (uint8_t filter = 1; filter <= maxFilter; ++filter) {
        if (!boundary && mode >= 0 && mode <= 4 && filter != static_cast<uint8_t>(mode)) {
            continue;
        }
        const int cost = filter_cost(filter, row, previous, rowBytes, bpp);
        if (cost < bestCost) {
            best = filter;
            bestCost = cost;
        }
    }
    return best;
}

void
apply_filter(uint8_t* dst,
             uint8_t filter,
             const uint8_t* row,
             const uint8_t* previous,
             size_t rowBytes,
             size_t bpp)
{
    dst[0] = filter;
    ++dst;
    for (size_t x = 0; x < rowBytes; ++x) {
        const uint8_t left = x >= bpp ? row[x - bpp] : 0;
        const uint8_t up = previous != nullptr ? previous[x] : 0;
        const uint8_t upLeft = (previous != nullptr && x >= bpp)
            ? previous[x - bpp] : 0;
        switch (filter) {
            case 0:
                dst[x] = row[x];
                break;
            case 1:
                dst[x] = static_cast<uint8_t>(row[x] - left);
                break;
            case 2:
                dst[x] = static_cast<uint8_t>(row[x] - up);
                break;
            case 3:
                dst[x] = static_cast<uint8_t>(row[x]
                    - static_cast<uint8_t>((static_cast<unsigned>(left)
                                            + static_cast<unsigned>(up)) / 2U));
                break;
            case 4:
                dst[x] = static_cast<uint8_t>(row[x] - paeth(left, up, upLeft));
                break;
            default:
                throw std::runtime_error("invalid PNG filter");
        }
    }
}

std::vector<RowGroup>
make_groups(const Image& image, size_t chunkSize, size_t cutoff)
{
    const size_t stride = image.rowBytes + 1;
    const uint64_t total = static_cast<uint64_t>(stride) * image.height;
    std::vector<RowGroup> groups;

    if (total <= cutoff) {
        groups.push_back(RowGroup{ 0, image.height, static_cast<size_t>(total) });
        return groups;
    }

    uint32_t row = 0;
    while (row < image.height) {
        size_t bytes = 0;
        uint32_t count = 0;
        while (static_cast<uint64_t>(row) + count < image.height) {
            if (count != 0 && bytes + stride > chunkSize) {
                break;
            }
            bytes += stride;
            ++count;
        }
        if (bytes > MAX_CHUNK) {
            throw std::runtime_error("PNG row group is too large");
        }
        groups.push_back(RowGroup{ row, count, bytes });
        row += count;
    }

    // Avoid a tiny final chunk that pays a sync-flush and IDAT overhead.
    if (groups.size() > 1 && groups.back().filteredSize < 4096) {
        RowGroup& last = groups[groups.size() - 2];
        last.rows += groups.back().rows;
        last.filteredSize += groups.back().filteredSize;
        groups.pop_back();
    }
    return groups;
}

void
compress_one(z_stream& zs,
             const std::vector<uint8_t>& filtered,
             bool last,
             std::vector<uint8_t>& output)
{
    if (filtered.size() > std::numeric_limits<uInt>::max() / 2U) {
        throw std::runtime_error("PNG row group is too large");
    }
    if (deflateReset(&zs) != Z_OK) {
        throw std::runtime_error("deflateReset failed");
    }
    const uLong bound = deflateBound(&zs, static_cast<uLong>(filtered.size()));
    const size_t needed = std::max<size_t>(static_cast<size_t>(bound) + 64U, 64U);
    if (output.size() < needed) {
        output.resize(needed);
    }
    zs.next_in = const_cast<Bytef*>(filtered.data());
    zs.avail_in = static_cast<uInt>(filtered.size());
    zs.next_out = output.data();
    zs.avail_out = static_cast<uInt>(output.size());

    const int flush = last ? Z_FINISH : Z_SYNC_FLUSH;
    for (;;) {
        const int result = deflate(&zs, flush);
        if (result == Z_STREAM_ERROR) {
            throw std::runtime_error("deflate failed");
        }
        if (last) {
            if (result == Z_STREAM_END) {
                break;
            }
        } else if (zs.avail_in == 0 && zs.avail_out > 0) {
            break;
        }
        if (zs.avail_out == 0) {
            const size_t used = output.size();
            const size_t nextSize = used > (std::numeric_limits<size_t>::max() / 2U)
                ? used + (1U << 20) : used * 2U;
            if (nextSize > MAX_CHUNK * 4U) {
                throw std::runtime_error("compressed PNG chunk is too large");
            }
            output.resize(nextSize);
            zs.next_out = output.data() + used;
            zs.avail_out = static_cast<uInt>(output.size() - used);
        }
    }
    output.resize(output.size() - zs.avail_out);
}

const char*
filter_name(int mode)
{
    switch (mode) {
        case 0: return "none";
        case 1: return "sub";
        case 2: return "up";
        case 3: return "average";
        case 4: return "paeth";
        case 5: return "adaptive";
        default: return "auto";
    }
}

// Pick a filter strategy by compressing a representative sample of rows with
// each candidate.  A full six-way trial would be too expensive on large
// images; the sample includes chunk boundaries and rows spread across the
// image, and the candidates run in parallel.
int
select_filter(const Image& image,
              const std::vector<RowGroup>& groups,
              int level,
              size_t threads)
{
    size_t total = 0;
    for (const RowGroup& group : groups) {
        total += group.filteredSize;
    }
    if (total < 64U * 1024U || image.height == 0) {
        return 1;
    }

    const size_t stride = image.rowBytes + 1;
    size_t sampleTarget = std::min<size_t>(
        256U * 1024U, std::max<size_t>(64U * 1024U, total / 16U));
    if (threads <= 1) {
        sampleTarget = std::min<size_t>(sampleTarget, 64U * 1024U);
    }
    size_t rowCount = std::max<size_t>(8, sampleTarget / stride);
    rowCount = std::min<size_t>(64, rowCount);
    rowCount = std::min<size_t>(rowCount, image.height);

    std::vector<uint32_t> starts;
    starts.reserve(groups.size());
    for (const RowGroup& group : groups) {
        starts.push_back(group.startRow);
    }

    // Mix one boundary row from many chunks with a few contiguous blocks.
    // The spread catches content that varies down the image; the contiguous
    // blocks preserve the local matches that DEFLATE sees.
    std::vector<uint32_t> rows;
    rows.reserve(rowCount + 2);
    const size_t spread = std::min<size_t>(
        groups.size(), std::min<size_t>(rowCount, std::max<size_t>(4, rowCount / 2)));
    for (size_t i = 0; i < spread; ++i) {
        const size_t groupIndex = spread == 1
            ? 0
            : (i * (groups.size() - 1)) / (spread - 1);
        rows.push_back(groups[groupIndex].startRow);
    }

    const size_t blockBudget = rowCount > spread ? rowCount - spread : 0;
    if (blockBudget != 0) {
        const size_t bands = std::min<size_t>(4, groups.size());
        const size_t rowsPerBand = std::max<size_t>(1, blockBudget / (bands * 2));
        for (size_t band = 0; band < bands; ++band) {
            const size_t groupIndex = bands == 1
                ? 0
                : (band * (groups.size() - 1)) / (bands - 1);
            const RowGroup& group = groups[groupIndex];
            const size_t first = std::min(rowsPerBand, static_cast<size_t>(group.rows));
            for (size_t r = 0; r < first; ++r) {
                rows.push_back(group.startRow + static_cast<uint32_t>(r));
            }
            const size_t remaining = group.rows - first;
            if (remaining != 0) {
                const size_t middle = group.startRow + group.rows / 2;
                const size_t take = std::min(rowsPerBand, remaining);
                for (size_t r = 0; r < take; ++r) {
                    rows.push_back(static_cast<uint32_t>(middle + r));
                }
            }
        }
    }
    rows.push_back(image.height - 1);
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());

    const size_t bpp = bytes_per_pixel(image);
    std::vector<size_t> sizes(6, std::numeric_limits<size_t>::max());

    auto evaluate = [&](int candidate) {
        try {
            std::vector<uint8_t> filtered(rows.size() * stride);
            for (size_t i = 0; i < rows.size(); ++i) {
                const uint32_t y = rows[i];
                const uint8_t* row = image.raw.data()
                    + static_cast<size_t>(y) * image.rowBytes;
                const uint8_t* previous = y == 0 ? nullptr : row - image.rowBytes;
                const bool boundary = std::binary_search(
                    starts.begin(), starts.end(), y);
                const uint8_t filter = choose_filter(
                    row, previous, image.rowBytes, bpp, candidate, boundary);
                apply_filter(filtered.data() + i * stride, filter, row,
                             previous, image.rowBytes, bpp);
            }
            z_stream zs{};
            if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                             Z_DEFAULT_STRATEGY) != Z_OK) {
                throw std::runtime_error("deflateInit2 failed");
            }
            std::vector<uint8_t> compressed;
            try {
                compress_one(zs, filtered, true, compressed);
            } catch (...) {
                deflateEnd(&zs);
                throw;
            }
            deflateEnd(&zs);
            sizes[candidate] = compressed.size();
        } catch (...) {
            // A failed candidate is simply not considered.
        }
    };

    const size_t workers = std::min<size_t>(6, std::max<size_t>(1, threads));
    if (workers == 1) {
        for (int candidate = 0; candidate < 6; ++candidate) {
            evaluate(candidate);
        }
    } else {
        std::vector<std::thread> pool;
        pool.reserve(6);
        for (int candidate = 0; candidate < 6; ++candidate) {
            pool.emplace_back(evaluate, candidate);
        }
        for (std::thread& thread : pool) {
            thread.join();
        }
    }

    int best = -1;
    for (int candidate = 0; candidate < 6; ++candidate) {
        if (sizes[candidate] != std::numeric_limits<size_t>::max()
            && (best < 0 || sizes[candidate] < sizes[best])) {
            best = candidate;
        }
    }
    return best < 0 ? 1 : best;
}

void
compress_group(const Image& image,
               const RowGroup& group,
               int filterMode,
               bool last,
               z_stream& zs,
               CompressedGroup& result)
{
    const size_t bpp = bytes_per_pixel(image);
    const size_t stride = image.rowBytes + 1;
    std::vector<uint8_t> filtered(group.filteredSize);
    for (uint32_t r = 0; r < group.rows; ++r) {
        const uint32_t y = group.startRow + r;
        const uint8_t* row = image.raw.data() + static_cast<size_t>(y) * image.rowBytes;
        const uint8_t* previous = r == 0
            ? nullptr : row - image.rowBytes;
        const bool boundary = r == 0;
        const uint8_t filter = choose_filter(
            row, previous, image.rowBytes, bpp, filterMode, boundary);
        apply_filter(filtered.data() + static_cast<size_t>(r) * stride,
                     filter, row, previous, image.rowBytes, bpp);
    }
    uLong adler = adler32(0L, Z_NULL, 0);
    adler = adler32(adler, filtered.data(), static_cast<uInt>(filtered.size()));
    result.adler = static_cast<uint32_t>(adler);
    result.uncompressedSize = filtered.size();
    compress_one(zs, filtered, last, result.data);
}

std::vector<CompressedGroup>
compress_batch(const Image& image,
               const std::vector<RowGroup>& groups,
               size_t begin,
               size_t count,
               size_t totalGroups,
               int level,
               int filterMode,
               size_t threads)
{
    std::vector<CompressedGroup> results(count);
    const size_t workers = std::min(threads, count);
    std::atomic<bool> failed{ false };
    std::mutex errorMutex;
    std::exception_ptr error;

    auto worker = [&](size_t index) {
        z_stream zs{};
        if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (!error) {
                error = std::make_exception_ptr(std::runtime_error("deflateInit2 failed"));
            }
            failed = true;
            return;
        }
        for (size_t i = index; i < count && !failed; i += workers) {
            try {
                compress_group(image, groups[begin + i], filterMode,
                               begin + i + 1 == totalGroups, zs, results[i]);
            } catch (...) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (!error) {
                    error = std::current_exception();
                }
                failed = true;
            }
        }
        deflateEnd(&zs);
    };

    std::vector<std::thread> pool;
    pool.reserve(workers);
    try {
        for (size_t i = 0; i < workers; ++i) {
            pool.emplace_back(worker, i);
        }
    } catch (...) {
        failed = true;
        for (auto& thread : pool) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        throw;
    }
    for (auto& thread : pool) {
        thread.join();
    }
    if (error) {
        std::rethrow_exception(error);
    }
    return results;
}

void
write_ihdr(FILE* out, const Image& image)
{
    uint8_t data[13];
    store_be32(data, image.width);
    store_be32(data + 4, image.height);
    data[8] = image.bitDepth;
    data[9] = image.colorType;
    data[10] = image.compression;
    data[11] = image.filterMethod;
    data[12] = image.interlace;
    write_chunk(out, "IHDR", data, sizeof(data));
}

std::vector<uint8_t>
build_pibp(const std::vector<PibpEntry>& entries,
           size_t chunkSize,
           size_t totalUncompressed)
{
    const size_t headerSize = 24;
    std::vector<uint8_t> data(headerSize + entries.size() * 16);
    uint8_t* p = data.data();
    p[0] = 1;  // version
    p[1] = 0x07;  // independent chunks, constrained boundary filters, IDAT-aligned
    p[2] = 0;
    p[3] = 0;
    store_be32(p + 4, static_cast<uint32_t>(chunkSize));
    store_be32(p + 8, static_cast<uint32_t>(entries.size()));
    store_be64(p + 12, totalUncompressed);
    p[20] = 2;  // zlib header size
    p[21] = 4;  // zlib Adler-32 trailer size
    p[22] = 0;
    p[23] = 0;
    p += headerSize;
    for (const PibpEntry& entry : entries) {
        store_be64(p, entry.offset);
        store_be32(p + 8, entry.compressedSize);
        store_be32(p + 12, entry.uncompressedSize);
        p += 16;
    }
    return data;
}

}  // namespace

EncodeStats
write_png(const fs::path& path, const Image& image, const EncodeOptions& options)
{
    const size_t chunkSize = std::min(MAX_CHUNK,
        std::max<size_t>(4096, options.chunkSize == 0 ? MAX_CHUNK : options.chunkSize));
    const size_t cutoff = std::min(MAX_CHUNK, options.cutoff);
    const std::vector<RowGroup> groups = make_groups(image, chunkSize, cutoff);
    const size_t totalGroups = groups.size();
    const size_t poolThreads = thread_count(options.threads);
    const size_t threads = totalGroups == 1 ? 1 : poolThreads;
    const int level = std::max(0, std::min(9, options.level));
    int filterMode = options.filter;
    if (filterMode == 6) {
        filterMode = select_filter(image, groups, level, poolThreads);
        if (options.verbose) {
            std::fprintf(stderr, "filter: %s\n", filter_name(filterMode));
        }
    }

    const fs::path temp = fs::path(path.string() + ".tmp");
    FILE* out = std::fopen(temp.string().c_str(), "wb");
    if (out == nullptr) {
        throw std::runtime_error("cannot create '" + temp.string() + "': "
                                 + std::strerror(errno));
    }

    EncodeStats stats;
    stats.inputBytes = image.raw.size();
    stats.chunks = totalGroups;
    try {
        write_all(out, PNG_SIGNATURE.data(), PNG_SIGNATURE.size());
        write_ihdr(out, image);
        for (const Chunk& chunk : image.before) {
            write_chunk(out, chunk.type.data(), chunk.data);
        }

        const uint8_t header = zlib_header(level);
        uLong adler = adler32(0L, Z_NULL, 0);
        uint64_t idatOffset = 0;
        uint64_t totalUncompressed = 0;
        std::vector<PibpEntry> pibp;
        pibp.reserve(totalGroups);

        auto emit = [&](size_t index, const CompressedGroup& result) {
            adler = adler32_combine(adler, static_cast<uLong>(result.adler),
                                    static_cast<z_off_t>(result.uncompressedSize));
            totalUncompressed += result.uncompressedSize;
            std::vector<uint8_t> payload;
            payload.reserve(result.data.size() + 6);
            if (index == 0) {
                payload.push_back(0x78);
                payload.push_back(header);
            }
            payload.insert(payload.end(), result.data.begin(), result.data.end());
            if (index + 1 == totalGroups) {
                uint8_t trailer[4];
                store_be32(trailer, static_cast<uint32_t>(adler));
                payload.insert(payload.end(), trailer, trailer + 4);
            }
            const uint64_t deflateOffset = idatOffset + (index == 0 ? 2U : 0U);
            pibp.push_back(PibpEntry{ deflateOffset,
                                      static_cast<uint32_t>(result.data.size()),
                                      static_cast<uint32_t>(result.uncompressedSize) });
            write_chunk(out, "IDAT", payload);
            idatOffset += payload.size();
        };

        if (totalGroups == 1) {
            // Small images skip the thread pool entirely.
            CompressedGroup result;
            z_stream zs{};
            if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                             Z_DEFAULT_STRATEGY) != Z_OK) {
                throw std::runtime_error("deflateInit2 failed");
            }
            try {
                compress_group(image, groups[0], filterMode, true, zs, result);
            } catch (...) {
                deflateEnd(&zs);
                throw;
            }
            deflateEnd(&zs);
            emit(0, result);
        } else {
            const size_t batchSize = std::max<size_t>(1, threads * 2);
            for (size_t begin = 0; begin < totalGroups; begin += batchSize) {
                const size_t count = std::min(batchSize, totalGroups - begin);
                const std::vector<CompressedGroup> compressed = compress_batch(
                    image, groups, begin, count, totalGroups, level,
                    filterMode, threads);
                for (size_t i = 0; i < count; ++i) {
                    emit(begin + i, compressed[i]);
                }
            }
        }

        // Keep animation chunks and other trailing ancillary data in place.
        // piBP goes last so it never interrupts an fcTL/fdAT group.
        for (const Chunk& chunk : image.after) {
            write_chunk(out, chunk.type.data(), chunk.data);
        }
        if (totalGroups > 1) {
            const std::vector<uint8_t> data =
                build_pibp(pibp, chunkSize,
                           static_cast<size_t>(totalUncompressed));
            write_chunk(out, "piBP", data);
        }
        write_chunk(out, "IEND", nullptr, 0);
        if (std::fflush(out) != 0) {
            throw std::runtime_error("cannot flush output");
        }
        if (std::fclose(out) != 0) {
            out = nullptr;
            throw std::runtime_error("cannot close output");
        }
        out = nullptr;

        std::error_code renameError;
        fs::rename(temp, path, renameError);
        if (renameError) {
            // Windows does not replace an existing destination with rename().
            std::error_code existsError;
            if (fs::exists(path, existsError)) {
                std::error_code removeError;
                fs::remove(path, removeError);
                if (!removeError) {
                    fs::rename(temp, path, renameError);
                }
            }
            if (renameError) {
                throw std::runtime_error("cannot replace '" + path.string()
                                         + "': " + renameError.message());
            }
        }

        std::error_code sizeError;
        stats.outputBytes = static_cast<size_t>(fs::file_size(path, sizeError));
        if (sizeError) {
            stats.outputBytes = 0;
        }
        stats.compressedBytes = static_cast<size_t>(idatOffset);
        if (options.verbose) {
            if (image.deinterlaced) {
                std::fprintf(stderr, "interlace: Adam7 input de-interlaced\n");
            }
            if (image.animated) {
                std::fprintf(stderr, "apng: %u animation frame%s preserved\n",
                             image.animationFrames,
                             image.animationFrames == 1 ? "" : "s");
            }
            std::fprintf(stderr,
                         "%s: %ux%u, %zu chunk%s, %s -> %s (%.3fx)\n",
                         path.string().c_str(), image.width, image.height,
                         totalGroups, totalGroups == 1 ? "" : "s",
                         format_size(image.raw.size()).c_str(),
                         format_size(stats.outputBytes).c_str(),
                         stats.outputBytes == 0 ? 0.0
                             : static_cast<double>(image.raw.size()) / stats.outputBytes);
        }
    } catch (...) {
        if (out != nullptr) {
            std::fclose(out);
        }
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw;
    }
    return stats;
}

}  // namespace pibp
