#include "TcpListener.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {

// docs/guilds/social-presence-design.md §3.3: mitigates the half-open-connection
// gap (a peer that stops responding without the OS ever surfacing a read
// failure — network partition, laptop sleep). Not a full fix: a user can
// show "online" for up to ~kKeepaliveIdleSeconds +
// kKeepaliveIntervalSeconds * kKeepaliveProbeCount after actually going
// dark. Explicitly tuned rather than left at OS defaults, which are often
// hours on Linux — that would make presence's offline transition
// practically unusable for anything but a clean close.
constexpr int kKeepaliveIdleSeconds = 30;     // idle time before the first probe
constexpr int kKeepaliveIntervalSeconds = 10; // time between probes
constexpr int kKeepaliveProbeCount = 3;       // failed probes before the OS reports the fd dead

// Best-effort: a failure to enable/tune keepalive shouldn't fail accept()
// itself — it's a mitigation for a gap that already existed, not a
// correctness requirement for the connection to function.
void enableKeepalive(int fd) {
    int enable = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable));

    int idle = kKeepaliveIdleSeconds;
    int interval = kKeepaliveIntervalSeconds;
    int count = kKeepaliveProbeCount;
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
}

// #133: with Nagle's algorithm on, a small frame waits for the previous one
// to be acknowledged, up to about 40 ms if the peer delays its ACKs. The event
// loop already sends everything queued in one iteration together, so there is
// little left for Nagle to merge. Best-effort like the keepalive options: a
// failure costs latency, not the connection.
void disableNagle(int fd) {
    int enable = 1;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable)) == -1) {
        std::cerr << "Failed to set TCP_NODELAY (fd=" << fd << "): " << strerror(errno)
                  << std::endl;
    }
}

// #120: during a sustained fd shortage the event loop retries accept() about
// ten times a second, so the log line for it is held to one per second.
constexpr std::chrono::seconds kExhaustionLogInterval{1};

} // namespace

AcceptErrorClass classifyAcceptErrno(int err) {
    switch (err) {
    case EAGAIN:
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
        return AcceptErrorClass::NoPending;

    // The pending connection went away, or the call was interrupted: no
    // connection this time, the next call may succeed. accept(2) also
    // documents ECONNABORTED as a per-connection error to retry.
    case ECONNABORTED:
    case EINTR:
    case EPROTO:
        return AcceptErrorClass::Transient;

    // Out of descriptors or kernel memory. The connection stays in the
    // backlog, existing connections are unaffected.
    case EMFILE:
    case ENFILE:
    case ENOBUFS:
    case ENOMEM:
        return AcceptErrorClass::ResourceExhausted;

    default:
        return AcceptErrorClass::Fatal;
    }
}

bool AcceptErrorLogThrottle::allow(Clock::time_point now) {
    if (has_logged_ && now - last_logged_ < interval_) {
        ++suppressed_;
        return false;
    }
    has_logged_ = true;
    last_logged_ = now;
    return true;
}

uint64_t AcceptErrorLogThrottle::takeSuppressed() {
    const uint64_t count = suppressed_;
    suppressed_ = 0;
    return count;
}

TcpListener::TcpListener(uint16_t port)
    : port_(port), socket_fd_(-1), exhaustion_log_throttle_(kExhaustionLogInterval) {}

TcpListener::~TcpListener() {
    if (socket_fd_ != -1) {
        close(socket_fd_);
        socket_fd_ = -1;
    }
}

void TcpListener::start() {
    if (socket_fd_ != -1) {
        throw std::runtime_error("TcpListener already started");
    }

    // Create TCP socket
    socket_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd_ == -1) {
        throw std::runtime_error(std::string("Failed to create socket: ") + strerror(errno));
    }

    // Set SO_REUSEADDR
    int reuse = 1;
    if (setsockopt(socket_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1) {
        close(socket_fd_);
        socket_fd_ = -1;
        throw std::runtime_error(std::string("Failed to set SO_REUSEADDR: ") + strerror(errno));
    }

    // Set non-blocking
    int flags = fcntl(socket_fd_, F_GETFL, 0);
    if (flags == -1) {
        close(socket_fd_);
        socket_fd_ = -1;
        throw std::runtime_error(std::string("Failed to get socket flags: ") + strerror(errno));
    }

    if (fcntl(socket_fd_, F_SETFL, flags | O_NONBLOCK) == -1) {
        close(socket_fd_);
        socket_fd_ = -1;
        throw std::runtime_error(std::string("Failed to set non-blocking: ") + strerror(errno));
    }

    // Bind to port on INADDR_ANY
    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);

    if (bind(socket_fd_, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        close(socket_fd_);
        socket_fd_ = -1;
        throw std::runtime_error(std::string("Failed to bind to port: ") + strerror(errno));
    }

    // Listen with backlog
    if (listen(socket_fd_, SOMAXCONN) == -1) {
        close(socket_fd_);
        socket_fd_ = -1;
        throw std::runtime_error(std::string("Failed to listen: ") + strerror(errno));
    }
}

uint16_t TcpListener::bound_port() const {
    if (socket_fd_ < 0)
        return 0;
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(socket_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0)
        return 0;
    return ntohs(addr.sin_port);
}

int TcpListener::fd() const {
    return socket_fd_;
}

AcceptResult TcpListener::accept() {
    const int client_fd = ::accept4(socket_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (client_fd == -1) {
        const int err = errno;
        switch (classifyAcceptErrno(err)) {
        case AcceptErrorClass::NoPending:
            return {AcceptResult::Status::NoPending, -1};
        case AcceptErrorClass::Transient:
            return {AcceptResult::Status::Transient, -1};
        case AcceptErrorClass::ResourceExhausted:
            logResourceExhausted(err);
            return {AcceptResult::Status::ResourceExhausted, -1};
        case AcceptErrorClass::Fatal:
            break;
        }
        throw std::runtime_error(std::string("Failed to accept connection: ") + strerror(err));
    }

    enableKeepalive(client_fd);
    disableNagle(client_fd);

    return {AcceptResult::Status::Accepted, client_fd};
}

void TcpListener::logResourceExhausted(int err) {
    if (!exhaustion_log_throttle_.allow(AcceptErrorLogThrottle::Clock::now())) {
        return;
    }
    std::cerr << "accept() failed: " << strerror(err) << ", existing connections keep running";
    const uint64_t suppressed = exhaustion_log_throttle_.takeSuppressed();
    if (suppressed > 0) {
        std::cerr << " (" << suppressed << " more since the last report)";
    }
    std::cerr << std::endl;
}
