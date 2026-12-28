#pragma once

#include "deflate_backend.hpp"

#include <cstddef>
#include <cstdint>

namespace pibp
{
using deflate::flush_mode;
using deflate::format;
using deflate::result;

const deflate::operation_descriptor*
require_operation(deflate::operation_kind kind,
                  deflate::format stream_format,
                  uint64_t required_capabilities,
                  int level,
                  const char* error_message);

class OneShotCompressor
{
public:
    explicit OneShotCompressor(int level, uint64_t required_capabilities = 0);
    ~OneShotCompressor();
    OneShotCompressor(const OneShotCompressor&) = delete;
    OneShotCompressor& operator=(const OneShotCompressor&) = delete;
    OneShotCompressor(OneShotCompressor&&) = delete;
    OneShotCompressor& operator=(OneShotCompressor&&) = delete;

    result compress(const uint8_t* input,
                    size_t input_size,
                    size_t* input_consumed,
                    uint8_t* output,
                    size_t output_capacity,
                    size_t* output_written,
                    size_t* required);

private:
    const deflate::compress_oneshot_ops* ops_{ nullptr };
    void* state_{ nullptr };
};

class StreamCompressor
{
public:
    StreamCompressor(int level, uint64_t required_capabilities);
    ~StreamCompressor();
    StreamCompressor(const StreamCompressor&) = delete;
    StreamCompressor& operator=(const StreamCompressor&) = delete;
    StreamCompressor(StreamCompressor&&) = delete;
    StreamCompressor& operator=(StreamCompressor&&) = delete;

    result reset();
    result bound(size_t input_size, size_t* bound) const;
    result compress(const uint8_t* input,
                    size_t input_size,
                    size_t* input_consumed,
                    uint8_t* output,
                    size_t output_capacity,
                    size_t* output_written,
                    flush_mode flush);

private:
    deflate::result create_state();

    const deflate::compress_stream_ops* ops_{ nullptr };
    void* state_{ nullptr };
    int level_{ 0 };
};

class OneShotDecompressor
{
public:
    explicit OneShotDecompressor(format stream_format);
    ~OneShotDecompressor();
    OneShotDecompressor(const OneShotDecompressor&) = delete;
    OneShotDecompressor& operator=(const OneShotDecompressor&) = delete;
    OneShotDecompressor(OneShotDecompressor&&) = delete;
    OneShotDecompressor& operator=(OneShotDecompressor&&) = delete;

    result decompress(const uint8_t* input,
                      size_t input_size,
                      uint8_t* output,
                      size_t output_capacity,
                      size_t* input_consumed,
                      size_t* output_written);

private:
    const deflate::decompress_oneshot_ops* ops_{ nullptr };
    void* state_{ nullptr };
};

class StreamDecompressor
{
public:
    StreamDecompressor(format stream_format, uint64_t required_capabilities);
    ~StreamDecompressor();
    StreamDecompressor(const StreamDecompressor&) = delete;
    StreamDecompressor& operator=(const StreamDecompressor&) = delete;
    StreamDecompressor(StreamDecompressor&&) = delete;
    StreamDecompressor& operator=(StreamDecompressor&&) = delete;

    result reset();
    result decompress(const uint8_t* input,
                      size_t input_capacity,
                      size_t* input_consumed,
                      uint8_t* output,
                      size_t output_capacity,
                      size_t* output_written,
                      bool finish);

private:
    deflate::result create_state();

    const deflate::decompress_stream_ops* ops_{ nullptr };
    void* state_{ nullptr };
    format stream_format_{ format::none };
};

uint32_t checksum_crc32(uint32_t crc, const void* data, size_t size);
uint32_t checksum_adler32(uint32_t adler, const void* data, size_t size);
uint32_t checksum_adler32_combine(uint32_t first,
                               uint32_t second,
                               uint64_t second_length);
}  // namespace pibp
