#include <catch2/catch_test_macros.hpp>

#include "../CapturedStderr.hpp"
#include "LoopTestSupport.hpp"

#include <algorithm>
#include <string>

using namespace loop_test_support;
using test_helpers::CapturedStderr;

// #136: what one client can write into the server log.

TEST_CASE("Server logs a bounded, single-line message for a hostile unknown type", "[Logging]") {
    CapturedStderr log;
    Server server(0);
    RunningServer running(server);
    Client client(server.bound_port());

    client.send(R"({"type":"X\nForged line\u001b[2J)" + std::string(500000, 'T') + R"("})");
    REQUIRE(client.recv()["type"] == "ERROR");
    running.stopAndJoin();

    const std::string text = log.text();
    CHECK(text.find(R"(Unknown message type: X\nForged line\x1b[2JTTT)") != std::string::npos);
    CHECK(text.find(" bytes)") != std::string::npos);
    CHECK(text.size() < 512);
    CHECK(std::count(text.begin(), text.end(), '\n') == 1);
}

TEST_CASE("Server logs a bounded, single-line message for a payload that is not JSON",
          "[Logging]") {
    CapturedStderr log;
    Server server(0);
    RunningServer running(server);
    Client client(server.bound_port());

    // An unterminated string: the parser quotes all of it in its error.
    client.send(R"({"type":")" + std::string(500000, 'T'));
    REQUIRE(client.helloRoundTrip()); // no reply to a parse error, so wait for a later one
    running.stopAndJoin();

    const std::string text = log.text();
    CHECK(text.find("Parse error (fd=") != std::string::npos);
    CHECK(text.size() < 512);
    CHECK(std::count(text.begin(), text.end(), '\n') == 1);
}
