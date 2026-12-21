#pragma once

#include <llco/runtime/run.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <cstddef>
#include <latch>
#include <stdexcept>
#include <utility>

namespace llco {

namespace detail {

// The caller owns the tasks until every accepted wrapper has finished.
class batch {
  private:
    std::latch     m_done;
    std::ptrdiff_t m_unsubmitted;

    template <typename T, FrameAllocator Alloc>
    static task<void, Alloc> counted(task<T, Alloc> *t, std::latch *done) {
        // A throwing task must also unblock the caller when the detached handler returns.
        const struct completion {
            std::latch *done;
            ~completion() {
                done->count_down();
            }
        } notify{done};
        (void)co_await *t;
    }

  public:
    explicit batch(std::ptrdiff_t count) : m_done{count}, m_unsubmitted{count} {}

    // Also drain on allocation failure, discounting rejected and unattempted tasks.
    ~batch() {
        if (m_unsubmitted != 0)
            m_done.count_down(m_unsubmitted);
        m_done.wait();
    }

    void submit(auto &t) {
        if (scheduler::submit(counted(&t, &m_done)))
            --m_unsubmitted;
    }

    void submit_at(unsigned index, auto &t) {
        if (scheduler::submit_at(index, counted(&t, &m_done)))
            --m_unsubmitted;
    }

    void check() const {
        if (m_unsubmitted != 0)
            throw std::runtime_error{"scheduler is full"};
    }
};

// Holds the callable inside a frame: a lambda coroutine keeps its closure as "this", so the
// closure must outlive the frame it starts.
template <typename F>
auto invoked(F make) -> task<void, typename std::remove_cvref_t<decltype(make())>::allocator_type> {
    co_await make();
}

} // namespace detail

template <typename... T, FrameAllocator... Alloc>
void run(task<T, Alloc> &&...tasks) {
    if (!(scheduler::submit(std::move(tasks)) && ...))
        throw std::runtime_error{"scheduler is full"};
}

template <TaskMaker F>
void run(F &&make) {
    run(detail::invoked<std::decay_t<F>>(std::forward<F>(make)));
}

template <TaskBatch R>
void run(R &&tasks) {
    for (auto &t : std::forward<R>(tasks))
        if (!scheduler::submit(std::move(t)))
            throw std::runtime_error{"scheduler is full"};
}

template <typename... T, FrameAllocator... Alloc>
void run_at(unsigned index, task<T, Alloc> &&...tasks) {
    if (!(scheduler::submit_at(index, std::move(tasks)) && ...))
        throw std::runtime_error{"scheduler is full"};
}

template <TaskMaker F>
void run_at(unsigned index, F &&make) {
    run_at(index, detail::invoked<std::decay_t<F>>(std::forward<F>(make)));
}

template <TaskBatch R>
void run_at(unsigned index, R &&tasks) {
    for (auto &t : std::forward<R>(tasks))
        if (!scheduler::submit_at(index, std::move(t)))
            throw std::runtime_error{"scheduler is full"};
}

template <typename... T, FrameAllocator... Alloc>
void sync_run(task<T, Alloc> &&...tasks) {
    detail::batch batch{sizeof...(T)};
    (batch.submit(tasks), ...);
    batch.check();
}

template <TaskMaker F>
void sync_run(F &&make) {
    sync_run(detail::invoked<std::decay_t<F>>(std::forward<F>(make)));
}

template <SizedTaskBatch R>
void sync_run(R &&tasks) {
    detail::batch batch{std::ranges::ssize(tasks)};
    for (auto &t : std::forward<R>(tasks))
        batch.submit(t);
    batch.check();
}

template <typename... T, FrameAllocator... Alloc>
void sync_run_at(unsigned index, task<T, Alloc> &&...tasks) {
    detail::batch batch{sizeof...(T)};
    (batch.submit_at(index, tasks), ...);
    batch.check();
}

template <TaskMaker F>
void sync_run_at(unsigned index, F &&make) {
    sync_run_at(index, detail::invoked<std::decay_t<F>>(std::forward<F>(make)));
}

template <SizedTaskBatch R>
void sync_run_at(unsigned index, R &&tasks) {
    detail::batch batch{std::ranges::ssize(tasks)};
    for (auto &t : std::forward<R>(tasks))
        batch.submit_at(index, t);
    batch.check();
}

} // namespace llco
