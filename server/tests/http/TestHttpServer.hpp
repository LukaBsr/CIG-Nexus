#ifndef CIG_NEXUS_TESTS_HTTP_TEST_HTTP_SERVER_HPP
#define CIG_NEXUS_TESTS_HTTP_TEST_HTTP_SERVER_HPP

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace test_helpers {

// A real, minimal HTTP/1.1 server bound to 127.0.0.1 on an OS-assigned
// port, used to exercise CurlInternalApiClient's actual request/response
// handling, the same "real sockets over mocks" approach already used by
// Connection.test.cpp's make_tcp_pair. Every accepted request gets the same
// canned status/body; requests are recorded for assertions, before they are
// answered. Each accepted connection is served on its own thread.
class TestHttpServer {
  public:
    struct RecordedRequest {
        std::string method;
        std::string path;
        std::string body;
        std::string internal_secret_header; // empty if not sent
        bool has_content_type_json = false;
        bool connection_close = false; // the client sent "Connection: close"
    };

    // Close: one request per connection, answered with "Connection: close".
    // KeepAlive: a connection serves requests until the client closes it or
    // sends "Connection: close", or closeConnections() is called.
    enum class Mode { Close, KeepAlive };

    TestHttpServer(int response_status, std::string response_body, Mode mode = Mode::Close);
    ~TestHttpServer();

    TestHttpServer(const TestHttpServer&) = delete;
    TestHttpServer& operator=(const TestHttpServer&) = delete;

    uint16_t port() const { return port_; }

    std::string baseUrl() const;

    // Blocks until a request has been handled (or a short timeout elapses),
    // then returns it. std::nullopt on timeout.
    std::optional<RecordedRequest> waitForRequest();

    std::size_t acceptedConnections() const;
    // Requests received since construction with this method, waitForRequest()
    // or not.
    std::size_t requestCount(const std::string& method) const;

    // Closes every open connection, like a server whose keep-alive timeout
    // expired.
    void closeConnections();

    // The next request is read in full and recorded, then its connection is
    // closed without an answer.
    void dropNextRequest();

    // Holds every answer until `count` requests are waiting for theirs, so
    // that `count` calls are certain to be in progress at the same time. Gives
    // up after 2 s, like waitForRequest().
    void answerInGroupsOf(std::size_t count);

  private:
    void run();
    void serveConnection(int client_fd);
    // Records the request and waits for its group. false: do not answer.
    bool admitRequest(const RecordedRequest& request);

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::thread thread_;
    std::vector<std::thread> connection_threads_; // accept thread, then the destructor

    const int response_status_;
    const std::string response_body_;
    const Mode mode_;

    mutable std::mutex mutex_; // guards everything below
    std::condition_variable cv_;
    std::condition_variable group_cv_;
    bool running_ = true;
    std::set<int> open_fds_;
    std::size_t accepted_ = 0;
    bool drop_next_ = false;
    std::size_t group_size_ = 1;
    std::size_t group_waiting_ = 0;
    std::size_t groups_answered_ = 0;
    std::map<std::string, std::size_t> counts_;
    std::queue<RecordedRequest> requests_;
};

} // namespace test_helpers

#endif // CIG_NEXUS_TESTS_HTTP_TEST_HTTP_SERVER_HPP
