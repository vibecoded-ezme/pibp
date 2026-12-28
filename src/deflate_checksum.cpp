#include "deflate_backend.hpp"

#include <algorithm>
#include <cstdint>

namespace pibp::deflate::providers
{
namespace
{
constexpr uint32_t kAdlerBase = 65521U;
constexpr size_t kAdlerChunk = 5552U;
constexpr uint32_t kCrcPolynomial = 0xEDB88320U;

uint32_t
fallback_crc32(uint32_t crc, const void* data, size_t size)
{
    if (size == 0 || data == nullptr) {
        return crc;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint32_t value = crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < size; ++i) {
        value ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = 0U - (value & 1U);
            value = (value >> 1U) ^ (kCrcPolynomial & mask);
        }
    }
    return value ^ 0xFFFFFFFFU;
}

uint32_t
fallback_adler32(uint32_t adler, const void* data, size_t size)
{
    if (adler == 0) {
        adler = 1;
    }
    if (size == 0 || data == nullptr) {
        return adler;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint32_t sum1 = adler & 0xFFFFU;
    uint32_t sum2 = (adler >> 16U) & 0xFFFFU;
    while (size != 0) {
        const size_t chunk = std::min(size, kAdlerChunk);
        for (size_t i = 0; i < chunk; ++i) {
            sum1 += bytes[i];
            sum2 += sum1;
        }
        sum1 %= kAdlerBase;
        sum2 %= kAdlerBase;
        bytes += chunk;
        size -= chunk;
    }
    return (sum2 << 16U) | sum1;
}

result
fallback_adler32_combine(uint32_t first,
                         uint32_t second,
                         uint64_t second_length,
                         uint32_t* out)
{
    if (out == nullptr) {
        return result::invalid_data;
    }
    const uint32_t rem = static_cast<uint32_t>(second_length % kAdlerBase);
    uint64_t sum1 = first & 0xFFFFU;
    uint64_t sum2 = static_cast<uint64_t>(rem) * sum1;
    sum2 %= kAdlerBase;
    sum1 += (second & 0xFFFFU) + kAdlerBase - 1U;
    sum2 += ((first >> 16U) & 0xFFFFU)
        + ((second >> 16U) & 0xFFFFU) + kAdlerBase - rem;
    if (sum1 >= kAdlerBase) {
        sum1 -= kAdlerBase;
    }
    if (sum1 >= kAdlerBase) {
        sum1 -= kAdlerBase;
    }
    if (sum2 >= (static_cast<uint64_t>(kAdlerBase) << 1U)) {
        sum2 -= static_cast<uint64_t>(kAdlerBase) << 1U;
    }
    if (sum2 >= kAdlerBase) {
        sum2 -= kAdlerBase;
    }
    *out = static_cast<uint32_t>(sum1) | static_cast<uint32_t>(sum2 << 16U);
    return result::ok;
}

const crc32_ops kCrc32Ops{ fallback_crc32 };
const adler32_ops kAdler32Ops{ fallback_adler32 };
const adler32_combine_ops kAdler32CombineOps{ fallback_adler32_combine };

const operation_descriptor kChecksumOperations[] = {
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::crc32_update,
      format::none,
      cap_checksum_thread_safe,
      0,
      0,
      &kCrc32Ops },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::adler32_update,
      format::none,
      cap_checksum_thread_safe,
      0,
      0,
      &kAdler32Ops },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::adler32_combine,
      format::none,
      cap_checksum_thread_safe,
      0,
      0,
      &kAdler32CombineOps },
};
}  // namespace

extern const provider_descriptor checksum_fallback{
    { backend_abi_version, sizeof(provider_descriptor) },
    "pibp checksum fallback",
    kChecksumOperations,
    sizeof(kChecksumOperations) / sizeof(kChecksumOperations[0]),
    nullptr,
    3
};
}  // namespace pibp::deflate::providers
