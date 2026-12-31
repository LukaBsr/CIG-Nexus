#include "protocol/InternalCallExecutor.hpp"

#include "util/LogSanitizer.hpp"

#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace protocol {

namespace {

// One write per line, since several workers can log at the same time.
void logThrown(InternalCallExecutor::RequestId id, std::string_view reason) {
    std::cerr << "Internal call error (request=" + std::to_string(id) +
                     "): " + util::sanitizeForLog(reason, util::kMaxLoggedErrorBytes) + "\n"
              << std::flush;
}

} // namespace

InternalCallExecutor::InternalCallExecutor(http::InternalApiClient& client, Options options,
                                           std::function<void()> on_completion)
    : client_(client), options_(std::move(options)), on_completion_(std::move(on_completion)) {
    if (options_.threads == 0 || options_.queue_capacity == 0) {
        throw std::invalid_argument("InternalCallExecutor needs a thread and a queue slot");
    }
    if (!options_.now || !on_completion_) {
        throw std::invalid_argument("InternalCallExecutor needs a clock and a completion callback");
    }
}

InternalCallExecutor::~InternalCallExecutor() {
    stop();
}

void InternalCallExecutor::start() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || !workers_.empty()) {
            return;
        }
    }
    workers_.reserve(options_.threads);
    for (std::size_t i = 0; i < options_.threads; ++i) {
        workers_.emplace_back(&InternalCallExecutor::workerLoop, this);
    }
}

void InternalCallExecutor::stop() {
    {
        // Declared before the lock, so the calls are destroyed after it is
        // released, and before the wait below.
        std::deque<QueuedCall> discarded;
        const std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        discarded.swap(queue_);
    }
    work_available_.notify_all();
    for (std::thread& worker : workers_) {
        worker.join();
    }
    workers_.clear();
}

bool InternalCallExecutor::submit(RequestId id, std::unique_ptr<InternalCall> call,
                                  Clock::time_point start_before) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || queue_.size() >= options_.queue_capacity) {
            return false;
        }
        queue_.push_back({id, std::move(call), start_before});
    }
    work_available_.notify_one();
    return true;
}

bool InternalCallExecutor::submitToFront(RequestId id, std::unique_ptr<InternalCall> call) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return false;
        }
        queue_.push_front({id, std::move(call), std::nullopt});
    }
    work_available_.notify_one();
    return true;
}

std::vector<InternalCallExecutor::Completion> InternalCallExecutor::drainCompletions() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return std::exchange(completions_, {});
}

void InternalCallExecutor::workerLoop() {
    while (std::optional<QueuedCall> next = takeNext()) {
        const Outcome outcome = execute(*next);
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            completions_.push_back({next->id, std::move(next->call), outcome});
        }
        on_completion_();
    }
}

std::optional<InternalCallExecutor::QueuedCall> InternalCallExecutor::takeNext() {
    std::unique_lock<std::mutex> lock(mutex_);
    work_available_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
    if (stopping_) {
        return std::nullopt;
    }
    std::optional<QueuedCall> next(std::move(queue_.front()));
    queue_.pop_front();
    return next;
}

InternalCallExecutor::Outcome InternalCallExecutor::execute(const QueuedCall& queued) {
    if (queued.start_before && options_.now() > *queued.start_before) {
        return Outcome::Expired;
    }
    try {
        queued.call->run(client_);
        return Outcome::Done;
    } catch (const std::exception& e) {
        logThrown(queued.id, e.what());
    } catch (...) {
        logThrown(queued.id, "not a std::exception");
    }
    return Outcome::Threw;
}

} // namespace protocol
