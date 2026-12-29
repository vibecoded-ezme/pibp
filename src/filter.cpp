#include "filter.hpp"
#include "deflate_ops.hpp"
#include "internal_error.hpp"
#include "png.hpp"
#include "worker.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "allocator.hpp"
namespace pibp
{
struct BruteFilterScratch
{
    pibp::Vector<uint8_t> line;
    pibp::Vector<uint8_t> bestLine;
    pibp::Vector<uint8_t> context;
    pibp::Vector<uint8_t> compressed;
    pibp::UniquePtr<StreamCompressor> compressor;
};

FilterScratch::FilterScratch() = default;
FilterScratch::~FilterScratch() = default;

namespace
{
size_t
bytes_per_pixel(const Image& image)
{
    return std::max<size_t>(
        1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U) / 8U);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline uint8_t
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

// The MSAD (MinSum) heuristic lives in filter.cpp / filter_scalar.cpp with
// SIMD backends in filter_x86.cpp and filter_neon.cpp.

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
// load into a constant offset, so GCC and Clang both auto-vectorize the Sub,
// Up, Average, and no-previous-row Paeth loops (16-byte vectors on baseline
// x86-64 SSE2 and AArch64 NEON).  Explicit SIMD kernels were measured for
// these simple filters: SSE2 kernels were slower than the auto-vectorized
// loops for Sub/Up, while AVX2 kernels were 8-30% faster in isolation but
// had no measurable end-to-end effect (memory-bound, within noise).  They
// stay as template loops rather than adding explicit kernels.
// Bpp == 0 keeps the generic runtime path.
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
            paeth_filter_row(dst, row, previous, rowBytes, stride);
            break;
        default:
            pibp::raise(PIBP_INVALID_ARGUMENT, "invalid PNG filter");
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
// heuristic).  This pass is already fused: it computes all candidate bytes
// and updates their five histograms in one scan of the row.  `maxFilter` is 1
// at an independent chunk boundary (None/Sub only) and 4 on interior rows.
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

// Candidate rows are produced by apply_filter and then scored from
// scratch.line.  Fusing scalar byte generation into the table-driven bigram
// loops was measured to be slower under GCC (bigrams ~0.84x, bigent ~0.63x,
// conditional entropy ~0.89x, and 0.70x for the combined plan) because it
// loses the SIMD/auto-vectorized filter kernels and the two-pair unroll in
// the pair-table pass.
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

// Score a filtered row by the number of byte-to-byte transitions.  Counting
// eight adjacent bytes per word avoids the narrow i8 compare-accumulate that
// Clang leaves at 2 elements wide; batches cap each byte lane at 255.
uint64_t
count_row_transitions(const uint8_t* data, size_t rowBytes)
{
    uint64_t score = rowBytes == 0 ? 0 : 1;
    size_t i = 1;
    constexpr uint64_t HIGH = 0x8080808080808080ULL;
    constexpr uint64_t LOW7 = 0x7F7F7F7F7F7F7F7FULL;
    while (i + 8 <= rowBytes) {
        const size_t batch = std::min<size_t>((rowBytes - i) / 8, 255);
        uint64_t counts = 0;
        for (size_t b = 0; b < batch; ++b, i += 8) {
            uint64_t current = 0;
            uint64_t previous = 0;
            std::memcpy(&current, data + i, sizeof(current));
            std::memcpy(&previous, data + i - 1, sizeof(previous));
            const uint64_t diff = current ^ previous;
            const uint64_t nonzero = (((diff & LOW7) + LOW7) | diff) & HIGH;
            counts += nonzero >> 7;
        }
        counts = (counts & 0x00FF00FF00FF00FFULL)
            + ((counts >> 8) & 0x00FF00FF00FF00FFULL);
        counts = (counts & 0x0000FFFF0000FFFFULL)
            + ((counts >> 16) & 0x0000FFFF0000FFFFULL);
        score += (counts & 0xFFFFFFFFULL) + (counts >> 32);
    }
    for (; i < rowBytes; ++i) {
        score += data[i] != data[i - 1] ? 1U : 0U;
    }
    return score;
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
        const uint64_t score = count_row_transitions(
            scratch.line.data() + 1, rowBytes);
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
// conditionalentropy excludes it.  The byte histogram counts each pair's
// first (left) byte once, which is the X marginal used by S(pairs) - S(X);
// adding the tag bigram back reproduces every original pair score exactly.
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
        std::array<uint32_t, 256> byteCounts;
        if (needConditional) {
            byteCounts.fill(0);
        }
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
        const int64_t conditionalScore = needConditional
            ? static_cast<int64_t>(pairScore)
                - static_cast<int64_t>(histogram_score(byteCounts))
            : 0;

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
            if (needConditional && conditionalScore > bestConditional) {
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
            pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
        }
        return choose_bigram_filter(row, previous, rowBytes, bpp, maxFilter,
                                    mode, *scratch);
    }
    if (mode == FILTER_RUN_LENGTH) {
        if (scratch == nullptr) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
        }
        return choose_run_length_filter(row, previous, rowBytes, bpp,
                                        maxFilter, *scratch);
    }
    if (mode == FILTER_CONDITIONAL_ENTROPY) {
        if (scratch == nullptr) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
        }
        return choose_conditional_entropy_filter(row, previous, rowBytes, bpp,
                                                 maxFilter, *scratch);
    }
    if (mode == FILTER_LZ77) {
        if (scratch == nullptr) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
        }
        return choose_lz77_filter(row, previous, rowBytes, bpp, maxFilter,
                                  *scratch);
    }
    if (mode == FILTER_LZ77_ENTROPY) {
        if (scratch == nullptr) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
        }
        return choose_lz77_entropy_filter(row, previous, rowBytes, bpp,
                                          maxFilter, *scratch);
    }
    pibp::raise(PIBP_INVALID_ARGUMENT, "invalid PNG filter strategy");
}

pibp::UniquePtr<StreamCompressor>
make_sampling_compressor(int level)
{
    try {
        return pibp::make_unique_custom<StreamCompressor>(
            level, deflate::cap_stream_finish);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (...) {
        return nullptr;
    }
}

size_t
compressed_size(StreamCompressor& compressor,
                const pibp::Vector<uint8_t>& data,
                pibp::Vector<uint8_t>& output)
{
    compress_filtered_segment(compressor, data, true, output);
    return output.size();
}

BruteFilterScratch&
brute_scratch(FilterScratch& scratch)
{
    if (!scratch.brute) {
        scratch.brute = pibp::make_unique_custom<BruteFilterScratch>();
    }
    BruteFilterScratch& state = *scratch.brute;
    if (!state.compressor) {
        state.compressor = pibp::make_unique_custom<StreamCompressor>(
            BRUTE_LEVEL, deflate::cap_stream_finish);
    }
    return state;
}

void
filter_rows_brute(const uint8_t* raw,
                  uint32_t rows,
                  size_t rowBytes,
                  size_t bpp,
                  bool boundaryStart,
                  pibp::Vector<uint8_t>& filtered,
                  FilterScratch& scratch)
{
    const size_t stride = rowBytes + 1;
    const size_t contextLimit = static_cast<size_t>(BRUTE_LINES - 1) * stride;
    filtered.resize(static_cast<size_t>(rows) * stride);
    BruteFilterScratch& state = brute_scratch(scratch);
    pibp::Vector<uint8_t>& line = state.line;
    pibp::Vector<uint8_t>& bestLine = state.bestLine;
    pibp::Vector<uint8_t>& context = state.context;
    pibp::Vector<uint8_t>& compressed = state.compressed;
    if (line.size() != stride) {
        line.resize(stride);
    }
    if (bestLine.size() != stride) {
        bestLine.resize(stride);
    }
    context.reserve(contextLimit + stride);
    StreamCompressor& compressor = *state.compressor;
    for (uint32_t r = 0; r < rows; ++r) {
        const uint8_t* row = raw + static_cast<size_t>(r) * rowBytes;
        const uint8_t* previous = r == 0 ? nullptr : row - rowBytes;
        const uint8_t maxFilter = (r == 0 && boundaryStart) ? 1 : 4;
        size_t bestSize = std::numeric_limits<size_t>::max();
        const size_t written = static_cast<size_t>(r) * stride;
        // Include a few previously chosen lines so DEFLATE can see the
        // same context it will see in the final stream.  Build the shared
        // prefix once; each candidate only appends its own line.
        const size_t tail = std::min(written, contextLimit);
        context.resize(tail + stride);
        if (tail != 0) {
            std::memcpy(context.data(),
                        filtered.data() + written - tail, tail);
        }
        for (uint8_t filter = 0; filter <= maxFilter; ++filter) {
            apply_filter(line.data(), filter, row, previous,
                         rowBytes, bpp);
            std::memcpy(context.data() + tail, line.data(), stride);
            compress_filtered_segment(compressor, context, true, compressed);
            const size_t compressedSize = compressed.size();
            if (compressedSize < bestSize) {
                bestSize = compressedSize;
                bestLine.swap(line);
            }
        }
        std::memcpy(filtered.data() + written, bestLine.data(), stride);
    }
}

void
filter_group_brute(const Image& image,
                   const RowGroup& group,
                   size_t bpp,
                   pibp::Vector<uint8_t>& filtered,
                   FilterScratch& scratch)
{
    filter_rows_brute(
        image.raw.data() + static_cast<size_t>(group.startRow) * image.rowBytes,
        group.rows, image.rowBytes, bpp, true, filtered, scratch);
}

template <size_t PixelBytes>
void
gather_pixels(const uint8_t* raw,
              size_t rowBytes,
              const PassLayout& pass,
              uint8_t* passRaw)
{
    const size_t first = static_cast<size_t>(pass.x0) * PixelBytes;
    const size_t step = static_cast<size_t>(pass.dx) * PixelBytes;
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint32_t y = pass.y0 + py * pass.dy;
        const uint8_t* src = raw + static_cast<size_t>(y) * rowBytes + first;
        uint8_t* dst = passRaw + static_cast<size_t>(py) * pass.rowBytes;
        for (uint32_t px = 0; px < pass.width; ++px) {
            std::memcpy(dst, src, PixelBytes);
            src += step;
            dst += PixelBytes;
        }
    }
}

// Copy one Adam7 pass out of a raster.  Sub-byte destinations are zeroed so
// pixels can be packed with OR.
void
gather_pass(const uint8_t* raw,
            size_t rowBytes,
            uint8_t bitDepth,
            uint8_t channels,
            const PassLayout& pass,
            RawBuffer& passRaw)
{
    const size_t passBytes = pass.rowBytes * static_cast<size_t>(pass.height);
    if (bitDepth >= 8) {
        passRaw.resize(passBytes);
        const size_t pixelBytes =
            static_cast<size_t>(channels) * bitDepth / 8U;
        if (pass.dx == 1) {
            for (uint32_t py = 0; py < pass.height; ++py) {
                const uint32_t y = pass.y0 + py * pass.dy;
                std::memcpy(passRaw.data()
                                + static_cast<size_t>(py) * pass.rowBytes,
                            raw + static_cast<size_t>(y) * rowBytes,
                            static_cast<size_t>(pass.width) * pixelBytes);
            }
            return;
        }
        switch (pixelBytes) {
            case 1:
                gather_pixels<1>(raw, rowBytes, pass, passRaw.data());
                return;
            case 2:
                gather_pixels<2>(raw, rowBytes, pass, passRaw.data());
                return;
            case 3:
                gather_pixels<3>(raw, rowBytes, pass, passRaw.data());
                return;
            case 4:
                gather_pixels<4>(raw, rowBytes, pass, passRaw.data());
                return;
            case 6:
                gather_pixels<6>(raw, rowBytes, pass, passRaw.data());
                return;
            default:
                gather_pixels<8>(raw, rowBytes, pass, passRaw.data());
                return;
        }
    }

    passRaw.assign(passBytes, 0);
    if (pass.dx == 1) {
        const uint64_t rowBits = static_cast<uint64_t>(pass.width)
            * channels * bitDepth;
        const unsigned usedBits = static_cast<unsigned>(rowBits % 8U);
        const uint8_t mask = usedBits == 0
            ? static_cast<uint8_t>(0xFFU)
            : static_cast<uint8_t>(0xFFU << (8U - usedBits));
        for (uint32_t py = 0; py < pass.height; ++py) {
            const uint32_t y = pass.y0 + py * pass.dy;
            uint8_t* dst = passRaw.data()
                + static_cast<size_t>(py) * pass.rowBytes;
            std::memcpy(dst, raw + static_cast<size_t>(y) * rowBytes,
                        pass.rowBytes);
            if (usedBits != 0) {
                dst[pass.rowBytes - 1U] &= mask;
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
                  const RawBuffer& passRaw,
                  pibp::Vector<uint8_t>& filtered,
                  FilterScratch& scratch)
{
    const size_t stride = pass.rowBytes + 1;
    const size_t contextLimit = static_cast<size_t>(BRUTE_LINES - 1) * stride;
    const size_t base = filtered.size();
    filtered.resize(base + static_cast<size_t>(pass.height) * stride);
    BruteFilterScratch& state = brute_scratch(scratch);
    pibp::Vector<uint8_t>& line = state.line;
    pibp::Vector<uint8_t>& bestLine = state.bestLine;
    pibp::Vector<uint8_t>& context = state.context;
    pibp::Vector<uint8_t>& compressed = state.compressed;
    if (line.size() != stride) {
        line.resize(stride);
    }
    if (bestLine.size() != stride) {
        bestLine.resize(stride);
    }
    context.reserve(contextLimit + stride);
    StreamCompressor& compressor = *state.compressor;
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint8_t* row = passRaw.data()
            + static_cast<size_t>(py) * pass.rowBytes;
        const uint8_t* previous = py == 0 ? nullptr : row - pass.rowBytes;
        size_t bestSize = std::numeric_limits<size_t>::max();
        const size_t written = static_cast<size_t>(py) * stride;
        const size_t tail = std::min(written, contextLimit);
        context.resize(tail + stride);
        if (tail != 0) {
            std::memcpy(context.data(),
                        filtered.data() + base + written - tail, tail);
        }
        for (uint8_t filter = 0; filter <= 4; ++filter) {
            apply_filter(line.data(), filter, row, previous,
                         pass.rowBytes, bpp);
            std::memcpy(context.data() + tail, line.data(), stride);
            compress_filtered_segment(compressor, context, true, compressed);
            const size_t compressedSize = compressed.size();
            if (compressedSize < bestSize) {
                bestSize = compressedSize;
                bestLine.swap(line);
            }
        }
        std::copy(bestLine.begin(), bestLine.end(),
                  filtered.begin() + static_cast<std::ptrdiff_t>(
                      base + static_cast<size_t>(py) * stride));
    }
}

bool
filter_needs_scratch(int mode)
{
    return mode == FILTER_BIGRAMS || mode == FILTER_BIGENT
        || mode == FILTER_RUN_LENGTH || mode == FILTER_CONDITIONAL_ENTROPY
        || mode == FILTER_LZ77 || mode == FILTER_LZ77_ENTROPY;
}
}  // namespace

void
compress_filtered_segment(StreamCompressor& compressor,
                          const pibp::Vector<uint8_t>& filtered,
                          bool last,
                          pibp::Vector<uint8_t>& output)
{
    const size_t inputSize = filtered.size();
    if (inputSize > std::numeric_limits<uint32_t>::max() / 2U) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "PNG row group is too large");
    }
    const result reset = compressor.reset();
    if (reset != result::ok) {
        pibp::raise(PIBP_ERROR, "cannot reset compression backend");
    }
    size_t bound = 0;
    const result bound_status = compressor.bound(inputSize, &bound);
    if (bound_status == result::ok
        && bound <= std::numeric_limits<size_t>::max() - 64U) {
        const size_t needed = std::max<size_t>(bound + 64U, 64U);
        if (output.size() < needed) {
            output.resize(needed);
        }
    } else if (output.empty()) {
        output.resize(64ULL * 1024U);
    }

    const flush_mode flush = last ? flush_mode::finish : flush_mode::sync;
    size_t input_offset = 0;
    size_t output_offset = 0;
    for (;;) {
        if (output_offset == output.size()) {
            const size_t used = output_offset;
            if (used >= MAX_COMPRESSED_BYTES) {
                pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG chunk is too large");
            }
            size_t next_size =
                used > (std::numeric_limits<size_t>::max() / 2U)
                ? used + (1U << 20) : used * 2U;
            if (next_size > MAX_COMPRESSED_BYTES) {
                next_size = static_cast<size_t>(MAX_COMPRESSED_BYTES);
            }
            output.resize(next_size);
        }
        const uint8_t* source = input_offset < inputSize
            ? filtered.data() + input_offset : nullptr;
        size_t consumed = 0;
        size_t written = 0;
        const result status = compressor.compress(
            source, inputSize - input_offset, &consumed,
            output.data() + output_offset, output.size() - output_offset,
            &written, flush);
        input_offset += consumed;
        output_offset += written;
        if (status == (last ? result::end_of_stream : result::ok)) {
            if (input_offset != inputSize) {
                pibp::raise(PIBP_ERROR, "compression failed");
            }
            break;
        }
        if (status == result::need_output) {
            continue;
        }
        if (status == result::out_of_memory) {
            throw std::bad_alloc();
        }
        pibp::raise(PIBP_ERROR, "compression failed");
    }
    output.resize(output_offset);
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

// Pick a filter strategy by compressing a representative sample of rows with
// each candidate.  A full trial would be too expensive on large images; the
// sample mixes chunk boundaries with contiguous blocks, and the candidates run
// in parallel.  Larger images cap the sample level so filter selection does
// not dominate encoding time, especially at -l 9.
int
select_filter(const Image& image,
              const pibp::Vector<RowGroup>& groups,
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

    // Mix one boundary row from many chunks with a few contiguous blocks.
    // The spread catches content that varies down the image; the contiguous
    // blocks preserve the local matches that DEFLATE sees.
    pibp::Vector<uint32_t> rows;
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
        pibp::Vector<uint32_t> limited;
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
    struct SampleRow
    {
        const uint8_t* row{ nullptr };
        const uint8_t* previous{ nullptr };
        bool boundary{ false };
    };
    pibp::Vector<SampleRow> sampleRows;
    sampleRows.reserve(rows.size());
    for (uint32_t y : rows) {
        const uint8_t* row = image.raw.data()
            + static_cast<size_t>(y) * image.rowBytes;
        const auto bound = std::lower_bound(
            groups.begin(), groups.end(), y,
            [](const RowGroup& group, uint32_t row) {
                return group.startRow < row;
            });
        const bool boundary =
            bound != groups.end() && bound->startRow == y;
        sampleRows.push_back(SampleRow{
            row, y == 0 ? nullptr : row - image.rowBytes, boundary });
    }
    pibp::Vector<size_t> sizes(CANDIDATES.size(),
                              std::numeric_limits<size_t>::max());

    auto evaluate = [&](size_t candidateIndex,
                        StreamCompressor& compressor,
                        pibp::Vector<uint8_t>& filtered,
                        pibp::Vector<uint8_t>& compressed) {
        const int candidate = CANDIDATES[candidateIndex];
        try {
            filtered.resize(rows.size() * stride);
            for (size_t i = 0; i < sampleRows.size(); ++i) {
                const SampleRow& sample = sampleRows[i];
                const uint8_t filter = choose_filter(
                    sample.row, sample.previous, image.rowBytes, bpp,
                    candidate, sample.boundary, nullptr);
                apply_filter(filtered.data() + i * stride, filter,
                             sample.row, sample.previous, image.rowBytes, bpp);
            }
            sizes[candidateIndex] =
                compressed_size(compressor, filtered, compressed);
        } catch (const std::bad_alloc&) {
            throw;
        } catch (...) {
            // A failed candidate is simply not considered.
        }
    };

    const size_t workers = std::min<size_t>(
        CANDIDATES.size(), std::max<size_t>(1, threads));
    if (workers == 1) {
        const pibp::UniquePtr<StreamCompressor> compressor =
            make_sampling_compressor(sampleLevel);
        if (compressor) {
            pibp::Vector<uint8_t> filtered;
            pibp::Vector<uint8_t> compressed;
            for (size_t i = 0; i < CANDIDATES.size(); ++i) {
                evaluate(i, *compressor, filtered, compressed);
            }
        }
    } else {
        std::atomic<bool> failed{ false };
        std::mutex errorMutex;
        std::exception_ptr workerError;
        pibp::Vector<std::thread> pool;
        pool.reserve(workers);
        auto run = [&](size_t start) {
            try {
                const pibp::UniquePtr<StreamCompressor> compressor =
                    make_sampling_compressor(sampleLevel);
                if (!compressor) {
                    return;
                }
                pibp::Vector<uint8_t> filtered;
                pibp::Vector<uint8_t> compressed;
                for (size_t candidate = start;
                     candidate < CANDIDATES.size() && !failed.load();
                     candidate += workers) {
                    evaluate(candidate, *compressor, filtered, compressed);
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
            for (size_t i = 1; i < workers; ++i) {
                pool.push_back(spawn_worker([&, i]() { run(i); }));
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
        run(0);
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

size_t
frame_row_bytes(const Image& image, const AnimationFrame& frame)
{
    const uint64_t bits =
        static_cast<uint64_t>(frame.width) * image.channels * image.bitDepth;
    return static_cast<size_t>((bits + 7U) / 8U);
}

void
filter_frame(const Image& image,
             const AnimationFrame& frame,
             int filterMode,
             FilterScratch& scratch,
             pibp::Vector<uint8_t>& filtered)
{
    if (filterMode == FILTER_AUTO) {
        pibp::raise(PIBP_INVALID_ARGUMENT, 
            "auto filter must be resolved before encoding APNG frames");
    }
    const size_t rowBytes = frame_row_bytes(image, frame);
    const size_t bpp = bytes_per_pixel(image);
    if (filterMode == FILTER_BRUTE) {
        filter_rows_brute(frame.raw.data(), frame.height, rowBytes, bpp,
                          false, filtered, scratch);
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
filter_one_pass(const uint8_t* raw,
                size_t rowBytes,
                uint8_t bitDepth,
                uint8_t channels,
                const PassLayout& pass,
                size_t bpp,
                int mode,
                FilterScratch& scratch,
                RawBuffer& passRaw,
                pibp::Vector<uint8_t>& filtered)
{
    gather_pass(raw, rowBytes, bitDepth, channels, pass, passRaw);
    if (mode == FILTER_BRUTE) {
        filter_pass_brute(bpp, pass, passRaw, filtered, scratch);
        return;
    }
    const size_t stride = pass.rowBytes + 1;
    const size_t base = filtered.size();
    scratch.prepare(stride);
    filtered.resize(base + static_cast<size_t>(pass.height) * stride);
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint8_t* row = passRaw.data()
            + static_cast<size_t>(py) * pass.rowBytes;
        const uint8_t* previous = py == 0 ? nullptr : row - pass.rowBytes;
        const uint8_t filter = choose_filter(
            row, previous, pass.rowBytes, bpp, mode, false, &scratch);
        apply_filter(filtered.data() + base
                         + static_cast<size_t>(py) * stride,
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
                         pibp::Vector<uint8_t>& filtered)
{
    const std::array<PassLayout, 7> passes = adam7_layout(
        width, height, bitDepth, channels);
    const size_t bpp = std::max<size_t>(
        1, (static_cast<size_t>(channels) * bitDepth + 7U) / 8U);
    size_t totalFiltered = 0;
    for (const PassLayout& pass : passes) {
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        totalFiltered += static_cast<size_t>(pass.height) * (pass.rowBytes + 1U);
    }
    filtered.clear();
    filtered.reserve(totalFiltered);
    RawBuffer passRaw;
    FilterScratch scratch;
    for (size_t passIndex = 0; passIndex < passes.size(); ++passIndex) {
        const PassLayout& pass = passes[passIndex];
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        filter_one_pass(raw, rowBytes, bitDepth, channels, pass, bpp,
                        modes[passIndex], scratch, passRaw, filtered);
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
    std::array<size_t, 7> passFilteredBytes{};
    for (size_t i = 0; i < passes.size(); ++i) {
        const PassLayout& pass = passes[i];
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        passFilteredBytes[i] = static_cast<size_t>(pass.height)
            * (pass.rowBytes + 1);
        total += passFilteredBytes[i];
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
    const pibp::UniquePtr<StreamCompressor> compressor =
        make_sampling_compressor(sampleLevel);
    if (!compressor) {
        return modes;
    }
    pibp::Vector<uint8_t> compressed;
    RawBuffer passRaw;
    pibp::Vector<uint8_t> line(rowBytes + 1);
    std::array<pibp::Vector<uint8_t>, CANDIDATES.size()> globalSamples;
    std::array<pibp::Vector<uint8_t>, CANDIDATES.size()> samples;
    pibp::Vector<uint32_t> rows;
    pibp::Vector<uint8_t> mixedSample;

    for (size_t passIndex = 0; passIndex < passes.size(); ++passIndex) {
        const PassLayout& pass = passes[passIndex];
        if (pass.width == 0 || pass.height == 0) {
            continue;
        }
        gather_pass(raw, rowBytes, bitDepth, channels, pass, passRaw);
        const size_t stride = pass.rowBytes + 1;
        const size_t passBytes = passFilteredBytes[passIndex];
        const size_t budget = passBytes < SAMPLE_MIN
            ? passBytes
            : std::min<size_t>(SAMPLE_MAX,
                               std::max<size_t>(SAMPLE_MIN, passBytes / 2U));

        rows.clear();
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

        const size_t sampleBytes = rows.size() * stride;
        for (pibp::Vector<uint8_t>& sample : samples) {
            sample.clear();
            sample.reserve(sampleBytes);
        }
        for (uint32_t py : rows) {
            const uint8_t* row = passRaw.data()
                + static_cast<size_t>(py) * pass.rowBytes;
            const uint8_t* previous = py == 0 ? nullptr : row - pass.rowBytes;
            for (size_t candidate = 0; candidate < CANDIDATES.size();
                 ++candidate) {
                const uint8_t filter = choose_filter(
                    row, previous, pass.rowBytes, bpp, CANDIDATES[candidate],
                    false, nullptr);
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
                const size_t size = compressed_size(
                    *compressor, samples[candidate], compressed);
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
            mixedSize = compressed_size(*compressor, mixedSample, compressed);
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
                const size_t size = compressed_size(
                    *compressor, globalSamples[candidate], compressed);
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

void
filter_group(const Image& image,
             const RowGroup& group,
             int filterMode,
             pibp::Vector<uint8_t>& filtered,
             FilterScratch* reusable,
             const FilterPlan& plan)
{
    if (filterMode == FILTER_BRUTE && !plan.empty()) {
        pibp::raise(PIBP_INVALID_ARGUMENT, 
            "brute filter cannot participate in shared row decisions");
    }
    filtered.resize(group.filteredSize);
    const size_t bpp = bytes_per_pixel(image);
    const size_t stride = image.rowBytes + 1;
    if (filterMode == FILTER_BRUTE) {
        // Reusing several full rows as compression context is not worthwhile
        // for extremely wide images and would need a large scratch buffer.
        if (stride <= 16ULL * 1024U * 1024U) {
            FilterScratch local;
            FilterScratch& scratch = reusable != nullptr ? *reusable : local;
            filter_group_brute(image, group, bpp, filtered, scratch);
            return;
        }
        filterMode = FILTER_MIN_SUM;
    }

    const bool produceBigramFamily = plan.bigramsOut != nullptr
        || plan.bigentOut != nullptr || plan.conditionalOut != nullptr;
    auto filter_rows = [&](FilterScratch* scratch) {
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
                if (produceBigramFamily) {
                    if (scratch == nullptr) {
                        pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
                    }
                    const BigramFilter family = choose_bigram_family_filter(
                        row, previous, image.rowBytes, bpp, maxFilter, *scratch,
                        plan.conditionalOut != nullptr);
                    recordBigramFamily(y, family);
                }
            } else if (plan.counterpart != nullptr) {
                if (scratch == nullptr) {
                    pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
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
                    pibp::raise(PIBP_INVALID_ARGUMENT, 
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
                    pibp::raise(PIBP_INVALID_ARGUMENT, "missing PNG filter scratch buffer");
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
                    pibp::raise(PIBP_INVALID_ARGUMENT, 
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

    const bool needsScratch = produceBigramFamily
        || (plan.chosen == nullptr
            && (plan.counterpart != nullptr
                || filter_needs_scratch(filterMode)));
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
paeth_filter_row(uint8_t* dst,
                 const uint8_t* row,
                 const uint8_t* previous,
                 size_t rowBytes,
                 size_t bpp)
{
#if defined(PIBP_FILTER_X86)
    paeth_filter_row_x86(dst, row, previous, rowBytes, bpp);
#elif defined(PIBP_FILTER_NEON)
    paeth_filter_row_neon(dst, row, previous, rowBytes, bpp);
#else
    paeth_filter_row_scalar(dst, row, previous, rowBytes, bpp);
#endif
}

uint8_t
choose_min_sum_filter(const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp,
                      uint8_t maxFilter)
{
#if defined(PIBP_FILTER_X86)
    return choose_min_sum_filter_x86(row, previous, rowBytes, bpp, maxFilter);
#elif defined(PIBP_FILTER_NEON)
    return choose_min_sum_filter_neon(row, previous, rowBytes, bpp, maxFilter);
#else
    return choose_min_sum_filter_scalar(
        row, previous, rowBytes, bpp, maxFilter);
#endif
}
}  // namespace pibp
