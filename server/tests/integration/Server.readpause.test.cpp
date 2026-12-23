#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <thread>
#include <utility>

using namespace loop_test_support;
using namespace std::chrono_literals;
using server_test_support::make_session_token;

// docs/architecture/event-loop-design.md §3.3 and §7.2, test 4: a client that
// sends requests without reading the replies is no longer read from once
// 1 MiB is waiting for it, until 256 KiB is left.

namespace {

constexpr int kSmallBuffer = 4096;
constexpr auto kNoStall = 1h;

// PagedHistoryApi that also counts the requests that reached it, which is how
// a test sees how far the server got through a client's requests.
class CountingHistoryApi : public PagedHistoryApi {
  public:
    using PagedHistoryApi::PagedHistoryApi;

    std::optional<http::HistoryPage> fetchMessages(const std::optional<std::string>& guild_id,
                                                   const std::optional<std::string>& channel_id,
                                                   const std::string& user_id,
                                                   std::optional<int> before_seq,
                                                   int limit) override {
        ++requests_;
        return PagedHistoryApi::fetchMessages(guild_id, channel_id, user_id, before_seq, limit);
    }

    int requests() const { return requests_; }

  private:
    std::atomic<int> requests_{0};
};

// bob, who reads everything, and alice, whose socket is full after a few KiB.
struct Scenario {
    explicit Scenario(int page_size = 100, std::size_t cap = OutboundBuffer::kMaxOutboundBytes,
                      std::chrono::milliseconds stall_timeout = kNoStall) {
        auto counting_api = std::make_unique<CountingHistoryApi>(page_size);
        api = counting_api.get();
        server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
        server.setInternalApiClient(std::move(counting_api));
        server.setSocketSendBufferForTesting(kSmallBuffer);
        server.setOutboundLimitsForTesting(cap, stall_timeout);
        running.emplace(server);
        bob.emplace(server.bound_port());
        REQUIRE(bob->identify(make_session_token(keys.key, "u_bob", "bob")));
        alice.emplace(server.bound_port(), kSmallBuffer);
        REQUIRE(alice->identify(make_session_token(keys.key, "u_alice", "alice")));
        REQUIRE(bob->waitForPresence("u_alice", "online"));
        alice_server_fd = serverSideFd(*alice);
        REQUIRE(alice_server_fd >= 0);
    }

    // Waits until alice is paused and nothing moves any more: her socket is
    // full and the loop only sleeps.
    bool waitUntilPausedAndQuiet() {
        if (!waitFor([&] { return server.readPauseCountForTesting() > 0; })) {
            return false;
        }
        std::uint64_t before = 0;
        return waitFor([&] {
            before = server.loopIterationCountForTesting();
            std::this_thread::sleep_for(100ms);
            return server.loopIterationCountForTesting() == before;
        });
    }

    // Iterations of the event loop during `period`.
    std::uint64_t iterationsDuring(std::chrono::milliseconds period) const {
        const std::uint64_t before = server.loopIterationCountForTesting();
        std::this_thread::sleep_for(period);
        return server.loopIterationCountForTesting() - before;
    }

    // What alice sent and the server has not read yet.
    int unreadByServer() const {
        int bytes = -1;
        ::ioctl(alice_server_fd, FIONREAD, &bytes);
        return bytes;
    }

    test_helpers::TestRsaKeyPair keys;
    Server server{0};
    CountingHistoryApi* api = nullptr; // owned by server
    std::optional<RunningServer> running;
    std::optional<Client> bob;
    std::optional<Client> alice;
    int alice_server_fd = -1;
};

int beforeSeq(int request) {
    return 1000 * (request + 1);
}

// `count` FETCH_HISTORY frames back to back. `padding` bytes of an unknown
// field make each one larger without changing its reply.
std::string pipelinedRequests(int count, std::size_t padding = 0) {
    std::string bytes;
    for (int i = 0; i < count; ++i) {
        std::string request = fetchHistory(beforeSeq(i));
        if (padding > 0) {
            request.insert(1, R"("padding":")" + std::string(padding, 'p') + R"(",)");
        }
        bytes += *encodeFrame(request);
    }
    return bytes;
}

// Reads `count` replies and checks that they are whole and that each one
// answers the next request.
void requireRepliesInOrder(Client& client, int count, int page_size = 100) {
    for (int i = 0; i < count; ++i) {
        INFO("reply " << i);
        const nlohmann::json reply = client.recvType("MESSAGE_HISTORY");
        REQUIRE(!reply.is_null());
        REQUIRE(reply["messages"].size() == static_cast<std::size_t>(page_size));
        REQUIRE(reply["messages"][0]["message_id"] == beforeSeq(i) - page_size);
    }
}

} // namespace

// §7.2, test 4.
TEST_CASE("Server slows down a client that outruns its own replies instead of disconnecting it",
          "[ReadPause]") {
    constexpr int kRequests = 120; // about 7.5 MB of replies against the 4 MiB cap
    Scenario s;

    s.alice->sendBytes(pipelinedRequests(kRequests));
    REQUIRE(s.waitUntilPausedAndQuiet());

    // The loop is not blocked by alice's backlog.
    s.bob->send(R"({"type":"CHAT_MESSAGE","content":"meanwhile"})");
    REQUIRE(!s.bob->recvType("CHAT_MESSAGE").is_null());

    requireRepliesInOrder(*s.alice, kRequests);
    CHECK(s.alice->helloRoundTrip());
}

// All requests arrive in one read, so only a check between two of them can
// stop at the watermark; and once they are read, epoll has nothing more to
// report for them, so the resume itself has to process the rest.
TEST_CASE("Server holds back requests it has already read and answers them after resuming",
          "[ReadPause]") {
    constexpr int kRequests = 60;
    Scenario s;

    s.alice->sendBytes(pipelinedRequests(kRequests));
    REQUIRE(s.waitUntilPausedAndQuiet());
    REQUIRE(s.unreadByServer() == 0);

    // A reply is a little over 60 KB: 1 MiB is reached within 18 of them,
    // plus one for what went out into the socket buffers.
    CHECK(s.api->requests() >= 10);
    CHECK(s.api->requests() <= 19);

    requireRepliesInOrder(*s.alice, kRequests);
    CHECK(s.api->requests() == kRequests);
    CHECK(s.alice->helloRoundTrip());
}

// More requests than one read takes: some wait in the server's memory, the
// rest in the kernel.
TEST_CASE("Server leaves unread requests in the socket while paused and keeps them in order",
          "[ReadPause]") {
    constexpr int kRequests = 120;
    Scenario s;

    // On a thread, since the server stops reading: this may block until the
    // replies are read below.
    std::thread sending([&] { s.alice->sendBytes(pipelinedRequests(kRequests, 1000)); });
    const bool quiet = s.waitUntilPausedAndQuiet();
    const int unread = s.unreadByServer();
    const std::uint64_t iterations = s.iterationsDuring(200ms);
    const int unread_later = s.unreadByServer();

    int replies = 0;
    while (replies < kRequests) {
        const nlohmann::json reply = s.alice->recvType("MESSAGE_HISTORY");
        if (reply.is_null() || reply["messages"][0]["message_id"] != beforeSeq(replies) - 100) {
            break;
        }
        ++replies;
    }
    if (replies < kRequests) {
        s.alice->reset(); // so that sendBytes() returns
    }
    sending.join();

    CHECK(quiet);
    CHECK(unread > 0);
    CHECK(unread_later >= unread); // the server took nothing
    CHECK(iterations <= 5);        // and did not wake up for it either
    REQUIRE(replies == kRequests);
    CHECK(s.alice->helloRoundTrip());
}

// EPOLLRDHUP is level-triggered: left in the interest set, a peer that shut
// down its side would end every epoll_wait() at once for as long as the
// server does not read.
TEST_CASE("Server does not spin on a paused client that shut down its sending side",
          "[ReadPause]") {
    Scenario s;

    s.alice->sendBytes(pipelinedRequests(60));
    REQUIRE(s.waitUntilPausedAndQuiet());
    const int answered = s.api->requests();

    REQUIRE(::shutdown(s.alice->fd(), SHUT_WR) == 0);
    CHECK(s.iterationsDuring(200ms) <= 5);
    CHECK(serverSideFd(*s.alice) == s.alice_server_fd); // still connected
    CHECK(s.api->requests() == answered);

    // The end of the stream is noticed once reading resumes.
    CHECK(s.alice->drainUntilClosed());
    CHECK(s.api->requests() == 60);
    CHECK(s.bob->waitForPresence("u_alice", "offline"));
    CHECK(s.bob->helloRoundTrip());
}

TEST_CASE("Server closes a paused client that resets the connection", "[ReadPause]") {
    Scenario s;

    s.alice->sendBytes(pipelinedRequests(60));
    REQUIRE(s.waitUntilPausedAndQuiet());

    s.alice->reset();
    CHECK(s.bob->waitForPresence("u_alice", "offline"));
    CHECK(s.bob->helloRoundTrip());
    CHECK_FALSE(s.running->startThrew());
}

TEST_CASE("Server still disconnects a paused client that reads nothing for the stall timeout",
          "[ReadPause]") {
    Scenario s(100, OutboundBuffer::kMaxOutboundBytes, 300ms);

    s.alice->sendBytes(pipelinedRequests(60));

    // The timeout is checked once a second.
    server_test_support::set_recv_timeout(s.bob->fd(), 5, 0);
    CHECK(s.bob->waitForPresence("u_alice", "offline"));
    CHECK(s.server.readPauseCountForTesting() == 1);
    CHECK(s.alice->drainUntilClosed());
    CHECK(s.bob->helloRoundTrip());
}

// The cap is what is left for messages a client did not ask for. Here it is
// just out of reach of alice's own replies (6 KB each) once she is paused.
TEST_CASE("Server still disconnects a paused client over the cap for messages it did not ask for",
          "[ReadPause]") {
    constexpr std::size_t kCap = OutboundBuffer::kPauseReadsAt + 32 * 1024;
    Scenario s(10, kCap);

    s.alice->sendBytes(pipelinedRequests(250));
    REQUIRE(s.waitUntilPausedAndQuiet());
    REQUIRE(serverSideFd(*s.alice) == s.alice_server_fd);

    // 20 broadcasts of 3 KB, all the rate limit allows.
    for (int i = 0; i < 20; ++i) {
        s.bob->send(bulkyChat());
    }
    CHECK(s.bob->waitForPresence("u_alice", "offline"));
    CHECK(s.alice->drainUntilClosed());
    CHECK(s.bob->helloRoundTrip());
}

// The flush at the cap (§3.4) used to be needed for a client's own pipelined
// replies, which the read pause now stops first. It still is for what others
// send: everything one iteration broadcasts is queued before the first write.
TEST_CASE("Server does not disconnect a reading client for one burst of broadcasts over the cap",
          "[ReadPause]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setOutboundLimitsForTesting(16 * 1024, kNoStall);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port());
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));

    std::string burst; // one send(), under the 64 KiB read budget
    for (int i = 0; i < 20; ++i) {
        burst += *encodeFrame(bulkyChat());
    }
    bob.sendBytes(burst);
    for (int i = 0; i < 20; ++i) {
        INFO("message " << i);
        REQUIRE(!alice.recvType("CHAT_MESSAGE").is_null());
        REQUIRE(!bob.recvType("CHAT_MESSAGE").is_null());
    }
    CHECK(alice.helloRoundTrip());
}
