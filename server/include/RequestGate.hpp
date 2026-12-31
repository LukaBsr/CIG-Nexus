#ifndef CIG_NEXUS_REQUEST_GATE_HPP
#define CIG_NEXUS_REQUEST_GATE_HPP

#include "ConnectionId.hpp"
#include "RequestKey.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// Decides when a request may run (docs/architecture/internal-api-executor-design.md
// §4): one request at a time per connection, and across connections, only
// while it holds its keys.
//
// Loop thread only: there is no mutex, and nothing here blocks. It never
// reads the clock and never calls back, so it cannot run a handler from
// inside another one: the loop asks for the next request with takeReady().
//
// A request joins the queue of all its keys in one step and stays in them
// until it is released, so every queue is in the same order. It is granted
// when it is compatible with everything ahead of it in each. The oldest
// request therefore never waits (no deadlock), and nothing overtakes a
// waiting exclusive request (no starvation).
class RequestGate {
  public:
    using Clock = std::chrono::steady_clock;
    using RequestId = std::uint64_t; // chosen by the caller, never reused

    // §6.3: a request that waited longer than this is not started.
    static constexpr std::chrono::seconds kMaxWait{5};

    enum class Entry {
        Granted,        // holds its keys: run it now, then release() it
        Waiting,        // takeReady() returns it later
        ConnectionBusy, // refused, nothing changed
    };

    struct Ready {
        RequestId request;
        ConnectionId connection;
        // Waited more than kMaxWait: do not run it, answer INTERNAL_ERROR. It
        // has already left the gate, so there is nothing to release.
        bool expired;
    };

    // taken_at is when the request was taken from its connection. A key given
    // twice counts once, exclusive if either is.
    //
    // ConnectionBusy means that the connection's previous request is not
    // released yet. The new one cannot queue here, because its keys may
    // depend on the effects of the previous one (IDENTIFY gives the
    // connection its user): keep the frame, and compute its keys later.
    //
    // Throws std::invalid_argument if the id is already in the gate.
    [[nodiscard]] Entry enter(RequestId id, ConnectionId connection, std::vector<RequestKey> keys,
                              Clock::time_point taken_at);

    // The next request that was Waiting and is now granted, or nullopt. Call
    // it until then: releasing or expiring one request can grant others.
    [[nodiscard]] std::optional<Ready> takeReady(Clock::time_point now);

    // The request is complete: gives its keys back. No-op unless enter() or
    // takeReady() handed it out to run.
    void release(RequestId id);

    // Drops the connection's request if it was not handed out to run. One
    // that was keeps its keys until release(): its call may still change
    // state (§5.1).
    void closeConnection(ConnectionId connection);

    // True when no request is in the gate and no key is held.
    bool empty() const;

  private:
    enum class State {
        Waiting, // for at least one key
        Ready,   // holds its keys, in ready_
        Running, // holds its keys, handed out
    };

    struct Request {
        ConnectionId connection;
        std::vector<RequestKey> keys;
        Clock::time_point taken_at;
        std::size_t missing_keys; // places in queues_ not admitted yet
        State state;
    };

    // One request's place in the queue of one key.
    struct Place {
        RequestId request;
        KeyMode mode;
        bool admitted; // compatible with everything ahead
    };
    // The admitted places are always the front of the queue: one exclusive,
    // or any number of shared ones.
    using Queue = std::deque<Place>;

    // Takes the request out of the gate, whatever its state except for
    // ready_, and grants what that unblocks.
    void remove(RequestId id);
    void admitFront(Queue& queue);

    std::unordered_map<RequestId, Request> requests_;
    std::unordered_map<std::string, Queue> queues_;                    // by key name, never empty
    std::map<std::pair<int, std::uint32_t>, RequestId> by_connection_; // fd, generation
    std::deque<RequestId> ready_;
};

#endif // CIG_NEXUS_REQUEST_GATE_HPP
