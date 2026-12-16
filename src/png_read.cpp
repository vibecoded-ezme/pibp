#include "png.hpp"
#include "codec.hpp"
#include "pidb.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#include <zlib.h>

#if defined(__x86_64__) && !defined(PIBP_FORCE_SCALAR) \
    && (defined(__GNUC__) || defined(__clang__))
#define PIBP_X86_SIMD 1
#include <cpuid.h>
#include <immintrin.h>
#endif

#if defined(__aarch64__) && !defined(__AARCH64EB__) \
    && !defined(PIBP_FORCE_SCALAR) \
    && (defined(__GNUC__) || defined(__clang__))
#define PIBP_NEON 1
#include <arm_neon.h>
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pibp
{
namespace
{
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

// Parallel decoding only pays for itself once each worker has enough data.
constexpr size_t MIN_PARALLEL_DECODE = 256U * 1024U;
// Total filtered buffers held by the parallel piBP decoder.
constexpr size_t MAX_PARALLEL_DECODE_BYTES = 128U * 1024U * 1024U;

uint8_t
channels_for(uint8_t colorType)
{
    const uint8_t channels = png_channels(colorType);
    if (channels == 0) {
        throw std::runtime_error("unsupported PNG color type");
    }
    return channels;
}

bool
valid_depth(uint8_t colorType, uint8_t bitDepth)
{
    return png_valid_depth(colorType, bitDepth);
}

bool
is_critical(const std::array<char, 4>& type)
{
    return type[0] >= 'A' && type[0] <= 'Z';
}

bool
is_safe_to_copy(const std::array<char, 4>& type)
{
    // An uppercase fourth letter means the chunk is unsafe to copy when the
    // image data changes.  pibp re-encodes the image, so only chunks it
    // explicitly understands may bypass this check.
    return type[3] >= 'a' && type[3] <= 'z';
}

// Standard unsafe-to-copy color chunks whose meaning depends only on the
// decoded samples, color type, and bit depth, all of which pibp preserves.
// They stay valid after a lossless re-encode and are kept by default.
bool
is_standard_chunk_safe_to_keep(const std::array<char, 4>& type)
{
    static constexpr std::array<std::array<char, 4>, 6> TYPES{ {
        { 'c', 'H', 'R', 'M' },
        { 'g', 'A', 'M', 'A' },
        { 'i', 'C', 'C', 'P' },
        { 's', 'B', 'I', 'T' },
        { 's', 'R', 'G', 'B' },
        { 'c', 'I', 'C', 'P' },
    } };
    for (const std::array<char, 4>& candidate : TYPES) {
        if (candidate == type) {
            return true;
        }
    }
    return false;
}

bool
chunk_in_list(const std::vector<std::array<char, 4>>& list,
              const std::array<char, 4>& type)
{
    for (const std::array<char, 4>& candidate : list) {
        if (candidate == type) {
            return true;
        }
    }
    return false;
}

bool
should_keep_chunk(const ReadOptions& options,
                  const std::array<char, 4>& type)
{
    const bool safe = is_safe_to_copy(type);
    const bool standard = is_standard_chunk_safe_to_keep(type);
    switch (options.chunkMode) {
        case ChunkMode::Default:
            return safe || standard;
        case ChunkMode::StripSafe:
            return standard;
        case ChunkMode::StripAll:
            return false;
        case ChunkMode::Strip:
            return (safe || standard) && !chunk_in_list(options.chunkList, type);
        case ChunkMode::Keep:
            return chunk_in_list(options.chunkList, type);
    }
    return false;
}

bool
valid_chunk_type(const std::array<char, 4>& type)
{
    for (char c : type) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            return false;
        }
    }
    // The reserved bit is the third character's lowercase bit.
    return type[2] >= 'A' && type[2] <= 'Z';
}

bool
type_is(const std::array<char, 4>& type, const char* name)
{
    return std::memcmp(type.data(), name, 4) == 0;
}

std::string
type_string(const std::array<char, 4>& type)
{
    return std::string(type.data(), sizeof(type));
}

uint8_t
paeth(uint8_t a, uint8_t b, uint8_t c)
{
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = p >= static_cast<int>(a) ? p - static_cast<int>(a) : static_cast<int>(a) - p;
    const int pb = p >= static_cast<int>(b) ? p - static_cast<int>(b) : static_cast<int>(b) - p;
    const int pc = p >= static_cast<int>(c) ? p - static_cast<int>(c) : static_cast<int>(c) - p;
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

#if defined(PIBP_X86_SIMD)
// One pixel (3 or 4 bytes) at a time.  The left-hand prediction is the
// previous pixel, so the row stays sequential, but the per-pixel average and
// Paeth maths vectorise well.
__m128i
unfilter_load4(const void* p)
{
    int value = 0;
    std::memcpy(&value, p, sizeof(value));
    return _mm_cvtsi32_si128(value);
}

__m128i
unfilter_load3(const void* p)
{
    uint32_t value = 0;
    std::memcpy(&value, p, 3);
    return _mm_cvtsi32_si128(static_cast<int>(value));
}

void
unfilter_store3(void* p, __m128i value)
{
    const int tmp = _mm_cvtsi128_si32(value);
    std::memcpy(p, &tmp, 3);
}

void
unfilter_store4(void* p, __m128i value)
{
    const int tmp = _mm_cvtsi128_si32(value);
    std::memcpy(p, &tmp, 4);
}

void
unfilter_sub3(uint8_t* dst, const uint8_t* src, size_t size)
{
    __m128i previous = _mm_setzero_si128();
    while (size >= 4) {
        previous = _mm_add_epi8(unfilter_load4(src), previous);
        unfilter_store3(dst, previous);
        src += 3;
        dst += 3;
        size -= 3;
    }
    if (size != 0) {
        previous = _mm_add_epi8(unfilter_load3(src), previous);
        unfilter_store3(dst, previous);
    }
}

void
unfilter_sub4(uint8_t* dst, const uint8_t* src, size_t size)
{
    __m128i previous = _mm_setzero_si128();
    size += 4;
    while (size > 4) {
        previous = _mm_add_epi8(unfilter_load4(src), previous);
        unfilter_store4(dst, previous);
        src += 4;
        dst += 4;
        size -= 4;
    }
}

void
unfilter_avg3(uint8_t* dst,
              const uint8_t* src,
              const uint8_t* prev,
              size_t size)
{
    const __m128i one = _mm_set1_epi8(1);
    __m128i previous = _mm_setzero_si128();
    while (size >= 4) {
        const __m128i up = unfilter_load4(prev);
        const __m128i left = previous;
        const __m128i row = unfilter_load4(src);
        // PNG truncates, but _mm_avg_epu8 rounds up; correct the round-up.
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        unfilter_store3(dst, previous);
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        const __m128i up = unfilter_load3(prev);
        const __m128i left = previous;
        const __m128i row = unfilter_load3(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        unfilter_store3(dst, _mm_add_epi8(row, average));
    }
}

void
unfilter_avg4(uint8_t* dst,
              const uint8_t* src,
              const uint8_t* prev,
              size_t size)
{
    const __m128i one = _mm_set1_epi8(1);
    __m128i previous = _mm_setzero_si128();
    size += 4;
    while (size > 4) {
        const __m128i up = unfilter_load4(prev);
        const __m128i left = previous;
        const __m128i row = unfilter_load4(src);
        __m128i average = _mm_avg_epu8(left, up);
        average = _mm_sub_epi8(
            average, _mm_and_si128(_mm_xor_si128(left, up), one));
        previous = _mm_add_epi8(row, average);
        unfilter_store4(dst, previous);
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

__m128i
unfilter_abs16(__m128i value)
{
    const __m128i negative = _mm_cmplt_epi16(value, _mm_setzero_si128());
    value = _mm_xor_si128(value, negative);
    return _mm_sub_epi16(value, negative);
}

__m128i
unfilter_select(__m128i condition, __m128i ifTrue, __m128i ifFalse)
{
    return _mm_or_si128(_mm_and_si128(condition, ifTrue),
                        _mm_andnot_si128(condition, ifFalse));
}

void
unfilter_paeth3(uint8_t* dst,
                const uint8_t* src,
                const uint8_t* prev,
                size_t size)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i upLeft = zero;
    __m128i up = zero;
    __m128i left = zero;
    __m128i row = zero;
    auto step = [&](const __m128i nextUp, const __m128i nextRow) {
        upLeft = up;
        up = _mm_unpacklo_epi8(nextUp, zero);
        left = row;
        row = _mm_unpacklo_epi8(nextRow, zero);
        const __m128i pa = _mm_sub_epi16(up, upLeft);
        const __m128i pb = _mm_sub_epi16(left, upLeft);
        const __m128i pc = _mm_add_epi16(pa, pb);
        const __m128i absA = unfilter_abs16(pa);
        const __m128i absB = unfilter_abs16(pb);
        const __m128i absC = unfilter_abs16(pc);
        const __m128i smallest =
            _mm_min_epi16(absC, _mm_min_epi16(absA, absB));
        const __m128i nearest = unfilter_select(
            _mm_cmpeq_epi16(smallest, absA), left,
            unfilter_select(_mm_cmpeq_epi16(smallest, absB), up, upLeft));
        row = _mm_add_epi8(row, nearest);
    };
    while (size >= 4) {
        step(unfilter_load4(prev), unfilter_load4(src));
        unfilter_store3(dst, _mm_packus_epi16(row, row));
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        step(unfilter_load3(prev), unfilter_load3(src));
        unfilter_store3(dst, _mm_packus_epi16(row, row));
    }
}

void
unfilter_paeth4(uint8_t* dst,
                const uint8_t* src,
                const uint8_t* prev,
                size_t size)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i upLeft = zero;
    __m128i up = zero;
    __m128i left = zero;
    __m128i row = zero;
    size += 4;
    while (size > 4) {
        upLeft = up;
        up = _mm_unpacklo_epi8(unfilter_load4(prev), zero);
        left = row;
        row = _mm_unpacklo_epi8(unfilter_load4(src), zero);
        const __m128i pa = _mm_sub_epi16(up, upLeft);
        const __m128i pb = _mm_sub_epi16(left, upLeft);
        const __m128i pc = _mm_add_epi16(pa, pb);
        const __m128i absA = unfilter_abs16(pa);
        const __m128i absB = unfilter_abs16(pb);
        const __m128i absC = unfilter_abs16(pc);
        const __m128i smallest =
            _mm_min_epi16(absC, _mm_min_epi16(absA, absB));
        const __m128i nearest = unfilter_select(
            _mm_cmpeq_epi16(smallest, absA), left,
            unfilter_select(_mm_cmpeq_epi16(smallest, absB), up, upLeft));
        row = _mm_add_epi8(row, nearest);
        unfilter_store4(dst, _mm_packus_epi16(row, row));
        src += 4;
        dst += 4;
        prev += 4;
        size -= 4;
    }
}

void
unfilter_up_sse2(uint8_t* dst,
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

#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
void
unfilter_up_avx2(uint8_t* dst,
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
    unfilter_up_sse2(dst + x, src + x, prev + x, size - x);
}
#endif  // __GNUC__ || __clang__

enum class SimdLevel
{
    Scalar,
    Sse2,
    Avx2
};

bool
cpu_has_avx2()
{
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

SimdLevel
simd_level()
{
    static const SimdLevel level =
        cpu_has_avx2() ? SimdLevel::Avx2 : SimdLevel::Sse2;
    return level;
}
#endif  // PIBP_X86_SIMD

#if defined(PIBP_NEON)
// One pixel (3 or 4 bytes) at a time.  AArch64 always has Advanced SIMD, so
// no runtime dispatch is needed.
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
unfilter_sub3_neon(uint8_t* dst, const uint8_t* src, size_t size)
{
    uint8x8_t previous = vdup_n_u8(0);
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
unfilter_sub4_neon(uint8_t* dst, const uint8_t* src, size_t size)
{
    uint8x8_t previous = vdup_n_u8(0);
    while (size >= 4) {
        previous = vadd_u8(unfilter_load4_neon(src), previous);
        unfilter_store4_neon(dst, previous);
        src += 4;
        dst += 4;
        size -= 4;
    }
}

void
unfilter_avg3_neon(uint8_t* dst,
                   const uint8_t* src,
                   const uint8_t* prev,
                   size_t size)
{
    uint8x8_t previous = vdup_n_u8(0);
    while (size >= 4) {
        const uint8x8_t up = unfilter_load4_neon(prev);
        const uint8x8_t row = unfilter_load4_neon(src);
        previous = vadd_u8(row, vhadd_u8(previous, up));
        unfilter_store3_neon(dst, previous);
        src += 3;
        dst += 3;
        prev += 3;
        size -= 3;
    }
    if (size != 0) {
        const uint8x8_t up = unfilter_load3_neon(prev);
        const uint8x8_t row = unfilter_load3_neon(src);
        unfilter_store3_neon(dst, vadd_u8(row, vhadd_u8(previous, up)));
    }
}

void
unfilter_avg4_neon(uint8_t* dst,
                   const uint8_t* src,
                   const uint8_t* prev,
                   size_t size)
{
    uint8x8_t previous = vdup_n_u8(0);
    while (size >= 4) {
        const uint8x8_t up = unfilter_load4_neon(prev);
        const uint8x8_t row = unfilter_load4_neon(src);
        previous = vadd_u8(row, vhadd_u8(previous, up));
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
                     size_t size)
{
    const int16x8_t zero = vdupq_n_s16(0);
    int16x8_t upLeft = zero;
    int16x8_t up = zero;
    int16x8_t left = zero;
    int16x8_t row = zero;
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
                     size_t size)
{
    const int16x8_t zero = vdupq_n_s16(0);
    int16x8_t upLeft = zero;
    int16x8_t up = zero;
    int16x8_t left = zero;
    int16x8_t row = zero;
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
#endif  // PIBP_NEON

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
            std::memcpy(dst, src, rowBytes);
            break;
        case 1:
            for (size_t x = 0; x < rowBytes; ++x) {
                const uint8_t left = x >= pixel ? dst[x - pixel] : 0;
                dst[x] = static_cast<uint8_t>(src[x] + left);
            }
            break;
        case 2:
            if (prev == nullptr) {
                std::memcpy(dst, src, rowBytes);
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
                    + static_cast<uint8_t>((static_cast<unsigned>(left)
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
unfilter_row(uint8_t filter,
             const uint8_t* src,
             const uint8_t* prev,
             size_t rowBytes,
             uint8_t* dst,
             size_t bpp)
{
#if defined(PIBP_X86_SIMD)
    const SimdLevel simd = simd_level();
    const bool usePaethSimd =
        (simd != SimdLevel::Scalar) && (bpp == 3 || bpp == 4);
#endif
    if (filter == 0) {
        std::memcpy(dst, src, rowBytes);
        return;
    }
#if defined(PIBP_X86_SIMD)
    if (filter == 1 && usePaethSimd) {
        if (bpp == 3) {
            unfilter_sub3(dst, src, rowBytes);
        } else {
            unfilter_sub4(dst, src, rowBytes);
        }
        return;
    }
    if (filter == 2 && prev != nullptr) {
        if (simd == SimdLevel::Avx2) {
            unfilter_up_avx2(dst, src, prev, rowBytes);
        } else {
            unfilter_up_sse2(dst, src, prev, rowBytes);
        }
        return;
    }
    if (filter == 3 && prev != nullptr && usePaethSimd) {
        if (bpp == 3) {
            unfilter_avg3(dst, src, prev, rowBytes);
        } else {
            unfilter_avg4(dst, src, prev, rowBytes);
        }
        return;
    }
    if (filter == 4 && usePaethSimd) {
        if (prev == nullptr) {
            if (bpp == 3) {
                unfilter_sub3(dst, src, rowBytes);
            } else {
                unfilter_sub4(dst, src, rowBytes);
            }
        } else if (bpp == 3) {
            unfilter_paeth3(dst, src, prev, rowBytes);
        } else {
            unfilter_paeth4(dst, src, prev, rowBytes);
        }
        return;
    }
#elif defined(PIBP_NEON)
    const bool usePixelSimd = bpp == 3 || bpp == 4;
    if (filter == 1 && usePixelSimd) {
        if (bpp == 3) {
            unfilter_sub3_neon(dst, src, rowBytes);
        } else {
            unfilter_sub4_neon(dst, src, rowBytes);
        }
        return;
    }
    if (filter == 2 && prev != nullptr) {
        unfilter_up_neon(dst, src, prev, rowBytes);
        return;
    }
    if (filter == 3 && prev != nullptr && usePixelSimd) {
        if (bpp == 3) {
            unfilter_avg3_neon(dst, src, prev, rowBytes);
        } else {
            unfilter_avg4_neon(dst, src, prev, rowBytes);
        }
        return;
    }
    if (filter == 4 && usePixelSimd) {
        if (prev == nullptr) {
            if (bpp == 3) {
                unfilter_sub3_neon(dst, src, rowBytes);
            } else {
                unfilter_sub4_neon(dst, src, rowBytes);
            }
        } else if (bpp == 3) {
            unfilter_paeth3_neon(dst, src, prev, rowBytes);
        } else {
            unfilter_paeth4_neon(dst, src, prev, rowBytes);
        }
        return;
    }
#endif
    unfilter_scalar_row<Bpp>(filter, src, prev, rowBytes, dst, bpp);
}

template <size_t Bpp>
void
unfilter_rows(const uint8_t* filtered,
              size_t rowBytes,
              uint32_t height,
              uint8_t* raw,
              size_t bpp)
{
    const size_t stride = rowBytes + 1;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* src = filtered + static_cast<size_t>(y) * stride;
        const uint8_t filter = src[0];
        src += 1;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        const uint8_t* prev = y == 0 ? nullptr : dst - rowBytes;
        unfilter_row<Bpp>(filter, src, prev, rowBytes, dst, bpp);
    }
}

template <size_t Bpp>
void
unfilter_rows_block(const uint8_t* filtered,
                    size_t rowBytes,
                    uint32_t rows,
                    uint8_t* raw,
                    uint8_t bpp,
                    const uint8_t* firstPrev)
{
    const size_t stride = rowBytes + 1;
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* src = filtered + static_cast<size_t>(y) * stride;
        const uint8_t filter = src[0];
        src += 1;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        const uint8_t* prev = y == 0 ? firstPrev : dst - rowBytes;
        unfilter_row<Bpp>(filter, src, prev, rowBytes, dst, bpp);
    }
}

void
unfilter_rows_block_dispatch(const uint8_t* filtered,
                             size_t rowBytes,
                             uint32_t rows,
                             uint8_t* raw,
                             uint8_t bpp,
                             const uint8_t* firstPrev)
{
    switch (bpp) {
        case 1:
            unfilter_rows_block<1>(filtered, rowBytes, rows, raw, bpp,
                                   firstPrev);
            break;
        case 2:
            unfilter_rows_block<2>(filtered, rowBytes, rows, raw, bpp,
                                   firstPrev);
            break;
        case 3:
            unfilter_rows_block<3>(filtered, rowBytes, rows, raw, bpp,
                                   firstPrev);
            break;
        case 4:
            unfilter_rows_block<4>(filtered, rowBytes, rows, raw, bpp,
                                   firstPrev);
            break;
        default:
            unfilter_rows_block<0>(filtered, rowBytes, rows, raw, bpp,
                                   firstPrev);
            break;
    }
}

void
unfilter(const uint8_t* filtered,
         size_t rowBytes,
         uint32_t height,
         uint8_t bytesPerPixel,
         uint8_t* raw)
{
    switch (bytesPerPixel) {
        case 1:
            unfilter_rows<1>(filtered, rowBytes, height, raw, bytesPerPixel);
            break;
        case 2:
            unfilter_rows<2>(filtered, rowBytes, height, raw, bytesPerPixel);
            break;
        case 3:
            unfilter_rows<3>(filtered, rowBytes, height, raw, bytesPerPixel);
            break;
        case 4:
            unfilter_rows<4>(filtered, rowBytes, height, raw, bytesPerPixel);
            break;
        default:
            // 16-bit RGB/RGBA (bpp 6/8) and any unexpected value keep the
            // runtime path; specializing them was not faster.
            unfilter_rows<0>(filtered, rowBytes, height, raw, bytesPerPixel);
            break;
    }
}

void
scatter_pass_raw(const uint8_t* passRaw,
                 const PassLayout& pass,
                 uint8_t bitDepth,
                 size_t pixelBytes,
                 size_t rowBytes,
                 uint8_t* raw)
{
    if (bitDepth >= 8) {
        for (uint32_t py = 0; py < pass.height; ++py) {
            const uint8_t* src = passRaw
                + static_cast<size_t>(py) * pass.rowBytes;
            const uint32_t y = pass.y0 + py * pass.dy;
            uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
            for (uint32_t px = 0; px < pass.width; ++px) {
                const uint32_t x = pass.x0 + px * pass.dx;
                std::memcpy(dst + static_cast<size_t>(x) * pixelBytes,
                            src + static_cast<size_t>(px) * pixelBytes,
                            pixelBytes);
            }
        }
        return;
    }

    // Sub-byte pixels (grayscale or palette) are packed MSB first.
    const unsigned mask = (1U << bitDepth) - 1U;
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint8_t* src = passRaw
            + static_cast<size_t>(py) * pass.rowBytes;
        const uint32_t y = pass.y0 + py * pass.dy;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        for (uint32_t px = 0; px < pass.width; ++px) {
            const size_t srcBit = static_cast<size_t>(px) * bitDepth;
            const unsigned shift =
                8U - bitDepth - static_cast<unsigned>(srcBit % 8U);
            const unsigned value = (src[srcBit / 8U] >> shift) & mask;
            const uint32_t x = pass.x0 + px * pass.dx;
            const size_t dstBit = static_cast<size_t>(x) * bitDepth;
            const unsigned dstShift =
                8U - bitDepth - static_cast<unsigned>(dstBit % 8U);
            // Clear the target pixel before writing so the pass does not
            // depend on the destination buffer being zeroed.
            const uint8_t pixelMask = static_cast<uint8_t>(mask << dstShift);
            const uint8_t cleared = static_cast<uint8_t>(
                dst[dstBit / 8U] & static_cast<uint8_t>(~pixelMask));
            dst[dstBit / 8U] = static_cast<uint8_t>(
                cleared | static_cast<uint8_t>(value << dstShift));
        }
    }
}

void
scatter_pass(const std::vector<uint8_t>& passRaw,
             const PassLayout& pass,
             uint8_t bitDepth,
             size_t pixelBytes,
             size_t rowBytes,
             std::vector<uint8_t>& raw)
{
    scatter_pass_raw(passRaw.data(), pass, bitDepth, pixelBytes, rowBytes,
                     raw.data());
}

// Inflate and unfilter one image or frame incrementally.  Rows are produced
// into a single filtered-row buffer, unfiltered against the previous output
// row, and never retained as a whole filtered raster.  For Adam7 data the
// current pass is collected in one pass buffer and scattered when complete.
class RowInflate
{
public:
    RowInflate() = default;
    ~RowInflate()
    {
        if (inited_) {
            inflateEnd(&zs_);
        }
    }
    RowInflate(const RowInflate&) = delete;
    RowInflate& operator=(const RowInflate&) = delete;

    void init(uint32_t width,
              uint32_t height,
              uint8_t bitDepth,
              uint8_t channels,
              uint8_t interlace,
              uint8_t* raw)
    {
        height_ = height;
        bitDepth_ = bitDepth;
        channels_ = channels;
        interlace_ = interlace;
        raw_ = raw;
        const uint64_t bitsPerPixel =
            static_cast<uint64_t>(channels) * bitDepth;
        rowBytes_ = static_cast<size_t>((static_cast<uint64_t>(width)
                                         * bitsPerPixel + 7U) / 8U);
        pixelBytes_ = static_cast<size_t>(bitsPerPixel) / 8U;
        bpp_ = static_cast<uint8_t>(
            std::max<uint64_t>(1, (bitsPerPixel + 7U) / 8U));

        size_t maxRowLimit = rowBytes_ + 1;
        if (interlace_ != 0) {
            passes_ = adam7_layout(width, height, bitDepth, channels);
            size_t maxPass = 0;
            expected_ = 0;
            for (const PassLayout& pass : passes_) {
                if (pass.width == 0 || pass.height == 0) {
                    continue;
                }
                maxRowLimit = std::max(maxRowLimit, pass.rowBytes + 1);
                maxPass = std::max(
                    maxPass, pass.rowBytes * static_cast<size_t>(pass.height));
                expected_ += static_cast<uint64_t>(pass.height)
                    * (static_cast<uint64_t>(pass.rowBytes) + 1U);
            }
            if (maxPass != 0) {
                passRaw_.reset(new uint8_t[maxPass]);
            }
            advancePass();
        } else {
            expected_ = static_cast<uint64_t>(height)
                * (static_cast<uint64_t>(rowBytes_) + 1U);
            rowLimit_ = rowBytes_ + 1;
        }
        if (expected_ > MAX_FILTERED_BYTES) {
            throw std::runtime_error("PNG image data is too large");
        }
        if (maxRowLimit > std::numeric_limits<uInt>::max()) {
            throw std::runtime_error("PNG row is too large");
        }
        row_.resize(std::max<size_t>(BLOCK_BYTES, maxRowLimit));
        if (inflateInit(&zs_) != Z_OK) {
            throw std::runtime_error("cannot initialize zlib");
        }
        inited_ = true;
    }

    void feed(const uint8_t* data, size_t size)
    {
        if (failed_) {
            return;
        }
        if (size == 0) {
            return;
        }
        if (done_) {
            trailing_ = true;
            return;
        }
        if (size > std::numeric_limits<uInt>::max()) {
            throw std::runtime_error("compressed PNG data is too large");
        }
        zs_.next_in = const_cast<Bytef*>(data);
        zs_.avail_in = static_cast<uInt>(size);
        while (zs_.avail_in != 0) {
            const size_t cap = blockCapacity();
            if (cap != 0) {
                if (filled_ == cap) {
                    processBlock();
                }
                zs_.next_out = row_.data() + filled_;
                zs_.avail_out = static_cast<uInt>(cap - filled_);
                const uInt before = zs_.avail_out;
                const int result = inflate(&zs_, Z_NO_FLUSH);
                filled_ += static_cast<size_t>(before - zs_.avail_out);
                if (filled_ == cap) {
                    processBlock();
                }
                if (result == Z_STREAM_END) {
                    done_ = true;
                    if (zs_.avail_in != 0) {
                        trailing_ = true;
                    }
                    return;
                }
                if (result != Z_OK && result != Z_BUF_ERROR) {
                    fail();
                    return;
                }
                if (before == zs_.avail_out) {
                    // No output was produced.  With input remaining this
                    // means the stream is malformed; with no input the
                    // caller will finish or feed more.
                    if (zs_.avail_in != 0) {
                        fail();
                    }
                    return;
                }
            } else {
                // All rows have been produced.  Let zlib consume any trailing
                // end-of-stream bits without accepting more output.
                uint8_t discard[256];
                zs_.next_out = discard;
                zs_.avail_out = static_cast<uInt>(sizeof(discard));
                const uInt beforeOut = zs_.avail_out;
                const uInt beforeIn = zs_.avail_in;
                const int result = inflate(&zs_, Z_NO_FLUSH);
                if (beforeOut != zs_.avail_out) {
                    throw std::runtime_error(
                        "PNG image data is larger than IHDR declares");
                }
                if (result == Z_STREAM_END) {
                    done_ = true;
                    if (zs_.avail_in != 0) {
                        trailing_ = true;
                    }
                    return;
                }
                if (result != Z_OK && result != Z_BUF_ERROR) {
                    fail();
                    return;
                }
                if (zs_.avail_in == 0) {
                    return;
                }
                if (beforeIn == zs_.avail_in) {
                    fail();
                    return;
                }
            }
        }
    }

    void finish()
    {
        if (failed_) {
            throw std::runtime_error("corrupt PNG image data");
        }
        while (!done_) {
            const size_t cap = blockCapacity();
            uint8_t discard[256];
            if (cap == 0) {
                zs_.next_in = nullptr;
                zs_.avail_in = 0;
                zs_.next_out = discard;
                zs_.avail_out = static_cast<uInt>(sizeof(discard));
                const uInt before = zs_.avail_out;
                const int result = inflate(&zs_, Z_FINISH);
                if (before != zs_.avail_out) {
                    throw std::runtime_error(
                        "PNG image data is larger than IHDR declares");
                }
                if (result == Z_STREAM_END) {
                    done_ = true;
                    break;
                }
                if (result != Z_OK && result != Z_BUF_ERROR) {
                    fail();
                    break;
                }
                break;
            }
            if (filled_ == cap) {
                processBlock();
            }
            zs_.next_in = nullptr;
            zs_.avail_in = 0;
            zs_.next_out = row_.data() + filled_;
            zs_.avail_out = static_cast<uInt>(cap - filled_);
            const uInt before = zs_.avail_out;
            const int result = inflate(&zs_, Z_FINISH);
            filled_ += static_cast<size_t>(before - zs_.avail_out);
            if (filled_ == cap) {
                processBlock();
            }
            if (result == Z_STREAM_END) {
                done_ = true;
                break;
            }
            if (result != Z_OK && result != Z_BUF_ERROR) {
                fail();
                break;
            }
            if (before == zs_.avail_out) {
                break;
            }
        }
        if (failed_) {
            throw std::runtime_error("corrupt PNG image data");
        }
        if (!done_) {
            throw std::runtime_error("corrupt PNG image data");
        }
        if (trailing_) {
            throw std::runtime_error("trailing data after PNG image data");
        }
        if (filled_ != 0) {
            if (rowLimit_ == 0 || filled_ % rowLimit_ != 0) {
                throw std::runtime_error(
                    "PNG image data size does not match IHDR");
            }
            processBlock();
        }
        if (interlace_ != 0) {
            if (passIndex_ < passes_.size()) {
                throw std::runtime_error(
                    "PNG image data size does not match IHDR");
            }
        } else if (py_ < height_) {
            throw std::runtime_error(
                "PNG image data size does not match IHDR");
        }
        if (static_cast<uint64_t>(zs_.total_out) != expected_) {
            throw std::runtime_error("PNG image data size does not match IHDR");
        }
    }

private:
    static constexpr size_t BLOCK_BYTES = 256U * 1024U;

    void fail()
    {
        failed_ = true;
    }

    size_t remainingRows() const
    {
        if (interlace_ != 0) {
            if (passIndex_ >= passes_.size()) {
                return 0;
            }
            return passes_[passIndex_].height - py_;
        }
        return height_ - py_;
    }

    size_t blockCapacity() const
    {
        const size_t remaining = remainingRows();
        if (remaining == 0 || rowLimit_ == 0) {
            return 0;
        }
        size_t rows = std::max<size_t>(1, BLOCK_BYTES / rowLimit_);
        rows = std::min(rows, remaining);
        return rows * rowLimit_;
    }

    void advancePass()
    {
        while (passIndex_ < passes_.size()) {
            const PassLayout& pass = passes_[passIndex_];
            if (pass.width != 0 && pass.height != 0) {
                rowLimit_ = pass.rowBytes + 1;
                py_ = 0;
                return;
            }
            ++passIndex_;
        }
    }

    void processBlock()
    {
        if (filled_ == 0) {
            return;
        }
        if (rowLimit_ == 0 || filled_ % rowLimit_ != 0) {
            failed_ = true;
            return;
        }
        const size_t rows = filled_ / rowLimit_;
        if (interlace_ != 0) {
            if (passIndex_ >= passes_.size()) {
                throw std::runtime_error(
                    "PNG image data is larger than IHDR declares");
            }
            const PassLayout& pass = passes_[passIndex_];
            if (py_ + rows > pass.height) {
                throw std::runtime_error(
                    "PNG image data is larger than IHDR declares");
            }
            uint8_t* dst = passRaw_.get()
                + static_cast<size_t>(py_) * pass.rowBytes;
            const uint8_t* firstPrev = py_ == 0 ? nullptr
                : passRaw_.get()
                    + static_cast<size_t>(py_ - 1) * pass.rowBytes;
            unfilter_rows_block_dispatch(
                row_.data(), pass.rowBytes, static_cast<uint32_t>(rows), dst,
                bpp_, firstPrev);
            py_ += static_cast<uint32_t>(rows);
            if (py_ == pass.height) {
                scatter_pass_raw(passRaw_.get(), pass, bitDepth_, pixelBytes_,
                                 rowBytes_, raw_);
                ++passIndex_;
                advancePass();
            }
        } else {
            if (py_ + rows > height_) {
                throw std::runtime_error(
                    "PNG image data is larger than IHDR declares");
            }
            uint8_t* dst = raw_ + static_cast<size_t>(py_) * rowBytes_;
            const uint8_t* firstPrev = py_ == 0 ? nullptr
                : raw_ + static_cast<size_t>(py_ - 1) * rowBytes_;
            unfilter_rows_block_dispatch(
                row_.data(), rowBytes_, static_cast<uint32_t>(rows), dst,
                bpp_, firstPrev);
            py_ += static_cast<uint32_t>(rows);
        }
        filled_ = 0;
    }

    z_stream zs_{};
    bool inited_{ false };
    bool done_{ false };
    bool failed_{ false };
    bool trailing_{ false };
    uint32_t height_{ 0 };
    size_t rowBytes_{ 0 };
    size_t pixelBytes_{ 0 };
    uint8_t bitDepth_{ 8 };
    uint8_t channels_{ 0 };
    uint8_t bpp_{ 1 };
    uint8_t interlace_{ 0 };
    uint8_t* raw_{ nullptr };
    std::array<PassLayout, 7> passes_{};
    size_t passIndex_{ 0 };
    uint32_t py_{ 0 };
    uint64_t expected_{ 0 };
    size_t rowLimit_{ 0 };
    size_t filled_{ 0 };
    std::vector<uint8_t> row_;
    std::unique_ptr<uint8_t[]> passRaw_;
};
struct PibpEntry
{
    uint64_t offset{ 0 };
    uint32_t compressedSize{ 0 };
    uint32_t uncompressedSize{ 0 };
};

struct PibpInfo
{
    std::vector<PibpEntry> entries;
    uint64_t total{ 0 };
    uint32_t chunkSize{ 0 };
};

bool
parse_pibp(const std::vector<uint8_t>& data, PibpInfo& info)
{
    if (data.size() < 24 || data[0] != 1) {
        return false;
    }
    // Only the three defined flags are accepted; all others must be zero.
    if (data[1] != 0x07U || data[2] != 0 || data[3] != 0) {
        return false;
    }
    if (data[20] != 2 || data[21] != 4 || data[22] != 0 || data[23] != 0) {
        return false;
    }
    const size_t count = load_be32(data.data() + 8);
    if (count < 2 || count > MAX_PIBP_ENTRIES
        || count > (data.size() - 24) / 16
        || data.size() != 24 + count * 16) {
        return false;
    }
    info.chunkSize = load_be32(data.data() + 4);
    if (info.chunkSize < 4096 || info.chunkSize > MAX_BLOCK_BYTES) {
        return false;
    }
    info.total = load_be64(data.data() + 12);
    info.entries.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* p = data.data() + 24 + i * 16;
        info.entries[i].offset = load_be64(p);
        info.entries[i].compressedSize = load_be32(p + 8);
        info.entries[i].uncompressedSize = load_be32(p + 12);
    }
    return true;
}

void
decode_frame_rectangle(const std::vector<uint8_t>& compressed,
                       uint32_t width,
                       uint32_t height,
                       uint8_t bitDepth,
                       uint8_t channels,
                       uint8_t interlace,
                       std::vector<uint8_t>& raw)
{
    const uint64_t bitsPerPixel = static_cast<uint64_t>(channels) * bitDepth;
    const uint64_t rowBits = static_cast<uint64_t>(width) * bitsPerPixel;
    const size_t rowBytes = static_cast<size_t>((rowBits + 7U) / 8U);

    size_t filteredSize = static_cast<size_t>(height) * (rowBytes + 1U);
    if (interlace != 0) {
        const std::array<PassLayout, 7> passes =
            adam7_layout(width, height, bitDepth, channels);
        filteredSize = 0;
        for (const PassLayout& pass : passes) {
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            filteredSize += static_cast<size_t>(pass.height)
                * (pass.rowBytes + 1U);
        }
    }
    if (filteredSize > MAX_FILTERED_BYTES
        || compressed.size() > MAX_COMPRESSED_BYTES) {
        throw std::runtime_error("APNG frame is too large");
    }

    raw.assign(rowBytes * static_cast<size_t>(height), 0);
    RowInflate decoder;
    decoder.init(width, height, bitDepth, channels, interlace, raw.data());
    decoder.feed(compressed.data(), compressed.size());
    decoder.finish();
}

void
decode_animation_frames(Image& image,
                        std::vector<std::vector<uint8_t>>& frameData,
                        uint8_t interlace,
                        uint64_t& totalRaw)
{
    // The caller seeds totalRaw with the default image's raw size.
    for (size_t i = 0; i < image.frames.size(); ++i) {
        AnimationFrame& frame = image.frames[i];
        if (frame.defaultImage) {
            continue;
        }
        if (i >= frameData.size() || frameData[i].empty()) {
            throw std::runtime_error("missing APNG frame data");
        }
        const uint64_t bitsPerPixel =
            static_cast<uint64_t>(image.channels) * image.bitDepth;
        const uint64_t rowBits = static_cast<uint64_t>(frame.width)
            * bitsPerPixel;
        const uint64_t rowBytes = (rowBits + 7U) / 8U;
        const uint64_t rawSize = rowBytes * frame.height;
        if (rawSize > MAX_APNG_FRAME_BYTES
            || totalRaw + rawSize > MAX_RAW_BYTES) {
            throw std::runtime_error("APNG frames are too large");
        }
        totalRaw += rawSize;
        decode_frame_rectangle(frameData[i], frame.width, frame.height,
                               image.bitDepth, image.channels, interlace,
                               frame.raw);
        // The compressed frame is no longer needed once its pixels are decoded.
        frameData[i].clear();
        frameData[i].shrink_to_fit();
    }
}

struct DecodeGroup
{
    uint32_t startRow{ 0 };
    uint32_t rows{ 0 };
    size_t compressedOffset{ 0 };
    size_t compressedSize{ 0 };
    size_t uncompressedSize{ 0 };
};

struct PidbDecodeContext
{
    const std::vector<DecodeGroup>* groups{ nullptr };
    const uint8_t* rawBase{ nullptr };
    size_t rowBytes{ 0 };
    uint8_t bytesPerPixel{ 1 };
    size_t maxGroupSize{ 0 };
    uint32_t* adlers{ nullptr };
};

struct PidbDecodeState
{
    RawDecompressor decoder;
    std::unique_ptr<uint8_t[]> filtered;
};

int
pidb_decode_worker_init(void** state, uint32_t workerIndex, void* userdata)
{
    (void)workerIndex;
    const PidbDecodeContext* context =
        static_cast<const PidbDecodeContext*>(userdata);
    try {
        std::unique_ptr<PidbDecodeState> value(new PidbDecodeState());
        value->filtered.reset(new uint8_t[context->maxGroupSize]);
        *state = value.release();
        return 0;
    } catch (...) {
        return -1;
    }
}

void
pidb_decode_worker_free(void* state, uint32_t workerIndex, void* userdata)
{
    (void)workerIndex;
    (void)userdata;
    delete static_cast<PidbDecodeState*>(state);
}

int
pidb_decode_inflate(const void* input,
                    size_t inputSize,
                    void* output,
                    size_t outputSize,
                    size_t* actualOutput,
                    void* workerState,
                    void* userdata)
{
    const PidbDecodeContext* context =
        static_cast<const PidbDecodeContext*>(userdata);
    PidbDecodeState* state = static_cast<PidbDecodeState*>(workerState);
    const std::vector<DecodeGroup>& groups = *context->groups;
    const uintptr_t outputAddress =
        reinterpret_cast<uintptr_t>(static_cast<uint8_t*>(output));
    const uintptr_t baseAddress =
        reinterpret_cast<uintptr_t>(context->rawBase);
    if (outputAddress < baseAddress) {
        return 1;
    }
    const uint64_t outputOffset = outputAddress - baseAddress;
    if (outputOffset % context->rowBytes != 0) {
        return 2;
    }
    const uint64_t row = outputOffset / context->rowBytes;
    size_t lo = 0;
    size_t hi = groups.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (static_cast<uint64_t>(groups[mid].startRow) <= row) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return 3;
    }
    const size_t index = lo - 1;
    const DecodeGroup& group = groups[index];
    if (row < static_cast<uint64_t>(group.startRow)
        || row >= static_cast<uint64_t>(group.startRow) + group.rows) {
        return 4;
    }
    if (outputSize != static_cast<size_t>(group.rows) * context->rowBytes) {
        return 5;
    }
    if (!state->decoder.decompress(static_cast<const uint8_t*>(input),
                                   inputSize, state->filtered.get(),
                                   group.uncompressedSize)) {
        return 6;
    }
    // Every chunk after the first must start with None or Sub so it does not
    // depend on the previous chunk's last row.
    if (index != 0 && state->filtered[0] > 1U) {
        return 7;
    }
    context->adlers[index] = adler32_bytes(
        0, state->filtered.get(), group.uncompressedSize);
    unfilter(state->filtered.get(), context->rowBytes, group.rows,
             context->bytesPerPixel, static_cast<uint8_t*>(output));
    *actualOutput = outputSize;
    return 0;
}

// Decode a piBP-tagged IDAT stream chunk by chunk.  Non-final chunks are
// completed with an empty final block, so every group can be inflated and
// unfiltered independently.  Returns false when the metadata does not exactly
// match the image; the caller rejects the file.
bool
decode_chunked(const Image& image,
               const std::vector<uint8_t>& compressed,
               const std::vector<uint32_t>& idatSizes,
               const std::vector<uint8_t>& pibpData,
               size_t filteredSize,
               size_t threadLimit,
               std::vector<uint8_t>& raw,
               size_t& chunkCount)
{
    PibpInfo info;
    if (!parse_pibp(pibpData, info) || info.total != filteredSize) {
        return false;
    }
    if (compressed.size() < 6) {
        return false;
    }
    // The standard zlib header is still at the start of the IDAT payload.
    if ((compressed[0] & 0x0FU) != 8U
        || (compressed[0] >> 4U) > 7U
        || ((static_cast<unsigned>(compressed[0]) << 8U)
            + static_cast<unsigned>(compressed[1])) % 31U != 0U) {
        return false;
    }
    // The metadata is IDAT-aligned: each entry must correspond to exactly one
    // IDAT chunk, with the zlib wrapper on the outer ends.
    if (idatSizes.size() != info.entries.size()) {
        return false;
    }
    for (size_t i = 0; i < idatSizes.size(); ++i) {
        uint64_t expected = info.entries[i].compressedSize;
        if (i == 0) {
            expected += 2;
        }
        if (i + 1 == idatSizes.size()) {
            expected += 4;
        }
        if (idatSizes[i] != expected) {
            return false;
        }
    }

    const size_t stride = image.rowBytes + 1;
    std::vector<DecodeGroup> groups;
    groups.reserve(info.entries.size());
    uint64_t rows = 0;
    size_t filteredOffset = 0;
    size_t maxGroupSize = 0;
    uint64_t compressedOffset = 2;
    for (const PibpEntry& entry : info.entries) {
        if (entry.offset != compressedOffset || entry.compressedSize == 0) {
            return false;
        }
        if (entry.uncompressedSize == 0
            || entry.uncompressedSize % stride != 0) {
            return false;
        }
        // A group may be one unsplittable oversized row, or a merged trailing
        // group, so accept up to the row size or chunk size plus the merge
        // slack that make_groups() uses.
        const uint64_t maxGroup =
            std::max<uint64_t>(info.chunkSize, stride) + GROUP_MERGE_SLACK;
        if (entry.uncompressedSize > maxGroup) {
            return false;
        }
        const uint64_t groupRows = entry.uncompressedSize / stride;
        if (groupRows > static_cast<uint64_t>(image.height) - rows) {
            return false;
        }
        const uint64_t end = entry.offset + entry.compressedSize;
        if (end > compressed.size()
            || filteredOffset + entry.uncompressedSize > filteredSize) {
            return false;
        }
        groups.push_back(DecodeGroup{
            static_cast<uint32_t>(rows), static_cast<uint32_t>(groupRows),
            static_cast<size_t>(entry.offset), entry.compressedSize,
            entry.uncompressedSize });
        maxGroupSize = std::max(maxGroupSize,
                                static_cast<size_t>(entry.uncompressedSize));
        rows += groupRows;
        filteredOffset += entry.uncompressedSize;
        compressedOffset = end;
    }
    if (rows != image.height || filteredOffset != filteredSize
        || compressedOffset + 4 != compressed.size()) {
        return false;
    }

    size_t workers = filteredSize >= MIN_PARALLEL_DECODE
        ? std::min(threadLimit, groups.size()) : 1;
    // Keep the total per-worker filtered buffers bounded even when a single
    // group is very large; otherwise workers * maxGroupSize can dwarf the
    // image itself.
    if (maxGroupSize != 0) {
        const size_t budget = std::max<size_t>(
            1, MAX_PARALLEL_DECODE_BYTES / maxGroupSize);
        workers = std::min(workers, budget);
    }
    const uint8_t bytesPerPixel = static_cast<uint8_t>(
        std::max<size_t>(1, (static_cast<size_t>(image.channels) * image.bitDepth
                             + 7U) / 8U));
    std::vector<uint32_t> adlers(groups.size(), 0);
    raw.assign(image.rowBytes * static_cast<size_t>(image.height), 0);

    std::vector<pidb_block> blocks(groups.size());
    for (size_t i = 0; i < groups.size(); ++i) {
        const DecodeGroup& group = groups[i];
        pidb_block& block = blocks[i];
        std::memset(&block, 0, sizeof(block));
        block.input.offset = group.compressedOffset;
        block.input.size = group.compressedSize;
        block.output.offset = static_cast<uint64_t>(group.startRow)
            * image.rowBytes;
        block.output.size = static_cast<uint64_t>(group.rows)
            * image.rowBytes;
        if (i + 1 < groups.size()) {
            block.flags = PIDB_BLOCK_SYNC_FLUSH;
        }
    }

    PidbDecodeContext decodeContext;
    decodeContext.groups = &groups;
    decodeContext.rawBase = raw.data();
    decodeContext.rowBytes = image.rowBytes;
    decodeContext.bytesPerPixel = bytesPerPixel;
    decodeContext.maxGroupSize = maxGroupSize;
    decodeContext.adlers = adlers.data();

    pidb_config config;
    std::memset(&config, 0, sizeof(config));
    config.backend.capabilities = static_cast<uint32_t>(
        PIDB_BACKEND_CAP_INFLATE | PIDB_BACKEND_CAP_WORKER_STATE);
    config.backend.inflate = pidb_decode_inflate;
    config.backend.worker_init = pidb_decode_worker_init;
    config.backend.worker_free = pidb_decode_worker_free;
    config.backend.userdata = &decodeContext;
    config.worker_count = static_cast<uint32_t>(workers);
    pidb_context* pidbContext = nullptr;
    if (pidb_context_create(&config, &pidbContext) != PIDB_OK) {
        return false;
    }
    const pidb_result decodeResult = pidb_run(
        pidbContext, compressed.data(), compressed.size(),
        raw.data(), raw.size(), blocks.data(), blocks.size());
    pidb_context_destroy(pidbContext);
    if (decodeResult != PIDB_OK) {
        return false;
    }

    uLong adler = static_cast<uLong>(adler32_bytes(0, nullptr, 0));
    for (size_t i = 0; i < groups.size(); ++i) {
        adler = adler32_combine(adler, static_cast<uLong>(adlers[i]),
                                static_cast<z_off_t>(groups[i].uncompressedSize));
    }
    if (adler != static_cast<uLong>(load_be32(compressed.data()
                                              + compressed.size() - 4))) {
        return false;
    }

    chunkCount = groups.size();
    return true;
}

struct FileReader
{
    explicit FileReader(const fs::path& path)
    {
#ifdef _WIN32
        std::error_code error;
        const fs::file_status status = fs::symlink_status(path, error);
        if (error || !fs::is_regular_file(status)) {
            throw std::runtime_error("'" + path.string() + "' is not a regular file");
        }
        const uint64_t size = fs::file_size(path, error);
        if (error) {
            throw std::runtime_error("cannot stat '" + path.string() + "': "
                                     + error.message());
        }
        if (size > MAX_INPUT_BYTES) {
            throw std::runtime_error("input is too large");
        }
        file = std::fopen(path.string().c_str(), "rb");
        if (file == nullptr) {
            throw std::runtime_error("cannot open '" + path.string() + "': "
                                     + std::strerror(errno));
        }
        remaining = size;
#else
        // Open without following symlinks and verify the opened descriptor so
        // the path cannot be swapped between the check and the open.
        int flags = O_RDONLY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        const int descriptor = ::open(path.string().c_str(), flags);
        if (descriptor < 0) {
            if (errno == ELOOP) {
                throw std::runtime_error("'" + path.string()
                                         + "' is not a regular file (symlink)");
            }
            throw std::runtime_error("cannot open '" + path.string() + "': "
                                     + std::strerror(errno));
        }
        struct stat info{};
        if (fstat(descriptor, &info) != 0) {
            const int saved = errno;
            ::close(descriptor);
            throw std::runtime_error("cannot stat '" + path.string() + "': "
                                     + std::strerror(saved));
        }
        if (!S_ISREG(info.st_mode)) {
            ::close(descriptor);
            throw std::runtime_error("'" + path.string()
                                     + "' is not a regular file");
        }
        if (info.st_size < 0
            || static_cast<uint64_t>(info.st_size) > MAX_INPUT_BYTES) {
            ::close(descriptor);
            throw std::runtime_error("input is too large");
        }
        file = ::fdopen(descriptor, "rb");
        if (file == nullptr) {
            const int saved = errno;
            ::close(descriptor);
            throw std::runtime_error("cannot open '" + path.string() + "': "
                                     + std::strerror(saved));
        }
        remaining = static_cast<uint64_t>(info.st_size);
#endif
    }

    ~FileReader()
    {
        if (file != nullptr) {
            std::fclose(file);
        }
    }

    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    // Scan chunk headers to find a trailing piBP without reading chunk data.
    // The input is a regular file, so the position can be restored exactly.
    bool has_pibp()
    {
        const long start = std::ftell(file);
        if (start < 0) {
            throw std::runtime_error("cannot seek input");
        }
        uint64_t left = remaining;
        bool found = false;
        while (left >= 12) {
            uint8_t header[8];
            if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) {
                if (std::ferror(file)) {
                    throw std::runtime_error("cannot read input");
                }
                break;
            }
            left -= sizeof(header);
            const uint32_t length = load_be32(header);
            if (left < static_cast<uint64_t>(length) + 4U) {
                break;
            }
            if (std::memcmp(header + 4, "piBP", 4) == 0) {
                found = true;
                break;
            }
            if (std::fseek(file, static_cast<long>(length) + 4, SEEK_CUR) != 0) {
                throw std::runtime_error("cannot seek input");
            }
            left -= static_cast<uint64_t>(length) + 4U;
        }
        if (std::fseek(file, start, SEEK_SET) != 0) {
            throw std::runtime_error("cannot rewind input");
        }
        return found;
    }

    void read_exact(void* data, size_t size, const char* what)
    {
        if (size > remaining) {
            throw std::runtime_error(std::string("truncated PNG ") + what);
        }
        if (size != 0 && std::fread(data, 1, size, file) != size) {
            throw std::runtime_error(std::string("cannot read PNG ") + what);
        }
        remaining -= size;
    }

    FILE* file{ nullptr };
    uint64_t remaining{ 0 };
};

}  // namespace

Image
read_png(const fs::path& path, const ReadOptions& options)
{
    initialize_backends();
    FileReader reader(path);
    std::array<uint8_t, 8> signature{};
    reader.read_exact(signature.data(), signature.size(), "signature");
    if (!std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), signature.begin())) {
        throw std::runtime_error("not a PNG file: " + path.string());
    }

    Image image;
    bool haveHeader = false;
    bool havePalette = false;
    bool haveTrns = false;
    bool sawIdat = false;
    bool afterIdat = false;
    bool sawEnd = false;
    bool sawPibp = false;
    bool animated = false;
    bool haveDefaultFctl = false;
    uint32_t nextSequence = 0;
    uint32_t frameControlCount = 0;
    uint32_t paletteEntries = 0;
    std::vector<uint8_t> compressed;
    std::vector<uint32_t> idatSizes;
    std::vector<uint8_t> pibpData;
    std::vector<std::vector<uint8_t>> frameData;
    constexpr size_t NO_FRAME = std::numeric_limits<size_t>::max();
    size_t currentFrame = NO_FRAME;
    bool currentFrameHasData = false;
    uint64_t ancillaryBytes = 0;
    size_t chunkCount = 0;
    std::array<PassLayout, 7> passes{};
    uint64_t filteredSize = 0;

    // piBP lives after IDAT, so scan the headers once to decide whether the
    // IDAT stream must be buffered for parallel decoding.  Without piBP the
    // image can be inflated and unfiltered as the chunks are read.
    const bool bufferedPibp = reader.has_pibp();
    std::unique_ptr<RowInflate> streamDecoder;
    uint64_t idatBytes = 0;
    uint64_t animationRawBytes = 0;
    uint64_t animationCompressedBytes = 0;

    auto decode_pending_frame = [&](size_t index) {
        AnimationFrame& frame = image.frames[index];
        const uint64_t bitsPerPixel =
            static_cast<uint64_t>(image.channels) * image.bitDepth;
        const uint64_t rowBits =
            static_cast<uint64_t>(frame.width) * bitsPerPixel;
        const uint64_t frameRowBytes = (rowBits + 7U) / 8U;
        const uint64_t rawSize = frameRowBytes * frame.height;
        if (rawSize > MAX_APNG_FRAME_BYTES
            || animationRawBytes + rawSize > MAX_RAW_BYTES) {
            throw std::runtime_error("APNG frames are too large");
        }
        animationRawBytes += rawSize;
        decode_frame_rectangle(frameData[index], frame.width, frame.height,
                               image.bitDepth, image.channels, image.interlace,
                               frame.raw);
        frameData[index].clear();
        frameData[index].shrink_to_fit();
    };

    while (!sawEnd) {
        if (++chunkCount > MAX_PNG_CHUNKS) {
            throw std::runtime_error("PNG has too many chunks");
        }
        std::array<uint8_t, 8> header{};
        reader.read_exact(header.data(), header.size(), "chunk header");
        const uint32_t length = load_be32(header.data());
        if (length > MAX_PNG_CHUNK_BYTES) {
            throw std::runtime_error("PNG chunk is too large");
        }
        Chunk chunk;
        std::memcpy(chunk.type.data(), header.data() + 4, 4);
        if (!valid_chunk_type(chunk.type)) {
            throw std::runtime_error("invalid PNG chunk type");
        }
        if (sawPibp && !type_is(chunk.type, "IEND")) {
            throw std::runtime_error("PNG chunk after piBP");
        }
        uint32_t crc = crc32_bytes(0, chunk.type.data(), chunk.type.size());

        if (type_is(chunk.type, "IDAT")) {
            if (!haveHeader) {
                throw std::runtime_error("PNG IDAT before IHDR");
            }
            if (afterIdat) {
                throw std::runtime_error("non-consecutive PNG IDAT chunks");
            }
            sawIdat = true;
            if (streamDecoder) {
                if (idatBytes + static_cast<uint64_t>(length)
                    > MAX_COMPRESSED_BYTES) {
                    throw std::runtime_error("PNG compressed data is too large");
                }
                idatBytes += length;
                std::array<uint8_t, 64U * 1024U> buffer;
                size_t left = length;
                while (left != 0) {
                    const size_t count = std::min<size_t>(left, buffer.size());
                    reader.read_exact(buffer.data(), count, "IDAT data");
                    crc = crc32_bytes(crc, buffer.data(), count);
                    streamDecoder->feed(buffer.data(), count);
                    left -= count;
                }
            } else {
                if (static_cast<uint64_t>(compressed.size()) + length
                    > MAX_COMPRESSED_BYTES) {
                    throw std::runtime_error("PNG compressed data is too large");
                }
                idatSizes.push_back(length);
                const size_t start = compressed.size();
                compressed.resize(start + length);
                // Read straight into the destination buffer; a staging copy
                // would only add a full-image memcpy.
                size_t left = length;
                size_t offset = start;
                while (left != 0) {
                    const size_t count = std::min<size_t>(left, 1024U * 1024U);
                    reader.read_exact(compressed.data() + offset, count,
                                      "IDAT data");
                    crc = crc32_bytes(crc, compressed.data() + offset, count);
                    offset += count;
                    left -= count;
                }
            }
        } else {
            // fdAT carries compressed frame pixels, not ancillary metadata.
            // The assembled frame is bounded by MAX_COMPRESSED_BYTES below,
            // so the per-chunk and aggregate ancillary limits do not apply.
            if (type_is(chunk.type, "fdAT")) {
                if (static_cast<uint64_t>(length) > MAX_COMPRESSED_BYTES) {
                    throw std::runtime_error(
                        "APNG frame data is too large");
                }
                const uint64_t payload =
                    length >= 4 ? static_cast<uint64_t>(length) - 4U : 0U;
                if (animationCompressedBytes + payload
                    > MAX_APNG_COMPRESSED_BYTES) {
                    throw std::runtime_error(
                        "APNG compressed data is too large");
                }
            } else {
                if (length > MAX_ANCILLARY_CHUNK) {
                    throw std::runtime_error("PNG chunk is too large");
                }
                if (ancillaryBytes + static_cast<uint64_t>(length)
                    > MAX_ANCILLARY_BYTES) {
                    throw std::runtime_error(
                        "PNG ancillary data is too large");
                }
                ancillaryBytes += length;
            }
            chunk.data.resize(length);
            if (length != 0) {
                reader.read_exact(chunk.data.data(), length, "chunk data");
            }
            crc = crc32_bytes(crc, chunk.data.data(), chunk.data.size());
        }

        uint8_t crcBytes[4];
        reader.read_exact(crcBytes, sizeof(crcBytes), "chunk CRC");
        if (crc != load_be32(crcBytes)) {
            throw std::runtime_error("bad CRC in PNG chunk " + type_string(chunk.type));
        }

        if (!haveHeader && !type_is(chunk.type, "IHDR")) {
            throw std::runtime_error("PNG IHDR must be the first chunk");
        }
        if (type_is(chunk.type, "IHDR")) {
            if (haveHeader || sawIdat) {
                throw std::runtime_error("misplaced PNG IHDR");
            }
            if (chunk.data.size() != 13) {
                throw std::runtime_error("invalid PNG IHDR length");
            }
            image.width = load_be32(chunk.data.data());
            image.height = load_be32(chunk.data.data() + 4);
            image.bitDepth = chunk.data[8];
            image.colorType = chunk.data[9];
            image.compression = chunk.data[10];
            image.filterMethod = chunk.data[11];
            image.interlace = chunk.data[12];
            if (image.width == 0 || image.height == 0) {
                throw std::runtime_error("PNG dimensions must be non-zero");
            }
            if (image.width > MAX_IMAGE_DIMENSION
                || image.height > MAX_IMAGE_DIMENSION) {
                throw std::runtime_error("PNG dimensions exceed the supported limit");
            }
            if (!valid_depth(image.colorType, image.bitDepth)) {
                throw std::runtime_error("invalid PNG bit depth for color type");
            }
            if (image.compression != 0 || image.filterMethod != 0) {
                throw std::runtime_error("unsupported PNG compression or filter method");
            }
            if (image.interlace > 1) {
                throw std::runtime_error("unsupported PNG interlace method");
            }
            image.channels = channels_for(image.colorType);
            const uint64_t bitsPerPixel =
                static_cast<uint64_t>(image.channels) * image.bitDepth;
            const uint64_t rowBits = static_cast<uint64_t>(image.width) * bitsPerPixel;
            if (rowBits > (std::numeric_limits<uint64_t>::max() - 7U)) {
                throw std::runtime_error("PNG row is too large");
            }
            const uint64_t rowBytes = (rowBits + 7U) / 8U;
            if (rowBytes > MAX_RAW_BYTES / image.height) {
                throw std::runtime_error("PNG pixel data is too large");
            }
            filteredSize = static_cast<uint64_t>(image.height) * (rowBytes + 1U);
            if (image.interlace == 1) {
                // Adam7 transmits seven reduced images.  Their total size is
                // close to, but normally slightly larger than, one raster.
                passes = adam7_layout(image.width, image.height, image.bitDepth,
                                      image.channels);
                filteredSize = 0;
                for (const PassLayout& pass : passes) {
                    if (pass.width == 0 || pass.height == 0) {
                        continue;
                    }
                    filteredSize += static_cast<uint64_t>(pass.height)
                        * (static_cast<uint64_t>(pass.rowBytes) + 1U);
                }
            }
            if (filteredSize > MAX_FILTERED_BYTES) {
                throw std::runtime_error("PNG filtered data is too large");
            }
            image.rowBytes = static_cast<size_t>(rowBytes);
            haveHeader = true;
            if (!bufferedPibp) {
                image.raw.resize(static_cast<size_t>(rowBytes)
                                 * image.height);
                animationRawBytes = image.raw.size();
                streamDecoder.reset(new RowInflate);
                streamDecoder->init(image.width, image.height, image.bitDepth,
                                    image.channels, image.interlace,
                                    image.raw.data());
            }
        } else if (type_is(chunk.type, "PLTE")) {
            if (!haveHeader || sawIdat || havePalette || haveTrns) {
                throw std::runtime_error("misplaced or duplicate PNG PLTE");
            }
            // Grayscale images must not carry a palette.  Truecolor images may
            // carry an optional suggested palette, which is preserved as-is.
            if (image.colorType == 0 || image.colorType == 4) {
                throw std::runtime_error("PNG PLTE is not allowed for grayscale");
            }
            if (chunk.data.empty() || chunk.data.size() % 3 != 0
                || chunk.data.size() > 256U * 3U) {
                throw std::runtime_error("invalid PNG palette");
            }
            paletteEntries = static_cast<uint32_t>(chunk.data.size() / 3);
            if (image.colorType == 3
                && paletteEntries > (1U << image.bitDepth)) {
                throw std::runtime_error("PNG palette exceeds the bit depth");
            }
            havePalette = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "tRNS")) {
            if (!haveHeader || sawIdat || haveTrns) {
                throw std::runtime_error("misplaced or duplicate PNG tRNS");
            }
            switch (image.colorType) {
                case 0:
                    if (chunk.data.size() != 2) {
                        throw std::runtime_error("invalid PNG tRNS");
                    }
                    break;
                case 2:
                    if (chunk.data.size() != 6) {
                        throw std::runtime_error("invalid PNG tRNS");
                    }
                    break;
                case 3:
                    if (!havePalette || chunk.data.empty()
                        || chunk.data.size() > paletteEntries) {
                        throw std::runtime_error("invalid PNG tRNS");
                    }
                    break;
                default:
                    throw std::runtime_error("PNG tRNS is not allowed for this color type");
            }
            haveTrns = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "IDAT")) {
            // The data was streamed directly into `compressed` above.
        } else if (type_is(chunk.type, "piBP")) {
            // The header scan should have selected the buffered path.
            if (!bufferedPibp) {
                throw std::runtime_error("unexpected PNG piBP chunk");
            }
            // The private layout chunk is only valid after IDAT and only once.
            if (!sawIdat || sawPibp) {
                throw std::runtime_error("misplaced or duplicate PNG piBP");
            }
            sawPibp = true;
            pibpData = std::move(chunk.data);
        } else if (type_is(chunk.type, "acTL")) {
            if (!haveHeader || sawIdat) {
                throw std::runtime_error("misplaced APNG acTL");
            }
            if (animated || chunk.data.size() != 8) {
                throw std::runtime_error("invalid APNG acTL");
            }
            const uint32_t frames = load_be32(chunk.data.data());
            if (frames == 0 || frames > MAX_ANIMATION_FRAMES) {
                throw std::runtime_error("invalid APNG frame count");
            }
            animated = true;
            image.animated = true;
            image.animationFrames = frames;
            image.animationPlays = load_be32(chunk.data.data() + 4);
        } else if (type_is(chunk.type, "fcTL")) {
            if (!animated) {
                throw std::runtime_error("APNG fcTL without acTL");
            }
            if (chunk.data.size() != 26) {
                throw std::runtime_error("invalid APNG fcTL");
            }
            if (load_be32(chunk.data.data()) != nextSequence++) {
                throw std::runtime_error("invalid APNG sequence number");
            }
            ++frameControlCount;
            AnimationFrame frame;
            frame.width = load_be32(chunk.data.data() + 4);
            frame.height = load_be32(chunk.data.data() + 8);
            frame.x = load_be32(chunk.data.data() + 12);
            frame.y = load_be32(chunk.data.data() + 16);
            frame.delayNum = static_cast<uint16_t>(
                (static_cast<unsigned>(chunk.data[20]) << 8U)
                | chunk.data[21]);
            frame.delayDen = static_cast<uint16_t>(
                (static_cast<unsigned>(chunk.data[22]) << 8U)
                | chunk.data[23]);
            frame.disposeOp = chunk.data[24];
            frame.blendOp = chunk.data[25];
            if (frame.disposeOp > 2 || frame.blendOp > 1) {
                throw std::runtime_error(
                    "invalid APNG fcTL dispose or blend operation");
            }
            if (frame.width == 0 || frame.height == 0
                || frame.x > image.width || frame.y > image.height
                || frame.width > image.width - frame.x
                || frame.height > image.height - frame.y) {
                throw std::runtime_error("invalid APNG frame bounds");
            }
            if (!sawIdat) {
                if (haveDefaultFctl || frame.width != image.width
                    || frame.height != image.height
                    || frame.x != 0 || frame.y != 0) {
                    throw std::runtime_error("invalid APNG default frame");
                }
                haveDefaultFctl = true;
                frame.defaultImage = true;
                image.frames.push_back(std::move(frame));
                frameData.emplace_back();
            } else {
                afterIdat = true;
                if (currentFrame != NO_FRAME && !currentFrameHasData) {
                    throw std::runtime_error("APNG frame has no data");
                }
                if (streamDecoder && currentFrame != NO_FRAME) {
                    decode_pending_frame(currentFrame);
                }
                image.frames.push_back(std::move(frame));
                frameData.emplace_back();
                currentFrame = image.frames.size() - 1;
                currentFrameHasData = false;
            }
        } else if (type_is(chunk.type, "fdAT")) {
            if (!animated) {
                throw std::runtime_error("APNG fdAT without acTL");
            }
            if (!sawIdat || chunk.data.size() < 4
                || currentFrame == NO_FRAME) {
                throw std::runtime_error("invalid APNG fdAT");
            }
            if (load_be32(chunk.data.data()) != nextSequence++) {
                throw std::runtime_error("invalid APNG sequence number");
            }
            afterIdat = true;
            std::vector<uint8_t>& target = frameData[currentFrame];
            const uint64_t payload =
                static_cast<uint64_t>(chunk.data.size()) - 4U;
            if (target.size() + payload > MAX_COMPRESSED_BYTES) {
                throw std::runtime_error("APNG frame data is too large");
            }
            if (animationCompressedBytes + payload
                > MAX_APNG_COMPRESSED_BYTES) {
                throw std::runtime_error("APNG compressed data is too large");
            }
            target.insert(target.end(), chunk.data.begin() + 4,
                          chunk.data.end());
            animationCompressedBytes += payload;
            currentFrameHasData = true;
        } else if (type_is(chunk.type, "IEND")) {
            if (!sawIdat) {
                throw std::runtime_error("PNG has no image data");
            }
            if (length != 0) {
                throw std::runtime_error("invalid PNG IEND");
            }
            if (currentFrame != NO_FRAME && !currentFrameHasData) {
                throw std::runtime_error("APNG frame has no data");
            }
            if (streamDecoder && currentFrame != NO_FRAME) {
                decode_pending_frame(currentFrame);
            }
            sawEnd = true;
            break;
        } else {
            if (is_critical(chunk.type)) {
                throw std::runtime_error("unsupported critical PNG chunk "
                                         + type_string(chunk.type));
            }
            if (sawIdat) {
                afterIdat = true;
            }
            // PLTE, tRNS, acTL, fcTL, and fdAT are handled above because pibp
            // understands them and must retain them.  Other ancillary chunks
            // follow the selected keep/strip policy.
            if (!should_keep_chunk(options, chunk.type)) {
                continue;
            }
            if (!sawIdat) {
                image.before.push_back(std::move(chunk));
            } else {
                image.after.push_back(std::move(chunk));
            }
        }
    }

    if (!haveHeader || !sawIdat || !sawEnd) {
        throw std::runtime_error("incomplete PNG file");
    }
    if (reader.remaining != 0) {
        throw std::runtime_error("trailing data after PNG IEND");
    }
    if (image.colorType == 3 && !havePalette) {
        throw std::runtime_error("palette PNG without PLTE");
    }
    if (animated && (nextSequence == 0
                     || frameControlCount != image.animationFrames
                     || image.frames.size() != image.animationFrames)) {
        throw std::runtime_error("invalid APNG frame count");
    }
    if (!streamDecoder && compressed.empty()) {
        throw std::runtime_error("PNG has empty IDAT data");
    }
    const size_t filteredBytes = static_cast<size_t>(filteredSize);
    const uint8_t frameInterlace = image.interlace;

    if (streamDecoder) {
        // The IDAT stream was inflated and unfiltered while it was read, and
        // any APNG frames were decoded as soon as their fdAT data ended.
        streamDecoder->finish();
        image.deinterlaced = image.interlace == 1;
        image.interlace = 0;
        streamDecoder.reset();
        frameData.clear();
        frameData.shrink_to_fit();
        return image;
    }

    if (sawPibp) {
        if (pibpData.empty()) {
            throw std::runtime_error("empty piBP metadata");
        }
        if (image.interlace != 0) {
            throw std::runtime_error(
                "piBP metadata on an interlaced image is not supported");
        }
        std::vector<uint8_t> decoded;
        size_t decodedChunks = 0;
        if (!decode_chunked(image, compressed, idatSizes, pibpData,
                            filteredBytes, thread_count(options.threads),
                            decoded, decodedChunks)) {
            throw std::runtime_error("invalid or corrupt piBP metadata");
        }
        image.raw = std::move(decoded);
        animationRawBytes = image.raw.size();
        // The IDAT stream and its metadata are no longer needed once the
        // default image is decoded; release them before decoding APNG frames.
        compressed.clear();
        compressed.shrink_to_fit();
        idatSizes.clear();
        idatSizes.shrink_to_fit();
        pibpData.clear();
        pibpData.shrink_to_fit();
        if (image.animated) {
            decode_animation_frames(image, frameData, frameInterlace,
                                    animationRawBytes);
            frameData.clear();
            frameData.shrink_to_fit();
        }
        if (options.verbose) {
            std::fprintf(stderr, "decode: %zu chunk%s from piBP metadata\n",
                         decodedChunks, decodedChunks == 1 ? "" : "s");
        }
        return image;
    }

    std::unique_ptr<uint8_t[]> filtered(new uint8_t[filteredBytes + 1]);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        throw std::runtime_error("cannot initialize zlib");
    }
    zs.next_in = compressed.data();
    zs.avail_in = static_cast<uInt>(compressed.size());
    zs.next_out = filtered.get();
    zs.avail_out = static_cast<uInt>(filteredBytes + 1);
    const int result = inflate(&zs, Z_FINISH);
    const size_t produced = zs.total_out;
    const bool consumedAll = zs.avail_in == 0;
    inflateEnd(&zs);
    if (result != Z_STREAM_END) {
        if (result == Z_BUF_ERROR && produced >= filteredBytes) {
            throw std::runtime_error("PNG image data is larger than IHDR declares");
        }
        throw std::runtime_error("corrupt PNG image data");
    }
    if (produced != filteredBytes) {
        throw std::runtime_error("PNG image data size does not match IHDR");
    }
    if (!consumedAll) {
        throw std::runtime_error("trailing data after PNG image data");
    }

    // The compressed stream is no longer needed after inflating the default
    // image.  Free it before unfiltering/deinterlacing and before any APNG
    // frame decode.
    compressed.clear();
    compressed.shrink_to_fit();
    idatSizes.clear();
    idatSizes.shrink_to_fit();
    pibpData.clear();
    pibpData.shrink_to_fit();

    const uint8_t bytesPerPixel = static_cast<uint8_t>(
        std::max<size_t>(1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U) / 8U));
    const size_t pixelBytes = static_cast<size_t>(image.channels) * image.bitDepth / 8U;

    if (image.interlace == 1) {
        image.raw.assign(image.rowBytes * static_cast<size_t>(image.height), 0);
        size_t offset = 0;
        for (const PassLayout& pass : passes) {
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            std::vector<uint8_t> passRaw(pass.rowBytes * pass.height);
            unfilter(filtered.get() + offset, pass.rowBytes, pass.height,
                     bytesPerPixel, passRaw.data());
            scatter_pass(passRaw, pass, image.bitDepth, pixelBytes,
                         image.rowBytes, image.raw);
            offset += (pass.rowBytes + 1U) * pass.height;
        }
        image.deinterlaced = true;
        image.interlace = 0;
    } else {
        image.raw.resize(image.rowBytes * static_cast<size_t>(image.height));
        unfilter(filtered.get(), image.rowBytes, image.height,
                 bytesPerPixel, image.raw.data());
    }
    if (image.animated) {
        animationRawBytes = image.raw.size();
        decode_animation_frames(image, frameData, frameInterlace,
                                animationRawBytes);
        frameData.clear();
        frameData.shrink_to_fit();
    }
    return image;
}

}  // namespace pibp
