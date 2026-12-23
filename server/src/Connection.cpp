#include "Connection.hpp"
#include "FrameDecoder.hpp"

#include <cerrno>
#include <limits>
#include <sys/socket.h>
#include <unistd.h>

static constexpr std::size_t READ_BUFFER_SIZE = 16 * 1024;

Connection::Connection(int socket_fd, std::uint32_t generation)
    : socket_fd_(socket_fd), generation_(generation), buffer_(),
      outbound_(std::numeric_limits<std::size_t>::max()) {}

Connection::~Connection() {
    if (socket_fd_ >= 0) {
        close(socket_fd_);
    }
}

int Connection::fd() const {
    return socket_fd_;
}

ConnectionId Connection::id() const {
    return ConnectionId{socket_fd_, generation_};
}

bool Connection::readFromSocket() {
    uint8_t temp[READ_BUFFER_SIZE];
    std::size_t total_read = 0;

    while (total_read < kReadBudgetPerWakeup) {
        errno = 0;
        const ssize_t bytes_read = recv(socket_fd_, temp, sizeof(temp), 0);

        if (bytes_read > 0) {
            buffer_.insert(buffer_.end(), temp, temp + bytes_read);
            total_read += static_cast<std::size_t>(bytes_read);
            continue;
        }

        if (bytes_read == 0) {
            return false;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }

        // Any other recv() error (e.g. ECONNRESET from a peer that RST the
        // connection rather than closing cleanly) is treated as a
        // disconnect, not an exceptional condition: the event loop already
        // has a well-defined disconnect path (Server::closeConnection())
        // that owns this. Throwing here used to escape uncaught out of
        // Server::start() and terminate the process.
        return false;
    }

    return true;
}

std::vector<std::vector<uint8_t>> Connection::pollFrames() {
    FrameDecoder decoder(buffer_);
    return decoder.extract_frames();
}
