#include "pibp.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const unsigned char RGBA_PIXELS[] = {
    255, 0, 0, 255, 0, 255, 0, 255,
    0, 0, 255, 255, 255, 255, 255, 255
};
static const unsigned char FRAME_PIXELS[] = { 1, 2, 3, 4 };

struct PrefixFrame
{
    size_t struct_size;
    uint32_t version;
    uint32_t width;
    uint32_t height;
};

static void
make_apng_image(pibp_structp *write, pibp_infop *info)
{
    *write = pibp_create_write_struct();
    assert(*write != NULL);
    *info = pibp_create_info_struct(*write);
    assert(*info != NULL);
    assert(pibp_set_ihdr(*info, 2, 2, 8, 6, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(*info, RGBA_PIXELS, sizeof(RGBA_PIXELS))
           == PIBP_OK);
    assert(pibp_set_animation_control(*info, 2, 7) == PIBP_OK);
    pibp_frame_info frame;
    memset(&frame, 0, sizeof(frame));
    frame.width = 2;
    frame.height = 2;
    frame.delay_num = 1;
    frame.delay_den = 10;
    frame.row_bytes = 8;
    frame.is_default_image = 1;
    assert(pibp_add_frame(*info, &frame, NULL, 0) == PIBP_OK);
    memset(&frame, 0, sizeof(frame));
    frame.width = 1;
    frame.height = 1;
    frame.x_offset = 1;
    frame.y_offset = 0;
    frame.delay_num = 3;
    frame.delay_den = 25;
    frame.dispose_op = 2;
    frame.blend_op = 1;
    frame.row_bytes = 4;
    assert(pibp_add_frame(*info, &frame, FRAME_PIXELS,
                          sizeof(FRAME_PIXELS)) == PIBP_OK);
}

static void
test_basic_and_versions(void)
{
    pibp_structp write = NULL;
    pibp_infop info = NULL;
    make_apng_image(&write, &info);

    unsigned char storage[sizeof(pibp_frame_info_v2) + 16];
    memset(storage, 0xA5, sizeof(storage));
    pibp_frame_info_v2 *frame = (pibp_frame_info_v2 *)storage;
    memset(frame, 0, sizeof(*frame));
    frame->struct_size = sizeof(*frame);
    frame->version = PIBP_FRAME_INFO_VERSION;
    assert(pibp_get_frame_info_ex(info, 1, frame, sizeof(*frame))
           == PIBP_OK);
    assert(frame->struct_size == sizeof(*frame));
    assert(frame->version == PIBP_FRAME_INFO_VERSION);
    assert(frame->width == 1 && frame->height == 1);
    assert(frame->x_offset == 1 && frame->y_offset == 0);
    assert(frame->delay_num == 3 && frame->delay_den == 25);
    assert(frame->dispose_op == 2 && frame->blend_op == 1);
    assert(frame->is_default_image == 0);
    assert(frame->row_bytes == 4);
    for (size_t i = sizeof(*frame); i < sizeof(storage); ++i) {
        assert(storage[i] == 0xA5);
    }

    /* Deterministic repeated calls. */
    pibp_frame_info_v2 second = *frame;
    assert(pibp_get_frame_info_ex(info, 1, frame, sizeof(*frame))
           == PIBP_OK);
    assert(memcmp(&second, frame, sizeof(*frame)) == 0);

    /* Current version constant and component helpers. */
    assert(PIBP_FRAME_INFO_VERSION == PIBP_FRAME_INFO_VERSION_CURRENT);
    assert(PIBP_FRAME_INFO_VERSION == 1);

    /* Future/unknown structure versions are rejected without writing. */
    memset(storage, 0x5A, sizeof(storage));
    memset(frame, 0, sizeof(*frame));
    frame->struct_size = sizeof(*frame);
    frame->version = PIBP_FRAME_INFO_VERSION + 1U;
    assert(pibp_get_frame_info_ex(info, 1, frame, sizeof(*frame))
           == PIBP_UNSUPPORTED_FEATURE);
    assert(frame->width == 0 && frame->height == 0);
    for (size_t i = sizeof(*frame); i < sizeof(storage); ++i) {
        assert(storage[i] == 0x5A);
    }
    assert(pibp_get_error(write) == PIBP_UNSUPPORTED_FEATURE);
    assert(strlen(pibp_get_error_message(write)) != 0);

    /* Invalid versions and size mismatches are invalid arguments. */
    frame->struct_size = sizeof(*frame);
    frame->version = 0;
    assert(pibp_get_frame_info_ex(info, 1, frame, sizeof(*frame))
           == PIBP_INVALID_ARGUMENT);
    frame->version = PIBP_FRAME_INFO_VERSION;
    frame->struct_size = sizeof(*frame) - 1;
    assert(pibp_get_frame_info_ex(info, 1, frame, sizeof(*frame))
           == PIBP_INVALID_ARGUMENT);
    frame->struct_size = sizeof(*frame);
    assert(pibp_get_frame_info_ex(info, 1, frame, sizeof(*frame) - 1)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_frame_info_ex(info, 1, frame, 0)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_frame_info_ex(info, 1, NULL, sizeof(*frame))
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_frame_info_ex(NULL, 0, frame, sizeof(*frame))
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_frame_info_ex(info, 99, frame, sizeof(*frame))
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);

    pibp_destroy_write_struct(&write);
}

static void
test_sizes_and_older_layouts(void)
{
    pibp_structp write = NULL;
    pibp_infop info = NULL;
    make_apng_image(&write, &info);

    /* Smaller than current: fields that fit are written, trailing bytes
       after the supplied size are untouched. */
    unsigned char storage[sizeof(pibp_frame_info_v2) + 16];
    memset(storage, 0xC3, sizeof(storage));
    pibp_frame_info_v2 *frame = (pibp_frame_info_v2 *)storage;
    const size_t partial_size = offsetof(pibp_frame_info_v2, x_offset);
    frame->struct_size = partial_size;
    frame->version = PIBP_FRAME_INFO_VERSION;
    assert(pibp_get_frame_info_ex(info, 1, frame, partial_size)
           == PIBP_OK);
    assert(frame->struct_size == partial_size);
    assert(frame->version == PIBP_FRAME_INFO_VERSION);
    assert(frame->width == 1 && frame->height == 1);
    for (size_t i = offsetof(pibp_frame_info_v2, x_offset);
         i < sizeof(storage); ++i) {
        assert(storage[i] == 0xC3);
    }

    /* Older layout prefix with only the header and dimensions. */
    unsigned char older_storage[sizeof(struct PrefixFrame) + 8];
    memset(older_storage, 0x7E, sizeof(older_storage));
    struct PrefixFrame *older = (struct PrefixFrame *)older_storage;
    memset(older, 0, sizeof(*older));
    older->struct_size = sizeof(*older);
    older->version = PIBP_FRAME_INFO_VERSION;
    assert(pibp_get_frame_info_ex(
               info, 0, (pibp_frame_info_v2 *)older, sizeof(*older))
           == PIBP_OK);
    assert(older->struct_size == sizeof(*older));
    assert(older->version == PIBP_FRAME_INFO_VERSION);
    assert(older->width == 2 && older->height == 2);
    for (size_t i = sizeof(*older); i < sizeof(older_storage); ++i) {
        assert(older_storage[i] == 0x7E);
    }

    /* Larger than current: current fields are populated, extension bytes
       beyond the current structure layout are not written. */
    unsigned char larger_storage[sizeof(pibp_frame_info_v2) + 32];
    memset(larger_storage, 0x96, sizeof(larger_storage));
    frame = (pibp_frame_info_v2 *)larger_storage;
    memset(frame, 0, sizeof(*frame));
    const size_t larger_size = sizeof(pibp_frame_info_v2) + 16;
    frame->struct_size = larger_size;
    frame->version = PIBP_FRAME_INFO_VERSION;
    assert(pibp_get_frame_info_ex(info, 1, frame, larger_size)
           == PIBP_OK);
    assert(frame->struct_size == larger_size);
    assert(frame->width == 1 && frame->height == 1);
    assert(frame->row_bytes == 4);
    for (size_t i = sizeof(pibp_frame_info_v2);
         i < sizeof(larger_storage); ++i) {
        assert(larger_storage[i] == 0x96);
    }

    /* The legacy getter still populates the legacy layout only. */
    pibp_frame_info legacy;
    memset(&legacy, 0, sizeof(legacy));
    assert(pibp_get_frame_info(info, 1, &legacy) == PIBP_OK);
    assert(legacy.width == 1 && legacy.height == 1);
    assert(legacy.x_offset == 1 && legacy.y_offset == 0);
    assert(legacy.delay_num == 3 && legacy.delay_den == 25);
    assert(legacy.dispose_op == 2 && legacy.blend_op == 1);
    assert(legacy.is_default_image == 0);
    assert(legacy.row_bytes == 4);

    /* Invalidated/stale info handles fail deterministically. */
    pibp_infop stale = pibp_create_info_struct(write);
    assert(stale != NULL);
    memset(frame, 0x11, sizeof(*frame));
    frame->struct_size = sizeof(*frame);
    frame->version = PIBP_FRAME_INFO_VERSION;
    uint32_t saved_version = frame->version;
    uint32_t saved_width = frame->width;
    assert(pibp_get_frame_info_ex(stale, 0, frame, sizeof(*frame))
           == PIBP_INVALID_ARGUMENT);
    assert(frame->version == saved_version);
    assert(frame->width == saved_width);

    pibp_destroy_write_struct(&write);
}

static void
test_api_version_values(void)
{
    assert(pibp_get_api_version() == (uint32_t)PIBP_API_VERSION);
    assert(pibp_get_api_version()
           == PIBP_API_VERSION_ENCODE(PIBP_API_VERSION_MAJOR(PIBP_API_VERSION),
                                      PIBP_API_VERSION_MINOR(PIBP_API_VERSION),
                                      PIBP_API_VERSION_PATCH(PIBP_API_VERSION)));
    assert(PIBP_API_VERSION_MAJOR(PIBP_API_VERSION) == 1);
    assert(PIBP_API_VERSION_MINOR(PIBP_API_VERSION) == 0);
    assert(PIBP_API_VERSION_PATCH(PIBP_API_VERSION) == 0);
    assert(strcmp(pibp_get_version_string(), "0.8.1") == 0);
}

int
main(void)
{
    test_api_version_values();
    test_basic_and_versions();
    test_sizes_and_older_layouts();
    return 0;
}
