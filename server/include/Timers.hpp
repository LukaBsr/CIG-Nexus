#ifndef CIG_NEXUS_TIMERS_HPP
#define CIG_NEXUS_TIMERS_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <vector>

// docs/architecture/event-loop-design.md §4: the event loop's timers, a
// short list of deadlines the epoll_wait() timeout is computed from. Loop
// thread only. Every function takes the current time instead of reading the
// clock, so tests can drive it with made-up times.
class Timers {
  public:
    using Clock = std::chrono::steady_clock;
    using Callback = std::function<void()>;
    using Id = std::uint64_t;

    Id scheduleOnce(Clock::time_point deadline, Callback callback);

    // Fires at `first`, then every `interval` after the scheduled time (not
    // after the callback finished), so a slow callback does not stretch the
    // cadence. Occurrences missed while the loop was busy are skipped, not
    // replayed one after the other. Throws std::invalid_argument for an
    // interval that is not positive.
    Id scheduleRepeating(Clock::time_point first, Clock::duration interval, Callback callback);

    // No-op for an id that already fired (one-shot) or was cancelled. Safe
    // from inside a callback, including the timer's own.
    void cancel(Id id);

    // Milliseconds until the earliest deadline, rounded up so the loop never
    // wakes just before it and spins; 0 if one is already due; -1 (wait
    // without limit) if there is none.
    int timeoutUntilNextDeadline(Clock::time_point now) const;

    // Runs every timer whose deadline is at or before `now`, once each, in
    // deadline order. A timer scheduled by one of the callbacks waits for the
    // next call, even if it is already due.
    void runDue(Clock::time_point now);

  private:
    struct Entry {
        Id id;
        Clock::time_point deadline;
        Clock::duration interval; // zero for a one-shot
        Callback callback;
    };

    std::vector<Entry>::iterator find(Id id);

    std::vector<Entry> entries_;
    Id next_id_ = 1;
};

#endif // CIG_NEXUS_TIMERS_HPP
