#ifndef CIG_NEXUS_PROTOCOL_REQUEST_KEYS_HPP
#define CIG_NEXUS_PROTOCOL_REQUEST_KEYS_HPP

#include "RequestKey.hpp"
#include "protocol/Message.hpp"

#include <optional>
#include <vector>

namespace session {
struct Session;
}

namespace protocol {

// The keys a request needs before its handler may run: the table of
// docs/architecture/internal-api-executor-design.md §4.2. Pure: the result
// depends on the arguments only. session is the caller's, null if there is
// none.
//
// nullopt means that the type is not in the table, which is not the same as
// needing no keys. For a routed type it is a bug, and RequestKeys.test.cpp
// fails on it; any other type is one the dispatcher rejects.
//
// An id that is missing or not a string gives no key, and a caller that has
// not completed IDENTIFY gets none at all: the handler rejects both. The same
// user can appear twice (a caller who targets themselves); RequestGate merges
// the two.
[[nodiscard]] std::optional<std::vector<RequestKey>> requestKeys(const Message& message,
                                                                 const session::Session* session);

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_REQUEST_KEYS_HPP
