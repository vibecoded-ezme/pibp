#include "deflate_ops.hpp"
#include "internal_error.hpp"

#include <atomic>
#include <new>
#include <stdexcept>

namespace pibp
{
const deflate::operation_descriptor*
require_operation(deflate::operation_kind kind,
                  deflate::format stream_format,
                  uint64_t required_capabilities,
                  int level,
                  const char* error_message)
{
    deflate::selection_request request;
    request.kind = kind;
    request.stream_format = stream_format;
    request.required_capabilities = required_capabilities;
    request.level = level;
    const deflate::operation_descriptor* operation = nullptr;
    const result selected = deflate::select_operation(request, &operation);
    if (selected != result::ok || operation == nullptr) {
        pibp::raise(PIBP_UNSUPPORTED_FEATURE, 
            error_message != nullptr ? error_message
                                     : "required DEFLATE operation is unavailable");
    }
    return operation;
}

OneShotCompressor::OneShotCompressor(int level,
                                     uint64_t required_capabilities)
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::compress_oneshot, format::raw,
        required_capabilities, level,
        "one-shot compression is not supported by the available DEFLATE backend");
    ops_ = static_cast<const deflate::compress_oneshot_ops*>(operation->ops);
    const result created = ops_->create(&state_, level);
    if (created == result::out_of_memory) {
        pibp::raise(PIBP_OUT_OF_MEMORY, "cannot initialize compression backend");
    }
    if (created != result::ok || state_ == nullptr) {
        pibp::raise(PIBP_ERROR, "cannot initialize compression backend");
    }
}

OneShotCompressor::~OneShotCompressor()
{
    if (ops_ != nullptr && ops_->destroy != nullptr && state_ != nullptr) {
        ops_->destroy(state_);
    }
}

result
OneShotCompressor::compress(const uint8_t* input,
                            size_t input_size,
                            size_t* input_consumed,
                            uint8_t* output,
                            size_t output_capacity,
                            size_t* output_written,
                            size_t* required)
{
    return ops_->compress(state_, input, input_size, input_consumed, output,
                          output_capacity, output_written, required);
}

StreamCompressor::StreamCompressor(int level,
                                   uint64_t required_capabilities)
    : level_(level)
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::compress_stream, format::raw,
        required_capabilities, level,
        "streaming compression is not supported by the available DEFLATE backend");
    ops_ = static_cast<const deflate::compress_stream_ops*>(operation->ops);
    const result created = create_state();
    if (created == result::out_of_memory) {
        pibp::raise(PIBP_OUT_OF_MEMORY, "cannot initialize compression backend");
    }
    if (created != result::ok) {
        pibp::raise(PIBP_ERROR, "cannot initialize compression backend");
    }
}

deflate::result
StreamCompressor::create_state()
{
    void* fresh = nullptr;
    const result created = ops_->create(&fresh, level_);
    if (created != result::ok) {
        return created;
    }
    if (fresh == nullptr) {
        return result::backend_error;
    }
    state_ = fresh;
    return result::ok;
}

StreamCompressor::~StreamCompressor()
{
    if (ops_ != nullptr && ops_->destroy != nullptr && state_ != nullptr) {
        ops_->destroy(state_);
    }
}

result
StreamCompressor::reset()
{
    if (ops_->reset != nullptr) {
        return ops_->reset(state_);
    }
    if (ops_->destroy != nullptr && state_ != nullptr) {
        ops_->destroy(state_);
        state_ = nullptr;
    }
    const result created = create_state();
    if (created != result::ok) {
        return created == result::out_of_memory ? result::out_of_memory
                                                 : result::backend_error;
    }
    return result::ok;
}

result
StreamCompressor::bound(size_t input_size, size_t* bound) const
{
    if (ops_->bound == nullptr) {
        return result::unsupported;
    }
    return ops_->bound(state_, input_size, bound);
}

result
StreamCompressor::compress(const uint8_t* input,
                           size_t input_size,
                           size_t* input_consumed,
                           uint8_t* output,
                           size_t output_capacity,
                           size_t* output_written,
                           flush_mode flush)
{
    return ops_->compress(state_, input, input_size, input_consumed, output,
                          output_capacity, output_written, flush);
}

OneShotDecompressor::OneShotDecompressor(format stream_format)
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::decompress_oneshot, stream_format, 0, 0,
        stream_format == format::zlib
            ? "zlib decompression is not supported by the available DEFLATE backend"
            : "raw decompression is not supported by the available DEFLATE backend");
    ops_ = static_cast<const deflate::decompress_oneshot_ops*>(operation->ops);
    const result created = ops_->create(&state_, stream_format);
    if (created == result::out_of_memory) {
        pibp::raise(PIBP_OUT_OF_MEMORY, "cannot initialize decompression backend");
    }
    if (created != result::ok || state_ == nullptr) {
        pibp::raise(PIBP_ERROR, "cannot initialize decompression backend");
    }
}

OneShotDecompressor::~OneShotDecompressor()
{
    if (ops_ != nullptr && ops_->destroy != nullptr && state_ != nullptr) {
        ops_->destroy(state_);
    }
}

result
OneShotDecompressor::decompress(const uint8_t* input,
                                size_t input_size,
                                uint8_t* output,
                                size_t output_capacity,
                                size_t* input_consumed,
                                size_t* output_written)
{
    return ops_->decompress(state_, input, input_size, output, output_capacity,
                            input_consumed, output_written);
}

StreamDecompressor::StreamDecompressor(format stream_format,
                                       uint64_t required_capabilities)
    : stream_format_(stream_format)
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::decompress_stream, stream_format,
        required_capabilities, 0,
        stream_format == format::zlib
            ? "streaming zlib decompression is not supported by the available DEFLATE backend"
            : "streaming raw decompression is not supported by the available DEFLATE backend");
    ops_ = static_cast<const deflate::decompress_stream_ops*>(operation->ops);
    const result created = create_state();
    if (created == result::out_of_memory) {
        pibp::raise(PIBP_OUT_OF_MEMORY, "cannot initialize decompression backend");
    }
    if (created != result::ok) {
        pibp::raise(PIBP_ERROR, "cannot initialize decompression backend");
    }
}

deflate::result
StreamDecompressor::create_state()
{
    void* fresh = nullptr;
    const result created = ops_->create(&fresh, stream_format_);
    if (created != result::ok) {
        return created;
    }
    if (fresh == nullptr) {
        return result::backend_error;
    }
    state_ = fresh;
    return result::ok;
}

StreamDecompressor::~StreamDecompressor()
{
    if (ops_ != nullptr && ops_->destroy != nullptr && state_ != nullptr) {
        ops_->destroy(state_);
    }
}

result
StreamDecompressor::reset()
{
    if (ops_->reset != nullptr) {
        return ops_->reset(state_);
    }
    if (ops_->destroy != nullptr && state_ != nullptr) {
        ops_->destroy(state_);
        state_ = nullptr;
    }
    const result created = create_state();
    if (created != result::ok) {
        return created == result::out_of_memory ? result::out_of_memory
                                                 : result::backend_error;
    }
    return result::ok;
}

result
StreamDecompressor::decompress(const uint8_t* input,
                               size_t input_capacity,
                               size_t* input_consumed,
                               uint8_t* output,
                               size_t output_capacity,
                               size_t* output_written,
                               bool finish)
{
    return ops_->decompress(state_, input, input_capacity, input_consumed,
                            output, output_capacity, output_written, finish);
}

namespace
{
const deflate::crc32_ops*
select_crc32_ops()
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::crc32_update, format::none,
        deflate::cap_checksum_thread_safe, 0,
        "CRC-32 checksum is not available");
    return static_cast<const deflate::crc32_ops*>(operation->ops);
}

const deflate::adler32_ops*
select_adler32_ops()
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::adler32_update, format::none,
        deflate::cap_checksum_thread_safe, 0,
        "Adler-32 checksum is not available");
    return static_cast<const deflate::adler32_ops*>(operation->ops);
}

const deflate::adler32_combine_ops*
select_adler32_combine_ops()
{
    const deflate::operation_descriptor* operation = require_operation(
        deflate::operation_kind::adler32_combine, format::none,
        deflate::cap_checksum_thread_safe, 0,
        "Adler-32 combine operation is not available");
    return static_cast<const deflate::adler32_combine_ops*>(operation->ops);
}
}  // namespace

uint32_t
checksum_crc32(uint32_t crc, const void* data, size_t size)
{
    static std::atomic<const deflate::crc32_ops*> cached{ nullptr };
    static std::atomic<uint64_t> cached_version{ 0 };
    const uint64_t version = deflate::registry_version();
    const deflate::crc32_ops* ops =
        cached.load(std::memory_order_acquire);
    if (ops == nullptr
        || cached_version.load(std::memory_order_acquire) != version) {
        ops = select_crc32_ops();
        cached.store(ops, std::memory_order_release);
        cached_version.store(version, std::memory_order_release);
    }
    return ops->update(crc, data, size);
}

uint32_t
checksum_adler32(uint32_t adler, const void* data, size_t size)
{
    static std::atomic<const deflate::adler32_ops*> cached{ nullptr };
    static std::atomic<uint64_t> cached_version{ 0 };
    const uint64_t version = deflate::registry_version();
    const deflate::adler32_ops* ops =
        cached.load(std::memory_order_acquire);
    if (ops == nullptr
        || cached_version.load(std::memory_order_acquire) != version) {
        ops = select_adler32_ops();
        cached.store(ops, std::memory_order_release);
        cached_version.store(version, std::memory_order_release);
    }
    return ops->update(adler, data, size);
}

uint32_t
checksum_adler32_combine(uint32_t first,
                      uint32_t second,
                      uint64_t second_length)
{
    static std::atomic<const deflate::adler32_combine_ops*> cached{ nullptr };
    static std::atomic<uint64_t> cached_version{ 0 };
    const uint64_t version = deflate::registry_version();
    const deflate::adler32_combine_ops* ops =
        cached.load(std::memory_order_acquire);
    if (ops == nullptr
        || cached_version.load(std::memory_order_acquire) != version) {
        ops = select_adler32_combine_ops();
        cached.store(ops, std::memory_order_release);
        cached_version.store(version, std::memory_order_release);
    }
    uint32_t combined = 0;
    if (ops->combine(first, second, second_length, &combined) != result::ok) {
        pibp::raise(PIBP_ERROR, "Adler-32 combine failed");
    }
    return combined;
}
}  // namespace pibp
