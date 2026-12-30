#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <netinet/tcp.h>
#include <optional>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <thread>
#include <utility>
#include <vector>

using namespace loop_test_support;
using namespace std::chrono_literals;
using server_test_support::make_session_token;

// #135 and shared/protocol/README.md, Behavior Notes, "Requests sent just
// before disconnecting": the frames a client sent before the end of its
// connection are processed, not dropped with it.

namespace {

constexpr int kSmallBuffer = 4096;

// PagedHistoryApi that records the before_seq of each request it answers, so
// a test sees which requests were processed even when nobody gets the reply.
// While held, it keeps the event loop inside a request.
class RecordingHistoryApi : public PagedHistoryApi {
  public:
    using PagedHistoryApi::PagedHistoryApi;

    std::optional<http::HistoryPage> fetchMessages(const std::optional<std::string>& guild_id,
                                                   const std::optional<std::string>& channel_id,
                                                   const std::string& user_id,
                                                   std::optional<int> before_seq,
                                                   int limit) override {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            seen_.push_back(before_seq.value_or(0));
            changed_.notify_all();
            changed_.wait_for(lock, 10s, [this] { return !held_; });
        }
        return PagedHistoryApi::fetchMessages(guild_id, channel_id, user_id, before_seq, limit);
    }

    void hold() {
        const std::lock_guard<std::mutex> lock(mutex_);
        held_ = true;
    }

    void release() {
        const std::lock_guard<std::mutex> lock(mutex_);
        held_ = false;
        changed_.notify_all();
    }

    std::vector<int> seen() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return seen_;
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool held_ = false;
    std::vector<int> seen_;
};

// bob observes, alice sends her last frames.
struct Scenario {
    // small_buffers: alice's socket is full after a few KiB of replies.
    explicit Scenario(int page_size, bool small_buffers = false,
                      std::chrono::milliseconds stall_timeout = 1h) {
        auto recording_api = std::make_unique<RecordingHistoryApi>(page_size);
        api = recording_api.get();
        server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
        server.setInternalApiClient(std::move(recording_api));
        server.setOutboundLimitsForTesting(OutboundBuffer::kMaxOutboundBytes, stall_timeout);
        if (small_buffers) {
            server.setSocketSendBufferForTesting(kSmallBuffer);
        }
        running.emplace(server);
        bob.emplace(server.bound_port());
        REQUIRE(bob->identify(make_session_token(keys.key, "u_bob", "bob")));
        alice.emplace(server.bound_port(), small_buffers ? kSmallBuffer : 0);
        REQUIRE(alice->identify(make_session_token(keys.key, "u_alice", "alice")));
        REQUIRE(bob->waitForPresence("u_alice", "online"));
    }

    ~Scenario() { api->release(); }

    // Keeps the event loop inside alice's `first` request until api->release(),
    // and returns once all of `rest` is in the server's socket. Without the
    // wait, a client that leaves can discard bytes it has not sent yet.
    void holdLoopAndFillSocket(const std::string& first, const std::string& rest) {
        const int server_fd = serverSideFd(*alice);
        REQUIRE(server_fd >= 0);
        const int receive_buffer = 1024 * 1024;
        REQUIRE(::setsockopt(server_fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer,
                             sizeof(receive_buffer)) == 0);
        api->hold();
        alice->sendBytes(first);
        REQUIRE(waitFor([&] { return api->seen().size() == 1; }));
        alice->sendBytes(rest);
        REQUIRE(waitFor([&] {
            int unread = -1;
            ::ioctl(server_fd, FIONREAD, &unread);
            return unread == static_cast<int>(rest.size());
        }));
    }

    bool aliceGoesOffline() { return bob->waitForPresence("u_alice", "offline"); }

    test_helpers::TestRsaKeyPair keys;
    Server server{0};
    RecordingHistoryApi* api = nullptr; // owned by server
    std::optional<RunningServer> running;
    std::optional<Client> bob;
    std::optional<Client> alice;
};

std::string chat(const std::string& content) {
    return *encodeFrame(R"({"type":"CHAT_MESSAGE","content":")" + content + R"("})");
}

// FETCH_HISTORY frames for before_seq first, first + 1, ... `padding` bytes
// of an unknown field make each one larger without changing its reply.
std::string historyRequests(int first, int count, std::size_t padding = 0) {
    std::string bytes;
    for (int i = 0; i < count; ++i) {
        std::string request = fetchHistory(first + i);
        if (padding > 0) {
            request.insert(1, R"("padding":")" + std::string(padding, 'p') + R"(",)");
        }
        bytes += *encodeFrame(request);
    }
    return bytes;
}

std::vector<int> sequence(int first, int count) {
    std::vector<int> values;
    for (int i = 0; i < count; ++i) {
        values.push_back(first + i);
    }
    return values;
}

// The bytes and the FIN in one segment: corked, the bytes wait for more until
// the shutdown sends them. The server then cannot read one without the other.
void sendWithEndOfStream(Client& client, const std::string& bytes) {
    const int on = 1;
    REQUIRE(::setsockopt(client.fd(), IPPROTO_TCP, TCP_CORK, &on, sizeof(on)) == 0);
    client.sendBytes(bytes);
    REQUIRE(::shutdown(client.fd(), SHUT_WR) == 0);
}

} // namespace

TEST_CASE("Server delivers a message that arrives together with the end of the stream",
          "[LastFrames]") {
    Scenario s(1);

    sendWithEndOfStream(*s.alice, chat("bye"));

    const nlohmann::json received = s.bob->recvType("CHAT_MESSAGE");
    REQUIRE(!received.is_null());
    CHECK(received["content"] == "bye");
    CHECK(received["user_id"] == "u_alice");
    CHECK(s.aliceGoesOffline());

    // The final flush: alice only shut down her sending side.
    CHECK(!s.alice->recvType("CHAT_MESSAGE").is_null());
    CHECK(s.alice->drainUntilClosed());
}

TEST_CASE("Server processes every complete frame before the end of the stream, in order",
          "[LastFrames]") {
    Scenario s(1);

    const std::string cut_off = chat("never complete");
    sendWithEndOfStream(*s.alice, chat("one") + chat("two") + chat("three") +
                                      cut_off.substr(0, cut_off.size() - 1));

    for (const char* expected : {"one", "two", "three"}) {
        const nlohmann::json received = s.bob->recvType("CHAT_MESSAGE");
        REQUIRE(!received.is_null());
        CHECK(received["content"] == expected);
    }
    // The next thing bob hears about alice, with no fourth message before it.
    nlohmann::json next = s.bob->recv();
    REQUIRE(!next.is_null());
    CHECK(next["type"] == "PRESENCE_UPDATE");
    CHECK(next["status"] == "offline");
    CHECK(s.bob->helloRoundTrip());
}

// The probe of #135, for the three ways to leave.
TEST_CASE("Server loses none of 100 frames sent right before the client leaves", "[LastFrames]") {
    constexpr int kFrames = 100;
    Scenario s(1);

    s.holdLoopAndFillSocket(historyRequests(1000, 1), historyRequests(1001, kFrames - 1));
    SECTION("by shutting down its sending side") {
        REQUIRE(::shutdown(s.alice->fd(), SHUT_WR) == 0);
    }
    SECTION("by closing the connection") {
        s.alice->close();
    }
    SECTION("by resetting the connection") {
        s.alice->reset();
    }
    s.api->release();

    CHECK(s.aliceGoesOffline());
    CHECK(s.api->seen() == sequence(1000, kFrames));
    CHECK(s.bob->helloRoundTrip());
}

// More than one read takes, from a client that is already gone. The replies
// to the first read take more than one sendmsg(), so whichever comes first,
// the failed write or EPOLLHUP, the rest is still in the socket.
TEST_CASE("Server reads everything a client sent before it was gone", "[LastFrames]") {
    constexpr int kFrames = 300;
    Scenario s(1);

    const std::string rest = historyRequests(1001, kFrames - 1, 500);
    REQUIRE(rest.size() > 2 * Connection::kReadBudgetPerWakeup);
    s.holdLoopAndFillSocket(historyRequests(1000, 1), rest);
    s.alice->close();
    s.api->release();

    CHECK(s.aliceGoesOffline());
    CHECK(s.api->seen() == sequence(1000, kFrames));
    CHECK(s.bob->helloRoundTrip());
}

// The end of the stream is read before the pause starts, so the connection
// has to survive it: alice still reads.
TEST_CASE("Server processes requests held back by the read pause after the end of the stream",
          "[LastFrames]") {
    constexpr int kRequests = 60; // about 3.7 MB of replies
    Scenario s(100, true);

    sendWithEndOfStream(*s.alice, historyRequests(1000, kRequests));
    REQUIRE(waitFor([&] { return s.server.readPauseCountForTesting() > 0; }));
    CHECK(s.api->seen().size() < 20);

    // Paused, it neither closes nor spins.
    const std::uint64_t iterations = s.server.loopIterationCountForTesting();
    std::this_thread::sleep_for(200ms);
    CHECK(s.server.loopIterationCountForTesting() - iterations <= 5);
    CHECK(serverSideFd(*s.alice) >= 0);

    CHECK(s.alice->drainUntilClosed());
    CHECK(s.api->seen() == sequence(1000, kRequests));
    CHECK(s.aliceGoesOffline());
}

TEST_CASE("Server gives up on held back requests when a half-closed client reads nothing",
          "[LastFrames]") {
    Scenario s(100, true, 300ms);

    sendWithEndOfStream(*s.alice, historyRequests(1000, 60));

    // The timeout is checked once a second.
    server_test_support::set_recv_timeout(s.bob->fd(), 5, 0);
    CHECK(s.aliceGoesOffline());
    CHECK(s.api->seen().size() < 20);
    CHECK(s.bob->helloRoundTrip());
}

// Nobody will read the replies, so there is no resume to wait for: what fits
// one more watermark is processed, the rest is dropped.
TEST_CASE("Server processes a paused client's held back requests up to the watermark once it is "
          "gone",
          "[LastFrames]") {
    Scenario s(100, true);

    SECTION("all of them if they fit") {
        s.alice->sendBytes(historyRequests(1000, 25) + chat("bye"));
        REQUIRE(waitFor([&] { return s.server.readPauseCountForTesting() > 0; }));
        s.alice->reset();

        const nlohmann::json received = s.bob->recvType("CHAT_MESSAGE");
        REQUIRE(!received.is_null());
        CHECK(received["content"] == "bye");
        CHECK(s.aliceGoesOffline());
        CHECK(s.api->seen() == sequence(1000, 25));
    }
    SECTION("not the ones beyond it") {
        s.alice->sendBytes(historyRequests(1000, 60) + chat("bye"));
        REQUIRE(waitFor([&] { return s.server.readPauseCountForTesting() > 0; }));
        const std::size_t before = s.api->seen().size();
        s.alice->reset();

        CHECK(s.aliceGoesOffline());
        const std::vector<int> seen = s.api->seen();
        CHECK(seen.size() >= before + 10);
        CHECK(seen.size() <= before + 20);
        CHECK(seen == sequence(1000, static_cast<int>(seen.size())));
    }
    CHECK(s.bob->helloRoundTrip());
}
