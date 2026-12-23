#ifndef CIG_NEXUS_EPOLL_POLLER_HPP
#define CIG_NEXUS_EPOLL_POLLER_HPP

#ifndef __linux__
#error "cig-nexus-server uses epoll and eventfd and builds on Linux only; use Docker elsewhere"
#endif

#include "ConnectionId.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <sys/epoll.h>

// docs/architecture/event-loop-design.md §2.2 and §2.3: a level-triggered
// epoll instance. Owns the epoll fd only, never the fds registered in it.
// Each registration carries a ConnectionId; the listener and the wake fd use
// the two reserved ones below, whose generation (0) no connection has.
class EpollPoller {
  public:
    static constexpr ConnectionId kListenerId{0, 0};
    static constexpr ConnectionId kWakeId{1, 0};

    struct Event {
        ConnectionId id;
        std::uint32_t mask; // EPOLLIN, EPOLLOUT, EPOLLRDHUP, EPOLLERR, EPOLLHUP
    };

    // The events of one wait(), in kernel order.
    class Events {
      public:
        const Event* begin() const { return events_.data(); }
        const Event* end() const { return events_.data() + count_; }
        std::size_t size() const { return count_; }

      private:
        friend class EpollPoller;
        static constexpr std::size_t kMaxEvents = 256;
        std::array<Event, kMaxEvents> events_;
        std::size_t count_ = 0;
    };

    // Throws std::runtime_error if the epoll instance cannot be created.
    EpollPoller();
    ~EpollPoller();

    EpollPoller(const EpollPoller&) = delete;
    EpollPoller& operator=(const EpollPoller&) = delete;

    // EPOLL_CTL_ADD, EPOLL_CTL_MOD, EPOLL_CTL_DEL. False on failure, with
    // errno as epoll_ctl() left it.
    [[nodiscard]] bool add(int fd, std::uint32_t mask, ConnectionId id);
    [[nodiscard]] bool modify(int fd, std::uint32_t mask, ConnectionId id);
    bool remove(int fd);

    // Blocks up to timeout_ms (-1: no limit, 0: not at all). A signal
    // (EINTR) ends the wait with no events, so the caller's loop condition
    // is checked again. Throws std::runtime_error on any other error: the
    // epoll instance itself is unusable.
    void wait(Events& events, int timeout_ms);

    // The epoll_event.data.u64 encoding of an id. Public for tests.
    static std::uint64_t pack(ConnectionId id);
    static ConnectionId unpack(std::uint64_t data);

  private:
    int epoll_fd_;
};

#endif // CIG_NEXUS_EPOLL_POLLER_HPP
