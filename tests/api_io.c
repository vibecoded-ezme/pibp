#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pibp.h"

#include <assert.h>
#include <string.h>

#if !defined(_WIN32)
#include <stdio.h>
#include <unistd.h>
#endif

static const unsigned char RGB_PIXELS[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

struct ReadSource
{
    const uint8_t *data;
    size_t size;
    size_t position;
    size_t max_read;
};

struct WriteSink
{
    uint8_t data[4096];
    size_t size;
    size_t max_write;
};

static size_t
read_callback(pibp_structp pibp, void *buffer, size_t length)
{
    struct ReadSource *source = pibp_get_io_ptr(pibp);
    assert(source != NULL);
    size_t available = source->size - source->position;
    size_t take = length;
    if (take > available) {
        take = available;
    }
    if (take > source->max_read) {
        take = source->max_read;
    }
    if (take != 0) {
        memcpy(buffer, source->data + source->position, take);
        source->position += take;
    }
    return take;
}

static size_t
write_callback(pibp_structp pibp, const void *buffer, size_t length)
{
    struct WriteSink *sink = pibp_get_io_ptr(pibp);
    assert(sink != NULL);
    size_t take = length;
    if (take > sizeof(sink->data) - sink->size) {
        take = sizeof(sink->data) - sink->size;
    }
    if (take > sink->max_write) {
        take = sink->max_write;
    }
    if (take != 0) {
        memcpy(sink->data + sink->size, buffer, take);
        sink->size += take;
    }
    return take;
}

static void
configure_rgb(pibp_structp write, pibp_infop info)
{
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
}

static void
decode_and_check_memory(pibp_structp read,
                        pibp_infop info,
                        const uint8_t *data,
                        size_t size)
{
    assert(pibp_set_read_memory(read, data, size) == PIBP_OK);
    assert(pibp_read_info(read, info) == PIBP_OK);
    assert(pibp_read_image(read, info) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);
    assert(pibp_get_width(info) == 2 && pibp_get_height(info) == 2);
    size_t decoded_size = 0;
    const uint8_t *pixels = pibp_get_image_data(info, &decoded_size);
    assert(pixels != NULL && decoded_size == sizeof(RGB_PIXELS));
    assert(memcmp(pixels, RGB_PIXELS, decoded_size) == 0);
}

int
main(void)
{
    uint8_t memory_png[4096];
    size_t memory_size = 0;

    /* Write to a context-owned memory buffer. */
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop winfo = pibp_create_info_struct(write);
    assert(winfo != NULL);
    configure_rgb(write, winfo);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_get_io_ptr(write) == NULL);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    const uint8_t *output = pibp_get_output_data(winfo, &memory_size);
    assert(output != NULL);
    assert(memory_size > 0 && memory_size <= sizeof(memory_png));
    memcpy(memory_png, output, memory_size);
    pibp_destroy_write_struct(&write);

    /* Decode from caller-owned memory. */
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    pibp_infop rinfo = pibp_create_info_struct(read);
    assert(rinfo != NULL);
    decode_and_check_memory(read, rinfo, memory_png, memory_size);
    assert(pibp_get_io_ptr(read) == NULL);
    pibp_destroy_read_struct(&read);

    /* Transfer the decoded image into a write context and re-encode it. */
    pibp_structp transfer_source = pibp_create_read_struct();
    assert(transfer_source != NULL);
    pibp_infop transfer_source_info =
        pibp_create_info_struct(transfer_source);
    assert(transfer_source_info != NULL);
    assert(pibp_set_read_memory(transfer_source, memory_png, memory_size)
           == PIBP_OK);
    assert(pibp_read_info(transfer_source, transfer_source_info)
           == PIBP_OK);
    assert(pibp_read_image(transfer_source, transfer_source_info)
           == PIBP_OK);
    assert(pibp_read_end(transfer_source) == PIBP_OK);

    pibp_structp destination = pibp_create_write_struct();
    assert(destination != NULL);
    pibp_infop destination_info = pibp_create_info_struct(destination);
    assert(destination_info != NULL);
    assert(pibp_set_filter(destination, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_write_memory(destination) == PIBP_OK);
    assert(pibp_transfer_image(destination, destination_info,
                               transfer_source, transfer_source_info)
           == PIBP_OK);
    size_t transferred_size = 123;
    assert(pibp_get_image_data(transfer_source_info, &transferred_size)
           == NULL);
    assert(transferred_size == 0);
    assert(pibp_get_width(transfer_source_info) == 0);
    assert(pibp_read_image(transfer_source, transfer_source_info)
           != PIBP_OK);
    assert(pibp_write_info(destination, destination_info) == PIBP_OK);
    assert(pibp_write_image(destination, destination_info) == PIBP_OK);
    assert(pibp_write_end(destination) == PIBP_OK);
    const uint8_t *transferred = pibp_get_output_data(destination_info,
                                                      &transferred_size);
    assert(transferred != NULL && transferred_size == memory_size);
    assert(memcmp(transferred, memory_png, memory_size) == 0);
    pibp_destroy_read_struct(&transfer_source);
    pibp_destroy_write_struct(&destination);

    /* Write through a callback performing partial writes. */
    pibp_structp cwrite = pibp_create_write_struct();
    assert(cwrite != NULL);
    pibp_infop cinfo = pibp_create_info_struct(cwrite);
    assert(cinfo != NULL);
    configure_rgb(cwrite, cinfo);
    struct WriteSink sink;
    memset(&sink, 0, sizeof(sink));
    sink.max_write = 7;
    assert(pibp_set_write_callback(cwrite, write_callback, &sink)
           == PIBP_OK);
    assert(pibp_get_io_ptr(cwrite) == &sink);
    assert(pibp_write_info(cwrite, cinfo) == PIBP_OK);
    assert(pibp_write_image(cwrite, cinfo) == PIBP_OK);
    assert(pibp_write_end(cwrite) == PIBP_OK);
    assert(sink.size == memory_size);
    assert(memcmp(sink.data, memory_png, memory_size) == 0);
    {
        size_t non_memory_size = 123;
        assert(pibp_get_output_data(cinfo, &non_memory_size) == NULL);
        assert(non_memory_size == 0);
    }
    pibp_destroy_write_struct(&cwrite);

    /* Decode through a callback returning short reads. */
    pibp_structp cread = pibp_create_read_struct();
    assert(cread != NULL);
    pibp_infop ci = pibp_create_info_struct(cread);
    assert(ci != NULL);
    struct ReadSource source;
    memset(&source, 0, sizeof(source));
    source.data = memory_png;
    source.size = memory_size;
    source.max_read = 5;
    assert(pibp_set_read_callback(cread, read_callback, &source)
           == PIBP_OK);
    assert(pibp_get_io_ptr(cread) == &source);
    assert(pibp_read_info(cread, ci) == PIBP_OK);
    assert(pibp_read_image(cread, ci) == PIBP_OK);
    assert(pibp_read_end(cread) == PIBP_OK);
    size_t decoded_size = 0;
    const uint8_t *pixels = pibp_get_image_data(ci, &decoded_size);
    assert(pixels != NULL && decoded_size == sizeof(RGB_PIXELS));
    assert(memcmp(pixels, RGB_PIXELS, decoded_size) == 0);
    pibp_destroy_read_struct(&cread);

    /* Invalid target and zero-progress callback are reported as errors. */
    assert(pibp_set_read_memory(NULL, memory_png, memory_size)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_write_memory(NULL) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_read_callback(NULL, read_callback, NULL)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_write_callback(NULL, write_callback, NULL)
           == PIBP_INVALID_ARGUMENT);
    pibp_structp fwrite_ctx = pibp_create_write_struct();
    assert(fwrite_ctx != NULL);
    pibp_infop finfo = pibp_create_info_struct(fwrite_ctx);
    assert(finfo != NULL);
    configure_rgb(fwrite_ctx, finfo);
    struct WriteSink failing;
    memset(&failing, 0, sizeof(failing));
    failing.max_write = 0;
    assert(pibp_set_write_callback(fwrite_ctx, write_callback, &failing)
           == PIBP_OK);
    assert(pibp_write_info(fwrite_ctx, finfo) == PIBP_OK);
    assert(pibp_write_image(fwrite_ctx, finfo) == PIBP_IO_ERROR);
    pibp_destroy_write_struct(&fwrite_ctx);

    /* File output refuses non-regular destinations in the library itself. */
    pibp_structp dwrite = pibp_create_write_struct();
    assert(dwrite != NULL);
    pibp_infop dinfo = pibp_create_info_struct(dwrite);
    assert(dinfo != NULL);
    configure_rgb(dwrite, dinfo);
    assert(pibp_init_io(dwrite, ".") == PIBP_OK);
    assert(pibp_write_info(dwrite, dinfo) == PIBP_OK);
    assert(pibp_write_image(dwrite, dinfo) == PIBP_IO_ERROR);
    assert(strstr(pibp_get_error_message(dwrite), "regular") != NULL);
    pibp_destroy_write_struct(&dwrite);

#if !defined(_WIN32)
    /* Symlink destinations are refused rather than replaced. */
    char target[64];
    char link_path[64];
    snprintf(target, sizeof(target), "pibp-api-link-target-%ld.png",
             (long)getpid());
    snprintf(link_path, sizeof(link_path), "pibp-api-link-%ld.png",
             (long)getpid());
    unlink(link_path);
    unlink(target);
    if (symlink(target, link_path) == 0) {
        pibp_structp lwrite = pibp_create_write_struct();
        assert(lwrite != NULL);
        pibp_infop linfo = pibp_create_info_struct(lwrite);
        assert(linfo != NULL);
        configure_rgb(lwrite, linfo);
        assert(pibp_init_io(lwrite, link_path) == PIBP_OK);
        assert(pibp_write_info(lwrite, linfo) == PIBP_OK);
        assert(pibp_write_image(lwrite, linfo) == PIBP_IO_ERROR);
        assert(strstr(pibp_get_error_message(lwrite), "symlink") != NULL);
        unlink(link_path);
        assert(access(target, F_OK) != 0);
        pibp_destroy_write_struct(&lwrite);
    }
#endif

    return 0;
}
