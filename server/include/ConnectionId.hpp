#ifndef CIG_NEXUS_CONNECTION_ID_HPP
#define CIG_NEXUS_CONNECTION_ID_HPP

#include <cstdint>

// docs/architecture/event-loop-design.md §2.3: identifies one accepted
// connection for the life of the process. An fd alone does not: the kernel
// gives a closed connection's fd number to the next accept(), so an event or
// a pending result for the old connection could be applied to the new one.
// The server increments the generation on every accept and compares both.
struct ConnectionId {
    int fd = -1;
    std::uint32_t generation = 0; // 0 is never a connection, see EpollPoller

    friend bool operator==(const ConnectionId&, const ConnectionId&) = default;
};

#endif // CIG_NEXUS_CONNECTION_ID_HPP
