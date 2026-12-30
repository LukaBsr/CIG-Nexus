# CIG Nexus Gateway

The gateway is a minimal WebSocket-to-TCP bridge for browser clients. It accepts JSON messages over WebSocket, frames them for the TCP server, and forwards server responses back to the browser.

## Current Role

The gateway is intentionally transport-only.

It does:

- accept browser WebSocket connections
- open one TCP connection per WebSocket connection
- encode outgoing TCP frames
- decode incoming TCP frames
- forward messages between browser and server
- close both sides when either side disconnects
- ping every WebSocket every 30 s and terminate connections that stop answering
- stop reading one side while the other does not take its data, so memory per connection stays bounded
- close only the offending connection on a message the frame format cannot carry (empty: `1007`, over 1 MiB: `1009`) or an invalid frame from the server

It does not:

- validate protocol fields
- inspect business meaning of messages
- authenticate users
- manage sessions
- transform message payloads

## Runtime Behavior

Typical browser flow through the gateway:

1. Browser sends `HELLO`.
2. Server replies `WELCOME`.
3. Browser sends `IDENTIFY` with a signed `session_token` (the gateway doesn't inspect or verify it).
4. Server replies `IDENTIFIED`.
5. Browser sends `CHAT_MESSAGE` messages.
6. Server broadcasts normalized chat payloads.
7. Browser may also send guild/channel messages (`CREATE_GUILD`,
   `JOIN_CHANNEL`, `CHANNEL_MESSAGE`, etc.) at any point after `IDENTIFY`:
   the gateway forwards these identically to chat messages, since it doesn't
   inspect message type. See
   [../shared/protocol/README.md](../shared/protocol/README.md) for the full
   set.

### Browser to Server

1. Browser sends a JSON string over WebSocket.
2. The gateway converts it to a `Buffer`.
3. The gateway prefixes it with a 4-byte big-endian payload size.
4. The framed message is written to the TCP socket.

Common forwarded browser payloads include:

```json
{
    "type": "HELLO",
    "version": "0.1",
    "client": "web"
}
```

```json
{
    "type": "IDENTIFY",
    "session_token": "<JWT from GET /api/auth/session-token>"
}
```

```json
{
    "type": "CHAT_MESSAGE",
    "content": "hello"
}
```

### Server to Browser

1. The gateway reads raw TCP chunks.
2. It accumulates partial data in an internal buffer.
3. It extracts complete frames.
4. Each frame payload is converted back to a string.
5. The JSON string is sent to the browser over WebSocket.

## Current Configuration

Environment variables:

- `WS_PORT` default `8080`
- `TCP_HOST` default `localhost`
- `TCP_PORT` default `4242`

## Development

Install dependencies:

```bash
npm install
```

Build:

```bash
npm run build
```

Run:

```bash
WS_PORT=8080 TCP_HOST=localhost TCP_PORT=4242 npm start
```

Example startup logs:

```text
Starting WebSocket gateway...
WS_PORT=8080 TCP_HOST=localhost TCP_PORT=4242
WebSocket gateway listening on port 8080
```

## Current Implementation

```text
src/
├── index.ts
├── tcp/
│   └── TcpClient.ts
├── ws/
│   └── WsServer.ts
└── protocol/
    └── frame.ts
```

### Key Modules

`src/ws/WsServer.ts`

- creates the WebSocket server
- creates one `TcpClient` per browser connection
- forwards WebSocket messages to TCP
- forwards TCP responses back to WebSocket

`src/tcp/TcpClient.ts`

- wraps a single Node.js TCP socket
- reports a full write buffer and lets the caller pause reads
- manages an internal receive buffer
- extracts complete framed messages

`src/protocol/frame.ts`

- encodes payloads with a 4-byte big-endian length prefix
- extracts multiple complete frames from a buffer
- enforces a maximum frame size of 1 MiB

## Current Limitations

- no reconnection logic
- no TLS
- no rate limiting
- no gateway-side metrics or structured logging

## Docker

The gateway is included in the root Docker Compose stack.

From the repository root, after creating `.env` and `secrets/` as described in the root [README](../README.md) (`docker compose` refuses to run with required variables missing from `.env`):

```bash
docker compose up --build
```

The gateway will be reachable at `ws://localhost:8080`.

## Related Documentation

- See [../docs/architecture/gateway-transport.md](../docs/architecture/gateway-transport.md) for gateway transport behavior.
- See [../shared/protocol/README.md](../shared/protocol/README.md) for message framing and protocol payloads.
