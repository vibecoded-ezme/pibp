#include "pibp.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char RGB_PIXELS[] = {
    255, 0, 0, 0, 255, 0,
    0, 0, 255, 255, 255, 255
};

struct Buffer
{
    unsigned char *data;
    size_t size;
};

static struct Buffer
make_png_memory(void)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t *data = pibp_get_output_data(info, &size);
    assert(data != NULL && size != 0);
    struct Buffer buffer;
    buffer.data = (unsigned char *)malloc(size);
    assert(buffer.data != NULL);
    memcpy(buffer.data, data, size);
    buffer.size = size;
    pibp_destroy_write_struct(&write);
    return buffer;
}

static void
configure_image(pibp_structp write, pibp_infop info)
{
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, RGB_PIXELS, sizeof(RGB_PIXELS))
           == PIBP_OK);
    assert(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
}

static pibp_structp
new_read_context(pibp_infop *info)
{
    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    *info = pibp_create_info_struct(read);
    assert(*info != NULL);
    return read;
}

static pibp_structp
new_write_context(pibp_infop *info)
{
    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    *info = pibp_create_info_struct(write);
    assert(*info != NULL);
    return write;
}

struct ReadExState
{
    const unsigned char *data;
    size_t size;
    size_t pos;
    size_t max_read;
    size_t calls;
    int mode; /* 0 success, 1 explicit error, 2 invalid error, 3 fixed return */
    int raw_error;
    size_t fixed_return;
    const char *message;
    int message_mode;
    int old_calls;
};

static size_t
read_ex_callback(pibp_structp pibp,
                 void *buffer,
                 size_t length,
                 pibp_error *error,
                 char *message,
                 size_t message_capacity)
{
    struct ReadExState *state = (struct ReadExState *)pibp_get_io_ptr(pibp);
    assert(state != NULL);
    assert(error != NULL && message != NULL && message_capacity > 1);
    assert(*error == PIBP_OK);
    assert(message[0] == '\0');
    assert(message[message_capacity - 1] == '\0');
    ++state->calls;
    if (state->message_mode == 1) {
        memset(message, 'Z', message_capacity);
    } else if (state->message != NULL) {
        size_t length_text = strlen(state->message);
        if (length_text >= message_capacity) {
            length_text = message_capacity - 1;
        }
        if (length_text != 0) {
            memcpy(message, state->message, length_text);
        }
        message[length_text] = '\0';
    }
    if (state->mode == 1) {
        *error = (pibp_error)state->raw_error;
        return 0;
    }
    if (state->mode == 2) {
        *error = (pibp_error)state->raw_error;
        return 0;
    }
    if (state->mode == 3) {
        return state->fixed_return;
    }
    if (state->mode == 4) {
        /* Failure via invalid transfer with PIBP_OK and optional message. */
        return length + 1;
    }
    size_t available = state->size - state->pos;
    size_t take = length;
    if (take > available) {
        take = available;
    }
    if (take > state->max_read) {
        take = state->max_read;
    }
    if (take != 0) {
        memcpy(buffer, state->data + state->pos, take);
        state->pos += take;
    }
    return take;
}

static size_t
read_old_callback(pibp_structp pibp, void *buffer, size_t length)
{
    struct ReadExState *state = (struct ReadExState *)pibp_get_io_ptr(pibp);
    assert(state != NULL);
    ++state->old_calls;
    size_t available = state->size - state->pos;
    size_t take = length;
    if (take > available) {
        take = available;
    }
    if (take > state->max_read) {
        take = state->max_read;
    }
    if (take != 0) {
        memcpy(buffer, state->data + state->pos, take);
        state->pos += take;
    }
    return take;
}

struct WriteExState
{
    unsigned char data[4096];
    size_t size;
    size_t max_write;
    size_t calls;
    int mode; /* 0 success, 1 explicit error, 2 invalid error, 3 fixed return, 4 message-only failure */
    int raw_error;
    size_t fixed_return;
    const char *message;
    int message_mode;
    int old_calls;
};

static size_t
write_ex_callback(pibp_structp pibp,
                  const void *buffer,
                  size_t length,
                  pibp_error *error,
                  char *message,
                  size_t message_capacity)
{
    struct WriteExState *state = (struct WriteExState *)pibp_get_io_ptr(pibp);
    assert(state != NULL);
    assert(error != NULL && message != NULL && message_capacity > 1);
    assert(*error == PIBP_OK);
    assert(message[0] == '\0');
    assert(message[message_capacity - 1] == '\0');
    ++state->calls;
    if (state->message_mode == 1) {
        memset(message, 'Z', message_capacity);
    } else if (state->message != NULL) {
        size_t length_text = strlen(state->message);
        if (length_text >= message_capacity) {
            length_text = message_capacity - 1;
        }
        if (length_text != 0) {
            memcpy(message, state->message, length_text);
        }
        message[length_text] = '\0';
    }
    if (state->mode == 1) {
        *error = (pibp_error)state->raw_error;
        return 0;
    }
    if (state->mode == 2) {
        *error = (pibp_error)state->raw_error;
        return 0;
    }
    if (state->mode == 3) {
        return state->fixed_return;
    }
    if (state->mode == 4) {
        return 0;
    }
    size_t take = length;
    if (take > state->max_write) {
        take = state->max_write;
    }
    if (take > sizeof(state->data) - state->size) {
        take = sizeof(state->data) - state->size;
    }
    if (take != 0) {
        memcpy(state->data + state->size, buffer, take);
        state->size += take;
    }
    return take;
}

static size_t
write_old_callback(pibp_structp pibp, const void *buffer, size_t length)
{
    struct WriteExState *state = (struct WriteExState *)pibp_get_io_ptr(pibp);
    assert(state != NULL);
    ++state->old_calls;
    size_t take = length;
    if (take > state->max_write) {
        take = state->max_write;
    }
    if (take > sizeof(state->data) - state->size) {
        take = sizeof(state->data) - state->size;
    }
    if (take != 0) {
        memcpy(state->data + state->size, buffer, take);
        state->size += take;
    }
    return take;
}

static void
init_read_state(struct ReadExState *state,
                const struct Buffer *png,
                size_t max_read,
                int mode)
{
    memset(state, 0, sizeof(*state));
    state->data = png->data;
    state->size = png->size;
    state->max_read = max_read;
    state->mode = mode;
    state->raw_error = PIBP_OK;
}

static void
init_write_state(struct WriteExState *state,
                 size_t max_write,
                 int mode)
{
    memset(state, 0, sizeof(*state));
    state->max_write = max_write;
    state->mode = mode;
    state->raw_error = PIBP_OK;
}

static void
test_success_and_partial_transfers(const struct Buffer *png)
{
    struct ReadExState read_state;
    init_read_state(&read_state, png, 3, 0);
    read_state.message = "ignored on success";
    pibp_infop rinfo = NULL;
    pibp_structp read = new_read_context(&rinfo);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
           == PIBP_OK);
    assert(pibp_get_io_ptr(read) == &read_state);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_read_image(read, rinfo) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);
    assert(read_state.calls > 2);
    assert(pibp_get_error(read) == PIBP_OK);
    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(rinfo, &size);
    assert(pixels != NULL && size == sizeof(RGB_PIXELS));
    assert(memcmp(pixels, RGB_PIXELS, size) == 0);
    pibp_destroy_read_struct(&read);

    struct WriteExState write_state;
    init_write_state(&write_state, 5, 0);
    write_state.message = "ignored on success";
    pibp_infop winfo = NULL;
    pibp_structp write = new_write_context(&winfo);
    configure_image(write, winfo);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_get_io_ptr(write) == &write_state);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    assert(write_state.calls > 2);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(write_state.size == png->size);
    assert(memcmp(write_state.data, png->data, png->size) == 0);
    pibp_destroy_write_struct(&write);
}

static void
test_explicit_errors(const struct Buffer *png)
{
    const pibp_error errors[] = {
        PIBP_ERROR,
        PIBP_INVALID_ARGUMENT,
        PIBP_INVALID_PNG,
        PIBP_UNSUPPORTED_FEATURE,
        PIBP_OUT_OF_MEMORY,
        PIBP_IO_ERROR
    };
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        struct ReadExState read_state;
        init_read_state(&read_state, png, 5, 1);
        read_state.raw_error = (int)errors[i];
        read_state.message = "read callback diagnostic";
        pibp_infop rinfo = NULL;
        pibp_structp read = new_read_context(&rinfo);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
               == PIBP_OK);
        assert(pibp_read_info(read, rinfo) == errors[i]);
        assert(pibp_get_error(read) == errors[i]);
        assert(strcmp(pibp_get_error_message(read),
                      "read callback diagnostic") == 0);
        assert(pibp_read_image(read, rinfo) != PIBP_OK);
        pibp_destroy_read_struct(&read);

        struct WriteExState write_state;
        init_write_state(&write_state, 5, 1);
        write_state.raw_error = (int)errors[i];
        write_state.message = "write callback diagnostic";
        pibp_infop winfo = NULL;
        pibp_structp write = new_write_context(&winfo);
        configure_image(write, winfo);
        assert(pibp_set_write_callback_ex(write, write_ex_callback,
                                          &write_state) == PIBP_OK);
        assert(pibp_write_info(write, winfo) == PIBP_OK);
        assert(pibp_write_image(write, winfo) == errors[i]);
        assert(pibp_get_error(write) == errors[i]);
        assert(strcmp(pibp_get_error_message(write),
                      "write callback diagnostic") == 0);
        pibp_destroy_write_struct(&write);
    }
}

static void
test_default_errors_and_invalid_values(const struct Buffer *png)
{
    /* Failure without an explicit error code. */
    {
        struct ReadExState state;
        init_read_state(&state, png, 5, 4);
        state.message = NULL;
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(pibp_get_error(read) == PIBP_IO_ERROR);
        assert(pibp_get_error_message(read)[0] != '\0');
        pibp_destroy_read_struct(&read);
    }
    {
        struct WriteExState state;
        init_write_state(&state, 5, 4);
        state.message = NULL;
        pibp_infop info = NULL;
        pibp_structp write = new_write_context(&info);
        configure_image(write, info);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(pibp_get_error(write) == PIBP_IO_ERROR);
        assert(pibp_get_error_message(write)[0] != '\0');
        pibp_destroy_write_struct(&write);
    }

    /* Invalid error values and PIBP_OK with bad transfer. */
    const int invalid_values[] = { 7, 99, -1 };
    for (size_t i = 0; i < sizeof(invalid_values) / sizeof(invalid_values[0]);
         ++i) {
        struct ReadExState state;
        init_read_state(&state, png, 5, 2);
        state.raw_error = invalid_values[i];
        state.message = "invalid code message";
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_ERROR);
        assert(pibp_get_error(read) == PIBP_ERROR);
        assert(strcmp(pibp_get_error_message(read),
                      "invalid code message") == 0);
        pibp_destroy_read_struct(&read);

        struct WriteExState wstate;
        init_write_state(&wstate, 5, 2);
        wstate.raw_error = invalid_values[i];
        wstate.message = NULL;
        pibp_infop winfo = NULL;
        pibp_structp write = new_write_context(&winfo);
        configure_image(write, winfo);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &wstate)
               == PIBP_OK);
        assert(pibp_write_info(write, winfo) == PIBP_OK);
        assert(pibp_write_image(write, winfo) == PIBP_ERROR);
        assert(pibp_get_error(write) == PIBP_ERROR);
        assert(pibp_get_error_message(write)[0] != '\0');
        pibp_destroy_write_struct(&write);
    }

    /* PIBP_OK with invalid transfer must not be treated as success. */
    {
        struct ReadExState state;
        init_read_state(&state, png, 5, 3);
        state.fixed_return = 64U * 1024U + 1U;
        state.message = "invalid transfer message";
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(pibp_get_error(read) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(read),
                      "invalid transfer message") == 0);
        pibp_destroy_read_struct(&read);
    }
    {
        struct WriteExState state;
        init_write_state(&state, 5, 3);
        state.fixed_return = 0;
        state.message = "write no progress";
        pibp_infop info = NULL;
        pibp_structp write = new_write_context(&info);
        configure_image(write, info);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(pibp_get_error(write) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(write), "write no progress")
               == 0);
        pibp_destroy_write_struct(&write);
    }
    {
        struct WriteExState state;
        init_write_state(&state, 5, 3);
        state.fixed_return = 99999;
        state.message = NULL;
        pibp_infop info = NULL;
        pibp_structp write = new_write_context(&info);
        configure_image(write, info);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(pibp_get_error(write) == PIBP_IO_ERROR);
        pibp_destroy_write_struct(&write);
    }
}

static void
test_messages(const struct Buffer *png)
{
    /* Normal diagnostic, read and write paths. */
    {
        struct ReadExState state;
        init_read_state(&state, png, 5, 1);
        state.raw_error = PIBP_INVALID_PNG;
        state.message = "read copied message";
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_INVALID_PNG);
        assert(strcmp(pibp_get_error_message(read),
                      "read copied message") == 0);
        pibp_destroy_read_struct(&read);
    }
    {
        struct WriteExState state;
        init_write_state(&state, 5, 1);
        state.raw_error = PIBP_INVALID_PNG;
        state.message = "write copied message";
        pibp_infop info = NULL;
        pibp_structp write = new_write_context(&info);
        configure_image(write, info);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_INVALID_PNG);
        assert(strcmp(pibp_get_error_message(write),
                      "write copied message") == 0);
        pibp_destroy_write_struct(&write);
    }

    /* No application diagnostic written by the callback (no source text or an
       empty source) uses the library fallback diagnostic and never leaves the
       context message uninitialized. */
    {
        struct ReadExState state;
        init_read_state(&state, png, 5, 1);
        state.raw_error = PIBP_IO_ERROR;
        state.message = NULL;
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(pibp_get_error_message(read)[0] != '\0');
        pibp_destroy_read_struct(&read);
    }
    {
        struct ReadExState state;
        init_read_state(&state, png, 5, 1);
        state.raw_error = PIBP_IO_ERROR;
        state.message = "";
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(pibp_get_error_message(read)[0] != '\0');
        pibp_destroy_read_struct(&read);
    }
    {
        struct WriteExState state;
        init_write_state(&state, 5, 1);
        state.raw_error = PIBP_UNSUPPORTED_FEATURE;
        state.message = "";
        pibp_infop info = NULL;
        pibp_structp write = new_write_context(&info);
        configure_image(write, info);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_UNSUPPORTED_FEATURE);
        assert(pibp_get_error_message(write)[0] != '\0');
        pibp_destroy_write_struct(&write);
    }

    /* Message-only failure: error falls back to I/O; buffer message retained. */
    {
        struct ReadExState state;
        init_read_state(&state, png, 5, 4);
        state.message = "message without code";
        pibp_infop info = NULL;
        pibp_structp read = new_read_context(&info);
        assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(read),
                      "message without code") == 0);
        pibp_destroy_read_struct(&read);
    }
    {
        struct WriteExState state;
        init_write_state(&state, 5, 4);
        state.message = "write message without code";
        pibp_infop info = NULL;
        pibp_structp write = new_write_context(&info);
        configure_image(write, info);
        assert(pibp_set_write_callback_ex(write, write_ex_callback, &state)
               == PIBP_OK);
        assert(pibp_write_info(write, info) == PIBP_OK);
        assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
        assert(strcmp(pibp_get_error_message(write),
                      "write message without code") == 0);
        pibp_destroy_write_struct(&write);
    }

    /* Maximum-length and truncated diagnostics; both read and write paths. */
    char max_message[256];
    memset(max_message, 'A', 255);
    max_message[255] = '\0';
    char long_message[401];
    memset(long_message, 'B', 400);
    long_message[400] = '\0';
    for (int path = 0; path < 2; ++path) {
        for (int kind = 0; kind < 2; ++kind) {
            const char *text = kind == 0 ? max_message : long_message;
            const char expected = kind == 0 ? 'A' : 'B';
            pibp_infop info = NULL;
            if (path == 0) {
                struct ReadExState state;
                init_read_state(&state, png, 5, 1);
                state.raw_error = PIBP_ERROR;
                state.message = text;
                pibp_structp read = new_read_context(&info);
                assert(pibp_set_read_callback_ex(read, read_ex_callback,
                                                 &state) == PIBP_OK);
                assert(pibp_read_info(read, info) == PIBP_ERROR);
                const char *message = pibp_get_error_message(read);
                assert(strlen(message) == 255);
                for (size_t i = 0; i < 255; ++i) {
                    assert(message[i] == expected);
                }
                pibp_destroy_read_struct(&read);
            } else {
                struct WriteExState state;
                init_write_state(&state, 5, 1);
                state.raw_error = PIBP_ERROR;
                state.message = text;
                pibp_structp write = new_write_context(&info);
                configure_image(write, info);
                assert(pibp_set_write_callback_ex(write, write_ex_callback,
                                                  &state) == PIBP_OK);
                assert(pibp_write_info(write, info) == PIBP_OK);
                assert(pibp_write_image(write, info) == PIBP_ERROR);
                const char *message = pibp_get_error_message(write);
                assert(strlen(message) == 255);
                for (size_t i = 0; i < 255; ++i) {
                    assert(message[i] == expected);
                }
                pibp_destroy_write_struct(&write);
            }
        }
    }

    /* Callback fills the entire supplied buffer without NUL termination:
       library must cap at capacity, force the final byte NUL, and never read
       beyond the supplied capacity. */
    for (int path = 0; path < 2; ++path) {
        pibp_infop info = NULL;
        if (path == 0) {
            struct ReadExState state;
            init_read_state(&state, png, 5, 1);
            state.raw_error = PIBP_IO_ERROR;
            state.message_mode = 1;
            pibp_structp read = new_read_context(&info);
            assert(pibp_set_read_callback_ex(read, read_ex_callback, &state)
                   == PIBP_OK);
            assert(pibp_read_info(read, info) == PIBP_IO_ERROR);
            const char *message = pibp_get_error_message(read);
            assert(strlen(message) == 255);
            for (size_t i = 0; i < 255; ++i) {
                assert(message[i] == 'Z');
            }
            pibp_destroy_read_struct(&read);
        } else {
            struct WriteExState state;
            init_write_state(&state, 5, 1);
            state.raw_error = PIBP_IO_ERROR;
            state.message_mode = 1;
            pibp_structp write = new_write_context(&info);
            configure_image(write, info);
            assert(pibp_set_write_callback_ex(write, write_ex_callback,
                                              &state) == PIBP_OK);
            assert(pibp_write_info(write, info) == PIBP_OK);
            assert(pibp_write_image(write, info) == PIBP_IO_ERROR);
            const char *message = pibp_get_error_message(write);
            assert(strlen(message) == 255);
            for (size_t i = 0; i < 255; ++i) {
                assert(message[i] == 'Z');
            }
            pibp_destroy_write_struct(&write);
        }
    }
}

static void
test_mixing_old_and_new_and_validation(const struct Buffer *png)
{
    /* Registration validation. */
    struct ReadExState read_state;
    init_read_state(&read_state, png, 5, 0);
    assert(pibp_set_read_callback_ex(NULL, read_ex_callback, &read_state)
           == PIBP_INVALID_ARGUMENT);
    pibp_infop rinfo = NULL;
    pibp_structp read = new_read_context(&rinfo);
    assert(pibp_set_read_callback_ex(read, NULL, &read_state)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(read) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
           == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_get_io_ptr(read) == &read_state);
    pibp_destroy_read_struct(&read);

    pibp_infop winfo = NULL;
    pibp_structp write = new_write_context(&winfo);
    configure_image(write, winfo);
    struct WriteExState write_state;
    init_write_state(&write_state, 5, 0);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_set_write_callback_ex(write, NULL, &write_state)
           == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error(write) == PIBP_INVALID_ARGUMENT);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);

    /* Old -> ex replacement on read; only ex is invoked. */
    init_read_state(&read_state, png, 5, 0);
    read = new_read_context(&rinfo);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
           == PIBP_OK);
    assert(pibp_set_read_callback(read, read_old_callback, &read_state)
           == PIBP_OK);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
           == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(read_state.calls != 0);
    assert(read_state.old_calls == 0);
    pibp_destroy_read_struct(&read);

    /* ex -> old replacement on read; only old is invoked. */
    init_read_state(&read_state, png, 5, 0);
    read = new_read_context(&rinfo);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
           == PIBP_OK);
    assert(pibp_set_read_callback(read, read_old_callback, &read_state)
           == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(read_state.calls == 0);
    assert(read_state.old_calls != 0);
    pibp_destroy_read_struct(&read);

    /* Read callback replacement does not affect an independent write
       callback configuration and vice versa. */
    init_read_state(&read_state, png, 5, 0);
    init_write_state(&write_state, 5, 0);
    read = new_read_context(&rinfo);
    write = new_write_context(&winfo);
    configure_image(write, winfo);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &read_state)
           == PIBP_OK);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_set_read_callback(read, read_old_callback, &read_state)
           == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(read_state.old_calls != 0);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(write_state.calls != 0);
    assert(write_state.old_calls == 0);
    pibp_destroy_read_struct(&read);
    pibp_destroy_write_struct(&write);

    /* Old -> ex and ex -> old replacement on write. */
    init_write_state(&write_state, 5, 0);
    write = new_write_context(&winfo);
    configure_image(write, winfo);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_set_write_callback(write, write_old_callback, &write_state)
           == PIBP_OK);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(write_state.calls != 0);
    assert(write_state.old_calls == 0);
    pibp_destroy_write_struct(&write);

    init_write_state(&write_state, 5, 0);
    write = new_write_context(&winfo);
    configure_image(write, winfo);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &write_state)
           == PIBP_OK);
    assert(pibp_set_write_callback(write, write_old_callback, &write_state)
           == PIBP_OK);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(write_state.calls == 0);
    assert(write_state.old_calls != 0);
    pibp_destroy_write_struct(&write);
}

static void
test_recovery_and_independent_contexts(const struct Buffer *png)
{
    /* Read callback failure then successful memory decode and callback
       decode; error state clears on success. */
    struct ReadExState failing;
    init_read_state(&failing, png, 5, 1);
    failing.raw_error = PIBP_INVALID_PNG;
    failing.message = "bad input callback";
    pibp_infop rinfo = NULL;
    pibp_structp read = new_read_context(&rinfo);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &failing)
           == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_INVALID_PNG);
    assert(pibp_get_error(read) == PIBP_INVALID_PNG);
    assert(pibp_set_read_memory(read, png->data, png->size) == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_read_image(read, rinfo) == PIBP_OK);
    assert(pibp_read_end(read) == PIBP_OK);
    struct ReadExState good;
    init_read_state(&good, png, 4, 0);
    assert(pibp_set_read_callback_ex(read, read_ex_callback, &good)
           == PIBP_OK);
    assert(pibp_read_info(read, rinfo) == PIBP_OK);
    assert(pibp_get_error(read) == PIBP_OK);
    pibp_destroy_read_struct(&read);

    /* Write callback failure invalidates image; reconfiguring succeeds. */
    struct WriteExState wfail;
    init_write_state(&wfail, 5, 1);
    wfail.raw_error = PIBP_IO_ERROR;
    wfail.message = "write callback failed";
    pibp_infop winfo = NULL;
    pibp_structp write = new_write_context(&winfo);
    configure_image(write, winfo);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &wfail)
           == PIBP_OK);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_IO_ERROR);
    assert(pibp_write_end(write) == PIBP_ERROR);
    struct WriteExState wgood;
    init_write_state(&wgood, 5, 0);
    configure_image(write, winfo);
    assert(pibp_set_write_callback_ex(write, write_ex_callback, &wgood)
           == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    assert(pibp_write_info(write, winfo) == PIBP_OK);
    assert(pibp_write_image(write, winfo) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    assert(wgood.size == png->size);
    assert(memcmp(wgood.data, png->data, png->size) == 0);
    pibp_destroy_write_struct(&write);

    /* Independent contexts preserve their own errors and messages. */
    struct ReadExState state1;
    struct ReadExState state2;
    init_read_state(&state1, png, 5, 1);
    init_read_state(&state2, png, 5, 1);
    state1.raw_error = PIBP_INVALID_PNG;
    state1.message = "context one error";
    state2.raw_error = PIBP_OUT_OF_MEMORY;
    state2.message = "context two error";
    pibp_infop info1 = NULL;
    pibp_infop info2 = NULL;
    pibp_structp ctx1 = new_read_context(&info1);
    pibp_structp ctx2 = new_read_context(&info2);
    assert(pibp_set_read_callback_ex(ctx1, read_ex_callback, &state1)
           == PIBP_OK);
    assert(pibp_set_read_callback_ex(ctx2, read_ex_callback, &state2)
           == PIBP_OK);
    assert(pibp_read_info(ctx1, info1) == PIBP_INVALID_PNG);
    assert(pibp_read_info(ctx2, info2) == PIBP_OUT_OF_MEMORY);
    assert(pibp_get_error(ctx1) == PIBP_INVALID_PNG);
    assert(strcmp(pibp_get_error_message(ctx1), "context one error") == 0);
    assert(pibp_get_error(ctx2) == PIBP_OUT_OF_MEMORY);
    assert(strcmp(pibp_get_error_message(ctx2), "context two error") == 0);
    assert(pibp_set_read_memory(ctx1, png->data, png->size) == PIBP_OK);
    assert(pibp_get_error(ctx1) == PIBP_OK);
    assert(pibp_get_error(ctx2) == PIBP_OUT_OF_MEMORY);
    assert(strcmp(pibp_get_error_message(ctx2), "context two error") == 0);
    pibp_destroy_read_struct(&ctx1);
    pibp_destroy_read_struct(&ctx2);
}

int
main(void)
{
    struct Buffer png = make_png_memory();
    test_success_and_partial_transfers(&png);
    test_explicit_errors(&png);
    test_default_errors_and_invalid_values(&png);
    test_messages(&png);
    test_mixing_old_and_new_and_validation(&png);
    test_recovery_and_independent_contexts(&png);
    free(png.data);
    puts("error-aware callback tests passed");
    return 0;
}
