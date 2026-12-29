#include "codec.hpp"
#include "deflate_ops.hpp"
#include "internal_error.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>

namespace pibp
{
struct RawCompressorState
{
    explicit RawCompressorState(int level)
        : compressor(level)
    {
    }

    OneShotCompressor compressor;
};

struct RawDecompressorState
{
    OneShotDecompressor& raw()
    {
        if (!raw_decoder) {
            raw_decoder = pibp::make_unique_custom<OneShotDecompressor>(format::raw);
        }
        return *raw_decoder;
    }

    OneShotDecompressor& zlib()
    {
        if (!zlib_decoder) {
            zlib_decoder = pibp::make_unique_custom<OneShotDecompressor>(format::zlib);
        }
        return *zlib_decoder;
    }

    pibp::UniquePtr<OneShotDecompressor> raw_decoder;
    pibp::UniquePtr<OneShotDecompressor> zlib_decoder;
};

RawCompressor::RawCompressor(int level)
{
    try {
        state_ = pibp::allocate_object<RawCompressorState>(level);
    } catch (const std::bad_alloc&) {
        pibp::raise(PIBP_OUT_OF_MEMORY, "cannot initialize compression backend");
    }
}

RawCompressor::~RawCompressor()
{
    pibp::destroy_object(state_);
    state_ = nullptr;
}

void
RawCompressor::compress(const uint8_t* data,
                        size_t size,
                        pibp::Vector<uint8_t>& output)
{
    const size_t offset = output.size();
    const size_t extra = size / 8U + 128U;
    if (size > std::numeric_limits<size_t>::max() - extra) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG chunk is too large");
    }
    size_t capacity = std::max<size_t>(64, size + extra);
    if (capacity > std::numeric_limits<size_t>::max() - offset) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG chunk is too large");
    }
    output.resize(offset + capacity);
    for (;;) {
        size_t consumed = 0;
        size_t written = 0;
        size_t required = 0;
        const result status = state_->compressor.compress(
            data, size, &consumed, output.data() + offset, capacity, &written,
            &required);
        if (status == result::ok) {
            if (consumed != size) {
                output.resize(offset);
                pibp::raise(PIBP_ERROR, "compression failed");
            }
            output.resize(offset + written);
            return;
        }
        if (status == result::need_output) {
            output.resize(offset);
            size_t next_capacity = required;
            if (next_capacity <= capacity) {
                if (capacity > std::numeric_limits<size_t>::max() / 2U) {
                    pibp::raise(PIBP_INVALID_ARGUMENT, 
                        "compressed PNG chunk is too large");
                }
                next_capacity = capacity * 2U;
            }
            if (next_capacity > output.max_size() - offset) {
                pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG chunk is too large");
            }
            capacity = next_capacity;
            output.resize(offset + capacity);
            continue;
        }
        output.resize(offset);
        if (status == result::out_of_memory) {
            throw std::bad_alloc();
        }
        pibp::raise(PIBP_ERROR, "compression failed");
    }
}

RawDecompressor::RawDecompressor()
{
    try {
        state_ = pibp::allocate_object<RawDecompressorState>();
    } catch (const std::bad_alloc&) {
        pibp::raise(PIBP_OUT_OF_MEMORY, "cannot initialize decompression backend");
    }
}

RawDecompressor::~RawDecompressor()
{
    pibp::destroy_object(state_);
    state_ = nullptr;
}

bool
RawDecompressor::decompress(const uint8_t* input,
                            size_t inputSize,
                            uint8_t* output,
                            size_t outputSize)
{
    size_t actualIn = 0;
    size_t actualOut = 0;
    const result status = state_->raw().decompress(
        input, inputSize, output, outputSize, &actualIn, &actualOut);
    if (status == result::out_of_memory) {
        throw std::bad_alloc();
    }
    return status == result::ok && actualIn == inputSize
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
    actualInput = 0;
    actualOutput = 0;
    const result status = state_->zlib().decompress(
        input, inputSize, output, outputSize, &actualInput, &actualOutput);
    if (status == result::ok) {
        return ZlibStatus::Ok;
    }
    if (status == result::need_output) {
        return ZlibStatus::InsufficientSpace;
    }
    if (status == result::out_of_memory) {
        throw std::bad_alloc();
    }
    return ZlibStatus::BadData;
}

uint32_t
adler32_bytes(uint32_t adler, const void* data, size_t size)
{
    if (adler == 0) {
        adler = 1;
    }
    return checksum_adler32(adler, data, size);
}

uint32_t
adler32_combine_bytes(uint32_t first,
                      uint32_t second,
                      uint64_t second_length)
{
    return checksum_adler32_combine(first, second, second_length);
}

}  // namespace pibp
