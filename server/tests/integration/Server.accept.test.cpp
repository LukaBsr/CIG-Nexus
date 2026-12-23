#include <catch2/catch_test_macros.hpp>

#include "Server.hpp"

#include "../auth/TestJwtHelper.hpp"
#include "ServerTestSupport.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace server_test_support;

namespace {

// Runs Server::start() on a thread and records whether it threw, so a
// regression shows up as a failed assertion instead of std::terminate.
// Stops and joins on destruction, including when a REQUIRE fails.
class ServerThread {
  public:
    explicit ServerThread(Server& server)
        : server_(server), thread_([this] {
              try {
                  server_.start();
              } catch (...) {
                  start_threw_ = true;
              }
          }) {}

    ~ServerThread() {
        server_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    ServerThread(const ServerThread&) = delete;
    ServerThread& operator=(const ServerThread&) = delete;

    bool startThrew() const { return start_threw_; }

  private:
    Server& server_;
    std::atomic<bool> start_threw_{false};
    std::thread thread_;
};

int highestOpenFd() {
    int highest = -1;
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    while (const dirent* entry = ::readdir(dir)) {
        if (entry->d_name[0] != '.') {
            highest = std::max(highest, std::atoi(entry->d_name));
        }
    }
    ::closedir(dir);
    return highest;
}

// Fills this process's fd table so the next accept() in the server thread
// (same process) fails with EMFILE. The soft RLIMIT_NOFILE is lowered to
// just above the fds already open, so filling takes a handful of opens
// instead of up to the hard limit. The destructor closes the fillers and
// restores the original limit, so nothing leaks into later tests.
class FdTableExhaustion {
  public:
    FdTableExhaustion() {
        if (::getrlimit(RLIMIT_NOFILE, &original_) != 0) {
            return;
        }
        const int highest = highestOpenFd();
        if (highest < 0) {
            return;
        }
        rlimit lowered = original_;
        lowered.rlim_cur = std::min<rlim_t>(original_.rlim_cur, highest + 1 + kHeadroom);
        if (::setrlimit(RLIMIT_NOFILE, &lowered) != 0) {
            return;
        }
        limit_lowered_ = true;

        while (true) {
            const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                exhausted_ = (errno == EMFILE);
                break;
            }
            fillers_.push_back(fd);
        }
    }

    ~FdTableExhaustion() { release(); }

    FdTableExhaustion(const FdTableExhaustion&) = delete;
    FdTableExhaustion& operator=(const FdTableExhaustion&) = delete;

    bool exhausted() const { return exhausted_; }

    void release() {
        for (const int fd : fillers_) {
            ::close(fd);
        }
        fillers_.clear();
        if (limit_lowered_) {
            ::setrlimit(RLIMIT_NOFILE, &original_);
            limit_lowered_ = false;
        }
        exhausted_ = false;
    }

  private:
    static constexpr int kHeadroom = 16;

    rlimit original_{};
    bool limit_lowered_ = false;
    bool exhausted_ = false;
    std::vector<int> fillers_;
};

// tcp_connect() needs a new fd, which is exactly what the test takes away.
// Allocate the socket first, connect it once the table is full.
int makeClientSocket() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        set_recv_timeout(fd, 2, 0);
    }
    return fd;
}

bool connectLoopback(int fd, uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    return ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
}

std::string frameType(const std::string& frame) {
    const auto parsed = nlohmann::json::parse(frame, nullptr, false);
    return parsed.is_discarded() ? "" : parsed.value("type", "");
}

constexpr const char* kHello = R"({"type":"HELLO","version":"0.1","client":"web"})";

} // namespace

// #120: EMFILE from accept() used to throw out of Server::start() and end
// the process. Now the server keeps serving, and accepts the waiting client
// once descriptors are free again.
TEST_CASE("Server keeps running and serving clients while accept() fails with EMFILE") {
    test_helpers::TestRsaKeyPair keys;
    Server server(0);
    server.configureAuth(keys.publicKeyPem(), test_helpers::kTestIssuer);
    ServerThread running(server);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const uint16_t port = server.bound_port();

    const int identified = tcp_connect(port);
    REQUIRE(identified >= 0);
    send_framed(identified, kHello);
    REQUIRE(frameType(recv_framed(identified)) == "WELCOME");
    send_framed(identified, R"({"type":"IDENTIFY","session_token":")" +
                                make_session_token(keys.key, "u_alice", "alice") + R"("})");
    REQUIRE(frameType(recv_framed(identified)) == "IDENTIFIED");

    const int waiting = makeClientSocket();
    REQUIRE(waiting >= 0);

    {
        FdTableExhaustion exhaustion;
        REQUIRE(exhaustion.exhausted());

        // The kernel completes the handshake into the backlog; the server's
        // accept() is what fails, once now and again each time the 100 ms
        // back-off timer (Server::backOffListener()) re-arms the listener.
        REQUIRE(connectLoopback(waiting, port));
        send_framed(waiting, kHello);
        std::this_thread::sleep_for(std::chrono::milliseconds(350));

        CHECK_FALSE(running.startThrew());

        // Proof that accept() really failed: no WELCOME for the waiting
        // client while the table is full.
        set_recv_timeout(waiting, 0, 300000);
        CHECK(recv_framed(waiting).empty());
        set_recv_timeout(waiting, 2, 0);

        // The already identified client still round-trips.
        send_framed(identified, kHello);
        REQUIRE(frameType(recv_framed(identified)) == "WELCOME");

        exhaustion.release();
    }

    // Descriptors are free: the waiting client is accepted the next time the
    // listener is re-armed, and its HELLO, sent while it sat in the backlog,
    // is answered.
    CHECK(frameType(recv_framed(waiting)) == "WELCOME");

    const int fresh = tcp_connect(port);
    REQUIRE(fresh >= 0);
    send_framed(fresh, kHello);
    CHECK(frameType(recv_framed(fresh)) == "WELCOME");

    send_framed(identified, kHello);
    CHECK(frameType(recv_framed(identified)) == "WELCOME");
    CHECK_FALSE(running.startThrew());

    ::close(fresh);
    ::close(waiting);
    ::close(identified);
}

// docs/architecture/event-loop-design.md §2.3.1: while accept() fails with
// EMFILE the connection stays in the backlog and the listener stays readable,
// so a loop that kept watching it would use a full core.
TEST_CASE("Server backs off instead of spinning while accept() fails with EMFILE") {
    const auto cpuTime = [] {
        timespec ts{};
        ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
        return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
    };

    Server server(0);
    ServerThread running(server);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const int waiting = makeClientSocket();
    REQUIRE(waiting >= 0);
    std::chrono::nanoseconds used{0};
    {
        FdTableExhaustion exhaustion;
        REQUIRE(exhaustion.exhausted());
        REQUIRE(connectLoopback(waiting, server.bound_port()));
        send_framed(waiting, kHello);

        // The test thread sleeps, so this is the server thread's CPU time:
        // close to 1 s if it spins, a few retries' worth if it does not.
        const auto before = cpuTime();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        used = cpuTime() - before;
    }
    CHECK(used < std::chrono::milliseconds(250));

    CHECK(frameType(recv_framed(waiting)) == "WELCOME");
    CHECK_FALSE(running.startThrew());
    ::close(waiting);
}
