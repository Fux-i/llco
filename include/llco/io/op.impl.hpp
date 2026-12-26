#pragma once

#include <llco/io/op.decl.hpp>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <functional>
#include <system_error>
#include <utility>

#include <sys/socket.h>

namespace llco::io {

template <Kind K>
inline rw_awaiter<K>::rw_awaiter(ring &owner, int fd, std::span<Byte> buffer,
                                 std::uint64_t offset) noexcept
    : m_ring{&owner}, m_buffer{buffer.data()}, m_len{static_cast<unsigned>(buffer.size())},
      m_offset{offset}, m_fd{fd} {}

template <Kind K>
inline auto rw_awaiter<K>::await_ready() const noexcept -> bool {
    return false;
}

template <Kind K>
inline void rw_awaiter<K>::await_suspend(std::coroutine_handle<> handle) {
    auto *sqe = m_ring->next_sqe();
    if constexpr (K == Kind::Read)
        ::io_uring_prep_read(sqe, m_fd, m_buffer, m_len, m_offset);
    else if constexpr (K == Kind::Write)
        ::io_uring_prep_write(sqe, m_fd, m_buffer, m_len, m_offset);
    else if constexpr (K == Kind::Recv)
        ::io_uring_prep_recv(sqe, m_fd, m_buffer, m_len, 0);
    else if constexpr (K == Kind::RecvDatagram)
        ::io_uring_prep_recv(sqe, m_fd, m_buffer, m_len, MSG_TRUNC);
    else
        ::io_uring_prep_send(sqe, m_fd, m_buffer, m_len, MSG_NOSIGNAL);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

template <Kind K>
inline auto rw_awaiter<K>::await_resume() const noexcept
    -> std::expected<std::size_t, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    if constexpr (K == Kind::RecvDatagram) {
        if (static_cast<unsigned>(m_result) > m_len)
            return std::unexpected{std::error_code{EMSGSIZE, std::system_category()}};
    }
    return static_cast<std::size_t>(m_result);
}

inline auto read(ring &owner, int fd, std::span<std::byte> buffer,
                 std::uint64_t offset) -> rw_awaiter<Kind::Read> {
    return {owner, fd, buffer, offset};
}

inline auto write(ring &owner, int fd, std::span<const std::byte> buffer,
                  std::uint64_t offset) -> rw_awaiter<Kind::Write> {
    return {owner, fd, buffer, offset};
}

inline auto recv(ring &owner, int fd, std::span<std::byte> buffer) -> rw_awaiter<Kind::Recv> {
    return {owner, fd, buffer, 0};
}

inline auto recv_datagram(ring &owner, int fd,
                          std::span<std::byte> buffer) -> rw_awaiter<Kind::RecvDatagram> {
    return {owner, fd, buffer, 0};
}

inline auto send(ring &owner, int fd, std::span<const std::byte> buffer) -> rw_awaiter<Kind::Send> {
    return {owner, fd, buffer, 0};
}

inline send_to_awaiter::send_to_awaiter(ring &owner, int fd, std::span<const std::byte> buffer,
                                        ::sockaddr_in peer) noexcept
    : m_ring{&owner}, m_fd{fd}, m_buffer{buffer}, m_peer{peer} {}

inline auto send_to_awaiter::await_ready() const noexcept -> bool {
    return false;
}

inline void send_to_awaiter::await_suspend(std::coroutine_handle<> handle) {
    auto       *sqe  = m_ring->next_sqe();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockaddr_in is a sockaddr
    const auto *peer = reinterpret_cast<const ::sockaddr *>(&m_peer);
    ::io_uring_prep_sendto(sqe, m_fd, m_buffer.data(), m_buffer.size(), MSG_NOSIGNAL, peer,
                           sizeof m_peer);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

inline auto send_to_awaiter::await_resume() const noexcept
    -> std::expected<std::size_t, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    return static_cast<std::size_t>(m_result);
}

inline recv_from_awaiter::recv_from_awaiter(ring &owner, int fd,
                                            std::span<std::byte> buffer) noexcept
    : m_ring{&owner}, m_fd{fd}, m_iov{.iov_base = buffer.data(), .iov_len = buffer.size()} {}

inline auto recv_from_awaiter::await_ready() const noexcept -> bool {
    return false;
}

inline void recv_from_awaiter::await_suspend(std::coroutine_handle<> handle) {
    m_msg.msg_name    = &m_peer;
    m_msg.msg_namelen = sizeof m_peer;
    m_msg.msg_iov     = &m_iov;
    m_msg.msg_iovlen  = 1;
    auto *sqe         = m_ring->next_sqe();
    ::io_uring_prep_recvmsg(sqe, m_fd, &m_msg, MSG_TRUNC);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

inline auto recv_from_awaiter::await_resume() const noexcept
    -> std::expected<datagram, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    const auto size = static_cast<std::size_t>(m_result);
    if (size > m_iov.iov_len)
        return std::unexpected{std::error_code{EMSGSIZE, std::system_category()}};
    return datagram{.size = size, .peer = m_peer};
}

inline auto send_to(ring &owner, int fd, std::span<const std::byte> buffer,
                    ::sockaddr_in peer) -> send_to_awaiter {
    return {owner, fd, buffer, peer};
}

inline auto recv_from(ring &owner, int fd, std::span<std::byte> buffer) -> recv_from_awaiter {
    return {owner, fd, buffer};
}

inline accept_awaiter::accept_awaiter(ring &owner, int listener) noexcept
    : m_ring{&owner}, m_listener{listener} {}

inline auto accept_awaiter::await_ready() const noexcept -> bool {
    return false;
}

inline void accept_awaiter::await_suspend(std::coroutine_handle<> handle) {
    auto *sqe = m_ring->next_sqe();
    ::io_uring_prep_accept(sqe, m_listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

inline auto accept_awaiter::await_resume() const noexcept -> std::expected<int, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    return m_result;
}

template <AcceptHandler F>
inline accept_multishot_awaiter<F>::accept_multishot_awaiter(ring &owner, int listener,
                                                             F &&callback)
    : multishot_completion{dispatch}, m_ring{&owner}, m_listener{listener},
      m_callback{std::move(callback)} {}

template <AcceptHandler F>
inline void accept_multishot_awaiter<F>::dispatch(multishot_completion *op, int fd) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): bound by the constructor
    auto *self = static_cast<accept_multishot_awaiter *>(op);
    std::invoke(self->m_callback, fd);
}

template <AcceptHandler F>
inline auto accept_multishot_awaiter<F>::await_ready() const noexcept -> bool {
    return false;
}

template <AcceptHandler F>
inline void accept_multishot_awaiter<F>::await_suspend(std::coroutine_handle<> handle) {
    auto *sqe = m_ring->next_sqe();
    ::io_uring_prep_multishot_accept(sqe, m_listener, nullptr, nullptr,
                                     SOCK_NONBLOCK | SOCK_CLOEXEC);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

template <AcceptHandler F>
inline auto accept_multishot_awaiter<F>::await_resume() noexcept
    -> std::expected<void, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    // An accept can deliver its last fd without F_MORE.
    dispatch(this, m_result);
    return {};
}

inline connect_awaiter::connect_awaiter(ring &owner, int fd, const ::sockaddr_in &address) noexcept
    : m_ring{&owner}, m_fd{fd}, m_address{&address} {}

inline auto connect_awaiter::await_ready() const noexcept -> bool {
    return false;
}

inline void connect_awaiter::await_suspend(std::coroutine_handle<> handle) {
    auto *sqe = m_ring->next_sqe();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockaddr_in is a sockaddr
    ::io_uring_prep_connect(sqe, m_fd, reinterpret_cast<const ::sockaddr *>(m_address),
                            sizeof *m_address);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

inline auto connect_awaiter::await_resume() const noexcept -> std::expected<void, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    return {};
}

inline cancel_awaiter::cancel_awaiter(ring &owner, int fd) noexcept : m_ring{&owner}, m_fd{fd} {}

inline auto cancel_awaiter::await_ready() const noexcept -> bool {
    return false;
}

inline void cancel_awaiter::await_suspend(std::coroutine_handle<> handle) {
    auto *sqe = m_ring->next_sqe();
    ::io_uring_prep_cancel_fd(sqe, m_fd, IORING_ASYNC_CANCEL_ALL);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

inline auto cancel_awaiter::await_resume() const noexcept -> std::expected<bool, std::error_code> {
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    return m_result > 0; // the kernel reports how many ops it cancelled
}

inline auto accept(ring &owner, int listener) -> accept_awaiter {
    return {owner, listener};
}

inline auto connect(ring &owner, int fd, const ::sockaddr_in &address) -> connect_awaiter {
    return {owner, fd, address};
}

inline auto cancel(ring &owner, int fd) -> cancel_awaiter {
    return {owner, fd};
}

inline auto to_kernel_time(std::chrono::nanoseconds timeout) noexcept -> __kernel_timespec {
    const auto secs  = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout - secs);
    return __kernel_timespec{.tv_sec = secs.count(), .tv_nsec = nanos.count()};
}

inline timeout_awaiter::timeout_awaiter(ring &owner, std::chrono::nanoseconds duration,
                                        unsigned count) noexcept
    : m_ring{&owner}, m_deadline{to_kernel_time(duration)}, m_count{count} {}

inline auto timeout_awaiter::await_ready() const noexcept -> bool {
    return false;
}

inline void timeout_awaiter::await_suspend(std::coroutine_handle<> handle) {
    auto *sqe = m_ring->next_sqe();
    ::io_uring_prep_timeout(sqe, &m_deadline, m_count, 0);
    ::io_uring_sqe_set_data(sqe, static_cast<completion *>(this));
    track(*m_ring, handle);
}

inline auto timeout_awaiter::await_resume() const noexcept -> std::expected<bool, std::error_code> {
    if (m_result == -ETIME)
        return true;
    if (m_result < 0)
        return std::unexpected{std::error_code{-m_result, std::system_category()}};
    return false;
}

inline auto timeout(ring &owner, std::chrono::nanoseconds duration,
                    unsigned count) -> timeout_awaiter {
    return {owner, duration, count};
}

} // namespace llco::io
