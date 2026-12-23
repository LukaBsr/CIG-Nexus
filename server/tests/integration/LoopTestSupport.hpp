#ifndef CIG_NEXUS_TESTS_INTEGRATION_LOOP_TEST_SUPPORT_HPP
#define CIG_NEXUS_TESTS_INTEGRATION_LOOP_TEST_SUPPORT_HPP

#include "../auth/TestJwtHelper.hpp"
#include "../http/FakeInternalApiClient.hpp"
#include "Server.hpp"
#include "ServerTestSupport.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <dirent.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

// Helpers for the event loop tests (docs/architecture/event-loop-design.md
// §7.2), on top of ServerTestSupport.hpp's blocking client primitives.

namespace loop_test_support {

inline constexpr const char* kHello = R"({"type":"HELLO","version":"0.1","client":"web"})";

// Runs Server::start() on a thread; stops and joins on destruction, also when
// a REQUIRE fails. A throw from start() is recorded, not std::terminate.
class RunningServer {
  public:
    explicit RunningServer(Server& server)
        : server_(server), thread_([this] {
              try {
                  server_.start();
              } catch (...) {
                  start_threw_ = true;
              }
          }) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ~RunningServer() { stopAndJoin(); }

    RunningServer(const RunningServer&) = delete;
    RunningServer& operator=(const RunningServer&) = delete;

    void stopAndJoin() {
        server_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool startThrew() const { return start_threw_; }

  private:
    Server& server_;
    std::atomic<bool> start_threw_{false};
    std::thread thread_;
};

// A blocking TCP client with a 2 s receive timeout. No assertions inside, so
// it can be used from any thread.
class Client {
  public:
    // receive_buffer > 0 sets SO_RCVBUF before connecting (it bounds the
    // window advertised in the handshake), so the server's socket fills up
    // after a few KiB if this client does not read.
    explicit Client(std::uint16_t port, int receive_buffer = 0)
        : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
        if (receive_buffer > 0) {
            ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
        }
        server_test_support::set_recv_timeout(fd_, 2, 0);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        connected_ = ::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    }

    ~Client() { close(); }

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    int fd() const { return fd_; }
    bool connected() const { return connected_; }

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    // RST instead of FIN.
    void reset() {
        const linger abort_on_close{1, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_LINGER, &abort_on_close, sizeof(abort_on_close));
        close();
    }

    void sendBytes(const std::string& bytes) {
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            const ssize_t n = ::send(fd_, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                return;
            }
            sent += static_cast<std::size_t>(n);
        }
    }

    // Prefix and payload in one send(): two would let Nagle's algorithm hold
    // the payload until the prefix is acknowledged, up to 40 ms per frame.
    void send(const std::string& json) {
        const std::uint32_t size_be = htonl(static_cast<std::uint32_t>(json.size()));
        sendBytes(std::string(reinterpret_cast<const char*>(&size_be), sizeof(size_be)) + json);
    }

    // The next frame, or a null json on EOF, timeout or invalid JSON.
    nlohmann::json recv() {
        const std::string frame = server_test_support::recv_frame_raw(fd_);
        return parse(frame);
    }

    // The next frame of that type, skipping others; null as for recv().
    nlohmann::json recvType(const std::string& type) {
        while (true) {
            nlohmann::json message = recv();
            if (message.is_null() || message.value("type", "") == type) {
                return message;
            }
        }
    }

    bool helloRoundTrip() {
        send(kHello);
        return !recvType("WELCOME").is_null();
    }

    // HELLO, IDENTIFY, then this user's own online PRESENCE_UPDATE, which
    // the server sends once the session is fully hydrated.
    bool identify(const std::string& token) {
        if (!helloRoundTrip()) {
            return false;
        }
        send(R"({"type":"IDENTIFY","session_token":")" + token + R"("})");
        const nlohmann::json identified = recvType("IDENTIFIED");
        return !identified.is_null() && waitForPresence(identified["user_id"], "online");
    }

    bool waitForPresence(const std::string& user_id, const std::string& status) {
        while (true) {
            const nlohmann::json presence = recvType("PRESENCE_UPDATE");
            if (presence.is_null()) {
                return false;
            }
            if (presence["user_id"] == user_id && presence["status"] == status) {
                return true;
            }
        }
    }

    // Discards everything until the server closes the connection. False on a
    // receive timeout, that is, if it is still open.
    bool drainUntilClosed() {
        char chunk[4096];
        while (true) {
            const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), 0);
            if (n > 0) {
                continue;
            }
            return n == 0 || errno == ECONNRESET;
        }
    }

    static nlohmann::json parse(const std::string& frame) {
        nlohmann::json parsed = nlohmann::json::parse(frame, nullptr, false);
        return parsed.is_object() ? parsed : nlohmann::json();
    }

  private:
    int fd_;
    bool connected_ = false;
};

// Answers every history request with a full page of `message_count` messages
// numbered down from before_seq, so a test can tell which request a reply
// belongs to and that it arrived whole. Stateless, so safe to call from the
// server thread.
class PagedHistoryApi : public test_helpers::FakeInternalApiClient {
  public:
    explicit PagedHistoryApi(int message_count = 100, std::size_t content_bytes = 500)
        : message_count_(message_count), content_(content_bytes, 'h') {}

    std::optional<http::HistoryPage> fetchMessages(const std::optional<std::string>&,
                                                   const std::optional<std::string>&,
                                                   const std::string&,
                                                   std::optional<int> before_seq, int) override {
        http::HistoryPage page;
        for (int i = message_count_; i > 0; --i) {
            http::WireMessage message{};
            message.message_id = before_seq.value_or(0) - i;
            message.user_id = "u_author";
            message.username = "author";
            message.content = content_;
            page.messages.push_back(message);
        }
        page.has_more = true;
        return page;
    }

  private:
    int message_count_;
    std::string content_;
};

inline std::string fetchHistory(int before_seq) {
    return R"({"type":"FETCH_HISTORY","limit":100,"before_seq":)" + std::to_string(before_seq) +
           "}";
}

// 500 characters that serialize to 3000 bytes (\u0001 each): the largest
// CHAT_MESSAGE a client can cause, since the rate limit is 20 per 10 s.
inline std::string bulkyChat() {
    std::string content;
    for (int i = 0; i < 500; ++i) {
        content += "\\u0001";
    }
    return R"({"type":"CHAT_MESSAGE","content":")" + content + R"("})";
}

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds limit = std::chrono::seconds(2)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

inline std::vector<int> openFds() {
    std::vector<int> fds;
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) {
        return fds;
    }
    while (const dirent* entry = ::readdir(dir)) {
        if (entry->d_name[0] != '.' && std::atoi(entry->d_name) != ::dirfd(dir)) {
            fds.push_back(std::atoi(entry->d_name));
        }
    }
    ::closedir(dir);
    return fds;
}

// The server's end of `client`'s connection. The server runs in this process,
// so its descriptors are visible here; -1 if not accepted yet.
inline int serverSideFd(const Client& client) {
    sockaddr_in local{};
    socklen_t len = sizeof(local);
    ::getsockname(client.fd(), reinterpret_cast<sockaddr*>(&local), &len);
    for (const int fd : openFds()) {
        sockaddr_in peer{};
        len = sizeof(peer);
        if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) == 0 &&
            peer.sin_family == AF_INET && peer.sin_port == local.sin_port) {
            return fd;
        }
    }
    return -1;
}

} // namespace loop_test_support

#endif // CIG_NEXUS_TESTS_INTEGRATION_LOOP_TEST_SUPPORT_HPP
