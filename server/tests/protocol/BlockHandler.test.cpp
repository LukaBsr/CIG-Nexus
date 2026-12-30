#include <catch2/catch_test_macros.hpp>

#include "protocol/handlers/BlockHandler.hpp"
#include "session/SessionManager.hpp"
#include "util/RateLimiter.hpp"

#include "../http/FakeInternalApiClient.hpp"

#include <chrono>

namespace {

protocol::Message make_message(const std::string& type, nlohmann::json extra = {}) {
    protocol::Message message;
    message.type = type;
    extra["type"] = type;
    message.payload = extra;
    return message;
}

struct Fixture {
    session::SessionManager sessions;
    test_helpers::FakeInternalApiClient api;
    std::chrono::steady_clock::time_point now{}; // tests move it instead of sleeping
    util::RateLimiter limiter{[this] { return now; }};
    protocol::BlockHandler handler;

    Fixture() {
        handler.setSessionManager(&sessions);
        handler.setInternalApiClient(&api);
        handler.setRateLimiter(&limiter);
    }

    session::Session& identify(int fd, const std::string& username) {
        session::Session& session = sessions.createSession(fd);
        session.username = username;
        session.user_id = "u_" + std::to_string(fd);
        return session;
    }

    protocol::Message block(int fd, const std::string& user_id = "u_9") {
        return handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", user_id}}), fd);
    }

    protocol::Message unblock(int fd, const std::string& user_id = "u_9") {
        return handler.handleUnblockUser(make_message("UNBLOCK_USER", {{"user_id", user_id}}), fd);
    }
};

} // namespace

TEST_CASE("BlockHandler BLOCK_USER requires identification") {
    Fixture f;
    const auto response =
        f.handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", "u_2"}}), 1);
    REQUIRE(response.payload["code"] == "NOT_IDENTIFIED");
}

TEST_CASE("BlockHandler BLOCK_USER requires user_id") {
    Fixture f;
    f.identify(1, "alice");
    const auto response = f.handler.handleBlockUser(make_message("BLOCK_USER"), 1);
    REQUIRE(response.payload["code"] == "MALFORMED_MESSAGE");
}

TEST_CASE("BlockHandler BLOCK_USER rejects blocking self") {
    Fixture f;
    f.identify(1, "alice");
    const auto response =
        f.handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", "u_1"}}), 1);
    REQUIRE(response.payload["code"] == "PROTOCOL_VIOLATION");
}

TEST_CASE("BlockHandler BLOCK_USER success returns USER_BLOCKED to the caller only") {
    Fixture f;
    f.identify(1, "alice");
    f.identify(2, "bob");

    const auto response =
        f.handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", "u_2"}}), 1);

    REQUIRE(response.type == "USER_BLOCKED");
    REQUIRE(response.payload["user_id"] == "u_2");
    REQUIRE(response.scope == protocol::Scope::DIRECT);
}

TEST_CASE("BlockHandler BLOCK_USER success updates every connection of the caller's own account") {
    Fixture f;
    f.identify(1, "alice");
    f.identify(11, "alice-second-tab");
    f.sessions.getSession(11)->user_id = "u_1"; // same account, second connection
    f.identify(2, "bob");

    f.handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", "u_2"}}), 1);

    REQUIRE(f.sessions.getSession(1)->blocked_user_ids == std::vector<std::string>{"u_2"});
    REQUIRE(f.sessions.getSession(11)->blocked_user_ids == std::vector<std::string>{"u_2"});
}

TEST_CASE("BlockHandler BLOCK_USER ends the friendship on every connection of both users") {
    Fixture f;
    f.identify(1, "alice").friend_ids = {"u_2", "u_3"};
    f.identify(11, "alice-second-tab").friend_ids = {"u_2", "u_3"};
    f.sessions.getSession(11)->user_id = "u_1"; // same account, second connection
    f.identify(2, "bob").friend_ids = {"u_1", "u_3"};

    f.handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", "u_2"}}), 1);

    REQUIRE(f.sessions.getSession(1)->friend_ids == std::vector<std::string>{"u_3"});
    REQUIRE(f.sessions.getSession(11)->friend_ids == std::vector<std::string>{"u_3"});
    REQUIRE(f.sessions.getSession(2)->friend_ids == std::vector<std::string>{"u_3"});
}

TEST_CASE("BlockHandler BLOCK_USER maps internal API failure to USER_NOT_FOUND") {
    Fixture f;
    f.identify(1, "alice");
    f.api.fail_block_user = true;

    const auto response =
        f.handler.handleBlockUser(make_message("BLOCK_USER", {{"user_id", "u_2"}}), 1);

    REQUIRE(response.payload["code"] == "USER_NOT_FOUND");
}

TEST_CASE("BlockHandler UNBLOCK_USER success returns USER_UNBLOCKED and clears blocked_user_ids") {
    Fixture f;
    session::Session& alice = f.identify(1, "alice");
    alice.blocked_user_ids = {"u_2"};

    const auto response =
        f.handler.handleUnblockUser(make_message("UNBLOCK_USER", {{"user_id", "u_2"}}), 1);

    REQUIRE(response.type == "USER_UNBLOCKED");
    REQUIRE(response.scope == protocol::Scope::DIRECT);
    REQUIRE(f.sessions.getSession(1)->blocked_user_ids.empty());
}

TEST_CASE("BlockHandler UNBLOCK_USER maps internal API failure to USER_NOT_FOUND") {
    Fixture f;
    f.identify(1, "alice");
    f.api.fail_unblock_user = true;

    const auto response =
        f.handler.handleUnblockUser(make_message("UNBLOCK_USER", {{"user_id", "u_2"}}), 1);

    REQUIRE(response.payload["code"] == "USER_NOT_FOUND");
}

TEST_CASE("BlockHandler LIST_BLOCKS returns BLOCK_LIST") {
    Fixture f;
    f.identify(1, "alice");
    f.api.blocks_to_return = {{"u_2", "bob", "2026-01-01T00:00:00Z", "Bobby", std::nullopt}};

    const auto response = f.handler.handleListBlocks(make_message("LIST_BLOCKS"), 1);

    REQUIRE(response.type == "BLOCK_LIST");
    REQUIRE(response.payload["blocked"].size() == 1);
    REQUIRE(response.payload["blocked"][0]["user_id"] == "u_2");
    REQUIRE(response.payload["blocked"][0]["display_name"] == "Bobby");
    REQUIRE(response.payload["blocked"][0]["avatar_url"].is_null());
}

// --- Rate limiting -------------------------------------------------------

TEST_CASE("BlockHandler BLOCK_USER and UNBLOCK_USER share one per-minute rate limit bucket, "
          "without calling the internal API again once exhausted") {
    Fixture f;
    f.identify(1, "alice");

    // 5 BLOCK_USER + 5 UNBLOCK_USER = 10, the shared limit.
    for (int i = 0; i < 5; ++i) {
        REQUIRE(f.block(1).type == "USER_BLOCKED");
        REQUIRE(f.unblock(1).type == "USER_UNBLOCKED");
    }

    const auto limited_block = f.block(1);
    REQUIRE(limited_block.type == "ERROR");
    REQUIRE(limited_block.payload["code"] == "RATE_LIMITED");
    const auto limited_unblock = f.unblock(1);
    REQUIRE(limited_unblock.type == "ERROR");
    REQUIRE(limited_unblock.payload["code"] == "RATE_LIMITED");

    REQUIRE(f.api.block_user_call_count == 5);
    REQUIRE(f.api.unblock_user_call_count == 5);
    REQUIRE(f.sessions.getSession(1)->blocked_user_ids.empty());
}

TEST_CASE("BlockHandler rate limit is per user: shared by a user's connections, not by others") {
    Fixture f;
    f.identify(1, "alice");
    f.identify(11, "alice-second-tab").user_id = "u_1"; // same account, second connection
    f.identify(2, "bob");

    for (int i = 0; i < 10; ++i) {
        REQUIRE(f.block(1).type == "USER_BLOCKED");
    }

    REQUIRE(f.block(11).payload["code"] == "RATE_LIMITED");
    REQUIRE(f.block(2).type == "USER_BLOCKED");
    REQUIRE(f.unblock(2).type == "USER_UNBLOCKED");
}

TEST_CASE("BlockHandler rate limit resets once the window has elapsed") {
    Fixture f;
    f.identify(1, "alice");
    for (int i = 0; i < 10; ++i) {
        REQUIRE(f.block(1).type == "USER_BLOCKED");
    }

    f.now += std::chrono::seconds(59);
    REQUIRE(f.block(1).payload["code"] == "RATE_LIMITED");
    REQUIRE(f.unblock(1).payload["code"] == "RATE_LIMITED");

    f.now += std::chrono::seconds(2);
    REQUIRE(f.block(1).type == "USER_BLOCKED");
    REQUIRE(f.unblock(1).type == "USER_UNBLOCKED");
}

TEST_CASE("BlockHandler BLOCK_USER rejected before the internal API does not use up the limit") {
    Fixture f;
    f.identify(1, "alice");
    for (int i = 0; i < 10; ++i) {
        REQUIRE(f.block(1, "u_1").payload["code"] == "PROTOCOL_VIOLATION");
    }

    REQUIRE(f.block(1).type == "USER_BLOCKED");
}
