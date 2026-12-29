#include "pibp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#if PIBP_VERSION_MAJOR != 0 || PIBP_VERSION_MINOR != 8
#error "unexpected pibp version"
#endif

static const unsigned char PIXELS[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

struct WriteSink
{
    unsigned char data[4096];
    size_t size;
};

struct ReadSource
{
    const unsigned char *data;
    size_t size;
    size_t pos;
};

static size_t
write_ex(pibp_structp pibp, const void *buffer, size_t length,
         pibp_error *error, char *message, size_t message_capacity)
{
    struct WriteSink *sink = (struct WriteSink *)pibp_get_io_ptr(pibp);
    assert(error != NULL && message != NULL && message_capacity > 0);
    *error = PIBP_OK;
    message[0] = '\0';
    size_t take = length;
    if (take > sizeof(sink->data) - sink->size) {
        take = sizeof(sink->data) - sink->size;
    }
    if (take != 0) {
        memcpy(sink->data + sink->size, buffer, take);
        sink->size += take;
    }
    return take;
}

static size_t
read_ex(pibp_structp pibp, void *buffer, size_t length,
        pibp_error *error, char *message, size_t message_capacity)
{
    struct ReadSource *source = (struct ReadSource *)pibp_get_io_ptr(pibp);
    assert(error != NULL && message != NULL && message_capacity > 0);
    *error = PIBP_OK;
    message[0] = '\0';
    size_t available = source->size - source->pos;
    size_t take = length;
    if (take > available) {
        take = available;
    }
    if (take > 7) {
        take = 7;
    }
    if (take != 0) {
        memcpy(buffer, source->data + source->pos, take);
        source->pos += take;
    }
    return take;
}

int
main(void)
{
    if (pibp_get_api_version() != (uint32_t)PIBP_API_VERSION) {
        return 1;
    }
    pibp_structp write = pibp_create_write_struct();
    if (write == NULL) {
        return 1;
    }
    if (pibp_set_allocator(write, NULL) != PIBP_OK) {
        pibp_destroy_write_struct(&write);
        return 1;
    }
    pibp_infop winfo = pibp_create_info_struct(write);
    if (winfo == NULL) {
        pibp_destroy_write_struct(&write);
        return 1;
    }
    int failed = 0;
    failed |= pibp_set_filter(write, PIBP_FILTER_NONE) != PIBP_OK;
    struct WriteSink sink;
    memset(&sink, 0, sizeof(sink));
    failed |= pibp_set_write_callback_stream(write, write_ex, &sink)
        != PIBP_OK;
    failed |= pibp_set_pibp_output(write, 0) != PIBP_OK;
    failed |= pibp_get_error(write) != PIBP_OK;
    failed |= pibp_set_ihdr(winfo, 2, 2, 8, 2, 0, 0, 0) != PIBP_OK;
    pibp_frame_info_v2 frame;
    memset(&frame, 0, sizeof(frame));
    frame.struct_size = sizeof(frame);
    frame.version = PIBP_FRAME_INFO_VERSION;
    failed |= pibp_get_frame_info_ex(winfo, 0, &frame, sizeof(frame))
        != PIBP_INVALID_ARGUMENT;
    failed |= pibp_set_image_data(winfo, PIXELS, sizeof(PIXELS)) != PIBP_OK;
    failed |= pibp_write_info(write, winfo) != PIBP_OK;
    failed |= pibp_write_image(write, winfo) != PIBP_OK;
    failed |= pibp_write_end(write) != PIBP_OK;
    if (failed || sink.size == 0 || pibp_get_io_ptr(write) != &sink) {
        fprintf(stderr, "consumer encode failed: %s\n",
                pibp_get_error_message(write));
        pibp_destroy_write_struct(&write);
        return 1;
    }
    pibp_destroy_write_struct(&write);

    pibp_structp read = pibp_create_read_struct();
    pibp_infop rinfo = read != NULL ? pibp_create_info_struct(read) : NULL;
    if (read == NULL || rinfo == NULL) {
        pibp_destroy_read_struct(&read);
        return 1;
    }
    failed = 0;
    struct ReadSource source;
    source.data = sink.data;
    source.size = sink.size;
    source.pos = 0;
    failed |= pibp_set_read_callback_stream(read, read_ex, &source)
        != PIBP_OK;
    failed |= pibp_read_info(read, rinfo) != PIBP_OK;
    failed |= pibp_read_image(read, rinfo) != PIBP_OK;
    failed |= pibp_read_end(read) != PIBP_OK;
    size_t decoded_size = 0;
    const uint8_t *decoded = failed ? NULL : pibp_get_image_data(rinfo,
                                                                 &decoded_size);
    if (failed || decoded == NULL || decoded_size != sizeof(PIXELS)
        || memcmp(decoded, PIXELS, sizeof(PIXELS)) != 0
        || pibp_get_io_ptr(read) != &source) {
        fprintf(stderr, "consumer decode failed: %s\n",
                pibp_get_error_message(read));
        pibp_destroy_read_struct(&read);
        return 1;
    }
    if (strcmp(PIBP_VERSION_STRING, pibp_get_version_string()) != 0
        || pibp_get_api_version() != (uint32_t)PIBP_API_VERSION) {
        pibp_destroy_read_struct(&read);
        return 1;
    }
    pibp_destroy_read_struct(&read);
    puts("C consumer passed");
    return 0;
}
