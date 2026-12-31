# Internal API Executor: Moving Handler HTTP Calls off the Event Loop

**Status: proposed (2026-12-24), decisions recorded 2026-12-28, executor class
built 2026-12-30 but not used by the server yet.**
Design note for [#113](https://github.com/LukaBsr/CIG-Nexus/issues/113). It
implements step 3 of the
[architecture review's decision](review-2026-12.md#5-decision) (Trajectory 1)
and fixes finding 1 of that review.

Today 37 protocol handler call sites, plus the revocation poll, make a
blocking HTTP request on the only thread that serves clients. This note
moves them to a small thread pool. The handler describes the call and what
to do with its result; a worker makes the call; the loop thread applies the
result and sends the replies. Server state stays single-threaded.

It plugs into the loop of [`event-loop-design.md`](event-loop-design.md)
(`epoll`, `LoopWaker`, `Timers`, the post-I/O phase, `closeConnection()`,
generation-tagged `ConnectionId`). No message type, field or error code
changes. Two spec sentences do (§6.2).

**2026-12-30:** decision 6 (§13) is built, in its own PR
([#144](https://github.com/LukaBsr/CIG-Nexus/issues/144)): hydration gives
up its retries at shutdown and the server has a 20 s `stop_grace_period`.
§7.4 is updated; §2.1 describes the worker before that change.

**2026-12-30:** decision 4 (§13) is built too, ahead of PR 4
([#143](https://github.com/LukaBsr/CIG-Nexus/issues/143)): CI runs the
server tests under ThreadSanitizer (§12.4).

**2026-12-30:** PR 4 (§11) is built: `protocol::InternalCallExecutor`, as §7
describes it, with the tests of §12.1. Nothing in `Server` uses it before
PR 6. Choices this note left open:

- The revocation poll (§8.3) has its own function, `submitToFront()`, which
  §7 does not list. Its call never expires and is accepted when the queue is
  full. While it waits it takes a place in the queue, so `submit()` can refuse
  one call earlier. "At most one in flight" is for the caller to ensure.
- A call may still start exactly at its deadline; it expires after it. The 5 s
  limit itself is not in the executor: the caller computes `start_before`. An
  expired call keeps its place in the queue until a worker picks it up.
- Calls submitted before `start()` wait for it. `stop()` is final: later calls
  are refused, and `start()` does nothing.
- Every completion returns its call object, but `finish()` may only be called
  on a `Done` one: the others have no result.
- The executor logs an exception thrown by `run()`, with the request id. The
  completion does not carry its text.
- The counter of queued calls (§12.4) and the durations to log (§13,
  decision 8) are left to PR 6, their first user.

**2026-12-30:** PR 5 (§11) is built: `RequestGate` and `requestKeys()`, not
wired into the server yet. Where §4 and §5 left a choice, or the code differs
from their wording:

- `requestKeys()` takes the caller's session, not only its user id, because it
  has to know whether the caller has identified. It returns `nullopt` for a
  type that is not in the table, and a test compares the table with the
  registered routes.
- When one of two ids is malformed, the other one still gives its key.
- A user who targets themselves needs the same key twice. The gate merges the
  two (exclusive wins), otherwise the request would wait for itself.
- The gate refuses a second request on a busy connection instead of queueing
  it. Its keys can depend on what the first one does (`IDENTIFY`), so they are
  computed when the frame is taken from `unprocessed_frames`.
- The gate itself keeps the list of granted requests that §5.4 calls
  `granted_`, and `reapAndFlush()` will take them from it one at a time. If a
  connection closes between the grant and the dispatch, its keys are released
  at once.
- The 5 s limit of §6.3 is checked when a granted request is taken from that
  list. It expires after more than 5 s, not at exactly 5 s. An expired request
  has left the gate: it holds no key and its connection is free.

All `file:line` citations are against `main` at `b8cd946`. Handler files are
under `server/src/protocol/handlers/`.

Where #113's questions are answered:

| Question | Decision | Section |
|---|---|---|
| How a handler says "reply when this completes" | it returns an `InternalCall` instead of messages | §3 |
| Ordering | one request in flight per connection, plus FIFO keys per guild and user across connections | §4 |
| Connection closed or state changed meanwhile | the result is always applied, only the direct reply is lost | §5 |
| Errors and timeouts | existing codes, `INTERNAL_ERROR` for the executor's own failures | §6 |
| Pool size, queue bound, curl handles, shutdown | 4 threads, 1024 calls, shared handle list, executor stops first | §7 |
| Fold the two workers in? | hydration later, persistence never | §8 |
| Split `InternalApiClient`? | yes, as separate steps after the migration | §9 |

---

## 1. Current behavior

### 1.1 Counts

#113 says "about 37" call sites and 41 methods. Checked against the code:

| | Count |
|---|---|
| Call sites in protocol handlers | **37** (exact) |
| Handler functions containing them | 36 (`canSendDm()` holds two) |
| Message types that can reach one | 35 of the 43 routes in `ServerRoutes.cpp` |
| Other call sites on the loop thread | 3 (§1.3) |
| **Total on the loop thread** | **40** |
| Call sites on worker threads | 3 (`MessagePersistenceWorker.cpp:76`, `SessionHydrationWorker.cpp:77` and `:80`) |
| `InternalApiClient` methods | **40, not 41** (the 41st `virtual` is the destructor) |

One of the 40 methods, `fetchUserProfile`, has no caller in `server/src`.
The 8 routes with no internal call are `HELLO`, `CHAT_MESSAGE`, `IDENTIFY`,
`LIST_GUILDS`, `LIST_CHANNELS`, `JOIN_CHANNEL`, `LEAVE_CHANNEL` and
`CHANNEL_MESSAGE`.

### 1.2 Handler calls

Every reply depends on the result of the call, so none of the 37 can become
fire-and-forget. "State after success" is what the handler changes in
memory once the call returns: sessions (`SessionManager`), the
write-through cache (`GuildManager`) or a counter. "Others notified" means
a `TARGETED` message to connections other than the caller's.

**Reads (no state change, `DIRECT` reply, `INTERNAL_ERROR` on failure)**

| Message type | Site | Method |
|---|---|---|
| `LIST_MEMBERS` | `GuildHandler.cpp:397` | `fetchGuildMembers` |
| `FETCH_HISTORY` (lobby, channel) | `ChannelHandler.cpp:449` | `fetchMessages` |
| `FETCH_HISTORY` (DM) | `DMHandler.cpp:250` | `fetchMessages` |
| `LIST_DM_CONVERSATIONS` | `DMHandler.cpp:288` | `fetchDmConversations` |
| `LIST_INVITES` | `InviteHandler.cpp:168` | `fetchInvites` |
| `LIST_JOIN_REQUESTS` | `JoinRequestHandler.cpp:155` | `fetchJoinRequests` |
| `LIST_FRIENDS` | `FriendHandler.cpp:373` | `fetchFriends` |
| `LIST_FRIEND_REQUESTS` | `FriendHandler.cpp:410` | `fetchFriendRequests` |
| `FETCH_FRIEND_CODE` | `FriendHandler.cpp:451` | `fetchFriendCode` |
| `LIST_BLOCKS` | `BlockHandler.cpp:113` | `fetchBlocks` |
| `FETCH_UNREAD_COUNTS` | `DMReadStateHandler.cpp:129` | `fetchUnreadCounts` |

**Writes to Postgres with no server state change**

| Message type | Site | Method | On failure | Others notified |
|---|---|---|---|---|
| `CREATE_INVITE` | `InviteHandler.cpp:120` | `createInvite` | `INTERNAL_ERROR` | no |
| `REVOKE_INVITE` | `InviteHandler.cpp:220` | `revokeInvite` | `INVITE_NOT_FOUND` * | no |
| `REQUEST_JOIN` | `JoinRequestHandler.cpp:93` | `createJoinRequest` | `INTERNAL_ERROR` or `JOIN_REQUEST_ALREADY_PENDING` | officers |
| `REJECT_JOIN_REQUEST` | `JoinRequestHandler.cpp:299` | `rejectJoinRequest` | `JOIN_REQUEST_NOT_FOUND` * | requester |
| `REJECT_FRIEND_REQUEST` | `FriendHandler.cpp:275` | `deleteFriendRequest` | `FRIEND_REQUEST_NOT_FOUND` * | requester |
| `CANCEL_FRIEND_REQUEST` | `FriendHandler.cpp:306` | `deleteFriendRequest` | `FRIEND_REQUEST_NOT_FOUND` * | recipient |
| `REGENERATE_FRIEND_CODE` | `FriendHandler.cpp:487` | `regenerateFriendCode` | `INTERNAL_ERROR` | no |
| `MARK_DM_READ` | `DMReadStateHandler.cpp:98` | `markDmRead` | `MALFORMED_MESSAGE` * | the caller's own other connections |

**Writes followed by a server state change**

| Message type | Site | Method | On failure | State after success | Others notified |
|---|---|---|---|---|---|
| `CREATE_GUILD` | `GuildHandler.cpp:93` | `createGuild` | `INTERNAL_ERROR` | cache: guild, owner rank; session: `guild_ids` | no |
| `JOIN_GUILD` | `GuildHandler.cpp:216` | `createMembership` | `INTERNAL_ERROR` | cache: rank; session: `guild_ids` | no |
| `LEAVE_GUILD` | `GuildHandler.cpp:277` | `deleteMembership` | `INTERNAL_ERROR` | cache: member; session: `guild_ids`, active channel | members |
| `DELETE_GUILD` | `GuildHandler.cpp:337` | `deleteGuild` | `INTERNAL_ERROR` | cache: guild; all sessions: `guild_ids`, active channel | members |
| `SET_MEMBER_ROLE` | `GuildHandler.cpp:483` | `setMemberRole` | `INTERNAL_ERROR` | cache: rank | members |
| `SET_GUILD_VISIBILITY` | `GuildHandler.cpp:552` | `setGuildVisibility` | `INTERNAL_ERROR` | cache: visibility | members |
| `CREATE_CHANNEL` | `ChannelHandler.cpp:155` | `createChannel` | `INTERNAL_ERROR` | cache: channel | members |
| `DELETE_CHANNEL` | `ChannelHandler.cpp:216` | `deleteChannel` | `INTERNAL_ERROR` | cache: channel; all sessions: active channel | members |
| `JOIN_VIA_INVITE` | `InviteHandler.cpp:262` | `redeemInvite` | mapped `INVITE_*`, or `INTERNAL_ERROR` | member path: cache rank, session `guild_ids`; join-request path: none | officers (join-request path) |
| `APPROVE_JOIN_REQUEST` | `JoinRequestHandler.cpp:219` | `approveJoinRequest` | `JOIN_REQUEST_NOT_FOUND` * | cache: rank; all of the target's sessions: `guild_ids` | the approved user |
| `SEND_FRIEND_REQUEST` | `FriendHandler.cpp:124` | `sendFriendRequest` | mapped, or `INTERNAL_ERROR` | on auto-accept: `friend_ids`, both users | the other user |
| `ADD_FRIEND_BY_CODE` | `FriendHandler.cpp:158` | `addFriendByCode` | mapped, or `INTERNAL_ERROR` | same | the other user |
| `ACCEPT_FRIEND_REQUEST` | `FriendHandler.cpp:187` | `acceptFriendRequest` | `FRIEND_REQUEST_NOT_FOUND` * | `friend_ids`, both users | the other user |
| `REMOVE_FRIEND` | `FriendHandler.cpp:332` | `removeFriend` | `FRIEND_NOT_FOUND` * | `friend_ids`, both users | the other user |
| `BLOCK_USER` | `BlockHandler.cpp:43` | `blockUser` | `USER_NOT_FOUND` * | `blocked_user_ids`, all the caller's sessions | no |
| `UNBLOCK_USER` | `BlockHandler.cpp:82` | `unblockUser` | `USER_NOT_FOUND` * | same | no |

**`DM_SEND` (two conditional reads before a state change)**

| Site | Method | Called when | On failure |
|---|---|---|---|
| `DMHandler.cpp:72` | `fetchGuildIdsForUser` | the peer is offline and not a friend | treated as "no shared guild": `DM_NOT_PERMITTED` |
| `DMHandler.cpp:87` | `fetchBlocks` | the peer is offline, or online with its block list still loading | refused with `INTERNAL_ERROR` since #142 (§13, decision 3). Before, the DM was sent |

When both checks pass, the handler increments `message_counter_`, queues
the message on `MessagePersistenceWorker` and returns a `TARGETED`
`DM_MESSAGE`. A DM to an online peer whose block list is loaded makes no
internal call.

\* These 10 sites cannot tell "not found" from "timed out": the method
returns only success or failure, so a timeout reaches the client as a
domain error. That changes after the migration (§6.3).

### 1.3 Other calls on the loop thread

| Call | Site | When | Decision |
|---|---|---|---|
| `fetchCatalog` | `ServerBackgroundSync.cpp:13` | startup | **stays synchronous**: runs before the listener is registered with `epoll`, so there is no client to delay, and handlers must not run on an empty cache |
| `fetchLastSequence` | `ServerBackgroundSync.cpp:49` | startup | **stays synchronous**: message ids must be seeded before the first message |
| `fetchRevokedSessionIds` | `ServerBackgroundSync.cpp:66` | startup | **stays synchronous**: accepting clients before it returns reopens the window `docs/security-audit.md` §1.5 closed |
| `fetchRevokedSessionIds` (same site) | `ServerBackgroundSync.cpp:66` | every 30 s, from `Timers` | **moves to the executor** (§8.3) |

### 1.4 What a slow call does today

`CURLOPT_TIMEOUT` is 5 s (`CurlInternalApiClient.cpp:15`). While one call
waits, `epoll_wait()` is not reached: no client is read, no buffer is
flushed, no timer runs. Calls also add up: right after `IDENTIFIED` the web
client sends six requests that each make one call
(`web/hooks/useGatewayConnection.ts`), so a hung web service costs every
connected user up to 30 s for each user who connects. How often this
happens in practice has not been measured; there is no latency metric on
this path.

### 1.5 The hidden guarantee: the loop is a global lock

Blocking the loop also means that nothing can happen between a handler's
permission check, its call to the web service, and the state change that
follows. Three things rely on it:

- **The cache and Postgres change in the same order.** The write-through
  cache has no version number and is never re-read after startup.
- **Permission checks stay true.** `/internal/*` does not re-check them;
  the C++ server is the only authority.
- **A list reply is never older than an event already sent.** The web
  client replaces its state with `MEMBER_LIST`, `FRIEND_LIST` and the
  other lists.

Running calls in parallel removes this guarantee. §4.2 puts back the part
that matters.

---

## 2. The existing workers

### 2.1 `SessionHydrationWorker`

One thread, an input queue and an output queue. The job is
`{fd, user_id, app_session_id}`. The worker calls `fetchSessionContext()`,
retrying after 1, 2, 4, 8, 15 and 30 s by sleeping, pushes a
`SessionHydrationResult`, and calls `on_result_`, which is
`waker_.notify()` (`Server.cpp:86-87`). The write to the `eventfd` ends
`epoll_wait()`, and `runPostIoPhase()` (`ServerEventLoop.cpp:57`) starts
with `processHydrationResults()`, which drains the output queue on the loop
thread. A result is matched on `fd` and `app_session_id`, then applied to
the session, or answered with `SESSION_CONTEXT_UNAVAILABLE` and a close.

### 2.2 `MessagePersistenceWorker`

One thread and one queue, no result. `createMessage()` is tried 3 times
(500 ms, then 1 s between tries); a final failure is logged. `stop()`
drains the queue, so messages already delivered are still saved.

### 2.3 What generalizes

| | Generalizes? |
|---|---|
| Queue, worker, result queue, `LoopWaker::notify()`, drain in the post-I/O phase | yes, this is the executor's skeleton |
| State touched only by the loop thread | yes, kept as the main rule |
| Checking that the connection is still the same one | yes, with `ConnectionId` instead of `fd` plus `app_session_id` |
| A fixed job type and a fixed result type | no: 34 different methods are called by handlers |
| One thread | no: one slow call would delay every other one |
| Sleeping between retries | no: it holds a thread. One user whose load fails holds up every later login for up to 60 s of retries |
| Dropping the result when the connection is gone | no: right for a read, wrong for a write (§5.1) |
| Unbounded queue | no (§7.2) |
| No `try`/`catch` around the call | no: an exception in either worker ends the process today (`docs/known-issues.md`) |

---

## 3. How a handler expresses "reply when this completes"

### 3.1 The type

A handler returns either messages, as today, or one `InternalCall`:

```cpp
// Who asked. fd is -1 when that connection is gone.
struct Requester {
    int fd = -1;
    std::string user_id;
    std::string username;
};

class InternalCall {
  public:
    virtual ~InternalCall() = default;
    virtual void run(http::InternalApiClient& client) = 0;               // worker thread
    virtual std::vector<Message> finish(const Requester& requester) = 0; // loop thread
};

using HandlerResult = std::variant<std::vector<Message>, std::unique_ptr<InternalCall>>;
```

Handlers do not subclass it. `callThen()` builds one from a client method,
its arguments and a completion function. `FETCH_UNREAD_COUNTS` becomes:

```cpp
// validation, NOT_IDENTIFIED: unchanged, still returned at once
return callThen(&http::InternalApiClient::fetchUnreadCounts,
                std::tuple{session->user_id},
                [](const Requester&, const std::optional<std::vector<WireUnreadCount>>& counts)
                    -> std::vector<Message> {
                    if (!counts) {
                        return {makeError("INTERNAL_ERROR", "Failed to fetch unread counts")};
                    }
                    return {makeUnreadCounts(*counts)};
                });
```

A second overload takes a callable `(InternalApiClient&) -> Result` for
`DM_SEND`, whose second call depends on the first. A sketch of both
overloads was compiled and run against `FakeInternalApiClient` with
`-Wall -Wextra -Wpedantic` to check that the types work.

The code before the call (validation, permission check, rate limit) and the
code after it (state change, reply) stay in the same handler function and
in the same order. That keeps each migration diff small.

### 3.2 Which thread runs what

- `run()` receives only the client. The arguments were copied into the
  call; pointers and references are rejected at compile time. A worker
  therefore cannot reach a session, the cache or a socket.
- `finish()` is called from one place, `Server::processExecutorCompletions()`,
  in the post-I/O phase. The executor's public interface only offers
  `submit()` and `drainCompletions()`: it has no way to call `finish()`.
  A debug assertion compares the thread id with the loop's.
- The call object has one owner at a time (`std::unique_ptr`): loop, queue,
  worker, completion queue, loop. The queue mutexes order the handoffs.

### 3.3 What `finish()` may capture

Values (ids, names, the parsed request fields) and the handler's `this`:
handlers are members of `Server` and outlive the executor (§7.4).

Never a `Session*`, a `Guild*`, a `const Message&` or an `fd`. These can be
invalid by the time the call returns. `JOIN_GUILD` holds a `Guild*` across
its call today and must look it up again. The compiler cannot check this
rule for lambdas, so it goes into the header comment and the review
checklist of §11, and §12.3 has a test for it (disconnect during the call,
run under AddressSanitizer).

### 3.4 Rejected

- **C++20 coroutines.** `co_await fetchFriends(user_id)` reads best, and
  the compiler supports it. But a `const Message&` parameter or a
  `Session*` local silently dangles after the suspension, which is exactly
  the bug to avoid, and the promise type, cancellation and exception paths
  would be ours to write. `InternalCall` makes the boundary visible. It can
  be wrapped in a coroutine later.
- **A `Responder` callback passed to each handler.** Handlers would send
  messages instead of returning them, which loses the property all handler
  tests are built on, and a forgotten call would leave the client with no
  reply.
- **`std::future` polled by the loop.** No wakeup, so it needs a timer, and
  results still have to be matched to requests.
- **`curl_multi` on the loop thread.** No pool at all, and it fits `epoll`.
  But each of the 40 methods hides building the request and parsing the
  reply in one blocking function, and all would have to be cut in two. It
  also does not answer any question of §4 to §6. It can replace the pool
  later behind the same `InternalCall`.
- **Boost.Asio.** Same reasons as `event-loop-design.md` §9.3.

---

## 4. Ordering

### 4.1 One connection: one request at a time

**Decision:** a connection has at most one request in flight. While A is in
flight, later frames wait in `LoopState::unprocessed_frames`, whether they
need a call or not. When A's `finish()` has run and its replies are queued,
B is dispatched.

A client that sends A then B gets the replies in that order, including when
A is asynchronous and B is not, and B sees A's effects: `CREATE_CHANNEL`
followed by `JOIN_CHANNEL` keeps working. This is what the protocol does
today. Messages the client did not ask for (chat, presence, DMs) are still
delivered while A is in flight.

**Cost:** one user's slow request delays that same user's next requests,
including a chat message. Everyone else is unaffected. This cost is accepted
(§13, decision 1).

**Rejected:**

- **Run B at once and hold its reply until A's is sent.** Replies would be
  ordered but effects would not: B would be validated against state from
  before A.
- **No ordering, match on `request_type`.** The client cannot match two
  requests of the same type, and there is no request id in the protocol.
- **Let requests that need no call overtake.** `LEAVE_CHANNEL` or
  `CHANNEL_MESSAGE` could then run before the `JOIN_GUILD` they depend on.

### 4.2 Several connections: keys

One request per connection is not enough. With four workers:

- The owner promotes a member to officer from one tab and demotes them from
  another. Postgres commits the promotion then the demotion; the
  completions arrive the other way round. The cache now says officer,
  Postgres says crew, and permission checks use the cache until the server
  restarts.
- An officer's `CREATE_CHANNEL` is checked before their demotion and runs
  after it.
- `LIST_FRIENDS` reads the list, `FRIEND_ADDED` is sent, then the older
  list arrives and replaces it on screen.

**Decision:** before a request is dispatched, it acquires keys. A key is
`guild:<id>` or `user:<id>`, shared or exclusive. Two requests that share a
key run one after the other unless both hold it shared. Different guilds
and unrelated users run in parallel.

The table below is what a pure function
`requestKeys(message, caller_user_id)` returns. It is evaluated for every
route, including those not migrated yet (§11).

| Requests | Keys |
|---|---|
| `LEAVE_GUILD`, `DELETE_GUILD`, `SET_GUILD_VISIBILITY`, `CREATE_CHANNEL`, `DELETE_CHANNEL`, `REQUEST_JOIN` | guild exclusive, caller exclusive |
| `JOIN_GUILD` | guild shared, caller exclusive (joins of different users do not conflict, and no other member is notified) |
| `SET_MEMBER_ROLE`, `APPROVE_JOIN_REQUEST`, `REJECT_JOIN_REQUEST` | guild exclusive, target user exclusive |
| `LIST_MEMBERS`, `LIST_INVITES`, `LIST_JOIN_REQUESTS`, `CREATE_INVITE`, `REVOKE_INVITE` | guild shared |
| `JOIN_VIA_INVITE` | caller exclusive (the guild is not known yet) |
| `SEND_FRIEND_REQUEST`, `ACCEPT_FRIEND_REQUEST`, `REJECT_FRIEND_REQUEST`, `CANCEL_FRIEND_REQUEST`, `REMOVE_FRIEND`, `BLOCK_USER`, `UNBLOCK_USER` | caller exclusive, target user exclusive |
| `ADD_FRIEND_BY_CODE` | caller exclusive (the target is not known yet) |
| `REGENERATE_FRIEND_CODE`, `MARK_DM_READ` | caller exclusive |
| `LIST_FRIENDS`, `LIST_FRIEND_REQUESTS`, `FETCH_FRIEND_CODE`, `LIST_BLOCKS`, `FETCH_UNREAD_COUNTS` | caller shared |
| `CREATE_GUILD`, `FETCH_HISTORY`, `LIST_DM_CONVERSATIONS`, `DM_SEND`, and the 8 routes with no call | none |

A missing or malformed id gives no key, and so does a connection that has
not identified: the handler rejects the request anyway.

The rules of the class, `RequestGate`:

- It belongs to the loop thread. No mutex, no blocking.
- A request joins the FIFO queue of all its keys in one step. It is granted
  when it is compatible with everything ahead of it on every key. All
  queues are therefore in the same global order, so there is no deadlock,
  and a stream of shared requests cannot starve an exclusive one.
- **The handler runs only once the keys are held.** Validation, permission
  check and rate limit then happen once, on current state, and stay true
  until `finish()`. While it waits, the parsed request stays with the
  connection.
- Keys are released after `finish()` and after its replies are queued, or
  at once when the handler answers without a call.
- Releasing keys never dispatches anything itself. It adds newly granted
  connections to a list that `reapAndFlush()` works through (§5.4).

**Residual races.** For `ADD_FRIEND_BY_CODE` and `JOIN_VIA_INVITE` the
other user or the guild is only known after the call. A list requested by
the other party in the same instant can be out of date until the next
refresh. Cache and session state stay correct: every other request that
changes the same membership or friendship also holds the caller's key, and
a `JOIN_VIA_INVITE` that completes after `DELETE_GUILD` finds no guild and
answers `INTERNAL_ERROR`, as today.

**`DM_SEND` has no keys** because a chat message should not wait for
another user's request. Its `finish()` repeats the in-memory part of the
check: if the caller has blocked the peer, the DM is refused; if the peer
came online during the call and its block list is loaded
(`session_context_ready`), the peer's session decides. If that list is not
loaded yet, it is empty, so the result of the call decides, and a failed
call refuses the DM (§13, decision 3).

**Rejected:**

- **One lane for all writes.** Correct and much simpler, but one slow write
  delays every other user's writes, which is finding 1 again for half of
  the calls.
- **A single worker.** Same problem for reads too.
- **No ordering between connections.** Leaves a permanently wrong
  permission cache as a possible outcome.
- **Version numbers from Postgres.** The strongest answer, but it changes
  the schema, `/internal/*` and every mutation. It would become necessary
  with more than one server process.

---

## 5. When things change during the call

### 5.1 The connection is gone

The server keeps the `ConnectionId` of each request in flight. At
completion it calls `findConnection(id)`. If the connection is closed, or
its `fd` now belongs to another client, `Requester::fd` is -1.

**Decision: `finish()` always runs.** Its state changes are applied and
other users are notified. Only the `DIRECT` reply disappears, because
`sendFrame()` ignores an unknown `fd`, as do `SessionManager`'s per-`fd`
functions.

`event-loop-design.md` §6.2 expected such completions to be dropped, as
hydration does. That is wrong for a write: if `DELETE_GUILD` commits and
its completion is dropped, the guild stays in the cache, and visible to its
members, until the server restarts. One rule for every call is simpler than
marking each call as read or write; a read whose client left costs one
wasted reply.

A request that is still waiting for its keys, or behind another request, is
dropped with the connection, like any frame not processed yet. **This is a
small behavior change:** today a client that sends A and B and disconnects
usually gets both executed. After the migration B is dropped if the server
sees the disconnect before A completes.

### 5.2 The session changed

| Event during the call | Effect |
|---|---|
| Session revoked | The connection is closed by the revocation sweep, then §5.1. A write already accepted still takes effect, as it does today when the revocation comes just after it |
| Client reconnected | The new connection is a different `ConnectionId`. It does not get the reply. For `JOIN_GUILD` and `JOIN_VIA_INVITE` the new session's `guild_ids` is updated and it receives `GUILD_JOINED`, because both apply to every connection of the user since #145 (§13, decision 7) |
| Second `IDENTIFY` on the same connection | Not possible: it waits behind the request (§4.1) |
| Role change, guild deleted, block, friend removal | Not possible for conflicting requests: they wait for the key (§4.2). `DM_SEND` re-checks |
| Members or officers joined or left the server | `finish()` computes recipients when it runs, so the current ones are notified |

### 5.3 The loop's side

Added to `Connection::LoopState`: the id of the request in progress, if
any. Added to `Server`: a map from request id to
`{ConnectionId, user_id, username, request_type, keys, call state}`.

`processFrames()` stops when a request is in progress, in addition to its
two current conditions. `closeConnection()` removes the connection's
request from the gate if it is still waiting for keys; a request already
submitted keeps its keys until its completion.

`processExecutorCompletions()`, for each completion: find the request,
build the `Requester`, call `finish()`, tag errors with `request_type`,
`deliverResponses()`, release the keys, clear the connection's request, and
put the connection in `resumable_` if frames are waiting.

### 5.4 Post-I/O order

```cpp
void Server::runPostIoPhase() {
    processHydrationResults();
    processExecutorCompletions(); // new
    timers_.runDue(Timers::Clock::now());
    reapAndFlush();               // also dispatches requests whose keys were granted
}
```

Completions run before the timers so that a revocation sweep sees state
that is up to date, and before `reapAndFlush()` so that replies leave in
the same iteration.

`reapAndFlush()` gets a fourth list, `granted_`, inside its existing
`while` loop. It must be inside: a granted request that is answered at once
releases its keys and can grant another one, and nothing would wake the
loop for it. The loop still ends, because each pass consumes a waiting
request and nothing is read from a socket there.

---

## 6. Errors and timeouts

### 6.1 Codes

**No new error code.** Every `ERROR` below carries `request_type`.

| Situation | Reply | Was the call made? |
|---|---|---|
| Queue full | `INTERNAL_ERROR`, at once | no |
| Waited more than 5 s for keys or a worker | `INTERNAL_ERROR` | no |
| Call timed out or failed | the handler's current mapping (§1.2) | maybe |
| Exception in `run()` | `INTERNAL_ERROR`, logged | maybe |
| Exception in `finish()` | `INTERNAL_ERROR`, logged, keys released | yes |

- `SESSION_CONTEXT_UNAVAILABLE` is not used: the spec ties it to an
  unprompted disconnect after a failed `IDENTIFY` load.
- `RATE_LIMITED` is not used: it means this user sent too much, which is
  not the case when the pool is busy.
- A dedicated code such as `SERVER_BUSY` was considered. The client would
  do nothing different with it today.

An exception inside a handler is reported today as `PROTOCOL_VIOLATION`
"Unknown message type" (`Server.cpp:208-215`). That stays for the part
before the call.

### 6.2 Spec change, first

`shared/protocol/README.md` describes `INTERNAL_ERROR` as "missing internal
context for request processing, or the response would exceed the `1 MiB`
frame limit". The handlers already use it for failed internal calls. The
first PR adds "or the internal API failed, timed out or is overloaded".

It also adds a Behavior Note: requests on one connection are processed one
at a time, in the order received; unrequested messages may arrive between a
request and its reply; requests not started when the connection closes are
dropped.

**2026-12-30:** the last rule changed with
[#135](https://github.com/LukaBsr/CIG-Nexus/issues/135): when the client ends
the connection, the requests received before that are processed, within limits;
they are dropped only when the server ends it. See "Requests sent just before
disconnecting" in the spec. The executor has to keep this: a connection whose
input has ended closes once its last request has completed.

### 6.3 Timeouts

- The call keeps its 5 s `CURLOPT_TIMEOUT`. `DM_SEND` can make two, so 10 s.
- A request must start within 5 s of being taken from its connection,
  waiting for keys and for a worker included. This is checked when the keys
  are granted and when a worker picks it up, so the error can come later
  than 5 s when all workers are busy: it waits for one of them to finish.
  With the web service hanging, a request that does start is answered
  within 15 s (5 s of waiting plus a 10 s `DM_SEND`), and one that never
  starts within about 20 s (calls ahead of it may start up to 10 s after
  it was taken and run for 10 s).
- The deadline is not a `Timers` entry. `event-loop-design.md` §6.2
  suggested one, but a timer could only answer the client early while the
  call is still running. The connection would have to stay blocked anyway,
  or B would run before A's effects.
- **A write that times out may have been committed.** The client gets an
  error, Postgres has the change, the cache does not. This exists today, is
  not made worse here, and is accepted for now (§13, decision 5). It is
  recorded in
  [`known-issues.md`](../known-issues.md#a-write-that-times-out-but-was-committed-leaves-the-servers-memory-out-of-date-accepted-for-now).
- **The executor never retries.** Not all writes can be repeated safely
  (`createGuild`, `redeemInvite`).
- The 10 sites marked * in §1.2 report a timeout as "not found". The
  migration keeps that, since each step must preserve behavior. A separate
  PR after the migration makes them return `INTERNAL_ERROR` on a timeout
  (§13, decision 2).

---

## 7. The executor

```cpp
class InternalCallExecutor {
  public:
    // on_completion runs on worker threads: waker_.notify() in the server.
    InternalCallExecutor(http::InternalApiClient& client, Options options,
                         std::function<void()> on_completion);
    void start();
    void stop();

    [[nodiscard]] bool submit(RequestId id, std::unique_ptr<InternalCall> call,
                              Clock::time_point start_before); // false: queue full
    std::vector<Completion> drainCompletions(); // {id, call, Done | Expired | Threw}
};
```

It knows nothing about connections, sessions or messages. It has one queue,
one mutex and one condition variable for all workers.

### 7.1 Pool size: 4 threads

Each web process has a `pg` pool of 10 connections (the default; `web/`
does not set it), shared with the public HTTP API. Four workers plus
persistence and hydration make at most 6 concurrent internal requests.
Four also means three calls that hang still leave one worker running.

There is no latency data to compute this number from, so PR 6 logs what is
needed to check it (§13, decision 8). It is a constant, changed for tests
through a `ForTesting()` setter like the outbound limits. An environment
variable was rejected: nobody could choose a value for it today, and
CLAUDE.md would make it a required one.

### 7.2 Queue bound: 1024 calls

When the queue is full, `submit()` returns false and the client gets
`INTERNAL_ERROR` at once. With one request per connection, that takes 1024
other connections waiting on four workers. Under such an overload some
requests now fail quickly, where today all of them would succeed very
slowly.

The bound still matters: it covers calls whose connection is gone (§5.1),
so a client that connects, sends a request and disconnects in a loop cannot
grow the queue without limit.

**Rejected:** parking the connection until there is room. It hides the
overload from the client and needs a second waiting list; the 5 s limit
already covers short peaks.

### 7.3 curl handles

`CurlInternalApiClient::request()` creates and destroys an easy handle for
every call (`CurlInternalApiClient.cpp:29`, `:69`), so every call opens a
new TCP connection.

**Decision:** keep a small list of idle easy handles inside
`CurlInternalApiClient`, protected by a mutex. `request()` takes one (or
creates one), calls `curl_easy_reset()`, uses it without holding the mutex,
and gives it back. `curl_easy_reset()` keeps open connections. The list
never holds more handles than there were concurrent callers.

- `CURLOPT_NOSIGNAL` is set: libcurl requires it in multi-threaded programs.
- `CURLOPT_MAXAGE_CONN` is set to 4 s, because Node closes idle connections
  after 5 s (`keepAliveTimeout`, not overridden in `web/server.mjs`).
  Reusing a connection the other side is closing would make a write fail
  or be sent twice. The option exists in the libcurl 7.81 of the server's
  `ubuntu:22.04` image.

**Rejected:** one `thread_local` handle per thread. The client is also used
by the loop thread at startup and by the two workers, and the main thread's
handle would be destroyed after `curl_global_cleanup()`, at the end of
`main()`.

This is a separate PR: it changes no behavior and does not depend on the
executor.

### 7.4 Shutdown

`stop()` is unchanged: it stores a flag and calls `waker_.notify()`. The
order is in `runShutdown()`:

1. Stop the executor: discard calls not started, wait for running ones.
2. `processExecutorCompletions()` once more. A `DM_SEND` that completed is
   delivered and queued for persistence.
3. Stop the persistence worker, which drains its queue. It must come after
   step 2.
4. Stop the hydration worker.
5. Mark every connection closing, then `reapAndFlush()`. Granted and
   waiting requests are not dispatched, because their connection is closing.

Discarding calls not started is safe: they changed nothing, and the client
sees a closed connection, as for a frame that was never read. Step 1 takes
up to 5 s, or 10 s for a `DM_SEND`.

**Built 2026-12-30** (§13, decision 6,
[#144](https://github.com/LukaBsr/CIG-Nexus/issues/144)), before the
executor. In step 4, `SessionHydrationWorker::stop()` drops the jobs not
started, wakes the worker if it is waiting for a retry, and waits only for
the attempt in progress (up to 5 s). An abandoned job produces no result.
Before, it went through all its retries, about 60 s per job.
`docker-compose.yml` sets `stop_grace_period: 20s` for the server instead
of Docker's default 10 s. That covers step 1 plus one last hydration
attempt.

**It does not bound step 3, so a shutdown can still exceed 20 s if the web
service hangs.** `MessagePersistenceWorker` keeps its full drain, retries
included, because a delivered message must be saved. Each message still
queued can then take about 16.5 s (three attempts of 5 s, plus 1.5 s
between them), so two are enough. Docker then kills the server, and the
messages left in the queue are lost.

In `Server`, the executor is declared after `internal_api_client_`,
`waker_` and the handlers, so it is destroyed, and its threads joined,
before them.

---

## 8. The existing workers and the revocation poll

### 8.1 `MessagePersistenceWorker`: never

It needs what the executor avoids: strict FIFO for all messages, retries
with waiting, no bound and no expiry (a delivered message must not be
dropped), and a full drain at shutdown. Sharing the pool would also let a
burst of history reads delay writes. It has no result to deliver, so it
would gain nothing.

### 8.2 `SessionHydrationWorker`: later

After all handlers are migrated, as its own PR (PR 15). It gains two things:

- One user's failing load no longer delays other logins (§2.3). This needs
  retries to be scheduled with `Timers`, which submit the call again,
  instead of sleeping in a worker.
- With the caller's key held shared during each attempt, the snapshot race
  described below cannot happen.

**The snapshot race is an existing bug**, not only a benefit of PR 15. Today
an `UNBLOCK_USER` or `REMOVE_FRIEND` from another tab during the load can be
undone by the older snapshot, because `processHydrationResults()` adds the
snapshot to the session. The loading connection then keeps the removed block
or friend until it reconnects. The bug is tracked separately (issue to be
opened) and its fix does not have to wait for PR 15.

**Update (2026-12-30): fixed separately
([#147](https://github.com/LukaBsr/CIG-Nexus/issues/147)).** A session
records the entries removed while its load is in flight, and
`SessionManager::applySessionContext()` skips them when it adds the
snapshot. PR 15 can drop that record once the caller's key covers the load.

It does not go first because it already runs off the loop, and its retry
and disconnect behavior is specified and tested. `IDENTIFY` keeps replying
at once; hydration is not a "request in flight" in the sense of §4.1.

### 8.3 Revocation poll

The timer submits an `InternalCall` with no requester. Its `finish()` does
what the end of `pollRevocationCache()` does: merge, store `as_of`, sweep.

- It goes to the front of the queue and is exempt from the queue bound and
  the 5 s limit. Otherwise an overload could postpone revocations for as
  long as it lasts.
- At most one is in flight. A timer tick that finds one running does
  nothing.

The startup call stays synchronous (§1.3).

---

## 9. Splitting `InternalApiClient`

**Decision: yes, in separate behavior-preserving PRs, after the migration.**

- One interface per domain (`FriendsApi`, `GuildsApi`, `DmsApi`,
  `InvitesApi`, and so on). `InternalApiClient` inherits from all of them,
  so `FakeInternalApiClient`, `CurlInternalApiClient` and `Server` do not
  change.
- `CurlInternalApiClient`'s implementation is then split by domain, which
  is the debt recorded as finding 5 of the review.
- `fetchUserProfile` is removed, or given a caller.

The executor does not need it, and doing it first would move the 37 call
sites twice. After the migration handlers no longer hold a client pointer
at all, which is the more useful guarantee: a blocking call in a handler
stops compiling.

---

## 10. Interaction with #112

### 10.1 Pausing reads

**Decision:** a request in flight does not pause reads by itself. Reads
pause when frames are waiting behind it. The condition at the end of
`processFrames()` becomes:

```cpp
const bool blocked = request_in_progress && !state.unprocessed_frames.empty();
setReadPaused(conn, over_watermark || blocked);
```

- The common case (one request, one reply) costs no `epoll_ctl()`.
- While reads are on, a disconnect is noticed at once.
- The invariant of `handleConnectionEvent()` still holds: a connection with
  waiting frames is paused, so it is not read from.

When the request completes, the connection goes through `resumable_` and
`processFrames()`, which checks the outbound watermark as before. The two
reasons are independent: a connection over the watermark stays paused after
its request completes, and a flush does not resume a connection whose
request is still in flight.

### 10.2 Memory

| What | Bound |
|---|---|
| Requests in progress per connection | 1 |
| Copied arguments and captured values of that request | the size of its frame, at most 1 MiB, usually under 1 KiB |
| Waiting frames per connection | one read, 64 KiB (`kReadBudgetPerWakeup`), plus the rest of a partial frame, at most 1 MiB |
| Calls waiting for a worker | 1024 |
| Calls running | 4 |
| Completions not drained yet | drained at every iteration; a worker wakes the loop for each |
| Replies | the existing outbound limits (1 MiB pauses reads, 4 MiB closes) |

Only the second row is new per connection. A client that keeps a full
partial frame open already costs the server 1 MiB today.

Results are held by the server only between the end of the call and
`finish()`. The largest is a history page.

---

## 11. PR breakdown

Each PR is one concern and green on the full existing suite. Steps that
change no behavior come first.

| # | PR | Behavior change | New tests |
|---|---|---|---|
| 1 | `docs(protocol): request order and INTERNAL_ERROR on overload` (§6.2) | none (spec only) | none |
| 2 | `refactor(server): reuse curl handles` (§7.3). Corrects §7.3: only reads reuse a connection. When a reused connection closes before any response byte, libcurl sends the request again, even if its body was fully sent, and `CURLOPT_MAXAGE_CONN` does not rule that out. A write therefore keeps opening its own connection (`CURLOPT_FRESH_CONNECT` and `CURLOPT_FORBID_REUSE`) | none | reuse and reconnect against `TestHttpServer`, which needs keep-alive support; a write is never sent twice |
| 3 | `refactor(server): let a handler return an internal call` (`InternalCall`, `callThen()`, `HandlerResult` in the dispatcher; every handler still returns messages) | none | `callThen()` unit tests |
| 4 | `feat(server): InternalCallExecutor` (class only, not wired) | none | §12.1; ThreadSanitizer runs in CI from here on (§12.4) |
| 5 | `feat(server): RequestGate and request keys` (classes only, not wired) | none | §12.2 |
| 6 | `feat(server): run DM read-state calls off the event loop` (wiring: gate for every route, completions, read pause, shutdown, log of wait time and call duration; then `DMReadStateHandler`) | yes | §12.3 |
| 7 | `feat(server): run DM calls off the event loop` (`DMHandler`) | yes | `DM_SEND` re-check, DM history |
| 8 | same for blocks (`BlockHandler`) | yes | state applied to all tabs |
| 9 | same for friends (`FriendHandler`) | yes | both parties updated |
| 10 | same for invites (`InviteHandler`) | yes | guild deleted during redemption |
| 11 | same for join requests (`JoinRequestHandler`) | yes | requester gone |
| 12 | same for channels and channel history (`ChannelHandler`) | yes | create then join on one connection |
| 13 | same for guilds (`GuildHandler`) | yes | two role changes, delete with the owner gone |
| 14 | `feat(server): poll revocations off the event loop` (§8.3) | yes | slow poll does not delay clients |
| 15 | `refactor(server): hydrate sessions through the executor` (§8.2) | yes | failing load does not delay another login |
| 16 | `refactor(server): split InternalApiClient per domain` (§9), one or more PRs | none | none |

**Separate PRs decided in §13.** They are not steps of the migration, but
two of them must land before one:

| PR | When | Decision |
|---|---|---|
| Fix the 23 ThreadSanitizer warnings in the tests, and the CI job (built, #143) | before PR 4 | 4 |
| `DM_SEND` refuses when the peer's block list cannot be read | before PR 7 | 3 |
| `INTERNAL_ERROR` instead of "not found" on a timeout, 10 sites | after the migration | 2 |
| Hydration gives up its retries at shutdown, `stop_grace_period: 20s` (built, #144) | any time | 6 |
| `JOIN_GUILD` updates all of the user's connections | any time | 7 |
| Rate limit `BLOCK_USER`, `UNBLOCK_USER` and `REMOVE_FRIEND` | any time | 9 |
| Hydration snapshot race | any time | §8.2 |

**Why DM read state first.** It is the smallest domain that still covers
both kinds of call: one read (`FETCH_UNREAD_COUNTS`) and one write
(`MARK_DM_READ`). Neither changes server state, so a mistake cannot
corrupt the cache. It is exercised on every login. And the web client
already treats a failed `MARK_DM_READ` as a background error and retries
it. Guilds come last because they change the most state.

**Why the wiring is not its own PR.** With no handler using it, it could
not be tested end to end. `DMReadStateHandler` is small enough that PR 6
stays mostly wiring. If that keeps PR 6 reviewable, the gate may still land
first, wired on every route with all handlers still synchronous: each
request takes its keys and releases them at once, with no behavior change.
The choice is left to the implementer.

**Why the gate covers every route from PR 6.** Otherwise a handler that is
not migrated yet would run on the loop while a conflicting call is in
flight on a worker. A handler that still blocks takes its keys, runs, and
releases them at once.

**Each domain PR** removes the client pointer from its handler, moves its
tests to the helper of §12.4, and checks that nothing in a `finish()`
captures a pointer, a reference or an `fd` (§3.3). It updates this note's
status banner and adds a `CHANGELOG.md` entry under Reliability. PR 13 also
adds a dated note to finding 1 of `review-2026-12.md`, updates
`docs/architecture/overview.md`, and removes the comment in
`CurlInternalApiClient.cpp` that says calls run on the loop.

---

## 12. Test plan

The existing integration suite must pass unchanged at every step. Handler
unit tests change mechanically (§12.4).

### 12.1 Executor, unit

1. The result reaches `drainCompletions()`, and `on_completion` is called
   after it is available.
2. Two calls run at the same time with two threads.
3. A full queue refuses the next call (one thread, capacity 1).
4. A call past its deadline comes back `Expired` and its `run()` was never
   called (injected clock).
5. An exception in `run()` comes back `Threw`, and the worker takes the
   next call.
6. `stop()` waits for running calls, discards waiting ones, and can be
   called twice.
7. A call submitted to the front runs before those waiting, even when the
   queue is full.

### 12.2 Gate and keys, unit

No threads, so no timing. Shared with shared, shared with exclusive, FIFO
order, no overtaking of a waiting exclusive request, two keys, cancelling a
waiting request, no entry left behind once all are released. One table test
of `requestKeys()` covers all 43 routes, so a new route without a decision
fails it.

### 12.3 Integration, with `FakeInternalApiClient`

1. **A slow call delays only its client.** Alice's call is held; Bob's
   `HELLO` and Bob's own call are answered; then Alice's is released.
2. **Order.** Alice sends `FETCH_UNREAD_COUNTS` then `HELLO` in one write.
   Nothing arrives while the call is held; then `UNREAD_COUNTS`, then
   `WELCOME`.
3. **Pushed messages are not held.** Bob's chat message reaches Alice while
   her call is held.
4. **Close during the call.** The owner sends `DELETE_GUILD` and
   disconnects; members still receive `GUILD_DELETED`, and `LIST_GUILDS` no
   longer shows it.
5. **`fd` reused.** Alice disconnects during a call, Carol gets the same
   `fd` (checked with `serverSideFd`), and Carol receives nothing meant for
   Alice.
6. **Failure and timeout.** The fake returns failure; the handler's current
   error arrives with `request_type`. A real curl timeout has no test
   today; PR 2 can add one, with a shorter timeout injected and a
   `TestHttpServer` that does not answer.
7. **Waited too long.** One worker held, a second request queued, clock
   advanced: `INTERNAL_ERROR`, and the fake never saw the second call.
8. **Queue full.** One thread, capacity 1: the third client gets
   `INTERNAL_ERROR` at once.
9. **Conflicting writes.** Two `SET_MEMBER_ROLE` on one member from two
   connections: the second reaches the fake only after the first is
   released, and the cache ends with the second value.
10. **Read pause.** Requests sent behind a held call pause the connection
    and are all answered in order after release.
11. **Shutdown.** `stop()` during a call: the call completes and the server
    stops. With a `DM_SEND`, the message reaches the persistence worker.

Tests 4 and 9 land with guilds (PR 13), the `DM_SEND` half of 11 with
PR 7, the rest with PR 6.

### 12.4 No races, no sleeps

**Status (2026-12-30): TSan in CI: built (#143).** The `thread-sanitizer`
job of `.github/workflows/server-ci.yml` runs the suite on every change under
`server/` and fails on any warning. The ThreadSanitizer bullet below
describes the state before it.

- **`GatedInternalApiClient`**, a subclass of the fake, blocks chosen
  methods on a condition variable. `waitUntilEntered(n)` returns once `n`
  calls are inside; `release()` lets them go. A test never guesses how long
  something takes, and opens the gate in a destructor that runs before the
  server is joined, so a failed assertion cannot hang the suite.
- **"Nothing arrived"** is not tested by waiting. The test sends a request
  from another client and waits for its answer, which proves the loop has
  run since.
- **Close during the call:** the test waits until Bob receives Alice's
  offline `PRESENCE_UPDATE` before it releases the call.
- **Queue full:** the test waits on an atomic counter of queued calls, a
  test hook like `outbound_arm_count_`.
- **Clock:** injected into the executor and the gate's deadline check,
  stored in an atomic.
- **The fake's fields** are plain today, because one thread used them at a
  time. They need a mutex once several workers write its counters.
- **Handler unit tests** (roughly 200 direct `handleX(msg, fd)` calls) go
  through a helper that runs the call and `finish()` inline on the test
  thread. Their assertions do not change.
- **ThreadSanitizer.** One run of the current suite on `ecaa011` (g++ 13):
  all 431 test cases pass, with 23 warnings. 22 come from tests polling
  `Server::bound_port()` while the loop thread starts the listener, and one
  from a test that duplicates a server-side `fd`
  (`Server.eventloop.test.cpp:131`). None involves the workers. Both are
  fixed in a small PR before PR 4, so that a clean run means something from
  then on. CI has no sanitizer job today; it gets a ThreadSanitizer job from
  PR 4 on (§13, decision 4).

### 12.5 Not covered by automated tests

Real latency and throughput with four workers, and behavior with the real
web service under load. Before PR 13 merges, a manual run with an
artificial delay in `/internal/*` should compare another client's `HELLO`
round trip before and after.

---

## 13. Decisions (2026-12-28)

The open questions of the first version of this note, as decided by the
repository owner. "Issue to be opened" marks work tracked outside #113.

1. **May a user's own slow request delay their own chat?** (§4.1)
   **Decision:** yes, accepted. `CHAT_MESSAGE`, `CHANNEL_MESSAGE` and
   `DM_SEND` do not overtake a request in flight.
2. **Should a timeout still be reported as "not found" at 10 sites?** (§1.2, §6.3)
   **Decision:** no. A separate PR after the migration returns
   `INTERNAL_ERROR` on a timeout at these sites, so the client knows it can
   retry. Issue to be opened.
3. **What does `DM_SEND` do when the peer's block list cannot be read?** (§1.2, §4.2)
   **Decision:** it refuses with `INTERNAL_ERROR`, in its own PR before
   PR 7. Issue to be opened.
4. **Does CI get a ThreadSanitizer job?** (§12.4)
   **Decision:** yes, from PR 4 on. The 23 existing warnings in the tests
   are fixed in a small PR before it. Built 2026-12-30 (#143), before PR 4.
5. **What about a write that times out but was committed?** (§6.3)
   **Decision:** accepted for now: the cache can stay wrong until a restart.
   Recorded in `docs/known-issues.md`.
6. **Should hydration give up its retries at shutdown?** (§7.4)
   **Decision:** yes, and `docker-compose.yml` gets `stop_grace_period: 20s`
   for the server, both in their own PR. Built 2026-12-30 (#144).
7. **Is it intended that `JOIN_GUILD` updates only the connection that joined?** (§5.2)
   **Decision:** no, it is a bug. `JOIN_GUILD` must update all of the user's
   connections, as `APPROVE_JOIN_REQUEST` does. Separate PR, issue to be
   opened.
   **Done (2026-12-30, #145)**, also for `JOIN_VIA_INVITE`, `CREATE_GUILD`
   and `LEAVE_GUILD`. The "Others notified" column of §1.2 describes `main`
   at `b8cd946`: these four now also notify the caller's other connections.
8. **How are the values 4 threads, 1024 calls and 5 s checked?** (§7.1, §7.2, §6.3)
   **Decision:** PR 6 logs the wait time and the call duration.
9. **Are `BLOCK_USER`, `UNBLOCK_USER` and `REMOVE_FRIEND` rate limited?** (§4.2)
   **Decision:** yes, with the existing mechanism (`util::RateLimiter`),
   because each holds the target user's key for one call. Issue to be
   opened.
