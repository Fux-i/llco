#include <gtest/gtest.h>
#include <llco/runtime/engine.decl.hpp>
#include <llco/runtime/run.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>
#include <llco/sync/sync_wait.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <semaphore>
#include <thread>
#include <utility>
#include <vector>

using namespace llco;

namespace {

constexpr std::size_t ALIGNMENT = 64;
constexpr std::size_t CAPACITY  = 2048;

struct tracking_allocator {
    static inline std::atomic<int>         allocations{};
    static inline std::atomic<std::size_t> live_bytes{};

    static auto allocate(std::size_t n) -> void * {
        auto *p = ::operator new(n, std::align_val_t{ALIGNMENT});
        ++allocations;
        live_bytes += n;
        return p;
    }

    static void deallocate(void *p, std::size_t n) noexcept {
        live_bytes -= n;
        ::operator delete(p, std::align_val_t{ALIGNMENT});
    }
};

// Always return ordinary alignment, never 64, regardless of the system allocator.
struct ordinary_allocator {
    alignas(ALIGNMENT) static inline std::array<std::byte, CAPACITY> storage{};

    static auto allocate(std::size_t n) -> void * {
        if (n > storage.size() - alignof(std::max_align_t))
            throw std::bad_alloc{};
        return &storage[alignof(std::max_align_t)];
    }

    static void deallocate(void *p, std::size_t) noexcept {
        EXPECT_EQ(p, &storage[alignof(std::max_align_t)]);
    }
};

struct alignas(ALIGNMENT) result {
    int value;
};

// Keep the frame escaping its creator so allocation cannot be elided.
template <typename Alloc = tracking_allocator>
[[gnu::noinline]]
task<result, Alloc> answer() {
    co_return result{1};
}

TEST(frame_allocator, aligns_the_promise_with_ordinary_storage) {
    auto t = answer<ordinary_allocator>();
    EXPECT_EQ(std::bit_cast<std::uintptr_t>(t.handle().address()) % alignof(result), 0U);
    EXPECT_EQ(sync_wait(std::move(t)).value, 1);
}

TEST(frame_allocator, sync_wait_releases_an_overaligned_result_frame) {
    const auto before = tracking_allocator::allocations.load();
    EXPECT_EQ(sync_wait(answer()).value, 1);
    EXPECT_EQ(tracking_allocator::allocations.load(), before + 1);
    EXPECT_EQ(tracking_allocator::live_bytes.load(), 0U);
}

[[gnu::noinline]]
task<void, tracking_allocator> touch(std::atomic<int> *done) {
    ++*done;
    co_return;
}

TEST(frame_allocator, spawn_releases_on_another_thread) {
    engine           e;
    std::atomic<int> done{};
    ASSERT_TRUE(e.spawn(touch(&done)));
    EXPECT_GT(tracking_allocator::live_bytes.load(), 0U);
    std::jthread([&] { EXPECT_TRUE(e.run_once()); }).join();
    EXPECT_EQ(done.load(), 1);
    EXPECT_EQ(tracking_allocator::live_bytes.load(), 0U);
}

TEST(frame_allocator, run_mixes_allocators_and_pins_a_task_maker) {
    scheduler::init(1);
    const auto       before = tracking_allocator::allocations.load();
    std::atomic<int> done{};
    run(touch(&done), [] -> task<> { co_return; }());
    run_at(0, [&] { return touch(&done); });
    scheduler::stop();
    EXPECT_EQ(done.load(), 2);
    EXPECT_EQ(tracking_allocator::allocations.load(), before + 3);
    EXPECT_EQ(tracking_allocator::live_bytes.load(), 0U);
}

TEST(frame_allocator, sync_run_uses_each_allocator_for_the_wrappers) {
    scheduler::init(1);
    const auto       before = tracking_allocator::allocations.load();
    std::atomic<int> done{};
    sync_run([&] { return touch(&done); });
    sync_run_at(0, answer(), [] -> task<> { co_return; }());
    {
        std::vector<task<void, tracking_allocator>> tasks;
        tasks.push_back(touch(&done));
        sync_run(std::move(tasks));
    }
    scheduler::stop();
    EXPECT_EQ(done.load(), 2);
    EXPECT_EQ(tracking_allocator::allocations.load(), before + 7);
    EXPECT_EQ(tracking_allocator::live_bytes.load(), 0U);
}

struct failing_allocator : tracking_allocator {
    static inline thread_local int  budget{};
    static inline std::atomic<bool> failed{};

    static auto allocate(std::size_t n) -> void * {
        if (budget-- == 0) {
            failed.store(true);
            failed.notify_one();
            throw std::bad_alloc{};
        }
        return tracking_allocator::allocate(n);
    }
};

[[gnu::noinline]]
task<void, failing_allocator> blocked(std::binary_semaphore *gate) {
    gate->acquire();
    co_return;
}

TEST(frame_allocator, sync_run_at_drains_accepted_tasks_before_rethrowing) {
    scheduler::init(1);
    failing_allocator::failed = false;
    std::binary_semaphore gate{0};
    std::binary_semaphore returned{0};
    std::jthread          caller([&] {
        failing_allocator::budget = 3; // Two user frames and only the first wrapper.
        std::vector<task<void, failing_allocator>> tasks;
        tasks.push_back(blocked(&gate));
        tasks.push_back(blocked(&gate));
        EXPECT_THROW(sync_run_at(0, std::move(tasks)), std::bad_alloc);
        returned.release();
    });
    failing_allocator::failed.wait(false);
    EXPECT_FALSE(returned.try_acquire_for(std::chrono::milliseconds{20}));
    gate.release();
    caller.join();
    scheduler::stop();
    EXPECT_EQ(tracking_allocator::live_bytes.load(), 0U);
}

TEST(frame_allocator, task_maker_allocation_failure_still_completes_the_batch) {
    scheduler::init(1);
    std::exception_ptr error;
    scheduler::set_exception_handler([&](const std::exception_ptr &e) { error = e; });
    failing_allocator::budget = 2; // Both wrappers fit; the engine has no budget.
    std::binary_semaphore gate{1};
    sync_run([&] { return blocked(&gate); });
    scheduler::stop();
    ASSERT_NE(error, nullptr);
    EXPECT_THROW(std::rethrow_exception(error), std::bad_alloc);
    EXPECT_EQ(tracking_allocator::live_bytes.load(), 0U);
}

} // namespace
