#include "deflate_backend.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

#include <isa-l/crc.h>
#include <isa-l/igzip_lib.h>

#include "allocator.hpp"
namespace pibp::deflate::providers
{
namespace
{
constexpr size_t kMaxIsalChunk = std::numeric_limits<uint32_t>::max();

// Map the public 0..9 level range onto ISA-L's 0..3 levels.  This mirrors
// ISA-L's own zlib shim so level 6 (the pibp default) selects ISA-L level 2
// and levels 7..9 select its maximum level.
int
map_level(int level)
{
    if (level <= 0) {
        return 0;
    }
    if (level <= 2) {
        return 1;
    }
    if (level <= 6) {
        return 2;
    }
    return 3;
}

size_t
level_buffer_size(int level)
{
    switch (level) {
    case 1:
        return ISAL_DEF_LVL1_DEFAULT;
    case 2:
        return ISAL_DEF_LVL2_DEFAULT;
    case 3:
        return ISAL_DEF_LVL3_DEFAULT;
    default:
        return 0;
    }
}

bool
isal_bound(size_t input_size, size_t* bound)
{
    const size_t extra = input_size / 8U + 128U;
    if (input_size > std::numeric_limits<size_t>::max() - extra) {
        if (bound != nullptr) {
            *bound = 0;
        }
        return false;
    }
    if (bound != nullptr) {
        *bound = input_size + extra;
    }
    return true;
}

struct IsalCompressState
{
    isal_zstream stream{};
    pibp::UniqueArray<uint8_t> level_buf;
    size_t level_buf_size{ 0 };
    int level{ 0 };
    flush_mode pending_flush{ flush_mode::none };
    bool initialized{ false };
    bool call_pending{ false };
    bool completed{ false };
    bool poisoned{ false };
};

struct IsalDecompressState
{
    inflate_state stream{};
    format stream_format{ format::none };
    bool initialized{ false };
    bool completed{ false };
    bool poisoned{ false };
};

result
isal_compress_create(void** state, int level)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    if (level < 0 || level > 9) {
        return result::unsupported;
    }
    auto* value = allocate_object_nothrow<IsalCompressState>();
    if (value == nullptr) {
        return result::out_of_memory;
    }
    value->level = map_level(level);
    value->level_buf_size = level_buffer_size(value->level);
    if (value->level_buf_size != 0) {
        try {
            value->level_buf =
                pibp::make_array_unique<uint8_t>(value->level_buf_size);
        } catch (const std::bad_alloc&) {
            destroy_object(value);
            return result::out_of_memory;
        }
        if (value->level_buf == nullptr) {
            destroy_object(value);
            return result::out_of_memory;
        }
    }
    isal_deflate_init(&value->stream);
    value->stream.level = static_cast<uint32_t>(value->level);
    value->stream.level_buf = value->level_buf.get();
    value->stream.level_buf_size =
        static_cast<uint32_t>(value->level_buf_size);
    value->stream.gzip_flag = IGZIP_DEFLATE;
    value->initialized = true;
    *state = value;
    return result::ok;
}

void
isal_compress_destroy(void* state)
{
    destroy_object(static_cast<IsalCompressState*>(state));
}

void
apply_isal_compress_defaults(IsalCompressState* value)
{
    value->stream.level = static_cast<uint32_t>(value->level);
    value->stream.level_buf = value->level_buf.get();
    value->stream.level_buf_size =
        static_cast<uint32_t>(value->level_buf_size);
    value->stream.hist_bits = 0;
    value->stream.gzip_flag = IGZIP_DEFLATE;
}

result
isal_compress_reset(void* state)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<IsalCompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    isal_deflate_reset(&value->stream);
    apply_isal_compress_defaults(value);
    value->stream.next_in = nullptr;
    value->stream.avail_in = 0;
    value->stream.next_out = nullptr;
    value->stream.avail_out = 0;
    value->stream.flush = NO_FLUSH;
    value->stream.end_of_stream = 0;
    value->pending_flush = flush_mode::none;
    value->call_pending = false;
    value->completed = false;
    value->poisoned = false;
    return result::ok;
}

result
isal_compress_bound(const void* state, size_t input_size, size_t* bound)
{
    if (state == nullptr || bound == nullptr) {
        return result::invalid_data;
    }
    const auto* value = static_cast<const IsalCompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    return isal_bound(input_size, bound) ? result::ok
                                         : result::unsupported;
}

result
isal_compress_oneshot(void* state,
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
    if (input_size != 0 && input == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<IsalCompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    if (input_size > kMaxIsalChunk) {
        return result::unsupported;
    }
    size_t bound = 0;
    if (!isal_bound(input_size, &bound) || bound > kMaxIsalChunk) {
        return result::unsupported;
    }
    if (required != nullptr) {
        *required = bound;
    }
    if (output_capacity < bound || (output == nullptr && bound != 0)) {
        return result::need_output;
    }

    isal_deflate_stateless_init(&value->stream);
    apply_isal_compress_defaults(value);
    value->stream.end_of_stream = 1;
    value->stream.flush = NO_FLUSH;

    uint8_t dummy_input = 0;
    uint8_t dummy_output = 0;
    value->stream.next_in = input_size != 0
        ? const_cast<uint8_t*>(input) : &dummy_input;
    value->stream.avail_in = static_cast<uint32_t>(input_size);
    const size_t output_chunk =
        std::min(output_capacity, kMaxIsalChunk);
    value->stream.next_out =
        output_chunk != 0 ? output : &dummy_output;
    value->stream.avail_out = static_cast<uint32_t>(output_chunk);

    const int rc = isal_deflate_stateless(&value->stream);
    if (rc == COMP_OK) {
        *input_consumed =
            input_size - static_cast<size_t>(value->stream.avail_in);
        *output_written =
            output_chunk - static_cast<size_t>(value->stream.avail_out);
        return result::ok;
    }
    if (rc == STATELESS_OVERFLOW) {
        return result::need_output;
    }
    return result::backend_error;
}

result
isal_compress_stream(void* state,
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
    auto* value = static_cast<IsalCompressState*>(state);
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

    uint8_t dummy_input = 0;
    uint8_t dummy_output = 0;
    size_t input_offset = 0;
    size_t output_offset = 0;
    for (;;) {
        const size_t remaining_input = input_size - input_offset;
        const size_t input_chunk = std::min(remaining_input, kMaxIsalChunk);
        const size_t remaining_output = output_capacity - output_offset;
        const size_t output_chunk =
            std::min(remaining_output, kMaxIsalChunk);
        const bool last_input = input_offset + input_chunk == input_size;

        value->stream.next_in = input_chunk != 0
            ? const_cast<uint8_t*>(input + input_offset)
            : &dummy_input;
        value->stream.avail_in = static_cast<uint32_t>(input_chunk);
        value->stream.next_out =
            output_chunk != 0 ? output + output_offset : &dummy_output;
        value->stream.avail_out = static_cast<uint32_t>(output_chunk);
        value->stream.end_of_stream =
            flush == flush_mode::finish && last_input ? 1U : 0U;
        if (flush == flush_mode::sync && last_input) {
            value->stream.flush = SYNC_FLUSH;
        } else {
            value->stream.flush = NO_FLUSH;
        }

        const int rc = isal_deflate(&value->stream);
        if (rc != COMP_OK) {
            value->poisoned = true;
            return result::backend_error;
        }
        const size_t consumed_now =
            input_chunk - static_cast<size_t>(value->stream.avail_in);
        const size_t written_now =
            output_chunk - static_cast<size_t>(value->stream.avail_out);
        input_offset += consumed_now;
        output_offset += written_now;
        *input_consumed = input_offset;
        *output_written = output_offset;

        const bool tmp_pending =
            value->stream.internal_state.state >= ZSTATE_TMP_OFFSET;
        const isal_zstate_state base_state = tmp_pending
            ? static_cast<isal_zstate_state>(
                  value->stream.internal_state.state - ZSTATE_TMP_OFFSET)
            : value->stream.internal_state.state;
        const bool output_full = output_offset == output_capacity;
        const bool input_done = input_offset == input_size;

        if (flush == flush_mode::none) {
            if (input_done && !tmp_pending && !output_full) {
                value->call_pending = false;
                value->pending_flush = flush_mode::none;
                return result::ok;
            }
            if (output_full || tmp_pending) {
                value->call_pending = true;
                return result::need_output;
            }
            if (consumed_now == 0 && written_now == 0) {
                value->poisoned = true;
                return result::backend_error;
            }
            continue;
        }

        if (flush == flush_mode::sync) {
            if (input_done && !tmp_pending && base_state == ZSTATE_NEW_HDR) {
                value->call_pending = false;
                value->pending_flush = flush_mode::none;
                return result::ok;
            }
            if (output_full || tmp_pending) {
                value->call_pending = true;
                return result::need_output;
            }
            if (consumed_now == 0 && written_now == 0) {
                value->poisoned = true;
                return result::backend_error;
            }
            continue;
        }

        if (input_done && !tmp_pending && base_state == ZSTATE_END) {
            value->call_pending = false;
            value->pending_flush = flush_mode::none;
            value->completed = true;
            return result::end_of_stream;
        }
        if (output_full || tmp_pending) {
            value->call_pending = true;
            return result::need_output;
        }
        if (consumed_now == 0 && written_now == 0) {
            value->poisoned = true;
            return result::backend_error;
        }
    }
}

result
isal_decompress_create(void** state, format stream_format)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    if (stream_format != format::raw && stream_format != format::zlib) {
        return result::unsupported;
    }
    auto* value = allocate_object_nothrow<IsalDecompressState>();
    if (value == nullptr) {
        return result::out_of_memory;
    }
    isal_inflate_init(&value->stream);
    value->stream.crc_flag =
        stream_format == format::zlib ? IGZIP_ZLIB : ISAL_DEFLATE;
    value->stream_format = stream_format;
    value->initialized = true;
    *state = value;
    return result::ok;
}

void
isal_decompress_destroy(void* state)
{
    destroy_object(static_cast<IsalDecompressState*>(state));
}

result
isal_decompress_reset(void* state)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<IsalDecompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    isal_inflate_reset(&value->stream);
    value->stream.crc_flag =
        value->stream_format == format::zlib ? IGZIP_ZLIB : ISAL_DEFLATE;
    value->stream.hist_bits = 0;
    value->stream.next_in = nullptr;
    value->stream.avail_in = 0;
    value->stream.next_out = nullptr;
    value->stream.avail_out = 0;
    value->completed = false;
    value->poisoned = false;
    return result::ok;
}

result
map_decompress_error(int rc)
{
    switch (rc) {
    case ISAL_NEED_DICT:
    case ISAL_INVALID_BLOCK:
    case ISAL_INVALID_SYMBOL:
    case ISAL_INVALID_LOOKBACK:
    case ISAL_INVALID_WRAPPER:
    case ISAL_UNSUPPORTED_METHOD:
    case ISAL_INCORRECT_CHECKSUM:
        return result::invalid_data;
    default:
        return result::backend_error;
    }
}

result
isal_decompress_oneshot(void* state,
                        const uint8_t* input,
                        size_t input_size,
                        uint8_t* output,
                        size_t output_capacity,
                        size_t* input_consumed,
                        size_t* output_written)
{
    if (input_consumed != nullptr) {
        *input_consumed = 0;
    }
    if (output_written != nullptr) {
        *output_written = 0;
    }
    if (state == nullptr || input_consumed == nullptr
        || output_written == nullptr) {
        return result::invalid_data;
    }
    if ((input_size != 0 && input == nullptr)
        || (output_capacity != 0 && output == nullptr)) {
        return result::invalid_data;
    }
    auto* value = static_cast<IsalDecompressState*>(state);
    if (!value->initialized) {
        return result::invalid_data;
    }
    if (input_size > kMaxIsalChunk || output_capacity > kMaxIsalChunk) {
        return result::unsupported;
    }

    isal_inflate_init(&value->stream);
    value->stream.crc_flag =
        value->stream_format == format::zlib ? IGZIP_ZLIB : ISAL_DEFLATE;

    uint8_t dummy_input = 0;
    uint8_t dummy_output = 0;
    const size_t output_chunk = output_capacity;
    value->stream.next_in = input_size != 0
        ? const_cast<uint8_t*>(input) : &dummy_input;
    value->stream.avail_in = static_cast<uint32_t>(input_size);
    value->stream.next_out =
        output_chunk != 0 ? output : &dummy_output;
    value->stream.avail_out = static_cast<uint32_t>(output_chunk);

    const int rc = isal_inflate_stateless(&value->stream);
    if (rc == ISAL_DECOMP_OK) {
        *input_consumed =
            input_size - static_cast<size_t>(value->stream.avail_in);
        *output_written =
            output_chunk - static_cast<size_t>(value->stream.avail_out);
        return result::ok;
    }
    if (rc == ISAL_OUT_OVERFLOW) {
        return result::need_output;
    }
    if (rc == ISAL_END_INPUT) {
        return result::incomplete;
    }
    return map_decompress_error(rc);
}

result
isal_decompress_stream(void* state,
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
    if (state == nullptr) {
        return result::invalid_data;
    }
    auto* value = static_cast<IsalDecompressState*>(state);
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

    uint8_t dummy_input = 0;
    uint8_t dummy_output = 0;
    size_t input_offset = 0;
    size_t output_offset = 0;
    for (;;) {
        const size_t remaining_input = input_capacity - input_offset;
        const size_t input_chunk =
            std::min(remaining_input, kMaxIsalChunk);
        const size_t remaining_output = output_capacity - output_offset;
        const size_t output_chunk =
            std::min(remaining_output, kMaxIsalChunk);

        value->stream.next_in = input_chunk != 0
            ? const_cast<uint8_t*>(input + input_offset)
            : &dummy_input;
        value->stream.avail_in = static_cast<uint32_t>(input_chunk);
        value->stream.next_out =
            output_chunk != 0 ? output + output_offset : &dummy_output;
        value->stream.avail_out = static_cast<uint32_t>(output_chunk);

        const int rc = isal_inflate(&value->stream);
        if (rc < 0 || (rc != ISAL_DECOMP_OK && rc != ISAL_END_INPUT
                       && rc != ISAL_OUT_OVERFLOW)) {
            value->poisoned = true;
            return map_decompress_error(rc);
        }
        const size_t consumed_now =
            input_chunk - static_cast<size_t>(value->stream.avail_in);
        const size_t written_now =
            output_chunk - static_cast<size_t>(value->stream.avail_out);
        input_offset += consumed_now;
        output_offset += written_now;
        *input_consumed = input_offset;
        *output_written = output_offset;

        if (value->stream.block_state == ISAL_BLOCK_FINISH) {
            value->completed = true;
            return result::end_of_stream;
        }

        const bool output_full = output_offset == output_capacity;
        const bool input_done = input_offset == input_capacity
            && value->stream.avail_in == 0;
        if (output_full) {
            return result::need_output;
        }
        if (!finish && input_done) {
            return result::need_input;
        }
        if (finish && input_done) {
            if (consumed_now == 0 && written_now == 0) {
                value->poisoned = true;
                return result::incomplete;
            }
            continue;
        }
        if (consumed_now == 0 && written_now == 0) {
            value->poisoned = true;
            return result::backend_error;
        }
    }
}

uint32_t
isal_crc32_update(uint32_t crc, const void* data, size_t size)
{
    if (size == 0 || data == nullptr) {
        return crc;
    }
    return crc32_gzip_refl(
        crc, static_cast<const unsigned char*>(data),
        static_cast<uint64_t>(size));
}

uint32_t
isal_adler32_update(uint32_t adler, const void* data, size_t size)
{
    if (adler == 0) {
        adler = 1;
    }
    if (size == 0 || data == nullptr) {
        return adler;
    }
    return isal_adler32(
        adler, static_cast<const unsigned char*>(data),
        static_cast<uint64_t>(size));
}

result
isal_init_once()
{
    static const uint8_t known[] = {
        '1', '2', '3', '4', '5', '6', '7', '8', '9'
    };
    if (isal_adler32(1, known, sizeof(known)) != 0x091E01DEU
        || crc32_gzip_refl(0, known, sizeof(known)) != 0xCBF43926U) {
        return result::backend_error;
    }

    std::array<uint8_t, 4096> sample{};
    for (size_t i = 0; i < sample.size(); ++i) {
        sample[i] = static_cast<uint8_t>((i * 31U + (i >> 3U)) & 0xFFU);
    }
    const uint32_t sample_adler =
        isal_adler32(1, sample.data(), sample.size());

    // Run every ISA-L compression level and both decoder formats once on the
    // calling thread so ISA-L's multibinary dispatch tables are resolved
    // before worker threads start.  The sample is larger than the look-ahead
    // window so the lazy-map and long-match paths are exercised too.
    static const int levels[] = { 0, 1, 3, 7 };
    for (int level : levels) {
        void* compressor = nullptr;
        if (isal_compress_create(&compressor, level) != result::ok) {
            return result::out_of_memory;
        }
        std::array<uint8_t, 5120> compressed{};
        size_t consumed = 0;
        size_t written = 0;
        const result compress_status = isal_compress_oneshot(
            compressor, sample.data(), sample.size(), &consumed,
            compressed.data(), compressed.size(), &written, nullptr);
        isal_compress_destroy(compressor);
        if (compress_status != result::ok
            || consumed != sample.size() || written == 0
            || written + 6 > 5120) {
            return result::backend_error;
        }

        std::array<uint8_t, 5120> wrapped{};
        wrapped[0] = 0x78;
        wrapped[1] = 0x01;
        for (size_t i = 0; i < written; ++i) {
            wrapped[2 + i] = compressed[i];
        }
        wrapped[2 + written] = static_cast<uint8_t>(sample_adler >> 24U);
        wrapped[3 + written] = static_cast<uint8_t>(sample_adler >> 16U);
        wrapped[4 + written] = static_cast<uint8_t>(sample_adler >> 8U);
        wrapped[5 + written] = static_cast<uint8_t>(sample_adler);
        const size_t wrapped_size = written + 6;

        for (format stream_format : { format::raw, format::zlib }) {
            void* decompressor = nullptr;
            if (isal_decompress_create(&decompressor, stream_format)
                != result::ok) {
                return result::out_of_memory;
            }
            std::array<uint8_t, 4096> plain{};
            size_t decompress_consumed = 0;
            size_t decompress_written = 0;
            const uint8_t* decompress_input =
                stream_format == format::zlib ? wrapped.data()
                                              : compressed.data();
            const size_t decompress_input_size =
                stream_format == format::zlib ? wrapped_size : written;
            const result decompress_status = isal_decompress_oneshot(
                decompressor, decompress_input, decompress_input_size,
                plain.data(), plain.size(), &decompress_consumed,
                &decompress_written);
            isal_decompress_destroy(decompressor);
            if (decompress_status != result::ok
                || decompress_consumed != decompress_input_size
                || decompress_written != sample.size()
                || std::memcmp(plain.data(), sample.data(), sample.size())
                    != 0) {
                return result::backend_error;
            }
        }
    }
    return result::ok;
}

const compress_oneshot_ops kCompressOneshotOps{
    isal_compress_create,
    isal_compress_destroy,
    isal_compress_oneshot
};

const compress_stream_ops kCompressStreamOps{
    isal_compress_create,
    isal_compress_destroy,
    isal_compress_reset,
    isal_compress_bound,
    isal_compress_stream
};

const decompress_oneshot_ops kDecompressOneshotOps{
    isal_decompress_create,
    isal_decompress_destroy,
    isal_decompress_oneshot
};

const decompress_stream_ops kDecompressStreamOps{
    isal_decompress_create,
    isal_decompress_destroy,
    isal_decompress_reset,
    isal_decompress_stream
};

const crc32_ops kCrc32Ops{ isal_crc32_update };
const adler32_ops kAdler32Ops{ isal_adler32_update };

const operation_descriptor kIsalOperations[] = {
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
};
}  // namespace

extern const provider_descriptor isal{
    { backend_abi_version, sizeof(provider_descriptor) },
    "ISA-L",
    kIsalOperations,
    sizeof(kIsalOperations) / sizeof(kIsalOperations[0]),
    isal_init_once,
    4
};
}  // namespace pibp::deflate::providers
