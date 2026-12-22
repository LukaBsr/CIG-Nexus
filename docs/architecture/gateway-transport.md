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
etc.) are forwarded the same way — the gateway doesn't special-case any
message type. See
[../../shared/protocol/README.md](../../shared/protocol/README.md) for the full
set.

## TCP Side

Server-facing transport:

- protocol: TCP
- framing: 4-byte big-endian payload size prefix
- payload type: JSON bytes
- default server endpoint: `localhost:4242`

The gateway encodes outgoing frames and extracts incoming frames using the same framing rules documented in the shared protocol README.

## Forwarding Rules

- WebSocket text messages are forwarded to TCP as framed bytes
- TCP framed payloads are forwarded to WebSocket as text
- payload contents are not modified by the gateway
- message ordering is preserved

Transport limits (the frame format cannot carry these, so the gateway
rejects them itself; it does not inspect payload contents):

| Condition | Gateway behavior |
|---|---|
| Empty WebSocket message | close that WebSocket with code `1007`, close its TCP side |
| WebSocket message over 1 MiB (`MAX_FRAME_SIZE`) | rejected by `ws` (`maxPayload`) with close code `1009`, TCP side closed |
| Unexpected error while forwarding to TCP | close that WebSocket with code `1011` |
| Invalid length prefix from the TCP server (zero or over 1 MiB) | destroy that TCP connection, which closes its WebSocket |

By contract the server never sends a frame over 1 MiB (see [Transport and Framing](../../shared/protocol/README.md#transport-and-framing)); the check above stays as a safeguard.

Each of these affects only the connection concerned; the gateway process
keeps serving every other connection.

## Lifecycle

For each browser connection:

1. WebSocket client connects.
2. Gateway opens a TCP connection to the backend server.
3. Browser sends `HELLO` then `IDENTIFY`.
4. Browser chat, guild, and channel messages are forwarded to TCP.
5. TCP responses (`WELCOME`, `IDENTIFIED`, `CHAT_MESSAGE`, `ERROR`, and the
   guild/channel response types — see
   [../../shared/protocol/README.md](../../shared/protocol/README.md)) are
   forwarded back to the browser.
6. If one side closes or errors, the gateway closes the other side.
7. If the browser stops answering heartbeat pings, the gateway terminates
   the WebSocket and closes the TCP connection.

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
- no structured retry or buffering strategy beyond in-memory partial frame accumulation

## Design Intent

The gateway is intentionally thin so the server owns protocol semantics and the browser can still participate in the system using standard WebSocket APIs.
