#include "png.hpp"
#include "codec.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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
// Split compressed APNG frame data so each fdAT chunk stays below the
// ancillary chunk limits used by older readers.
constexpr size_t MAX_FDAT_CHUNK = 8ULL * 1024U * 1024U;
// One compressed wave is held at a time; bound its input size so a very
// large -b does not allocate a full image's worth of filtered buffers.
constexpr size_t MAX_WAVE_BYTES = 128ULL * 1024U * 1024U;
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

struct ChunkPart
{
    const uint8_t* data{ nullptr };
    size_t size{ 0 };
};

void
write_chunk_parts(FILE* out,
                  const char type[4],
                  std::initializer_list<ChunkPart> parts)
{
    size_t total = 0;
    for (const ChunkPart& part : parts) {
        if (part.size > MAX_PNG_CHUNK_BYTES - total) {
            throw std::runtime_error("PNG chunk is too large");
        }
        total += part.size;
    }
    uint8_t header[8];
    store_be32(header, static_cast<uint32_t>(total));
    std::memcpy(header + 4, type, 4);
    write_all(out, header, sizeof(header));
    uint32_t crc = crc32_bytes(0, type, 4);
    for (const ChunkPart& part : parts) {
        if (part.size == 0) {
            continue;
        }
        write_all(out, part.data, part.size);
        crc = crc32_bytes(crc, part.data, part.size);
    }
    uint8_t trailer[4];
    store_be32(trailer, crc);
    write_all(out, trailer, sizeof(trailer));
}

void
write_chunk(FILE* out, const char type[4], const uint8_t* data, size_t size)
{
    write_chunk_parts(out, type, { { data, size } });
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
    const int ac = static_cast<int>(a) - static_cast<int>(c);
    const int bc = static_cast<int>(b) - static_cast<int>(c);
    const int pa = bc < 0 ? -bc : bc;
    const int pb = ac < 0 ? -ac : ac;
    const int pcSum = ac + bc;
    const int pc = pcSum < 0 ? -pcSum : pcSum;
    const int smallest = pa < pb ? (pa < pc ? pa : pc)
                                 : (pb < pc ? pb : pc);
    const uint32_t pickB = static_cast<uint32_t>(-(pb == smallest));
    const uint32_t pickA = static_cast<uint32_t>(-(pa == smallest));
    uint32_t result = c;
    result = (static_cast<uint32_t>(b) & pickB) | (result & ~pickB);
    result = (static_cast<uint32_t>(a) & pickA) | (result & ~pickA);
    return static_cast<uint8_t>(result);
}

// oxipng's Brute strategy: each row is scored by compressing it together with
// a few previous lines.  Level 1 is the useful range for that trial.
constexpr int BRUTE_LINES = 3;
constexpr int BRUTE_LEVEL = 1;

// Branchless 8-bit signed magnitude (libpng's MSAD cost).  Keeping this
// arithmetic free of branches lets the row loops vectorize.
inline uint32_t
absolute_byte(uint32_t value)
{
    value &= 0xFFU;
    const uint32_t sign = value >> 7U;
    return ((value ^ (0U - sign)) + sign) & 0xFFU;
}

// Evaluate the candidate filters in one pass and return the one with the
// smallest sum of absolute signed differences (libpng's MSAD heuristic).
// `maxFilter` is 1 at an independent chunk boundary (None/Sub only) and 4 on
// interior rows (all five filters).  Splitting the short pixel prefix from the
// full-row loops keeps the hot path branchless.
uint8_t
choose_min_sum_filter(const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp,
                      uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    if (maxFilter == 1) {
        for (size_t x = 0; x < prefix; ++x) {
            const uint32_t value = row[x];
            costs[0] += absolute_byte(value);
            costs[1] += absolute_byte(value);
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint32_t value = row[x];
            const uint32_t left = row[x - bpp];
            costs[0] += absolute_byte(value);
            costs[1] += absolute_byte(value - left);
        }
    } else if (previous != nullptr) {
        for (size_t x = 0; x < prefix; ++x) {
            const uint32_t value = row[x];
            const uint32_t up = previous[x];
            const uint32_t sub = absolute_byte(value);
            costs[0] += sub;
            costs[1] += sub;
            costs[2] += absolute_byte(value - up);
            costs[3] += absolute_byte(value - (up / 2U));
            costs[4] += absolute_byte(value - up);
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint32_t value = row[x];
            const uint32_t left = row[x - bpp];
            const uint32_t up = previous[x];
            costs[0] += absolute_byte(value);
            costs[1] += absolute_byte(value - left);
            costs[2] += absolute_byte(value - up);
            costs[3] += absolute_byte(value - ((left + up) / 2U));
            const uint32_t upLeft = previous[x - bpp];
            const uint8_t predictor = paeth(
                static_cast<uint8_t>(left), static_cast<uint8_t>(up),
                static_cast<uint8_t>(upLeft));
            costs[4] += absolute_byte(value - predictor);
        }
    } else {
        for (size_t x = 0; x < prefix; ++x) {
            const uint32_t value = row[x];
            const uint32_t sub = absolute_byte(value);
            costs[0] += sub;
            costs[1] += sub;
            costs[2] += sub;
            costs[3] += sub;
            costs[4] += sub;
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint32_t value = row[x];
            const uint32_t left = row[x - bpp];
            const uint32_t sub = absolute_byte(value - left);
            costs[0] += absolute_byte(value);
            costs[1] += sub;
            costs[2] += absolute_byte(value);
            costs[3] += absolute_byte(value - (left / 2U));
            costs[4] += sub;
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
uint64_t
ilog2i(uint64_t value)
{
    if (value == 0) {
        return 0;
    }
#if defined(__GNUC__) || defined(__clang__)
    const uint64_t log = 63U - static_cast<uint64_t>(__builtin_clzll(value));
#else
    uint64_t log = 0;
    for (uint64_t remaining = value; remaining > 1; remaining >>= 1) {
        ++log;
    }
#endif
    return value * log + ((value - (1ULL << log)) << 1);
}

struct FilterScratch
{
    // Allocate once per worker and reuse across row groups.  The generation
    // tags make the large tables valid without clearing them between rows.
    void prepare(size_t lineSize)
    {
        if (line.size() != lineSize) {
            line.resize(lineSize);
        }
    }

    std::vector<uint8_t> line;
    std::vector<uint32_t> seen;
    std::vector<uint32_t> counts;
    std::vector<uint16_t> touched;
    std::vector<uint64_t> lz_head;
    std::vector<uint32_t> packed;
    std::vector<uint16_t> seen16;
    uint32_t lz_generation{ 0 };
    uint32_t generation{ 0 };
    uint16_t packed_generation{ 0 };
    uint16_t seen16_generation{ 0 };

    uint32_t next_generation()
    {
        if (seen.size() != (1U << 16)) {
            seen.assign(1U << 16, 0);
            counts.assign(1U << 16, 0);
            generation = 0;
        }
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

// Bigram counts use a packed (generation, count) word while a row fits in
// 16 bits of count.  This halves the working set and avoids the second table
// lookup; longer rows fall back to separate tables.
constexpr size_t BIGRAM_PACKED_LIMIT = 65536;

template <bool Packed>
uint32_t
begin_bigram_counts(FilterScratch& scratch)
{
    if constexpr (Packed) {
        if (scratch.packed.size() != (1U << 16)) {
            scratch.packed.assign(1U << 16, 0);
        }
        if (++scratch.packed_generation == 0) {
            std::fill(scratch.packed.begin(), scratch.packed.end(), 0);
            scratch.packed_generation = 1;
        }
        return scratch.packed_generation;
    } else {
        return scratch.next_generation();
    }
}

template <bool Packed, bool ByteHistogram>
void
collect_bigram_counts(const uint8_t* data,
                      size_t size,
                      FilterScratch& scratch,
                      uint32_t generation,
                      std::array<uint32_t, 256>* byteCounts)
{
    scratch.touched.clear();
    size_t i = 1;
    if constexpr (Packed && !ByteHistogram) {
        // Two independent read-modify-writes per iteration give the core more
        // memory-level parallelism; the pair table is the bottleneck.  The
        // conditional-entropy variant already hides that latency behind the
        // byte histogram, and unrolling it only adds register pressure.
        for (; i + 1 < size; i += 2) {
            const uint16_t first = static_cast<uint16_t>(
                (static_cast<unsigned>(data[i - 1]) << 8U) | data[i]);
            const uint16_t second = static_cast<uint16_t>(
                (static_cast<unsigned>(data[i]) << 8U) | data[i + 1]);
            uint32_t firstEntry = scratch.packed[first];
            const uint32_t secondEntry = scratch.packed[second];
            if ((firstEntry >> 16U) != generation) {
                firstEntry = (generation << 16U) | 1U;
                scratch.touched.push_back(first);
            } else {
                ++firstEntry;
            }
            uint32_t secondValue;
            if (second == first) {
                secondValue = firstEntry + 1U;
            } else if ((secondEntry >> 16U) != generation) {
                secondValue = (generation << 16U) | 1U;
                scratch.touched.push_back(second);
            } else {
                secondValue = secondEntry + 1U;
            }
            scratch.packed[first] = firstEntry;
            scratch.packed[second] = secondValue;
        }
    }
    for (; i < size; ++i) {
        if constexpr (ByteHistogram) {
            ++(*byteCounts)[data[i - 1]];
        }
        const uint16_t pair = static_cast<uint16_t>(
            (static_cast<unsigned>(data[i - 1]) << 8U) | data[i]);
        if constexpr (Packed) {
            const uint32_t entry = scratch.packed[pair];
            if ((entry >> 16U) != generation) {
                scratch.packed[pair] = (generation << 16U) | 1U;
                scratch.touched.push_back(pair);
            } else {
                scratch.packed[pair] = entry + 1U;
            }
        } else {
            if (scratch.seen[pair] != generation) {
                scratch.seen[pair] = generation;
                scratch.counts[pair] = 0;
                scratch.touched.push_back(pair);
            }
            ++scratch.counts[pair];
        }
    }
}

template <bool Packed>
uint64_t
bigram_entropy(const FilterScratch& scratch)
{
    uint64_t score = 0;
    for (uint16_t pair : scratch.touched) {
        uint32_t count;
        if constexpr (Packed) {
            count = scratch.packed[pair] & 0xFFFFU;
        } else {
            count = scratch.counts[pair];
        }
        score += ilog2i(count);
    }
    return score;
}

uint64_t
score_bigrams(const uint8_t* data, size_t size, FilterScratch& scratch)
{
    if (size <= BIGRAM_PACKED_LIMIT) {
        if (scratch.seen16.size() != (1U << 16)) {
            scratch.seen16.assign(1U << 16, 0);
        }
        if (++scratch.seen16_generation == 0) {
            std::fill(scratch.seen16.begin(), scratch.seen16.end(), 0);
            scratch.seen16_generation = 1;
        }
        const uint16_t generation = scratch.seen16_generation;
        uint64_t count = 0;
        for (size_t i = 1; i < size; ++i) {
            const uint16_t pair = static_cast<uint16_t>(
                (static_cast<unsigned>(data[i - 1]) << 8U) | data[i]);
            if (scratch.seen16[pair] != generation) {
                scratch.seen16[pair] = generation;
                ++count;
            }
        }
        return count;
    }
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
    if (size <= BIGRAM_PACKED_LIMIT) {
        const uint32_t generation = begin_bigram_counts<true>(scratch);
        collect_bigram_counts<true, false>(data, size, scratch, generation,
                                           nullptr);
        return bigram_entropy<true>(scratch);
    }
    const uint32_t generation = begin_bigram_counts<false>(scratch);
    collect_bigram_counts<false, false>(data, size, scratch, generation,
                                        nullptr);
    return bigram_entropy<false>(scratch);
}

// Compile-time pixel size removes the `x >= bpp` branch and turns the shifted
// load into a constant offset.  That lets both GCC and Clang vectorize the
// Sub, Average, and Paeth loops; with a runtime bpp only Up is vectorized by
// Clang.  Bpp == 0 keeps the generic runtime path.
template <size_t Bpp>
void
apply_filter_rows(uint8_t* dst,
                  uint8_t filter,
                  const uint8_t* row,
                  const uint8_t* previous,
                  size_t rowBytes,
                  size_t bpp)
{
    const size_t stride = Bpp == 0 ? bpp : Bpp;
    dst[0] = filter;
    ++dst;
    switch (filter) {
        case 0:
            std::memcpy(dst, row, rowBytes);
            break;
        case 1:
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= stride ? row[x - stride] : 0;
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
                const uint8_t left = x >= stride ? row[x - stride] : 0;
                const uint8_t up = previous != nullptr ? previous[x] : 0;
                dst[x] = static_cast<uint8_t>(row[x]
                    - static_cast<uint8_t>((static_cast<unsigned>(left)
                                            + static_cast<unsigned>(up)) / 2U));
            }
            break;
        case 4:
            if (previous == nullptr) {
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= stride ? row[x - stride] : 0;
                    dst[x] = static_cast<uint8_t>(row[x] - left);
                }
                break;
            }
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= stride ? row[x - stride] : 0;
                const uint8_t up = previous[x];
                const uint8_t upLeft = x >= stride
                    ? previous[x - stride] : 0;
                dst[x] = static_cast<uint8_t>(row[x] - paeth(left, up, upLeft));
            }
            break;
        default:
            throw std::runtime_error("invalid PNG filter");
    }
}

void
apply_filter(uint8_t* dst,
             uint8_t filter,
             const uint8_t* row,
             const uint8_t* previous,
             size_t rowBytes,
             size_t bpp)
{
    switch (bpp) {
        case 1:
            apply_filter_rows<1>(dst, filter, row, previous, rowBytes, bpp);
            break;
        case 2:
            apply_filter_rows<2>(dst, filter, row, previous, rowBytes, bpp);
            break;
        case 3:
            apply_filter_rows<3>(dst, filter, row, previous, rowBytes, bpp);
            break;
        case 4:
            apply_filter_rows<4>(dst, filter, row, previous, rowBytes, bpp);
            break;
        case 6:
            apply_filter_rows<6>(dst, filter, row, previous, rowBytes, bpp);
            break;
        default:
            // bpp == 8 (16-bit RGBA) and any unexpected value keep the generic
            // path; a specialized bpp 8 was not faster on either compiler.
            apply_filter_rows<0>(dst, filter, row, previous, rowBytes, bpp);
            break;
    }
}

// Evaluate the candidate filters' byte histograms (oxipng's entropy
// heuristic).  `maxFilter` is 1 at an independent chunk boundary (None/Sub
// only) and 4 on interior rows (all five filters).
uint8_t
choose_entropy_filter(const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp,
                      uint8_t maxFilter)
{
    std::array<std::array<uint32_t, 256>, 5> histograms{};
    // Split the pixel prefix and full-row cases to remove per-byte branches
    // from this histogram loop.
    const size_t prefix = std::min(bpp, rowBytes);
    if (maxFilter == 1) {
        for (size_t x = 0; x < prefix; ++x) {
            const uint8_t value = row[x];
            ++histograms[0][value];
            ++histograms[1][value];
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint8_t value = row[x];
            ++histograms[0][value];
            ++histograms[1][static_cast<uint8_t>(value - row[x - bpp])];
        }
    } else if (previous != nullptr) {
        for (size_t x = 0; x < prefix; ++x) {
            const uint8_t value = row[x];
            const uint8_t up = previous[x];
            const uint8_t upSub = static_cast<uint8_t>(value - up);
            ++histograms[0][value];
            ++histograms[1][value];
            ++histograms[2][upSub];
            ++histograms[3][static_cast<uint8_t>(value - (up / 2U))];
            ++histograms[4][upSub];
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint8_t value = row[x];
            const uint8_t left = row[x - bpp];
            const uint8_t up = previous[x];
            ++histograms[0][value];
            ++histograms[1][static_cast<uint8_t>(value - left)];
            ++histograms[2][static_cast<uint8_t>(value - up)];
            const uint8_t average = static_cast<uint8_t>(
                (static_cast<unsigned>(left)
                 + static_cast<unsigned>(up)) / 2U);
            ++histograms[3][static_cast<uint8_t>(value - average)];
            const uint8_t upLeft = previous[x - bpp];
            ++histograms[4][static_cast<uint8_t>(
                value - paeth(left, up, upLeft))];
        }
    } else {
        for (size_t x = 0; x < prefix; ++x) {
            const uint8_t value = row[x];
            ++histograms[0][value];
            ++histograms[1][value];
            ++histograms[2][value];
            ++histograms[3][value];
            ++histograms[4][value];
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint8_t value = row[x];
            const uint8_t left = row[x - bpp];
            const uint8_t sub = static_cast<uint8_t>(value - left);
            ++histograms[0][value];
            ++histograms[1][sub];
            ++histograms[2][value];
            ++histograms[3][static_cast<uint8_t>(value - (left / 2U))];
            ++histograms[4][sub];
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
    const size_t lineSize = rowBytes + 1;
    uint8_t best = 0;
    uint64_t bestScore = 0;
    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        const uint64_t score = lowerIsBetter
            ? score_bigrams(scratch.line.data(), lineSize, scratch)
            : score_bigent(scratch.line.data(), lineSize, scratch);
        if (filter == 0 || (lowerIsBetter ? score < bestScore : score > bestScore)) {
            best = filter;
            bestScore = score;
        }
    }
    return best;
}

uint8_t
choose_run_length_filter(const uint8_t* row,
                         const uint8_t* previous,
                         size_t rowBytes,
                         size_t bpp,
                         uint8_t maxFilter,
                         FilterScratch& scratch)
{
    uint8_t best = 0;
    uint64_t bestScore = 0;
    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        const uint8_t* data = scratch.line.data() + 1;
        uint64_t score = rowBytes == 0 ? 0 : 1;
        for (size_t i = 1; i < rowBytes; ++i) {
            score += data[i] != data[i - 1] ? 1U : 0U;
        }
        if (filter == 0 || score < bestScore) {
            best = filter;
            bestScore = score;
        }
    }
    return best;
}

uint8_t
choose_conditional_entropy_filter(const uint8_t* row,
                                  const uint8_t* previous,
                                  size_t rowBytes,
                                  size_t bpp,
                                  uint8_t maxFilter,
                                  FilterScratch& scratch)
{
    uint8_t best = 0;
    int64_t bestScore = 0;
    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        const uint8_t* data = scratch.line.data() + 1;
        std::array<uint32_t, 256> byteCounts{};
        uint64_t pairScore = 0;
        if (rowBytes <= BIGRAM_PACKED_LIMIT) {
            const uint32_t generation = begin_bigram_counts<true>(scratch);
            collect_bigram_counts<true, true>(data, rowBytes, scratch,
                                              generation, &byteCounts);
            pairScore = bigram_entropy<true>(scratch);
        } else {
            const uint32_t generation = begin_bigram_counts<false>(scratch);
            collect_bigram_counts<false, true>(data, rowBytes, scratch,
                                               generation, &byteCounts);
            pairScore = bigram_entropy<false>(scratch);
        }
        const int64_t score = static_cast<int64_t>(pairScore)
            - static_cast<int64_t>(histogram_score(byteCounts));
        if (filter == 0 || score > bestScore) {
            best = filter;
            bestScore = score;
        }
    }
    return best;
}

struct BigramFilter
{
    uint8_t bigrams{ 0 };
    uint8_t bigent{ 0 };
    uint8_t conditional{ 0 };
};

// bigrams, bigent and conditionalentropy all score the same row, so one
// pair-count pass decides all three.  The first two include the filter tag
// byte, which contributes exactly one extra (tag, first data byte) bigram;
// conditionalentropy excludes it.  Counting the data bytes once and adding
// that bigram back reproduces every original score exactly.
BigramFilter
choose_bigram_family_filter(const uint8_t* row,
                            const uint8_t* previous,
                            size_t rowBytes,
                            size_t bpp,
                            uint8_t maxFilter,
                            FilterScratch& scratch,
                            bool needConditional)
{
    BigramFilter best;
    uint64_t bestBigrams = 0;
    uint64_t bestBigent = 0;
    int64_t bestConditional = 0;
    const bool packed = rowBytes <= BIGRAM_PACKED_LIMIT;

    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        const uint8_t* data = scratch.line.data() + 1;
        std::array<uint32_t, 256> byteCounts{};
        uint32_t generation;
        uint64_t pairScore;
        if (packed) {
            generation = begin_bigram_counts<true>(scratch);
            if (needConditional) {
                collect_bigram_counts<true, true>(data, rowBytes, scratch,
                                                  generation, &byteCounts);
            } else {
                collect_bigram_counts<true, false>(data, rowBytes, scratch,
                                                   generation, nullptr);
            }
            pairScore = bigram_entropy<true>(scratch);
        } else {
            generation = begin_bigram_counts<false>(scratch);
            if (needConditional) {
                collect_bigram_counts<false, true>(data, rowBytes, scratch,
                                                   generation, &byteCounts);
            } else {
                collect_bigram_counts<false, false>(data, rowBytes, scratch,
                                                    generation, nullptr);
            }
            pairScore = bigram_entropy<false>(scratch);
        }

        uint64_t bigramsScore = scratch.touched.size();
        uint64_t bigentScore = pairScore;
        if (rowBytes != 0) {
            const uint16_t extra = static_cast<uint16_t>(
                (static_cast<unsigned>(filter) << 8U) | data[0]);
            uint32_t count = 0;
            if (packed) {
                const uint32_t entry = scratch.packed[extra];
                if ((entry >> 16U) == generation) {
                    count = entry & 0xFFFFU;
                }
            } else if (scratch.seen[extra] == generation) {
                count = scratch.counts[extra];
            }
            if (count == 0) {
                ++bigramsScore;
            } else {
                bigentScore += ilog2i(count + 1U) - ilog2i(count);
            }
        }
        const int64_t conditionalScore = static_cast<int64_t>(pairScore)
            - static_cast<int64_t>(histogram_score(byteCounts));

        if (filter == 0) {
            best.bigrams = filter;
            best.bigent = filter;
            best.conditional = filter;
            bestBigrams = bigramsScore;
            bestBigent = bigentScore;
            bestConditional = conditionalScore;
        } else {
            if (bigramsScore < bestBigrams) {
                best.bigrams = filter;
                bestBigrams = bigramsScore;
            }
            if (bigentScore > bestBigent) {
                best.bigent = filter;
                bestBigent = bigentScore;
            }
            if (conditionalScore > bestConditional) {
                best.conditional = filter;
                bestConditional = conditionalScore;
            }
        }
    }
    return best;
}

template <typename Score>
uint8_t
choose_with_score(const uint8_t* row,
                  const uint8_t* previous,
                  size_t rowBytes,
                  size_t bpp,
                  uint8_t maxFilter,
                  FilterScratch& scratch,
                  bool lowerIsBetter,
                  Score score)
{
    uint8_t best = 0;
    int64_t bestValue = 0;
    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        const int64_t value = static_cast<int64_t>(
            score(scratch.line.data() + 1, rowBytes, scratch));
        if (filter == 0
            || (lowerIsBetter ? value < bestValue : value > bestValue)) {
            best = filter;
            bestValue = value;
        }
    }
    return best;
}

uint64_t
lz77_score(const uint8_t* data, size_t size, FilterScratch& scratch)
{
    if (size < 3) {
        return 0;
    }
    size_t tableSize = 16;
    while (tableSize < size && tableSize < (1U << 16)) {
        tableSize <<= 1;
    }
    if (scratch.lz_head.size() < tableSize) {
        scratch.lz_head.resize(tableSize);
    }
    // Generation tags let the table persist between rows without clearing it.
    // Both LZ77 heuristics share the same table because they run one after the
    // other in a worker.
    if (++scratch.lz_generation == 0) {
        std::fill(scratch.lz_head.begin(), scratch.lz_head.end(), 0);
        scratch.lz_generation = 1;
    }
    const uint32_t generation = scratch.lz_generation;
    unsigned bits = 0;
    for (size_t value = tableSize; value > 1; value >>= 1) {
        ++bits;
    }
    const unsigned shift = 32U - bits;
    auto hash = [&data, shift](size_t position) {
        const uint32_t key = (static_cast<uint32_t>(data[position]) << 16U)
            | (static_cast<uint32_t>(data[position + 1]) << 8U)
            | static_cast<uint32_t>(data[position + 2]);
        return (key * 2654435761U) >> shift;
    };
    auto previous_at = [&scratch, generation](size_t slot) {
        const uint64_t entry = scratch.lz_head[slot];
        if (static_cast<uint32_t>(entry >> 32U) != generation) {
            return -1;
        }
        return static_cast<int32_t>((entry & 0xFFFFFFFFU) - 1U);
    };
    auto insert = [&scratch, generation](size_t position, size_t slot) {
        scratch.lz_head[slot] = (static_cast<uint64_t>(generation) << 32U)
            | static_cast<uint64_t>(position + 1U);
    };

    uint64_t covered = 0;
    size_t position = 0;
    while (position + 2 < size) {
        const size_t slot = hash(position);
        const int32_t previous = previous_at(slot);
        insert(position, slot);
        constexpr size_t MAX_DISTANCE = 32768;
        constexpr size_t MAX_MATCH = 258;
        if (previous >= 0
            && position - static_cast<size_t>(previous) <= MAX_DISTANCE
            && data[previous] == data[position]
            && data[previous + 1] == data[position + 1]
            && data[previous + 2] == data[position + 2]) {
            size_t length = 3;
            const size_t limit = std::min(MAX_MATCH, size - position);
            while (length < limit
                   && data[static_cast<size_t>(previous) + length]
                       == data[position + length]) {
                ++length;
            }
            covered += length;
            for (size_t next = position + 1;
                 next < position + length && next + 2 < size; ++next) {
                insert(next, hash(next));
            }
            position += length;
        } else {
            ++position;
        }
    }
    return covered;
}

uint8_t
choose_lz77_filter(const uint8_t* row,
                   const uint8_t* previous,
                   size_t rowBytes,
                   size_t bpp,
                   uint8_t maxFilter,
                   FilterScratch& scratch)
{
    return choose_with_score(
        row, previous, rowBytes, bpp, maxFilter, scratch, false,
        [](const uint8_t* data, size_t size, FilterScratch& state) {
            return lz77_score(data, size, state);
        });
}

constexpr std::array<uint16_t, 29> LZ_LENGTH_BASE{
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43,
    51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr std::array<uint8_t, 29> LZ_LENGTH_EXTRA{
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
    4, 4, 4, 4, 5, 5, 5, 5, 0
};
constexpr std::array<uint16_t, 30> LZ_DISTANCE_BASE{
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257,
    385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289,
    16385, 24577
};
constexpr std::array<uint8_t, 30> LZ_DISTANCE_EXTRA{
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
    9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

size_t
lz_length_code(size_t length)
{
    size_t index = 0;
    while (index + 1 < LZ_LENGTH_BASE.size()
           && length >= LZ_LENGTH_BASE[index + 1]) {
        ++index;
    }
    return index;
}

size_t
lz_distance_code(size_t distance)
{
    size_t index = 0;
    while (index + 1 < LZ_DISTANCE_BASE.size()
           && distance >= LZ_DISTANCE_BASE[index + 1]) {
        ++index;
    }
    return index;
}

// Entropy-cost LZ77 estimate: one candidate per 3-byte hash, longest-match
// greedy selection, then the cost of the literal/length and distance symbol
// distributions plus the length/distance extra bits.
uint64_t
lz77_entropy_score(const uint8_t* data,
                   size_t size,
                   FilterScratch& scratch,
                   uint64_t* coveredOut = nullptr)
{
    if (size < 3) {
        if (coveredOut != nullptr) {
            *coveredOut = 0;
        }
        return 0;
    }
    constexpr size_t WINDOW = 32768;
    size_t tableSize = 16;
    while (tableSize < size && tableSize < (1U << 16)) {
        tableSize <<= 1;
    }
    if (scratch.lz_head.size() < tableSize) {
        scratch.lz_head.resize(tableSize);
    }
    if (++scratch.lz_generation == 0) {
        std::fill(scratch.lz_head.begin(), scratch.lz_head.end(), 0);
        scratch.lz_generation = 1;
    }
    const uint32_t generation = scratch.lz_generation;
    unsigned hashBits = 0;
    for (size_t value = tableSize; value > 1; value >>= 1) {
        ++hashBits;
    }
    const unsigned shift = 32U - hashBits;
    auto hash_at = [&data, shift](size_t position) {
        const uint32_t key = (static_cast<uint32_t>(data[position]) << 16U)
            | (static_cast<uint32_t>(data[position + 1]) << 8U)
            | static_cast<uint32_t>(data[position + 2]);
        return (key * 2654435761U) >> shift;
    };
    auto previous_at = [&scratch, generation](size_t slot) {
        const uint64_t entry = scratch.lz_head[slot];
        if (static_cast<uint32_t>(entry >> 32U) != generation) {
            return -1;
        }
        return static_cast<int32_t>((entry & 0xFFFFFFFFU) - 1U);
    };
    auto insert = [&](size_t position, size_t slot) {
        scratch.lz_head[slot] = (static_cast<uint64_t>(generation) << 32U)
            | static_cast<uint64_t>(position + 1U);
    };

    std::array<uint32_t, 286> litlenFreq{};
    std::array<uint32_t, 30> distanceFreq{};
    uint64_t extraBits = 0;
    uint64_t covered = 0;
    size_t position = 0;
    while (position + 2 < size) {
        const size_t slot = hash_at(position);
        const int32_t candidate = previous_at(slot);
        insert(position, slot);
        size_t length = 0;
        size_t distance = 0;
        if (candidate >= 0 && static_cast<size_t>(candidate) < position) {
            const size_t previous = static_cast<size_t>(candidate);
            distance = position - previous;
            if (distance <= WINDOW && data[previous] == data[position]
                && data[previous + 1] == data[position + 1]
                && data[previous + 2] == data[position + 2]) {
                length = 3;
                const size_t limit = std::min<size_t>(258, size - position);
                while (length < limit
                       && data[previous + length] == data[position + length]) {
                    ++length;
                }
            }
        }
        if (length >= 3) {
            covered += length;
            const size_t lengthIndex = lz_length_code(length);
            const size_t distanceIndex = lz_distance_code(distance);
            ++litlenFreq[257 + lengthIndex];
            ++distanceFreq[distanceIndex];
            extraBits += LZ_LENGTH_EXTRA[lengthIndex]
                + LZ_DISTANCE_EXTRA[distanceIndex];
            for (size_t skipped = position + 1;
                 skipped < position + length && skipped + 2 < size;
                 ++skipped) {
                insert(skipped, hash_at(skipped));
            }
            position += length;
        } else {
            ++litlenFreq[data[position]];
            ++position;
        }
    }
    while (position < size) {
        ++litlenFreq[data[position]];
        ++position;
    }
    ++litlenFreq[256];
    if (coveredOut != nullptr) {
        *coveredOut = covered;
    }

    uint64_t litlenCount = 0;
    uint64_t litlenScore = 0;
    for (uint32_t frequency : litlenFreq) {
        if (frequency != 0) {
            litlenCount += frequency;
            litlenScore += ilog2i(frequency);
        }
    }
    uint64_t distanceCount = 0;
    uint64_t distanceScore = 0;
    for (uint32_t frequency : distanceFreq) {
        if (frequency != 0) {
            distanceCount += frequency;
            distanceScore += ilog2i(frequency);
        }
    }
    return ilog2i(litlenCount) - litlenScore
        + ilog2i(distanceCount) - distanceScore
        + extraBits;
}

uint8_t
choose_lz77_entropy_filter(const uint8_t* row,
                           const uint8_t* previous,
                           size_t rowBytes,
                           size_t bpp,
                           uint8_t maxFilter,
                           FilterScratch& scratch)
{
    return choose_with_score(
        row, previous, rowBytes, bpp, maxFilter, scratch, true,
        [](const uint8_t* data, size_t size, FilterScratch& state) {
            return lz77_entropy_score(data, size, state);
        });
}

struct DualFilter
{
    uint8_t coverage{ 0 };
    uint8_t entropy{ 0 };
};

// The coverage and entropy heuristics share the same greedy parse.  When both
// are requested, one parse produces both row decisions.
DualFilter
choose_lz77_pair_filter(const uint8_t* row,
                        const uint8_t* previous,
                        size_t rowBytes,
                        size_t bpp,
                        uint8_t maxFilter,
                        FilterScratch& scratch)
{
    DualFilter best;
    uint64_t bestCoverage = 0;
    uint64_t bestEntropy = 0;
    for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
        apply_filter(scratch.line.data(), filter, row, previous, rowBytes, bpp);
        uint64_t covered = 0;
        const uint64_t entropy = lz77_entropy_score(
            scratch.line.data() + 1, rowBytes, scratch, &covered);
        if (filter == 0) {
            best.coverage = filter;
            best.entropy = filter;
            bestCoverage = covered;
            bestEntropy = entropy;
        } else {
            if (covered > bestCoverage) {
                best.coverage = filter;
                bestCoverage = covered;
            }
            if (entropy < bestEntropy) {
                best.entropy = filter;
                bestEntropy = entropy;
            }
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
    if (mode >= 0 && mode <= 4) {
        // Fixed None/Sub are already independent of the previous row.
        if (!boundary || mode <= 1) {
            return static_cast<uint8_t>(mode);
        }
        // Fixed Up/Average/Paeth cannot reference the previous row at the
        // start of an independent chunk, so choose the better of the two
        // independent filters (None and Sub) for that row.
        return choose_min_sum_filter(row, previous, rowBytes, bpp, 1);
    }
    const uint8_t maxFilter = boundary ? 1 : 4;
    if (mode == FILTER_MIN_SUM) {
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
    if (mode == FILTER_RUN_LENGTH) {
        if (scratch == nullptr) {
            throw std::runtime_error("missing PNG filter scratch buffer");
        }
        return choose_run_length_filter(row, previous, rowBytes, bpp,
                                        maxFilter, *scratch);
    }
    if (mode == FILTER_CONDITIONAL_ENTROPY) {
        if (scratch == nullptr) {
            throw std::runtime_error("missing PNG filter scratch buffer");
        }
        return choose_conditional_entropy_filter(row, previous, rowBytes, bpp,
                                                 maxFilter, *scratch);
    }
    if (mode == FILTER_LZ77) {
        if (scratch == nullptr) {
            throw std::runtime_error("missing PNG filter scratch buffer");
        }
        return choose_lz77_filter(row, previous, rowBytes, bpp, maxFilter,
                                  *scratch);
    }
    if (mode == FILTER_LZ77_ENTROPY) {
        if (scratch == nullptr) {
            throw std::runtime_error("missing PNG filter scratch buffer");
        }
        return choose_lz77_entropy_filter(row, previous, rowBytes, bpp,
                                          maxFilter, *scratch);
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
        // A single row cannot be split across independent chunks.  Every
        // multi-row group stays under chunkSize, so only the one-row case may
        // exceed MAX_CHUNK, up to one raw row (bounded by MAX_FILTERED_BYTES).
        if (bytes > MAX_FILTERED_BYTES) {
            throw std::runtime_error("PNG row group is too large");
        }
        if (bytes > MAX_CHUNK && count > 1) {
            throw std::runtime_error("PNG row group is too large");
        }
        groups.push_back(RowGroup{ row, count, bytes });
        row += count;
    }

    // Avoid a tiny final chunk that pays a sync-flush and IDAT overhead.
    if (groups.size() > 1
        && groups.back().filteredSize < GROUP_MERGE_SLACK) {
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

// Feed one filtered segment to an already-initialized deflate stream and
// append the compressed bytes to `output`.  `used` is the number of valid
// bytes in `output`; it is updated in place.  Z_NO_FLUSH segments do not force
// a block boundary, so the result matches compressing the concatenation.
void
compress_stream(z_stream& zs,
                const uint8_t* data,
                size_t size,
                int flush,
                std::vector<uint8_t>& output,
                size_t& used)
{
    if (size > std::numeric_limits<uInt>::max()) {
        throw std::runtime_error("filtered segment is too large");
    }
    if (output.size() < 64ULL * 1024U) {
        output.resize(64ULL * 1024U);
    }
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(size);
    for (;;) {
        if (used == output.size()) {
            const size_t nextSize = output.size() > (std::numeric_limits<size_t>::max() / 2U)
                ? output.size() + (1U << 20) : output.size() * 2U;
            if (nextSize > MAX_COMPRESSED_BYTES) {
                throw std::runtime_error("compressed PNG chunk is too large");
            }
            output.resize(nextSize);
        }
        zs.next_out = output.data() + used;
        zs.avail_out = static_cast<uInt>(output.size() - used);
        const int result = deflate(&zs, flush);
        if (result == Z_STREAM_ERROR) {
            throw std::runtime_error("deflate failed");
        }
        used = output.size() - zs.avail_out;
        if (flush == Z_FINISH) {
            if (result == Z_STREAM_END) {
                break;
            }
        } else if (zs.avail_in == 0 && zs.avail_out > 0) {
            break;
        }
    }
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
        case 5: return "minsum";
        case 6: return "entropy";
        case 7: return "bigrams";
        case 8: return "bigent";
        case 9: return "brute";
        case 10: return "runlength";
        case 11: return "conditionalentropy";
        case 12: return "lz77";
        case 13: return "lz77entropy";
        case 14: return "auto";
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
    if (total < 64ULL * 1024U || image.height == 0) {
        return FILTER_SUB;
    }

    static constexpr std::array<int, 6> CANDIDATES{
        FILTER_NONE, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH,
        FILTER_MIN_SUM
    };
    constexpr size_t SAMPLE_MAX = 256ULL * 1024U;
    constexpr size_t SAMPLE_MIN = 64ULL * 1024U;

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
    if (total > 64ULL * 1024U * 1024U) {
        sampleLevel = std::min(sampleLevel, 4);
    } else if (total > 16ULL * 1024U * 1024U) {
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
        } catch (const std::bad_alloc&) {
            throw;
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
        std::atomic<bool> failed{ false };
        std::mutex errorMutex;
        std::exception_ptr workerError;
        std::vector<std::thread> pool;
        pool.reserve(workers);
        auto run = [&](size_t start) {
            try {
                for (size_t candidate = start;
                     candidate < CANDIDATES.size() && !failed.load();
                     candidate += workers) {
                    evaluate(candidate);
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (!workerError) {
                    workerError = std::current_exception();
                }
                failed.store(true);
            }
        };
        try {
            for (size_t i = 0; i < workers; ++i) {
                pool.emplace_back(run, i);
            }
        } catch (...) {
            failed.store(true);
            for (std::thread& thread : pool) {
                if (thread.joinable()) {
                    thread.join();
                }
            }
            throw;
        }
        for (std::thread& thread : pool) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        if (workerError) {
            std::rethrow_exception(workerError);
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
filter_rows_brute(const uint8_t* raw,
                  uint32_t rows,
                  size_t rowBytes,
                  size_t bpp,
                  bool boundaryStart,
                  std::vector<uint8_t>& filtered)
{
    const size_t stride = rowBytes + 1;
    const size_t contextLimit = static_cast<size_t>(BRUTE_LINES - 1) * stride;
    std::vector<uint8_t> chosen;
    chosen.reserve(static_cast<size_t>(rows) * stride);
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
        for (uint32_t r = 0; r < rows; ++r) {
            const uint8_t* row = raw + static_cast<size_t>(r) * rowBytes;
            const uint8_t* previous = r == 0 ? nullptr : row - rowBytes;
            const uint8_t maxFilter = (r == 0 && boundaryStart) ? 1 : 4;
            size_t bestSize = std::numeric_limits<size_t>::max();
            for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
                apply_filter(line.data(), filter, row, previous,
                             rowBytes, bpp);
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
filter_group_brute(const Image& image,
                   const RowGroup& group,
                   std::vector<uint8_t>& filtered)
{
    filter_rows_brute(
        image.raw.data() + static_cast<size_t>(group.startRow) * image.rowBytes,
        group.rows, image.rowBytes, bytes_per_pixel(image), true, filtered);
}

size_t
frame_row_bytes(const Image& image, const AnimationFrame& frame)
{
    const uint64_t bits =
        static_cast<uint64_t>(frame.width) * image.channels * image.bitDepth;
    return static_cast<size_t>((bits + 7U) / 8U);
}

struct PaletteEntry
{
    uint8_t r{ 0 };
    uint8_t g{ 0 };
    uint8_t b{ 0 };
    uint8_t a{ 255 };
};

struct PaletteBuild
{
    // At most 256 entries fit in 512 open-addressed slots, so linear probing
    // always finds an empty slot and stays cache-friendly.
    static constexpr size_t TABLE_SIZE = 512;
    static constexpr uint16_t EMPTY = 0xFFFF;

    std::array<uint16_t, TABLE_SIZE> table{};
    std::vector<uint32_t> keys;
    std::vector<PaletteEntry> entries;

    PaletteBuild()
    {
        table.fill(EMPTY);
    }

    static uint32_t key_of(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return (static_cast<uint32_t>(r) << 24U)
            | (static_cast<uint32_t>(g) << 16U)
            | (static_cast<uint32_t>(b) << 8U) | a;
    }

    static size_t hash(uint32_t key)
    {
        key ^= key >> 16U;
        key *= 0x7FEB352DU;
        key ^= key >> 15U;
        key *= 0x846CA68BU;
        key ^= key >> 16U;
        return key & (TABLE_SIZE - 1U);
    }

    bool add(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        const uint32_t key = key_of(r, g, b, a);
        for (size_t pos = hash(key);; pos = (pos + 1U) & (TABLE_SIZE - 1U)) {
            const uint16_t slot = table[pos];
            if (slot == EMPTY) {
                if (entries.size() >= 256) {
                    return false;
                }
                const uint16_t index =
                    static_cast<uint16_t>(entries.size());
                table[pos] = index;
                keys.push_back(key);
                entries.push_back(PaletteEntry{ r, g, b, a });
                return true;
            }
            if (keys[slot] == key) {
                return true;
            }
        }
    }

    uint16_t lookup(uint8_t r, uint8_t g, uint8_t b, uint8_t a) const
    {
        const uint32_t key = key_of(r, g, b, a);
        for (size_t pos = hash(key);; pos = (pos + 1U) & (TABLE_SIZE - 1U)) {
            const uint16_t slot = table[pos];
            if (slot == EMPTY) {
                return EMPTY;
            }
            if (keys[slot] == key) {
                return slot;
            }
        }
    }
};

uint8_t
palette_alpha(const uint8_t* pixel,
              bool hasAlpha,
              bool hasTransparent,
              uint32_t transparentKey)
{
    if (hasAlpha) {
        return pixel[3];
    }
    if (hasTransparent) {
        const uint32_t key = (static_cast<uint32_t>(pixel[0]) << 16U)
            | (static_cast<uint32_t>(pixel[1]) << 8U) | pixel[2];
        return key == transparentKey ? 0 : 255;
    }
    return 255;
}

bool
scan_palette_colors(PaletteBuild& build,
                    const uint8_t* raw,
                    size_t rowBytes,
                    uint32_t width,
                    uint32_t height,
                    size_t pixelBytes,
                    bool hasAlpha,
                    bool hasTransparent,
                    uint32_t transparentKey)
{
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* pixel = raw + static_cast<size_t>(y) * rowBytes;
        for (uint32_t x = 0; x < width; ++x, pixel += pixelBytes) {
            if (!build.add(pixel[0], pixel[1], pixel[2],
                           palette_alpha(pixel, hasAlpha, hasTransparent,
                                         transparentKey))) {
                return false;
            }
        }
    }
    return true;
}

void
pack_palette_rows(const PaletteBuild& build,
                  const uint8_t* raw,
                  size_t rowBytes,
                  uint32_t width,
                  uint32_t height,
                  size_t pixelBytes,
                  bool hasAlpha,
                  bool hasTransparent,
                  uint32_t transparentKey,
                  uint8_t bitDepth,
                  std::vector<uint8_t>& packed)
{
    const size_t packedRowBytes =
        static_cast<size_t>((static_cast<uint64_t>(width) * bitDepth + 7U) / 8U);
    packed.assign(packedRowBytes * height, 0);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* pixel = raw + static_cast<size_t>(y) * rowBytes;
        uint8_t* row = packed.data() + static_cast<size_t>(y) * packedRowBytes;
        for (uint32_t x = 0; x < width; ++x, pixel += pixelBytes) {
            const uint16_t value = build.lookup(
                pixel[0], pixel[1], pixel[2],
                palette_alpha(pixel, hasAlpha, hasTransparent,
                              transparentKey));
            if (bitDepth == 8) {
                row[x] = static_cast<uint8_t>(value);
            } else {
                const size_t bit = static_cast<size_t>(x) * bitDepth;
                const unsigned shift =
                    8U - bitDepth - static_cast<unsigned>(bit % 8U);
                row[bit / 8U] |= static_cast<uint8_t>(value << shift);
            }
        }
    }
}

std::vector<uint8_t>
build_trns(const std::vector<PaletteEntry>& entries)
{
    size_t last = 0;
    bool found = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].a != 255) {
            last = i;
            found = true;
        }
    }
    if (!found) {
        return {};
    }
    std::vector<uint8_t> data(last + 1, 255);
    for (size_t i = 0; i <= last; ++i) {
        data[i] = entries[i].a;
    }
    return data;
}

bool
reduce_to_palette_impl(Image& image)
{
    if ((image.colorType != 2 && image.colorType != 6)
        || image.bitDepth != 8
        || (image.channels != 3 && image.channels != 4)) {
        return false;
    }
    const size_t pixelBytes = image.channels;
    const uint64_t rowBytes = static_cast<uint64_t>(image.width) * pixelBytes;
    if (image.rowBytes != rowBytes
        || image.raw.size() != rowBytes * image.height) {
        return false;
    }
    for (const AnimationFrame& frame : image.frames) {
        if (frame.defaultImage) {
            continue;
        }
        const uint64_t frameBytes =
            static_cast<uint64_t>(frame.width) * pixelBytes;
        if (frame_row_bytes(image, frame) != frameBytes
            || frame.raw.size() != frameBytes * frame.height) {
            return false;
        }
    }
    const bool hasAlpha = image.colorType == 6;
    bool hasTransparent = false;
    uint32_t transparentKey = 0;
    if (!hasAlpha) {
        for (const Chunk& chunk : image.before) {
            if (std::memcmp(chunk.type.data(), "tRNS", 4) == 0
                && chunk.data.size() == 6) {
                const uint32_t red = (static_cast<uint32_t>(chunk.data[0])
                                      << 8U)
                    | chunk.data[1];
                const uint32_t green = (static_cast<uint32_t>(chunk.data[2])
                                        << 8U)
                    | chunk.data[3];
                const uint32_t blue = (static_cast<uint32_t>(chunk.data[4])
                                       << 8U)
                    | chunk.data[5];
                transparentKey = (red << 16U) | (green << 8U) | blue;
                hasTransparent = true;
                break;
            }
        }
    }

    PaletteBuild build;
    build.keys.reserve(256);
    build.entries.reserve(256);
    if (!scan_palette_colors(build, image.raw.data(), image.rowBytes,
                             image.width, image.height, pixelBytes, hasAlpha,
                             hasTransparent, transparentKey)) {
        return false;
    }
    for (const AnimationFrame& frame : image.frames) {
        if (frame.defaultImage) {
            continue;
        }
        if (!scan_palette_colors(build, frame.raw.data(),
                                 frame_row_bytes(image, frame), frame.width,
                                 frame.height, pixelBytes, hasAlpha,
                                 hasTransparent, transparentKey)) {
            return false;
        }
    }
    if (build.entries.empty()) {
        return false;
    }

    uint8_t bitDepth = 1;
    while (bitDepth < 8
           && (static_cast<size_t>(1U) << bitDepth)
               < build.entries.size()) {
        bitDepth = static_cast<uint8_t>(bitDepth << 1U);
    }

    std::vector<uint8_t> palette(build.entries.size() * 3U);
    for (size_t i = 0; i < build.entries.size(); ++i) {
        palette[i * 3U] = build.entries[i].r;
        palette[i * 3U + 1U] = build.entries[i].g;
        palette[i * 3U + 2U] = build.entries[i].b;
    }
    std::vector<uint8_t> transparency = build_trns(build.entries);

    std::vector<uint8_t> packedRaw;
    pack_palette_rows(build, image.raw.data(), image.rowBytes, image.width,
                      image.height, pixelBytes, hasAlpha, hasTransparent,
                      transparentKey, bitDepth, packedRaw);
    for (AnimationFrame& frame : image.frames) {
        if (frame.defaultImage) {
            continue;
        }
        std::vector<uint8_t> packedFrame;
        pack_palette_rows(build, frame.raw.data(),
                          frame_row_bytes(image, frame), frame.width,
                          frame.height, pixelBytes, hasAlpha, hasTransparent,
                          transparentKey, bitDepth, packedFrame);
        frame.raw = std::move(packedFrame);
    }

    image.raw = std::move(packedRaw);
    image.rowBytes = static_cast<size_t>(
        (static_cast<uint64_t>(image.width) * bitDepth + 7U) / 8U);
    image.bitDepth = bitDepth;
    image.colorType = 3;
    image.channels = 1;

    // Standard color chunks must stay before PLTE.  Partition rather than
    // putting PLTE first so retained color metadata still follows PNG ordering.
    auto precedes_plte = [](const Chunk& chunk) {
        static constexpr std::array<std::array<char, 4>, 6> BEFORE{ {
            { 'c', 'H', 'R', 'M' },
            { 'g', 'A', 'M', 'A' },
            { 'i', 'C', 'C', 'P' },
            { 's', 'B', 'I', 'T' },
            { 's', 'R', 'G', 'B' },
            { 'c', 'I', 'C', 'P' },
        } };
        for (const std::array<char, 4>& type : BEFORE) {
            if (std::memcmp(chunk.type.data(), type.data(), 4) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<Chunk> prePlte;
    std::vector<Chunk> postPlte;
    prePlte.reserve(6);
    postPlte.reserve(image.before.size());
    for (Chunk& chunk : image.before) {
        if (std::memcmp(chunk.type.data(), "PLTE", 4) == 0
            || std::memcmp(chunk.type.data(), "tRNS", 4) == 0
            || std::memcmp(chunk.type.data(), "bKGD", 4) == 0
            || std::memcmp(chunk.type.data(), "hIST", 4) == 0) {
            // Palette conversion replaces PLTE/tRNS; bKGD and hIST would
            // otherwise still describe the original truecolor image.
            continue;
        }
        if (std::memcmp(chunk.type.data(), "sBIT", 4) == 0) {
            // Palette sBIT describes the three color samples.  Drop the
            // alpha sample when converting RGBA, and discard malformed
            // lengths rather than writing an invalid chunk.
            if (chunk.data.size() == 4) {
                chunk.data.resize(3);
            } else if (chunk.data.size() != 3) {
                continue;
            }
        }
        if (precedes_plte(chunk)) {
            prePlte.push_back(std::move(chunk));
        } else {
            postPlte.push_back(std::move(chunk));
        }
    }

    std::vector<Chunk> before;
    before.reserve(prePlte.size() + postPlte.size() + 2);
    for (Chunk& chunk : prePlte) {
        before.push_back(std::move(chunk));
    }
    Chunk plte;
    plte.type = { 'P', 'L', 'T', 'E' };
    plte.data = std::move(palette);
    before.push_back(std::move(plte));
    if (!transparency.empty()) {
        Chunk trns;
        trns.type = { 't', 'R', 'N', 'S' };
        trns.data = std::move(transparency);
        before.push_back(std::move(trns));
    }
    for (Chunk& chunk : postPlte) {
        before.push_back(std::move(chunk));
    }
    image.before = std::move(before);
    image.after.erase(
        std::remove_if(image.after.begin(), image.after.end(),
                       [](const Chunk& chunk) {
                           return std::memcmp(chunk.type.data(), "bKGD", 4) == 0
                               || std::memcmp(chunk.type.data(), "hIST", 4) == 0;
                       }),
        image.after.end());
    return true;
}

void
filter_frame(const Image& image,
             const AnimationFrame& frame,
             int filterMode,
             FilterScratch& scratch,
             std::vector<uint8_t>& filtered)
{
    if (filterMode == FILTER_AUTO) {
        throw std::runtime_error(
            "auto filter must be resolved before encoding APNG frames");
    }
    const size_t rowBytes = frame_row_bytes(image, frame);
    const size_t bpp = bytes_per_pixel(image);
    if (filterMode == FILTER_BRUTE) {
        filter_rows_brute(frame.raw.data(), frame.height, rowBytes, bpp,
                          false, filtered);
        return;
    }
    const size_t stride = rowBytes + 1;
    filtered.resize(static_cast<size_t>(frame.height) * stride);
    scratch.prepare(stride);
    for (uint32_t y = 0; y < frame.height; ++y) {
        const uint8_t* row = frame.raw.data()
            + static_cast<size_t>(y) * rowBytes;
        const uint8_t* previous = y == 0 ? nullptr : row - rowBytes;
        const uint8_t filter = choose_filter(
            row, previous, rowBytes, bpp, filterMode, false, &scratch);
        apply_filter(filtered.data() + static_cast<size_t>(y) * stride,
                     filter, row, previous, rowBytes, bpp);
    }
}

void
build_fdat(RawCompressor& compressor,
           const std::vector<uint8_t>& filtered,
           int level,
           std::vector<uint8_t>& stream)
{
    const uint32_t adler =
        adler32_bytes(0, filtered.data(), filtered.size());

    // fdAT payload: zlib header, deflate data, Adler-32.  The compressor
    // appends to the stream, so the header and trailer are written directly
    // into the final buffer.
    stream.clear();
    stream.push_back(0x78);
    stream.push_back(zlib_header(level));
    compressor.compress(filtered.data(), filtered.size(), stream);
    uint8_t trailer[4];
    store_be32(trailer, adler);
    stream.insert(stream.end(), trailer, trailer + 4);
}

void
write_fdat(FILE* out, const std::vector<uint8_t>& stream, uint32_t& sequence)
{
    size_t offset = 0;
    do {
        const size_t count = std::min(MAX_FDAT_CHUNK,
                                      stream.size() - offset);
        uint8_t sequenceBytes[4];
        store_be32(sequenceBytes, sequence++);
        const uint8_t* slice = count != 0 ? stream.data() + offset : nullptr;
        write_chunk_parts(out, "fdAT",
                          { { sequenceBytes, sizeof(sequenceBytes) },
                            { slice, count } });
        offset += count;
    } while (offset < stream.size());
}

std::array<uint8_t, 26>
build_fctl(const AnimationFrame& frame, uint32_t sequence)
{
    std::array<uint8_t, 26> data{};
    uint8_t* p = data.data();
    store_be32(p, sequence);
    store_be32(p + 4, frame.width);
    store_be32(p + 8, frame.height);
    store_be32(p + 12, frame.x);
    store_be32(p + 16, frame.y);
    p[20] = static_cast<uint8_t>(frame.delayNum >> 8U);
    p[21] = static_cast<uint8_t>(frame.delayNum);
    p[22] = static_cast<uint8_t>(frame.delayDen >> 8U);
    p[23] = static_cast<uint8_t>(frame.delayDen);
    p[24] = frame.disposeOp;
    p[25] = frame.blendOp;
    return data;
}

// Copy one Adam7 pass out of a raster.  The destination is zeroed so
// sub-byte pixels can be packed with OR.
void
gather_pass(const uint8_t* raw,
            size_t rowBytes,
            uint8_t bitDepth,
            uint8_t channels,
            const PassLayout& pass,
            std::vector<uint8_t>& passRaw)
{
    passRaw.assign(pass.rowBytes * static_cast<size_t>(pass.height), 0);
    const size_t pixelBytes =
        static_cast<size_t>(channels) * bitDepth / 8U;
    if (bitDepth >= 8) {
        for (uint32_t py = 0; py < pass.height; ++py) {
            const uint32_t y = pass.y0 + py * pass.dy;
            const uint8_t* src = raw + static_cast<size_t>(y) * rowBytes;
            uint8_t* dst = passRaw.data()
                + static_cast<size_t>(py) * pass.rowBytes;
            for (uint32_t px = 0; px < pass.width; ++px) {
                const uint32_t x = pass.x0 + px * pass.dx;
                std::memcpy(dst + static_cast<size_t>(px) * pixelBytes,
                            src + static_cast<size_t>(x) * pixelBytes,
                            pixelBytes);
            }
        }
        return;
    }

    const unsigned mask = (1U << bitDepth) - 1U;
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint32_t y = pass.y0 + py * pass.dy;
        const uint8_t* src = raw + static_cast<size_t>(y) * rowBytes;
        uint8_t* dst = passRaw.data()
            + static_cast<size_t>(py) * pass.rowBytes;
        for (uint32_t px = 0; px < pass.width; ++px) {
            const uint32_t x = pass.x0 + px * pass.dx;
            const size_t srcBit = static_cast<size_t>(x) * bitDepth;
            const unsigned srcShift =
                8U - bitDepth - static_cast<unsigned>(srcBit % 8U);
            const unsigned value = (src[srcBit / 8U] >> srcShift) & mask;
            const size_t dstBit = static_cast<size_t>(px) * bitDepth;
            const unsigned dstShift =
                8U - bitDepth - static_cast<unsigned>(dstBit % 8U);
            dst[dstBit / 8U] |= static_cast<uint8_t>(value << dstShift);
        }
    }
}

// Per-pass version of the Brute strategy.  Context is limited to rows already
// emitted for the pass so the trial stream matches the final one locally.
void
filter_pass_brute(size_t bpp,
                  const PassLayout& pass,
                  const std::vector<uint8_t>& passRaw,
                  std::vector<uint8_t>& filtered)
{
    const size_t stride = pass.rowBytes + 1;
    const size_t contextLimit = static_cast<size_t>(BRUTE_LINES - 1) * stride;
    const size_t base = filtered.size();
    filtered.resize(base + static_cast<size_t>(pass.height) * stride);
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
        for (uint32_t py = 0; py < pass.height; ++py) {
            const uint8_t* row = passRaw.data()
                + static_cast<size_t>(py) * pass.rowBytes;
            const uint8_t* previous = py == 0 ? nullptr : row - pass.rowBytes;
            size_t bestSize = std::numeric_limits<size_t>::max();
            for (uint8_t filter = 0; filter <= 4; ++filter) {
                apply_filter(line.data(), filter, row, previous,
                             pass.rowBytes, bpp);
                const size_t written = static_cast<size_t>(py) * stride;
                const size_t tail = std::min(written, contextLimit);
                context.clear();
                context.insert(context.end(),
                               filtered.begin() + static_cast<std::ptrdiff_t>(
                                   base + written - tail),
                               filtered.begin() + static_cast<std::ptrdiff_t>(
                                   base + written));
                context.insert(context.end(), line.begin(), line.end());
                compress_one(zs, context, true, compressed);
                if (compressed.size() < bestSize) {
                    bestSize = compressed.size();
                    bestLine = line;
                }
            }
            std::copy(bestLine.begin(), bestLine.end(),
                      filtered.begin() + static_cast<std::ptrdiff_t>(
                          base + static_cast<size_t>(py) * stride));
        }
    } catch (...) {
        deflateEnd(&zs);
        throw;
    }
    deflateEnd(&zs);
}

void
filter_one_pass(const uint8_t* raw,
                size_t rowBytes,
                uint8_t bitDepth,
                uint8_t channels,
                const PassLayout& pass,
                size_t bpp,
                int mode,
                FilterScratch& scratch,
                std::vector<uint8_t>& passRaw,
                std::vector<uint8_t>& filtered)
{
    gather_pass(raw, rowBytes, bitDepth, channels, pass, passRaw);
    filtered.clear();
    if (mode == FILTER_BRUTE) {
        filter_pass_brute(bpp, pass, passRaw, filtered);
        return;
    }
    const size_t stride = pass.rowBytes + 1;
    filtered.resize(static_cast<size_t>(pass.height) * stride);
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint8_t* row = passRaw.data()
            + static_cast<size_t>(py) * pass.rowBytes;
        const uint8_t* previous = py == 0 ? nullptr : row - pass.rowBytes;
        const uint8_t filter = choose_filter(
            row, previous, pass.rowBytes, bpp, mode, false, &scratch);
        apply_filter(filtered.data() + static_cast<size_t>(py) * stride,
                     filter, row, previous, pass.rowBytes, bpp);
    }
}

void
filter_raster_interlaced(const uint8_t* raw,
                         uint32_t width,
                         uint32_t height,
                         size_t rowBytes,
                         uint8_t bitDepth,
                         uint8_t channels,
                         const std::array<int, 7>& modes,
                         std::vector<uint8_t>& filtered)
{
    const std::array<PassLayout, 7> passes = adam7_layout(
        width, height, bitDepth, channels);
    const size_t bpp = std::max<size_t>(
        1, (static_cast<size_t>(channels) * bitDepth + 7U) / 8U);
    filtered.clear();
    std::vector<uint8_t> passRaw;
    std::vector<uint8_t> passFiltered;
    FilterScratch scratch;
    scratch.prepare(rowBytes + 1);
    for (size_t passIndex = 0; passIndex < passes.size(); ++passIndex) {
        const PassLayout& pass = passes[passIndex];
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        filter_one_pass(raw, rowBytes, bitDepth, channels, pass, bpp,
                        modes[passIndex], scratch, passRaw, passFiltered);
        filtered.insert(filtered.end(), passFiltered.begin(),
                        passFiltered.end());
    }
}

// Interlaced-aware auto selection.  Each Adam7 pass has a different sampling
// density and content, so the six fast strategies are trialled per pass and
// the best one is used for that pass.
std::array<int, 7>
select_interlaced_modes_raster(const uint8_t* raw,
                               uint32_t width,
                               uint32_t height,
                               size_t rowBytes,
                               uint8_t bitDepth,
                               uint8_t channels,
                               int level)
{
    const std::array<PassLayout, 7> passes = adam7_layout(
        width, height, bitDepth, channels);
    static constexpr std::array<int, 6> CANDIDATES{
        FILTER_NONE, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH,
        FILTER_MIN_SUM
    };
    constexpr size_t SAMPLE_MAX = 256ULL * 1024U;
    constexpr size_t SAMPLE_MIN = 64ULL * 1024U;

    size_t total = 0;
    for (const PassLayout& pass : passes) {
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        total += static_cast<size_t>(pass.height) * (pass.rowBytes + 1);
    }

    int sampleLevel = std::min(level, 6);
    if (total > 64ULL * 1024U * 1024U) {
        sampleLevel = std::min(sampleLevel, 4);
    } else if (total > 16ULL * 1024U * 1024U) {
        sampleLevel = std::min(sampleLevel, 5);
    }

    std::array<int, 7> modes{};
    modes.fill(FILTER_SUB);
    // A row wider than the sample budget cannot be trialled meaningfully.
    // Match the progressive selector's fallback for that case.
    for (const PassLayout& pass : passes) {
        if (pass.width != 0 && pass.height != 0
            && pass.rowBytes + 1 > SAMPLE_MAX) {
            return modes;
        }
    }
    const size_t bpp = std::max<size_t>(
        1, (static_cast<size_t>(channels) * bitDepth + 7U) / 8U);
    FilterScratch scratch;
    scratch.prepare(rowBytes + 1);
    std::vector<uint8_t> passRaw;
    std::vector<uint8_t> line(rowBytes + 1);
    std::array<std::vector<uint8_t>, CANDIDATES.size()> globalSamples;
    std::vector<uint8_t> mixedSample;

    for (size_t passIndex = 0; passIndex < passes.size(); ++passIndex) {
        const PassLayout& pass = passes[passIndex];
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        gather_pass(raw, rowBytes, bitDepth, channels, pass, passRaw);
        const size_t stride = pass.rowBytes + 1;
        const size_t passBytes = static_cast<size_t>(pass.height) * stride;
        const size_t budget = passBytes < SAMPLE_MIN
            ? passBytes
            : std::min<size_t>(SAMPLE_MAX,
                               std::max<size_t>(SAMPLE_MIN, passBytes / 2U));

        std::vector<uint32_t> rows;
        size_t count = budget / stride;
        if (count >= pass.height) {
            rows.resize(pass.height);
            for (uint32_t py = 0; py < pass.height; ++py) {
                rows[py] = py;
            }
        } else {
            count = std::max<size_t>(1, count);
            const size_t blocks = std::min<size_t>(3, count);
            const size_t perBlock = std::max<size_t>(1, count / blocks);
            for (size_t block = 0; block < blocks; ++block) {
                const size_t start = blocks == 1
                    ? 0
                    : (block * (pass.height - perBlock)) / (blocks - 1);
                for (size_t r = 0; r < perBlock; ++r) {
                    const uint32_t py = static_cast<uint32_t>(
                        std::min<size_t>(start + r, pass.height - 1));
                    if (rows.empty() || rows.back() != py) {
                        rows.push_back(py);
                    }
                }
            }
        }

        std::array<std::vector<uint8_t>, CANDIDATES.size()> samples;
        for (uint32_t py : rows) {
            const uint8_t* row = passRaw.data()
                + static_cast<size_t>(py) * pass.rowBytes;
            const uint8_t* previous = py == 0 ? nullptr : row - pass.rowBytes;
            for (size_t candidate = 0; candidate < CANDIDATES.size();
                 ++candidate) {
                const uint8_t filter = choose_filter(
                    row, previous, pass.rowBytes, bpp, CANDIDATES[candidate],
                    false, &scratch);
                apply_filter(line.data(), filter, row, previous,
                             pass.rowBytes, bpp);
                samples[candidate].insert(
                    samples[candidate].end(), line.begin(),
                    line.begin() + static_cast<std::ptrdiff_t>(stride));
            }
        }

        for (size_t candidate = 0; candidate < CANDIDATES.size();
             ++candidate) {
            globalSamples[candidate].insert(
                globalSamples[candidate].end(), samples[candidate].begin(),
                samples[candidate].end());
        }

        size_t best = CANDIDATES.size();
        size_t bestSize = std::numeric_limits<size_t>::max();
        for (size_t candidate = 0; candidate < CANDIDATES.size(); ++candidate) {
            try {
                const size_t size =
                    compressed_size(samples[candidate], sampleLevel);
                if (size < bestSize) {
                    bestSize = size;
                    best = candidate;
                }
            } catch (const std::bad_alloc&) {
                throw;
            } catch (...) {
                // A failed candidate is simply not considered.
            }
        }
        if (best != CANDIDATES.size()) {
            modes[passIndex] = CANDIDATES[best];
            mixedSample.insert(mixedSample.end(), samples[best].begin(),
                               samples[best].end());
        }
    }

    // A single strategy for every pass sometimes beats the per-pass choices
    // on the sampled data, especially on small images.  Keep whichever trial
    // compresses better.
    if (!mixedSample.empty()) {
        size_t mixedSize = std::numeric_limits<size_t>::max();
        try {
            mixedSize = compressed_size(mixedSample, sampleLevel);
        } catch (const std::bad_alloc&) {
            throw;
        } catch (...) {
            mixedSize = std::numeric_limits<size_t>::max();
        }
        size_t globalBest = CANDIDATES.size();
        size_t globalSize = std::numeric_limits<size_t>::max();
        for (size_t candidate = 0; candidate < CANDIDATES.size();
             ++candidate) {
            try {
                const size_t size =
                    compressed_size(globalSamples[candidate], sampleLevel);
                if (size < globalSize) {
                    globalSize = size;
                    globalBest = candidate;
                }
            } catch (const std::bad_alloc&) {
                throw;
            } catch (...) {
                // A failed candidate is simply not considered.
            }
        }
        if (globalBest != CANDIDATES.size() && globalSize < mixedSize) {
            modes.fill(CANDIDATES[globalBest]);
        }
    }
    return modes;
}

std::array<int, 7>
select_interlaced_modes(const Image& image, int level)
{
    return select_interlaced_modes_raster(
        image.raw.data(), image.width, image.height, image.rowBytes,
        image.bitDepth, image.channels, level);
}

bool
filter_needs_scratch(int mode)
{
    return mode == FILTER_BIGRAMS || mode == FILTER_BIGENT
        || mode == FILTER_RUN_LENGTH || mode == FILTER_CONDITIONAL_ENTROPY
        || mode == FILTER_LZ77 || mode == FILTER_LZ77_ENTROPY;
}

// Row decisions can be reused between heuristics that share a parse.  chosen
// skips scoring; counterpart (LZ77) or the bigram outputs receive the other
// heuristics' decisions while this candidate is encoded.  A candidate may be
// asked to produce both families at once; each shared analysis then still runs
// exactly once.
struct FilterPlan
{
    const uint8_t* chosen{ nullptr };
    uint8_t* counterpart{ nullptr };
    uint8_t* bigramsOut{ nullptr };
    uint8_t* bigentOut{ nullptr };
    uint8_t* conditionalOut{ nullptr };

    bool empty() const
    {
        return chosen == nullptr && counterpart == nullptr
            && bigramsOut == nullptr && bigentOut == nullptr
            && conditionalOut == nullptr;
    }
};

void
filter_group(const Image& image,
             const RowGroup& group,
             int filterMode,
             std::vector<uint8_t>& filtered,
             FilterScratch* reusable,
             const FilterPlan& plan)
{
    if (filterMode == FILTER_BRUTE && !plan.empty()) {
        throw std::runtime_error(
            "brute filter cannot participate in shared row decisions");
    }
    filtered.resize(group.filteredSize);
    const size_t bpp = bytes_per_pixel(image);
    const size_t stride = image.rowBytes + 1;
    if (filterMode == FILTER_BRUTE) {
        // Reusing several full rows as compression context is not worthwhile
        // for extremely wide images and would need a large scratch buffer.
        if (stride <= 16ULL * 1024U * 1024U) {
            filter_group_brute(image, group, filtered);
            return;
        }
        filterMode = FILTER_MIN_SUM;
    }

    auto filter_rows = [&](FilterScratch* scratch) {
        const bool produceBigramFamily = plan.bigramsOut != nullptr
            || plan.bigentOut != nullptr || plan.conditionalOut != nullptr;
        auto recordBigramFamily = [&](uint32_t y,
                                      const BigramFilter& decision) {
            if (plan.bigramsOut != nullptr) {
                plan.bigramsOut[y] = decision.bigrams;
            }
            if (plan.bigentOut != nullptr) {
                plan.bigentOut[y] = decision.bigent;
            }
            if (plan.conditionalOut != nullptr) {
                plan.conditionalOut[y] = decision.conditional;
            }
        };
        for (uint32_t r = 0; r < group.rows; ++r) {
            const uint32_t y = group.startRow + r;
            const uint8_t* row = image.raw.data()
                + static_cast<size_t>(y) * image.rowBytes;
            const uint8_t* previous = r == 0 ? nullptr : row - image.rowBytes;
            const uint8_t maxFilter = r == 0 ? 1 : 4;
            uint8_t filter;
            if (plan.chosen != nullptr) {
                filter = plan.chosen[y];
            } else if (plan.counterpart != nullptr) {
                if (scratch == nullptr) {
                    throw std::runtime_error("missing PNG filter scratch buffer");
                }
                const DualFilter both = choose_lz77_pair_filter(
                    row, previous, image.rowBytes, bpp, maxFilter, *scratch);
                if (filterMode == FILTER_LZ77) {
                    filter = both.coverage;
                    plan.counterpart[y] = both.entropy;
                } else if (filterMode == FILTER_LZ77_ENTROPY) {
                    filter = both.entropy;
                    plan.counterpart[y] = both.coverage;
                } else {
                    throw std::runtime_error(
                        "dual filter plan requires an LZ77 heuristic");
                }
                // The same candidate may also be the first bigram candidate.
                // Both families must then be analysed, or the later bigram
                // candidates would read their unset buffers.
                if (produceBigramFamily) {
                    const BigramFilter family = choose_bigram_family_filter(
                        row, previous, image.rowBytes, bpp, maxFilter, *scratch,
                        plan.conditionalOut != nullptr);
                    recordBigramFamily(y, family);
                }
            } else if (produceBigramFamily) {
                if (scratch == nullptr) {
                    throw std::runtime_error("missing PNG filter scratch buffer");
                }
                const BigramFilter both = choose_bigram_family_filter(
                    row, previous, image.rowBytes, bpp, maxFilter, *scratch,
                    plan.conditionalOut != nullptr);
                recordBigramFamily(y, both);
                if (filterMode == FILTER_BIGRAMS) {
                    filter = both.bigrams;
                } else if (filterMode == FILTER_BIGENT) {
                    filter = both.bigent;
                } else if (filterMode == FILTER_CONDITIONAL_ENTROPY) {
                    filter = both.conditional;
                } else {
                    throw std::runtime_error(
                        "bigram filter plan requires a bigram heuristic");
                }
            } else {
                filter = choose_filter(
                    row, previous, image.rowBytes, bpp, filterMode, r == 0,
                    scratch);
            }
            apply_filter(filtered.data() + static_cast<size_t>(r) * stride,
                         filter, row, previous, image.rowBytes, bpp);
        }
    };

    const bool needsScratch = plan.chosen == nullptr
        && (plan.counterpart != nullptr || filter_needs_scratch(filterMode));
    if (needsScratch) {
        FilterScratch local;
        FilterScratch* scratch = reusable != nullptr ? reusable : &local;
        scratch->prepare(stride);
        filter_rows(scratch);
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
               FilterScratch* scratch,
               const FilterPlan& plan,
               std::vector<uint8_t>& filtered,
               CompressedGroup& result)
{
    filter_group(image, group, filterMode, filtered, scratch, plan);
    result.adler = adler32_bytes(0, filtered.data(), filtered.size());
    result.uncompressedSize = filtered.size();
    compress_one(zs, filtered, last, result.data);
}

// Stream compressed row groups to `emit` in order.  Worker threads and their
// per-worker zlib/scratch state are created once for the whole image instead of
// once per batch.  A single wave buffer is reused; the main thread emits each
// wave before the workers start the next one.
template <typename Emit>
void
compress_groups(const Image& image,
                const std::vector<RowGroup>& groups,
                int level,
                int filterMode,
                const FilterPlan& plan,
                size_t threads,
                const Emit& emit)
{
    const size_t totalGroups = groups.size();
    size_t workers = std::min(std::max<size_t>(1, threads), totalGroups);
    size_t batchSize = std::max<size_t>(1, workers * 2);
    size_t maxGroup = 0;
    for (const RowGroup& group : groups) {
        maxGroup = std::max(maxGroup, group.filteredSize);
    }
    if (maxGroup != 0) {
        const size_t budget = std::max<size_t>(1, MAX_WAVE_BYTES / maxGroup);
        batchSize = std::min(batchSize, budget);
    }
    workers = std::min(workers, batchSize);
    const size_t waveCount = (totalGroups + batchSize - 1) / batchSize;

    if (workers <= 1) {
        FilterScratch scratch;
        std::vector<uint8_t> filtered;
        z_stream zs{};
        if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK) {
            throw std::runtime_error("deflateInit2 failed");
        }
        try {
            for (size_t i = 0; i < totalGroups; ++i) {
                CompressedGroup result;
                compress_group(image, groups[i], filterMode,
                               i + 1 == totalGroups, zs, &scratch, plan,
                               filtered, result);
                emit(i, result);
            }
        } catch (...) {
            deflateEnd(&zs);
            throw;
        }
        deflateEnd(&zs);
        return;
    }

    std::vector<CompressedGroup> buffer(batchSize);

    std::atomic<bool> failed{ false };
    std::mutex errorMutex;
    std::exception_ptr error;
    std::mutex syncMutex;
    std::condition_variable syncCondition;
    size_t generation = 0;
    size_t completed = 0;
    bool stop = false;

    auto worker = [&](size_t index) {
        FilterScratch scratch;
        std::vector<uint8_t> filtered;
        z_stream zs{};
        const bool usable =
            deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                         Z_DEFAULT_STRATEGY) == Z_OK;
        if (!usable) {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (!error) {
                error = std::make_exception_ptr(
                    std::runtime_error("deflateInit2 failed"));
            }
            failed.store(true);
        }
        for (size_t wave = 0; wave < waveCount; ++wave) {
            {
                std::unique_lock<std::mutex> lock(syncMutex);
                syncCondition.wait(lock, [&]() {
                    return stop || generation == wave + 1;
                });
                if (stop) {
                    break;
                }
            }
            if (usable && !failed.load()) {
                const size_t begin = wave * batchSize;
                const size_t count = std::min(batchSize, totalGroups - begin);
                for (size_t i = index; i < count && !failed.load();
                     i += workers) {
                    try {
                        compress_group(image, groups[begin + i], filterMode,
                                       begin + i + 1 == totalGroups, zs,
                                       &scratch, plan, filtered, buffer[i]);
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(errorMutex);
                        if (!error) {
                            error = std::current_exception();
                        }
                        failed.store(true);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(syncMutex);
                ++completed;
            }
            syncCondition.notify_all();
        }
        if (usable) {
            deflateEnd(&zs);
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(workers);
    auto shutdown_and_join = [&]() {
        {
            std::lock_guard<std::mutex> lock(syncMutex);
            stop = true;
        }
        syncCondition.notify_all();
        for (std::thread& thread : pool) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    };
    try {
        for (size_t i = 0; i < workers; ++i) {
            pool.emplace_back(worker, i);
        }
    } catch (...) {
        shutdown_and_join();
        throw;
    }

    try {
        for (size_t wave = 0; wave < waveCount; ++wave) {
            const size_t begin = wave * batchSize;
            const size_t count = std::min(batchSize, totalGroups - begin);
            {
                std::lock_guard<std::mutex> lock(syncMutex);
                generation = wave + 1;
                completed = 0;
            }
            syncCondition.notify_all();
            {
                std::unique_lock<std::mutex> lock(syncMutex);
                syncCondition.wait(lock, [&]() {
                    return stop || completed == workers;
                });
            }
            if (failed.load()) {
                break;
            }
            for (size_t i = 0; i < count; ++i) {
                emit(begin + i, buffer[i]);
            }
        }
    } catch (...) {
        shutdown_and_join();
        throw;
    }
    shutdown_and_join();
    if (error) {
        std::rethrow_exception(error);
    }
}

void
flush_output(FILE* out)
{
    if (std::fflush(out) != 0) {
        throw std::runtime_error("cannot flush output");
    }
}

void
sync_output(FILE* out)
{
#ifdef _WIN32
    if (_commit(_fileno(out)) != 0) {
        throw std::runtime_error("cannot sync output");
    }
#else
    if (::fsync(fileno(out)) != 0) {
        throw std::runtime_error("cannot sync output");
    }
#endif
}

#ifndef _WIN32
void
sync_parent_directory(const fs::path& path)
{
    fs::path parent = path.parent_path();
    if (parent.empty()) {
        parent = ".";
    }
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int descriptor = ::open(parent.string().c_str(), flags);
    if (descriptor >= 0) {
        (void)::fsync(descriptor);
        ::close(descriptor);
    }
}
#endif

void
write_ihdr(FILE* out, const Image& image, uint8_t interlace)
{
    uint8_t data[13];
    store_be32(data, image.width);
    store_be32(data + 4, image.height);
    data[8] = image.bitDepth;
    data[9] = image.colorType;
    data[10] = image.compression;
    data[11] = image.filterMethod;
    data[12] = interlace;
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
        descriptor = _wopen(tempPath.wstring().c_str(),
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

void
validate_image(const Image& image)
{
    const uint8_t channels = png_channels(image.colorType);
    if (channels == 0 || !png_valid_depth(image.colorType, image.bitDepth)) {
        throw std::runtime_error("invalid PNG color type or bit depth");
    }
    if (image.channels != channels) {
        throw std::runtime_error(
            "image channel count does not match its color type");
    }
    if (image.compression != 0 || image.filterMethod != 0) {
        throw std::runtime_error(
            "unsupported PNG compression or filter method");
    }
    if (image.interlace != 0) {
        throw std::runtime_error(
            "interlaced images must be de-interlaced before encoding");
    }
    if (image.colorType == 3) {
        const bool hasPalette = std::any_of(
            image.before.begin(), image.before.end(), [](const Chunk& chunk) {
                return std::memcmp(chunk.type.data(), "PLTE", 4) == 0;
            });
        if (!hasPalette) {
            throw std::runtime_error("palette image is missing its PLTE chunk");
        }
    }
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
    if (!image.animated) {
        if (!image.frames.empty()) {
            throw std::runtime_error("animation frames without acTL");
        }
        return;
    }
    if (image.frames.size() != image.animationFrames
        || image.frames.size() > MAX_ANIMATION_FRAMES) {
        throw std::runtime_error("APNG frame count does not match acTL");
    }
    uint64_t animationBytes = image.raw.size();
    for (size_t i = 0; i < image.frames.size(); ++i) {
        const AnimationFrame& frame = image.frames[i];
        if (frame.width == 0 || frame.height == 0
            || frame.x > image.width || frame.y > image.height
            || frame.width > image.width - frame.x
            || frame.height > image.height - frame.y) {
            throw std::runtime_error("invalid APNG frame bounds");
        }
        if (frame.disposeOp > 2 || frame.blendOp > 1) {
            throw std::runtime_error("invalid APNG frame operation");
        }
        if (frame.defaultImage) {
            if (i != 0 || frame.width != image.width
                || frame.height != image.height
                || frame.x != 0 || frame.y != 0) {
                throw std::runtime_error("invalid APNG default frame");
            }
            continue;
        }
        const uint64_t frameRowBytes = frame_row_bytes(image, frame);
        const uint64_t frameRawSize = frameRowBytes * frame.height;
        if (frame.raw.size() != frameRawSize) {
            throw std::runtime_error(
                "APNG frame data size does not match its rectangle");
        }
        if (frameRawSize > MAX_APNG_FRAME_BYTES
            || animationBytes + frameRawSize > MAX_RAW_BYTES) {
            throw std::runtime_error("APNG frames are too large");
        }
        animationBytes += frameRawSize;
    }
}

EncodeStats
encode_candidate(const fs::path& path,
                 const Image& image,
                 int filterMode,
                 const FilterPlan& plan,
                 const std::vector<RowGroup>& groups,
                 size_t chunkSize,
                 size_t poolThreads,
                 int level,
                 bool interlaced,
                 fs::path& temp)
{
    const size_t totalGroups = groups.size();
    const size_t threads = totalGroups == 1 ? 1 : poolThreads;

    FILE* out = create_temp_file(path, temp);

    EncodeStats stats;
    stats.chunks = interlaced ? 1 : totalGroups;
    try {
        write_all(out, PNG_SIGNATURE.data(), PNG_SIGNATURE.size());
        write_ihdr(out, image, interlaced ? 1 : image.interlace);
        for (const Chunk& chunk : image.before) {
            write_chunk(out, chunk.type.data(), chunk.data);
        }

        uint32_t sequence = 0;
        if (image.animated) {
            std::vector<uint8_t> actl(8);
            store_be32(actl.data(), static_cast<uint32_t>(image.frames.size()));
            store_be32(actl.data() + 4, image.animationPlays);
            write_chunk(out, "acTL", actl);
            if (!image.frames.empty() && image.frames.front().defaultImage) {
                const std::array<uint8_t, 26> fctl =
                    build_fctl(image.frames.front(), sequence++);
                write_chunk(out, "fcTL", fctl.data(), fctl.size());
            }
        }

        const uint8_t header = zlib_header(level);
        const uint8_t zlibHeader[2] = { 0x78, header };
        uLong adler = static_cast<uLong>(adler32_bytes(0, nullptr, 0));
        uint64_t idatOffset = 0;
        uint64_t totalUncompressed = 0;
        std::vector<PibpEntry> pibp;
        pibp.reserve(totalGroups);

        auto emit = [&](size_t index, const CompressedGroup& result) {
            adler = adler32_combine(adler, static_cast<uLong>(result.adler),
                                    static_cast<z_off_t>(result.uncompressedSize));
            totalUncompressed += result.uncompressedSize;
            if (result.data.size() > std::numeric_limits<uint32_t>::max()
                || result.uncompressedSize
                    > std::numeric_limits<uint32_t>::max()) {
                throw std::runtime_error("PNG row group is too large");
            }
            const bool first = index == 0;
            const bool last = index + 1 == totalGroups;
            const uint8_t* headerData = first ? zlibHeader : nullptr;
            const size_t headerSize = first ? sizeof(zlibHeader) : 0U;
            uint8_t trailer[4] = { 0, 0, 0, 0 };
            if (last) {
                store_be32(trailer, static_cast<uint32_t>(adler));
            }
            const size_t trailerSize = last ? sizeof(trailer) : 0U;
            const size_t payloadSize =
                headerSize + result.data.size() + trailerSize;
            if (idatOffset > MAX_COMPRESSED_BYTES
                || payloadSize > MAX_COMPRESSED_BYTES - idatOffset) {
                throw std::runtime_error("compressed PNG data is too large");
            }
            const uint64_t deflateOffset = idatOffset + (first ? 2U : 0U);
            pibp.push_back(PibpEntry{ deflateOffset,
                                      static_cast<uint32_t>(result.data.size()),
                                      static_cast<uint32_t>(result.uncompressedSize) });
            write_chunk_parts(out, "IDAT", {
                { headerData, headerSize },
                { result.data.data(), result.data.size() },
                { trailer, trailerSize },
            });
            idatOffset += payloadSize;
        };

        if (interlaced) {
            // Interlaced output is one continuous deflate stream: the pass
            // rows cannot be split into independently decodable chunks.
            // Filter and compress one pass at a time so the whole filtered
            // raster is never resident.
            std::array<int, 7> modes{};
            if (filterMode == FILTER_AUTO) {
                modes = select_interlaced_modes(image, level);
            } else {
                modes.fill(filterMode);
            }
            const std::array<PassLayout, 7> passes = adam7_layout(
                image.width, image.height, image.bitDepth, image.channels);
            size_t active = 0;
            for (const PassLayout& pass : passes) {
                if (pass.width != 0 && pass.height != 0) {
                    ++active;
                }
            }
            const size_t bpp = std::max<size_t>(
                1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U)
                       / 8U);
            z_stream zs{};
            if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                             Z_DEFAULT_STRATEGY) != Z_OK) {
                throw std::runtime_error("deflateInit2 failed");
            }
            std::vector<uint8_t> compressed;
            size_t used = 0;
            std::vector<uint8_t> passRaw;
            std::vector<uint8_t> passFiltered;
            FilterScratch scratch;
            scratch.prepare(image.rowBytes + 1);
            uint32_t singleAdler = adler32_bytes(0, nullptr, 0);
            try {
                for (size_t passIndex = 0; passIndex < passes.size();
                     ++passIndex) {
                    const PassLayout& pass = passes[passIndex];
                    if (pass.width == 0 || pass.height == 0) {
                        continue;
                    }
                    filter_one_pass(
                        image.raw.data(), image.rowBytes, image.bitDepth,
                        image.channels, pass, bpp, modes[passIndex], scratch,
                        passRaw, passFiltered);
                    singleAdler = adler32_bytes(
                        singleAdler, passFiltered.data(),
                        passFiltered.size());
                    --active;
                    compress_stream(
                        zs, passFiltered.data(), passFiltered.size(),
                        active == 0 ? Z_FINISH : Z_NO_FLUSH, compressed, used);
                }
            } catch (...) {
                deflateEnd(&zs);
                throw;
            }
            deflateEnd(&zs);
            compressed.resize(used);
            uint8_t trailer[4];
            store_be32(trailer, singleAdler);
            const size_t payloadSize =
                sizeof(zlibHeader) + compressed.size() + sizeof(trailer);
            if (payloadSize > MAX_COMPRESSED_BYTES) {
                throw std::runtime_error("compressed PNG data is too large");
            }
            write_chunk_parts(out, "IDAT", {
                { zlibHeader, sizeof(zlibHeader) },
                { compressed.data(), compressed.size() },
                { trailer, sizeof(trailer) },
            });
        } else if (totalGroups == 1) {
            // Small images and --cutoff images skip the thread pool.  The
            // whole filtered raster is available, so use the complete-stream
            // compressor instead of zlib's sync-flush chunk API.
            CompressedGroup result;
            FilterScratch scratch;
            std::vector<uint8_t> filtered;
            filter_group(image, groups[0], filterMode, filtered, &scratch,
                         plan);
            result.adler =
                adler32_bytes(0, filtered.data(), filtered.size());
            result.uncompressedSize = filtered.size();
            RawCompressor compressor(level);
            compressor.compress(filtered.data(), filtered.size(),
                                result.data);
            emit(0, result);
        } else {
            compress_groups(image, groups, level, filterMode, plan, threads,
                            emit);
        }

        // Keep non-APNG trailing ancillary data in place.  Frames are written
        // before them so fcTL/fdAT stay grouped directly after IDAT.
        if (image.animated) {
            std::vector<size_t> frameIndices;
            frameIndices.reserve(image.frames.size());
            for (size_t i = 0; i < image.frames.size(); ++i) {
                if (!image.frames[i].defaultImage) {
                    frameIndices.push_back(i);
                }
            }
            auto build_frame_data = [&](const AnimationFrame& frame,
                                        FilterScratch& scratch,
                                        RawCompressor& compressor,
                                        std::vector<uint8_t>& filtered,
                                        std::vector<uint8_t>& fdat) {
                if (interlaced) {
                    const size_t frameBytes = frame_row_bytes(image, frame);
                    std::array<int, 7> modes{};
                    if (filterMode == FILTER_AUTO) {
                        modes = select_interlaced_modes_raster(
                            frame.raw.data(), frame.width, frame.height,
                            frameBytes, image.bitDepth, image.channels,
                            level);
                    } else {
                        modes.fill(filterMode);
                    }
                    filter_raster_interlaced(
                        frame.raw.data(), frame.width, frame.height,
                        frameBytes, image.bitDepth, image.channels, modes,
                        filtered);
                } else {
                    filter_frame(image, frame, filterMode, scratch, filtered);
                }
                build_fdat(compressor, filtered, level, fdat);
            };

            const size_t frameCount = frameIndices.size();
            size_t workers = 1;
            if (frameCount > 1 && poolThreads > 1) {
                uint64_t maxFrameBytes = 0;
                for (size_t index : frameIndices) {
                    const AnimationFrame& frame = image.frames[index];
                    const uint64_t bytes = static_cast<uint64_t>(
                        frame_row_bytes(image, frame)) * frame.height;
                    maxFrameBytes = std::max(maxFrameBytes, bytes);
                }
                constexpr size_t MAX_FRAME_ENCODE_WORK_BYTES =
                    256ULL * 1024U * 1024U;
                size_t memoryWorkers = 1;
                if (maxFrameBytes != 0) {
                    memoryWorkers = static_cast<size_t>(std::max<uint64_t>(
                        1, MAX_FRAME_ENCODE_WORK_BYTES / maxFrameBytes));
                }
                workers = std::min<size_t>(
                    frameCount, std::min(poolThreads, memoryWorkers));
            }

            if (workers <= 1) {
                FilterScratch frameScratch;
                RawCompressor frameCompressor(level);
                std::vector<uint8_t> frameFiltered;
                std::vector<uint8_t> encoded;
                uint64_t fdatBytes = 0;
                for (size_t index : frameIndices) {
                    const AnimationFrame& frame = image.frames[index];
                    build_frame_data(frame, frameScratch, frameCompressor,
                                     frameFiltered, encoded);
                    const uint64_t encodedSize = encoded.size();
                    if (encodedSize > MAX_COMPRESSED_BYTES
                        || fdatBytes > MAX_APNG_COMPRESSED_BYTES
                        || encodedSize
                            > MAX_APNG_COMPRESSED_BYTES - fdatBytes) {
                        throw std::runtime_error(
                            "compressed APNG frame data is too large");
                    }
                    fdatBytes += encodedSize;
                    const std::array<uint8_t, 26> fctl =
                        build_fctl(frame, sequence++);
                    write_chunk(out, "fcTL", fctl.data(), fctl.size());
                    write_fdat(out, encoded, sequence);
                }
            } else {
                struct FrameResult
                {
                    bool ready{ false };
                    std::vector<uint8_t> data;
                };
                std::vector<FrameResult> results(frameCount);
                std::mutex frameMutex;
                std::condition_variable workCondition;
                std::condition_variable resultCondition;
                size_t nextFrame = 0;
                size_t consumed = 0;
                const size_t maxAhead = workers;
                bool stopFrames = false;
                bool frameFailed = false;
                std::exception_ptr frameError;
                uint64_t totalFdatBytes = 0;
                std::vector<std::vector<uint8_t>> freeBuffers;
                freeBuffers.reserve(workers);

                auto worker = [&]() {
                    try {
                        FilterScratch scratch;
                        RawCompressor compressor(level);
                        std::vector<uint8_t> filtered;
                        for (;;) {
                            size_t pos = 0;
                            std::vector<uint8_t> encoded;
                            {
                                std::unique_lock<std::mutex> lock(frameMutex);
                                workCondition.wait(lock, [&]() {
                                    return stopFrames || frameFailed
                                        || (nextFrame < frameCount
                                            && nextFrame
                                                < consumed + maxAhead);
                                });
                                if (stopFrames || frameFailed
                                    || nextFrame >= frameCount) {
                                    break;
                                }
                                pos = nextFrame++;
                                if (!freeBuffers.empty()) {
                                    encoded = std::move(freeBuffers.back());
                                    freeBuffers.pop_back();
                                }
                            }
                            try {
                                const AnimationFrame& frame =
                                    image.frames[frameIndices[pos]];
                                build_frame_data(frame, scratch, compressor,
                                                 filtered, encoded);
                                const uint64_t encodedSize = encoded.size();
                                {
                                    std::lock_guard<std::mutex> lock(
                                        frameMutex);
                                    if (frameFailed) {
                                        break;
                                    }
                                    if (encodedSize > MAX_COMPRESSED_BYTES
                                        || totalFdatBytes
                                            > MAX_APNG_COMPRESSED_BYTES
                                        || encodedSize
                                            > MAX_APNG_COMPRESSED_BYTES
                                                - totalFdatBytes) {
                                        throw std::runtime_error(
                                            "compressed APNG frame data "
                                            "is too large");
                                    }
                                    totalFdatBytes += encodedSize;
                                    results[pos].data = std::move(encoded);
                                    results[pos].ready = true;
                                }
                                resultCondition.notify_all();
                            } catch (...) {
                                std::lock_guard<std::mutex> lock(frameMutex);
                                if (!frameError) {
                                    frameError = std::current_exception();
                                }
                                frameFailed = true;
                                resultCondition.notify_all();
                                workCondition.notify_all();
                                break;
                            }
                        }
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(frameMutex);
                        if (!frameError) {
                            frameError = std::current_exception();
                        }
                        frameFailed = true;
                        resultCondition.notify_all();
                        workCondition.notify_all();
                    }
                };

                std::vector<std::thread> workerPool;
                workerPool.reserve(workers);
                auto stop_and_join = [&]() {
                    {
                        std::lock_guard<std::mutex> lock(frameMutex);
                        stopFrames = true;
                    }
                    workCondition.notify_all();
                    for (std::thread& thread : workerPool) {
                        if (thread.joinable()) {
                            thread.join();
                        }
                    }
                    workerPool.clear();
                };
                try {
                    for (size_t i = 0; i < workers; ++i) {
                        workerPool.emplace_back(worker);
                    }
                } catch (...) {
                    stop_and_join();
                    throw;
                }
                try {
                    for (size_t pos = 0; pos < frameCount; ++pos) {
                        std::vector<uint8_t> encoded;
                        bool failed = false;
                        {
                            std::unique_lock<std::mutex> lock(frameMutex);
                            resultCondition.wait(lock, [&]() {
                                return frameFailed || results[pos].ready;
                            });
                            if (frameFailed) {
                                failed = true;
                            } else {
                                encoded = std::move(results[pos].data);
                                consumed = pos + 1;
                            }
                        }
                        workCondition.notify_all();
                        if (failed) {
                            break;
                        }
                        const AnimationFrame& frame =
                            image.frames[frameIndices[pos]];
                        const std::array<uint8_t, 26> fctl =
                            build_fctl(frame, sequence++);
                        write_chunk(out, "fcTL", fctl.data(), fctl.size());
                        write_fdat(out, encoded, sequence);
                        {
                            std::lock_guard<std::mutex> lock(frameMutex);
                            freeBuffers.push_back(std::move(encoded));
                        }
                    }
                } catch (...) {
                    stop_and_join();
                    throw;
                }
                stop_and_join();
                if (frameError) {
                    std::rethrow_exception(frameError);
                }
            }
        }
        for (const Chunk& chunk : image.after) {
            write_chunk(out, chunk.type.data(), chunk.data);
        }
        if (!interlaced && totalGroups > 1) {
            const std::vector<uint8_t> data =
                build_pibp(pibp, chunkSize,
                           static_cast<size_t>(totalUncompressed));
            write_chunk(out, "piBP", data);
        }
        write_chunk(out, "IEND", nullptr, 0);
        flush_output(out);
        sync_output(out);
        if (std::fclose(out) != 0) {
            out = nullptr;
            throw std::runtime_error("cannot close output");
        }
        out = nullptr;

        std::error_code sizeError;
        const uintmax_t outputBytes = fs::file_size(temp, sizeError);
        if (sizeError) {
            throw std::runtime_error("cannot inspect output size: "
                                     + sizeError.message());
        }
        stats.outputBytes = static_cast<size_t>(outputBytes);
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

}  // namespace

bool
reduce_to_palette(Image& image)
{
    return reduce_to_palette_impl(image);
}

EncodeStats
write_png(const fs::path& path, const Image& image, const EncodeOptions& options)
{
    initialize_backends();
    validate_image(image);

    std::vector<int> requested = options.filters;
    if (requested.empty()) {
        requested.push_back(options.filter);
    }
    for (int mode : requested) {
        if (mode < FILTER_NONE || mode > FILTER_AUTO) {
            throw std::runtime_error("invalid filter strategy");
        }
    }

    const size_t chunkSize = std::min(MAX_CHUNK,
        std::max<size_t>(4096, options.chunkSize == 0 ? MAX_CHUNK : options.chunkSize));
    const size_t cutoff = std::min(MAX_CHUNK, options.cutoff);
    const size_t poolThreads = thread_count(options.threads);
    const int level = std::max(0, std::min(9, options.level));
    std::vector<RowGroup> groups;
    if (!options.interlace) {
        groups = make_groups(image, chunkSize, cutoff);
        if (groups.size() > MAX_PIBP_ENTRIES) {
            throw std::runtime_error(
                "PNG row group count exceeds the piBP limit");
        }
    }
    const bool wantsAuto =
        std::find(requested.begin(), requested.end(), FILTER_AUTO)
        != requested.end();
    if (wantsAuto && !options.interlace) {
        const int selected = select_filter(image, groups, level, poolThreads);
        for (int& mode : requested) {
            if (mode == FILTER_AUTO) {
                mode = selected;
            }
        }
    }

    // Duplicates would only encode the same bytes twice.
    std::vector<int> modes;
    modes.reserve(requested.size());
    for (int mode : requested) {
        if (std::find(modes.begin(), modes.end(), mode) == modes.end()) {
            modes.push_back(mode);
        }
    }

    // lz77 and lz77entropy share one greedy parse.  The first of the two is
    // encoded normally while also recording the other heuristic's row
    // decisions; the second then only applies filters.
    std::vector<uint8_t> sharedDecisions;
    size_t decisionProducer = modes.size();
    size_t decisionConsumer = modes.size();
    const auto lz77It = std::find(modes.begin(), modes.end(), FILTER_LZ77);
    const auto lz77EntropyIt = std::find(modes.begin(), modes.end(),
                                         FILTER_LZ77_ENTROPY);
    if (lz77It != modes.end() && lz77EntropyIt != modes.end()) {
        sharedDecisions.assign(image.height, 0);
        const size_t lz77Index =
            static_cast<size_t>(lz77It - modes.begin());
        const size_t lz77EntropyIndex =
            static_cast<size_t>(lz77EntropyIt - modes.begin());
        decisionProducer = std::min(lz77Index, lz77EntropyIndex);
        decisionConsumer = std::max(lz77Index, lz77EntropyIndex);
    }

    // bigrams, bigent and conditionalentropy share one pair-count pass.  The
    // earliest of them records every requested decision; the others only
    // apply filters.
    std::vector<uint8_t> bigramDecisions;
    std::vector<uint8_t> bigentDecisions;
    std::vector<uint8_t> conditionalDecisions;
    size_t bigramProducer = modes.size();
    bool wantBigrams = false;
    bool wantBigent = false;
    bool wantConditional = false;
    for (size_t i = 0; i < modes.size(); ++i) {
        if (modes[i] == FILTER_BIGRAMS) {
            wantBigrams = true;
            bigramProducer = std::min(bigramProducer, i);
        } else if (modes[i] == FILTER_BIGENT) {
            wantBigent = true;
            bigramProducer = std::min(bigramProducer, i);
        } else if (modes[i] == FILTER_CONDITIONAL_ENTROPY) {
            wantConditional = true;
            bigramProducer = std::min(bigramProducer, i);
        }
    }
    const size_t bigramFamily = static_cast<size_t>(wantBigrams)
        + static_cast<size_t>(wantBigent)
        + static_cast<size_t>(wantConditional);
    if (bigramFamily >= 2) {
        if (wantBigrams) {
            bigramDecisions.assign(image.height, 0);
        }
        if (wantBigent) {
            bigentDecisions.assign(image.height, 0);
        }
        if (wantConditional) {
            conditionalDecisions.assign(image.height, 0);
        }
    } else {
        bigramProducer = modes.size();
    }

    std::vector<fs::path> temps;
    std::vector<EncodeStats> results;
    temps.reserve(modes.size());
    results.reserve(modes.size());
    size_t best = 0;
    try {
        for (size_t i = 0; i < modes.size(); ++i) {
            fs::path temp;
            FilterPlan plan;
            // A candidate is either an LZ77 producer or a bigram producer, so
            // the two families land on different candidates here.  filter_group
            // still supports a plan that asks one candidate to produce both.
            if (i == decisionProducer) {
                plan.counterpart = sharedDecisions.data();
            } else if (i == decisionConsumer) {
                plan.chosen = sharedDecisions.data();
            }
            if (bigramFamily >= 2) {
                if (i == bigramProducer) {
                    if (wantBigrams) {
                        plan.bigramsOut = bigramDecisions.data();
                    }
                    if (wantBigent) {
                        plan.bigentOut = bigentDecisions.data();
                    }
                    if (wantConditional) {
                        plan.conditionalOut = conditionalDecisions.data();
                    }
                } else if (modes[i] == FILTER_BIGRAMS) {
                    plan.chosen = bigramDecisions.data();
                } else if (modes[i] == FILTER_BIGENT) {
                    plan.chosen = bigentDecisions.data();
                } else if (modes[i] == FILTER_CONDITIONAL_ENTROPY) {
                    plan.chosen = conditionalDecisions.data();
                }
            }
            const EncodeStats stats = encode_candidate(
                path, image, modes[i], plan, groups, chunkSize,
                poolThreads, level, options.interlace, temp);
            try {
                temps.push_back(std::move(temp));
            } catch (...) {
                std::error_code ignored;
                fs::remove(temp, ignored);
                throw;
            }
            results.push_back(stats);
            if (results[i].outputBytes < results[best].outputBytes) {
                best = i;
            }
        }
    } catch (...) {
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
        throw;
    }

    std::error_code renameError;
#ifdef _WIN32
    if (!MoveFileExW(temps[best].wstring().c_str(), path.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        renameError = std::error_code(static_cast<int>(GetLastError()),
                                      std::system_category());
    }
#else
    fs::rename(temps[best], path, renameError);
#endif
    if (renameError) {
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
        throw std::runtime_error("cannot replace '" + path.string()
                                 + "': " + renameError.message());
    }
#ifndef _WIN32
    sync_parent_directory(path);
#endif
    for (size_t i = 0; i < temps.size(); ++i) {
        if (i != best) {
            std::error_code ignored;
            fs::remove(temps[i], ignored);
        }
    }

    if (options.verbose) {
        if (image.deinterlaced) {
            std::fprintf(stderr, "interlace: Adam7 input de-interlaced\n");
        }
        if (options.interlace) {
            std::fprintf(stderr, "interlace: writing Adam7 output\n");
        }
        if (image.animated) {
            std::fprintf(stderr, "apng: %u animation frame%s re-encoded\n",
                         image.animationFrames,
                         image.animationFrames == 1 ? "" : "s");
        }
        std::fprintf(stderr, "filter: %s", filter_name(modes[best]));
        if (modes.size() > 1) {
            std::fprintf(stderr, " (best of %zu)", modes.size());
        }
        std::fputc('\n', stderr);
        std::fprintf(stderr,
                     "%s: %ux%u, %zu chunk%s, %s -> %s (%.3fx)\n",
                     path.string().c_str(), image.width, image.height,
                     results[best].chunks,
                     results[best].chunks == 1 ? "" : "s",
                     format_size(image.raw.size()).c_str(),
                     format_size(results[best].outputBytes).c_str(),
                     results[best].outputBytes == 0 ? 0.0
                         : static_cast<double>(image.raw.size())
                             / results[best].outputBytes);
    }
    return results[best];
}

}  // namespace pibp
