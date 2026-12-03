# Contributing to ShadeTube

Thanks for helping! Bug reports, ideas and pull requests are all welcome. This page explains what makes a
contribution easy to review and merge.

## Reporting a bug or asking for a feature

Open an [issue](https://github.com/shadesofdeath/ShadeTube/issues/new/choose) and pick the form that fits. For a bug,
these make the difference:

- **ShadeTube version** (*Settings › About*) and **system** (Windows 10/11, or the Linux distribution and which
  package: .deb, Flatpak or AppImage).
- **What happened** and **what you expected**, with the exact error text or a screenshot.
- **Steps** to make it happen again.
- **The log**, if it might help: `shadetube.log` in `%LOCALAPPDATA%\ShadeTube\logs` (Windows),
  `~/.local/state/ShadeTube/logs` (Linux .deb / AppImage) or
  `~/.var/app/io.github.shadesofdeath.ShadeTube/.local/state/ShadeTube/logs` (Flatpak). The log never contains your
  cookies or tokens, but look through it before posting anyway.

**Security problems** (a way to read someone's session, run code, etc.): please don't open a public issue. Use
**Report a vulnerability** in the repository's [Security tab](https://github.com/shadesofdeath/ShadeTube/security), so
only the maintainer sees it until it's fixed.

## Before you write code

- **Small fixes**: just send the pull request.
- **Bigger changes** (a new feature, a new service the app talks to, a new platform, a new dependency): open an issue
  first and describe the idea. [#10](https://github.com/shadesofdeath/ShadeTube/issues/10) and the macOS port in
  [#2](https://github.com/shadesofdeath/ShadeTube/issues/2) are good examples. You'll get an answer on direction
  before you spend time on it.

## Pull requests

- **One topic per pull request**, on top of the current `main`. A big change goes in steps that each build and work
  on their own (as the macOS port does).
- **Say what changes on each platform**: Windows, Linux (and macOS). If a platform is meant to stay unchanged, say so.
- **Say how you tested it**: which system, what you ran, what you saw. Mention what you could *not* test too.
- **Build and run the tests** ([docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) §1 and §5). On Linux:
  `tools/run-linux-tests.sh <build dir>`. Test with a sandbox profile (`SHADETUBE_DATA_DIR`), never with your real one.
- **Follow the conventions** in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) §4. Every user-visible text goes through
  `tr()` with the **Turkish** source text as the key, and the new key gets a translation in every
  `assets/i18n/*.json` (`python tools/i18n_check.py --all --strict` must pass). Colors and corner radii come from the
  design tokens. Update the relevant part of DEVELOPMENT.md when behaviour changes.

### Network, privacy and build scripts

These get the closest look in review, so please spell them out in the description:

- **Every new request**: which host, what is sent, and when. Nothing may be sent without the user doing something
  that needs it (signing in, turning a feature on). No analytics or telemetry.
- **Never log** cookies, tokens or credentials, and never commit them or data from a real profile.
- **New dependencies, downloads at build time, CI workflows and packaging scripts**: explain why they are needed.
  Prefer what the project already uses.

### AI-assisted contributions

Code written with AI tools (Claude Code, Copilot and others) is welcome, and the `Co-Authored-By` line is fine. You
are still the author: you've read every line, run it yourself, and can explain why it's right. AI-written code often
looks correct and still misses a case, so describe your testing honestly.

## Review and merging

The maintainer reads every line of every pull request, builds it on Windows and Linux and runs the tests before
merging. Expect questions or change requests; that is normal and not a rejection. Pull requests are squash-merged
with you as the author, and contributors are thanked in the release notes and in the README.

By contributing you agree that your contribution is released under the project's [license](LICENSE) (BSD 4-Clause).
