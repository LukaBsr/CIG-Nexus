# Release Process: Versioning, Release Workflows and the Version Check

**Status: proposed (2027-01-02). Nothing described here is built.**
Design note for [#168](https://github.com/LukaBsr/CIG-Nexus/issues/168).

Cutting a release is manual today, and the places that carry the version have
drifted apart in most past releases. This note defines when a release is cut
and how it is numbered, one script that reads and writes every version, two
workflows (prepare the release pull request, publish after its merge) and a CI
check that fails when versions diverge. The CHANGELOG stays hand-written: no
tool generates it from commits.

All `file:line` citations are against `main` at `16651cc`. The choices left to
the repository owner are in §8. GitHub behavior that must be confirmed by a
test before it is relied on is in §9.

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
- **One milestone per version**, named exactly like the tag (`v0.8.0`), with
  the planned date as its due date. That date is the reminder: no workflow
  runs on a schedule. Issues and PRs planned for the version are assigned to
  it. What is not ready moves to the next milestone; the release does not wait.

### 2.3 Security fixes when `main` has unreleased features

#168 asks for a patch release right away. With a two-week cadence, `main` will
usually hold unreleased features when a security fix lands, and by §2.1 a
release with features is not a patch.

| Option | For | Against |
|---|---|---|
| **A. Release `main` now, numbered by its content** (recommended) | One line of history, one process, as fast as any release | The fix may ship as 0.9.0, with features the operator did not ask for |
| B. Branch from the last tag, cherry-pick the fix, release 0.8.1 | The patch contains only the fix | Both workflows need a second base branch, the CHANGELOG must be merged back, and the fix is tested on two code lines |
| C. Release `main` as 0.8.1 whatever it holds | Always a patch number | A patch may then carry a migration: the number stops meaning anything |

**A** matches `SECURITY.md`, which already says that fixes land on `main` and
are not backported. It relies on `main` being releasable at any time, which
§2.4 checks anyway. If that fails one day, B can be done by hand once. With A,
an unplanned 0.9.0 takes the number of the open milestone, which is renamed.

### 2.4 Ready to release

| Condition | Checked by |
|---|---|
| CI is green on `main` (rule below) | Prepare workflow, blocking |
| No open PR in the version's milestone | Prepare workflow, blocking |
| The previous version was tagged | Prepare workflow, blocking |
| The number fits the content: no patch with a **Features** category | Script, blocking |
| CHANGELOG reviewed: entries complete, in the right category, readable by a user, upgrade notes present | The owner, by merging the release PR |

Open issues in the milestone do not block. They are listed in the release PR,
for the owner to move.

**"CI is green" needs a rule**, because Server CI, Gateway CI and Web CI are
filtered by path: the last commit on `main` usually ran only one of them. For
each CI workflow, take its latest run on `main` (`push` or started by hand)
whose commit is the commit to release or an ancestor of it. That run must have
succeeded. A run in progress, or no run found (GitHub deletes old ones), counts
as not green; the message names the workflow to wait for or to start by hand.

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
`gh`: the workflows do. This makes it safe to run locally and easy to test.

### 4.2 Interface

```text
node .github/scripts/release.mjs prepare <X.Y.Z> [--date YYYY-MM-DD] [--dry-run] [--root DIR]
node .github/scripts/release.mjs check [--expect X.Y.Z] [--released FILE] [--root DIR]
node .github/scripts/release.mjs notes <X.Y.Z> [--root DIR]
```

| Command | Does |
|---|---|
| `prepare` | Writes the version to every file, turns the content of `## Unreleased` into a dated section, leaves an empty `## Unreleased` above it. `--dry-run` prints the changes and writes nothing. |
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
   version, equal to `--expect` if given.
2. `## Unreleased` exists once, above every release, and every release heading
   matches §3.1, in decreasing order of version.
3. With `--released`, no tagged section gained or lost entries (§3.3). Sections
   without the new heading at the tag are skipped, so this starts with v0.8.0.

---

## 5. The workflows

Three new files in `.github/workflows/`. They use only `actions/checkout` and
`actions/setup-node`, like the existing ones, plus the `gh` CLI of the runner.
Inputs reach scripts through `env:`, never by interpolation into `run:`. Both
release workflows share `concurrency: { group: release, cancel-in-progress: false }`.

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

### 5.2 `release-prepare.yml` (Release Prepare)

**Trigger:** `workflow_dispatch`, from `main` only.

| Input | Type | Default | Use |
|---|---|---|---|
| `version` | string, required | | `0.8.0`, without the `v` |
| `date` | string | today, `Europe/Paris` | The CHANGELOG date |
| `dry_run` | boolean | `false` | Stop after the `plan` job |
| `replace` | boolean | `false` | Overwrite an existing release branch |

**Job `plan`**, permissions `contents: read`, `actions: read`, `issues: read`,
`pull-requests: read`:

1. Fail if not started from `main`. Record the commit.
2. Fail if the tag or the GitHub release `vX.Y.Z` exists, or if the version
   currently in the files has no tag (the previous release was not finished).
3. Fail if CI is not green on that commit (§2.4).
4. Fail if the milestone `vX.Y.Z` has an open PR. A missing milestone fails a
   minor and only warns for a patch, which is often unplanned.
5. Run `prepare`, then `check --expect`. Write the full diff, the warnings, the
   milestone's open issues and the open PRs outside the milestone to the job
   summary.

**Job `open-pr`**, skipped on a dry run, permissions `contents: write`,
`pull-requests: write`:

1. Check out the recorded commit and run `prepare` again.
2. Commit as `chore(release): vX.Y.Z`. The author is the repository owner
   (the GitHub noreply address), as `CLAUDE.md` requires, without trailers.
3. Push `chore/release-vX.Y.Z`. If the branch exists, fail unless `replace` is
   set, because the owner may have edited the CHANGELOG on it.
4. Open the PR `chore(release): vX.Y.Z` to `main`, labelled `type: chore`,
   `area: ci` and `priority: medium`, in the milestone. The body follows the PR
   template, lists the warnings and the review steps, and says how to start
   CI (§5.3). It links to the CHANGELOG section instead of copying it.

With `dry_run`, no job with write permission runs at all.

**While the release PR is open, nothing else is merged.** If something must be,
the owner clicks "Update branch" and lets CI run again. An entry added that way
can join the v0.8.0 section, which is then correct: the tag will contain it.

### 5.3 How CI runs on the release PR

A PR opened with `GITHUB_TOKEN` does not start CI by itself. Two details of
GitHub's current documentation matter:

- Such a PR does create its `pull_request` runs, but they
  [wait for approval](https://docs.github.com/en/actions/how-tos/write-workflows/choose-when-workflows-run/trigger-a-workflow):
  someone with write access clicks "Approve workflows to run". Before this
  change no run was created at all, and much advice online still says so.
- The workaround of starting the CI workflows with `workflow_dispatch` on the
  branch is not good enough: checks from such runs
  [do not appear on the PR and do not satisfy required checks](https://docs.github.com/en/pull-requests/how-tos/merge-and-close-pull-requests/troubleshooting-required-status-checks).

| Option | CI starts | Cost |
|---|---|---|
| **A. `GITHUB_TOKEN`, the owner approves the runs** (chosen) | One click on the PR | One repository setting. No secret. |
| B. Fine-grained personal access token | By itself | A secret that acts as the owner, and expires: the release breaks on the day it does |
| C. GitHub App token | By itself | An App to create and install, and a private key that does not expire, kept as a secret |
| D. `GITHUB_TOKEN` and `workflow_dispatch` | By itself | Checks invisible on the PR, and unusable by the ruleset that #115 plans |

**A is chosen.** The owner opens this PR anyway, to review the CHANGELOG, so
one click every two weeks does not justify a long-lived secret with write
access. Revisit it (C before B) if releases get frequent or a second person
cuts them.

- **Setting to turn on:** Settings, Actions, General, "Allow GitHub Actions to
  create and approve pull requests". It is off by default.
- **Fallback:** if the setting is off or the approval button does not appear,
  the owner closes and reopens the PR, or opens it from the pushed branch. Both
  are the owner's own events, so CI starts normally.
- The release PR touches `server/`, `gateway/` and `web/`, so it runs all three
  CI workflows, whatever their path filters. It is the one PR that tests
  everything together.

### 5.4 `release-publish.yml` (Release Publish)

**Triggers:** `pull_request` with `types: [closed]` on `main`, and
`workflow_dispatch` to retry, with `version` (required), `commit` (default: the
merge commit of the release PR) and `dry_run` (default `false`).

**How the merge is detected.** On the `pull_request` event, the job runs if all
of these hold:

```yaml
github.event.pull_request.merged == true
&& startsWith(github.event.pull_request.head.ref, 'chore/release-v')
&& github.event.pull_request.head.repo.full_name == github.repository
```

| Signal | Verdict |
|---|---|
| **Branch name** (chosen) | Set by the workflow, cannot change after the PR is opened, independent of the merge method. The third condition excludes a fork's branch of the same name. |
| Label | Can be added to or removed from any PR by mistake, even after the merge |
| Commit title | Depends on the merge method: this repository uses merge commits, titled "Merge pull request #N from ..." |

The branch name only starts the workflow. What is released is then verified
from the files.

**Job `verify`**, permissions `contents: read`, `actions: read`,
`pull-requests: read`:

1. Take the version from the branch name, and the commit from
   `merge_commit_sha` (or from the inputs). It must be on `main`.
2. Check out that commit in a subdirectory and run
   `check --expect X.Y.Z --root <dir>` with the workflow's own script.
3. Look at the tag and the release. Both exist on this commit: stop, success.
   The tag is on another commit: fail.
4. Wait for CI on the commit, 30 minutes at most. After the merge of a release
   PR, all CI workflows run on the merge commit itself (Server CI, the slowest,
   takes about 8 minutes). For a retry with `commit`, the rule of §2.4 applies.
   Only a commit with green CI is ever tagged.
5. Write the notes to the job summary and keep them as an artifact.

**Job `publish`**, skipped on a dry run, permission `contents: write`:

```bash
gh release create "v$VERSION" --target "$COMMIT" --title "CIG Nexus v$VERSION" --notes-file notes.md
```

One call creates the tag and the release. The tag is lightweight and the title
has the same form, as for every past release. If the tag already exists on the
right commit without a release, the command is the same without `--target`.

Events made with `GITHUB_TOKEN` do not start other workflows, so nothing can
hang on `on: push: tags` or `on: release`. A later step, such as images (§6),
must be a job of this workflow.

**After publishing**, by hand: close the milestone, move what is left in it,
and create the next one. The job summary lists these steps. Automating them
would need `issues: write` for three clicks.

### 5.5 Failures

Every step can be repeated. Nothing is public before the last command.

| Failure | State left behind | What to do |
|---|---|---|
| `plan` refuses (CI, milestone, version, CHANGELOG) | Nothing | Fix what the message names, start again |
| Push of the branch refused: it exists | The old branch and PR | Continue with that PR, or start again with `replace` |
| The PR cannot be opened (setting off) | The branch | Open it by hand from the branch (§5.3) |
| CI fails on the release PR | An open PR | Fix it on `main` in its own PR, then `replace`. Do not fix code on the release branch. |
| The release PR is closed without merging | The branch | Nothing is published. Delete the branch. |
| The PR is merged days after its date | A wrong date | Prefer `replace` before merging. `verify` only warns. |
| `check` fails after the merge | Merged, no tag | Fix on `main`, then start publish by hand with `commit` |
| CI fails on the merge commit | Merged, no tag | Flaky: re-run the failed CI job, then publish. Real: fix on `main`, put the entry in the v0.8.0 section, publish with `commit`. |
| `publish` fails before the tag | Merged, no tag | "Re-run failed jobs" |
| The tag exists, the release does not | A tag | Same. The release is added to the tag. |
| `publish` refused on a retry with an older commit | Merged, no tag | A token without workflow permission cannot [release a commit](https://docs.github.com/en/rest/releases/releases) whose `.github/workflows/` differs from `main`'s. The owner runs the command above locally. |
| The tag is on another commit | A tag made by hand | The workflow never moves it. The owner decides. |
| The release is published but broken | A public release | Never move or delete a published tag. Release a new patch. |

An unfinished release cannot be forgotten: the next prepare run refuses to
start while the current version has no tag.

---

## 6. Docker images on GHCR

Open question of #168, **for the owner to decide**. The project is not in
production, and `docker-compose.yml` builds all three images from source.

| Option | Gives | Costs |
|---|---|---|
| **A. Not yet** (recommended) | | Nothing. Users build from the tag, as today. |
| B. Build the three images in the release, do not publish | Proof that the Dockerfiles build. CI only builds the web one today, in a test. | One job, no permission, a few minutes |
| C. Publish the three images, `linux/amd64` | `docker compose pull`, rollback by tag | `packages: write`; each package made public by hand once; the web image must change first (below); published images age and need rebuilding for base-image advisories |
| D. The same with `linux/arm64` | Runs on ARM servers and recent Macs | C, plus an emulated or ARM build of the C++ server |

Money is not the issue: public packages and standard runners for public
repositories are free today. Upkeep is, and one technical blocker:

**The web image only works on localhost.** The browser code reads
`NEXT_PUBLIC_GATEWAY_URL` (`web/lib/gateway.ts:41`), and Next.js writes such
variables into the bundle when it builds. `web/Dockerfile` does not set it, so
every image contains the fallback `ws://localhost:8080`. The value in
`docker-compose.yml:52` is set at run time, too late for the browser. It goes
unnoticed because it is the same address. A published image would be unusable on
any other host until this URL is read at run time, which is its own issue.

**Recommendation: A for v0.8.0.** Move to C when the project is first deployed
somewhere, or when someone asks to run it without building, and after the
gateway URL is fixed. C would then be one more job in `release-publish.yml`,
with the tags `X.Y.Z` and `X.Y`, and no `latest` before 1.0.

---

## 7. Migration, PR breakdown and tests

### 7.1 PRs

One concern each, in this order. Each keeps CI green alone, and updates the
status banner of this note.

| PR | Branch | Content |
|---|---|---|
| 1 | `chore/server-version-constant` | Spec: format of `server_version`. Then `server/include/Version.hpp` at `0.7.0`, used by the handler and its test. Updates the file name in the `CLAUDE.md` checklist. |
| 2 | `docs/changelog-headings` | The seven headings (§3.2), the badge at `v0.7.0`, the gateway description without version. Text only. |
| 3 | `infra/version-check` | `release.mjs` with `check`, its tests, `version-check.yml` |
| 4 | `infra/release-prepare` | `prepare`, its tests, `release-prepare.yml` |
| 5 | `infra/release-publish` | `notes`, its tests, `release-publish.yml` |
| 6 | `docs/release-process` | The release checklist in `CLAUDE.md` becomes a pointer to this note. `CONTRIBUTING.md`: milestones. `SECURITY.md`: a fix is released right away (§2.3). This note becomes the reference, with a short how-to at the top. |

PR 1 changes what the server sends (`0.7` becomes `0.7.0`), so it gets a
CHANGELOG entry, as do PRs 3 to 5 under **Docs & CI**.

### 7.2 Testing without publishing anything

| What | How |
|---|---|
| Script | `node --test` on small fixture repositories: each refusal of §4.3, each rule of §4.4, a second run that changes nothing, a dry run that writes nothing, and a pattern that no longer matches |
| Script on the real files | Locally: `prepare 0.8.0 --dry-run`, then without it, `git diff`, and `npm ci` in `web/` and `gateway/` |
| Version Check | In PR 3 itself: a temporary commit with one wrong lockfile must fail, then is dropped |
| Both release workflows, full loop | In a scratch repository (below), before PRs 4 and 5 are merged |
| Prepare, here | After the merge of PR 4: create the milestone `v0.8.0`, then `dry_run: true` with `0.8.0`. It has no write permission. |
| Publish, here | Its first real run is v0.8.0. Before that, only the scratch repository. Publish has nothing to dry-run before a release PR is merged. |

**Scratch repository rather than a fork.** A manual workflow can only be
started once its file is on the default branch, so it cannot be tried from a
feature branch here. A personal account cannot fork its own repository either.
The owner creates a public repository, pushes the PR's branch to it as `main`,
with the tags, turns on the setting of §5.3, and deletes
it afterwards. Nothing in the workflows names this repository, so the same
files run unchanged. To test there:

1. Prepare with `dry_run`, then for real. Approve CI, merge, and see the tag
   and the release appear.
2. Re-run publish after its success: nothing changes.
3. Delete the release but keep the tag, then re-run: the release comes back.
4. Put the tag on another commit, then re-run: it fails and moves nothing.
5. Merge a PR from another branch, and close a release PR unmerged: nothing is
   published.
6. Merge with a failing test: no tag.
7. Every item of §9.

### 7.3 Cutting v0.8.0

v0.8.0 is cut with this process, from what is on `main` at that time. It is a
minor by every row of §2.1 that applies: features, protocol additions, a
migration and a required environment variable.

1. Merge PRs 1 to 6, and turn on the setting of §5.3.
2. Check the milestone `v0.8.0` (created for the dry run of §7.2).
3. Review `## Unreleased` in its own PR. With more than 75 entries this is the
   largest part of the work: merge entries about one feature, drop what never
   shipped broken in v0.7.0, and put the steps an operator must take first.
   Rewrite the 14 lines that still have a forbidden dash, as they become the
   release notes. The rest of the file stays with #124.
4. Prepare with `dry_run`, then for real. Approve CI, read the section once
   more, merge.
5. Check the release, close the milestone, create `v0.9.0`.

#115 follows separately. Its "Release v0.8" items about the version and the
GitHub release are done by these steps; its README and repository settings
items are not part of the release. This changes the order written in #115,
which put the README in the release PR.

---

## 8. Decisions for the owner

| # | Question | Recommendation | Section |
|---|---|---|---|
| 1 | Publish Docker images on GHCR? | Not yet | §6 |
| 2 | A security fix when `main` has unreleased features? | Release `main` right away, numbered by its content, so sometimes a minor | §2.3 |
| 3 | How does CI start on the release PR? | `GITHUB_TOKEN`, and the owner approves the runs | §5.3 |
| 4 | Turn on "Allow GitHub Actions to create and approve pull requests"? It applies to every workflow that has `pull-requests: write`. | Yes. Otherwise the workflow stops after the push and the owner opens the PR. | §5.3 |
| 5 | What makes a minor? | The table, migrations and new variables included | §2.1 |
| 6 | `server_version` and the badge as `X.Y.Z` instead of `X.Y`? | Yes | §2.1 |
| 7 | Heading format, and old headings rewritten now? | `## v0.8.0 (2027-01-15)`, and yes, headings only | §3 |
| 8 | Date in `Europe/Paris`? | Yes | §3.1 |
| 9 | Nothing else merged while a release PR is open? | Yes, usually less than an hour | §5.2 |
| 10 | Static README badge, or shields.io's live "latest release" badge, which removes one place? | Static, as #168 asks: it stays right in an old checkout | §4.4 |

---

## 9. To verify, and open questions

**To verify in the scratch repository, before PRs 4 and 5 are merged:**

1. The approval button appears on a PR opened by the workflow, and the approved
   runs count as the PR's checks. Several projects report runs that stay
   blocked. If so here, use the fallback of §5.3.
2. `pull-requests: write` is enough to set the labels and the milestone.
   Otherwise `open-pr` also needs `issues: write`.
3. `merge_commit_sha` is the commit on `main` for the merge method used.

**Open, outside this note:**

- **The ruleset of #115.** Web CI and Gateway CI both name their job `build`,
  and all three CI workflows are filtered by path, so requiring them as they
  are would be ambiguous and would block PRs that skip them. Version Check can
  be required as soon as it exists.
- **The gateway URL in the web image** (§6) is worth an issue, whatever is
  decided about GHCR.
- **What 1.0.0 promises** (§2.1).
