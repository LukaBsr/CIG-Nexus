# Server Event Loop: Readiness-Based I/O and Buffered Writes

**Status: implemented (proposed 2026-12-20, all 7 steps of §8 done by 2026-12-23).**
[#112](https://github.com/LukaBsr/CIG-Nexus/issues/112) is fully implemented.
This is its design note, kept as a design record. It implements step 2 of the
[architecture review's decision](review-2026-12.md#5-decision) (Trajectory 1)
and fixes findings 2 and 3 of that review. Where the build differs from the
text below, the dated notes say how.

This note replaces the polling loop in `Server::start()` with an `epoll`
loop and gives every connection an outbound buffer flushed on writability.
It does not change the wire protocol's messages, only adds one documented
server behavior (closing a connection that will not drain, §3.4). It leaves
room for [#113](https://github.com/LukaBsr/CIG-Nexus/issues/113) (internal
API calls off the loop), which builds on the wakeup and timer mechanisms
defined here.

All `file:line` citations are against `main` at `b17914d`.

**2026-12-20:** [#120](https://github.com/LukaBsr/CIG-Nexus/issues/120)
changed `TcpListener::accept()` error handling in today's polling loop:
transient and resource errors no longer stop the server, only a broken
listener still throws. §1.2's description of `accept()` predates it; §2.3.1
is the contract the new loop keeps.

**2026-12-20:** step 1 of §8 (A5, decompose `Server::start()`) is done,
with no behavior change. §6.1's table gives the new locations; other
`Server.cpp` citations in this note still refer to `b17914d`.

**2026-12-21:** step 2 of §8 is done, with no behavior change. Every
disconnect now goes through `Server::closeConnection(it, reason)`
(`ServerSessionLifecycle.cpp:67-90`), the only function that erases from
`connections_`. It takes the iterator and returns the next one, so the
loops that close while iterating stay valid. It does not yet do the
final flush or `EPOLL_CTL_DEL` of §5.4; PR 5 adds them. §5.4's table
gives the call sites.

**2026-12-21:** step 3 of §8 is done, with no behavior change:
`OutboundBuffer` (`server/include/OutboundBuffer.hpp`,
`server/src/OutboundBuffer.cpp`) and `encodeFrame()` exist with the §7.1
unit tests (`server/tests/OutboundBuffer.test.cpp`), but nothing in
`Server` or `Connection` uses them yet. Differences from §3.1 and §3.4:

- the encoder is the free function `encodeFrame(std::string_view)` /
  `encodeFrame(const protocol::Message&)`, byte for byte the framing of
  today's `sendMessage()` (a test compares it with a live server's
  `WELCOME`). Like today's sender it does not reject a payload above the
  1 MiB protocol maximum; adding that check is a behavior change for PR 5
  to decide;
- `flush()` sends with `MSG_NOSIGNAL | MSG_DONTWAIT`, so it never blocks
  even on a blocking fd, and keeps calling `sendmsg()` (64 iovecs at a
  time) until the buffer is drained, `EAGAIN`, or an error. `EINTR` is
  retried; on `Error`, `errno` is left as `sendmsg()` set it;
- `kMaxOutboundBytes` is `OutboundBuffer::kMaxOutboundBytes`, the
  constructor's default cap; the other three §3.3/§3.4 constants join it
  there. A frame that would make `queuedBytes()` exceed the cap is
  rejected (`OverCap`); reaching it exactly is allowed. A null or empty
  frame is a no-op;
- added accessors `queuedFrames()` and `frontOffset()`, for tests;
- `lastProgress()` starts at construction and moves only when `flush()`
  writes at least one byte. It does not move when an idle buffer gets a
  new frame, so PR 5's stall check must not read "no progress for 30 s"
  across a period when the buffer was empty (for example, measure from
  the later of `lastProgress()` and the moment the backlog started).

**2026-12-22:** step 4 of §8 is done (spec and docs only, no code).
`shared/protocol/README.md` now documents the slow-consumer disconnect
(Behavior Notes) and the outbound 1 MiB limit (Transport and Framing).
The second resolves the missing size check in `encodeFrame()` recorded
under step 3: PR 5 checks the payload size before `enqueue()` and, for a
response over 1 MiB, enqueues an `ERROR` with code `INTERNAL_ERROR`, tagged
with `request_type`, in its place. One case for PR 5 to handle: an unknown
message type is echoed as sent in `request_type`, so for a request whose
`type` is itself close to 1 MiB the replacement `ERROR` can also exceed
the limit.

**2026-12-23:** step 5 of §8 is done. `Server::start()` is the loop of
§2.1; its parts are in `server/src/ServerEventLoop.cpp`, on top of
`EpollPoller`, `LoopWaker` and `Timers`, and delivery
(`server/src/ServerDelivery.cpp`) only appends to each connection's
`OutboundBuffer`. §1 describes the loop before this step. Not built, or
built differently:

- **no read pause (§3.3)**, which is step 6 (done, see the next note).
  Until then a client that sends many `FETCH_HISTORY` requests without
  reading the replies is disconnected at the 4 MiB cap instead of being
  slowed down;
- **at the cap (§3.4)** `enqueueFrame()` first flushes, and only marks the
  connection closing if the frame still does not fit. With §3.2's coalesced
  flush alone, a client that reads normally was disconnected when one read
  brought in enough requests (62 `FETCH_HISTORY` of 100 messages): their
  replies are all queued before the first write. A write error found here
  marks the connection closing, so `connections_` still does not change;
- **the stall time (§3.4)** counts from the later of the last write and the
  moment the buffer went from empty to non-empty
  (`OutboundBuffer::stalled()`), as announced under step 3. A connection
  found stalled gets one more `flush()` before it is closed: internal API
  calls still block the loop, so the loop itself may be why nothing was
  written;
- **outbound 1 MiB rule** (step 4): checked in `deliverResponses()`, which
  every reply goes through. An oversized response is sent to none of its
  recipients and the requester gets the `INTERNAL_ERROR`. `request_type` is
  truncated at a character boundary when that `ERROR` would not fit (added
  to the spec). `deliverResponses()` therefore takes the request's type, so
  §6.1's "unchanged body" does not hold;
- **shutdown** marks every connection closing before closing the first one,
  so clients are not sent an offline `PRESENCE_UPDATE` for each other;
- **`closeConnection()`** still takes an iterator. `reapAndFlush()` finds it
  with `findConnection(id)`, which also checks the generation. The final
  flush is `OutboundBuffer::flush()`, so it may take more than one
  `sendmsg()`. §2.4's `PeerClosed` and `BadFrame` are the existing
  `ReadClosed` and `FrameError`; `WriteFailed`, `SlowConsumer`, `Stalled`
  and `Shutdown` are new;
- **`Timers` (§4)** skips the occurrences of a repeating timer that were
  missed while the loop was blocked, instead of replaying them;
- **finding 5** (one bad frame stops the server) was already fixed on
  `main` by #118; this step only keeps it fixed;
- **test 2 of §7.2** lowers the cap to 16 KiB, not 64 KiB, and sends
  characters that JSON escapes to six bytes: 20 messages of 500 plain
  characters, all the rate limit allows, are only about 14 KB. New test
  cases were added to three existing test files; no existing case changed.

**2026-12-23:** step 6 of §8 is done: the read pause of §3.3, with its two
limits next to the others in `OutboundBuffer`. The cap and the stall timeout
(§3.4) are unchanged. Built differently from §3.3, or not covered by it:

- **frames already read.** §3.3 assumes the requests of a paused client stay
  in the kernel, but one read takes up to 64 KiB, which can be hundreds of
  requests. The watermark is therefore checked before each frame and after
  the last one (`Server::processFrames()`), and the complete frames left over
  wait, in order, in the connection's `LoopState::unprocessed_frames`;
- **resuming** processes those frames first, with the same check, because
  epoll does not report bytes that were already read. `EPOLLIN` comes back
  only once none is left. `flushConnection()` detects that 256 KiB is reached
  but only records it (`resumable_`): it also runs in the middle of a
  delivery, where dispatching more requests is not safe. `reapAndFlush()`
  does the resuming, in the same iteration;
- **`EPOLLRDHUP`** is dropped together with `EPOLLIN`. It is level-triggered
  too, so a paused client that shut down its sending side would wake the loop
  continuously. Its end of stream is noticed after the resume. The interest
  set is computed in one place from both flags (`connectionEvents()`), for
  the pause and for `EPOLLOUT`;
- **only a client's own requests trigger the pause.** A backlog of 1 MiB made
  of broadcasts alone does not pause a client that sends nothing, since
  there is nothing to hold back; its next request does;
- **a client that reads normally** can be paused too, when one read brings in
  requests for more than 1 MiB of replies, because replies are flushed at the
  end of the iteration (§3.2). It is resumed in that same iteration if its
  socket takes them;
- **no test hook** for the two limits (§3.4 planned one for all four): the
  tests use the real ones. `readPauseCountForTesting()` and
  `loopIterationCountForTesting()` are new;
- **test 4 of §7.2** is in `Server.readpause.test.cpp`, with tests for the
  points above. The flush at the cap (step 5) is no longer reached by a
  client's own replies, so a new test covers it with broadcasts.

**2026-12-23:** step 7 of §8 is done, comments and docs only. Test comments
that still described the polling loop now describe the epoll loop. The one in
`Server.hpp` was already rewritten by step 5. The reset test in
`Server.lifecycle.test.cpp` no longer covers `MSG_NOSIGNAL`: the reset
connection is closed before the broadcast. `OutboundBuffer.test.cpp` does.

**2026-12-30:** requests received before the end of a connection are no longer
dropped ([#135](https://github.com/LukaBsr/CIG-Nexus/issues/135)). This changes
steps 2 and 4 of §2.4, which closed the connection on `EPOLLHUP`, `EPOLLERR`
and end of stream without processing what had been read:

- **end of stream** (`LoopState::input_ended`): the complete frames are
  processed first, then `processFrames()` marks the connection closing. If they
  reach the read pause (§3.3), the connection stays open and paused, and the
  rest is processed as the client reads, as for any paused connection. The
  stall timeout (§3.4) still bounds it;
- **peer gone** (`LoopState::hung_up`): `EPOLLHUP`, `EPOLLERR` or a failed
  write. Nothing can be delivered any more, so the outbound buffer is emptied
  and never flushed again, and there is no resume to wait for. Pending input
  is still read, 64 KiB per iteration, and processed until `kPauseReadsAt` is
  queued again. That bounds the work done for a client that cannot see it. What
  is left then is dropped, with a log line;
- **a failed write no longer closes at once**: what the client sent before it
  left is still in the socket. `Server::hangUp()` shuts the socket down, so
  that epoll reports `EPOLLHUP` in the next iteration whatever the error was;
- **the final flush** in `closeConnection()` (§5.4) is unchanged: up to 1 MiB
  of replies can still be queued when a half-closed client's last request is
  processed, and what its socket does not take at once is dropped. Waiting for
  it was rejected: it would keep a finished connection, and the user's
  presence, alive for up to the stall timeout.

The client-visible part is in the spec's
[Behavior Notes](../../shared/protocol/README.md#behavior-notes), "Requests
sent just before disconnecting". Tests: `Server.lastframes.test.cpp`.

---

## 1. Current behavior

### 1.1 The loop

`Server::start()` (`server/src/Server.cpp:100-257`) does its startup work
once, then spins:

| Step | Where | What it does |
|---|---|---|
| Startup | `Server.cpp:105` | `listener_.start()`: blocking setup of a non-blocking listen socket |
| Startup | `Server.cpp:109-116` | Synchronous catalog and sequence hydration over HTTP, then start both worker threads |
| Startup | `Server.cpp:122-123` | Immediate revocation poll (closes the restart window, `docs/security-audit.md` §1.5) |
| Tick 1 | `Server.cpp:126-130` | **One** non-blocking `accept()`; if it returns an fd, insert a `Connection` |
| Tick 2 | `Server.cpp:132-232` | For **every** connection: `readFromSocket()`, then `pollFrames()`, then per frame `parse_message`, `dispatch`, deliver responses by scope (`Server.cpp:171-191`), then IDENTIFY gating (`Server.cpp:202-228`) |
| Tick 3 | `Server.cpp:234` | `processHydrationResults()`: drain the hydration worker's output queue |
| Tick 4 | `Server.cpp:240-244` | If 30 s (`Server.cpp:16`) have passed since the last poll, `pollRevocationCache()`, which also sweeps connected sessions (`ServerBackgroundSync.cpp:59-91`) |
| Tick 5 | `Server.cpp:246` | `sleep_for(100 ms)` |
| Shutdown | `Server.cpp:249-254` | Stop the persistence and hydration workers |

`Server::stop()` only stores `false` into the `std::atomic<bool> running_`
(`Server.cpp:259-261`, `Server.hpp:136`). It is called from the SIGINT and
SIGTERM handler (`main.cpp:17-19`, installed at `main.cpp:99-100`) and from
tests on another thread (`Server.lifecycle.test.cpp:25-34`). The loop
notices at the next `while (running_)` check, so stop latency is up to one
sleep plus one tick.

### 1.2 Sockets

- **Listener:** created at `TcpListener.cpp:58`, `SO_REUSEADDR` at
  `TcpListener.cpp:63-69`, set `O_NONBLOCK` with an `fcntl` pair at
  `TcpListener.cpp:72-83`, `listen(SOMAXCONN)` at `TcpListener.cpp:99`.
- **Accept:** `TcpListener::accept()` (`TcpListener.cpp:116-141`) returns
  `-1` on `EAGAIN` and **throws** on any other error
  (`TcpListener.cpp:118-123`), including transient ones (`ECONNABORTED`,
  `EMFILE`). Nothing in `start()` catches it, so it ends the process via
  `main.cpp:106-108`. Accepted sockets get `O_NONBLOCK` through a second
  `fcntl` pair (`TcpListener.cpp:126-136`) and tuned keepalive
  (`TcpListener.cpp:138`).
- **Read:** `Connection::readFromSocket()` (`Connection.cpp:22-50`) loops
  `recv` into a 4 KiB stack buffer (`Connection.cpp:8`) and appends to
  `buffer_` until `EAGAIN` (`Connection.cpp:38-40`); `0` (`Connection.cpp:34-35`)
  or any other error (`Connection.cpp:48`) means disconnect.
  `pollFrames()` (`Connection.cpp:52-55`) runs `FrameDecoder`, which throws
  on a zero or over-1-MiB length (`FrameDecoder.hpp:24-25`). That call sits
  outside the `try` blocks in `start()` (`Server.cpp:142`); see §1.4.
- **Close:** only by destroying the `Connection`, whose destructor calls
  `close()` (`Connection.cpp:12-16`). All three removal sites erase from
  `connections_` right after `removeSessionTrackingPresence(fd)`: read
  failure (`Server.cpp:135-140`), revocation sweep
  (`ServerBackgroundSync.cpp:85-86`), hydration failure
  (`ServerSessionLifecycle.cpp:121-122`).

### 1.3 Writes

`send_all()` (`ServerDelivery.cpp:10-30`) loops `::send(..., MSG_NOSIGNAL)`
(`ServerDelivery.cpp:21`) and returns `false` on any `sent <= 0`
(`ServerDelivery.cpp:22-24`), which on a non-blocking socket includes
`EAGAIN`/`EWOULDBLOCK` and `EINTR`. `Server::sendMessage()`
(`ServerDelivery.cpp:34-47`) serializes the payload (`ServerDelivery.cpp:35`)
and calls `send_all()` twice: once for the 4-byte prefix
(`ServerDelivery.cpp:38-40`), once for the payload (`ServerDelivery.cpp:42-44`).

Every caller ignores the result:

| Caller | Where |
|---|---|
| Dispatch-error `PROTOCOL_VIOLATION` reply | `Server.cpp:161` |
| `DIRECT` response | `Server.cpp:178` |
| `TARGETED` response, per target | `Server.cpp:183` |
| `broadcast()`, per identified fd | `ServerDelivery.cpp:55` (explicit `(void)`) |
| `broadcastExcluding()`, per fd | `ServerDelivery.cpp:74` (explicit `(void)`) |
| `SESSION_CONTEXT_UNAVAILABLE` before force-close | `ServerSessionLifecycle.cpp:117-119` |

`broadcast()` also re-serializes the same payload once per recipient
(`ServerDelivery.cpp:35` runs inside the per-fd loop at
`ServerDelivery.cpp:50-56`).

### 1.4 Failure modes

1. **Latency floor.** A frame that arrives just after its connection's
   `recv` in tick 2 waits for the rest of the tick plus the 100 ms sleep
   (`Server.cpp:246`) before it is read. Every client-to-client hop
   (sender to server to recipient) pays 0 to 100 ms, about 50 ms on
   average, plus the tick's own work. The same floor applies to hydration
   results (drained once per tick, `Server.cpp:234`), so the
   IDENTIFY-to-`PRESENCE_UPDATE` path pays it too, and to `stop()`.
2. **O(n) idle scanning.** Tick 2 issues at least one `recv` syscall per
   open connection whether or not it has data (`Server.cpp:132-135`): about
   `10 x n` syscalls per second at idle, plus a wakeup every 100 ms with
   zero connections.
3. **Accept throttled to ten per second.** Tick 1 accepts at most one
   connection per tick (`Server.cpp:126-130`). After a server restart
   (`docker-compose.yml:102`, `restart: unless-stopped`) every gateway
   connection reconnects at once; 500 of them take about 50 s to be
   accepted, and the `SOMAXCONN` backlog can overflow in the meantime.
4. **`EAGAIN` drops a message mid-frame and desyncs the stream.** When the
   kernel send buffer is full, `send()` returns `-1/EAGAIN` or a short
   count followed by `EAGAIN`. `send_all()` returns `false` with an unknown
   number of bytes already written:
   - prefix not written: the whole message is silently lost;
   - prefix (or part of it) written, payload not: the receiver now reads
     the start of the **next** frame as this frame's payload. Framing is
     misaligned for the rest of the connection's life. The gateway either
     hits an invalid length and destroys the connection
     (`gateway/src/tcp/TcpClient.ts:35-44`, since #116), or reads a
     plausible length, forwards garbage to the browser and then waits for
     bytes that belong to later frames;
   - payload partly written: same misalignment.

   No caller learns about it (§1.3), so the connection stays registered,
   keeps receiving broadcasts into a corrupted stream, and the user sees
   missing or broken messages with no error.

   *When does `EAGAIN` happen?* The gateway reads its TCP socket
   continuously (`TcpClient.ts:32`) and calls `ws.send()` without looking
   at `bufferedAmount` (`gateway/src/ws/WsServer.ts:77`), so a slow browser
   is absorbed in gateway memory, not in the server's socket. The server
   sees `EAGAIN` when the gateway process stalls (GC pause, CPU
   starvation), on bursts larger than the current send buffer (large
   `FETCH_HISTORY` pages, up to 100 messages per request and unthrottled,
   `shared/protocol/README.md:818` and `:1242`, interleaved with broadcast
   bursts), or with any direct TCP client, since port 4242 is published
   (`docker-compose.yml:104`).
5. **One bad frame stops the server (adjacent, observed while reading).**
   `pollFrames()` at `Server.cpp:142` is outside every `try`; a zero or
   over-1-MiB length prefix throws out of `start()` and the process exits
   (`main.cpp:106-108`). The gateway no longer sends such frames (#116),
   but a direct TCP client can. This is not a buffering issue and is
   tracked separately; the new read path in §2.4 handles it per connection
   anyway, because it is the same code.

### 1.5 Worker threads today

- **`SessionHydrationWorker`**: `enqueue()` pushes under `input_mutex_` and
  signals a condition variable (`SessionHydrationWorker.cpp:44-50`); the
  thread fetches with sleeping retries (`SessionHydrationWorker.cpp:74-81`)
  and pushes a result under `output_mutex_`
  (`SessionHydrationWorker.cpp:83-88`). **It does not notify anyone.** The
  loop finds results only by calling `drainResults()`
  (`SessionHydrationWorker.cpp:52-57`) once per tick
  (`Server.cpp:234`, `ServerSessionLifecycle.cpp:76`). With a blocking
  `epoll_wait` and no wakeup, a result would sit in the queue until some
  unrelated socket event.
- **`MessagePersistenceWorker`**: fire-and-forget. `enqueue()`
  (`MessagePersistenceWorker.cpp:48-54`), retries
  (`MessagePersistenceWorker.cpp:72-80`), and on final failure only a log
  line (`MessagePersistenceWorker.cpp:82-85`). Nothing comes back to the
  loop, so it needs no wakeup.

### 1.6 Socket-level tests today

- `server/tests/integration/ServerTestSupport.hpp`: blocking client
  helpers, `tcp_connect()` with a 2 s `SO_RCVTIMEO`
  (`ServerTestSupport.hpp:21-39`), `send_framed()`, `recv_frame_raw()`
  with `MSG_WAITALL` (`ServerTestSupport.hpp:47-56`), and `recv_framed()`
  which skips `PRESENCE_UPDATE`.
- Integration suites run a real `Server` on port 0 in a thread:
  `Server.lifecycle.test.cpp` (stop, errors, CREATE_GUILD, channel
  delivery, RST survival at `:268-325`, identified-only broadcast at
  `:332`), `Server.presence.test.cpp`, `Server.hydration.test.cpp`
  (including "keeps other connections responsive" at `:29`),
  `Server.startup.test.cpp`.
- Unit level: `server/tests/Connection.test.cpp` (read path over real
  sockets, including RST at `:149`) and `server/tests/TcpListener.test.cpp`
  (keepalive at `:48`).
- **Nothing** exercises a full send buffer, a slow reader, or partial
  writes. No test would notice finding 4.

---

## 2. Proposed loop

### 2.1 Shape

```
start():
    startup (unchanged: listener, hydration, workers, first revocation poll)
    register listener, wake eventfd with epoll
    while running_:
        n = epoll_wait(epfd, events, kMaxEvents, timeoutUntilNextDeadline())
        for each event (in kernel order):
            listener  -> acceptBurst()
            wake fd   -> drain the eventfd counter
            conn      -> handleConnectionEvent(id, mask)
        postIoPhase():
            processHydrationResults()        // unconditional, as today
            runDueTimers()                   // revocation poll, stall checks
            reapAndFlush()                   // §3.3, §5.4
    shutdown (unchanged: stop workers), then close all connections
```

Single thread, as today. All `Server` state (`SessionManager`,
`GuildManager`, `connections_`, handlers) stays owned by the loop thread;
worker threads still only touch their own queues.

### 2.2 Level-triggered, not edge-triggered

**Choice: level-triggered (LT), no `EPOLLET`, no `EPOLLONESHOT`.**

- **Correctness by default.** With ET, every handler must drain a socket to
  `EAGAIN` or it never hears from it again. A missed path is a silent hang
  on one connection, exactly the class of bug this work is removing. With
  LT a forgotten byte is reported again on the next `epoll_wait`.
- **Fairness is free.** §2.4 caps how much is read from one connection per
  iteration so a flooding client cannot starve others. That cap is only
  safe with LT; under ET it would require a manual "still readable" list.
- **No extra syscalls in practice.** The read path already loops to
  `EAGAIN` (`Connection.cpp:25-40`), so LT costs nothing over ET for
  reads. For writes, LT means `EPOLLOUT` must be armed only while there is
  something to write (§3.2); that is the standard pattern and is required
  anyway to avoid wakeups on idle sockets.
- **Single thread.** `EPOLLONESHOT`/`EPOLLEXCLUSIVE` solve multi-threaded
  wakeup races this server does not have.

### 2.3 Registration

| fd | Created by | Events | `epoll_event.data` |
|---|---|---|---|
| listener | `TcpListener::start()` (unchanged) | `EPOLLIN` | tag `Listener` |
| wake fd | `eventfd(0, EFD_NONBLOCK \| EFD_CLOEXEC)` | `EPOLLIN` | tag `Wake` |
| each connection | `accept4(..., SOCK_NONBLOCK \| SOCK_CLOEXEC)` | `EPOLLIN \| EPOLLRDHUP` unless paused (§3.3), plus `EPOLLOUT` while armed (§3.2) | `ConnectionId` |

**`ConnectionId` = `{fd, generation}` packed into `data.u64`.** A 32-bit
generation counter increments on every accept and is stored on the
`Connection`. Every event is looked up in `connections_` and dropped if the
stored generation differs. This handles the fd-reuse case inside one
`epoll_wait` batch: connection X (fd 7) is closed while handling event 2,
the listener event 3 accepts a new socket that reuses fd 7, and a stale
event 4 for the old fd 7 must not be applied to the new connection. The
same idea already guards hydration results by `app_session_id`
(`ServerSessionLifecycle.cpp:82-90`); #113 will reuse `ConnectionId` (§6.2).

**Deregistration:** `EPOLL_CTL_DEL` before `close()`, always, in the one
`closeConnection()` path (§5.4). Relying on "close removes it" is wrong
when the fd has been duplicated and adds nothing here.

**Accept burst.** On listener readiness, call `accept4()` in a loop until
`EAGAIN` or `kMaxAcceptsPerWakeup` (64), so a reconnect storm is absorbed
in milliseconds instead of at ten per second (finding 3). `accept4` with
`SOCK_NONBLOCK` replaces the `fcntl` pair at `TcpListener.cpp:126-136`;
`enableKeepalive()` is unchanged. Error handling is §2.3.1.

### 2.3.1 Accept errors

#120 already classifies `accept()` errors in today's polling loop, and the
epoll loop keeps that classification unchanged: `classifyAcceptErrno()`
in `TcpListener.cpp` stays the single place that decides, and
`TcpListener::accept()` keeps returning an `AcceptResult` (it switches to
`accept4()` internally, nothing else changes). `acceptBurst()` loops on
`accept()` and switches on the status:

| Status | errno | Today's loop | `acceptBurst()` |
|---|---|---|---|
| `Accepted` | none | register the connection | register it, continue the burst |
| `NoPending` | `EAGAIN`, `EWOULDBLOCK` | nothing this tick | end the burst |
| `Transient` | `ECONNABORTED`, `EINTR`, `EPROTO` | nothing this tick, not logged | continue the burst (the next pending connection may be fine) |
| `ResourceExhausted` | `EMFILE`, `ENFILE`, `ENOBUFS`, `ENOMEM` | one log line per second at most, retried next tick | end the burst and back off (below) |
| (throws) | anything else: `EBADF`, `EINVAL`, `ENOTSOCK`, `EFAULT`, ... | ends `start()`: the listener itself is broken | same |

**Back off on `ResourceExhausted`, do not spin.** When `accept()` fails
with `EMFILE` or `ENFILE`, the connection stays in the backlog, so the
listener stays readable. Under level-triggered epoll (§2.2) the next
`epoll_wait` returns immediately with the same event, and the loop would
spin at 100% CPU for as long as the descriptor shortage lasts. Today's
loop does not have this problem only because it sleeps 100 ms per tick.
The new loop must therefore disarm the listener (`EPOLL_CTL_MOD` without
`EPOLLIN`) and schedule a one-shot timer (§4, 100 ms) that re-arms it.
`ENOBUFS` and `ENOMEM` take the same path: retrying immediately does not
free kernel memory either. Existing connections keep being served during
the back-off. The 1 s log throttle (`AcceptErrorLogThrottle`) is kept as
is, so a long shortage still logs once a second, not once per re-arm.

### 2.4 Connection events

`handleConnectionEvent(id, mask)`:

1. Look up `id`; drop if absent or generation mismatch.
2. `EPOLLERR` or `EPOLLHUP`: `closeConnection(id, Reason::PeerClosed)`.
3. `EPOLLOUT`: `flush()` (§3.2).
4. `EPOLLIN` or `EPOLLRDHUP`: read up to `kReadBudgetPerWakeup` (64 KiB)
   from the socket (`recv` loop, stop at budget or `EAGAIN`). `0` or a hard
   error closes, as `Connection.cpp:34-48` does today. Under LT, unread
   bytes beyond the budget are reported again next iteration.
5. Extract frames. A `FrameDecoder` exception closes **this** connection
   (`Reason::BadFrame`) instead of escaping `start()` (finding 5).
6. For each frame, in order: parse, dispatch, deliver, IDENTIFY gating,
   exactly the code at `Server.cpp:143-229`, moved, not rewritten. If the
   connection is marked closing partway through (§3.4), stop processing
   its remaining frames.

The 4 KiB stack read buffer (`Connection.cpp:8`) can grow to 16 KiB to cut
syscalls; it is an implementation detail, not part of this design.

### 2.5 The wake fd

A small `LoopWaker` owns the eventfd:

- `notify()`: `write(fd, &one, 8)`; `EAGAIN` (counter saturated) is ignored
  because the loop is already guaranteed to wake. `write(2)` is
  async-signal-safe, so `notify()` may be called from a signal handler.
- The loop, on readiness: one `read()` to reset the counter, then nothing
  else. Work is picked up in the post-I/O phase, which runs every
  iteration regardless.

Users:

- `SessionHydrationWorker` gets a `std::function<void()> on_result` (set by
  `Server` to `waker_.notify`) and calls it after pushing to `output_queue_`
  (after `SessionHydrationWorker.cpp:88`, outside the lock). The worker
  stays unaware of epoll; its unit tests pass a no-op or a counter.
- `Server::stop()` stores `running_ = false` and then calls
  `waker_.notify()`. Both are async-signal-safe (`std::atomic<bool>` is
  lock-free on every target we build), so `main.cpp:17-19` keeps working.
  This replaces the 100 ms sleep as the thing that bounds stop latency.
- `MessagePersistenceWorker` needs none today (§1.5).
- #113's executor uses the same `notify()` for completions (§6.2).

---

## 3. Per-connection outbound buffer

### 3.1 Data structure

```cpp
// One encoded frame: 4-byte big-endian length + JSON payload, contiguous.
using EncodedFrame = std::shared_ptr<const std::string>;

class OutboundBuffer {
    std::deque<EncodedFrame> frames_;
    std::size_t front_offset_ = 0;   // bytes of frames_.front() already sent
    std::size_t queued_bytes_ = 0;   // sum of unsent bytes, for the cap
    std::chrono::steady_clock::time_point last_progress_; // for stall detection
};
```

- **Whole frames only.** A frame is either appended entirely or not at all
  (cap check first, §3.4). A partial write only advances `front_offset_`,
  so the bytes on the wire are always a prefix of a valid frame sequence.
  This is what makes finding 4 impossible by construction.
- **Encode once per message, not per recipient.** `sendMessage()` becomes
  `encode(message)` (prefix plus payload into one string) followed by
  `enqueue(fd, frame)`. `broadcast()` and `broadcastExcluding()` encode
  once and enqueue the same `shared_ptr` on every recipient, removing the
  per-recipient `dump()` (§1.3). This is a side benefit, not a goal; it
  falls out of the data structure.
- **`writev`.** `flush()` builds up to 64 `iovec`s from the head of the
  deque (first one offset by `front_offset_`) and calls `writev`; on a
  short write it pops fully-sent frames and updates the offset. `writev`
  with `MSG_NOSIGNAL` is not possible, so use `sendmsg(fd, &msg,
  MSG_NOSIGNAL)` with the same iovecs to keep the SIGPIPE protection
  that `ServerDelivery.cpp:15-21` documents.
- `OutboundBuffer` lives in its own file (`server/include/OutboundBuffer.hpp`,
  `server/src/OutboundBuffer.cpp`), owned by `Connection`. It knows nothing
  about epoll: `flush(fd)` returns `Drained`, `Pending` or `Error`, and the
  caller arms or disarms.

### 3.2 When `EPOLLOUT` is armed and disarmed

Writes are **coalesced to the end of the iteration**, not attempted inside
`sendMessage()`:

1. `enqueue(fd, frame)` appends and, if the connection is not already in
   the iteration's `dirty_` set, adds it. No syscall.
2. In the post-I/O phase, `reapAndFlush()` calls `flush()` on every dirty
   connection that is not write-armed:
   - `Drained`: nothing else to do (not armed, stays not armed).
   - `Pending` (hit `EAGAIN`): `EPOLL_CTL_MOD` to add `EPOLLOUT`; mark
     armed.
   - `Error` (`EPIPE`, `ECONNRESET`, ...): mark closing (§3.4).
3. On an `EPOLLOUT` event: `flush()`. `Drained` -> `EPOLL_CTL_MOD` back to
   `EPOLLIN | EPOLLRDHUP`, mark not armed. `Pending` -> stay armed.
4. A write-armed connection is skipped in step 2; its data goes out when
   the kernel says it can.

Why coalesce rather than write immediately: a broadcast to n connections
inside a handler becomes one `sendmsg` per connection per iteration
instead of one or two per message; and no socket error can surface while
`broadcast()` is iterating `connections_`, which keeps the existing
invariant that delivery never mutates `connections_`
(`ServerSessionLifecycle.cpp:70-75`). Latency is unchanged: the flush
happens before the loop goes back to `epoll_wait`, in the same iteration
that produced the message.

The common case (socket has room) is therefore: no `EPOLLOUT` registration
ever, one syscall per connection per iteration. `EPOLLOUT` is armed only
while a connection actually has a backlog.

### 3.3 Read pause (high watermark)

A client can grow its own backlog by sending requests (for example
`FETCH_HISTORY`, unthrottled) without reading replies. To bound that
without disconnecting a client that is merely slow:

- `queued_bytes_ >= kPauseReadsAt` (1 MiB): remove `EPOLLIN` from the
  connection's interest set. Its requests stay in the kernel receive
  buffer; TCP flow control pushes back on the sender.
- `queued_bytes_ <= kResumeReadsAt` (256 KiB) after a flush: re-add
  `EPOLLIN`.

**2026-12-23:** built with two additions, explained in the step 6 note at the
top: `EPOLLRDHUP` is removed and re-added with `EPOLLIN`, and requests that
were already read when the pause starts are kept and processed on resume.

`EPOLLHUP`/`EPOLLERR` are always reported, so a paused connection that
dies is still detected. After this, the only way a backlog keeps growing
is traffic the client did not ask for (broadcasts, presence, DMs from
others), which §3.4 handles.

### 3.4 Cap and the client that never drains

Two limits, both per connection:

| Limit | Default | Trigger |
|---|---|---|
| `kMaxOutboundBytes` | 4 MiB | `enqueue()` would push `queued_bytes_` above it |
| `kStallTimeout` | 30 s | `queued_bytes_ > 0` and no byte written for this long |

- **Why 4 MiB:** four maximum-size frames (`FrameDecoder.hpp:11`,
  `shared/protocol/README.md:30`), so one oversized reply never trips it
  on a healthy connection, and well above a 100-message `FETCH_HISTORY`
  page (100 messages of at most 500 characters plus metadata, a few
  hundred KiB). Memory bound: `4 MiB x connections` worst case, reached
  only by connections that are about to be dropped.
- **Why a stall timeout as well:** a peer that advertises a zero window but
  keeps acknowledging probes never errors at the TCP level, and keepalive
  (`TcpListener.cpp:22-24`) only applies to idle connections, not ones with
  unsent data. Low-volume broadcast traffic would take a long time to hit
  4 MiB, keeping a dead user "online". 30 s matches the keepalive idle time
  and the revocation interval. `TCP_USER_TIMEOUT` was considered and not
  relied on: its behavior with zero-window probes differs by kernel
  version, and an application-level check is explicit and testable.
- **What happens:** the connection is marked closing with
  `Reason::SlowConsumer` (cap) or `Reason::Stalled` (timeout). The frame
  that would overflow is **not** queued (no partial frame ever). From that
  moment `enqueue()` to it is a no-op and its remaining inbound frames are
  not processed. In the same iteration's `reapAndFlush()`,
  `closeConnection()` runs (§5.4): it attempts one last non-blocking flush
  (which will normally fail with `EAGAIN` and is abandoned), then the usual
  disconnect path, including the offline `PRESENCE_UPDATE`. No `ERROR` is
  sent: there is no room to send it, and a client that is not reading
  would not see it.
- **How it is reported:**
  - server log, one line:
    `Disconnecting slow consumer (fd=N, user_id=U, reason=outbound_cap|stalled, queued_bytes=B)`;
  - the gateway sees the TCP close and closes the WebSocket through its
    existing `tcp.onClose` path (`WsServer.ts:80`); the client reconnects
    and re-IDENTIFYs as it does after any drop;
  - **spec:** add a Behavior Note to `shared/protocol/README.md` ("the
    server may close a connection whose unread outbound data exceeds an
    implementation limit or makes no progress for a period; clients must
    treat this like any disconnect"). Per CLAUDE.md, this spec change lands
    before or with the code that does it. No new message type or error
    code. **2026-12-22:** added, see the "Slow consumers" bullet in the
    spec's [Behavior Notes](../../shared/protocol/README.md#behavior-notes).
- The stall check runs from the timer in §4 (every second, over write-armed
  connections only, so its cost is proportional to backlogged connections,
  not all connections).

All four constants are `constexpr` in one place, overridable by a
`Server::setOutboundLimitsForTesting(...)` hook following the precedent of
`setHydrationRetryDelaysForTesting` (`Server.hpp:57-62`).

---

## 4. Timers

**Choice: computed `epoll_wait` timeout over a small deadline list, no
`timerfd`.**

- A `Timers` member holds `(deadline, callback)` entries, at most a handful:
  revocation poll (30 s, repeating), stall check (1 s, repeating, only
  scheduled while any connection is write-armed), listener re-arm after
  `EMFILE` (100 ms, one-shot).
- `timeoutUntilNextDeadline()` returns the milliseconds to the earliest
  deadline, rounded **up** (so we never wake early and spin), or `-1` if
  none. If the post-I/O phase left work pending (for example a connection
  marked closing after the last reap, which cannot happen with the loop in
  §5.4 but costs nothing to guard), it returns `0`.
- `runDueTimers()` runs every entry whose deadline is past, in deadline
  order, then reschedules repeating ones.

**Revocation cadence is preserved.** Today the deadline is checked after
every tick and `last_revocation_poll_` is set from a `now` taken **before**
the poll (`Server.cpp:240-244`), so the interval is start-to-start, 30 s
plus up to one tick. The new timer keeps start-to-start (next deadline =
scheduled time + 30 s, not completion + 30 s) and fires within a
millisecond of its deadline instead of within 100 ms. The immediate poll
at startup (`Server.cpp:122-123`) is unchanged and schedules the first
deadline.

`pollRevocationCache()` remains a blocking HTTP call on the loop thread
(`ServerBackgroundSync.cpp:65-66`), exactly as today. Moving it off the
loop belongs to #113.

Why not `timerfd`: one more fd per timer (or a re-arm protocol for a
shared one), with no benefit at millisecond resolution for a 30 s
interval; the computed timeout is also trivially unit-testable with an
injected clock. If #113 needs many per-call timeouts, it adds them to the
same `Timers` list.

---

## 5. Ordering guarantees

These hold today (where they hold at all) and must hold after the change.

### 5.1 Per-connection message order

Messages to one connection arrive in the order the server produced them.
Today this is true except when `EAGAIN` drops one (§1.4). New: one FIFO
per connection; `enqueue()` only appends; `flush()` only writes from the
head; a frame is never split across a gap. Order equals `sendMessage()`
call order, which is unchanged code.

### 5.2 Order within one dispatch

A handler's response vector is delivered in index order
(`Server.cpp:171-191`). Unchanged: the same loop, with `enqueue()` in
place of the immediate send.

### 5.3 Broadcast order

If messages M1 then M2 are broadcast, every recipient that gets both gets
M1 first. True today because delivery is synchronous in call order; true
after because both are appended to every recipient's FIFO in call order.
What changes is only *when* bytes leave, not their relative order.
Cross-connection timing was never guaranteed and still is not.

### 5.4 Presence transitions on close

The invariants in `removeSessionTrackingPresence()`
(`ServerSessionLifecycle.cpp:30-65`) stay as they are: read the session
before `removeSession()` (`:59`), decrement and broadcast offline only if
`session_context_ready` (`:61-64`). What changes is that every disconnect
goes through one function:

```
closeConnection(id, reason):
    best-effort final flush (one sendmsg, ignore EAGAIN)
    EPOLL_CTL_DEL
    removeSessionTrackingPresence(fd)   // may enqueue offline PRESENCE_UPDATE to others
    connections_.erase(fd)              // ~Connection closes the fd
```

**2026-12-21, step 2 done.** `closeConnection()` exists against the
polling loop with the last two steps only (`removeSessionTrackingPresence()`
then erase), plus the disconnect log line chosen by a `CloseReason`. It
takes the `connections_` iterator and returns the next one rather than an
id, because three of its four call sites erase while iterating
`connections_`; PR 5 may add
a by-id form for `reapAndFlush()`. The "Today" column below reflects it.

Where it is called from:

| Path | Today | New | Why |
|---|---|---|---|
| Read EOF / error / bad frame | `closeConnection()` from `start()`'s read loop (`Server.cpp:119`, `:131`) | immediate, from `handleConnectionEvent` | not inside any `connections_` iteration |
| Revocation sweep | `closeConnection()` (`ServerBackgroundSync.cpp:84`) | immediate | same loop, unchanged |
| Hydration failure | send error, then `closeConnection()` (`ServerSessionLifecycle.cpp:145-151`) | enqueue error, then immediate `closeConnection` | the final flush writes the queued `SESSION_CONTEXT_UNAVAILABLE`, matching today's best-effort send-then-close |
| Write error, cap, stall | (not detected) | mark closing, close in `reapAndFlush()` | discovered during delivery, which must not mutate `connections_` |

`reapAndFlush()` is:

```
while closing_ or dirty_ not empty:
    for id in closing_: closeConnection(id, reason)   // may dirty others (offline presence)
    for id in dirty_:   flush / arm / mark closing     // may close more
```

It terminates: each pass closes at least one connection or empties
`dirty_`, and flush only marks live connections. Ordering consequence: a
connection's own offline `PRESENCE_UPDATE` is enqueued to everyone else
**after** every message enqueued earlier in the same iteration, which is
the same order as today (today it is sent at the point of removal, which
is also after earlier sends).

A connection marked closing still has a `Session` until it is reaped
within the same iteration. Delivery skips it (`enqueue()` no-op), so it
receives nothing new. Its session and presence count remain visible to
handlers dispatched later in the same iteration, until the reap. That is
no worse than today, where a failed write is never noticed and the
session stays indefinitely, and nothing a later handler enqueues can
reach clients before the reap, because `flush()` runs after it in every
pass.

### 5.5 Hydration result order

Results are applied in worker output order, once per iteration, after all
socket events of that iteration: same position in the cycle as today
(`Server.cpp:234`, after the connection loop and before the revocation
check). An IDENTIFY and its hydration result can still never be applied
in the wrong order, because the job is only enqueued after IDENTIFY's
dispatch (`Server.cpp:208`).

### 5.6 Post-I/O phase order

`processHydrationResults()` then `runDueTimers()` (revocation) then
`reapAndFlush()`. The first two match today's tick order
(`Server.cpp:234`, then `:240-244`); flushing last means every message
produced in the iteration, including the hydration failure error and any
offline presence from the revocation sweep, goes out before the loop
blocks again.

---

## 6. Interaction with A5 and #113

### 6.1 A5: decomposing `Server::start()`

A5 comes from the September 2026 file-cohesion audit that produced the
PR #40 to #49 refactor stack, where it was deferred as "decompose
Server::start(), real restructuring with iterator-invalidation and
tick-order risk".

The two pieces of work overlap almost entirely, so they are sequenced:
**A5 first, as a behavior-preserving extraction against the current
polling loop**, then the epoll change swaps the inside of the loop. The
extraction targets match the new structure:

| Extracted function | Location after step 1 | Becomes in the epoll loop |
|---|---|---|
| `runStartup()` | `Server.cpp:152-172` | unchanged |
| `processFrames(fd, frames)` | `Server.cpp:174-212` | called from `handleConnectionEvent` |
| `deliverResponses(fd, responses)` | `ServerDelivery.cpp:78-108` | unchanged body, enqueue instead of send |
| `completeIdentify(fd)` | `ServerSessionLifecycle.cpp:127-152` | unchanged |
| `runPeriodicWork()` | `Server.cpp:214-226` | split into post-I/O phase and timer callback |
| `runShutdown()` | `Server.cpp:228-237` | plus closing every connection |

**2026-12-20, step 1 done.** `start()` (`Server.cpp:99-150`) keeps the
already-running guard, the accept step, the per-connection read loop
(read, the #118 frame-error catch, then `processFrames()`) and the 100 ms
sleep. The read loop is the only code that erases from `connections_`
while iterating it, so both erase sites stay in `start()` and no iterator
crosses a function boundary; none of the extracted functions inserts into
or erases from `connections_`. `deliverResponses()` returns whether any
response was `IDENTIFIED`, which `processFrames()` uses to decide on
`completeIdentify()`.

With that in place, the epoll PR touches the loop skeleton and the
delivery functions only, and the frame-handling code moves zero lines.

### 6.2 #113: async internal API calls

#113 generalizes `SessionHydrationWorker`'s job/result model into an
executor. This design gives it the pieces it needs and avoids choices that
would block it:

- **Wakeup:** completions call the same `LoopWaker::notify()` (§2.5). No
  second mechanism, no polling.
- **Drain point:** the post-I/O phase gets one more step,
  `processExecutorCompletions()`, next to `processHydrationResults()`.
  Their relative order is #113's decision; this design only guarantees
  both run every iteration before the flush.
- **Stale completions:** `ConnectionId {fd, generation}` (§2.3) is the
  cheap identity a continuation captures; a completion for a closed or
  reused connection is dropped, as hydration does with `app_session_id`
  today.
- **Per-user ordering:** replies go through the same per-connection FIFO
  (§5.1), so if #113 serializes calls per connection, reply order follows.
  If it does not, ordering is decided by completion order, which is #113's
  design problem, not the transport's.
- **Timeouts:** per-call deadlines go into the same `Timers` list (§4).
- **Backpressure:** the read pause in §3.3 is a per-connection lever #113
  can also pull (for example, stop reading a connection with N calls in
  flight).
- **Revocation poll:** still blocking (§4); it is a natural first customer
  of the executor.

Nothing here assumes handlers stay synchronous; nothing here requires
them to become asynchronous.

---

## 7. Test plan

The existing suite must pass **unchanged** at every PR in §8. The
assertions in `Server.lifecycle.test.cpp:268-325` (RST survival) still
hold; its comment about `unordered_map` bucket order within a tick
describes the old loop and is refreshed in the cleanup PR, not in the loop
PR, so the loop PR does not touch existing test files.

**2026-12-21:** the revocation sweep (`Server::disconnectRevokedSessions()`,
`ServerBackgroundSync.cpp`) is now covered against a live connection by
`server/tests/integration/Server.revocation.test.cpp`: a session revoked
while identified is closed by the server, the other client sees its
offline `PRESENCE_UPDATE` and still round-trips `HELLO`. It shortens the
poll through a new test-only hook,
`Server::setRevocationPollIntervalForTesting(std::chrono::milliseconds)`
(call before `start()`; production default stays 30 s). Step 5 must keep
it green unchanged.

### 7.1 Unit tests: `server/tests/OutboundBuffer.test.cpp`

Over a connected socket pair with a small `SO_SNDBUF` and a reader that
does not read (`EAGAIN` is deterministic on an `AF_UNIX` pair; the
TCP-only caveat in `Connection.test.cpp:22-29` concerns RST, not this):

- a frame larger than the free space is sent partially, `front_offset_`
  advances, `flush()` returns `Pending`; after the reader drains, a second
  `flush()` completes and the reader sees byte-identical frames;
- many small frames across one `sendmsg` with several iovecs, partial at
  an arbitrary byte, including inside the 4-byte prefix;
- `enqueue()` past the cap is rejected and leaves `queued_bytes_` and the
  queue unchanged (no partial frame);
- a shared `EncodedFrame` queued on two buffers is sent correctly on both;
- `flush()` on a reset peer returns `Error`, without SIGPIPE.

### 7.2 Integration: `server/tests/integration/Server.backpressure.test.cpp`

Test hooks (test-only, same style as `Server.hpp:57-62`):
`setOutboundLimitsForTesting(...)`, `setSocketSendBufferForTesting(bytes)`
(applies `SO_SNDBUF` to accepted sockets so `EAGAIN` happens with little
data), and an atomic counter `outboundArmCountForTesting()` so a test can
assert that `EAGAIN` really occurred rather than hoping it did. Volume
comes from `FETCH_HISTORY` (unthrottled) with
`FakeInternalApiClient::history_page_to_return`
(`server/tests/http/FakeInternalApiClient.hpp:98-105`, `:335`) filled with
100 large messages, each tagged with a distinct `seq`.

1. **No loss and no desync under `EAGAIN`.** Client A sets a small
   `SO_RCVBUF` before connecting, identifies, sends K `FETCH_HISTORY`
   requests with distinct `before_seq`, and does not read until all are
   sent. Server-side send buffer is small. Then A reads everything.
   Assert: `outboundArmCountForTesting() > 0`; exactly K replies arrive;
   every length prefix is valid and every payload parses as JSON; replies
   arrive in request order (by `before_seq`); within each reply, messages
   are complete. Also run a second, normal client B through a
   `CHAT_MESSAGE` round trip in the middle, proving the loop is not
   blocked by A. On today's `main` this test fails (lost or misaligned
   frames); that run is attached to the PR as the reproduction.
2. **Hard cap disconnects, and only that client.** Cap lowered to 64 KiB,
   read pause disabled. A identifies and stops reading; B identifies, then
   sends `CHAT_MESSAGE` under the rate limit (20 per 10 s,
   `shared/protocol/README.md:1237`) with large content, so lobby
   broadcasts to A exceed the cap. Assert: A's socket eventually returns
   `0` or `ECONNRESET`; B receives `PRESENCE_UPDATE` offline for A; B
   still gets its own echoes; the server thread is still running.
3. **Stall timeout.** Stall timeout lowered to 200 ms, cap left large. A
   stops reading; enough traffic to exceed both socket buffers but not the
   cap. Assert A is closed within, say, 2 s, with B seeing offline
   presence.
4. **Read pause keeps a slow but honest client alive.** Default cap, stall
   timeout raised out of reach. A sends a large number of `FETCH_HISTORY`
   requests without reading (enough that their replies would exceed the
   cap), then reads. Assert A is **not** disconnected and receives every
   reply in order: the pause stopped it from outrunning itself.
5. **Latency floor gone.** 50 sequential `HELLO`/`WELCOME` round trips on
   one connection complete in under 1 s total. Today they take about
   5 s: each reply is sent during a tick, the next request lands during
   the 100 ms sleep that follows, so every round trip waits a full tick.
   The bound is loose on purpose to stay stable on CI.
6. **Accept burst.** Open 200 connections back to back, then `HELLO` on
   each; all receive `WELCOME` within 2 s. Today that takes about 20 s.
7. **Bad frame closes one connection.** A sends a zero-length prefix;
   assert A is closed and B can still round-trip. (Covers finding 5 even
   though it is tracked separately.)

The existing `Server exits start() when stop() is called externally`
(`Server.lifecycle.test.cpp:25-34`) becomes the test for the wake fd:
with a blocking `epoll_wait` and no timers due, it would hang if
`stop()` did not notify. The existing hydration tests
(`Server.hydration.test.cpp`) cover the worker wakeup path; their 2 s
receive timeouts (`ServerTestSupport.hpp:26-27`) would catch a missing
`notify()`.

### 7.3 Not covered by automated tests

A gateway that stops reading is equivalent to test 2 from the server's
point of view. Testing the full browser-to-server path under backpressure
needs the gateway to pause its TCP reads (§9.4); out of scope.

---

## 8. PR breakdown

Each PR is one concern, green on the full existing suite, and reviewable
on its own. Behavior-preserving steps first.

| # | PR | Behavior change | New tests |
|---|---|---|---|
| 1 | `refactor(server): decompose Server::start()` (A5, §6.1), **done 2026-12-20** | none | none (existing suite) |
| 2 | `refactor(server): route every disconnect through closeConnection()` (§5.4 table, first three rows), **done 2026-12-21** | none | none |
| 3 | `feat(server): OutboundBuffer with partial-write tracking` (class and unit tests only, not wired), **done 2026-12-21** | none | §7.1 |
| 4 | `docs(protocol): document slow-consumer disconnect` (spec Behavior Note, §3.4; also the outbound 1 MiB rule), **done 2026-12-22** | none (spec only) | none |
| 5 | `fix(server): readiness-based epoll loop with buffered outbound writes`, **done 2026-12-23** | yes: fixes findings 2 and 3 (5 was fixed by #118) | §7.2 tests 1, 2, 3, 5, 6, 7 |
| 6 | `feat(server): pause reads above the outbound high watermark` (§3.3), **done 2026-12-23** | yes | §7.2 test 4 |
| 7 | `chore(server): cleanup` (refresh the stale tick-order comment at `Server.lifecycle.test.cpp:268-325` and `Server.hpp:129-131`), **done 2026-12-23** | none | none |

Why PR 5 is not split further: the loop and the buffer only make sense
together. An epoll loop with unbuffered writes keeps finding 2 and adds
nothing for `EPOLLOUT` to do; a buffer flushed on a 100 ms poll keeps
finding 3 and would need a temporary "flush every tick" path that gets
thrown away. PRs 1 to 3 exist so that PR 5's diff is the loop skeleton,
the `LoopWaker`, the timers, and the switch from `send_all()` to
`enqueue()`, and nothing else.

Each PR with a behavior change updates this note's status banner and adds
a `CHANGELOG.md` entry under `## Unreleased` (PR 5 under Reliability, PR 4
under Docs & CI). PR 5 also adds a dated note to
`docs/architecture/review-2026-12.md`'s findings 2 and 3, and a short
paragraph on the server's I/O model to `docs/architecture/overview.md`,
which does not describe the loop today.

---

## 9. Alternatives considered

### 9.1 `poll(2)`

Portable and simpler to wrap, and it would remove the sleep. Rejected
because it keeps the O(n) cost per wakeup (the whole `pollfd` array is
passed and scanned by the kernel and by us on every call), which is half
of finding 3. The server only targets Linux (`server/Dockerfile:2` and `:22`,
`ubuntu:22.04`), so portability buys nothing. The outbound buffer design in §3
would be identical either way; only the readiness source differs.

### 9.2 `io_uring`

Completion-based, fewer syscalls, the fastest option on paper. Rejected
for now: a completion model changes buffer ownership (the kernel holds
our buffers until completion), which ripples into every send path; it
needs `liburing` and a recent kernel, with known restrictions in container
seccomp profiles (Docker's default profile blocks it in recent versions);
and the load on this server is nowhere near where syscall count matters.
The `OutboundBuffer` and the post-I/O phase do not preclude a later move.

### 9.3 Boost.Asio or libuv

Both solve this problem well. Rejected because:

- they replace the loop, the timers, the accept path and the socket
  ownership model in one step, which contradicts Trajectory 1's
  "incremental, existing tests as the safety net"
  (`review-2026-12.md`, Decision);
- Asio's natural style (completion handlers, strands, or coroutines) would
  push asynchrony into every handler, which is #113's design question, not
  this one's, and should not be answered as a side effect;
- a new large dependency for about 300 lines of epoll code that the team
  can read end to end.

If #113 ends up wanting coroutine-style handlers, Asio is worth revisiting
then, with this loop as the baseline to compare against.

### 9.4 Gateway-side backpressure instead

Making the gateway pause TCP reads when a WebSocket's `bufferedAmount` is
high (`WsServer.ts:77` does not check it today) is a transport-level limit
and allowed by the gateway rule. It does not replace this design: the
server must still handle `EAGAIN` correctly for any TCP client and for a
stalled gateway. It would complement it by moving slow-browser pressure
from gateway memory to the server's cap; worth a separate issue once PR 5
lands.

**2026-12-30:** built as [#121](https://github.com/LukaBsr/CIG-Nexus/issues/121),
in both directions. A slow browser now reaches the server as `EAGAIN`, so
§1.4's remark that it is absorbed in gateway memory no longer holds. Limits
and reasons: [gateway-transport.md](gateway-transport.md#backpressure).

### 9.5 Edge-triggered epoll

See §2.2. Rejected for correctness risk with no measurable gain at this
scale.

### 9.6 Blocking sockets with a writer thread per connection

Removes `EAGAIN` entirely but reintroduces shared state across threads
for every send and one thread per connection. Contrary to the
single-threaded state model the server relies on.
