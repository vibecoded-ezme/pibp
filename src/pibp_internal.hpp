#pragma once

#include <cstring>
#include <exception>

#include "pibp.h"
#include "png.hpp"

namespace pibp
{
pibp_error fail(pibp_structp pibp, pibp_error error, const char *message);
pibp_error record_exception(pibp_structp pibp, const std::exception& exception);
[[noreturn]] void raise_callback_error(pibp_error error,
                                       const char *message,
                                       size_t message_capacity,
                                       const char *fallback);

inline int
callback_error_value(const pibp_error *error) noexcept
{
    int value = 0;
    static_assert(sizeof(value) == sizeof(*error),
                  "pibp_error must be int-sized for callback error reading");
    std::memcpy(&value, error, sizeof(value));
    return value;
}

const Image* write_state_image(const pibp_structp context);
pibp_error assign_write_image(pibp_structp context,
                              pibp_infop info,
                              Image&& image);
const uint8_t *write_memory_data(const pibp_structp context, size_t *size);
}  // namespace pibp
