#include <catch2/catch_test_macros.hpp>

#include "Timers.hpp"

#include <chrono>
#include <stdexcept>
#include <string>

using namespace std::chrono_literals;

namespace {
// Any fixed instant: Timers never reads the clock itself.
const Timers::Clock::time_point t0{1000s};
} // namespace

TEST_CASE("Timers computes the epoll timeout from the earliest deadline, rounded up", "[Timers]") {
    Timers timers;
    CHECK(timers.timeoutUntilNextDeadline(t0) == -1);

    timers.scheduleOnce(t0 + 30s, [] {});
    CHECK(timers.timeoutUntilNextDeadline(t0) == 30000);

    timers.scheduleOnce(t0 + 100ms, [] {});
    CHECK(timers.timeoutUntilNextDeadline(t0) == 100);
    // Rounded down this would be 99 then 0: a wakeup before the deadline,
    // then a spin until it passes.
    CHECK(timers.timeoutUntilNextDeadline(t0 + 1us) == 100);
    CHECK(timers.timeoutUntilNextDeadline(t0 + 99999us) == 1);
    CHECK(timers.timeoutUntilNextDeadline(t0 + 100ms) == 0);
    CHECK(timers.timeoutUntilNextDeadline(t0 + 1s) == 0);
}

TEST_CASE("Timers clamps a far deadline to what epoll_wait() accepts", "[Timers]") {
    Timers timers;
    timers.scheduleOnce(t0 + std::chrono::hours(24 * 365), [] {});
    CHECK(timers.timeoutUntilNextDeadline(t0) > 0);
}

TEST_CASE("Timers runs due timers once, in deadline order", "[Timers]") {
    Timers timers;
    std::string order;
    timers.scheduleOnce(t0 + 3ms, [&] { order += "c"; });
    timers.scheduleOnce(t0 + 1ms, [&] { order += "a"; });
    timers.scheduleOnce(t0 + 2ms, [&] { order += "b"; });
    timers.scheduleOnce(t0 + 1s, [&] { order += "later"; });

    timers.runDue(t0);
    CHECK(order.empty());
    timers.runDue(t0 + 3ms);
    CHECK(order == "abc");
    timers.runDue(t0 + 3ms);
    CHECK(order == "abc");
}

TEST_CASE("Timers keeps a repeating timer start-to-start", "[Timers]") {
    Timers timers;
    int runs = 0;
    timers.scheduleRepeating(t0 + 30s, 30s, [&] { ++runs; });

    // Noticed 200 ms late: the next deadline is still t0 + 60s.
    timers.runDue(t0 + 30s + 200ms);
    CHECK(runs == 1);
    CHECK(timers.timeoutUntilNextDeadline(t0 + 30s + 200ms) == 29800);
    timers.runDue(t0 + 60s);
    CHECK(runs == 2);
}

TEST_CASE("Timers skips the occurrences missed during a long block", "[Timers]") {
    Timers timers;
    int runs = 0;
    timers.scheduleRepeating(t0 + 1s, 1s, [&] { ++runs; });

    timers.runDue(t0 + 5s + 500ms);
    CHECK(runs == 1);
    CHECK(timers.timeoutUntilNextDeadline(t0 + 5s + 500ms) == 500);
}

TEST_CASE("Timers lets callbacks schedule and cancel, their own timer included", "[Timers]") {
    Timers timers;
    int repeats = 0;
    int chained = 0;
    int cancelled = 0;

    Timers::Id self = 0;
    self = timers.scheduleRepeating(t0, 1ms, [&] {
        ++repeats;
        timers.cancel(self);
        // Already due, but must wait for the next runDue() call.
        timers.scheduleOnce(t0, [&] { ++chained; });
    });
    const Timers::Id victim = timers.scheduleOnce(t0 + 2ms, [&] { ++cancelled; });
    timers.scheduleOnce(t0 + 1ms, [&] { timers.cancel(victim); });

    timers.runDue(t0 + 5ms);
    CHECK(repeats == 1);
    CHECK(chained == 0);
    CHECK(cancelled == 0);

    timers.runDue(t0 + 5ms);
    CHECK(repeats == 1);
    CHECK(chained == 1);
    CHECK(timers.timeoutUntilNextDeadline(t0 + 5ms) == -1);
}

TEST_CASE("Timers rejects a repeating interval that is not positive", "[Timers]") {
    Timers timers;
    CHECK_THROWS_AS(timers.scheduleRepeating(t0, 0ms, [] {}), std::invalid_argument);
}
