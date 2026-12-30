#ifndef CIG_NEXUS_CONNECTION_HPP
#define CIG_NEXUS_CONNECTION_HPP

#include "ConnectionId.hpp"
#include "OutboundBuffer.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

class FrameDecoder;

// Why a connection is being closed. Selects the log line
// Server::closeConnection() writes, so every call site keeps its own text.
enum class CloseReason {
    ReadClosed,      // EOF or socket error, and the frames before it processed
    FrameError,      // FrameDecoder rejected a length prefix (#118)
    Revoked,         // revocation sweep matched the session
    HydrationFailed, // post-IDENTIFY load exhausted its retries
    WriteFailed,     // flushing the outbound buffer hit a socket error
    SlowConsumer,    // a frame would have pushed the outbound buffer over its cap
    Stalled,         // outbound data waiting and none written for the stall timeout
    Shutdown,        // the server is stopping
};

class Connection {
  public:
    // docs/architecture/event-loop-design.md §2.4: the most readFromSocket()
    // takes in one call, so a client that floods the server cannot keep the
    // loop away from the others. Level-triggered epoll reports the rest again.
    static constexpr std::size_t kReadBudgetPerWakeup = 64 * 1024;

    // Takes ownership of socket_fd. `generation` tells this connection apart
    // from an earlier one that had the same fd (see ConnectionId).
    // `max_outbound_bytes` caps outbound().
    explicit Connection(int socket_fd, std::uint32_t generation = 0,
                        std::size_t max_outbound_bytes = OutboundBuffer::kMaxOutboundBytes);

    // The event loop's bookkeeping for this connection
    // (docs/architecture/event-loop-design.md §3.2 to §3.4). Written by Server
    // only, never by Connection.
    struct LoopState {
        bool dirty = false;       // queued for this iteration's flush
        bool write_armed = false; // registered for EPOLLOUT
        bool read_paused = false; // not registered for EPOLLIN and EPOLLRDHUP
        // Frames read but not processed yet, oldest first. Empty between
        // iterations unless read_paused: a pause can come in the middle of
        // what one read brought in.
        std::deque<std::vector<uint8_t>> unprocessed_frames;
        // Nothing more will come from the socket. The connection closes once
        // unprocessed_frames is empty.
        bool input_ended = false;
        // Set once the peer cannot receive anything any more, to the reason
        // to close with; frames it sent before may still be unread. From then
        // on outbound() is never flushed and only measures how much was
        // produced for nobody. See Server::hangUp().
        std::optional<CloseReason> hung_up;
        // Set once the connection is condemned but not yet closed. From then
        // on nothing is queued for it and no frame of it is processed.
        std::optional<CloseReason> closing;
        std::string close_detail; // of closing or hung_up, may be empty
    };
    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    int fd() const;
    ConnectionId id() const;
    // Reads until the socket is empty or the budget above is spent. False
    // means nothing more will come: EOF or a socket error. What this call read
    // before that is kept, and pollFrames() still returns it.
    bool readFromSocket();
    std::vector<std::vector<uint8_t>> pollFrames();

    OutboundBuffer& outbound() { return outbound_; }
    LoopState& loopState() { return loop_state_; }

  private:
    int socket_fd_;
    std::uint32_t generation_;
    std::vector<uint8_t> buffer_;
    OutboundBuffer outbound_;
    LoopState loop_state_;
};

#endif // CIG_NEXUS_CONNECTION_HPP
