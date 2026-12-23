#include "Server.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

// docs/architecture/event-loop-design.md §2.3: a reconnect storm is absorbed
// in a few iterations without keeping the loop from existing connections.
constexpr int kMaxAcceptsPerWakeup = 64;

// §2.3.1: how long the listener is left alone after EMFILE and the like.
constexpr std::chrono::milliseconds kAcceptBackoff{100};

constexpr std::uint32_t kConnectionEvents = EPOLLIN | EPOLLRDHUP;

} // namespace

void Server::handleEvent(const EpollPoller::Event& event) {
    if (event.id == EpollPoller::kListenerId) {
        acceptBurst();
    } else if (event.id == EpollPoller::kWakeId) {
        // Only ends the wait. What it announced (hydration results,
        // running_) is looked at on every iteration anyway.
        waker_.drain();
    } else {
        handleConnectionEvent(event.id, event.mask);
    }
}

void Server::runPostIoPhase() {
    processHydrationResults();
    timers_.runDue(Timers::Clock::now());
}

void Server::acceptBurst() {
    for (int i = 0; i < kMaxAcceptsPerWakeup; ++i) {
        // #120: only a broken listener throws, which ends start().
        const AcceptResult accepted = listener_.accept();
        switch (accepted.status) {
        case AcceptResult::Status::Accepted:
            addConnection(accepted.fd);
            break;
        case AcceptResult::Status::Transient:
            break; // the next pending connection may be fine
        case AcceptResult::Status::NoPending:
            return;
        case AcceptResult::Status::ResourceExhausted:
            backOffListener();
            return;
        }
    }
}

void Server::addConnection(int fd) {
    if (++last_generation_ == 0) {
        ++last_generation_; // 0 is reserved, see EpollPoller
    }
    auto connection = std::make_unique<Connection>(fd, last_generation_);

    if (!poller_.add(fd, kConnectionEvents, connection->id())) {
        // Out of kernel memory or epoll watches: refuse this client (its
        // Connection closes the fd here) and keep serving the others.
        std::cerr << "Failed to register client (fd=" << fd << "): " << strerror(errno)
                  << ", closing connection" << std::endl;
        return;
    }

    std::cout << "Client connected (fd=" << fd << ")" << std::endl;
    connections_.emplace(fd, std::move(connection));
}

void Server::backOffListener() {
    const auto watchListener = [this](std::uint32_t mask) {
        if (!poller_.modify(listener_.fd(), mask, EpollPoller::kListenerId)) {
            throw std::runtime_error(std::string("Failed to update listener in epoll: ") +
                                     strerror(errno));
        }
    };

    watchListener(0);
    timers_.scheduleOnce(Timers::Clock::now() + kAcceptBackoff,
                         [watchListener] { watchListener(EPOLLIN); });
}

void Server::handleConnectionEvent(ConnectionId id, std::uint32_t mask) {
    const auto it = connections_.find(id.fd);
    if (it == connections_.end() || it->second->id() != id) {
        // Closed earlier in this batch of events, and the fd possibly
        // reused by an accept in the same batch.
        return;
    }
    Connection& conn = *it->second;

    if ((mask & (EPOLLERR | EPOLLHUP)) != 0) {
        static_cast<void>(closeConnection(it, CloseReason::ReadClosed));
        return;
    }

    if ((mask & (EPOLLIN | EPOLLRDHUP)) == 0) {
        return;
    }
    if (!conn.readFromSocket()) {
        static_cast<void>(closeConnection(it, CloseReason::ReadClosed));
        return;
    }

    // FrameDecoder throws on a zero or larger-than-1-MiB length prefix.
    // That is one client's protocol violation: drop that connection through
    // the same path as a read failure instead of letting the exception end
    // start() for everyone (#117).
    std::vector<std::vector<uint8_t>> frames;
    try {
        frames = conn.pollFrames();
    } catch (const std::exception& e) {
        static_cast<void>(closeConnection(it, CloseReason::FrameError, e.what()));
        return;
    }

    processFrames(id.fd, frames);
}
