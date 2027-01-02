<h1 align="center">CIG-Nexus</h1>

<p align="center">
	Real-time chat platform with a Next.js web client, a transport-only WebSocket gateway, and a C++ TCP server.
</p>

<p align="center">
	<img alt="Web" src="https://img.shields.io/badge/Web-Next.js%2016-111111" />
	<img alt="Gateway" src="https://img.shields.io/badge/Gateway-Node.js%20%2B%20TypeScript-3178C6" />
	<img alt="Server" src="https://img.shields.io/badge/Server-C%2B%2B-00599C" />
	<img alt="Protocol" src="https://img.shields.io/badge/Protocol-WebSocket%20%E2%86%94%20TCP-0F766E" />
  <img alt="Status" src="https://img.shields.io/badge/Status-v0.7.0%20-D97706" />
</p>

## Vision

**CIG-Nexus** is a lightweight real-time messaging platform built to keep transport concerns, protocol handling, and client UI clearly separated.

Current focus:

- Deliver a working end-to-end chat flow from browser to TCP backend
- Keep the gateway transport-only with no business logic
- Keep protocol handling explicit and testable in the server
- Make local development simple with Docker Compose and isolated services

## Architecture

```text
Next.js Web Client
        |
        | WebSocket / JSON strings
        v
Gateway (Node.js + TypeScript)
        |
        | TCP / 4-byte big-endian framed JSON
        v
CIG Nexus Server (C++)
```

## Stack

| Domain | Technology |
|---|---|
| Web client | Next.js 16, React 19, TypeScript |
| Gateway | Node.js, TypeScript, ws |
| Backend server | C++, CMake |
| Auth | Discord OAuth2 (PKCE), signed RS256 session JWTs |
| Persistence | PostgreSQL + Drizzle ORM, Redis |
| Tests | Catch2 (server), Vitest + testcontainers (web) |
| Local orchestration | Docker Compose |

## Features

### Web

- Next.js App Router client, Discord OAuth2 login
- Session-token `IDENTIFY` — no client-chosen username
- Global lobby chat, plus a persistent Discord-style guild rail (Lobby, one icon per joined guild, Friends; guild browse/create behind a `+` popover): create/join guilds (open, application, or private visibility), invites, join requests, officer-gated channel creation, per-channel chat
- Guild member roster with rank-based roles (Crew / Officer / Captain) and live online/offline presence
- Friends view: friend requests (direct or by code), blocking, and 1:1 direct messages with history and unread counts (per conversation, plus a total on the rail's Friends icon, synced across your open tabs)
- Settings modal: customizable profile (display name and avatar are shown in rosters and messages; bio, status message and accent color are stored and editable but not displayed anywhere yet), Appearance theme switching, blocked-users list

### Gateway

- One WebSocket connection maps to one TCP connection
- WebSocket messages are JSON strings
- TCP messages use 4-byte big-endian framing
- No business logic, no validation, no auth, no session management

### Server

- TCP listener and connection tracking
- Frame decoding and message parsing
- `HELLO` / `WELCOME` handshake
- Session-token `IDENTIFY` / `IDENTIFIED` identity flow (Discord OAuth2, backed by Postgres via Next.js's internal API)
- Session creation on `IDENTIFY` (not on raw connect)
- `CHAT_MESSAGE` / `CHANNEL_MESSAGE` handling, with scope-based broadcast/targeted routing
- Guild/channel lifecycle (create, join, leave, delete), invites, visibility, join requests, and rank-based roles
- Presence tracking (online/offline, connection-count based)
- Message persistence and history retrieval (`FETCH_HISTORY`)
- Friends, blocking, and direct messages
- Protocol handlers covered by Catch2 tests

## Quick Start

### 1. Prerequisites

- Docker
- Docker Compose
- A Discord OAuth2 application (client ID + secret) — required for login; see [`docs/auth/discord-design.md`](docs/auth/discord-design.md)

### 2. Configure environment

```bash
cp .env.example .env
```

Fill in the values `.env.example` documents inline: Postgres credentials, the
Discord client ID/secret, a generated RS256 keypair under `secrets/`, and two
random secrets. `web` and `server` both fail fast at startup if anything
required is missing or unreadable.

Generate the keypair **before the first `docker compose up`** (the private key
must be mode `600` — `web` and `server` refuse to start if it is group- or
world-readable; the public key is not secret and is `644`):

```bash
mkdir -p secrets
openssl genrsa -out /tmp/rsa.pem 2048
openssl pkcs8 -topk8 -nocrypt -in /tmp/rsa.pem -out secrets/private.pem
openssl rsa -in /tmp/rsa.pem -pubout -out secrets/public.pem
rm /tmp/rsa.pem
chmod 600 secrets/private.pem
chmod 644 secrets/public.pem
```

### 3. Start the stack

```bash
docker compose up --build
```

Available services:

- Web: `http://localhost:3000`
- Gateway WebSocket: `ws://localhost:8080`
- Server TCP: `localhost:4242`

Postgres and Redis also run as part of the stack but aren't published to the
host — only reachable from within the Compose network.

### First-run troubleshooting

**`docker compose` says `required variable AUTH_JWT_EXPECTED_ISSUER is missing`.**
Your `.env` predates that setting. Copy the `AUTH_JWT_EXPECTED_ISSUER=...` line from
`.env.example` into `.env`. Compose validates the whole file, including services
you didn't ask for, so `docker compose up gateway`, `build web` and `config` all
fail until it is set (`docker compose down` still works).

**`secrets/private.pem` / `secrets/public.pem` are directories, or you can't
write to `secrets/`.** `docker-compose.yml` bind-mounts `./secrets/private.pem`
and `./secrets/public.pem`. If they don't exist when you run
`docker compose up`, Docker creates *empty root-owned directories* at those
paths (and creates `secrets/` itself as root if it was missing), and the
services then fail to start because they can't read a key from a directory.
Generating the keys first (step 2) avoids this. To recover:

```bash
docker compose down
sudo rmdir secrets/private.pem secrets/public.pem   # only succeeds on empty directories
sudo chown "$(id -u):$(id -g)" secrets              # take ownership of secrets/ itself
```

then regenerate the keypair with the commands from step 2 and run
`docker compose up --build` again. `ls -l secrets` should show `private.pem` as
`-rw-------` and `public.pem` as `-rw-r--r--`, both owned by you.

## Local Development

### Server

Building outside Docker requires CMake >= 3.20 and OpenSSL + libcurl
development headers — `server/CMakeLists.txt`'s `find_package(OpenSSL
REQUIRED)` and `find_package(CURL REQUIRED)`, used for RS256 JWT
verification and the internal-API HTTP client:

- Debian/Ubuntu: `sudo apt install libssl-dev libcurl4-openssl-dev`
- Fedora: `sudo dnf install openssl-devel libcurl-devel`
- macOS: `brew install openssl curl`

The Docker Compose path above already has these baked into the server
image, so this only applies when building `server/` directly on the host.

```bash
cd server
mkdir -p build
cd build
cmake ..
cmake --build .
./cig-nexus-server
```

### Gateway

```bash
cd gateway
npm install
npm run build
WS_PORT=8080 TCP_HOST=localhost TCP_PORT=4242 npm start
```

### Web

```bash
cd web
npm install
npm run dev
```

## Example Flow

The browser connects to the gateway and sends:

```json
{
  "type": "HELLO",
  "version": "0.1",
  "client": "web"
}
```

After `WELCOME`, the web client identifies with a session token obtained from
Discord OAuth2 login (`GET /api/auth/session-token`), not a chosen username:

```json
{
  "type": "IDENTIFY",
  "session_token": "<JWT>"
}
```

Then chat messages are sent as:

```json
{
  "type": "CHAT_MESSAGE",
  "content": "hello"
}
```

Successful chat responses currently include metadata such as:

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

## Structure

```text
.
├── web/                # Next.js web client
├── gateway/            # WebSocket <-> TCP gateway
├── server/             # C++ TCP server and protocol handlers
├── desktop/            # Not the active development path (see [CLAUDE.md](CLAUDE.md))
├── shared/             # Shared protocol documentation
├── docs/               # Architecture and design-record notes
└── docker-compose.yml  # Local orchestration
```

## Documentation

- See [gateway/README.md](gateway/README.md) for gateway details.
- See [server/README.md](server/README.md) for server details.
- See [shared/protocol/README.md](shared/protocol/README.md) for shared protocol documentation.
- See [docs/architecture/overview.md](docs/architecture/overview.md) for system-level architecture.
- See [docs/architecture/gateway-transport.md](docs/architecture/gateway-transport.md) for the gateway's transport contract.
- See [docs/guilds/design.md](docs/guilds/design.md) for the guilds/channels feature's design rationale.
- See [docs/guilds/social-presence-design.md](docs/guilds/social-presence-design.md) for guild invites, roster/roles, presence, and message persistence.
- See [docs/auth/discord-design.md](docs/auth/discord-design.md) for the Discord OAuth2 authentication design.
- See [docs/settings/appearance-design.md](docs/settings/appearance-design.md) for the settings shell and theme system.
- See [docs/social/friends-dms-design.md](docs/social/friends-dms-design.md) for friends, blocking, direct messages, and profiles.
- See [docs/frontend-rebuild-plan.md](docs/frontend-rebuild-plan.md) for the web client's component/hook structure and its live wire-casing convention.
- See [docs/known-issues.md](docs/known-issues.md) for a living list of found-but-not-reliably-reproduced bugs.
- See [CHANGELOG.md](CHANGELOG.md) for release history and [CLAUDE.md](CLAUDE.md) for contributor/assistant conventions (Git workflow, protocol-spec-first rule).
- See [CONTRIBUTING.md](CONTRIBUTING.md) for setup, conventions and tests before you open an issue or a pull request.
- See [SECURITY.md](SECURITY.md) to report a vulnerability privately.
- See [docs/architecture-audit.md](docs/architecture-audit.md), [docs/ci-audit.md](docs/ci-audit.md), and [docs/security-audit.md](docs/security-audit.md) for the repository's standing audits.

## Status

Current project state:

- Discord OAuth2 login; Postgres-backed users, sessions, guilds, channels, and memberships
- Web client: global lobby, a guild rail (create/join, invites, visibility, join requests, roster/roles), a Friends view (requests, blocking, DMs), and a Settings modal (profile, appearance, blocked users)
- Server handles the full protocol: session-token `HELLO`/`IDENTIFY`, `CHAT_MESSAGE`/`CHANNEL_MESSAGE`, guild/channel lifecycle, invites/join requests, rank-based roles, presence, message persistence/history, friends/blocking/DMs
- Broadcast flow implemented through `Message.scope` (`DIRECT`, `BROADCAST`, `TARGETED`)
- Dockerized local stack (web, gateway, server, Postgres, Redis) is available

Still pending or intentionally out of scope:

- Functional voice channels (metadata-only today — see [`docs/guilds/design.md`](docs/guilds/design.md))
- A fully general, configurable permission system beyond the three fixed guild roles (Crew/Officer/Captain)
- Native WebSocket support in the C++ server (the gateway remains the WS↔TCP bridge)
- Internal API calls off the server's event loop, and horizontal scaling
- TLS and deployment hardening
- Desktop client (`desktop/` exists in the repo but isn't the active development path)

---

Project CIG-Nexus - an experimental real-time chat platform with a clear separation between client, gateway, and server.
