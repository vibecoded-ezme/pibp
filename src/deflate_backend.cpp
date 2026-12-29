#include "deflate_backend.hpp"

#include <atomic>
#include <climits>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>

namespace pibp::deflate
{
namespace
{
enum class ProviderLifecycle : uint8_t
{
    uninitialized = 0,
    initializing,
    ready,
    failed
};

struct RegisteredProvider
{
    const provider_descriptor* provider{ nullptr };
    int priority{ 0 };
    ProviderLifecycle lifecycle{ ProviderLifecycle::uninitialized };
};

struct Registry
{
    std::mutex builtin_mutex;
    std::atomic<bool> builtin_registered{ false };
    std::mutex mutex;
    std::condition_variable init_cv;
    std::thread::id initializing_thread{};
    std::vector<RegisteredProvider> providers;
    result first_failure{ result::ok };
    std::atomic<uint64_t> version{ 0 };
};

Registry&
registry()
{
    static Registry value;
    return value;
}

bool
validate_header(const descriptor_header& header,
                size_t minimum_size,
                uint32_t expected_abi)
{
    if (header.struct_size < minimum_size) {
        return false;
    }
    if (header.abi_version != expected_abi) {
        return false;
    }
    return true;
}

bool
is_compression_kind(operation_kind kind)
{
    return kind == operation_kind::compress_oneshot
        || kind == operation_kind::compress_stream;
}

bool
matches_request(const selection_request& request,
                const operation_descriptor* operation)
{
    if (operation == nullptr || operation->kind != request.kind) {
        return false;
    }
    if ((operation->requirements & request.required_capabilities)
        != request.required_capabilities) {
        return false;
    }
    if (is_compression_kind(operation->kind)) {
        if (request.level < operation->min_level
            || request.level > operation->max_level) {
            return false;
        }
    }
    switch (operation->kind) {
        case operation_kind::compress_oneshot:
        case operation_kind::compress_stream:
            return operation->stream_format == format::raw
                && request.stream_format == format::raw;
        case operation_kind::decompress_oneshot:
        case operation_kind::decompress_stream:
            return (operation->stream_format == format::raw
                    || operation->stream_format == format::zlib)
                && operation->stream_format == request.stream_format;
        case operation_kind::crc32_update:
        case operation_kind::adler32_update:
        case operation_kind::adler32_combine:
            return operation->stream_format == format::none
                && request.stream_format == format::none;
        default:
            return false;
    }
}

void
ensure_builtin_registered()
{
    Registry& state = registry();
    if (state.builtin_registered.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(state.builtin_mutex);
    if (state.builtin_registered.load(std::memory_order_relaxed)) {
        return;
    }
    register_builtin_providers();
    state.builtin_registered.store(true, std::memory_order_release);
}
}  // namespace

result
validate_operation_descriptor(const operation_descriptor* operation)
{
    if (operation == nullptr) {
        return result::invalid_data;
    }
    if (!validate_header(operation->header, operation_descriptor_min_size,
                         backend_abi_version)) {
        return result::invalid_data;
    }
    if (operation->ops == nullptr) {
        return result::invalid_data;
    }
    switch (operation->kind) {
        case operation_kind::compress_oneshot: {
            if (operation->stream_format != format::raw) {
                return result::invalid_data;
            }
            const auto* ops =
                static_cast<const compress_oneshot_ops*>(operation->ops);
            if (ops->create == nullptr || ops->destroy == nullptr
                || ops->compress == nullptr) {
                return result::invalid_data;
            }
            return result::ok;
        }
        case operation_kind::compress_stream: {
            if (operation->stream_format != format::raw) {
                return result::invalid_data;
            }
            const auto* ops =
                static_cast<const compress_stream_ops*>(operation->ops);
            if (ops->create == nullptr || ops->destroy == nullptr
                || ops->compress == nullptr) {
                return result::invalid_data;
            }
            const bool has_reset =
                (operation->requirements & cap_stream_reset) != 0;
            if (has_reset != (ops->reset != nullptr)) {
                return result::invalid_data;
            }
            const bool has_bound =
                (operation->requirements & cap_stream_bound) != 0;
            if (has_bound != (ops->bound != nullptr)) {
                return result::invalid_data;
            }
            return result::ok;
        }
        case operation_kind::decompress_oneshot: {
            if (operation->stream_format != format::raw
                && operation->stream_format != format::zlib) {
                return result::invalid_data;
            }
            const auto* ops =
                static_cast<const decompress_oneshot_ops*>(operation->ops);
            if (ops->create == nullptr || ops->destroy == nullptr
                || ops->decompress == nullptr) {
                return result::invalid_data;
            }
            return result::ok;
        }
        case operation_kind::decompress_stream: {
            if (operation->stream_format != format::raw
                && operation->stream_format != format::zlib) {
                return result::invalid_data;
            }
            const auto* ops =
                static_cast<const decompress_stream_ops*>(operation->ops);
            if (ops->create == nullptr || ops->destroy == nullptr
                || ops->decompress == nullptr) {
                return result::invalid_data;
            }
            const bool has_reset =
                (operation->requirements & cap_stream_reset) != 0;
            if (has_reset != (ops->reset != nullptr)) {
                return result::invalid_data;
            }
            return result::ok;
        }
        case operation_kind::crc32_update: {
            if (operation->stream_format != format::none) {
                return result::invalid_data;
            }
            const auto* ops = static_cast<const crc32_ops*>(operation->ops);
            if (ops->update == nullptr) {
                return result::invalid_data;
            }
            return result::ok;
        }
        case operation_kind::adler32_update: {
            if (operation->stream_format != format::none) {
                return result::invalid_data;
            }
            const auto* ops = static_cast<const adler32_ops*>(operation->ops);
            if (ops->update == nullptr) {
                return result::invalid_data;
            }
            return result::ok;
        }
        case operation_kind::adler32_combine: {
            if (operation->stream_format != format::none) {
                return result::invalid_data;
            }
            const auto* ops =
                static_cast<const adler32_combine_ops*>(operation->ops);
            if (ops->combine == nullptr) {
                return result::invalid_data;
            }
            return result::ok;
        }
        default:
            return result::unsupported;
    }
}

result
validate_provider_descriptor(const provider_descriptor* provider)
{
    if (provider == nullptr) {
        return result::invalid_data;
    }
    if (!validate_header(provider->header, provider_descriptor_min_size,
                         backend_abi_version)) {
        return result::invalid_data;
    }
    if (provider->operation_count != 0 && provider->operations == nullptr) {
        return result::invalid_data;
    }
    for (size_t i = 0; i < provider->operation_count; ++i) {
        const result check =
            validate_operation_descriptor(&provider->operations[i]);
        if (check != result::ok) {
            return check;
        }
    }
    return result::ok;
}

result
register_provider(const provider_descriptor* provider, int priority)
{
    const result check = validate_provider_descriptor(provider);
    if (check != result::ok) {
        return check;
    }
    Registry& state = registry();
    std::lock_guard<std::mutex> lock(state.mutex);
    for (const RegisteredProvider& existing : state.providers) {
        if (existing.provider == provider) {
            return result::ok;
        }
        if (existing.provider->implementation_id
            == provider->implementation_id) {
            return result::invalid_data;
        }
    }
    try {
        state.providers.push_back(RegisteredProvider{
            provider, priority, ProviderLifecycle::uninitialized });
    } catch (const std::bad_alloc&) {
        return result::out_of_memory;
    }
    state.version.fetch_add(1, std::memory_order_release);
    return result::ok;
}

result
initialize()
{
    ensure_builtin_registered();
    Registry& state = registry();
    bool changed = false;
    std::unique_lock<std::mutex> lock(state.mutex);
    for (;;) {
        // A provider's init_once() may call back into the registry (select,
        // register, or initialize).  Release the registry lock while running
        // it, but serialize initialization across unrelated threads.
        bool waiting_for_other_thread = false;
        for (const RegisteredProvider& entry : state.providers) {
            if (entry.lifecycle == ProviderLifecycle::initializing
                && state.initializing_thread != std::this_thread::get_id()) {
                waiting_for_other_thread = true;
                break;
            }
        }
        if (waiting_for_other_thread) {
            state.init_cv.wait(lock);
            continue;
        }
        size_t index = state.providers.size();
        for (size_t i = 0; i < state.providers.size(); ++i) {
            if (state.providers[i].lifecycle
                == ProviderLifecycle::uninitialized) {
                index = i;
                break;
            }
        }
        if (index == state.providers.size()) {
            if (changed) {
                state.version.fetch_add(1, std::memory_order_release);
            }
            return state.first_failure;
        }
        const provider_descriptor* provider = state.providers[index].provider;
        state.providers[index].lifecycle = ProviderLifecycle::initializing;
        state.initializing_thread = std::this_thread::get_id();
        lock.unlock();
        result init = result::ok;
        if (provider->init_once != nullptr) {
            try {
                init = provider->init_once();
            } catch (const std::bad_alloc&) {
                init = result::out_of_memory;
            } catch (...) {
                init = result::backend_error;
            }
        }
        lock.lock();
        state.providers[index].lifecycle = init == result::ok
            ? ProviderLifecycle::ready : ProviderLifecycle::failed;
        if (init != result::ok && state.first_failure == result::ok) {
            state.first_failure = init;
        }
        state.initializing_thread = std::thread::id{};
        changed = true;
        state.init_cv.notify_all();
    }
}

result
select_operation(const selection_request& request,
                 const operation_descriptor** out_operation)
{
    if (out_operation == nullptr) {
        return result::invalid_data;
    }
    *out_operation = nullptr;
    ensure_builtin_registered();
    Registry& state = registry();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (request.exact != nullptr) {
        for (const RegisteredProvider& entry : state.providers) {
            if (entry.lifecycle != ProviderLifecycle::ready) {
                continue;
            }
            for (size_t i = 0; i < entry.provider->operation_count; ++i) {
                const operation_descriptor* candidate =
                    &entry.provider->operations[i];
                if (candidate == request.exact) {
                    if (!matches_request(request, candidate)) {
                        return result::unsupported;
                    }
                    *out_operation = candidate;
                    return result::ok;
                }
            }
        }
        return result::unsupported;
    }

    const operation_descriptor* best = nullptr;
    const provider_descriptor* best_provider = nullptr;
    int best_priority = INT_MIN;
    for (const RegisteredProvider& entry : state.providers) {
        if (entry.lifecycle != ProviderLifecycle::ready) {
            continue;
        }
        for (size_t i = 0; i < entry.provider->operation_count; ++i) {
            const operation_descriptor* candidate =
                &entry.provider->operations[i];
            if (!matches_request(request, candidate)) {
                continue;
            }
            if (best == nullptr || entry.priority > best_priority
                || (entry.priority == best_priority
                    && entry.provider->implementation_id
                        < best_provider->implementation_id)) {
                best = candidate;
                best_provider = entry.provider;
                best_priority = entry.priority;
            }
        }
    }
    if (best == nullptr) {
        return result::unsupported;
    }
    *out_operation = best;
    return result::ok;
}

uint64_t
registry_version()
{
    Registry& state = registry();
    return state.version.load(std::memory_order_acquire);
}

std::vector<const operation_descriptor*>
enumerate_operations(operation_kind kind)
{
    ensure_builtin_registered();
    Registry& state = registry();
    std::vector<const operation_descriptor*> result;
    std::lock_guard<std::mutex> lock(state.mutex);
    for (const RegisteredProvider& entry : state.providers) {
        if (entry.lifecycle != ProviderLifecycle::ready) {
            continue;
        }
        for (size_t i = 0; i < entry.provider->operation_count; ++i) {
            const operation_descriptor* candidate =
                &entry.provider->operations[i];
            if (candidate->kind == kind) {
                result.push_back(candidate);
            }
        }
    }
    return result;
}

#ifdef PIBP_DEFLATE_TEST_HOOKS
void
reset_registry_for_tests()
{
    Registry& state = registry();
    std::lock_guard<std::mutex> builtin_lock(state.builtin_mutex);
    std::lock_guard<std::mutex> lock(state.mutex);
    state.providers.clear();
    state.first_failure = result::ok;
    state.initializing_thread = std::thread::id{};
    state.init_cv.notify_all();
    state.version.fetch_add(1, std::memory_order_release);
    // Suppress automatic built-in registration until the test explicitly asks
    // for register_builtin_providers().
    state.builtin_registered.store(true, std::memory_order_release);
}
#endif
}  // namespace pibp::deflate
