#pragma once

#include <cstddef>
#include <cstdint>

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
// Unfilter `rows` PNG scanlines from `filtered` (each row prefixed by one
// filter byte) into `raw`.  `prevRow`, when non-null, is the decoded row
// above the first row (used when decoding an independent row group).
void unfilter_rows(const uint8_t* filtered,
                   size_t rowBytes,
                   uint32_t rows,
                   uint8_t* raw,
                   uint8_t bpp,
                   const uint8_t* prevRow = nullptr);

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

#if defined(PIBP_UNFILTER_X86)
void unfilter_rows_x86(const uint8_t* filtered,
                       size_t rowBytes,
                       uint32_t rows,
                       uint8_t* raw,
                       uint8_t bpp,
                       const uint8_t* prevRow);
#endif

#if defined(PIBP_UNFILTER_NEON)
void unfilter_rows_neon(const uint8_t* filtered,
                        size_t rowBytes,
                        uint32_t rows,
                        uint8_t* raw,
                        uint8_t bpp,
                        const uint8_t* prevRow);
#endif
}  // namespace pibp
