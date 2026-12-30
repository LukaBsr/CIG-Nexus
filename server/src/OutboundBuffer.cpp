#include "OutboundBuffer.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <sys/socket.h>
#include <sys/uio.h>

EncodedFrame encodeFrame(std::string_view payload) {
    // The size cast to uint32_t, then htonl. Built into one string so a
    // partial write can stop anywhere, including inside the prefix, and
    // resume from an offset.
    const uint32_t size_be = htonl(static_cast<uint32_t>(payload.size()));

    std::string frame;
    frame.reserve(sizeof(size_be) + payload.size());
    frame.append(reinterpret_cast<const char*>(&size_be), sizeof(size_be));
    frame.append(payload.data(), payload.size());
    return std::make_shared<const std::string>(std::move(frame));
}

EncodedFrame encodeFrame(const protocol::Message& message) {
    return encodeFrame(message.payload.dump());
}

OutboundBuffer::OutboundBuffer(std::size_t max_bytes)
    : max_bytes_(max_bytes), last_progress_(std::chrono::steady_clock::now()),
      backlog_started_(last_progress_) {}

OutboundBuffer::EnqueueResult OutboundBuffer::enqueue(EncodedFrame frame) {
    if (!frame || frame->empty()) {
        return EnqueueResult::Queued;
    }

    // queued_bytes_ never exceeds max_bytes_, so the subtraction cannot wrap.
    if (frame->size() > max_bytes_ - queued_bytes_) {
        return EnqueueResult::OverCap;
    }

    if (frames_.empty()) {
        backlog_started_ = std::chrono::steady_clock::now();
    }
    queued_bytes_ += frame->size();
    frames_.push_back(std::move(frame));
    return EnqueueResult::Queued;
}

OutboundBuffer::FlushResult OutboundBuffer::flush(int fd) {
    while (!frames_.empty()) {
        iovec iov[kMaxIovecs];
        std::size_t count = 0;
        for (auto it = frames_.begin(); it != frames_.end() && count < kMaxIovecs; ++it) {
            const std::size_t skip = (count == 0) ? front_offset_ : 0;
            // iov_base is non-const in the C API; sendmsg() only reads it.
            iov[count].iov_base = const_cast<char*>((*it)->data() + skip);
            iov[count].iov_len = (*it)->size() - skip;
            ++count;
        }

        msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = count;

        // MSG_NOSIGNAL: a peer that reset the connection would otherwise
        // raise SIGPIPE, whose default disposition terminates the process.
        // Delivery routinely writes to sockets whose peer is already gone,
        // so that has to be a normal Error result.
        // MSG_DONTWAIT: flush() must never block the loop, even if the fd
        // was left in blocking mode.
        const ssize_t sent = ::sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return FlushResult::Pending;
            }
            return FlushResult::Error;
        }
        if (sent == 0) {
            // Not expected on a stream socket with bytes to send; treat it
            // as no room rather than spin.
            return FlushResult::Pending;
        }

        consume(static_cast<std::size_t>(sent));
        last_progress_ = std::chrono::steady_clock::now();
    }

    return FlushResult::Drained;
}

void OutboundBuffer::consume(std::size_t sent) {
    queued_bytes_ -= sent;
    while (sent > 0) {
        const std::size_t front_remaining = frames_.front()->size() - front_offset_;
        if (sent < front_remaining) {
            front_offset_ += sent;
            return;
        }
        sent -= front_remaining;
        frames_.pop_front();
        front_offset_ = 0;
    }
}

void OutboundBuffer::clear() {
    frames_.clear();
    front_offset_ = 0;
    queued_bytes_ = 0;
}

std::size_t OutboundBuffer::queuedBytes() const {
    return queued_bytes_;
}

std::size_t OutboundBuffer::queuedFrames() const {
    return frames_.size();
}

bool OutboundBuffer::empty() const {
    return frames_.empty();
}

std::size_t OutboundBuffer::frontOffset() const {
    return front_offset_;
}

std::chrono::steady_clock::time_point OutboundBuffer::lastProgress() const {
    return last_progress_;
}

bool OutboundBuffer::stalled(std::chrono::steady_clock::time_point now,
                             std::chrono::steady_clock::duration timeout) const {
    return !frames_.empty() && now - std::max(last_progress_, backlog_started_) >= timeout;
}
