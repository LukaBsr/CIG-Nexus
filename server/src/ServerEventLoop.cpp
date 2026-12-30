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
#include <sys/socket.h>
#include <utility>
#include <vector>

namespace {

// docs/architecture/event-loop-design.md §2.3: a reconnect storm is absorbed
// in a few iterations without keeping the loop from existing connections.
constexpr int kMaxAcceptsPerWakeup = 64;

// §2.3.1: how long the listener is left alone after EMFILE and the like.
constexpr std::chrono::milliseconds kAcceptBackoff{100};

// §3.4, §4: how often write-armed connections are checked for a stall.
constexpr std::chrono::seconds kStallCheckInterval{1};

// §2.3, §3.2, §3.3: what a connection is registered for. While paused, not
// for EPOLLRDHUP either: like EPOLLIN it stays set until the socket is read,
// so a peer that shut down its side would end every wait at once. EPOLLHUP
// and EPOLLERR are always reported, so a dead peer is still noticed.
constexpr std::uint32_t connectionEvents(bool read_paused, bool write_armed) {
    std::uint32_t mask = 0;
    if (!read_paused) {
        mask |= EPOLLIN | EPOLLRDHUP;
    }
    if (write_armed) {
        mask |= EPOLLOUT;
    }
    return mask;
}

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
    reapAndFlush();
}

void Server::reapAndFlush() {
    // Terminates: nothing is read from a socket here, so there are only so
    // many connections to close and frames to process, and nothing else puts
    // a connection back into these lists.
    while (!closing_.empty() || !dirty_.empty() || !resumable_.empty()) {
        for (const ConnectionId id : std::exchange(closing_, {})) {
            const auto it = findConnection(id);
            if (it != connections_.end()) {
                // closeConnection() uses the reason markClosing() recorded.
                static_cast<void>(closeConnection(it, CloseReason::WriteFailed));
            }
        }

        for (const ConnectionId id : std::exchange(dirty_, {})) {
            const auto it = findConnection(id);
            if (it == connections_.end()) {
                continue;
            }
            Connection& conn = *it->second;
            conn.loopState().dirty = false;
            if (!conn.loopState().closing) {
                flushConnection(conn);
            }
        }

        for (const ConnectionId id : std::exchange(resumable_, {})) {
            const auto it = findConnection(id);
            if (it != connections_.end() && it->second->loopState().read_paused) {
                processFrames(*it->second);
            }
        }
    }
}

void Server::flushConnection(Connection& conn) {
    if (conn.loopState().hung_up) {
        return;
    }
    const OutboundBuffer::FlushResult result = conn.outbound().flush(conn.fd());
    if (result == OutboundBuffer::FlushResult::Error) {
        hangUp(conn, CloseReason::WriteFailed, strerror(errno));
        return;
    }
    if (!setWriteArmed(conn, result == OutboundBuffer::FlushResult::Pending)) {
        markClosing(conn, CloseReason::WriteFailed, strerror(errno));
        return;
    }
    if (conn.loopState().read_paused &&
        conn.outbound().queuedBytes() <= OutboundBuffer::kResumeReadsAt) {
        resumable_.push_back(conn.id());
    }
}

void Server::hangUp(Connection& conn, CloseReason reason, std::string detail) {
    Connection::LoopState& state = conn.loopState();
    if (state.hung_up) {
        return;
    }
    state.hung_up = reason;
    state.close_detail = std::move(detail);
    conn.outbound().clear();
    // Makes epoll report EPOLLHUP from now on, whatever the interest set and
    // whatever the error was, so the remaining input gets read. Received bytes
    // stay readable. Fails if the connection is already down, which is fine.
    static_cast<void>(::shutdown(conn.fd(), SHUT_RDWR));
}

bool Server::updateInterest(Connection& conn, bool read_paused, bool write_armed) {
    return poller_.modify(conn.fd(), connectionEvents(read_paused, write_armed), conn.id());
}

bool Server::setReadPaused(Connection& conn, bool paused) {
    Connection::LoopState& state = conn.loopState();
    if (state.read_paused == paused) {
        return true;
    }
    if (!updateInterest(conn, paused, state.write_armed)) {
        return false;
    }
    state.read_paused = paused;
    if (paused) {
        ++read_pause_count_;
    }
    return true;
}

bool Server::setWriteArmed(Connection& conn, bool armed) {
    const Connection::LoopState& state = conn.loopState();
    if (state.write_armed == armed) {
        return true;
    }
    if (!updateInterest(conn, state.read_paused, armed)) {
        return false;
    }
    trackWriteArmed(conn, armed);
    if (armed) {
        ++outbound_arm_count_;
    }
    return true;
}

void Server::trackWriteArmed(Connection& conn, bool armed) {
    conn.loopState().write_armed = armed;
    if (armed) {
        write_armed_.insert(conn.fd());
    } else {
        write_armed_.erase(conn.fd());
    }

    // The timer exists only while there is a backlog to watch, so an idle
    // server does not wake up for it.
    if (!write_armed_.empty() && !stall_timer_) {
        stall_timer_ = timers_.scheduleRepeating(Timers::Clock::now() + kStallCheckInterval,
                                                 kStallCheckInterval, [this] { checkStalled(); });
    } else if (write_armed_.empty() && stall_timer_) {
        timers_.cancel(*stall_timer_);
        stall_timer_.reset();
    }
}

void Server::checkStalled() {
    // A copy: flushConnection() can disarm, which changes write_armed_.
    const std::vector<int> armed(write_armed_.begin(), write_armed_.end());
    for (const int fd : armed) {
        Connection& conn = *connections_.at(fd);
        if (conn.loopState().closing || conn.loopState().hung_up ||
            !conn.outbound().stalled(Timers::Clock::now(), stall_timeout_)) {
            continue;
        }
        // The loop itself may have been blocked for that long (internal API
        // calls still run on it), in which case the peer had no chance to
        // take anything. Offer the data once more before giving up on it.
        // If that fails, the buffer is empty and no longer stalled.
        flushConnection(conn);
        if (conn.outbound().stalled(Timers::Clock::now(), stall_timeout_)) {
            markClosing(conn, CloseReason::Stalled);
        }
    }
}

void Server::markClosing(Connection& conn, CloseReason reason, std::string detail) {
    Connection::LoopState& state = conn.loopState();
    if (state.closing) {
        return;
    }
    state.closing = reason;
    state.close_detail = std::move(detail);
    closing_.push_back(conn.id());
}

Server::ConnectionMap::iterator Server::findConnection(ConnectionId id) {
    const auto it = connections_.find(id.fd);
    if (it != connections_.end() && it->second->id() != id) {
        return connections_.end();
    }
    return it;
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
    if (socket_send_buffer_) {
        const int bytes = *socket_send_buffer_;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes));
    }

    if (++last_generation_ == 0) {
        ++last_generation_; // 0 is reserved, see EpollPoller
    }
    auto connection = std::make_unique<Connection>(fd, last_generation_, max_outbound_bytes_);

    if (!poller_.add(fd, connectionEvents(false, false), connection->id())) {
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
    const auto it = findConnection(id);
    if (it == connections_.end()) {
        // Closed earlier in this batch of events, and the fd possibly
        // reused by an accept in the same batch.
        return;
    }
    Connection& conn = *it->second;
    if (conn.loopState().closing) {
        return; // reapAndFlush() closes it at the end of this iteration
    }

    if ((mask & (EPOLLERR | EPOLLHUP)) != 0) {
        hangUp(conn, CloseReason::ReadClosed);
    } else if ((mask & EPOLLOUT) != 0) {
        flushConnection(conn);
    }

    if (conn.loopState().closing || (mask & (EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP)) == 0) {
        return;
    }
    // Not closed yet if this was the end: the client's last frames may have
    // come with it (#135). processFrames() closes it after them.
    conn.loopState().input_ended = !conn.readFromSocket();

    // FrameDecoder throws on a zero or larger-than-1-MiB length prefix.
    // That is one client's protocol violation: drop that connection through
    // the same path as a read failure instead of letting the exception end
    // start() for everyone (#117).
    try {
        // Appended: a connection that hung up while paused still has older
        // frames waiting.
        for (std::vector<uint8_t>& frame : conn.pollFrames()) {
            conn.loopState().unprocessed_frames.push_back(std::move(frame));
        }
    } catch (const std::exception& e) {
        static_cast<void>(closeConnection(it, CloseReason::FrameError, e.what()));
        return;
    }

    processFrames(conn);
}
