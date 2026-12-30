#include "protocol/MessageDispatcher.hpp"

#include "protocol/MessageBuilders.hpp"
#include "session/SessionManager.hpp"
#include "util/LogSanitizer.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <variant>

namespace protocol {

void MessageDispatcher::setInternalApiClient(http::InternalApiClient* internal_api_client) {
    internal_api_client_ = internal_api_client;
}

void MessageDispatcher::setSessionManager(const session::SessionManager* session_manager) {
    session_manager_ = session_manager;
}

void MessageDispatcher::registerHandler(const std::string& type, Handler handler) {
    handlers_[type] = std::move(handler);
}

std::vector<Message> MessageDispatcher::dispatch(const Message& message, int fd) const {
    const auto it = handlers_.find(message.type);
    if (it == handlers_.end()) {
        // The exception message ends up in the server log (#136).
        throw std::runtime_error("Unknown message type: " + util::sanitizeForLog(message.type));
    }

    HandlerResult result = it->second(message, fd);
    auto* call = std::get_if<std::unique_ptr<InternalCall>>(&result);
    std::vector<Message> responses = call ? runCall(**call, message.type, fd)
                                          : std::get<std::vector<Message>>(std::move(result));
    for (Message& response : responses) {
        tag_error_with_request_type(response, message.type);
    }
    return responses;
}

std::vector<std::string> MessageDispatcher::registeredTypes() const {
    std::vector<std::string> types;
    types.reserve(handlers_.size());
    for (const auto& [type, handler] : handlers_) {
        types.push_back(type);
    }
    return types;
}

// Runs both halves here, on the loop thread, which blocks it exactly as a
// handler calling the client itself does. PR 6 of
// docs/architecture/internal-api-executor-design.md §11 replaces this with the
// executor: run() moves to a worker, finish() to a later loop iteration.
std::vector<Message> MessageDispatcher::runCall(InternalCall& call, const std::string& request_type,
                                                int fd) const {
    if (!internal_api_client_) {
        return {make_error_message("INTERNAL_ERROR", "Internal API unavailable")};
    }

    Requester requester;
    requester.fd = fd;
    const session::Session* session = session_manager_ ? session_manager_->getSession(fd) : nullptr;
    if (session) {
        requester.user_id = session->user_id;
        requester.username = session->username;
    }

    try {
        call.run(*internal_api_client_);
        return call.finish(requester);
    } catch (const std::exception& e) {
        std::cerr << "Internal call error (" << request_type << ", fd=" << fd
                  << "): " << util::sanitizeForLog(e.what(), util::kMaxLoggedErrorBytes)
                  << std::endl;
        return {make_error_message("INTERNAL_ERROR", "Failed to process the request")};
    }
}

} // namespace protocol
