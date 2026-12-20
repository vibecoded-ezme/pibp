#include "unfilter.hpp"

#include <cstring>
#include <stdexcept>

namespace pibp
{
namespace
{
uint8_t
paeth(uint8_t a, uint8_t b, uint8_t c)
{
    const int p = static_cast<int>(a) + static_cast<int>(b)
        - static_cast<int>(c);
    const int pa = p >= static_cast<int>(a)
        ? p - static_cast<int>(a) : static_cast<int>(a) - p;
    const int pb = p >= static_cast<int>(b)
        ? p - static_cast<int>(b) : static_cast<int>(b) - p;
    const int pc = p >= static_cast<int>(c)
        ? p - static_cast<int>(c) : static_cast<int>(c) - p;
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

template <size_t Bpp>
void
unfilter_scalar_row(uint8_t filter,
                    const uint8_t* src,
                    const uint8_t* prev,
                    size_t rowBytes,
                    uint8_t* dst,
                    size_t bpp)
{
    const size_t pixel = Bpp == 0 ? bpp : Bpp;
    switch (filter) {
        case 0:
            std::memmove(dst, src, rowBytes);
            break;
        case 1:
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= pixel ? dst[x - pixel] : 0;
                dst[x] = static_cast<uint8_t>(src[x] + left);
            }
            break;
        case 2:
            if (prev == nullptr) {
                std::memmove(dst, src, rowBytes);
                break;
            }
            for (size_t x = 0; x < rowBytes; ++x) {
                dst[x] = static_cast<uint8_t>(src[x] + prev[x]);
            }
            break;
        case 3:
            if (prev == nullptr) {
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= pixel ? dst[x - pixel] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + (left >> 1));
                }
                break;
            }
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= pixel ? dst[x - pixel] : 0;
                dst[x] = static_cast<uint8_t>(src[x]
                    + static_cast<uint8_t>(
                        (static_cast<unsigned>(left)
                         + static_cast<unsigned>(prev[x])) / 2U));
            }
            break;
        case 4:
            if (prev == nullptr) {
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= pixel ? dst[x - pixel] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + left);
                }
                break;
            }
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= pixel ? dst[x - pixel] : 0;
                const uint8_t upLeft = x >= pixel ? prev[x - pixel] : 0;
                dst[x] = static_cast<uint8_t>(
                    src[x] + paeth(left, prev[x], upLeft));
            }
            break;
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
        unfilter_scalar_row<Bpp>(filter, src, prev, rowBytes, dst, bpp);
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
    switch (filter) {
        case 0:
            std::memmove(dst, src, size);
            break;
        case 1:
            for (size_t x = 0; x < size; ++x) {
                const uint8_t a = x >= bpp
                    ? dst[x - bpp]
                    : (left != nullptr ? left[x] : 0);
                dst[x] = static_cast<uint8_t>(src[x] + a);
            }
            break;
        case 2:
            if (prev == nullptr) {
                std::memmove(dst, src, size);
                break;
            }
            for (size_t x = 0; x < size; ++x) {
                dst[x] = static_cast<uint8_t>(src[x] + prev[x]);
            }
            break;
        case 3:
            if (prev == nullptr) {
                for (size_t x = 0; x < size; ++x) {
                    const uint8_t a = x >= bpp
                        ? dst[x - bpp]
                        : (left != nullptr ? left[x] : 0);
                    dst[x] = static_cast<uint8_t>(src[x] + (a >> 1));
                }
                break;
            }
            for (size_t x = 0; x < size; ++x) {
                const uint8_t a = x >= bpp
                    ? dst[x - bpp]
                    : (left != nullptr ? left[x] : 0);
                dst[x] = static_cast<uint8_t>(
                    src[x]
                    + static_cast<uint8_t>(
                        (static_cast<unsigned>(a)
                         + static_cast<unsigned>(prev[x])) / 2U));
            }
            break;
        case 4:
            if (prev == nullptr) {
                for (size_t x = 0; x < size; ++x) {
                    const uint8_t a = x >= bpp
                        ? dst[x - bpp]
                        : (left != nullptr ? left[x] : 0);
                    dst[x] = static_cast<uint8_t>(src[x] + a);
                }
                break;
            }
            for (size_t x = 0; x < size; ++x) {
                const uint8_t a = x >= bpp
                    ? dst[x - bpp]
                    : (left != nullptr ? left[x] : 0);
                const uint8_t c = x >= bpp
                    ? prev[x - bpp]
                    : (upLeft != nullptr ? upLeft[x] : 0);
                dst[x] = static_cast<uint8_t>(src[x] + paeth(a, prev[x], c));
            }
            break;
        default:
            throw std::runtime_error("invalid PNG row filter");
    }
}

void
unfilter_row_scalar(uint8_t filter,
                    const uint8_t* src,
                    const uint8_t* prev,
                    size_t rowBytes,
                    uint8_t* dst,
                    size_t bpp)
{
    unfilter_scalar_row<0>(filter, src, prev, rowBytes, dst, bpp);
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
        default:
            unfilter_rows_scalar_impl<0>(filtered, rowBytes, rows, raw, bpp,
                                         prevRow);
            break;
    }
}
}  // namespace pibp
