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

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <zlib.h>

#ifndef _WIN32
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#endif

namespace pibp
{
namespace
{
constexpr size_t MAX_CHUNK = MAX_BLOCK_BYTES;
std::atomic<uint64_t> TEMP_COUNTER{ 0 };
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

constexpr int FILTER_NONE = 0;
constexpr int FILTER_SUB = 1;
constexpr int FILTER_UP = 2;
constexpr int FILTER_AVERAGE = 3;
constexpr int FILTER_PAETH = 4;
constexpr int FILTER_MIN_SUM = 5;
constexpr int FILTER_AUTO = 6;
constexpr int FILTER_ENTROPY = 7;
constexpr int FILTER_BIGRAMS = 8;
constexpr int FILTER_BIGENT = 9;
constexpr int FILTER_BRUTE = 10;

// oxipng's Brute strategy: each row is scored by compressing it together with
// a few previous lines.  Level 1 is the useful range for that trial.
constexpr int BRUTE_LINES = 3;
constexpr int BRUTE_LEVEL = 1;

uint64_t
absolute_byte(uint8_t value)
{
    return value < 128 ? value : 256U - value;
}

// Evaluate all five filters in one pass and return the one with the smallest
// sum of absolute signed differences (libpng's MSAD heuristic).
uint8_t
choose_min_sum_filter(const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp,
                      uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    for (size_t x = 0; x < rowBytes; ++x) {
        const uint8_t left = x >= bpp ? row[x - bpp] : 0;
        const uint8_t up = previous != nullptr ? previous[x] : 0;
        costs[0] += absolute_byte(row[x]);
        costs[1] += absolute_byte(static_cast<uint8_t>(row[x] - left));
        if (maxFilter >= 2) {
            costs[2] += absolute_byte(static_cast<uint8_t>(row[x] - up));
            const uint8_t average = static_cast<uint8_t>(
                (static_cast<unsigned>(left) + static_cast<unsigned>(up)) / 2U);
            costs[3] += absolute_byte(static_cast<uint8_t>(row[x] - average));
        }
        if (maxFilter >= 4) {
            const uint8_t upLeft = (previous != nullptr && x >= bpp)
                ? previous[x - bpp] : 0;
            costs[4] += absolute_byte(
                static_cast<uint8_t>(row[x] - paeth(left, up, upLeft)));
        }
    }
    uint8_t best = 0;
    for (uint8_t filter = 1; filter <= maxFilter; ++filter) {
        if (costs[filter] < costs[best]) {
            best = filter;
        }
    }
    return best;
}

// Integer approximation of i * log2(i), as used by oxipng's entropy
// heuristics.  Higher values mean a more concentrated histogram.
uint32_t
ilog2i(uint32_t value)
{
    if (value == 0) {
        return 0;
    }
    uint32_t log = 0;
    for (uint32_t remaining = value; remaining > 1; remaining >>= 1) {
        ++log;
    }
    return value * log + ((value - (1U << log)) << 1);
}

struct FilterScratch
{
    explicit FilterScratch(size_t lineSize_)
        : lineSize(lineSize_),
          line(lineSize_),
          seen(1U << 16, 0),
          counts(1U << 16, 0)
    {
    }

    size_t lineSize;
    std::vector<uint8_t> line;
    std::vector<uint32_t> seen;
    std::vector<uint32_t> counts;
    std::vector<uint16_t> touched;
    uint32_t generation{ 0 };

    uint32_t next_generation()
    {
        if (++generation == 0) {
            std::fill(seen.begin(), seen.end(), 0);
            generation = 1;
        }
        return generation;
    }
};

uint64_t
histogram_score(const std::array<uint32_t, 256>& histogram)
{
    uint64_t score = 0;
    for (uint32_t count : histogram) {
        if (count != 0) {
            score += ilog2i(count);
        }
    }
    return score;
}

uint64_t
score_bigrams(const uint8_t* data, size_t size, FilterScratch& scratch)
{
    const uint32_t generation = scratch.next_generation();
    uint64_t count = 0;
    for (size_t i = 1; i < size; ++i) {
        const uint16_t pair = static_cast<uint16_t>(
            (static_cast<unsigned>(data[i - 1]) << 8U) | data[i]);
        if (scratch.seen[pair] != generation) {
            scratch.seen[pair] = generation;
            ++count;
        }
    }
    return count;
}

uint64_t
score_bigent(const uint8_t* data, size_t size, FilterScratch& scratch)
{
    const uint32_t generation = scratch.next_generation();
    scratch.touched.clear();
    for (size_t i = 1; i < size; ++i) {
        const uint16_t pair = static_cast<uint16_t>(
            (static_cast<unsigned>(data[i - 1]) << 8U) | data[i]);
        if (scratch.seen[pair] != generation) {
            scratch.seen[pair] = generation;
            scratch.counts[pair] = 0;
            scratch.touched.push_back(pair);
        }
        ++scratch.counts[pair];
    }
    uint64_t score = 0;
    for (uint16_t pair : scratch.touched) {
        score += ilog2i(scratch.counts[pair]);
    }
    return score;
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
    switch (filter) {
        case 0:
            std::memcpy(dst, row, rowBytes);
            break;
        case 1:
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= bpp ? row[x - bpp] : 0;
                dst[x] = static_cast<uint8_t>(row[x] - left);
            }
            break;
        case 2:
            if (previous == nullptr) {
                std::memcpy(dst, row, rowBytes);
                break;
            }
            for (size_t x = 0; x < rowBytes; ++x) {
                dst[x] = static_cast<uint8_t>(row[x] - previous[x]);
            }
            break;
        case 3:
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= bpp ? row[x - bpp] : 0;
                const uint8_t up = previous != nullptr ? previous[x] : 0;
                dst[x] = static_cast<uint8_t>(row[x]
                    - static_cast<uint8_t>((static_cast<unsigned>(left)
                                            + static_cast<unsigned>(up)) / 2U));
            }
            break;
        case 4:
            if (previous == nullptr) {
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= bpp ? row[x - bpp] : 0;
                    dst[x] = static_cast<uint8_t>(row[x] - left);
                }
                break;
            }
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= bpp ? row[x - bpp] : 0;
                const uint8_t up = previous[x];
                const uint8_t upLeft = x >= bpp ? previous[x - bpp] : 0;
                dst[x] = static_cast<uint8_t>(row[x] - paeth(left, up, upLeft));
            }
            break;
        default:
            throw std::runtime_error("invalid PNG filter");
    }
}

uint8_t
choose_entropy_filter(const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp,
                      uint8_t maxFilter)
{
    std::array<std::array<uint32_t, 256>, 5> histograms{};
    for (size_t x = 0; x < rowBytes; ++x) {
        const uint8_t left = x >= bpp ? row[x - bpp] : 0;
        const uint8_t up = previous != nullptr ? previous[x] : 0;
        ++histograms[0][row[x]];
        ++histograms[1][static_cast<uint8_t>(row[x] - left)];
        if (maxFilter >= 2) {
            ++histograms[2][static_cast<uint8_t>(row[x] - up)];
            const uint8_t average = static_cast<uint8_t>(
                (static_cast<unsigned>(left) + static_cast<unsigned>(up)) / 2U);
            ++histograms[3][static_cast<uint8_t>(row[x] - average)];
        }
        if (maxFilter >= 4) {
            const uint8_t upLeft = (previous != nullptr && x >= bpp)
                ? previous[x - bpp] : 0;
            ++histograms[4][static_cast<uint8_t>(
                row[x] - paeth(left, up, upLeft))];
        }
    }
    uint8_t best = 0;
    uint64_t bestScore = histogram_score(histograms[0]);
    for (uint8_t filter = 1; filter <= maxFilter; ++filter) {
        const uint64_t score = histogram_score(histograms[filter]);
        if (score > bestScore) {
            best = filter;
            bestScore = score;
        }
    }
    return best;
}

uint8_t
choose_bigram_filter(const uint8_t* row,
                     const uint8_t* previous,
                     size_t rowBytes,
                     size_t bpp,
                     uint8_t maxFilter,
                     int mode,
                     FilterScratch& scratch)
{
    const bool lowerIsBetter = mode == FILTER_BIGRAMS;
    uint8_t best = 0;
    uint64_t bestScore = 0;
    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        const uint64_t score = lowerIsBetter
            ? score_bigrams(scratch.line.data(), scratch.lineSize, scratch)
            : score_bigent(scratch.line.data(), scratch.lineSize, scratch);
        if (filter == 0 || (lowerIsBetter ? score < bestScore : score > bestScore)) {
            best = filter;
            bestScore = score;
        }
    }
    return best;
}

uint8_t
choose_filter(const uint8_t* row,
              const uint8_t* previous,
              size_t rowBytes,
              size_t bpp,
              int mode,
              bool boundary,
              FilterScratch* scratch)
{
    if (mode >= 0 && mode <= 4 && (!boundary || mode <= 1)) {
        // A fixed None/Sub filter is already independent of the previous row.
        // Fixed Up/Average/Paeth must fall back to None/Sub at chunk starts.
        return static_cast<uint8_t>(mode);
    }
    const uint8_t maxFilter = boundary ? 1 : 4;
    if (mode == FILTER_MIN_SUM || (mode >= 0 && mode <= 4)) {
        return choose_min_sum_filter(row, previous, rowBytes, bpp, maxFilter);
    }
    if (mode == FILTER_ENTROPY) {
        return choose_entropy_filter(row, previous, rowBytes, bpp, maxFilter);
    }
    if (mode == FILTER_BIGRAMS || mode == FILTER_BIGENT) {
        if (scratch == nullptr) {
            throw std::runtime_error("missing PNG filter scratch buffer");
        }
        return choose_bigram_filter(row, previous, rowBytes, bpp, maxFilter,
                                    mode, *scratch);
    }
    throw std::runtime_error("invalid PNG filter strategy");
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
        case 6: return "auto";
        case 7: return "entropy";
        case 8: return "bigrams";
        case 9: return "bigent";
        case 10: return "brute";
        default: return "unknown";
    }
}

size_t
compressed_size(const std::vector<uint8_t>& data, int level)
{
    z_stream zs{};
    if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }
    std::vector<uint8_t> output;
    try {
        compress_one(zs, data, true, output);
    } catch (...) {
        deflateEnd(&zs);
        throw;
    }
    deflateEnd(&zs);
    return output.size();
}

// Pick a filter strategy by compressing a representative sample of rows with
// each candidate.  A full trial would be too expensive on large images; the
// sample mixes chunk boundaries with contiguous blocks, and the candidates run
// in parallel.  Larger images cap the sample level so filter selection does
// not dominate encoding time, especially at -l 9.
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
        return FILTER_SUB;
    }

    static constexpr std::array<int, 6> CANDIDATES{
        FILTER_NONE, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH,
        FILTER_MIN_SUM
    };
    constexpr size_t SAMPLE_MAX = 256U * 1024U;
    constexpr size_t SAMPLE_MIN = 64U * 1024U;

    const size_t stride = image.rowBytes + 1;
    if (stride > SAMPLE_MAX) {
        // A single row is already larger than the whole search budget.
        return FILTER_SUB;
    }
    size_t sampleTarget = std::min<size_t>(
        SAMPLE_MAX, std::max<size_t>(SAMPLE_MIN, total / 16U));
    if (threads <= 1) {
        sampleTarget = std::min<size_t>(sampleTarget, SAMPLE_MIN);
    }
    size_t rowCount = sampleTarget / stride;
    if (rowCount == 0) {
        rowCount = 1;
    }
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

    // Never let the sampling helpers exceed the byte budget, even when a row
    // is close to the per-row cap.
    const size_t maxSampleRows = std::max<size_t>(1, SAMPLE_MAX / stride);
    if (rows.size() > maxSampleRows) {
        std::vector<uint32_t> limited;
        limited.reserve(maxSampleRows);
        for (size_t i = 0; i < maxSampleRows; ++i) {
            limited.push_back(rows[(i * rows.size()) / maxSampleRows]);
        }
        rows.swap(limited);
    }

    const size_t bpp = bytes_per_pixel(image);
    int sampleLevel = std::min(level, 6);
    if (total > 64U * 1024U * 1024U) {
        sampleLevel = std::min(sampleLevel, 4);
    } else if (total > 16U * 1024U * 1024U) {
        sampleLevel = std::min(sampleLevel, 5);
    }
    std::vector<size_t> sizes(CANDIDATES.size(),
                              std::numeric_limits<size_t>::max());

    auto evaluate = [&](size_t candidateIndex) {
        const int candidate = CANDIDATES[candidateIndex];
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
                    row, previous, image.rowBytes, bpp, candidate, boundary,
                    nullptr);
                apply_filter(filtered.data() + i * stride, filter, row,
                             previous, image.rowBytes, bpp);
            }
            sizes[candidateIndex] = compressed_size(filtered, sampleLevel);
        } catch (...) {
            // A failed candidate is simply not considered.
        }
    };

    const size_t workers = std::min<size_t>(
        CANDIDATES.size(), std::max<size_t>(1, threads));
    if (workers == 1) {
        for (size_t i = 0; i < CANDIDATES.size(); ++i) {
            evaluate(i);
        }
    } else {
        std::vector<std::thread> pool;
        pool.reserve(workers);
        try {
            for (size_t i = 0; i < workers; ++i) {
                pool.emplace_back([&, i]() {
                    for (size_t candidate = i; candidate < CANDIDATES.size();
                         candidate += workers) {
                        evaluate(candidate);
                    }
                });
            }
        } catch (...) {
            for (std::thread& thread : pool) {
                if (thread.joinable()) {
                    thread.join();
                }
            }
            throw;
        }
        for (std::thread& thread : pool) {
            thread.join();
        }
    }

    size_t best = 0;
    for (size_t i = 1; i < CANDIDATES.size(); ++i) {
        if (sizes[i] < sizes[best]) {
            best = i;
        }
    }
    if (sizes[best] == std::numeric_limits<size_t>::max()) {
        return FILTER_SUB;
    }
    return CANDIDATES[best];
}

void
filter_group_brute(const Image& image,
                   const RowGroup& group,
                   std::vector<uint8_t>& filtered)
{
    const size_t bpp = bytes_per_pixel(image);
    const size_t stride = image.rowBytes + 1;
    const size_t contextLimit = static_cast<size_t>(BRUTE_LINES - 1) * stride;
    std::vector<uint8_t> chosen;
    chosen.reserve(group.filteredSize);
    std::vector<uint8_t> line(stride);
    std::vector<uint8_t> bestLine(stride);
    std::vector<uint8_t> context;
    context.reserve(contextLimit + stride);

    z_stream zs{};
    if (deflateInit2(&zs, BRUTE_LEVEL, Z_DEFLATED, -15, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }
    std::vector<uint8_t> compressed;
    try {
        for (uint32_t r = 0; r < group.rows; ++r) {
            const uint32_t y = group.startRow + r;
            const uint8_t* row = image.raw.data()
                + static_cast<size_t>(y) * image.rowBytes;
            const uint8_t* previous = r == 0 ? nullptr : row - image.rowBytes;
            const uint8_t maxFilter = r == 0 ? 1 : 4;
            size_t bestSize = std::numeric_limits<size_t>::max();
            for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
                apply_filter(line.data(), filter, row, previous,
                             image.rowBytes, bpp);
                // Include a few previously chosen lines so DEFLATE can see
                // the same context it will see in the final stream.
                const size_t tail = std::min(chosen.size(), contextLimit);
                context.clear();
                context.insert(
                    context.end(),
                    chosen.end() - static_cast<std::ptrdiff_t>(tail),
                    chosen.end());
                context.insert(context.end(), line.begin(), line.end());
                compress_one(zs, context, true, compressed);
                if (compressed.size() < bestSize) {
                    bestSize = compressed.size();
                    bestLine = line;
                }
            }
            chosen.insert(chosen.end(), bestLine.begin(), bestLine.end());
        }
    } catch (...) {
        deflateEnd(&zs);
        throw;
    }
    deflateEnd(&zs);
    filtered = std::move(chosen);
}

void
filter_group(const Image& image,
             const RowGroup& group,
             int filterMode,
             std::vector<uint8_t>& filtered)
{
    filtered.resize(group.filteredSize);
    const size_t bpp = bytes_per_pixel(image);
    const size_t stride = image.rowBytes + 1;
    if (filterMode == FILTER_BRUTE) {
        // Reusing several full rows as compression context is not worthwhile
        // for extremely wide images and would need a large scratch buffer.
        if (stride <= 16U * 1024U * 1024U) {
            filter_group_brute(image, group, filtered);
            return;
        }
        filterMode = FILTER_MIN_SUM;
    }

    auto filter_rows = [&](FilterScratch* scratch) {
        for (uint32_t r = 0; r < group.rows; ++r) {
            const uint32_t y = group.startRow + r;
            const uint8_t* row = image.raw.data()
                + static_cast<size_t>(y) * image.rowBytes;
            const uint8_t* previous = r == 0 ? nullptr : row - image.rowBytes;
            const uint8_t filter = choose_filter(
                row, previous, image.rowBytes, bpp, filterMode, r == 0,
                scratch);
            apply_filter(filtered.data() + static_cast<size_t>(r) * stride,
                         filter, row, previous, image.rowBytes, bpp);
        }
    };

    if (filterMode == FILTER_BIGRAMS || filterMode == FILTER_BIGENT) {
        FilterScratch scratch(stride);
        filter_rows(&scratch);
    } else {
        filter_rows(nullptr);
    }
}

void
compress_group(const Image& image,
               const RowGroup& group,
               int filterMode,
               bool last,
               z_stream& zs,
               CompressedGroup& result)
{
    std::vector<uint8_t> filtered;
    filter_group(image, group, filterMode, filtered);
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

FILE*
create_temp_file(const fs::path& path, fs::path& tempPath)
{
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(::getpid());
#endif
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const uint64_t counter =
            TEMP_COUNTER.fetch_add(1, std::memory_order_relaxed);
        tempPath = fs::path(path.string() + ".tmp." + std::to_string(pid)
                            + "." + std::to_string(counter));
        int descriptor;
#ifdef _WIN32
        descriptor = _open(tempPath.string().c_str(),
                           _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                           _S_IREAD | _S_IWRITE);
#else
        descriptor = ::open(tempPath.string().c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
#endif
        if (descriptor >= 0) {
#ifdef _WIN32
            FILE* file = _fdopen(descriptor, "wb");
#else
            FILE* file = ::fdopen(descriptor, "wb");
#endif
            if (file == nullptr) {
                const int saved = errno;
#ifdef _WIN32
                _close(descriptor);
#else
                ::close(descriptor);
#endif
                std::error_code ignored;
                fs::remove(tempPath, ignored);
                throw std::runtime_error("cannot open temporary output: "
                                         + std::string(std::strerror(saved)));
            }
            return file;
        }
        if (errno != EEXIST) {
            throw std::runtime_error("cannot create temporary output: "
                                     + std::string(std::strerror(errno)));
        }
    }
    throw std::runtime_error("cannot create a unique temporary output file");
}

}  // namespace

EncodeStats
write_png(const fs::path& path, const Image& image, const EncodeOptions& options)
{
    if (image.width == 0 || image.height == 0
        || image.width > MAX_IMAGE_DIMENSION
        || image.height > MAX_IMAGE_DIMENSION) {
        throw std::runtime_error("invalid image dimensions");
    }
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    const uint64_t expectedRowBytes =
        (static_cast<uint64_t>(image.width) * bitsPerPixel + 7U) / 8U;
    if (image.rowBytes != expectedRowBytes
        || image.rowBytes > MAX_RAW_BYTES / image.height) {
        throw std::runtime_error("image data is too large");
    }
    const uint64_t rawSize =
        static_cast<uint64_t>(image.rowBytes) * image.height;
    if (image.raw.size() != rawSize) {
        throw std::runtime_error("image data size does not match its dimensions");
    }

    const size_t chunkSize = std::min(MAX_CHUNK,
        std::max<size_t>(4096, options.chunkSize == 0 ? MAX_CHUNK : options.chunkSize));
    const size_t cutoff = std::min(MAX_CHUNK, options.cutoff);
    const std::vector<RowGroup> groups = make_groups(image, chunkSize, cutoff);
    const size_t totalGroups = groups.size();
    const size_t poolThreads = thread_count(options.threads);
    const size_t threads = totalGroups == 1 ? 1 : poolThreads;
    const int level = std::max(0, std::min(9, options.level));
    int filterMode = options.filter;
    if (filterMode == FILTER_AUTO) {
        filterMode = select_filter(image, groups, level, poolThreads);
        if (options.verbose) {
            std::fprintf(stderr, "filter: %s\n", filter_name(filterMode));
        }
    }

    fs::path temp;
    FILE* out = create_temp_file(path, temp);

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
