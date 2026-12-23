#include <catch2/catch_test_macros.hpp>

#include "EpollPoller.hpp"
#include "LoopWaker.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <limits>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

TEST_CASE("LoopWaker wakes a poller blocked in wait() from another thread", "[LoopWaker]") {
    LoopWaker waker;
    EpollPoller poller;
    REQUIRE(poller.add(waker.fd(), EPOLLIN, EpollPoller::kWakeId));

    std::thread notifier([&waker] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        waker.notify();
    });

    EpollPoller::Events events;
    poller.wait(events, 5000);
    notifier.join();

    REQUIRE(events.size() == 1);
    CHECK(events.begin()->id == EpollPoller::kWakeId);
    CHECK((events.begin()->mask & EPOLLIN) != 0);
}

TEST_CASE("LoopWaker keeps a notification sent before the wait, and drain() resets them all",
          "[LoopWaker]") {
    LoopWaker waker;
    EpollPoller poller;
    REQUIRE(poller.add(waker.fd(), EPOLLIN, EpollPoller::kWakeId));

    waker.notify();
    waker.notify();
    waker.notify();

    EpollPoller::Events events;
    poller.wait(events, 0);
    REQUIRE(events.size() == 1);

    // Level-triggered: still reported until drained, then not at all.
    poller.wait(events, 0);
    REQUIRE(events.size() == 1);
    waker.drain();
    poller.wait(events, 0);
    CHECK(events.size() == 0);
}

TEST_CASE("LoopWaker::notify() neither blocks nor touches errno when the counter is saturated",
          "[LoopWaker]") {
    LoopWaker waker;
    const std::uint64_t almost_max = std::numeric_limits<std::uint64_t>::max() - 1;
    REQUIRE(::write(waker.fd(), &almost_max, sizeof(almost_max)) == sizeof(almost_max));

    errno = ENOENT;
    waker.notify(); // write() fails with EAGAIN here
    CHECK(errno == ENOENT);
}

TEST_CASE("EpollPoller packs a ConnectionId without mixing fd and generation", "[EpollPoller]") {
    for (const ConnectionId id :
         {ConnectionId{7, 1}, ConnectionId{7, 2}, ConnectionId{0, 0xFFFFFFFFu},
          ConnectionId{std::numeric_limits<int>::max(), 0x80000000u}}) {
        CHECK(EpollPoller::unpack(EpollPoller::pack(id)) == id);
    }
    CHECK(EpollPoller::pack({7, 1}) != EpollPoller::pack({7, 2}));
}

TEST_CASE("EpollPoller reports only the events asked for, until the fd is removed",
          "[EpollPoller]") {
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    const ConnectionId id{fds[0], 5};

    EpollPoller poller;
    EpollPoller::Events events;
    REQUIRE(poller.add(fds[0], EPOLLIN, id));
    CHECK_FALSE(poller.add(fds[0], EPOLLIN, id)); // EEXIST

    poller.wait(events, 0);
    CHECK(events.size() == 0);

    REQUIRE(poller.modify(fds[0], EPOLLIN | EPOLLOUT, id));
    poller.wait(events, 0);
    REQUIRE(events.size() == 1);
    CHECK(events.begin()->id == id);
    CHECK(events.begin()->mask == EPOLLOUT);

    REQUIRE(poller.remove(fds[0]));
    poller.wait(events, 0);
    CHECK(events.size() == 0);
    CHECK_FALSE(poller.modify(fds[0], EPOLLIN, id)); // ENOENT

    ::close(fds[0]);
    ::close(fds[1]);
}
