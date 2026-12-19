#include "codec.hpp"

#include <stdexcept>

#include <libdeflate.h>

namespace pibp
{
RawCompressor::RawCompressor(int level)
{
    handle_ = libdeflate_alloc_compressor(level);
    if (handle_ == nullptr) {
        throw std::runtime_error("cannot initialize libdeflate");
    }
}

RawCompressor::~RawCompressor()
{
    libdeflate_free_compressor(
        static_cast<libdeflate_compressor*>(handle_));
}

void
RawCompressor::compress(const uint8_t* data,
                        size_t size,
                        std::vector<uint8_t>& output)
{
    const size_t offset = output.size();
    auto* compressor = static_cast<libdeflate_compressor*>(handle_);
    const size_t bound =
        libdeflate_deflate_compress_bound(compressor, size);
    if (bound > output.max_size() - offset) {
        throw std::runtime_error("compressed PNG chunk is too large");
    }
    output.resize(offset + bound);
    const size_t written = libdeflate_deflate_compress(
        compressor, data, size, output.data() + offset, bound);
    if (written == 0) {
        output.resize(offset);
        throw std::runtime_error("libdeflate compression failed");
    }
    output.resize(offset + written);
}

RawDecompressor::RawDecompressor()
{
    handle_ = libdeflate_alloc_decompressor();
    if (handle_ == nullptr) {
        throw std::runtime_error("cannot initialize libdeflate");
    }
}

RawDecompressor::~RawDecompressor()
{
    libdeflate_free_decompressor(
        static_cast<libdeflate_decompressor*>(handle_));
}

bool
RawDecompressor::decompress(const uint8_t* input,
                            size_t inputSize,
                            uint8_t* output,
                            size_t outputSize)
{
    auto* decompressor = static_cast<libdeflate_decompressor*>(handle_);
    size_t actualIn = 0;
    size_t actualOut = 0;
    const libdeflate_result result = libdeflate_deflate_decompress_ex(
        decompressor, input, inputSize, output, outputSize, &actualIn,
        &actualOut);
    return result == LIBDEFLATE_SUCCESS && actualIn == inputSize
        && actualOut == outputSize;
}

RawDecompressor::ZlibStatus
RawDecompressor::decompress_zlib(const uint8_t* input,
                                 size_t inputSize,
                                 uint8_t* output,
                                 size_t outputSize,
                                 size_t& actualInput,
                                 size_t& actualOutput)
{
    auto* decompressor = static_cast<libdeflate_decompressor*>(handle_);
    size_t actualIn = 0;
    size_t actualOut = 0;
    const libdeflate_result result = libdeflate_zlib_decompress_ex(
        decompressor, input, inputSize, output, outputSize, &actualIn,
        &actualOut);
    actualInput = actualIn;
    actualOutput = actualOut;
    if (result == LIBDEFLATE_SUCCESS) {
        return ZlibStatus::Ok;
    }
    if (result == LIBDEFLATE_INSUFFICIENT_SPACE) {
        return ZlibStatus::InsufficientSpace;
    }
    return ZlibStatus::BadData;
}

uint32_t
adler32_bytes(uint32_t adler, const void* data, size_t size)
{
    if (adler == 0) {
        adler = 1;
    }
    return libdeflate_adler32(adler, data, size);
}

}  // namespace pibp
