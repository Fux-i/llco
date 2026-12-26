// Loopback accept benchmark: one verified 64-byte echo per TCP connection.
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using clock_type = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto        FINISH_GRACE = 250ms;
constexpr int         BATCH        = 64;
constexpr std::size_t PAYLOAD      = 64;
constexpr std::size_t PER_MILLE    = 1000;
constexpr std::size_t P50          = 500;
constexpr std::size_t P99          = 990;
constexpr std::size_t P999         = 999;

// Reject invalid arguments and poller failures rather than reporting a partial run.
[[noreturn]]
void fail(std::string_view message) {
    std::println(stderr, "error: {}", message);
    std::exit(EXIT_FAILURE);
}

// Parse one positive decimal argument in its destination type.
template <typename T>
auto positive(std::string_view text) -> T {
    T value{};
    const auto [end, ec] = std::from_chars(text.begin(), text.end(), value);
    if (ec != std::errc{} || end != text.end() || value <= 0)
        fail("expected a positive integer");
    return value;
}

enum class Phase : std::uint8_t {
    Connect,
    Send,
    Recv
};

// A stable epoll slot reused across successive connections.
struct connection {
    int                       fd    = -1;
    Phase                     phase = Phase::Connect;
    clock_type::time_point    start;
    std::array<char, PAYLOAD> out{};
    std::array<char, PAYLOAD> in{};
    std::size_t               offset = 0;
};

class load {
    int                       m_epoll = -1;
    std::vector<connection *> m_idle;
    std::size_t               m_attempts = 0;
    std::deque<double>        m_us; // Growing the sample set never copies previous samples.
    std::map<std::string, std::size_t> m_reasons;

  public:
    // Refill completed slots until the deadline, then drain only the in-flight cohort.
    void run(const sockaddr_in &addr, std::size_t count, std::chrono::milliseconds duration) {
        m_epoll = ::epoll_create1(EPOLL_CLOEXEC);
        if (m_epoll < 0)
            fail(std::strerror(errno));
        std::vector<connection> slots(count);
        m_idle.reserve(count);
        for (auto &c : slots)
            m_idle.push_back(&c);

        std::array<epoll_event, BATCH> events{};
        const auto                     stop = clock_type::now() + duration;
        while (clock_type::now() < stop + FINISH_GRACE) {
            while (!m_idle.empty() && clock_type::now() < stop) {
                auto &c = *m_idle.back();
                m_idle.pop_back();
                start(c, addr, stop);
                if (c.fd < 0)
                    break; // Poll existing connections before retrying a setup failure.
            }
            if (m_idle.size() == count && clock_type::now() >= stop)
                break;
            const int n = ::epoll_wait(m_epoll, events.data(), BATCH, 1);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                fail(std::strerror(errno));
            }
            for (const auto &event : std::span{events}.first(static_cast<std::size_t>(n)))
                advance(*static_cast<connection *>(event.data.ptr));
        }
        for (auto &c : slots)
            if (c.fd >= 0)
                finish(c, "timeout");
        ::close(m_epoll);
        report(std::chrono::duration<double>{duration}.count());
    }

  private:
    // Close also removes the socket from epoll. Each attempt contributes exactly one result.
    void finish(connection &c, std::string_view reason = {}, int error = 0) {
        if (!reason.empty())
            ++m_reasons[error ? std::format("{}:{}", reason, error) : std::string{reason}];
        if (c.fd >= 0)
            ::close(c.fd);
        c.fd = -1;
        m_idle.push_back(&c);
    }

    // Abortive close after verification avoids TIME_WAIT exhausting loopback source ports.
    void start(connection &c, const sockaddr_in &addr, clock_type::time_point stop) {
        ++m_attempts;
        c.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (c.fd < 0) {
            finish(c, "socket", errno);
            return;
        }
        constexpr linger reset{.l_onoff = 1, .l_linger = 0};
        if (::setsockopt(c.fd, SOL_SOCKET, SO_LINGER, &reset, sizeof reset) < 0) {
            finish(c, "linger", errno);
            return;
        }
        std::memcpy(c.out.data(), &m_attempts, sizeof m_attempts);
        c.phase  = Phase::Connect;
        c.offset = 0;
        c.start  = clock_type::now();
        if (c.start >= stop) {
            --m_attempts; // Setup straddled the deadline; no connect was started.
            finish(c);
            return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockaddr_in is a sockaddr
        if (::connect(c.fd, reinterpret_cast<const sockaddr *>(&addr), sizeof addr) < 0 &&
            errno != EINPROGRESS) {
            finish(c, "connect", errno);
            return;
        }
        epoll_event event{.events = EPOLLOUT, .data = {.ptr = &c}};
        if (::epoll_ctl(m_epoll, EPOLL_CTL_ADD, c.fd, &event) < 0)
            finish(c, "epoll_add", errno);
    }

    // Level triggering retries short I/O; read through HUP if the full echo is queued.
    void advance(connection &c) {
        if (c.phase == Phase::Connect) {
            int       error = 0;
            socklen_t len   = sizeof error;
            if (::getsockopt(c.fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
                finish(c, "so_error", errno);
                return;
            }
            if (error != 0) {
                finish(c, "connect", error);
                return;
            }
            c.phase = Phase::Send;
        }
        const bool sending = c.phase == Phase::Send;
        const auto tail    = std::span{sending ? c.out : c.in}.subspan(c.offset);
        const auto n       = sending ? ::send(c.fd, tail.data(), tail.size(), MSG_NOSIGNAL)
                                     : ::recv(c.fd, tail.data(), tail.size(), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN)
                return;
            finish(c, sending ? "send" : "recv", errno);
            return;
        }
        if (n == 0) {
            finish(c, sending ? "send_zero" : "recv_eof");
            return;
        }
        c.offset += static_cast<std::size_t>(n);
        if (c.offset != c.out.size())
            return;
        if (sending) {
            c.phase  = Phase::Recv;
            c.offset = 0;
            epoll_event event{.events = EPOLLIN, .data = {.ptr = &c}};
            if (::epoll_ctl(m_epoll, EPOLL_CTL_MOD, c.fd, &event) < 0)
                finish(c, "epoll_mod", errno);
            return;
        }
        const auto elapsed = clock_type::now() - c.start;
        if (c.in != c.out) {
            finish(c, "mismatch");
            return;
        }
        m_us.push_back(std::chrono::duration<double, std::micro>{elapsed}.count());
        finish(c);
    }

    // Nearest-rank percentiles use successful attempts, including those completed in the drain.
    void report(double seconds) {
        std::ranges::sort(m_us);
        const auto ok         = m_us.size();
        const auto percentile = [&](std::size_t per_mille) {
            return ok == 0 ? 0.0 : m_us[((ok * per_mille) - 1) / PER_MILLE];
        };
        std::size_t errors = 0;
        std::string reasons;
        for (const auto &[key, value] : m_reasons) {
            reasons += std::format(R"({}"{}":{})", reasons.empty() ? "" : ",", key, value);
            errors += value;
        }
        assert(ok + errors == m_attempts);
        std::println(R"({{"ok":{},"cps":{:.2f},"p50_us":{:.3f},"p99_us":{:.3f},)"
                     R"("p999_us":{:.3f},"errors":{},"reasons":{{{}}}}})",
                     ok, static_cast<double>(ok) / seconds, percentile(P50), percentile(P99),
                     percentile(P999), errors, reasons);
    }
};

} // namespace

// Run one window; the driver invokes warmup separately.
auto main(int argc, char **argv) -> int {
    if (argc != 4)
        fail("usage: accept_load PORT CONNS MILLISECONDS");
    const std::span args{argv, 4U};
    sockaddr_in     addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(positive<std::uint16_t>(args[1]));
    load{}.run(addr, positive<std::size_t>(args[2]),
               std::chrono::milliseconds{positive<int>(args[3])});
    return 0;
}
