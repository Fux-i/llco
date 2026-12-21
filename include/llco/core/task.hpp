#pragma once

#include <coroutine>
#include <cstddef>
#include <cstring>
#include <exception>
#include <functional>
#include <iterator>
#include <llco/attr.hpp>
#include <llco/concepts/frame_allocator.hpp>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <utility>

namespace llco {

template <typename T = void, FrameAllocator Alloc = default_allocator>
class [[LLCO_AWAIT_HINT]] task;

namespace detail {

template <FrameAllocator Alloc, std::size_t Alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__>
struct promise_allocator {
  private:
    static auto tail(void *p, std::size_t n) noexcept -> void * {
        return std::next(static_cast<std::byte *>(p), static_cast<std::ptrdiff_t>(n));
    }

  public:
    static auto operator new(std::size_t n) -> void * {
        if constexpr (Alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            return Alloc::allocate(n);

        // Keep the original pointer past the frame; the tail may be unaligned.
        auto  space = n + Alignment - 1;
        auto *base  = Alloc::allocate(space + sizeof(void *));
        auto *p     = base;
        std::align(Alignment, n, p, space);
        std::memcpy(tail(p, n), static_cast<void *>(&base), sizeof(base));
        return p;
    }

    static void operator delete(void *p, std::size_t n) noexcept {
        if constexpr (Alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            std::memcpy(static_cast<void *>(&p), tail(p, n), sizeof(p));
            n += Alignment - 1 + sizeof(p);
        }
        Alloc::deallocate(p, n);
    }
};

// Leave allocation lookup to the compiler for ordinary tasks.
template <std::size_t Alignment>
struct promise_allocator<default_allocator, Alignment> {};

} // namespace detail

struct promise_base {
    using handle_type       = std::coroutine_handle<>;
    using exception_handler = std::function<void(std::exception_ptr)>;

  protected:
    handle_type              m_continuation;
    std::exception_ptr       m_exception;
    const exception_handler *m_exception_handler{};
    std::binary_semaphore   *m_completion{};
    bool                     m_detached{};

  public:
    friend struct final_awaiter;
    // transfer the workflow back to caller's continuation
    struct final_awaiter {
        auto await_ready() const noexcept -> bool {
            return false;
        }
        template <typename P>
        auto await_suspend(std::coroutine_handle<P> caller) const noexcept -> handle_type {
            auto &promise = caller.promise();
            // read the tail fields before waking a sync_wait: that thread may return and destroy
            // the frame while this function still runs
            const bool        detached     = promise.m_detached;
            const handle_type continuation = promise.m_continuation;
            const auto        exception    = promise.m_exception;
            const auto       *handler      = promise.m_exception_handler;
            // wake a blocked sync_wait before the frame can be destroyed
            if (promise.m_completion != nullptr)
                promise.m_completion->release();
            // detached promise must have no continuation
            if (detached) {
                if (exception != nullptr)
                    (*handler)(exception);
                caller.destroy();
                return std::noop_coroutine();
            }
            if (continuation != nullptr)
                return continuation;
            return std::noop_coroutine();
        }
        void await_resume() const noexcept {}
    };

    promise_base()  = default;
    ~promise_base() = default;
    CLASS_NO_COPY_MOVE(promise_base);

    void set_continuation(handle_type handle) {
        m_continuation = handle;
    }

    // wakes the thread blocked in sync_wait when the task finishes
    void set_completion(std::binary_semaphore &done) noexcept {
        m_completion = &done;
    }

    // hand the frame over to the engine: it self-destroys at final suspend
    void set_detached(const exception_handler &handler) noexcept {
        m_detached          = true;
        m_exception_handler = &handler;
    }

    auto initial_suspend() -> std::suspend_always {
        return {};
    }
    auto final_suspend() noexcept -> final_awaiter {
        return {};
    }
};

template <typename T, FrameAllocator Alloc = default_allocator>
struct promise : promise_base, detail::promise_allocator<Alloc, alignof(T)> {
    using task_type = task<T, Alloc>;

  private:
    std::optional<T> m_value;

  public:
    auto get_return_object() -> task_type {
        auto handle = std::coroutine_handle<promise>::from_promise(*this);
        return task_type(handle);
    }
    void return_value(const T &value) {
        m_value.emplace(value);
    }
    void return_value(T &&value) {
        m_value.emplace(std::move(value));
    }
    auto result() -> T {
        if (m_exception != nullptr)
            std::rethrow_exception(m_exception);
        if (m_value.has_value())
            return std::move(*m_value);
        throw std::runtime_error{"The return value was never set, did you execute the coroutine?"};
    }

    void unhandled_exception() {
        m_exception = std::current_exception();
    }
};

template <typename T, FrameAllocator Alloc>
class task {
  public:
    using allocator_type = Alloc;
    using promise_type   = promise<T, Alloc>;
    using handle_type    = std::coroutine_handle<promise_type>;

    // set my caller and continue on me. Then get the result from my promise.
    struct awaiter {
        handle_type m_handle;

        auto await_ready() const noexcept -> bool {
            return false;
        }
        auto await_suspend(std::coroutine_handle<> caller) -> handle_type {
            m_handle.promise().set_continuation(caller);
            return m_handle;
        }
        auto await_resume() -> T {
            return m_handle.promise().result();
        }
    };

  private:
    handle_type m_handle;

  public:
    explicit task(handle_type handle) noexcept : m_handle(handle) {}
    ~task() {
        if (m_handle != nullptr)
            m_handle.destroy();
    }
    task(const task &)            = delete;
    task &operator=(const task &) = delete;
    // a moved-from task is empty; the frame stays with the new owner
    task(task &&other) noexcept : m_handle{std::exchange(other.m_handle, nullptr)} {}
    auto operator=(task &&other) noexcept -> task & {
        if (this == &other)
            return *this;
        if (m_handle != nullptr)
            m_handle.destroy();
        m_handle = std::exchange(other.m_handle, nullptr);
        return *this;
    }

    auto operator co_await() -> awaiter {
        return awaiter{m_handle};
    }

    [[LLCO_DISCARD_HINT]]
    auto handle() const noexcept -> handle_type {
        return m_handle;
    }
    void resume() const {
        m_handle.resume();
    }
    // gives up the frame; the caller owns it from now on
    [[LLCO_DISCARD_HINT]]
    auto release() noexcept -> handle_type {
        return std::exchange(m_handle, nullptr);
    }
    [[LLCO_DISCARD_HINT]]
    auto result() const -> T {
        return m_handle.promise().result();
    }
};

template <FrameAllocator Alloc>
struct promise<void, Alloc> : promise_base, detail::promise_allocator<Alloc> {
    using task_type = task<void, Alloc>;

  public:
    auto get_return_object() -> task_type {
        auto handle = std::coroutine_handle<promise>::from_promise(*this);
        return task_type(handle);
    }
    void return_void() {}
    void result() {
        if (m_exception != nullptr)
            std::rethrow_exception(m_exception);
    }
    void unhandled_exception() {
        m_exception = std::current_exception();
    }
};
} // namespace llco