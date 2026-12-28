#include "pibp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* 2x2 RGB PNG: red, green / blue, white. */
static const unsigned char PNG_BYTES[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02,
    0x08, 0x02, 0x00, 0x00, 0x00, 0xfd, 0xd4, 0x9a, 0x73, 0x00, 0x00, 0x00,
    0x12, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0xf8, 0xcf, 0xc0, 0xc0,
    0x00, 0xc2, 0x0c, 0xff, 0x81, 0x00, 0x00, 0x1f, 0xee, 0x05, 0xfb, 0xf1,
    0xab, 0xba, 0x77, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae,
    0x42, 0x60, 0x82
};

static const unsigned char EXPECTED_PIXELS[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

static void
write_file(const char *path, const void *data, size_t size)
{
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fwrite(data, 1, size, file) == size);
    assert(fclose(file) == 0);
}

int
main(int argc, char **argv)
{
    assert(argc >= 2);
    const char *path = argv[1];
    char bad_path[1024];
    char missing_path[1024];
    assert(strlen(path) + 5 < sizeof(bad_path));
    snprintf(bad_path, sizeof(bad_path), "%s.bad", path);
    snprintf(missing_path, sizeof(missing_path), "%s.missing", path);

    write_file(path, PNG_BYTES, sizeof(PNG_BYTES));
    write_file(bad_path, "not a png", 9);

    assert(pibp_set_threads(NULL, 1) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_chunk_mode(NULL, PIBP_CHUNK_DEFAULT)
           == PIBP_INVALID_ARGUMENT);

    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_threads(read, PIBP_MAX_THREADS + 1)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_threads(read, 2) == PIBP_OK);
    assert(pibp_set_chunk_mode(read, PIBP_CHUNK_DEFAULT) == PIBP_OK);
    {
        const char *managed[] = { "tRNS" };
        const char *valid[] = { "tEXt" };
        assert(pibp_set_chunk_list(read, managed, 1)
               == PIBP_INVALID_ARGUMENT);
        assert(pibp_set_chunk_list(read, valid, 1) == PIBP_OK);
        assert(pibp_set_chunk_list(read, NULL, 0) == PIBP_OK);
    }
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);

    assert(pibp_init_io(read, NULL) == PIBP_INVALID_ARGUMENT);
    assert(pibp_init_io(read, path) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_ERROR);
    assert(pibp_read_info(read, info) == PIBP_OK);
    assert(pibp_read_image(read, info) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);

    assert(pibp_get_width(info) == 2);
    assert(pibp_get_height(info) == 2);
    assert(pibp_get_bit_depth(info) == 8);
    assert(pibp_get_color_type(info) == 2);
    assert(pibp_get_channels(info) == 3);
    assert(pibp_get_compression_method(info) == 0);
    assert(pibp_get_filter_method(info) == 0);
    assert(pibp_get_interlace_method(info) == 0);
    assert(pibp_get_rowbytes(info) == 6);
    assert(pibp_is_deinterlaced(info) == 0);
    assert(pibp_is_animated(info) == 0);
    assert(pibp_get_frame_count(info) == 0);
    assert(pibp_get_animation_plays(info) == 0);
    assert(pibp_get_pibp_chunk_count(info) == 0);

    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(info, &size);
    assert(pixels != NULL);
    assert(size == sizeof(EXPECTED_PIXELS));
    assert(memcmp(pixels, EXPECTED_PIXELS, size) == 0);

    pibp_frame_info frame;
    assert(pibp_get_frame_info(info, 0, &frame) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_frame_data(info, 0, &size) == NULL);
    assert(size == 0);

    /* Missing files are IO errors; malformed data is an invalid PNG. */
    assert(pibp_init_io(read, missing_path) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
    assert(pibp_get_error(read) == PIBP_IO_ERROR);
    assert(pibp_get_error_message(read)[0] != '\0');
    assert(pibp_init_io(read, bad_path) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_INVALID_PNG);
    assert(pibp_get_image_data(info, &size) == NULL);
    assert(size == 0);
    assert(pibp_get_width(info) == 0);

    pibp_destroy_read_struct(&read);
    remove(path);
    remove(bad_path);
    return 0;
}
