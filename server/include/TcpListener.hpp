#ifndef CIG_NEXUS_TCP_LISTENER_HPP
#define CIG_NEXUS_TCP_LISTENER_HPP

#include <chrono>
#include <cstdint>

// What one accept() call produced (#120). Only fd is meaningful, and only
// for Accepted. A broken listener is not a status: accept() throws.
struct AcceptResult {
    enum class Status {
        Accepted,          // fd is a new non-blocking client socket
        NoPending,         // EAGAIN/EWOULDBLOCK: the backlog is empty
        Transient,         // ECONNABORTED, EINTR, EPROTO: nothing this time, try again
        ResourceExhausted, // EMFILE, ENFILE, ENOBUFS, ENOMEM: back off, keep serving
    };

    Status status;
    int fd;
};

// How accept() treats an errno from ::accept(). A pure function of errno so
// the classification can be tested without provoking each error.
enum class AcceptErrorClass {
    NoPending,
    Transient,
    ResourceExhausted,
    Fatal, // EBADF, EINVAL, ENOTSOCK, EFAULT, ...: the listener itself is broken
};

AcceptErrorClass classifyAcceptErrno(int err);

// Lets one log line through per interval and counts the ones it held back,
// so a sustained fd shortage logs once a second instead of on every retry.
class AcceptErrorLogThrottle {
  public:
    using Clock = std::chrono::steady_clock;

    explicit AcceptErrorLogThrottle(Clock::duration interval) : interval_(interval) {}

    // True if a line may be logged at `now`. When it returns true,
    // takeSuppressed() gives the number of calls held back since the last
    // allowed one, and resets it.
    bool allow(Clock::time_point now);
    uint64_t takeSuppressed();

  private:
    Clock::duration interval_;
    Clock::time_point last_logged_{};
    bool has_logged_ = false;
    uint64_t suppressed_ = 0;
};

class TcpListener {
  public:
    explicit TcpListener(uint16_t port);
    ~TcpListener();

    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    void start();
    // Never throws for a per-connection or resource error (see
    // AcceptResult::Status); throws std::runtime_error only for a Fatal one.
    AcceptResult accept();
    uint16_t bound_port() const;
    // The listening socket, -1 before start(): what the event loop waits on.
    int fd() const;

  private:
    void logResourceExhausted(int err);

    uint16_t port_;
    int socket_fd_;
    AcceptErrorLogThrottle exhaustion_log_throttle_;
};

#endif // CIG_NEXUS_TCP_LISTENER_HPP
