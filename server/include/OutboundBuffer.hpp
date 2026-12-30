#ifndef CIG_NEXUS_OUTBOUND_BUFFER_HPP
#define CIG_NEXUS_OUTBOUND_BUFFER_HPP

#include "protocol/Message.hpp"

#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <string>
#include <string_view>

// docs/architecture/event-loop-design.md §3.1: one encoded frame, the 4-byte
// big-endian length prefix followed by the JSON payload, in one contiguous
// immutable string. Shared so a broadcast encodes once and every recipient's
// buffer holds the same bytes.
using EncodedFrame = std::shared_ptr<const std::string>;

// Builds the frame Server::sendMessage() queues (ServerDelivery.cpp):
// htonl(payload size) then the payload, nothing else. It does not check the
// payload against the 1 MiB protocol maximum; that is the sender's job.
EncodedFrame encodeFrame(std::string_view payload);
EncodedFrame encodeFrame(const protocol::Message& message);

// docs/architecture/event-loop-design.md §3.1 and §3.4: the unsent frames of
// one connection, flushed on writability. Holds whole frames only, so the
// bytes on the wire are always a prefix of a valid frame sequence. Knows
// nothing about epoll: flush() reports what happened and the caller decides
// whether to arm EPOLLOUT or close.
class OutboundBuffer {
  public:
    // §3.4: four maximum-size frames. The only definition of this limit and
    // of the next three.
    static constexpr std::size_t kMaxOutboundBytes = 4 * 1024 * 1024;

    // §3.4: how long a backlog may sit without a single byte written before
    // the connection is given up.
    static constexpr std::chrono::milliseconds kStallTimeout = std::chrono::seconds(30);

    // §3.3: at kPauseReadsAt queued bytes the server stops reading from the
    // connection, until kResumeReadsAt or less are left. The distance between
    // the two keeps a slow reader from pausing and resuming on every reply.
    static constexpr std::size_t kPauseReadsAt = 1024 * 1024;
    static constexpr std::size_t kResumeReadsAt = 256 * 1024;

    // §3.1: at most this many frames go into one sendmsg() call.
    static constexpr std::size_t kMaxIovecs = 64;

    enum class EnqueueResult { Queued, OverCap };
    enum class FlushResult { Drained, Pending, Error };

    explicit OutboundBuffer(std::size_t max_bytes = kMaxOutboundBytes);

    OutboundBuffer(const OutboundBuffer&) = delete;
    OutboundBuffer& operator=(const OutboundBuffer&) = delete;

    // Appends the whole frame, or nothing if it would push queuedBytes()
    // above the cap (OverCap; the buffer is left exactly as it was). A null
    // or empty frame carries no bytes and is accepted as a no-op.
    EnqueueResult enqueue(EncodedFrame frame);

    // Writes as much as the socket takes without blocking (sendmsg with
    // MSG_NOSIGNAL | MSG_DONTWAIT, up to kMaxIovecs frames per call), retrying
    // EINTR. Drained: nothing left. Pending: the socket is full
    // (EAGAIN/EWOULDBLOCK), the rest stays queued. Error: any other failure;
    // errno is left as sendmsg() set it for the caller's log, and the buffer
    // keeps whatever was not sent.
    FlushResult flush(int fd);

    // Drops everything still queued, for a peer that can no longer receive.
    void clear();

    std::size_t queuedBytes() const;
    std::size_t queuedFrames() const;
    bool empty() const;

    // Bytes of the front frame already written. Exposed so tests can see
    // exactly where a partial write stopped.
    std::size_t frontOffset() const;

    // The last time flush() wrote at least one byte (construction time
    // until then).
    std::chrono::steady_clock::time_point lastProgress() const;

    // §3.4: true if frames are waiting and nothing was written for `timeout`,
    // measured from the later of lastProgress() and the moment the buffer
    // last went from empty to non-empty. Without the second, a connection
    // that had nothing to send for a while would count as stalled the moment
    // one frame does not fit in its socket.
    bool stalled(std::chrono::steady_clock::time_point now,
                 std::chrono::steady_clock::duration timeout) const;

  private:
    void consume(std::size_t sent);

    std::size_t max_bytes_;
    std::deque<EncodedFrame> frames_;
    std::size_t front_offset_ = 0; // bytes of frames_.front() already sent
    std::size_t queued_bytes_ = 0; // unsent bytes across frames_, for the cap
    std::chrono::steady_clock::time_point last_progress_;
    std::chrono::steady_clock::time_point backlog_started_; // empty -> non-empty
};

#endif // CIG_NEXUS_OUTBOUND_BUFFER_HPP
