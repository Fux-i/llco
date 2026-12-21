#pragma once

#include <llco/attr.hpp>
#include <llco/core/task.hpp>
#include <llco/io/ring.decl.hpp>
#include <llco/runtime/queue.decl.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <optional>
#include <stop_token>
#include <thread>

#if LLCO_TRACE
#include <string>
#include <string_view>
#endif

namespace llco {

// last resort for exceptions escaping detached tasks
inline void default_exception_handler(std::exception_ptr e);

// Single-threaded context; manual (caller-driven) until start() runs a loop thread.
class engine {
  private:
    queue<std::coroutine_handle<>>          m_queue;
    queue<std::coroutine_handle<>>         *m_shared{};
    std::function<void(std::exception_ptr)> m_exception_handler = default_exception_handler;
    std::size_t                             m_loops{};
    std::atomic<std::size_t>                m_wakeups;
    std::jthread                            m_thread;
    std::optional<io::ring>                 m_ring;
    std::atomic<int>                        m_event_fd{-1};
    std::atomic<bool>                       m_idle{false};
    std::optional<unsigned>                 m_cpu; // core for the loop thread, empty means unpinned
    std::function<void()> m_before_idle;           // test hook, runs right before the idle mark
#if LLCO_TRACE
    std::string m_lane;
#endif

    void notify() noexcept;
    void signal() noexcept;
    auto shared_empty() const noexcept -> bool;
    void run_shared();
    void wait() noexcept;
    void loop(const std::stop_token &token);

  public:
    ~engine();

    // runs a loop thread; the engine stays manual until then. cpu pins that thread to one core,
    // which isolated cores need because they get no load balancing; a cpu the kernel rejects
    // (outside the cgroup cpuset) is ignored and the thread runs unpinned.
    // shared must outlive this engine; only the loop consumes it.
    void start(std::optional<unsigned>         cpu    = std::nullopt,
               queue<std::coroutine_handle<>> *shared = nullptr);

    // stops the loop thread: it runs what was queued and waits for the ops the kernel still
    // holds before returning
    void stop();

    // asks the loop to return; unlike stop() it does not join
    void request_stop();

    // test hook: called after the stop check and before the loop marks itself idle, so a test
    // can land a stop request inside the lost-wakeup window
    void set_before_idle(std::function<void()> hook);

    // loop iterations so far; read it after stop()
    auto loop_count() const noexcept -> std::size_t;

    // wakeups so far; read it after stop()
    auto wakeup_count() const noexcept -> std::size_t;

    // handles queued but not yet resumed; a sample, not a precise load
    auto load() const noexcept -> unsigned;

    // created on the first start(), reused across restarts; liburing is not thread-safe, so touch
    // it from the engine thread only
    auto ring() -> io::ring &;

#if LLCO_TRACE
    // names the loop thread's lane in the trace; call it before start()
    void set_lane(std::string_view lane);
#endif

    using handle_type       = std::coroutine_handle<>;
    using exception_handler = promise_base::exception_handler;

    // Wakes an idle loop; false means no notification was needed.
    auto try_wake() noexcept -> bool;

    // Claims an idle loop and posts a handle; false leaves ownership with the caller.
    auto try_add_if_idle(handle_type handle) noexcept -> bool;

    // false when full (ADR-0004)
    [[LLCO_DISCARD_HINT]]
    auto try_add(handle_type handle) noexcept -> bool;

    // false when empty
    auto run_once() -> bool;

    // returns how many handles were resumed
    [[LLCO_DISCARD_HINT]]
    auto drain() -> std::size_t;

    // transfers ownership; false when full (the frame is destroyed)
    template <typename T, FrameAllocator Alloc>
    [[LLCO_DISCARD_HINT]]
    auto spawn(task<T, Alloc> &&t) noexcept -> bool;

    // hands a released frame over; false leaves ownership with the caller (unlike spawn)
    template <typename P>
    [[LLCO_DISCARD_HINT]]
    auto try_adopt(std::coroutine_handle<P> handle) noexcept -> bool;

    // replaces the handler for exceptions escaping detached tasks; it must not throw
    void set_exception_handler(exception_handler handler);
};

// the engine whose loop is running this thread; nullptr on manual engines and caller threads
auto current_engine() noexcept -> engine *;

} // namespace llco

#include <llco/runtime/engine.impl.hpp>
