#include <gtest/gtest.h>
#include <llco/config.hpp>
#include <llco/core/task.hpp>
#include <llco/runtime/run.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace llco;
using namespace std::chrono_literals;

namespace {

constexpr auto POLL = 1ms;

task<> noop() {
    co_return;
}

task<> touch(std::atomic<int> *done) {
    ++*done;
    co_return;
}

// Keeps a lifetime marker in the frame even before the task first resumes.
task<> touch_owned(std::shared_ptr<int>, std::atomic<int> *done) {
    ++*done;
    co_return;
}

// Pins an engine thread inside the loop until released, so its queue cannot drain.
task<> hold(std::atomic<unsigned> *started, std::atomic<bool> *released) {
    started->fetch_add(1);
    while (!released->load())
        std::this_thread::yield();
    co_return;
}

// Waits until every pinned engine thread is spinning inside hold().
auto wait_for_holds(std::atomic<unsigned> *started, unsigned count) -> bool {
    const auto end = std::chrono::steady_clock::now() + 1s;
    while (started->load() < count && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(POLL);
    return started->load() == count;
}

// Fills one engine to capacity; the caller owns the frames.
auto fill(engine &e, std::vector<std::coroutine_handle<>> &frames) -> bool {
    frames.reserve(QUEUE_CAPACITY);
    for (unsigned i = 0; i < QUEUE_CAPACITY; ++i) {
        frames.push_back(noop().release());
        if (!e.try_add(frames.back()))
            return false;
    }
    return true;
}

// Fills the shared queue while every engine is held inside user code.
auto fill_shared() -> bool {
    for (unsigned i = 0; i < QUEUE_CAPACITY; ++i)
        if (!scheduler::submit(noop()))
            return false;
    return true;
}

} // namespace

TEST(scheduler, busy_engines_leave_work_in_shared_queue) {
    constexpr unsigned count = 4;
    constexpr unsigned batch = 8;

    scheduler::init(count);
    std::atomic<unsigned> started{0};
    std::atomic<bool>     released{false};
    std::atomic<int>      done{0};

    for (unsigned i = 0; i < count; ++i)
        EXPECT_TRUE(scheduler::engine_at(i).spawn(hold(&started, &released)));
    EXPECT_TRUE(wait_for_holds(&started, count));

    for (unsigned i = 0; i < batch; ++i)
        EXPECT_TRUE(scheduler::submit(touch(&done)));

    EXPECT_EQ(scheduler::pending(), batch);
    for (unsigned i = 0; i < count; ++i)
        EXPECT_EQ(scheduler::engine_at(i).load(), 0U);

    released.store(true);
    scheduler::stop();
    EXPECT_EQ(done.load(), static_cast<int>(batch));
    EXPECT_EQ(scheduler::pending(), 0U);
}

TEST(scheduler, run_submits_every_task) {
    scheduler::init(2);
    std::atomic<int> done{0};

    llco::run(touch(&done), touch(&done));
    scheduler::stop(); // each engine drains what it was given
    EXPECT_EQ(done.load(), 2) << "run() did not submit every task";
}

TEST(scheduler, run_throws_when_full) {
    scheduler::init(1);
    std::atomic<unsigned> started{0};
    std::atomic<bool>     released{false};
    std::atomic<int>      done{0};

    EXPECT_TRUE(scheduler::engine_at(0).spawn(hold(&started, &released)));
    EXPECT_TRUE(wait_for_holds(&started, 1));
    EXPECT_TRUE(fill_shared());
    EXPECT_EQ(scheduler::pending(), QUEUE_CAPACITY);

    auto                     owner = std::make_shared<int>();
    const std::weak_ptr<int> lifetime{owner};
    EXPECT_THROW(llco::run(touch_owned(std::move(owner), &done)), std::runtime_error)
        << "a full scheduler must not swallow the task";
    EXPECT_TRUE(lifetime.expired()) << "the rejected frame was not destroyed";
    EXPECT_EQ(scheduler::pending(), QUEUE_CAPACITY);
    EXPECT_EQ(scheduler::engine_at(0).load(), 0U) << "full shared queue must not fall back locally";

    released.store(true);
    scheduler::stop();
    EXPECT_EQ(done.load(), 0);
    EXPECT_EQ(scheduler::pending(), 0U);
}

TEST(scheduler, full_busy_engine_does_not_block_shared_submit) {
    scheduler::init(2);
    std::atomic<unsigned>                started{0};
    std::atomic<bool>                    released{false};
    std::atomic<int>                     done{0};
    std::vector<std::coroutine_handle<>> frames;

    for (unsigned i = 0; i < 2; ++i)
        EXPECT_TRUE(scheduler::engine_at(i).spawn(hold(&started, &released)));
    EXPECT_TRUE(wait_for_holds(&started, 2));

    EXPECT_TRUE(fill(scheduler::engine_at(0), frames)) << "engine 0 did not accept a full queue";

    EXPECT_TRUE(scheduler::submit(touch(&done)));
    EXPECT_EQ(scheduler::pending(), 1U);
    EXPECT_EQ(scheduler::engine_at(0).load(), QUEUE_CAPACITY);
    EXPECT_EQ(scheduler::engine_at(1).load(), 0U);

    released.store(true);
    scheduler::stop();
    EXPECT_EQ(done.load(), 1);

    for (auto frame : frames)
        frame.destroy();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): gtest expands each assertion.
TEST(scheduler, submit_returns_false_when_shared_queue_is_full) {
    scheduler::init(2);
    std::atomic<unsigned> started{0};
    std::atomic<bool>     released{false};
    std::atomic<int>      done{0};

    for (unsigned i = 0; i < 2; ++i)
        EXPECT_TRUE(scheduler::engine_at(i).spawn(hold(&started, &released)));
    EXPECT_TRUE(wait_for_holds(&started, 2));
    EXPECT_TRUE(fill_shared());
    EXPECT_EQ(scheduler::pending(), QUEUE_CAPACITY);

    auto                     owner = std::make_shared<int>();
    const std::weak_ptr<int> lifetime{owner};
    EXPECT_FALSE(scheduler::submit(touch_owned(std::move(owner), &done)))
        << "a full scheduler must reject the task";
    EXPECT_TRUE(lifetime.expired()) << "the rejected frame was not destroyed";
    EXPECT_EQ(scheduler::pending(), QUEUE_CAPACITY);
    for (unsigned i = 0; i < 2; ++i)
        EXPECT_EQ(scheduler::engine_at(i).load(), 0U)
            << "full shared queue must not fall back locally";

    released.store(true);
    scheduler::stop();
    EXPECT_EQ(done.load(), 0);
    EXPECT_EQ(scheduler::pending(), 0U);
}

TEST(scheduler, submit_is_rejected_after_stop) {
    scheduler::init(1);
    scheduler::stop();

    EXPECT_FALSE(scheduler::submit(noop())) << "a stopped scheduler must not accept work";
}

TEST(scheduler, init_rebuilds_the_pool) {
    std::atomic<int> done{0};

    scheduler::init(2);
    ASSERT_TRUE(scheduler::submit(touch(&done)));
    scheduler::stop();
    EXPECT_EQ(done.load(), 1) << "stop() must drain what was queued";

    scheduler::init(2); // the same count still means a fresh pool
    ASSERT_EQ(scheduler::size(), 2U);
    for (unsigned i = 0; i < scheduler::size(); ++i)
        EXPECT_EQ(scheduler::engine_at(i).load(), 0U) << "engine " << i << " kept old work";
}

TEST(scheduler, sync_run_waits_for_every_task) {
    std::atomic<int> done{0};
    scheduler::init(2);

    sync_run(touch(&done), touch(&done), touch(&done));

    EXPECT_EQ(done.load(), 3) << "sync_run returned before the tasks finished";
    scheduler::stop();
}

TEST(scheduler, run_accepts_a_callable) {
    std::atomic<int> done{0};
    scheduler::init(1);

    // run() stores the closure in a frame, so the capture stays alive
    llco::run([&done]() -> task<> { // NOLINT(cppcoreguidelines-avoid-capturing-lambda-coroutines)
        ++done;
        co_return;
    });
    scheduler::stop();

    EXPECT_EQ(done.load(), 1) << "run() never invoked the callable";
}
TEST(scheduler, run_accepts_a_range) {
    std::atomic<int> done{0};
    scheduler::init(2);

    std::vector<task<>> batch;
    batch.reserve(3);
    for (int i = 0; i < 3; ++i)
        batch.push_back(touch(&done));
    run(std::move(batch));
    scheduler::stop();

    EXPECT_EQ(done.load(), 3) << "run() never submitted the range";
}

TEST(scheduler, sync_run_waits_for_a_range) {
    std::atomic<int> done{0};
    scheduler::init(2);

    std::vector<task<>> batch;
    batch.reserve(3);
    for (int i = 0; i < 3; ++i)
        batch.push_back(touch(&done));
    sync_run(std::move(batch));

    EXPECT_EQ(done.load(), 3) << "sync_run returned before the range finished";
    scheduler::stop();
}

TEST(scheduler, sync_run_of_an_empty_range_returns) {
    scheduler::init(1);

    std::vector<task<>> batch;
    sync_run(std::move(batch)); // an empty batch must not block

    scheduler::stop();
}