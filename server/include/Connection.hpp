#ifndef CIG_NEXUS_CONNECTION_HPP
#define CIG_NEXUS_CONNECTION_HPP

#include "ConnectionId.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

class FrameDecoder;

class Connection {
  public:
    // docs/architecture/event-loop-design.md §2.4: the most readFromSocket()
    // takes in one call, so a client that floods the server cannot keep the
    // loop away from the others. Level-triggered epoll reports the rest again.
    static constexpr std::size_t kReadBudgetPerWakeup = 64 * 1024;

    // Takes ownership of socket_fd. `generation` tells this connection apart
    // from an earlier one that had the same fd (see ConnectionId).
    explicit Connection(int socket_fd, std::uint32_t generation = 0);
    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    int fd() const;
    ConnectionId id() const;
    // Reads until the socket is empty or the budget above is spent. False
    // means the connection is over: EOF or a socket error.
    bool readFromSocket();
    std::vector<std::vector<uint8_t>> pollFrames();

  private:
    int socket_fd_;
    std::uint32_t generation_;
    std::vector<uint8_t> buffer_;
};

#endif // CIG_NEXUS_CONNECTION_HPP
