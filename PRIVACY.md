# Privacy & Error Reporting Policy

Mercury Engine respects your privacy. Crash reporting and basic telemetry in **Mercury Editor** and the **`mercury` CLI** are **strictly opt-in** — nothing is sent over the network unless you explicitly say yes. For **games built with Mercury**, crash reporting starts **disabled by default** in new projects and is controlled by the game's project settings (and can always be disabled locally by players via `--no-crash-reporting`, `MERCURY_DISABLE_SENTRY=1`, or `DO_NOT_TRACK=1`).

This document explains, in plain English, what data is collected if you choose to opt in, why it is collected, what is never collected, and how you can turn it on or off at any time.

---

## 1. Opt-In by Default

- **Nothing is sent by default.** When you install or run Mercury Editor, the `mercury` CLI, or a new Mercury game project, crash reporting and telemetry start **turned off**.
- **First-startup prompt:**
  - **Mercury Editor** shows a one-time popup on first startup asking whether you want to enable crash reporting and basic anonymous telemetry. Closing the window or clicking **"No, Keep Disabled"** keeps everything off.
  - **Mercury CLI (`mercury`)** asks once on your first interactive terminal run (defaulting to **No**). It never prompts in scripts, pipes, `--json`, `--non-interactive`, or CI environments, and stays off unless you opt in.
  - **Games built with Mercury** have crash reporting **disabled by default** in `.mproj`. Game developers must explicitly enable it for their project.
- You can change your mind at any time (see [How to Turn It On or Off](#6-how-to-turn-it-on-or-off)).

---

## 2. Why We Collect This Data

When you opt in, we use Sentry to help make Mercury more reliable:

- **Fix crashes and bugs faster:** Stack traces and error messages show us *where* Mercury crashed or failed so we can reproduce and fix the bug.
- **Catch broken releases early:** Basic anonymous release-health sessions tell us whether a new version of Mercury is crashing more often than the previous one.
- **Prioritize platform fixes:** Knowing your operating system and CPU architecture (for example, macOS arm64 vs. Linux x86_64) helps us catch platform-specific bugs.

We do **not** sell data, show ads, build user profiles, or track how you use features inside the editor.

---

## 3. What Data Is Collected (Only If You Opt In)

### A. Mercury Editor (`mercury_editor`)

If you opt in, Mercury Editor sends the following to Mercury's Sentry project (`mercury-editor`):

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Crash reports & stack traces** | Native crash signals (`SIGSEGV`, `SIGABRT`, `SIGBUS`, `SIGFPE`, `SIGILL`), unhandled C++ exceptions (`std::terminate`), and call-stack addresses. | Identifies the exact code path that crashed. |
| **Recent breadcrumbs** | Short internal editor status messages recorded right before a crash. | Provides context leading up to a crash. |
| **Basic anonymous telemetry (Release Health)** | Session start/end status (healthy vs. crashed session) paired with a local random anonymous installation UUID (`did`) generated only once you opt in. Crash events themselves do not attach a user ID (`sentry_set_user(null)`). | Measures crash-free session rates per release. |
| **App & system metadata** | Editor version / release tag, environment (`development` or `production`), operating system, OS version, and CPU architecture (`arm64` / `x86_64`). | Separates bugs by version and platform. |
| **Open project & map names** | Short project name and active map `res://` path (or bare filename if outside `res://`; full local paths are never sent). | Helps identify whether crashes happen in the launcher vs. an open map. |

### B. Mercury CLI (`mercury`)

If you opt in, the `mercury` CLI sends the following to Mercury's Sentry project (`mercury`):

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Unhandled errors & panics** | Go error messages and Go stack traces when a CLI command fails or panics (user cancellations such as Ctrl+C / Ctrl+D are ignored). | Lets us fix broken CLI workflows and crashes. |
| **Command name** | The subcommand path that ran (for example, `mercury build` or `mercury editor ping`). **Raw arguments and flag values are never tagged.** | Shows which CLI command failed without leaking file paths or flags. |
| **App & system metadata** | CLI version, git commit, Go runtime version, OS, and CPU architecture. | Identifies which CLI build had the bug. |

As an extra safeguard, both the CLI and native components automatically scrub your home directory path (replacing it with `~`) before sending events, native crash events scrub loaded module/PDB paths under your home directory or project `.mercury/` folder (`debug_meta.images`) down to their basename, the CLI scrubs `MERCURY_TOKEN` (replacing it with `[REDACTED]`) and sets a generic server name (`mercury-cli`) instead of your machine hostname, and CLI typos (unknown flags/commands) are filtered out.

### C. Games Built With Mercury (`mercury_player` & Packaged Games)

Game projects have an opt-in `[crash_reporting]` setting in their `.mproj` file (editable in **Preferences > Crash Reporting** and **Build & Package Game**):

- **Disabled (default):** The game sends nothing to Sentry.
- **Enabled with no custom Sentry DSN:** Crash reports, stack traces, basic release-health sessions, and game/engine metadata (`game_name`, `game_version`, `engine_version`, OS, CPU architecture) are sent to **Mercury's `mercury-games` Sentry project** so Mercury's maintainer can identify and fix engine bugs affecting games. (When running via Play inside Mercury Editor with Editor telemetry turned off, fallback to Mercury's default games DSN is automatically suppressed.)
- **Enabled with a custom Sentry DSN:** Reports are sent **only to the game developer's own Sentry project**, not to Mercury. Per-game Sentry caches are isolated by game identifier and DSN so crash reports from one game are never uploaded to another game's or Mercury's project.

Packaged games do not show a built-in end-user consent dialog; game developers who enable `[crash_reporting]` are responsible for disclosing crash reporting and obtaining any required player consent. Players can always disable game crash reporting locally regardless of the game's `.mproj` setting using `--no-crash-reporting`, `MERCURY_DISABLE_SENTRY=1`, or `DO_NOT_TRACK=1`.

---

## 4. What Is NEVER Collected

Mercury does **not** collect or send:

- Your project files, source code, shaders, 3D models, textures, audio, or saved game data.
- Your name, email address, account credentials, passwords, or API tokens.
- Raw CLI command-line arguments or flag values.
- Screenshots, screen recordings, or Session Replay.
- Detailed usage analytics, button clicks, feature tracking, or performance tracing/profiling spans (`traces_sample_rate = 0`).
- Local network or private repository contents.

---

## 5. Where Data Is Stored and Processed

- **Local crash logs (always local):** Mercury writes plain-text crash reports to your local machine under `~/.config/mercury/crashes/` (`$XDG_CONFIG_HOME/mercury/crashes/` on Linux, `%APPDATA%\Mercury\crashes\` on Windows) so you can view them in **Help > Crash Reports**. These local files are never uploaded unless you opt in or choose to share them yourself.
- **Local consent & cache files:**
  - Editor preference: `~/.config/mercury/editor.cfg` (`error_reporting_enabled`, `error_reporting_prompted`).
  - CLI preference: `~/.config/mercury/telemetry.json`.
  - Sentry local cache (created only when opted in / enabled): `~/.config/mercury/sentry/editor/` for the editor and isolated per-game/per-DSN directories under `~/.config/mercury/sentry/player/<game>-<hash>/` for games.
- **Third-party processor (Sentry):** When you opt in, reports sent to Mercury are processed by **Sentry** (Functional Software, Inc., hosted in the US ingest region at `us.sentry.io`). **"Prevent storing of IP addresses" (`scrubIPAddresses`) is enabled** on all Mercury Sentry projects (`mercury`, `mercury-editor`, and `mercury-games`). See [Sentry's Privacy Policy](https://sentry.io/privacy/) for details on how Sentry handles data.

---

## 6. How to Turn It On or Off

You have full control at any time:

- **Mercury Editor:** Open **File > Preferences > Crash Reporting** and check or uncheck **"Send crash reports and basic anonymous telemetry to Mercury"**. Changes take effect immediately.
- **Game Projects (for developers):** Open **File > Preferences > Crash Reporting** (or **Build & Package Game**) to enable/disable crash reporting for your game or enter your own Sentry DSN.
- **Mercury CLI:**
  ```sh
  mercury telemetry status   # check current setting
  mercury telemetry on       # opt in
  mercury telemetry off      # turn off
  ```
- **Mercury Player / Games (for players):** Pass `--no-crash-reporting` on the command line.
- **Global environment variables (applies to Editor, CLI, and Player):**
  - `MERCURY_DISABLE_SENTRY=1` — disables all Sentry reporting and skips first-run prompts.
  - `DO_NOT_TRACK=1` — disables all Sentry reporting and skips first-run prompts.
  - `MERCURY_SENTRY_DSN=""` (empty string) — disables all Sentry reporting.

---

## 7. Questions or Data Requests

If you have questions about this policy, or want to ask about crash reports submitted to Mercury, please email [smadhur@reocelot.com](mailto:smadhur@reocelot.com).
