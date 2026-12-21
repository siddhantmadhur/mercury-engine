# Privacy & Telemetry Policy

**Policy Version:** 5  
**Effective Date:** December 2026

Mercury Engine respects your privacy. Crash reporting, release health, performance tracing, product usage analytics, and optional AI agent feedback in **Mercury Editor** and the **`mercury` CLI** are **strictly opt-in** — nothing is sent over the network unless you explicitly enable one or more categories and agree to the current version of this policy.

For **games built with Mercury**, crash reporting starts **disabled by default** in new projects and is controlled by the game's project settings (and can always be disabled locally by players via `--no-crash-reporting`, `MERCURY_DISABLE_SENTRY=1`, or `DO_NOT_TRACK=1`).

This document explains, in plain English, what data is collected for each category you choose to enable, why it is collected, what is never collected, how policy updates work, and how you can turn any category on or off at any time.

---

## 1. Opt-In by Default, Granular Controls & Policy Versioning

- **Nothing is sent by default.** When you install or run Mercury Editor, the `mercury` CLI, or a new Mercury game project, all telemetry categories start **turned off**.
- **Pick and choose what you send.** Both Mercury Editor and the `mercury` CLI separate telemetry into **four independent opt-in toggles**:
  1. **Crash & error reports**
  2. **Session & release health**
  3. **Performance traces**
  4. **Product usage analytics**
- **First-startup & policy-update prompt (shown once per policy version):**
  - Mercury saves the **Privacy Policy version** (`privacy_policy_version`) you last reviewed and answered in your local config.
  - **Mercury Editor** shows a one-time dialog on first startup (and once whenever a future release bumps the Privacy Policy version) where you can pick individual categories, enable all, or keep all disabled. Closing the dialog or clicking **"Keep All Disabled"** keeps everything off and records your acknowledgement so you are not asked again on subsequent launches.
  - **Mercury CLI (`mercury`)** prompts once per policy version on your first interactive terminal run (defaulting to **Yes** for the four standard telemetry categories, with options to enable all, customize each category, or decline all, followed by a separate question for **AI agent feedback** that always defaults to **No**). It never prompts in scripts, pipes, `--json`, `--non-interactive`, `--quiet`, or CI environments.
  - **When this policy is updated in a future version:** All telemetry sending is automatically **paused** until you review and confirm your preferences for the new policy version once. Previously enabled categories are pre-filled for your review while any newly introduced categories start unchecked.
  - **Games built with Mercury** have crash reporting **disabled by default** in `.mproj`. Game developers must explicitly enable it for their project.
- You can change any individual toggle at any time (see [How to Turn It On or Off](#6-how-to-turn-it-on-or-off)).

---

## 2. Why We Collect This Data

When you opt in to one or more categories, we use Sentry to make Mercury faster, more reliable, and easier to use:

- **Fix crashes and bugs faster (Crash & error reports):** Stack traces, error messages, and recent breadcrumbs show us *where* Mercury crashed or failed so we can reproduce and fix the bug.
- **Catch broken releases early (Session & release health):** Anonymous session health status and OS / CPU architecture metadata tell us whether a new release is crashing more often or failing on specific platforms (for example, macOS arm64 vs. Linux x86_64).
- **Find and fix slow workflows (Performance traces):** Timing traces for discrete operations (such as opening a project, loading/saving maps, building C++ scripts, launching Play, packaging a release, or running CLI commands) show where time is spent so we can optimize bottlenecks.
- **Prioritize the features people actually use (Product usage analytics):** Anonymous feature counts (such as which editor panels, VCS backends, build targets, asset/script types, and CLI subcommands are used) guide where to invest engineering effort.
- **Hear about engine bugs and missing tools directly (Agent feedback, separate opt-in):** When you explicitly opt in, AI agents using `mercury mcp` or `mercury feedback send` can report Mercury bugs, missing capabilities, confusing behavior, or wrong docs to Sentry's User Feedback inbox.

We do **not** sell data, show ads, build personal profiles, or inspect your projects or source code.

---

## 3. What Data Is Collected (Only For Categories You Enable)

### A. Mercury Editor (`mercury_editor`)

Only categories you explicitly toggle **on** in **File > Preferences > Privacy & Telemetry** (or the consent dialog) are sent to Mercury's Sentry project (`mercury-editor`). If all four toggles are off, the Sentry SDK is not even initialized.

#### 1. Crash & Error Reports (`telemetry_crash_reports`)

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Crash reports & stack traces** | Rust panics and errors in `mercury_editor`, native C++/GPU crash signals (`SIGSEGV`, `SIGABRT`, `SIGBUS`, `SIGFPE`, `SIGILL`) and unhandled C++ exceptions (`std::terminate`) in `mercury_runtime_host`, supervisor-detected worker crash exit codes + scrubbed stderr tails, and call-stack traces. | Identifies the exact code path that crashed in either the editor UI or the out-of-process runtime renderer. |
| **Scrubbed warn/error diagnostic logs (Sentry Logs)** | Structured `warn` and `error` diagnostic logs from the editor console, asset cooker, IPC worker, and `mercury_runtime_host`, correlated to the active trace when tracing is enabled. Strictly gated on **Crash & error reports** consent and environment opt-outs (`MERCURY_DISABLE_SENTRY`, `DO_NOT_TRACK`). Automatically scrubbed of `$HOME` / `%USERPROFILE%`, `/private/tmp`, `/tmp`, and tokens/credentials. | Explains why an error or failed operation happened without requiring users to manually attach log files. |
| **Recent breadcrumbs** | Short internal editor status messages recorded right before a crash. | Provides context leading up to a crash. |
| **Open project & map names** | Short project name and active map `res://` path (or bare filename if outside `res://`; full local paths are never sent). | Helps identify whether crashes happen in the launcher vs. an open map. |
| **App & system tags** | Editor version / release tag, environment (`development` or `production`), normalized `platform` (e.g. `darwin/arm64`, `linux/amd64`, `windows/amd64`), `os.name`, `device.arch`, and active renderer tags (`render_backend`, `render_pipeline`, `surface_path`). | Separates bugs by version, platform, and GPU/rendering path. |
| **Opaque hashed installation ID (`user.id` only)** | A one-way, domain-separated SHA-256 hash (`SHA-256("mercury-editor-did-v1:" + did)`) of a local random installation UUID (`did`) generated only once you opt in. **No** name, email, username, hostname, or IP address is ever attached (`scrubIPAddresses` remains enabled, and all other `user` fields are stripped before upload). | Measures unique opted-in user impact so we can prioritize bugs affecting many users vs. one-off issues. |

#### 2. Session & Release Health (`telemetry_session_health`)

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Release-health sessions** | Session start/end status (healthy vs. crashed session) paired with an opaque domain-separated SHA-256 hash (`SHA-256("mercury-editor-did-v1:" + did)`) of a local random anonymous installation UUID (`did`) generated only once you opt in. The same opaque hash is attached as `user.id` (and ONLY `id` — no name, email, username, hostname, or IP address) on opted-in `mercury-editor` Sentry scopes to measure unique user impact. Games built with Mercury (`mercury-games`) stay strictly anonymous (`user = None`). | Measures crash-free session rates and unique user impact per release without identifying you. |
| **App & system metadata** | Editor version / release tag, environment, normalized `platform`, `os.name`, OS version, and `device.arch`. | Tracks release stability across platforms. |

#### 3. Performance Traces (`telemetry_performance_traces`)

Sent as Sentry Transactions & Spans for discrete lifecycle/user-initiated operations (**never** per-frame render loop ticks):

| Operation (`op`) | What is measured | Safe metadata attached |
| --- | --- | --- |
| **Editor startup (`app.startup`)** | Startup duration (backend init, initial window show). | `initial_view` (`editor` or `launcher`). |
| **Runtime host startup (`runtime_host.start`)** | Spawning and handshaking with the out-of-process `mercury_runtime_host` IPC worker. | `outcome` (`ok` / `error`), `render_backend` (`metal`/`vulkan`/`dx12`), `surface_path` (`iosurface_zero_copy`/`cpu_readback`), normalized `platform`/`os.name`/`device.arch`. |
| **Project open (`project.open`)** | Project load, scaffolding, script schema load, and main map open. | `has_cpp_scripts`, `layout_version`, `vcs_backend`, `render_backend`, `render_pipeline` (`deferred`/`forward_plus`), `surface_path`. |
| **Map load & save (`map.load`, `map.save`)** | Duration of loading or saving `.mmap` files. | `node_count`, `view_2d` (no map contents or paths). |
| **Asset cooking (`asset.cook`)** | Background project asset cooking and per-map pre-cooking duration. | `scope` (`project` / `map`), `cooked_count`, `skipped_count`, `outcome` (no file paths or asset names). |
| **Model import (`asset.import`)** | Duration of importing 3D models into the scene. | `part_count` (no filenames or mesh contents). |
| **Play & script build (`play.session`)** | CMake configure, CMake build, schema dump, and game launch latency. | `mode` (`play` / `build_only`), `native_cpp`, `outcome`. |
| **Release build & pack (`build.release`)** | Release compile and `.mpack` archive packing duration. | `target` (`macos`/`linux`/`web`), `compression`, `pack_all_files`, `create_archive`, `native_cpp`, `outcome`. |
| **Local RPC tool calls (`rpc.tool`)** | Execution duration of invoked editor RPC tool names, continuing the caller's distributed trace (`sentry-trace` / `baggage`) when invoked from the `mercury` CLI or MCP server. | Registered tool name, `ok` status, and normalized `platform`/`os.name`/`device.arch` (never tool arguments or file paths). |

Default sample rate when opted in is `1.0` (overridable via `MERCURY_SENTRY_TRACES_SAMPLE_RATE`).

#### 4. Product Usage Analytics (`telemetry_product_usage`)

Sent as anonymous Sentry Metrics (counters with low-cardinality, non-PII attributes including normalized `platform`, `os.name`, and `device.arch` — never project names, file paths, or asset names):

| Metric | What is counted | Attributes |
| --- | --- | --- |
| `mercury.editor.session.started` | Editor session launches. | `initial_view` (`editor` / `launcher`). |
| `mercury.editor.project.opened` | Project open events. | `has_cpp`, `vcs_backend` (`auto`/`git`/`lore`), `layout_version`. |
| `mercury.editor.map.saved` | Map save actions. | *(none)* |
| `mercury.editor.model.imported` | 3D model imports completed. | *(none)* |
| `mercury.editor.panel.opened` | Docked or popout editor panels opened. | `panel` (e.g. `ui_builder`, `animator`, `flamegraph`, `vcs`), `mode` (`docked` / `popout`). |
| `mercury.editor.tool.opened` | Sub-editors launched (`ui_builder`, `input_actions`, `animator`). | `tool`. |
| `mercury.editor.asset.created` | New assets created in the editor. | `asset_type` (e.g. `Material`, `PhysicsMaterial`). |
| `mercury.editor.script.created` | New C++ scripts scaffolded. | `script_kind` (`cpp_behaviour`, `cpp_system`, `cpp_editor_system`). |
| `mercury.editor.preset.created` | Built-in scene node presets created. | `preset` (e.g. `Cube`, `Camera`, `DirectionalLight`). |
| `mercury.editor.play.invoked` | Play / Build invocations and outcomes. | `mode`, `native_cpp`, `outcome` (`ok`/`failed`/`cancelled`). |
| `mercury.editor.release.built` | Release builds and outcomes. | `target`, `compression`, `pack_all_files`, `outcome`. |
| `mercury.editor.rpc.tool` | Local gRPC tool invocations. | `tool` (registered tool name), `ok`. |
| `mercury.editor.assets.cooked` | Background asset cook runs and outcomes. | `scope` (`project` / `map`), `outcome` (`ok` / `error`). |
| `mercury.editor.cook.cache_hit` / `mercury.editor.cook.cache_miss` | Incremental asset cook cache hit and miss counts. | `scope` (`project` / `map`). |
| `mercury.editor.runtime_host.crashed` | Out-of-process `mercury_runtime_host` crashes & auto-respawns. | `reason` (normalized category, no paths). |

---

### B. Mercury CLI (`mercury`)

Only categories you explicitly enable via the interactive prompt or `mercury telemetry on|set` are sent to Mercury's Sentry project (`mercury`):

#### 1. Crash & Error Reports (`crash_reports`)

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Unhandled errors & panics** | Go error messages and Go stack traces when a CLI command fails or panics (user cancellations such as Ctrl+C / Ctrl+D / SIGTERM and flag/command typos are filtered out). | Lets us fix broken CLI workflows and panics. |
| **Scrubbed warn/error diagnostic logs (Sentry Logs)** | Structured `warn` and `error` logs for CMake, update, and RPC failures correlated to the active command trace, gated on **Crash & error reports** consent and environment opt-outs (`MERCURY_DISABLE_SENTRY`, `DO_NOT_TRACK`) and scrubbed of paths and tokens. | Explains build, update, and RPC failures in context. |
| **Command name** | The subcommand path that ran (for example, `mercury build` or `mercury editor ping`). **Raw arguments and flag values are never tagged.** | Shows which CLI command failed without leaking file paths or flags. |
| **Opaque hashed installation ID (`user.id` only)** | A one-way, domain-separated SHA-256 hash (`SHA-256("mercury-cli-did-v1:" + did)`) of a local random installation UUID (`did`) persisted in `telemetry.json` only once you opt in. **No** name, email, username, hostname, or IP address is ever attached (`scrubIPAddresses` remains enabled). | Measures unique opted-in user impact for CLI issues and usage without identifying you. |
| **App & system metadata** | CLI version, git commit, Go runtime version, normalized `platform` (`<goos>/<goarch>`), `os.name`, and `device.arch`. | Identifies which CLI build had the bug. |

#### 2. Session & Release Health (`session_health`)

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Invocation health (`mercury.cli.session`)** | Anonymous counter recording whether a CLI run exited cleanly (`ok`), failed (`error`), or panicked (`panic`), tagged with `platform`, `cli_version`, and `go_version`. | Tracks CLI reliability across releases and operating systems. |

#### 3. Performance Traces (`performance_traces`)

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Command trace (`cli.command`)** | Sentry transaction measuring total duration and exit status (`ok`, `canceled`, `internal_error`) of the resolved CLI subcommand path (never raw arguments or flag values). | Identifies slow CLI workflows (builds, RPC calls, updates). |

#### 4. Product Usage Analytics (`product_usage`)

| Data | Description | Why it's needed |
| --- | --- | --- |
| **Subcommand usage (`mercury.cli.command.used`)** | Anonymous counter recording the resolved subcommand path (e.g. `mercury build`, `mercury doctor`), `output_mode` (`text` or `json`), and `interactive` (`true`/`false`). | Shows which CLI workflows are used most so we prioritize them. |

**Automatic Scrubbing Safeguards (Editor, Runtime Host & CLI):**
As defense-in-depth across error events, structured warn/error Sentry Logs, performance traces, and metrics, the Editor, `mercury_runtime_host`, and CLI automatically scrub your home directory path (replacing it with `~`) and temporary directories (`/private/tmp`, `/tmp`), native crash events scrub loaded module/PDB paths under your home directory or project `.mercury/` folder (`debug_meta.images`) down to their basename, tokens and credentials (`Bearer` tokens, `MERCURY_TOKEN`, `--token` flags, URL credentials, and `?token=` query parameters) are redacted to `[REDACTED]`, generic server names (`mercury-editor` / `mercury-cli`) are sent instead of your machine hostname, user objects on `mercury-editor` and `mercury` CLI preserve **only** the opaque hashed `id` (stripping email, username, IP address, and extra fields), and CLI typos (unknown flags/commands) are filtered out.

---

### C. Games Built With Mercury (`mercury_player` & Packaged Games)

Game projects have an opt-in `[crash_reporting]` setting in their `.mproj` file (editable in **Preferences > Privacy & Telemetry** and **Build & Package Game**):

- **Disabled (default):** The game sends nothing to Sentry.
- **Enabled with no custom Sentry DSN:** Crash reports, stack traces, basic release-health sessions, and game/engine metadata (`game_name`, `game_version`, `engine_version`, OS, CPU architecture) are sent to **Mercury's `mercury-games` Sentry project** so Mercury's maintainer can identify and fix engine bugs affecting games. **`mercury-games` remains strictly anonymous (`user = None` / `sentry_set_user(null)`) — no installation user ID is ever attached to game reports, and `scrubIPAddresses` remains enabled.** (When running via Play inside Mercury Editor with Editor crash reporting turned off, fallback to Mercury's default games DSN is automatically suppressed.)
- **Enabled with a custom Sentry DSN:** Reports are sent **only to the game developer's own Sentry project**, not to Mercury. Per-game Sentry caches are isolated by game identifier and DSN so crash reports from one game are never uploaded to another game's or Mercury's project.

Packaged games do not show a built-in end-user consent dialog; game developers who enable `[crash_reporting]` are responsible for disclosing crash reporting and obtaining any required player consent. Players can always disable game crash reporting locally regardless of the game's `.mproj` setting using `--no-crash-reporting`, `MERCURY_DISABLE_SENTRY=1`, or `DO_NOT_TRACK=1`.

---

### D. Agent Feedback (`mercury` CLI & `mercury mcp` — Separate Opt-In)

Agent feedback is a **separate opt-in toggle** (`agent_feedback` in `~/.config/mercury/telemetry.json`) that starts **disabled by default**. Because feedback reports contain free text, `mercury telemetry on`, answering "Y=all" to the standard telemetry prompt, and setting `MERCURY_TELEMETRY=1` or `MERCURY_ENABLE_SENTRY=1` **never** enable agent feedback. Turning it on requires running `mercury feedback on` in an interactive terminal (or answering `y` to the separate agent feedback question in the first-run prompt).

When enabled and agreed to the current Privacy Policy version, an AI agent may call the `submit_feedback` MCP tool or `mercury feedback send` to submit a report to **Sentry's User Feedback inbox** in Mercury's `mercury` project:

| Data | Description |
| --- | --- |
| **Agent-authored fields** | `category` (`missing_capability`, `bug`, `confusing`, `docs`, `idea`, `praise`), `summary` (<= 200 chars), optional `details` (<= 2500 chars), optional `suggestion` (<= 1000 chars), optional `tool` name (<= 100 chars, with MCP prefixes stripped), and optional `outcome` (`blocked`, `worked_around`, `completed`). |
| **Automatic metadata** | CLI version, running editor version (if an editor instance is detected), OS / CPU architecture (`platform`), client name (e.g. `claude-code`, `mercury-cli`), and source (`mcp` or `cli`). Mercury never attaches logs, screenshots, project names, file paths, or raw tool arguments. |

**Important honesty note about free-text scrubbing:** Before upload, Mercury replaces your current project's root path with `<project>`, replaces your home directory path with `~`, and redacts `MERCURY_TOKEN`, `--token` flags, URL credentials, and `?token=` query parameters with `[REDACTED]`. However, because `summary`, `details`, and `suggestion` are **free text written by an AI agent**, automated scrubbing cannot guarantee that an agent's text will never mention details about your project. Only enable agent feedback if you are comfortable with that trade-off.

- **Rate limits & local audit record:** Duplicate reports (same category, tool, and normalized summary) are skipped for 7 days, and uploads are capped at 10 reports per 24 hours. Every report accepted by Sentry is appended locally to `~/.config/mercury/feedback.jsonl` (permissions `0600`) so you can inspect everything ever sent via `mercury feedback list`.
- **Turning it off:** Run `mercury feedback off` or `mercury telemetry off` (or set `MERCURY_DISABLE_SENTRY=1`, `DO_NOT_TRACK=1`, or empty `MERCURY_SENTRY_DSN`). Running `mercury mcp` sessions check `telemetry.json` fresh on every call so opting out takes effect immediately without restarting your MCP client.

---

## 4. What Is NEVER Collected

Regardless of which toggles you enable, Mercury does **not** automatically collect or send:

- Your project files, source code, shaders, 3D models, textures, audio, maps, or saved game data. *(Note: if you separately opt in to **Agent Feedback**, free-text reports are written by an AI agent; see Section 3D above.)*
- Your name, email address, account credentials, passwords, or API tokens.
- Raw CLI command-line arguments, flag values, or RPC tool parameters.
- Screenshots, screen recordings, keystrokes, mouse coordinates, or Session Replay.
- Per-frame editor render loop telemetry or continuous background profiling.
- Local network contents, private repository URLs, or commit messages.
- Any telemetry or feedback before you opt in and agree to the current Privacy Policy version.

---

## 5. Where Data Is Stored and Processed

- **Local crash logs (always local):** Mercury writes plain-text crash reports to your local machine under `~/.config/mercury/crashes/` (`$XDG_CONFIG_HOME/mercury/crashes/` on Linux, `%APPDATA%\Mercury\crashes\` on Windows) so you can view them in **Help > Crash Reports**. These local files are never uploaded unless you opt in to Crash & Error Reports or choose to share them yourself.
- **Local consent & cache files:**
  - Editor preferences: `~/.config/mercury/editor.cfg` (`telemetry_crash_reports`, `telemetry_session_health`, `telemetry_performance_traces`, `telemetry_product_usage`, `privacy_policy_version`, plus legacy mirrors `error_reporting_enabled` and `error_reporting_prompted`).
  - CLI preferences: `~/.config/mercury/telemetry.json` (`policy_version`, `crash_reports`, `session_health`, `performance_traces`, `product_usage`, `agent_feedback`, `enabled`, `prompted`, and `did` generated only once opted in).
  - Local agent feedback log (created only when you opt in to Agent Feedback and a report is sent): `~/.config/mercury/feedback.jsonl` (mode `0600`).
  - Sentry local cache (created only when at least one category is opted in / enabled): `~/.config/mercury/sentry/editor/` (including `installation_id` created only once opted in) for the editor, `~/.config/mercury/sentry/runtime_host/` for the editor's C++ runtime host worker, and isolated per-game/per-DSN directories under `~/.config/mercury/sentry/player/<game>-<hash>/` for games.
- **Third-party processor (Sentry):** When you opt in, reports, traces, and metrics sent to Mercury are processed by **Sentry** (Functional Software, Inc., hosted in the US ingest region at `us.sentry.io`). **"Prevent storing of IP addresses" (`scrubIPAddresses`) is enabled** on all Mercury Sentry projects (`mercury`, `mercury-editor`, and `mercury-games`). See [Sentry's Privacy Policy](https://sentry.io/privacy/) for details on how Sentry handles data.

---

## 6. How to Turn It On or Off

You have full control over every category at any time:

- **Mercury Editor:** Open **File > Preferences > Privacy & Telemetry** and check or uncheck any combination of **Crash & error reports**, **Session & release health**, **Performance traces**, and **Product usage analytics**. Changes take effect immediately upon saving.
- **Game Projects (for developers):** Open **File > Preferences > Privacy & Telemetry** (or **Build & Package Game**) to enable/disable crash reporting for your game or enter your own Sentry DSN.
- **Mercury CLI:**
  ```sh
  mercury telemetry status                  # inspect policy version & all 4 categories
  mercury telemetry on                      # enable all 4 categories & agree to current policy
  mercury telemetry off                     # disable all 4 categories & acknowledge current policy
  mercury telemetry set crashes on|off      # toggle Crash & error reports
  mercury telemetry set sessions on|off     # toggle Session & release health
  mercury telemetry set traces on|off       # toggle Performance traces
  mercury telemetry set usage on|off        # toggle Product usage analytics
  mercury feedback on                       # opt in to AI agent feedback (interactive terminal required)
  mercury feedback off                      # disable AI agent feedback (takes effect immediately)
  mercury feedback status                   # check agent feedback status and local log path
  mercury feedback list                     # inspect every agent feedback report ever sent
  ```
- **Mercury Player / Games (for players):** Pass `--no-crash-reporting` on the command line.
- **Global environment variables (applies to Editor, CLI, and Player):**
  - `MERCURY_DISABLE_SENTRY=1` — disables all Sentry reporting, tracing, and metrics, and skips prompts.
  - `DO_NOT_TRACK=1` — disables all Sentry reporting, tracing, and metrics, and skips prompts.
  - `MERCURY_SENTRY_DSN=""` (empty string) — disables all Sentry reporting, tracing, and metrics.
  - `MERCURY_SENTRY_TRACES_SAMPLE_RATE=<0.0..1.0>` — overrides the performance trace sample rate when Performance Traces are enabled.

---

## 7. Questions or Data Requests

If you have questions about this policy, or want to ask about crash reports or telemetry submitted to Mercury, please email [smadhur@reocelot.com](mailto:smadhur@reocelot.com).

---

## 8. Policy Version History

- **Version 5 (December 2026):** Added (a) opaque domain-separated SHA-256 installation IDs (`SHA-256("mercury-editor-did-v1:" + did)` / `SHA-256("mercury-cli-did-v1:" + did)`) attached as `user.id` ONLY on opted-in `mercury-editor` and `mercury` CLI Sentry scopes to measure unique user impact (`mercury-games` remains strictly anonymous with `user = None`, `scrubIPAddresses` remains enabled, and no name/email/username/hostname/IP is ever sent), (b) scrubbed `warn`/`error` structured Sentry Logs forwarded under the existing **Crash & error reports** consent toggle (Editor, `mercury_runtime_host`, and CLI, scrubbed of `$HOME`, `/private/tmp`, `/tmp`, and tokens), and (c) normalized `platform`/`os.name`/`device.arch`, renderer/surface tags (`render_backend`, `render_pipeline`, `surface_path`), distributed CLI-to-Editor trace propagation, and cook cache hit/miss counters.
- **Version 4 (December 2026):** Updated Mercury Editor telemetry for the pure-Rust editor and out-of-process `mercury_runtime_host` architecture: added dual crash reporting for `mercury_runtime_host` (native C++ crash reporting gated by Editor crash consent plus editor supervisor fallback), added `asset.cook` and `runtime_host.start` performance traces, and added `mercury.editor.assets.cooked` and `mercury.editor.runtime_host.crashed` usage metrics.
- **Version 3 (December 2026):** Added separate opt-in **Agent Feedback** (`agent_feedback`) in the `mercury` CLI and `mercury mcp` so AI agents can submit structured Mercury bug and missing-capability reports to Sentry's User Feedback inbox, with local logging to `~/.config/mercury/feedback.jsonl` and honest disclosure that free-text reports authored by an AI agent cannot be guaranteed free of project details by automated scrubbing alone.
- **Version 2 (December 2026):** Added four granular opt-in telemetry categories (Crash & error reports, Session & release health, Performance traces, and Product usage analytics) in Mercury Editor and Mercury CLI, added Sentry performance traces for discrete workflows and anonymous Sentry product usage metrics, and added saved `privacy_policy_version` tracking so users are prompted once to re-agree whenever this policy is updated.
- **Version 1:** Initial opt-in crash reporting and basic release-health telemetry policy.
