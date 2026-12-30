#ifndef CIG_NEXUS_PROTOCOL_INTERNAL_CALL_HPP
#define CIG_NEXUS_PROTOCOL_INTERNAL_CALL_HPP

#include "protocol/Message.hpp"

#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace http {
class InternalApiClient;
}

namespace protocol {

// Who asked. fd is -1 when that connection is gone.
struct Requester {
    int fd = -1;
    std::string user_id;
    std::string username;
};

// One request to the internal API, and what to do with its result
// (docs/architecture/internal-api-executor-design.md §3). The two halves are
// separate because they are meant for different threads: run() blocks on the
// network and may only use the client, finish() applies the result to the
// server's state and builds the replies. finish() is called at most once,
// after run() has returned.
//
// Handlers do not subclass this, they build one with callThen()
// (CallThen.hpp).
class InternalCall {
  public:
    virtual ~InternalCall() = default;
    virtual void run(http::InternalApiClient& client) = 0;               // worker thread
    virtual std::vector<Message> finish(const Requester& requester) = 0; // loop thread
};

// What a handler returns: its replies, or a call that will produce them
// (never null).
using HandlerResult = std::variant<std::vector<Message>, std::unique_ptr<InternalCall>>;

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_INTERNAL_CALL_HPP
