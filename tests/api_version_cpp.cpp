#include "pibp.h"

#include <cassert>
#include <cstring>
#include <type_traits>

static_assert(PIBP_VERSION_MAJOR == 0, "major version");
static_assert(PIBP_VERSION_MINOR == 8, "minor version");
static_assert(PIBP_VERSION_PATCH == 1, "patch version");
static_assert(PIBP_API_VERSION == 1, "API version");
static_assert(std::is_same<decltype(pibp_get_version_string()),
                           const char *>::value,
              "C linkage declaration");
static_assert(std::is_same<decltype(pibp_get_api_version()),
                           uint32_t>::value,
              "API version getter declaration");
static_assert(PIBP_API_VERSION_ENCODE(1, 0, 0) == 1, "API encoding");
static_assert(PIBP_API_VERSION_MAJOR(PIBP_API_VERSION) == 1, "API major");
static_assert(PIBP_API_VERSION_MINOR(PIBP_API_VERSION) == 0, "API minor");
static_assert(PIBP_API_VERSION_PATCH(PIBP_API_VERSION) == 0, "API patch");
static_assert(PIBP_OK == 0 && PIBP_ERROR == 1
                  && PIBP_INVALID_ARGUMENT == 2
                  && PIBP_INVALID_PNG == 3
                  && PIBP_UNSUPPORTED_FEATURE == 4
                  && PIBP_OUT_OF_MEMORY == 5
                  && PIBP_IO_ERROR == 6,
              "error enum ABI");
static_assert(PIBP_CHUNK_DEFAULT == 0 && PIBP_CHUNK_STRIP_SAFE == 1
                  && PIBP_CHUNK_STRIP_ALL == 2
                  && PIBP_CHUNK_STRIP == 3 && PIBP_CHUNK_KEEP == 4,
              "chunk mode enum ABI");

int
main()
{
    assert(std::strcmp(PIBP_VERSION_STRING, "0.8.1") == 0);
    assert(std::strcmp(PIBP_VERSION_STRING, pibp_get_version_string()) == 0);
    assert(pibp_get_api_version() == PIBP_API_VERSION);
    assert(pibp_get_api_version() == PIBP_API_VERSION_ENCODE(1, 0, 0));
    pibp_structp context = pibp_create_read_struct();
    assert(context != nullptr);
    pibp_infop info = pibp_create_info_struct(context);
    assert(info != nullptr);
    assert(std::strcmp(pibp_get_filter_name(PIBP_FILTER_AUTO), "auto") == 0);
    assert(pibp_get_selected_filter(info) == PIBP_FILTER_NONE);
    assert(pibp_get_chunk_count(info) == 0);
    assert(pibp_get_chunk_info(info, 0, nullptr, nullptr, nullptr, nullptr)
           == PIBP_INVALID_ARGUMENT);
    pibp_destroy_read_struct(&context);
    pibp_structp write = pibp_create_write_struct();
    assert(write != nullptr);
    assert(pibp_set_pibp_output(write, 0) == PIBP_OK);
    assert(pibp_get_error(write) == PIBP_OK);
    pibp_write_fn_ex write_cb = nullptr;
    pibp_read_fn_ex read_cb = nullptr;
    assert(pibp_set_write_callback_ex(write, write_cb, nullptr)
           == PIBP_INVALID_ARGUMENT);
    pibp_structp read_ctx = pibp_create_read_struct();
    assert(read_ctx != nullptr);
    assert(pibp_set_read_callback_ex(read_ctx, read_cb, nullptr)
           == PIBP_INVALID_ARGUMENT);
    pibp_destroy_read_struct(&read_ctx);
    pibp_destroy_write_struct(&write);
    assert(context == nullptr);
    return 0;
}
