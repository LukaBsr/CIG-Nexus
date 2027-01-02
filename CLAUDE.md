# CLAUDE.md

Guidance for AI coding agents working in this repository. It holds what the
code alone does not tell you: commands with their pitfalls, hard
constraints, and working conventions. Architecture and design live in
`docs/` (see [Reference documentation](#reference-documentation)); read
the relevant doc instead of relying on a summary here.

## Project

CIG-Nexus is a real-time chat platform with three services:

- **`web/`**: Next.js 16 / React 19 (App Router, Tailwind CSS). The UI, the
  public HTTP API (`app/api/`), and the only component with Postgres and
  Redis access, exposed to the server through `app/internal/` (`/internal/*`).
- **`gateway/`**: TypeScript WebSocket-to-TCP bridge, one TCP connection per
  browser WebSocket.
- **`server/`**: C++20 TCP server (CMake, Catch2). Protocol validation,
  sessions, presence, routing and fan-out. Never touches Postgres directly.

`desktop/` exists but is not the active development path.

## Commands

### Full stack

```bash
docker compose up --build   # web :3000, gateway WS :8080, server TCP :4242
```

Generate the RS256 key pair under `secrets/` before the first `up`
(see README); otherwise Docker creates `private.pem`/`public.pem` as
root-owned directories. `.env` must contain every key from `.env.example`
(the server exits at startup without `AUTH_JWT_EXPECTED_ISSUER`, for example).

### Server (C++)

```bash
cd server && mkdir -p build && cd build && cmake .. && cmake --build .
./cig-nexus-server                        # TCP :4242
ctest                                     # or ./tests/cig-nexus-tests
./tests/cig-nexus-tests "[HelloHandler]"  # one Catch2 tag
```

`BUILD_TESTS` defaults to `ON`; pass `-DBUILD_TESTS=OFF` to build the app
only (the Dockerfile does).

Running the tests under ThreadSanitizer, as the `thread-sanitizer` CI job does
(from `server/`, in its own build directory; the instrumented objects must not
mix with a normal build):

```bash
cmake -S . -B build/tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="-fsanitize=thread"
cmake --build build/tsan --target cig-nexus-tests
./build/tsan/tests/cig-nexus-tests        # must report no warnings; exits 66 on any
```

A test that runs `Server::start()` on another thread calls
`waitUntilStarted(server)` (`server/tests/integration/ServerTestSupport.hpp`)
before `bound_port()`; a sleep there is a data race.

Formatting: CI pins `clang-format==18.1.8` and checks with `--Werror`. A
different local version disagrees on existing lines, so use the pinned one
in a venv and never run `clang-format -i` with a system binary:

```bash
python3 -m venv .venv-clang-format && .venv-clang-format/bin/pip install clang-format==18.1.8
find server/include server/src server/tests -type f \( -name '*.hpp' -o -name '*.cpp' \) -print0 \
  | xargs -0 .venv-clang-format/bin/clang-format --dry-run --Werror
```

### Gateway (TypeScript)

```bash
cd gateway && npm ci && npm run build
npm test                                  # Node's built-in test runner
WS_PORT=8080 TCP_HOST=localhost TCP_PORT=4242 npm start
```

### Web (Next.js)

```bash
cd web && npm ci
npm run dev     # :3000
npm run lint
npm run build
npm test        # Vitest; needs a running Docker daemon (testcontainers: Postgres, Redis)
```

CI installs with `npm ci`, so `package-lock.json` must stay in sync with
`package.json`.

## Hard constraints

- **The gateway is transport-only.** No validation, no business logic.
  Transport-level limits (frame size, heartbeat, closing a broken
  connection) are allowed.
- **All protocol validation lives in the C++ server handlers.**
- **The wire protocol spec is `shared/protocol/README.md`.** To add or change
  a message type, update the spec first, then the server handlers, then
  `gateway/src/protocol/frame.ts` if framing changes. If spec and code
  disagree, the code is the bug.
- **Wire casing:** inbound `Wire*` types stay snake_case; only
  `web/hooks/useGatewayConnection.ts` maps them to camelCase
  ([convention](docs/frontend-rebuild-plan.md#wire-message-casing-convention)).
  Follow it for every new message type.
- **Fail fast on configuration:** a missing env var is a startup error, not
  a silent default.
- Message routing scopes (`DIRECT`, `BROADCAST`, `TARGETED`) are specified
  per message type in the spec's Behavior Notes, not here. `BROADCAST` never
  reaches a socket that has not completed `IDENTIFY`.

## Working conventions

### Issues and labels

Work is tracked in GitHub issues, one per change. Every issue and PR gets
labels from each relevant family:

- `type:` `bug`, `feature`, `docs`, `refactor`, `security`, `chore`
- `area:` `web`, `gateway`, `server`, `protocol`, `docker`, `ci`
- `priority:` `high`, `medium`, `low`
- `status:` `needs-design` (a design note must be reviewed before any code),
  `blocked`
- `dependencies` for dependency updates

### Git

- Never commit to `main`, never push to `main`. Feature branch, then PR,
  then review.
- Branch prefixes follow Conventional Commits, as in the history: `feat/`,
  `fix/`, `docs/`, `chore/`, `infra/`, `refactor/`.
- One concern per commit and per PR. Before pushing to an existing branch,
  check it still has an open PR (a push to a merged branch is silently
  orphaned).
- **No AI attribution anywhere:** no co-author trailers, no "generated by"
  lines in commits, PR descriptions, issues or comments. Commits are
  authored by the repository owner.

### Docs before code

Every significant change starts with a design note reviewed before
implementation (`status: needs-design`). Before merging a feature or fix:

1. If a design doc under `docs/` describes the changed behavior, update its
   status banner (amend the "not built, or built differently" list, or add a
   dated note).
2. Add a `CHANGELOG.md` entry under `## Unreleased` in the matching
   category (Fixes, Features, Security, Reliability, Changed, Docs & CI).
   Pure refactors with no behavior change get no entry. A release section
   lists only changes between the previous and the new version.
3. Update this file if the change affects a command, constraint or
   convention described here.

### Code organization

One file, one responsibility; one function, one clear job. About 400 lines
per file and 60 per function is a prompt to look, not a rule to split.
Splits land as behavior-preserving moves first, one file or closely related
group per PR, with the same tests green before and after (PRs #40 to #49
are the worked example).

### Dependencies

- Dependabot opens grouped weekly PRs (`.github/dependabot.yml`). Major
  bumps get an issue labelled `status: needs-design` instead of a direct
  merge. `@types/node` follows each service's Node major (web 22, gateway
  24); Ubuntu base-image moves are manual.
- Dependabot sometimes produces a `web/package-lock.json` that `npm ci`
  rejects ("Missing: ... from lock file"). Close the PR and regenerate the
  update locally.
- Run `npm audit fix` and `npm update` with npm 11 (`npx npm@11 ...`): npm
  10.9 crashes on this tree. Keep exact pins (`react`, `react-dom`,
  `eslint-config-next`) exact.
- Record traced exposure for new high/critical advisories in
  `docs/security-audit.md` §2.5.

### Writing style

No em dash (U+2014) or en dash (U+2013) in code, comments, docs, commit
messages or PR text. Use a comma, colon, parentheses or a period; write
ranges as "2026-2027" or "#40 to #49".

## Reference documentation

| File | What it covers | Read it before |
|---|---|---|
| `shared/protocol/README.md` | Wire protocol: every message type, field, error code, scope, framing rule | Touching any message type or handler |
| `docs/architecture/overview.md` | System design: service responsibilities, data flow, routing, internal API | Adding a service or moving validation/routing |
| `docs/architecture/gateway-transport.md` | Gateway transport contract: WebSocket side, TCP side, lifecycle | Touching gateway framing or connection handling |
| `docs/architecture/review-2026-12.md` | Architecture review, ranked findings, decision to fix the server I/O model incrementally (Trajectory 1) | Changing the event loop, outbound delivery, internal API call paths, or gateway connection handling |
| `docs/architecture/internal-api-executor-design.md` | Proposed design (#113): running handlers' internal API calls off the event loop, request ordering, error replies, migration order | Adding or changing an `InternalApiClient` call, or a handler that makes one |
| `docs/auth/discord-design.md` | Discord OAuth2, sessions, Postgres persistence, internal API | Touching auth, sessions, or `/internal/*` |
| `docs/guilds/design.md` | Guilds and channels | Touching guild/channel handlers or the write-through cache |
| `docs/guilds/social-presence-design.md` | Invites, join requests, roles, presence, message persistence | Touching those features or presence tracking |
| `docs/social/friends-dms-design.md` | Friends, blocking, DMs, profiles | Touching those features |
| `docs/settings/appearance-design.md` | Settings modal, theme system | Touching settings or theme tokens |
| `docs/design/brand-guidelines.md` | Brand, color tokens, typography, theme catalog | Touching colors, themes, typography or logos |
| `docs/known-issues.md` | Open issues, tradeoffs, backlog decisions | Touching presence tracking, IDENTIFY hydration, or adding web UI tests |
| `docs/security-audit.md` | Verified findings, dependency exposure traces, hardening items | Touching auth, `/internal/*`, cookies, rate limiting, or dependency versions |
| `docs/architecture-audit.md` | Repo structure audit (record) | Reorganizing docs or moving files |
| `docs/ci-audit.md` | CI workflow audit (record) | Changing `.github/workflows/` |
| `docs/release-process.md` | Decided design (#168), partly built (see its status banner): versioning rule, cadence, release script, version check, publish workflow, CHANGELOG heading format | Cutting a release, or changing a place that carries the version |
| `CHANGELOG.md` | Release history | Cutting a release |

Cutting a release touches `server/include/Version.hpp` (`server_version`), the
README badge, `web/package.json`, `gateway/package.json`, the CHANGELOG date
and the git tag, which have drifted apart in past releases.
