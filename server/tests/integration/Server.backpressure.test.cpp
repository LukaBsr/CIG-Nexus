#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace loop_test_support;
using namespace std::chrono_literals;
using server_test_support::make_session_token;

// docs/architecture/event-loop-design.md §7.2, tests 1 to 3: a client that
// does not read. Small socket buffers on both sides make the server's writes
// hit EAGAIN after a few KiB; outboundArmCountForTesting() proves they did.

namespace {

constexpr int kSmallBuffer = 4096;
constexpr auto kNoStall = 1h;

// 500 characters that serialize to 3000 bytes (\u0001 each): the largest
// CHAT_MESSAGE a client can cause, since the rate limit is 20 per 10 s.
std::string bulkyChat() {
    std::string content;
    for (int i = 0; i < 500; ++i) {
        content += "\\u0001";
    }
    return R"({"type":"CHAT_MESSAGE","content":")" + content + R"("})";
}

} // namespace

TEST_CASE("Server loses and misaligns nothing when a client's socket is full", "[Backpressure]") {
    constexpr int kRequests = 20; // about 1.3 MB of replies, under the 4 MiB cap
    constexpr int kPageSize = 100;

    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setInternalApiClient(std::make_unique<PagedHistoryApi>(kPageSize));
    server.setSocketSendBufferForTesting(kSmallBuffer);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port(), kSmallBuffer);
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));

    const auto beforeSeq = [](int request) { return 1000 * (request + 1); };
    for (int i = 0; i < kRequests; ++i) {
        alice.send(fetchHistory(beforeSeq(i)));
    }
    REQUIRE(waitFor([&] { return server.outboundArmCountForTesting() > 0; }));

    // The loop is not blocked by alice's backlog.
    bob.send(R"({"type":"CHAT_MESSAGE","content":"meanwhile"})");
    REQUIRE(bob.recvType("CHAT_MESSAGE")["content"] == "meanwhile");

    int replies = 0;
    int chats = 0;
    while (replies < kRequests || chats < 1) {
        INFO("after " << replies << " replies and " << chats << " chats");
        const nlohmann::json message = alice.recv();
        REQUIRE(!message.is_null());
        if (message["type"] == "CHAT_MESSAGE") {
            ++chats;
            continue;
        }
        REQUIRE(message["type"] == "MESSAGE_HISTORY");
        REQUIRE(message["messages"].size() == kPageSize);
        for (int i = 0; i < kPageSize; ++i) {
            REQUIRE(message["messages"][i]["message_id"] == beforeSeq(replies) - kPageSize + i);
            REQUIRE(message["messages"][i]["content"].get_ref<const std::string&>().size() == 500);
        }
        ++replies;
    }

    // Nothing is left over, and the stream is still aligned.
    alice.send(kHello);
    CHECK(alice.recv()["type"] == "WELCOME");
}

TEST_CASE("Server disconnects a client over the outbound cap, and only that client",
          "[Backpressure]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setSocketSendBufferForTesting(kSmallBuffer);
    server.setOutboundLimitsForTesting(16 * 1024, kNoStall);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port(), kSmallBuffer);
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));

    // alice stops reading. Each of bob's messages reaches her as 3 KB.
    bool alice_offline = false;
    int echoes = 0;
    const std::string chat = bulkyChat();
    for (int i = 0; i < 20; ++i) {
        bob.send(chat);
        while (true) {
            const nlohmann::json message = bob.recv();
            REQUIRE(!message.is_null());
            if (message["type"] == "CHAT_MESSAGE") {
                ++echoes;
                break;
            }
            alice_offline = alice_offline ||
                            (message["type"] == "PRESENCE_UPDATE" &&
                             message["user_id"] == "u_alice" && message["status"] == "offline");
        }
    }
    CHECK(echoes == 20); // bob got all of his own
    CHECK((alice_offline || bob.waitForPresence("u_alice", "offline")));
    CHECK(server.outboundArmCountForTesting() > 0);

    CHECK(alice.drainUntilClosed());
    CHECK(bob.helloRoundTrip());
    CHECK_FALSE(running.startThrew());
}

// Flushing is coalesced to the end of an iteration, so everything one read's
// worth of requests produces is queued first. That alone must not count
// against a client that reads as fast as it is sent to.
TEST_CASE("Server does not disconnect a reading client whose pipelined replies exceed the cap",
          "[Backpressure]") {
    constexpr int kRequests = 120; // about 8 MB of replies against a 4 MiB cap

    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setInternalApiClient(std::make_unique<PagedHistoryApi>());
    RunningServer running(server);

    Client alice(server.bound_port());
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));

    std::string requests;
    for (int i = 0; i < kRequests; ++i) {
        requests += *encodeFrame(fetchHistory(1000 * (i + 1)));
    }
    alice.sendBytes(requests); // one send(), well under the 64 KiB read budget
    for (int i = 0; i < kRequests; ++i) {
        INFO("reply " << i);
        const std::string frame = server_test_support::recv_frame_raw(alice.fd());
        REQUIRE(!frame.empty());
    }
    CHECK(alice.helloRoundTrip());
}

TEST_CASE("Server disconnects a client that makes no progress for the stall timeout",
          "[Backpressure]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setInternalApiClient(std::make_unique<PagedHistoryApi>());
    server.setSocketSendBufferForTesting(kSmallBuffer);
    server.setOutboundLimitsForTesting(OutboundBuffer::kMaxOutboundBytes, 200ms);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port(), kSmallBuffer);
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));
    REQUIRE(bob.waitForPresence("u_alice", "online"));

    // Far more than both socket buffers hold, far less than the cap.
    for (int i = 0; i < 3; ++i) {
        alice.send(fetchHistory(1000));
    }

    // The 200 ms timeout is checked once a second.
    server_test_support::set_recv_timeout(bob.fd(), 5, 0);
    CHECK(bob.waitForPresence("u_alice", "offline"));
    CHECK(server.outboundArmCountForTesting() > 0);
    CHECK(alice.drainUntilClosed());
    CHECK(bob.helloRoundTrip());
}

// The stall time counts from the start of the backlog. Here alice's last
// write is already older than the timeout when a single frame gets stuck; the
// first check, one second later, must leave her alone.
TEST_CASE("Server does not treat one stuck frame after a long idle period as a stall",
          "[Backpressure]") {
    constexpr auto kStall = 2000ms;

    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setSocketSendBufferForTesting(kSmallBuffer);
    server.setOutboundLimitsForTesting(OutboundBuffer::kMaxOutboundBytes, kStall);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port(), kSmallBuffer);
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));

    // Fill alice's connection from the server's own descriptor, behind the
    // server's back, so its next write to her sends zero bytes and its
    // record of the last progress stays where it is now.
    const int server_fd = serverSideFd(alice);
    REQUIRE(server_fd >= 0);
    const std::string filler(512, 'f');
    std::size_t filled = 0;
    const auto fillSocket = [&] {
        for (int full_in_a_row = 0; full_in_a_row < 10;) {
            const ssize_t n =
                ::send(server_fd, filler.data(), filler.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n > 0) {
                filled += static_cast<std::size_t>(n);
                full_in_a_row = 0;
            } else {
                ++full_in_a_row;
                std::this_thread::sleep_for(10ms);
            }
        }
    };
    fillSocket();
    std::this_thread::sleep_for(kStall + 100ms);
    // Again: the kernel may have moved some of it to alice's side meanwhile.
    fillSocket();

    REQUIRE(server.outboundArmCountForTesting() == 0);
    bob.send(R"({"type":"CHAT_MESSAGE","content":"after the idle period"})");
    REQUIRE(!bob.recvType("CHAT_MESSAGE").is_null());
    REQUIRE(waitFor([&] { return server.outboundArmCountForTesting() == 1; }));

    // Past the check at one second, well before the two-second timeout.
    std::this_thread::sleep_for(1300ms);

    std::string discarded(filled, '\0');
    std::size_t got = 0;
    while (got < filled) {
        const ssize_t n = ::recv(alice.fd(), discarded.data() + got, filled - got, 0);
        REQUIRE(n > 0);
        got += static_cast<std::size_t>(n);
    }
    REQUIRE(discarded == std::string(filled, 'f'));
    const nlohmann::json chat = alice.recv();
    REQUIRE(!chat.is_null());
    CHECK(chat["content"] == "after the idle period");
    CHECK(alice.helloRoundTrip());
}
