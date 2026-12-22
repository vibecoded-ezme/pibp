#include "filter.hpp"

#include <algorithm>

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

// Branchless 8-bit signed magnitude (libpng's MSAD cost).
inline uint32_t
absolute_byte(uint32_t value)
{
    value &= 0xFFU;
    const uint32_t sign = value >> 7U;
    return ((value ^ (0U - sign)) + sign) & 0xFFU;
}
}  // namespace

void
paeth_filter_row_scalar(uint8_t* dst,
                        const uint8_t* row,
                        const uint8_t* previous,
                        size_t rowBytes,
                        size_t bpp)
{
    const size_t prefix = std::min(bpp, rowBytes);
    for (size_t x = 0; x < prefix; ++x) {
        dst[x] = static_cast<uint8_t>(row[x] - previous[x]);
    }
    for (size_t x = prefix; x < rowBytes; ++x) {
        dst[x] = static_cast<uint8_t>(row[x]
            - paeth(row[x - bpp], previous[x], previous[x - bpp]));
    }
}

uint8_t
choose_min_sum_filter_scalar(const uint8_t* row,
                             const uint8_t* previous,
                             size_t rowBytes,
                             size_t bpp,
                             uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    if (maxFilter == 1) {
        for (size_t x = 0; x < prefix; ++x) {
            const uint32_t cost = absolute_byte(row[x]);
            costs[0] += cost;
            costs[1] += cost;
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint32_t value = row[x];
            const uint32_t left = row[x - bpp];
            costs[0] += absolute_byte(value);
            costs[1] += absolute_byte(value - left);
        }
    } else if (previous != nullptr) {
        for (size_t x = 0; x < prefix; ++x) {
            const uint32_t value = row[x];
            const uint32_t up = previous[x];
            const uint32_t sub = absolute_byte(value);
            costs[0] += sub;
            costs[1] += sub;
            const uint32_t upSub = absolute_byte(value - up);
            costs[2] += upSub;
            costs[3] += absolute_byte(value - (up / 2U));
            costs[4] += upSub;
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint32_t value = row[x];
            const uint32_t left = row[x - bpp];
            const uint32_t up = previous[x];
            costs[0] += absolute_byte(value);
            costs[1] += absolute_byte(value - left);
            costs[2] += absolute_byte(value - up);
            costs[3] += absolute_byte(value - ((left + up) / 2U));
            const uint32_t upLeft = previous[x - bpp];
            const uint8_t predictor = paeth(
                static_cast<uint8_t>(left), static_cast<uint8_t>(up),
                static_cast<uint8_t>(upLeft));
            costs[4] += absolute_byte(value - predictor);
        }
    } else {
        for (size_t x = 0; x < prefix; ++x) {
            const uint32_t value = row[x];
            const uint32_t sub = absolute_byte(value);
            costs[0] += sub;
            costs[1] += sub;
            costs[2] += sub;
            costs[3] += sub;
            costs[4] += sub;
        }
        for (size_t x = prefix; x < rowBytes; ++x) {
            const uint32_t value = row[x];
            const uint32_t left = row[x - bpp];
            const uint32_t sub = absolute_byte(value - left);
            costs[0] += absolute_byte(value);
            costs[1] += sub;
            costs[2] += absolute_byte(value);
            costs[3] += absolute_byte(value - (left / 2U));
            costs[4] += sub;
        }
    }
    uint8_t best = 0;
    for (uint8_t filter = 1; filter <= maxFilter; ++filter) {
        if (costs[filter] < costs[best]) {
            best = filter;
        }
    }
    return best;
}
}  // namespace pibp
