#include "pibp.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{
constexpr unsigned char kPixels[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

struct Sink
{
    unsigned char data[4096];
    size_t size{ 0 };
    size_t max_write{ 7 };
};

struct Source
{
    const unsigned char *data{ nullptr };
    size_t size{ 0 };
    size_t pos{ 0 };
    size_t max_read{ 5 };
};

size_t write_ex(pibp_structp pibp, const void *buffer, size_t length,
                pibp_error *error, char *message, size_t message_capacity)
{
    auto *sink = static_cast<Sink *>(pibp_get_io_ptr(pibp));
    assert(error != nullptr && message != nullptr
           && message_capacity > 0 && sink != nullptr);
    *error = PIBP_OK;
    message[0] = '\0';
    size_t take = length;
    if (take > sink->max_write) {
        take = sink->max_write;
    }
    if (take > sizeof(sink->data) - sink->size) {
        take = sizeof(sink->data) - sink->size;
    }
    if (take != 0) {
        std::memcpy(sink->data + sink->size, buffer, take);
        sink->size += take;
    }
    return take;
}

size_t read_ex(pibp_structp pibp, void *buffer, size_t length,
               pibp_error *error, char *message, size_t message_capacity)
{
    auto *source = static_cast<Source *>(pibp_get_io_ptr(pibp));
    assert(error != nullptr && message != nullptr
           && message_capacity > 0 && source != nullptr);
    *error = PIBP_OK;
    message[0] = '\0';
    size_t available = source->size - source->pos;
    size_t take = length;
    if (take > available) {
        take = available;
    }
    if (take > source->max_read) {
        take = source->max_read;
    }
    if (take != 0) {
        std::memcpy(buffer, source->data + source->pos, take);
        source->pos += take;
    }
    return take;
}
}

int
main()
{
    if (pibp_get_api_version() != PIBP_API_VERSION) {
        return 1;
    }
    std::vector<unsigned char> png;
    {
        pibp_structp write = pibp_create_write_struct();
        if (write == nullptr) {
            return 1;
        }
        if (pibp_set_allocator(write, nullptr) != PIBP_OK) {
            pibp_destroy_write_struct(&write);
            return 1;
        }
        pibp_infop info = pibp_create_info_struct(write);
        if (info == nullptr) {
            pibp_destroy_write_struct(&write);
            return 1;
        }
        bool failed = false;
        Sink sink;
        failed |= pibp_set_filter(write, PIBP_FILTER_NONE) != PIBP_OK;
        failed |= pibp_set_write_callback_stream(write, write_ex, &sink)
            != PIBP_OK;
        failed |= pibp_set_pibp_output(write, 0) != PIBP_OK;
        failed |= pibp_get_error(write) != PIBP_OK;
        failed |= pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) != PIBP_OK;
        pibp_frame_info_v2 frame{};
        frame.struct_size = sizeof(frame);
        frame.version = PIBP_FRAME_INFO_VERSION;
        failed |= pibp_get_frame_info_ex(info, 0, &frame, sizeof(frame))
            != PIBP_INVALID_ARGUMENT;
        failed |= pibp_set_image_data(info, kPixels, sizeof(kPixels))
            != PIBP_OK;
        failed |= pibp_write_info(write, info) != PIBP_OK;
        failed |= pibp_write_image(write, info) != PIBP_OK;
        failed |= pibp_write_end(write) != PIBP_OK;
        if (failed || sink.size == 0 || pibp_get_io_ptr(write) != &sink) {
            pibp_destroy_write_struct(&write);
            return 1;
        }
        png.assign(sink.data, sink.data + sink.size);
        pibp_destroy_write_struct(&write);
    }
    {
        pibp_structp read = pibp_create_read_struct();
        if (read == nullptr) {
            return 1;
        }
        pibp_infop info = pibp_create_info_struct(read);
        if (info == nullptr) {
            pibp_destroy_read_struct(&read);
            return 1;
        }
        bool failed = false;
        Source source;
        source.data = png.data();
        source.size = png.size();
        failed |= pibp_set_read_callback_stream(read, read_ex, &source)
            != PIBP_OK;
        failed |= pibp_read_info(read, info) != PIBP_OK;
        failed |= pibp_read_image(read, info) != PIBP_OK;
        failed |= pibp_read_end(read) != PIBP_OK;
        size_t size = 0;
        const uint8_t *pixels = failed ? nullptr
                                       : pibp_get_image_data(info, &size);
        if (failed || pixels == nullptr || size != sizeof(kPixels)
            || std::memcmp(pixels, kPixels, size) != 0
            || pibp_get_io_ptr(read) != &source) {
            pibp_destroy_read_struct(&read);
            return 1;
        }
        pibp_destroy_read_struct(&read);
    }
    if (std::strcmp(PIBP_VERSION_STRING, pibp_get_version_string()) != 0
        || PIBP_API_VERSION != 1
        || pibp_get_api_version() != PIBP_API_VERSION) {
        return 1;
    }
    std::puts("C++ consumer passed");
    return 0;
}
