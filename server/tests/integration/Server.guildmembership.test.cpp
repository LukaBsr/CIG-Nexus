#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"

#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>

using namespace loop_test_support;
using server_test_support::make_session_token;

// shared/protocol/README.md, CREATE_GUILD, JOIN_GUILD, JOIN_VIA_INVITE and
// LEAVE_GUILD: guild membership belongs to the user, so a change made on one
// connection applies to, and is announced to, all of them (#145).

namespace {

// Alice has two connections, tab1 (which sends the request under test) and
// tab2. The owner of guild g_1 is in its channel c_1. Bob is in no guild.
struct Scenario {
    test_helpers::TestRsaKeyPair keys;
    Server server{0};
    test_helpers::FakeInternalApiClient* api = nullptr;
    std::optional<RunningServer> running;
    std::optional<Client> owner;
    std::optional<Client> bob;
    std::optional<Client> tab1;
    std::optional<Client> tab2;

    Scenario() {
        auto fake_api = std::make_unique<test_helpers::FakeInternalApiClient>();
        api = fake_api.get();
        api->catalog_to_return.guilds = {{"g_1", "First", "u_owner", "open"},
                                         {"g_2", "Second", "u_owner", "open"}};
        api->catalog_to_return.channels = {{"c_1", "g_1", "general", "TEXT"},
                                           {"c_2", "g_2", "general", "TEXT"}};
        api->catalog_to_return.memberships = {{"g_1", "u_owner", 2}, {"g_2", "u_owner", 2}};
        server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
        server.setInternalApiClient(std::move(fake_api));
    }

    // What the test changes on `api` must be set before this: the server
    // thread reads it from here on.
    void start() {
        running.emplace(server);
        connect(owner, "u_owner");
        connect(bob, "u_bob");
        connect(tab1, "u_alice");
        connect(tab2, "u_alice");
        REQUIRE(request(*owner, joinChannel("c_1"))["type"] == "CHANNEL_JOINED");
    }

    // Client::identify() waits for an online PRESENCE_UPDATE, which a user's
    // second connection does not cause.
    void connect(std::optional<Client>& client, const std::string& user_id) {
        client.emplace(server.bound_port());
        REQUIRE(client->helloRoundTrip());
        client->send(R"({"type":"IDENTIFY","session_token":")" +
                     make_session_token(keys.key, user_id, user_id) + R"("})");
        REQUIRE_FALSE(client->recvType("IDENTIFIED").is_null());
    }

    // The next message other than PRESENCE_UPDATE; "type" is null on timeout.
    static nlohmann::json next(Client& client) {
        while (true) {
            nlohmann::json message = client.recv();
            if (message.is_null()) {
                return {{"type", nullptr}};
            }
            if (message["type"] != "PRESENCE_UPDATE") {
                return message;
            }
        }
    }

    static nlohmann::json request(Client& client, const nlohmann::json& message) {
        client.send(message.dump());
        return next(client);
    }

    // True if nothing is waiting for the client. Messages arrive in order, so
    // anything sent earlier would come before the reply to this request.
    static bool nothingReceived(Client& client) {
        return request(client, {{"type", "LIST_GUILDS"}})["type"] == "GUILD_LIST";
    }

    static nlohmann::json joinChannel(const std::string& channel_id) {
        return {{"type", "JOIN_CHANNEL"}, {"channel_id", channel_id}};
    }

    static nlohmann::json channelMessage(const std::string& content) {
        return {{"type", "CHANNEL_MESSAGE"}, {"content", content}};
    }

    // After a request on tab1 that joined g_1: each tab was told once, and
    // tab2 has the same access to the guild as tab1.
    void requireBothTabsJoined(const nlohmann::json& reply_to_tab1) {
        REQUIRE(reply_to_tab1["type"] == "GUILD_JOINED");
        REQUIRE(reply_to_tab1["guild_id"] == "g_1");
        REQUIRE(reply_to_tab1["channels"].size() == 1);
        REQUIRE(next(*tab2) == reply_to_tab1);
        REQUIRE(nothingReceived(*tab1));
        REQUIRE(nothingReceived(*tab2));
        REQUIRE(nothingReceived(*bob));

        REQUIRE(request(*tab2, joinChannel("c_1"))["type"] == "CHANNEL_JOINED");
        REQUIRE(request(*tab2, channelMessage("from tab2"))["content"] == "from tab2");
        REQUIRE(next(*owner)["content"] == "from tab2");
        REQUIRE(nothingReceived(*tab1)); // has not joined the channel itself
    }
};

} // namespace

TEST_CASE("JOIN_GUILD makes every connection of the user a member and sends each GUILD_JOINED") {
    Scenario s;
    s.start();

    const auto reply = s.request(*s.tab1, {{"type", "JOIN_GUILD"}, {"guild_id", "g_1"}});

    s.requireBothTabsJoined(reply);
    REQUIRE(s.request(*s.tab2, {{"type", "JOIN_GUILD"}, {"guild_id", "g_1"}})["code"] ==
            "PROTOCOL_VIOLATION"); // already a member
}

TEST_CASE("JOIN_GUILD leaves the active channel of the user's other connections alone") {
    Scenario s;
    s.api->catalog_to_return.memberships.push_back({"g_2", "u_alice", 0});
    s.start();
    REQUIRE(s.request(*s.tab2, s.joinChannel("c_2"))["type"] == "CHANNEL_JOINED");

    REQUIRE(s.request(*s.tab1, {{"type", "JOIN_GUILD"}, {"guild_id", "g_1"}})["type"] ==
            "GUILD_JOINED");

    REQUIRE(s.next(*s.tab2)["type"] == "GUILD_JOINED");
    REQUIRE(s.request(*s.tab2, s.channelMessage("still here"))["channel_id"] == "c_2");
}

TEST_CASE("JOIN_VIA_INVITE makes every connection of the user a member and sends each "
          "GUILD_JOINED") {
    Scenario s;
    s.api->redeem_invite_returns = {true, false, "g_1", 0, http::RedeemInviteError::FAILED};
    s.start();

    const auto reply = s.request(*s.tab1, {{"type", "JOIN_VIA_INVITE"}, {"code", "abc123"}});

    s.requireBothTabsJoined(reply);
}

TEST_CASE("CREATE_GUILD makes every connection of the creator a member and sends GUILD_JOINED to "
          "the others") {
    Scenario s;
    s.start();

    const auto reply = s.request(*s.tab1, {{"type", "CREATE_GUILD"}, {"name", "New"}});

    REQUIRE(reply["type"] == "GUILD_CREATED");
    const std::string guild_id = reply["guild_id"];
    REQUIRE(s.next(*s.tab2) == nlohmann::json{{"type", "GUILD_JOINED"},
                                              {"guild_id", guild_id},
                                              {"name", "New"},
                                              {"owner_id", "u_alice"},
                                              {"visibility", "open"},
                                              {"channels", nlohmann::json::array()}});
    REQUIRE(s.nothingReceived(*s.tab1));
    REQUIRE(s.nothingReceived(*s.tab2));
    REQUIRE(s.nothingReceived(*s.bob));

    const auto created = s.request(*s.tab2, {{"type", "CREATE_CHANNEL"},
                                             {"guild_id", guild_id},
                                             {"name", "general"},
                                             {"channel_type", "TEXT"}});
    REQUIRE(created["type"] == "CHANNEL_CREATED");
    REQUIRE(s.next(*s.tab1) == created);

    const auto join = s.joinChannel(created["channel_id"]);
    REQUIRE(s.request(*s.tab1, join)["type"] == "CHANNEL_JOINED");
    REQUIRE(s.request(*s.tab2, join)["type"] == "CHANNEL_JOINED");
    REQUIRE(s.request(*s.tab2, s.channelMessage("from tab2"))["content"] == "from tab2");
    REQUIRE(s.next(*s.tab1)["content"] == "from tab2");
}

TEST_CASE("LEAVE_GUILD removes every connection of the user from the guild and its channels") {
    Scenario s;
    s.api->catalog_to_return.memberships.push_back({"g_1", "u_alice", 0});
    s.api->catalog_to_return.memberships.push_back({"g_2", "u_alice", 0});
    s.start();
    std::optional<Client> tab3; // in a channel of another guild
    s.connect(tab3, "u_alice");
    REQUIRE(s.request(*s.tab1, s.joinChannel("c_1"))["type"] == "CHANNEL_JOINED");
    REQUIRE(s.request(*s.tab2, s.joinChannel("c_1"))["type"] == "CHANNEL_JOINED");
    REQUIRE(s.request(*tab3, s.joinChannel("c_2"))["type"] == "CHANNEL_JOINED");

    const auto reply = s.request(*s.tab1, {{"type", "LEAVE_GUILD"}, {"guild_id", "g_1"}});

    REQUIRE(reply ==
            nlohmann::json{{"type", "MEMBER_LEFT"}, {"guild_id", "g_1"}, {"user_id", "u_alice"}});
    REQUIRE(s.next(*s.tab2) == reply);
    REQUIRE(s.next(*tab3) == reply);
    REQUIRE(s.next(*s.owner) == reply);

    // The guild's broadcasts no longer reach any of alice's connections:
    // neither the channel's messages nor the guild-wide ones.
    REQUIRE(s.request(*s.owner, s.channelMessage("after"))["content"] == "after");
    REQUIRE(s.request(*s.owner, {{"type", "CREATE_CHANNEL"},
                                 {"guild_id", "g_1"},
                                 {"name", "later"},
                                 {"channel_type", "TEXT"}})["type"] == "CHANNEL_CREATED");
    REQUIRE(s.nothingReceived(*s.tab1));
    REQUIRE(s.nothingReceived(*s.tab2));
    REQUIRE(s.nothingReceived(*tab3));

    REQUIRE(s.request(*s.tab2, s.channelMessage("too late"))["code"] == "NOT_IN_CHANNEL");
    REQUIRE(s.request(*s.tab2, s.joinChannel("c_1"))["code"] == "NOT_GUILD_MEMBER");
    REQUIRE(s.nothingReceived(*s.owner));

    // The other guild is untouched.
    REQUIRE(s.request(*tab3, s.channelMessage("elsewhere"))["channel_id"] == "c_2");
}
