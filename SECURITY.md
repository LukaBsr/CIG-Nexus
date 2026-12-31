# Security Policy

## Supported versions

Only the current minor version is supported.

| Version | Supported |
|---|---|
| Latest minor release (see [tags](https://github.com/LukaBsr/CIG-Nexus/tags)) and `main` | Yes |
| Any older version | No |

Fixes land on `main` and ship with the next release. They are not backported.

## Reporting a vulnerability

Report it privately through GitHub:
[open a private vulnerability report](https://github.com/LukaBsr/CIG-Nexus/security/advisories/new)
(also reachable from the repository's **Security** tab, **Report a
vulnerability**).

Do not open a public issue or pull request for it.

### What to include

- The affected service (`web`, `gateway`, `server`) and the version or commit.
- What an attacker can do, and what access they need first (none, a logged-in
  account, a guild role, access to the internal network).
- Steps to reproduce, ideally a minimal request, message sequence or script.
- Relevant logs or configuration, with secrets, tokens and personal data
  removed.
- A suggested fix, if you have one.

Test only against your own instance, with accounts and data that are yours.

### What to expect

This project has a single maintainer, so these times are goals, not
guarantees:

- An acknowledgement within 7 days.
- A first assessment within 14 days: accepted, declined with the reason, or a
  request for more details.
- For an accepted report, updates in the private advisory until the fix is
  released. The advisory is then published and credits you, unless you prefer
  otherwise.

Please keep the details private until the advisory is published.

## Known findings

[docs/security-audit.md](docs/security-audit.md) lists the findings, dependency
advisories and hardening items that are already tracked. A report that shows
one of them is worse than described there is welcome.
