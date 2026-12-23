#include <gtest/gtest.h>
#include <llco/core/task.hpp>
#include <llco/net/udp.decl.hpp>
#include <llco/runtime/run.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <array>
#include <cerrno>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include <sys/socket.h>

using namespace llco;

namespace {

constexpr auto CHUNK = std::size_t{8};

class udp : public testing::Test {
  protected:
    void SetUp() override {
        scheduler::init(1);
    }

    void TearDown() override {
        scheduler::stop();
    }
};

// Bind both ends before setting their default peers.
task<> connect_pair(net::udp_socket *a, net::udp_socket *b) {
    a->bind(net::loopback(0));
    b->bind(net::loopback(0));
    (co_await a->connect(net::loopback(b->port()))).value();
    (co_await b->connect(net::loopback(a->port()))).value();
}

TEST_F(udp, connected_round_trip) {
    sync_run([] -> task<> {
        net::udp_socket a;
        net::udp_socket b;
        co_await connect_pair(&a, &b);
        std::array<char, CHUNK> buffer{};
        EXPECT_EQ((co_await a.send("ping")).value(), 4U);
        EXPECT_EQ((co_await b.recv(buffer)).value(), 4U);
        EXPECT_EQ((co_await b.send(std::as_bytes(std::span{buffer}.first<4>()))).value(), 4U);
        std::array<char, 4> reply{};
        EXPECT_EQ((co_await a.recv(std::as_writable_bytes(std::span{reply}))).value(), 4U);
        EXPECT_EQ(std::string_view(reply.data(), reply.size()), "ping");
    });
}

// Check each sender independently of the echo payload.
void expect_peer(const ::sockaddr_in &peer, std::uint16_t port) {
    EXPECT_EQ(peer.sin_family, AF_INET);
    EXPECT_EQ(peer.sin_addr.s_addr, htonl(INADDR_LOOPBACK));
    EXPECT_EQ(ntohs(peer.sin_port), port);
}

TEST_F(udp, unconnected_round_trip) {
    sync_run([] -> task<> {
        net::udp_socket server;
        net::udp_socket client;
        server.bind(net::loopback(0));
        auto send = client.send_to("ping", net::loopback(server.port()));
        EXPECT_EQ((co_await send).value(), 4U);

        std::array<std::byte, CHUNK> buffer{};
        const auto [size, peer] = (co_await server.recv_from(buffer)).value();
        EXPECT_EQ(size, 4U);
        expect_peer(peer, client.port());
        EXPECT_EQ((co_await server.send_to(std::span{buffer}.first(size), peer)).value(), 4U);

        std::array<char, CHUNK> reply{};
        const auto              echo = (co_await client.recv_from(reply)).value();
        expect_peer(echo.peer, server.port());
        EXPECT_EQ(std::string_view(reply.data(), echo.size), "ping");
    });
}

TEST_F(udp, preserves_datagram_boundaries) {
    sync_run([] -> task<> {
        net::udp_socket a;
        net::udp_socket b;
        co_await connect_pair(&a, &b);
        std::array<char, CHUNK> buffer{};
        EXPECT_EQ((co_await a.send("one")).value(), 3U);
        EXPECT_EQ((co_await a.send("two")).value(), 3U);
        for (const std::string_view expected : {"one", "two"}) {
            const auto n = (co_await b.recv(buffer)).value();
            EXPECT_EQ(std::string_view(buffer.data(), n), expected);
        }
    });
}

TEST_F(udp, receives_empty_datagram) {
    sync_run([] -> task<> {
        net::udp_socket a;
        net::udp_socket b;
        co_await connect_pair(&a, &b);
        std::array<char, CHUNK> buffer{};
        EXPECT_EQ((co_await a.send("")).value(), 0U);
        EXPECT_EQ((co_await a.send("x")).value(), 1U);
        EXPECT_EQ((co_await b.recv(buffer)).value(), 0U);
        EXPECT_EQ((co_await b.recv(buffer)).value(), 1U);
        EXPECT_EQ(buffer.front(), 'x');
    });
}

TEST_F(udp, reports_truncation) {
    sync_run([] -> task<> {
        net::udp_socket a;
        net::udp_socket b;
        co_await connect_pair(&a, &b);
        std::array<char, 3> buffer{};
        EXPECT_EQ((co_await a.send("long")).value(), 4U);
        EXPECT_EQ((co_await a.send("fit")).value(), 3U);
        const auto truncated = co_await b.recv(buffer);
        EXPECT_EQ(truncated, std::unexpected{std::error_code(EMSGSIZE, std::system_category())});
        EXPECT_EQ((co_await b.recv(buffer)).value(), buffer.size());
        EXPECT_EQ(std::string_view(buffer.data(), buffer.size()), "fit");
    });
}

TEST_F(udp, recv_from_reports_truncation) {
    sync_run([] -> task<> {
        net::udp_socket server;
        net::udp_socket client;
        server.bind(net::loopback(0));
        const auto          peer = net::loopback(server.port());
        std::array<char, 3> buffer{};
        EXPECT_EQ((co_await client.send_to("long", peer)).value(), 4U);
        EXPECT_EQ((co_await client.send_to("fit", peer)).value(), 3U);
        const auto truncated = co_await server.recv_from(buffer);
        EXPECT_EQ(truncated, std::unexpected{std::error_code(EMSGSIZE, std::system_category())});
        EXPECT_EQ((co_await server.recv_from(buffer)).value().size, buffer.size());
        EXPECT_EQ(std::string_view(buffer.data(), buffer.size()), "fit");
    });
}

// Queue after the receive on the same engine.
task<> cancel(net::udp_socket *socket) {
    EXPECT_TRUE((co_await socket->cancel()).value());
}

TEST_F(udp, cancel_pending_receive) {
    auto           &ring = scheduler::engine_at(0).ring();
    net::udp_socket a{ring};
    net::udp_socket b{ring};
    sync_run_at(0, connect_pair(&a, &b));
    auto receive = [](net::udp_socket *socket) -> task<> {
        std::array<char, 1> buffer{};
        const auto          result = co_await socket->recv(buffer);
        EXPECT_EQ(result, std::unexpected{std::error_code(ECANCELED, std::system_category())});
    };
    sync_run_at(0, receive(&b), cancel(&b));
}

TEST_F(udp, recv_from_accepts_empty_datagram) {
    sync_run([] -> task<> {
        net::udp_socket server;
        net::udp_socket client;
        server.bind(net::loopback(0));
        const auto          peer = net::loopback(server.port());
        std::array<char, 1> buffer{};
        EXPECT_EQ((co_await client.send_to("", peer)).value(), 0U);
        const auto packet = (co_await server.recv_from(buffer)).value();
        EXPECT_EQ(packet.size, 0U);
        expect_peer(packet.peer, client.port());
        EXPECT_EQ((co_await client.send_to("x", peer)).value(), 1U);
        EXPECT_EQ((co_await server.recv_from(buffer)).value().size, 1U);
        EXPECT_EQ(buffer.front(), 'x');
    });
}

TEST_F(udp, cancel_pending_recv_from) {
    net::udp_socket server{scheduler::engine_at(0).ring()};
    server.bind(net::loopback(0));
    auto receive = [](net::udp_socket *socket) -> task<> {
        std::array<char, 1> buffer{};
        const auto          result = co_await socket->recv_from(buffer);
        EXPECT_EQ(result, std::unexpected{std::error_code(ECANCELED, std::system_category())});
    };
    sync_run_at(0, receive(&server), cancel(&server));
}

TEST_F(udp, move_transfers_ownership) {
    net::udp_socket original{scheduler::engine_at(0).ring()};
    original.bind(net::loopback(0));
    const auto fd   = original.fd();
    const auto port = original.port();
    EXPECT_NE(port, 0);

    const net::udp_socket moved{std::move(original)};
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move): check moved-from fd
    EXPECT_EQ(original.fd(), -1);
    EXPECT_EQ(moved.fd(), fd);
    EXPECT_EQ(moved.port(), port);
}

TEST_F(udp, ipv4_address) {
    constexpr auto port    = std::uint16_t{9000};
    const auto     group   = ::in_addr{.s_addr = htonl(0xEFFF0001U)};
    const auto     address = net::ipv4(group, port);
    EXPECT_EQ(address.sin_family, AF_INET);
    EXPECT_EQ(address.sin_port, htons(port));
    EXPECT_EQ(address.sin_addr.s_addr, group.s_addr);
    EXPECT_EQ(net::ipv4({}, port).sin_addr.s_addr, INADDR_ANY);
    expect_peer(net::loopback(port), port);
}

TEST_F(udp, multicast_sender_options) {
    const net::udp_socket sender{scheduler::engine_at(0).ring()};
    constexpr auto        ttl   = std::uint8_t{42};
    const auto            local = net::loopback(0).sin_addr;
    sender.multicast_interface(local);
    sender.multicast_ttl(ttl);
    sender.multicast_loop(false);

    ::in_addr   interface{};
    ::socklen_t length = sizeof interface;
    ASSERT_EQ(::getsockopt(sender.fd(), IPPROTO_IP, IP_MULTICAST_IF, &interface, &length), 0);
    EXPECT_EQ(interface.s_addr, local.s_addr);

    int value = 0;
    length    = sizeof value;
    ASSERT_EQ(::getsockopt(sender.fd(), IPPROTO_IP, IP_MULTICAST_TTL, &value, &length), 0);
    EXPECT_EQ(value, ttl);
    ASSERT_EQ(::getsockopt(sender.fd(), IPPROTO_IP, IP_MULTICAST_LOOP, &value, &length), 0);
    EXPECT_EQ(value, 0);
}

} // namespace
