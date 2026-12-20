#include "unfilter.hpp"

namespace pibp
{
void
unfilter_rows(const uint8_t* filtered,
              size_t rowBytes,
              uint32_t rows,
              uint8_t* raw,
              uint8_t bpp,
              const uint8_t* prevRow)
{
#if defined(PIBP_UNFILTER_X86)
    unfilter_rows_x86(filtered, rowBytes, rows, raw, bpp, prevRow);
#elif defined(PIBP_UNFILTER_NEON)
    unfilter_rows_neon(filtered, rowBytes, rows, raw, bpp, prevRow);
#else
    unfilter_rows_scalar(filtered, rowBytes, rows, raw, bpp, prevRow);
#endif
}

void
unfilter_row_strip(uint8_t filter,
                   const uint8_t* src,
                   const uint8_t* prev,
                   uint8_t* dst,
                   size_t size,
                   uint8_t bpp,
                   const uint8_t* left,
                   const uint8_t* upLeft)
{
#if defined(PIBP_UNFILTER_X86)
    unfilter_row_strip_x86(filter, src, prev, dst, size, bpp, left, upLeft);
#elif defined(PIBP_UNFILTER_NEON)
    unfilter_row_strip_neon(filter, src, prev, dst, size, bpp, left, upLeft);
#else
    unfilter_row_strip_scalar(filter, src, prev, dst, size, bpp, left,
                              upLeft);
#endif
}
}  // namespace pibp
