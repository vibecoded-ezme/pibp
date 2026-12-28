#pragma once

#include "pibp.h"

#include <stdexcept>
#include <string>

namespace pibp
{
// Private exception type carrying the public error category.  Internal code
// throws this instead of relying on exception message text for classification.
class internal_error : public std::runtime_error
{
public:
    internal_error(pibp_error error, const std::string& message)
        : std::runtime_error(message),
          error_(error)
    {
    }

    pibp_error code() const noexcept { return error_; }

private:
    pibp_error error_;
};

[[noreturn]] inline void
raise(pibp_error error, const std::string& message)
{
    throw internal_error(error, message);
}
}  // namespace pibp
