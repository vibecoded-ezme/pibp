#include "pibp.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

struct Buffer
{
    unsigned char *data;
    size_t size;
};

struct Chunk
{
    char type[5];
    const unsigned char *data;
    uint32_t length;
};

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

static void
make_pixels(unsigned char *pixels, uint32_t width, uint32_t height,
            uint32_t channels, uint32_t seed)
{
    uint32_t value = seed;
    for (size_t i = 0; i < (size_t)width * height * channels; ++i) {
        value = value * 1664525U + 1013904223U;
        pixels[i] = (unsigned char)(value >> 24U);
    }
}

static size_t
parse_chunks(const struct Buffer *png, struct Chunk *chunks, size_t cap)
{
    static const unsigned char sig[8] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a
    };
    assert(png->size >= sizeof(sig));
    assert(memcmp(png->data, sig, sizeof(sig)) == 0);
    size_t offset = 8;
    size_t count = 0;
    int saw_iend = 0;
    while (offset + 12 <= png->size) {
        const unsigned char *p = png->data + offset;
        const uint32_t length = (uint32_t)p[0] << 24U
            | (uint32_t)p[1] << 16U | (uint32_t)p[2] << 8U | p[3];
        assert((size_t)length <= png->size - offset - 12);
        assert(count < cap);
        struct Chunk *chunk = &chunks[count++];
        memcpy(chunk->type, p + 4, 4);
        chunk->type[4] = '\0';
        chunk->length = length;
        chunk->data = p + 8;
        const uint32_t stored_crc = (uint32_t)p[8 + length] << 24U
            | (uint32_t)p[9 + length] << 16U
            | (uint32_t)p[10 + length] << 8U
            | p[11 + length];
        assert(crc32_bytes(p + 4, (size_t)length + 4) == stored_crc);
        if (memcmp(chunk->type, "IEND", 4) == 0) {
            assert(length == 0);
            saw_iend = 1;
            offset += 12;
            break;
        }
        offset += 12 + length;
    }
    assert(saw_iend);
    assert(offset == png->size);
    return count;
}

static size_t
count_chunk_type(const struct Chunk *chunks, size_t count, const char *type)
{
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        if (memcmp(chunks[i].type, type, 4) == 0) {
            ++n;
        }
    }
    return n;
}

static void
assert_only_pibp_differs(const struct Buffer *enabled,
                         const struct Buffer *disabled)
{
    struct Chunk a[256];
    struct Chunk b[256];
    const size_t na = parse_chunks(enabled, a, 256);
    const size_t nb = parse_chunks(disabled, b, 256);
    assert(count_chunk_type(a, na, "piBP") == 1);
    assert(count_chunk_type(b, nb, "piBP") == 0);
    size_t ia = 0;
    size_t ib = 0;
    for (;;) {
        while (ia < na && memcmp(a[ia].type, "piBP", 4) == 0) {
            ++ia;
        }
        while (ib < nb && memcmp(b[ib].type, "piBP", 4) == 0) {
            ++ib;
        }
        if (ia == na || ib == nb) {
            assert(ia == na && ib == nb);
            break;
        }
        assert(memcmp(a[ia].type, b[ib].type, 4) == 0);
        assert(a[ia].length == b[ib].length);
        if (a[ia].length != 0) {
            assert(memcmp(a[ia].data, b[ib].data, a[ia].length) == 0);
        }
        ++ia;
        ++ib;
    }
}

static void
assert_buffers_equal(const struct Buffer *a, const struct Buffer *b)
{
    assert(a->size == b->size);
    assert(memcmp(a->data, b->data, a->size) == 0);
}

static void
decode_check(const struct Buffer *png, const unsigned char *pixels,
             size_t pixel_size, int expect_animated, int expect_pibp)
{
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);
    assert(pibp_set_threads(read, 2) == PIBP_OK);
    assert(pibp_set_read_memory(read, png->data, png->size) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    assert(pibp_read_image(read, info) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);
    assert(pibp_is_animated(info) == expect_animated);
    if (expect_pibp >= 0) {
        assert((pibp_get_pibp_chunk_count(info) != 0) == (expect_pibp != 0));
    }
    size_t size = 0;
    const uint8_t *decoded = pibp_get_image_data(info, &size);
    assert(decoded != NULL);
    assert(size == pixel_size);
    assert(memcmp(decoded, pixels, pixel_size) == 0);
    if (expect_animated) {
        assert(pibp_get_frame_count(info) == 3);
        assert(pibp_get_animation_plays(info) == 4);
        uint32_t frames = pibp_get_frame_count(info);
        for (size_t i = 0; i < frames; ++i) {
            pibp_frame_info frame;
            assert(pibp_get_frame_info(info, i, &frame) == PIBP_OK);
            size_t frame_size = 0;
            const uint8_t *frame_data = pibp_get_frame_data(info, i,
                                                            &frame_size);
            assert(frame_data != NULL);
            assert(frame_size == frame.row_bytes * frame.height);
        }
    }
    pibp_destroy_read_struct(&read);
}

struct EncodeOptions
{
    int setter; /* -1 = do not call setter, otherwise value passed */
    size_t threads;
    size_t block_size;
    size_t cutoff;
    int interlace;
    int extra_chunks;
};

struct Encoded
{
    struct Buffer png;
    size_t output_chunks;
};

static struct Encoded
encode_rgb(const unsigned char *pixels, uint32_t width, uint32_t height,
           const struct EncodeOptions *cfg)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, cfg->threads) == PIBP_OK);
    assert(pibp_set_block_size(write, cfg->block_size) == PIBP_OK);
    assert(pibp_set_cutoff(write, cfg->cutoff) == PIBP_OK);
    assert(pibp_set_interlace(write, cfg->interlace) == PIBP_OK);
    if (cfg->setter >= 0) {
        assert(pibp_set_pibp_output(write, cfg->setter) == PIBP_OK);
        assert(pibp_get_error(write) == PIBP_OK);
    }
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels,
                               (size_t)width * height * 3U) == PIBP_OK);
    if (cfg->extra_chunks) {
        const char before[4] = { 't', 'E', 'X', 't' };
        const char after[4] = { 't', 'E', 'X', 't' };
        assert(pibp_set_chunk(info, before, "before", 6,
                              PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
        assert(pibp_set_chunk(info, after, "after", 5,
                              PIBP_CHUNK_AFTER_IDAT) == PIBP_OK);
    }
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    struct Encoded result;
    result.output_chunks = pibp_get_output_chunks(info);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    result.png.data = (unsigned char *)malloc(size);
    assert(result.png.data != NULL);
    memcpy(result.png.data, data, size);
    result.png.size = size;
    pibp_destroy_write_struct(&write);
    return result;
}

static struct Encoded
encode_apng(const unsigned char *rgba, uint32_t width, uint32_t height,
            int setter, int interlace)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_block_size(write, 4096) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);
    assert(pibp_set_interlace(write, interlace) == PIBP_OK);
    if (setter >= 0) {
        assert(pibp_set_pibp_output(write, setter) == PIBP_OK);
        assert(pibp_get_error(write) == PIBP_OK);
    }
    assert(pibp_set_ihdr(info, width, height, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, rgba,
                               (size_t)width * height * 4U) == PIBP_OK);
    assert(pibp_set_animation_control(info, 3, 4) == PIBP_OK);

    pibp_frame_info frame;
    memset(&frame, 0, sizeof(frame));
    frame.width = width;
    frame.height = height;
    frame.delay_num = 1;
    frame.delay_den = 10;
    frame.is_default_image = 1;
    assert(pibp_add_frame(info, &frame, NULL, 0) == PIBP_OK);

    unsigned char frame_pixels[8 * 8 * 4];
    for (int f = 0; f < 2; ++f) {
        for (size_t i = 0; i < sizeof(frame_pixels); i += 4) {
            frame_pixels[i] = (unsigned char)(f == 0 ? 255 : 0);
            frame_pixels[i + 1] = (unsigned char)(f == 0 ? 0 : 255);
            frame_pixels[i + 2] = 128;
            frame_pixels[i + 3] = 255;
        }
        memset(&frame, 0, sizeof(frame));
        frame.width = 8;
        frame.height = 8;
        frame.x_offset = (uint32_t)(f * 8);
        frame.y_offset = 0;
        frame.delay_num = 1;
        frame.delay_den = 10;
        frame.dispose_op = 1;
        frame.blend_op = 1;
        frame.row_bytes = 32;
        assert(pibp_add_frame(info, &frame, frame_pixels,
                              sizeof(frame_pixels)) == PIBP_OK);
    }
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    struct Encoded result;
    result.output_chunks = pibp_get_output_chunks(info);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    result.png.data = (unsigned char *)malloc(size);
    assert(result.png.data != NULL);
    memcpy(result.png.data, data, size);
    result.png.size = size;
    pibp_destroy_write_struct(&write);
    return result;
}

static void
test_default_enable_and_disable(void)
{
    const uint32_t width = 128;
    const uint32_t height = 128;
    const size_t pixel_size = (size_t)width * height * 3U;
    unsigned char *pixels = (unsigned char *)malloc(pixel_size);
    assert(pixels != NULL);
    make_pixels(pixels, width, height, 3, 123);

    struct EncodeOptions options = { -1, 4, 4096, 0, 0, 0 };
    struct Encoded def = encode_rgb(pixels, width, height, &options);
    options.setter = 1;
    struct Encoded enabled = encode_rgb(pixels, width, height, &options);
    struct Buffer enabled_png = enabled.png;

    struct Chunk enabled_chunks[256];
    const size_t enabled_count = parse_chunks(&enabled_png, enabled_chunks,
                                              256);
    assert(count_chunk_type(enabled_chunks, enabled_count, "piBP") == 1);
    assert(count_chunk_type(enabled_chunks, enabled_count, "IDAT") > 1);
    assert(enabled.output_chunks > 1);
    assert_buffers_equal(&def.png, &enabled_png);

    options.setter = 0;
    struct Encoded disabled = encode_rgb(pixels, width, height, &options);
    struct Chunk disabled_chunks[256];
    const size_t disabled_count = parse_chunks(&disabled.png,
                                               disabled_chunks, 256);
    assert(count_chunk_type(disabled_chunks, disabled_count, "piBP") == 0);
    const size_t disabled_idats = count_chunk_type(
        disabled_chunks, disabled_count, "IDAT");
    assert(disabled_idats == count_chunk_type(
               enabled_chunks, enabled_count, "IDAT"));
    assert(disabled_idats > 1);
    assert(disabled.output_chunks == enabled.output_chunks);
    assert_only_pibp_differs(&enabled_png, &disabled.png);
    decode_check(&disabled.png, pixels, pixel_size, 0, 0);
    decode_check(&enabled_png, pixels, pixel_size, 0, 1);

    // Multiple threads still use the same independent-group output when
    // metadata is disabled.
    options.threads = 1;
    options.setter = 0;
    struct Encoded single_thread = encode_rgb(pixels, width, height,
                                              &options);
    assert_buffers_equal(&disabled.png, &single_thread.png);
    assert(single_thread.output_chunks == disabled.output_chunks);

    free(single_thread.png.data);
    free(disabled.png.data);
    free(enabled_png.data);
    free(def.png.data);
    free(pixels);
}

static void
test_single_and_interlaced_modes(void)
{
    unsigned char small[8 * 8 * 3];
    make_pixels(small, 8, 8, 3, 7);
    struct EncodeOptions single = { -1, 2, 128U * 1024U, 128U * 1024U, 0, 0 };
    struct Encoded single_default = encode_rgb(small, 8, 8, &single);
    single.setter = 0;
    struct Encoded single_disabled = encode_rgb(small, 8, 8, &single);
    single.setter = 1;
    struct Encoded single_enabled = encode_rgb(small, 8, 8, &single);
    assert_buffers_equal(&single_default.png, &single_disabled.png);
    assert_buffers_equal(&single_default.png, &single_enabled.png);
    struct Chunk chunks[32];
    const size_t count = parse_chunks(&single_default.png, chunks, 32);
    assert(count_chunk_type(chunks, count, "piBP") == 0);
    assert(count_chunk_type(chunks, count, "IDAT") == 1);
    decode_check(&single_default.png, small, sizeof(small), 0, 0);

    unsigned char *large = (unsigned char *)malloc(128U * 128U * 3U);
    assert(large != NULL);
    make_pixels(large, 128, 128, 3, 9);
    struct EncodeOptions inter = { -1, 4, 4096, 0, 1, 0 };
    struct Encoded inter_default = encode_rgb(large, 128, 128, &inter);
    inter.setter = 0;
    struct Encoded inter_disabled = encode_rgb(large, 128, 128, &inter);
    assert_buffers_equal(&inter_default.png, &inter_disabled.png);
    const size_t inter_count = parse_chunks(&inter_default.png, chunks, 32);
    assert(count_chunk_type(chunks, inter_count, "piBP") == 0);
    assert(count_chunk_type(chunks, inter_count, "IDAT") == 1);
    decode_check(&inter_default.png, large, 128U * 128U * 3U, 0, 0);

    // Ancillary chunks survive unchanged when piBP metadata is disabled.
    struct EncodeOptions chunks_cfg = { -1, 4, 4096, 0, 0, 1 };
    struct Encoded with_chunks = encode_rgb(large, 128, 128, &chunks_cfg);
    chunks_cfg.setter = 0;
    struct Encoded without_pibp = encode_rgb(large, 128, 128, &chunks_cfg);
    assert_only_pibp_differs(&with_chunks.png, &without_pibp.png);
    decode_check(&without_pibp.png, large, 128U * 128U * 3U, 0, 0);

    free(without_pibp.png.data);
    free(with_chunks.png.data);
    free(inter_disabled.png.data);
    free(inter_default.png.data);
    free(single_enabled.png.data);
    free(single_disabled.png.data);
    free(single_default.png.data);
    free(large);
}

static void
test_apng(void)
{
    const uint32_t width = 128;
    const uint32_t height = 128;
    const size_t pixel_size = (size_t)width * height * 4U;
    unsigned char *rgba = (unsigned char *)malloc(pixel_size);
    assert(rgba != NULL);
    make_pixels(rgba, width, height, 4, 31);

    struct Encoded enabled = encode_apng(rgba, width, height, -1, 0);
    struct Encoded disabled = encode_apng(rgba, width, height, 0, 0);
    struct Chunk enabled_chunks[256];
    struct Chunk disabled_chunks[256];
    const size_t enabled_count = parse_chunks(&enabled.png, enabled_chunks,
                                              256);
    const size_t disabled_count = parse_chunks(&disabled.png,
                                               disabled_chunks, 256);
    assert(count_chunk_type(enabled_chunks, enabled_count, "piBP") == 1);
    assert(count_chunk_type(disabled_chunks, disabled_count, "piBP") == 0);
    assert(count_chunk_type(disabled_chunks, disabled_count, "acTL") == 1);
    assert(count_chunk_type(disabled_chunks, disabled_count, "fcTL") == 3);
    assert(count_chunk_type(disabled_chunks, disabled_count, "fdAT") >= 2);
    assert(count_chunk_type(disabled_chunks, disabled_count, "IDAT") > 1);
    assert_only_pibp_differs(&enabled.png, &disabled.png);
    decode_check(&disabled.png, rgba, pixel_size, 1, 0);
    decode_check(&enabled.png, rgba, pixel_size, 1, 1);

    // Interlaced APNG never emits piBP; disabling is byte-identical.
    struct Encoded inter_enabled = encode_apng(rgba, width, height, -1, 1);
    struct Encoded inter_disabled = encode_apng(rgba, width, height, 0, 1);
    assert_buffers_equal(&inter_enabled.png, &inter_disabled.png);
    const size_t inter_count = parse_chunks(&inter_enabled.png,
                                            enabled_chunks, 256);
    assert(count_chunk_type(enabled_chunks, inter_count, "piBP") == 0);
    decode_check(&inter_disabled.png, rgba, pixel_size, 1, 0);

    free(inter_disabled.png.data);
    free(inter_enabled.png.data);
    free(disabled.png.data);
    free(enabled.png.data);
    free(rgba);
}

static size_t
sink_write(pibp_structp pibp, const void *buffer, size_t length)
{
    struct Buffer *sink = (struct Buffer *)pibp_get_io_ptr(pibp);
    assert(sink != NULL);
    size_t take = length;
    if (take > 97) {
        take = 97;
    }
    if (take > 200000U - sink->size) {
        take = 200000U - sink->size;
    }
    memcpy(sink->data + sink->size, buffer, take);
    sink->size += take;
    return take;
}

static void
test_file_and_callback_output(const struct Buffer *reference)
{
    const uint32_t width = 128;
    const uint32_t height = 128;
    const size_t pixel_size = (size_t)width * height * 3U;
    unsigned char *pixels = (unsigned char *)malloc(pixel_size);
    assert(pixels != NULL);
    make_pixels(pixels, width, height, 3, 77);

    char path[256];
    snprintf(path, sizeof(path), "/tmp/pibp-api-pibp-output-%ld.png",
             (long)getpid());
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 4) == PIBP_OK);
    assert(pibp_set_block_size(write, 4096) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    assert(pibp_init_io(write, path) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);

    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    assert(fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length > 0);
    assert(fseek(file, 0, SEEK_SET) == 0);
    struct Buffer file_png;
    file_png.size = (size_t)length;
    file_png.data = (unsigned char *)malloc(file_png.size);
    assert(file_png.data != NULL);
    assert(fread(file_png.data, 1, file_png.size, file) == file_png.size);
    fclose(file);
    remove(path);
    assert_buffers_equal(&file_png, reference);
    decode_check(&file_png, pixels, pixel_size, 0, 0);

    // Callback output with partial writes.
    struct Buffer sink;
    sink.data = (unsigned char *)malloc(200000U);
    sink.size = 0;
    assert(sink.data != NULL);
    write = pibp_create_write_struct();
    assert(write != NULL);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 4) == PIBP_OK);
    assert(pibp_set_block_size(write, 4096) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    assert(pibp_set_write_callback(write, sink_write, &sink) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);

    // Re-encode via memory to compare exact callback bytes.
    struct EncodeOptions options = { 0, 4, 4096, 0, 0, 0 };
    struct Encoded memory = encode_rgb(pixels, width, height, &options);
    assert(sink.size == memory.png.size);
    assert(memcmp(sink.data, memory.png.data, sink.size) == 0);
    struct Chunk chunks[256];
    const size_t count = parse_chunks(&memory.png, chunks, 256);
    assert(count_chunk_type(chunks, count, "piBP") == 0);
    assert(count_chunk_type(chunks, count, "IDAT") > 1);

    free(memory.png.data);
    free(sink.data);
    free(file_png.data);
    free(pixels);
}

static void
test_setter_validation_and_lifecycle(void)
{
    // Null and non-write contexts are rejected; a null context has no state
    // on which to record an error.
    assert(pibp_set_pibp_output(NULL, 0) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_pibp_output(NULL, 1) == PIBP_INVALID_ARGUMENT);

    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_pibp_output(read, 0) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(read) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error_message(read)[0] != '\0');
    assert(pibp_set_threads(read, 1) == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_get_error_message(read)[0] == '\0');
    pibp_destroy_read_struct(&read);
    assert(read == NULL);

    const uint32_t width = 64;
    const uint32_t height = 64;
    const size_t pixel_size = (size_t)width * height * 3U;
    unsigned char *pixels = (unsigned char *)malloc(pixel_size);
    assert(pixels != NULL);
    make_pixels(pixels, width, height, 3, 101);

    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(write, 3) == PIBP_OK);
    assert(pibp_set_block_size(write, 4096) == PIBP_OK);
    assert(pibp_set_cutoff(write, 0) == PIBP_OK);

    // Any nonzero value enables metadata; zero disables it.
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_set_pibp_output(write, 2) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_set_pibp_output(write, -1) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_set_pibp_output(write, 1) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);

    // Setting does not invalidate current image metadata/info handle.
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    assert(pibp_get_width(info) == width);
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_get_width(info) == width);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);

    // Changing between pibp_write_info() and pibp_write_image() applies
    // to that write.
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t first_size = 0;
    const uint8_t *first_data = pibp_get_output_data(info, &first_size);
    assert(first_data != NULL && first_size != 0);
    struct Buffer first;
    first.data = (unsigned char *)malloc(first_size);
    assert(first.data != NULL);
    memcpy(first.data, first_data, first_size);
    first.size = first_size;
    struct Chunk chunks[128];
    size_t count = parse_chunks(&first, chunks, 128);
    assert(count_chunk_type(chunks, count, "piBP") == 0);
    assert(count_chunk_type(chunks, count, "IDAT") > 1);
    assert(pibp_get_width(info) == width);
    assert(pibp_get_output_bytes(info) == first_size);

    // A setting change after a write applies to the next write and does not
    // retroactively alter the already generated output.
    assert(pibp_set_pibp_output(write, 1) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t second_size = 0;
    const uint8_t *second_data = pibp_get_output_data(info, &second_size);
    assert(second_data != NULL && second_size != 0);
    struct Buffer second;
    second.data = (unsigned char *)malloc(second_size);
    assert(second.data != NULL);
    memcpy(second.data, second_data, second_size);
    second.size = second_size;
    count = parse_chunks(&second, chunks, 128);
    assert(count_chunk_type(chunks, count, "piBP") == 1);
    count = parse_chunks(&first, chunks, 128);
    assert(count_chunk_type(chunks, count, "piBP") == 0);

    // Persists across successive image operations on the same context.
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t third_size = 0;
    const uint8_t *third_data = pibp_get_output_data(info, &third_size);
    assert(third_data != NULL && third_size != 0);
    struct Buffer third;
    third.data = (unsigned char *)malloc(third_size);
    assert(third.data != NULL);
    memcpy(third.data, third_data, third_size);
    third.size = third_size;
    count = parse_chunks(&third, chunks, 128);
    assert(count_chunk_type(chunks, count, "piBP") == 0);

    pibp_destroy_write_struct(&write);

    // Transfer preserves the destination write context setting.
    pibp_structp read2 = pibp_create_read_struct();
    assert(read2 != NULL);
    pibp_infop rinfo = pibp_create_info_struct(read2);
    assert(rinfo != NULL);
    assert(pibp_set_read_memory(read2, second.data, second.size) == PIBP_OK);
    assert(pibp_read_info(read2, rinfo) == PIBP_OK);
    pibp_structp dest = pibp_create_write_struct();
    assert(dest != NULL);
    pibp_infop dinfo = pibp_create_info_struct(dest);
    assert(dinfo != NULL);
    assert(pibp_set_write_memory(dest) == PIBP_OK);
    assert(pibp_set_filter(dest, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_threads(dest, 3) == PIBP_OK);
    assert(pibp_set_block_size(dest, 4096) == PIBP_OK);
    assert(pibp_set_cutoff(dest, 0) == PIBP_OK);
    assert(pibp_set_pibp_output(dest, 0) == PIBP_OK);
    assert(pibp_transfer_image(dest, dinfo, read2, rinfo) == PIBP_OK);
    assert(pibp_write_info(dest, dinfo) == PIBP_OK);
    assert(pibp_write_image(dest, dinfo) == PIBP_OK);
    assert(pibp_write_end(dest) == PIBP_OK);
    size_t transfer_size = 0;
    const uint8_t *transfer_data = pibp_get_output_data(dinfo, &transfer_size);
    assert(transfer_data != NULL && transfer_size != 0);
    struct Buffer transferred;
    transferred.data = (unsigned char *)malloc(transfer_size);
    assert(transferred.data != NULL);
    memcpy(transferred.data, transfer_data, transfer_size);
    transferred.size = transfer_size;
    count = parse_chunks(&transferred, chunks, 128);
    assert(count_chunk_type(chunks, count, "piBP") == 0);
    decode_check(&transferred, pixels, pixel_size, 0, 0);

    pibp_destroy_write_struct(&dest);
    pibp_destroy_read_struct(&read2);

    free(transferred.data);
    free(third.data);
    free(second.data);
    free(first.data);
    free(pixels);
}

int
main(void)
{
    test_default_enable_and_disable();
    test_single_and_interlaced_modes();
    test_apng();
    test_setter_validation_and_lifecycle();

    const uint32_t width = 128;
    const uint32_t height = 128;
    unsigned char *pixels = (unsigned char *)malloc(
        (size_t)width * height * 3U);
    assert(pixels != NULL);
    make_pixels(pixels, width, height, 3, 77);
    struct EncodeOptions options = { 0, 4, 4096, 0, 0, 0 };
    struct Encoded reference = encode_rgb(pixels, width, height, &options);
    test_file_and_callback_output(&reference.png);
    free(reference.png.data);
    free(pixels);

    puts("piBP output API tests passed");
    return 0;
}
