#include "pibp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const unsigned char RGB_PIXELS[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

static const unsigned char RGBA_PIXELS[] = {
    255, 0, 0, 255, 0, 255, 0, 255,
    0, 0, 255, 255, 255, 255, 255, 255
};

static const unsigned char FRAME_PIXELS[] = { 255, 255, 0, 255 };

static void
make_path(char *out, size_t cap, const char *base, const char *suffix)
{
    const size_t base_len = strlen(base);
    const size_t suffix_len = strlen(suffix);
    assert(base_len + suffix_len + 1 <= cap);
    memcpy(out, base, base_len);
    memcpy(out + base_len, suffix, suffix_len + 1);
}

static void
encode_rgb(const char *path, int palette, int interlace)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_block_size(write, 128U * 1024U) == PIBP_OK);
    assert(pibp_set_cutoff(write, 128U * 1024U) == PIBP_OK);
    assert(pibp_set_compression_level(write, 6) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_interlace(write, interlace) == PIBP_OK);
    assert(pibp_set_palette_reduction(write, palette) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    {
        const char type[4] = { 'g', 'A', 'M', 'A' };
        const unsigned char gamma[4] = { 0x00, 0x00, 0xb1, 0x8f };
        assert(pibp_set_chunk(info, type, gamma, sizeof(gamma),
                              PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
        const char after[4] = { 't', 'E', 'X', 't' };
        assert(pibp_set_chunk(info, after, "hi", 2,
                              PIBP_CHUNK_AFTER_IDAT) == PIBP_OK);
    }
    assert(pibp_init_io(write, path) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    if (palette) {
        assert(pibp_get_palette_reduced(info) == 1);
        assert(pibp_get_color_type(info) == 3);
        assert(pibp_get_bit_depth(info) == 2);
        assert(pibp_get_palette_entries(info) == 4);
    } else {
        assert(pibp_get_palette_reduced(info) == 0);
        assert(pibp_get_color_type(info) == 2);
    }
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_get_output_bytes(info) > 0);
    assert(pibp_get_output_chunks(info) >= 1);
    assert(pibp_get_filter_name(pibp_get_selected_filter(info)) != NULL);
    assert(pibp_write_end(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);
    assert(write == NULL);
}

static void
decode_check(const char *path, int palette, int interlace)
{
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);
    assert(pibp_init_io(read, path) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    assert(pibp_read_image(read, info) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);
    assert(pibp_get_width(info) == 2);
    assert(pibp_get_height(info) == 2);
    if (palette) {
        assert(pibp_get_color_type(info) == 3);
        assert(pibp_get_bit_depth(info) == 2);
        assert(pibp_get_palette_entries(info) == 4);
    } else {
        assert(pibp_get_color_type(info) == 2);
        assert(pibp_get_bit_depth(info) == 8);
        assert(pibp_is_deinterlaced(info) == interlace);
        size_t size = 0;
        const uint8_t *pixels = pibp_get_image_data(info, &size);
        assert(pixels != NULL);
        assert(size == sizeof(RGB_PIXELS));
        assert(memcmp(pixels, RGB_PIXELS, size) == 0);
    }
    pibp_destroy_read_struct(&read);
}

static void
encode_apng(const char *path)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_threads(write, 2) == PIBP_OK);
    assert(pibp_set_compression_level(write, 6) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_SUB) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGBA_PIXELS, sizeof(RGBA_PIXELS))
           == PIBP_OK);
    assert(pibp_set_animation_control(info, 2, 5) == PIBP_OK);

    pibp_frame_info frame;
    memset(&frame, 0, sizeof(frame));
    frame.width = 2;
    frame.height = 2;
    frame.delay_num = 1;
    frame.delay_den = 10;
    frame.row_bytes = 8;
    frame.is_default_image = 1;
    assert(pibp_add_frame(info, &frame, NULL, 0) == PIBP_OK);

    memset(&frame, 0, sizeof(frame));
    frame.width = 1;
    frame.height = 1;
    frame.x_offset = 1;
    frame.y_offset = 1;
    frame.delay_num = 1;
    frame.delay_den = 10;
    frame.dispose_op = 1;
    frame.blend_op = 1;
    frame.row_bytes = 4;
    assert(pibp_add_frame(info, &frame, FRAME_PIXELS,
                          sizeof(FRAME_PIXELS)) == PIBP_OK);

    assert(pibp_init_io(write, path) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);

    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop rinfo = pibp_create_info_struct(read);
    assert(rinfo != NULL);
    assert(pibp_init_io(read, path) == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_read_image(read, rinfo) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);
    assert(pibp_is_animated(rinfo) == 1);
    assert(pibp_get_frame_count(rinfo) == 2);
    assert(pibp_get_animation_plays(rinfo) == 5);
    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(rinfo, &size);
    assert(pixels != NULL && size == sizeof(RGBA_PIXELS));
    assert(memcmp(pixels, RGBA_PIXELS, size) == 0);

    pibp_frame_info decoded;
    assert(pibp_get_frame_info(rinfo, 0, &decoded) == PIBP_OK);
    assert(decoded.is_default_image == 1);
    assert(decoded.width == 2 && decoded.height == 2);
    assert(decoded.delay_num == 1 && decoded.delay_den == 10);
    assert(pibp_get_frame_info(rinfo, 1, &decoded) == PIBP_OK);
    assert(decoded.is_default_image == 0);
    assert(decoded.width == 1 && decoded.height == 1);
    assert(decoded.x_offset == 1 && decoded.y_offset == 1);
    assert(decoded.dispose_op == 1 && decoded.blend_op == 1);
    const uint8_t *frameData = pibp_get_frame_data(rinfo, 1, &size);
    assert(frameData != NULL && size == sizeof(FRAME_PIXELS));
    assert(memcmp(frameData, FRAME_PIXELS, size) == 0);
    pibp_destroy_read_struct(&read);
}

int
main(int argc, char **argv)
{
    assert(argc >= 2);
    char plain[1024];
    char palette[1024];
    char interlaced[1024];
    char apng[1024];
    make_path(plain, sizeof(plain), argv[1], ".plain");
    make_path(palette, sizeof(palette), argv[1], ".palette");
    make_path(interlaced, sizeof(interlaced), argv[1], ".interlaced");
    make_path(apng, sizeof(apng), argv[1], ".apng");

    assert(pibp_set_block_size(NULL, 4096) == PIBP_INVALID_ARGUMENT);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_compression_level(read, 6) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_block_size(read, 4096) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_filter(read, PIBP_FILTER_AUTO)
           == PIBP_INVALID_ARGUMENT);
    pibp_destroy_read_struct(&read);

    encode_rgb(plain, 0, 0);
    decode_check(plain, 0, 0);
    encode_rgb(palette, 1, 0);
    decode_check(palette, 1, 0);
    encode_rgb(interlaced, 0, 1);
    decode_check(interlaced, 0, 1);
    encode_apng(apng);

    remove(plain);
    remove(palette);
    remove(interlaced);
    remove(apng);
    return 0;
}
