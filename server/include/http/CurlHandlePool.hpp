#ifndef CIG_NEXUS_HTTP_CURL_HANDLE_POOL_HPP
#define CIG_NEXUS_HTTP_CURL_HANDLE_POOL_HPP

#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

#include <curl/curl.h>

namespace http {

// Idle libcurl easy handles, kept so that their open connections can be
// reused. Thread-safe: libcurl allows a handle to move between threads as
// long as only one uses it at a time, and a Lease is that one user.
//
// A handle is created only when none is idle, so the pool never owns more
// handles than the peak number of leases held at once.
//
// Must be destroyed before curl_global_cleanup(), and after every Lease.
class CurlHandlePool {
  public:
    struct Return {
        CurlHandlePool* pool;
        void operator()(CURL* handle) const noexcept { pool->release(handle); }
    };
    // Exclusive use of one handle, given back when it goes out of scope.
    using Lease = std::unique_ptr<CURL, Return>;

    CurlHandlePool() = default;
    ~CurlHandlePool();

    CurlHandlePool(const CurlHandlePool&) = delete;
    CurlHandlePool& operator=(const CurlHandlePool&) = delete;

    // The handle still has the options of its previous use: call
    // curl_easy_reset() first. Null if libcurl cannot create one.
    [[nodiscard]] Lease acquire();

    std::size_t idleCount() const;

  private:
    void release(CURL* handle) noexcept;

    mutable std::mutex mutex_;
    std::vector<CURL*> idle_;
    std::size_t created_ = 0;
};

} // namespace http

#endif // CIG_NEXUS_HTTP_CURL_HANDLE_POOL_HPP
