#include "common.hpp"
#include "codec.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>

#include <libdeflate.h>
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
    return libdeflate_crc32(crc, data, size);
}

void
initialize_backends()
{
    static const bool initialized = [] {
        const uint8_t sample = 0;
        (void)libdeflate_adler32(1, &sample, 1);
        (void)libdeflate_crc32(0, &sample, 1);
        {
            RawDecompressor decompressor;
            const uint8_t emptyStream[] = { 0x03, 0x00 };
            uint8_t output = 0;
            (void)decompressor.decompress(emptyStream, sizeof(emptyStream),
                                          &output, 0);
        }
        {
            RawCompressor compressor(6);
            std::vector<uint8_t> output;
            const uint8_t compressorInput[] = { 0 };
            compressor.compress(compressorInput, sizeof(compressorInput),
                                output);
        }
        // zlib-ng initializes its function table on the first deflate/inflate
        // init call.  Do that once before workers can race on it.
        z_stream stream{};
        if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8,
                         Z_DEFAULT_STRATEGY) == Z_OK) {
            deflateEnd(&stream);
        }
        return true;
    }();
    (void)initialized;
}

void
write_all(FILE* file, const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size != 0) {
        errno = 0;
        const size_t written = std::fwrite(bytes, 1, size, file);
        if (written == 0) {
            if (errno != 0) {
                throw std::runtime_error(std::string("write failed: ")
                                         + std::strerror(errno));
            }
            throw std::runtime_error("write failed");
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
