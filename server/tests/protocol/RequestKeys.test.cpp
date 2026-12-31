#include <catch2/catch_test_macros.hpp>

#include "Server.hpp"
#include "protocol/RequestKeys.hpp"
#include "session/Session.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using Keys = std::vector<RequestKey>;

const RequestKey guild_shared{"guild:g_1", KeyMode::Shared};
const RequestKey guild_exclusive{"guild:g_1", KeyMode::Exclusive};
const RequestKey caller_shared{"user:u_caller", KeyMode::Shared};
const RequestKey caller_exclusive{"user:u_caller", KeyMode::Exclusive};
const RequestKey target_exclusive{"user:u_target", KeyMode::Exclusive};

// docs/architecture/internal-api-executor-design.md §4.2, one line per route.
const std::map<std::string, Keys> expected_keys{
    {"LEAVE_GUILD", {guild_exclusive, caller_exclusive}},
    {"DELETE_GUILD", {guild_exclusive, caller_exclusive}},
    {"SET_GUILD_VISIBILITY", {guild_exclusive, caller_exclusive}},
    {"CREATE_CHANNEL", {guild_exclusive, caller_exclusive}},
    {"DELETE_CHANNEL", {guild_exclusive, caller_exclusive}},
    {"REQUEST_JOIN", {guild_exclusive, caller_exclusive}},
    {"JOIN_GUILD", {guild_shared, caller_exclusive}},
    {"SET_MEMBER_ROLE", {guild_exclusive, target_exclusive}},
    {"APPROVE_JOIN_REQUEST", {guild_exclusive, target_exclusive}},
    {"REJECT_JOIN_REQUEST", {guild_exclusive, target_exclusive}},
    {"LIST_MEMBERS", {guild_shared}},
    {"LIST_INVITES", {guild_shared}},
    {"LIST_JOIN_REQUESTS", {guild_shared}},
    {"CREATE_INVITE", {guild_shared}},
    {"REVOKE_INVITE", {guild_shared}},
    {"JOIN_VIA_INVITE", {caller_exclusive}},
    {"SEND_FRIEND_REQUEST", {caller_exclusive, target_exclusive}},
    {"ACCEPT_FRIEND_REQUEST", {caller_exclusive, target_exclusive}},
    {"REJECT_FRIEND_REQUEST", {caller_exclusive, target_exclusive}},
    {"CANCEL_FRIEND_REQUEST", {caller_exclusive, target_exclusive}},
    {"REMOVE_FRIEND", {caller_exclusive, target_exclusive}},
    {"BLOCK_USER", {caller_exclusive, target_exclusive}},
    {"UNBLOCK_USER", {caller_exclusive, target_exclusive}},
    {"ADD_FRIEND_BY_CODE", {caller_exclusive}},
    {"REGENERATE_FRIEND_CODE", {caller_exclusive}},
    {"MARK_DM_READ", {caller_exclusive}},
    {"LIST_FRIENDS", {caller_shared}},
    {"LIST_FRIEND_REQUESTS", {caller_shared}},
    {"FETCH_FRIEND_CODE", {caller_shared}},
    {"LIST_BLOCKS", {caller_shared}},
    {"FETCH_UNREAD_COUNTS", {caller_shared}},
    {"CREATE_GUILD", {}},
    {"FETCH_HISTORY", {}},
    {"LIST_DM_CONVERSATIONS", {}},
    {"DM_SEND", {}},
    {"HELLO", {}},
    {"CHAT_MESSAGE", {}},
    {"IDENTIFY", {}},
    {"LIST_GUILDS", {}},
    {"LIST_CHANNELS", {}},
    {"JOIN_CHANNEL", {}},
    {"LEAVE_CHANNEL", {}},
    {"CHANNEL_MESSAGE", {}},
};

session::Session identifiedSession() {
    session::Session session{};
    session.user_id = "u_caller";
    session.username = "caller";
    return session;
}

// Every id field at once: a key must come from the type, not from whichever
// fields happen to be there.
protocol::Message messageWithEveryId(const std::string& type) {
    protocol::Message message;
    message.type = type;
    message.payload = {{"type", type},          {"guild_id", "g_1"},     {"channel_id", "c_1"},
                       {"user_id", "u_target"}, {"peer_id", "u_target"}, {"code", "abc"}};
    return message;
}

} // namespace

TEST_CASE("requestKeys covers every registered route and nothing else", "[RequestKeys]") {
    const Server server(0);
    const std::vector<std::string> routes = server.routedTypesForTesting();
    const session::Session session = identifiedSession();

    REQUIRE_FALSE(routes.empty());
    for (const std::string& type : routes) {
        INFO("add " << type << " to the key table: design note §4.2, RequestKeys.cpp, this file");
        CHECK(protocol::requestKeys(messageWithEveryId(type), &session).has_value());
        CHECK(expected_keys.contains(type));
    }

    const std::set<std::string> routed(routes.begin(), routes.end());
    for (const auto& [type, keys] : expected_keys) {
        INFO(type << " is in the key table but has no route");
        CHECK(routed.contains(type));
    }
}

TEST_CASE("requestKeys returns the keys of the design note's table", "[RequestKeys]") {
    const session::Session session = identifiedSession();
    for (const auto& [type, keys] : expected_keys) {
        INFO(type);
        CHECK(protocol::requestKeys(messageWithEveryId(type), &session) == keys);
    }
}

TEST_CASE("requestKeys tells an unknown type from one without keys", "[RequestKeys]") {
    const session::Session session = identifiedSession();
    CHECK(protocol::requestKeys(messageWithEveryId("NOT_A_TYPE"), &session) == std::nullopt);
    CHECK(protocol::requestKeys(messageWithEveryId("NOT_A_TYPE"), nullptr) == std::nullopt);
}

TEST_CASE("requestKeys gives no key to a caller that has not identified", "[RequestKeys]") {
    const session::Session not_identified{};
    for (const auto& [type, keys] : expected_keys) {
        INFO(type);
        CHECK(protocol::requestKeys(messageWithEveryId(type), nullptr) == Keys{});
        CHECK(protocol::requestKeys(messageWithEveryId(type), &not_identified) == Keys{});
    }
}

TEST_CASE("requestKeys skips the key of a missing or malformed id", "[RequestKeys]") {
    const session::Session session = identifiedSession();

    protocol::Message message = messageWithEveryId("SET_MEMBER_ROLE");
    message.payload.erase("user_id");
    CHECK(protocol::requestKeys(message, &session) == Keys{guild_exclusive});

    message = messageWithEveryId("LEAVE_GUILD");
    message.payload["guild_id"] = 42;
    CHECK(protocol::requestKeys(message, &session) == Keys{caller_exclusive});

    message.payload["guild_id"] = nullptr;
    CHECK(protocol::requestKeys(message, &session) == Keys{caller_exclusive});

    message.payload = nullptr;
    CHECK(protocol::requestKeys(message, &session) == Keys{caller_exclusive});
}
