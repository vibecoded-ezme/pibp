#include "filter.hpp"

#if defined(PIBP_FILTER_X86)

#include <algorithm>
#include <cpuid.h>
#include <immintrin.h>

#if defined(__GNUC__) || defined(__clang__)
#define PIBP_X86_TARGET(attr) __attribute__((target(attr)))
#else
#define PIBP_X86_TARGET(attr)
#endif

namespace pibp
{
namespace
{
enum class SimdLevel
{
    V1,
    V2,
    V3,
    V4
};

bool
cpu_has_v2()
{
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0) {
        return false;
    }
    // SSSE3, SSE4.1, SSE4.2, POPCNT.
    constexpr unsigned NEEDED = (1U << 9U) | (1U << 19U)
        | (1U << 20U) | (1U << 23U);
    return (ecx & NEEDED) == NEEDED;
}

bool
cpu_has_v3()
{
    if (!cpu_has_v2()) {
        return false;
    }
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
    // OSXSAVE and AVX must both be present before XGETBV is legal.
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0
        || (ecx & (1U << 27U)) == 0 || (ecx & (1U << 28U)) == 0) {
        return false;
    }
    unsigned xcr0Low = 0;
    unsigned xcr0High = 0;
    __asm__ __volatile__("xgetbv"
                         : "=a"(xcr0Low), "=d"(xcr0High)
                         : "c"(0));
    // XMM (bit 1) and YMM (bit 2) state must be enabled by the OS.
    if ((xcr0Low & 0x6U) != 0x6U) {
        return false;
    }
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) == 0) {
        return false;
    }
    return (ebx & (1U << 5U)) != 0;
}

bool
cpu_has_v4()
{
    if (!cpu_has_v2()) {
        return false;
    }
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
    // OSXSAVE and AVX must both be present before XGETBV is legal.
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0
        || (ecx & (1U << 27U)) == 0 || (ecx & (1U << 28U)) == 0) {
        return false;
    }
    unsigned xcr0Low = 0;
    unsigned xcr0High = 0;
    __asm__ __volatile__("xgetbv"
                         : "=a"(xcr0Low), "=d"(xcr0High)
                         : "c"(0));
    // XMM, YMM, opmask, ZMM_Hi256 and Hi16_ZMM state.
    if ((xcr0Low & 0xE6U) != 0xE6U) {
        return false;
    }
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) == 0) {
        return false;
    }
    // AVX512F, AVX512BW, AVX512VL.
    constexpr unsigned NEEDED = (1U << 16U) | (1U << 30U) | (1U << 31U);
    return (ebx & NEEDED) == NEEDED;
}

SimdLevel
simd_level()
{
    static const SimdLevel level = [] {
        if (cpu_has_v4()) {
            return SimdLevel::V4;
        }
        if (cpu_has_v3()) {
            return SimdLevel::V3;
        }
        if (cpu_has_v2()) {
            return SimdLevel::V2;
        }
        return SimdLevel::V1;
    }();
    return level;
}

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

inline uint64_t
sum_u64(__m128i value)
{
    value = _mm_add_epi64(value, _mm_unpackhi_epi64(value, value));
    return static_cast<uint64_t>(_mm_cvtsi128_si64(value));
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

// x86-64-v1 (SSE2) row kernels.  The baseline has no byte absolute value or
// variable blend, so both are emulated with compare/mask operations.

inline __m128i
abs8_v1(__m128i value)
{
    const __m128i negative = _mm_cmpgt_epi8(_mm_setzero_si128(), value);
    return _mm_sub_epi8(_mm_xor_si128(value, negative), negative);
}

inline __m128i
blendv_v1(__m128i ifTrue, __m128i ifFalse, __m128i mask)
{
    return _mm_or_si128(_mm_and_si128(mask, ifTrue),
                        _mm_andnot_si128(mask, ifFalse));
}

// Paeth compares clamped 8-bit distances so all operations stay in byte
// lanes; clamping preserves the winner and the a-before-b tie order.
void
paeth_v1(uint8_t* dst,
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
    const __m128i zero = _mm_setzero_si128();
    for (; x + 16 <= rowBytes; x += 16) {
        const __m128i value = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(row + x));
        const __m128i left = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(row + x - bpp));
        const __m128i up = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(previous + x));
        const __m128i upLeft = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(previous + x - bpp));
        const __m128i posLeft = _mm_subs_epu8(left, upLeft);
        const __m128i negLeft = _mm_subs_epu8(upLeft, left);
        const __m128i posUp = _mm_subs_epu8(up, upLeft);
        const __m128i negUp = _mm_subs_epu8(upLeft, up);
        const __m128i dLeft = _mm_or_si128(posUp, negUp);
        const __m128i dUp = _mm_or_si128(posLeft, negLeft);
        const __m128i geLeft = _mm_cmpeq_epi8(negLeft, zero);
        const __m128i geUp = _mm_cmpeq_epi8(negUp, zero);
        const __m128i sameSide = _mm_cmpeq_epi8(geLeft, geUp);
        const __m128i absDiff = _mm_or_si128(
            _mm_subs_epu8(dUp, dLeft), _mm_subs_epu8(dLeft, dUp));
        const __m128i satSum = _mm_adds_epu8(dUp, dLeft);
        const __m128i dUpLeft = blendv_v1(satSum, absDiff, sameSide);
        const __m128i smallest = _mm_min_epu8(
            dLeft, _mm_min_epu8(dUp, dUpLeft));
        const __m128i pickLeft = _mm_cmpeq_epi8(dLeft, smallest);
        const __m128i pickUp = _mm_andnot_si128(
            pickLeft, _mm_cmpeq_epi8(dUp, smallest));
        __m128i pred = blendv_v1(up, upLeft, pickUp);
        pred = blendv_v1(left, pred, pickLeft);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x),
                         _mm_sub_epi8(value, pred));
    }
    for (; x < rowBytes; ++x) {
        dst[x] = static_cast<uint8_t>(row[x]
            - paeth_byte(row[x - bpp], previous[x], previous[x - bpp]));
    }
}

int
min_sum_v1(const uint8_t* row,
           const uint8_t* previous,
           size_t rowBytes,
           size_t bpp,
           uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    const __m128i zero = _mm_setzero_si128();
    size_t x = prefix;
    if (maxFilter == 1) {
        for (size_t i = 0; i < prefix; ++i) {
            const uint32_t cost = absolute_byte(row[i]);
            costs[0] += cost;
            costs[1] += cost;
        }
        __m128i acc0 = zero;
        __m128i acc1 = zero;
        for (; x + 16 <= rowBytes; x += 16) {
            const __m128i value = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x));
            const __m128i left = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x - bpp));
            acc0 = _mm_add_epi64(acc0,
                _mm_sad_epu8(abs8_v1(value), zero));
            acc1 = _mm_add_epi64(acc1, _mm_sad_epu8(
                abs8_v1(_mm_sub_epi8(value, left)), zero));
        }
        costs[0] += sum_u64(acc0);
        costs[1] += sum_u64(acc1);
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
        const __m128i ones = _mm_set1_epi8(1);
        __m128i acc0 = zero;
        __m128i acc1 = zero;
        __m128i acc2 = zero;
        __m128i acc3 = zero;
        __m128i acc4 = zero;
        for (; x + 16 <= rowBytes; x += 16) {
            const __m128i value = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x));
            const __m128i left = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x - bpp));
            const __m128i up = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(previous + x));
            const __m128i upLeft = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(previous + x - bpp));
            const __m128i diff0 = value;
            const __m128i diff1 = _mm_sub_epi8(value, left);
            const __m128i diff2 = _mm_sub_epi8(value, up);
            const __m128i parity = _mm_and_si128(
                _mm_xor_si128(left, up), ones);
            const __m128i average = _mm_sub_epi8(
                _mm_avg_epu8(left, up), parity);
            const __m128i diff3 = _mm_sub_epi8(value, average);

            const __m128i posLeft = _mm_subs_epu8(left, upLeft);
            const __m128i negLeft = _mm_subs_epu8(upLeft, left);
            const __m128i posUp = _mm_subs_epu8(up, upLeft);
            const __m128i negUp = _mm_subs_epu8(upLeft, up);
            const __m128i dLeft = _mm_or_si128(posUp, negUp);
            const __m128i dUp = _mm_or_si128(posLeft, negLeft);
            const __m128i geLeft = _mm_cmpeq_epi8(negLeft, zero);
            const __m128i geUp = _mm_cmpeq_epi8(negUp, zero);
            const __m128i sameSide = _mm_cmpeq_epi8(geLeft, geUp);
            const __m128i absDiff = _mm_or_si128(
                _mm_subs_epu8(dUp, dLeft), _mm_subs_epu8(dLeft, dUp));
            const __m128i satSum = _mm_adds_epu8(dUp, dLeft);
            const __m128i dUpLeft = blendv_v1(satSum, absDiff, sameSide);
            const __m128i smallest = _mm_min_epu8(
                dLeft, _mm_min_epu8(dUp, dUpLeft));
            const __m128i pickLeft = _mm_cmpeq_epi8(dLeft, smallest);
            const __m128i pickUp = _mm_andnot_si128(
                pickLeft, _mm_cmpeq_epi8(dUp, smallest));
            __m128i pred = blendv_v1(up, upLeft, pickUp);
            pred = blendv_v1(left, pred, pickLeft);
            const __m128i diff4 = _mm_sub_epi8(value, pred);

            acc0 = _mm_add_epi64(acc0,
                _mm_sad_epu8(abs8_v1(diff0), zero));
            acc1 = _mm_add_epi64(acc1,
                _mm_sad_epu8(abs8_v1(diff1), zero));
            acc2 = _mm_add_epi64(acc2,
                _mm_sad_epu8(abs8_v1(diff2), zero));
            acc3 = _mm_add_epi64(acc3,
                _mm_sad_epu8(abs8_v1(diff3), zero));
            acc4 = _mm_add_epi64(acc4,
                _mm_sad_epu8(abs8_v1(diff4), zero));
        }
        costs[0] += sum_u64(acc0);
        costs[1] += sum_u64(acc1);
        costs[2] += sum_u64(acc2);
        costs[3] += sum_u64(acc3);
        costs[4] += sum_u64(acc4);
    } else {
        return -1;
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
    return static_cast<int>(pick_min_sum(costs, maxFilter));
}

// x86-64-v2 (SSSE3/SSE4.1) row kernels.  Byte absolute value and variable
// blend replace the v1 mask emulation, and both Paeth and MinSum stay at 16
// bytes per iteration.

PIBP_X86_TARGET("ssse3,sse4.1")
void
paeth_v2(uint8_t* dst,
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
    const __m128i zero = _mm_setzero_si128();
    for (; x + 16 <= rowBytes; x += 16) {
        const __m128i value = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(row + x));
        const __m128i left = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(row + x - bpp));
        const __m128i up = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(previous + x));
        const __m128i upLeft = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(previous + x - bpp));
        const __m128i posLeft = _mm_subs_epu8(left, upLeft);
        const __m128i negLeft = _mm_subs_epu8(upLeft, left);
        const __m128i posUp = _mm_subs_epu8(up, upLeft);
        const __m128i negUp = _mm_subs_epu8(upLeft, up);
        const __m128i dLeft = _mm_or_si128(posUp, negUp);
        const __m128i dUp = _mm_or_si128(posLeft, negLeft);
        const __m128i geLeft = _mm_cmpeq_epi8(negLeft, zero);
        const __m128i geUp = _mm_cmpeq_epi8(negUp, zero);
        const __m128i sameSide = _mm_cmpeq_epi8(geLeft, geUp);
        const __m128i absDiff = _mm_or_si128(
            _mm_subs_epu8(dUp, dLeft), _mm_subs_epu8(dLeft, dUp));
        const __m128i satSum = _mm_adds_epu8(dUp, dLeft);
        const __m128i dUpLeft = _mm_blendv_epi8(absDiff, satSum, sameSide);
        const __m128i smallest = _mm_min_epu8(
            dLeft, _mm_min_epu8(dUp, dUpLeft));
        const __m128i pickLeft = _mm_cmpeq_epi8(dLeft, smallest);
        const __m128i pickUp = _mm_andnot_si128(
            pickLeft, _mm_cmpeq_epi8(dUp, smallest));
        __m128i pred = _mm_blendv_epi8(upLeft, up, pickUp);
        pred = _mm_blendv_epi8(pred, left, pickLeft);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x),
                         _mm_sub_epi8(value, pred));
    }
    for (; x < rowBytes; ++x) {
        dst[x] = static_cast<uint8_t>(row[x]
            - paeth_byte(row[x - bpp], previous[x], previous[x - bpp]));
    }
}

PIBP_X86_TARGET("ssse3,sse4.1")
int
min_sum_v2(const uint8_t* row,
           const uint8_t* previous,
           size_t rowBytes,
           size_t bpp,
           uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    const __m128i zero = _mm_setzero_si128();
    size_t x = prefix;
    if (maxFilter == 1) {
        for (size_t i = 0; i < prefix; ++i) {
            const uint32_t cost = absolute_byte(row[i]);
            costs[0] += cost;
            costs[1] += cost;
        }
        __m128i acc0 = zero;
        __m128i acc1 = zero;
        for (; x + 16 <= rowBytes; x += 16) {
            const __m128i value = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x));
            const __m128i left = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x - bpp));
            acc0 = _mm_add_epi64(acc0,
                _mm_sad_epu8(_mm_abs_epi8(value), zero));
            acc1 = _mm_add_epi64(acc1, _mm_sad_epu8(
                _mm_abs_epi8(_mm_sub_epi8(value, left)), zero));
        }
        costs[0] += sum_u64(acc0);
        costs[1] += sum_u64(acc1);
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
        const __m128i ones = _mm_set1_epi8(1);
        __m128i acc0 = zero;
        __m128i acc1 = zero;
        __m128i acc2 = zero;
        __m128i acc3 = zero;
        __m128i acc4 = zero;
        for (; x + 16 <= rowBytes; x += 16) {
            const __m128i value = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x));
            const __m128i left = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(row + x - bpp));
            const __m128i up = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(previous + x));
            const __m128i upLeft = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(previous + x - bpp));
            const __m128i diff0 = value;
            const __m128i diff1 = _mm_sub_epi8(value, left);
            const __m128i diff2 = _mm_sub_epi8(value, up);
            const __m128i parity = _mm_and_si128(
                _mm_xor_si128(left, up), ones);
            const __m128i average = _mm_sub_epi8(
                _mm_avg_epu8(left, up), parity);
            const __m128i diff3 = _mm_sub_epi8(value, average);

            const __m128i posLeft = _mm_subs_epu8(left, upLeft);
            const __m128i negLeft = _mm_subs_epu8(upLeft, left);
            const __m128i posUp = _mm_subs_epu8(up, upLeft);
            const __m128i negUp = _mm_subs_epu8(upLeft, up);
            const __m128i dLeft = _mm_or_si128(posUp, negUp);
            const __m128i dUp = _mm_or_si128(posLeft, negLeft);
            const __m128i geLeft = _mm_cmpeq_epi8(negLeft, zero);
            const __m128i geUp = _mm_cmpeq_epi8(negUp, zero);
            const __m128i sameSide = _mm_cmpeq_epi8(geLeft, geUp);
            const __m128i absDiff = _mm_or_si128(
                _mm_subs_epu8(dUp, dLeft), _mm_subs_epu8(dLeft, dUp));
            const __m128i satSum = _mm_adds_epu8(dUp, dLeft);
            const __m128i dUpLeft = _mm_blendv_epi8(
                absDiff, satSum, sameSide);
            const __m128i smallest = _mm_min_epu8(
                dLeft, _mm_min_epu8(dUp, dUpLeft));
            const __m128i pickLeft = _mm_cmpeq_epi8(dLeft, smallest);
            const __m128i pickUp = _mm_andnot_si128(
                pickLeft, _mm_cmpeq_epi8(dUp, smallest));
            __m128i pred = _mm_blendv_epi8(upLeft, up, pickUp);
            pred = _mm_blendv_epi8(pred, left, pickLeft);
            const __m128i diff4 = _mm_sub_epi8(value, pred);

            acc0 = _mm_add_epi64(acc0,
                _mm_sad_epu8(_mm_abs_epi8(diff0), zero));
            acc1 = _mm_add_epi64(acc1,
                _mm_sad_epu8(_mm_abs_epi8(diff1), zero));
            acc2 = _mm_add_epi64(acc2,
                _mm_sad_epu8(_mm_abs_epi8(diff2), zero));
            acc3 = _mm_add_epi64(acc3,
                _mm_sad_epu8(_mm_abs_epi8(diff3), zero));
            acc4 = _mm_add_epi64(acc4,
                _mm_sad_epu8(_mm_abs_epi8(diff4), zero));
        }
        costs[0] += sum_u64(acc0);
        costs[1] += sum_u64(acc1);
        costs[2] += sum_u64(acc2);
        costs[3] += sum_u64(acc3);
        costs[4] += sum_u64(acc4);
    } else {
        return -1;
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
    return static_cast<int>(pick_min_sum(costs, maxFilter));
}

// x86-64-v3 (AVX2) row kernels double the row width to 32 bytes.

PIBP_X86_TARGET("avx2")
void
paeth_avx2(uint8_t* dst,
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
    const __m256i zero = _mm256_setzero_si256();
    for (; x + 32 <= rowBytes; x += 32) {
        const __m256i value = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(row + x));
        const __m256i left = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(row + x - bpp));
        const __m256i up = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(previous + x));
        const __m256i upLeft = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(previous + x - bpp));
        const __m256i posLeft = _mm256_subs_epu8(left, upLeft);
        const __m256i negLeft = _mm256_subs_epu8(upLeft, left);
        const __m256i posUp = _mm256_subs_epu8(up, upLeft);
        const __m256i negUp = _mm256_subs_epu8(upLeft, up);
        const __m256i dLeft = _mm256_or_si256(posUp, negUp);
        const __m256i dUp = _mm256_or_si256(posLeft, negLeft);
        const __m256i geLeft = _mm256_cmpeq_epi8(negLeft, zero);
        const __m256i geUp = _mm256_cmpeq_epi8(negUp, zero);
        const __m256i sameSide = _mm256_cmpeq_epi8(geLeft, geUp);
        const __m256i absDiff = _mm256_or_si256(
            _mm256_subs_epu8(dUp, dLeft), _mm256_subs_epu8(dLeft, dUp));
        const __m256i satSum = _mm256_adds_epu8(dUp, dLeft);
        const __m256i dUpLeft = _mm256_blendv_epi8(
            absDiff, satSum, sameSide);
        const __m256i smallest = _mm256_min_epu8(
            dLeft, _mm256_min_epu8(dUp, dUpLeft));
        const __m256i pickLeft = _mm256_cmpeq_epi8(dLeft, smallest);
        const __m256i pickUp = _mm256_andnot_si256(
            pickLeft, _mm256_cmpeq_epi8(dUp, smallest));
        __m256i pred = _mm256_blendv_epi8(upLeft, up, pickUp);
        pred = _mm256_blendv_epi8(pred, left, pickLeft);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x),
                            _mm256_sub_epi8(value, pred));
    }
    for (; x < rowBytes; ++x) {
        dst[x] = static_cast<uint8_t>(row[x]
            - paeth_byte(row[x - bpp], previous[x], previous[x - bpp]));
    }
}

PIBP_X86_TARGET("avx2")
inline uint64_t
sum_u64_avx2(__m256i value)
{
    const __m128i low = _mm256_castsi256_si128(value);
    const __m128i high = _mm256_extracti128_si256(value, 1);
    return sum_u64(_mm_add_epi64(low, high));
}

PIBP_X86_TARGET("avx2")
int
min_sum_avx2(const uint8_t* row,
             const uint8_t* previous,
             size_t rowBytes,
             size_t bpp,
             uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    const __m256i zero = _mm256_setzero_si256();
    size_t x = prefix;
    if (maxFilter == 1) {
        for (size_t i = 0; i < prefix; ++i) {
            const uint32_t cost = absolute_byte(row[i]);
            costs[0] += cost;
            costs[1] += cost;
        }
        __m256i acc0 = zero;
        __m256i acc1 = zero;
        for (; x + 32 <= rowBytes; x += 32) {
            const __m256i value = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(row + x));
            const __m256i left = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(row + x - bpp));
            acc0 = _mm256_add_epi64(acc0,
                _mm256_sad_epu8(_mm256_abs_epi8(value), zero));
            acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(
                _mm256_abs_epi8(_mm256_sub_epi8(value, left)), zero));
        }
        costs[0] += sum_u64_avx2(acc0);
        costs[1] += sum_u64_avx2(acc1);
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
        const __m256i ones = _mm256_set1_epi8(1);
        __m256i acc0 = zero;
        __m256i acc1 = zero;
        __m256i acc2 = zero;
        __m256i acc3 = zero;
        __m256i acc4 = zero;
        for (; x + 32 <= rowBytes; x += 32) {
            const __m256i value = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(row + x));
            const __m256i left = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(row + x - bpp));
            const __m256i up = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(previous + x));
            const __m256i upLeft = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(previous + x - bpp));
            const __m256i diff0 = value;
            const __m256i diff1 = _mm256_sub_epi8(value, left);
            const __m256i diff2 = _mm256_sub_epi8(value, up);
            const __m256i parity = _mm256_and_si256(
                _mm256_xor_si256(left, up), ones);
            const __m256i average = _mm256_sub_epi8(
                _mm256_avg_epu8(left, up), parity);
            const __m256i diff3 = _mm256_sub_epi8(value, average);

            const __m256i posLeft = _mm256_subs_epu8(left, upLeft);
            const __m256i negLeft = _mm256_subs_epu8(upLeft, left);
            const __m256i posUp = _mm256_subs_epu8(up, upLeft);
            const __m256i negUp = _mm256_subs_epu8(upLeft, up);
            const __m256i dLeft = _mm256_or_si256(posUp, negUp);
            const __m256i dUp = _mm256_or_si256(posLeft, negLeft);
            const __m256i geLeft = _mm256_cmpeq_epi8(negLeft, zero);
            const __m256i geUp = _mm256_cmpeq_epi8(negUp, zero);
            const __m256i sameSide = _mm256_cmpeq_epi8(geLeft, geUp);
            const __m256i absDiff = _mm256_or_si256(
                _mm256_subs_epu8(dUp, dLeft), _mm256_subs_epu8(dLeft, dUp));
            const __m256i satSum = _mm256_adds_epu8(dUp, dLeft);
            const __m256i dUpLeft = _mm256_blendv_epi8(
                absDiff, satSum, sameSide);
            const __m256i smallest = _mm256_min_epu8(
                dLeft, _mm256_min_epu8(dUp, dUpLeft));
            const __m256i pickLeft = _mm256_cmpeq_epi8(dLeft, smallest);
            const __m256i pickUp = _mm256_andnot_si256(
                pickLeft, _mm256_cmpeq_epi8(dUp, smallest));
            __m256i pred = _mm256_blendv_epi8(upLeft, up, pickUp);
            pred = _mm256_blendv_epi8(pred, left, pickLeft);
            const __m256i diff4 = _mm256_sub_epi8(value, pred);

            acc0 = _mm256_add_epi64(acc0,
                _mm256_sad_epu8(_mm256_abs_epi8(diff0), zero));
            acc1 = _mm256_add_epi64(acc1,
                _mm256_sad_epu8(_mm256_abs_epi8(diff1), zero));
            acc2 = _mm256_add_epi64(acc2,
                _mm256_sad_epu8(_mm256_abs_epi8(diff2), zero));
            acc3 = _mm256_add_epi64(acc3,
                _mm256_sad_epu8(_mm256_abs_epi8(diff3), zero));
            acc4 = _mm256_add_epi64(acc4,
                _mm256_sad_epu8(_mm256_abs_epi8(diff4), zero));
        }
        costs[0] += sum_u64_avx2(acc0);
        costs[1] += sum_u64_avx2(acc1);
        costs[2] += sum_u64_avx2(acc2);
        costs[3] += sum_u64_avx2(acc3);
        costs[4] += sum_u64_avx2(acc4);
    } else {
        return -1;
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
    return static_cast<int>(pick_min_sum(costs, maxFilter));
}

// x86-64-v4 (AVX-512F/BW/VL) row kernels widen Paeth and MinSum to 64 bytes
// per iteration and select through opmask registers.

PIBP_X86_TARGET("avx512f,avx512bw,avx512vl")
void
paeth_avx512(uint8_t* dst,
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
    const __m512i zero = _mm512_setzero_si512();
    for (; x + 64 <= rowBytes; x += 64) {
        const __m512i value = _mm512_loadu_si512(
            reinterpret_cast<const void*>(row + x));
        const __m512i left = _mm512_loadu_si512(
            reinterpret_cast<const void*>(row + x - bpp));
        const __m512i up = _mm512_loadu_si512(
            reinterpret_cast<const void*>(previous + x));
        const __m512i upLeft = _mm512_loadu_si512(
            reinterpret_cast<const void*>(previous + x - bpp));
        const __m512i posLeft = _mm512_subs_epu8(left, upLeft);
        const __m512i negLeft = _mm512_subs_epu8(upLeft, left);
        const __m512i posUp = _mm512_subs_epu8(up, upLeft);
        const __m512i negUp = _mm512_subs_epu8(upLeft, up);
        const __m512i dLeft = _mm512_or_si512(posUp, negUp);
        const __m512i dUp = _mm512_or_si512(posLeft, negLeft);
        const __mmask64 geLeft = _mm512_cmpeq_epi8_mask(negLeft, zero);
        const __mmask64 geUp = _mm512_cmpeq_epi8_mask(negUp, zero);
        const __mmask64 sameSide = static_cast<__mmask64>(
            ~(geLeft ^ geUp));
        const __m512i absDiff = _mm512_or_si512(
            _mm512_subs_epu8(dUp, dLeft), _mm512_subs_epu8(dLeft, dUp));
        const __m512i satSum = _mm512_adds_epu8(dUp, dLeft);
        const __m512i dUpLeft = _mm512_mask_blend_epi8(
            sameSide, absDiff, satSum);
        const __m512i smallest = _mm512_min_epu8(
            dLeft, _mm512_min_epu8(dUp, dUpLeft));
        const __mmask64 pickLeft = _mm512_cmpeq_epi8_mask(dLeft, smallest);
        const __mmask64 pickUp = static_cast<__mmask64>(
            _mm512_cmpeq_epi8_mask(dUp, smallest) & ~pickLeft);
        __m512i pred = _mm512_mask_blend_epi8(pickUp, upLeft, up);
        pred = _mm512_mask_blend_epi8(pickLeft, pred, left);
        _mm512_storeu_si512(reinterpret_cast<void*>(dst + x),
                            _mm512_sub_epi8(value, pred));
    }
    for (; x < rowBytes; ++x) {
        dst[x] = static_cast<uint8_t>(row[x]
            - paeth_byte(row[x - bpp], previous[x], previous[x - bpp]));
    }
}

PIBP_X86_TARGET("avx512f,avx512bw,avx512vl")
int
min_sum_avx512(const uint8_t* row,
               const uint8_t* previous,
               size_t rowBytes,
               size_t bpp,
               uint8_t maxFilter)
{
    uint64_t costs[5] = { 0, 0, 0, 0, 0 };
    const size_t prefix = std::min(bpp, rowBytes);
    const __m512i zero = _mm512_setzero_si512();
    size_t x = prefix;
    if (maxFilter == 1) {
        for (size_t i = 0; i < prefix; ++i) {
            const uint32_t cost = absolute_byte(row[i]);
            costs[0] += cost;
            costs[1] += cost;
        }
        __m512i acc0 = zero;
        __m512i acc1 = zero;
        for (; x + 64 <= rowBytes; x += 64) {
            const __m512i value = _mm512_loadu_si512(
                reinterpret_cast<const void*>(row + x));
            const __m512i left = _mm512_loadu_si512(
                reinterpret_cast<const void*>(row + x - bpp));
            acc0 = _mm512_add_epi64(acc0,
                _mm512_sad_epu8(_mm512_abs_epi8(value), zero));
            acc1 = _mm512_add_epi64(acc1, _mm512_sad_epu8(
                _mm512_abs_epi8(_mm512_sub_epi8(value, left)), zero));
        }
        costs[0] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc0));
        costs[1] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc1));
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
        const __m512i ones = _mm512_set1_epi8(1);
        __m512i acc0 = zero;
        __m512i acc1 = zero;
        __m512i acc2 = zero;
        __m512i acc3 = zero;
        __m512i acc4 = zero;
        for (; x + 64 <= rowBytes; x += 64) {
            const __m512i value = _mm512_loadu_si512(
                reinterpret_cast<const void*>(row + x));
            const __m512i left = _mm512_loadu_si512(
                reinterpret_cast<const void*>(row + x - bpp));
            const __m512i up = _mm512_loadu_si512(
                reinterpret_cast<const void*>(previous + x));
            const __m512i upLeft = _mm512_loadu_si512(
                reinterpret_cast<const void*>(previous + x - bpp));
            const __m512i diff0 = value;
            const __m512i diff1 = _mm512_sub_epi8(value, left);
            const __m512i diff2 = _mm512_sub_epi8(value, up);
            const __m512i parity = _mm512_and_si512(
                _mm512_xor_si512(left, up), ones);
            const __m512i average = _mm512_sub_epi8(
                _mm512_avg_epu8(left, up), parity);
            const __m512i diff3 = _mm512_sub_epi8(value, average);

            const __m512i posLeft = _mm512_subs_epu8(left, upLeft);
            const __m512i negLeft = _mm512_subs_epu8(upLeft, left);
            const __m512i posUp = _mm512_subs_epu8(up, upLeft);
            const __m512i negUp = _mm512_subs_epu8(upLeft, up);
            const __m512i dLeft = _mm512_or_si512(posUp, negUp);
            const __m512i dUp = _mm512_or_si512(posLeft, negLeft);
            const __mmask64 geLeft = _mm512_cmpeq_epi8_mask(negLeft, zero);
            const __mmask64 geUp = _mm512_cmpeq_epi8_mask(negUp, zero);
            const __mmask64 sameSide = static_cast<__mmask64>(
                ~(geLeft ^ geUp));
            const __m512i absDiff = _mm512_or_si512(
                _mm512_subs_epu8(dUp, dLeft), _mm512_subs_epu8(dLeft, dUp));
            const __m512i satSum = _mm512_adds_epu8(dUp, dLeft);
            const __m512i dUpLeft = _mm512_mask_blend_epi8(
                sameSide, absDiff, satSum);
            const __m512i smallest = _mm512_min_epu8(
                dLeft, _mm512_min_epu8(dUp, dUpLeft));
            const __mmask64 pickLeft = _mm512_cmpeq_epi8_mask(
                dLeft, smallest);
            const __mmask64 pickUp = static_cast<__mmask64>(
                _mm512_cmpeq_epi8_mask(dUp, smallest) & ~pickLeft);
            __m512i pred = _mm512_mask_blend_epi8(pickUp, upLeft, up);
            pred = _mm512_mask_blend_epi8(pickLeft, pred, left);
            const __m512i diff4 = _mm512_sub_epi8(value, pred);

            acc0 = _mm512_add_epi64(acc0,
                _mm512_sad_epu8(_mm512_abs_epi8(diff0), zero));
            acc1 = _mm512_add_epi64(acc1,
                _mm512_sad_epu8(_mm512_abs_epi8(diff1), zero));
            acc2 = _mm512_add_epi64(acc2,
                _mm512_sad_epu8(_mm512_abs_epi8(diff2), zero));
            acc3 = _mm512_add_epi64(acc3,
                _mm512_sad_epu8(_mm512_abs_epi8(diff3), zero));
            acc4 = _mm512_add_epi64(acc4,
                _mm512_sad_epu8(_mm512_abs_epi8(diff4), zero));
        }
        costs[0] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc0));
        costs[1] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc1));
        costs[2] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc2));
        costs[3] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc3));
        costs[4] += static_cast<uint64_t>(_mm512_reduce_add_epi64(acc4));
    } else {
        return -1;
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
    return static_cast<int>(pick_min_sum(costs, maxFilter));
}
}  // namespace

void
paeth_filter_row_x86(uint8_t* dst,
                     const uint8_t* row,
                     const uint8_t* previous,
                     size_t rowBytes,
                     size_t bpp)
{
    switch (simd_level()) {
        case SimdLevel::V4:
            paeth_avx512(dst, row, previous, rowBytes, bpp);
            break;
        case SimdLevel::V3:
            paeth_avx2(dst, row, previous, rowBytes, bpp);
            break;
        case SimdLevel::V2:
            paeth_v2(dst, row, previous, rowBytes, bpp);
            break;
        default:
            paeth_v1(dst, row, previous, rowBytes, bpp);
            break;
    }
}

uint8_t
choose_min_sum_filter_x86(const uint8_t* row,
                          const uint8_t* previous,
                          size_t rowBytes,
                          size_t bpp,
                          uint8_t maxFilter)
{
    int chosen = -1;
    switch (simd_level()) {
        case SimdLevel::V4:
            chosen = min_sum_avx512(
                row, previous, rowBytes, bpp, maxFilter);
            break;
        case SimdLevel::V3:
            chosen = min_sum_avx2(
                row, previous, rowBytes, bpp, maxFilter);
            break;
        case SimdLevel::V2:
            chosen = min_sum_v2(
                row, previous, rowBytes, bpp, maxFilter);
            break;
        default:
            chosen = min_sum_v1(
                row, previous, rowBytes, bpp, maxFilter);
            break;
    }
    if (chosen < 0) {
        return choose_min_sum_filter_scalar(
            row, previous, rowBytes, bpp, maxFilter);
    }
    return static_cast<uint8_t>(chosen);
}
}  // namespace pibp

#undef PIBP_X86_TARGET

#endif  // PIBP_FILTER_X86
