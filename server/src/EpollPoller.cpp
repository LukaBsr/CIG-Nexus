#include "EpollPoller.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unistd.h>

EpollPoller::EpollPoller() : epoll_fd_(::epoll_create1(EPOLL_CLOEXEC)) {
    if (epoll_fd_ == -1) {
        throw std::runtime_error(std::string("Failed to create epoll instance: ") +
                                 strerror(errno));
    }
}

EpollPoller::~EpollPoller() {
    ::close(epoll_fd_);
}

bool EpollPoller::add(int fd, std::uint32_t mask, ConnectionId id) {
    epoll_event event{};
    event.events = mask;
    event.data.u64 = pack(id);
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) == 0;
}

bool EpollPoller::modify(int fd, std::uint32_t mask, ConnectionId id) {
    epoll_event event{};
    event.events = mask;
    event.data.u64 = pack(id);
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event) == 0;
}

bool EpollPoller::remove(int fd) {
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr) == 0;
}

void EpollPoller::wait(Events& events, int timeout_ms) {
    events.count_ = 0;

    epoll_event raw[Events::kMaxEvents];
    const int count = ::epoll_wait(epoll_fd_, raw, Events::kMaxEvents, timeout_ms);
    if (count == -1) {
        if (errno == EINTR) {
            return;
        }
        throw std::runtime_error(std::string("epoll_wait failed: ") + strerror(errno));
    }

    for (int i = 0; i < count; ++i) {
        events.events_[i] = Event{unpack(raw[i].data.u64), raw[i].events};
    }
    events.count_ = static_cast<std::size_t>(count);
}

std::uint64_t EpollPoller::pack(ConnectionId id) {
    return (static_cast<std::uint64_t>(id.generation) << 32) | static_cast<std::uint32_t>(id.fd);
}

ConnectionId EpollPoller::unpack(std::uint64_t data) {
    return ConnectionId{static_cast<int>(static_cast<std::uint32_t>(data)),
                        static_cast<std::uint32_t>(data >> 32)};
}
