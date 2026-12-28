#include "pibp.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char RGB_PIXELS[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

static const unsigned char ONE_PIXEL[] = { 10, 20, 30 };

static unsigned char *
make_png(uint32_t width, uint32_t height, const unsigned char *pixels,
         size_t pixel_size, size_t *png_size)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, pixel_size) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    unsigned char *copy = (unsigned char *)malloc(size);
    assert(copy != NULL);
    memcpy(copy, data, size);
    *png_size = size;
    pibp_destroy_write_struct(&write);
    return copy;
}

static void
assert_invalid_read_info(pibp_infop info)
{
    size_t size = 123;
    assert(pibp_get_width(info) == 0);
    assert(pibp_get_height(info) == 0);
    assert(pibp_get_image_data(info, &size) == NULL);
    assert(size == 0);
    pibp_frame_info frame;
    assert(pibp_get_frame_info(info, 0, &frame) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_chunk_count(info) == 0);
    char type[4] = { 'x', 'x', 'x', 'x' };
    pibp_chunk_location location = PIBP_CHUNK_AFTER_IDAT;
    const uint8_t *chunk_data = (const uint8_t *)1;
    size_t chunk_size = 123;
    assert(pibp_get_chunk_info(info, 0, type, &location, &chunk_data,
                               &chunk_size) == PIBP_INVALID_ARGUMENT);
    assert(type[0] == 0 && type[1] == 0 && type[2] == 0 && type[3] == 0);
    assert(location == PIBP_CHUNK_BEFORE_IDAT);
    assert(chunk_data == NULL && chunk_size == 0);
}

static void
test_read_info_validity(void)
{
    size_t png1_size = 0;
    size_t png2_size = 0;
    unsigned char *png1 = make_png(2, 2, RGB_PIXELS, sizeof(RGB_PIXELS),
                                   &png1_size);
    unsigned char *png2 = make_png(1, 1, ONE_PIXEL, sizeof(ONE_PIXEL),
                                   &png2_size);

    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop a = pibp_create_info_struct(read);
    pibp_infop b = pibp_create_info_struct(read);
    assert(a != NULL && b != NULL);

    assert(pibp_set_read_memory(read, png1, png1_size) == PIBP_OK);
    assert(pibp_read_info(read, a) == PIBP_OK);
    assert(pibp_get_width(a) == 2);
    assert(pibp_get_height(a) == 2);
    assert_invalid_read_info(b);
    assert(pibp_read_image(read, b) == PIBP_INVALID_ARGUMENT);
    assert(pibp_read_end(read) == PIBP_OK);

    /* Reading through a second info replaces the active image and invalidates
       the previously populated handle. */
    assert(pibp_read_info(read, b) == PIBP_OK);
    assert(pibp_get_width(b) == 2);
    assert_invalid_read_info(a);
    assert(pibp_read_image(read, a) == PIBP_INVALID_ARGUMENT);

    /* Replacing input invalidates the populated handle. */
    assert(pibp_set_read_memory(read, png2, png2_size) == PIBP_OK);
    assert_invalid_read_info(b);
    assert(pibp_read_info(read, b) == PIBP_OK);
    assert(pibp_get_width(b) == 1);
    assert(pibp_get_height(b) == 1);
    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(b, &size);
    assert(pixels != NULL && size == sizeof(ONE_PIXEL));
    assert(memcmp(pixels, ONE_PIXEL, size) == 0);

    /* Destroying one attached info does not invalidate another valid handle. */
    pibp_infop c = pibp_create_info_struct(read);
    assert(c != NULL);
    pibp_destroy_info_struct(read, &c);
    assert(c == NULL);
    assert(pibp_get_width(b) == 1);
    assert(pibp_get_image_data(b, &size) != NULL);

    /* Read failure leaves no stale decoded state and recovery works. */
    const char bad[] = "not a png";
    assert(pibp_set_read_memory(read, (const uint8_t *)bad, sizeof(bad))
           == PIBP_OK);
    assert(pibp_read_info(read, b) == PIBP_INVALID_PNG);
    assert(pibp_get_error(read) == PIBP_INVALID_PNG);
    assert(pibp_get_error_message(read)[0] != '\0');
    assert_invalid_read_info(b);
    assert(pibp_read_image(read, b) == PIBP_ERROR);
    assert(pibp_read_end(read) == PIBP_ERROR);

    assert(pibp_set_read_memory(read, png1, png1_size) == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_get_error_message(read)[0] == '\0');
    assert(pibp_read_info(read, b) == PIBP_OK);
    assert(pibp_get_width(b) == 2);

    /* Truncated input is an invalid PNG, not stale success. */
    assert(pibp_set_read_memory(read, png1, png1_size - 1) == PIBP_OK);
    assert(pibp_read_info(read, b) == PIBP_INVALID_PNG);
    assert_invalid_read_info(b);
    pibp_destroy_read_struct(&read);

    /* Context destruction releases all attached info structures. */
    pibp_structp cleanup = pibp_create_read_struct();
    assert(cleanup != NULL);
    assert(pibp_create_info_struct(cleanup) != NULL);
    assert(pibp_create_info_struct(cleanup) != NULL);
    pibp_destroy_read_struct(&cleanup);
    assert(cleanup == NULL);

    free(png1);
    free(png2);
}

static void
test_write_info_validity(void)
{
    size_t png_size = 0;
    unsigned char *png = make_png(2, 2, RGB_PIXELS, sizeof(RGB_PIXELS),
                                  &png_size);

    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop a = pibp_create_info_struct(write);
    pibp_infop b = pibp_create_info_struct(write);
    assert(a != NULL && b != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);

    assert(pibp_set_ihdr(a, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_get_width(a) == 2);
    assert_invalid_read_info(b);
    size_t size = 123;
    assert(pibp_set_image_data(b, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_write_info(write, b) == PIBP_INVALID_ARGUMENT);

    assert(pibp_set_image_data(a, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_get_width(a) == 2);
    const uint8_t *data = pibp_get_image_data(a, &size);
    assert(data != NULL && size == sizeof(RGB_PIXELS));
    assert(memcmp(data, RGB_PIXELS, size) == 0);
    assert_invalid_read_info(b);

    /* Updating image data invalidates output statistics and keeps only the
       updated handle valid. */
    const unsigned char changed[] = {
        1, 2, 3, 4, 5, 6,
        7, 8, 9, 10, 11, 12
    };
    assert(pibp_set_image_data(a, changed, sizeof(changed)) == PIBP_OK);
    assert(pibp_get_output_bytes(a) == 0);
    assert(memcmp(pibp_get_image_data(a, &size), changed, size) == 0);

    /* A new IHDR replaces the state and invalidates the old handle. */
    assert(pibp_set_ihdr(b, 1, 1, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_get_width(b) == 1);
    assert_invalid_read_info(a);
    assert(pibp_set_image_data(a, ONE_PIXEL, sizeof(ONE_PIXEL))
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_image_data(b, ONE_PIXEL, sizeof(ONE_PIXEL)) == PIBP_OK);
    assert(pibp_write_info(write, b) == PIBP_OK);
    assert(pibp_get_width(b) == 1);
    assert_invalid_read_info(a);
    assert(pibp_write_image(write, b) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    assert(pibp_get_output_bytes(b) > 0);
    data = pibp_get_output_data(b, &size);
    assert(data != NULL && size != 0);
    assert_invalid_read_info(a);
    assert(pibp_get_output_data(a, &size) == NULL);
    assert(size == 0);

    /* Destroying another info keeps the valid handle usable. */
    pibp_infop c = pibp_create_info_struct(write);
    assert(c != NULL);
    pibp_destroy_info_struct(write, &c);
    assert(pibp_get_width(b) == 1);
    assert(pibp_get_output_data(b, &size) != NULL);

    /* Failed write invalidates output and handles; reconfiguring recovers. */
    pibp_structp failing_write = pibp_create_write_struct();
    assert(failing_write != NULL);
    pibp_infop fail_info = pibp_create_info_struct(failing_write);
    assert(fail_info != NULL);
    assert(pibp_set_filter(failing_write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_ihdr(fail_info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(fail_info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_init_io(failing_write, "/nonexistent/directory/out.png")
           == PIBP_OK);
    assert(pibp_write_info(failing_write, fail_info) == PIBP_OK);
    assert(pibp_write_image(failing_write, fail_info) == PIBP_IO_ERROR);
    size_t stale = 123;
    assert(pibp_get_output_data(fail_info, &stale) == NULL);
    assert(stale == 0);
    assert_invalid_read_info(fail_info);
    assert(pibp_write_end(failing_write) == PIBP_ERROR);

    assert(pibp_set_write_memory(failing_write) == PIBP_OK);
    assert(pibp_get_error(failing_write) == PIBP_OK);
    assert(pibp_set_ihdr(fail_info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(fail_info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_write_info(failing_write, fail_info) == PIBP_OK);
    assert(pibp_write_image(failing_write, fail_info) == PIBP_OK);
    assert(pibp_write_end(failing_write) == PIBP_OK);
    data = pibp_get_output_data(fail_info, &size);
    assert(data != NULL && size != 0);
    pibp_destroy_write_struct(&failing_write);

    /* Transfer populates the destination info and invalidates source state. */
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop rinfo = pibp_create_info_struct(read);
    assert(rinfo != NULL);
    pibp_infop rinfo2 = pibp_create_info_struct(read);
    assert(rinfo2 != NULL);
    assert(pibp_set_read_memory(read, png, png_size) == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_get_width(rinfo) == 2);
    pibp_structp destination = pibp_create_write_struct();
    assert(destination != NULL);
    pibp_infop dest_info = pibp_create_info_struct(destination);
    assert(dest_info != NULL);
    assert(pibp_set_write_memory(destination) == PIBP_OK);
    assert(pibp_set_filter(destination, PIBP_FILTER_NONE) == PIBP_OK);
    /* A stale/unpopulated source handle is rejected without consuming the
       current decoded image. */
    assert(pibp_transfer_image(destination, dest_info, read, rinfo2)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_width(rinfo) == 2);
    assert(pibp_transfer_image(destination, dest_info, read, rinfo)
           == PIBP_OK);
    assert(pibp_get_width(dest_info) == 2);
    assert_invalid_read_info(rinfo);
    assert_invalid_read_info(rinfo2);
    assert(pibp_read_image(read, rinfo) == PIBP_ERROR);
    assert(pibp_write_info(destination, dest_info) == PIBP_OK);
    assert(pibp_write_image(destination, dest_info) == PIBP_OK);
    assert(pibp_write_end(destination) == PIBP_OK);
    data = pibp_get_output_data(dest_info, &size);
    assert(data != NULL && size != 0);
    pibp_destroy_read_struct(&read);
    pibp_destroy_write_struct(&destination);

    /* Context destruction releases all remaining attached infos. */
    pibp_infop extra = pibp_create_info_struct(write);
    assert(extra != NULL);
    pibp_destroy_write_struct(&write);
    assert(write == NULL);
    free(png);
}

static size_t
failing_read(pibp_structp pibp, void *buffer, size_t length)
{
    (void)pibp;
    (void)buffer;
    return length + 1;
}

static size_t
eof_read(pibp_structp pibp, void *buffer, size_t length)
{
    (void)pibp;
    (void)buffer;
    (void)length;
    return 0;
}

static size_t
zero_write(pibp_structp pibp, const void *buffer, size_t length)
{
    (void)pibp;
    (void)buffer;
    (void)length;
    return 0;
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

static void
patch_ihdr_byte(unsigned char *png, size_t offset, unsigned char value)
{
    /* Generated PNGs have a standard 13-byte IHDR at offsets 8..32. */
    png[offset] = value;
    uint32_t crc = crc32_bytes(png + 12, 17);
    png[29] = (unsigned char)(crc >> 24U);
    png[30] = (unsigned char)(crc >> 16U);
    png[31] = (unsigned char)(crc >> 8U);
    png[32] = (unsigned char)crc;
}

static void
test_error_categories_and_clearing(void)
{
    size_t png_size = 0;
    unsigned char *png = make_png(2, 2, RGB_PIXELS, sizeof(RGB_PIXELS),
                                  &png_size);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop info = pibp_create_info_struct(read);
    assert(info != NULL);

    /* Callback I/O failures and premature EOF map distinctly. */
    assert(pibp_set_read_callback(read, failing_read, NULL) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
    assert(pibp_get_error(read) == PIBP_IO_ERROR);
    assert_invalid_read_info(info);
    assert(pibp_set_read_callback(read, eof_read, NULL) == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_INVALID_PNG);
    assert(pibp_get_error(read) == PIBP_INVALID_PNG);

    assert(pibp_set_read_memory(read, png, png_size) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);

    /* Unsupported PNG feature maps to PIBP_UNSUPPORTED_FEATURE. */
    unsigned char *unsupported = (unsigned char *)malloc(png_size);
    assert(unsupported != NULL);
    memcpy(unsupported, png, png_size);
    patch_ihdr_byte(unsupported, 28, 2); /* invalid/unsupported interlace method */
    assert(pibp_set_read_memory(read, unsupported, png_size) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_UNSUPPORTED_FEATURE);
    assert(pibp_get_error(read) == PIBP_UNSUPPORTED_FEATURE);
    assert_invalid_read_info(info);
    free(unsupported);

    /* Write callback failure is an I/O error, then recover with memory. */
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop winfo = pibp_create_info_struct(write);
    assert(winfo != NULL);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_ihdr(winfo, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(winfo, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_set_write_callback(write, zero_write, NULL) == PIBP_OK);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_IO_ERROR);
    assert(pibp_get_error(write) == PIBP_IO_ERROR);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_get_error_message(write)[0] == '\0');
    assert(pibp_set_ihdr(winfo, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(winfo, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);

    pibp_destroy_write_struct(&write);
    pibp_destroy_read_struct(&read);
    free(png);
}

static void
test_write_ihdr_error_categories(void)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);

    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(info, &size);
    assert(pixels != NULL && size == sizeof(RGB_PIXELS));

    /* Nonzero PNG methods are valid fields but unsupported by this encoder. */
    assert(pibp_set_ihdr(info, 1, 1, 8, 2, 1, 0, 0)
           == PIBP_UNSUPPORTED_FEATURE);
    assert(pibp_get_error(write) == PIBP_UNSUPPORTED_FEATURE);
    assert(pibp_get_error_message(write)[0] != '\0');
    assert(pibp_set_ihdr(info, 1, 1, 8, 2, 0, 1, 0)
           == PIBP_UNSUPPORTED_FEATURE);
    assert(pibp_set_ihdr(info, 1, 1, 8, 2, 0, 0, 1)
           == PIBP_UNSUPPORTED_FEATURE);
    assert(pibp_set_ihdr(info, 1, 1, 8, 2, 0, 0, 2)
           == PIBP_UNSUPPORTED_FEATURE);

    /* Validation failures leave the previous active image state untouched. */
    assert(pibp_get_width(info) == 2);
    assert(pibp_get_height(info) == 2);
    pixels = pibp_get_image_data(info, &size);
    assert(pixels != NULL && size == sizeof(RGB_PIXELS));
    assert(memcmp(pixels, RGB_PIXELS, size) == 0);

    /* Invalid color/depth/dimension combinations are invalid arguments. */
    assert(pibp_set_ihdr(info, 2, 2, 8, 1, 0, 0, 0)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_ihdr(info, 2, 2, 4, 2, 0, 0, 0)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_ihdr(info, 0, 2, 8, 2, 0, 0, 0)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_width(info) == 2);
    assert(pibp_get_height(info) == 2);

    /* A successful call clears the error and replaces the image state. */
    assert(pibp_set_ihdr(info, 1, 1, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_get_error_message(write)[0] == '\0');
    assert(pibp_get_width(info) == 1);
    assert(pibp_get_height(info) == 1);
    pibp_destroy_write_struct(&write);
}

static void
test_filter_list_validation(void)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);

    /* Single-filter setter accepts AUTO and concrete strategies. */
    assert(pibp_set_filter(write, PIBP_FILTER_AUTO) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_LZ77_ENTROPY) == PIBP_OK);
    assert(pibp_set_filter(write, (pibp_filter)15)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);

    /* Candidate lists allow only concrete strategies, up to 14 entries. */
    const pibp_filter valid[] = {
        PIBP_FILTER_NONE, PIBP_FILTER_SUB, PIBP_FILTER_BIGENT
    };
    assert(pibp_set_filter_list(write, valid, 3) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    const pibp_filter automatic[] = { PIBP_FILTER_SUB, PIBP_FILTER_AUTO };
    assert(pibp_set_filter_list(write, automatic, 2)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);
    const pibp_filter invalid[] = { PIBP_FILTER_NONE, (pibp_filter)15 };
    assert(pibp_set_filter_list(write, invalid, 2)
           == PIBP_INVALID_ARGUMENT);

    pibp_filter too_many[15];
    for (size_t i = 0; i < 15; ++i) {
        too_many[i] = PIBP_FILTER_NONE;
    }
    assert(pibp_set_filter_list(write, too_many, 15)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);

    /* Duplicates within the 14-entry cap are accepted and deduplicated. */
    pibp_filter duplicates[14];
    for (size_t i = 0; i < 14; ++i) {
        duplicates[i] = PIBP_FILTER_NONE;
    }
    assert(pibp_set_filter_list(write, duplicates, 14) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);

    /* Empty list and single-filter setter clear a previous candidate list. */
    assert(pibp_set_filter_list(write, NULL, 0) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_AUTO) == PIBP_OK);
    pibp_destroy_write_struct(&write);
}

static void
test_write_chunk_and_palette_validation(void)
{
    const unsigned char byte = 0;
    const unsigned char valid_pixels[2] = { 0, 1 };
    const unsigned char palette_one[3] = { 1, 2, 3 };
    pibp_frame_info frame;
    pibp_structp write;
    pibp_infop info;

    /* Unknown critical chunks and non-ancillary casing are rejected. */
    write = pibp_create_write_struct();
    assert(write != NULL);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 1, 8, 2, 0, 0, 0) == PIBP_OK);
    const unsigned char rgb[6] = { 1, 2, 3, 4, 5, 6 };
    assert(pibp_set_image_data(info, rgb, sizeof(rgb)) == PIBP_OK);
    assert(pibp_set_chunk(info, "ZZZZ", &byte, 1,
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_chunk(info, "tExt", &byte, 1,
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_chunk(info, "tEXt", &byte, 1,
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    /* Documented fixed ancillary limits apply on write as well. */
    assert(pibp_set_chunk(info, "tEXt", &byte, 16U * 1024U * 1024U + 1U,
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_INVALID_ARGUMENT);
    pibp_destroy_write_struct(&write);

    /* Palette index values must fit the supplied palette. */
    write = pibp_create_write_struct();
    assert(write != NULL);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 1, 8, 3, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_chunk(info, "PLTE", palette_one, sizeof(palette_one),
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    assert(pibp_set_image_data(info, valid_pixels, sizeof(valid_pixels))
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);
    pibp_destroy_write_struct(&write);

    /* Invalid palette chunk contents are rejected before writing. */
    write = pibp_create_write_struct();
    assert(write != NULL);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 1, 1, 8, 3, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_chunk(info, "PLTE", &byte, 1,
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    assert(pibp_set_image_data(info, valid_pixels, 1) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_INVALID_ARGUMENT);
    pibp_destroy_write_struct(&write);

    /* A default-image APNG frame must cover the whole canvas. */
    write = pibp_create_write_struct();
    assert(write != NULL);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 6, 0, 0, 0) == PIBP_OK);
    const unsigned char rgba[16] = { 0 };
    assert(pibp_set_image_data(info, rgba, sizeof(rgba)) == PIBP_OK);
    assert(pibp_set_animation_control(info, 2, 0) == PIBP_OK);
    memset(&frame, 0, sizeof(frame));
    frame.width = 1;
    frame.height = 2;
    frame.is_default_image = 1;
    assert(pibp_add_frame(info, &frame, NULL, 0) == PIBP_INVALID_ARGUMENT);
    pibp_destroy_write_struct(&write);
}

static void
test_write_preconditions_and_trns_validation(void)
{
    const unsigned char rgb[12] = { 0 };
    const unsigned char gray = 0;
    const unsigned char bad_trns[2] = { 0x01, 0x00 };
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);

    /* Calling pibp_write_image() before pibp_write_info() fails and
       invalidates the state. */
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, rgb, sizeof(rgb)) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_ERROR);
    assert(pibp_get_width(info) == 0);
    assert(pibp_write_end(write) == PIBP_ERROR);
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, rgb, sizeof(rgb)) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    pibp_destroy_write_struct(&write);

    /* Grayscale tRNS sample values must fit the bit depth. */
    write = pibp_create_write_struct();
    assert(write != NULL);
    info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 1, 1, 8, 0, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, &gray, 1) == PIBP_OK);
    assert(pibp_set_chunk(info, "tRNS", bad_trns, sizeof(bad_trns),
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_INVALID_ARGUMENT);
    pibp_destroy_write_struct(&write);

    /* Memory-input diagnostics distinguish a null buffer from oversized data. */
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_read_memory(read, NULL, 1) == PIBP_INVALID_ARGUMENT);
    assert(strcmp(pibp_get_error_message(read), "null input buffer") == 0);
    assert(pibp_set_read_memory(read, &gray,
                                (size_t)1024U * 1024U * 1024U + 1U)
           == PIBP_INVALID_ARGUMENT);
    assert(strcmp(pibp_get_error_message(read), "input is too large") == 0);
    pibp_destroy_read_struct(&read);
}

static void
test_boolean_setters_and_chunk_access(void)
{
    /* Boolean write setters treat zero as disabled and any nonzero value as
       enabled. */
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_set_interlace(write, 2) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_set_palette_reduction(write, -1) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_set_interlace(write, 0) == PIBP_OK);
    assert(pibp_set_palette_reduction(write, 0) == PIBP_OK);
    assert(pibp_set_interlace(read, 1) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(read) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_palette_reduction(read, 1) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_interlace(NULL, 1) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_palette_reduction(NULL, 1) == PIBP_INVALID_ARGUMENT);

    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    pibp_infop stale = pibp_create_info_struct(write);
    assert(stale != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_get_selected_filter(info) == PIBP_FILTER_NONE);
    assert(strcmp(pibp_get_filter_name(PIBP_FILTER_NONE), "none") == 0);
    assert(strcmp(pibp_get_filter_name((pibp_filter)99), "unknown") == 0);

    /* Indexed 1x1 image with PLTE, tRNS, and text before/after IDAT. */
    assert(pibp_set_ihdr(info, 1, 1, 8, 3, 0, 0, 0) == PIBP_OK);
    const unsigned char pixel = 0;
    const unsigned char plte[3] = { 10, 20, 30 };
    const unsigned char trns[1] = { 255 };
    const char text_before[] = "hello";
    assert(pibp_set_image_data(info, &pixel, 1) == PIBP_OK);
    assert(pibp_set_chunk(info, "PLTE", plte, sizeof(plte),
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    assert(pibp_set_chunk(info, "tRNS", trns, sizeof(trns),
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    assert(pibp_set_chunk(info, "tEXt", text_before, sizeof(text_before),
                          PIBP_CHUNK_BEFORE_IDAT) == PIBP_OK);
    assert(pibp_set_chunk(info, "iTXt", NULL, 0,
                          PIBP_CHUNK_AFTER_IDAT) == PIBP_OK);
    assert(pibp_get_chunk_count(info) == 4);
    assert(pibp_get_chunk_count(stale) == 0);

    char type[4] = { 0 };
    pibp_chunk_location location = PIBP_CHUNK_BEFORE_IDAT;
    const uint8_t *data = NULL;
    size_t size = 0;
    assert(pibp_get_chunk_info(info, 0, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "PLTE", 4) == 0);
    assert(location == PIBP_CHUNK_BEFORE_IDAT);
    assert(size == sizeof(plte) && memcmp(data, plte, size) == 0);
    assert(pibp_get_chunk_info(info, 1, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "tRNS", 4) == 0);
    assert(size == sizeof(trns) && memcmp(data, trns, size) == 0);
    assert(pibp_get_chunk_info(info, 2, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "tEXt", 4) == 0);
    assert(size == sizeof(text_before)
           && memcmp(data, text_before, size) == 0);
    assert(pibp_get_chunk_info(info, 3, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "iTXt", 4) == 0);
    assert(location == PIBP_CHUNK_AFTER_IDAT);
    assert(data == NULL && size == 0);
    /* Any output pointer may be NULL to skip that field. */
    assert(pibp_get_chunk_info(info, 0, NULL, NULL, NULL, NULL) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);

    /* Invalid index: outputs are cleared and the error is recorded. */
    memcpy(type, "abcd", 4);
    location = PIBP_CHUNK_AFTER_IDAT;
    data = plte;
    size = 99;
    assert(pibp_get_chunk_info(info, 4, type, &location, &data, &size)
           == PIBP_INVALID_ARGUMENT);
    assert(type[0] == 0 && type[1] == 0 && type[2] == 0 && type[3] == 0);
    assert(location == PIBP_CHUNK_BEFORE_IDAT);
    assert(data == NULL && size == 0);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_chunk_count(info) == 4);
    assert(pibp_get_chunk_info(stale, 0, type, &location, &data, &size)
           == PIBP_INVALID_ARGUMENT);

    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    assert(pibp_get_chunk_count(info) == 4);
    size_t png_size = 0;
    const uint8_t *png = pibp_get_output_data(info, &png_size);
    assert(png != NULL && png_size != 0);
    unsigned char *copy = (unsigned char *)malloc(png_size);
    assert(copy != NULL);
    memcpy(copy, png, png_size);

    /* Read side exposes retained chunks in stored input order. */
    pibp_infop rinfo = pibp_create_info_struct(read);
    assert(rinfo != NULL);
    assert(pibp_set_read_memory(read, copy, png_size) == PIBP_OK);
    assert(pibp_get_chunk_count(rinfo) == 0);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_get_chunk_count(rinfo) == 4);
    location = PIBP_CHUNK_AFTER_IDAT;
    assert(pibp_get_chunk_info(rinfo, 0, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "PLTE", 4) == 0);
    assert(location == PIBP_CHUNK_BEFORE_IDAT);
    assert(size == sizeof(plte) && memcmp(data, plte, size) == 0);
    assert(pibp_get_chunk_info(rinfo, 1, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "tRNS", 4) == 0);
    assert(pibp_get_chunk_info(rinfo, 2, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "tEXt", 4) == 0);
    assert(size == sizeof(text_before)
           && memcmp(data, text_before, size) == 0);
    assert(pibp_get_chunk_info(rinfo, 3, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "iTXt", 4) == 0);
    assert(location == PIBP_CHUNK_AFTER_IDAT);
    assert(data == NULL && size == 0);
    assert(pibp_get_chunk_info(rinfo, 4, type, NULL, NULL, NULL)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(read) == PIBP_INVALID_ARGUMENT);

    /* Strip-all removes retained ancillary text but keeps PLTE/tRNS. */
    assert(pibp_set_chunk_mode(read, PIBP_CHUNK_STRIP_ALL) == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_get_chunk_count(rinfo) == 2);
    assert(pibp_get_chunk_info(rinfo, 0, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "PLTE", 4) == 0);
    assert(pibp_get_chunk_info(rinfo, 1, type, &location, &data, &size)
           == PIBP_OK);
    assert(memcmp(type, "tRNS", 4) == 0);

    /* Replacing input invalidates chunk access. */
    assert(pibp_set_read_memory(read, copy, png_size) == PIBP_OK);
    assert(pibp_get_chunk_count(rinfo) == 0);
    assert(pibp_get_chunk_info(rinfo, 0, type, &location, &data, &size)
           == PIBP_INVALID_ARGUMENT);

    free(copy);
    pibp_destroy_write_struct(&write);
    pibp_destroy_read_struct(&read);
}

int
main(void)
{
    test_read_info_validity();
    test_write_info_validity();
    test_error_categories_and_clearing();
    test_write_ihdr_error_categories();
    test_filter_list_validation();
    test_write_chunk_and_palette_validation();
    test_write_preconditions_and_trns_validation();
    test_boolean_setters_and_chunk_access();
    puts("API correctness tests passed");
    return 0;
}
