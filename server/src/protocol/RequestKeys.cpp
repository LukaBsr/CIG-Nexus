#include "protocol/RequestKeys.hpp"

#include "session/Session.hpp"

#include <string>
#include <string_view>
#include <unordered_map>

namespace protocol {

namespace {

// How a message type holds each key; nullopt is "not at all".
struct KeyRule {
    std::optional<KeyMode> guild;  // the payload's guild_id
    std::optional<KeyMode> caller; // the session's user
    std::optional<KeyMode> target; // the payload's user_id
};

constexpr auto kNone = std::nullopt;
constexpr auto kShared = KeyMode::Shared;
constexpr auto kExclusive = KeyMode::Exclusive;

// In the order of the table in the design note. A payload can have an id that
// its type takes no key for: DM_SEND and MARK_DM_READ have a user_id.
const std::unordered_map<std::string_view, KeyRule>& keyRules() {
    static const std::unordered_map<std::string_view, KeyRule> rules{
        {"LEAVE_GUILD", {kExclusive, kExclusive, kNone}},
        {"DELETE_GUILD", {kExclusive, kExclusive, kNone}},
        {"SET_GUILD_VISIBILITY", {kExclusive, kExclusive, kNone}},
        {"CREATE_CHANNEL", {kExclusive, kExclusive, kNone}},
        {"DELETE_CHANNEL", {kExclusive, kExclusive, kNone}},
        {"REQUEST_JOIN", {kExclusive, kExclusive, kNone}},

        // Joins of different users do not conflict.
        {"JOIN_GUILD", {kShared, kExclusive, kNone}},

        {"SET_MEMBER_ROLE", {kExclusive, kNone, kExclusive}},
        {"APPROVE_JOIN_REQUEST", {kExclusive, kNone, kExclusive}},
        {"REJECT_JOIN_REQUEST", {kExclusive, kNone, kExclusive}},

        {"LIST_MEMBERS", {kShared, kNone, kNone}},
        {"LIST_INVITES", {kShared, kNone, kNone}},
        {"LIST_JOIN_REQUESTS", {kShared, kNone, kNone}},
        {"CREATE_INVITE", {kShared, kNone, kNone}},
        {"REVOKE_INVITE", {kShared, kNone, kNone}},

        // The guild is only known after the call.
        {"JOIN_VIA_INVITE", {kNone, kExclusive, kNone}},

        {"SEND_FRIEND_REQUEST", {kNone, kExclusive, kExclusive}},
        {"ACCEPT_FRIEND_REQUEST", {kNone, kExclusive, kExclusive}},
        {"REJECT_FRIEND_REQUEST", {kNone, kExclusive, kExclusive}},
        {"CANCEL_FRIEND_REQUEST", {kNone, kExclusive, kExclusive}},
        {"REMOVE_FRIEND", {kNone, kExclusive, kExclusive}},
        {"BLOCK_USER", {kNone, kExclusive, kExclusive}},
        {"UNBLOCK_USER", {kNone, kExclusive, kExclusive}},

        // The target is only known after the call.
        {"ADD_FRIEND_BY_CODE", {kNone, kExclusive, kNone}},

        {"REGENERATE_FRIEND_CODE", {kNone, kExclusive, kNone}},
        {"MARK_DM_READ", {kNone, kExclusive, kNone}},

        {"LIST_FRIENDS", {kNone, kShared, kNone}},
        {"LIST_FRIEND_REQUESTS", {kNone, kShared, kNone}},
        {"FETCH_FRIEND_CODE", {kNone, kShared, kNone}},
        {"LIST_BLOCKS", {kNone, kShared, kNone}},
        {"FETCH_UNREAD_COUNTS", {kNone, kShared, kNone}},

        // These make a call, but do not wait for another user's request.
        {"CREATE_GUILD", {kNone, kNone, kNone}},
        {"FETCH_HISTORY", {kNone, kNone, kNone}},
        {"LIST_DM_CONVERSATIONS", {kNone, kNone, kNone}},
        {"DM_SEND", {kNone, kNone, kNone}},

        // These make no call.
        {"HELLO", {kNone, kNone, kNone}},
        {"CHAT_MESSAGE", {kNone, kNone, kNone}},
        {"IDENTIFY", {kNone, kNone, kNone}},
        {"LIST_GUILDS", {kNone, kNone, kNone}},
        {"LIST_CHANNELS", {kNone, kNone, kNone}},
        {"JOIN_CHANNEL", {kNone, kNone, kNone}},
        {"LEAVE_CHANNEL", {kNone, kNone, kNone}},
        {"CHANNEL_MESSAGE", {kNone, kNone, kNone}},
    };
    return rules;
}

std::optional<std::string> stringField(const nlohmann::json& payload, const char* field) {
    const auto it = payload.find(field);
    if (it == payload.end() || !it->is_string()) {
        return std::nullopt;
    }
    return it->get<std::string>();
}

} // namespace

std::optional<std::vector<RequestKey>> requestKeys(const Message& message,
                                                   const session::Session* session) {
    const auto it = keyRules().find(message.type);
    if (it == keyRules().end()) {
        return std::nullopt;
    }

    std::vector<RequestKey> keys;
    // The same test as requireIdentified() (HandlerSupport.hpp).
    if (!session || session->username.empty()) {
        return keys;
    }

    const KeyRule& rule = it->second;
    if (rule.guild) {
        if (const auto guild_id = stringField(message.payload, "guild_id")) {
            keys.push_back({"guild:" + *guild_id, *rule.guild});
        }
    }
    if (rule.caller) {
        keys.push_back({"user:" + session->user_id, *rule.caller});
    }
    if (rule.target) {
        if (const auto user_id = stringField(message.payload, "user_id")) {
            keys.push_back({"user:" + *user_id, *rule.target});
        }
    }
    return keys;
}

} // namespace protocol
