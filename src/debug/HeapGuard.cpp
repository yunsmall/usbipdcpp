#include "usbipdcpp/debug/HeapGuard.h"

#include <atomic>
#include <cstdlib>
#include <new>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace {

std::atomic_bool armed{false};
std::atomic_bool abort_on_allocation{false};
std::atomic<std::size_t> allocations{0};

void *allocate(std::size_t size) {
    if (armed.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
        if (abort_on_allocation.load(std::memory_order_relaxed)) {
            std::abort();
        }
    }
    return std::malloc(size == 0 ? 1 : size);
}

void *allocate_aligned(std::size_t size, std::size_t alignment) {
    if (armed.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
        if (abort_on_allocation.load(std::memory_order_relaxed)) {
            std::abort();
        }
    }
    if (alignment < alignof(void *)) {
        alignment = alignof(void *);
    }
#if defined(_MSC_VER)
    return _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
    void *ptr = nullptr;
    if (posix_memalign(&ptr, alignment, size == 0 ? 1 : size) != 0) {
        return nullptr;
    }
    return ptr;
#endif
}

void release_aligned(void *ptr) noexcept {
#if defined(_MSC_VER)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

} // namespace

namespace usbipdcpp::debug {

void arm_heap_guard(bool abort_on_alloc) {
    allocations.store(0, std::memory_order_relaxed);
    abort_on_allocation.store(abort_on_alloc, std::memory_order_relaxed);
    armed.store(true, std::memory_order_release);
}

void disarm_heap_guard() {
    armed.store(false, std::memory_order_release);
}

std::size_t heap_allocation_count() {
    return allocations.load(std::memory_order_relaxed);
}

bool heap_guard_armed() {
    return armed.load(std::memory_order_acquire);
}

} // namespace usbipdcpp::debug

// ========== 全局分配器替换 ==========
// 每个入口都直接调用 malloc/free（而不是转调 ::operator new），避免重复计数

void *operator new(std::size_t size) {
    if (void *ptr = allocate(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void *operator new[](std::size_t size) {
    if (void *ptr = allocate(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
    return allocate(size);
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
    return allocate(size);
}

void *operator new(std::size_t size, std::align_val_t alignment) {
    if (void *ptr = allocate_aligned(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    throw std::bad_alloc();
}

void *operator new[](std::size_t size, std::align_val_t alignment) {
    if (void *ptr = allocate_aligned(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    throw std::bad_alloc();
}

void *operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}

void *operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}

void operator delete(void *ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void *ptr) noexcept {
    std::free(ptr);
}

void operator delete(void *ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete[](void *ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete(void *ptr, const std::nothrow_t &) noexcept {
    std::free(ptr);
}

void operator delete[](void *ptr, const std::nothrow_t &) noexcept {
    std::free(ptr);
}

void operator delete(void *ptr, std::align_val_t) noexcept {
    release_aligned(ptr);
}

void operator delete[](void *ptr, std::align_val_t) noexcept {
    release_aligned(ptr);
}

void operator delete(void *ptr, std::size_t, std::align_val_t) noexcept {
    release_aligned(ptr);
}

void operator delete[](void *ptr, std::size_t, std::align_val_t) noexcept {
    release_aligned(ptr);
}

void operator delete(void *ptr, std::align_val_t, const std::nothrow_t &) noexcept {
    release_aligned(ptr);
}

void operator delete[](void *ptr, std::align_val_t, const std::nothrow_t &) noexcept {
    release_aligned(ptr);
}
