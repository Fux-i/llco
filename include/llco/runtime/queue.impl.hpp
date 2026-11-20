#pragma once

#include <llco/runtime/queue.decl.hpp>

namespace llco {

template <typename T, unsigned Cap>
auto queue<T, Cap>::try_push(const T &value) noexcept -> bool {
    return m_impl.try_push(value);
}

template <typename T, unsigned Cap>
auto queue<T, Cap>::try_pop(T &value) noexcept -> bool {
    return m_impl.try_pop(value);
}

template <typename T, unsigned Cap>
auto queue<T, Cap>::empty() const noexcept -> bool {
    return m_impl.was_empty();
}

template <typename T, unsigned Cap>
auto queue<T, Cap>::size() const noexcept -> unsigned {
    return m_impl.was_size();
}

} // namespace llco
