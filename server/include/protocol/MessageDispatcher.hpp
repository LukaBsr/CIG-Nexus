#ifndef CIG_NEXUS_PROTOCOL_MESSAGE_DISPATCHER_HPP
#define CIG_NEXUS_PROTOCOL_MESSAGE_DISPATCHER_HPP

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "InternalCall.hpp"
#include "Message.hpp"

namespace http {
class InternalApiClient;
}

namespace session {
class SessionManager;
}

namespace protocol {

// docs/guilds/social-presence-design.md §1.9's ARBITRATION: widened from a single
// Message to a vector so a handler can notify two different recipients with
// two different payloads from one client action (e.g. a future
// APPROVE_JOIN_REQUEST: "done" to the approver, "you're in" to the approved
// user), something no single Scope/target_fds combination can express.
// Every handler registered today still returns exactly one Message; this is
// the mechanism landing alone, before anything needs the extra element.
//
// A handler may instead return an InternalCall
// (docs/architecture/internal-api-executor-design.md §3). A lambda returning
// std::vector<Message> converts to Handler as is.
class MessageDispatcher {
  public:
    using Handler = std::function<HandlerResult(const Message&, int)>;

    // Both are only used to run an InternalCall. Without a client, a request
    // that needs one is answered with INTERNAL_ERROR.
    void setInternalApiClient(http::InternalApiClient* internal_api_client);
    void setSessionManager(const session::SessionManager* session_manager);

    void registerHandler(const std::string& type, Handler handler);
    // Throws if the type is unknown or the handler throws. An exception in an
    // InternalCall is logged and answered with INTERNAL_ERROR instead (§6.1).
    std::vector<Message> dispatch(const Message& message, int fd) const;

    // Every type that has a handler, in no particular order.
    std::vector<std::string> registeredTypes() const;

  private:
    std::vector<Message> runCall(InternalCall& call, const std::string& request_type, int fd) const;

    http::InternalApiClient* internal_api_client_ = nullptr;
    const session::SessionManager* session_manager_ = nullptr;
    std::unordered_map<std::string, Handler> handlers_;
};

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_MESSAGE_DISPATCHER_HPP
