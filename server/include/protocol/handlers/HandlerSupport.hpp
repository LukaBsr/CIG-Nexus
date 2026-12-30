#ifndef CIG_NEXUS_PROTOCOL_HANDLERS_HANDLER_SUPPORT_HPP
#define CIG_NEXUS_PROTOCOL_HANDLERS_HANDLER_SUPPORT_HPP

#include "guild/Channel.hpp"
#include "guild/Guild.hpp"
#include "guild/GuildManager.hpp"
#include "protocol/Message.hpp"
#include "protocol/MessageBuilders.hpp"
#include "session/SessionManager.hpp"

#include <string>
#include <utility>
#include <vector>

namespace protocol {

// Shared by every handler; found by unqualified lookup from inside a
// handler's member functions (all in namespace protocol).
inline Message makeError(const std::string& code, const std::string& msg) {
    return make_error_message(code, msg);
}

// Returns nullptr (caller returns NOT_IDENTIFIED) if fd has no session
// or hasn't completed IDENTIFY yet.
inline const session::Session* requireIdentified(const session::SessionManager* session_manager,
                                                 int fd) {
    if (!session_manager) {
        return nullptr;
    }

    const session::Session* session = session_manager->getSession(fd);
    if (!session || session->username.empty()) {
        return nullptr;
    }

    return session;
}

// GUILD_JOINED for the given connections of the user who became a member
// (shared/protocol/README.md, JOIN_GUILD).
inline Message makeGuildJoined(const guild::GuildManager& guild_manager, const guild::Guild& guild,
                               std::vector<int> target_fds) {
    nlohmann::json channels = nlohmann::json::array();
    for (const auto& c : guild_manager.listChannels(guild.id)) {
        channels.push_back(
            {{"channel_id", c.id}, {"name", c.name}, {"channel_type", guild::toString(c.type)}});
    }

    Message joined;
    joined.type = "GUILD_JOINED";
    joined.scope = Scope::TARGETED;
    joined.target_fds = std::move(target_fds);
    joined.payload = nlohmann::json{{"type", "GUILD_JOINED"},
                                    {"guild_id", guild.id},
                                    {"name", guild.name},
                                    {"owner_id", guild.owner_id},
                                    {"visibility", guild::toString(guild.visibility)},
                                    {"channels", channels}};
    return joined;
}

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_HANDLERS_HANDLER_SUPPORT_HPP
