#include "pibp.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ByteBuffer
{
    unsigned char *data;
    size_t size;
    size_t capacity;
};

static void
fill_pattern(unsigned char *pixels, size_t size, uint32_t seed)
{
    uint32_t value = seed;
    for (size_t i = 0; i < size; ++i) {
        value = value * 1664525U + 1013904223U;
        pixels[i] = (unsigned char)(value >> 24U);
    }
}

struct ReadState
{
    const unsigned char *data;
    size_t size;
    size_t pos;
    size_t limit;
    int random_limit;
    uint32_t random_state;
    size_t calls;
    size_t max_request;
    size_t max_capacity;
    size_t invalid_transfers;
    size_t concurrent_calls;
    int in_callback;
    long fail_on_call; /* 1-based call number, -1 disabled */
    pibp_error fail_error;
    int fail_invalid_code;
    int fail_over_return;
    const char *fail_message;
    int fill_message;
};

static void
read_state_init(struct ReadState *state,
                const unsigned char *data,
                size_t size,
                size_t limit,
                int random_limit)
{
    memset(state, 0, sizeof(*state));
    state->data = data;
    state->size = size;
    state->limit = limit;
    state->random_limit = random_limit;
    state->random_state = 0x12345678U;
    state->fail_on_call = -1;
    state->fail_error = PIBP_IO_ERROR;
}

static size_t
stream_read_callback(pibp_structp pibp,
                     void *buffer,
                     size_t capacity,
                     pibp_error *error,
                     char *message,
                     size_t message_capacity)
{
    struct ReadState *state = (struct ReadState *)pibp_get_io_ptr(pibp);
    assert(state != NULL);
    assert(error != NULL && message != NULL && message_capacity > 1);
    assert(*error == PIBP_OK);
    assert(message[0] == '\0');
    assert(message[message_capacity - 1] == '\0');
    if (state->in_callback) {
        ++state->concurrent_calls;
    }
    state->in_callback = 1;
    ++state->calls;
    if (capacity > state->max_capacity) {
        state->max_capacity = capacity;
    }
    if (state->calls == (size_t)state->fail_on_call) {
        if (state->fail_invalid_code) {
            *error = (pibp_error)99;
        } else {
            *error = state->fail_error;
        }
        if (state->fail_message != NULL) {
            size_t len = strlen(state->fail_message);
            if (len >= message_capacity) {
                len = message_capacity - 1;
            }
            memcpy(message, state->fail_message, len);
            message[len] = '\0';
        }
        state->in_callback = 0;
        return 0;
    }
    if (state->fail_over_return) {
        if (state->fail_message != NULL) {
            size_t len = strlen(state->fail_message);
            if (len >= message_capacity) {
                len = message_capacity - 1;
            }
            memcpy(message, state->fail_message, len);
            message[len] = '\0';
        }
        state->in_callback = 0;
        return capacity + 1;
    }
    if (state->fill_message) {
        memset(message, 'Q', message_capacity);
    }
    size_t take = capacity;
    if (state->limit != 0 && take > state->limit) {
        take = state->limit;
    }
    if (state->random_limit) {
        state->random_state =
            state->random_state * 1664525U + 1013904223U;
        const size_t random_take =
            (size_t)(state->random_state % 16U) + 1U;
        if (take > random_take) {
            take = random_take;
        }
    }
    const size_t available = state->size - state->pos;
    if (take > available) {
        take = available;
    }
    if (take != 0) {
        memcpy(buffer, state->data + state->pos, take);
        state->pos += take;
    }
    if (capacity > state->max_request) {
        state->max_request = capacity;
    }
    if (state->fill_message) {
        /* Successful diagnostic text is ignored; keep buffer terminated. */
        message[message_capacity - 1] = '\0';
    }
    state->in_callback = 0;
    return take;
}

struct WriteState
{
    unsigned char *data;
    size_t size;
    size_t capacity;
    size_t limit;
    int random_limit;
    uint32_t random_state;
    size_t calls;
    size_t max_request;
    size_t invalid_transfers;
    size_t concurrent_calls;
    int in_callback;
    long fail_on_call;
    pibp_error fail_error;
    int fail_invalid_code;
    int fail_over_return;
    int fail_zero_write;
    const char *fail_message;
    int fill_message;
    int fail_after_bytes;
    long fail_after_bytes_limit;
    size_t bytes_before_fail;
};

static void
write_state_init(struct WriteState *state, size_t limit, int random_limit)
{
    memset(state, 0, sizeof(*state));
    state->limit = limit;
    state->random_limit = random_limit;
    state->random_state = 0x9E3779B9U;
    state->fail_on_call = -1;
    state->fail_error = PIBP_IO_ERROR;
    state->fail_after_bytes = -1;
}

static void
write_state_free(struct WriteState *state)
{
    free(state->data);
    state->data = NULL;
    state->size = 0;
    state->capacity = 0;
}

static void
write_state_reserve(struct WriteState *state, size_t extra)
{
    if (extra <= state->capacity - state->size) {
        return;
    }
    size_t needed = state->size + extra;
    size_t capacity = state->capacity == 0 ? 4096 : state->capacity;
    while (capacity < needed) {
        capacity *= 2U;
    }
    unsigned char *fresh = (unsigned char *)realloc(state->data, capacity);
    assert(fresh != NULL);
    state->data = fresh;
    state->capacity = capacity;
}

static size_t
stream_write_callback(pibp_structp pibp,
                      const void *buffer,
                      size_t length,
                      pibp_error *error,
                      char *message,
                      size_t message_capacity)
{
    struct WriteState *state = (struct WriteState *)pibp_get_io_ptr(pibp);
    assert(state != NULL);
    assert(error != NULL && message != NULL && message_capacity > 1);
    assert(*error == PIBP_OK);
    assert(message[0] == '\0');
    assert(message[message_capacity - 1] == '\0');
    if (state->in_callback) {
        ++state->concurrent_calls;
    }
    state->in_callback = 1;
    ++state->calls;
    if (length > state->max_request) {
        state->max_request = length;
    }
    if (state->fill_message) {
        memset(message, 'W', message_capacity);
    }
    if (state->fail_after_bytes >= 0
        && state->size >= (size_t)state->fail_after_bytes_limit) {
        if (state->fail_invalid_code) {
            *error = (pibp_error)99;
        } else {
            *error = state->fail_error;
        }
        if (state->fail_message != NULL) {
            size_t len = strlen(state->fail_message);
            if (len >= message_capacity) {
                len = message_capacity - 1;
            }
            memcpy(message, state->fail_message, len);
            message[len] = '\0';
        }
        state->in_callback = 0;
        return 0;
    }
    if (state->calls == (size_t)state->fail_on_call
        || state->fail_zero_write) {
        if (state->fail_invalid_code) {
            *error = (pibp_error)99;
        } else {
            *error = state->fail_error;
        }
        if (state->fail_message != NULL) {
            size_t len = strlen(state->fail_message);
            if (len >= message_capacity) {
                len = message_capacity - 1;
            }
            memcpy(message, state->fail_message, len);
            message[len] = '\0';
        }
        state->in_callback = 0;
        return 0;
    }
    if (state->fail_over_return) {
        if (state->fail_message != NULL) {
            size_t len = strlen(state->fail_message);
            if (len >= message_capacity) {
                len = message_capacity - 1;
            }
            memcpy(message, state->fail_message, len);
            message[len] = '\0';
        }
        state->in_callback = 0;
        return length + 1;
    }
    size_t take = length;
    if (state->limit != 0 && take > state->limit) {
        take = state->limit;
    }
    if (state->random_limit) {
        state->random_state =
            state->random_state * 1664525U + 1013904223U;
        const size_t random_take =
            (size_t)(state->random_state % 16U) + 1U;
        if (take > random_take) {
            take = random_take;
        }
    }
    if (state->fail_after_bytes >= 0) {
        const size_t remaining = (size_t)state->fail_after_bytes_limit
            - state->size;
        if (take > remaining) {
            take = remaining;
        }
    }
    if (take != 0) {
        write_state_reserve(state, take);
        memcpy(state->data + state->size, buffer, take);
        state->size += take;
    }
    if (take != length && state->limit == 0 && !state->random_limit
        && state->fail_after_bytes < 0) {
        ++state->invalid_transfers;
    }
    if (state->fill_message) {
        message[message_capacity - 1] = '\0';
    }
    state->in_callback = 0;
    return take;
}

static struct ByteBuffer
encode_memory(uint32_t width,
              uint32_t height,
              uint8_t bit_depth,
              uint8_t color_type,
              const unsigned char *pixels,
              size_t pixel_size,
              int filter_mode,
              const pibp_filter *filter_list,
              size_t filter_count,
              size_t block_size,
              size_t cutoff,
              int interlace,
              int apng,
              const unsigned char *frame_pixels,
              size_t frame_size)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_block_size(write, block_size) == PIBP_OK);
    assert(pibp_set_cutoff(write, cutoff) == PIBP_OK);
    if (filter_list != NULL) {
        assert(pibp_set_filter_list(write, filter_list, filter_count)
               == PIBP_OK);
    } else {
        assert(pibp_set_filter(write, (pibp_filter)filter_mode)
               == PIBP_OK);
    }
    assert(pibp_set_interlace(write, interlace) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, bit_depth, color_type,
                         0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    if (apng) {
        assert(pibp_set_animation_control(info, 2, 4) == PIBP_OK);
        pibp_frame_info frame;
        memset(&frame, 0, sizeof(frame));
        frame.width = width;
        frame.height = height;
        frame.delay_num = 1;
        frame.delay_den = 10;
        frame.row_bytes = width * 4U;
        frame.is_default_image = 1;
        assert(pibp_add_frame(info, &frame, NULL, 0) == PIBP_OK);
        memset(&frame, 0, sizeof(frame));
        frame.width = width / 2U;
        frame.height = height / 2U;
        frame.x_offset = width / 4U;
        frame.y_offset = height / 4U;
        frame.delay_num = 2;
        frame.delay_den = 10;
        frame.dispose_op = 1;
        frame.blend_op = 1;
        frame.row_bytes = (width / 2U) * 4U;
        assert(pibp_add_frame(info, &frame, frame_pixels, frame_size)
               == PIBP_OK);
    }
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    struct ByteBuffer result;
    result.data = (unsigned char *)malloc(size);
    assert(result.data != NULL);
    memcpy(result.data, data, size);
    result.size = size;
    result.capacity = size;
    pibp_destroy_write_struct(&write);
    return result;
}

static struct ByteBuffer
encode_stream(uint32_t width,
              uint32_t height,
              uint8_t bit_depth,
              uint8_t color_type,
              const unsigned char *pixels,
              size_t pixel_size,
              int filter_mode,
              const pibp_filter *filter_list,
              size_t filter_count,
              size_t block_size,
              size_t cutoff,
              int interlace,
              int apng,
              const unsigned char *frame_pixels,
              size_t frame_size,
              size_t limit,
              int random_limit)
{
    struct WriteState ws;
    write_state_init(&ws, limit, random_limit);
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_block_size(write, block_size) == PIBP_OK);
    assert(pibp_set_cutoff(write, cutoff) == PIBP_OK);
    if (filter_list != NULL) {
        assert(pibp_set_filter_list(write, filter_list, filter_count)
               == PIBP_OK);
    } else {
        assert(pibp_set_filter(write, (pibp_filter)filter_mode)
               == PIBP_OK);
    }
    assert(pibp_set_interlace(write, interlace) == PIBP_OK);
    assert(pibp_set_write_callback_stream(write, stream_write_callback, &ws)
           == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, bit_depth, color_type,
                         0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    if (apng) {
        assert(pibp_set_animation_control(info, 2, 4) == PIBP_OK);
        pibp_frame_info frame;
        memset(&frame, 0, sizeof(frame));
        frame.width = width;
        frame.height = height;
        frame.delay_num = 1;
        frame.delay_den = 10;
        frame.row_bytes = width * 4U;
        frame.is_default_image = 1;
        assert(pibp_add_frame(info, &frame, NULL, 0) == PIBP_OK);
        memset(&frame, 0, sizeof(frame));
        frame.width = width / 2U;
        frame.height = height / 2U;
        frame.x_offset = width / 4U;
        frame.y_offset = height / 4U;
        frame.delay_num = 2;
        frame.delay_den = 10;
        frame.dispose_op = 1;
        frame.blend_op = 1;
        frame.row_bytes = (width / 2U) * 4U;
        assert(pibp_add_frame(info, &frame, frame_pixels, frame_size)
               == PIBP_OK);
    }
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    assert(ws.concurrent_calls == 0);
    assert(ws.invalid_transfers == 0);
    pibp_destroy_write_struct(&write);
    struct ByteBuffer result;
    result.data = ws.data;
    result.size = ws.size;
    result.capacity = ws.capacity;
    if (limit == 0 && !random_limit) {
        assert(ws.calls >= 1);
    } else {
        assert(ws.calls > 1);
    }
    return result;
}

static pibp_error
decode_stream_once(const unsigned char *data,
                   size_t size,
                   size_t limit,
                   int random_limit,
                   struct ReadState *rs,
                   unsigned char **pixels,
                   size_t *pixel_size,
                   uint32_t *width,
                   uint32_t *height,
                   int *animated,
                   uint32_t *frames)
{
    read_state_init(rs, data, size, limit, random_limit);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);
    assert(pibp_set_threads(read, 2) == PIBP_OK);
    assert(pibp_set_read_callback_stream(read, stream_read_callback, rs)
           == PIBP_OK);
    const pibp_error error = pibp_read_info(read, info);
    if (error == PIBP_OK) {
        assert(pibp_read_image(read, info) == PIBP_OK);
        assert(pibp_read_end(read) == PIBP_OK);
        size_t sz = 0;
        const uint8_t *p = pibp_get_image_data(info, &sz);
        assert(p != NULL && sz != 0);
        *pixels = (unsigned char *)malloc(sz);
        assert(*pixels != NULL);
        memcpy(*pixels, p, sz);
        *pixel_size = sz;
        *width = pibp_get_width(info);
        *height = pibp_get_height(info);
        *animated = pibp_is_animated(info);
        *frames = pibp_get_frame_count(info);
    }
    pibp_destroy_read_struct(&read);
    return error;
}

static struct ByteBuffer g_rgb_small;
static struct ByteBuffer g_rgb_large;
static struct ByteBuffer g_rgb_interlaced;
static struct ByteBuffer g_subbyte;
static struct ByteBuffer g_apng;
static struct ByteBuffer g_pibp;

static void
make_fixtures(void)
{
    /* Small 2x2 RGB PNG for boundary/truncation/error tests. */
    const unsigned char small_pixels[12] = {
        1, 2, 3, 4, 5, 6,
        7, 8, 9, 10, 11, 12
    };
    g_rgb_small = encode_memory(2, 2, 8, 2, small_pixels, sizeof(small_pixels),
                                PIBP_FILTER_NONE, NULL, 0, 4096, 4096, 0,
                                0, NULL, 0);

    /* Large RGB with independent blocks and piBP metadata. */
    unsigned char *pixels = (unsigned char *)malloc(128U * 128U * 3U);
    assert(pixels != NULL);
    fill_pattern(pixels, 128U * 128U * 3U, 3U);
    g_rgb_large = encode_memory(128, 128, 8, 2, pixels, 128U * 128U * 3U,
                                PIBP_FILTER_AUTO, NULL, 0, 4096, 0, 0,
                                0, NULL, 0);
    free(pixels);

    /* piBP-producing fixture explicitly with filter SUB. */
    pixels = (unsigned char *)malloc(64U * 64U * 3U);
    assert(pixels != NULL);
    fill_pattern(pixels, 64U * 64U * 3U, 5U);
    g_pibp = encode_memory(64, 64, 8, 2, pixels, 64U * 64U * 3U,
                           PIBP_FILTER_SUB, NULL, 0, 4096, 0, 0,
                           0, NULL, 0);
    free(pixels);

    pixels = (unsigned char *)malloc(64U * 64U * 3U);
    assert(pixels != NULL);
    fill_pattern(pixels, 64U * 64U * 3U, 9U);
    g_rgb_interlaced = encode_memory(64, 64, 8, 2, pixels,
                                     64U * 64U * 3U, PIBP_FILTER_NONE,
                                     NULL, 0, 4096, 4096, 1, 0, NULL, 0);
    free(pixels);

    /* 1-bit grayscale 16x8 image (two bytes per row). */
    unsigned char packed[16];
    memset(packed, 0xAA, sizeof(packed));
    packed[0] = 0x00; packed[1] = 0xFF;
    g_subbyte = encode_memory(16, 8, 1, 0, packed, sizeof(packed),
                              PIBP_FILTER_NONE, NULL, 0, 4096, 4096, 0,
                              0, NULL, 0);

    unsigned char *rgba = (unsigned char *)malloc(64U * 64U * 4U);
    unsigned char *frame = (unsigned char *)malloc(32U * 32U * 4U);
    assert(rgba != NULL && frame != NULL);
    fill_pattern(rgba, 64U * 64U * 4U, 21U);
    fill_pattern(frame, 32U * 32U * 4U, 23U);
    g_apng = encode_memory(64, 64, 8, 6, rgba, 64U * 64U * 4U,
                           PIBP_FILTER_SUB, NULL, 0, 4096, 0, 0, 1,
                           frame, 32U * 32U * 4U);
    free(rgba);
    free(frame);
}

static void
free_fixtures(void)
{
    free(g_rgb_small.data);
    free(g_rgb_large.data);
    free(g_rgb_interlaced.data);
    free(g_subbyte.data);
    free(g_apng.data);
    free(g_pibp.data);
}

static void
test_stream_read_fixtures(void)
{
    const struct ByteBuffer *fixtures[] = {
        &g_rgb_small, &g_rgb_large, &g_pibp, &g_rgb_interlaced,
        &g_subbyte, &g_apng
    };
    const size_t limits[] = { 1, 2, 7, 64, 4096, 0 };

    for (size_t f = 0; f < sizeof(fixtures) / sizeof(fixtures[0]); ++f) {
        const struct ByteBuffer *fixture = fixtures[f];
        pibp_structp base = pibp_create_read_struct();
        assert(base != NULL);
        pibp_infop base_info = pibp_create_info_struct(base);
        assert(base_info != NULL);
        assert(pibp_set_read_memory(base, fixture->data, fixture->size)
               == PIBP_OK);
        assert(pibp_read_info(base, base_info) == PIBP_OK);
        size_t base_size = 0;
        const uint8_t *base_pixels = pibp_get_image_data(base_info,
                                                         &base_size);
        assert(base_pixels != NULL && base_size != 0);
        const uint32_t base_width = pibp_get_width(base_info);
        const uint32_t base_height = pibp_get_height(base_info);
        const int base_animated = pibp_is_animated(base_info);
        const uint32_t base_frames = pibp_get_frame_count(base_info);
        const size_t base_pibp = pibp_get_pibp_chunk_count(base_info);
        const size_t base_chunks = pibp_get_chunk_count(base_info);

        if (fixture == &g_pibp || fixture == &g_apng) {
            assert(base_pibp > 0);
        }

        for (size_t l = 0; l < sizeof(limits) / sizeof(limits[0]); ++l) {
            const int random_limit = limits[l] == 0;
            const size_t limit = limits[l];
            struct ReadState rs;
            unsigned char *pixels = NULL;
            size_t pixel_size = 0;
            uint32_t width = 0, height = 0, frames = 0;
            int animated = 0;
            const pibp_error error = decode_stream_once(
                fixture->data, fixture->size, limit, random_limit, &rs,
                &pixels, &pixel_size, &width, &height, &animated, &frames);
            assert(error == PIBP_OK);
            assert(width == base_width && height == base_height);
            assert(animated == base_animated && frames == base_frames);
            assert(pixel_size == base_size);
            assert(memcmp(pixels, base_pixels, base_size) == 0);
            assert(rs.concurrent_calls == 0);
            assert(rs.in_callback == 0);
            assert(rs.max_capacity <= 64U * 1024U);
            if (fixture->size > 64U * 1024U) {
                assert(rs.max_capacity < fixture->size);
            }
            free(pixels);

            /* Compare metadata/chunks/frames with the baseline decode. */
            read_state_init(&rs, fixture->data, fixture->size, limits[l],
                            random_limit);
            pibp_structp read = pibp_create_read_struct();
            assert(read != NULL);
            pibp_infop info = pibp_create_info_struct(read);
            assert(info != NULL);
            assert(pibp_set_threads(read, 2) == PIBP_OK);
            assert(pibp_set_read_callback_stream(
                       read, stream_read_callback, &rs) == PIBP_OK);
            assert(pibp_read_info(read, info) == PIBP_OK);
            assert(pibp_get_pibp_chunk_count(info) == base_pibp);
            assert(pibp_get_chunk_count(info) == base_chunks);
            for (size_t c = 0; c < base_chunks; ++c) {
                char type[4], btype[4];
                pibp_chunk_location loc = PIBP_CHUNK_BEFORE_IDAT;
                pibp_chunk_location bloc = PIBP_CHUNK_BEFORE_IDAT;
                const uint8_t *data = NULL, *bdata = NULL;
                size_t size = 0, bsize = 0;
                assert(pibp_get_chunk_info(info, c, type, &loc, &data, &size)
                       == PIBP_OK);
                assert(pibp_get_chunk_info(base_info, c, btype, &bloc,
                                           &bdata, &bsize) == PIBP_OK);
                assert(memcmp(type, btype, 4) == 0);
                assert(loc == bloc && size == bsize);
                if (size != 0) {
                    assert(data != NULL && bdata != NULL);
                    assert(memcmp(data, bdata, size) == 0);
                }
            }
            if (base_animated) {
                assert(pibp_is_animated(info));
                assert(pibp_get_animation_plays(info)
                       == pibp_get_animation_plays(base_info));
                for (uint32_t i = 0; i < base_frames; ++i) {
                    pibp_frame_info a, b;
                    assert(pibp_get_frame_info(info, i, &a) == PIBP_OK);
                    assert(pibp_get_frame_info(base_info, i, &b) == PIBP_OK);
                    assert(memcmp(&a, &b, sizeof(a)) == 0);
                    size_t asz = 0, bsz = 0;
                    const uint8_t *ad = pibp_get_frame_data(info, i, &asz);
                    const uint8_t *bd = pibp_get_frame_data(base_info, i,
                                                            &bsz);
                    assert(asz == bsz);
                    if (asz != 0) {
                        assert(ad != NULL && bd != NULL);
                        assert(memcmp(ad, bd, asz) == 0);
                    }
                }
            }
            pibp_destroy_read_struct(&read);
        }
        pibp_destroy_read_struct(&base);

        /* Truncated input at parser boundaries must be an invalid PNG, and
           EOF at the exact end must succeed.  Small fixtures are cut at
           every byte offset; larger fixtures sample key boundaries and
           interior positions. */
        const size_t sample_cuts[] = {
            0, 1, 2, 7, 8, 9, 12, 16, 20, 32,
            fixture->size / 4U, fixture->size / 2U,
            fixture->size > 12 ? fixture->size - 12U : 0,
            fixture->size > 4 ? fixture->size - 4U : 0,
            fixture->size > 1 ? fixture->size - 1U : 0
        };
        const size_t cut_count = fixture->size <= 2048
            ? fixture->size
            : sizeof(sample_cuts) / sizeof(sample_cuts[0]);
        for (size_t ci = 0; ci < cut_count; ++ci) {
            const size_t cut = fixture->size <= 2048
                ? ci : sample_cuts[ci];
            struct ReadState rs;
            unsigned char *pixels = NULL;
            size_t pixel_size = 0;
            uint32_t width = 0, height = 0, frames = 0;
            int animated = 0;
            const pibp_error error = decode_stream_once(
                fixture->data, cut, 7, 0, &rs, &pixels, &pixel_size,
                &width, &height, &animated, &frames);
            assert(error == PIBP_INVALID_PNG);
            free(pixels);
        }

        /* Trailing bytes after IEND are rejected. */
        unsigned char *trailing = (unsigned char *)malloc(fixture->size + 1);
        assert(trailing != NULL);
        memcpy(trailing, fixture->data, fixture->size);
        trailing[fixture->size] = 0;
        struct ReadState rs;
        unsigned char *pixels = NULL;
        size_t pixel_size = 0;
        uint32_t width = 0, height = 0, frames = 0;
        int animated = 0;
        assert(decode_stream_once(trailing, fixture->size + 1, 1, 0, &rs,
                                  &pixels, &pixel_size, &width, &height,
                                  &animated, &frames) == PIBP_INVALID_PNG);
        free(pixels);
        free(trailing);
    }
}

static void
test_stream_write_fixtures(void)
{
    unsigned char *rgb = (unsigned char *)malloc(128U * 128U * 3U);
    unsigned char *inter = (unsigned char *)malloc(64U * 64U * 3U);
    unsigned char *rgba = (unsigned char *)malloc(64U * 64U * 4U);
    unsigned char *frame = (unsigned char *)malloc(32U * 32U * 4U);
    unsigned char packed[16];
    assert(rgb != NULL && inter != NULL && rgba != NULL && frame != NULL);
    fill_pattern(rgb, 128U * 128U * 3U, 31U);
    fill_pattern(inter, 64U * 64U * 3U, 37U);
    fill_pattern(rgba, 64U * 64U * 4U, 41U);
    fill_pattern(frame, 32U * 32U * 4U, 43U);
    memset(packed, 0xA5, sizeof(packed));
    const pibp_filter multi[] = {
        PIBP_FILTER_NONE, PIBP_FILTER_SUB, PIBP_FILTER_PAETH
    };
    const size_t limits[] = { 1, 2, 7, 64, 4096, 0 };

    for (int scenario = 0; scenario < 6; ++scenario) {
        for (size_t l = 0; l < sizeof(limits) / sizeof(limits[0]); ++l) {
            const int random_limit = limits[l] == 0;
            const size_t limit = limits[l];
            struct ByteBuffer memory;
            struct ByteBuffer streamed;
            switch (scenario) {
                case 0:
                    memory = encode_memory(128, 128, 8, 2, rgb,
                                           128U * 128U * 3U,
                                           PIBP_FILTER_AUTO, NULL, 0,
                                           4096, 0, 0, 0, NULL, 0);
                    streamed = encode_stream(128, 128, 8, 2, rgb,
                                             128U * 128U * 3U,
                                             PIBP_FILTER_AUTO, NULL, 0,
                                             4096, 0, 0, 0, NULL, 0,
                                             limit, random_limit);
                    break;
                case 1:
                    memory = encode_memory(128, 128, 8, 2, rgb,
                                           128U * 128U * 3U,
                                           PIBP_FILTER_NONE, multi, 3,
                                           4096, 0, 0, 0, NULL, 0);
                    streamed = encode_stream(128, 128, 8, 2, rgb,
                                             128U * 128U * 3U,
                                             PIBP_FILTER_NONE, multi, 3,
                                             4096, 0, 0, 0, NULL, 0,
                                             limit, random_limit);
                    break;
                case 2:
                    memory = encode_memory(64, 64, 8, 2, inter,
                                           64U * 64U * 3U,
                                           PIBP_FILTER_NONE, NULL, 0,
                                           4096, 4096, 1, 0, NULL, 0);
                    streamed = encode_stream(64, 64, 8, 2, inter,
                                             64U * 64U * 3U,
                                             PIBP_FILTER_NONE, NULL, 0,
                                             4096, 4096, 1, 0, NULL, 0,
                                             limit, random_limit);
                    break;
                case 3:
                    memory = encode_memory(16, 8, 1, 0, packed,
                                           sizeof(packed),
                                           PIBP_FILTER_NONE, NULL, 0,
                                           4096, 4096, 0, 0, NULL, 0);
                    streamed = encode_stream(16, 8, 1, 0, packed,
                                             sizeof(packed),
                                             PIBP_FILTER_NONE, NULL, 0,
                                             4096, 4096, 0, 0, NULL, 0,
                                             limit, random_limit);
                    break;
                case 4:
                    memory = encode_memory(64, 64, 8, 6, rgba,
                                           64U * 64U * 4U,
                                           PIBP_FILTER_SUB, NULL, 0,
                                           4096, 0, 0, 1, frame,
                                           32U * 32U * 4U);
                    streamed = encode_stream(64, 64, 8, 6, rgba,
                                             64U * 64U * 4U,
                                             PIBP_FILTER_SUB, NULL, 0,
                                             4096, 0, 0, 1, frame,
                                             32U * 32U * 4U,
                                             limit, random_limit);
                    break;
                default:
                    memory = encode_memory(128, 128, 8, 2, rgb,
                                           128U * 128U * 3U,
                                           PIBP_FILTER_AUTO, NULL, 0,
                                           128U * 1024U, 128U * 1024U,
                                           0, 0, NULL, 0);
                    streamed = encode_stream(128, 128, 8, 2, rgb,
                                             128U * 128U * 3U,
                                             PIBP_FILTER_AUTO, NULL, 0,
                                             128U * 1024U, 128U * 1024U,
                                             0, 0, NULL, 0,
                                             limit, random_limit);
                    break;
            }
            assert(memory.size == streamed.size);
            assert(memcmp(memory.data, streamed.data, memory.size) == 0);
            free(memory.data);
            free(streamed.data);
        }
    }
    free(rgb);
    free(inter);
    free(rgba);
    free(frame);
}

static void
test_stream_read_errors(void)
{
    struct ReadState rs;

    /* Explicit callback error at first call and mid-stream. */
    for (long fail_call = 1; fail_call <= 8; ++fail_call) {
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 1, 0);
        rs.fail_on_call = fail_call;
        rs.fail_error = PIBP_IO_ERROR;
        rs.fail_message = "stream read failure";
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(pibp_get_error(read) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(read), "stream read failure")
               == 0);
        assert(pibp_read_image(read, info) != PIBP_OK);
        pibp_destroy_read_struct(&read);
    }

    /* Custom valid error code propagation. */
    const pibp_error custom_errors[] = {
        PIBP_ERROR, PIBP_INVALID_ARGUMENT, PIBP_INVALID_PNG,
        PIBP_UNSUPPORTED_FEATURE, PIBP_OUT_OF_MEMORY, PIBP_IO_ERROR
    };
    for (size_t i = 0; i < sizeof(custom_errors) / sizeof(custom_errors[0]);
         ++i) {
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 2, 0);
        rs.fail_on_call = 1;
        rs.fail_error = custom_errors[i];
        rs.fail_message = "custom stream error";
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == custom_errors[i]);
        assert(pibp_get_error(read) == custom_errors[i]);
        assert(strcmp(pibp_get_error_message(read), "custom stream error")
               == 0);
        pibp_destroy_read_struct(&read);
    }

    /* Invalid/unknown error code maps to PIBP_ERROR. */
    {
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 2, 0);
        rs.fail_on_call = 1;
        rs.fail_invalid_code = 1;
        rs.fail_message = "bad stream error code";
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_ERROR);
        assert(pibp_get_error(read) == PIBP_ERROR);
        assert(strcmp(pibp_get_error_message(read),
                      "bad stream error code") == 0);
        pibp_destroy_read_struct(&read);
    }

    {
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 2, 0);
        rs.fail_over_return = 1;
        rs.fail_message = "over-return";
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(read), "over-return") == 0);
        pibp_destroy_read_struct(&read);
    }

    /* Truncated/empty input and bad CRC. */
    {
        read_state_init(&rs, g_rgb_small.data, 0, 1, 0);
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_INVALID_PNG);
        pibp_destroy_read_struct(&read);

        unsigned char *bad = (unsigned char *)malloc(g_rgb_small.size);
        assert(bad != NULL);
        memcpy(bad, g_rgb_small.data, g_rgb_small.size);
        bad[g_rgb_small.size - 1] ^= 0x01U;
        read_state_init(&rs, bad, g_rgb_small.size, 1, 0);
        read = pibp_create_read_struct();
        info = pibp_create_info_struct(read);
        assert(read != NULL && info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_INVALID_PNG);
        pibp_destroy_read_struct(&read);
        free(bad);
    }

    /* Callback error while probing for trailing data after IEND. */
    {
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 0, 0);
        rs.fail_on_call = 2;
        rs.fail_error = PIBP_IO_ERROR;
        rs.fail_message = "trailing probe error";
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(read),
                      "trailing probe error") == 0);
        pibp_destroy_read_struct(&read);
    }

    /* Context reuse after failure. */
    {
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 1, 0);
        rs.fail_on_call = 1;
        rs.fail_error = PIBP_IO_ERROR;
        rs.fail_message = "first try fails";
        pibp_structp read = pibp_create_read_struct();
        assert(read != NULL);
        pibp_infop info = pibp_create_info_struct(read);
        assert(info != NULL);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 1, 0);
        assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
               == PIBP_OK);
        assert(pibp_get_error(read) == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_OK);
        assert(pibp_read_image(read, info) == PIBP_OK);
        assert(pibp_read_end(read) == PIBP_OK);
        pibp_destroy_read_struct(&read);
    }
}

static void
test_stream_write_errors(void)
{
    unsigned char pixels[4 * 4 * 3];
    fill_pattern(pixels, sizeof(pixels), 55U);
    const size_t limits[] = { 1, 2, 7, 64, 4096 };

    /* Zero-byte write for a non-empty request fails without looping. */
    for (size_t l = 0; l < sizeof(limits) / sizeof(limits[0]); ++l) {
        struct WriteState ws;
        write_state_init(&ws, limits[l], 0);
        ws.fail_zero_write = 1;
        ws.fail_message = "zero write progress";
        pibp_structp write = pibp_create_write_struct();
        assert(write != NULL);
        pibp_infop info = pibp_create_info_struct(write);
        assert(info != NULL);
        assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
        assert(pibp_set_write_callback_stream(write,
                                              stream_write_callback, &ws)
               == PIBP_OK);
        assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(write), "zero write progress")
               == 0);
        assert(pibp_write_end(write) == PIBP_ERROR);
        /* Reuse the context after failure. */
        assert(pibp_set_write_memory(write) == PIBP_OK);
        assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_OK);
        assert(pibp_write_end(write) == PIBP_OK);
        pibp_destroy_write_struct(&write);
        write_state_free(&ws);
    }

    const pibp_error custom_errors[] = {
        PIBP_ERROR, PIBP_INVALID_ARGUMENT, PIBP_INVALID_PNG,
        PIBP_UNSUPPORTED_FEATURE, PIBP_OUT_OF_MEMORY, PIBP_IO_ERROR
    };
    for (size_t i = 0; i < sizeof(custom_errors) / sizeof(custom_errors[0]);
         ++i) {
        for (long fail_call = 1; fail_call <= 3; ++fail_call) {
            struct WriteState ws;
            write_state_init(&ws, 3, 0);
            ws.fail_on_call = fail_call;
            ws.fail_error = custom_errors[i];
            ws.fail_message = "stream write failure";
            pibp_structp write = pibp_create_write_struct();
            assert(write != NULL);
            pibp_infop info = pibp_create_info_struct(write);
            assert(info != NULL);
            assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
            assert(pibp_set_write_callback_stream(
                       write, stream_write_callback, &ws) == PIBP_OK);
            assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
            assert(pibp_set_image_data(info, pixels, sizeof(pixels))
                   == PIBP_OK);
            assert(pibp_write_info(write, info) == PIBP_OK);
            assert(pibp_write_image(write, info) == custom_errors[i]);
            assert(pibp_get_error(write) == custom_errors[i]);
            assert(strcmp(pibp_get_error_message(write),
                          "stream write failure") == 0);
            pibp_destroy_write_struct(&write);
            write_state_free(&ws);
        }
    }

    /* Invalid error code maps to PIBP_ERROR; over-return maps to I/O error. */
    {
        struct WriteState ws;
        write_state_init(&ws, 3, 0);
        ws.fail_on_call = 1;
        ws.fail_invalid_code = 1;
        ws.fail_message = "invalid write code";
        pibp_structp write = pibp_create_write_struct();
        assert(write != NULL);
        pibp_infop info = pibp_create_info_struct(write);
        assert(info != NULL);
        assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
        assert(pibp_set_write_callback_stream(write,
                                              stream_write_callback, &ws)
               == PIBP_OK);
        assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_ERROR);
        assert(strcmp(pibp_get_error_message(write), "invalid write code")
               == 0);
        pibp_destroy_write_struct(&write);
        write_state_free(&ws);
    }
    {
        struct WriteState ws;
        write_state_init(&ws, 3, 0);
        ws.fail_over_return = 1;
        ws.fail_message = "write over-return";
        pibp_structp write = pibp_create_write_struct();
        assert(write != NULL);
        pibp_infop info = pibp_create_info_struct(write);
        assert(info != NULL);
        assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
        assert(pibp_set_write_callback_stream(write,
                                              stream_write_callback, &ws)
               == PIBP_OK);
        assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(write), "write over-return")
               == 0);
        pibp_destroy_write_struct(&write);
        write_state_free(&ws);
    }

    /* Callback fills the message buffer without a NUL terminator. */
    {
        struct WriteState ws;
        write_state_init(&ws, 3, 0);
        ws.fail_on_call = 1;
        ws.fail_error = PIBP_IO_ERROR;
        ws.fill_message = 1;
        pibp_structp write = pibp_create_write_struct();
        assert(write != NULL);
        pibp_infop info = pibp_create_info_struct(write);
        assert(info != NULL);
        assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
        assert(pibp_set_write_callback_stream(write,
                                              stream_write_callback, &ws)
               == PIBP_OK);
        assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(strlen(pibp_get_error_message(write)) == 255);
        pibp_destroy_write_struct(&write);
        write_state_free(&ws);
    }

    /* Failure after a prefix of valid output leaves partial bytes and fails
       cleanly without hanging. */
    {
        struct WriteState ws;
        write_state_init(&ws, 1, 0);
        ws.fail_after_bytes = 0;
        ws.fail_after_bytes_limit = 10;
        ws.fail_error = PIBP_IO_ERROR;
        ws.fail_message = "write stopped after prefix";
        pibp_structp write = pibp_create_write_struct();
        assert(write != NULL);
        pibp_infop info = pibp_create_info_struct(write);
        assert(info != NULL);
        assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
        assert(pibp_set_write_callback_stream(write,
                                              stream_write_callback, &ws)
               == PIBP_OK);
        assert(pibp_set_ihdr(info, 4, 4, 8, 2, 0, 0, 0) == PIBP_OK);
        assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(write),
                      "write stopped after prefix") == 0);
        assert(ws.size == 10);
        pibp_destroy_write_struct(&write);
        write_state_free(&ws);
    }
}

static void
test_stream_registration(void)
{
    pibp_structp read = pibp_create_read_struct();
    pibp_structp write = pibp_create_write_struct();
    assert(read != NULL && write != NULL);
    struct ReadState rs;
    read_state_init(&rs, g_rgb_small.data, g_rgb_small.size, 7, 0);
    assert(pibp_set_read_callback_stream(read, NULL, &rs)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_write_callback_stream(write, NULL, &rs)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_read_callback_stream(read, stream_read_callback, &rs)
           == PIBP_OK);
    assert(pibp_get_io_ptr(read) == &rs);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_set_read_callback_stream(NULL, stream_read_callback, &rs)
           == PIBP_INVALID_ARGUMENT);
    /* Read and write configuration are independent. */
    struct WriteState ws;
    write_state_init(&ws, 7, 0);
    assert(pibp_set_write_callback_stream(write, stream_write_callback, &ws)
           == PIBP_OK);
    assert(pibp_get_io_ptr(write) == &ws);
    pibp_destroy_read_struct(&read);
    pibp_destroy_write_struct(&write);
    write_state_free(&ws);
}

int
main(void)
{
    make_fixtures();
    test_stream_read_fixtures();
    test_stream_write_fixtures();
    test_stream_read_errors();
    test_stream_write_errors();
    test_stream_registration();
    free_fixtures();
    puts("streaming callback tests passed");
    return 0;
}
