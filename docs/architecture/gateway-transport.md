# CIG Nexus Gateway API

This document describes the current transport contract of the WebSocket gateway used by browser clients.

## Purpose

Browsers cannot open raw TCP sockets, so the gateway provides a WebSocket entry point and forwards those messages to the TCP server.

The gateway remains transport-only:

- no business logic
- no protocol validation
- no authentication
- no session management
- no message transformation

## Connection Model

- one WebSocket connection maps to one TCP connection
- the TCP connection is opened when the WebSocket client connects
- if either side closes, the gateway closes the other side
- the gateway pings every WebSocket every 30 s; a connection that has not
  answered the previous ping is terminated (and its TCP side closed), so
  half-open connections do not keep a server session alive
- a side that does not take its data makes the gateway stop reading the
  other side (see [Backpressure](#backpressure))

## WebSocket Side

Client-facing transport:

- protocol: WebSocket
- payload type: JSON string
- expected browser endpoint: `ws://localhost:8080`

Examples:

Handshake request:

```json
{
  "type": "HELLO",
  "version": "0.1",
  "client": "web"
}
```

Identify request (the token is issued by Next.js after Discord OAuth2 login; the gateway forwards it without inspecting it):

```json
{
  "type": "IDENTIFY",
  "session_token": "<JWT from GET /api/auth/session-token>"
}
```

Chat request:

```json
{
  "type": "CHAT_MESSAGE",
  "content": "hello"
}
```

Guild/channel messages (`CREATE_GUILD`, `JOIN_CHANNEL`, `CHANNEL_MESSAGE`,
etc.) are forwarded the same way: the gateway doesn't special-case any
message type. See
[../../shared/protocol/README.md](../../shared/protocol/README.md) for the full
set.

## TCP Side

Server-facing transport:

- protocol: TCP
- framing: 4-byte big-endian payload size prefix
- payload type: JSON bytes
- default server endpoint: `localhost:4242`
- Nagle's algorithm is disabled (`TCP_NODELAY`), as on the server's side of the connection

The gateway encodes outgoing frames and extracts incoming frames using the same framing rules documented in the shared protocol README.

## Forwarding Rules

- WebSocket text messages are forwarded to TCP as framed bytes
- TCP framed payloads are forwarded to WebSocket as text
- payload contents are not modified by the gateway
- message ordering is preserved

Transport limits (messages the frame format cannot carry, and how much data
may wait in the gateway; it does not inspect payload contents):

| Condition | Gateway behavior |
|---|---|
| Empty WebSocket message | close that WebSocket with code `1007`, close its TCP side |
| WebSocket message over 1 MiB (`MAX_FRAME_SIZE`) | rejected by `ws` (`maxPayload`) with close code `1009`, TCP side closed |
| Unexpected error while forwarding to TCP | close that WebSocket with code `1011` |
| Invalid length prefix from the TCP server (zero or over 1 MiB) | destroy that TCP connection, which closes its WebSocket |
| 256 KiB or more waiting to be sent to the browser (`WS_PAUSE_TCP_AT`) | stop reading that TCP connection |
| 64 KiB or less waiting again (`WS_RESUME_TCP_AT`) | read that TCP connection again |
| 64 KiB or more waiting to be sent to the server (Node's socket buffer limit: `socket.write()` returns `false`) | stop reading that WebSocket |
| Nothing waiting to be sent to the server again (`'drain'`) | read that WebSocket again |
| TCP reads paused for one whole heartbeat interval (30 s) | terminate that WebSocket, close its TCP side |

By contract the server never sends a frame over 1 MiB (see [Transport and Framing](../../shared/protocol/README.md#transport-and-framing)); the check above stays as a safeguard.

Each of these affects only the connection concerned; the gateway process
keeps serving every other connection.

## Backpressure

The gateway holds a bounded amount of data per connection, in both
directions ([#121](https://github.com/LukaBsr/CIG-Nexus/issues/121)). It
never drops or reorders a message to do so: it stops reading from the side
that produces, and TCP flow control carries the pressure to the sender. The
last five rows of the table above are the limits; this section says why they
have these values.

The server has its own limits, per connection
([event-loop-design.md](event-loop-design.md#33-read-pause-high-watermark)
§3.3 and §3.4): it stops reading a client's requests at 1 MiB of unsent
data, reads again at 256 KiB, and closes the connection at 4 MiB, or when no
byte could be written for 30 s.

### Server to browser

After each `ws.send()` the gateway looks at `ws.bufferedAmount`. At 256 KiB
it pauses the TCP socket, and resumes it when a completed write leaves 64 KiB
or less. While it is paused the kernel buffers fill, the server's writes stop
being accepted, and the server's own limits apply to that browser.

**256 KiB (pause)** is a quarter of the server's 1 MiB pause, for two reasons:

- the backlog of a slow browser belongs in the server, the only place that
  can act on it (stop serving the client's requests, drop it, log it). The
  gateway only needs enough to keep the browser's socket busy;
- data in the gateway delays two 30 s clocks. The server closes a connection
  that accepts no byte for 30 s, and a paused gateway accepts none once the
  kernel buffers are full. A heartbeat ping waits behind the data already
  queued, and its pong is due before the next ping. Node reports a batch of
  queued writes as sent only when all of it is, so the whole 256 KiB may have
  to leave before the gateway resumes: about 9 KiB/s keeps a slow browser
  connected. At 1 MiB that would be 35 KiB/s. The kernel buffers add to this
  and are not under the gateway's control.

**64 KiB (resume)** is the most Node reads from a socket at once. It is above
zero so that the next data arrives before the browser's socket runs dry, and
far enough below 256 KiB not to pause and resume on every message.

### Browser to server

`TcpClient.send()` returns what `socket.write()` returns. On `false` the
gateway pauses the WebSocket (`ws.pause()`, which stops reading its socket)
and resumes it on `'drain'`. The unsent data then stays in the browser, whose
own `bufferedAmount` grows.

The limit is Node's default for a TCP socket (64 KiB since Node 22), not a
constant of ours: requests are small, so 64 KiB is already hundreds of them,
and the server's kernel buffers come on top. `'drain'` means that everything
was handed to the kernel, so there is no low watermark to choose.

The usual cause is the server's 1 MiB read pause, itself caused by a browser
that does not read its replies. Both directions are then paused, and there is
no deadlock: what the server waits for is the browser reading, which does not
depend on the gateway reading the browser.

### The browser that never drains

The hard limit is a time, not a number of bytes, and it closes the connection
without a close code:

- **no byte cap.** Once the TCP side is paused nothing more is queued, so a
  cap above the pause limit would never be reached. The cap that matters is
  the server's 4 MiB;
- **no 1008 or 1013.** A close frame is sent after the data already queued,
  so a browser that does not read never receives it. The WebSocket is
  terminated, and the browser sees 1006 like for any lost connection;
- **the heartbeat is the clock.** If TCP reads were paused at one ping and
  have not resumed by the next, the browser has not taken 256 KiB in 30 s and
  the connection is terminated, 30 to 60 s after the pause. An honest browser
  in that state would fail the pong check anyway, since the ping is behind
  the same data. The separate rule covers a client that sends pongs without
  reading, and a browser whose pongs the gateway cannot see (next point).
  It also bounds how long the gateway keeps a connection that the server has
  already closed, because a paused socket does not report the end of stream.

**While the WebSocket is paused, a missing pong is not held against the
browser**: the pong is in the socket the gateway is not reading. Pings are
still sent, so a dead peer is noticed through the failed write, and the
browser gets a full interval to answer after the resume.

### Memory bound

Payload bytes held by the gateway for one connection, worst case:

| Where | At most |
|---|---|
| Queued to the browser | 256 KiB, plus the 1 MiB frame that crossed the limit and the rest of its 64 KiB read |
| Read from the server, not yet processed | 128 KiB (Node's own buffer, one read past its limit) |
| Queued to the server | 64 KiB, plus the 1 MiB message that crossed the limit and the rest of its 64 KiB read |
| Read from the browser, not yet processed | 128 KiB |

That is under 3 MiB, reached only with maximum-size messages in both
directions; with ordinary messages it is about 0.7 MiB. A partial message
still being received replaces the "message that crossed the limit" of its
direction and does not add to it. Kernel socket buffers and per-message object
overhead are not included.

## Lifecycle

For each browser connection:

1. WebSocket client connects.
2. Gateway opens a TCP connection to the backend server.
3. Browser sends `HELLO` then `IDENTIFY`.
4. Browser chat, guild, and channel messages are forwarded to TCP.
5. TCP responses (`WELCOME`, `IDENTIFIED`, `CHAT_MESSAGE`, `ERROR`, and the
   guild/channel response types, see
   [../../shared/protocol/README.md](../../shared/protocol/README.md)) are
   forwarded back to the browser.
6. If one side closes or errors, the gateway closes the other side.
7. If the browser stops answering heartbeat pings, or takes no data for a
   whole heartbeat interval, the gateway terminates the WebSocket and closes
   the TCP connection.

## Gateway Error Message

If the gateway cannot connect to the TCP server, it sends:

```json
{
  "type": "GATEWAY_ERROR",
  "message": "Unable to connect to server"
}
```

After that, it closes the WebSocket connection.

## Current Limits

- no reconnection logic
- no multiplexing
- no gateway-side rate limiting
- no TLS termination
- no retry: messages still queued when a connection closes are lost

## Design Intent

The gateway is intentionally thin so the server owns protocol semantics and the browser can still participate in the system using standard WebSocket APIs.
