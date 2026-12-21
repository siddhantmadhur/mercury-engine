# CLI Guide {#cli_guide}

[TOC]

`mercury` is a single Go binary that installs build dependencies, manages SDK versions, opens the
desktop editor, controls running editors over a local authenticated gRPC socket, compiles C++
projects, and packages releases.

## Install {#cli_install}

Install `mercury` on macOS (Apple Silicon) or Fedora Linux (`x86_64`):

```sh
curl -fsSL https://reocelot.com/mercury/install.sh | bash
```

The script fetches the latest release from GitHub Releases, verifies its SHA-256 digest against
`SHA256SUMS`, and installs `mercury` into `~/.local/bin` without requiring `sudo` (automatically
updating your shell profile if needed). Pin a version or override the install directory:

```sh
curl -fsSL https://reocelot.com/mercury/install.sh | bash -s -- 1.0.6
curl -fsSL https://reocelot.com/mercury/install.sh | INSTALL_DIR="$HOME/bin" bash
```

Prebuilt binaries are also published on
[Latest Releases](https://github.com/siddhantmadhur/mercury-engine/releases/latest). After
installing the CLI, install the prebuilt Editor and SDK with `mercury update` (you do not need to
clone or build the engine from source):

```sh
mercury update                 # install or update CLI, Editor, and SDK from GitHub Releases
mercury update --check         # check for updates without modifying files
mercury versions               # list published releases from GitHub
mercury doctor                 # verify required build tools and SDKs are present
```

Only run `mercury setup` if you need to install system build dependencies (compilers, CMake, Ninja)
or plan to build the engine from source.

### Installing from a local checkout {#cli_update_local}

When working on an untagged branch, build, package (a `.app` bundle on macOS or staged directory on
Linux), and install directly from the local repository:

```sh
mercury update --local                                             # build, package, and install CLI, SDK, and Editor
mercury update --local --component editor                          # package and install only Mercury Editor
mercury update --local --component editor --app-dir ~/Applications/Mercury-Dev.app
mercury update --local --skip-build                                # repackage from existing build/release binaries
mercury update --local --check                                     # print resolved dev version and target paths
```

## Interactive Mode {#cli_interactive}

Commands with multiple options (`mercury editor package`, `mercury sdk install`, `mercury update`,
`mercury setup`, `mercury editor capture`) prompt for missing values when run in an interactive
terminal without flags.

- Pass `-i` / `--interactive` to prompt for any omitted flags.
- Pass `--non-interactive` or `--json` in scripts and CI to skip all prompts and use defaults.

## Open a Project {#cli_editor_launch}

```sh
mercury editor                          # open the Project Launcher
mercury editor path/to/game.mproj       # open a specific project
```

## Control a Running Editor {#cli_editor_commands}

While an editor instance is running, `mercury editor <command>` connects to it automatically when
invoked inside the project directory:

```sh
mercury editor state                    # open project, active map, and selection
mercury editor build                    # compile C++ scripts and refresh schemas
mercury editor play start               # start a Play session
mercury editor capture -o shot.png      # save a screenshot of the viewport
mercury editor console -f               # stream console output
```

Command groups:

| Area | Commands |
|---|---|
| Scenes and maps | `scene`, `map`, `prefab`, `spatial` |
| Assets, UI, and input | `assets`, `ui`, `input`, `animator`, `settings` |
| Scripts and builds | `script`, `build`, `validate`, `api`, `guides` |
| Playtesting | `play` (`start`, `stop`, `input`, `dump`, `capture`, `record`, `inspect`) — scripted `capture`, `dump`, and `dump_input` paths stay strictly inside the project root (use `.mercury/tmp/` for transient outputs); `assert_gamepad` exits non-zero on mismatch |
| Debugging | `capture`, `console`, `panel`, `profile`, `crashes`, `light-probes` |
| Project inspection & batching | `project` (`structure`, `schema`), `resources`, `batch`, `jobs`, `checkpoint` |

Pass `--help` to any subcommand for its flags, and `--json` for machine-readable output. When
multiple editor windows are open, select one with `--project <name>`.

## Coding Agents {#cli_agents}

Mercury lets you bring your own coding agent (Claude Code, Codex, Cursor, Claude Desktop, Gemini
CLI, Antigravity, VS Code) via **MCP** (`mercury mcp`), the **CLI** (`mercury editor ...`), and the
[Agent Handoff Guide](https://github.com/siddhantmadhur/mercury-engine/blob/main/HANDOFF.md).

Register Mercury's stdio MCP server in your client, or install the bundled agent skill globally:

```sh
mercury mcp configure claude-code       # also: codex, cursor, claude-desktop, vscode (--dry-run, --tools=search)
mercury mcp [--tools=full|search]       # run the stdio MCP server directly
mercury skill install                   # install SKILL.md + references/ globally for detected agents
mercury skill list                      # inspect installed agent skill locations
mercury skill show [cpp|cli|formats]    # print embedded reference docs offline
mercury examples search "jump" --json   # search indexed official example snippets offline
mercury test ./my_game --junit out.xml  # run saved .mtest gameplay tests headlessly in CI
```

### Opt-In Agent Feedback {#cli_agent_feedback}

Let coding agents report Mercury bugs, missing capabilities, or doc gaps directly to Sentry's User Feedback inbox (strictly opt-in, separate from `mercury telemetry on`, and works even when the editor is not running):

```sh
mercury feedback on                       # opt in (interactive terminal required)
mercury feedback off                      # opt out immediately (including active `mercury mcp` sessions)
mercury feedback status                   # inspect opt-in state and local log path
mercury feedback list                     # view every report ever sent (~/.config/mercury/feedback.jsonl)
mercury feedback send --category missing_capability --summary "..." --dry-run
```

While an editor is running, agents can query anything about the project, scene, schemas, or SDK on
demand:

```sh
mercury editor state --json             # open project, active map, selection, build/trust state
mercury editor project structure --json # project files grouped by kind
mercury editor schema [Type] --json     # built-in and reflected C++ component/asset schemas
mercury editor api search Behaviour     # search SDK headers
mercury editor api get Behaviour        # read an exact C++ API signature and doc comment
mercury editor tools --json             # list available editor tools and JSON schemas
mercury editor resources list --json    # list mercury:// resources and URI templates
```

Scene edits over gRPC require **Allow Scene Edits** in **File &gt; Preferences &gt; CLI / gRPC**.

## Build and Package {#cli_package}

Build a C++ game project without opening the editor:

```sh
mercury build ./my_game
mercury build ./my_game --config release
```

Package a release build interactively or with explicit flags:

```sh
mercury package                                # interactive packaging prompts
mercury editor package --target macos --zip    # macOS .app bundle
mercury editor package --target linux --zip    # Linux tarball
mercury editor package --target web            # WebAssembly build
```

## Manage SDKs {#cli_sdk}

C++ projects compile against a %Mercury SDK. Install a published version, link the SDK bundled with
Mercury Editor, or inspect active SDK paths:

```sh
mercury sdk versions              # list published SDK versions
mercury sdk install               # pick a version interactively
mercury sdk install 1.0-rc.3      # install a specific version
mercury sdk list                  # list installed SDKs
mercury sdk use                   # switch active SDK (or pass <version>)
mercury sdk link-editor           # link the SDK bundled inside Mercury Editor
mercury sdk env                   # print export MERCURY_SDK=...
```

---

Next: @ref editor_guide
