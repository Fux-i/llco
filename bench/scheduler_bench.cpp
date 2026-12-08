#include <llco/io/op.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <numeric>
#include <pthread.h>
#include <random>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <vector>

#ifndef BENCH_VERSION
#define BENCH_VERSION "unknown"
#endif

namespace {
using u64        = std::uint64_t;
using clock_type = std::chrono::steady_clock;
using llco::scheduler;
struct config {
    std::vector<unsigned> engines, producers;
    std::string           scenario   = "uniform";
    u64                   iterations = 256, long_iterations = 25600, seed = 42;
    unsigned              batch = 1024, samples = 20000, gap_us = 1000;
    double                seconds = 5, warmup = 2;
    bool                  latency = false, calibrate = false, self_test = false;
};

// Reject partial numbers rather than silently changing the workload.
template <class T>
auto number(std::string_view s) -> T {
    T n{};
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (error != std::errc{} || end != s.data() + s.size())
        throw std::runtime_error("invalid number");
    return n;
}
auto cpus(std::string_view s) -> std::vector<unsigned> {
    std::vector<unsigned> out;
    while (!s.empty()) {
        auto comma = s.find(',');
        auto cpu   = number<unsigned>(s.substr(0, comma));
        if (cpu >= CPU_SETSIZE || std::ranges::find(out, cpu) != out.end())
            throw std::runtime_error("invalid or duplicate CPU");
        out.push_back(cpu);
        if (comma == s.npos)
            break;
        s.remove_prefix(comma + 1);
        if (s.empty())
            throw std::runtime_error("empty CPU");
    }
    return out;
}
auto parse(int argc, char **argv) -> config {
    config c;
    bool   batch_set = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view key = argv[i];
        if (key == "--calibrate") {
            c.calibrate = true;
            continue;
        }
        if (key == "--self-test") {
            c.self_test = true;
            continue;
        }
        if (++i == argc)
            throw std::runtime_error("missing option value");
        std::string_view v = argv[i];
        if (key == "--engines")
            c.engines = cpus(v);
        else if (key == "--producers")
            c.producers = cpus(v);
        else if (key == "--scenario")
            c.scenario = v;
        else if (key == "--iterations")
            c.iterations = number<u64>(v);
        else if (key == "--long-iterations")
            c.long_iterations = number<u64>(v);
        else if (key == "--seed")
            c.seed = number<u64>(v);
        else if (key == "--seconds")
            c.seconds = number<double>(v);
        else if (key == "--warmup")
            c.warmup = number<double>(v);
        else if (key == "--batch") {
            c.batch   = number<unsigned>(v);
            batch_set = true;
        } else if (key == "--samples")
            c.samples = number<unsigned>(v);
        else if (key == "--gap-us")
            c.gap_us = number<unsigned>(v);
        else if (key == "--latency") {
            auto n = number<unsigned>(v);
            if (n > 1)
                throw std::runtime_error("latency must be 0 or 1");
            c.latency = n != 0;
        } else
            throw std::runtime_error("unknown option: " + std::string(key));
    }
    const std::vector<std::string_view> scenarios{"uniform", "mixed",    "clustered", "busy",
                                                  "burst",   "overload", "idle",      "timer"};
    if (std::ranges::find(scenarios, c.scenario) == scenarios.end())
        throw std::runtime_error("unknown scenario");
    if (c.scenario == "overload" && !batch_set)
        c.batch = 65536;
    if (c.scenario == "idle" && !batch_set)
        c.batch = 1;
    if (!std::isfinite(c.seconds) || c.seconds <= 0 || !std::isfinite(c.warmup) || c.warmup < 0 ||
        c.long_iterations == 0 || c.batch == 0 || (c.scenario == "timer" && c.gap_us == 0) ||
        (c.scenario == "overload" ? c.batch != 65536 : c.batch > 4096))
        throw std::runtime_error("invalid workload size or duration");
    if (c.engines.empty() || (!c.calibrate && c.producers.empty()))
        throw std::runtime_error("explicit --engines and --producers CPU lists required");
    if (c.scenario == "busy" && (c.engines.size() < 2 || c.batch < 2))
        throw std::runtime_error("busy requires two engines and two tasks");
    return c;
}

// Runtime inputs and the observable result keep the fixed integer work intact.
[[gnu::noinline]]
auto hash(u64 x, u64 iterations) -> u64 {
    for (u64 i = 0; i < iterations; ++i)
        x = std::rotl(x ^ 0x9e3779b97f4a7c15ULL, 17) * 0xbf58476d1ce4e5b9ULL + i;
    return x;
}
auto cpu_seconds() -> double {
    timespec t{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
}
auto affinity(unsigned cpu, bool set) -> bool {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    if (set && ::pthread_setaffinity_np(::pthread_self(), sizeof mask, &mask) != 0)
        return false;
    CPU_ZERO(&mask);
    return ::pthread_getaffinity_np(::pthread_self(), sizeof mask, &mask) == 0 &&
           CPU_COUNT(&mask) == 1 && CPU_ISSET(cpu, &mask) &&
           ::sched_getcpu() == static_cast<int>(cpu);
}
void wait(const std::atomic<bool> &done) {
    while (!done.load(std::memory_order_acquire))
        std::this_thread::yield();
}
struct alignas(64) engine_stats {
    u64               tasks = 0, units = 0, checksum = 0;
    bool              affinity_ok = false;
    std::atomic<bool> ready{false};
};
thread_local engine_stats *owner;
struct alignas(64) gate {
    std::atomic<bool> ready{false}, open{false}, done{false};
};
struct alignas(64) slot {
    u64  input = 0, iterations = 0, expected = 0, value = 0;
    bool accepted = false, sampled = false, measured = false, long_work = false, timer_ok = true;
    clock_type::time_point submitted;
    double                 submit_us = 0, delay_us = 0;
    std::atomic<bool>      done{false};
};
auto bootstrap(engine_stats &s, unsigned cpu) -> llco::task<void> {
    owner         = &s;
    s.affinity_ok = affinity(cpu, false);
    s.ready.store(true, std::memory_order_release);
    co_return;
}
void enter(gate &g) {
    g.ready.store(true, std::memory_order_release);
    g.open.wait(false, std::memory_order_acquire);
}
auto block(gate &g) -> llco::task<void> {
    enter(g);
    g.done.store(true, std::memory_order_release);
    co_return;
}
auto task(slot &s, unsigned timer_us, gate *g) -> llco::task<void> {
    if (s.sampled)
        s.delay_us =
            std::chrono::duration<double, std::micro>(clock_type::now() - s.submitted).count();
    if (g)
        enter(*g);
    s.value = hash(s.input, s.iterations);
    if (timer_us) {
        auto result = co_await llco::io::timeout(llco::current_engine()->ring(),
                                                 std::chrono::microseconds(timer_us));
        s.timer_ok  = result.has_value() && *result;
        s.value     = hash(s.value, s.iterations);
    }
    // Warmup uses the same threads but never enters measured engine counters.
    if (s.measured) {
        ++owner->tasks;
        owner->units += s.iterations * (timer_us ? 2 : 1);
        owner->checksum += s.value;
    }
    s.done.store(true, std::memory_order_release);
}
void submit(slot &s, unsigned timer_us, gate *g = nullptr) {
    auto t = task(s, timer_us, g);
    if (s.sampled)
        s.submitted = clock_type::now();
    s.accepted = g ? scheduler::submit_at(0, std::move(t)) : scheduler::submit(std::move(t));
    if (s.sampled)
        s.submit_us =
            std::chrono::duration<double, std::micro>(clock_type::now() - s.submitted).count();
}
auto quantile(const std::vector<double> &sorted, double p) -> double {
    return sorted.empty()
               ? 0
               : sorted[static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1))];
}
void distribution(std::string_view name, std::vector<double> values) {
    std::ranges::sort(values);
    std::cout << ",\"" << name << "\":{\"p50\":" << quantile(values, .50)
              << ",\"p95\":" << quantile(values, .95) << ",\"p99\":" << quantile(values, .99)
              << ",\"max\":" << quantile(values, 1) << '}';
}
template <class T>
void array(std::string_view name, const std::vector<T> &v) {
    std::cout << ",\"" << name << "\":[";
    for (std::size_t i = 0; i < v.size(); ++i)
        std::cout << (i ? "," : "") << v[i];
    std::cout << ']';
}
struct result {
    u64    attempted = 0, accepted = 0, completed = 0, checksum = 0, errors = 0, rounds = 0;
    double elapsed = 0, wall = 0, cpu = 0, drain_ms = 0;
    std::vector<u64>    tasks, units, wakeups, loops;
    std::vector<double> submits, delays, short_delays;
};

// Closed-loop batches bound normal in-flight tasks, including suspended timers.
auto run(const config &c, double seconds) -> result {
    result                r;
    u64                   expected_checksum = 0, expected_units = 0;
    auto                  slots = std::make_unique<slot[]>(c.batch);
    std::vector<unsigned> order(c.batch);
    std::iota(order.begin(), order.end(), 0U);
    std::mt19937_64 random(c.seed);
    if (c.scenario == "mixed")
        std::shuffle(order.begin(), order.end(), random);
    if (c.scenario == "mixed" || c.scenario == "clustered")
        for (unsigned i = 0; i < c.batch / 20; ++i)
            slots[order[i]].long_work = true;
    for (unsigned i = 0; i < c.batch; ++i) {
        auto &s      = slots[i];
        s.input      = hash(c.seed + i, 1);
        s.long_work  = s.long_work || (c.scenario == "busy" && i == 0);
        s.iterations = s.long_work ? c.long_iterations : c.iterations;
        s.expected   = hash(s.input, s.iterations);
        if (c.scenario == "timer")
            s.expected = hash(s.expected, s.iterations);
    }
    auto stats = std::make_unique<engine_stats[]>(c.engines.size());
    auto gates = std::make_unique<gate[]>(c.engines.size());
    scheduler::init(static_cast<unsigned>(c.engines.size()), c.engines);
    for (unsigned i = 0; i < c.engines.size(); ++i) {
        if (!scheduler::submit_at(i, bootstrap(stats[i], c.engines[i])))
            std::terminate();
        wait(stats[i].ready);
        if (!stats[i].affinity_ok) {
            scheduler::stop();
            throw std::runtime_error("engine affinity failed");
        }
    }
    const bool                busy = c.scenario == "busy", overload = c.scenario == "overload";
    const auto                producers = static_cast<unsigned>(c.producers.size());
    std::barrier              phase(static_cast<std::ptrdiff_t>(producers + 1));
    std::latch                ready(producers);
    std::atomic<bool>         pin_ok{true};
    bool                      quit = false;
    std::vector<std::jthread> threads;
    for (unsigned p = 0; p < producers; ++p)
        threads.emplace_back([&, p] {
            if (!affinity(c.producers[p], true))
                pin_ok = false;
            ready.count_down();
            for (;;) {
                phase.arrive_and_wait();
                if (quit)
                    break;
                for (unsigned i = p; i < c.batch; i += producers)
                    if (!(busy && i == 0))
                        submit(slots[i], c.scenario == "timer" ? c.gap_us : 0);
                phase.arrive_and_wait();
                for (unsigned i = p; i < c.batch; i += producers)
                    if (slots[i].accepted)
                        wait(slots[i].done);
                phase.arrive_and_wait();
            }
        });
    ready.wait();
    if (!pin_ok) {
        quit = true;
        phase.arrive_and_wait();
        threads.clear();
        scheduler::stop();
        throw std::runtime_error("producer affinity failed");
    }
    if (overload)
        for (unsigned i = 0; i < c.engines.size(); ++i) {
            if (!scheduler::submit_at(i, block(gates[i])))
                std::terminate();
            wait(gates[i].ready);
        }
    bool warming = !overload && c.warmup > 0, warm_failed = false;
    auto wall_start = clock_type::now();
    do {
        // Release sample budget in 100 time bins; spread each quota across the batch.
        const u64 target =
            overload ? c.samples
                     : std::min<u64>(100, static_cast<u64>(r.elapsed / seconds * 100) + 1) *
                           c.samples / 100;
        const u64 quota =
            c.latency && !warming ? std::min<u64>(c.batch, target - r.submits.size()) : 0;
        for (unsigned i = 0; i < c.batch; ++i) {
            slots[i].done     = false;
            slots[i].measured = !warming;
            slots[i].sampled  = (i + 1) * quota / c.batch != i * quota / c.batch;
        }
        if (busy) {
            gates[0].ready = false;
            gates[0].open  = false;
        }
        const double cpu_start = cpu_seconds();
        const auto   start     = clock_type::now();
        if (c.scenario == "idle" || c.scenario == "burst")
            std::this_thread::sleep_for(std::chrono::microseconds(c.gap_us));
        if (busy) {
            submit(slots[0], 0, &gates[0]);
            if (!slots[0].accepted)
                std::terminate();
            wait(gates[0].ready);
        }
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        const auto submitted = clock_type::now();
        if (busy || overload)
            for (unsigned i = 0; i < (busy ? 1 : c.engines.size()); ++i) {
                gates[i].open.store(true, std::memory_order_release);
                gates[i].open.notify_all();
            }
        phase.arrive_and_wait();
        if (overload)
            for (unsigned i = 0; i < c.engines.size(); ++i)
                wait(gates[i].done);
        const auto end = clock_type::now();
        r.cpu += cpu_seconds() - cpu_start;
        r.elapsed += std::chrono::duration<double>(end - start).count();
        r.drain_ms += std::chrono::duration<double, std::milli>(end - submitted).count();
        ++r.rounds;
        // Full result validation and sample collection are outside every measured window.
        for (unsigned i = 0; i < c.batch; ++i) {
            const auto &s = slots[i];
            ++r.attempted;
            r.accepted += s.accepted;
            if (s.sampled)
                r.submits.push_back(s.submit_us);
            if (!s.accepted)
                continue;
            r.errors += s.value != s.expected || !s.timer_ok;
            expected_checksum += s.expected;
            expected_units += s.iterations * (c.scenario == "timer" ? 2 : 1);
            if (s.sampled) {
                r.delays.push_back(s.delay_us);
                if (!s.long_work)
                    r.short_delays.push_back(s.delay_us);
            }
        }
        if (warming && r.elapsed >= c.warmup) {
            warm_failed = r.errors || r.accepted != r.attempted;
            if (warm_failed)
                break;
            // Every warmup slot is complete and validated; keep both thread pools hot.
            r                 = {};
            expected_checksum = expected_units = 0;
            warming                            = false;
            wall_start                         = clock_type::now();
        }
    } while (!overload && (warming || r.elapsed < seconds));
    r.wall = std::chrono::duration<double>(clock_type::now() - wall_start).count();
    quit   = true;
    phase.arrive_and_wait();
    threads.clear();
    // stop is not a task join: all accepted tasks, including timers, finished above.
    scheduler::stop();
    if (warm_failed)
        throw std::runtime_error("warmup correctness failed");
    // Loop/wakeup counters cover the whole pool lifetime, including warmup and stop.
    for (unsigned i = 0; i < c.engines.size(); ++i) {
        r.completed += stats[i].tasks;
        r.checksum += stats[i].checksum;
        r.tasks.push_back(stats[i].tasks);
        r.units.push_back(stats[i].units);
        r.wakeups.push_back(scheduler::engine_at(i).wakeup_count());
        r.loops.push_back(scheduler::engine_at(i).loop_count());
    }
    r.errors += r.checksum != expected_checksum ||
                std::accumulate(r.units.begin(), r.units.end(), u64{0}) != expected_units;
    return r;
}

void self_check() {
    if (number<unsigned>("42") != 42 || cpus("2,4") != std::vector<unsigned>{2, 4} ||
        quantile({1, 2, 3, 4, 5}, .5) != 3 || quantile({}, .99) != 0 || hash(42, 0) != 42 ||
        hash(42, 1) != std::rotl(u64{42} ^ 0x9e3779b97f4a7c15ULL, 17) * 0xbf58476d1ce4e5b9ULL)
        throw std::runtime_error("self-test failed");
    bool rejected = false;
    try {
        (void)number<unsigned>("4x");
    } catch (const std::runtime_error &) {
        rejected = true;
    }
    if (!rejected)
        throw std::runtime_error("parser self-test failed");
}
void calibrate(const config &c) {
    if (!affinity(c.engines.front(), true))
        throw std::runtime_error("calibration affinity failed");
    u64  checksum = 0;
    auto measure  = [&](u64 n) {
        const auto start = clock_type::now();
        for (u64 i = 0; i < 256; ++i)
            checksum += hash(c.seed + i, n);
        return std::chrono::duration<double, std::nano>(clock_type::now() - start).count() / 256;
    };
    const auto short_ns = measure(c.iterations), long_ns = measure(c.long_iterations);
    std::cout << "{\"version\":\"" BENCH_VERSION "\",\"calibrate\":1,\"iterations\":"
              << c.iterations << ",\"long_iterations\":" << c.long_iterations
              << ",\"short_ns\":" << short_ns << ",\"long_ns\":" << long_ns
              << ",\"checksum\":" << checksum << "}\n";
}
} // namespace

int main(int argc, char **argv) {
    try {
        auto c = parse(argc, argv);
        std::cout.precision(12);
        if (c.calibrate) {
            calibrate(c);
            return 0;
        }
        if (c.self_test) {
            self_check();
            c.seconds  = .01;
            c.warmup   = 0;
            c.batch    = 32;
            c.scenario = "uniform";
        }
        if (c.scenario == "overload")
            c.warmup = 0;
        const auto r = run(c, c.seconds);
        std::cout << "{\"version\":\"" BENCH_VERSION "\",\"scenario\":\"" << c.scenario << "\""
                  << ",\"iterations\":" << c.iterations
                  << ",\"long_iterations\":" << c.long_iterations << ",\"seconds\":" << c.seconds
                  << ",\"warmup\":" << c.warmup << ",\"batch\":" << c.batch
                  << ",\"seed\":" << c.seed << ",\"latency\":" << c.latency
                  << ",\"sample_limit\":" << c.samples << ",\"gap_us\":" << c.gap_us
                  << ",\"self_test\":" << c.self_test << ",\"rounds\":" << r.rounds
                  << ",\"attempted\":" << r.attempted << ",\"accepted\":" << r.accepted
                  << ",\"rejected\":" << r.attempted - r.accepted
                  << ",\"completed\":" << r.completed << ",\"elapsed_s\":" << r.elapsed
                  << ",\"wall_s\":" << r.wall
                  << ",\"tasks_s\":" << static_cast<double>(r.completed) / r.elapsed
                  << ",\"cpu_s\":" << r.cpu << ",\"checksum\":" << r.checksum
                  << ",\"checksum_errors\":" << r.errors << ",\"affinity_errors\":0"
                  << ",\"samples\":" << r.delays.size()
                  << ",\"short_samples\":" << r.short_delays.size()
                  << ",\"submit_samples\":" << r.submits.size() << ",\"drain_ms\":" << r.drain_ms;
        array("engines", c.engines);
        array("producers", c.producers);
        array("engine_tasks", r.tasks);
        array("engine_work_units", r.units);
        array("wakeups", r.wakeups);
        array("loops", r.loops);
        distribution("submit_us", r.submits);
        distribution("start_delay_us", r.delays);
        distribution("short_start_delay_us", r.short_delays);
        std::cout << "}\n";
        return r.errors || r.completed != r.accepted ||
                       (c.scenario != "overload" && r.accepted != r.attempted)
                   ? 1
                   : 0;
    } catch (const std::exception &e) {
        std::cerr << "scheduler_bench: " << e.what() << '\n';
        return 2;
    }
}
