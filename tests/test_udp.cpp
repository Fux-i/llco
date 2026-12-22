#include <gtest/gtest.h>
#include <llco/core/task.hpp>
#include <llco/net/udp.decl.hpp>
#include <llco/runtime/run.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <array>
#include <cerrno>
#include <expected>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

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
    auto cancel = [](net::udp_socket *socket) -> task<> {
        EXPECT_TRUE((co_await socket->cancel()).value());
    };
    sync_run_at(0, receive(&b), cancel(&b));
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

} // namespace
