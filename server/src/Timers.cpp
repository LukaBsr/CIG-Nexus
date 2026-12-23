#include "Timers.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

Timers::Id Timers::scheduleOnce(Clock::time_point deadline, Callback callback) {
    entries_.push_back({next_id_, deadline, Clock::duration::zero(), std::move(callback)});
    return next_id_++;
}

Timers::Id Timers::scheduleRepeating(Clock::time_point first, Clock::duration interval,
                                     Callback callback) {
    if (interval <= Clock::duration::zero()) {
        throw std::invalid_argument("Repeating timer interval must be positive");
    }
    entries_.push_back({next_id_, first, interval, std::move(callback)});
    return next_id_++;
}

void Timers::cancel(Id id) {
    const auto it = find(id);
    if (it != entries_.end()) {
        entries_.erase(it);
    }
}

int Timers::timeoutUntilNextDeadline(Clock::time_point now) const {
    if (entries_.empty()) {
        return -1;
    }
    const auto earliest =
        std::min_element(entries_.begin(), entries_.end(),
                         [](const Entry& a, const Entry& b) { return a.deadline < b.deadline; });
    if (earliest->deadline <= now) {
        return 0;
    }
    const auto wait = std::chrono::ceil<std::chrono::milliseconds>(earliest->deadline - now);
    return static_cast<int>(std::min<std::int64_t>(wait.count(), std::numeric_limits<int>::max()));
}

void Timers::runDue(Clock::time_point now) {
    // Ids, not iterators: a callback may schedule or cancel timers, which
    // moves or removes entries.
    std::vector<std::pair<Clock::time_point, Id>> due;
    for (const Entry& entry : entries_) {
        if (entry.deadline <= now) {
            due.emplace_back(entry.deadline, entry.id);
        }
    }
    std::sort(due.begin(), due.end());

    for (const auto& [deadline, id] : due) {
        const auto it = find(id);
        if (it == entries_.end()) {
            continue; // cancelled by an earlier callback of this call
        }

        // Rescheduled or removed before the callback runs, so a callback
        // that cancels its own timer has the last word.
        if (it->interval > Clock::duration::zero()) {
            const auto missed = (now - it->deadline) / it->interval;
            it->deadline += (missed + 1) * it->interval;
            const Callback callback = it->callback;
            callback();
        } else {
            const Callback callback = std::move(it->callback);
            entries_.erase(it);
            callback();
        }
    }
}

std::vector<Timers::Entry>::iterator Timers::find(Id id) {
    return std::find_if(entries_.begin(), entries_.end(),
                        [id](const Entry& entry) { return entry.id == id; });
}
