#ifndef CIG_NEXUS_LOOP_WAKER_HPP
#define CIG_NEXUS_LOOP_WAKER_HPP

// docs/architecture/event-loop-design.md §2.5: an eventfd the event loop
// waits on next to its sockets, so another thread or a signal handler can
// end a blocking epoll_wait(). It carries no data: whoever calls notify()
// has already put its work (a result queue, running_ = false) where the loop
// looks for it on every iteration.
class LoopWaker {
  public:
    // Throws std::runtime_error if the eventfd cannot be created.
    LoopWaker();
    ~LoopWaker();

    LoopWaker(const LoopWaker&) = delete;
    LoopWaker& operator=(const LoopWaker&) = delete;

    // Safe from any thread and from a signal handler: one write(2), errno
    // restored. A notification sent while the loop is not waiting is kept
    // until the next drain(), so it cannot be lost.
    void notify() noexcept;

    // Loop thread only, once fd() is readable: resets the counter, so any
    // number of notify() calls since the last drain() wake the loop once.
    void drain() noexcept;

    int fd() const;

  private:
    int event_fd_;
};

#endif // CIG_NEXUS_LOOP_WAKER_HPP
