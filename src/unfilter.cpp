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
}  // namespace pibp
