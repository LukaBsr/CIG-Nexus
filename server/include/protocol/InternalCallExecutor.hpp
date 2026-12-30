#ifndef CIG_NEXUS_PROTOCOL_INTERNAL_CALL_EXECUTOR_HPP
#define CIG_NEXUS_PROTOCOL_INTERNAL_CALL_EXECUTOR_HPP

#include "protocol/InternalCall.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace protocol {

// Runs InternalCall::run() on a small thread pool and hands each call back to
// the event loop (docs/architecture/internal-api-executor-design.md §7). It
// knows nothing about connections, sessions or messages, and never calls
// finish(): that is the job of whoever drains the completions.
//
// Every accepted call comes back from drainCompletions() exactly once, unless
// stop() discarded it before it started. Calls start in the order they were
// submitted but can complete in any order. A failed call is never retried
// (§6.3): not every write can be repeated safely.
class InternalCallExecutor {
  public:
    using Clock = std::chrono::steady_clock;
    // Chosen by the caller and given back unchanged.
    using RequestId = std::uint64_t;

    struct Options {
        std::size_t threads = 4;           // §7.1
        std::size_t queue_capacity = 1024; // §7.2, calls waiting for a worker
        // Called on worker threads. Tests replace it.
        std::function<Clock::time_point()> now = Clock::now;
    };

    enum class Outcome {
        Done,    // run() returned, finish() may be called
        Expired, // no worker was free in time, run() was not called
        Threw,   // run() threw, which has been logged
    };

    // Call finish() only on a Done call: the others have no result to give it.
    struct Completion {
        RequestId id;
        std::unique_ptr<InternalCall> call;
        Outcome outcome;
    };

    // `client` is used by all workers at once. `on_completion` is called on a
    // worker thread, with no lock held, after each completion becomes visible
    // to drainCompletions(): LoopWaker::notify() in the server. It must not
    // throw. Both must outlive the executor.
    //
    // Throws std::invalid_argument for zero threads, a zero capacity or an
    // empty function.
    InternalCallExecutor(http::InternalApiClient& client, Options options,
                         std::function<void()> on_completion);
    ~InternalCallExecutor();

    InternalCallExecutor(const InternalCallExecutor&) = delete;
    InternalCallExecutor& operator=(const InternalCallExecutor&) = delete;

    // start() and stop() belong to the thread that owns the executor. The
    // other functions are thread-safe and never wait for a call.

    // Starts the workers. A second call is a no-op, and so is a call after
    // stop(), which is final.
    void start();

    // Discards the calls not started, then waits for the running ones: up to
    // one HTTP timeout per request they still make. Their completions can
    // still be drained afterwards. Safe to call without start(), and more than
    // once.
    void stop();

    // Queues a call (never null), which comes back Expired if no worker has
    // picked it up by `start_before`. Returns false, and destroys the call, if
    // the queue is full or stop() was called.
    [[nodiscard]] bool submit(RequestId id, std::unique_ptr<InternalCall> call,
                              Clock::time_point start_before);

    // For the revocation poll (§8.3): the call goes ahead of all those
    // waiting, even if the queue is full, and never expires. Nothing bounds
    // these calls, so the caller must limit how many it has in flight. Returns
    // false, and destroys the call, only if stop() was called.
    [[nodiscard]] bool submitToFront(RequestId id, std::unique_ptr<InternalCall> call);

    // Returns and clears the completions since the last call, oldest first.
    std::vector<Completion> drainCompletions();

  private:
    struct QueuedCall {
        RequestId id;
        std::unique_ptr<InternalCall> call;
        std::optional<Clock::time_point> start_before; // unset: never expires
    };

    void workerLoop();
    // Waits for a call. Empty once stop() was called.
    std::optional<QueuedCall> takeNext();
    Outcome execute(const QueuedCall& queued);

    http::InternalApiClient& client_;
    const Options options_;
    const std::function<void()> on_completion_;
    std::vector<std::thread> workers_; // start() and stop() only

    std::mutex mutex_; // guards everything below
    std::condition_variable work_available_;
    std::deque<QueuedCall> queue_;
    std::vector<Completion> completions_;
    bool stopping_ = false;
};

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_INTERNAL_CALL_EXECUTOR_HPP
