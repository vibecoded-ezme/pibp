#include "filter.hpp"

#if defined(PIBP_FILTER_NEON)

#include <arm_neon.h>

#include <algorithm>

namespace pibp
{
namespace
{
// Flush the 32-bit vector accumulators into the 64-bit row totals at least
// this often.  Each block adds at most 1020 per 32-bit lane.
constexpr size_t NEON_ACCUM_BLOCKS = 1ULL << 16;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline uint8_t
paeth_byte(uint8_t a, uint8_t b, uint8_t c)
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

inline uint32_t
absolute_byte(uint32_t value)
{
    value &= 0xFFU;
    const uint32_t sign = value >> 7U;
    return ((value ^ (0U - sign)) + sign) & 0xFFU;
}

// Paeth predictor for 16 bytes.  The third distance is clamped to 255, which
// preserves the winner and the a-before-b tie order, so all of the distance
// arithmetic stays in byte lanes.
inline uint8x16_t
paeth_predict_neon(uint8x16_t left,
                   uint8x16_t up,
                   uint8x16_t upLeft,
                   uint8x16_t zero)
{
    const uint8x16_t posLeft = vqsubq_u8(left, upLeft);
    const uint8x16_t negLeft = vqsubq_u8(upLeft, left);
    const uint8x16_t posUp = vqsubq_u8(up, upLeft);
    const uint8x16_t negUp = vqsubq_u8(upLeft, up);
    const uint8x16_t dLeft = vorrq_u8(posUp, negUp);
    const uint8x16_t dUp = vorrq_u8(posLeft, negLeft);
    const uint8x16_t geLeft = vceqq_u8(negLeft, zero);
    const uint8x16_t geUp = vceqq_u8(negUp, zero);
    const uint8x16_t sameSide = vceqq_u8(geLeft, geUp);
    const uint8x16_t absDiff = vorrq_u8(vqsubq_u8(dUp, dLeft),
                                        vqsubq_u8(dLeft, dUp));
    const uint8x16_t satSum = vqaddq_u8(dUp, dLeft);
    const uint8x16_t dUpLeft = vbslq_u8(sameSide, satSum, absDiff);
    const uint8x16_t smallest = vminq_u8(dLeft, vminq_u8(dUp, dUpLeft));
    const uint8x16_t pickLeft = vceqq_u8(dLeft, smallest);
    const uint8x16_t pickUp = vbicq_u8(vceqq_u8(dUp, smallest), pickLeft);
    uint8x16_t pred = vbslq_u8(pickUp, up, upLeft);
    pred = vbslq_u8(pickLeft, left, pred);
    return pred;
}

// Average filter predictor: floor((left + up) / 2).
inline uint8x16_t
floor_avg_neon(uint8x16_t left, uint8x16_t up)
{
    return vaddq_u8(vandq_u8(left, up),
                    vshrq_n_u8(veorq_u8(left, up), 1));
}

inline uint64_t
sum_u32x4(uint32x4_t value)
{
    return static_cast<uint64_t>(vgetq_lane_u32(value, 0))
        + static_cast<uint64_t>(vgetq_lane_u32(value, 1))
        + static_cast<uint64_t>(vgetq_lane_u32(value, 2))
        + static_cast<uint64_t>(vgetq_lane_u32(value, 3));
}

inline uint32x4_t
accumulate_abs(uint32x4_t acc, uint8x16_t diff)
{
    const int8x16_t signedDiff = vreinterpretq_s8_u8(diff);
    const uint8x16_t absDiff = vreinterpretq_u8_s8(vabsq_s8(signedDiff));
    return vpadalq_u16(acc, vpaddlq_u8(absDiff));
}

inline uint8_t
pick_min_sum(const uint64_t costs[5], uint8_t maxFilter)
{
    uint8_t best = 0;
    for (uint8_t filter = 1; filter <= maxFilter; ++filter) {
        if (costs[filter] < costs[best]) {
            best = filter;
        }
    }
    return best;
}
}  // namespace

void
paeth_filter_row_neon(uint8_t* dst,
                      const uint8_t* row,
                      const uint8_t* previous,
                      size_t rowBytes,
                      size_t bpp)
{
    const size_t prefix = std::min(bpp, rowBytes);
    size_t x = 0;
    for (; x < prefix; ++x) {
        dst[x] = static_cast<uint8_t>(row[x] - previous[x]);
    }
    const uint8x16_t zero = vdupq_n_u8(0);
    for (; x + 16 <= rowBytes; x += 16) {
        const uint8x16_t value = vld1q_u8(row + x);
        const uint8x16_t left = vld1q_u8(row + x - bpp);
        const uint8x16_t up = vld1q_u8(previous + x);
        const uint8x16_t upLeft = vld1q_u8(previous + x - bpp);
        const uint8x16_t pred = paeth_predict_neon(left, up, upLeft, zero);
        vst1q_u8(dst + x, vsubq_u8(value, pred));
    }
    for (; x < rowBytes; ++x) {
        dst[x] = static_cast<uint8_t>(row[x]
            - paeth_byte(row[x - bpp], previous[x], previous[x - bpp]));
    }
}

uint8_t
choose_min_sum_filter_neon(const uint8_t* row,
                           const uint8_t* previous,
                           size_t rowBytes,
                           size_t bpp,
                           uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    size_t x = prefix;
    if (maxFilter == 1) {
        for (size_t i = 0; i < prefix; ++i) {
            const uint32_t cost = absolute_byte(row[i]);
            costs[0] += cost;
            costs[1] += cost;
        }
        size_t blocks = (rowBytes - prefix) / 16;
        uint32x4_t acc0 = vdupq_n_u32(0);
        uint32x4_t acc1 = vdupq_n_u32(0);
        while (blocks != 0) {
            const size_t batch = std::min<size_t>(blocks, NEON_ACCUM_BLOCKS);
            for (size_t i = 0; i < batch; ++i, x += 16) {
                const uint8x16_t value = vld1q_u8(row + x);
                const uint8x16_t left = vld1q_u8(row + x - bpp);
                acc0 = accumulate_abs(acc0, value);
                acc1 = accumulate_abs(acc1, vsubq_u8(value, left));
            }
            costs[0] += sum_u32x4(acc0);
            costs[1] += sum_u32x4(acc1);
            acc0 = vdupq_n_u32(0);
            acc1 = vdupq_n_u32(0);
            blocks -= batch;
        }
    } else if (previous != nullptr) {
        for (size_t i = 0; i < prefix; ++i) {
            const uint32_t value = row[i];
            const uint32_t up = previous[i];
            const uint32_t sub = absolute_byte(value);
            costs[0] += sub;
            costs[1] += sub;
            const uint32_t upSub = absolute_byte(value - up);
            costs[2] += upSub;
            costs[3] += absolute_byte(value - (up / 2U));
            costs[4] += upSub;
        }
        const uint8x16_t zero = vdupq_n_u8(0);
        size_t blocks = (rowBytes - prefix) / 16;
        uint32x4_t acc0 = vdupq_n_u32(0);
        uint32x4_t acc1 = vdupq_n_u32(0);
        uint32x4_t acc2 = vdupq_n_u32(0);
        uint32x4_t acc3 = vdupq_n_u32(0);
        uint32x4_t acc4 = vdupq_n_u32(0);
        while (blocks != 0) {
            const size_t batch = std::min<size_t>(blocks, NEON_ACCUM_BLOCKS);
            for (size_t i = 0; i < batch; ++i, x += 16) {
                const uint8x16_t value = vld1q_u8(row + x);
                const uint8x16_t left = vld1q_u8(row + x - bpp);
                const uint8x16_t up = vld1q_u8(previous + x);
                const uint8x16_t upLeft =
                    vld1q_u8(previous + x - bpp);
                const uint8x16_t diff0 = value;
                const uint8x16_t diff1 = vsubq_u8(value, left);
                const uint8x16_t diff2 = vsubq_u8(value, up);
                const uint8x16_t diff3 = vsubq_u8(
                    value, floor_avg_neon(left, up));
                const uint8x16_t diff4 = vsubq_u8(
                    value, paeth_predict_neon(left, up, upLeft, zero));
                acc0 = accumulate_abs(acc0, diff0);
                acc1 = accumulate_abs(acc1, diff1);
                acc2 = accumulate_abs(acc2, diff2);
                acc3 = accumulate_abs(acc3, diff3);
                acc4 = accumulate_abs(acc4, diff4);
            }
            costs[0] += sum_u32x4(acc0);
            costs[1] += sum_u32x4(acc1);
            costs[2] += sum_u32x4(acc2);
            costs[3] += sum_u32x4(acc3);
            costs[4] += sum_u32x4(acc4);
            acc0 = vdupq_n_u32(0);
            acc1 = vdupq_n_u32(0);
            acc2 = vdupq_n_u32(0);
            acc3 = vdupq_n_u32(0);
            acc4 = vdupq_n_u32(0);
            blocks -= batch;
        }
    } else {
        return choose_min_sum_filter_scalar(
            row, previous, rowBytes, bpp, maxFilter);
    }
    for (; x < rowBytes; ++x) {
        const uint32_t value = row[x];
        const uint32_t left = x >= bpp ? row[x - bpp] : 0;
        const uint32_t up = previous != nullptr ? previous[x] : 0;
        costs[0] += absolute_byte(value);
        costs[1] += absolute_byte(value - left);
        if (maxFilter != 1) {
            costs[2] += absolute_byte(value - up);
            costs[3] += absolute_byte(value - ((left + up) / 2U));
            const uint32_t upLeft = x >= bpp ? previous[x - bpp] : 0;
            const uint8_t predictor = paeth_byte(
                static_cast<uint8_t>(left), static_cast<uint8_t>(up),
                static_cast<uint8_t>(upLeft));
            costs[4] += absolute_byte(value - predictor);
        }
    }
    return pick_min_sum(costs, maxFilter);
}
}  // namespace pibp

#endif  // PIBP_FILTER_NEON
