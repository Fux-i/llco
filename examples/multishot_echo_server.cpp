#include <llco/llco.hpp>
#include <llco/net/socket.decl.hpp>

#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <print>
#include <span>
#include <system_error>

#include <pthread.h>
#include <unistd.h>

using namespace llco;

namespace {

constexpr auto PORT  = std::uint16_t{7000};
constexpr auto CHUNK = std::size_t{4096};

// Echo one connection, draining partial sends before the next read.
task<> echo(int fd) {
    net::connection              conn{fd};
    std::array<std::byte, CHUNK> buffer{};
    for (;;) {
        const auto bytes = co_await conn.recv(buffer);
        if (!bytes || *bytes == 0)
            co_return;
        auto pending = std::span{buffer}.first(*bytes);
        while (!pending.empty()) {
            const auto sent = co_await conn.send(pending);
            if (!sent || *sent == 0)
                co_return;
            pending = pending.subspan(*sent);
        }
    }
}

// Both methods run on engine 0. Only the caller decides whether to rearm.
struct acceptor {
    net::listener listener{PORT};
    bool          stopping{};

    // A successful final CQE also delivers an fd; keep listening after that request ends.
    task<> serve() {
        while (!stopping) {
            const auto result = co_await listener.accept_multishot([](int fd) noexcept {
                if (!scheduler::submit(echo(fd)))
                    ::close(fd);
            });
            if (!result) {
                if (result.error() != std::errc::operation_canceled) {
                    std::println(stderr, "accept_multishot: {}", result.error().message());
                    ::kill(::getpid(), SIGTERM); // Wake sigwait on a terminal error.
                }
                co_return;
            }
        }
    }

    // A successful accept racing cancellation must not rearm the request.
    task<> stop() {
        stopping = true;
        co_await listener.cancel();
    }
};

} // namespace

int main() {
    // Engine threads inherit the mask, leaving sigwait as the only receiver.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);

    scheduler::init(4);
    acceptor server;
    run_at(0, server.serve());
    std::println("[listen] 127.0.0.1:{}", server.listener.port());

    int received = 0;
    sigwait(&signals, &received);
    sync_run_at(0, server.stop());
    scheduler::stop(); // Wait for existing connections to finish.
}
