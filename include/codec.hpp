#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pibp
{
// Compresses complete raw DEFLATE streams.  This is used where the whole
// input is available and the output is a standalone stream or zlib member:
// the single-chunk encoder path and APNG frames.  It cannot produce the
// Z_SYNC_FLUSH fragments used by the independent-chunk encoder.
class RawCompressor
{
public:
    explicit RawCompressor(int level);
    ~RawCompressor();
    RawCompressor(const RawCompressor&) = delete;
    RawCompressor& operator=(const RawCompressor&) = delete;

    // Append a complete raw DEFLATE stream for `data` to `output`.
    void compress(const uint8_t* data, size_t size, std::vector<uint8_t>& output);

private:
    void* handle_{ nullptr };
};

// Decompresses a complete raw DEFLATE stream.  The caller supplies the exact
// expected output size, as piBP metadata does.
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
    // Adler-32.  Checks that every input byte was consumed and reports the
    // actual output size so the caller can reject short or trailing data.
    ZlibStatus decompress_zlib(const uint8_t* input,
                               size_t inputSize,
                               uint8_t* output,
                               size_t outputSize,
                               size_t& actualInput,
                               size_t& actualOutput);

private:
    void* handle_{ nullptr };
};

uint32_t adler32_bytes(uint32_t adler, const void* data, size_t size);

}  // namespace pibp
