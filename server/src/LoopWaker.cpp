#include "LoopWaker.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <sys/eventfd.h>
#include <unistd.h>

LoopWaker::LoopWaker() : event_fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (event_fd_ == -1) {
        throw std::runtime_error(std::string("Failed to create eventfd: ") + strerror(errno));
    }
}

LoopWaker::~LoopWaker() {
    ::close(event_fd_);
}

void LoopWaker::notify() noexcept {
    // A signal handler must leave errno as the interrupted code had it.
    const int saved_errno = errno;
    const uint64_t one = 1;
    // EAGAIN means the counter is saturated: the fd is already readable, so
    // the loop is already going to wake. eventfd writes are never partial.
    while (::write(event_fd_, &one, sizeof(one)) == -1 && errno == EINTR) {
    }
    errno = saved_errno;
}

void LoopWaker::drain() noexcept {
    uint64_t count = 0;
    while (::read(event_fd_, &count, sizeof(count)) == -1 && errno == EINTR) {
    }
}

int LoopWaker::fd() const {
    return event_fd_;
}
