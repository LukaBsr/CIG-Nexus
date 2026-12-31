#ifndef CIG_NEXUS_TESTS_HTTP_GATED_INTERNAL_API_CLIENT_HPP
#define CIG_NEXUS_TESTS_HTTP_GATED_INTERNAL_API_CLIENT_HPP

#include "FakeInternalApiClient.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace test_helpers {

// A fake whose fetchUnreadCounts() can be held and released on demand
// (docs/architecture/internal-api-executor-design.md §12.4), so a test decides
// when a call completes instead of guessing how long it takes. Thread-safe for
// that method; the others are the plain fake's.
//
// The answer carries the user_id it was asked for, as a peer_id, so a test can
// tell which request a result belongs to.
//
// A test that holds calls must release() them before it joins the threads that
// make them, on a failed assertion too: do it in a destructor.
class GatedInternalApiClient : public FakeInternalApiClient {
  public:
    // From now on every call waits inside the client until release().
    void hold() {
        const std::lock_guard<std::mutex> lock(mutex_);
        held_ = true;
    }

    void release() {
        const std::lock_guard<std::mutex> lock(mutex_);
        held_ = false;
        changed_.notify_all();
    }

    // Returns once `count` calls have entered the client since it was created,
    // or false if that takes 10 s, which only a broken test does.
    [[nodiscard]] bool waitUntilEntered(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(10),
                                 [&] { return entered_.size() >= count; });
    }

    // The user_id of every call so far, in the order they entered.
    std::vector<std::string> entered() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return entered_;
    }

    // The most calls that were inside the client at the same time.
    std::size_t peakConcurrency() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return peak_;
    }

    std::optional<std::vector<http::WireUnreadCount>>
    fetchUnreadCounts(const std::string& user_id) override {
        std::unique_lock<std::mutex> lock(mutex_);
        entered_.push_back(user_id);
        peak_ = std::max(peak_, ++inside_);
        changed_.notify_all();
        changed_.wait(lock, [this] { return !held_; });
        --inside_;
        return std::vector<http::WireUnreadCount>{{user_id, 1}};
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool held_ = false;
    std::size_t inside_ = 0;
    std::size_t peak_ = 0;
    std::vector<std::string> entered_;
};

} // namespace test_helpers

#endif // CIG_NEXUS_TESTS_HTTP_GATED_INTERNAL_API_CLIENT_HPP
