#include "common.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <zlib.h>

namespace pibp
{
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

std::vector<uint8_t>
read_file(const fs::path& path)
{
    std::error_code error;
    const uint64_t size = fs::file_size(path, error);
    if (error) {
        throw std::runtime_error("cannot stat '" + path.string() + "': " + error.message());
    }
    if (size > (1ULL << 34)) {
        throw std::runtime_error("input is too large");
    }
    std::vector<uint8_t> data(static_cast<size_t>(size));
    FILE* file = std::fopen(path.string().c_str(), "rb");
    if (file == nullptr) {
        throw std::runtime_error("cannot open '" + path.string() + "': " + std::strerror(errno));
    }
    try {
        if (!data.empty() && std::fread(data.data(), 1, data.size(), file) != data.size()) {
            throw std::runtime_error("cannot read '" + path.string() + "'");
        }
        std::fclose(file);
    } catch (...) {
        std::fclose(file);
        throw;
    }
    return data;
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
