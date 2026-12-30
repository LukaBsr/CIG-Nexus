#include <catch2/catch_test_macros.hpp>

#include "Server.hpp"

#include "../auth/TestJwtHelper.hpp"
#include "../http/FakeInternalApiClient.hpp"
#include "ServerTestSupport.hpp"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace server_test_support;

// ----------------------------------------------------------------------------
// #147: a block or friendship that changes while a connection's post-IDENTIFY
// load is in flight must survive the load's result, which was read before the
// change. Each test holds the load after it has read its (now old) data,
// makes the change, releases the load, and checks the session through what it
// controls: DM_SEND and who sees the user come online.
// ----------------------------------------------------------------------------

namespace {

// Holds every fetchSessionContext() made between hold() and release(). The
// answer is copied before waiting, like a response already read from Postgres.
class GatedInternalApiClient : public test_helpers::FakeInternalApiClient {
  public:
    std::optional<http::WireSessionContext>
    fetchSessionContext(const std::string& user_id) override {
        auto context = FakeInternalApiClient::fetchSessionContext(user_id);
        std::unique_lock<std::mutex> lock(mutex_);
        if (held_) {
            context->blocks = held_blocks_;
            context->friends = held_friends_;
            waiting_ = true;
            changed_.notify_all();
            changed_.wait(lock, [this] { return !held_; });
            waiting_ = false;
        }
        return context;
    }

    void hold(const std::vector<std::string>& blocked_ids,
              const std::vector<std::string>& friend_ids) {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& id : blocked_ids) {
            http::WireBlock block;
            block.user_id = id;
            held_blocks_.push_back(block);
        }
        for (const auto& id : friend_ids) {
            http::WireFriend entry;
            entry.user_id = id;
            held_friends_.push_back(entry);
        }
        held_ = true;
    }

    bool waitUntilHeld() {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(5), [this] { return waiting_; });
    }

    void release() {
        const std::lock_guard<std::mutex> lock(mutex_);
        held_ = false;
        changed_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool held_ = false;
    bool waiting_ = false;
    std::vector<http::WireBlock> held_blocks_;
    std::vector<http::WireFriend> held_friends_;
};

class RaceFixture {
  public:
    RaceFixture() {
        server_.configureAuth(keys_.publicKeyPem(), test_helpers::kTestIssuer);
        auto client = std::make_unique<GatedInternalApiClient>();
        client->accept_friend_request_returns.ok = true;
        api = client.get();
        server_.setInternalApiClient(std::move(client));
        thread_ = std::thread([this] { server_.start(); });
        // CHECK, not REQUIRE: throwing here would destroy a joinable thread_.
        CHECK(waitUntilStarted(server_));
    }

    // Also runs when a REQUIRE fails: a held worker would block stop().
    ~RaceFixture() {
        api->release();
        for (int fd : fds_) {
            ::close(fd);
        }
        server_.stop();
        thread_.join();
    }

    RaceFixture(const RaceFixture&) = delete;
    RaceFixture& operator=(const RaceFixture&) = delete;

    int identify(const std::string& name) {
        const int fd = tcp_connect(server_.bound_port());
        REQUIRE(fd >= 0);
        fds_.push_back(fd);
        send_framed(fd, R"({"type":"HELLO","version":"0.1","client":"web"})");
        REQUIRE(nextReply(fd)["type"] == "WELCOME");
        send_framed(fd, R"({"type":"IDENTIFY","session_token":")" +
                            make_session_token(keys_.key, "u_" + name, name) + R"("})");
        REQUIRE(nextReply(fd)["type"] == "IDENTIFIED");
        return fd;
    }

    int identifyAndLoad(const std::string& name) {
        const int fd = identify(name);
        waitUntilLoaded(fd);
        return fd;
    }

    // A connection whose load has read `blocked_ids` and `friend_ids` and has
    // not delivered them yet.
    int identifyAndHold(const std::string& name, const std::vector<std::string>& blocked_ids,
                        const std::vector<std::string>& friend_ids) {
        api->hold(blocked_ids, friend_ids);
        const int fd = identify(name);
        REQUIRE(api->waitUntilHeld());
        return fd;
    }

    void releaseAndLoad(int fd) {
        api->release();
        waitUntilLoaded(fd);
    }

    nlohmann::json request(int fd, const std::string& type, const std::string& user_id) {
        send_framed(fd, nlohmann::json{{"type", type}, {"user_id", user_id}}.dump());
        return nextReply(fd);
    }

    nlohmann::json sendDm(int fd, const std::string& user_id) {
        send_framed(
            fd,
            nlohmann::json{{"type", "DM_SEND"}, {"user_id", user_id}, {"content", "hi"}}.dump());
        return nextReply(fd);
    }

    nlohmann::json nextReply(int fd) {
        const std::string frame = recv_framed(fd);
        REQUIRE(!frame.empty());
        return nlohmann::json::parse(frame);
    }

    GatedInternalApiClient* api = nullptr; // owned by server_

  private:
    // DM_SEND answers SESSION_HYDRATING until the load has been applied. The
    // empty content is refused right after that check, so the probe has no
    // other effect.
    void waitUntilLoaded(int fd) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            send_framed(fd, R"({"type":"DM_SEND","user_id":"u_probe","content":""})");
            if (nextReply(fd)["code"] != "SESSION_HYDRATING") {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        FAIL("the session context was never applied");
    }

    test_helpers::TestRsaKeyPair keys_;
    Server server_{0};
    std::thread thread_;
    std::vector<int> fds_;
};

} // namespace

TEST_CASE("UNBLOCK_USER during the sender's own load is not undone by the older snapshot") {
    RaceFixture f;
    const int bob = f.identifyAndLoad("bob");
    const int alice = f.identifyAndHold("alice", /*blocked_ids=*/{"u_bob"}, /*friend_ids=*/{});

    REQUIRE(f.request(alice, "UNBLOCK_USER", "u_bob")["type"] == "USER_UNBLOCKED");
    f.releaseAndLoad(alice);

    // A user does not see someone who blocked them come online. The only
    // earlier frame bob can still have is his own PRESENCE_UPDATE.
    std::string online_user = "u_bob";
    while (online_user == "u_bob") {
        const std::string frame = recv_frame_raw(bob);
        REQUIRE(!frame.empty()); // alice's PRESENCE_UPDATE never came
        online_user = nlohmann::json::parse(frame).value("user_id", "");
    }
    REQUIRE(online_user == "u_alice");
}

TEST_CASE("REMOVE_FRIEND during the sender's own load is not undone by the older snapshot") {
    RaceFixture f;
    const int alice = f.identifyAndHold("alice", {}, {"u_bob"});

    REQUIRE(f.request(alice, "REMOVE_FRIEND", "u_bob")["type"] == "FRIEND_REMOVED");
    f.releaseAndLoad(alice);

    REQUIRE(f.sendDm(alice, "u_bob")["code"] == "DM_NOT_PERMITTED");
}

TEST_CASE("REMOVE_FRIEND by the other user during a load is not undone by the older snapshot") {
    RaceFixture f;
    const int bob = f.identifyAndLoad("bob");
    const int alice = f.identifyAndHold("alice", {}, {"u_bob"});

    REQUIRE(f.request(bob, "REMOVE_FRIEND", "u_alice")["type"] == "FRIEND_REMOVED");
    REQUIRE(f.nextReply(alice)["type"] == "FRIEND_REMOVED");
    f.releaseAndLoad(alice);

    REQUIRE(f.sendDm(alice, "u_bob")["code"] == "DM_NOT_PERMITTED");
}

TEST_CASE("REMOVE_FRIEND from another tab during a load is not undone by the older snapshot") {
    RaceFixture f;
    const int first_tab = f.identifyAndLoad("alice");
    const int second_tab = f.identifyAndHold("alice", {}, {"u_bob"});

    REQUIRE(f.request(first_tab, "REMOVE_FRIEND", "u_bob")["type"] == "FRIEND_REMOVED");
    f.releaseAndLoad(second_tab);

    REQUIRE(f.sendDm(second_tab, "u_bob")["code"] == "DM_NOT_PERMITTED");
}

TEST_CASE("BLOCK_USER during a load is kept when the older snapshot does not have it") {
    RaceFixture f;
    const int alice = f.identifyAndHold("alice", {}, {"u_bob"});

    REQUIRE(f.request(alice, "BLOCK_USER", "u_bob")["type"] == "USER_BLOCKED");
    f.releaseAndLoad(alice);

    REQUIRE(f.sendDm(alice, "u_bob")["code"] == "DM_NOT_PERMITTED");
}

// Blocking also ends the friendship, and unblocking does not restore it
// (shared/protocol/README.md, BLOCK_USER and UNBLOCK_USER).
TEST_CASE("A friendship ended by BLOCK_USER during a load does not come back with the snapshot") {
    RaceFixture f;
    const int alice = f.identifyAndHold("alice", {}, {"u_bob"});

    REQUIRE(f.request(alice, "BLOCK_USER", "u_bob")["type"] == "USER_BLOCKED");
    REQUIRE(f.request(alice, "UNBLOCK_USER", "u_bob")["type"] == "USER_UNBLOCKED");
    f.releaseAndLoad(alice);

    REQUIRE(f.sendDm(alice, "u_bob")["code"] == "DM_NOT_PERMITTED");
}

TEST_CASE("A friendship accepted during a load is kept when the older snapshot does not have it") {
    RaceFixture f;
    const int alice = f.identifyAndHold("alice", {}, {});

    REQUIRE(f.request(alice, "ACCEPT_FRIEND_REQUEST", "u_bob")["type"] == "FRIEND_ADDED");
    f.releaseAndLoad(alice);

    REQUIRE(f.sendDm(alice, "u_bob")["type"] == "DM_MESSAGE");
}
