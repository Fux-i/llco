// One echo path for all runtime revisions. The driver controls the measurement window via stdin.
#include <llco/llco.hpp>
#include <llco/net/socket.decl.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <print>
#include <span>
#include <string_view>
#include <vector>

#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>

using namespace llco;

namespace {

using clock_type = std::chrono::steady_clock;
using us         = std::chrono::duration<double, std::micro>;
constexpr std::array  CPUS{2U, 4U, 6U};
constexpr std::size_t CHUNK   = 4096;
constexpr std::size_t PERCENT = 100;
constexpr std::size_t P99     = 99;

std::atomic<bool>     ended{};
std::atomic<unsigned> errors{};
bool                  stopping{}; // Accessed only on engine 0.
unsigned              rearmed{};
unsigned              accepted{}; // Only engine 0 writes; read after stop.

// The short client closes with RST after verifying the response.
task<> echo(int fd) {
    net::connection conn{fd};
    const int       one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    std::array<std::byte, CHUNK> buffer{};
    for (;;) {
        const auto n = co_await conn.recv(buffer);
        if (!n || !*n) {
            if (!n && n.error() != std::errc::connection_reset)
                ++errors;
            co_return;
        }
        auto left = std::span{buffer}.first(*n);
        while (!left.empty()) {
            const auto sent = co_await conn.send(left);
            if (!sent || !*sent) {
                ++errors;
                co_return;
            }
            left = left.subspan(*sent);
        }
    }
}

// Count accepted fds independently of successful round trips.
void dispatch(int fd) noexcept {
    ++accepted;
    if (!scheduler::submit(echo(fd))) {
        ++errors;
        ::close(fd);
    }
}

// Compile the same source against headers predating multishot.
template <typename Listener>
task<> serve(Listener *server, bool multi) {
    if (multi) {
        if constexpr (requires { server->accept_multishot(dispatch); }) {
            while (!stopping) {
                const auto result = co_await server->accept_multishot(dispatch);
                if (!result) {
                    if (result.error() != std::errc::operation_canceled)
                        ++errors;
                    break;
                }
                if (!stopping)
                    ++rearmed; // The final successful fd was delivered before resumption.
            }
        } else {
            std::terminate();
        }
    } else {
        while (!stopping) {
            const auto fd = co_await server->accept_fd();
            if (!fd) {
                if (fd.error() != std::errc::operation_canceled)
                    ++errors;
                break;
            }
            dispatch(*fd);
        }
    }
    ended.store(true);
    ended.notify_one();
}

// Measure submission to execution, excluding the trip back to the probe thread.
task<> probe(clock_type::time_point start, std::vector<double> *samples) {
    samples->push_back(us{clock_type::now() - start}.count());
    co_return;
}

// Cancellation has its own CQE, distinct from the terminal accept.
task<> cancel(net::listener *listener) {
    stopping = true;
    (void)co_await listener->cancel();
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 4)
        return 2;
    const std::span args{argv, 4U};
    const auto      engines = std::string_view{args[1]} == "1" ? 1U : 3U;
    const bool      multi   = std::string_view{args[2]} == "multi";
    const bool      probing = std::string_view{args[3]} == "short";
    scheduler::init(engines, CPUS);
    net::listener listener;
    run_at(0, serve(&listener, multi));
    std::println("{}", listener.port());
    (void)std::fflush(stdout);

    (void)std::getchar(); // Warmup is over.
    const auto          cpu = std::clock();
    std::vector<double> samples;
    pollfd              input{.fd = STDIN_FILENO, .events = POLLIN};
    while (::poll(&input, 1, probing ? 1 : -1) == 0)
        sync_run_at(0, probe(clock_type::now(), &samples));
    const auto cpu_s = static_cast<double>(std::clock() - cpu) / CLOCKS_PER_SEC;
    const auto start = clock_type::now();
    sync_run_at(0, cancel(&listener));
    ended.wait(false);
    const auto cancelled = clock_type::now();
    scheduler::stop();
    const auto stopped = clock_type::now();
    std::ranges::sort(samples);
    const auto p99 = samples.empty() ? 0.0 : samples[((samples.size() * P99) - 1) / PERCENT];
    std::println("{} {} {} {:.6f} {} {:.3f} {:.3f} {:.3f}", accepted, errors.load(), rearmed, cpu_s,
                 samples.size(), p99, us{cancelled - start}.count(), us{stopped - start}.count());
}
