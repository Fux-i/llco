#include <gtest/gtest.h>
#include <llco/io/op.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace llco;
using namespace std::chrono_literals;

namespace {

constexpr auto BUDGET = 2s;

// Waits for an observable result without leaving failed tests blocked.
template <typename Predicate>
auto wait_until(Predicate ready) -> bool {
    const auto end = std::chrono::steady_clock::now() + BUDGET;
    while (std::chrono::steady_clock::now() < end) {
        if (ready())
            return true;
        std::this_thread::yield();
    }
    return false;
}

// Holds one engine inside user code until the test releases it.
task<> hold(std::atomic<unsigned> *started, std::atomic<bool> *released) {
    ++*started;
    while (!released->load())
        std::this_thread::yield();
    co_return;
}

task<> touch(std::atomic<unsigned> *done) {
    ++*done;
    co_return;
}

task<> mark(std::atomic<unsigned> *seen, std::atomic<unsigned> *done) {
    ++*seen;
    ++*done;
    co_return;
}

// Starts I/O only after a shared task has acquired its engine.
task<> delayed(std::atomic<unsigned> *done) {
    auto *const owner  = current_engine();
    const auto  result = co_await io::timeout(owner->ring(), 1ms);
    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(current_engine(), owner);
    ++*done;
}

task<> fail() {
    throw std::runtime_error{"detached failure"};
    co_return;
}

task<> record(engine **seen, std::atomic<unsigned> *done) {
    *seen = current_engine();
    ++*done;
    co_return;
}

// Runs in a fresh process so no earlier test can initialize the singleton.
void check_first_handler() {
    std::atomic<unsigned> caught{0};
    scheduler::set_exception_handler([&](const std::exception_ptr &) { ++caught; });
    (void)scheduler::submit(fail());
    scheduler::stop();
    std::_Exit(caught.load() == 1 ? 0 : 1);
}

} // namespace

TEST(balance, exception_handler_survives_first_use) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(check_first_handler(), ::testing::ExitedWithCode(0), "");
}

TEST(balance, idle_handoff_posts_on_the_claimed_engine) {
    engine                e;
    engine               *seen = nullptr;
    std::atomic<unsigned> done{0};
    auto                  task = record(&seen, &done);
    e.start();
    const bool accepted = wait_until([&] { return e.try_add_if_idle(task.handle()); });
    const bool finished = wait_until([&] { return done.load() == 1; });
    e.stop();
    EXPECT_TRUE(accepted);
    EXPECT_TRUE(finished);
    EXPECT_EQ(seen, &e);
}

TEST(balance, available_engine_runs_all_unassigned_tasks) {
    scheduler::init(2);
    std::atomic<unsigned> started{0};
    std::atomic<unsigned> done{0};
    std::atomic<bool>     release_first{false};
    std::atomic<bool>     release_second{false};
    EXPECT_TRUE(scheduler::submit_at(0, hold(&started, &release_first)));
    EXPECT_TRUE(scheduler::submit_at(1, hold(&started, &release_second)));
    const bool         both_started = wait_until([&] { return started.load() == 2; });
    constexpr unsigned count        = 8;
    for (unsigned i = 0; i < count; ++i)
        EXPECT_TRUE(scheduler::submit(touch(&done)));
    EXPECT_EQ(scheduler::pending(), count);
    EXPECT_EQ(scheduler::engine_at(0).load(), 0U);
    EXPECT_EQ(scheduler::engine_at(1).load(), 0U);
    release_second      = true;
    const bool finished = wait_until([&] { return done.load() == count; });
    release_first       = true;
    scheduler::stop();
    EXPECT_TRUE(both_started);
    EXPECT_TRUE(finished) << "unassigned tasks waited behind another engine's slow task";
    EXPECT_EQ(done.load(), count);
}

TEST(balance, shared_submission_in_sleep_window_is_not_lost) {
    queue<engine::handle_type> shared;
    engine                     e;
    std::atomic<unsigned>      done{0};
    std::atomic<bool>          once{true};
    std::binary_semaphore      in_window{0};
    std::binary_semaphore      proceed{0};
    e.set_before_idle([&] {
        if (!once.exchange(false))
            return;
        in_window.release();
        proceed.acquire();
    });
    auto task = touch(&done);
    e.start(std::nullopt, &shared);
    in_window.acquire();
    EXPECT_TRUE(shared.try_push(task.handle()));
    EXPECT_FALSE(e.try_wake());
    proceed.release();
    const bool finished = wait_until([&] { return done.load() == 1; });
    e.stop();
    EXPECT_TRUE(finished) << "sleep-side recheck missed a shared submission";
}

TEST(balance, concurrent_producers_execute_each_task_once_before_stop) {
    constexpr unsigned producers    = 4;
    constexpr unsigned per_producer = 2500;
    constexpr unsigned total        = producers * per_producer;
    scheduler::init(4);
    std::vector<std::atomic<unsigned>> seen(total);
    std::atomic<unsigned>              done{0};
    std::vector<std::jthread>          threads;
    threads.reserve(producers);
    for (unsigned p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            for (unsigned i = p * per_producer; i < (p + 1) * per_producer; ++i)
                EXPECT_TRUE(wait_until([&] { return scheduler::submit(mark(&seen[i], &done)); }));
        });
    }
    threads.clear();
    const bool finished = wait_until([&] { return done.load() == total; });
    scheduler::stop();
    EXPECT_TRUE(finished);
    EXPECT_EQ(scheduler::pending(), 0U);
    for (const auto &count : seen)
        EXPECT_EQ(count.load(), 1U);
}

TEST(balance, stop_drains_shared_tasks_and_the_io_they_start) {
    scheduler::init(2);
    std::atomic<unsigned> started{0};
    std::atomic<unsigned> done{0};
    std::atomic<bool>     released{false};
    for (unsigned i = 0; i < scheduler::size(); ++i)
        EXPECT_TRUE(scheduler::submit_at(i, hold(&started, &released)));
    EXPECT_TRUE(wait_until([&] { return started.load() == 2; }));
    constexpr unsigned count = 16;
    for (unsigned i = 0; i < count; ++i)
        EXPECT_TRUE(scheduler::submit(delayed(&done)));
    EXPECT_EQ(scheduler::pending(), count);
    for (unsigned i = 0; i < scheduler::size(); ++i)
        scheduler::engine_at(i).request_stop();
    released = true;
    scheduler::stop();
    EXPECT_EQ(done.load(), count);
    EXPECT_EQ(scheduler::pending(), 0U);
    for (unsigned i = 0; i < scheduler::size(); ++i)
        EXPECT_EQ(scheduler::engine_at(i).ring().running_io(), 0U);
}

TEST(balance, shared_and_pinned_tasks_keep_separate_exception_handlers) {
    scheduler::init(1);
    std::atomic<unsigned> started{0};
    std::atomic<bool>     released{false};
    std::atomic<unsigned> shared_errors{0};
    std::atomic<unsigned> pinned_errors{0};
    scheduler::set_exception_handler([&](const std::exception_ptr &) { ++shared_errors; });
    scheduler::engine_at(0).set_exception_handler(
        [&](const std::exception_ptr &) { ++pinned_errors; });
    EXPECT_TRUE(scheduler::submit_at(0, hold(&started, &released)));
    EXPECT_TRUE(wait_until([&] { return started.load() == 1; }));
    EXPECT_TRUE(scheduler::submit(fail()));
    EXPECT_TRUE(scheduler::submit_at(0, fail()));
    EXPECT_EQ(scheduler::pending(), 1U);
    released = true;
    scheduler::stop();
    EXPECT_EQ(shared_errors.load(), 1U);
    EXPECT_EQ(pinned_errors.load(), 1U);
}
