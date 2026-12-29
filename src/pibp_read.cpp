#include "pibp_private.h"
#include "pibp_internal.hpp"
#include "png.hpp"
#include "internal_error.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <stdexcept>
#include <system_error>
#include <string>
#include <utility>
#include <vector>

struct pibp_read_state {
    pibp::String path;
    pibp::Image image;
    bool have_path = false;
    bool image_ready = false;
};

namespace pibp
{
pibp_error
fail(pibp_structp pibp, pibp_error error, const char *message)
{
    pibp_set_error(pibp, error, message);
    return error;
}

pibp_error
classify_exception(const std::exception& exception) noexcept
{
    if (const auto* typed = dynamic_cast<const internal_error*>(&exception)) {
        return typed->code();
    }
    if (dynamic_cast<const std::bad_alloc*>(&exception) != nullptr) {
        return PIBP_OUT_OF_MEMORY;
    }
    if (const auto* system =
            dynamic_cast<const std::system_error*>(&exception)) {
        const std::error_condition condition = system->code().default_error_condition();
        if (condition == std::errc::not_enough_memory) {
            return PIBP_OUT_OF_MEMORY;
        }
        return PIBP_ERROR;
    }
    return PIBP_ERROR;
}

pibp_error
record_exception(pibp_structp pibp, const std::exception& exception)
{
    const pibp_error error = classify_exception(exception);
    pibp_set_error(pibp, error, exception.what());
    return error;
}

[[noreturn]] void
raise_callback_error(pibp_error error,
                     const char *message,
                     size_t message_capacity,
                     const char *fallback)
{
    char result[PIBP_ERROR_MESSAGE_SIZE];
    size_t length = 0;
    if (message != nullptr && message_capacity != 0) {
        const size_t scan_limit = std::min(
            message_capacity, static_cast<size_t>(sizeof(result)));
        while (length < scan_limit && message[length] != '\0') {
            ++length;
        }
        if (length >= sizeof(result)) {
            length = sizeof(result) - 1U;
        }
        if (length != 0) {
            std::memcpy(result, message, length);
        }
    }
    if (length == 0) {
        const char *source = fallback != nullptr ? fallback : "";
        while (length + 1 < sizeof(result) && source[length] != '\0') {
            ++length;
        }
        if (length != 0) {
            std::memcpy(result, source, length);
        }
    }
    result[length] = '\0';
    throw internal_error(error, pibp::String(result, length));
}
}  // namespace pibp

using pibp::fail;
using pibp::record_exception;

namespace
{
pibp_error
validate_read_info_call(pibp_structp pibp,
                        pibp_infop info,
                        pibp_read_state **state)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (info == nullptr || info->owner != pibp) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "info structure does not belong to context");
    }
    if (pibp->read_state == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "input is not initialized");
    }
    if (pibp->io_kind == PIBP_IO_FILE) {
        if (!pibp->read_state->have_path) {
            return fail(pibp, PIBP_INVALID_ARGUMENT,
                        "input is not initialized");
        }
    } else if (pibp->io_kind == PIBP_IO_MEMORY) {
        if (pibp->read_memory == nullptr && pibp->read_memory_size != 0) {
            return fail(pibp, PIBP_INVALID_ARGUMENT,
                        "invalid memory input");
        }
    } else if (pibp->io_kind == PIBP_IO_CALLBACK) {
        if (pibp->read_fn == nullptr && pibp->read_fn_ex == nullptr
            && pibp->read_fn_stream == nullptr) {
            return fail(pibp, PIBP_INVALID_ARGUMENT,
                        "invalid read callback");
        }
    } else {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "input is not initialized");
    }
    *state = pibp->read_state;
    return PIBP_OK;
}

pibp_error
reset_read_input(pibp_structp pibp)
{
    try {
        pibp->allocations_started = 1;
        if (pibp->read_state == nullptr) {
            pibp->read_state = pibp::allocate_object<pibp_read_state>();
        }
        pibp_read_state *state = pibp->read_state;
        state->have_path = false;
        state->image_ready = false;
        state->image = pibp::Image();
        state->path.clear();
        pibp_begin_image_state(pibp);
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return pibp::record_exception(pibp, exception);
    }
}

pibp::ChunkMode
to_chunk_mode(pibp_chunk_mode mode)
{
    switch (mode) {
        case PIBP_CHUNK_STRIP_SAFE:
            return pibp::ChunkMode::StripSafe;
        case PIBP_CHUNK_STRIP_ALL:
            return pibp::ChunkMode::StripAll;
        case PIBP_CHUNK_STRIP:
            return pibp::ChunkMode::Strip;
        case PIBP_CHUNK_KEEP:
            return pibp::ChunkMode::Keep;
        case PIBP_CHUNK_DEFAULT:
        default:
            return pibp::ChunkMode::Default;
    }
}

const pibp::Image *
info_image(pibp_infop info, const pibp_metadata *meta)
{
    if (info == nullptr || meta == nullptr || info->owner == nullptr) {
        return nullptr;
    }
    if (info->owner->kind == PIBP_CONTEXT_READ) {
        if (info->owner->read_state == nullptr
            || !info->owner->read_state->image_ready) {
            return nullptr;
        }
        return &info->owner->read_state->image;
    }
    if (info->owner->kind == PIBP_CONTEXT_WRITE) {
        return pibp::write_state_image(info->owner);
    }
    return nullptr;
}

size_t
frame_row_bytes(const pibp::Image& image, const pibp::AnimationFrame& frame)
{
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    const uint64_t rowBits = static_cast<uint64_t>(frame.width) * bitsPerPixel;
    return static_cast<size_t>((rowBits + 7U) / 8U);
}

class CallbackStreamInput final : public pibp::StreamInput
{
public:
    explicit CallbackStreamInput(pibp_structp pibp) : pibp_(pibp) {}

    size_t read(uint8_t* buffer, size_t capacity) override
    {
        pibp_error callback_error = PIBP_OK;
        char callback_message[PIBP_ERROR_MESSAGE_SIZE];
        std::memset(callback_message, 0, sizeof(callback_message));
        const size_t got = pibp_->read_fn_stream(
            pibp_, buffer, capacity, &callback_error, callback_message,
            sizeof(callback_message));
        callback_message[sizeof(callback_message) - 1U] = '\0';
        const int raw_error = pibp::callback_error_value(&callback_error);
        if (raw_error != PIBP_OK) {
            if (raw_error >= static_cast<int>(PIBP_ERROR)
                && raw_error <= static_cast<int>(PIBP_IO_ERROR)) {
                pibp::raise_callback_error(
                    static_cast<pibp_error>(raw_error), callback_message,
                    sizeof(callback_message), "read callback failed");
            }
            pibp::raise_callback_error(
                PIBP_ERROR, callback_message, sizeof(callback_message),
                "read callback returned invalid error code");
        }
        if (got > capacity) {
            pibp::raise_callback_error(
                PIBP_IO_ERROR, callback_message, sizeof(callback_message),
                "cannot read input from callback");
        }
        return got;
    }

private:
    pibp_structp pibp_;
};
}  // namespace

pibp_error
pibp_init_io(pibp_structp pibp, const char *filename)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind == PIBP_CONTEXT_WRITE) {
        return pibp_write_init_io(pibp, filename);
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (filename == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT, "null input path");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        // Allocate the path before resetting state so an allocation failure
        // leaves the previous input source active.
        pibp::String path(filename);
        const pibp_error reset = reset_read_input(pibp);
        if (reset != PIBP_OK) {
            return reset;
        }
        pibp_read_state *state = pibp->read_state;
        state->path = std::move(path);
        state->have_path = true;
        pibp->io_kind = PIBP_IO_FILE;
        pibp->read_fn = nullptr;
        pibp->read_fn_ex = nullptr;
        pibp->read_fn_stream = nullptr;
        pibp->io_ptr = nullptr;
        pibp->read_memory = nullptr;
        pibp->read_memory_size = 0;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_exception(pibp, exception);
    }
}

pibp_error
pibp_set_read_memory(pibp_structp pibp,
                     const uint8_t *data,
                     size_t size)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (size != 0 && data == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT, "null input buffer");
    }
    if (size > pibp::MAX_INPUT_BYTES) {
        return fail(pibp, PIBP_INVALID_ARGUMENT, "input is too large");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    const pibp_error reset = reset_read_input(pibp);
    if (reset != PIBP_OK) {
        return reset;
    }
    pibp->io_kind = PIBP_IO_MEMORY;
    pibp->read_memory = data;
    pibp->read_memory_size = size;
    pibp->read_fn = nullptr;
    pibp->read_fn_ex = nullptr;
    pibp->read_fn_stream = nullptr;
    pibp->io_ptr = nullptr;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_read_callback(pibp_structp pibp,
                       pibp_read_fn read_fn,
                       void *io_ptr)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (read_fn == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT, "null read callback");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    const pibp_error reset = reset_read_input(pibp);
    if (reset != PIBP_OK) {
        return reset;
    }
    pibp->io_kind = PIBP_IO_CALLBACK;
    pibp->read_fn = read_fn;
    pibp->read_fn_ex = nullptr;
    pibp->read_fn_stream = nullptr;
    pibp->io_ptr = io_ptr;
    pibp->read_memory = nullptr;
    pibp->read_memory_size = 0;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_read_callback_ex(pibp_structp pibp,
                          pibp_read_fn_ex read_fn,
                          void *io_ptr)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (read_fn == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT, "null read callback");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    const pibp_error reset = reset_read_input(pibp);
    if (reset != PIBP_OK) {
        return reset;
    }
    pibp->io_kind = PIBP_IO_CALLBACK;
    pibp->read_fn = nullptr;
    pibp->read_fn_ex = read_fn;
    pibp->read_fn_stream = nullptr;
    pibp->io_ptr = io_ptr;
    pibp->read_memory = nullptr;
    pibp->read_memory_size = 0;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_read_callback_stream(pibp_structp pibp,
                              pibp_stream_read_fn read_fn,
                              void *io_ptr)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (read_fn == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT, "null read callback");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    const pibp_error reset = reset_read_input(pibp);
    if (reset != PIBP_OK) {
        return reset;
    }
    pibp->io_kind = PIBP_IO_CALLBACK;
    pibp->read_fn = nullptr;
    pibp->read_fn_ex = nullptr;
    pibp->read_fn_stream = read_fn;
    pibp->io_ptr = io_ptr;
    pibp->read_memory = nullptr;
    pibp->read_memory_size = 0;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_read_info(pibp_structp pibp, pibp_infop info)
{
    pibp_read_state *state = nullptr;
    const pibp_error check = validate_read_info_call(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    pibp_begin_image_state(pibp);
    try {
        pibp::ReadOptions options;
        options.threads = pibp->threads;
        options.chunkMode = to_chunk_mode(pibp->chunk_mode);
        options.chunkList.reserve(pibp->chunk_list_count);
        for (size_t i = 0; i < pibp->chunk_list_count; ++i) {
            std::array<char, 4> name{};
            std::memcpy(name.data(), pibp->chunk_list[i], 4);
            options.chunkList.push_back(name);
        }
        pibp::Image image;
        if (pibp->io_kind == PIBP_IO_FILE) {
            image = pibp::read_png(pibp::path_from_utf8(state->path), options);
        } else if (pibp->io_kind == PIBP_IO_MEMORY) {
            image = pibp::read_png_memory(pibp->read_memory,
                                          pibp->read_memory_size, options);
        } else if (pibp->io_kind == PIBP_IO_CALLBACK) {
            if (pibp->read_fn_stream != nullptr) {
                CallbackStreamInput input(pibp);
                image = pibp::read_png_stream(input, options);
            } else {
            pibp::ByteVector input;
            // Heap-allocated: the callback path must also work on threads
            // with small stacks (musl defaults to a 128 KiB thread stack).
            constexpr size_t READ_CHUNK_BYTES = 64U * 1024U;
            pibp::UniqueArray<uint8_t> chunk =
                pibp::make_array_unique<uint8_t>(READ_CHUNK_BYTES);
            if (pibp->read_fn_ex != nullptr) {
                for (;;) {
                    pibp_error callback_error = PIBP_OK;
                    char callback_message[PIBP_ERROR_MESSAGE_SIZE];
                    std::memset(callback_message, 0, sizeof(callback_message));
                    const size_t got = pibp->read_fn_ex(
                        pibp, chunk.get(), READ_CHUNK_BYTES, &callback_error,
                        callback_message, sizeof(callback_message));
                    callback_message[sizeof(callback_message) - 1U] = '\0';
                    const int raw_error = pibp::callback_error_value(&callback_error);
                    if (raw_error != PIBP_OK) {
                        if (raw_error >= static_cast<int>(PIBP_ERROR)
                            && raw_error <= static_cast<int>(PIBP_IO_ERROR)) {
                            pibp::raise_callback_error(
                                static_cast<pibp_error>(raw_error),
                                callback_message, sizeof(callback_message),
                                "read callback failed");
                        }
                        pibp::raise_callback_error(
                            PIBP_ERROR, callback_message,
                            sizeof(callback_message),
                            "read callback returned invalid error code");
                    }
                    if (got > READ_CHUNK_BYTES) {
                        pibp::raise_callback_error(
                            PIBP_IO_ERROR, callback_message,
                            sizeof(callback_message),
                            "cannot read input from callback");
                    }
                    if (got == 0) {
                        break;
                    }
                    if (got > pibp::MAX_INPUT_BYTES - input.size()) {
                        pibp::raise(PIBP_IO_ERROR, "input is too large");
                    }
                    input.insert(input.end(), chunk.get(), chunk.get() + got);
                }
            } else {
                for (;;) {
                    const size_t got =
                        pibp->read_fn(pibp, chunk.get(), READ_CHUNK_BYTES);
                    if (got > READ_CHUNK_BYTES) {
                        pibp::raise(PIBP_IO_ERROR,
                            "cannot read input from callback");
                    }
                    if (got == 0) {
                        break;
                    }
                    if (got > pibp::MAX_INPUT_BYTES - input.size()) {
                        pibp::raise(PIBP_IO_ERROR, "input is too large");
                    }
                    input.insert(input.end(), chunk.get(),
                                 chunk.get() + got);
                }
            }
            image = pibp::read_png_memory(
                input.empty() ? nullptr : input.data(), input.size(), options);
            }
        } else {
            pibp::raise(PIBP_INVALID_ARGUMENT, "input is not initialized");
        }
        state->image = std::move(image);
        state->image_ready = true;
        const pibp::Image& decoded = state->image;
        pibp_metadata& meta = pibp->meta;
        meta.has_info = 1;
        meta.width = decoded.width;
        meta.height = decoded.height;
        meta.animation_frames = decoded.animationFrames;
        meta.animation_plays = decoded.animationPlays;
        meta.row_bytes = decoded.rowBytes;
        meta.pibp_chunks = decoded.pibpChunks;
        meta.bit_depth = decoded.bitDepth;
        meta.color_type = decoded.colorType;
        meta.compression = decoded.compression;
        meta.filter_method = decoded.filterMethod;
        meta.interlace = decoded.deinterlaced ? 1 : decoded.interlace;
        meta.channels = decoded.channels;
        meta.deinterlaced = decoded.deinterlaced ? 1 : 0;
        meta.animated = decoded.animated ? 1 : 0;
        size_t paletteEntries = 0;
        for (const pibp::Chunk& chunk : decoded.before) {
            if (std::memcmp(chunk.type.data(), "PLTE", 4) == 0) {
                paletteEntries = chunk.data.size() / 3U;
                break;
            }
        }
        meta.palette_entries = paletteEntries;
        pibp_mark_info_current(pibp, info);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        state->image = pibp::Image();
        state->image_ready = false;
        pibp_clear_metadata(pibp);
        return fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        state->image = pibp::Image();
        state->image_ready = false;
        pibp_clear_metadata(pibp);
        return record_exception(pibp, exception);
    } catch (...) {
        state->image = pibp::Image();
        state->image_ready = false;
        pibp_clear_metadata(pibp);
        return fail(pibp, PIBP_ERROR, "unknown decode error");
    }
}

pibp_error
pibp_read_image(pibp_structp pibp, pibp_infop info)
{
    pibp_read_state *state = nullptr;
    const pibp_error check = validate_read_info_call(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    if (!state->image_ready) {
        return fail(pibp, PIBP_ERROR,
                    "pibp_read_info() has not decoded an image");
    }
    if (pibp_info_metadata(info) == nullptr) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "info structure is stale or not populated");
    }
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_read_end(pibp_structp pibp)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_READ) {
        return fail(pibp, PIBP_INVALID_ARGUMENT,
                    "context is not a read context");
    }
    if (pibp->read_state == nullptr || !pibp->read_state->image_ready) {
        return fail(pibp, PIBP_ERROR, "no image has been read");
    }
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

uint32_t
pibp_get_width(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->width : 0;
}

uint32_t
pibp_get_height(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->height : 0;
}

uint8_t
pibp_get_bit_depth(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->bit_depth : 0;
}

uint8_t
pibp_get_color_type(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->color_type : 0;
}

uint8_t
pibp_get_channels(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->channels : 0;
}

uint8_t
pibp_get_compression_method(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->compression : 0;
}

uint8_t
pibp_get_filter_method(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->filter_method : 0;
}

uint8_t
pibp_get_interlace_method(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->interlace : 0;
}

size_t
pibp_get_rowbytes(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->row_bytes : 0;
}

int
pibp_is_deinterlaced(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->deinterlaced : 0;
}

int
pibp_is_animated(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->animated : 0;
}

uint32_t
pibp_get_frame_count(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->animation_frames : 0;
}

uint32_t
pibp_get_animation_plays(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->animation_plays : 0;
}

size_t
pibp_get_pibp_chunk_count(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->pibp_chunks : 0;
}

size_t
pibp_get_output_bytes(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->output_bytes : 0;
}

size_t
pibp_get_output_chunks(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->output_chunks : 0;
}

pibp_filter
pibp_get_selected_filter(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? static_cast<pibp_filter>(meta->selected_filter)
                           : PIBP_FILTER_NONE;
}

size_t
pibp_get_filter_candidate_count(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->filter_candidates : 0;
}

int
pibp_get_palette_reduced(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->palette_reduced : 0;
}

size_t
pibp_get_palette_entries(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    return meta != nullptr ? meta->palette_entries : 0;
}

const uint8_t *
pibp_get_image_data(pibp_infop info, size_t *size)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    const pibp::Image *image = info_image(info, meta);
    if (image == nullptr) {
        if (size != nullptr) {
            *size = 0;
        }
        return nullptr;
    }
    if (size != nullptr) {
        *size = image->raw.size();
    }
    return image->raw.data();
}

const uint8_t *
pibp_get_output_data(pibp_infop info, size_t *size)
{
    if (size != nullptr) {
        *size = 0;
    }
    if (pibp_info_metadata(info) == nullptr
        || info->owner == nullptr
        || info->owner->kind != PIBP_CONTEXT_WRITE) {
        return nullptr;
    }
    return pibp::write_memory_data(info->owner, size);
}

pibp_error
pibp_get_frame_info(pibp_infop info,
                    size_t index,
                    pibp_frame_info *frame)
{
    if (frame == nullptr) {
        if (info != nullptr && info->owner != nullptr) {
            pibp_set_error(info->owner, PIBP_INVALID_ARGUMENT,
                           "null frame info");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    std::memset(frame, 0, sizeof(*frame));
    const pibp_metadata *meta = pibp_info_metadata(info);
    const pibp::Image *image = info_image(info, meta);
    if (meta == nullptr || image == nullptr || !meta->animated
        || index >= image->frames.size()) {
        if (info != nullptr && info->owner != nullptr) {
            pibp_set_error(info->owner, PIBP_INVALID_ARGUMENT,
                           meta == nullptr ? "invalid info handle"
                                           : "invalid frame index");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    const pibp::AnimationFrame& source = image->frames[index];
    frame->width = source.width;
    frame->height = source.height;
    frame->x_offset = source.x;
    frame->y_offset = source.y;
    frame->delay_num = source.delayNum;
    frame->delay_den = source.delayDen;
    frame->dispose_op = source.disposeOp;
    frame->blend_op = source.blendOp;
    frame->is_default_image = source.defaultImage ? 1 : 0;
    frame->row_bytes = frame_row_bytes(*image, source);
    if (info->owner != nullptr) {
        pibp_set_error(info->owner, PIBP_OK, "");
    }
    return PIBP_OK;
}

pibp_error
pibp_get_frame_info_ex(pibp_infop info,
                       size_t index,
                       pibp_frame_info_v2 *frame,
                       size_t frame_size)
{
    if (info != nullptr && info->owner != nullptr) {
        if (frame == nullptr) {
            return fail(info->owner, PIBP_INVALID_ARGUMENT,
                        "null frame info");
        }
        if (frame_size < offsetof(pibp_frame_info_v2, width)
            || frame->struct_size != frame_size) {
            return fail(info->owner, PIBP_INVALID_ARGUMENT,
                        "invalid frame info size");
        }
        if (frame->version > PIBP_FRAME_INFO_VERSION) {
            return fail(info->owner, PIBP_UNSUPPORTED_FEATURE,
                        "unsupported frame info version");
        }
        if (frame->version != PIBP_FRAME_INFO_VERSION) {
            return fail(info->owner, PIBP_INVALID_ARGUMENT,
                        "invalid frame info version");
        }
    } else if (frame == nullptr
               || frame_size < offsetof(pibp_frame_info_v2, width)
               || frame->struct_size != frame_size) {
        return PIBP_INVALID_ARGUMENT;
    } else if (frame->version > PIBP_FRAME_INFO_VERSION) {
        return PIBP_UNSUPPORTED_FEATURE;
    } else if (frame->version != PIBP_FRAME_INFO_VERSION) {
        return PIBP_INVALID_ARGUMENT;
    }
    const pibp_metadata *meta = pibp_info_metadata(info);
    const pibp::Image *image = info_image(info, meta);
    if (meta == nullptr || image == nullptr || !meta->animated
        || index >= image->frames.size()) {
        if (info != nullptr && info->owner != nullptr) {
            pibp_set_error(info->owner, PIBP_INVALID_ARGUMENT,
                           meta == nullptr ? "invalid info handle"
                                           : "invalid frame index");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    const pibp::AnimationFrame& source = image->frames[index];
    uint8_t* base = reinterpret_cast<uint8_t*>(frame);
    const size_t writable = std::min<size_t>(
        frame_size, sizeof(pibp_frame_info_v2));
    std::memset(base, 0, writable);
    frame->struct_size = frame_size;
    frame->version = PIBP_FRAME_INFO_VERSION;
    const auto put = [&](size_t offset, const void* data, size_t size) {
        if (offset <= frame_size && size <= frame_size - offset) {
            std::memcpy(base + offset, data, size);
        }
    };
    const uint32_t width = source.width;
    const uint32_t height = source.height;
    const uint32_t x_offset = source.x;
    const uint32_t y_offset = source.y;
    const uint16_t delay_num = source.delayNum;
    const uint16_t delay_den = source.delayDen;
    const uint8_t dispose_op = source.disposeOp;
    const uint8_t blend_op = source.blendOp;
    const uint8_t is_default = source.defaultImage ? 1U : 0U;
    const uint8_t reserved0 = 0;
    const size_t row_bytes = frame_row_bytes(*image, source);
    put(offsetof(pibp_frame_info_v2, width), &width, sizeof(width));
    put(offsetof(pibp_frame_info_v2, height), &height, sizeof(height));
    put(offsetof(pibp_frame_info_v2, x_offset), &x_offset, sizeof(x_offset));
    put(offsetof(pibp_frame_info_v2, y_offset), &y_offset, sizeof(y_offset));
    put(offsetof(pibp_frame_info_v2, delay_num), &delay_num, sizeof(delay_num));
    put(offsetof(pibp_frame_info_v2, delay_den), &delay_den, sizeof(delay_den));
    put(offsetof(pibp_frame_info_v2, dispose_op), &dispose_op,
        sizeof(dispose_op));
    put(offsetof(pibp_frame_info_v2, blend_op), &blend_op, sizeof(blend_op));
    put(offsetof(pibp_frame_info_v2, is_default_image), &is_default,
        sizeof(is_default));
    put(offsetof(pibp_frame_info_v2, reserved0), &reserved0,
        sizeof(reserved0));
    put(offsetof(pibp_frame_info_v2, row_bytes), &row_bytes,
        sizeof(row_bytes));
    if (info->owner != nullptr) {
        pibp_set_error(info->owner, PIBP_OK, "");
    }
    return PIBP_OK;
}

const uint8_t *
pibp_get_frame_data(pibp_infop info, size_t index, size_t *size)
{
    if (size != nullptr) {
        *size = 0;
    }
    const pibp_metadata *meta = pibp_info_metadata(info);
    const pibp::Image *image = info_image(info, meta);
    if (meta == nullptr || image == nullptr || !meta->animated
        || index >= image->frames.size()) {
        if (info != nullptr && info->owner != nullptr) {
            pibp_set_error(info->owner, PIBP_INVALID_ARGUMENT,
                           meta == nullptr ? "invalid info handle"
                                           : "invalid frame index");
        }
        return nullptr;
    }
    const pibp::AnimationFrame& frame = image->frames[index];
    const pibp::RawBuffer& raw =
        frame.defaultImage && frame.raw.empty() ? image->raw : frame.raw;
    if (size != nullptr) {
        *size = raw.size();
    }
    if (info->owner != nullptr) {
        pibp_set_error(info->owner, PIBP_OK, "");
    }
    return raw.data();
}

size_t
pibp_get_chunk_count(pibp_infop info)
{
    const pibp_metadata *meta = pibp_info_metadata(info);
    const pibp::Image *image = info_image(info, meta);
    if (image == nullptr) {
        return 0;
    }
    return image->before.size() + image->after.size();
}

pibp_error
pibp_get_chunk_info(pibp_infop info,
                    size_t index,
                    char type[4],
                    pibp_chunk_location *location,
                    const uint8_t **data,
                    size_t *size)
{
    if (type != nullptr) {
        std::memset(type, 0, 4);
    }
    if (location != nullptr) {
        *location = PIBP_CHUNK_BEFORE_IDAT;
    }
    if (data != nullptr) {
        *data = nullptr;
    }
    if (size != nullptr) {
        *size = 0;
    }
    const pibp_metadata *meta = pibp_info_metadata(info);
    const pibp::Image *image = info_image(info, meta);
    if (meta == nullptr || image == nullptr) {
        if (info != nullptr && info->owner != nullptr) {
            pibp_set_error(info->owner, PIBP_INVALID_ARGUMENT,
                           "invalid info handle");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    const size_t beforeCount = image->before.size();
    const pibp::Chunk *chunk = nullptr;
    pibp_chunk_location chunkLocation = PIBP_CHUNK_BEFORE_IDAT;
    if (index < beforeCount) {
        chunk = &image->before[index];
    } else if (index - beforeCount < image->after.size()) {
        chunk = &image->after[index - beforeCount];
        chunkLocation = PIBP_CHUNK_AFTER_IDAT;
    }
    if (chunk == nullptr) {
        if (info->owner != nullptr) {
            pibp_set_error(info->owner, PIBP_INVALID_ARGUMENT,
                           "invalid chunk index");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    if (type != nullptr) {
        std::memcpy(type, chunk->type.data(), 4);
    }
    if (location != nullptr) {
        *location = chunkLocation;
    }
    if (data != nullptr) {
        *data = chunk->data.empty() ? nullptr : chunk->data.data();
    }
    if (size != nullptr) {
        *size = chunk->data.size();
    }
    if (info->owner != nullptr) {
        pibp_set_error(info->owner, PIBP_OK, "");
    }
    return PIBP_OK;
}

pibp_error
pibp_transfer_image(pibp_structp destination_pibp,
                    pibp_infop destination_info,
                    pibp_structp source_pibp,
                    pibp_infop source_info)
{
    if (destination_pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (destination_pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(destination_pibp, PIBP_INVALID_ARGUMENT,
                          "destination is not a write context");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(destination_pibp->allocator));
    if (destination_info == nullptr
        || destination_info->owner != destination_pibp) {
        return pibp::fail(destination_pibp, PIBP_INVALID_ARGUMENT,
                          "destination info does not belong to context");
    }
    if (source_pibp == nullptr || source_pibp->kind != PIBP_CONTEXT_READ) {
        return pibp::fail(destination_pibp, PIBP_INVALID_ARGUMENT,
                          "source is not a read context");
    }
    if (source_info == nullptr || source_info->owner != source_pibp) {
        return pibp::fail(destination_pibp, PIBP_INVALID_ARGUMENT,
                          "source info does not belong to context");
    }
    pibp_read_state *state = source_pibp->read_state;
    if (state == nullptr || !state->image_ready) {
        return pibp::fail(destination_pibp, PIBP_ERROR,
                          "source has no decoded image");
    }
    if (pibp_info_metadata(source_info) == nullptr) {
        return pibp::fail(destination_pibp, PIBP_INVALID_ARGUMENT,
                          "source info structure is stale or not populated");
    }
    const pibp_error assigned = pibp::assign_write_image(
        destination_pibp, destination_info, std::move(state->image));
    if (assigned != PIBP_OK) {
        return assigned;
    }
    state->image = pibp::Image();
    state->image_ready = false;
    pibp_begin_image_state(source_pibp);
    pibp_set_error(source_pibp, PIBP_OK, "");
    return PIBP_OK;
}

void
pibp_read_state_destroy(pibp_read_state *state)
{
    pibp::destroy_object(state);
}
