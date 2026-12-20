#include "unfilter.hpp"

#if defined(PIBP_UNFILTER_X86)

#include <cpuid.h>
#include <immintrin.h>

#include <cstring>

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

// The 3- and 4-byte pixel kernels only call load4() while at least four
// bytes remain in the row, so the extra byte is always within the row.  A
// final 3-byte pixel uses load3(), which reads exactly three bytes.
__m128i
load4(const void* p)
{
    int value = 0;
    std::memcpy(&value, p, sizeof(value));
    return _mm_cvtsi32_si128(value);
}

__m128i
load3(const void* p)
{
    uint32_t value = 0;
    std::memcpy(&value, p, 3);
    return _mm_cvtsi32_si128(static_cast<int>(value));
}

// Load the packed bpp bytes immediately to the left of a strip.  A null
// pointer is the start of a row, where the left pixel is zero.
__m128i
pixel_seed(const uint8_t* p, uint8_t bpp)
{
    if (p == nullptr) {
        return _mm_setzero_si128();
    }
    return bpp == 3 ? load3(p) : load4(p);
}

void
store3(void* p, __m128i value)
{
    // Extract the low three bytes directly; letting memcpy() see a 3-byte
    // copy here makes GCC spill the vector to the stack and reload it.
    const uint32_t tmp = static_cast<uint32_t>(_mm_cvtsi128_si32(value));
    const uint16_t lo = static_cast<uint16_t>(tmp);
    std::memcpy(p, &lo, 2);
    static_cast<uint8_t*>(p)[2] = static_cast<uint8_t>(tmp >> 16U);
}

void
store4(void* p, __m128i value)
{
    const int tmp = _mm_cvtsi128_si32(value);
    std::memcpy(p, &tmp, 4);
}

// x86-64-v1 (SSE2) row kernels.

void
sub3_v1(uint8_t* dst, const uint8_t* src, size_t size, __m128i previous)
{
    while (size >= 4) {
        previous = _mm_add_epi8(load4(src), previous);
        store3(dst, previous);
        src += 3;
        dst += 3;
        size -= 3;
    }
    if (size != 0) {
        previous = _mm_add_epi8(load3(src), previous);
        store3(dst, previous);
    }
}

void
sub4_v1(uint8_t* dst, const uint8_t* src, size_t size, __m128i previous)
{
    size += 4;
    while (size > 4) {
        previous = _mm_add_epi8(load4(src), previous);
        store4(dst, previous);
        src += 4;
        dst += 4;
        size -= 4;
    }
}

void
avg3_v1(uint8_t* dst,
        const uint8_t* src,
        const uint8_t* prev,
        size_t size,
        __m128i previous)
{
    const __m128i one = _mm_set1_epi8(1);
    while (size >= 4) {
        const __m128i up = load4(prev);
        const __m128i left = previous;
        const __m128i row = load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store3(dst, previous);
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        const __m128i up = load3(prev);
        const __m128i left = previous;
        const __m128i row = load3(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        store3(dst, _mm_add_epi8(row, average));
    }
}

void
avg4_v1(uint8_t* dst,
        const uint8_t* src,
        const uint8_t* prev,
        size_t size,
        __m128i previous)
{
    const __m128i one = _mm_set1_epi8(1);
    size += 4;
    while (size > 4) {
        const __m128i up = load4(prev);
        const __m128i left = previous;
        const __m128i row = load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store4(dst, previous);
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

__m128i
abs16_v1(__m128i value)
{
    const __m128i negative = _mm_cmplt_epi16(value, _mm_setzero_si128());
    value = _mm_xor_si128(value, negative);
    return _mm_sub_epi16(value, negative);
}

__m128i
select16_v1(__m128i condition, __m128i ifTrue, __m128i ifFalse)
{
    return _mm_or_si128(_mm_and_si128(condition, ifTrue),
                        _mm_andnot_si128(condition, ifFalse));
}

void
paeth3_v1(uint8_t* dst,
          const uint8_t* src,
          const uint8_t* prev,
          size_t size,
          __m128i upSeed,
          __m128i rowSeed)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i up = _mm_unpacklo_epi8(upSeed, zero);
    __m128i row = _mm_unpacklo_epi8(rowSeed, zero);
    __m128i upLeft = up;
    __m128i left = row;
    auto step = [&](const __m128i nextUp, const __m128i nextRow) {
        upLeft = up;
        up = _mm_unpacklo_epi8(nextUp, zero);
        left = row;
        row = _mm_unpacklo_epi8(nextRow, zero);
        const __m128i pa = _mm_sub_epi16(up, upLeft);
        const __m128i pb = _mm_sub_epi16(left, upLeft);
        const __m128i pc = _mm_add_epi16(pa, pb);
        const __m128i absA = abs16_v1(pa);
        const __m128i absB = abs16_v1(pb);
        const __m128i absC = abs16_v1(pc);
        const __m128i smallest =
            _mm_min_epi16(absC, _mm_min_epi16(absA, absB));
        const __m128i nearest = select16_v1(
            _mm_cmpeq_epi16(smallest, absA), left,
            select16_v1(_mm_cmpeq_epi16(smallest, absB), up, upLeft));
        row = _mm_add_epi8(row, nearest);
    };
    while (size >= 4) {
        step(load4(prev), load4(src));
        store3(dst, _mm_packus_epi16(row, row));
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        step(load3(prev), load3(src));
        store3(dst, _mm_packus_epi16(row, row));
    }
}

void
paeth4_v1(uint8_t* dst,
          const uint8_t* src,
          const uint8_t* prev,
          size_t size,
          __m128i upSeed,
          __m128i rowSeed)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i up = _mm_unpacklo_epi8(upSeed, zero);
    __m128i row = _mm_unpacklo_epi8(rowSeed, zero);
    __m128i upLeft = up;
    __m128i left = row;
    size += 4;
    while (size > 4) {
        upLeft = up;
        up = _mm_unpacklo_epi8(load4(prev), zero);
        left = row;
        row = _mm_unpacklo_epi8(load4(src), zero);
        const __m128i pa = _mm_sub_epi16(up, upLeft);
        const __m128i pb = _mm_sub_epi16(left, upLeft);
        const __m128i pc = _mm_add_epi16(pa, pb);
        const __m128i absA = abs16_v1(pa);
        const __m128i absB = abs16_v1(pb);
        const __m128i absC = abs16_v1(pc);
        const __m128i smallest =
            _mm_min_epi16(absC, _mm_min_epi16(absA, absB));
        const __m128i nearest = select16_v1(
            _mm_cmpeq_epi16(smallest, absA), left,
            select16_v1(_mm_cmpeq_epi16(smallest, absB), up, upLeft));
        row = _mm_add_epi8(row, nearest);
        store4(dst, _mm_packus_epi16(row, row));
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

void
up_sse2(uint8_t* dst,
        const uint8_t* src,
        const uint8_t* prev,
        size_t size)
{
    size_t x = 0;
    for (; x + 16 <= size; x += 16) {
        const __m128i a = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(src + x));
        const __m128i b = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(prev + x));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x),
                         _mm_add_epi8(a, b));
    }
    for (; x < size; ++x) {
        dst[x] = static_cast<uint8_t>(src[x] + prev[x]);
    }
}

// x86-64-v2 (SSSE3/SSE4.1) kernels.  The sequential filter dependencies keep
// these at 128 bits; unrolling two pixels and using abs/blend shortens the
// per-pixel dependency chains.

PIBP_X86_TARGET("ssse3,sse4.1")
void
sub3_v2(uint8_t* dst, const uint8_t* src, size_t size, __m128i previous)
{
    while (size >= 8) {
        previous = _mm_add_epi8(load4(src), previous);
        store3(dst, previous);
        previous = _mm_add_epi8(load4(src + 3), previous);
        store3(dst + 3, previous);
        src += 6;
        dst += 6;
        size -= 6;
    }
    while (size >= 4) {
        previous = _mm_add_epi8(load4(src), previous);
        store3(dst, previous);
        src += 3;
        dst += 3;
        size -= 3;
    }
    if (size != 0) {
        previous = _mm_add_epi8(load3(src), previous);
        store3(dst, previous);
    }
}

PIBP_X86_TARGET("ssse3,sse4.1")
void
sub4_v2(uint8_t* dst, const uint8_t* src, size_t size, __m128i previous)
{
    while (size >= 8) {
        previous = _mm_add_epi8(load4(src), previous);
        store4(dst, previous);
        previous = _mm_add_epi8(load4(src + 4), previous);
        store4(dst + 4, previous);
        src += 8;
        dst += 8;
        size -= 8;
    }
    while (size >= 4) {
        previous = _mm_add_epi8(load4(src), previous);
        store4(dst, previous);
        src += 4;
        dst += 4;
        size -= 4;
    }
}

PIBP_X86_TARGET("ssse3,sse4.1")
void
avg3_v2(uint8_t* dst,
        const uint8_t* src,
        const uint8_t* prev,
        size_t size,
        __m128i previous)
{
    const __m128i one = _mm_set1_epi8(1);
    while (size >= 8) {
        __m128i up = load4(prev);
        __m128i left = previous;
        __m128i row = load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store3(dst, previous);

        up = load4(prev + 3);
        left = previous;
        row = load4(src + 3);
        average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store3(dst + 3, previous);

        src += 6;
        dst += 6;
        prev += 6;
        size -= 6;
    }
    while (size >= 4) {
        const __m128i up = load4(prev);
        const __m128i left = previous;
        const __m128i row = load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store3(dst, previous);
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        const __m128i up = load3(prev);
        const __m128i left = previous;
        const __m128i row = load3(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        store3(dst, _mm_add_epi8(row, average));
    }
}

PIBP_X86_TARGET("ssse3,sse4.1")
void
avg4_v2(uint8_t* dst,
        const uint8_t* src,
        const uint8_t* prev,
        size_t size,
        __m128i previous)
{
    const __m128i one = _mm_set1_epi8(1);
    while (size >= 8) {
        __m128i up = load4(prev);
        __m128i left = previous;
        __m128i row = load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store4(dst, previous);

        up = load4(prev + 4);
        left = previous;
        row = load4(src + 4);
        average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store4(dst + 4, previous);

        src += 8;
        dst += 8;
        prev += 8;
        size -= 8;
    }
    while (size >= 4) {
        const __m128i up = load4(prev);
        const __m128i left = previous;
        const __m128i row = load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        store4(dst, previous);
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

#define PIBP_PAETH_STEP_V2(NEXT_UP, NEXT_ROW)                                \
    do {                                                                      \
        upLeft = up;                                                          \
        up = _mm_unpacklo_epi8((NEXT_UP), zero);                              \
        left = row;                                                           \
        row = _mm_unpacklo_epi8((NEXT_ROW), zero);                            \
        const __m128i pa = _mm_sub_epi16(up, upLeft);                         \
        const __m128i pb = _mm_sub_epi16(left, upLeft);                       \
        const __m128i pc = _mm_add_epi16(pa, pb);                             \
        const __m128i absA = _mm_abs_epi16(pa);                               \
        const __m128i absB = _mm_abs_epi16(pb);                               \
        const __m128i absC = _mm_abs_epi16(pc);                               \
        const __m128i smallest =                                              \
            _mm_min_epi16(absC, _mm_min_epi16(absA, absB));                   \
        const __m128i nearB = _mm_blendv_epi8(                                \
            upLeft, up, _mm_cmpeq_epi16(smallest, absB));                     \
        const __m128i nearest = _mm_blendv_epi8(                              \
            nearB, left, _mm_cmpeq_epi16(smallest, absA));                    \
        row = _mm_add_epi8(row, nearest);                                     \
    } while (false)

PIBP_X86_TARGET("ssse3,sse4.1")
void
paeth3_v2(uint8_t* dst,
          const uint8_t* src,
          const uint8_t* prev,
          size_t size,
          __m128i upSeed,
          __m128i rowSeed)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i up = _mm_unpacklo_epi8(upSeed, zero);
    __m128i row = _mm_unpacklo_epi8(rowSeed, zero);
    __m128i upLeft = up;
    __m128i left = row;
    while (size >= 8) {
        PIBP_PAETH_STEP_V2(load4(prev), load4(src));
        store3(dst, _mm_packus_epi16(row, row));
        PIBP_PAETH_STEP_V2(load4(prev + 3), load4(src + 3));
        store3(dst + 3, _mm_packus_epi16(row, row));
        src += 6;
        dst += 6;
        prev += 6;
        size -= 6;
    }
    while (size >= 4) {
        PIBP_PAETH_STEP_V2(load4(prev), load4(src));
        store3(dst, _mm_packus_epi16(row, row));
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        PIBP_PAETH_STEP_V2(load3(prev), load3(src));
        store3(dst, _mm_packus_epi16(row, row));
    }
}

PIBP_X86_TARGET("ssse3,sse4.1")
void
paeth4_v2(uint8_t* dst,
          const uint8_t* src,
          const uint8_t* prev,
          size_t size,
          __m128i upSeed,
          __m128i rowSeed)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i up = _mm_unpacklo_epi8(upSeed, zero);
    __m128i row = _mm_unpacklo_epi8(rowSeed, zero);
    __m128i upLeft = up;
    __m128i left = row;
    while (size >= 8) {
        PIBP_PAETH_STEP_V2(load4(prev), load4(src));
        store4(dst, _mm_packus_epi16(row, row));
        PIBP_PAETH_STEP_V2(load4(prev + 4), load4(src + 4));
        store4(dst + 4, _mm_packus_epi16(row, row));
        src += 8;
        dst += 8;
        prev += 8;
        size -= 8;
    }
    while (size >= 4) {
        PIBP_PAETH_STEP_V2(load4(prev), load4(src));
        store4(dst, _mm_packus_epi16(row, row));
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

#undef PIBP_PAETH_STEP_V2

// x86-64-v3 (AVX2) and v4 (AVX-512BW/VL) widen Up to 32 and 64 bytes.
// Sub, Average, and Paeth keep the v2 sequential pixel kernels because their
// per-pixel dependency chains do not benefit from wider vectors.

PIBP_X86_TARGET("avx2")
void
up_avx2(uint8_t* dst,
        const uint8_t* src,
        const uint8_t* prev,
        size_t size)
{
    size_t x = 0;
    for (; x + 32 <= size; x += 32) {
        const __m256i a = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(src + x));
        const __m256i b = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(prev + x));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x),
                            _mm256_add_epi8(a, b));
    }
    up_sse2(dst + x, src + x, prev + x, size - x);
}

PIBP_X86_TARGET("avx512f,avx512bw,avx512vl")
void
up_avx512(uint8_t* dst,
          const uint8_t* src,
          const uint8_t* prev,
          size_t size)
{
    size_t x = 0;
    for (; x + 64 <= size; x += 64) {
        const __m512i a = _mm512_loadu_si512(
            reinterpret_cast<const void*>(src + x));
        const __m512i b = _mm512_loadu_si512(
            reinterpret_cast<const void*>(prev + x));
        _mm512_storeu_si512(reinterpret_cast<void*>(dst + x),
                            _mm512_add_epi8(a, b));
    }
    up_sse2(dst + x, src + x, prev + x, size - x);
}

void
unfilter_row_level(uint8_t filter,
                   const uint8_t* src,
                   const uint8_t* prev,
                   uint8_t* dst,
                   size_t size,
                   uint8_t bpp,
                   const uint8_t* left,
                   const uint8_t* upLeft,
                   SimdLevel level)
{
    if (filter == 0) {
        std::memmove(dst, src, size);
        return;
    }
    if (filter == 2) {
        if (prev == nullptr) {
            std::memmove(dst, src, size);
            return;
        }
        if (level == SimdLevel::V4) {
            up_avx512(dst, src, prev, size);
        } else if (level == SimdLevel::V3) {
            up_avx2(dst, src, prev, size);
        } else {
            up_sse2(dst, src, prev, size);
        }
        return;
    }
    // The pixel kernels use fixed-width 3- and 4-byte loads/stores.  Valid
    // PNG rows and strips are whole pixels; otherwise fall back to scalar.
    const bool pixelSimd = (bpp == 3 && size % 3U == 0)
        || (bpp == 4 && size % 4U == 0);
    if (!pixelSimd) {
        unfilter_row_strip_scalar(filter, src, prev, dst, size, bpp, left,
                                  upLeft);
        return;
    }
    if (filter == 1) {
        const __m128i seed = pixel_seed(left, bpp);
        if (level != SimdLevel::V1) {
            if (bpp == 3) {
                sub3_v2(dst, src, size, seed);
            } else {
                sub4_v2(dst, src, size, seed);
            }
        } else if (bpp == 3) {
            sub3_v1(dst, src, size, seed);
        } else {
            sub4_v1(dst, src, size, seed);
        }
    } else if (filter == 3 && prev != nullptr) {
        const __m128i seed = pixel_seed(left, bpp);
        if (level != SimdLevel::V1) {
            if (bpp == 3) {
                avg3_v2(dst, src, prev, size, seed);
            } else {
                avg4_v2(dst, src, prev, size, seed);
            }
        } else if (bpp == 3) {
            avg3_v1(dst, src, prev, size, seed);
        } else {
            avg4_v1(dst, src, prev, size, seed);
        }
    } else if (filter == 4) {
        if (prev == nullptr) {
            const __m128i seed = pixel_seed(left, bpp);
            if (level != SimdLevel::V1) {
                if (bpp == 3) {
                    sub3_v2(dst, src, size, seed);
                } else {
                    sub4_v2(dst, src, size, seed);
                }
            } else if (bpp == 3) {
                sub3_v1(dst, src, size, seed);
            } else {
                sub4_v1(dst, src, size, seed);
            }
        } else {
            const __m128i rowSeed = pixel_seed(left, bpp);
            const __m128i upSeed = pixel_seed(upLeft, bpp);
            if (level != SimdLevel::V1) {
                if (bpp == 3) {
                    paeth3_v2(dst, src, prev, size, upSeed, rowSeed);
                } else {
                    paeth4_v2(dst, src, prev, size, upSeed, rowSeed);
                }
            } else if (bpp == 3) {
                paeth3_v1(dst, src, prev, size, upSeed, rowSeed);
            } else {
                paeth4_v1(dst, src, prev, size, upSeed, rowSeed);
            }
        }
    } else {
        // Invalid filter, or Average on the first row without a previous
        // row: use the scalar strip, which handles both cases.
        unfilter_row_strip_scalar(filter, src, prev, dst, size, bpp, left,
                                  upLeft);
    }
}

void
unfilter_rows_level(const uint8_t* filtered,
                    size_t rowBytes,
                    uint32_t rows,
                    uint8_t* raw,
                    uint8_t bpp,
                    const uint8_t* prevRow,
                    SimdLevel level)
{
    const size_t stride = rowBytes + 1;
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* src = filtered + static_cast<size_t>(y) * stride;
        const uint8_t filter = src[0];
        src += 1;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        const uint8_t* prev = y == 0 ? prevRow : dst - rowBytes;
        unfilter_row_level(filter, src, prev, dst, rowBytes, bpp, nullptr,
                           nullptr, level);
    }
}
}  // namespace

void
unfilter_row_strip_x86(uint8_t filter,
                       const uint8_t* src,
                       const uint8_t* prev,
                       uint8_t* dst,
                       size_t size,
                       uint8_t bpp,
                       const uint8_t* left,
                       const uint8_t* upLeft)
{
    unfilter_row_level(filter, src, prev, dst, size, bpp, left, upLeft,
                       simd_level());
}

void
unfilter_rows_x86(const uint8_t* filtered,
                  size_t rowBytes,
                  uint32_t rows,
                  uint8_t* raw,
                  uint8_t bpp,
                  const uint8_t* prevRow)
{
    unfilter_rows_level(filtered, rowBytes, rows, raw, bpp, prevRow,
                        simd_level());
}
}  // namespace pibp

#endif  // PIBP_UNFILTER_X86
