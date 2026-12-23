#include <catch2/catch_test_macros.hpp>

#include "LoopTestSupport.hpp"
#include "protocol/OutboundLimit.hpp"

#include <memory>
#include <string>

using namespace loop_test_support;
using server_test_support::make_session_token;
using server_test_support::recv_frame_raw;

// shared/protocol/README.md, Transport and Framing: the server never emits a
// frame over 1 MiB. It answers the request with INTERNAL_ERROR instead and
// keeps the connection.

TEST_CASE("Server replaces a response over 1 MiB with INTERNAL_ERROR and stays connected",
          "[FrameLimit]") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    // 100 messages of 12 KB: a MESSAGE_HISTORY of about 1.2 MB.
    server.setInternalApiClient(std::make_unique<PagedHistoryApi>(100, 12 * 1000));
    RunningServer running(server);

    Client client(server.bound_port());
    REQUIRE(client.identify(make_session_token(keys.key, "u_alice", "alice")));

    client.send(fetchHistory(1000));
    const nlohmann::json error = client.recv();
    REQUIRE(!error.is_null());
    CHECK(error["type"] == "ERROR");
    CHECK(error["code"] == "INTERNAL_ERROR");
    CHECK(error["request_type"] == "FETCH_HISTORY");

    CHECK(client.helloRoundTrip());
}

TEST_CASE("Server truncates request_type when echoing it would exceed 1 MiB", "[FrameLimit]") {
    Server server(0);
    RunningServer running(server);

    Client client(server.bound_port());
    // A valid inbound frame of exactly 1 MiB whose unknown type fills it. The
    // PROTOCOL_VIOLATION reply would echo that type twice.
    const std::string envelope = R"({"type":""})";
    const std::string type(protocol::kMaxPayloadBytes - envelope.size(), 'T');
    client.send(R"({"type":")" + type + R"("})");

    const std::string frame = recv_frame_raw(client.fd());
    REQUIRE(!frame.empty());
    CHECK(frame.size() == protocol::kMaxPayloadBytes);
    const nlohmann::json error = Client::parse(frame);
    REQUIRE(!error.is_null());
    CHECK(error["type"] == "ERROR");
    CHECK(error["code"] == "INTERNAL_ERROR");
    const std::string echoed = error["request_type"].get<std::string>();
    CHECK(echoed.size() < type.size());
    CHECK(type.compare(0, echoed.size(), echoed) == 0);

    CHECK(client.helloRoundTrip());
}
