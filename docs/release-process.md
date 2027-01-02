# Release Process: Versioning, Release Script and Version Check

**Status: proposed and decided 2027-01-02, partly built.** Design note for
[#168](https://github.com/LukaBsr/CIG-Nexus/issues/168). The owner's decisions
are in §8. Of the PRs of §7.1:

- **PR 1, built 2027-01-02:** the server version is one constant,
  `kServerVersion` in `server/include/Version.hpp`, at `0.7.0`, and the spec
  gives the format of `server_version`. Rows 1 and 2 of the table in §1.1, and
  its remark on the `WELCOME` example, describe the state before it.
- **PRs 2 to 4:** not built.

Cutting a release is manual today, and the places that carry the version have
drifted apart in most past releases. This note defines when a release is cut
and how it is numbered, and the tools for it, in two steps:

- **Step 1, before v0.8.0:** one script that reads and writes every version, a
  CI check that fails when versions diverge, and a workflow, started by hand,
  that creates the tag and the GitHub release. The release pull request is
  prepared locally with the script.
- **Step 2, only if the need is confirmed:** automating the release pull
  request and the start of the publication (§5.5).

The CHANGELOG stays hand-written: no tool generates it from commits. All
`file:line` citations are against `main` at `16651cc`.

---

## 1. Current state

### 1.1 Every place that carries the version

#168 counts six places. There are ten, because both lockfiles, a test and a
package description carry it too.

| # | Place | Value today | Format |
|---|---|---|---|
| 1 | `server/src/protocol/handlers/HelloHandler.cpp:64` (`make_welcome("0.7")`, sent as `server_version`) | `0.7` | `X.Y` |
| 2 | `server/tests/protocol/HelloHandler.test.cpp:26` (asserts the same string) | `0.7` | `X.Y` |
| 3 | `README.md:12` (status badge URL) | `v0.7` | `vX.Y` |
| 4 | `web/package.json:3` | `0.7.0` | `X.Y.Z` |
| 5 | `web/package-lock.json:3` and `:9` | `0.7.0` | `X.Y.Z`, twice |
| 6 | `gateway/package.json:3` | `0.7.0` | `X.Y.Z` |
| 7 | `gateway/package.json:5` (`description`) | `v0.7` | `vX.Y` |
| 8 | `gateway/package-lock.json:3` and `:9` | `0.7.0` | `X.Y.Z`, twice |
| 9 | `CHANGELOG.md:93` (newest release heading, with its date) | `v0.7.0` | `vX.Y.Z` |
| 10 | Git tag, and the GitHub release named `CIG Nexus v0.7.0` | `v0.7.0` at `de491df` | `vX.Y.Z` |

These look like the version but are not carriers, and the release does not
touch them:

- The protocol version `"0.1"` in `HELLO` (`HelloHandler.cpp:47`,
  `web/lib/gateway.ts:50`). It versions the wire protocol, separately.
- The `WELCOME` example in `shared/protocol/README.md:86`. It still says
  `"0.5"`: it was updated for v0.5.0 and never since.
- The placeholder in `.github/ISSUE_TEMPLATE/bug.yml:53`, and "implemented
  (v0.7.0)" in design docs, which are historical.

Nothing in `web/`, `gateway/` or `desktop/` reads `server_version`; the web
client only declares its type (`web/lib/types.ts:11`).

### 1.2 How past releases were cut

| Release | Version bump | What was tagged |
|---|---|---|
| v0.5.0 (2026-07-14) | Its own PR, #13 (`ae3a7b6`) | The merge of #15 (`c11ea00`), two PRs after the bump |
| v0.6.0 (2026-07-31) | Its own PR, #21 (`f660986`), which also created `CHANGELOG.md` | The merge of #21 (`5dc857f`), two minutes later |
| v0.7.0 (2026-08-16) | Inside a feature PR, #26 (`662c439`), with a docs audit | The merge of #26 (`de491df`), three minutes later |

All tags are lightweight, and all but the missing v0.3.0 have a GitHub release
created by hand. The releases above were 17 and 16 days apart. Since v0.7.0,
139 days have passed, 98 commits have landed on `main` (first parent) and
`## Unreleased` has grown to 75 entries (72 when #168 was opened).

### 1.3 Where they drifted

| Release | Drift |
|---|---|
| v0.2.0 | The server still announced `0.1`. |
| v0.3.0 | Never tagged. |
| v0.4.0 | The badge said v0.4, the server `0.3` (until `05766e1`, four months later), `web/` and `gateway/` `0.1.0`. |
| v0.5.0 | None in the code. No CHANGELOG existed yet; its section was written for v0.6.0. |
| v0.6.0 | The heading had no date until `f18ead3` (2026-09-27). |
| v0.7.0 | Both lockfiles still said `0.6.0`. They were corrected by accident, when npm rewrote them for other changes (`aeb010c` on 2026-09-27 for `gateway/`, `11c1b2a` on 2026-10-16 for `web/`). The heading had no date until `f18ead3`, which also changed the section after the release: the GitHub release no longer matches it. |

Three lessons:

1. Places edited by hand get forgotten, and CI does not notice: every workflow
   was green on the v0.7.0 PR with both lockfiles wrong.
2. The mistakes that were fixed were found weeks or months later.
3. Release notes copied by hand differ: v0.7.0's start with a duplicate
   `## v0.7.0` heading, v0.6.0's do not.

---

## 2. Versioning and cadence

### 2.1 What bumps what

[SemVer](https://semver.org/) allows anything to change before 1.0. This
project uses a stricter rule, from the point of view of someone running their
own instance:

> A **patch** (0.8.0 to 0.8.1) can be taken, and rolled back, by rebuilding the
> images. Nothing else to do, nothing new to learn. Anything more is a
> **minor** (0.8.x to 0.9.0).

| Minor | Patch |
|---|---|
| Any entry under **Features** | Bug fixes and security fixes |
| A message type, field, error code or limit added, changed or removed in `shared/protocol/README.md` | Behavior corrected to match the spec as written |
| A database migration (a rollback does not undo it) | Dependency updates within their existing ranges |
| A new or renamed environment variable, port, volume or key file | Documentation, CI, tests |
| A new major of a runtime or framework (Node, Next.js, Postgres, Ubuntu) | Refactors and performance work with no visible change |

- A security fix follows the same table. Requiring `AUTH_JWT_EXPECTED_ISSUER`
  was a security fix and would have been a minor: the server does not start
  without the new variable.
- All three services share one version and are released together, even when
  only one changed.
- Versions go up by one step: the next patch or the next minor. None is
  skipped or reused.
- 1.0.0 is out of scope. It needs its own decision on what is promised stable.

Every place carries the full `X.Y.Z` from v0.8.0 on. With `X.Y`, a server with
the security fix of 0.8.1 would announce the same `0.8` as one without it.

### 2.2 Cadence

- **Minor**: every two weeks, or earlier when a coherent set is done (for
  example one domain of #113). If `## Unreleased` is empty, there is no
  release.
- **Security fix**: a release right away (§2.3).
- **One milestone per version** is recommended, named exactly like the tag
  (`v0.8.0`), with the planned date as its due date. It is a planning aid and a
  reminder. It never blocks a release: what is not ready moves to the next one.

### 2.3 Security fixes when `main` has unreleased features

#168 asks for a patch release right away. With a two-week cadence, `main` will
usually hold unreleased features when a security fix lands, and by §2.1 a
release with features is not a patch.

**`main` is released right away, numbered by its content.** The fix may
therefore ship as 0.9.0, with features the operator did not ask for. In return
there is one line of history and one process, and it matches `SECURITY.md`:
fixes land on `main` and are not backported. Rejected:

- **Cherry-pick the fix on a branch from the last tag.** The patch would contain
  only the fix, but the fix is tested on two code lines and the CHANGELOG must
  be merged back.
- **Call it 0.8.1 whatever `main` holds.** A patch could then carry a migration,
  and the number would stop meaning anything.

### 2.4 Ready to release

| Condition | Checked by |
|---|---|
| The number fits the content: no patch with a **Features** category | `release.mjs prepare`, blocking |
| CHANGELOG reviewed: entries complete, in the right category, readable by a user, upgrade notes present | The owner, by merging the release PR |
| All places carry the same version | Version Check, then the publish workflow, blocking |
| CI is green on the commit to tag (rule below) | The publish workflow, blocking |
| The previous version was tagged | The publish workflow, blocking |

**"CI is green" needs a rule**, because Server CI, Gateway CI and Web CI are
filtered by path: a commit on `main` usually runs only one of them. For each of
them and for Version Check, take the latest run on `main` (`push` or started by
hand) whose commit is the commit to tag or an ancestor of it. That run must have
succeeded. A run in progress, or no run found (GitHub deletes old ones), counts
as not green; the message names the workflow to wait for or to start by hand.

A release PR touches `server/`, `gateway/` and `web/`, so it runs everything,
on the PR and again on its merge commit.

---

## 3. CHANGELOG format

### 3.1 Heading

Current release headings separate version and date with an em dash, which
`CLAUDE.md` now forbids. The new format:

```text
## Unreleased

## v0.8.0 (2027-01-15)
```

The pattern is `^## v(\d+\.\d+\.\d+) \((\d{4}-\d{2}-\d{2})\)$`. It is plain
ASCII, still sorts and greps well, and cannot be confused with a range. The
date is the day the release PR is prepared, in the `Europe/Paris` time zone,
which Dependabot's schedule also uses. In UTC, v0.6.0 would be dated a day
earlier than its heading (published at 23:52 UTC on July 30).

### 3.2 Old headings: rewritten now, not with #124

The seven old headings (lines 93 to 194) are rewritten in PR 2 of §7, the
headings only. Otherwise the script would need a second pattern containing the
forbidden character, and #124 would have to come back and change the parser.
No link in the repository points to these anchors. v0.3.0's remark "no git
tag; boundary inferred" leaves the heading, as the paragraph below it says the
same. The text of the old sections stays with #124.

### 3.3 Sections are frozen once tagged

Git can put an entry in the wrong section without a conflict. A PR branched
before the release adds its line next to an existing entry. After the release,
that neighbor sits under `## v0.8.0`, so the merge puts the new line there too:
the changelog then claims that v0.8.0 contains a change it does not. A
simulation of this case for this note merged cleanly, with the wrong result.

The version check catches it (§4.4): the number of entries of a tagged section
must equal the number in that section at the tag. Rewording stays possible,
which #124 needs. The author moves the entry to `## Unreleased`.

---

## 4. The script

### 4.1 Language and place

`.github/scripts/release.mjs`, with tests in
`.github/scripts/release.test.mjs`. Node, no dependencies, next to
`check-advisory-drift.mjs`. Most of the files are JSON, Node is already needed
for two services, and `node --test` needs no setup. Bash with `sed` was
rejected: no tests, and silent when a pattern stops matching.

The script only reads and writes files. It never calls git, the network or
`gh`. This makes it safe to run locally and easy to test.

### 4.2 Interface

```text
node .github/scripts/release.mjs prepare <X.Y.Z> [--date YYYY-MM-DD] [--dry-run] [--root DIR]
node .github/scripts/release.mjs check [--expect X.Y.Z] [--released FILE] [--root DIR]
node .github/scripts/release.mjs notes <X.Y.Z> [--root DIR]
```

| Command | Does |
|---|---|
| `prepare` | Writes the version to every file, turns the content of `## Unreleased` into a dated section, leaves an empty `## Unreleased` above it. `--date` defaults to today in `Europe/Paris`. `--dry-run` prints the changes and writes nothing. |
| `check` | Verifies that all places agree (§4.4). `--released` takes the CHANGELOG of the newest tag, for §3.3. |
| `notes` | Prints the body of one section, without its heading, for the GitHub release. |

`--root` is the repository to work on (default: the current directory). Tests
use it with fixtures, and the publish workflow uses it to run the current
script on the release commit. Exit codes: `0` success, `1` a check failed or
the release is refused, `2` wrong usage. Errors name the file, the value found
and the value expected, all at once rather than one per run.

### 4.3 Behavior of `prepare`

- **All or nothing.** Every new content is computed and checked in memory
  before the first write. A pattern that matches zero or several times is an
  error, never a skipped file.
- **Minimal edits.** Only the version strings change, with a text replacement
  checked against the parsed JSON. Reserializing would lose the tabs of
  `gateway/package.json`. In lockfiles, only the two fields of the root package
  change.
- **Refuses** a version that is not the next patch or minor, a patch when
  `## Unreleased` has a **Features** category, and an empty `## Unreleased`.
- **Warns**, without refusing, about entries with an **Upgrade note** in a
  patch. The text cannot decide: one current entry has an upgrade note that
  only says to update promptly.
- **Idempotent.** A second run with the same version and date changes nothing
  and exits `0`. With another date, only the date changes. If the section
  exists and `## Unreleased` has entries again, it refuses: merging them is a
  human choice.

### 4.4 Fewer places, and what `check` verifies

Two preparatory changes (PRs 1 and 2 of §7) remove places instead of
automating them:

- The server version moves to one constant in
  `server/include/Version.hpp`, used by `HelloHandler.cpp` and its test. The
  script edits that one line. The spec says first that `server_version` is
  `MAJOR.MINOR.PATCH`, and that its example value is only an example.
- The gateway description loses its version.

`check` then verifies that:

1. `server/include/Version.hpp`, the README badge, both `package.json` files,
   both fields of both lockfiles and the newest CHANGELOG release have the same
   version. With `--expect`, it is that version, and `## Unreleased` is empty:
   whatever the tag contains belongs in its section.
2. `## Unreleased` exists once, above every release, and every release heading
   matches §3.1, in decreasing order of version.
3. With `--released`, no tagged section gained or lost entries (§3.3). Sections
   without the new heading at the tag are skipped, so this starts with v0.8.0.

---

## 5. Cutting a release

### 5.1 `version-check.yml` (Version Check)

| | |
|---|---|
| Triggers | `pull_request`, `push` to `main`, `workflow_dispatch`. No path filter: it takes seconds, and a filtered workflow cannot be a required check (a skipped one stays pending). |
| Permissions | `contents: read` |
| Steps | Checkout with tags, `node --test .github/scripts/release.test.mjs`, extract `CHANGELOG.md` from the newest `v*` tag with `git show`, `release.mjs check --released <that file>` |

On a pull request, it checks the merge result, so it sees the misplaced entry
of §3.3 before the merge. A PR whose checks ran before the release was merged
is caught by the `push` run on `main`.

Between releases, all places stay at the last released version. There is no
`-dev` suffix: it would be one more bump per release, for no reader.

### 5.2 The release PR, prepared locally

```bash
git switch main && git pull
git switch -c chore/release-v0.8.0
node .github/scripts/release.mjs prepare 0.8.0
node .github/scripts/release.mjs check --expect 0.8.0
git diff
git commit -am "chore(release): v0.8.0"
git push -u origin chore/release-v0.8.0
```

The PR is then opened, labelled and reviewed like any other. Its CI starts by
itself, as its author is a person and not a workflow.

**While it is open, nothing else is merged.** If something must be, update the
branch from `main` and let CI run again. The entry of that change goes into the
release's section, because the tag will contain it.

### 5.3 `release-publish.yml` (Release Publish)

**Trigger:** `workflow_dispatch` only, from `main`, after the release PR is
merged.

| Input | Type | Default | Use |
|---|---|---|---|
| `version` | string, required | | `0.8.0`, without the `v` |
| `commit` | string, required | | Full SHA of the release PR's merge commit. Without a default, the tag never depends on what was merged since. |
| `dry_run` | boolean | `false` | Stop after the `verify` job |

It uses only `actions/checkout`, `actions/setup-node` and the artifact actions,
plus the runner's `gh`. Inputs reach scripts through `env:`, never by
interpolation into `run:`. `concurrency: { group: release, cancel-in-progress: false }`.

**Job `verify`**, permissions `contents: read`, `actions: read`:

1. Fail if not started from `main`, or if `commit` is not on `main`.
2. Look at the tag and the release. Both exist on this commit: stop, success.
   The tag is on another commit: fail.
3. Check out `commit` in a subdirectory and run
   `check --expect X.Y.Z --root <dir>` with the script of `main`.
4. Fail if the version just below it in the CHANGELOG has no tag.
5. Fail if CI is not green on `commit` (§2.4). Server CI, the slowest, takes
   about 8 minutes after the merge. The workflow does not wait for it.
6. Write the notes (`release.mjs notes`) and what will be created to the job
   summary, and keep the notes as an artifact.

**Job `publish`**, skipped on a dry run, permission `contents: write`:

```bash
gh release create "v$VERSION" --target "$COMMIT" --title "CIG Nexus v$VERSION" --notes-file notes.md
```

One call creates the tag and the release. The tag is lightweight and the title
has the same form, as for every past release. If the tag already exists on this
commit without a release, the command is the same without `--target`. No step
moves or deletes a tag.

On a dry run, no job with write permission runs at all.

### 5.4 Failures

Every step can be repeated. Nothing is public before the last command.

| Failure | State left behind | What to do |
|---|---|---|
| `prepare` refuses | Nothing written | Fix what the message names, run it again |
| CI fails on the release PR | An open PR | Fix it on `main` in its own PR, then update the branch (§5.2). Do not fix code on the release branch. |
| The release PR stays open past its date | A wrong date | Before merging, run `prepare` again: only the date changes |
| Publishing was forgotten after the merge | Merged, no tag | Publish it. The next release is refused until then. |
| `verify`: the versions disagree | Merged, no tag | Fix on `main`, then publish with the commit of the fix |
| `verify`: CI is not green | Merged, no tag | In progress: wait. Flaky: re-run the failed CI job. Real: fix on `main`, put the entry in the release's section, publish with the commit of the fix. |
| `publish` fails, with or without the tag created | Merged, maybe a tag | Start the workflow again with the same inputs |
| `publish` is refused for an older commit | Merged, no tag | `GITHUB_TOKEN` cannot [release a commit](https://docs.github.com/en/rest/releases/releases) whose `.github/workflows/` differs from `main`'s. The owner runs the command above locally. |
| The tag is on another commit | A tag made by hand | The workflow never moves it. The owner decides. |
| The release is published but broken | A public release | Never move or delete a published tag. Release a new version. |

### 5.5 Step 2, only if the need is confirmed

Not designed in detail here, and not needed for v0.8.0:

- `release-prepare.yml`, which runs `prepare` and opens the release PR.
- A trigger on the merge of that PR, which starts the publication.
- The repository setting that lets GitHub Actions create pull requests. CI on
  such a PR waits for an approval by the owner.

The need would be releases that are frequent enough for the commands of §5.2 to
be a burden, or a second person cutting them. The first version of this note
(`6c97498`) has the options and the GitHub behavior to test first.

---

## 6. Docker images on GHCR: not now

The project is not in production, and `docker-compose.yml` builds all three
images from source. Publishing them would cost little money but some upkeep:
published images age, and need rebuilding for base-image advisories. There is
also a technical blocker.

**The web image only works on localhost.** The browser code reads
`NEXT_PUBLIC_GATEWAY_URL` (`web/lib/gateway.ts:41`), and Next.js writes such
variables into the bundle when it builds. `web/Dockerfile` does not set it, so
every image contains the fallback `ws://localhost:8080`. The value in
`docker-compose.yml:52` is set at run time, too late for the browser. It goes
unnoticed because it is the same address. A published image would be unusable on
any other host until this URL is read at run time: this is
[#170](https://github.com/LukaBsr/CIG-Nexus/issues/170).

To be looked at again when the project is first deployed, or when someone asks
to run it without building, and after the gateway URL is fixed. It would then be
a job of `release-publish.yml`: a tag or release created with `GITHUB_TOKEN` does
not start other workflows.

---

## 7. Step 1: PRs, tests and v0.8.0

### 7.1 PRs

One concern each, in this order. Each keeps CI green alone, and updates the
status banner of this note.

| PR | Branch | Content |
|---|---|---|
| 1 | `chore/server-version-constant` | Spec: format of `server_version`. Then `server/include/Version.hpp` at `0.7.0`, used by the handler and its test. Updates the file name in the `CLAUDE.md` checklist. |
| 2 | `docs/changelog-headings` | The seven headings (§3.2), the badge at `v0.7.0`, the gateway description without version. Text only. |
| 3 | `infra/release-script` | `release.mjs` with `prepare`, `check` and `notes`, its tests, `version-check.yml` |
| 4 | `infra/release-publish` | `release-publish.yml`. The release checklist in `CLAUDE.md` becomes a pointer to this note, and `SECURITY.md` says that a fix is released right away (§2.3). |

PR 1 changes what the server sends (`0.7` becomes `0.7.0`), so it gets a
CHANGELOG entry, as do PRs 3 and 4 under **Docs & CI**.

### 7.2 Tests

| What | How |
|---|---|
| Script | `node --test` on small fixture repositories: each refusal of §4.3, each rule of §4.4, a second run that changes nothing, a dry run that writes nothing, and a pattern that no longer matches |
| Script on the real files | Locally: `prepare 0.8.0 --dry-run`, then without it, `git diff`, and `npm ci` in `web/` and `gateway/` |
| Version Check | In PR 3 itself: a temporary commit with one wrong lockfile must fail, then is dropped |
| Publish, before v0.8.0 | After the merge of PR 4, as a manual workflow must be on `main` to be started. Dry runs with `0.7.0` and `de491df` (already released: success, nothing to do), `0.7.0` and the latest commit (refused: the tag is elsewhere), `0.8.0` and the latest commit (refused: the versions disagree). |
| Publish, v0.8.0 | A dry run with `0.8.0` once its release PR is merged, then the real run |

The one command that no test covers before v0.8.0 is `gh release create`. If it
fails in the workflow, the owner can run it locally (§5.3).

### 7.3 Cutting v0.8.0

v0.8.0 is cut with step 1, from what is on `main` at that time. It is a minor:
it has features, protocol additions, a migration and a required environment
variable.

1. Merge PRs 1 to 4.
2. Review `## Unreleased` in its own PR. With more than 75 entries this is the
   largest part of the work: merge entries about one feature, drop fixes for
   bugs that v0.7.0 did not have, and put the steps an operator must take
   first. Rewrite the 14 lines that still have a forbidden dash, as they become
   the release notes. The rest of the file stays with #124.
3. Prepare the release PR (§5.2), read the section once more, merge when CI is
   green.
4. When CI is green on the merge commit, run Release Publish with `dry_run`,
   read its summary, then run it for real.
5. Check the release. If milestones are used, close `v0.8.0` and create the
   next one.

#115 follows separately: its version and GitHub release items are done by these
steps, its README and repository settings items are not part of the release.

---

## 8. Decisions (2027-01-02)

The questions of the first version of this note, as decided by the repository
owner.

| # | Question | Decision | Section |
|---|---|---|---|
| 1 | Publish Docker images on GHCR? | Not now | §6 |
| 2 | A security fix when `main` has unreleased features? | Release `main` right away, numbered by its content | §2.3 |
| 3 | How does CI start on a release PR opened by a workflow? | Deferred to step 2 | §5.5 |
| 4 | Turn on "Allow GitHub Actions to create and approve pull requests"? | Deferred to step 2 | §5.5 |
| 5 | What makes a minor or a patch? | The table, as proposed | §2.1 |
| 6 | `X.Y.Z` everywhere, `server_version` and the badge included? | Yes | §2.1 |
| 7 | New heading format, and old headings rewritten now? | Yes to both, headings only | §3 |
| 8 | CHANGELOG date in `Europe/Paris`? | Yes | §3.1 |
| 9 | Nothing else merged while a release PR is open? | Yes | §5.2 |
| 10 | Static README badge? | Yes | §4.4 |

Also decided: a GitHub milestone per version is recommended, but never blocks a
release (§2.2).

---

## 9. Open questions

- **The ruleset of #115.** Web CI and Gateway CI both name their job `build`,
  and all three CI workflows are filtered by path, so requiring them as they
  are would be ambiguous and would block PRs that skip them. Version Check can
  be required as soon as it exists.
- **What 1.0.0 promises** (§2.1).
