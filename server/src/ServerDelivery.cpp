#include "Server.hpp"
#include "protocol/OutboundLimit.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

// Null if the payload is over the limit: a frame that large makes the
// gateway drop the client (shared/protocol/README.md, Transport and Framing).
EncodedFrame encodeWithinLimit(const protocol::Message& message) {
    EncodedFrame frame = encodeFrame(message);
    const std::size_t payload_bytes = frame->size() - sizeof(std::uint32_t);
    if (payload_bytes > protocol::kMaxPayloadBytes) {
        std::cerr << "Outbound message over the frame size limit, not sent (type=" << message.type
                  << ", bytes=" << payload_bytes << ")" << std::endl;
        return nullptr;
    }
    return frame;
}

} // namespace

void Server::enqueueFrame(Connection& conn, const EncodedFrame& frame) {
    Connection::LoopState& state = conn.loopState();
    if (state.closing) {
        return;
    }

    if (conn.outbound().enqueue(frame) == OutboundBuffer::EnqueueResult::OverCap) {
        // Flushing waits for the end of the iteration, so a client that reads
        // as fast as it can also gets here, if one read brought in enough
        // requests. Only a socket that takes too little now makes it slow.
        flushConnection(conn);
        if (state.closing) {
            return;
        }
        if (conn.outbound().enqueue(frame) == OutboundBuffer::EnqueueResult::OverCap) {
            // shared/protocol/README.md, Behavior Notes, "Slow consumers":
            // no ERROR, there is no room for one.
            markClosing(conn, CloseReason::SlowConsumer);
            return;
        }
    }

    // A write-armed connection is not flushed at the end of the iteration:
    // its socket is full, and EPOLLOUT will say when it no longer is.
    if (!state.dirty && !state.write_armed) {
        state.dirty = true;
        dirty_.push_back(conn.id());
    }
}

void Server::sendFrame(int fd, const EncodedFrame& frame) {
    // Targeted delivery uses fd lists a handler computed, so an fd that is
    // no longer connected is a normal case, not an error.
    const auto it = connections_.find(fd);
    if (it != connections_.end()) {
        enqueueFrame(*it->second, frame);
    }
}

void Server::sendMessage(int fd, const protocol::Message& message) {
    if (const EncodedFrame frame = encodeWithinLimit(message)) {
        sendFrame(fd, frame);
    }
}

void Server::broadcastExcluding(const protocol::Message& message,
                                const std::vector<int>& excluded_fds) {
    if (const EncodedFrame frame = encodeWithinLimit(message)) {
        broadcast(frame, excluded_fds);
    }
}

void Server::broadcast(const EncodedFrame& frame, const std::vector<int>& excluded_fds) {
    for (const auto& [fd, conn] : connections_) {
        if (!session_manager_.hasSession(fd)) {
            continue;
        }
        if (std::find(excluded_fds.begin(), excluded_fds.end(), fd) != excluded_fds.end()) {
            continue;
        }
        enqueueFrame(*conn, frame);
    }
}

bool Server::deliverResponses(int fd, const std::string& request_type,
                              const std::vector<protocol::Message>& responses) {
    // docs/guilds/social-presence-design.md §1.9/§6 step 5: a handler
    // may now return more than one Message (different
    // recipients, different payloads) — each is delivered
    // independently by its own scope, same switch as before,
    // just run once per element instead of once total.
    bool identified = false;
    for (const auto& response : responses) {
        // Encoded once, whatever the number of recipients.
        const EncodedFrame frame = encodeWithinLimit(response);
        if (!frame) {
            sendMessage(fd, protocol::make_oversized_response_error(request_type));
            continue;
        }

        switch (response.scope) {
        case protocol::Scope::BROADCAST:
            broadcast(frame, {});
            break;

        case protocol::Scope::DIRECT:
            sendFrame(fd, frame);
            break;

        case protocol::Scope::TARGETED:
            for (int target_fd : response.target_fds) {
                sendFrame(target_fd, frame);
            }
            break;
        }

        if (response.type == "IDENTIFIED") {
            identified = true;
        }
    }

    return identified;
}
