#pragma once

#include <llco/io/op.decl.hpp>
#include <llco/runtime/scheduler.decl.hpp>

#include <coroutine>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <system_error>

#include <netinet/in.h>

namespace llco::net {

// Binds and listens on 127.0.0.1; port 0 lets the kernel pick one.
auto listen_tcp(std::uint16_t port) -> int;

// The port a socket is bound to.
auto local_port(int fd) -> std::uint16_t;

// An unconnected loopback socket, non-blocking and close-on-exec.
auto tcp_socket() -> int;

// Combines a network-order IPv4 address with a host-order port.
auto ipv4(::in_addr address, std::uint16_t port) noexcept -> ::sockaddr_in;

// The loopback address of a listener, for io::connect.
auto loopback(std::uint16_t port) -> ::sockaddr_in;

// One accepted connection; the destructor closes it.
class connection {
  private:
    io::ring *m_ring;
    int       m_fd;

  public:
    // Takes the socket over on the engine running this thread; not for a caller thread.
    explicit connection(int fd) noexcept;
    connection(io::ring &ring, int fd) noexcept;
    connection(connection &&other) noexcept;
    ~connection();
    connection(const connection &)                     = delete;
    auto operator=(const connection &) -> connection & = delete;
    auto operator=(connection &&) -> connection &      = delete;

    // Waits for what the peer sent; zero bytes mean it stopped writing.
    auto recv(std::span<std::byte> buffer) -> io::rw_awaiter<io::Kind::Recv>;
    auto recv(std::span<char> buffer) -> io::rw_awaiter<io::Kind::Recv>;

    // One send op: writes at most the whole buffer and reports how many bytes went out, so a
    // caller that must drain it all loops. MSG_NOSIGNAL, so a dead peer is EPIPE not a signal.
    auto send(std::span<const std::byte> buffer) -> io::rw_awaiter<io::Kind::Send>;
    auto send(std::string_view buffer) -> io::rw_awaiter<io::Kind::Send>;

    // Half-closes: tells the peer we are done writing.
    void shutdown() const;

    auto fd() const noexcept -> int;
};

// One listening socket; the destructor closes it.
class listener {
  public:
    // await_resume hands back a whole connection, not a raw fd.
    class [[LLCO_AWAIT_HINT]] accepting {
      private:
        io::ring          *m_ring;
        io::accept_awaiter m_op;

      public:
        accepting(io::ring &ring, int listener_fd) noexcept;
        auto await_ready() const noexcept -> bool;
        void await_suspend(std::coroutine_handle<> handle);
        auto await_resume() -> std::expected<connection, std::error_code>;
    };

  private:
    io::ring *m_ring;
    int       m_fd;

  public:
    // Binds 127.0.0.1:port (0 asks the kernel) on engine 0, where accept and cancel must run.
    explicit listener(std::uint16_t port = 0);

    // Binds on a specific ring, for a manual engine or a listener outside the pool.
    explicit listener(io::ring &ring, std::uint16_t port = 0);
    ~listener();
    CLASS_NO_COPY_MOVE(listener);

    // Waits for one connection; the new socket is owned by the result.
    auto accept() -> accepting;

    // Waits for one connection and hands back the bare fd, for a caller that places it elsewhere.
    auto accept_fd() -> io::accept_awaiter;

    // Transfers each fd to a synchronous callback on the listener engine until termination.
    template <typename F>
    auto accept_multishot(F callback) -> io::accept_multishot_awaiter<F>;

    // Cancels a pending accept, which completes with ECANCELED.
    auto cancel() -> io::cancel_awaiter;

    auto port() const -> std::uint16_t;
    auto fd() const noexcept -> int;
};

} // namespace llco::net

#include <llco/net/socket.impl.hpp>
