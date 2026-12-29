#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "common.hpp"

#if defined(__x86_64__) && !defined(PIBP_FORCE_SCALAR) \
    && (defined(__GNUC__) || defined(__clang__))
#define PIBP_FILTER_X86 1
#endif

#if defined(__aarch64__) && !defined(__AARCH64EB__) \
    && !defined(PIBP_FORCE_SCALAR) \
    && (defined(__GNUC__) || defined(__clang__))
#define PIBP_FILTER_NEON 1
#endif

namespace pibp
{
struct Image;
struct AnimationFrame;
class StreamCompressor;

struct RowGroup
{
    uint32_t startRow{ 0 };
    uint32_t rows{ 0 };
    size_t filteredSize{ 0 };
};

struct BruteFilterScratch;

struct FilterScratch
{
    FilterScratch();
    ~FilterScratch();
    FilterScratch(const FilterScratch&) = delete;
    FilterScratch& operator=(const FilterScratch&) = delete;

    // Allocate once per worker and reuse across row groups.  The generation
    // tags make the large tables valid without clearing them between rows.
    void prepare(size_t lineSize)
    {
        if (line.size() != lineSize) {
            line.resize(lineSize);
        }
    }

    pibp::Vector<uint8_t> line;
    pibp::Vector<uint32_t> seen;
    pibp::Vector<uint32_t> counts;
    pibp::Vector<uint16_t> touched;
    pibp::Vector<uint64_t> lz_head;
    pibp::Vector<uint32_t> packed;
    pibp::Vector<uint16_t> seen16;
    // Lazily allocated by the Brute strategy so its compressor and trial
    // buffers are reused across row groups and Adam7 passes.
    pibp::UniquePtr<BruteFilterScratch> brute;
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

// Compress one filtered row group or trial segment with an initialized
// streaming compressor.  `last` selects finish; otherwise a sync-flush
// boundary terminates the segment.
void compress_filtered_segment(StreamCompressor& compressor,
                               const pibp::Vector<uint8_t>& filtered,
                               bool last,
                               pibp::Vector<uint8_t>& output);

// Forward-filter one row of payload bytes with Paeth.  `dst` excludes the
// filter-type byte; `previous` must be non-null and points at the row above.
void paeth_filter_row(uint8_t* dst,
                      const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp);

// Choose the lowest-cost filter under the libpng MSAD (MinSum) heuristic.
// `maxFilter` is 1 at an independent chunk boundary (None/Sub only) and 4 on
// interior rows (all five filters).
uint8_t choose_min_sum_filter(const uint8_t* row,
                              const uint8_t* previous,
                              size_t rowBytes,
                              size_t bpp,
                              uint8_t maxFilter);

// Filter selection and row-group filtering.
const char* filter_name(int mode);
int select_filter(const Image& image,
                  const pibp::Vector<RowGroup>& groups,
                  int level,
                  size_t threads);
void filter_group(const Image& image,
                  const RowGroup& group,
                  int filterMode,
                  pibp::Vector<uint8_t>& filtered,
                  FilterScratch* reusable,
                  const FilterPlan& plan);
void filter_frame(const Image& image,
                  const AnimationFrame& frame,
                  int filterMode,
                  FilterScratch& scratch,
                  pibp::Vector<uint8_t>& filtered);
size_t frame_row_bytes(const Image& image, const AnimationFrame& frame);
// Append one Adam7 pass's filtered rows to `filtered`.
void filter_one_pass(const uint8_t* raw,
                     size_t rowBytes,
                     uint8_t bitDepth,
                     uint8_t channels,
                     const PassLayout& pass,
                     size_t bpp,
                     int mode,
                     FilterScratch& scratch,
                     RawBuffer& passRaw,
                     pibp::Vector<uint8_t>& filtered);

// Adam7 pass filtering and per-pass/interlaced filter selection.
void filter_raster_interlaced(const uint8_t* raw,
                              uint32_t width,
                              uint32_t height,
                              size_t rowBytes,
                              uint8_t bitDepth,
                              uint8_t channels,
                              const std::array<int, 7>& modes,
                              pibp::Vector<uint8_t>& filtered);
std::array<int, 7> select_interlaced_modes_raster(
    const uint8_t* raw,
    uint32_t width,
    uint32_t height,
    size_t rowBytes,
    uint8_t bitDepth,
    uint8_t channels,
    int level);
std::array<int, 7> select_interlaced_modes(const Image& image, int level);

// Portable software implementations.
void paeth_filter_row_scalar(uint8_t* dst,
                             const uint8_t* row,
                             const uint8_t* previous,
                             size_t rowBytes,
                             size_t bpp);
uint8_t choose_min_sum_filter_scalar(const uint8_t* row,
                                     const uint8_t* previous,
                                     size_t rowBytes,
                                     size_t bpp,
                                     uint8_t maxFilter);

#if defined(PIBP_FILTER_X86)
void paeth_filter_row_x86(uint8_t* dst,
                          const uint8_t* row,
                          const uint8_t* previous,
                          size_t rowBytes,
                          size_t bpp);
uint8_t choose_min_sum_filter_x86(const uint8_t* row,
                                  const uint8_t* previous,
                                  size_t rowBytes,
                                  size_t bpp,
                                  uint8_t maxFilter);
#endif

#if defined(PIBP_FILTER_NEON)
void paeth_filter_row_neon(uint8_t* dst,
                           const uint8_t* row,
                           const uint8_t* previous,
                           size_t rowBytes,
                           size_t bpp);
uint8_t choose_min_sum_filter_neon(const uint8_t* row,
                                   const uint8_t* previous,
                                   size_t rowBytes,
                                   size_t bpp,
                                   uint8_t maxFilter);
#endif
}  // namespace pibp
