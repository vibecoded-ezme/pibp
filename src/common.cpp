#include "common.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>

#include <zlib.h>

namespace pibp
{
size_t
thread_count(size_t requested)
{
    const size_t hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t value = requested == 0 ? hardware : requested;
    return std::min(MAX_THREADS, std::max<size_t>(1, value));
}

uint32_t
crc32_bytes(uint32_t crc, const void* data, size_t size)
{
    if (size == 0) {
        return crc;
    }
    return static_cast<uint32_t>(crc32(static_cast<uLong>(crc),
                                       static_cast<const Bytef*>(data),
                                       static_cast<uInt>(size)));
}

void
write_all(FILE* file, const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size != 0) {
        const size_t written = std::fwrite(bytes, 1, size, file);
        if (written == 0) {
            throw std::runtime_error(std::string("write failed: ") + std::strerror(errno));
        }
        bytes += written;
        size -= written;
    }
}

std::string
format_size(uint64_t bytes)
{
    if ((bytes >= (1ULL << 20)) && (bytes % (1ULL << 20)) == 0) {
        return std::to_string(bytes >> 20) + " MiB";
    }
    if ((bytes >= 1024) && (bytes % 1024) == 0) {
        return std::to_string(bytes >> 10) + " KiB";
    }
    return std::to_string(bytes) + " B";
}

}  // namespace pibp
