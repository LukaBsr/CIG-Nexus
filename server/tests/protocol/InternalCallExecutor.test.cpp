#include <catch2/catch_test_macros.hpp>

#include "../CapturedStderr.hpp"
#include "../http/GatedInternalApiClient.hpp"
#include "LoopWaker.hpp"
#include "protocol/CallThen.hpp"
#include "protocol/InternalCallExecutor.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

// docs/architecture/internal-api-executor-design.md §12.1. No test waits for a
// guessed duration: a held call says when it has started, and the LoopWaker
// says when a completion is ready. The timeouts below are only reached by a
// test that fails.

namespace {

using protocol::callThen;
using protocol::InternalCall;
using protocol::InternalCallExecutor;
using protocol::Message;
using protocol::Requester;
using Clock = InternalCallExecutor::Clock;
using Completion = InternalCallExecutor::Completion;
using Outcome = InternalCallExecutor::Outcome;
using RequestId = InternalCallExecutor::RequestId;
using UnreadCounts = std::optional<std::vector<http::WireUnreadCount>>;

constexpr auto kNoDeadline = Clock::time_point::max();
constexpr auto kTestTimeout = std::chrono::seconds(10);

// A clock that moves only when told to. Read by the workers.
class ManualClock {
  public:
    Clock::time_point now() const { return Clock::time_point(Clock::duration(ticks_.load())); }
    void advance(Clock::duration by) { ticks_ += by.count(); }

  private:
    std::atomic<Clock::rep> ticks_{0};
};

// A call to fetchUnreadCounts(user_id) whose finish() returns one message,
// with that user_id as its type.
std::unique_ptr<InternalCall> callFor(const std::string& user_id) {
    return callThen(&http::InternalApiClient::fetchUnreadCounts, std::tuple{user_id},
                    [](const Requester&, const UnreadCounts& counts) {
                        Message reply;
                        reply.type = counts.value().at(0).peer_id;
                        return std::vector<Message>{reply};
                    });
}

std::string finish(const Completion& completion) {
    return completion.call->finish(Requester{}).at(0).type;
}

// The test thread plays the event loop: it sleeps on the waker's fd and drains
// the completions when a worker wakes it.
class ExecutorFixture {
  public:
    explicit ExecutorFixture(std::size_t threads, std::size_t capacity = 1024)
        : executor(client, {threads, capacity, [this] { return clock.now(); }},
                   [this] { waker_.notify(); }) {
        executor.start();
    }

    // Also runs when a REQUIRE fails: a held call would block the join.
    ~ExecutorFixture() { client.release(); }

    ExecutorFixture(const ExecutorFixture&) = delete;
    ExecutorFixture& operator=(const ExecutorFixture&) = delete;

    std::vector<Completion> waitForCompletions(std::size_t count) {
        std::vector<Completion> all;
        while (all.size() < count) {
            pollfd ready{waker_.fd(), POLLIN, 0};
            REQUIRE(::poll(&ready, 1, std::chrono::milliseconds(kTestTimeout).count()) == 1);
            waker_.drain();
            std::vector<Completion> drained = executor.drainCompletions();
            std::move(drained.begin(), drained.end(), std::back_inserter(all));
        }
        REQUIRE(all.size() == count);
        return all;
    }

    // Occupies one worker until client.release().
    void holdOneWorker(RequestId id, const std::string& user_id) {
        client.hold();
        const std::size_t already_entered = client.entered().size();
        REQUIRE(executor.submit(id, callFor(user_id), kNoDeadline));
        REQUIRE(client.waitUntilEntered(already_entered + 1));
    }

  private:
    // Declared first: it must outlive the threads that notify it.
    LoopWaker waker_;

  public:
    ManualClock clock;
    test_helpers::GatedInternalApiClient client;
    InternalCallExecutor executor;
};

} // namespace

TEST_CASE("InternalCallExecutor makes a completion available before it reports it",
          "[InternalCallExecutor]") {
    test_helpers::GatedInternalApiClient client;
    std::promise<std::vector<Completion>> reported;
    InternalCallExecutor* self = nullptr;
    // Drains from inside the callback, which would also deadlock if it were
    // called with the executor's mutex held.
    InternalCallExecutor executor(client, {},
                                  [&] { reported.set_value(self->drainCompletions()); });
    self = &executor;
    executor.start();

    REQUIRE(executor.submit(7, callFor("u_alice"), kNoDeadline));

    auto future = reported.get_future();
    REQUIRE(future.wait_for(kTestTimeout) == std::future_status::ready);
    const std::vector<Completion> completions = future.get();
    REQUIRE(completions.size() == 1);
    CHECK(completions[0].id == 7);
    CHECK(completions[0].outcome == Outcome::Done);
    CHECK(finish(completions[0]) == "u_alice");
    CHECK(executor.drainCompletions().empty());
}

TEST_CASE("InternalCallExecutor runs a call on a worker and leaves finish() to the draining thread",
          "[InternalCallExecutor]") {
    ExecutorFixture loop(4);
    std::atomic<int> finished{0};
    std::thread::id finished_on;

    REQUIRE(loop.executor.submit(
        1,
        callThen([](http::InternalApiClient&) { return std::this_thread::get_id(); },
                 [&](const Requester&, const std::thread::id& ran_on) {
                     ++finished;
                     finished_on = std::this_thread::get_id();
                     CHECK(ran_on != finished_on);
                     return std::vector<Message>{};
                 }),
        kNoDeadline));
    const std::vector<Completion> completions = loop.waitForCompletions(1);
    loop.executor.stop(); // no worker is left that could still call finish()

    REQUIRE(finished == 0);
    static_cast<void>(completions[0].call->finish(Requester{}));
    CHECK(finished == 1);
    CHECK(finished_on == std::this_thread::get_id());
}

TEST_CASE("InternalCallExecutor runs as many calls at once as it has threads",
          "[InternalCallExecutor]") {
    ExecutorFixture loop(2);
    loop.client.hold();
    REQUIRE(loop.executor.submit(1, callFor("u_1"), kNoDeadline));
    REQUIRE(loop.executor.submit(2, callFor("u_2"), kNoDeadline));
    REQUIRE(loop.executor.submit(3, callFor("u_3"), kNoDeadline));

    // Both are inside the client, and neither can have returned.
    REQUIRE(loop.client.waitUntilEntered(2));
    CHECK(loop.executor.drainCompletions().empty());

    loop.client.release();
    static_cast<void>(loop.waitForCompletions(3));
    CHECK(loop.client.peakConcurrency() == 2);
}

TEST_CASE("InternalCallExecutor delivers a fast call while a slow one is still running",
          "[InternalCallExecutor]") {
    ExecutorFixture loop(2);
    loop.holdOneWorker(1, "u_slow");
    REQUIRE(loop.executor.submit(
        2,
        callThen([](http::InternalApiClient&) { return true; },
                 [](const Requester&, const bool&) { return std::vector<Message>{}; }),
        kNoDeadline));

    CHECK(loop.waitForCompletions(1)[0].id == 2);

    loop.client.release();
    CHECK(loop.waitForCompletions(1)[0].id == 1);
}

TEST_CASE("InternalCallExecutor refuses a call when its queue is full", "[InternalCallExecutor]") {
    ExecutorFixture loop(1, 1);
    loop.holdOneWorker(1, "u_running"); // running, so not in the queue
    REQUIRE(loop.executor.submit(2, callFor("u_waiting"), kNoDeadline));

    CHECK_FALSE(loop.executor.submit(3, callFor("u_refused"), kNoDeadline));

    loop.client.release();
    const std::vector<Completion> completions = loop.waitForCompletions(2);
    CHECK(completions[0].id == 1);
    CHECK(completions[1].id == 2);
    CHECK(loop.client.entered() == std::vector<std::string>{"u_running", "u_waiting"});

    // There is room again.
    REQUIRE(loop.executor.submit(4, callFor("u_later"), kNoDeadline));
    CHECK(loop.waitForCompletions(1)[0].id == 4);
}

TEST_CASE("InternalCallExecutor expires a call that waited past its deadline",
          "[InternalCallExecutor]") {
    ExecutorFixture loop(1);
    const auto deadline = loop.clock.now() + std::chrono::seconds(5);
    loop.client.hold();
    REQUIRE(loop.executor.submit(1, callFor("u_running"), deadline));
    REQUIRE(loop.client.waitUntilEntered(1));
    REQUIRE(loop.executor.submit(2, callFor("u_late"), deadline));
    REQUIRE(loop.executor.submit(3, callFor("u_on_time"), deadline + Clock::duration(1)));

    // One tick past the first deadline, exactly on the second one.
    loop.clock.advance(std::chrono::seconds(5) + Clock::duration(1));
    // The deadline is only checked when a worker picks the call up.
    CHECK(loop.executor.drainCompletions().empty());
    loop.client.release();

    const std::vector<Completion> completions = loop.waitForCompletions(3);
    // It had started in time: a deadline never cuts a running call short.
    CHECK(completions[0].id == 1);
    CHECK(completions[0].outcome == Outcome::Done);
    CHECK(completions[1].id == 2);
    CHECK(completions[1].outcome == Outcome::Expired);
    CHECK(completions[1].call != nullptr);
    CHECK(completions[2].id == 3);
    CHECK(completions[2].outcome == Outcome::Done);
    CHECK(loop.client.entered() == std::vector<std::string>{"u_running", "u_on_time"});
}

TEST_CASE("InternalCallExecutor reports a call that threw and keeps its worker",
          "[InternalCallExecutor]") {
    const test_helpers::CapturedStderr log; // outlives the workers
    ExecutorFixture loop(1);
    const auto ignore = [](const Requester&, const int&) { return std::vector<Message>{}; };
    REQUIRE(loop.executor.submit(
        1,
        callThen([](http::InternalApiClient&) -> int { throw std::runtime_error("no\nluck"); },
                 ignore),
        kNoDeadline));
    REQUIRE(loop.executor.submit(
        2, callThen([](http::InternalApiClient&) -> int { throw 42; }, ignore), kNoDeadline));
    REQUIRE(loop.executor.submit(3, callFor("u_alice"), kNoDeadline));

    const std::vector<Completion> completions = loop.waitForCompletions(3);
    loop.executor.stop();

    CHECK(completions[0].outcome == Outcome::Threw);
    CHECK(completions[1].outcome == Outcome::Threw);
    REQUIRE(completions[2].outcome == Outcome::Done);
    CHECK(finish(completions[2]) == "u_alice");
    CHECK(log.text() == "Internal call error (request=1): no\\nluck\n"
                        "Internal call error (request=2): not a std::exception\n");
}

TEST_CASE("InternalCallExecutor::stop() discards waiting calls and waits for the running one",
          "[InternalCallExecutor]") {
    ExecutorFixture loop(1);
    loop.holdOneWorker(1, "u_running");

    // Set when the waiting call is destroyed: stop() has begun, and is about
    // to wait for the running call, which is still held.
    std::promise<void> discarded;
    std::shared_ptr<void> sentinel(nullptr, [&](void*) { discarded.set_value(); });
    REQUIRE(loop.executor.submit(
        2,
        callThen([sentinel](http::InternalApiClient&) { return sentinel != nullptr; },
                 [](const Requester&, const bool&) { return std::vector<Message>{}; }),
        kNoDeadline));
    sentinel.reset();

    std::thread stopper([&] { loop.executor.stop(); });
    const auto status = discarded.get_future().wait_for(kTestTimeout);
    const bool nothing_completed = loop.executor.drainCompletions().empty();
    const bool refused = !loop.executor.submit(3, callFor("u_too_late"), kNoDeadline) &&
                         !loop.executor.submitToFront(4, callFor("u_too_late"));
    loop.client.release();
    stopper.join(); // before any assertion that could leave it running

    CHECK(status == std::future_status::ready);
    CHECK(nothing_completed);
    CHECK(refused);

    // The running call's completion is there as soon as stop() has returned.
    const std::vector<Completion> completions = loop.executor.drainCompletions();
    REQUIRE(completions.size() == 1);
    CHECK(completions[0].id == 1);
    CHECK(finish(completions[0]) == "u_running");
    CHECK(loop.client.entered() == std::vector<std::string>{"u_running"});

    loop.executor.stop();
    loop.executor.start(); // stop() is final
    CHECK_FALSE(loop.executor.submit(5, callFor("u_too_late"), kNoDeadline));
}

TEST_CASE("InternalCallExecutor can be stopped with calls queued and never started",
          "[InternalCallExecutor]") {
    test_helpers::GatedInternalApiClient client;
    int reported = 0;
    InternalCallExecutor executor(client, {}, [&] { ++reported; });
    REQUIRE(executor.submit(1, callFor("u_alice"), kNoDeadline));

    executor.stop();

    CHECK(executor.drainCompletions().empty());
    CHECK(client.entered().empty());
    CHECK(reported == 0);
}

TEST_CASE("InternalCallExecutor runs a call submitted to the front first, even when it is full",
          "[InternalCallExecutor]") {
    ExecutorFixture loop(1, 1);
    loop.holdOneWorker(1, "u_running");
    REQUIRE(loop.executor.submit(2, callFor("u_waiting"), kNoDeadline));
    REQUIRE_FALSE(loop.executor.submit(3, callFor("u_refused"), kNoDeadline));

    REQUIRE(loop.executor.submitToFront(4, callFor("u_front")));
    loop.clock.advance(std::chrono::hours(1)); // it has no deadline
    loop.client.release();

    const std::vector<Completion> completions = loop.waitForCompletions(3);
    CHECK(completions[1].id == 4);
    CHECK(completions[1].outcome == Outcome::Done);
    CHECK(completions[2].id == 2);
    CHECK(loop.client.entered() == std::vector<std::string>{"u_running", "u_front", "u_waiting"});
}

TEST_CASE("InternalCallExecutor completes many concurrent calls exactly once each",
          "[InternalCallExecutor]") {
    constexpr RequestId kCalls = 1000;
    ExecutorFixture loop(4);

    std::vector<Completion> completions;
    for (RequestId id = 0; id < kCalls; ++id) {
        REQUIRE(loop.executor.submit(id, callFor("u_" + std::to_string(id)), kNoDeadline));
        // Drain while the workers are busy, as the loop does.
        for (Completion& completion : loop.executor.drainCompletions()) {
            completions.push_back(std::move(completion));
        }
    }
    for (Completion& completion : loop.waitForCompletions(kCalls - completions.size())) {
        completions.push_back(std::move(completion));
    }

    std::set<RequestId> ids;
    std::size_t mismatched = 0;
    for (const Completion& completion : completions) {
        ids.insert(completion.id);
        // Each result went to the call that asked for it.
        if (completion.outcome != Outcome::Done ||
            finish(completion) != "u_" + std::to_string(completion.id)) {
            ++mismatched;
        }
    }
    CHECK(completions.size() == kCalls);
    CHECK(ids.size() == kCalls);
    CHECK(mismatched == 0);
    CHECK(loop.client.peakConcurrency() <= 4);
}

TEST_CASE("InternalCallExecutor::stop() returns every call it ran and no other",
          "[InternalCallExecutor]") {
    constexpr RequestId kCalls = 500;
    ExecutorFixture loop(4);
    for (RequestId id = 0; id < kCalls; ++id) {
        REQUIRE(loop.executor.submit(id, callFor("u_" + std::to_string(id)), kNoDeadline));
    }

    loop.executor.stop(); // somewhere in the middle of them

    std::multiset<std::string> completed;
    for (const Completion& completion : loop.executor.drainCompletions()) {
        completed.insert(finish(completion));
    }
    const std::vector<std::string> entered = loop.client.entered();
    CHECK(completed == std::multiset<std::string>(entered.begin(), entered.end()));
}

TEST_CASE("InternalCallExecutor rejects options it cannot work with", "[InternalCallExecutor]") {
    test_helpers::GatedInternalApiClient client;
    const auto build = [&](InternalCallExecutor::Options options,
                           std::function<void()> on_completion) {
        const InternalCallExecutor executor(client, std::move(options), std::move(on_completion));
    };

    CHECK_NOTHROW(build({}, [] {}));
    CHECK_THROWS_AS(build({0, 1, Clock::now}, [] {}), std::invalid_argument);
    CHECK_THROWS_AS(build({1, 0, Clock::now}, [] {}), std::invalid_argument);
    CHECK_THROWS_AS(build({1, 1, {}}, [] {}), std::invalid_argument);
    CHECK_THROWS_AS(build({}, {}), std::invalid_argument);
}
