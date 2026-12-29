#include "http/CurlHandlePool.hpp"

namespace http {

CurlHandlePool::~CurlHandlePool() {
    for (CURL* handle : idle_) {
        curl_easy_cleanup(handle);
    }
}

CurlHandlePool::Lease CurlHandlePool::acquire() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!idle_.empty()) {
        // Last in, first out: the most recently used handle is the one whose
        // connection is most likely still open.
        CURL* handle = idle_.back();
        idle_.pop_back();
        return Lease(handle, Return{this});
    }

    // Room for every handle that exists, so that release() never allocates.
    idle_.reserve(created_ + 1);
    CURL* handle = curl_easy_init();
    if (handle) {
        ++created_;
    }
    return Lease(handle, Return{this});
}

std::size_t CurlHandlePool::idleCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return idle_.size();
}

void CurlHandlePool::release(CURL* handle) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    idle_.push_back(handle);
}

} // namespace http
