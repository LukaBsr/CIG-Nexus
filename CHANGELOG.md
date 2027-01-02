# Changelog

## Unreleased

**Fixes**
- A block or friendship that changes while a connection is still loading its account context after `IDENTIFY` is no longer undone when that load completes. Previously an `UNBLOCK_USER` or `REMOVE_FRIEND` in that window came back on that connection until it reconnected, and the stale friend entry let a `DM_SEND` through (#147)
- `BLOCK_USER` now ends the friendship in the C++ server's memory too, on every connection of both users, as it already did in Postgres. Previously, after `UNBLOCK_USER`, either user could still send a DM as a friend until they reconnected (#147)
- Joining, creating or leaving a guild now applies to all of the user's open tabs and devices, not only the one that sent the request. After `JOIN_GUILD`, `JOIN_VIA_INVITE` or `CREATE_GUILD`, the other connections were refused as non-members until they reconnected; they now become members at once and receive `GUILD_JOINED`. After `LEAVE_GUILD`, they still counted as members and kept receiving and sending the guild's channel messages; they are now removed from the guild and its channels and receive `MEMBER_LEFT`. No new message type (#145)
- The C++ server no longer exits when `accept()` fails for a transient reason. An aborted or interrupted connection attempt (`ECONNABORTED`, `EINTR`, `EPROTO`) is skipped silently; running out of file descriptors or kernel memory (`EMFILE`, `ENFILE`, `ENOBUFS`, `ENOMEM`) logs at most one line per second, keeps serving every existing connection, and accepts the waiting client once resources are free. Only an error that means the listening socket itself is broken still stops the server (#120)
- The C++ server no longer exits when a TCP client sends a zero or larger-than-1-MiB length prefix. Only that connection is closed (same cleanup as a disconnect) and every other user stays connected. Port 4242 is published in `docker-compose.yml`, so any direct TCP client could previously stop the server with four bytes (#117)
- The C++ server no longer drops the last messages of a client that sends and disconnects right away. Complete requests received before the end of the connection are processed, in order, before it closes; replies to them are best effort. If the client is already gone, requests are processed until 1 MiB of undeliverable messages has accumulated, and the rest is dropped with a log line (`shared/protocol/README.md`, Behavior Notes) (#135)
- `BROADCAST` (lobby chat and `PRESENCE_UPDATE`) now reaches identified connections only; previously a socket that never completed `IDENTIFY` still received them (#30)
- `GUILD_LIST` entries carry `is_member`, so a returning user's guild rail and Join buttons are correct after a page load (#31)
- `ProfileView` falls back to its existing "Profile unavailable" state when `fetchProfile()` rejects (a network failure, or a malformed response body); previously an unhandled rejection left the modal stuck on "Loading…" indefinitely
- Guild icon initials are a fixed light color (`#edeffb`) instead of the `text-ivory` theme token, and the background lightness is 30% instead of 32%, so the initials keep at least 4.5:1 contrast at every hue. Previously the worst hue fell to 4.2:1 (`docs/design/brand-guidelines.md` §2.5–2.6)
- The in-app logo (header, landing and login-error navs, and the Lobby home button in the server rail) no longer shows a baked dark navy tile. It uses the transparent `mark-dark.svg`, so the mark sits directly on the page or panel. The favicon and metadata still use `icon.svg`
- The web client no longer switches a tab to a guild that the tab did not ask to join. When a join request is approved, or when the user joins or creates a guild in another tab or on another device, the guild appears in the rail and the tab keeps the channel it was showing. Clicking Join still opens the guild (#145)

**Features**
- Unread counts on direct messages: each conversation in the Friends view shows how many messages you haven't read yet, and the Friends icon in the server rail shows the total ("99+" past 99). Opening a conversation clears its count, as does reading it in another tab or on another device. Counts survive a reload. Reading happens only while the conversation is on screen in a visible, focused window. Marking read runs quietly in the background: a failed attempt is retried once and never shows an error banner
- Every server `ERROR` sent in reply to a client request now carries `request_type`, the `type` of the request that failed, so a client can tell which request an error belongs to. Additive and backward compatible: `code`/`message` are unchanged, and the field is absent when there is no request to name (an unprompted `SESSION_CONTEXT_UNAVAILABLE`; unparseable frames still get no `ERROR` at all). Set centrally in the dispatcher, not per handler (`shared/protocol/README.md`'s ERROR section)
- DM unread counts, server-side (the web client side is the entry above): new `MARK_DM_READ`/`FETCH_UNREAD_COUNTS` message types and a `DM_READ` push to every one of a reader's own sessions (never the peer — not a read receipt). New `dm_read_state` table, capped at 100 unread per conversation. **Upgrade note:** the migration must be applied (`npm run db:migrate`) — it backfills existing conversations to "already read" so they don't all appear unread the moment this ships
- The first two light themes, Daylight and Cloud, selectable in Settings -> Appearance alongside the six dark ones (`web/app/globals.css`, `web/lib/appearance/themes.ts`; values from `docs/design/theme-catalog.css`). The picker now shows "Dark" and "Light" group headings for the first time. The default theme stays Abyss; `components/Mark.tsx`'s glow (PR #72) is now actually disabled on these two, its first visible effect. The remaining four light themes (Chalk, Latte, Dawn, Parchment) and system/auto mode are not part of this PR. Every existing drift, contrast and danger-tint test now covers both new themes with no change to the tests themselves
- The logo (the header, landing and login-error navs, and the Lobby home button in the server rail) now follows the active theme's colors instead of drawing a fixed blue-teal-violet image: an inline `<Mark>` component reads `brand`, `brand-2`, `muted` and `fg` through CSS variables (`components/Mark.tsx`). The favicon still uses the static `icon.svg`. A new `data-mode` attribute, next to `data-theme`, disables the mark's glow on a light theme; every shipped theme is dark, so there is no visible change from this yet
- Chat message bodies are now 16px with a 1.375 line height (22px), up from 14px, and text inputs (chat composer, name and friend-code fields, invite form, and the profile name, username and bio fields) are 16px, which also stops iOS Safari from zooming into them. Bio display, usernames, timestamps, labels, buttons and badges are unchanged
- Dark themes Onyx, Mocha, Amethyst and Espresso, selectable in Settings → Appearance (`web/app/globals.css`, `web/lib/appearance/themes.ts`; values from `docs/design/theme-catalog.json`). Each redeclares all eleven color tokens and sets `color-scheme: dark`. The picker groups themes by mode, with a Dark/Light heading once more than one mode exists. Light themes are not included. Drift and contrast tests check every registered theme against its CSS block and the §7.1 targets
- View-profile UI: clicking an avatar in the lobby/channel/DM message lists, the guild member roster, or the friends/DM-conversation lists opens a profile card (display name, status message, bio, accent-colored header) — the "view profile" action `docs/social/friends-dms-design.md` §4.3/§4.4 always implied but never had a UI for (`web/components/ProfileView.tsx`). Clicking your own avatar now opens the same card with an "Edit profile" button that jumps straight to Settings → Profile (previously excluded everywhere)
- `GET /api/users/:id/profile` always allows viewing your own profile, independent of the friends-or-shared-guild check below — a self-view exception (§4.6), not a relaxation: it only ever returns a caller's own already-editable data. This also fixes an inconsistency found while adding it: self-view was previously already possible by accident whenever the caller belonged to any guild (an unguarded side effect of the shared-guild check matching a user against themselves), and 404'd otherwise

**Security**
- `DM_SEND` is refused with `INTERNAL_ERROR` when the server cannot read the recipient's block list. Previously a blocked user could reach the person who blocked them whenever the internal API was slow or down, if that person was offline or had just connected and their block list was still loading. In the second case the server now reads the list live instead of treating it as empty (#142)
- `BLOCK_USER` and `UNBLOCK_USER` (10/minute, shared bucket) and `REMOVE_FRIEND` (10/minute) are now rate limited per user by the C++ server and answer `RATE_LIMITED` past the limit. Each one costs an internal API call, so repeating them without limit could slow every other user (#146)
- The C++ server now percent-encodes every value it places in the path of an internal API URL, and refuses an empty, `.` or `..` value without sending the request. Ids received from clients were inserted as is, so an id containing path characters could reach a different internal endpoint than the intended one, past the handler's permission check. A malformed id now gets the usual not-found error. **Upgrade note:** update the server promptly
- Gateway no longer crashes on an empty or larger-than-1-MiB WebSocket message, or on an invalid length prefix from the server: the offending connection is closed (`1007`, `1009`, `1011`) and every other connection keeps working. `ws` `maxPayload` now matches the 1 MiB frame cap (#111)
- Updated `web/` dependencies within their existing ranges (`next` 16.5.3, `vite` 8.4.4, `zod` 4.6.7, `cross-spawn` 7.1.2, `protobufjs` 7.6.6 and other transitive packages), clearing every open advisory except the already-accepted `drizzle-kit` -> `esbuild` chain. The `next` critical advisories (Image Optimization RCE with SVG, Server Actions DoS) were traced as unreachable in this app (`docs/security-audit.md` §2.5)
- `GET /api/users/:id/profile` now requires the caller to be friends with, or share a guild with, the target (mirroring `canSendDm`'s permission shape), in addition to the existing block check — previously any authenticated user could view any other account's `bio`/`status_message`/`accent_color` with no relationship required. Nonexistent target, blocked (either direction, not just target-blocked-caller as before), and no-relationship all return an identical 404. Also newly rate limited (60/minute per caller, fail-open)
- The C++ JWT verifier now checks the `iss` claim against a new required server setting, `AUTH_JWT_EXPECTED_ISSUER` (`cig-nexus-web` in `.env.example`); a missing or different issuer is rejected with `INVALID_SESSION`. **Upgrade note:** add the new line from `.env.example` to your `.env` — the server refuses to start without it, and `docker-compose.yml` now makes `docker compose up`/`build`/`config` fail with a clear message if it is unset. Tokens already issued by the web signer carry `iss: "cig-nexus-web"` and keep working
- `JwtVerifier` now rejects a token whose `exp` is not a non-negative integer as malformed (`INVALID_SESSION`); a negative `exp` previously wrapped to a huge unsigned value and never expired. The web signer never emits one, so no real token is affected
- In-memory, per-user rate limiting in the C++ protocol layer (`util::RateLimiter`): `CREATE_INVITE` (20/hour), `JOIN_VIA_INVITE` (10/minute), `REQUEST_JOIN` (5/minute), `SEND_FRIEND_REQUEST`/`ADD_FRIEND_BY_CODE` (10/minute, shared bucket), `REGENERATE_FRIEND_CODE` (3/hour), `CREATE_GUILD` (10/hour), `CHAT_MESSAGE`/`CHANNEL_MESSAGE`/`DM_SEND` (20/10 seconds each) — new `RATE_LIMITED` error code, documented in `shared/protocol/README.md`'s new Rate Limits section
- Rate limiting on `PATCH /api/user/profile`, `PATCH /api/user/appearance`, and `POST`/`DELETE /api/user/profile/avatar` (shared bucket), per-user, fail-open on a Redis error (logged, not silent) unlike the OAuth routes' existing fail-closed limiter
- Updated Next.js to 16.3.8 and refreshed `web/package-lock.json` with in-range updates (sharp 0.35.5, postcss 8.5.23 and other transitive packages), clearing the open Dependabot advisories except esbuild's, which comes in through drizzle-kit and has no non-breaking fix
- Client-supplied text in the C++ server's log lines is now limited to 128 bytes and has its control characters and invalid UTF-8 escaped. An unknown message `type`, or a payload that is not valid JSON, used to be logged as sent: a client could write up to 1 MiB per request into the log, forge log lines, or send escape sequences to a terminal showing it. No protocol change (#136)

**Reliability**
- The C++ server now stops within Docker's grace period in normal conditions, even when the web service is failing. A connection still loading its account context after `IDENTIFY` used to hold up the stop for up to about a minute of retries, and Docker killed the server after 10 s, before it had closed its connections. The load now gives up at shutdown after the attempt in progress, and `docker-compose.yml` gives the server a `stop_grace_period` of 20 s. Messages already delivered are still all saved first, so a stop can take longer if the web service hangs (up to about 16.5 s per queued message) (#144)
- The C++ server no longer loses or corrupts messages when a client's socket is full. A write that did not fit used to be dropped, sometimes after its length prefix, which misaligned everything sent to that client afterwards. Messages are now queued per connection and sent as the socket allows. A client that leaves more than 4 MiB unread, or takes nothing for 30 seconds while data is waiting, is disconnected like any other lost connection, with one server log line (#112)
- The C++ server reacts to network activity immediately (`epoll`) instead of polling every connection every 100 ms: no more added delay of up to 100 ms per message, no work for idle connections, and a wave of reconnecting clients is accepted at once instead of ten per second. When it runs out of file descriptors, it retries `accept()` about ten times a second instead of spinning (#112)
- A client that sends requests faster than it reads the replies is slowed down instead of disconnected. The C++ server stops reading from a connection with 1 MiB of unsent data and resumes at 256 KiB; requests already received are kept and answered in order. The 4 MiB and 30-second limits above still apply, and now catch only a client that stops reading altogether or falls behind on messages it did not ask for (#112)
- The C++ server never sends a frame over the protocol's 1 MiB limit, which made the gateway drop the client. The request gets an `INTERNAL_ERROR` instead and the connection stays open (#112)
- The gateway holds a bounded amount of data per connection instead of buffering without limit. When a browser reads slowly (256 KiB waiting), the gateway stops reading that connection from the C++ server until 64 KiB or less is left, so the server's own slow-client limits now apply to browsers too. When the server is slow to read, the gateway stops reading that browser's WebSocket. No message is lost or reordered. A browser that takes no data for a whole heartbeat interval (30 s) is disconnected, even if it still answers pings (#121)
- Gateway WebSocket heartbeat: a ping every 30 s, and connections that miss a pong are terminated along with their TCP side, so half-open connections no longer keep server sessions and presence counts alive (#111)
- `docker-compose.yml`: every service restarts `unless-stopped` (#111)
- `IDENTIFY` now hydrates blocks/friends/profile from one combined internal-API call (`fetchSessionContext`, new `GET /internal/users/:id/session-context` route) instead of three sequential ones — halves the worst-case stall other connections could see behind a slow web service during IDENTIFY (three 5s-timeout calls -> one)
- `IDENTIFY`'s blocks/friends/profile load is now fully asynchronous (`session::SessionHydrationWorker`, bounded retry summing to ~60s) instead of blocking the single-threaded server's handling of every other connection while it runs; `IDENTIFIED` is sent immediately, guild membership hydrates in-memory as before, and `DM_SEND`/the connection's own `PRESENCE_UPDATE` wait for the load to finish (new `SESSION_HYDRATING` retryable error code, new `SESSION_CONTEXT_UNAVAILABLE` + disconnect if the retry budget is exhausted — see `shared/protocol/README.md`'s new Asynchronous IDENTIFY Hydration section). Also fixes a related presence-corruption bug found while building this: a second tab whose hydration never completes could, on disconnect, wrongly decrement a different, already-online tab's real presence count
- The C++ server sets `TCP_NODELAY` on every accepted connection, so a small message no longer waits for the client to acknowledge the previous one. On a connection that also sends requests this removes a delay of about 37 ms, measured over loopback (#133)
- The gateway sets `TCP_NODELAY` on its connections to the C++ server too, so a small message from a browser no longer waits for the server to acknowledge the previous one. When the server delays that acknowledgement, this removes a delay of about 44 ms, measured over loopback (#133)

**Changed**
- `web/` minor and patch dependency updates: React and React DOM 19.3.1, `eslint-config-next` 16.5.3 (now matching `next`), Tailwind CSS 4.3, `drizzle-orm` 0.45.4, `jose` 6.3.1, `pg` 8.23.1, testcontainers 12.2.3. Exact pins on `react`, `react-dom` and `eslint-config-next` are kept
- Color tokens renamed with no visual change: `teal` -> `brand`, `violet` -> `brand-2`, `ink` -> `page`, `ivory` -> `fg`, in `web/app/globals.css` and every utility class that used them (`text-`, `bg-`, `border-`, `accent-`). Custom properties follow the same mapping (`--color-brand`, etc.). Theme ids and the Abyss/Ember palettes are unchanged
- Design tokens v0.2 (`web/app/globals.css`): new `raised`, `muted`, `warning`, `danger` and `online` tokens. Status colors that were literal `red-400`/`green-400` utilities (presence dot, connection indicator, error text) now use `danger` and `online`, with the same computed colors.
- Visible changes, intentional: Abyss `brand-2` (usernames, emphasis) is lighter, `#8b5cf6` -> `#a079f8`, for 4.5:1 contrast on panels; Ember has its own `danger` color (`#ff4d79`), distinct from its coral brand; the page declares `color-scheme: dark`, so native scrollbars, form controls and autofill follow the dark base.
- A token test (`web/lib/appearance/tokens.test.ts`) reads `globals.css` and checks that the eleven tokens are declared and that text and accent colors meet contrast minimums in Abyss and Ember.
- Informational secondary text (section labels, metadata, helper and empty-state text) now uses the solid `muted` token (`text-muted`) instead of the low-opacity `text-fg/40`, `/50`, `/60` and `/70` tiers. Section labels and metadata are visibly lighter in Abyss and Ember; this is intentional, to meet AA contrast (`docs/design/brand-guidelines.md` §2.6). Icons that were `text-fg/40` now use `text-fg/50`
- The 11 remaining icon uses of `text-fg/50` and `text-fg/70` (the avatar-fallback initials, the header/popover/inbox icon buttons, and the two modal close `×` glyphs) now use `text-muted` too (`docs/design/brand-guidelines.md` §5.4, PR L2) — `/50` and `/70` fail the 3:1 icon minimum on most light catalog themes, and `text-muted` is AA by construction on every theme. Icons are slightly brighter in every shipped dark theme; Onyx's jump is the largest, Espresso's the smallest. A new guard test (`web/lib/appearance/fgOpacityGuard.test.ts`) scans `web/app`, `web/components`, `web/lib` and `web/hooks` and fails on any `text-fg` opacity tier (`/40` through `/70`, any variant prefix, or an arbitrary value) outside an explicit, empty-by-default allowlist
- The 5 raw `red-300` uses (the connection error banner and its dismiss button, and the two guild/friend join-request "Reject" buttons) now use `text-fg` instead, per the design decision that on a danger-tinted background the signal comes from the tint and a ring, not the text color — `text-danger` itself fails 4.5:1 on several light catalog themes at these tints (`docs/design/brand-guidelines.md` §5.4, PR L3). The banner's border is `border-danger/40` (was `border-slate/20`); the dismiss button is underlined instead of a second text-opacity tier; the two Reject buttons gain `ring-1 ring-inset ring-danger/40`. A new test (`web/lib/appearance/dangerTintContrast.test.ts`) finds every `bg-danger/N` tint in use and checks `fg` stays at least 4.5:1 on it in every theme, so a future tint is checked automatically
- Two avatar-sizing fixes: in the message list, the avatar (was 28px) now matches the author/timestamp + body text block it sits beside (40px for one line), and no longer carries a small top-margin nudge that offset it from the text block's own top. In the member list, the avatar is 32px (was 20px) and the rank badge is `text-xs` (12px, was the 10px below the charter's own floor); the name stays `text-sm` (it's a label, not reading text) and the sidebar width is unchanged
- The C++ server now announces its version as `0.7.0` in `WELCOME`'s `server_version` (was `0.7`). The format is now always `MAJOR.MINOR.PATCH` (`shared/protocol/README.md`) (#168)

**Docs & CI**
- CI now runs the C++ server test suite under ThreadSanitizer on every change under `server/`, in a separate `thread-sanitizer` job of `server-ci.yml` that fails on any data race warning (#143)
- Community health files: `CONTRIBUTING.md`, `SECURITY.md` (private reporting through GitHub, current minor version supported), `CODE_OF_CONDUCT.md` (Contributor Covenant 2.1), issue forms for bugs, features and chores that set the matching `type:` label, and a pull request template (#115)
- Protocol spec (`shared/protocol/README.md`): documents request order on one connection, ahead of the change that moves internal API calls off the event loop, and extends `INTERNAL_ERROR` to an internal API that failed, timed out or is overloaded. No new message type or error code (#113)
- Protocol spec (`shared/protocol/README.md`): documents two server behaviors ahead of the event-loop change that implements them. The server may close a connection that does not drain its outbound data (slow consumer), and it never emits a frame over 1 MiB, answering with `INTERNAL_ERROR` instead. No new message type or error code (#112)
- `CLAUDE.md` refreshed: layout trees and architecture summaries replaced by pointers to `docs/`, gateway test command added, and new working-convention sections (issues and labels, no AI attribution, dependency-update procedure, writing style)
- Architecture review (`docs/architecture/review-2026-12.md`): comparison with common chat architectures and design patterns, ranked findings (blocking internal API calls on the event loop, unbuffered non-blocking writes, busy-polling loop, gateway robustness), and the decision to fix the I/O model incrementally
- Dependabot version updates (`.github/dependabot.yml`): weekly grouped minor/patch PRs for `web/` and `gateway/` npm dependencies, the three Dockerfiles' base images (major bumps ignored, done by hand) and GitHub Actions; security-update PRs grouped the same way
- Dependabot no longer proposes `@types/node` majors (they follow each service's Node runtime) or Ubuntu base-image moves (non-LTS tags look like minor bumps)
- Dependabot no longer proposes TypeScript majors either; they are planned through an issue (#107)
- Brand and design system charter v0.4 (`docs/design/brand-guidelines.md`): describes `main` after PR #70 — the transparent logo mark and 16px chat/input text are now as-built — corrects the author-name size in a chat message to 12px (not 14px, as earlier drafts said), and adds a light-theme readiness plan (§5.4)
- Documented the OpenSSL/libcurl build prerequisites for non-Docker server builds (#28)
- `docs/security-audit.md` §2.5 re-traced against real `npm audit` output; new weekly Dependency Advisory Watch workflow that files an issue only when a high/critical advisory ID appears or disappears (#29)
- Consistency sweep: stale READMEs, status banners, and audit notes updated to match the code; `CLAUDE.md` is now tracked in git
- Fixed a `.gitignore` regression from the `.vscode/` ignore change that had also silently un-ignored `data/` (uploaded avatars)
- Added opt-in stderr logging (`CIG_NEXUS_DEBUG_PRESENCE=1`) around presence increments/decrements and `IDENTIFY` for diagnosing the open presence-count-leak known issue; off by default
- Gateway: Node 18 (end-of-life) -> Node 24 in the Dockerfile and CI; added its first test suite (frame codec unit tests, WebSocket<->TCP bridge integration tests, `npm ci --omit=dev` in the runtime image)
- `server-ci.yml`'s formatting check now pins `clang-format==18.1.8` via a pip-installed venv instead of apt's version, so it no longer drifts with the runner image; the same pinned-venv recipe is documented in `CLAUDE.md` and `server/README.md` for local use (#40)
- Documented first-run secrets setup: generating the RSA keypair and its required file modes (`private.pem` 600, `public.pem` 644) before the first `docker compose up`, and how to recover if Docker already created root-owned directories in their place; fixed `CLAUDE.md`'s server test binary path (#50)
- Brand and design system charter v0.2 (`docs/design/brand-guidelines.md`): logo family, color tokens, typography, and a 13-theme catalog (`docs/design/theme-catalog.css` and `.json`); light and dark logo variants (`mark-dark`, `mark-light`, `icon-light`, `lockup-dark`, `lockup-light`) added to `web/public/branding/`. Documentation only — no theme is applied by this change
- Brand charter updated to v0.2.1 to describe `main` after #61–#63: final token names are `page`, `fg`, `brand` and `brand-2` (replacing `ink`, `ivory`, `teal` and `violet`); the guild icon fix (#61) is recorded as shipped; the theme catalog CSS and JSON use the final token names. New findings: no theme declares `color-scheme` yet, and a rule is added against conflicting same-property utilities in one `className` (the cascade-order issue found while renaming). A drift-guard test that keeps the catalog and `globals.css` in step is a follow-up. (`docs/design/brand-guidelines.md`, `docs/design/theme-catalog.css`, `docs/design/theme-catalog.json`)
- Brand charter updated to v0.3 to describe `main` after #65. It corrects the status-color values, which Tailwind v4 defines in OKLCH (`danger` and `online`, not the v3 hex in earlier drafts), and adds four themes to the catalog (Tar, Chocolate, Espresso, Amethyst), 17 in total. (`docs/design/brand-guidelines.md`, `docs/design/theme-catalog.css`, `docs/design/theme-catalog.json`)


## v0.7.0 — 2026-08-16

**Guilds**
- Guild invites: creation (optional `max_uses`/`expires_in_seconds`), redemption (race-safe against concurrent `max_uses`-limited use), listing, and revocation
- Guild visibility (`open`/`application`/`private`) and the join-request flow `application` guilds require (`REQUEST_JOIN`, `LIST_JOIN_REQUESTS`, `APPROVE_JOIN_REQUEST`/`REJECT_JOIN_REQUEST`)
- Rank-based guild roles (`role_rank`, replacing the old binary owner/member column) with three tiers — Crew, Officer, Captain — and per-guild theme-resolved display labels; member roster exposed via `LIST_MEMBERS`
- Dispatcher widened to return `std::vector<Message>`, so a single handler action (e.g. approving a join request) can notify two different recipients with two different payloads
- Density/polish pass on the guild view UI, wiring up presence, roster, and join-requests end to end
- Navigation reworked from horizontal tabs into a persistent Discord-style guild rail (Lobby, one icon per joined guild, Friends), with guild browse/join/create behind a `+` popover

**Presence**
- Online/offline presence tracking, derived from per-`user_id` connection counts (0→1/1→0 transitions), broadcast lobby-wide as `PRESENCE_UPDATE`
- `SO_KEEPALIVE` enabled on accepted sockets as a first-pass mitigation for half-open connections
- A repeated-reconnect regression test; a connection-count leak was also found and is tracked, not yet reliably reproducible (`docs/known-issues.md`)

**Message persistence**
- Chat and channel messages are now durable in Postgres instead of broadcast-and-forget; `FETCH_HISTORY` retrieves paginated history (keyset, not offset-based)
- `message_id` stays C++-assigned (not a Postgres sequence) but is now seeded at server startup from the durable high-water mark, so ids stay stable across restarts

**Friends, blocking, DMs, profiles**
- Friend requests (direct or by shareable code), accept/reject/cancel/remove, and a friends list
- Blocking, which silently drops any existing friendship or pending request between the pair
- 1:1 direct messages with history retrieval
- Customizable profiles: `display_name` and `avatar_url` (custom avatar upload, magic-byte validated, 2 MiB cap) are wired into every roster/message/list response that already resolved `username`; `bio`, `status_message` and `accent_color` are stored and editable but not yet displayed anywhere
- Friends, blocking, and direct-message UI in the web client

**Settings & appearance**
- Settings modal with a Profile section (display name, avatar) and a Blocked Users section
- Appearance section with two themes (`abyss` default, `ember`), a `data-theme` token system, and account-synced preference (`PATCH /api/user/appearance`, pulled on OAuth login)

**Fixes**
- `Session.guild_ids` now hydrates from durable membership at `IDENTIFY` instead of starting empty — required for `private` guild filtering to work, and incidentally improves reconnect UX for members of `open`/`application` guilds too
- Channel creation and invite creation gated on officer rank, not raw ownership
- Two missing Drizzle migration journal entries restored
- Connected-status indicator dot now stays green across both themes

**Docs**
- `docs/` design records reorganized into topic subfolders (`guilds/`, `social/`, `settings/`)
- New design docs: guild invites/roster/presence/message-persistence, friends/blocking/DMs/profiles, settings/appearance

## v0.6.0 — 2026-07-31

**Auth**
- Discord OAuth2 login (PKCE), with RS256 session JWTs decoupled from the httpOnly refresh cookie
- Postgres + Drizzle persistence for the guild/channel catalog (`users`, `sessions`, `guilds`, `guild_memberships`, `channels`), replacing the C++ server's in-memory-only state

**Protocol**
- `IDENTIFY` now authenticates via a signed `session_token` instead of a client-chosen username
- Per-channel `CHANNEL_MESSAGE` scope added alongside the existing global `CHAT_MESSAGE` lobby broadcast

**Security**
- `/internal/*` isolated onto a second, unpublished port via a custom split-port server — verified against the real built Docker image, not just config
- JWT algorithm pinning (RS256 hardcoded; the token's own `alg` header is never trusted for dispatch)
- Redis-backed rate limiting on the OAuth routes (atomic sliding-window Lua script)
- Fixed an `X-Forwarded-For` rate-limit bypass — the real TCP socket peer address is now the sole source of truth
- Closed the revocation-cache restart gap (a revoked session could briefly become valid again after a server restart)
- Startup now refuses to read a `*_PRIVATE_KEY_PATH` file that's group- or world-readable

**Infra/CI**
- Added `gateway-ci.yml` (the gateway previously had no CI at all)
- `web-ci.yml` now actually runs its test suite (testcontainers-backed, Postgres/Redis included, no `services:` block needed)
- `clang-format --dry-run --Werror` enforced across `server/` (24 pre-existing drifted files reformatted first, verified behavior-unchanged via before/after `ctest`)

**Frontend**
- Full rebuild: `lib/gateway.ts` authenticates via `session_token` instead of the pre-auth `{ username }` shape
- Reusable component extraction (`MessageList`, `Button`/`TextInput`, `TabGroup`, a `useGatewayConnection` hook) and Tailwind-only styling
- New visual identity: crystal-mark logo, ink/teal/violet palette, monospace/sans type pairing
- Public landing page with a Discord login CTA, and a real `/login-error` page

**Docs**
- `docs/` reorganized into `architecture/`, `auth/`, `guilds/` subfolders
- Architecture, CI, and security audits documented (`docs/architecture-audit.md`, `docs/ci-audit.md`, `docs/security-audit.md`)

## v0.5.0 — 2026-07-14

- Guilds and channels: server-side data model and protocol handlers (#11), web client UI (#12)
- Protocol gaps closed, server error handling hardened (#9)
- Bug fixes: atomic message-id counter, dead code removal, chat message rendering (#10)
- Server test suite made optional via `BUILD_TESTS`, so a plain build no longer compiles Catch2 (#15)
- Version bumped across `HelloHandler.cpp` and the README badge (#13) — `web/package.json` and `gateway/package.json` jumped straight from `0.1.0` to `0.5.0` in this same commit, having never individually tracked `0.2.0`/`0.3.0`/`0.4.0`

## v0.4.0 — 2026-03-13

- Session identity system and the `IDENTIFY` handshake added (#8)
- The git tag lands on this commit, but `HelloHandler.cpp`'s `server_version` string was not actually bumped to `"0.4"` until much later, alongside the v0.5.0 work (see above) — for four months, the running server's own `WELCOME.server_version` still read `"0.3"`

## v0.3.0 — 2026-03-05 (no git tag; boundary inferred)

No tag exists for this version. The boundary below is inferred from
`HelloHandler.cpp`'s `server_version` string changing from `"0.1"` to
`"0.3"` in #6, whose PR title explicitly reads "(v0.3)".

- Chat broadcast system, the change that bumped the version string (#6)
- Initial Next.js web client with gateway connectivity (#5) — merged just before #6
- Docker Compose stack, initial Dockerfiles, and architecture docs (#7) — merged just after #6; the README's version badge is introduced here for the first time, already reading `v0.3`

## v0.2.0 — 2026-02-25

- Gateway: WebSocket ↔ TCP bridge (#3)
- Minimal message pipeline, the `HELLO` → `WELCOME` handshake (#4)

## v0.1.0 — 2026-02-09

- TCP framed protocol v0.1 defined (#1)
- Initial C++ server implementation (#2)
