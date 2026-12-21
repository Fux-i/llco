#pragma once

#include <concepts>
#include <type_traits>

#include <llco/core/task.hpp>

namespace llco {

namespace detail {

template <typename>
struct is_task : std::false_type {};

template <typename T, FrameAllocator Alloc>
struct is_task<task<T, Alloc>> : std::true_type {};

} // namespace detail

// A task<T> specialization, however it is spelled (value, reference, const).
template <typename T>
concept Task = detail::is_task<std::remove_cvref_t<T>>::value;

// A callable that hands back a task when invoked, e.g. a coroutine lambda.
template <typename F>
concept TaskMaker = requires(F &make) {
    { make() } -> Task;
};

} // namespace llco
