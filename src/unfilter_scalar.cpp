#include "unfilter.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace pibp
{
namespace
{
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

inline uint8_t
average(uint8_t a, uint8_t b)
{
    return static_cast<uint8_t>(
        (static_cast<unsigned>(a) + static_cast<unsigned>(b)) / 2U);
}

template <size_t Bpp>
void
unfilter_row_strip_scalar_impl(uint8_t filter,
                               const uint8_t* src,
                               const uint8_t* prev,
                               uint8_t* dst,
                               size_t size,
                               uint8_t bpp,
                               const uint8_t* left,
                               const uint8_t* upLeft)
{
    const size_t pixel = Bpp == 0 ? bpp : Bpp;
    const size_t prefix = std::min(pixel, size);
    switch (filter) {
        case 0:
            std::memmove(dst, src, size);
            return;
        case 1:
            for (size_t x = 0; x < prefix; ++x) {
                const uint8_t a = left != nullptr ? left[x] : 0;
                dst[x] = static_cast<uint8_t>(src[x] + a);
            }
            for (size_t x = prefix; x < size; ++x) {
                dst[x] = static_cast<uint8_t>(src[x] + dst[x - pixel]);
            }
            return;
        case 2:
            if (prev == nullptr) {
                std::memmove(dst, src, size);
                return;
            }
            for (size_t x = 0; x < size; ++x) {
                dst[x] = static_cast<uint8_t>(src[x] + prev[x]);
            }
            return;
        case 3:
            if (prev == nullptr) {
                for (size_t x = 0; x < prefix; ++x) {
                    const uint8_t a = left != nullptr ? left[x] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + (a >> 1U));
                }
                for (size_t x = prefix; x < size; ++x) {
                    dst[x] = static_cast<uint8_t>(
                        src[x] + (dst[x - pixel] >> 1U));
                }
                return;
            }
            for (size_t x = 0; x < prefix; ++x) {
                const uint8_t a = left != nullptr ? left[x] : 0;
                dst[x] = static_cast<uint8_t>(
                    src[x] + average(a, prev[x]));
            }
            for (size_t x = prefix; x < size; ++x) {
                dst[x] = static_cast<uint8_t>(
                    src[x] + average(dst[x - pixel], prev[x]));
            }
            return;
        case 4:
            if (prev == nullptr) {
                for (size_t x = 0; x < prefix; ++x) {
                    const uint8_t a = left != nullptr ? left[x] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + a);
                }
                for (size_t x = prefix; x < size; ++x) {
                    dst[x] = static_cast<uint8_t>(
                        src[x] + dst[x - pixel]);
                }
                return;
            }
            for (size_t x = 0; x < prefix; ++x) {
                const uint8_t a = left != nullptr ? left[x] : 0;
                const uint8_t c = upLeft != nullptr ? upLeft[x] : 0;
                dst[x] = static_cast<uint8_t>(
                    src[x] + paeth(a, prev[x], c));
            }
            for (size_t x = prefix; x < size; ++x) {
                dst[x] = static_cast<uint8_t>(
                    src[x] + paeth(dst[x - pixel], prev[x],
                                   prev[x - pixel]));
            }
            return;
        default:
            throw std::runtime_error("invalid PNG row filter");
    }
}

template <size_t Bpp>
void
unfilter_rows_scalar_impl(const uint8_t* filtered,
                          size_t rowBytes,
                          uint32_t rows,
                          uint8_t* raw,
                          uint8_t bpp,
                          const uint8_t* prevRow)
{
    const size_t stride = rowBytes + 1;
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* src = filtered + static_cast<size_t>(y) * stride;
        const uint8_t filter = src[0];
        src += 1;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        const uint8_t* prev = y == 0 ? prevRow : dst - rowBytes;
        unfilter_row_strip_scalar_impl<Bpp>(filter, src, prev, dst, rowBytes,
                                            bpp, nullptr, nullptr);
    }
}

void
dispatch_row_strip_scalar(uint8_t filter,
                          const uint8_t* src,
                          const uint8_t* prev,
                          uint8_t* dst,
                          size_t size,
                          uint8_t bpp,
                          const uint8_t* left,
                          const uint8_t* upLeft)
{
    switch (bpp) {
        case 1:
            unfilter_row_strip_scalar_impl<1>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
        case 2:
            unfilter_row_strip_scalar_impl<2>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
        case 3:
            unfilter_row_strip_scalar_impl<3>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
        case 4:
            unfilter_row_strip_scalar_impl<4>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
        case 6:
            unfilter_row_strip_scalar_impl<6>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
        case 8:
            unfilter_row_strip_scalar_impl<8>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
        default:
            unfilter_row_strip_scalar_impl<0>(filter, src, prev, dst, size,
                                              bpp, left, upLeft);
            break;
    }
}
}  // namespace

void
unfilter_row_strip_scalar(uint8_t filter,
                          const uint8_t* src,
                          const uint8_t* prev,
                          uint8_t* dst,
                          size_t size,
                          uint8_t bpp,
                          const uint8_t* left,
                          const uint8_t* upLeft)
{
    dispatch_row_strip_scalar(filter, src, prev, dst, size, bpp, left, upLeft);
}

void
unfilter_row_scalar(uint8_t filter,
                    const uint8_t* src,
                    const uint8_t* prev,
                    size_t rowBytes,
                    uint8_t* dst,
                    size_t bpp)
{
    dispatch_row_strip_scalar(filter, src, prev, dst, rowBytes, bpp, nullptr,
                              nullptr);
}

void
unfilter_rows_scalar(const uint8_t* filtered,
                     size_t rowBytes,
                     uint32_t rows,
                     uint8_t* raw,
                     uint8_t bpp,
                     const uint8_t* prevRow)
{
    switch (bpp) {
        case 1:
            unfilter_rows_scalar_impl<1>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
        case 2:
            unfilter_rows_scalar_impl<2>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
        case 3:
            unfilter_rows_scalar_impl<3>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
        case 4:
            unfilter_rows_scalar_impl<4>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
        case 6:
            unfilter_rows_scalar_impl<6>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
        case 8:
            unfilter_rows_scalar_impl<8>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
        default:
            unfilter_rows_scalar_impl<0>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
    }
}
}  // namespace pibp
