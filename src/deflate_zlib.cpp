#include "deflate_backend.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <new>

#include <zlib.h>

#include "allocator.hpp"
// zlib's 64-bit compatibility header can macro-rename adler32_combine, which
// would also rewrite the generic operation_kind enumerator below.
#ifdef adler32_combine
#undef adler32_combine
#endif

namespace pibp::deflate::providers
{
namespace
{
voidpf
zlib_alloc_cb(voidpf opaque, uInt items, uInt size)
{
    if (items != 0 && static_cast<size_t>(size)
            > static_cast<size_t>(-1) / static_cast<size_t>(items)) {
        return nullptr;
    }
    if (opaque == nullptr) {
        return nullptr;
    }
    const auto* callbacks =
        static_cast<const AllocatorCallbacks*>(opaque);
    return try_alloc_with(*callbacks,
                          static_cast<size_t>(items) * size,
                          alignof(std::max_align_t));
}

void
zlib_free_cb(voidpf opaque, voidpf address)
{
    (void)opaque;
    free_bytes(address);
}

AllocatorCallbacks
capture_allocator() noexcept
{
    return current_allocator();
}

struct ZlibCompressState
{
    z_stream stream{};
    AllocatorCallbacks allocator{};
    bool initialized{ false };
    flush_mode pending_flush{ flush_mode::none };
    bool call_pending{ false };
    bool completed{ false };
    bool poisoned{ false };
};

struct ZlibDecompressState
{
    z_stream stream{};
    AllocatorCallbacks allocator{};
    format stream_format{ format::none };
    bool initialized{ false };
    bool completed{ false };
    bool poisoned{ false };
};

result
map_alloc_result(int code)
{
    if (code == Z_MEM_ERROR) {
        return result::out_of_memory;
    }
    return result::backend_error;
}

result
zlib_compress_create(void** state, int level)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    if (level < 0 || level > 9) {
        return result::unsupported;
    }
    auto* value = allocate_object_nothrow<ZlibCompressState>();
    if (value == nullptr) {
        return result::out_of_memory;
    }
    value->allocator = capture_allocator();
    value->stream.zalloc = zlib_alloc_cb;
    value->stream.zfree = zlib_free_cb;
    value->stream.opaque = &value->allocator;
    const int rc = ::deflateInit2(&value->stream, level, Z_DEFLATED, -15, 8,
                                Z_DEFAULT_STRATEGY);
    if (rc != Z_OK) {
        destroy_object(value);
        return map_alloc_result(rc);
    }
    value->initialized = true;
    *state = value;
    return result::ok;
}

void
zlib_compress_destroy(void* state)
{
    auto* value = static_cast<ZlibCompressState*>(state);
    if (value != nullptr) {
        if (value->initialized) {
            ::deflateEnd(&value->stream);
        }
        destroy_object(value);
    }
}

result
zlib_compress_reset(void* state)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<ZlibCompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    const int rc = ::deflateReset(&value->stream);
    if (rc != Z_OK) {
        return map_alloc_result(rc);
    }
    value->stream.next_in = Z_NULL;
    value->stream.avail_in = 0;
    value->stream.next_out = Z_NULL;
    value->stream.avail_out = 0;
    value->pending_flush = flush_mode::none;
    value->call_pending = false;
    value->completed = false;
    value->poisoned = false;
    return result::ok;
}

result
zlib_compress_bound(const void* state, size_t input_size, size_t* bound)
{
    if (state == nullptr || bound == nullptr) {
        return result::invalid_data;
    }
    const auto* value = static_cast<const ZlibCompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    if (input_size == 0) {
        *bound = static_cast<size_t>(::deflateBound(
            const_cast<z_stream*>(&value->stream), 0));
        return result::ok;
    }
    auto* mutable_stream =
        const_cast<z_stream*>(&value->stream);
    const uLong max_uLong = std::numeric_limits<uLong>::max();
    size_t remaining = input_size;
    size_t total = 0;
    while (remaining != 0) {
        const size_t chunk = std::min<size_t>(remaining, max_uLong);
        const uLong part = ::deflateBound(
            mutable_stream, static_cast<uLong>(chunk));
        if (part > std::numeric_limits<size_t>::max() - total) {
            *bound = 0;
            return result::unsupported;
        }
        total += static_cast<size_t>(part);
        remaining -= chunk;
    }
    *bound = total;
    return result::ok;
}

result
zlib_compress_stream(void* state,
                     const uint8_t* input,
                     size_t input_size,
                     size_t* input_consumed,
                     uint8_t* output,
                     size_t output_capacity,
                     size_t* output_written,
                     flush_mode flush)
{
    if (input_consumed != nullptr) {
        *input_consumed = 0;
    }
    if (output_written != nullptr) {
        *output_written = 0;
    }
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<ZlibCompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    if (value->poisoned || value->completed) {
        return result::backend_error;
    }
    if (input_consumed == nullptr || output_written == nullptr
        || (input_size != 0 && input == nullptr)
        || (output_capacity != 0 && output == nullptr)
        || (flush != flush_mode::none && flush != flush_mode::sync
            && flush != flush_mode::finish)) {
        value->poisoned = true;
        return result::invalid_data;
    }
    if (value->call_pending) {
        if (value->pending_flush != flush) {
            value->poisoned = true;
            return result::backend_error;
        }
    } else {
        value->pending_flush = flush;
    }

    // A pending call left unconsumed bytes inside zlib.  The caller resumes
    // with those bytes at the start of the supplied input, which may live in
    // a different buffer now.
    if (value->stream.avail_in != 0) {
        if (input == nullptr || input_size < value->stream.avail_in) {
            value->poisoned = true;
            return result::invalid_data;
        }
        value->stream.next_in = const_cast<Bytef*>(input);
    }

    const uInt max_uInt = std::numeric_limits<uInt>::max();
    size_t input_offset = 0;
    size_t output_offset = 0;
    const int zflush = flush == flush_mode::none
        ? Z_NO_FLUSH
        : (flush == flush_mode::sync ? Z_SYNC_FLUSH : Z_FINISH);

    for (;;) {
        if (value->stream.avail_in == 0 && input_offset < input_size) {
            const size_t chunk =
                std::min(input_size - input_offset, static_cast<size_t>(max_uInt));
            value->stream.next_in =
                const_cast<Bytef*>(input + input_offset);
            value->stream.avail_in = static_cast<uInt>(chunk);
        }
        const size_t output_remaining = output_capacity - output_offset;
        const size_t output_chunk =
            std::min(output_remaining, static_cast<size_t>(max_uInt));
        uint8_t dummy = 0;
        if (output_chunk != 0) {
            value->stream.next_out = output + output_offset;
            value->stream.avail_out = static_cast<uInt>(output_chunk);
        } else {
            value->stream.next_out = &dummy;
            value->stream.avail_out = 0;
        }
        const uInt before_in = value->stream.avail_in;
        const uInt before_out = value->stream.avail_out;
        const int rc = ::deflate(&value->stream, zflush);
        const size_t consumed_now =
            static_cast<size_t>(before_in - value->stream.avail_in);
        const size_t produced_now =
            static_cast<size_t>(before_out - value->stream.avail_out);
        input_offset += consumed_now;
        output_offset += produced_now;
        *input_consumed = input_offset;
        *output_written = output_offset;

        if (rc == Z_STREAM_ERROR) {
            value->poisoned = true;
            return result::backend_error;
        }
        if (rc == Z_MEM_ERROR) {
            value->poisoned = true;
            return result::out_of_memory;
        }
        if (flush == flush_mode::finish && rc == Z_STREAM_END) {
            value->completed = true;
            value->pending_flush = flush_mode::none;
            value->call_pending = false;
            return result::end_of_stream;
        }
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            value->poisoned = true;
            return result::backend_error;
        }
        if (value->stream.avail_out == 0 && output_offset < output_capacity) {
            continue;
        }

        const bool input_done =
            input_offset == input_size && value->stream.avail_in == 0;
        const bool output_full = output_offset == output_capacity;

        if (flush == flush_mode::finish) {
            if (output_full) {
                value->call_pending = true;
                return result::need_output;
            }
            if (consumed_now == 0 && produced_now == 0) {
                value->poisoned = true;
                return result::backend_error;
            }
            continue;
        }
        if (flush == flush_mode::sync) {
            if (input_done) {
                if (output_full) {
                    value->call_pending = true;
                    return result::need_output;
                }
                value->pending_flush = flush_mode::none;
                value->call_pending = false;
                return result::ok;
            }
            if (output_full) {
                value->call_pending = true;
                return result::need_output;
            }
            if (consumed_now == 0 && produced_now == 0) {
                value->poisoned = true;
                return result::backend_error;
            }
            continue;
        }
        // flush_mode::none
        if (input_done) {
            if (output_full) {
                value->call_pending = true;
                return result::need_output;
            }
            value->pending_flush = flush_mode::none;
            value->call_pending = false;
            return result::ok;
        }
        if (output_full) {
            value->call_pending = true;
            return result::need_output;
        }
        if (consumed_now == 0 && produced_now == 0) {
            value->poisoned = true;
            return result::backend_error;
        }
    }
}

result
zlib_compress_oneshot(void* state,
                      const uint8_t* input,
                      size_t input_size,
                      size_t* input_consumed,
                      uint8_t* output,
                      size_t output_capacity,
                      size_t* output_written,
                      size_t* required)
{
    if (input_consumed != nullptr) {
        *input_consumed = 0;
    }
    if (output_written != nullptr) {
        *output_written = 0;
    }
    if (required != nullptr) {
        *required = 0;
    }
    if (state == nullptr || input_consumed == nullptr
        || output_written == nullptr) {
        return result::invalid_data;
    }
    if ((input_size != 0 && input == nullptr)
        || (output_capacity != 0 && output == nullptr)) {
        return result::invalid_data;
    }
    const result reset = zlib_compress_reset(state);
    if (reset != result::ok) {
        return reset;
    }
    if (input_size > static_cast<size_t>(std::numeric_limits<uLong>::max())) {
        // uLong is 32-bit on some platforms; use the chunked streaming path
        // rather than truncating the size or rejecting a valid buffer.  The
        // bound is the conservative sum of per-chunk bounds.
        if (required != nullptr) {
            const result bounded =
                zlib_compress_bound(state, input_size, required);
            if (bounded != result::ok) {
                *required = 0;
            }
        }
        const result finished = zlib_compress_stream(
            state, input, input_size, input_consumed, output,
            output_capacity, output_written, flush_mode::finish);
        if (finished == result::end_of_stream) {
            return result::ok;
        }
        return finished;
    }
    auto* value = static_cast<ZlibCompressState*>(state);
    const uLong bound =
        ::deflateBound(&value->stream, static_cast<uLong>(input_size));
    if (required != nullptr) {
        *required = static_cast<size_t>(bound);
    }
    if (output_capacity < static_cast<size_t>(bound)) {
        return result::need_output;
    }
    const result finished = zlib_compress_stream(
        state, input, input_size, input_consumed, output, output_capacity,
        output_written, flush_mode::finish);
    if (finished == result::end_of_stream) {
        return result::ok;
    }
    return finished;
}

result
zlib_decompress_create(void** state, format stream_format)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    if (stream_format != format::raw && stream_format != format::zlib) {
        return result::unsupported;
    }
    auto* value = allocate_object_nothrow<ZlibDecompressState>();
    if (value == nullptr) {
        return result::out_of_memory;
    }
    value->allocator = capture_allocator();
    value->stream.zalloc = zlib_alloc_cb;
    value->stream.zfree = zlib_free_cb;
    value->stream.opaque = &value->allocator;
    const int window_bits = stream_format == format::zlib ? 15 : -15;
    const int rc = ::inflateInit2(&value->stream, window_bits);
    if (rc != Z_OK) {
        destroy_object(value);
        return map_alloc_result(rc);
    }
    value->stream_format = stream_format;
    value->initialized = true;
    *state = value;
    return result::ok;
}

void
zlib_decompress_destroy(void* state)
{
    auto* value = static_cast<ZlibDecompressState*>(state);
    if (value != nullptr) {
        if (value->initialized) {
            ::inflateEnd(&value->stream);
        }
        destroy_object(value);
    }
}

result
zlib_decompress_reset(void* state)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<ZlibDecompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    const int rc = ::inflateReset(&value->stream);
    if (rc != Z_OK) {
        return map_alloc_result(rc);
    }
    value->stream.next_in = Z_NULL;
    value->stream.avail_in = 0;
    value->stream.next_out = Z_NULL;
    value->stream.avail_out = 0;
    value->completed = false;
    value->poisoned = false;
    return result::ok;
}

result
zlib_decompress_run(ZlibDecompressState* value,
                    const uint8_t* input,
                    size_t input_capacity,
                    size_t* input_consumed,
                    uint8_t* output,
                    size_t output_capacity,
                    size_t* output_written,
                    bool finish)
{
    if (input_consumed != nullptr) {
        *input_consumed = 0;
    }
    if (output_written != nullptr) {
        *output_written = 0;
    }
    if (value == nullptr) {
        return result::invalid_data;
    }
    if (!value->initialized) {
        return result::invalid_data;
    }
    if (value->poisoned || value->completed) {
        return result::backend_error;
    }
    if (input_consumed == nullptr || output_written == nullptr
        || (input_capacity != 0 && input == nullptr)
        || (output_capacity != 0 && output == nullptr)) {
        value->poisoned = true;
        return result::invalid_data;
    }

    // A pending call left unconsumed bytes inside zlib.  The caller resumes
    // with those bytes at the start of the supplied input, which may live in
    // a different buffer now.
    if (value->stream.avail_in != 0) {
        if (input == nullptr || input_capacity < value->stream.avail_in) {
            value->poisoned = true;
            return result::invalid_data;
        }
        value->stream.next_in = const_cast<Bytef*>(input);
    }

    const uInt max_uInt = std::numeric_limits<uInt>::max();
    size_t input_offset = 0;
    size_t output_offset = 0;
    for (;;) {
        if (value->stream.avail_in == 0 && input_offset < input_capacity) {
            const size_t chunk = std::min(
                input_capacity - input_offset, static_cast<size_t>(max_uInt));
            value->stream.next_in =
                const_cast<Bytef*>(input + input_offset);
            value->stream.avail_in = static_cast<uInt>(chunk);
        } else if (value->stream.avail_in == 0) {
            value->stream.next_in = Z_NULL;
        }

        const size_t output_remaining = output_capacity - output_offset;
        const size_t output_chunk =
            std::min(output_remaining, static_cast<size_t>(max_uInt));
        uint8_t dummy = 0;
        if (output_chunk != 0) {
            value->stream.next_out = output + output_offset;
            value->stream.avail_out = static_cast<uInt>(output_chunk);
        } else {
            value->stream.next_out = &dummy;
            value->stream.avail_out = 0;
        }

        const uInt before_in = value->stream.avail_in;
        const uInt before_out = value->stream.avail_out;
        const int rc = ::inflate(&value->stream,
                               finish ? Z_FINISH : Z_NO_FLUSH);
        const size_t consumed_now =
            static_cast<size_t>(before_in - value->stream.avail_in);
        const size_t produced_now =
            static_cast<size_t>(before_out - value->stream.avail_out);
        input_offset += consumed_now;
        output_offset += produced_now;
        *input_consumed = input_offset;
        *output_written = output_offset;

        if (rc == Z_STREAM_END) {
            value->completed = true;
            return result::end_of_stream;
        }
        if (rc == Z_DATA_ERROR || rc == Z_NEED_DICT) {
            value->poisoned = true;
            return result::invalid_data;
        }
        if (rc == Z_MEM_ERROR) {
            value->poisoned = true;
            return result::out_of_memory;
        }
        if (rc == Z_STREAM_ERROR) {
            value->poisoned = true;
            return result::backend_error;
        }
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            value->poisoned = true;
            return result::backend_error;
        }
        if (value->stream.avail_out == 0 && output_offset < output_capacity) {
            continue;
        }

        const bool output_full = output_offset == output_capacity;
        const bool input_done =
            input_offset == input_capacity && value->stream.avail_in == 0;
        if (output_full) {
            return result::need_output;
        }
        if (finish && input_done) {
            if (consumed_now != 0 || produced_now != 0) {
                continue;
            }
            value->poisoned = true;
            return result::incomplete;
        }
        if (!finish && input_done) {
            return result::need_input;
        }
        if (consumed_now == 0 && produced_now == 0) {
            value->poisoned = true;
            return result::invalid_data;
        }
    }
}

result
zlib_decompress_oneshot(void* state,
                        const uint8_t* input,
                        size_t input_size,
                        uint8_t* output,
                        size_t output_capacity,
                        size_t* input_consumed,
                        size_t* output_written)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    const result reset = zlib_decompress_reset(state);
    if (reset != result::ok) {
        return reset;
    }
    auto* value = static_cast<ZlibDecompressState*>(state);
    const result finish = zlib_decompress_run(
        value, input, input_size, input_consumed, output, output_capacity,
        output_written, true);
    if (finish == result::end_of_stream) {
        return result::ok;
    }
    return finish;
}

result
zlib_decompress_stream(void* state,
                       const uint8_t* input,
                       size_t input_capacity,
                       size_t* input_consumed,
                       uint8_t* output,
                       size_t output_capacity,
                       size_t* output_written,
                       bool finish)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<ZlibDecompressState*>(state);
    return zlib_decompress_run(value, input, input_capacity, input_consumed,
                               output, output_capacity, output_written,
                               finish);
}

uint32_t
zlib_crc32_update(uint32_t crc, const void* data, size_t size)
{
    if (size == 0 || data == nullptr) {
        return crc;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    const uInt max_uInt = std::numeric_limits<uInt>::max();
    while (size != 0) {
        const size_t chunk =
            std::min(size, static_cast<size_t>(max_uInt));
        crc = static_cast<uint32_t>(::crc32(crc, bytes, static_cast<uInt>(chunk)));
        bytes += chunk;
        size -= chunk;
    }
    return crc;
}

uint32_t
zlib_adler32_update(uint32_t adler, const void* data, size_t size)
{
    if (adler == 0) {
        adler = 1;
    }
    if (size == 0 || data == nullptr) {
        return adler;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    const uInt max_uInt = std::numeric_limits<uInt>::max();
    while (size != 0) {
        const size_t chunk =
            std::min(size, static_cast<size_t>(max_uInt));
        adler = static_cast<uint32_t>(
            ::adler32(adler, bytes, static_cast<uInt>(chunk)));
        bytes += chunk;
        size -= chunk;
    }
    return adler;
}

result
zlib_adler32_combine(uint32_t first,
                     uint32_t second,
                     uint64_t second_length,
                     uint32_t* out)
{
    if (out == nullptr) {
        return result::invalid_data;
    }
    if (second_length
        <= static_cast<uint64_t>(std::numeric_limits<z_off_t>::max())) {
#ifdef Z_WANT64
        const unsigned long combined = ::adler32_combine64(
            static_cast<uLong>(first), static_cast<uLong>(second),
            static_cast<z_off_t>(second_length));
#else
        const unsigned long combined = ::adler32_combine(
            static_cast<uLong>(first), static_cast<uLong>(second),
            static_cast<z_off_t>(second_length));
#endif
        *out = static_cast<uint32_t>(combined);
        return result::ok;
    }
    // Lengths outside z_off_t use the same range-reduced combine formula.
    constexpr uint32_t kBase = 65521U;
    const uint32_t rem = static_cast<uint32_t>(second_length % kBase);
    uint64_t sum1 = first & 0xFFFFU;
    uint64_t sum2 = static_cast<uint64_t>(rem) * sum1;
    sum2 %= kBase;
    sum1 += (second & 0xFFFFU) + kBase - 1U;
    sum2 += ((first >> 16U) & 0xFFFFU)
        + ((second >> 16U) & 0xFFFFU) + kBase - rem;
    if (sum1 >= kBase) {
        sum1 -= kBase;
    }
    if (sum1 >= kBase) {
        sum1 -= kBase;
    }
    if (sum2 >= (static_cast<uint64_t>(kBase) << 1U)) {
        sum2 -= static_cast<uint64_t>(kBase) << 1U;
    }
    if (sum2 >= kBase) {
        sum2 -= kBase;
    }
    *out = static_cast<uint32_t>(sum1) | static_cast<uint32_t>(sum2 << 16U);
    return result::ok;
}

result
zlib_init_once()
{
    z_stream stream{};
    const int init = ::deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                                  -15, 8, Z_DEFAULT_STRATEGY);
    if (init != Z_OK) {
        return map_alloc_result(init);
    }
    ::deflateEnd(&stream);

    z_stream inflate_stream{};
    const int inflate_init = ::inflateInit2(&inflate_stream, 15);
    if (inflate_init != Z_OK) {
        return map_alloc_result(inflate_init);
    }
    ::inflateEnd(&inflate_stream);
    return result::ok;
}

const compress_oneshot_ops kCompressOneshotOps{
    zlib_compress_create,
    zlib_compress_destroy,
    zlib_compress_oneshot
};

const compress_stream_ops kCompressStreamOps{
    zlib_compress_create,
    zlib_compress_destroy,
    zlib_compress_reset,
    zlib_compress_bound,
    zlib_compress_stream
};

const decompress_oneshot_ops kDecompressOneshotOps{
    zlib_decompress_create,
    zlib_decompress_destroy,
    zlib_decompress_oneshot
};

const decompress_stream_ops kDecompressStreamOps{
    zlib_decompress_create,
    zlib_decompress_destroy,
    zlib_decompress_reset,
    zlib_decompress_stream
};

const crc32_ops kCrc32Ops{ zlib_crc32_update };
const adler32_ops kAdler32Ops{ zlib_adler32_update };
const adler32_combine_ops kAdler32CombineOps{ zlib_adler32_combine };

const operation_descriptor kZlibOperations[] = {
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::compress_oneshot,
      format::raw,
      0,
      0,
      9,
      &kCompressOneshotOps },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::compress_stream,
      format::raw,
      cap_stream_none_flush | cap_stream_sync_flush | cap_stream_finish
          | cap_stream_reset | cap_stream_bound,
      0,
      9,
      &kCompressStreamOps },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::decompress_oneshot,
      format::raw,
      0,
      0,
      0,
      &kDecompressOneshotOps },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::decompress_oneshot,
      format::zlib,
      0,
      0,
      0,
      &kDecompressOneshotOps },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::decompress_stream,
      format::raw,
      cap_stream_finish | cap_stream_reset,
      0,
      0,
      &kDecompressStreamOps },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::decompress_stream,
      format::zlib,
      cap_stream_finish | cap_stream_reset,
      0,
      0,
      &kDecompressStreamOps },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::crc32_update,
      format::none,
      cap_checksum_thread_safe,
      0,
      0,
      &kCrc32Ops },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::adler32_update,
      format::none,
      cap_checksum_thread_safe,
      0,
      0,
      &kAdler32Ops },
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::adler32_combine,
      format::none,
      cap_checksum_thread_safe,
      0,
      0,
      &kAdler32CombineOps },
};
}  // namespace

extern const provider_descriptor zlib{
    { backend_abi_version, sizeof(provider_descriptor) },
    "zlib",
    kZlibOperations,
    sizeof(kZlibOperations) / sizeof(kZlibOperations[0]),
    zlib_init_once,
    2
};
}  // namespace pibp::deflate::providers
