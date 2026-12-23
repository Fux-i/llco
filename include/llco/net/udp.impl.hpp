#pragma once

#include <llco/net/udp.decl.hpp>

#include <cerrno>
#include <system_error>
#include <utility>

#include <sys/socket.h>
#include <unistd.h>

namespace llco::net {

inline udp_socket::udp_socket() : udp_socket{current_engine()->ring()} {}

inline udp_socket::udp_socket(io::ring &ring)
    : m_ring{&ring}, m_fd{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)} {
    if (m_fd < 0)
        throw std::system_error{errno, std::system_category(), "socket"};
}

inline udp_socket::udp_socket(udp_socket &&other) noexcept
    : m_ring{other.m_ring}, m_fd{std::exchange(other.m_fd, -1)} {}

inline udp_socket::~udp_socket() {
    if (m_fd >= 0)
        ::close(m_fd);
}

inline void udp_socket::reuse_address(bool enabled) const {
    set_option(SOL_SOCKET, SO_REUSEADDR, int{enabled});
}

inline void udp_socket::bind(::sockaddr_in address) const {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockaddr_in is a sockaddr
    if (::bind(m_fd, reinterpret_cast<const ::sockaddr *>(&address), sizeof address) != 0)
        throw std::system_error{errno, std::system_category(), "bind"};
}

inline void udp_socket::set_option(int level, int option, const auto &value) const {
    if (::setsockopt(m_fd, level, option, &value, sizeof value) != 0)
        throw std::system_error{errno, std::system_category(), "setsockopt"};
}

inline void udp_socket::join_group(::in_addr group, ::in_addr interface) const {
    // Wildcard binds otherwise receive groups joined by other sockets on this host.
    set_option(IPPROTO_IP, IP_MULTICAST_ALL, 0);
    set_option(IPPROTO_IP, IP_ADD_MEMBERSHIP,
               ::ip_mreq{.imr_multiaddr = group, .imr_interface = interface});
}

inline void udp_socket::leave_group(::in_addr group, ::in_addr interface) const {
    set_option(IPPROTO_IP, IP_DROP_MEMBERSHIP,
               ::ip_mreq{.imr_multiaddr = group, .imr_interface = interface});
}

inline void udp_socket::multicast_interface(::in_addr interface) const {
    set_option(IPPROTO_IP, IP_MULTICAST_IF, interface);
}

inline void udp_socket::multicast_ttl(std::uint8_t ttl) const {
    set_option(IPPROTO_IP, IP_MULTICAST_TTL, ttl);
}

inline void udp_socket::multicast_loop(bool enabled) const {
    set_option(IPPROTO_IP, IP_MULTICAST_LOOP, int{enabled});
}

inline auto udp_socket::connect(const ::sockaddr_in &peer) -> io::connect_awaiter {
    return io::connect(*m_ring, m_fd, peer);
}

inline auto udp_socket::recv(std::span<std::byte> buffer)
    -> io::rw_awaiter<io::Kind::RecvDatagram> {
    return io::recv_datagram(*m_ring, m_fd, buffer);
}

inline auto udp_socket::recv(std::span<char> buffer) -> io::rw_awaiter<io::Kind::RecvDatagram> {
    return recv(std::as_writable_bytes(buffer));
}

inline auto udp_socket::send(std::span<const std::byte> buffer) -> io::rw_awaiter<io::Kind::Send> {
    return io::send(*m_ring, m_fd, buffer);
}

inline auto udp_socket::send(std::string_view buffer) -> io::rw_awaiter<io::Kind::Send> {
    return send(std::as_bytes(std::span{buffer}));
}

inline auto udp_socket::recv_from(std::span<std::byte> buffer) -> io::recv_from_awaiter {
    return io::recv_from(*m_ring, m_fd, buffer);
}

inline auto udp_socket::recv_from(std::span<char> buffer) -> io::recv_from_awaiter {
    return recv_from(std::as_writable_bytes(buffer));
}

inline auto udp_socket::send_to(std::span<const std::byte> buffer,
                                ::sockaddr_in              peer) -> io::send_to_awaiter {
    return io::send_to(*m_ring, m_fd, buffer, peer);
}

inline auto udp_socket::send_to(std::string_view buffer,
                                ::sockaddr_in    peer) -> io::send_to_awaiter {
    return send_to(std::as_bytes(std::span{buffer}), peer);
}

inline auto udp_socket::cancel() -> io::cancel_awaiter {
    return io::cancel(*m_ring, m_fd);
}

inline auto udp_socket::port() const -> std::uint16_t {
    return local_port(m_fd);
}

inline auto udp_socket::fd() const noexcept -> int {
    return m_fd;
}

} // namespace llco::net
