#pragma once

#include <llco/net/socket.decl.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace llco::net {

// Owns one IPv4 datagram socket. Finish all pending operations before destruction.
class udp_socket {
    io::ring *m_ring;
    int       m_fd;

    // Applies a socket option or throws on configuration failure.
    void set_option(int level, int option, const auto &value) const;

  public:
    // Uses the current engine's ring; only valid on an engine thread.
    udp_socket();

    // Opens an unbound socket on the given ring.
    explicit udp_socket(io::ring &ring);
    udp_socket(udp_socket &&other) noexcept;
    ~udp_socket();
    udp_socket(const udp_socket &)                     = delete;
    auto operator=(const udp_socket &) -> udp_socket & = delete;
    auto operator=(udp_socket &&) -> udp_socket      & = delete;

    // Enable before bind when multiple receivers share a local port.
    void reuse_address(bool enabled) const;

    // Binds a local address; port zero lets the kernel choose.
    void bind(::sockaddr_in address) const;

    // Joins an IPv4 group on the given interface; {} lets the kernel choose.
    void join_group(::in_addr group, ::in_addr interface = {}) const;

    // Leaves one membership without discarding queued packets.
    void leave_group(::in_addr group, ::in_addr interface = {}) const;

    // Selects the outgoing multicast interface; {} restores routing by the kernel.
    void multicast_interface(::in_addr interface) const;

    // Sets the hop limit for outgoing multicast datagrams.
    void multicast_ttl(std::uint8_t ttl) const;

    // Controls delivery of outgoing multicast to local receivers.
    void multicast_loop(bool enabled) const;

    // Sets the default peer; the address must outlive the operation.
    auto connect(const ::sockaddr_in &peer) -> io::connect_awaiter;

    // Receives one datagram, including empty ones; truncation returns EMSGSIZE.
    auto recv(std::span<std::byte> buffer) -> io::rw_awaiter<io::Kind::RecvDatagram>;
    auto recv(std::span<char> buffer) -> io::rw_awaiter<io::Kind::RecvDatagram>;

    // Sends one datagram to the default peer.
    auto send(std::span<const std::byte> buffer) -> io::rw_awaiter<io::Kind::Send>;
    auto send(std::string_view buffer) -> io::rw_awaiter<io::Kind::Send>;

    // Receives one datagram and its source; truncation returns EMSGSIZE.
    auto recv_from(std::span<std::byte> buffer) -> io::recv_from_awaiter;
    auto recv_from(std::span<char> buffer) -> io::recv_from_awaiter;

    // Sends one datagram to a specific peer; the awaiter owns the address.
    auto send_to(std::span<const std::byte> buffer, ::sockaddr_in peer) -> io::send_to_awaiter;
    auto send_to(std::string_view buffer, ::sockaddr_in peer) -> io::send_to_awaiter;

    // Cancels all pending operations on this socket.
    auto cancel() -> io::cancel_awaiter;

    auto port() const -> std::uint16_t;
    auto fd() const noexcept -> int;
};

} // namespace llco::net

#include <llco/net/udp.impl.hpp>
