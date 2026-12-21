#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#if defined(__x86_64__) && !defined(PIBP_FORCE_SCALAR) \
    && (defined(__GNUC__) || defined(__clang__))
#define PIBP_UNFILTER_X86 1
#endif

#if defined(__aarch64__) && !defined(__AARCH64EB__) \
    && !defined(PIBP_FORCE_SCALAR) \
    && (defined(__GNUC__) || defined(__clang__))
#define PIBP_UNFILTER_NEON 1
#endif

namespace pibp
{
// Maximum horizontal strips used by the parallel unfilter wavefront.
constexpr size_t MAX_UNFILTER_STRIPS = 8;
// Row sets smaller than this decode faster on the serial path.
constexpr uint64_t UNFILTER_PARALLEL_MIN_BYTES = 4ULL * 1024U * 1024U;

// Unfilter `rows` PNG scanlines from `filtered` (each row prefixed by one
// filter byte) into `raw`.  `prevRow`, when non-null, is the decoded row
// above the first row (used when decoding an independent row group).
void unfilter_rows(const uint8_t* filtered,
                   size_t rowBytes,
                   uint32_t rows,
                   uint8_t* raw,
                   uint8_t bpp,
                   const uint8_t* prevRow = nullptr);

// Unfilter rows with horizontal strip wavefront parallelism.  This is a
// performance path: the output is identical to unfilter_rows() for every
// worker count.  Small row sets and `threads <= 1` use the serial path.
// `raw` may overlap `filtered` (in-place row shifting), in which case source
// rows are staged in bounded blocks before they are overwritten.
void unfilter_rows_parallel(const uint8_t* filtered,
                            size_t rowBytes,
                            uint32_t rows,
                            uint8_t* raw,
                            uint8_t bpp,
                            const uint8_t* prevRow,
                            size_t threads);

// Portable software implementation, and a single-row fallback used by
// hardware backends for combinations they do not specialise.
void unfilter_rows_scalar(const uint8_t* filtered,
                          size_t rowBytes,
                          uint32_t rows,
                          uint8_t* raw,
                          uint8_t bpp,
                          const uint8_t* prevRow);
void unfilter_row_scalar(uint8_t filter,
                         const uint8_t* src,
                         const uint8_t* prev,
                         size_t rowBytes,
                         uint8_t* dst,
                         size_t bpp);

// Unfilter one horizontal strip of a row.  `src`, `prev`, and `dst` point at
// the first byte of the strip; `prev` is null when no previous row is
// available.  `left` and `upLeft`, when non-null, point at the `bpp` bytes of
// the pixel immediately before the strip in the current and previous rows.
// Used by the strip wavefront decoder and by the per-row backends.
void unfilter_row_strip_scalar(uint8_t filter,
                               const uint8_t* src,
                               const uint8_t* prev,
                               uint8_t* dst,
                               size_t size,
                               uint8_t bpp,
                               const uint8_t* left,
                               const uint8_t* upLeft);

#if defined(PIBP_UNFILTER_X86)
void unfilter_rows_x86(const uint8_t* filtered,
                       size_t rowBytes,
                       uint32_t rows,
                       uint8_t* raw,
                       uint8_t bpp,
                       const uint8_t* prevRow);
void unfilter_row_strip_x86(uint8_t filter,
                            const uint8_t* src,
                            const uint8_t* prev,
                            uint8_t* dst,
                            size_t size,
                            uint8_t bpp,
                            const uint8_t* left,
                            const uint8_t* upLeft);
#endif

#if defined(PIBP_UNFILTER_NEON)
void unfilter_rows_neon(const uint8_t* filtered,
                        size_t rowBytes,
                        uint32_t rows,
                        uint8_t* raw,
                        uint8_t bpp,
                        const uint8_t* prevRow);
void unfilter_row_strip_neon(uint8_t filter,
                             const uint8_t* src,
                             const uint8_t* prev,
                             uint8_t* dst,
                             size_t size,
                             uint8_t bpp,
                             const uint8_t* left,
                             const uint8_t* upLeft);
#endif

// Internal dispatch used by unfilter_parallel.cpp.
void unfilter_row_strip(uint8_t filter,
                        const uint8_t* src,
                        const uint8_t* prev,
                        uint8_t* dst,
                        size_t size,
                        uint8_t bpp,
                        const uint8_t* left,
                        const uint8_t* upLeft);

// Persistent wavefront strip workers.  `run()` is blocking and drives strip
// 0 on the calling thread; `strips - 1` background threads handle the other
// strips and are reused across calls.  Used by the streaming decode pipeline
// so each inflated block is unfiltered by a wavefront without respawning
// threads.  `filtered` and `prevRow` must not overlap `raw`.
class UnfilterStripWorkers
{
public:
    UnfilterStripWorkers(size_t strips, size_t rowBytes, uint8_t bpp);
    ~UnfilterStripWorkers();
    UnfilterStripWorkers(const UnfilterStripWorkers&) = delete;
    UnfilterStripWorkers& operator=(const UnfilterStripWorkers&) = delete;

    void run(const uint8_t* filtered,
             uint32_t rows,
             uint8_t* raw,
             const uint8_t* prevRow);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace pibp
