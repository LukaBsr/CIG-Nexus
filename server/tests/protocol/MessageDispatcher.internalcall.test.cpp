#include <catch2/catch_test_macros.hpp>

#include "../CapturedStderr.hpp"
#include "../http/FakeInternalApiClient.hpp"
#include "protocol/CallThen.hpp"
#include "protocol/MessageBuilders.hpp"
#include "protocol/MessageDispatcher.hpp"
#include "session/SessionManager.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

// MessageDispatcher with routes that return an InternalCall
// (docs/architecture/internal-api-executor-design.md §3).

namespace {

using protocol::callThen;
using protocol::HandlerResult;
using protocol::Message;
using protocol::Requester;
using UnreadCounts = std::optional<std::vector<http::WireUnreadCount>>;

constexpr int kAliceFd = 7;

struct Fixture {
    test_helpers::FakeInternalApiClient client;
    session::SessionManager sessions;
    protocol::MessageDispatcher dispatcher;

    Fixture() {
        session::Session& alice = sessions.createSession(kAliceFd);
        alice.user_id = "u_alice";
        alice.username = "alice";
        dispatcher.setInternalApiClient(&client);
        dispatcher.setSessionManager(&sessions);
    }

    std::vector<Message> request(const std::string& type) const {
        Message message;
        message.type = type;
        message.payload = nlohmann::json{{"type", type}};
        return dispatcher.dispatch(message, kAliceFd);
    }
};

// A DIRECT reply and a TARGETED one, or an ERROR: what both routes of the
// comparison below answer with.
std::vector<Message> replyWithCounts(const Requester& requester, const UnreadCounts& counts) {
    if (!counts) {
        return {protocol::make_error_message("INTERNAL_ERROR", "Failed to fetch unread counts")};
    }
    Message direct;
    direct.type = "UNREAD_COUNTS";
    direct.payload = nlohmann::json{{"type", "UNREAD_COUNTS"}, {"entries", counts->size()}};

    Message targeted;
    targeted.type = "NOTICE";
    targeted.payload = nlohmann::json{
        {"type", "NOTICE"}, {"user_id", requester.user_id}, {"username", requester.username}};
    targeted.scope = protocol::Scope::TARGETED;
    targeted.target_fds = {requester.fd, 9};
    return {direct, targeted};
}

void requireInternalError(const std::vector<Message>& responses, const std::string& request_type) {
    REQUIRE(responses.size() == 1);
    REQUIRE(responses[0].type == "ERROR");
    REQUIRE(responses[0].scope == protocol::Scope::DIRECT);
    REQUIRE(responses[0].payload["code"] == "INTERNAL_ERROR");
    REQUIRE(responses[0].payload["request_type"] == request_type);
}

} // namespace

TEST_CASE("MessageDispatcher replies the same for a call as for messages", "[InternalCall]") {
    Fixture with_messages;
    with_messages.dispatcher.registerHandler(
        "FETCH_UNREAD_COUNTS", [&with_messages](const Message&, int fd) {
            const session::Session* session = with_messages.sessions.getSession(fd);
            return replyWithCounts({fd, session->user_id, session->username},
                                   with_messages.client.fetchUnreadCounts(session->user_id));
        });

    Fixture with_call;
    with_call.dispatcher.registerHandler(
        "FETCH_UNREAD_COUNTS", [&with_call](const Message&, int fd) {
            const session::Session* session = with_call.sessions.getSession(fd);
            return callThen(&http::InternalApiClient::fetchUnreadCounts,
                            std::tuple{session->user_id}, replyWithCounts);
        });

    std::size_t expected_count = 0;
    SECTION("the call succeeds") {
        with_messages.client.unread_counts_to_return = {{"u_bob", 3}, {"u_carol", 1}};
        with_call.client.unread_counts_to_return = {{"u_bob", 3}, {"u_carol", 1}};
        expected_count = 2;
    }
    SECTION("the call fails") {
        with_messages.client.fail_fetch_unread_counts = true;
        with_call.client.fail_fetch_unread_counts = true;
        expected_count = 1;
    }

    const std::vector<Message> expected = with_messages.request("FETCH_UNREAD_COUNTS");
    const std::vector<Message> actual = with_call.request("FETCH_UNREAD_COUNTS");

    REQUIRE(expected.size() == expected_count);
    REQUIRE(actual.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        REQUIRE(actual[i].type == expected[i].type);
        REQUIRE(actual[i].payload == expected[i].payload);
        REQUIRE(actual[i].scope == expected[i].scope);
        REQUIRE(actual[i].target_fds == expected[i].target_fds);
    }
}

TEST_CASE("MessageDispatcher accepts a route that returns messages or a call", "[InternalCall]") {
    Fixture fixture;
    bool valid = false;
    fixture.dispatcher.registerHandler(
        "FETCH_UNREAD_COUNTS", [&valid](const Message&, int) -> HandlerResult {
            if (!valid) {
                return std::vector<Message>{protocol::make_error_message("MALFORMED_MESSAGE", "")};
            }
            return callThen(&http::InternalApiClient::fetchUnreadCounts,
                            std::tuple{std::string("u_alice")}, replyWithCounts);
        });

    const std::vector<Message> refused = fixture.request("FETCH_UNREAD_COUNTS");
    REQUIRE(refused.size() == 1);
    REQUIRE(refused[0].payload["code"] == "MALFORMED_MESSAGE");
    REQUIRE(refused[0].payload["request_type"] == "FETCH_UNREAD_COUNTS");

    valid = true;
    REQUIRE(fixture.request("FETCH_UNREAD_COUNTS").at(0).type == "UNREAD_COUNTS");
}

TEST_CASE("MessageDispatcher answers an exception in run() with INTERNAL_ERROR", "[InternalCall]") {
    Fixture fixture;
    bool completed = false;
    fixture.dispatcher.registerHandler("DM_SEND", [&completed](const Message&, int) {
        return callThen(
            [](http::InternalApiClient&) -> bool { throw std::runtime_error("run failed"); },
            [&completed](const Requester&, const bool&) {
                completed = true;
                return std::vector<Message>{};
            });
    });

    requireInternalError(fixture.request("DM_SEND"), "DM_SEND");
    REQUIRE_FALSE(completed);
}

TEST_CASE("MessageDispatcher answers an exception in finish() with INTERNAL_ERROR",
          "[InternalCall]") {
    Fixture fixture;
    fixture.dispatcher.registerHandler("MARK_DM_READ", [](const Message&, int) {
        return callThen(
            &http::InternalApiClient::markDmRead,
            std::tuple{std::string("u_alice"), std::string("u_bob"), 1},
            [](const Requester&, const http::MarkDmReadResult&) -> std::vector<Message> {
                throw std::runtime_error("finish failed");
            });
    });

    requireInternalError(fixture.request("MARK_DM_READ"), "MARK_DM_READ");
    REQUIRE(fixture.client.mark_dm_read_call_count == 1);
}

// #136: what() may quote client text, so it is bounded and escaped in the log.
TEST_CASE("MessageDispatcher logs a bounded, single-line message for a failed call",
          "[InternalCall][Logging]") {
    Fixture fixture;
    fixture.dispatcher.registerHandler("DM_SEND", [](const Message&, int) {
        return callThen(
            [](http::InternalApiClient&) -> bool {
                throw std::runtime_error("bad\nForged line" + std::string(100000, 'T'));
            },
            [](const Requester&, const bool&) { return std::vector<Message>{}; });
    });

    test_helpers::CapturedStderr log;
    requireInternalError(fixture.request("DM_SEND"), "DM_SEND");

    const std::string text = log.text();
    CHECK(text.find(R"(bad\nForged lineTTT)") != std::string::npos);
    CHECK(text.size() < 1200);
    CHECK(text.find('\n') == text.size() - 1);
}

// Before the call, nothing changes: Server still reports it as
// PROTOCOL_VIOLATION (§6.1).
TEST_CASE("MessageDispatcher lets a handler's own exception through", "[InternalCall]") {
    Fixture fixture;
    fixture.dispatcher.registerHandler("DM_SEND", [](const Message&, int) -> HandlerResult {
        throw std::runtime_error("handler failed");
    });

    REQUIRE_THROWS_AS(fixture.request("DM_SEND"), std::runtime_error);
}

TEST_CASE("MessageDispatcher answers a call without a client with INTERNAL_ERROR",
          "[InternalCall]") {
    Fixture fixture;
    fixture.dispatcher.setInternalApiClient(nullptr);
    fixture.dispatcher.registerHandler("FETCH_UNREAD_COUNTS", [](const Message&, int) {
        return callThen(&http::InternalApiClient::fetchUnreadCounts,
                        std::tuple{std::string("u_alice")}, replyWithCounts);
    });

    requireInternalError(fixture.request("FETCH_UNREAD_COUNTS"), "FETCH_UNREAD_COUNTS");
}
