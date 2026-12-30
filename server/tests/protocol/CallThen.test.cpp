#include <catch2/catch_test_macros.hpp>

#include "../http/FakeInternalApiClient.hpp"
#include "protocol/CallThen.hpp"
#include "protocol/MessageBuilders.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using protocol::callThen;
using protocol::InternalCall;
using protocol::Message;
using protocol::Requester;
using UnreadCounts = std::optional<std::vector<http::WireUnreadCount>>;

// The shared fake ignores most arguments. This one keeps them.
class RecordingClient : public test_helpers::FakeInternalApiClient {
  public:
    std::optional<std::vector<http::WireUnreadCount>>
    fetchUnreadCounts(const std::string& user_id) override {
        calls.push_back("fetchUnreadCounts " + user_id);
        return FakeInternalApiClient::fetchUnreadCounts(user_id);
    }

    http::MarkDmReadResult markDmRead(const std::string& user_id, const std::string& peer_id,
                                      int up_to_message_id) override {
        calls.push_back("markDmRead " + user_id + " " + peer_id + " " +
                        std::to_string(up_to_message_id));
        return FakeInternalApiClient::markDmRead(user_id, peer_id, up_to_message_id);
    }

    std::optional<std::vector<std::string>>
    fetchGuildIdsForUser(const std::string& user_id) override {
        calls.push_back("fetchGuildIdsForUser " + user_id);
        return FakeInternalApiClient::fetchGuildIdsForUser(user_id);
    }

    std::optional<std::vector<http::WireBlock>> fetchBlocks(const std::string& user_id) override {
        calls.push_back("fetchBlocks " + user_id);
        return FakeInternalApiClient::fetchBlocks(user_id);
    }

    std::vector<std::string> calls;
};

Message makeReply(const std::string& type) {
    Message reply;
    reply.type = type;
    reply.payload = nlohmann::json{{"type", type}};
    return reply;
}

const Requester kAlice{7, "u_alice", "alice"};

} // namespace

TEST_CASE("callThen calls the client method, then the completion", "[CallThen]") {
    RecordingClient client;
    client.mark_dm_read_returns.ok = true;
    client.mark_dm_read_returns.marker_seq = 41;

    int completions = 0;
    const std::unique_ptr<InternalCall> call =
        callThen(&http::InternalApiClient::markDmRead,
                 std::tuple{std::string("u_alice"), std::string("u_bob"), 42},
                 [&completions](const Requester& requester, const http::MarkDmReadResult& result) {
                     ++completions;
                     Message reply = makeReply("DM_READ");
                     reply.payload["ok"] = result.ok;
                     reply.payload["up_to_message_id"] = result.marker_seq;
                     reply.payload["requester"] = requester.user_id + "/" + requester.username;
                     reply.target_fds = {requester.fd};
                     return std::vector<Message>{reply};
                 });

    // Building it does nothing: the call belongs to run(), the rest to finish().
    REQUIRE(client.calls.empty());
    call->run(client);
    REQUIRE(client.calls == std::vector<std::string>{"markDmRead u_alice u_bob 42"});
    REQUIRE(completions == 0);

    const std::vector<Message> replies = call->finish(kAlice);

    REQUIRE(completions == 1);
    REQUIRE(client.calls.size() == 1);
    REQUIRE(replies.size() == 1);
    REQUIRE(replies[0].type == "DM_READ");
    REQUIRE(replies[0].payload["ok"] == true);
    REQUIRE(replies[0].payload["up_to_message_id"] == 41);
    REQUIRE(replies[0].payload["requester"] == "u_alice/alice");
    REQUIRE(replies[0].target_fds == std::vector<int>{7});
}

TEST_CASE("callThen copies its arguments", "[CallThen]") {
    RecordingClient client;
    std::unique_ptr<InternalCall> call;
    {
        std::string user_id = "u_alice";
        std::string peer_id = "u_bob";
        int up_to_message_id = 42;
        const auto ignore_result = [](const Requester&, const http::MarkDmReadResult&) {
            return std::vector<Message>{};
        };

        call = callThen(&http::InternalApiClient::markDmRead,
                        std::tuple{user_id, peer_id, up_to_message_id}, ignore_result);
        user_id = "u_mallory";
        peer_id.clear();
        up_to_message_id = 0;
    }

    // The originals were changed, then destroyed.
    call->run(client);

    REQUIRE(client.calls == std::vector<std::string>{"markDmRead u_alice u_bob 42"});
}

TEST_CASE("callThen converts arguments to the method's parameter types", "[CallThen]") {
    test_helpers::FakeInternalApiClient client;
    client.history_page_to_return.has_more = true;

    // std::nullopt and std::string become std::optional<std::string>.
    const std::unique_ptr<InternalCall> call = callThen(
        &http::InternalApiClient::fetchMessages,
        std::tuple{std::nullopt, std::string("u_bob"), std::string("u_alice"), std::optional<int>{},
                   50},
        [](const Requester&, const std::optional<http::HistoryPage>& page) {
            return std::vector<Message>{makeReply(page && page->has_more ? "MORE" : "NO_MORE")};
        });
    call->run(client);

    REQUIRE(call->finish(kAlice).at(0).type == "MORE");
}

TEST_CASE("callThen gives a failed call to the completion", "[CallThen]") {
    test_helpers::FakeInternalApiClient client;
    client.fail_fetch_unread_counts = true;

    const std::unique_ptr<InternalCall> call =
        callThen(&http::InternalApiClient::fetchUnreadCounts, std::tuple{std::string("u_alice")},
                 [](const Requester&, const UnreadCounts& counts) {
                     return std::vector<Message>{counts ? makeReply("UNREAD_COUNTS")
                                                        : protocol::make_error_message(
                                                              "INTERNAL_ERROR", "Failed to fetch")};
                 });
    call->run(client);
    const std::vector<Message> replies = call->finish(kAlice);

    REQUIRE(replies.size() == 1);
    REQUIRE(replies[0].payload["code"] == "INTERNAL_ERROR");
    REQUIRE(replies[0].payload["message"] == "Failed to fetch");
}

// The shape of DM_SEND: the second call is only made if the first allows it.
TEST_CASE("callThen runs a callable that chains calls", "[CallThen]") {
    RecordingClient client;
    http::WireBlock block;
    block.user_id = "u_alice";
    client.blocks_to_return = {block};

    std::string peer_id = "u_bob";
    const std::unique_ptr<InternalCall> call = callThen(
        [peer_id](http::InternalApiClient& api) -> std::optional<std::vector<http::WireBlock>> {
            const auto guild_ids = api.fetchGuildIdsForUser(peer_id);
            if (!guild_ids || guild_ids->empty()) {
                return std::nullopt;
            }
            return api.fetchBlocks(peer_id);
        },
        [](const Requester& requester, const std::optional<std::vector<http::WireBlock>>& blocks) {
            const bool permitted = blocks && blocks->at(0).user_id != requester.user_id;
            return std::vector<Message>{makeReply(!blocks     ? "NO_SHARED_GUILD"
                                                  : permitted ? "DM_MESSAGE"
                                                              : "BLOCKED")};
        });
    peer_id = "u_mallory";

    SECTION("both calls are made and the completion gets the combined result") {
        client.guild_ids_for_user_to_return = {"g_1"};
        call->run(client);

        REQUIRE(client.calls ==
                std::vector<std::string>{"fetchGuildIdsForUser u_bob", "fetchBlocks u_bob"});
        REQUIRE(call->finish(kAlice).at(0).type == "BLOCKED");
    }

    SECTION("the second call is skipped and the failure reaches the completion") {
        client.fail_fetch_guild_ids_for_user = true;
        call->run(client);

        REQUIRE(client.calls == std::vector<std::string>{"fetchGuildIdsForUser u_bob"});
        REQUIRE(call->finish(kAlice).at(0).type == "NO_SHARED_GUILD");
    }
}

// The condition behind callThen()'s static_assert, which cannot itself be
// tested without a compile failure.
TEST_CASE("callThen refuses pointer and reference arguments", "[CallThen]") {
    using protocol::detail::kStoredByValue;

    STATIC_REQUIRE(kStoredByValue<std::string>);
    STATIC_REQUIRE(kStoredByValue<int>);
    STATIC_REQUIRE(kStoredByValue<std::optional<std::string>>);
    STATIC_REQUIRE_FALSE(kStoredByValue<const std::string&>);
    STATIC_REQUIRE_FALSE(kStoredByValue<std::string&&>);
    STATIC_REQUIRE_FALSE(kStoredByValue<const std::string*>);
    STATIC_REQUIRE_FALSE(kStoredByValue<const char*>);
    STATIC_REQUIRE_FALSE(kStoredByValue<std::reference_wrapper<const std::string>>);
}
