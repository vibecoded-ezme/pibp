#pragma once

#include "pibp.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace pibp
{
// Snapshot of one allocator configuration.  Null function pointers mean the
// default system allocator callbacks.
struct AllocatorCallbacks
{
    void* user_data{ nullptr };
    pibp_malloc_fn malloc_fn{ nullptr };
    pibp_realloc_fn realloc_fn{ nullptr };
    pibp_free_fn free_fn{ nullptr };
};

AllocatorCallbacks default_allocator_callbacks() noexcept;
AllocatorCallbacks current_allocator() noexcept;
void set_current_allocator(const AllocatorCallbacks& callbacks) noexcept;

// RAII scope that installs an allocator for the current thread.  Worker
// threads capture the spawning thread's allocator and enter a matching scope.
class AllocatorScope
{
public:
    explicit AllocatorScope(const AllocatorCallbacks& callbacks) noexcept
        : previous_(current_allocator())
    {
        set_current_allocator(callbacks);
    }
    ~AllocatorScope() { set_current_allocator(previous_); }
    AllocatorScope(const AllocatorScope&) = delete;
    AllocatorScope& operator=(const AllocatorScope&) = delete;

private:
    AllocatorCallbacks previous_;
};

AllocatorCallbacks allocator_from_public(const pibp_allocator& allocator) noexcept;
pibp_allocator public_from_allocator(const AllocatorCallbacks& callbacks) noexcept;

// Allocate through `callbacks`.  Returns nullptr on failure/overflow.  The
// returned block carries its originating callbacks/deallocator header so it
// can be freed safely after moving between contexts or threads.  No
// zero-size allocation is requested from the user callback.
void* try_alloc_with(const AllocatorCallbacks& callbacks,
                     size_t size,
                     size_t alignment) noexcept;
void free_bytes(void* pointer) noexcept;
void* realloc_bytes(void* pointer, size_t size, size_t alignment);

// Current-thread convenience wrappers.
void* try_alloc_bytes(size_t size, size_t alignment) noexcept;
void* alloc_bytes(size_t size, size_t alignment);

// C entry points used by the C implementation unit (pibp.c).
void* pibp_alloc_raw(const pibp_allocator* allocator,
                     size_t size,
                     size_t alignment) noexcept;
void pibp_free_raw(void* pointer) noexcept;

template <typename T>
T*
allocate_object_nothrow() noexcept
{
    void* memory = try_alloc_bytes(sizeof(T), alignof(T));
    if (memory == nullptr) {
        return nullptr;
    }
    try {
        return new (memory) T();
    } catch (...) {
        free_bytes(memory);
        return nullptr;
    }
}

template <typename T, typename... Args>
T*
allocate_object(Args&&... args)
{
    void* memory = alloc_bytes(sizeof(T), alignof(T));
    try {
        return new (memory) T(std::forward<Args>(args)...);
    } catch (...) {
        free_bytes(memory);
        throw;
    }
}

template <typename T>
void
destroy_object(T* object) noexcept
{
    if (object == nullptr) {
        return;
    }
    object->~T();
    free_bytes(object);
}

template <typename T>
struct AllocatorDeleter
{
    void operator()(T* object) const noexcept { destroy_object(object); }
};

template <typename T>
struct AllocatorArrayDeleter
{
    void operator()(T* objects) const noexcept { free_bytes(objects); }
};

template <typename T>
using UniquePtr = std::unique_ptr<T, AllocatorDeleter<T>>;

template <typename T>
using UniqueArray = std::unique_ptr<T[], AllocatorArrayDeleter<T>>;

template <typename T, typename... Args>
UniquePtr<T>
make_unique_custom(Args&&... args)
{
    return UniquePtr<T>(allocate_object<T>(std::forward<Args>(args)...));
}

template <typename T>
UniqueArray<T>
make_array_unique(size_t count)
{
    static_assert(std::is_trivially_destructible<T>::value,
                  "UniqueArray requires trivially destructible elements");
    if (count == 0) {
        return UniqueArray<T>();
    }
    if (count > static_cast<size_t>(-1) / sizeof(T)) {
        throw std::bad_alloc();
    }
    T* memory = static_cast<T*>(alloc_bytes(count * sizeof(T), alignof(T)));
    for (size_t i = 0; i < count; ++i) {
        new (memory + i) T();
    }
    return UniqueArray<T>(memory);
}

// Stateless allocator type: allocation obtains the current thread's
// AllocatorScope configuration and each allocation records its deallocator in
// a private header, so containers can be moved across contexts safely.
template <typename T>
class Allocator
{
public:
    using value_type = T;
    using pointer = T*;
    using const_pointer = const T*;
    using void_pointer = void*;
    using const_void_pointer = const void*;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::true_type;

    Allocator() noexcept = default;
    template <typename U>
    Allocator(const Allocator<U>&) noexcept
    {
    }

    T* allocate(size_type count)
    {
        if (count == 0) {
            return nullptr;
        }
        if (count > max_size()) {
            throw std::bad_alloc();
        }
        return static_cast<T*>(alloc_bytes(count * sizeof(T), alignof(T)));
    }

    void deallocate(T* pointer, size_type) noexcept
    {
        free_bytes(pointer);
    }

    size_type max_size() const noexcept
    {
        return static_cast<size_type>(-1) / sizeof(T);
    }

    template <typename U, typename... Args>
    void construct(U* object, Args&&... args)
    {
        new (object) U(std::forward<Args>(args)...);
    }

    template <typename U>
    void destroy(U* object)
    {
        object->~U();
    }

    template <typename U>
    bool operator==(const Allocator<U>&) const noexcept
    {
        return true;
    }

    template <typename U>
    bool operator!=(const Allocator<U>&) const noexcept
    {
        return false;
    }
};

template <typename T>
using Vector = std::vector<T, Allocator<T>>;

template <typename T>
using Deque = std::deque<T, Allocator<T>>;

using String =
    std::basic_string<char, std::char_traits<char>, Allocator<char>>;
using ByteVector = Vector<uint8_t>;

}  // namespace pibp
