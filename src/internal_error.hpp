#pragma once

#include "pibp.h"
#include "allocator.hpp"

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>

namespace pibp
{
// Private exception type carrying the public error category.  Internal code
// throws this instead of relying on exception message text for classification.
// It derives from std::runtime_error to preserve the private backend/tests
// contract; the standard exception message storage uses the C++ runtime
// allocator and is not controlled by pibp_set_allocator().
class internal_error : public std::runtime_error
{
public:
    internal_error(pibp_error error, const char* message)
        : std::runtime_error(message != nullptr ? message : ""),
          error_(error)
    {
    }

    internal_error(pibp_error error, const String& message)
        : std::runtime_error(message.c_str()),
          error_(error)
    {
    }

    internal_error(pibp_error error, const std::string& message)
        : std::runtime_error(message),
          error_(error)
    {
    }

    pibp_error code() const noexcept { return error_; }

private:
    pibp_error error_{ PIBP_ERROR };
};

[[noreturn]] inline void
raise(pibp_error error, const char* message)
{
    throw internal_error(error, message);
}

[[noreturn]] inline void
raise(pibp_error error, const String& message)
{
    throw internal_error(error, message);
}

[[noreturn]] inline void
raise(pibp_error error, const std::string& message)
{
    throw internal_error(error, message);
}
}  // namespace pibp
