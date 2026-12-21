#pragma once

#include <concepts>
#include <cstddef>
#include <new>

namespace llco {

// Allocate n bytes with default new alignment or throw. The promise handles its own
// extra alignment; stricter locals and parameters require suitably aligned storage.
// Another thread may release it with the same size.
template <typename A>
concept FrameAllocator = requires(void *p, std::size_t n) {
    { A::allocate(n) } -> std::same_as<void *>;
    { A::deallocate(p, n) } noexcept -> std::same_as<void>;
};

struct default_allocator {
    static auto allocate(std::size_t n) -> void * {
        return ::operator new(n);
    }

    static void deallocate(void *p, std::size_t) noexcept {
        ::operator delete(p);
    }
};

} // namespace llco
