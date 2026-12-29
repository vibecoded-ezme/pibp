#include "pibp.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRACK_MAX_RECORDS 4096

struct TrackRecord
{
    void *user;
    void *raw;
    size_t size;
};

#if defined(_MSC_VER)
#include <intrin.h>
static void
track_lock(volatile long *lock)
{
    while (_InterlockedExchange(lock, 1) != 0) {
    }
}
static void
track_unlock(volatile long *lock)
{
    _InterlockedExchange(lock, 0);
}
#else
static void
track_lock(volatile long *lock)
{
    while (__sync_lock_test_and_set(lock, 1L) != 0) {
    }
}
static void
track_unlock(volatile long *lock)
{
    __sync_lock_release(lock);
}
#endif

struct TrackState
{
    volatile long lock;
    struct TrackRecord records[TRACK_MAX_RECORDS];
    size_t record_count;
    size_t alloc_count;
    size_t realloc_count;
    size_t free_count;
    size_t live_bytes;
    size_t peak_bytes;
    size_t max_alloc_size;
    size_t min_alloc_size;
    size_t total_alloc_bytes;
    size_t zero_size_calls;
    size_t allocation_attempts;
    size_t invalid_frees;
    size_t invalid_reallocs;
    long fail_at; /* -1 disabled; 0 fails first attempt, etc. */
    size_t misalign;
};

static void
track_init(struct TrackState *state, long fail_at)
{
    memset(state, 0, sizeof(*state));
    state->fail_at = fail_at;
    state->min_alloc_size = (size_t)-1;
}

static int
track_find(const struct TrackState *state, const void *user)
{
    for (size_t i = 0; i < state->record_count; ++i) {
        if (state->records[i].user == user) {
            return (int)i;
        }
    }
    return -1;
}

static void
track_remove(struct TrackState *state, size_t index)
{
    assert(index < state->record_count);
    state->records[index] = state->records[state->record_count - 1];
    --state->record_count;
}

static int
track_should_fail(struct TrackState *state)
{
    const size_t attempt = state->allocation_attempts++;
    return state->fail_at >= 0 && attempt == (size_t)state->fail_at;
}

static void *
track_malloc(void *user_data, size_t size)
{
    struct TrackState *state = (struct TrackState *)user_data;
    assert(state != NULL);
    track_lock(&state->lock);
    if (size == 0) {
        ++state->zero_size_calls;
    }
    if (track_should_fail(state)) {
        track_unlock(&state->lock);
        return NULL;
    }
    assert(state->record_count < TRACK_MAX_RECORDS);
    void *raw = malloc(size + state->misalign);
    if (raw == NULL) {
        track_unlock(&state->lock);
        return NULL;
    }
    void *user = (unsigned char *)raw + state->misalign;
    struct TrackRecord *record = &state->records[state->record_count++];
    record->user = user;
    record->raw = raw;
    record->size = size;
    ++state->alloc_count;
    state->live_bytes += size;
    state->total_alloc_bytes += size;
    if (state->live_bytes > state->peak_bytes) {
        state->peak_bytes = state->live_bytes;
    }
    if (size > state->max_alloc_size) {
        state->max_alloc_size = size;
    }
    if (size < state->min_alloc_size) {
        state->min_alloc_size = size;
    }
    track_unlock(&state->lock);
    return user;
}

static void *
track_realloc(void *user_data, void *ptr, size_t size)
{
    struct TrackState *state = (struct TrackState *)user_data;
    assert(state != NULL);
    if (ptr == NULL) {
        return track_malloc(user_data, size);
    }
    track_lock(&state->lock);
    if (size == 0) {
        ++state->zero_size_calls;
    }
    const int found = track_find(state, ptr);
    if (found < 0) {
        ++state->invalid_reallocs;
        track_unlock(&state->lock);
        return NULL;
    }
    if (track_should_fail(state)) {
        track_unlock(&state->lock);
        return NULL;
    }
    struct TrackRecord *record = &state->records[found];
    const size_t old_size = record->size;
    void *new_raw = realloc(record->raw, size + state->misalign);
    if (new_raw == NULL) {
        track_unlock(&state->lock);
        return NULL;
    }
    void *new_user = (unsigned char *)new_raw + state->misalign;
    record->raw = new_raw;
    record->user = new_user;
    record->size = size;
    ++state->realloc_count;
    state->live_bytes = state->live_bytes - old_size + size;
    state->total_alloc_bytes += size;
    if (state->live_bytes > state->peak_bytes) {
        state->peak_bytes = state->live_bytes;
    }
    if (size > state->max_alloc_size) {
        state->max_alloc_size = size;
    }
    if (size < state->min_alloc_size) {
        state->min_alloc_size = size;
    }
    track_unlock(&state->lock);
    return new_user;
}

static void
track_free(void *user_data, void *ptr)
{
    struct TrackState *state = (struct TrackState *)user_data;
    assert(state != NULL);
    track_lock(&state->lock);
    if (ptr == NULL) {
        ++state->invalid_frees;
        track_unlock(&state->lock);
        return;
    }
    const int found = track_find(state, ptr);
    if (found < 0) {
        ++state->invalid_frees;
        track_unlock(&state->lock);
        return;
    }
    struct TrackRecord record = state->records[found];
    track_remove(state, (size_t)found);
    ++state->free_count;
    state->live_bytes -= record.size;
    track_unlock(&state->lock);
    free(record.raw);
}

static pibp_allocator
track_allocator(struct TrackState *state)
{
    pibp_allocator allocator;
    allocator.struct_size = sizeof(allocator);
    allocator.version = PIBP_ALLOCATOR_VERSION;
    allocator.user_data = state;
    allocator.malloc_fn = track_malloc;
    allocator.realloc_fn = track_realloc;
    allocator.free_fn = track_free;
    return allocator;
}

static void
assert_clean(const struct TrackState *state)
{
    assert(state->live_bytes == 0);
    assert(state->record_count == 0);
    /* Each successful initial allocation eventually results in one free;
       realloc consumes the old block without invoking the free callback. */
    assert(state->free_count == state->alloc_count);
    assert(state->invalid_frees == 0);
    assert(state->invalid_reallocs == 0);
    assert(state->zero_size_calls == 0);
    assert(state->min_alloc_size == (size_t)-1
           || state->min_alloc_size > 0);
}

static const unsigned char RGBA_PIXELS[8 * 8 * 4];

static void
fill_pixels(unsigned char *pixels, size_t size, uint32_t seed)
{
    uint32_t value = seed;
    for (size_t i = 0; i < size; ++i) {
        value = value * 1664525U + 1013904223U;
        pixels[i] = (unsigned char)(value >> 24U);
    }
}

static struct {
    unsigned char *data;
    size_t size;
} g_png;
static struct {
    unsigned char *data;
    size_t size;
} g_apng;

static void
make_png_memory(void)
{
    unsigned char pixels[64 * 64 * 3];
    fill_pixels(pixels, sizeof(pixels), 7U);
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_SUB) == PIBP_OK);
    assert(pibp_set_block_size(write, 4096) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 64, 64, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    g_png.data = (unsigned char *)malloc(size);
    assert(g_png.data != NULL);
    memcpy(g_png.data, data, size);
    g_png.size = size;
    pibp_destroy_write_struct(&write);
}

static void
make_apng_memory(void)
{
    unsigned char rgba[8 * 8 * 4];
    unsigned char frame[4 * 4 * 4];
    fill_pixels(rgba, sizeof(rgba), 11U);
    fill_pixels(frame, sizeof(frame), 13U);
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 8, 8, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, rgba, sizeof(rgba)) == PIBP_OK);
    assert(pibp_set_animation_control(info, 2, 3) == PIBP_OK);
    pibp_frame_info f;
    memset(&f, 0, sizeof(f));
    f.width = 8;
    f.height = 8;
    f.delay_num = 1;
    f.delay_den = 10;
    f.row_bytes = 32;
    f.is_default_image = 1;
    assert(pibp_add_frame(info, &f, NULL, 0) == PIBP_OK);
    memset(&f, 0, sizeof(f));
    f.width = 4;
    f.height = 4;
    f.x_offset = 2;
    f.y_offset = 2;
    f.delay_num = 1;
    f.delay_den = 10;
    f.dispose_op = 1;
    f.blend_op = 0;
    f.row_bytes = 16;
    assert(pibp_add_frame(info, &f, frame, sizeof(frame)) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    g_apng.data = (unsigned char *)malloc(size);
    assert(g_apng.data != NULL);
    memcpy(g_apng.data, data, size);
    g_apng.size = size;
    pibp_destroy_write_struct(&write);
}

static uint32_t
crc32_bytes(const unsigned char *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

static size_t
split_apng_fdat(const unsigned char *input,
                size_t input_size,
                unsigned char **output)
{
    /* Re-emit the APNG with each fdAT payload split into two chunks and all
       sequence numbers renumbered.  This exercises incremental fdAT
       accumulation/reallocation in the decoder. */
    size_t capacity = input_size * 2 + 4096;
    unsigned char *out = (unsigned char *)malloc(capacity);
    assert(out != NULL);
    size_t out_size = 0;
    memcpy(out + out_size, input, 8);
    out_size += 8;
    uint32_t sequence = 0;
    size_t offset = 8;
    while (offset + 12 <= input_size) {
        const unsigned char *p = input + offset;
        const uint32_t length = (uint32_t)p[0] << 24U
            | (uint32_t)p[1] << 16U | (uint32_t)p[2] << 8U | p[3];
        const unsigned char *type = p + 4;
        const unsigned char *payload = p + 8;
        assert(offset + 12 + length <= input_size);
        if (memcmp(type, "fcTL", 4) == 0) {
            assert(length == 26);
            unsigned char data[26];
            memcpy(data, payload, 26);
            data[0] = (unsigned char)(sequence >> 24U);
            data[1] = (unsigned char)(sequence >> 16U);
            data[2] = (unsigned char)(sequence >> 8U);
            data[3] = (unsigned char)sequence;
            ++sequence;
            unsigned char *header = out + out_size;
            header[0] = 0; header[1] = 0; header[2] = 0; header[3] = 26;
            memcpy(header + 4, "fcTL", 4);
            memcpy(header + 8, data, 26);
            uint32_t crc = crc32_bytes(header + 4, 30);
            header[34] = (unsigned char)(crc >> 24U);
            header[35] = (unsigned char)(crc >> 16U);
            header[36] = (unsigned char)(crc >> 8U);
            header[37] = (unsigned char)crc;
            out_size += 38;
        } else if (memcmp(type, "fdAT", 4) == 0) {
            assert(length >= 5);
            const size_t compressed_len = (size_t)length - 4U;
            const size_t split = compressed_len / 2U;
            const size_t parts[2] = { split, compressed_len - split };
            size_t pos = 0;
            for (int part = 0; part < 2; ++part) {
                const size_t chunk_len = parts[part];
                if (chunk_len == 0) {
                    continue;
                }
                const size_t new_len = chunk_len + 4U;
                unsigned char *header = out + out_size;
                header[0] = (unsigned char)(new_len >> 24U);
                header[1] = (unsigned char)(new_len >> 16U);
                header[2] = (unsigned char)(new_len >> 8U);
                header[3] = (unsigned char)new_len;
                memcpy(header + 4, "fdAT", 4);
                header[8] = (unsigned char)(sequence >> 24U);
                header[9] = (unsigned char)(sequence >> 16U);
                header[10] = (unsigned char)(sequence >> 8U);
                header[11] = (unsigned char)sequence;
                ++sequence;
                memcpy(header + 12, payload + 4 + pos, chunk_len);
                uint32_t crc = crc32_bytes(header + 4, new_len + 4);
                header[8 + new_len] = (unsigned char)(crc >> 24U);
                header[9 + new_len] = (unsigned char)(crc >> 16U);
                header[10 + new_len] = (unsigned char)(crc >> 8U);
                header[11 + new_len] = (unsigned char)crc;
                out_size += 12 + new_len;
                pos += chunk_len;
            }
        } else {
            memcpy(out + out_size, p, 12 + length);
            out_size += 12 + length;
        }
        if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        offset += 12 + length;
    }
    *output = out;
    return out_size;
}

static size_t
write_stream_sink(pibp_structp context,
                  const void *buffer,
                  size_t length,
                  pibp_error *error,
                  char *message,
                  size_t message_capacity)
{
    (void)context;
    (void)buffer;
    (void)error;
    (void)message;
    (void)message_capacity;
    return length;
}

static void
test_configuration_validation(void)
{
    struct TrackState state;
    track_init(&state, -1);
    pibp_allocator allocator = track_allocator(&state);

    assert(pibp_set_allocator(NULL, &allocator) == PIBP_INVALID_ARGUMENT);
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    assert(pibp_set_allocator(write, NULL) == PIBP_OK);

    pibp_allocator bad = allocator;
    bad.version = PIBP_ALLOCATOR_VERSION + 1U;
    assert(pibp_set_allocator(write, &bad) == PIBP_UNSUPPORTED_FEATURE);
    assert(pibp_get_error(write) == PIBP_UNSUPPORTED_FEATURE);
    bad = allocator;
    bad.version = 0;
    assert(pibp_set_allocator(write, &bad) == PIBP_INVALID_ARGUMENT);
    bad = allocator;
    bad.struct_size = sizeof(bad) - 1;
    assert(pibp_set_allocator(write, &bad) == PIBP_INVALID_ARGUMENT);
    bad = allocator;
    bad.malloc_fn = NULL;
    assert(pibp_set_allocator(write, &bad) == PIBP_INVALID_ARGUMENT);
    bad = allocator;
    bad.realloc_fn = NULL;
    assert(pibp_set_allocator(write, &bad) == PIBP_INVALID_ARGUMENT);
    bad = allocator;
    bad.free_fn = NULL;
    assert(pibp_set_allocator(write, &bad) == PIBP_INVALID_ARGUMENT);
    assert(state.allocation_attempts == 0);

    assert(pibp_set_allocator(write, &allocator) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    /* The allocator structure is copied, not retained. */
    pibp_allocator overwritten = allocator;
    overwritten.malloc_fn = NULL;
    overwritten.free_fn = NULL;
    allocator = overwritten;
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(state.alloc_count != 0);

    /* Configuration after context allocations begin is rejected. */
    struct TrackState other;
    track_init(&other, -1);
    pibp_allocator other_allocator = track_allocator(&other);
    assert(pibp_set_allocator(write, &other_allocator)
           == PIBP_INVALID_ARGUMENT);
    assert(other.allocation_attempts == 0);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);

    pibp_destroy_write_struct(&write);
    assert_clean(&state);
    assert_clean(&other);

    /* Allocation failure in info creation reports OOM and frees cleanly. */
    struct TrackState fail_state;
    track_init(&fail_state, 0);
    pibp_allocator fail_alloc = track_allocator(&fail_state);
    pibp_structp fail_ctx = pibp_create_read_struct();
    assert(fail_ctx != NULL);
    assert(pibp_set_allocator(fail_ctx, &fail_alloc) == PIBP_OK);
    assert(pibp_create_info_struct(fail_ctx) == NULL);
    assert(pibp_get_error(fail_ctx) == PIBP_OUT_OF_MEMORY);
    pibp_destroy_read_struct(&fail_ctx);
    assert_clean(&fail_state);

}

static int
encode_once_with_fail(long fail_at,
                      struct TrackState *state,
                      int apng,
                      int streaming)
{
    track_init(state, fail_at);
    pibp_allocator allocator = track_allocator(state);
    pibp_error error = PIBP_OK;
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    if ((error = pibp_set_allocator(write, &allocator)) != PIBP_OK) {
        assert(error == PIBP_OUT_OF_MEMORY);
    }
    pibp_infop info = NULL;
    if (error == PIBP_OK) {
        info = pibp_create_info_struct(write);
        if (info == NULL) {
            error = pibp_get_error(write);
            assert(error == PIBP_OUT_OF_MEMORY);
        }
    }
    size_t output_size = 0;
    const unsigned char *output_data = NULL;
    unsigned char *stream_copy = NULL;
    if (error == PIBP_OK) {
        if (streaming) {
            error = pibp_set_write_callback_stream(
                write, write_stream_sink, NULL);
        } else {
            error = pibp_set_write_memory(write);
        }
    }
    if (error == PIBP_OK) {
        error = pibp_set_filter(write, PIBP_FILTER_SUB);
    }
    if (error == PIBP_OK) {
        error = pibp_set_threads(write, 2);
    }
    if (error == PIBP_OK) {
        error = pibp_set_block_size(write, 4096);
    }
    if (error == PIBP_OK) {
        error = pibp_set_cutoff(write, 0);
    }
    unsigned char pixels[64 * 64 * 3];
    fill_pixels(pixels, sizeof(pixels), 17U);
    if (error == PIBP_OK && !apng) {
        error = pibp_set_ihdr(info, 64, 64, 8, 2, 0, 0, 0);
    } else if (error == PIBP_OK) {
        error = pibp_set_ihdr(info, 8, 8, 8, 6, 0, 0, 0);
    }
    if (error == PIBP_OK && !apng) {
        error = pibp_set_image_data(info, pixels, sizeof(pixels));
    } else if (error == PIBP_OK) {
        error = pibp_set_image_data(info, RGBA_PIXELS,
                                    sizeof(RGBA_PIXELS));
    }
    if (error == PIBP_OK && apng) {
        error = pibp_set_animation_control(info, 2, 1);
        pibp_frame_info frame;
        memset(&frame, 0, sizeof(frame));
        frame.width = 8;
        frame.height = 8;
        frame.delay_num = 1;
        frame.delay_den = 10;
        frame.row_bytes = 32;
        frame.is_default_image = 1;
        if (error == PIBP_OK) {
            error = pibp_add_frame(info, &frame, NULL, 0);
        }
        memset(&frame, 0, sizeof(frame));
        frame.width = 4;
        frame.height = 4;
        frame.x_offset = 2;
        frame.y_offset = 2;
        frame.row_bytes = 16;
        unsigned char frame_pixels[4 * 4 * 4];
        fill_pixels(frame_pixels, sizeof(frame_pixels), 19U);
        if (error == PIBP_OK) {
            error = pibp_add_frame(info, &frame, frame_pixels,
                                   sizeof(frame_pixels));
        }
    }
    if (error == PIBP_OK) {
        error = pibp_write_info(write, info);
    }
    if (error == PIBP_OK) {
        error = pibp_write_image(write, info);
    }
    if (error == PIBP_OK) {
        error = pibp_write_end(write);
    }
    if (error == PIBP_OK && !streaming) {
        output_data = pibp_get_output_data(info, &output_size);
        assert(output_data != NULL && output_size != 0);
        stream_copy = (unsigned char *)malloc(output_size);
        assert(stream_copy != NULL);
        memcpy(stream_copy, output_data, output_size);
    }
    if (error != PIBP_OK) {
        assert(error == PIBP_OUT_OF_MEMORY);
    }
    pibp_destroy_write_struct(&write);
    free(stream_copy);
    assert_clean(state);
    return error == PIBP_OK ? 1 : 0;
}

static void
test_encode_failures(void)
{
    for (int scenario = 0; scenario < 4; ++scenario) {
        const int apng = scenario & 1;
        const int streaming = (scenario >> 1) & 1;
        struct TrackState state;
        int succeeded = 0;
        int saw_failure = 0;
        for (long fail_at = 0; fail_at < 600; ++fail_at) {
            const int ok = encode_once_with_fail(
                fail_at, &state, apng, streaming);
            if (ok) {
                succeeded = 1;
                break;
            }
            saw_failure = 1;
            assert(state.allocation_attempts > (size_t)fail_at);
        }
        assert(succeeded && saw_failure);
    }
}

static int
decode_once_with_fail(const unsigned char *data,
                      size_t size,
                      int apng,
                      long fail_at,
                      struct TrackState *state)
{
    track_init(state, fail_at);
    pibp_allocator allocator = track_allocator(state);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_error error = pibp_set_allocator(read, &allocator);
    pibp_infop info = NULL;
    if (error == PIBP_OK) {
        info = pibp_create_info_struct(read);
        if (info == NULL) {
            error = pibp_get_error(read);
        }
    }
    if (error == PIBP_OK) {
        error = pibp_set_read_memory(read, data, size);
    }
    if (error == PIBP_OK) {
        error = pibp_set_threads(read, 2);
    }
    if (error == PIBP_OK) {
        error = pibp_read_info(read, info);
    }
    if (error == PIBP_OK) {
        error = pibp_read_image(read, info);
    }
    if (error == PIBP_OK) {
        error = pibp_read_end(read);
    }
    if (error == PIBP_OK) {
        size_t out_size = 0;
        const uint8_t *pixels = pibp_get_image_data(info, &out_size);
        assert(pixels != NULL && out_size != 0);
        assert(((uintptr_t)pixels % 8U) == 0);
        if (apng) {
            assert(pibp_is_animated(info));
            assert(pibp_get_frame_count(info) == 2);
        }
    }
    if (error != PIBP_OK) {
        assert(error == PIBP_OUT_OF_MEMORY);
    }
    pibp_destroy_read_struct(&read);
    assert_clean(state);
    return error == PIBP_OK ? 1 : 0;
}

static void
test_decode_failures(void)
{
    const unsigned char *inputs[2] = { g_png.data, g_apng.data };
    const size_t sizes[2] = { g_png.size, g_apng.size };
    for (int scenario = 0; scenario < 2; ++scenario) {
        int succeeded = 0;
        int saw_failure = 0;
        for (long fail_at = 0; fail_at < 600; ++fail_at) {
            struct TrackState state;
            if (decode_once_with_fail(inputs[scenario], sizes[scenario],
                                      scenario, fail_at, &state)) {
                succeeded = 1;
                break;
            }
            saw_failure = 1;
            assert(state.allocation_attempts > (size_t)fail_at);
        }
        assert(succeeded && saw_failure);
    }
}

static void
test_partial_initialization_and_recovery(void)
{
    struct TrackState state;
    track_init(&state, -1);
    pibp_allocator allocator = track_allocator(&state);
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    assert(pibp_set_allocator(write, &allocator) == PIBP_OK);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 8, 8, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGBA_PIXELS, sizeof(RGBA_PIXELS))
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    /* Failure during encoding reports OOM and invalidates the image. */
    state.fail_at = (long)state.allocation_attempts;
    const pibp_error failed = pibp_write_image(write, info);
    assert(failed == PIBP_OUT_OF_MEMORY);
    assert(pibp_get_error(write) == PIBP_OUT_OF_MEMORY);
    assert(pibp_write_end(write) == PIBP_ERROR);
    state.fail_at = -1;
    /* Recovery: reconfigure and encode successfully on the same context. */
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 8, 8, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGBA_PIXELS, sizeof(RGBA_PIXELS))
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);
    assert_clean(&state);
}

static void
test_transfer_between_allocators(void)
{
    struct TrackState a;
    struct TrackState b;
    track_init(&a, -1);
    track_init(&b, -1);
    pibp_allocator alloc_a = track_allocator(&a);
    pibp_allocator alloc_b = track_allocator(&b);

    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_allocator(read, &alloc_a) == PIBP_OK);
    pibp_infop rinfo = pibp_create_info_struct(read);
    assert(rinfo != NULL);
    assert(pibp_set_read_memory(read, g_png.data, g_png.size) == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    size_t expected_size = 0;
    const uint8_t *expected = pibp_get_image_data(rinfo, &expected_size);
    assert(expected != NULL && expected_size == 64 * 64 * 3);

    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    assert(pibp_set_allocator(write, &alloc_b) == PIBP_OK);
    pibp_infop winfo = pibp_create_info_struct(write);
    assert(winfo != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_transfer_image(write, winfo, read, rinfo) == PIBP_OK);
    /* Destroy the source context before using the destination.  The moved
       allocations still carry the source allocator's deallocator metadata. */
    pibp_destroy_read_struct(&read);
    assert(a.live_bytes > 0);
    size_t got_size = 0;
    const uint8_t *got = pibp_get_image_data(winfo, &got_size);
    assert(got != NULL && got_size == expected_size);
    assert(memcmp(got, expected, expected_size) == 0);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t png_size = 0;
    const uint8_t *png = pibp_get_output_data(winfo, &png_size);
    assert(png != NULL && png_size != 0);
    pibp_destroy_write_struct(&write);
    assert_clean(&a);
    assert_clean(&b);
}

static void
test_apng_split_fdat_realloc(void)
{
    unsigned char *split = NULL;
    const size_t split_size =
        split_apng_fdat(g_apng.data, g_apng.size, &split);
    struct TrackState state;
    track_init(&state, -1);
    pibp_allocator allocator = track_allocator(&state);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_allocator(read, &allocator) == PIBP_OK);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);
    assert(pibp_set_read_memory(read, split, split_size) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    assert(pibp_is_animated(info));
    assert(pibp_get_frame_count(info) == 2);
    assert(state.realloc_count > 0);
    pibp_destroy_read_struct(&read);
    assert_clean(&state);
    free(split);
}

static void
test_misaligned_allocator_and_alignment(void)
{
    struct TrackState state;
    track_init(&state, -1);
    state.misalign = 1;
    pibp_allocator allocator = track_allocator(&state);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_allocator(read, &allocator) == PIBP_OK);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);
    assert(pibp_set_read_memory(read, g_png.data, g_png.size) == PIBP_OK);
    assert(pibp_set_threads(read, 2) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(info, &size);
    assert(pixels != NULL && size == 64 * 64 * 3);
    assert(((uintptr_t)pixels % 16U) == 0);
    pibp_destroy_read_struct(&read);
    assert_clean(&state);
}

static void
test_default_allocator_behavior(void)
{
    /* Default allocation path still works and explicit reset is accepted. */
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    assert(pibp_set_allocator(write, NULL) == PIBP_OK);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 8, 8, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGBA_PIXELS, sizeof(RGBA_PIXELS))
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    assert(pibp_get_output_data(info, &size) != NULL && size != 0);
    pibp_destroy_write_struct(&write);
}

struct SimpleSource
{
    const unsigned char *data;
    size_t size;
    size_t pos;
    size_t limit;
};

static size_t
simple_read_callback(pibp_structp context,
                     void *buffer,
                     size_t length,
                     pibp_error *error,
                     char *message,
                     size_t message_capacity)
{
    struct SimpleSource *source =
        (struct SimpleSource *)pibp_get_io_ptr(context);
    (void)error;
    assert(message != NULL && message_capacity > 0);
    message[0] = '\0';
    size_t take = length;
    if (source->limit != 0 && take > source->limit) {
        take = source->limit;
    }
    const size_t available = source->size - source->pos;
    if (take > available) {
        take = available;
    }
    if (take != 0) {
        memcpy(buffer, source->data + source->pos, take);
        source->pos += take;
    }
    return take;
}

static void
test_stream_decode_failures(void)
{
    const unsigned char *inputs[2] = { g_png.data, g_apng.data };
    const size_t sizes[2] = { g_png.size, g_apng.size };
    for (int scenario = 0; scenario < 2; ++scenario) {
        int succeeded = 0;
        int saw_failure = 0;
        for (long fail_at = 0; fail_at < 800; ++fail_at) {
            struct TrackState state;
            track_init(&state, fail_at);
            pibp_allocator allocator = track_allocator(&state);
            pibp_structp read = pibp_create_read_struct();
            assert(read != NULL);
            pibp_error error = pibp_set_allocator(read, &allocator);
            pibp_infop info = NULL;
            if (error == PIBP_OK) {
                info = pibp_create_info_struct(read);
                if (info == NULL) {
                    error = pibp_get_error(read);
                }
            }
            struct SimpleSource source = {
                inputs[scenario], sizes[scenario], 0, 7
            };
            if (error == PIBP_OK) {
                error = pibp_set_read_callback_stream(
                    read, simple_read_callback, &source);
            }
            if (error == PIBP_OK) {
                error = pibp_set_threads(read, 2);
            }
            if (error == PIBP_OK) {
                error = pibp_read_info(read, info);
            }
            if (error == PIBP_OK) {
                error = pibp_read_image(read, info);
            }
            if (error == PIBP_OK) {
                error = pibp_read_end(read);
            }
            if (error != PIBP_OK) {
                assert(error == PIBP_OUT_OF_MEMORY);
            }
            pibp_destroy_read_struct(&read);
            assert_clean(&state);
            if (error == PIBP_OK) {
                succeeded = 1;
                break;
            }
            saw_failure = 1;
            assert(state.allocation_attempts > (size_t)fail_at);
        }
        assert(succeeded && saw_failure);
    }
}

static size_t
discard_write_stream(pibp_structp context,
                     const void *buffer,
                     size_t length,
                     pibp_error *error,
                     char *message,
                     size_t message_capacity)
{
    (void)context;
    (void)buffer;
    (void)error;
    assert(message != NULL && message_capacity > 0);
    message[0] = '\0';
    return length;
}

static void
test_memory_usage_stream_vs_buffered(void)
{
    unsigned char *pixels = (unsigned char *)malloc(256U * 256U * 3U);
    assert(pixels != NULL);
    fill_pixels(pixels, 256U * 256U * 3U, 61U);
    struct {
        unsigned char *data;
        size_t size;
    } png = { NULL, 0 };
    {
        pibp_structp write = pibp_create_write_struct();
        assert(write != NULL);
        pibp_infop info = pibp_create_info_struct(write);
        assert(info != NULL);
        assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
        assert(pibp_set_threads(write, 1) == PIBP_OK);
        assert(pibp_set_block_size(write, 64U * 1024U) == PIBP_OK);
        assert(pibp_set_cutoff(write, 0) == PIBP_OK);
        assert(pibp_set_write_memory(write) == PIBP_OK);
        assert(pibp_set_ihdr(info, 256, 256, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, 256U * 256U * 3U)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_OK);
        size_t size = 0;
        const uint8_t *data = pibp_get_output_data(info, &size);
        assert(data != NULL && size != 0);
        png.data = (unsigned char *)malloc(size);
        assert(png.data != NULL);
        memcpy(png.data, data, size);
        png.size = size;
        pibp_destroy_write_struct(&write);
    }

    /* Buffered legacy callback decode buffers the complete input. */
    struct TrackState buffered_state;
    track_init(&buffered_state, -1);
    pibp_allocator buffered_alloc = track_allocator(&buffered_state);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_allocator(read, &buffered_alloc) == PIBP_OK);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);
    struct SimpleSource source = { png.data, png.size, 0, 4096 };
    assert(pibp_set_read_callback_ex(read, simple_read_callback, &source)
           == PIBP_OK);
    assert(pibp_set_threads(read, 1) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    const size_t buffered_read_peak = buffered_state.peak_bytes;
    pibp_destroy_read_struct(&read);
    assert_clean(&buffered_state);

    /* Streaming read callback does not retain the complete input. */
    struct TrackState stream_state;
    track_init(&stream_state, -1);
    pibp_allocator stream_alloc = track_allocator(&stream_state);
    read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_allocator(read, &stream_alloc) == PIBP_OK);
    info = pibp_create_info_struct(read);
    assert(info != NULL);
    source.data = png.data;
    source.size = png.size;
    source.pos = 0;
    source.limit = 4096;
    assert(pibp_set_read_callback_stream(
               read, simple_read_callback, &source) == PIBP_OK);
    assert(pibp_set_threads(read, 1) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    const size_t stream_read_peak = stream_state.peak_bytes;
    pibp_destroy_read_struct(&read);
    assert_clean(&stream_state);
    assert(stream_read_peak < buffered_read_peak);

    /* Memory output retains the complete encoded PNG; streaming output does
       not allocate a complete output buffer. */
    struct TrackState memory_state;
    track_init(&memory_state, -1);
    pibp_allocator memory_alloc = track_allocator(&memory_state);
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    assert(pibp_set_allocator(write, &memory_alloc) == PIBP_OK);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 1) == PIBP_OK);
    assert(pibp_set_block_size(write, 64U * 1024U) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 256, 256, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, 256U * 256U * 3U)
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    const size_t memory_write_peak = memory_state.peak_bytes;
    pibp_destroy_write_struct(&write);
    assert_clean(&memory_state);

    struct TrackState stream_write_state;
    track_init(&stream_write_state, -1);
    pibp_allocator stream_write_alloc =
        track_allocator(&stream_write_state);
    write = pibp_create_write_struct();
    assert(write != NULL);
    assert(pibp_set_allocator(write, &stream_write_alloc) == PIBP_OK);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 1) == PIBP_OK);
    assert(pibp_set_block_size(write, 64U * 1024U) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);
    assert(pibp_set_write_callback_stream(
               write, discard_write_stream, NULL) == PIBP_OK);
    assert(pibp_set_ihdr(info, 256, 256, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, 256U * 256U * 3U)
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    const size_t stream_write_peak = stream_write_state.peak_bytes;
    pibp_destroy_write_struct(&write);
    assert_clean(&stream_write_state);
    assert(stream_write_peak < memory_write_peak);
    assert(png.size > 64U * 1024U);

    free(png.data);
    free(pixels);
}

int
main(void)
{
    make_png_memory();
    make_apng_memory();
    test_configuration_validation();
    test_encode_failures();
    test_decode_failures();
    test_partial_initialization_and_recovery();
    test_transfer_between_allocators();
    test_apng_split_fdat_realloc();
    test_misaligned_allocator_and_alignment();
    test_default_allocator_behavior();
    test_memory_usage_stream_vs_buffered();
    test_stream_decode_failures();
    free(g_png.data);
    free(g_apng.data);
    puts("custom allocator tests passed");
    return 0;
}
