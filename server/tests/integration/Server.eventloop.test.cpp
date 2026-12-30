#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace loop_test_support;
using namespace std::chrono_literals;
using server_test_support::make_session_token;

// docs/architecture/event-loop-design.md §7.2, tests 5 to 7, plus the parts
// of the loop's contract those do not reach: epoll deregistration, shutdown,
// and a stress run over all of it.

namespace {

// How many fds the server's epoll instance watches, from the kernel's own
// list (one "tfd:" line each in /proc/self/fdinfo). -1 if there is no epoll
// instance, or more than one, in this process.
int epollRegistrationCount() {
    int epoll_fd = -1;
    for (const int fd : openFds()) {
        char target[64] = {};
        const std::string link = "/proc/self/fd/" + std::to_string(fd);
        if (::readlink(link.c_str(), target, sizeof(target) - 1) > 0 &&
            std::strcmp(target, "anon_inode:[eventpoll]") == 0) {
            if (epoll_fd != -1) {
                return -1;
            }
            epoll_fd = fd;
        }
    }
    if (epoll_fd == -1) {
        return -1;
    }

    std::ifstream info("/proc/self/fdinfo/" + std::to_string(epoll_fd));
    int count = 0;
    for (std::string line; std::getline(info, line);) {
        count += line.rfind("tfd:", 0) == 0 ? 1 : 0;
    }
    return count;
}

} // namespace

TEST_CASE("Server answers sequential requests without a per-tick delay", "[EventLoop]") {
    Server server(0);
    RunningServer running(server);
    Client client(server.bound_port());

    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 50; ++i) {
        REQUIRE(client.helloRoundTrip());
    }
    // One 100 ms tick per round trip used to make this 5 s.
    CHECK(std::chrono::steady_clock::now() - started < 1s);
}

TEST_CASE("Server accepts a burst of connections at once", "[EventLoop]") {
    Server server(0);
    RunningServer running(server);

    const auto started = std::chrono::steady_clock::now();
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < 200; ++i) {
        clients.push_back(std::make_unique<Client>(server.bound_port()));
        REQUIRE(clients.back()->connected());
    }
    for (const auto& client : clients) {
        client->send(kHello);
    }
    for (const auto& client : clients) {
        REQUIRE(client->recv()["type"] == "WELCOME");
    }
    // One accept per 100 ms tick used to make this 20 s.
    CHECK(std::chrono::steady_clock::now() - started < 2s);
}

TEST_CASE("Server closes an identified client that sends a bad frame like any other disconnect",
          "[EventLoop]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port());
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));

    SECTION("zero length") {
        alice.sendBytes(std::string(4, '\0'));
    }
    SECTION("over 1 MiB") {
        alice.sendBytes(std::string("\x00\x10\x00\x01", 4));
    }

    CHECK(alice.drainUntilClosed());
    CHECK(bob.waitForPresence("u_alice", "offline"));
    CHECK(bob.helloRoundTrip());
    CHECK_FALSE(running.startThrew());
}

// close() alone deregisters an fd only if nothing else refers to the same
// socket. With a duplicate open, as here, a missing EPOLL_CTL_DEL would leave
// epoll reporting the dead connection on every wait, forever.
TEST_CASE("Server removes a closed connection from epoll even if its socket was duplicated",
          "[EventLoop]") {
    Server server(0);
    RunningServer running(server);
    const int idle = epollRegistrationCount();
    REQUIRE(idle == 2); // the listener and the wake fd

    Client client(server.bound_port());
    REQUIRE(client.helloRoundTrip());
    REQUIRE(epollRegistrationCount() == idle + 1);

    const int server_fd = serverSideFd(client);
    REQUIRE(server_fd >= 0);
    const int duplicate = ::dup(server_fd);
    REQUIRE(duplicate >= 0);
    // The server reads this frame, sent after the dup(), before it can see the
    // close below, so its own close() of server_fd is ordered after the dup().
    REQUIRE(client.helloRoundTrip());

    client.close();
    const bool deregistered = waitFor([&] { return epollRegistrationCount() == idle; });
    ::close(duplicate);
    CHECK(deregistered);

    Client next(server.bound_port());
    CHECK(next.helloRoundTrip());
}

TEST_CASE("Server closes every connection on stop, without announcing them offline",
          "[EventLoop]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    RunningServer running(server);

    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));
    Client alice(server.bound_port());
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));
    REQUIRE(bob.waitForPresence("u_alice", "online"));

    running.stopAndJoin(); // the Server object itself stays alive

    // EOF is the very next thing either of them reads.
    char byte = 0;
    CHECK(::recv(alice.fd(), &byte, 1, 0) == 0);
    CHECK(::recv(bob.fd(), &byte, 1, 0) == 0);
}

// Clients that come and go, read slowly or not at all, reset, and send bad
// frames, all at once and against small buffers and a low cap. Whatever a
// client receives must be whole, valid frames up to the point where it is
// disconnected, and an observer must see every user who came online go
// offline again, once.
TEST_CASE("Server keeps every stream aligned and presence balanced under churn",
          "[EventLoop][stress]") {
    constexpr int kThreads = 12;
    constexpr int kCyclesPerThread = 15;

    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setInternalApiClient(std::make_unique<PagedHistoryApi>());
    server.setSocketSendBufferForTesting(8 * 1024);
    server.setOutboundLimitsForTesting(256 * 1024, 1h);
    RunningServer running(server);

    Client observer(server.bound_port());
    REQUIRE(observer.identify(make_session_token(keys.key, "u_observer", "observer")));

    std::map<std::string, int> online;
    std::map<std::string, int> offline;
    bool observer_ok = true;
    std::thread observing([&] {
        while (true) {
            const nlohmann::json message = observer.recv();
            if (message.is_null()) {
                observer_ok = false; // disconnected, or 2 s of silence
                return;
            }
            if (message["type"] == "PRESENCE_UPDATE") {
                ++(message["status"] == "online" ? online : offline)[message["user_id"]];
            } else if (message["type"] == "WELCOME") {
                return; // the answer to the HELLO sent once the churn is over
            }
        }
    });

    std::atomic<int> malformed{0};
    std::atomic<int> failed_identifies{0};
    std::atomic<int> history_pages{0};
    // Reads up to `frames` frames; a disconnect ends it, a bad frame counts.
    const auto readSome = [&](Client& client, int frames) {
        for (int i = 0; i < frames; ++i) {
            const std::string frame = server_test_support::recv_frame_raw(client.fd());
            if (frame.empty()) {
                return;
            }
            const nlohmann::json message = Client::parse(frame);
            if (message.is_null() || !message.contains("type")) {
                ++malformed;
                return;
            }
            history_pages += message["type"] == "MESSAGE_HISTORY" ? 1 : 0;
        }
    };

    std::vector<std::vector<std::string>> tokens(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        for (int c = 0; c < kCyclesPerThread; ++c) {
            const std::string user = "u_" + std::to_string(t) + "_" + std::to_string(c);
            tokens[t].push_back(make_session_token(keys.key, user, user));
        }
    }

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 random(static_cast<unsigned>(t));
            for (const std::string& token : tokens[t]) {
                Client client(server.bound_port(), random() % 2 == 0 ? 4096 : 0);
                if (!client.identify(token)) {
                    ++failed_identifies;
                    continue;
                }
                const int requests = static_cast<int>(random() % 8);
                for (int i = 0; i < requests; ++i) {
                    client.send(fetchHistory(1000 * (i + 1)));
                    client.send(R"({"type":"CHAT_MESSAGE","content":"churn"})");
                }
                switch (random() % 4) {
                case 0: // reads its replies, then leaves
                    readSome(client, 2 * requests);
                    break;
                case 1: // reads a reply, if it asked for any, then resets
                    readSome(client, std::min(requests, 1));
                    client.reset();
                    break;
                case 2: // breaks the protocol without reading
                    client.sendBytes(std::string(4, '\0'));
                    readSome(client, 1000);
                    break;
                default: // does not read, then leaves
                    std::this_thread::sleep_for(std::chrono::milliseconds(random() % 20));
                    break;
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    // Only the listener, the wake fd and the observer are left.
    const bool all_closed = waitFor([] { return epollRegistrationCount() == 3; });
    observer.send(kHello);
    observing.join();

    CHECK(all_closed);
    CHECK(observer_ok);
    CHECK(malformed == 0);
    CHECK(failed_identifies == 0);
    CHECK(history_pages > 0);
    CHECK(server.outboundArmCountForTesting() > 0);

    online.erase("u_observer");
    CHECK(online.size() == kThreads * kCyclesPerThread);
    CHECK(online == offline);
    for (const auto& [user, count] : online) {
        INFO(user);
        CHECK(count == 1);
    }

    Client after(server.bound_port());
    CHECK(after.helloRoundTrip());
    CHECK_FALSE(running.startThrew());
}
