#include "unfilter.hpp"

#if defined(PIBP_UNFILTER_NEON)

#include <arm_neon.h>

#include <cstring>

namespace pibp
{
namespace
{
// One pixel (3 or 4 bytes) at a time.  AArch64 always has Advanced SIMD, so
// no runtime dispatch is needed.
// The 3- and 4-byte pixel kernels only call this while at least four bytes
// remain in the row, so the extra byte is always within the row.  A final
// 3-byte pixel uses unfilter_load3_neon(), which reads exactly three bytes.
uint8x8_t
unfilter_load4_neon(const void* p)
{
    uint32_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    return vreinterpret_u8_u32(vdup_n_u32(value));
}

uint8x8_t
unfilter_load3_neon(const void* p)
{
    uint32_t value = 0;
    std::memcpy(&value, p, 3);
    return vreinterpret_u8_u32(vdup_n_u32(value));
}

// Packed bpp bytes immediately left of a strip; null is the row start.
uint8x8_t
unfilter_seed_neon(const uint8_t* p, uint8_t bpp)
{
    if (p == nullptr) {
        return vdup_n_u8(0);
    }
    return bpp == 3 ? unfilter_load3_neon(p) : unfilter_load4_neon(p);
}

void
unfilter_store3_neon(void* p, uint8x8_t value)
{
    const uint32_t packed =
        vget_lane_u32(vreinterpret_u32_u8(value), 0);
    std::memcpy(p, &packed, 3);
}

void
unfilter_store4_neon(void* p, uint8x8_t value)
{
    const uint32_t packed =
        vget_lane_u32(vreinterpret_u32_u8(value), 0);
    std::memcpy(p, &packed, 4);
}

void
unfilter_sub3_neon(uint8_t* dst,
                   const uint8_t* src,
                   size_t size,
                   uint8x8_t previous)
{
    while (size >= 4) {
        previous = vadd_u8(unfilter_load4_neon(src), previous);
        unfilter_store3_neon(dst, previous);
        src += 3;
        dst += 3;
        size -= 3;
    }
    if (size != 0) {
        previous = vadd_u8(unfilter_load3_neon(src), previous);
        unfilter_store3_neon(dst, previous);
    }
}

void
unfilter_sub4_neon(uint8_t* dst,
                   const uint8_t* src,
                   size_t size,
                   uint8x8_t previous)
{
    while (size >= 4) {
        previous = vadd_u8(unfilter_load4_neon(src), previous);
        unfilter_store4_neon(dst, previous);
        src += 4;
        dst += 4;
        size -= 4;
    }
}

// PNG Average uses floor((left + up) / 2); vhadd_u8 truncates the 9-bit sum,
// which is exactly that floor average.
uint8x8_t
unfilter_avg_u8_neon(uint8x8_t left, uint8x8_t up)
{
    return vhadd_u8(left, up);
}

void
unfilter_avg3_neon(uint8_t* dst,
                   const uint8_t* src,
                   const uint8_t* prev,
                   size_t size,
                   uint8x8_t previous)
{
    while (size >= 4) {
        const uint8x8_t up = unfilter_load4_neon(prev);
        const uint8x8_t row = unfilter_load4_neon(src);
        previous = vadd_u8(row, unfilter_avg_u8_neon(previous, up));
        unfilter_store3_neon(dst, previous);
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        const uint8x8_t up = unfilter_load3_neon(prev);
        const uint8x8_t row = unfilter_load3_neon(src);
        unfilter_store3_neon(
            dst, vadd_u8(row, unfilter_avg_u8_neon(previous, up)));
    }
}

void
unfilter_avg4_neon(uint8_t* dst,
                   const uint8_t* src,
                   const uint8_t* prev,
                   size_t size,
                   uint8x8_t previous)
{
    while (size >= 4) {
        const uint8x8_t up = unfilter_load4_neon(prev);
        const uint8x8_t row = unfilter_load4_neon(src);
        previous = vadd_u8(row, unfilter_avg_u8_neon(previous, up));
        unfilter_store4_neon(dst, previous);
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

void
unfilter_paeth3_neon(uint8_t* dst,
                     const uint8_t* src,
                     const uint8_t* prev,
                     size_t size,
                     uint8x8_t upSeed,
                     uint8x8_t rowSeed)
{
    int16x8_t up = vreinterpretq_s16_u16(vmovl_u8(upSeed));
    int16x8_t row = vreinterpretq_s16_u16(vmovl_u8(rowSeed));
    int16x8_t upLeft = up;
    int16x8_t left = row;
    auto step = [&](const uint8x8_t nextUp, const uint8x8_t nextRow) {
        upLeft = up;
        up = vreinterpretq_s16_u16(vmovl_u8(nextUp));
        left = row;
        const int16x8_t pa = vsubq_s16(up, upLeft);
        const int16x8_t pb = vsubq_s16(left, upLeft);
        const int16x8_t pc = vaddq_s16(pa, pb);
        const int16x8_t absA = vabsq_s16(pa);
        const int16x8_t absB = vabsq_s16(pb);
        const int16x8_t absC = vabsq_s16(pc);
        const int16x8_t smallest =
            vminq_s16(absC, vminq_s16(absA, absB));
        const uint16x8_t pickA = vceqq_s16(smallest, absA);
        const uint16x8_t pickB = vceqq_s16(smallest, absB);
        const int16x8_t nearest = vbslq_s16(
            pickA, left, vbslq_s16(pickB, up, upLeft));
        const uint8x8_t predictor =
            vmovn_u16(vreinterpretq_u16_s16(nearest));
        row = vreinterpretq_s16_u16(
            vmovl_u8(vadd_u8(nextRow, predictor)));
    };
    while (size >= 4) {
        step(unfilter_load4_neon(prev), unfilter_load4_neon(src));
        unfilter_store3_neon(dst, vmovn_u16(vreinterpretq_u16_s16(row)));
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        step(unfilter_load3_neon(prev), unfilter_load3_neon(src));
        unfilter_store3_neon(dst, vmovn_u16(vreinterpretq_u16_s16(row)));
    }
}

void
unfilter_paeth4_neon(uint8_t* dst,
                     const uint8_t* src,
                     const uint8_t* prev,
                     size_t size,
                     uint8x8_t upSeed,
                     uint8x8_t rowSeed)
{
    int16x8_t up = vreinterpretq_s16_u16(vmovl_u8(upSeed));
    int16x8_t row = vreinterpretq_s16_u16(vmovl_u8(rowSeed));
    int16x8_t upLeft = up;
    int16x8_t left = row;
    while (size >= 4) {
        upLeft = up;
        up = vreinterpretq_s16_u16(vmovl_u8(unfilter_load4_neon(prev)));
        left = row;
        const int16x8_t pa = vsubq_s16(up, upLeft);
        const int16x8_t pb = vsubq_s16(left, upLeft);
        const int16x8_t pc = vaddq_s16(pa, pb);
        const int16x8_t absA = vabsq_s16(pa);
        const int16x8_t absB = vabsq_s16(pb);
        const int16x8_t absC = vabsq_s16(pc);
        const int16x8_t smallest =
            vminq_s16(absC, vminq_s16(absA, absB));
        const uint16x8_t pickA = vceqq_s16(smallest, absA);
        const uint16x8_t pickB = vceqq_s16(smallest, absB);
        const int16x8_t nearest = vbslq_s16(
            pickA, left, vbslq_s16(pickB, up, upLeft));
        const uint8x8_t predictor =
            vmovn_u16(vreinterpretq_u16_s16(nearest));
        row = vreinterpretq_s16_u16(
            vmovl_u8(vadd_u8(unfilter_load4_neon(src), predictor)));
        unfilter_store4_neon(dst, vmovn_u16(vreinterpretq_u16_s16(row)));
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

void
unfilter_up_neon(uint8_t* dst,
                 const uint8_t* src,
                 const uint8_t* prev,
                 size_t size)
{
    size_t x = 0;
    for (; x + 16 <= size; x += 16) {
        const uint8x16_t a = vld1q_u8(src + x);
        const uint8x16_t b = vld1q_u8(prev + x);
        vst1q_u8(dst + x, vaddq_u8(a, b));
    }
    for (; x < size; ++x) {
        dst[x] = static_cast<uint8_t>(src[x] + prev[x]);
    }
}

void
unfilter_row_level_neon(uint8_t filter,
                        const uint8_t* src,
                        const uint8_t* prev,
                        uint8_t* dst,
                        size_t size,
                        uint8_t bpp,
                        const uint8_t* left,
                        const uint8_t* upLeft)
{
    if (filter == 0) {
        std::memmove(dst, src, size);
        return;
    }
    if (filter == 2) {
        if (prev == nullptr) {
            std::memmove(dst, src, size);
        } else {
            unfilter_up_neon(dst, src, prev, size);
        }
        return;
    }
    const bool pixelSimd = (bpp == 3 && size % 3U == 0)
        || (bpp == 4 && size % 4U == 0);
    if (!pixelSimd) {
        unfilter_row_strip_scalar(filter, src, prev, dst, size, bpp, left,
                                  upLeft);
        return;
    }
    if (filter == 1) {
        const uint8x8_t seed = unfilter_seed_neon(left, bpp);
        if (bpp == 3) {
            unfilter_sub3_neon(dst, src, size, seed);
        } else {
            unfilter_sub4_neon(dst, src, size, seed);
        }
    } else if (filter == 3 && prev != nullptr) {
        const uint8x8_t seed = unfilter_seed_neon(left, bpp);
        if (bpp == 3) {
            unfilter_avg3_neon(dst, src, prev, size, seed);
        } else {
            unfilter_avg4_neon(dst, src, prev, size, seed);
        }
    } else if (filter == 4) {
        if (prev == nullptr) {
            const uint8x8_t seed = unfilter_seed_neon(left, bpp);
            if (bpp == 3) {
                unfilter_sub3_neon(dst, src, size, seed);
            } else {
                unfilter_sub4_neon(dst, src, size, seed);
            }
        } else {
            const uint8x8_t rowSeed = unfilter_seed_neon(left, bpp);
            const uint8x8_t upSeed = unfilter_seed_neon(upLeft, bpp);
            if (bpp == 3) {
                unfilter_paeth3_neon(dst, src, prev, size, upSeed, rowSeed);
            } else {
                unfilter_paeth4_neon(dst, src, prev, size, upSeed, rowSeed);
            }
        }
    } else {
        unfilter_row_strip_scalar(filter, src, prev, dst, size, bpp, left,
                                  upLeft);
    }
}

void
unfilter_rows_level_neon(const uint8_t* filtered,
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
        unfilter_row_level_neon(filter, src, prev, dst, rowBytes, bpp,
                                nullptr, nullptr);
    }
}
}  // namespace

void
unfilter_row_strip_neon(uint8_t filter,
                        const uint8_t* src,
                        const uint8_t* prev,
                        uint8_t* dst,
                        size_t size,
                        uint8_t bpp,
                        const uint8_t* left,
                        const uint8_t* upLeft)
{
    unfilter_row_level_neon(filter, src, prev, dst, size, bpp, left, upLeft);
}

void
unfilter_rows_neon(const uint8_t* filtered,
                   size_t rowBytes,
                   uint32_t rows,
                   uint8_t* raw,
                   uint8_t bpp,
                   const uint8_t* prevRow)
{
    unfilter_rows_level_neon(filtered, rowBytes, rows, raw, bpp, prevRow);
}
}  // namespace pibp

#endif  // PIBP_UNFILTER_NEON
