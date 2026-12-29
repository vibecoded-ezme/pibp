#include "pibp_private.h"
#include "pibp_internal.hpp"
#include "filter.hpp"
#include "png.hpp"
#include "internal_error.hpp"

#include <cstring>
#include <exception>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

struct pibp_write_state {
    pibp::String path;
    pibp::Image image;
    pibp::Vector<uint8_t> memory_output;
    // Cached sums derived from the image lists.  They are updated
    // incrementally as chunks/frames are added instead of rescanning the
    // whole image on every setter call.
    uint64_t ancillary_bytes = 0;
    uint64_t frame_raw_bytes = 0;
    size_t palette_entry_count = 0;
    bool have_path = false;
    bool configured = false;
    bool info_prepared = false;
    bool image_done = false;
};

namespace
{
pibp_write_state *
ensure_write_state(pibp_structp pibp)
{
    pibp->allocations_started = 1;
    if (pibp->write_state == nullptr) {
        pibp->write_state = pibp::allocate_object<pibp_write_state>();
    }
    return pibp->write_state;
}

pibp_error
validate_write_info(pibp_structp pibp,
                    pibp_infop info,
                    pibp_write_state **state)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    if (info == nullptr || info->owner != pibp) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "info structure does not belong to context");
    }
    if (pibp->write_state == nullptr || !pibp->write_state->configured) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "write image is not configured");
    }
    if (pibp_info_metadata(info) == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "info structure is stale or not populated");
    }
    *state = pibp->write_state;
    return PIBP_OK;
}

size_t
palette_entries(const pibp::Image& image)
{
    for (const pibp::Chunk& chunk : image.before) {
        if (std::memcmp(chunk.type.data(), "PLTE", 4) == 0) {
            return chunk.data.size() / 3U;
        }
    }
    return 0;
}

uint64_t
ancillary_chunk_bytes(const pibp::Image& image)
{
    uint64_t total = 0;
    for (const pibp::Chunk& chunk : image.before) {
        total += chunk.data.size();
    }
    for (const pibp::Chunk& chunk : image.after) {
        total += chunk.data.size();
    }
    return total;
}

uint64_t
non_default_frame_bytes(const pibp::Image& image)
{
    uint64_t total = 0;
    for (const pibp::AnimationFrame& frame : image.frames) {
        if (!frame.defaultImage) {
            total += frame.raw.size();
        }
    }
    return total;
}

void
fill_metadata(pibp_structp pibp,
              const pibp::Image& image,
              size_t paletteEntryCount)
{
    pibp_metadata& meta = pibp->meta;
    meta.has_info = 1;
    meta.width = image.width;
    meta.height = image.height;
    meta.animation_frames = image.animationFrames;
    meta.animation_plays = image.animationPlays;
    meta.row_bytes = image.rowBytes;
    meta.pibp_chunks = image.pibpChunks;
    meta.palette_entries = paletteEntryCount;
    meta.bit_depth = image.bitDepth;
    meta.color_type = image.colorType;
    meta.compression = image.compression;
    meta.filter_method = image.filterMethod;
    meta.interlace = image.deinterlaced ? 1 : image.interlace;
    meta.channels = image.channels;
    meta.deinterlaced = image.deinterlaced ? 1 : 0;
    meta.animated = image.animated ? 1 : 0;
}

void
clear_output_metadata(pibp_structp pibp)
{
    pibp_metadata& meta = pibp->meta;
    meta.output_bytes = 0;
    meta.output_chunks = 0;
    meta.selected_filter = 0;
    meta.filter_candidates = 0;
}

void
reset_image_metadata(pibp_structp pibp,
                     pibp_infop info,
                     const pibp_write_state& state)
{
    pibp_begin_image_state(pibp);
    fill_metadata(pibp, state.image, state.palette_entry_count);
    pibp_mark_info_current(pibp, info);
}

pibp_error
invalidate_write_image(pibp_structp pibp)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->write_state != nullptr) {
        pibp_write_state *state = pibp->write_state;
        state->image = pibp::Image();
        state->memory_output.clear();
        state->ancillary_bytes = 0;
        state->frame_raw_bytes = 0;
        state->palette_entry_count = 0;
        state->configured = false;
        state->info_prepared = false;
        state->image_done = false;
    }
    pibp_begin_image_state(pibp);
    return PIBP_OK;
}

bool
valid_user_chunk_name(const char type[4])
{
    for (size_t i = 0; i < 4; ++i) {
        if (!((type[i] >= 'A' && type[i] <= 'Z')
              || (type[i] >= 'a' && type[i] <= 'z'))) {
            return false;
        }
    }
    if (type[2] < 'A' || type[2] > 'Z') {
        return false;
    }
    // Structural chunks are managed here explicitly; other critical chunks
    // are rejected by the first-letter check below.  tRNS and PLTE remain
    // caller-supplied because their contents are validated separately.
    static const char managed[7][5] = {
        "IHDR", "IDAT", "IEND", "acTL", "fcTL", "fdAT", "piBP"
    };
    for (size_t i = 0; i < 7; ++i) {
        if (std::memcmp(type, managed[i], 4) == 0) {
            return false;
        }
    }
    // Only ancillary chunks (lowercase first letter) and the palette chunk
    // may be supplied by the caller; unknown critical chunks are rejected.
    if (!(type[0] >= 'a' && type[0] <= 'z')
        && std::memcmp(type, "PLTE", 4) != 0) {
        return false;
    }
    return true;
}

pibp_error
record_encode_exception(pibp_structp pibp,
                        const std::exception& exception)
{
    return pibp::record_exception(pibp, exception);
}

size_t
frame_row_bytes(const pibp::Image& image, const pibp_frame_info& frame)
{
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    const uint64_t rowBits = static_cast<uint64_t>(frame.width) * bitsPerPixel;
    return static_cast<size_t>((rowBits + 7U) / 8U);
}

class CallbackByteSink final : public pibp::ByteSink
{
public:
    explicit CallbackByteSink(pibp_structp pibp) : pibp_(pibp) {}

    void write(const uint8_t* data, size_t length) override
    {
        size_t offset = 0;
        while (offset < length) {
            const size_t remaining = length - offset;
            pibp_error callback_error = PIBP_OK;
            char callback_message[PIBP_ERROR_MESSAGE_SIZE];
            std::memset(callback_message, 0, sizeof(callback_message));
            const size_t written = pibp_->write_fn_stream(
                pibp_, data + offset, remaining, &callback_error,
                callback_message, sizeof(callback_message));
            callback_message[sizeof(callback_message) - 1U] = '\0';
            const int raw_error = pibp::callback_error_value(&callback_error);
            if (raw_error != PIBP_OK) {
                if (raw_error >= static_cast<int>(PIBP_ERROR)
                    && raw_error <= static_cast<int>(PIBP_IO_ERROR)) {
                    pibp::raise_callback_error(
                        static_cast<pibp_error>(raw_error),
                        callback_message, sizeof(callback_message),
                        "write callback failed");
                }
                pibp::raise_callback_error(
                    PIBP_ERROR, callback_message,
                    sizeof(callback_message),
                    "write callback returned invalid error code");
            }
            if (written == 0 || written > remaining) {
                pibp::raise_callback_error(
                    PIBP_IO_ERROR, callback_message,
                    sizeof(callback_message),
                    "write failed: output callback");
            }
            offset += written;
        }
    }

private:
    pibp_structp pibp_;
};
}  // namespace

extern "C" pibp_error
pibp_write_init_io(pibp_structp pibp, const char *filename)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    if (filename == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT, "null output path");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp::String path(filename);
        pibp_write_state *state = ensure_write_state(pibp);
        state->path = std::move(path);
        state->memory_output.clear();
        state->have_path = true;
        state->info_prepared = false;
        state->image_done = false;
        pibp->io_kind = PIBP_IO_FILE;
        pibp->write_fn = nullptr;
        pibp->write_fn_ex = nullptr;
        pibp->write_fn_stream = nullptr;
        pibp->io_ptr = nullptr;
        clear_output_metadata(pibp);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_write_callback(pibp_structp pibp,
                        pibp_write_fn write_fn,
                        void *io_ptr)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    if (write_fn == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "null write callback");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp_write_state *state = ensure_write_state(pibp);
        state->path.clear();
        state->have_path = false;
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp->io_kind = PIBP_IO_CALLBACK;
        pibp->write_fn = write_fn;
        pibp->write_fn_ex = nullptr;
        pibp->write_fn_stream = nullptr;
        pibp->io_ptr = io_ptr;
        clear_output_metadata(pibp);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_write_callback_ex(pibp_structp pibp,
                           pibp_write_fn_ex write_fn,
                           void *io_ptr)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    if (write_fn == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "null write callback");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp_write_state *state = ensure_write_state(pibp);
        state->path.clear();
        state->have_path = false;
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp->io_kind = PIBP_IO_CALLBACK;
        pibp->write_fn = nullptr;
        pibp->write_fn_ex = write_fn;
        pibp->write_fn_stream = nullptr;
        pibp->io_ptr = io_ptr;
        clear_output_metadata(pibp);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_write_callback_stream(pibp_structp pibp,
                               pibp_stream_write_fn write_fn,
                               void *io_ptr)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    if (write_fn == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "null write callback");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp_write_state *state = ensure_write_state(pibp);
        state->path.clear();
        state->have_path = false;
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp->io_kind = PIBP_IO_CALLBACK;
        pibp->write_fn = nullptr;
        pibp->write_fn_ex = nullptr;
        pibp->write_fn_stream = write_fn;
        pibp->io_ptr = io_ptr;
        clear_output_metadata(pibp);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_write_memory(pibp_structp pibp)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp_write_state *state = ensure_write_state(pibp);
        state->path.clear();
        state->have_path = false;
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp->io_kind = PIBP_IO_MEMORY;
        pibp->write_fn = nullptr;
        pibp->write_fn_ex = nullptr;
        pibp->write_fn_stream = nullptr;
        pibp->io_ptr = nullptr;
        clear_output_metadata(pibp);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_ihdr(pibp_infop info,
              uint32_t width,
              uint32_t height,
              uint8_t bit_depth,
              uint8_t color_type,
              uint8_t compression_method,
              uint8_t filter_method,
              uint8_t interlace_method)
{
    if (info == nullptr || info->owner == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    pibp_structp pibp = info->owner;
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    const uint8_t channels = pibp::png_channels(color_type);
    if (channels == 0 || !pibp::png_valid_depth(color_type, bit_depth)) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid PNG color type or bit depth");
    }
    if (compression_method != 0 || filter_method != 0) {
        return pibp::fail(pibp, PIBP_UNSUPPORTED_FEATURE,
                          "unsupported PNG compression or filter method");
    }
    if (interlace_method != 0) {
        return pibp::fail(pibp, PIBP_UNSUPPORTED_FEATURE,
                          "interlaced input is not supported; request "
                          "interlaced output with pibp_set_interlace()");
    }
    if (width == 0 || height == 0
        || width > pibp::MAX_IMAGE_DIMENSION
        || height > pibp::MAX_IMAGE_DIMENSION) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid image dimensions");
    }
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(channels) * bit_depth;
    const uint64_t rowBits = static_cast<uint64_t>(width) * bitsPerPixel;
    const uint64_t rowBytes = (rowBits + 7U) / 8U;
    if (rowBytes > pibp::MAX_RAW_BYTES / height) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "image data is too large");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp_write_state *state = ensure_write_state(pibp);
        pibp_begin_image_state(pibp);
        state->image = pibp::Image();
        state->memory_output.clear();
        state->ancillary_bytes = 0;
        state->frame_raw_bytes = 0;
        state->palette_entry_count = 0;
        state->image.width = width;
        state->image.height = height;
        state->image.bitDepth = bit_depth;
        state->image.colorType = color_type;
        state->image.compression = compression_method;
        state->image.filterMethod = filter_method;
        state->image.interlace = 0;
        state->image.channels = channels;
        state->image.rowBytes = static_cast<size_t>(rowBytes);
        state->configured = true;
        state->info_prepared = false;
        state->image_done = false;
        fill_metadata(pibp, state->image, state->palette_entry_count);
        pibp_mark_info_current(pibp, info);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_image_data(pibp_infop info,
                    const uint8_t *data,
                    size_t size)
{
    pibp_write_state *state = nullptr;
    pibp_structp pibp =
        info != nullptr && info->owner != nullptr ? info->owner : nullptr;
    const pibp_error check = validate_write_info(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    const uint64_t expected =
        static_cast<uint64_t>(state->image.rowBytes) * state->image.height;
    if (size != expected || (expected != 0 && data == nullptr)) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "image data size does not match its dimensions");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        state->image.raw.resize(size);
        if (size != 0) {
            std::memcpy(state->image.raw.data(), data, size);
        }
        reset_image_metadata(pibp, info, *state);
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_chunk(pibp_infop info,
               const char *type,
               const void *data,
               size_t size,
               pibp_chunk_location location)
{
    pibp_write_state *state = nullptr;
    pibp_structp pibp =
        info != nullptr && info->owner != nullptr ? info->owner : nullptr;
    const pibp_error check = validate_write_info(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    if (type == nullptr || !valid_user_chunk_name(type)) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid or managed chunk name");
    }
    if (size != 0 && data == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT, "null chunk data");
    }
    if (location != PIBP_CHUNK_BEFORE_IDAT
        && location != PIBP_CHUNK_AFTER_IDAT) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid chunk location");
    }
    if (size > pibp::MAX_ANCILLARY_CHUNK) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "PNG chunk is too large");
    }
    if (state->image.before.size() + state->image.after.size()
        >= pibp::MAX_PNG_CHUNKS) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "PNG has too many chunks");
    }
    if (state->ancillary_bytes > pibp::MAX_ANCILLARY_BYTES - size) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "PNG ancillary data is too large");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp::Chunk chunk;
        std::memcpy(chunk.type.data(), type, 4);
        const bool isPalette =
            std::memcmp(chunk.type.data(), "PLTE", 4) == 0;
        if (size != 0) {
            chunk.data.resize(size);
            std::memcpy(chunk.data.data(), data, size);
        }
        if (location == PIBP_CHUNK_BEFORE_IDAT) {
            state->image.before.push_back(std::move(chunk));
        } else {
            state->image.after.push_back(std::move(chunk));
        }
        state->ancillary_bytes += size;
        if (isPalette) {
            state->palette_entry_count = palette_entries(state->image);
        }
        reset_image_metadata(pibp, info, *state);
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_set_animation_control(pibp_infop info,
                           uint32_t frame_count,
                           uint32_t plays)
{
    pibp_write_state *state = nullptr;
    pibp_structp pibp =
        info != nullptr && info->owner != nullptr ? info->owner : nullptr;
    const pibp_error check = validate_write_info(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    if (frame_count > pibp::MAX_ANIMATION_FRAMES) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid APNG frame count");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        if (frame_count != 0) {
            state->image.frames.reserve(frame_count);
        }
        state->image.frames.clear();
        state->frame_raw_bytes = 0;
        if (frame_count == 0) {
            state->image.animated = false;
            state->image.animationFrames = 0;
            state->image.animationPlays = 0;
        } else {
            state->image.animated = true;
            state->image.animationFrames = frame_count;
            state->image.animationPlays = plays;
        }
        reset_image_metadata(pibp, info, *state);
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_add_frame(pibp_infop info,
               const pibp_frame_info *frame,
               const uint8_t *data,
               size_t size)
{
    pibp_write_state *state = nullptr;
    pibp_structp pibp =
        info != nullptr && info->owner != nullptr ? info->owner : nullptr;
    const pibp_error check = validate_write_info(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    if (frame == nullptr) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT, "null frame info");
    }
    if (!state->image.animated
        || state->image.frames.size() >= state->image.animationFrames) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "animation control does not allow another frame");
    }
    if (frame->x_offset > state->image.width
        || frame->y_offset > state->image.height
        || frame->width == 0 || frame->height == 0
        || frame->width > state->image.width - frame->x_offset
        || frame->height > state->image.height - frame->y_offset) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid APNG frame bounds");
    }
    if (frame->dispose_op > 2 || frame->blend_op > 1) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "invalid APNG frame operation");
    }
    const size_t expectedRowBytes = frame_row_bytes(state->image, *frame);
    if (frame->row_bytes != 0 && frame->row_bytes != expectedRowBytes) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "APNG frame row size does not match its rectangle");
    }
    uint64_t frameBytes = 0;
    if (frame->is_default_image) {
        if (size != 0 || !state->image.frames.empty()) {
            return pibp::fail(
                pibp, PIBP_INVALID_ARGUMENT,
                "default frame must be first with no pixel data");
        }
        if (frame->width != state->image.width
            || frame->height != state->image.height
            || frame->x_offset != 0 || frame->y_offset != 0) {
            return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                              "invalid APNG default frame");
        }
    } else {
        const uint64_t expectedSize =
            static_cast<uint64_t>(expectedRowBytes) * frame->height;
        if (data == nullptr || size != expectedSize) {
            return pibp::fail(
                pibp, PIBP_INVALID_ARGUMENT,
                "APNG frame data size does not match its rectangle");
        }
        const uint64_t animationBytes =
            state->image.raw.size() + state->frame_raw_bytes;
        if (expectedSize > pibp::MAX_APNG_FRAME_BYTES
            || animationBytes + expectedSize > pibp::MAX_RAW_BYTES) {
            return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                              "APNG frames are too large");
        }
        frameBytes = expectedSize;
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp::AnimationFrame target;
        target.width = frame->width;
        target.height = frame->height;
        target.x = frame->x_offset;
        target.y = frame->y_offset;
        target.delayNum = frame->delay_num;
        target.delayDen = frame->delay_den;
        target.disposeOp = frame->dispose_op;
        target.blendOp = frame->blend_op;
        target.defaultImage = frame->is_default_image != 0;
        if (!target.defaultImage) {
            target.raw.resize(size);
            if (size != 0) {
                std::memcpy(target.raw.data(), data, size);
            }
        }
        state->image.frames.push_back(std::move(target));
        state->frame_raw_bytes += frameBytes;
        reset_image_metadata(pibp, info, *state);
        state->memory_output.clear();
        state->info_prepared = false;
        state->image_done = false;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_write_info(pibp_structp pibp, pibp_infop info)
{
    pibp_write_state *state = nullptr;
    const pibp_error check = validate_write_info(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        const bool reduced = pibp->palette_reduction != 0
            && pibp::reduce_to_palette(state->image);
        if (reduced) {
            state->ancillary_bytes = ancillary_chunk_bytes(state->image);
            state->frame_raw_bytes = non_default_frame_bytes(state->image);
            state->palette_entry_count = palette_entries(state->image);
        }
        reset_image_metadata(pibp, info, *state);
        pibp->meta.palette_reduced = reduced ? 1 : 0;
        pibp->meta.output_bytes = 0;
        pibp->meta.output_chunks = 0;
        pibp->meta.selected_filter = pibp->filter;
        pibp->meta.filter_candidates = 0;
        state->memory_output.clear();
        state->info_prepared = true;
        state->image_done = false;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        invalidate_write_image(pibp);
        return record_encode_exception(pibp, exception);
    }
}

pibp_error
pibp_write_image(pibp_structp pibp, pibp_infop info)
{
    pibp_write_state *state = nullptr;
    const pibp_error check = validate_write_info(pibp, info, &state);
    if (check != PIBP_OK) {
        return check;
    }
    if (!state->info_prepared) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_ERROR,
                          "pibp_write_info() has not prepared the image");
    }
    if (pibp->io_kind == PIBP_IO_FILE && !state->have_path) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_ERROR, "output is not initialized");
    }
    if (pibp->io_kind == PIBP_IO_CALLBACK
        && pibp->write_fn == nullptr && pibp->write_fn_ex == nullptr
        && pibp->write_fn_stream == nullptr) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_ERROR, "write callback is not initialized");
    }
    if (pibp->io_kind != PIBP_IO_FILE && pibp->io_kind != PIBP_IO_MEMORY
        && pibp->io_kind != PIBP_IO_CALLBACK) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_ERROR, "output is not initialized");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(pibp->allocator));
    try {
        pibp::EncodeOptions options;
        options.level = pibp->compression_level;
        options.threads = pibp->threads;
        options.chunkSize = pibp->block_size;
        options.cutoff = pibp->cutoff;
        options.filter = pibp->filter;
        if (pibp->filter_list_count != 0) {
            options.filters.assign(pibp->filter_list,
                                   pibp->filter_list + pibp->filter_list_count);
        }
        options.interlace = pibp->interlace != 0;
        options.pibpOutput = pibp->pibp_output != 0;
        pibp::EncodeStats stats;
        if (pibp->io_kind == PIBP_IO_FILE) {
            stats = pibp::write_png(pibp::path_from_utf8(state->path),
                                    state->image, options);
        } else if (pibp->io_kind == PIBP_IO_MEMORY) {
            stats = pibp::write_png_memory(state->image, options,
                                           state->memory_output);
        } else if (pibp->write_fn_stream != nullptr) {
            CallbackByteSink sink(pibp);
            stats = pibp::write_png_stream(state->image, options, sink);
        } else {
            pibp::Vector<uint8_t> bytes;
            stats = pibp::write_png_memory(state->image, options, bytes);
            const size_t total_size = bytes.size();
            size_t offset = 0;
            if (pibp->write_fn_ex != nullptr) {
                while (offset < total_size) {
                    const size_t remaining = total_size - offset;
                    pibp_error callback_error = PIBP_OK;
                    char callback_message[PIBP_ERROR_MESSAGE_SIZE];
                    std::memset(callback_message, 0, sizeof(callback_message));
                    const size_t written = pibp->write_fn_ex(
                        pibp, bytes.data() + offset, remaining,
                        &callback_error, callback_message,
                        sizeof(callback_message));
                    callback_message[sizeof(callback_message) - 1U] = '\0';
                    const int raw_error = pibp::callback_error_value(&callback_error);
                    if (raw_error != PIBP_OK) {
                        if (raw_error >= static_cast<int>(PIBP_ERROR)
                            && raw_error <= static_cast<int>(PIBP_IO_ERROR)) {
                            pibp::raise_callback_error(
                                static_cast<pibp_error>(raw_error),
                                callback_message, sizeof(callback_message),
                                "write callback failed");
                        }
                        pibp::raise_callback_error(
                            PIBP_ERROR, callback_message,
                            sizeof(callback_message),
                            "write callback returned invalid error code");
                    }
                    if (written == 0 || written > remaining) {
                        pibp::raise_callback_error(
                            PIBP_IO_ERROR, callback_message,
                            sizeof(callback_message),
                            "write failed: output callback");
                    }
                    offset += written;
                }
            } else {
                while (offset < total_size) {
                    const size_t remaining = total_size - offset;
                    const size_t written = pibp->write_fn(
                        pibp, bytes.data() + offset, remaining);
                    if (written == 0 || written > remaining) {
                        pibp::raise(PIBP_IO_ERROR,
                                    "write failed: output callback");
                    }
                    offset += written;
                }
            }
        }
        pibp->meta.output_bytes = stats.outputBytes;
        pibp->meta.output_chunks = stats.chunks;
        pibp->meta.selected_filter = stats.filterMode;
        pibp->meta.filter_candidates = stats.filterCandidates;
        pibp_advance_generation(pibp);
        pibp_mark_info_current(pibp, info);
        state->image_done = true;
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    } catch (const std::bad_alloc&) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        invalidate_write_image(pibp);
        return record_encode_exception(pibp, exception);
    } catch (...) {
        invalidate_write_image(pibp);
        return pibp::fail(pibp, PIBP_ERROR, "unknown encode error");
    }
}

pibp_error
pibp_write_end(pibp_structp pibp)
{
    if (pibp == nullptr) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        return pibp::fail(pibp, PIBP_INVALID_ARGUMENT,
                          "context is not a write context");
    }
    if (pibp->write_state == nullptr || !pibp->write_state->image_done) {
        return pibp::fail(pibp, PIBP_ERROR, "no image has been written");
    }
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

const char *
pibp_get_filter_name(pibp_filter filter)
{
    // Read the enum representation byte-wise: callers may pass an
    // out-of-range value from C, which must return "unknown" without an
    // invalid-enum load.
    int value = 0;
    static_assert(sizeof(value) == sizeof(filter),
                  "pibp_filter must be int-sized");
    std::memcpy(&value, &filter, sizeof(value));
    return pibp::filter_name(value);
}

namespace pibp
{
const uint8_t *
write_memory_data(const pibp_structp context, size_t *size)
{
    if (size != nullptr) {
        *size = 0;
    }
    if (context == nullptr || context->kind != PIBP_CONTEXT_WRITE
        || context->io_kind != PIBP_IO_MEMORY
        || context->write_state == nullptr
        || !context->write_state->image_done) {
        return nullptr;
    }
    const pibp::Vector<uint8_t>& output = context->write_state->memory_output;
    if (size != nullptr) {
        *size = output.size();
    }
    return output.data();
}

const Image*
write_state_image(const pibp_structp context)
{
    if (context == nullptr || context->kind != PIBP_CONTEXT_WRITE
        || context->write_state == nullptr
        || !context->write_state->configured) {
        return nullptr;
    }
    return &context->write_state->image;
}

pibp_error
assign_write_image(pibp_structp context,
                   pibp_infop info,
                   Image&& image)
{
    if (context == nullptr || context->kind != PIBP_CONTEXT_WRITE) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (info == nullptr || info->owner != context) {
        return fail(context, PIBP_INVALID_ARGUMENT,
                    "info structure does not belong to context");
    }
    pibp::AllocatorScope allocator_scope(
        pibp::allocator_from_public(context->allocator));
    pibp_write_state *state = nullptr;
    try {
        // Allocation is the only fallible step; perform it before moving
        // from the caller's image so a failure leaves the source intact.
        state = ensure_write_state(context);
    } catch (const std::bad_alloc&) {
        return fail(context, PIBP_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception& exception) {
        return record_encode_exception(context, exception);
    }
    static_assert(noexcept(std::declval<Image&>()
                           = std::declval<Image&&>()),
                  "Image move assignment must be non-throwing");
    state->image = std::move(image);
    state->memory_output.clear();
    state->ancillary_bytes = ancillary_chunk_bytes(state->image);
    state->frame_raw_bytes = non_default_frame_bytes(state->image);
    state->palette_entry_count = palette_entries(state->image);
    state->configured = true;
    state->info_prepared = false;
    state->image_done = false;
    reset_image_metadata(context, info, *state);
    pibp_set_error(context, PIBP_OK, "");
    return PIBP_OK;
}
}  // namespace pibp

extern "C" void
pibp_write_state_destroy(pibp_write_state *state)
{
    pibp::destroy_object(state);
}
