#pragma once

#include "allocator.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pibp
{
struct RawCompressorState;
struct RawDecompressorState;

// Compresses complete raw DEFLATE streams through the selected backend.
// This is used where the whole input is available and the output is a
// standalone stream or zlib member: the single-chunk encoder path and APNG
// frames.  It cannot produce the sync-flush fragments used by the
// independent-chunk encoder.
class RawCompressor
{
public:
    explicit RawCompressor(int level);
    ~RawCompressor();
    RawCompressor(const RawCompressor&) = delete;
    RawCompressor& operator=(const RawCompressor&) = delete;

    // Append a complete raw DEFLATE stream for `data` to `output`.
    void compress(const uint8_t* data, size_t size, pibp::Vector<uint8_t>& output);

private:
    RawCompressorState* state_{ nullptr };
};

// Decompresses a complete raw or zlib-wrapped DEFLATE stream through the
// selected backend.  The raw form requires the exact expected output size, as
// piBP metadata does.
class RawDecompressor
{
public:
    RawDecompressor();
    ~RawDecompressor();
    RawDecompressor(const RawDecompressor&) = delete;
    RawDecompressor& operator=(const RawDecompressor&) = delete;

    bool decompress(const uint8_t* input,
                    size_t inputSize,
                    uint8_t* output,
                    size_t outputSize);

    enum class ZlibStatus
    {
        Ok,
        BadData,
        InsufficientSpace
    };

    // Decode a complete zlib-wrapped stream, validating the header and
    // Adler-32.  Reports the actual input and output byte counts so the
    // caller can reject short, oversized, or trailing data; this function
    // itself does not reject trailing input.
    ZlibStatus decompress_zlib(const uint8_t* input,
                               size_t inputSize,
                               uint8_t* output,
                               size_t outputSize,
                               size_t& actualInput,
                               size_t& actualOutput);

private:
    RawDecompressorState* state_{ nullptr };
};

uint32_t adler32_bytes(uint32_t adler, const void* data, size_t size);
uint32_t adler32_combine_bytes(uint32_t first,
                               uint32_t second,
                               uint64_t second_length);

}  // namespace pibp
