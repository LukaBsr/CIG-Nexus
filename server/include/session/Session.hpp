#ifndef CIG_NEXUS_SESSION_SESSION_HPP
#define CIG_NEXUS_SESSION_SESSION_HPP

#include <optional>
#include <string>
#include <vector>

namespace session {

struct Session {
    std::string session_id; // local per-connection id, unrelated to Postgres
    std::string user_id;
    std::string username;
    std::string discord_id;     // from the access JWT's discord_id claim (design doc §6/§8)
    std::string app_session_id; // from the JWT's sid claim (Postgres sessions.id) — what the
                                // periodic revocation sweep checks against auth::RevocationCache
    uint64_t connected_at;
    int socket_fd;
    std::vector<std::string> guild_ids; // guilds this connection is a member of
    std::string active_channel_id;      // "" means no active channel
    // docs/social/friends-dms-design.md §3.3: users this connection's own
    // account has blocked — hydrated at IDENTIFY from the durable block
    // list (mirrors guild_ids), updated live on BLOCK_USER/UNBLOCK_USER.
    // Consulted by presence delivery (§2.5) to exclude blocked users'
    // connections from this user's PRESENCE_UPDATE broadcasts.
    std::vector<std::string> blocked_user_ids;
    // docs/social/friends-dms-design.md §3.3: this connection's own
    // account's friends — hydrated at IDENTIFY (mirrors guild_ids/
    // blocked_user_ids), updated live on FRIEND_ADDED/FRIEND_REMOVED.
    // Consulted by canSendDm() (DMHandler) as one of the two ways a DM is
    // permitted (friends OR shared guild).
    std::vector<std::string> friend_ids;
    // docs/social/friends-dms-design.md §4.5, revised at implementation:
    // hydrated at IDENTIFY (mirrors guild_ids/friend_ids/blocked_user_ids)
    // from InternalApiClient::fetchUserProfile — CHAT_MESSAGE/
    // CHANNEL_MESSAGE/DM_MESSAGE are built from this cached copy, not a
    // live per-message call, so a profile edit mid-session (a REST action,
    // with no corresponding WebSocket push to invalidate this) won't be
    // reflected in this connection's own sent messages until it
    // reconnects — the same staleness window `username` itself already
    // has. Appended at the end, not inserted alongside username, so
    // SessionManager::createSession's positional aggregate-init doesn't
    // need every field shifted.
    std::optional<std::string> display_name;
    std::optional<std::string> avatar_url;
    // IDENTIFY hardening (B2): true once the async post-IDENTIFY load
    // (blocks/friends/profile — see shared/protocol/README.md's
    // Asynchronous IDENTIFY Hydration section) has completed
    // successfully. Gates two things until then: DM_SEND (DMHandler
    // returns SESSION_HYDRATING rather than evaluating canSendDm() against
    // still-empty blocked_user_ids/friend_ids), and — just as
    // important — whether this connection's disconnect is allowed to call
    // decrementPresence() at all (Server::removeSessionTrackingPresence):
    // a connection that never got this far never incremented presence
    // either, so decrementing on its disconnect would wrongly erode a
    // different, already-online connection's real count for the same
    // user_id. Appended at the end for the same positional-aggregate-init
    // reason display_name/avatar_url were.
    bool session_context_ready = false;
    // Entries removed from blocked_user_ids/friend_ids while that load is in
    // flight. Its result may have been read before the removal, so
    // SessionManager::applySessionContext() skips these ids. Added entries
    // need no such record: they are in the lists themselves. Unused, and
    // empty, once session_context_ready is true.
    std::vector<std::string> unblocked_while_loading = {};
    std::vector<std::string> unfriended_while_loading = {};
};

} // namespace session

#endif // CIG_NEXUS_SESSION_SESSION_HPP
