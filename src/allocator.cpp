#include "allocator.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

namespace pibp
{
namespace
{
constexpr uint64_t ALLOCATION_MAGIC = 0x50494250414C4C4FULL;

struct alignas(std::max_align_t) AllocationHeader
{
    void* raw_base;
    AllocatorCallbacks callbacks;
    size_t size;
    uint64_t magic;
};

static_assert(sizeof(AllocationHeader) % alignof(std::max_align_t) == 0,
              "allocation header must preserve max_align_t alignment");

void*
default_malloc(void* user_data, size_t size) noexcept
{
    (void)user_data;
    return std::malloc(size);
}

void*
default_realloc(void* user_data, void* pointer, size_t size) noexcept
{
    (void)user_data;
    return std::realloc(pointer, size);
}

void
default_free(void* user_data, void* pointer) noexcept
{
    (void)user_data;
    std::free(pointer);
}

thread_local AllocatorCallbacks tls_allocator{
    nullptr, nullptr, nullptr, nullptr
};

bool
is_default(const AllocatorCallbacks& callbacks) noexcept
{
    return callbacks.malloc_fn == nullptr
        && callbacks.realloc_fn == nullptr
        && callbacks.free_fn == nullptr;
}

AllocatorCallbacks
resolve(const AllocatorCallbacks& callbacks) noexcept
{
    if (is_default(callbacks)) {
        return AllocatorCallbacks{
            nullptr, default_malloc, default_realloc, default_free };
    }
    return callbacks;
}

uintptr_t
align_up(uintptr_t value, size_t alignment) noexcept
{
    const uintptr_t mask = static_cast<uintptr_t>(alignment - 1U);
    return (value + mask) & ~mask;
}

size_t
effective_alignment(size_t alignment) noexcept
{
    const size_t minimum = alignof(AllocationHeader);
    if (alignment < minimum) {
        alignment = minimum;
    }
    return alignment;
}

size_t
allocation_size(size_t size, size_t alignment, bool* overflow) noexcept
{
    alignment = effective_alignment(alignment);
    const size_t header = sizeof(AllocationHeader);
    if (alignment == 0 || (alignment & (alignment - 1U)) != 0
        || alignment > (static_cast<size_t>(-1) - header) / 2U) {
        *overflow = true;
        return 0;
    }
    if (size > static_cast<size_t>(-1) - header - (alignment - 1U)) {
        *overflow = true;
        return 0;
    }
    *overflow = false;
    return header + alignment - 1U + size;
}

void*
allocate_raw(const AllocatorCallbacks& callbacks,
             size_t size,
             size_t alignment) noexcept
{
    if (size == 0) {
        size = 1;
    }
    bool overflow = false;
    const size_t total = allocation_size(size, alignment, &overflow);
    if (overflow) {
        return nullptr;
    }
    const size_t request_alignment = effective_alignment(alignment);
    const AllocatorCallbacks actual = resolve(callbacks);
    void* raw = actual.malloc_fn(actual.user_data, total);
    if (raw == nullptr) {
        return nullptr;
    }
    const uintptr_t start_raw = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t start = align_up(start_raw + sizeof(AllocationHeader),
                                     request_alignment);
    AllocationHeader* header =
        reinterpret_cast<AllocationHeader*>(start) - 1;
    header->raw_base = raw;
    header->callbacks = actual;
    header->size = size;
    header->magic = ALLOCATION_MAGIC;
    return reinterpret_cast<void*>(start);
}

}  // namespace

AllocatorCallbacks
default_allocator_callbacks() noexcept
{
    return AllocatorCallbacks{
        nullptr, default_malloc, default_realloc, default_free };
}

AllocatorCallbacks
current_allocator() noexcept
{
    return tls_allocator;
}

void
set_current_allocator(const AllocatorCallbacks& callbacks) noexcept
{
    tls_allocator = resolve(callbacks);
}

AllocatorCallbacks
allocator_from_public(const pibp_allocator& allocator) noexcept
{
    return AllocatorCallbacks{ allocator.user_data, allocator.malloc_fn,
                               allocator.realloc_fn, allocator.free_fn };
}

pibp_allocator
public_from_allocator(const AllocatorCallbacks& callbacks) noexcept
{
    pibp_allocator result{};
    result.struct_size = sizeof(result);
    result.version = PIBP_ALLOCATOR_VERSION;
    result.user_data = callbacks.user_data;
    result.malloc_fn = callbacks.malloc_fn;
    result.realloc_fn = callbacks.realloc_fn;
    result.free_fn = callbacks.free_fn;
    return result;
}

void*
try_alloc_with(const AllocatorCallbacks& callbacks,
               size_t size,
               size_t alignment) noexcept
{
    return allocate_raw(callbacks, size, alignment);
}

void
free_bytes(void* pointer) noexcept
{
    if (pointer == nullptr) {
        return;
    }
    AllocationHeader* header =
        static_cast<AllocationHeader*>(pointer) - 1;
    if (header->magic != ALLOCATION_MAGIC) {
        return;
    }
    const AllocatorCallbacks callbacks = header->callbacks;
    void* raw = header->raw_base;
    header->magic = 0;
    callbacks.free_fn(callbacks.user_data, raw);
}

void*
realloc_bytes(void* pointer, size_t size, size_t alignment)
{
    if (pointer == nullptr) {
        return alloc_bytes(size, alignment);
    }
    if (size == 0) {
        free_bytes(pointer);
        return nullptr;
    }
    AllocationHeader* old_header =
        static_cast<AllocationHeader*>(pointer) - 1;
    const AllocatorCallbacks callbacks = old_header->callbacks;
    const size_t old_size = old_header->size;
    void* old_raw = old_header->raw_base;
    bool overflow = false;
    const size_t total = allocation_size(size, alignment, &overflow);
    if (overflow) {
        throw std::bad_alloc();
    }
    const size_t request_alignment = effective_alignment(alignment);
    const uintptr_t old_offset =
        reinterpret_cast<uintptr_t>(pointer)
        - reinterpret_cast<uintptr_t>(old_raw);
    const size_t copy_size = old_size < size ? old_size : size;
    const AllocationHeader saved = *old_header;
    // If the shrunken alignment padding could place the preserved bytes past
    // the end of the new raw block, realloc alone cannot preserve them.  Use
    // an out-of-line copy in that (rare) shrinking case.
    if (total < old_offset + copy_size) {
        const AllocatorCallbacks actual = resolve(callbacks);
        void* fresh_raw = actual.malloc_fn(actual.user_data, total);
        if (fresh_raw == nullptr) {
            throw std::bad_alloc();
        }
        const uintptr_t fresh_start = align_up(
            reinterpret_cast<uintptr_t>(fresh_raw) + sizeof(AllocationHeader),
            request_alignment);
        std::memcpy(reinterpret_cast<void*>(fresh_start), pointer, copy_size);
        AllocationHeader* header =
            reinterpret_cast<AllocationHeader*>(fresh_start) - 1;
        AllocationHeader updated = saved;
        updated.raw_base = fresh_raw;
        updated.callbacks = callbacks;
        updated.size = size;
        updated.magic = ALLOCATION_MAGIC;
        *header = updated;
        actual.free_fn(actual.user_data, old_raw);
        return reinterpret_cast<void*>(fresh_start);
    }
    void* new_raw = callbacks.realloc_fn(
        callbacks.user_data, old_raw, total);
    if (new_raw == nullptr) {
        throw std::bad_alloc();
    }
    const uintptr_t new_start = align_up(
        reinterpret_cast<uintptr_t>(new_raw) + sizeof(AllocationHeader),
        request_alignment);
    const uintptr_t new_offset =
        new_start - reinterpret_cast<uintptr_t>(new_raw);
    if (new_offset != old_offset) {
        // total >= old_offset + copy_size and realloc preserves
        // min(old_total, total) bytes; old_total also covered the old data.
        const void* old_data = static_cast<const uint8_t*>(new_raw)
            + old_offset;
        std::memmove(reinterpret_cast<void*>(new_start), old_data,
                     copy_size);
    }
    AllocationHeader* header =
        reinterpret_cast<AllocationHeader*>(new_start) - 1;
    AllocationHeader updated = saved;
    updated.raw_base = new_raw;
    updated.callbacks = callbacks;
    updated.size = size;
    updated.magic = ALLOCATION_MAGIC;
    *header = updated;
    return reinterpret_cast<void*>(new_start);
}

void*
try_alloc_bytes(size_t size, size_t alignment) noexcept
{
    return allocate_raw(current_allocator(), size, alignment);
}

void*
alloc_bytes(size_t size, size_t alignment)
{
    void* memory = allocate_raw(current_allocator(), size, alignment);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

}  // namespace pibp

extern "C" void
pibp_init_allocator_callbacks(pibp_allocator* allocator) noexcept
{
    if (allocator == nullptr) {
        return;
    }
    *allocator = pibp::public_from_allocator(
        pibp::default_allocator_callbacks());
}

extern "C" void*
pibp_alloc_raw(const pibp_allocator* allocator,
               size_t size,
               size_t alignment) noexcept
{
    if (allocator == nullptr) {
        return pibp::try_alloc_with(pibp::default_allocator_callbacks(), size,
                                    alignment);
    }
    pibp::AllocatorCallbacks callbacks{};
    callbacks.user_data = allocator->user_data;
    callbacks.malloc_fn = allocator->malloc_fn;
    callbacks.realloc_fn = allocator->realloc_fn;
    callbacks.free_fn = allocator->free_fn;
    return pibp::try_alloc_with(callbacks, size, alignment);
}

extern "C" void
pibp_free_raw(void* pointer) noexcept
{
    pibp::free_bytes(pointer);
}

