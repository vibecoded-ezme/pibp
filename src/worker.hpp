#pragma once

#include "allocator.hpp"

#include <thread>
#include <type_traits>
#include <utility>

namespace pibp
{
#ifdef PIBP_TEST_HOOKS
namespace test
{
// Private test-only failure injection.  fail_after < 0 disables injection;
// 0 fails the next worker start, 1 allows one start and fails the next, etc.
// allocation_failure selects std::bad_alloc instead of std::system_error.
void configure_worker_failure(int fail_after, bool allocation_failure);
void reset_worker_failure();
int worker_start_count();
}  // namespace test

namespace detail
{
void check_test_worker_start();
}
#endif

template <typename Function>
std::thread
spawn_worker(Function&& function)
{
#ifdef PIBP_TEST_HOOKS
    detail::check_test_worker_start();
#endif
    // Every worker starts with the spawning operation's allocator so its
    // scratch containers and provider states use the context allocator.
    AllocatorCallbacks callbacks = current_allocator();
    using Decayed = std::decay_t<Function>;
    return std::thread([callbacks, function = Decayed(std::forward<Function>(function))]() mutable {
        AllocatorScope scope(callbacks);
        function();
    });
}
}  // namespace pibp
