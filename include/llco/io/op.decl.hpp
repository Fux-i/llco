#pragma once

#include <llco/attr.hpp>
#include <llco/io/ring.decl.hpp>

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <system_error>
#include <type_traits>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace llco::io {

enum class Kind : std::uint8_t {
    Read,
    Write,
    Recv,
    Send,
    RecvDatagram,
};

// One in-flight kernel op; it lives in the awaiting frame until reap() hands it a result.
template <Kind K>
class [[LLCO_AWAIT_HINT]] rw_awaiter : public completion {
    using Byte =
        std::conditional_t<K == Kind::Write || K == Kind::Send, const std::byte, std::byte>;

    ring         *m_ring;
    Byte         *m_buffer;
    unsigned      m_len;
    std::uint64_t m_offset;
    int           m_fd;

  public:
    rw_awaiter(ring &owner, int fd, std::span<Byte> buffer, std::uint64_t offset) noexcept;
    CLASS_NO_COPY_MOVE(rw_awaiter);

    auto await_ready() const noexcept -> bool;

    // Prepares the op; the loop submits it, flushing the batch after drain().
    void await_suspend(std::coroutine_handle<> handle);

    // Bytes transferred; a kernel error comes back as an error_code, not a throw.
    auto await_resume() const noexcept -> std::expected<std::size_t, std::error_code>;
};

// The payload stays in the caller's receive buffer.
struct datagram {
    std::size_t   size;
    ::sockaddr_in peer;
};

// The destination is copied so a temporary address can be used before suspension.
class [[LLCO_AWAIT_HINT]] send_to_awaiter : public completion {
    ring                      *m_ring;
    int                        m_fd;
    std::span<const std::byte> m_buffer;
    ::sockaddr_in              m_peer;

  public:
    send_to_awaiter(ring &owner, int fd, std::span<const std::byte> buffer,
                    ::sockaddr_in peer) noexcept;
    CLASS_NO_COPY_MOVE(send_to_awaiter);

    auto await_ready() const noexcept -> bool;
    void await_suspend(std::coroutine_handle<> handle);
    auto await_resume() const noexcept -> std::expected<std::size_t, std::error_code>;
};

// recvmsg writes the source address into this frame.
class [[LLCO_AWAIT_HINT]] recv_from_awaiter : public completion {
    ring         *m_ring;
    int           m_fd;
    ::sockaddr_in m_peer{};
    ::iovec       m_iov;
    ::msghdr      m_msg{};

  public:
    recv_from_awaiter(ring &owner, int fd, std::span<std::byte> buffer) noexcept;
    CLASS_NO_COPY_MOVE(recv_from_awaiter);

    auto await_ready() const noexcept -> bool;
    void await_suspend(std::coroutine_handle<> handle);
    auto await_resume() const noexcept -> std::expected<datagram, std::error_code>;
};

// One accepted connection; await_resume hands back the new socket.
class [[LLCO_AWAIT_HINT]] accept_awaiter : public completion {
  private:
    ring *m_ring;
    int   m_listener;

  public:
    accept_awaiter(ring &owner, int listener) noexcept;
    CLASS_NO_COPY_MOVE(accept_awaiter);

    auto await_ready() const noexcept -> bool;

    // Prepares the accept; the loop submits it, like every other op.
    void await_suspend(std::coroutine_handle<> handle);

    // The new socket; a kernel error comes back as an error_code, not a throw.
    auto await_resume() const noexcept -> std::expected<int, std::error_code>;
};

// Each accepted fd belongs to the callback. Only the final CQE resumes the caller.
template <typename F>
concept AcceptHandler = std::is_nothrow_invocable_v<F &, int>;

template <AcceptHandler F>
class [[LLCO_AWAIT_HINT]] accept_multishot_awaiter : public multishot_completion {
    ring *m_ring;
    int   m_listener;
    [[no_unique_address]]
    F m_callback;

    // Delivers both intermediate and final accepted fds to the stored callback.
    static void dispatch(multishot_completion *op, int fd) noexcept;

  public:
    accept_multishot_awaiter(ring &owner, int listener, F &&callback);
    CLASS_NO_COPY_MOVE(accept_multishot_awaiter);

    auto await_ready() const noexcept -> bool;
    void await_suspend(std::coroutine_handle<> handle);
    auto await_resume() noexcept -> std::expected<void, std::error_code>;
};

// One outbound connection; the address must outlive the awaiter.
class [[LLCO_AWAIT_HINT]] connect_awaiter : public completion {
  private:
    ring                *m_ring;
    int                  m_fd;
    const ::sockaddr_in *m_address;

  public:
    connect_awaiter(ring &owner, int fd, const ::sockaddr_in &address) noexcept;
    CLASS_NO_COPY_MOVE(connect_awaiter);

    auto await_ready() const noexcept -> bool;

    // Prepares the connect; the loop submits it.
    void await_suspend(std::coroutine_handle<> handle);

    // Completes once the connection is up; a kernel error comes back as an error_code.
    auto await_resume() const noexcept -> std::expected<void, std::error_code>;
};

// One cancellation request for every running op on a descriptor.
class [[LLCO_AWAIT_HINT]] cancel_awaiter : public completion {
  private:
    ring *m_ring;
    int   m_fd;

  public:
    cancel_awaiter(ring &owner, int fd) noexcept;
    CLASS_NO_COPY_MOVE(cancel_awaiter);

    auto await_ready() const noexcept -> bool;

    // Prepares the cancel; the loop submits it.
    void await_suspend(std::coroutine_handle<> handle);

    // True when at least one op was cancelled, false when none was running; check has_value()
    // first.
    auto await_resume() const noexcept -> std::expected<bool, std::error_code>;
};

// One timer; the deadline lives in the awaiter, so no caller object has to outlive the op.
class [[LLCO_AWAIT_HINT]] timeout_awaiter : public completion {
  private:
    ring             *m_ring;
    __kernel_timespec m_deadline;
    unsigned          m_count;

  public:
    timeout_awaiter(ring &owner, std::chrono::nanoseconds duration, unsigned count) noexcept;
    CLASS_NO_COPY_MOVE(timeout_awaiter);

    auto await_ready() const noexcept -> bool;

    // Prepares the timer; the loop submits it.
    void await_suspend(std::coroutine_handle<> handle);

    // True when the deadline passed, false when count completions arrived first.
    auto await_resume() const noexcept -> std::expected<bool, std::error_code>;
};

// Reads into buffer; it must be co_awaited on the ring's owner thread.
auto read(ring &owner, int fd, std::span<std::byte> buffer,
          std::uint64_t offset = 0) -> rw_awaiter<Kind::Read>;

// Writes from buffer to a file or pipe. On a socket use send: this one can raise SIGPIPE.
auto write(ring &owner, int fd, std::span<const std::byte> buffer,
           std::uint64_t offset = 0) -> rw_awaiter<Kind::Write>;

// Reads from a socket; a closed peer reads as zero bytes, not as an error.
auto recv(ring &owner, int fd, std::span<std::byte> buffer) -> rw_awaiter<Kind::Recv>;

// Receives one datagram; a truncated packet is consumed and reported as EMSGSIZE.
auto recv_datagram(ring &owner, int fd,
                   std::span<std::byte> buffer) -> rw_awaiter<Kind::RecvDatagram>;

// Writes to a socket; MSG_NOSIGNAL is always set, so a dead peer is EPIPE and never a signal.
auto send(ring &owner, int fd, std::span<const std::byte> buffer) -> rw_awaiter<Kind::Send>;

// Sends a datagram to an explicit IPv4 peer.
auto send_to(ring &owner, int fd, std::span<const std::byte> buffer,
             ::sockaddr_in peer) -> send_to_awaiter;

// Receives one datagram and its source address.
auto recv_from(ring &owner, int fd, std::span<std::byte> buffer) -> recv_from_awaiter;

// Accepts one connection on a listening socket; the new socket is non-blocking, close-on-exec.
auto accept(ring &owner, int listener) -> accept_awaiter;

// Connects to a loopback address; IPv4 only, because the address is a sockaddr_in.
auto connect(ring &owner, int fd, const ::sockaddr_in &address) -> connect_awaiter;

// Cancels every running op on fd; each cancelled op completes with ECANCELED.
auto cancel(ring &owner, int fd) -> cancel_awaiter;

// Waits until duration passes, or until count completions land on this ring.
auto timeout(ring &owner, std::chrono::nanoseconds duration, unsigned count = 0) -> timeout_awaiter;

// Deadline in the form a timeout op expects; it must outlive the op.
inline auto to_kernel_time(std::chrono::nanoseconds timeout) noexcept -> __kernel_timespec;

} // namespace llco::io

#include <llco/io/op.impl.hpp>
