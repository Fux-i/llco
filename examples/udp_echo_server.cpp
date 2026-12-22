#include <llco/llco.hpp>
#include <llco/net/udp.decl.hpp>

#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <print>
#include <span>
#include <system_error>

#include <pthread.h>

using namespace llco;

namespace {

constexpr auto PORT  = std::uint16_t{7000};
constexpr auto CHUNK = std::size_t{2048};

struct echo_server {
    net::udp_socket socket{scheduler::engine_at(0).ring()};
    bool            stopping{};

    // Echo complete datagrams, including empty ones.
    task<> serve() {
        std::array<std::byte, CHUNK> buffer{};
        while (!stopping) {
            const auto packet = co_await socket.recv_from(buffer);
            if (stopping)
                co_return;
            if (!packet) {
                if (packet.error() != std::errc::message_size)
                    std::println("recv_from: {}", packet.error().message());
                continue;
            }
            const auto sent =
                co_await socket.send_to(std::span{buffer}.first(packet->size), packet->peer);
            if (!sent && !stopping)
                std::println("send_to: {}", sent.error().message());
        }
    }

    // Both tasks run on engine 0. A completion racing cancel must not start another receive.
    task<> stop() {
        stopping = true;
        co_await socket.cancel();
    }
};

} // namespace

int main() {
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);

    scheduler::init(1);
    echo_server server;
    server.socket.bind(net::loopback(PORT));
    run_at(0, server.serve());
    std::println("[udp] 127.0.0.1:{}", PORT);

    int received = 0;
    sigwait(&signals, &received);
    sync_run_at(0, server.stop());
    scheduler::stop();
}
