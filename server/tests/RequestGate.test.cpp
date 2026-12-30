#include <catch2/catch_test_macros.hpp>

#include "RequestGate.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using Entry = RequestGate::Entry;
using Ids = std::vector<RequestGate::RequestId>;

// Any fixed instant: RequestGate never reads the clock itself.
const RequestGate::Clock::time_point t0{1000s};

RequestKey shared(std::string name) {
    return {std::move(name), KeyMode::Shared};
}

RequestKey exclusive(std::string name) {
    return {std::move(name), KeyMode::Exclusive};
}

ConnectionId connection(int n) {
    return {n, static_cast<std::uint32_t>(n)};
}

// Request n on connection n, so that only the keys decide.
Entry enter(RequestGate& gate, int n, std::vector<RequestKey> keys,
            RequestGate::Clock::time_point taken_at = t0) {
    return gate.enter(static_cast<RequestGate::RequestId>(n), connection(n), std::move(keys),
                      taken_at);
}

// Every request granted since the last call, in order. None may be expired.
Ids takeAll(RequestGate& gate, RequestGate::Clock::time_point now = t0) {
    Ids ids;
    while (const auto ready = gate.takeReady(now)) {
        CHECK_FALSE(ready->expired);
        ids.push_back(ready->request);
    }
    return ids;
}

} // namespace

TEST_CASE("RequestGate runs one request at a time per connection", "[RequestGate]") {
    RequestGate gate;

    SECTION("behind a running request, even without keys") {
        REQUIRE(gate.enter(1, connection(7), {}, t0) == Entry::Granted);
        CHECK(gate.enter(2, connection(7), {}, t0) == Entry::ConnectionBusy);
        CHECK(gate.enter(3, connection(8), {}, t0) == Entry::Granted);

        gate.release(1);
        CHECK(gate.enter(2, connection(7), {}, t0) == Entry::Granted);
    }

    SECTION("behind a waiting request, without taking a place in any queue") {
        REQUIRE(gate.enter(1, connection(1), {exclusive("user:a")}, t0) == Entry::Granted);
        REQUIRE(gate.enter(2, connection(7), {exclusive("user:a")}, t0) == Entry::Waiting);
        CHECK(gate.enter(3, connection(7), {exclusive("user:b")}, t0) == Entry::ConnectionBusy);
        CHECK(gate.enter(4, connection(8), {exclusive("user:b")}, t0) == Entry::Granted);
    }

    SECTION("a new connection with the same fd is another connection") {
        REQUIRE(gate.enter(1, {7, 1}, {exclusive("user:a")}, t0) == Entry::Granted);
        gate.closeConnection({7, 1});
        CHECK(gate.enter(2, {7, 2}, {}, t0) == Entry::Granted);
    }
}

TEST_CASE("RequestGate refuses a request id that is in use", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(gate.enter(1, connection(1), {}, t0) == Entry::Granted);
    CHECK_THROWS_AS(gate.enter(1, connection(2), {}, t0), std::invalid_argument);
    // The refused call left no trace on its connection.
    CHECK(gate.enter(2, connection(2), {}, t0) == Entry::Granted);
}

TEST_CASE("RequestGate runs shared holders of a key together", "[RequestGate]") {
    RequestGate gate;
    CHECK(enter(gate, 1, {shared("guild:g")}) == Entry::Granted);
    CHECK(enter(gate, 2, {shared("guild:g")}) == Entry::Granted);
    CHECK(enter(gate, 3, {shared("guild:g")}) == Entry::Granted);
}

TEST_CASE("RequestGate keeps different keys independent", "[RequestGate]") {
    RequestGate gate;
    CHECK(enter(gate, 1, {exclusive("guild:g")}) == Entry::Granted);
    CHECK(enter(gate, 2, {exclusive("guild:h")}) == Entry::Granted);
    CHECK(enter(gate, 3, {exclusive("user:g")}) == Entry::Granted);
}

TEST_CASE("RequestGate makes an exclusive request wait for every shared holder", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {shared("guild:g")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {shared("guild:g")}) == Entry::Granted);
    REQUIRE(enter(gate, 3, {exclusive("guild:g")}) == Entry::Waiting);

    gate.release(1);
    CHECK(takeAll(gate).empty());
    gate.release(2);
    CHECK(takeAll(gate) == Ids{3});
}

TEST_CASE("RequestGate makes everyone wait for an exclusive holder", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("guild:g")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {shared("guild:g")}) == Entry::Waiting);
    REQUIRE(enter(gate, 3, {shared("guild:g")}) == Entry::Waiting);
    REQUIRE(enter(gate, 4, {exclusive("guild:g")}) == Entry::Waiting);
    CHECK(takeAll(gate).empty());

    gate.release(1);
    CHECK(takeAll(gate) == Ids{2, 3});
}

TEST_CASE("RequestGate serves a key in arrival order", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
    for (int n = 2; n <= 4; ++n) {
        REQUIRE(enter(gate, n, {exclusive("user:a")}) == Entry::Waiting);
    }
    for (RequestGate::RequestId n = 1; n <= 3; ++n) {
        gate.release(n);
        CHECK(takeAll(gate) == Ids{n + 1});
    }
}

TEST_CASE("RequestGate does not let a stream of readers starve a writer", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {shared("guild:g")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {exclusive("guild:g")}) == Entry::Waiting);

    // Compatible with the holder, but behind the writer.
    CHECK(enter(gate, 3, {shared("guild:g")}) == Entry::Waiting);
    CHECK(enter(gate, 4, {shared("guild:g")}) == Entry::Waiting);

    gate.release(1);
    CHECK(takeAll(gate) == Ids{2});
    CHECK(enter(gate, 5, {shared("guild:g")}) == Entry::Waiting);

    gate.release(2);
    CHECK(takeAll(gate) == Ids{3, 4, 5});
}

TEST_CASE("RequestGate grants two requests that need the same keys in opposite order",
          "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("user:a"), exclusive("user:b")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {exclusive("user:b"), exclusive("user:a")}) == Entry::Waiting);
    REQUIRE(enter(gate, 3, {exclusive("user:a"), exclusive("user:b")}) == Entry::Waiting);

    gate.release(1);
    CHECK(takeAll(gate) == Ids{2});
    gate.release(2);
    CHECK(takeAll(gate) == Ids{3});
    gate.release(3);
    CHECK(gate.empty());
}

TEST_CASE("RequestGate grants a request only once it has all its keys", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("guild:g")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {exclusive("user:a")}) == Entry::Granted);
    REQUIRE(enter(gate, 3, {exclusive("guild:g"), exclusive("user:a")}) == Entry::Waiting);

    gate.release(1);
    CHECK(takeAll(gate).empty());
    // Its place in the free key still counts: nothing overtakes it there.
    CHECK(enter(gate, 4, {shared("guild:g")}) == Entry::Waiting);

    gate.release(2);
    CHECK(takeAll(gate) == Ids{3});
    gate.release(3);
    CHECK(takeAll(gate) == Ids{4});
}

TEST_CASE("RequestGate merges a key given twice, exclusive if either is", "[RequestGate]") {
    RequestGate gate;
    // A caller who targets themselves must not wait for themselves.
    REQUIRE(enter(gate, 1, {exclusive("user:a"), exclusive("user:a")}) == Entry::Granted);
    gate.release(1);
    CHECK(gate.empty());

    REQUIRE(enter(gate, 2, {shared("user:a"), exclusive("user:a")}) == Entry::Granted);
    CHECK(enter(gate, 3, {shared("user:a")}) == Entry::Waiting);
}

TEST_CASE("RequestGate drops the request of a closed connection", "[RequestGate]") {
    RequestGate gate;

    SECTION("waiting: the holder keeps its keys, and those behind move up") {
        REQUIRE(enter(gate, 1, {shared("guild:g")}) == Entry::Granted);
        REQUIRE(enter(gate, 2, {exclusive("guild:g"), exclusive("user:a")}) == Entry::Waiting);
        REQUIRE(enter(gate, 3, {shared("guild:g")}) == Entry::Waiting);
        REQUIRE(enter(gate, 4, {exclusive("guild:g")}) == Entry::Waiting);
        REQUIRE(enter(gate, 5, {exclusive("user:a")}) == Entry::Waiting);

        gate.closeConnection(connection(2));
        // 4 still waits: closing 2 did not release what 1 holds.
        CHECK(takeAll(gate) == Ids{3, 5});
        gate.release(3);
        CHECK(takeAll(gate).empty());
        gate.release(1);
        CHECK(takeAll(gate) == Ids{4});
    }

    SECTION("granted but not taken yet: its keys pass to the next one") {
        REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
        REQUIRE(enter(gate, 2, {exclusive("user:a")}) == Entry::Waiting);
        REQUIRE(enter(gate, 3, {exclusive("user:a")}) == Entry::Waiting);
        gate.release(1);

        gate.closeConnection(connection(2));
        CHECK(takeAll(gate) == Ids{3});
    }

    SECTION("running: it keeps its keys until it is released") {
        REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
        REQUIRE(enter(gate, 2, {exclusive("user:a")}) == Entry::Waiting);

        gate.closeConnection(connection(1));
        CHECK(takeAll(gate).empty());
        gate.release(1);
        CHECK(takeAll(gate) == Ids{2});

        // The same for one that had to wait first.
        REQUIRE(enter(gate, 3, {exclusive("user:a")}) == Entry::Waiting);
        gate.closeConnection(connection(2));
        CHECK(takeAll(gate).empty());
    }

    SECTION("a connection without a request changes nothing") {
        REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
        gate.closeConnection(connection(9));
        CHECK(enter(gate, 2, {exclusive("user:a")}) == Entry::Waiting);
    }
}

TEST_CASE("RequestGate only releases a request that was handed out", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {exclusive("user:a")}) == Entry::Waiting);

    gate.release(99);
    gate.release(2);
    CHECK(takeAll(gate).empty());

    gate.release(1);
    gate.release(1);
    CHECK(takeAll(gate) == Ids{2});
}

TEST_CASE("RequestGate expires a request that waited too long", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {exclusive("user:a")}, t0) == Entry::Waiting);
    REQUIRE(enter(gate, 3, {exclusive("user:a")}, t0 + 1s) == Entry::Waiting);

    // Only checked once the keys are there: no answer before that.
    CHECK_FALSE(gate.takeReady(t0 + 1min).has_value());

    gate.release(1);
    const auto now = t0 + RequestGate::kMaxWait + 1ms;
    const std::optional<RequestGate::Ready> expired = gate.takeReady(now);
    REQUIRE(expired.has_value());
    CHECK(expired->request == 2);
    CHECK(expired->connection == connection(2));
    CHECK(expired->expired);

    // It holds nothing: the next one is granted, and its connection is free.
    const std::optional<RequestGate::Ready> next = gate.takeReady(now);
    REQUIRE(next.has_value());
    CHECK(next->request == 3);
    CHECK_FALSE(next->expired);
    CHECK(gate.enter(4, connection(2), {}, now) == Entry::Granted);
}

TEST_CASE("RequestGate still starts a request that waited exactly the limit", "[RequestGate]") {
    RequestGate gate;
    REQUIRE(enter(gate, 1, {exclusive("user:a")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {exclusive("user:a")}) == Entry::Waiting);
    gate.release(1);
    CHECK(takeAll(gate, t0 + RequestGate::kMaxWait) == Ids{2});
}

TEST_CASE("RequestGate leaves no entry behind", "[RequestGate]") {
    RequestGate gate;
    CHECK(gate.empty());

    REQUIRE(enter(gate, 1, {exclusive("guild:g"), exclusive("user:a")}) == Entry::Granted);
    REQUIRE(enter(gate, 2, {shared("guild:g"), exclusive("user:b")}) == Entry::Waiting);
    REQUIRE(enter(gate, 3, {exclusive("user:a"), exclusive("user:b")}) == Entry::Waiting);
    REQUIRE(enter(gate, 4, {}) == Entry::Granted);
    CHECK_FALSE(gate.empty());

    gate.closeConnection(connection(3)); // dropped while waiting
    gate.release(1);
    CHECK(takeAll(gate) == Ids{2});
    gate.release(2);
    gate.release(4);
    CHECK(gate.empty());
}
