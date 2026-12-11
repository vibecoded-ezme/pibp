#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace pibp
{
namespace fs = std::filesystem;

static_assert(sizeof(std::size_t) >= 8, "pibp requires a 64-bit size_t");

constexpr size_t MAX_THREADS = 64;

// Hard limits for untrusted input.  They bound the memory used by the
// decoder, encoder, and filter search.
constexpr uint32_t MAX_IMAGE_DIMENSION = 1000000U;
constexpr uint64_t MAX_RAW_BYTES = 512ULL * 1024 * 1024;
constexpr uint64_t MAX_FILTERED_BYTES = MAX_RAW_BYTES + 1024ULL * 1024;
constexpr uint64_t MAX_COMPRESSED_BYTES = 512ULL * 1024 * 1024;
constexpr uint64_t MAX_INPUT_BYTES = 1024ULL * 1024 * 1024;
constexpr uint64_t MAX_ANCILLARY_BYTES = 256ULL * 1024 * 1024;
constexpr uint64_t MAX_ANCILLARY_CHUNK = 64ULL * 1024 * 1024;
constexpr size_t MAX_PNG_CHUNKS = 1000000;
constexpr size_t MAX_PIBP_ENTRIES = 262144;
constexpr size_t MAX_BLOCK_BYTES = 128U * 1024U * 1024U;

// Resolve a -p style thread count.  0 selects all logical CPUs.
size_t thread_count(size_t requested);

inline uint32_t
load_be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24U)
        | (static_cast<uint32_t>(p[1]) << 16U)
        | (static_cast<uint32_t>(p[2]) << 8U)
        | static_cast<uint32_t>(p[3]);
}

inline void
store_be32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24U);
    p[1] = static_cast<uint8_t>(v >> 16U);
    p[2] = static_cast<uint8_t>(v >> 8U);
    p[3] = static_cast<uint8_t>(v);
}

inline uint64_t
load_be64(const uint8_t* p)
{
    return (static_cast<uint64_t>(load_be32(p)) << 32U)
        | static_cast<uint64_t>(load_be32(p + 4));
}

inline void
store_be64(uint8_t* p, uint64_t v)
{
    store_be32(p, static_cast<uint32_t>(v >> 32U));
    store_be32(p + 4, static_cast<uint32_t>(v));
}

// PNG uses the standard CRC-32 polynomial, identical to zlib's crc32().
uint32_t crc32_bytes(uint32_t crc, const void* data, size_t size);

void write_all(FILE* file, const void* data, size_t size);

std::string format_size(uint64_t bytes);

}  // namespace pibp
