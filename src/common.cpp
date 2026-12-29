#include "common.hpp"
#include "deflate_ops.hpp"
#include "internal_error.hpp"
#include "worker.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>
#ifdef PIBP_TEST_HOOKS
#include <atomic>
#include <mutex>
#endif

namespace pibp
{
size_t
thread_count(size_t requested)
{
    if (requested == 0) {
        const size_t hardware =
            std::max<size_t>(1, std::thread::hardware_concurrency());
        return std::min(MAX_THREADS, hardware);
    }
    return std::min(MAX_THREADS, std::max<size_t>(1, requested));
}

uint32_t
crc32_bytes(uint32_t crc, const void* data, size_t size)
{
    if (size == 0) {
        return crc;
    }
    return checksum_crc32(crc, data, size);
}

void
initialize_backends()
{
    static const bool initialized = [] {
        // initialize() marks providers whose init_once fails unavailable and
        // returns the first failure.  Continue with the providers that are
        // ready; a later request for an unavailable operation reports the
        // missing operation through selection.
        (void)deflate::initialize();
        // Resolve checksum operations before any worker threads start.
        (void)checksum_crc32(0, nullptr, 0);
        (void)checksum_adler32(1, nullptr, 0);
        return true;
    }();
    (void)initialized;
}

void
write_all(FILE* file, const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size != 0) {
        errno = 0;
        const size_t written = std::fwrite(bytes, 1, size, file);
        if (written == 0) {
            if (errno != 0) {
                raise(PIBP_IO_ERROR, pibp::String("write failed: ")
                                         + std::strerror(errno));
            }
            raise(PIBP_IO_ERROR, "write failed");
        }
        bytes += written;
        size -= written;
    }
}

#ifdef PIBP_TEST_HOOKS
namespace test
{
static std::mutex g_worker_failure_mutex;
static int g_worker_failure_after = -1;
static bool g_worker_allocation_failure = false;
static int g_worker_failure_starts = 0;
static int g_worker_start_count = 0;

void
configure_worker_failure(int fail_after, bool allocation_failure)
{
    std::lock_guard<std::mutex> lock(g_worker_failure_mutex);
    g_worker_failure_after = fail_after;
    g_worker_allocation_failure = allocation_failure;
    g_worker_failure_starts = 0;
}

void
reset_worker_failure()
{
    std::lock_guard<std::mutex> lock(g_worker_failure_mutex);
    g_worker_failure_after = -1;
    g_worker_allocation_failure = false;
    g_worker_failure_starts = 0;
}

int
worker_start_count()
{
    std::lock_guard<std::mutex> lock(g_worker_failure_mutex);
    return g_worker_start_count;
}
}  // namespace test

namespace detail
{
void
check_test_worker_start()
{
    std::lock_guard<std::mutex> lock(test::g_worker_failure_mutex);
    if (test::g_worker_failure_after < 0) {
        ++test::g_worker_start_count;
        return;
    }
    if (test::g_worker_failure_starts >= test::g_worker_failure_after) {
        if (test::g_worker_allocation_failure) {
            throw std::bad_alloc();
        }
        throw std::system_error(
            std::make_error_code(std::errc::resource_unavailable_try_again),
            "cannot start worker thread");
    }
    ++test::g_worker_failure_starts;
    ++test::g_worker_start_count;
}
}  // namespace detail
#endif

}  // namespace pibp
