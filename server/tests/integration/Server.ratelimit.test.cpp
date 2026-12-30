#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"

#include <memory>
#include <string>

using namespace loop_test_support;
using server_test_support::make_session_token;

// shared/protocol/README.md, Rate Limits. The handler tests cover the limits
// themselves; this one covers what only the assembled server has: the shared
// limiter wired into the handlers, and request_type on the reply.

TEST_CASE("Server rate limits BLOCK_USER, UNBLOCK_USER and REMOVE_FRIEND per user, naming the "
          "request",
          "[RateLimit]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    server.setInternalApiClient(std::make_unique<test_helpers::FakeInternalApiClient>());
    RunningServer running(server);

    Client alice(server.bound_port());
    REQUIRE(alice.identify(make_session_token(keys.key, "u_alice", "alice")));
    Client bob(server.bound_port());
    REQUIRE(bob.identify(make_session_token(keys.key, "u_bob", "bob")));

    const std::string block = R"({"type":"BLOCK_USER","user_id":"u_zoe"})";
    const std::string unblock = R"({"type":"UNBLOCK_USER","user_id":"u_zoe"})";
    const std::string remove = R"({"type":"REMOVE_FRIEND","user_id":"u_zoe"})";

    for (int i = 0; i < 10; ++i) {
        alice.send(block);
        REQUIRE_FALSE(alice.recvType("USER_BLOCKED").is_null());
        alice.send(remove);
        REQUIRE_FALSE(alice.recvType("FRIEND_REMOVED").is_null());
    }

    const auto requireLimited = [&alice](const std::string& request, const std::string& type) {
        alice.send(request);
        const nlohmann::json error = alice.recvType("ERROR");
        REQUIRE_FALSE(error.is_null());
        REQUIRE(error["code"] == "RATE_LIMITED");
        REQUIRE(error["request_type"] == type);
    };
    requireLimited(block, "BLOCK_USER");
    requireLimited(unblock, "UNBLOCK_USER");
    requireLimited(remove, "REMOVE_FRIEND");

    bob.send(block);
    REQUIRE_FALSE(bob.recvType("USER_BLOCKED").is_null());
    bob.send(unblock);
    REQUIRE_FALSE(bob.recvType("USER_UNBLOCKED").is_null());
    bob.send(remove);
    REQUIRE_FALSE(bob.recvType("FRIEND_REMOVED").is_null());
}
