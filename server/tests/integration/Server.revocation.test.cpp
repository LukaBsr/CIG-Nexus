#include <catch2/catch_test_macros.hpp>

#include "Server.hpp"

#include "../auth/TestJwtHelper.hpp"
#include "../http/FakeInternalApiClient.hpp"
#include "ServerTestSupport.hpp"

#include <cerrno>
#include <chrono>
#include <nlohmann/json.hpp>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace server_test_support;

namespace {

// Outcome of draining a socket until the peer closes it or the receive
// timeout fires. `closed` is true only when recv() returned 0 (orderly
// close by the server), never on a timeout or an error.
struct DrainResult {
    bool closed = false;
    int last_errno = 0;
    std::chrono::milliseconds elapsed{0};
};

DrainResult drain_until_closed(int fd) {
    const auto started = std::chrono::steady_clock::now();
    DrainResult result;
    char buf[4096];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            continue; // any frame queued before the close is irrelevant here
        }
        if (n == 0) {
            result.closed = true;
        } else {
            result.last_errno = errno;
        }
        break;
    }
    result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    return result;
}

} // namespace

// ----------------------------------------------------------------------------
// design doc §9: the periodic revocation poll also sweeps connections that
// are already identified (Server::disconnectRevokedSessions()), so a
// session revoked while it is connected is closed within one poll
// interval, not only refused at its next IDENTIFY. The close must go
// through closeConnection(), hence removeSessionTrackingPresence(): bob
// seeing alice's offline PRESENCE_UPDATE proves that, and bob's HELLO
// round trip afterwards proves the sweep closed alice alone. The sweep
// runs from a repeating timer of the event loop, after the socket events of
// an iteration (Server::runPostIoPhase()).
// ----------------------------------------------------------------------------

TEST_CASE("Server's revocation sweep closes a live revoked session and only that session") {
    test_helpers::TestRsaKeyPair keys;
    auto api = std::make_unique<test_helpers::FakeInternalApiClient>();
    test_helpers::FakeInternalApiClient* api_ptr = api.get();

    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setInternalApiClient(std::move(api));
    server.setRevocationPollIntervalForTesting(std::chrono::milliseconds(50));

    std::thread t([&server] { server.start(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Each IDENTIFY is followed by the user's own online PRESENCE_UPDATE,
    // which the server only broadcasts once the post-IDENTIFY hydration
    // succeeded (session_context_ready), so presence counts are real.
    auto identify_raw = [&](int fd, const std::string& user_id, const std::string& username) {
        send_framed(fd, R"({"type":"HELLO","version":"0.1","client":"web"})");
        REQUIRE(!recv_frame_raw(fd).empty()); // WELCOME
        send_framed(fd, R"({"type":"IDENTIFY","session_token":")" +
                            make_session_token(keys.key, user_id, username) + R"("})");
        auto identified = nlohmann::json::parse(recv_frame_raw(fd));
        REQUIRE(identified["type"] == "IDENTIFIED");
        auto own_online = nlohmann::json::parse(recv_frame_raw(fd));
        REQUIRE(own_online["type"] == "PRESENCE_UPDATE");
        REQUIRE(own_online["user_id"] == user_id);
        REQUIRE(own_online["status"] == "online");
    };

    int fd_bob = tcp_connect(server.bound_port());
    REQUIRE(fd_bob >= 0);
    identify_raw(fd_bob, "u_bob", "bob");

    int fd_alice = tcp_connect(server.bound_port());
    REQUIRE(fd_alice >= 0);
    identify_raw(fd_alice, "u_alice", "alice");

    auto alice_online = nlohmann::json::parse(recv_frame_raw(fd_bob));
    REQUIRE(alice_online["type"] == "PRESENCE_UPDATE");
    REQUIRE(alice_online["user_id"] == "u_alice");
    REQUIRE(alice_online["status"] == "online");

    // Several poll intervals have passed while both identified, with an
    // empty revoked list: neither socket may have been closed by then.
    // Revoke alice's app session (make_session_token's sid is
    // "<user_id>-sid") while both are connected.
    api_ptr->setRevokedSessionIds({"u_alice-sid"});

    // Bounded wait: 2 s receive timeout, against a 50 ms poll timer that
    // ends the loop's wait when it is due. A timeout leaves closed == false.
    set_recv_timeout(fd_alice, 2, 0);
    const DrainResult alice = drain_until_closed(fd_alice);
    INFO("alice drain: errno=" << alice.last_errno << " after " << alice.elapsed.count() << " ms");
    REQUIRE(alice.closed);

    set_recv_timeout(fd_bob, 2, 0);
    const std::string offline_frame = recv_frame_raw(fd_bob);
    REQUIRE(!offline_frame.empty());
    auto alice_offline = nlohmann::json::parse(offline_frame);
    REQUIRE(alice_offline["type"] == "PRESENCE_UPDATE");
    REQUIRE(alice_offline["user_id"] == "u_alice");
    REQUIRE(alice_offline["status"] == "offline");

    // bob survives later sweeps: wait a few more intervals, then round-trip.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    send_framed(fd_bob, R"({"type":"HELLO","version":"0.1","client":"web"})");
    const std::string welcome_frame = recv_framed(fd_bob);
    REQUIRE(!welcome_frame.empty());
    auto welcome = nlohmann::json::parse(welcome_frame);
    REQUIRE(welcome["type"] == "WELCOME");

    ::close(fd_alice);
    ::close(fd_bob);
    server.stop();
    t.join();
}
