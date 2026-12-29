#include "deflate_backend.hpp"

#include <cstdint>
#include <new>

#include <libdeflate.h>

#include "allocator.hpp"
namespace pibp::deflate::providers
{
namespace
{
struct LibdeflateCompressorState
{
    libdeflate_compressor* handle{ nullptr };
};

struct LibdeflateDecompressorState
{
    libdeflate_decompressor* handle{ nullptr };
    format stream_format{ format::none };
};

void*
libdeflate_malloc_cb(size_t size)
{
    return try_alloc_bytes(size, alignof(std::max_align_t));
}

void
libdeflate_free_cb(void* pointer)
{
    free_bytes(pointer);
}

libdeflate_options
make_allocator_options() noexcept
{
    libdeflate_options options{};
    options.sizeof_options = sizeof(options);
    options.malloc_func = libdeflate_malloc_cb;
    options.free_func = libdeflate_free_cb;
    return options;
}

result
libdeflate_compress_create(void** state, int level)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    if (level < 0 || level > 12) {
        return result::unsupported;
    }
    auto* value = allocate_object_nothrow<LibdeflateCompressorState>();
    if (value == nullptr) {
        return result::out_of_memory;
    }
    libdeflate_options options = make_allocator_options();
    value->handle = libdeflate_alloc_compressor_ex(level, &options);
    if (value->handle == nullptr) {
        destroy_object(value);
        return result::out_of_memory;
    }
    *state = value;
    return result::ok;
}

void
libdeflate_compress_destroy(void* state)
{
    auto* value = static_cast<LibdeflateCompressorState*>(state);
    if (value != nullptr) {
        if (value->handle != nullptr) {
            libdeflate_free_compressor(value->handle);
        }
        destroy_object(value);
    }
}

result
libdeflate_compress_oneshot(void* state,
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
    auto* value = static_cast<LibdeflateCompressorState*>(state);
    if (value->handle == nullptr) {
        return result::backend_error;
    }
    const size_t bound =
        libdeflate_deflate_compress_bound(value->handle, input_size);
    if (required != nullptr) {
        *required = bound;
    }
    if (output_capacity < bound
        || (bound != 0 && output == nullptr)) {
        return result::need_output;
    }
    uint8_t empty_input = 0;
    const void* source = input_size != 0 ? static_cast<const void*>(input)
                                         : static_cast<const void*>(&empty_input);
    void* destination = output != nullptr ? static_cast<void*>(output)
                                          : static_cast<void*>(&empty_input);
    const size_t written = libdeflate_deflate_compress(
        value->handle, source, input_size, destination, output_capacity);
    if (written == 0) {
        return result::backend_error;
    }
    *input_consumed = input_size;
    *output_written = written;
    return result::ok;
}

result
libdeflate_decompress_create(void** state, format stream_format)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    if (stream_format != format::raw && stream_format != format::zlib) {
        return result::unsupported;
    }
    auto* value = allocate_object_nothrow<LibdeflateDecompressorState>();
    if (value == nullptr) {
        return result::out_of_memory;
    }
    libdeflate_options options = make_allocator_options();
    value->handle = libdeflate_alloc_decompressor_ex(&options);
    if (value->handle == nullptr) {
        destroy_object(value);
        return result::out_of_memory;
    }
    value->stream_format = stream_format;
    *state = value;
    return result::ok;
}

void
libdeflate_decompress_destroy(void* state)
{
    auto* value = static_cast<LibdeflateDecompressorState*>(state);
    if (value != nullptr) {
        if (value->handle != nullptr) {
            libdeflate_free_decompressor(value->handle);
        }
        destroy_object(value);
    }
}

result
libdeflate_decompress_oneshot(void* state,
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
    auto* value = static_cast<LibdeflateDecompressorState*>(state);
    if (value->handle == nullptr) {
        return result::backend_error;
    }
    uint8_t empty_byte = 0;
    const void* source = input != nullptr ? static_cast<const void*>(input)
                                          : static_cast<const void*>(&empty_byte);
    void* destination = output != nullptr ? static_cast<void*>(output)
                                          : static_cast<void*>(&empty_byte);
    size_t actual_input = 0;
    size_t actual_output = 0;
    const libdeflate_result rc = value->stream_format == format::zlib
        ? libdeflate_zlib_decompress_ex(
              value->handle, source, input_size, destination, output_capacity,
              &actual_input, &actual_output)
        : libdeflate_deflate_decompress_ex(
              value->handle, source, input_size, destination, output_capacity,
              &actual_input, &actual_output);
    if (rc == LIBDEFLATE_SUCCESS) {
        *input_consumed = actual_input;
        *output_written = actual_output;
        return result::ok;
    }
    if (rc == LIBDEFLATE_INSUFFICIENT_SPACE) {
        return result::need_output;
    }
    if (rc == LIBDEFLATE_BAD_DATA) {
        return result::invalid_data;
    }
    return result::backend_error;
}

uint32_t
libdeflate_crc32_update(uint32_t crc, const void* data, size_t size)
{
    if (size == 0 || data == nullptr) {
        return crc;
    }
    return libdeflate_crc32(crc, data, size);
}

uint32_t
libdeflate_adler32_update(uint32_t adler, const void* data, size_t size)
{
    if (adler == 0) {
        adler = 1;
    }
    if (size == 0 || data == nullptr) {
        return adler;
    }
    return libdeflate_adler32(adler, data, size);
}

result
libdeflate_init_once()
{
    const uint8_t sample = 0;
    (void)libdeflate_adler32(1, &sample, 1);
    (void)libdeflate_crc32(0, &sample, 1);
    libdeflate_options options = make_allocator_options();
    libdeflate_compressor* compressor =
        libdeflate_alloc_compressor_ex(6, &options);
    if (compressor == nullptr) {
        return result::out_of_memory;
    }
    uint8_t compressed[64];
    const size_t compressed_size = libdeflate_deflate_compress(
        compressor, &sample, 1, compressed, sizeof(compressed));
    libdeflate_free_compressor(compressor);
    if (compressed_size == 0) {
        return result::backend_error;
    }
    libdeflate_decompressor* decompressor =
        libdeflate_alloc_decompressor_ex(&options);
    if (decompressor == nullptr) {
        return result::out_of_memory;
    }
    // libdeflate lazily resolves its decompression implementation on the
    // first call.  Run that resolution during provider initialization, before
    // worker threads start, so concurrent decoders never race on it.
    uint8_t output = 0;
    size_t actual_output = 0;
    const libdeflate_result rc = libdeflate_deflate_decompress_ex(
        decompressor, compressed, compressed_size, &output, sizeof(output),
        nullptr, &actual_output);
    libdeflate_free_decompressor(decompressor);
    if (rc != LIBDEFLATE_SUCCESS || actual_output != 1 || output != sample) {
        return result::backend_error;
    }
    return result::ok;
}

const compress_oneshot_ops kCompressOneshotOps{
    libdeflate_compress_create,
    libdeflate_compress_destroy,
    libdeflate_compress_oneshot
};

const decompress_oneshot_ops kDecompressOneshotOps{
    libdeflate_decompress_create,
    libdeflate_decompress_destroy,
    libdeflate_decompress_oneshot
};

const crc32_ops kCrc32Ops{ libdeflate_crc32_update };
const adler32_ops kAdler32Ops{ libdeflate_adler32_update };

const operation_descriptor kLibdeflateOperations[] = {
    { { backend_abi_version, sizeof(operation_descriptor) },
      operation_kind::compress_oneshot,
      format::raw,
      0,
      0,
      12,
      &kCompressOneshotOps },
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

extern const provider_descriptor libdeflate{
    { backend_abi_version, sizeof(provider_descriptor) },
    "libdeflate",
    kLibdeflateOperations,
    sizeof(kLibdeflateOperations) / sizeof(kLibdeflateOperations[0]),
    libdeflate_init_once,
    1
};
}  // namespace pibp::deflate::providers
