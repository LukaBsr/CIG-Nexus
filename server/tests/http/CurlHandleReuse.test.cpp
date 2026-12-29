#include "http/CurlInternalApiClient.hpp"

#include "TestHttpServer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <curl/curl.h>

// How CurlInternalApiClient reuses curl handles and connections. What each
// method sends and parses is covered by CurlInternalApiClient.test.cpp.

using test_helpers::TestHttpServer;

namespace {

constexpr auto kKeepAlive = TestHttpServer::Mode::KeepAlive;

// Enough for fetchCatalog() and for every write used below.
const std::string kBody = R"({
    "guilds": [], "memberships": [], "channels": [],
    "guild_id": "g_1", "name": "n", "owner_id": "u_1", "visibility": "open",
    "role_label": "officer"
})";

// Before libcurl 7.84 the implicit global init in curl_easy_init() is not
// thread-safe. main() does it explicitly for the server.
struct CurlGlobal {
    CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlGlobal() { curl_global_cleanup(); }
};

} // namespace

TEST_CASE("Sequential reads reuse one handle and one TCP connection", "[CurlHandleReuse]") {
    TestHttpServer server(200, kBody, kKeepAlive);
    http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

    CHECK(client.idleHandleCountForTesting() == 0);
    CHECK(client.fetchCatalog().has_value());
    CHECK(client.fetchCatalog().has_value());

    CHECK(server.requestCount("GET") == 2);
    CHECK(server.acceptedConnections() == 1);
    CHECK(client.idleHandleCountForTesting() == 1);
}

TEST_CASE("A read after the server closed the idle connection succeeds on a new one",
          "[CurlHandleReuse]") {
    TestHttpServer server(200, kBody, kKeepAlive);
    http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

    REQUIRE(client.fetchCatalog().has_value());
    server.closeConnections();
    CHECK(client.fetchCatalog().has_value());

    CHECK(server.requestCount("GET") == 2);
    CHECK(server.acceptedConnections() == 2);
}

TEST_CASE("Options of a write do not leak into the next call on the same handle",
          "[CurlHandleReuse]") {
    TestHttpServer server(200, kBody, kKeepAlive);
    http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

    REQUIRE(client.setMemberRole("g_1", "u_1", 1).has_value());
    REQUIRE(client.fetchCatalog().has_value());
    REQUIRE(client.deleteGuild("g_1"));
    CHECK(client.idleHandleCountForTesting() == 1);

    const auto patch = server.waitForRequest();
    REQUIRE(patch.has_value());
    CHECK(patch->method == "PATCH");
    CHECK(patch->has_content_type_json);
    CHECK_FALSE(patch->body.empty());

    const auto get = server.waitForRequest();
    REQUIRE(get.has_value());
    CHECK(get->method == "GET");
    CHECK(get->internal_secret_header == "test-secret");
    CHECK_FALSE(get->has_content_type_json);
    CHECK(get->body.empty());

    const auto del = server.waitForRequest();
    REQUIRE(del.has_value());
    CHECK(del->method == "DELETE");
    CHECK(del->internal_secret_header == "test-secret");
    CHECK_FALSE(del->has_content_type_json);
    CHECK(del->body.empty());
}

TEST_CASE("A write uses its own connection and leaves the reads' connection alone",
          "[CurlHandleReuse]") {
    TestHttpServer server(200, kBody, kKeepAlive);
    http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

    REQUIRE(client.fetchCatalog().has_value());
    REQUIRE(client.setGuildVisibility("g_1", "open").has_value());
    CHECK(server.acceptedConnections() == 2);

    REQUIRE(client.fetchCatalog().has_value());
    CHECK(server.acceptedConnections() == 2);
}

// The two tests below are a pair. The first shows that the server reproduces
// the case where libcurl sends a request again; the second, that a write is
// not concerned.
TEST_CASE("A read whose reused connection closes unanswered is sent again", "[CurlHandleReuse]") {
    TestHttpServer server(200, kBody, kKeepAlive);
    http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

    REQUIRE(client.fetchCatalog().has_value());
    server.dropNextRequest();
    CHECK(client.fetchCatalog().has_value());

    CHECK(server.requestCount("GET") == 3);
    CHECK(server.acceptedConnections() == 2);
}

TEST_CASE("A write is never sent twice when the server closes after reading it",
          "[CurlHandleReuse]") {
    struct Write {
        std::string method;
        std::function<bool(http::CurlInternalApiClient&)> call;
    };
    const std::vector<Write> writes{
        {"POST", [](auto& c) { return c.setGuildVisibility("g_1", "open").has_value(); }},
        {"PATCH", [](auto& c) { return c.setMemberRole("g_1", "u_1", 1).has_value(); }},
        {"DELETE", [](auto& c) { return c.deleteGuild("g_1"); }},
    };

    for (const Write& write : writes) {
        INFO(write.method);
        TestHttpServer server(200, kBody, kKeepAlive);
        http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

        // Leaves an open connection that the write could reuse.
        REQUIRE(client.fetchCatalog().has_value());

        server.dropNextRequest();
        CHECK_FALSE(write.call(client));
        CHECK(server.requestCount(write.method) == 1);
        // The client still works afterwards.
        CHECK(write.call(client));
        CHECK(server.requestCount(write.method) == 2);
    }
}

TEST_CASE("Concurrent calls all succeed with at most one handle per caller", "[CurlHandleReuse]") {
    constexpr std::size_t kThreads = 8;
    const CurlGlobal curl_global;
    TestHttpServer server(200, kBody, kKeepAlive);
    server.answerInGroupsOf(kThreads); // all calls of a round overlap
    http::CurlInternalApiClient client(server.baseUrl(), "test-secret");

    for (std::size_t round = 1; round <= 3; ++round) {
        std::atomic<std::size_t> succeeded{0};
        std::vector<std::thread> threads;
        for (std::size_t i = 0; i < kThreads; ++i) {
            threads.emplace_back([&] {
                if (client.fetchCatalog().has_value()) {
                    ++succeeded;
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }

        CHECK(succeeded == kThreads);
        CHECK(server.requestCount("GET") == round * kThreads);
        CHECK(client.idleHandleCountForTesting() == kThreads);
        CHECK(server.acceptedConnections() == kThreads);
    }
}
