# CIG Nexus Protocol

This document describes the protocol currently used between clients and the CIG Nexus TCP server.

## Overview

The protocol is based on:

- TCP transport
- 4-byte big-endian binary framing
- JSON payloads
- server-side validation and dispatch

Browser clients do not speak TCP directly. They reach the server through the WebSocket gateway, but the payloads remain the same JSON messages.

## Transport and Framing

Each TCP message is sent as:

```text
+--------------------+----------------------+
| uint32_t size (4B) | JSON payload (size) |
+--------------------+----------------------+
```

Framing rules:

- size is a 32-bit unsigned big-endian integer
- size must be greater than `0`
- size must be less than or equal to `1 MiB`
- payload bytes are UTF-8 JSON
- multiple frames may arrive in a single socket read
- partial frames must remain buffered until complete

The `1 MiB` limit applies in both directions. The server never emits a frame
larger than `1 MiB`: if a response it built would exceed the limit, it sends
an `ERROR` with code `INTERNAL_ERROR` instead of the oversized frame, tagged
with `request_type` like any other request error (see [ERROR](#error)). The
connection stays open. Sending the oversized frame would drop the client,
because the gateway closes a connection on which the server sends an invalid
frame size. When `request_type` is itself so long that this `ERROR` would
exceed the limit (an unknown message type close to `1 MiB`, echoed back), it
is truncated at a character boundary so that the `ERROR` fits. An oversized
response with several recipients is sent to none of them; the client whose
request produced it gets the `ERROR`.

## Connection Lifecycle

1. Client opens a TCP connection.
2. Client sends a `HELLO` message.
3. Server returns `WELCOME` or `ERROR`.
4. Client sends `IDENTIFY` with a session token.
5. Server returns `IDENTIFIED` or `ERROR`.
6. Identified clients may send `CHAT_MESSAGE` messages.
7. Valid chat messages are broadcast to all identified connections. A connection that has not completed `IDENTIFY` receives no broadcasts.

Guild and channel actions (see [Guilds and Channels](#guilds-and-channels)) are available to any identified client independent of `CHAT_MESSAGE` — there is no additional handshake step for them, and using them has no effect on the `CHAT_MESSAGE` global-broadcast behavior above.

## Message Types

### HELLO

Client to server:

```json
{
  "type": "HELLO",
  "version": "0.1",
  "client": "web"
}
```

Validation:

- `type` must be `"HELLO"`
- `version` must be `"0.1"`
- `client` must be `"web"` or `"desktop"`

### WELCOME

Server to client:

```json
{
  "type": "WELCOME",
  "server_version": "1.2.3"
}
```

Notes:

- `server_version` is the version of the server application, in the format `MAJOR.MINOR.PATCH` (three decimal numbers separated by dots, with no prefix or suffix); it is not the protocol version that the client sends in `HELLO`
- the value shown above is only an example, not the current version, and does not change with releases

### IDENTIFY

Client to server:

```json
{
  "type": "IDENTIFY",
  "session_token": "<JWT>"
}
```

`session_token` is the short-lived RS256 access JWT issued by the web
client's `/api/auth/session-token` endpoint after a completed Discord
OAuth2 login — not a client-chosen value. See
`docs/auth/discord-design.md` §6/§8 for the full issuance flow and claim
shape.

Validation:

- payload must be an object
- `session_token` must exist (`AUTH_REQUIRED` otherwise)
- `session_token` must be a string (`AUTH_REQUIRED` otherwise)
- `session_token` must be a well-formed JWT with a valid signature, the
  expected audience, and the expected issuer (`iss` — a deployment setting,
  `AUTH_JWT_EXPECTED_ISSUER`; a missing or different `iss` is rejected),
  signed with the algorithm this server is configured to verify
  (`INVALID_SESSION` otherwise — see error codes below)
- the token's `exp` claim must be a non-negative integer (`INVALID_SESSION`
  otherwise — a negative, fractional, or non-numeric `exp` is malformed, not
  "already expired" and never "never expires")
- `session_token` must not be expired (`SESSION_EXPIRED` otherwise)
- `session_token` must reference a session that has not been revoked
  (`SESSION_REVOKED` otherwise)

On success, the server creates a session for that socket — with `user_id`
and `username` taken from the token's verified claims, not supplied by the
client — and returns:

```json
{
  "type": "IDENTIFIED",
  "user_id": "u_1",
  "username": "web_user"
}
```

The new session's guild memberships are also hydrated immediately from durable state (`docs/guilds/social-presence-design.md` §3.4/§1.10) — a client does not need to re-issue `JOIN_GUILD` for every guild it already belongs to just because it reconnected. `LIST_CHANNELS`/`LIST_MEMBERS`/`CHANNEL_MESSAGE` etc. against a guild the identified user already belongs to work immediately after `IDENTIFY`, without an intervening `JOIN_GUILD` call.

### CHAT_MESSAGE

Client to server:

```json
{
  "type": "CHAT_MESSAGE",
  "content": "hello"
}
```

Validation:

- payload must be an object
- `type` must exist, be a string, and equal `"CHAT_MESSAGE"`
- `content` must exist
- `content` must be a string
- `content` must not be empty
- `content` length must be at most `500`

On success, the server emits and broadcasts:

```json
{
  "type": "CHAT_MESSAGE",
  "message_id": 1,
  "timestamp": 1741104000,
  "user_id": "u_1",
  "username": "web_user",
  "content": "hello",
  "display_name": null,
  "avatar_url": null
}
```

Field meanings:

- `message_id`: generated server-side
- `timestamp`: UNIX timestamp in seconds
- `user_id`: server-assigned per identified connection
- `username`: current username for the identified connection
- `content`: validated chat message content
- `display_name`/`avatar_url`: the sender's profile fields (§4.5, see the note under [LIST_MEMBERS](#list_members)), cached on the connection's session at `IDENTIFY` — a profile edit made mid-session isn't reflected here until the connection reconnects, the same staleness `username` itself already has

If a non-identified client sends `CHAT_MESSAGE`, server returns `ERROR` with code `NOT_IDENTIFIED`.

### PRESENCE_UPDATE

Server to client only — there is no client-sent message for this; presence is derived entirely from connection lifecycle events the server already observes.

```json
{ "type": "PRESENCE_UPDATE", "user_id": "u_1", "status": "online" }
```

`status` is `"online"` or `"offline"`. Presence is tracked as a connection count per `user_id`, not per connection — a user can have multiple simultaneous connections (multiple tabs/devices), and only the transitions matter:

- `"online"`: broadcast when a user's connection count goes `0 → 1` (their first connection completes `IDENTIFY`).
- `"offline"`: broadcast when it goes `1 → 0` (their last connection disconnects, whether a clean close or a detected reset).

A second or third connection for the same user connecting or disconnecting emits nothing — no visible state change occurred. Delivery is `Scope::BROADCAST` (`docs/guilds/social-presence-design.md` §3.4) — every identified client receives every `PRESENCE_UPDATE` (connections that haven't completed `IDENTIFY` receive none), including the user whose own status just changed and regardless of shared guild membership; there is no per-guild-scoped variant. A client wanting a per-guild "who's online" view computes it locally by intersecting the globally-received online set against the roster it already has for that guild (`LIST_MEMBERS`). One exception: a user who has blocked at least one other user excludes that user's connections specifically — see [Presence exclusion mechanism](#presence-exclusion-mechanism) under [Blocking](#blocking).

**Known limitation**: detecting a peer that stops responding without a clean close (network partition, laptop sleep) relies on TCP keepalive (`SO_KEEPALIVE`, tuned to a ~30s idle timeout / 10s probe interval / 3 probes — well under Linux's default of several hours), not an application-level heartbeat. A user can appear `"online"` for up to roughly that keepalive window after actually going dark.

### Guilds and Channels

A **guild** is a container owned by its creator, holding a set of **channels**. A **channel** belongs to exactly one guild and has a `channel_type` of `TEXT` or `VOICE`; only `TEXT` channels are functional today (see [Security and Limits](#security-and-limits)). All guild/channel actions below require the connection to be identified first (`ERROR` / `NOT_IDENTIFIED` otherwise), independent of `CHAT_MESSAGE`.

A connection can be a member of multiple guilds at once, but has at most one **active channel** at a time across all guilds — joining a channel implicitly leaves whichever channel was previously active. Guild membership alone does not deliver channel messages; a connection must explicitly `JOIN_CHANNEL` to receive them.

Every guild member has a `role_rank` (integer, `0` = crew/member, `1` = officer, `2` = owner — see [Roles](#roles)). Creating a channel or an invite requires officer-or-above; deleting a channel or the guild itself, changing another member's role, and changing guild visibility, stay owner-only.

Every guild also has a `visibility` (`"open"` | `"application"` | `"private"`, defaults to `"open"` — see [Guild Visibility](#guild-visibility)) controlling discovery and how a non-member can join.

#### CREATE_GUILD

Client to server:

```json
{
  "type": "CREATE_GUILD",
  "name": "My Guild",
  "visibility": "open"
}
```

`visibility` is optional, defaulting to `"open"` — see [Guild Visibility](#guild-visibility).

Validation:

- payload must be an object
- `name` must exist, be a string, be non-empty, and be at most `64` characters
- `visibility`, if present, must be `"open"`, `"application"`, or `"private"` (`MALFORMED_MESSAGE` otherwise)

On success, the server creates the guild, adds the creator as a member at the owner rank, and returns:

```json
{
  "type": "GUILD_CREATED",
  "guild_id": "g_1",
  "name": "My Guild",
  "owner_id": "u_1",
  "visibility": "open"
}
```

Only the requesting connection receives `GUILD_CREATED`. Every other connection currently identified as the creator (other tabs or devices) also becomes a member and receives `GUILD_JOINED` (see [JOIN_GUILD](#join_guild)) with an empty `channels` array, since a new guild has no channels yet.

#### LIST_GUILDS

Client to server:

```json
{ "type": "LIST_GUILDS" }
```

Response, listing every guild visible to the caller — every `open`/`application` guild, plus any `private` guild the caller is already a member of; `private` guilds the caller isn't a member of are silently omitted, not flagged as inaccessible (see [Guild Visibility](#guild-visibility)):

```json
{
  "type": "GUILD_LIST",
  "guilds": [
    { "guild_id": "g_1", "name": "My Guild", "owner_id": "u_1", "visibility": "open", "is_member": true }
  ]
}
```

`is_member` (boolean) is `true` when the caller is currently a member of that guild — resolved server-side from the connection's membership, which is hydrated from durable membership at `IDENTIFY`, so a returning client sees its existing guilds flagged without having to join them again. It appears only on `GUILD_LIST` entries; `GUILD_CREATED` and `GUILD_JOINED` need no flag since they only ever describe a guild the caller is now a member of.

#### JOIN_GUILD

Client to server:

```json
{
  "type": "JOIN_GUILD",
  "guild_id": "g_1"
}
```

Validation:

- `guild_id` must exist and be a string
- the guild must exist (`ERROR` / `GUILD_NOT_FOUND` otherwise) — a `private` guild the caller isn't a member of returns this same code, indistinguishable from a nonexistent id (see [Guild Visibility](#guild-visibility))
- the connection must not already be a member (`ERROR` / `PROTOCOL_VIOLATION` otherwise)
- the guild must not be `application`-visibility (`ERROR` / `GUILD_REQUIRES_APPROVAL` otherwise — use `REQUEST_JOIN` instead)

On success:

```json
{
  "type": "GUILD_JOINED",
  "guild_id": "g_1",
  "name": "My Guild",
  "owner_id": "u_1",
  "visibility": "open",
  "channels": [
    { "channel_id": "c_1", "name": "general", "channel_type": "TEXT" }
  ]
}
```

Membership belongs to the user, not to one connection: every connection currently identified as the caller, including the requesting one, becomes a member and receives this `GUILD_JOINED` exactly once. No connection's active channel changes; each connection still sends its own `JOIN_CHANNEL` to receive a channel's messages.

#### LEAVE_GUILD

Client to server:

```json
{
  "type": "LEAVE_GUILD",
  "guild_id": "g_1"
}
```

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be a member (`NOT_GUILD_MEMBER`)
- the connection must not be the guild owner (`PROTOCOL_VIOLATION` — owners must use `DELETE_GUILD` instead)

On success, the server removes the membership from every connection currently identified as the caller, clears the active channel of each of those connections if it belonged to this guild, and broadcasts to every connection that was in the guild, **including all of the leaver's connections**:

```json
{
  "type": "MEMBER_LEFT",
  "guild_id": "g_1",
  "user_id": "u_2"
}
```

After it, none of the leaver's connections receives the guild's messages any more. A connection whose active channel was cleared this way gets no separate `CHANNEL_LEFT`.

#### DELETE_GUILD

Client to server:

```json
{
  "type": "DELETE_GUILD",
  "guild_id": "g_1"
}
```

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be the guild owner (`NOT_GUILD_OWNER` otherwise)

On success, the server deletes the guild and all of its channels, clears membership and any active channel for every affected connection, and broadcasts to every former member:

```json
{
  "type": "GUILD_DELETED",
  "guild_id": "g_1"
}
```

#### Guild Visibility

`visibility` is one of:

| Mode | Listed in `LIST_GUILDS`? | `JOIN_GUILD`-by-id | `JOIN_VIA_INVITE` |
|---|---|---|---|
| `open` (default) | Yes, to everyone | Works directly | Creates membership directly |
| `application` | Yes, to everyone | Rejected — `GUILD_REQUIRES_APPROVAL`, use `REQUEST_JOIN` instead | Creates a **join request**, not direct membership — the invite is still consumed, but an officer must still approve (see [Join Requests](#join-requests)) |
| `private` | No — omitted from `LIST_GUILDS` for non-members; members still see it | Rejected — `GUILD_NOT_FOUND`, indistinguishable from a nonexistent id | Creates membership directly (this is the mode's only door) |

`private` is deliberately information-hiding: probing a private guild's id (via `JOIN_GUILD`, `REQUEST_JOIN`, `LIST_MEMBERS`, or `LIST_CHANNELS`) returns the same error a nonexistent id would, never a distinct "this exists but you can't see it" response.

#### SET_GUILD_VISIBILITY

Client to server:

```json
{ "type": "SET_GUILD_VISIBILITY", "guild_id": "g_1", "visibility": "private" }
```

Validation:

- `guild_id`/`visibility` must exist and be strings; `visibility` must be `"open"`, `"application"`, or `"private"` (`MALFORMED_MESSAGE` otherwise)
- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be the guild owner (`NOT_GUILD_OWNER` otherwise — owner-only, not widened to officer-or-above, since this changes who can discover/join the guild at all)

If the guild is leaving `application` mode, every pending join request for it is deleted as part of the same change — an officer's earlier silence on a request doesn't retroactively become approval just because the mode changed.

On success, broadcasts to every current guild member:

```json
{ "type": "GUILD_VISIBILITY_CHANGED", "guild_id": "g_1", "visibility": "private" }
```

#### Guild Invites

An invite is a shareable code that lets a user join a guild without already knowing its id (or, for `application`/`private` guilds, without discovering it via `LIST_GUILDS` at all). For an `open` guild this is pure convenience, not a security boundary — the guild is joinable by id regardless. For `application`/`private` guilds it's part of the actual access-control surface.

#### CREATE_INVITE

Client to server:

```json
{ "type": "CREATE_INVITE", "guild_id": "g_1", "max_uses": null, "expires_in_seconds": null }
```

`max_uses` and `expires_in_seconds` are both optional, defaulting to unlimited uses and no expiry (reusable, permanent link, matching Discord's own default). `expires_in_seconds` is relative to when the server processes the request; the server stores an absolute expiry.

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be an officer or above (`NOT_GUILD_OFFICER` otherwise)
- `max_uses`, if present, must be a positive integer
- `expires_in_seconds`, if present, must be a positive integer

On success:

```json
{
  "type": "INVITE_CREATED",
  "guild_id": "g_1",
  "code": "aB3kD9qP2x",
  "max_uses": null,
  "use_count": 0,
  "expires_at": null,
  "created_at": "2026-08-01T12:00:00Z"
}
```

No `invite_url` field — building a shareable link is a web-client concern, not a protocol one.

#### LIST_INVITES

Client to server:

```json
{ "type": "LIST_INVITES", "guild_id": "g_1" }
```

Validation: same as `CREATE_INVITE` (officer-or-above — if you can create invites, you can see the ones that exist).

Response:

```json
{
  "type": "INVITE_LIST",
  "guild_id": "g_1",
  "invites": [
    { "code": "aB3kD9qP2x", "max_uses": null, "use_count": 3, "expires_at": null, "revoked_at": null, "created_at": "2026-08-01T12:00:00Z" }
  ]
}
```

#### REVOKE_INVITE

Client to server:

```json
{ "type": "REVOKE_INVITE", "guild_id": "g_1", "code": "aB3kD9qP2x" }
```

Validation:

- the invite must exist and belong to `guild_id` (`INVITE_NOT_FOUND` otherwise)
- the connection must be an officer or above (`NOT_GUILD_OFFICER` otherwise)

On success:

```json
{ "type": "INVITE_REVOKED", "guild_id": "g_1", "code": "aB3kD9qP2x" }
```

#### JOIN_VIA_INVITE

Client to server:

```json
{ "type": "JOIN_VIA_INVITE", "code": "aB3kD9qP2x" }
```

Validated, in order: the invite must exist (`INVITE_NOT_FOUND`), not be revoked (`INVITE_REVOKED`), not be expired (`INVITE_EXPIRED`), be under `max_uses` if set (`INVITE_MAX_USES_REACHED`), and the caller must not already be a member of the invite's guild (`PROTOCOL_VIOLATION`, reusing the same code `JOIN_GUILD` uses for "already a member").

On success against an `open` or `private` guild, the response is `GUILD_JOINED` — the exact same shape `JOIN_GUILD` returns:

```json
{
  "type": "GUILD_JOINED",
  "guild_id": "g_1",
  "name": "My Guild",
  "owner_id": "u_1",
  "visibility": "open",
  "channels": [ { "channel_id": "c_1", "name": "general", "channel_type": "TEXT" } ]
}
```

As with `JOIN_GUILD`, every connection currently identified as the caller, including the requesting one, becomes a member and receives this `GUILD_JOINED` exactly once.

On success against an `application` guild, the invite is still consumed (its `use_count` increments), but membership is **not** granted directly — a join request is created instead, and the response is `JOIN_REQUESTED` (the same shape `REQUEST_JOIN` returns, see [Join Requests](#join-requests)) rather than `GUILD_JOINED`. Every currently-connected officer-or-above member of the guild also receives `JOIN_REQUEST_RECEIVED`, exactly as if the requester had called `REQUEST_JOIN` directly.

#### Join Requests

For an `application`-visibility guild, joining is a two-step flow: a non-member calls `REQUEST_JOIN` (or redeems an invite, see above), and an officer-or-above member later calls `APPROVE_JOIN_REQUEST` or `REJECT_JOIN_REQUEST`.

#### REQUEST_JOIN

Client to server:

```json
{ "type": "REQUEST_JOIN", "guild_id": "g_1" }
```

Validation:

- the guild must exist and not be `private` (`GUILD_NOT_FOUND` for both — see [Guild Visibility](#guild-visibility))
- the guild must not be `open` (`PROTOCOL_VIOLATION` — "guild is open, use `JOIN_GUILD` instead")
- the connection must not already be a member (`PROTOCOL_VIOLATION`)
- the connection must not already have a pending request for this guild (`JOIN_REQUEST_ALREADY_PENDING`)

On success, the requester receives:

```json
{ "type": "JOIN_REQUESTED", "guild_id": "g_1" }
```

...and every currently-connected officer-or-above member of the guild also receives, so officers don't have to poll `LIST_JOIN_REQUESTS` to notice a new one:

```json
{ "type": "JOIN_REQUEST_RECEIVED", "guild_id": "g_1", "user_id": "u_2", "username": "web_user" }
```

#### LIST_JOIN_REQUESTS

Client to server:

```json
{ "type": "LIST_JOIN_REQUESTS", "guild_id": "g_1" }
```

Validation: the guild must exist (`GUILD_NOT_FOUND`); the connection must be an officer or above (`NOT_GUILD_OFFICER` otherwise).

Response:

```json
{
  "type": "JOIN_REQUEST_LIST",
  "guild_id": "g_1",
  "requests": [
    { "user_id": "u_2", "username": "web_user", "requested_at": "2026-08-01T12:00:00Z", "display_name": null, "avatar_url": null }
  ]
}
```

#### APPROVE_JOIN_REQUEST / REJECT_JOIN_REQUEST

Client to server:

```json
{ "type": "APPROVE_JOIN_REQUEST", "guild_id": "g_1", "user_id": "u_2" }
{ "type": "REJECT_JOIN_REQUEST", "guild_id": "g_1", "user_id": "u_2" }
```

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be an officer or above (`NOT_GUILD_OFFICER` otherwise)
- a pending request for `user_id` must exist (`JOIN_REQUEST_NOT_FOUND` otherwise)

`APPROVE_JOIN_REQUEST` creates the membership (at the crew/member rank) and deletes the request; the approver receives:

```json
{ "type": "JOIN_REQUEST_APPROVED", "guild_id": "g_1", "user_id": "u_2" }
```

...and every connection currently identified as `u_2` (there may be more than one — multiple tabs/devices) receives `GUILD_JOINED`, the same shape `JOIN_GUILD`/`JOIN_VIA_INVITE` return, even though `u_2` never sent a `JOIN_GUILD` themselves. Nothing is sent to `u_2` if they aren't currently connected — they'll see the new membership via `LIST_GUILDS`/`LIST_MEMBERS` next time they connect.

`REJECT_JOIN_REQUEST` just deletes the request; the rejecter receives:

```json
{ "type": "JOIN_REQUEST_REJECTED", "guild_id": "g_1", "user_id": "u_2" }
```

...and every connection currently identified as `u_2`, if any, receives the same payload.

#### Roles

Roles are rank-based, not string-based: `guild_memberships.role_rank` is an integer, and every authorization check compares it against a named threshold (`kMemberRank = 0`, `kOfficerRank = 1`, `kOwnerRank = 2`) rather than a literal. `role_label` (e.g. `"Crew"`, `"Officer"`, `"Captain"`) is a cosmetic, per-guild display string resolved server-side from `role_rank` and never consulted by any authorization check — a client should gate UI on `role_rank`, not on the label's text.

#### LIST_MEMBERS

Client to server:

```json
{ "type": "LIST_MEMBERS", "guild_id": "g_1" }
```

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be a member of the guild (`NOT_GUILD_MEMBER` otherwise) — same precedent as `LIST_CHANNELS`

Response:

```json
{
  "type": "MEMBER_LIST",
  "guild_id": "g_1",
  "members": [
    {
      "user_id": "u_1",
      "username": "web_user",
      "role_rank": 2,
      "role_label": "Captain",
      "joined_at": "2026-07-14T18:00:00Z",
      "display_name": "Cap",
      "avatar_url": null
    }
  ]
}
```

This is a live read on every request — the roster is never cached by the server, unlike the guild/channel catalog.

`display_name`/`avatar_url` (`docs/social/friends-dms-design.md` §4.5) are resolved server-side from the account's profile settings (`display_name` falls back to the Discord display name/username and is never `null`; `avatar_url` is `null` when the user has no custom or Discord avatar) — present on every entry here and on every other roster/message/list response documented below that carries a `user_id`, except `PRESENCE_UPDATE`, which deliberately stays `user_id`/`status` only.

#### SET_MEMBER_ROLE

Client to server:

```json
{ "type": "SET_MEMBER_ROLE", "guild_id": "g_1", "user_id": "u_2", "role_rank": 1 }
```

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be the guild owner (`role_rank >= 2`; `NOT_GUILD_OWNER` otherwise — promoting/demoting is owner-only, same tier as `DELETE_GUILD`/`SET_GUILD_VISIBILITY`)
- `role_rank` must be an integer `>= 0` and `< 2` (`MALFORMED_MESSAGE` otherwise) — the owner rank itself is never a valid target for this message
- `user_id` must not be the guild's owner (`PROTOCOL_VIOLATION` otherwise) — ownership isn't reassignable through this message; see `LEAVE_GUILD`
- `user_id` must be a member of the guild (`NOT_GUILD_MEMBER` otherwise)

On success, the server broadcasts to every current guild member:

```json
{
  "type": "MEMBER_ROLE_UPDATED",
  "guild_id": "g_1",
  "user_id": "u_2",
  "role_rank": 1,
  "role_label": "Officer"
}
```

#### LIST_CHANNELS

Client to server:

```json
{
  "type": "LIST_CHANNELS",
  "guild_id": "g_1"
}
```

Validation:

- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be a member of the guild (`NOT_GUILD_MEMBER` otherwise)

Response:

```json
{
  "type": "CHANNEL_LIST",
  "guild_id": "g_1",
  "channels": [
    { "channel_id": "c_1", "name": "general", "channel_type": "TEXT" }
  ]
}
```

#### CREATE_CHANNEL

Client to server:

```json
{
  "type": "CREATE_CHANNEL",
  "guild_id": "g_1",
  "name": "general",
  "channel_type": "TEXT"
}
```

Validation:

- `name` must exist, be a string, be non-empty, and be at most `64` characters
- `channel_type` must exist and be exactly `"TEXT"` or `"VOICE"` (`MALFORMED_MESSAGE` otherwise)
- the guild must exist (`GUILD_NOT_FOUND`)
- the connection must be an officer or above in the guild (`role_rank >= 1`; `NOT_GUILD_OFFICER` otherwise — see [Roles](#roles) and [Security and Limits](#security-and-limits))

On success, the server broadcasts to **every current guild member**, including the owner:

```json
{
  "type": "CHANNEL_CREATED",
  "guild_id": "g_1",
  "channel_id": "c_2",
  "name": "general",
  "channel_type": "TEXT"
}
```

#### DELETE_CHANNEL

Client to server:

```json
{
  "type": "DELETE_CHANNEL",
  "guild_id": "g_1",
  "channel_id": "c_2"
}
```

Validation:

- the channel must exist and belong to the given guild (`CHANNEL_NOT_FOUND` otherwise)
- the connection must be the guild owner (`NOT_GUILD_OWNER` otherwise)

On success, the server clears the active channel for any connection that had it active and broadcasts to every current guild member:

```json
{
  "type": "CHANNEL_DELETED",
  "guild_id": "g_1",
  "channel_id": "c_2"
}
```

#### JOIN_CHANNEL

Client to server:

```json
{
  "type": "JOIN_CHANNEL",
  "channel_id": "c_2"
}
```

Validation:

- the channel must exist (`CHANNEL_NOT_FOUND`)
- the connection must be a member of the channel's guild (`NOT_GUILD_MEMBER`)
- the channel must be `TEXT` (`PROTOCOL_VIOLATION` for `VOICE` — not joinable this iteration)

On success, this implicitly replaces any previously active channel:

```json
{
  "type": "CHANNEL_JOINED",
  "guild_id": "g_1",
  "channel_id": "c_2"
}
```

#### LEAVE_CHANNEL

Client to server:

```json
{ "type": "LEAVE_CHANNEL" }
```

No `channel_id` — this operates on the connection's current active channel.

Validation:

- the connection must have an active channel (`NOT_IN_CHANNEL` otherwise)

Response:

```json
{
  "type": "CHANNEL_LEFT",
  "channel_id": "c_2"
}
```

#### CHANNEL_MESSAGE

Client to server:

```json
{
  "type": "CHANNEL_MESSAGE",
  "content": "hello"
}
```

No `channel_id` — the server targets the sender's current active channel rather than trusting a client-supplied id, so a connection cannot message a channel it hasn't joined.

Validation:

- the connection must have an active channel (`NOT_IN_CHANNEL` otherwise)
- `content` must exist, be a string, be non-empty, and be at most `500` characters

On success, the server broadcasts to every connection whose active channel matches, **including the sender**:

```json
{
  "type": "CHANNEL_MESSAGE",
  "channel_id": "c_2",
  "guild_id": "g_1",
  "message_id": 1,
  "timestamp": 1741104000,
  "user_id": "u_1",
  "username": "web_user",
  "content": "hello",
  "display_name": null,
  "avatar_url": null
}
```

`message_id` is generated from its own counter, independent of `CHAT_MESSAGE`'s.

#### FETCH_HISTORY

Client to server:

```json
{
  "type": "FETCH_HISTORY",
  "channel_id": "c_2",
  "before_seq": null,
  "limit": 50
}
```

`channel_id` is optional; omit it or send JSON `null` to fetch lobby (`CHAT_MESSAGE`) history instead of a channel's. `before_seq` is optional; omit it or send `null` to fetch the most recent page. `limit` is optional, defaults to `50`, and must be between `1` and `100`.

Validation:

- the client must be identified (`NOT_IDENTIFIED` otherwise)
- when `channel_id` is given: it must reference an existing channel (`CHANNEL_NOT_FOUND` otherwise), and the caller must be a member of that channel's guild (`NOT_GUILD_MEMBER` otherwise) — reading history requires the same membership `CHANNEL_MESSAGE` already requires to send, so reading is never looser than writing. The lobby has no such check, matching `CHAT_MESSAGE`'s fully-open model.
- `before_seq`, if present, must be an integer
- `limit`, if present, must be an integer in `[1, 100]`

Server to client:

```json
{
  "type": "MESSAGE_HISTORY",
  "channel_id": "c_2",
  "messages": [
    {
      "message_id": 41,
      "timestamp": 1741104000,
      "user_id": "u_1",
      "username": "web_user",
      "content": "hello",
      "display_name": null,
      "avatar_url": null
    }
  ],
  "has_more": true
}
```

`display_name`/`avatar_url` here are resolved fresh on every request (this whole response is a live read-through, never cached), unlike the same fields on `CHAT_MESSAGE`/`CHANNEL_MESSAGE`/`DM_MESSAGE` themselves, which are snapshotted at `IDENTIFY` — a profile edited after a message was sent shows the *old* profile in the original broadcast but the *current* one when that same message is later read back via `FETCH_HISTORY`.

`channel_id` in the response echoes the request (`null` for the lobby). `messages` is chronological (oldest first). `has_more` is `true` when older messages exist beyond this page — pass the oldest returned message's `message_id` as the next request's `before_seq` to page further back (keyset pagination, not offset-based).

This is a live read-through call to the internal API on every request — results are never cached by the server. See `docs/guilds/social-presence-design.md` §4 for the persistence design (write-side: `CHAT_MESSAGE`/`CHANNEL_MESSAGE` persist asynchronously, fire-and-forget with bounded retry, after the broadcast — a client can in principle receive a message before it's durably persisted).

### Friends

Not guild-scoped — a friendship is a relationship between two accounts, independent of any guild either is in. See `docs/social/friends-dms-design.md` §1 for the full design (data model, the invite-redemption-pattern reuse for friend codes, and the reverse-pending auto-accept case below). All require the connection to be identified first.

#### SEND_FRIEND_REQUEST

Client to server:

```json
{ "type": "SEND_FRIEND_REQUEST", "user_id": "u_2" }
```

Validation: `user_id` must reference an existing user (`USER_NOT_FOUND` otherwise); must not be the caller's own id (`PROTOCOL_VIOLATION`); caller and target must not already be friends (`PROTOCOL_VIOLATION`).

On success, two messages: `Scope::DIRECT` to the caller and `Scope::TARGETED` to every connection identified as the target (only sent if at least one exists):

```json
{ "type": "FRIEND_REQUEST_SENT", "user_id": "u_2" }
```

```json
{ "type": "FRIEND_REQUEST_RECEIVED", "user_id": "u_1" }
```

**Reverse-pending auto-accept**: if the target already has a pending request to the caller (i.e. the two were about to cross), no second request is created — the two become friends immediately instead, and both messages above are `FRIEND_ADDED` (see `ACCEPT_FRIEND_REQUEST` below) rather than `FRIEND_REQUEST_SENT`/`FRIEND_REQUEST_RECEIVED`.

#### ADD_FRIEND_BY_CODE

Client to server:

```json
{ "type": "ADD_FRIEND_BY_CODE", "code": "aB3kD9qP2x" }
```

Resolves `code` to a target user, then behaves exactly like `SEND_FRIEND_REQUEST` against that user — same validation, same response shapes (including the reverse-pending auto-accept case), plus `FRIEND_CODE_NOT_FOUND` if the code doesn't belong to any account.

#### ACCEPT_FRIEND_REQUEST

Client to server (`user_id` is the original requester):

```json
{ "type": "ACCEPT_FRIEND_REQUEST", "user_id": "u_1" }
```

Validation: a pending request from `user_id` to the caller must exist (`FRIEND_REQUEST_NOT_FOUND` otherwise).

On success, `Scope::TARGETED` to each participant's connections, same shape from each side:

```json
{ "type": "FRIEND_ADDED", "user_id": "u_2" }
```

#### REJECT_FRIEND_REQUEST / CANCEL_FRIEND_REQUEST

Client to server — `REJECT_FRIEND_REQUEST` is sent by the recipient of a pending request (`user_id` is the original requester); `CANCEL_FRIEND_REQUEST` is sent by the requester who sent it (`user_id` is the recipient):

```json
{ "type": "REJECT_FRIEND_REQUEST", "user_id": "u_1" }
```

```json
{ "type": "CANCEL_FRIEND_REQUEST", "user_id": "u_2" }
```

Validation: a matching pending request must exist (`FRIEND_REQUEST_NOT_FOUND` otherwise) — `REJECT_FRIEND_REQUEST` and `CANCEL_FRIEND_REQUEST` both delete the same row; only which party must be which distinguishes them.

On success, delivered to both participants (`Scope::DIRECT` to the caller, `Scope::TARGETED` to the other party):

```json
{ "type": "FRIEND_REQUEST_REJECTED", "user_id": "u_2" }
```

```json
{ "type": "FRIEND_REQUEST_CANCELED", "user_id": "u_1" }
```

#### REMOVE_FRIEND

Client to server:

```json
{ "type": "REMOVE_FRIEND", "user_id": "u_2" }
```

Validation: caller and `user_id` must currently be friends (`FRIEND_NOT_FOUND` otherwise).

On success, delivered to both participants:

```json
{ "type": "FRIEND_REMOVED", "user_id": "u_2" }
```

#### LIST_FRIENDS

Client to server: `{ "type": "LIST_FRIENDS" }`. Response (`Scope::DIRECT`):

```json
{ "type": "FRIEND_LIST", "friends": [ { "user_id": "u_2", "username": "web_user", "display_name": null, "avatar_url": null } ] }
```

No online/offline status embedded — a client intersects this against the `PRESENCE_UPDATE` stream it already receives, the same way a per-guild "who's online" view is computed from `LIST_MEMBERS`.

#### LIST_FRIEND_REQUESTS

Client to server: `{ "type": "LIST_FRIEND_REQUESTS" }`. Response (`Scope::DIRECT`):

```json
{
  "type": "FRIEND_REQUEST_LIST",
  "incoming": [ { "user_id": "u_3", "username": "web_user", "created_at": "2026-08-01T12:00:00Z", "display_name": null, "avatar_url": null } ],
  "outgoing": []
}
```

#### FETCH_FRIEND_CODE / REGENERATE_FRIEND_CODE

Client to server: `{ "type": "FETCH_FRIEND_CODE" }` or `{ "type": "REGENERATE_FRIEND_CODE" }`. Response (`Scope::DIRECT`) either way:

```json
{ "type": "FRIEND_CODE", "code": "aB3kD9qP2x" }
```

`REGENERATE_FRIEND_CODE` immediately invalidates the previous code — there is no grace period, and no `revoked_at`/`use_count` the way guild invites have, since a friend code has no multi-use-tracking concept: exactly one code is live per account at a time.

### Blocking

See `docs/social/friends-dms-design.md` §2 for the full design (what blocking does, the silent-failure rationale below, and the presence-exclusion mechanism). All three require the connection to be identified first.

#### BLOCK_USER

Client to server:

```json
{ "type": "BLOCK_USER", "user_id": "u_2" }
```

Validation: `user_id` must not be the caller's own id (`PROTOCOL_VIOLATION`); must reference an existing user (`USER_NOT_FOUND`). Blocking an already-blocked user is idempotent success, not an error.

On success, in the same transaction: any pending friend request between the two (either direction) is deleted, and an existing friendship is removed. Response (`Scope::DIRECT`, to the caller only — **the target receives no notification**, silent per the recommendation below):

```json
{ "type": "USER_BLOCKED", "user_id": "u_2" }
```

From this point on, the blocked user (`u_2` here) cannot send the blocker a new friend request, cannot start or continue a DM with them, and stops receiving the blocker's `PRESENCE_UPDATE`s — all silently (see below).

#### UNBLOCK_USER

Client to server: `{ "type": "UNBLOCK_USER", "user_id": "u_2" }`. Validation: an active block from the caller to `user_id` must exist (`USER_NOT_FOUND` otherwise — reused, not a distinct "no such block" code). Response (`Scope::DIRECT`, silent to the target, same as `BLOCK_USER`):

```json
{ "type": "USER_UNBLOCKED", "user_id": "u_2" }
```

Does **not** restore any friendship or pending request that existed before the block — both parties start from "no relationship."

#### LIST_BLOCKS

Client to server: `{ "type": "LIST_BLOCKS" }`. Response (`Scope::DIRECT`):

```json
{
  "type": "BLOCK_LIST",
  "blocked": [
    { "user_id": "u_2", "username": "web_user", "blocked_at": "2026-08-01T12:00:00Z", "display_name": null, "avatar_url": null }
  ]
}
```

#### Silent failure, not an explicit error

A blocked user reaching for the blocker gets exactly the response an unrelated, ordinary failure would produce — never a distinguishing `BLOCKED`-style code:

- `SEND_FRIEND_REQUEST`/`ADD_FRIEND_BY_CODE` against a blocked pair returns `USER_NOT_FOUND`, identical to targeting a `user_id` that doesn't exist.
- `DM_SEND` against a blocked pair returns `DM_NOT_PERMITTED`, identical to an ordinary stranger with no shared friendship or guild (see [Direct Messages](#direct-messages)).
- Presence: the blocked user simply never receives the blocker's `PRESENCE_UPDATE` — no error, no signal, indistinguishable from the blocker never having been online.
- Profile: `GET /api/users/:id/profile` (a REST endpoint, not part of this WebSocket protocol) returns the same 404 a nonexistent user would.

No code path anywhere reveals "you're blocked" as distinct from "this wouldn't have worked anyway" — deliberately, to avoid the harassment feedback loop an explicit signal would enable (a blocked user probing whether a specific action's failure means "blocked" vs. "ordinary" would otherwise get a confirming answer).

#### Presence exclusion mechanism

`PRESENCE_UPDATE` is normally `Scope::BROADCAST` (see [PRESENCE_UPDATE](#presence_update)) — every identified client gets every transition. When the presence subject has blocked at least one user, their `PRESENCE_UPDATE` is instead delivered to every currently-identified connection *except* those identified as a user they've blocked — still effectively broadcast-shaped for everyone else, just with that one exclusion. A user with no active blocks is entirely unaffected; this never applies in the other direction (a blocked user's own presence is still broadcast normally, including to the person who blocked them — see the Scope note above on why full bidirectional invisibility isn't built).

### Direct Messages

1:1 conversations only — no group DMs (see `docs/social/friends-dms-design.md`'s Scope section for that as a future extension). A DM conversation is addressed by the other participant's `user_id` on every message here — never a separate conversation id; the server resolves/creates the underlying conversation record internally. See `docs/social/friends-dms-design.md` §3 for the full design, including the permission model's re-check-on-every-send resolution and how this reuses (not reinvents) `docs/guilds/social-presence-design.md` §4's message-persistence architecture. All three require the connection to be identified first.

#### DM_SEND

Client to server:

```json
{ "type": "DM_SEND", "user_id": "u_2", "content": "hello" }
```

Validation: `content` must be non-empty and at most 500 characters (`MALFORMED_MESSAGE`, same limit as `CHAT_MESSAGE`); `user_id` must not be the caller's own id (`PROTOCOL_VIOLATION`); the caller and `user_id` must be friends or share at least one guild membership, and neither must have blocked the other (`DM_NOT_PERMITTED` otherwise — this single code covers both "no shared context" and "blocked," deliberately indistinguishable, same reasoning as [Blocking](#blocking)'s silent-failure section). This permission check runs fresh on **every** `DM_SEND`, not once when a conversation starts — a thread that was legitimately opened while the two shared a guild goes silently inert (new sends rejected) if that guild is later left and the two never became friends; existing history stays fully readable regardless.

When the server cannot check the peer's block list (for example because the internal API failed or timed out), the DM is refused with `INTERNAL_ERROR`: it is neither delivered nor persisted.

On success, `Scope::TARGETED` to every connection identified as either participant:

```json
{
  "type": "DM_MESSAGE",
  "message_id": 7,
  "timestamp": 1741104000,
  "user_id": "u_1",
  "username": "web_user",
  "content": "hello",
  "display_name": null,
  "avatar_url": null
}
```

Same shape `CHAT_MESSAGE`'s broadcast already uses — no separate `recipient_id`/`conversation_id` field. A receiving client determines which conversation this belongs to exactly the way it already determines "is this my own echo or someone else's" for `CHAT_MESSAGE`: compare `user_id` to its own identified id.

Revised at implementation (`docs/social/friends-dms-design.md` §4.5): the original design shipped this without a `username` field at all, unlike `CHAT_MESSAGE`/`CHANNEL_MESSAGE` — added here (alongside `display_name`/`avatar_url`) so a DM thread can render a sender name without cross-referencing another response.

Persisted fire-and-forget with bounded retry, reusing `docs/guilds/social-presence-design.md` §4.5's Option B directly — nothing about DMs changes that tradeoff.

#### FETCH_HISTORY (DM scope)

[FETCH_HISTORY](#fetch_history) gains a `peer_id` field, mutually exclusive with `channel_id` (send at most one; both omitted still means the lobby):

```json
{ "type": "FETCH_HISTORY", "peer_id": "u_2", "before_seq": null, "limit": 50 }
```

No permission check beyond identification — reading history never depends on `DM_SEND`'s permission check being currently true, only on the caller actually being a participant in the resolved conversation, which is automatic (the conversation is always resolved from the caller's own id and `peer_id`, never a client-supplied conversation id). A `peer_id` with no conversation yet yields an empty page, not an error — same "empty is a valid, distinct state" reasoning `LIST_INVITES` already uses.

Response, extended with a `peer_id` echo alongside the existing `channel_id` (exactly one of the two is non-null):

```json
{ "type": "MESSAGE_HISTORY", "channel_id": null, "peer_id": "u_2", "messages": [], "has_more": false }
```

#### LIST_DM_CONVERSATIONS

Client to server: `{ "type": "LIST_DM_CONVERSATIONS" }`. Response (`Scope::DIRECT`):

```json
{
  "type": "DM_CONVERSATION_LIST",
  "conversations": [
    {
      "peer_id": "u_2",
      "username": "web_user",
      "display_name": null,
      "avatar_url": null,
      "last_message_at": "2026-08-01T12:00:00Z"
    }
  ]
}
```

Deliberately minimal — no message previews. Unread counts are a separate pair of message types below, not embedded here.

Revised at implementation (`docs/social/friends-dms-design.md` §4.5): the original design shipped each entry with only `peer_id`/`last_message_at` — unrenderable as a conversation list without a name. `username` is mandatory here (unlike `display_name`/`avatar_url`, which are `null` when unset), the same as every other roster/list entry.

#### MARK_DM_READ

Client to server:

```json
{ "type": "MARK_DM_READ", "user_id": "u_2", "up_to_message_id": 7 }
```

`user_id` is the peer — never a separate conversation id, same rule as every other message in this section. `up_to_message_id` is a `DM_MESSAGE`'s `message_id` (the shared DM `seq`, §4.2), not the peer's own id. Validation: `up_to_message_id` must not exceed the highest `message_id` the server has issued for any DM so far — checked against the C++ server's own in-memory counter, not a Postgres lookup, since `DM_SEND` broadcasts `DM_MESSAGE` synchronously but persists it asynchronously (fire-and-forget, bounded retry, §3.4/§4.5's Option B); a client can legitimately send this for a `message_id` it just received before that write lands, and a database check would wrongly reject it. The caller and `user_id` must also have an existing DM conversation (at least one message ever sent between them) — this part *is* a Postgres lookup, and both this and an out-of-range `up_to_message_id` collapse to the same `MALFORMED_MESSAGE`, deliberately indistinguishable (same posture as `DM_NOT_PERMITTED`). The bound check does not confirm `up_to_message_id` belongs to *this* conversation specifically (only that the server issued it to someone, for some DM) — deliberately: a marker only ever affects the caller's own read state for a conversation they're already confirmed to have, so a value from an unrelated conversation can't leak or alter anything, only mis-set the caller's own marker. Monotonic: a lower `up_to_message_id` than the caller's current marker for that conversation never moves it backward, but still succeeds — idempotent, not an error, since a retried or out-of-order client call is the ordinary case this matters for.

On success, `Scope::TARGETED` to every connection currently identified as the caller — self-inclusive, same pattern `DM_SEND`'s own broadcast uses for the sender's other open tabs — and **only** the caller, never `user_id`. This is read-state sync across one person's own sessions/devices, not a read receipt the other party would see:

```json
{ "type": "DM_READ", "user_id": "u_2", "up_to_message_id": 7, "unread": 0 }
```

`up_to_message_id` here is the caller's *current* marker after the call (unchanged from before if the request's value was behind it); `unread` is the number of messages from `user_id` still after that marker, capped the same way `FETCH_UNREAD_COUNTS` is below.

Rate limited (see Rate Limits below) as a backstop — a client is expected to debounce its own sends well under the limit. The web client (the reference implementation, `docs/social/friends-dms-design.md` §3.7) marks the open conversation read up to its newest `message_id` when the conversation is opened, when a new message arrives while that conversation is open and the tab visible and focused, and when the tab becomes visible or the window regains focus. Sends are debounced ~1.5s with at most one in flight; an `ERROR` whose `request_type` is `MARK_DM_READ` is retried once after ~2s, silently, then dropped until the next trigger.

#### FETCH_UNREAD_COUNTS

Client to server: `{ "type": "FETCH_UNREAD_COUNTS" }`. Not part of the `IDENTIFY` burst — the client calls this itself once `IDENTIFY` completes, and again on any reconnect, same timing as `LIST_DM_CONVERSATIONS`. Response (`Scope::DIRECT`):

```json
{ "type": "UNREAD_COUNTS", "counts": { "u_2": 3, "u_5": 100 } }
```

An object keyed by peer `user_id`, not an array — an absent key means 0 unread, the same "missing is a real, valid state" shape `LIST_INVITES`/`LIST_DM_CONVERSATIONS` already use elsewhere, so only peers with at least one unread message appear at all. Each count is capped at 100; the client shows "99+" at that cap. Messages from a user the caller has blocked (either direction) still count — blocking doesn't delete history or stop a conversation from being readable, so it doesn't stop it being *unread* either.

**Known limitation:** `unread`/`UNREAD_COUNTS` both read Postgres, which `DM_SEND` writes to asynchronously after already broadcasting (fire-and-forget, bounded retry) — a message that was just sent but hasn't been persisted yet is transiently undercounted, correcting itself once the next `MARK_DM_READ`/`FETCH_UNREAD_COUNTS` runs after that write lands. `up_to_message_id`'s own validation doesn't have this problem (see `MARK_DM_READ` above), only the *count* does.

### ERROR

Server to client:

```json
{
  "type": "ERROR",
  "code": "MALFORMED_MESSAGE",
  "message": "CHAT_MESSAGE content must not be empty",
  "request_type": "CHAT_MESSAGE"
}
```

`request_type` is the `type` of the client request this `ERROR` answers, so a client can tell which of its requests failed — e.g. silently retry a background `MARK_DM_READ` without showing a user-facing error, while still surfacing a failed `DM_SEND`. It is present on every `ERROR` sent in reply to a request, including `PROTOCOL_VIOLATION` for an unknown message type (where it echoes the unknown type as sent, truncated only when the `ERROR` would otherwise exceed the `1 MiB` frame limit, see [Transport and Framing](#transport-and-framing)). It is absent when there is no request to name: a frame that isn't JSON, isn't an object, or has no string `type` gets no `ERROR` at all (the server logs and drops it), and an unprompted `ERROR` such as `SESSION_CONTEXT_UNAVAILABLE` (see [Asynchronous IDENTIFY Hydration](#asynchronous-identify-hydration)) carries none. Additive: `code` and `message` are unchanged, and a client that ignores `request_type` behaves exactly as before. Set centrally by the server's dispatcher, not per handler, so a new message type gets it automatically. The gateway's own `GATEWAY_ERROR` (see `docs/architecture/gateway-transport.md`) is not a server `ERROR` and does not carry it.

Current error codes used by the implementation:

| Code | Meaning |
|---|---|
| `UNSUPPORTED_VERSION` | `HELLO.version` is not supported |
| `PROTOCOL_VIOLATION` | message type or sequencing is invalid |
| `MALFORMED_MESSAGE` | required fields are missing or invalid |
| `NOT_IDENTIFIED` | client attempted chat before successful `IDENTIFY` |
| `INTERNAL_ERROR` | missing internal context for request processing, or the response would exceed the `1 MiB` frame limit (see [Transport and Framing](#transport-and-framing)), or the internal API failed, timed out or is overloaded |
| `AUTH_REQUIRED` | `IDENTIFY` sent without a `session_token` |
| `INVALID_SESSION` | `session_token` is malformed, has an invalid signature, or was issued for a different audience or by a different issuer (missing `iss` included) |
| `SESSION_EXPIRED` | `session_token` has passed its expiry |
| `SESSION_REVOKED` | `session_token` references a session that has been revoked |
| `GUILD_NOT_FOUND` | referenced `guild_id` does not exist |
| `CHANNEL_NOT_FOUND` | referenced `channel_id` does not exist, or does not belong to the given guild |
| `NOT_GUILD_MEMBER` | action requires guild membership the caller doesn't have |
| `NOT_GUILD_OWNER` | action is owner-only and the caller isn't the owner |
| `NOT_GUILD_OFFICER` | action requires officer-or-above (`role_rank >= 1`) and the caller doesn't have it |
| `NOT_IN_CHANNEL` | `CHANNEL_MESSAGE` or `LEAVE_CHANNEL` sent with no active channel |
| `INVITE_NOT_FOUND` | referenced invite `code` does not exist, or does not belong to the given guild (`REVOKE_INVITE`) |
| `INVITE_EXPIRED` | invite's `expires_at` has passed |
| `INVITE_REVOKED` | invite has been revoked |
| `INVITE_MAX_USES_REACHED` | invite's `use_count` has reached its `max_uses` |
| `GUILD_REQUIRES_APPROVAL` | `JOIN_GUILD` attempted against an `application`-visibility guild — use `REQUEST_JOIN` instead |
| `JOIN_REQUEST_ALREADY_PENDING` | `REQUEST_JOIN` sent while a request for that guild is already pending |
| `JOIN_REQUEST_NOT_FOUND` | `APPROVE_JOIN_REQUEST`/`REJECT_JOIN_REQUEST` referenced a user with no pending request |
| `USER_NOT_FOUND` | referenced `user_id` does not exist |
| `FRIEND_REQUEST_NOT_FOUND` | `ACCEPT_FRIEND_REQUEST`/`REJECT_FRIEND_REQUEST`/`CANCEL_FRIEND_REQUEST` referenced no matching pending request |
| `FRIEND_NOT_FOUND` | `REMOVE_FRIEND` referenced a user the caller isn't currently friends with |
| `FRIEND_CODE_NOT_FOUND` | `ADD_FRIEND_BY_CODE`'s `code` does not belong to any account |
| `DM_NOT_PERMITTED` | `DM_SEND` sent to a user who isn't a friend and shares no guild with the caller, or where either party has blocked the other (deliberately indistinguishable — see [Blocking](#blocking)) |
| `RATE_LIMITED` | caller exceeded the per-user, per-action rate limit for the message type just sent — see [Rate Limits](#rate-limits) for which types are limited and at what threshold. Retry after a pause; no `retry_after` field is included |
| `SESSION_HYDRATING` | `DM_SEND` sent before the connection's post-`IDENTIFY` account-context load (blocks/friends/profile — see [Asynchronous IDENTIFY Hydration](#asynchronous-identify-hydration)) has finished. Retryable — the client should wait briefly and resend, not treat this as a permanent failure |

## Asynchronous IDENTIFY Hydration

`IDENTIFIED` is sent as soon as the session token is verified — it does not
wait for the connection's blocks/friends/profile data to finish loading
from the internal API. That load happens on a background worker so a
slow or unreachable internal API can never stall the single-threaded
server's handling of *other* connections' traffic, which a synchronous
load would (this was a real problem before: up to ~15s of blocked traffic
for every other connection during one slow `IDENTIFY`).

Two consequences a client should handle:

- **A `DM_SEND` sent immediately after `IDENTIFIED`** may return
  `SESSION_HYDRATING` if the background load hasn't finished yet — this is
  normal, not an error condition; wait briefly and resend. `CHAT_MESSAGE`/
  `CHANNEL_MESSAGE` are unaffected (they don't depend on this data) and the
  connection's own `PRESENCE_UPDATE` (`online`) is not broadcast until the
  load succeeds either, for the same reason: broadcasting online before
  the blocked-user exclusion list is known would let a blocking user's
  intent be silently unenforced for that window.
- **If the internal API stays unreachable for the load's entire retry
  budget** (bounded, currently well under a minute — the server does not
  retry forever), the server sends `SESSION_CONTEXT_UNAVAILABLE` and closes
  the connection, rather than proceeding indefinitely with an empty,
  unenforced block list. The client should treat this like any other
  disconnect and reconnect/re-`IDENTIFY` from scratch. **Known limitation**:
  the web client has no automatic reconnect logic today
  (`docs/known-issues.md`), so this currently surfaces as a dropped
  connection the user must refresh to recover from — a real, disclosed
  tradeoff of choosing a bounded retry window over retrying forever, not an
  oversight.

## Rate Limits

In-memory, per-process, per-`user_id`, reset on server restart (`util::RateLimiter`) — a separate mechanism from the web app's Redis-backed limiter on its own `/api/*` routes, since these actions never leave the C++ process. Not designed in a planning document ahead of time; illustrative starting points, easy to retune:

| Message type | Limit | Notes |
|---|---|---|
| `CREATE_INVITE` | 20 / hour | |
| `JOIN_VIA_INVITE` | 10 / minute | blunts brute-forcing invite codes, alongside code entropy (`docs/guilds/social-presence-design.md` §1.2) |
| `REQUEST_JOIN` | 5 / minute | |
| `SEND_FRIEND_REQUEST`, `ADD_FRIEND_BY_CODE` | 10 / minute, shared bucket | shared so alternating between the two doesn't double the effective rate |
| `REMOVE_FRIEND` | 10 / minute | same rate as adding a friend, in its own bucket: removing friends doesn't use up the friend request budget |
| `BLOCK_USER` | 10 / minute, shared bucket with `UNBLOCK_USER` | same rate as a friend request: also one deliberate action on one other user |
| `UNBLOCK_USER` | 10 / minute, shared bucket with `BLOCK_USER` | shared because each undoes the other: alternating between the two on one user would otherwise double the effective rate |
| `REGENERATE_FRIEND_CODE` | 3 / hour | |
| `CREATE_GUILD` | 10 / hour | |
| `CHAT_MESSAGE` | 20 / 10 seconds | |
| `CHANNEL_MESSAGE` | 20 / 10 seconds | separate bucket per user, not per channel |
| `DM_SEND` | 20 / 10 seconds | |
| `MARK_DM_READ` | 10 / 10 seconds | a backstop against a misbehaving client — the web client is expected to debounce its own sends well under this |

Every other message type (`LIST_*`, `JOIN_GUILD`, `LEAVE_*`, `SET_MEMBER_ROLE`, `SET_GUILD_VISIBILITY`, `APPROVE_JOIN_REQUEST`/`REJECT_JOIN_REQUEST`, `FETCH_HISTORY`, `FETCH_UNREAD_COUNTS`, ...) is currently unthrottled.

## Behavior Notes

- `SESSION_CONTEXT_UNAVAILABLE` is sent, unprompted, immediately before the
  server closes a connection whose [asynchronous IDENTIFY
  hydration](#asynchronous-identify-hydration) never succeeded within its
  retry budget. It is the only case where the server sends an `ERROR` before
  ending a connection on its own. The server also closes a connection,
  without an `ERROR`, when the session is revoked, when the client sends an
  invalid frame size (zero or over `1 MiB`), and when the client is a slow
  consumer (next bullet).
- **Slow consumers**: the server may close a connection whose unsent outbound
  data exceeds an implementation limit, or that makes no write progress for a
  period while data is waiting. No `ERROR` is sent first, because there is no
  room to send it. Clients must treat this like any other disconnect:
  reconnect and re-`IDENTIFY`. The user's `offline` `PRESENCE_UPDATE` goes out
  under the same rules as for any disconnect (see
  [PRESENCE_UPDATE](#presence_update)). The current limits are 4 MiB queued
  and 30 seconds without progress; they are implementation details, not
  protocol guarantees, and may change without a protocol change.
  A client that sends requests faster than it reads the replies is throttled
  rather than disconnected: the server stops reading from its connection while
  too many replies are waiting, and resumes once the client has read most of
  them. No request is lost or reordered, only delayed. A throttled client that
  reads nothing at all is still disconnected after the period above, and
  messages it did not ask for (broadcasts, presence, direct messages) still
  count toward the limit.
- **Request order**: requests on one connection are processed one at a time, in
  the order received. Unrequested messages (broadcasts, presence, events caused
  by other users) may arrive between a request and its reply. What happens to
  requests not yet started when the connection ends is described in the next
  bullet. A request that cannot start within 5 s of its turn coming (server busy) gets an `ERROR` with
  code `INTERNAL_ERROR` and its `request_type`, and was not applied; that
  `ERROR` can arrive later than 5 s. The code alone does not tell the client
  that a request was not applied: `INTERNAL_ERROR` also covers an internal API
  call that timed out, whose change may have been made. The 5 s limit is an
  implementation detail, not a protocol guarantee, and may change without a
  protocol change.
- **Requests sent just before disconnecting**: a client may send requests and
  close at once. The server processes the complete requests it received before
  the end of the stream, in order, and then closes the connection. An incomplete
  last frame is dropped. Limits:
  - Replies to these requests are best effort. Once the last request is
    processed, the server writes what the socket takes at that moment and drops
    the rest. A client that needs every reply must keep the connection open
    until it has read them.
  - A client that shut down only its sending side is still throttled as
    described under "Slow consumers": its remaining requests are processed as
    it reads the replies, and dropped if it reads nothing for the stall period.
  - A client that is gone (it closed the connection or reset it) cannot receive
    anything. Its remaining requests are processed until 1 MiB of messages it
    can no longer receive has accumulated, and the ones after that are dropped.
    This limit is an implementation detail, like those of "Slow consumers".
  - When the server is the one ending the connection (revoked session, failed
    `IDENTIFY` hydration, slow consumer, invalid frame size, server shutdown),
    requests not yet started are dropped.
- The server is authoritative.
- The gateway is transport-only and does not validate protocol payloads.
- Valid `CHAT_MESSAGE` responses are broadcast to all identified clients. `BROADCAST` never reaches a connection that hasn't completed `IDENTIFY` — an unauthenticated socket sees no lobby chat and no presence.
- Non-chat responses are returned only to the originating client.
- `PRESENCE_UPDATE` is also broadcast to all identified clients, but unlike `CHAT_MESSAGE` it isn't triggered by any client-sent message — it's emitted by the server's own connection-lifecycle handling (a successful `IDENTIFY`, or a detected disconnect) on a 0↔1 connection-count transition (see [PRESENCE_UPDATE](#presence_update)).
- Guild/channel responses that need to reach more than one connection but not literally everyone (`MEMBER_LEFT`, `GUILD_DELETED`, `CHANNEL_CREATED`, `CHANNEL_DELETED`, `CHANNEL_MESSAGE`, `MEMBER_ROLE_UPDATED`, `GUILD_VISIBILITY_CHANGED`, `JOIN_REQUEST_RECEIVED`, `GUILD_JOINED`, and the copy of `JOIN_REQUEST_REJECTED` delivered to the rejected user) use a third delivery mode, `TARGETED`: the handler computes the exact set of recipient connections (e.g. "current members of this guild," "connections with this channel active," or "every connection currently identified as this specific user_id") and the server delivers only to that set. This is distinct from `BROADCAST`, which always means every identified client. The Friends messages (`FRIEND_REQUEST_RECEIVED`, `FRIEND_ADDED`, and the copies of `FRIEND_REQUEST_REJECTED`/`FRIEND_REQUEST_CANCELED`/`FRIEND_REMOVED` delivered to the other party) all use the "every connection currently identified as this specific user_id" variant, not a guild-membership-based one, since friendship isn't guild-scoped. `GUILD_JOINED` uses it too: it reaches every connection of the user who became a member, except that after `CREATE_GUILD` the requesting connection receives `GUILD_CREATED` instead. `DM_READ` uses the same variant, but targets the *caller's own* `user_id` (self-inclusive, every one of the caller's own sessions/devices), never the DM peer's, since it's read-state sync across one person's sessions, not a read receipt the other party would see.
- A single client action can trigger more than one outgoing message to different recipients with different payloads (`CREATE_GUILD`, `JOIN_VIA_INVITE`'s `application`-mode diversion, `REQUEST_JOIN`, `APPROVE_JOIN_REQUEST`, `REJECT_JOIN_REQUEST`, and every Friends action in the previous bullet): the dispatcher returns a list of messages per incoming message, not just one, and each is delivered independently per its own `scope`.

## Security and Limits

Current implementation limitations:

- authorization is rank-based (`role_rank`, [Roles](#roles)) with exactly three reachable tiers today (crew/officer/owner) — no general, delegable permission system yet (see `docs/guilds/design.md`, "Future Permission Hook", and `docs/guilds/social-presence-design.md` §2)
- guild privacy exists (`visibility`: `open`/`application`/`private` — see [Guild Visibility](#guild-visibility)) but only at the guild level, not per-channel or per-message; an `open` guild (the default) still has none
- invite codes are the only access-control boundary for `application`/`private` guilds — a leaked/forwarded code grants whatever that guild's mode allows (direct membership for `private`, a join request for `application`); there is no per-invite audience restriction
- a leaked/forwarded friend code (`ADD_FRIEND_BY_CODE`) lets anyone send its owner a friend request — unlike a guild invite this never grants anything unilaterally (friendship still requires the recipient to accept), so the exposure is a request, not membership
- presence (`PRESENCE_UPDATE`) leaks online/offline status across guild boundaries — every identified client learns it for every other identified user, regardless of shared guild membership. Consistent with, not a regression from, the existing baseline above (guild existence and membership-by-id are already visible to every identified client with no privacy model)
- `VOICE` channels are metadata-only: the type is modeled and validated, but there is no audio transport or voice presence
- no TLS between gateway and server (plain TCP)
- rate limiting on protocol messages covers invite creation/redemption, join requests, friend requests/codes, friend removal, blocking/unblocking, guild creation, the three message-send types, and `MARK_DM_READ` (see [Rate Limits](#rate-limits) for exact thresholds); everything else is unthrottled. The web app's own `/api/*` routes (OAuth, profile, appearance, avatar) are separately rate limited (Redis-backed)
- sessions and presence are in-memory and reset when the server restarts (clients must reconnect and re-`IDENTIFY`); identity, guilds, channels, memberships, messages, friends, blocks, and profiles are durable in Postgres via the web app's internal API
- message persistence is asynchronous with bounded retry, so a message that was delivered live can be missing from history if the persistence path stays down past the retry budget

Do not treat the current protocol as production-ready for untrusted environments.

## Related Documentation

- See [../../gateway/README.md](../../gateway/README.md) for gateway transport behavior.
- See [../../server/README.md](../../server/README.md) for current server implementation details.
- See [../../docs/guilds/design.md](../../docs/guilds/design.md) for the guild/channel feature's original design rationale and data model (a design record — permissions, privacy, and persistence were later implemented; see `docs/guilds/social-presence-design.md`).
