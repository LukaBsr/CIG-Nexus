#include <catch2/catch_test_macros.hpp>

#include "FrameDecoder.hpp"
#include "OutboundBuffer.hpp"
#include "Server.hpp"
#include "protocol/Message.hpp"

#include "integration/ServerTestSupport.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// docs/architecture/event-loop-design.md §7.1. Most cases run over an
// AF_UNIX stream pair: the writer end gets a small SO_SNDBUF so EAGAIN comes
// after a few KiB, and the reader end is only read when a test calls
// drain(). The writer stays in blocking mode on purpose: flush() must still
// return Pending instead of blocking (it sends with MSG_DONTWAIT).

namespace {

using Clock = std::chrono::steady_clock;
using FlushResult = OutboundBuffer::FlushResult;
using EnqueueResult = OutboundBuffer::EnqueueResult;

constexpr int kSmallSndbuf = 4096;

class SocketPair {
  public:
    explicit SocketPair(int sndbuf = 0) {
        int fds[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            throw std::runtime_error("socketpair failed");
        }
        writer_ = fds[0];
        reader_ = fds[1];
        if (sndbuf > 0 &&
            ::setsockopt(writer_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0) {
            throw std::runtime_error("setsockopt(SO_SNDBUF) failed");
        }
        const int flags = ::fcntl(reader_, F_GETFL, 0);
        ::fcntl(reader_, F_SETFL, flags | O_NONBLOCK);
    }

    ~SocketPair() {
        closeReader();
        if (writer_ >= 0) {
            ::close(writer_);
        }
    }

    SocketPair(const SocketPair&) = delete;
    SocketPair& operator=(const SocketPair&) = delete;

    int writer() const { return writer_; }

    void closeReader() {
        if (reader_ >= 0) {
            ::close(reader_);
            reader_ = -1;
        }
    }

    // Reads everything the kernel holds for the reader right now.
    std::string drain() {
        std::string out;
        char chunk[65536];
        while (true) {
            const ssize_t n = ::recv(reader_, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                break;
            }
            out.append(chunk, static_cast<std::size_t>(n));
        }
        return out;
    }

  private:
    int writer_ = -1;
    int reader_ = -1;
};

std::string concat(const std::vector<EncodedFrame>& frames) {
    std::string out;
    for (const auto& frame : frames) {
        out += *frame;
    }
    return out;
}

// Alternates flush() and drain() until the buffer reports Drained, appending
// what the reader saw to `received`. Returns how many flush() calls it took.
int flushUntilDrained(OutboundBuffer& buffer, SocketPair& pair, std::string& received) {
    for (int calls = 1; calls <= 10000; ++calls) {
        const FlushResult result = buffer.flush(pair.writer());
        received += pair.drain();
        if (result == FlushResult::Drained) {
            return calls;
        }
        REQUIRE(result == FlushResult::Pending);
    }
    FAIL("flush() never drained");
    return -1;
}

std::vector<std::string> decodeAll(const std::string& bytes) {
    std::vector<uint8_t> raw(bytes.begin(), bytes.end());
    FrameDecoder decoder(raw);
    std::vector<std::string> payloads;
    for (const auto& frame : decoder.extract_frames()) {
        payloads.emplace_back(frame.begin(), frame.end());
    }
    REQUIRE(raw.empty()); // no trailing partial frame
    return payloads;
}

// How many bytes one sendmsg() moves into an empty pair with a kSmallSndbuf
// writer when offered more than fits. On an AF_UNIX stream socket this
// depends on the send buffer size, not on how the bytes are split across
// iovecs, so a second pair built the same way accepts exactly as many.
std::size_t probeSinglePassCapacity() {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer;
    const EncodedFrame big = encodeFrame(std::string(1024 * 1024, 'p'));
    REQUIRE(buffer.enqueue(big) == EnqueueResult::Queued);
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    return big->size() - buffer.queuedBytes();
}

// The framing ServerDelivery.cpp used before OutboundBuffer replaced it (one
// send_all() for the prefix, one for the payload), copied from there: the
// reference encodeFrame() must match.
void legacySendMessage(int fd, const std::string& payload) {
    const auto send_all = [fd](const void* data, std::size_t size) {
        const char* bytes = static_cast<const char*>(data);
        std::size_t total = 0;
        while (total < size) {
            const ssize_t sent = ::send(fd, bytes + total, size - total, MSG_NOSIGNAL);
            REQUIRE(sent > 0);
            total += static_cast<std::size_t>(sent);
        }
    };
    const uint32_t frame_size = htonl(static_cast<uint32_t>(payload.size()));
    send_all(&frame_size, sizeof(frame_size));
    send_all(payload.data(), payload.size());
}

} // namespace

// ----------------------------------------------------------------------------
// encodeFrame()
// ----------------------------------------------------------------------------

TEST_CASE("encodeFrame writes a 4-byte big-endian length prefix then the payload",
          "[OutboundBuffer]") {
    const EncodedFrame frame = encodeFrame(std::string_view(R"({"a":1})"));
    const std::string expected = std::string("\x00\x00\x00\x07", 4) + R"({"a":1})";
    REQUIRE(*frame == expected);

    // 0x00010203 bytes long: every prefix byte distinct, so a swapped or
    // little-endian prefix cannot pass.
    const EncodedFrame large = encodeFrame(std::string(0x00010203, 'z'));
    REQUIRE(large->substr(0, 4) == std::string("\x00\x01\x02\x03", 4));
    REQUIRE(large->size() == 4 + 0x00010203u);
}

TEST_CASE("encodeFrame(Message) frames payload.dump()", "[OutboundBuffer]") {
    protocol::Message message;
    message.type = "WELCOME";
    message.payload = {{"type", "WELCOME"}, {"text", "caf\u00e9 \xe2\x9c\x93"}, {"n", 42}};

    REQUIRE(*encodeFrame(message) == *encodeFrame(message.payload.dump()));
}

TEST_CASE("encodeFrame matches the bytes of today's two-send framing", "[OutboundBuffer]") {
    const std::vector<std::string> payloads = {
        "",
        "{}",
        R"({"type":"HELLO","version":"0.1","client":"web"})",
        std::string(255, 'a'),
        std::string(256, 'b'),
        std::string(65536 + 17, 'c'),
        "caf\xc3\xa9 \xe2\x9c\x93",
    };

    for (const auto& payload : payloads) {
        SocketPair pair; // default buffer: every payload here fits
        legacySendMessage(pair.writer(), payload);
        REQUIRE(pair.drain() == *encodeFrame(payload));
    }
}

TEST_CASE("encodeFrame matches what Server::sendMessage() puts on the wire", "[OutboundBuffer]") {
    using namespace server_test_support;

    Server server(0);
    std::thread t([&server] { server.start(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const int fd = tcp_connect(server.bound_port());
    REQUIRE(fd >= 0);
    send_framed(fd, R"({"type":"HELLO","version":"0.1","client":"web"})");

    std::string wire(4, '\0');
    const bool got_prefix = ::recv(fd, wire.data(), 4, MSG_WAITALL) == 4;
    uint32_t size_be = 0;
    std::memcpy(&size_be, wire.data(), 4);
    std::string payload(ntohl(size_be), '\0');
    const bool got_payload =
        got_prefix && ::recv(fd, payload.data(), payload.size(), MSG_WAITALL) ==
                          static_cast<ssize_t>(payload.size());

    ::close(fd);
    server.stop();
    t.join();

    REQUIRE(got_payload);
    wire += payload;

    protocol::Message reencoded;
    reencoded.payload = nlohmann::json::parse(payload);
    REQUIRE(reencoded.payload["type"] == "WELCOME");
    REQUIRE(*encodeFrame(reencoded) == wire);
}

// ----------------------------------------------------------------------------
// enqueue() and the cap
// ----------------------------------------------------------------------------

TEST_CASE("A new buffer is empty and flushing it writes nothing", "[OutboundBuffer]") {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer;

    REQUIRE(buffer.empty());
    REQUIRE(buffer.queuedBytes() == 0);
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Drained);

    // Null and empty frames carry no bytes: accepted, nothing queued.
    REQUIRE(buffer.enqueue(nullptr) == EnqueueResult::Queued);
    REQUIRE(buffer.enqueue(std::make_shared<const std::string>()) == EnqueueResult::Queued);
    REQUIRE(buffer.empty());
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Drained);
    REQUIRE(pair.drain().empty());
}

TEST_CASE("enqueue past the cap is rejected and leaves the buffer unchanged", "[OutboundBuffer]") {
    SocketPair pair; // default buffer: everything queued here fits
    OutboundBuffer buffer(100);

    const EncodedFrame first = encodeFrame(std::string(56, 'a'));  // 60 bytes
    const EncodedFrame second = encodeFrame(std::string(46, 'b')); // 50 bytes
    const EncodedFrame third = encodeFrame(std::string(36, 'c'));  // 40 bytes

    REQUIRE(buffer.enqueue(first) == EnqueueResult::Queued);
    REQUIRE(buffer.enqueue(second) == EnqueueResult::OverCap); // 110 > 100
    REQUIRE(buffer.queuedBytes() == 60);
    REQUIRE(buffer.queuedFrames() == 1);

    REQUIRE(buffer.enqueue(third) == EnqueueResult::Queued); // exactly 100
    REQUIRE(buffer.queuedBytes() == 100);
    REQUIRE(buffer.enqueue(encodeFrame(std::string_view("x"))) == EnqueueResult::OverCap);
    REQUIRE(buffer.queuedBytes() == 100);
    REQUIRE(buffer.queuedFrames() == 2);

    // Nothing of a rejected frame ever reaches the wire.
    std::string received;
    flushUntilDrained(buffer, pair, received);
    REQUIRE(received == *first + *third);

    // Sent bytes no longer count against the cap.
    REQUIRE(buffer.enqueue(second) == EnqueueResult::Queued);
    REQUIRE(buffer.queuedBytes() == 50);
}

TEST_CASE("A single frame larger than the cap is rejected on an empty buffer", "[OutboundBuffer]") {
    OutboundBuffer buffer(64);
    REQUIRE(buffer.enqueue(encodeFrame(std::string(61, 'x'))) == EnqueueResult::OverCap);
    REQUIRE(buffer.empty());
    REQUIRE(buffer.queuedBytes() == 0);
}

TEST_CASE("The default cap is kMaxOutboundBytes (4 MiB)", "[OutboundBuffer]") {
    STATIC_REQUIRE(OutboundBuffer::kMaxOutboundBytes == 4u * 1024u * 1024u);

    OutboundBuffer buffer;
    const EncodedFrame quarter = encodeFrame(std::string(1024 * 1024 - 4, 'q')); // 1 MiB frame
    for (int i = 0; i < 4; ++i) {
        REQUIRE(buffer.enqueue(quarter) == EnqueueResult::Queued);
    }
    REQUIRE(buffer.queuedBytes() == OutboundBuffer::kMaxOutboundBytes);
    REQUIRE(buffer.enqueue(encodeFrame(std::string_view("{}"))) == EnqueueResult::OverCap);
    REQUIRE(buffer.queuedFrames() == 4);
}

// ----------------------------------------------------------------------------
// flush() and partial writes
// ----------------------------------------------------------------------------

TEST_CASE("A frame larger than the free space is sent partially, then completed",
          "[OutboundBuffer]") {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer;

    std::string payload(256 * 1024, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('A' + (i % 53));
    }
    const EncodedFrame frame = encodeFrame(payload);
    REQUIRE(buffer.enqueue(frame) == EnqueueResult::Queued);

    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    const std::size_t sent = frame->size() - buffer.queuedBytes();
    REQUIRE(sent > 0);
    REQUIRE(buffer.queuedFrames() == 1);
    REQUIRE(buffer.frontOffset() == sent);

    // The socket is still full: a second flush moves nothing.
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    REQUIRE(buffer.frontOffset() == sent);

    std::string received = pair.drain();
    REQUIRE(received == frame->substr(0, sent));

    REQUIRE(flushUntilDrained(buffer, pair, received) > 1);
    REQUIRE(buffer.empty());
    REQUIRE(buffer.queuedBytes() == 0);
    REQUIRE(buffer.frontOffset() == 0);
    REQUIRE(received == *frame);
    REQUIRE(decodeAll(received) == std::vector<std::string>{payload});
}

TEST_CASE("Many small frames in one sendmsg can stop at any byte, inside the prefix too",
          "[OutboundBuffer]") {
    const std::size_t capacity = probeSinglePassCapacity();
    REQUIRE(capacity > 1000);

    // For each k, lay frames out so that byte `capacity` (where the single
    // sendmsg() stops) falls k bytes into frame #20: k = 0 is a frame
    // boundary, 1 to 3 are inside its 4-byte length prefix, 4 is its first
    // payload byte, 9 is mid-payload.
    for (const std::size_t k : {std::size_t{0}, std::size_t{1}, std::size_t{2}, std::size_t{3},
                                std::size_t{4}, std::size_t{9}}) {
        CAPTURE(k, capacity);

        constexpr std::size_t kLeading = 20;
        const std::size_t leading_bytes = capacity - k;
        const std::size_t per_frame = leading_bytes / kLeading;

        std::vector<std::string> payloads;
        std::size_t laid_out = 0;
        for (std::size_t i = 0; i < kLeading; ++i) {
            const std::size_t frame_size =
                (i + 1 == kLeading) ? leading_bytes - laid_out : per_frame - (i % 7);
            payloads.emplace_back(frame_size - 4, static_cast<char>('a' + (i % 26)));
            laid_out += frame_size;
        }
        for (std::size_t i = 0; i < 10; ++i) {
            payloads.emplace_back(50 + i, static_cast<char>('A' + i));
        }

        SocketPair pair(kSmallSndbuf);
        OutboundBuffer buffer;
        std::vector<EncodedFrame> frames;
        for (const auto& payload : payloads) {
            frames.push_back(encodeFrame(payload));
            REQUIRE(buffer.enqueue(frames.back()) == EnqueueResult::Queued);
        }
        REQUIRE(frames.size() <= OutboundBuffer::kMaxIovecs); // one sendmsg

        REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
        REQUIRE(buffer.queuedFrames() == 10);
        REQUIRE(buffer.frontOffset() == k);
        REQUIRE(buffer.queuedBytes() == concat(frames).size() - capacity);

        std::string received;
        flushUntilDrained(buffer, pair, received);
        REQUIRE(received == concat(frames));
        REQUIRE(decodeAll(received) == payloads);
    }
}

TEST_CASE("More frames than kMaxIovecs are flushed over several sendmsg calls",
          "[OutboundBuffer]") {
    SocketPair pair; // default buffer: everything fits
    OutboundBuffer buffer;

    std::vector<std::string> payloads;
    std::vector<EncodedFrame> frames;
    for (std::size_t i = 0; i < 3 * OutboundBuffer::kMaxIovecs + 5; ++i) {
        payloads.push_back(R"({"seq":)" + std::to_string(i) + "}");
        frames.push_back(encodeFrame(payloads.back()));
        REQUIRE(buffer.enqueue(frames.back()) == EnqueueResult::Queued);
    }

    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Drained);
    REQUIRE(buffer.empty());
    const std::string received = pair.drain();
    REQUIRE(received == concat(frames));
    REQUIRE(decodeAll(received) == payloads);
}

TEST_CASE("A shared EncodedFrame queued on two buffers is sent correctly on both",
          "[OutboundBuffer]") {
    SocketPair pair_a(kSmallSndbuf);
    SocketPair pair_b(kSmallSndbuf);
    OutboundBuffer buffer_a;
    OutboundBuffer buffer_b;

    const EncodedFrame lead_a = encodeFrame(std::string(3000, 'a'));
    const EncodedFrame shared = encodeFrame(std::string(100 * 1024, 's'));
    const std::string shared_copy = *shared;

    // Different leads, so the two buffers are at different offsets of the
    // shared frame when they hit EAGAIN.
    REQUIRE(buffer_a.enqueue(lead_a) == EnqueueResult::Queued);
    REQUIRE(buffer_a.enqueue(shared) == EnqueueResult::Queued);
    REQUIRE(buffer_b.enqueue(shared) == EnqueueResult::Queued);
    REQUIRE(shared.use_count() == 3);

    REQUIRE(buffer_a.flush(pair_a.writer()) == FlushResult::Pending);
    REQUIRE(buffer_b.flush(pair_b.writer()) == FlushResult::Pending);
    // Both pairs took the same number of bytes, so A is exactly its lead
    // behind B.
    REQUIRE(buffer_a.queuedBytes() - buffer_b.queuedBytes() == lead_a->size());

    std::string received_a = pair_a.drain();
    std::string received_b = pair_b.drain();
    // Interleave the two so neither finishing early affects the other.
    for (int i = 0; i < 10000 && !(buffer_a.empty() && buffer_b.empty()); ++i) {
        REQUIRE(buffer_a.flush(pair_a.writer()) != FlushResult::Error);
        received_a += pair_a.drain();
        REQUIRE(buffer_b.flush(pair_b.writer()) != FlushResult::Error);
        received_b += pair_b.drain();
    }

    REQUIRE(buffer_a.empty());
    REQUIRE(buffer_b.empty());
    REQUIRE(received_a == *lead_a + shared_copy);
    REQUIRE(received_b == shared_copy);
    REQUIRE(*shared == shared_copy);
    REQUIRE(shared.use_count() == 1);
}

// ----------------------------------------------------------------------------
// Errors
// ----------------------------------------------------------------------------

TEST_CASE("flush to a closed peer returns Error with errno set, without SIGPIPE",
          "[OutboundBuffer]") {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer;
    const EncodedFrame frame = encodeFrame(std::string(64, 'x'));
    REQUIRE(buffer.enqueue(frame) == EnqueueResult::Queued);

    // Default disposition terminates the process: if flush() let SIGPIPE
    // through, this test run would die here instead of failing.
    const auto previous = std::signal(SIGPIPE, SIG_DFL);
    pair.closeReader();
    errno = 0;
    const FlushResult result = buffer.flush(pair.writer());
    const int saved_errno = errno;
    std::signal(SIGPIPE, previous);

    REQUIRE(result == FlushResult::Error);
    REQUIRE(saved_errno == EPIPE);
    REQUIRE(buffer.queuedBytes() == frame->size()); // nothing dropped
}

TEST_CASE("flush to a reset TCP peer returns Error, without SIGPIPE", "[OutboundBuffer]") {
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(listen_fd, 1) == 0);
    socklen_t addr_len = sizeof(addr);
    REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);

    const int peer_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(::connect(peer_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    const int server_fd = ::accept(listen_fd, nullptr, nullptr);
    ::close(listen_fd);
    REQUIRE(server_fd >= 0);

    // SO_LINGER with a zero timeout: close() sends RST instead of FIN.
    const linger abortive{1, 0};
    ::setsockopt(peer_fd, SOL_SOCKET, SO_LINGER, &abortive, sizeof(abortive));

    const auto previous = std::signal(SIGPIPE, SIG_DFL);
    ::close(peer_fd);

    OutboundBuffer buffer;
    FlushResult result = FlushResult::Drained;
    int saved_errno = 0;
    // The RST is normally processed before the first write; retry briefly in
    // case it is not, since a write before it lands still succeeds.
    for (int attempt = 0; attempt < 50 && result != FlushResult::Error; ++attempt) {
        (void)buffer.enqueue(encodeFrame(std::string(64, 'r')));
        errno = 0;
        result = buffer.flush(server_fd);
        saved_errno = errno;
        if (result != FlushResult::Error) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    std::signal(SIGPIPE, previous);
    ::close(server_fd);

    REQUIRE(result == FlushResult::Error);
    REQUIRE((saved_errno == ECONNRESET || saved_errno == EPIPE));
}

// ----------------------------------------------------------------------------
// lastProgress()
// ----------------------------------------------------------------------------

TEST_CASE("clear drops everything queued, a partly sent frame included", "[OutboundBuffer]") {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer(1024 * 1024);
    REQUIRE(buffer.enqueue(encodeFrame(std::string(512 * 1024, 'a'))) == EnqueueResult::Queued);
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    REQUIRE(buffer.frontOffset() > 0);

    buffer.clear();
    CHECK(buffer.empty());
    CHECK(buffer.queuedBytes() == 0);
    CHECK(buffer.frontOffset() == 0);
    CHECK(buffer.flush(pair.writer()) == FlushResult::Drained);

    // The whole cap is available again, and accounted for from zero.
    const EncodedFrame full = encodeFrame(std::string(1024 * 1024 - 4, 'b'));
    CHECK(buffer.enqueue(full) == EnqueueResult::Queued);
    CHECK(buffer.queuedBytes() == full->size());
}

TEST_CASE("lastProgress advances only when flush writes bytes", "[OutboundBuffer]") {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer;
    const auto pause = [] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); };

    const Clock::time_point created = buffer.lastProgress();
    pause();

    // Flushing an empty buffer is not progress.
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Drained);
    REQUIRE(buffer.lastProgress() == created);

    // Fill the socket behind the buffer's back so the next flush writes zero
    // bytes.
    const std::string filler(4096, 'f');
    while (::send(pair.writer(), filler.data(), filler.size(), MSG_DONTWAIT) > 0) {
    }

    // Enqueueing is not progress.
    const EncodedFrame frame = encodeFrame(std::string(512, 'x'));
    REQUIRE(buffer.enqueue(frame) == EnqueueResult::Queued);
    REQUIRE(buffer.lastProgress() == created);

    // EAGAIN with nothing written is not progress.
    pause();
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    REQUIRE(buffer.queuedBytes() == frame->size());
    REQUIRE(buffer.lastProgress() == created);

    // Once the reader makes room, a flush that writes bytes is.
    (void)pair.drain();
    pause();
    const Clock::time_point before_write = Clock::now();
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Drained);
    const Clock::time_point progressed = buffer.lastProgress();
    REQUIRE(progressed >= before_write);
    REQUIRE(progressed > created);

    // An Error with nothing written is not progress either.
    REQUIRE(buffer.enqueue(frame) == EnqueueResult::Queued);
    pause();
    const auto previous = std::signal(SIGPIPE, SIG_DFL);
    pair.closeReader();
    const FlushResult result = buffer.flush(pair.writer());
    std::signal(SIGPIPE, previous);
    REQUIRE(result == FlushResult::Error);
    REQUIRE(buffer.lastProgress() == progressed);
}

// §3.4: the server gives a connection up when stalled() is true. All times
// below are derived from Clock::now() readings, so no assertion depends on
// how long anything took.
TEST_CASE("stalled counts from the start of the backlog, not from an earlier idle period",
          "[OutboundBuffer]") {
    SocketPair pair(kSmallSndbuf);
    OutboundBuffer buffer;
    const auto timeout = std::chrono::seconds(30);

    // Nothing queued is never stalled, however long ago the last write was.
    REQUIRE_FALSE(buffer.stalled(Clock::now() + std::chrono::hours(1), timeout));

    // The socket is full, and the buffer has been idle since construction.
    const std::string filler(4096, 'f');
    while (::send(pair.writer(), filler.data(), filler.size(), MSG_DONTWAIT) > 0) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    const Clock::time_point before_enqueue = Clock::now();
    REQUIRE(buffer.enqueue(encodeFrame("first")) == EnqueueResult::Queued);
    const Clock::time_point after_enqueue = Clock::now();
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    REQUIRE(buffer.lastProgress() < before_enqueue); // zero bytes written

    // lastProgress() alone is past the timeout here; the backlog is not.
    const Clock::time_point idle_deadline = buffer.lastProgress() + timeout;
    REQUIRE(idle_deadline < before_enqueue + timeout);
    REQUIRE_FALSE(buffer.stalled(idle_deadline, timeout));
    REQUIRE(buffer.stalled(after_enqueue + timeout, timeout));

    // More frames on top of a backlog do not restart the clock.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(buffer.enqueue(encodeFrame("second")) == EnqueueResult::Queued);
    REQUIRE(buffer.stalled(after_enqueue + timeout, timeout));

    // Progress does, even if it leaves a backlog.
    const EncodedFrame big = encodeFrame(std::string(256 * 1024, 'b'));
    REQUIRE(buffer.enqueue(big) == EnqueueResult::Queued);
    (void)pair.drain();
    REQUIRE(buffer.flush(pair.writer()) == FlushResult::Pending);
    REQUIRE(buffer.lastProgress() > after_enqueue);
    REQUIRE_FALSE(buffer.stalled(after_enqueue + timeout, timeout));
    REQUIRE(buffer.stalled(buffer.lastProgress() + timeout, timeout));
}
