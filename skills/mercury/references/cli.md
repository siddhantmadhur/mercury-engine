# Mercury CLI & Editor gRPC Reference

Global flags on every `mercury` command:
- `--json` — machine-readable JSON output
- `-i` / `--interactive` — prompt for omitted flags
- `--non-interactive` — never prompt; use defaults (recommended in scripts/agents)

Editor-targeting flags on `mercury editor <subcommand>`:
- `--project <name-or-path>` — select a specific running editor
- `--pid <pid>` — target by editor PID
- `--endpoint <url>` / `--token <bearer>` — direct gRPC connection
- `--client <name>` — client identity recorded in Agent Activity and undo history (or set `MERCURY_CLIENT`; auto-detects common coding agents)
- `--timeout <duration>` — override per-call deadline (e.g. `60s`)
- `--background` — run long-running calls (`build`, `package`, `play test|profile|inspect|record`, `light-probes bake`, `script new`, or `call`) as a background job and return its `job_id` immediately

## Standalone / Offline Commands

| Command | Purpose |
|---|---|
| `mercury new <name> [--2d\|--3d] [--dir <path>]` | Scaffold a new layout-v2 Mercury project |
| `mercury build [dir-or-mproj] [--config debug\|release]` | Compile a C++ game project from the terminal |
| `mercury test [dir-or-mproj] [--filter ...] [--junit out.xml]` | Run saved `.mtest` gameplay test suites headlessly |
| `mercury package [--target macos\|player\|linux\|web\|editor]` | Package a release build (macOS `.app`, Linux, Web, or editor) |
| `mercury editor [project.mproj] [-d]` | Launch Mercury Editor (or Project Launcher) |
| `mercury mcp [--tools=full\|search]` / `mercury mcp configure <client>` | Run stdio MCP server or register it in an agent client |
| `mercury examples search <query>` / `show <id>` | Search official example C++ & asset snippets offline |
| `mercury feedback on\|off\|status\|list\|send` | Opt-in agent defect/gap feedback reporting |
| `mercury bench [dir-or-mproj]` | Run map benchmarks with profiling & captures |
| `mercury flamegraph <input>` | Generate HTML/SVG flamegraphs from profiles |
| `mercury migrate [dir-or-mproj]` | Migrate legacy layout-v1 projects to v2 |
| `mercury update [--check] [--component all\|cli\|editor\|sdk]` | Install or update prebuilt binaries from releases |
| `mercury versions` / `mercury version` | List published releases / print CLI version |
| `mercury doctor` | Check CMake, Ninja, SDK, and running editors |
| `mercury setup [--web] [--dry-run]` | Install system build dependencies (source builds) |
| `mercury sdk list\|versions\|install\|use\|link-editor\|env` | Manage installed Mercury C++ SDKs |
| `mercury skill install\|uninstall\|list\|show` | Manage global Agent Skills for coding agents |
| `mercury telemetry ...` | View or configure crash/usage telemetry |

## Live Editor Discovery & Introspection (Read-Only)

Use these to query anything about the running editor, project, scene, schemas, or C++ SDK:

| Command | Purpose |
|---|---|
| `mercury editor list` | List all running Mercury Editor instances |
| `mercury editor ping` / `info` | Verify connection and RPC server metadata |
| `mercury editor state` | Open project, active map, selection, camera, console summary, `build.trusted` |
| `mercury editor tools [name]` | List every available RPC tool or inspect one tool's JSON schema |
| `mercury editor call <tool> [json\|@file\|-]` | Invoke any RPC tool directly with raw JSON arguments (supports `--background`) |
| `mercury editor batch <json\|@file\|->` | Chain multiple RPC tools in one call with `{"$from": "..."}` references |
| `mercury editor jobs list\|get\|wait <id>` | List, inspect, or wait (`--max-secs 50`) for background RPC jobs (10-minute retention) |
| `mercury editor checkpoint create\|list\|restore` | Snapshot or restore Git-backed projects via `refs/mercury/checkpoints/<n>` (`restore` requires `--yes` non-interactively) |
| `mercury editor project structure` | All project files grouped by kind (`res://` paths) |
| `mercury editor project schema` | Full JSON schema for every component, script, and asset type |
| `mercury editor schema [Type]` | List all component/asset types or inspect one type's fields, defaults, enums |
| `mercury editor api search <query> [--limit N]` | Search public SDK C++ headers for symbols & doc comments |
| `mercury editor api get <Symbol>` | Read exact C++ API signature, header, and docs (`mercury://api/<Symbol>`) |
| `mercury editor resources list` | List all `mercury://` resources and URI templates |
| `mercury editor resources read <uri>` | Read any resource (`mercury://project/...`, `mercury://api/...`, `mercury://asset/...`, `mercury://guides/cpp`) |
| `mercury editor guides [cpp]` | Print live project/C++ guide markdown to stdout (read-only) |
| `mercury editor console [-f]` | Read or stream editor Console output |
| `mercury editor crashes` | Inspect recent crash reports |
| `mercury editor panel ...` | Inspect or toggle editor panels |
| `mercury editor profile ...` | Inspect editor/runtime frame profiler timings |

## Scene, Assets & Authoring

Write/Exec commands require **Allow Scene Edits** in **File > Preferences > CLI / gRPC**.

| Command | Purpose |
|---|---|
| `mercury editor scene find [--name '...']` | Query nodes in the open map |
| `mercury editor scene get <path>\|--uid N` | Inspect a node and all its components |
| `mercury editor scene apply [--dry-run] ...` | Atomically apply a batch of scene operations; returns post-state `nodes` and `deleted` uids (opt out with `return_state: false`) |
| `mercury editor scene save` | Save the open map to disk and verify disk contents (`verified`, `bytes`) |
| `mercury editor scene wire-event ...` | Wire/clear reflected `Event` callbacks on a component |
| `mercury editor prefab ...` | Create/instantiate/inspect `.mprefab` assets |
| `mercury editor spatial ...` | Edit-mode OBB spatial queries (not runtime physics) |
| `mercury editor assets list [--glob '...']` | List assets (default cap 100 — pass `--glob` on large projects) |
| `mercury editor assets inspect <res_path>` | Read a parsed `.masset`/asset file |
| `mercury editor assets write <res_path> ...` | Create or update a `.masset` (validated against live schema; returns reloaded `stored` asset) |
| `mercury editor script new <Name> --kind ... [--build]` | Scaffold `cpp_behaviour`, `cpp_system`, or `cpp_editor_system` |
| `mercury editor build` | Compile project C++ code and refresh script schemas |
| `mercury editor validate` | Validate every project file through engine loaders |
| `mercury editor input show\|create-file\|add-map\|add-action\|add-binding\|add-composite\|set-header` | Manage `.minput` action maps and generated `GameInput` C++ header |
| `mercury editor map create\|open\|set-main` | Create, switch, or set the project's main `.mmap` |
| `mercury editor settings update ...` | Update `.mproj` project settings (reloads `.mproj` and returns `stored` per key) |
| `mercury editor ui ...` | Inspect or preview `.uxml`/`.uss` UI documents |
| `mercury editor animator ...` | Inspect or edit `.manim` animator controllers |
| `mercury editor light-probes ...` | Bake or inspect room-capture light probes / GI |
| `mercury editor package --target macos\|web [--zip]` | Package the open project |

## Playtesting & Visual Verification

| Command | Purpose |
|---|---|
| `mercury editor capture -o shot.png [--detail low\|medium\|high\|max]` | Capture editor viewport (default `low` = 672×378; use higher detail only for small text) |
| `mercury editor play start [--save] [--paused]` | Start Play in a separate process (pass `--paused` to freeze after frame 1 for step-by-step control) |
| `mercury editor play status` | Check `frames`, `sim_frames`, `sim_time`, `fps`, `paused`, `held_keys`, `cursor`, `map_loading` |
| `mercury editor play logs [--follow]` | Read game stdout/stderr (silent while a healthy game is idle) |
| `mercury editor play pause` / `resume [--restore-user-input]` | Freeze or unfreeze the running simulation clock (pass `--restore-user-input` on resume to hand control back to the human) |
| `mercury editor play step [--duration S \| --frames N] [--input "..."] [--node Path] [-o frame.png]` | Atomic live agent turn: ignores physical user input by default, applies inputs, steps deterministically at `--fixed-fps 60`, auto-pauses, and returns screenshot + telemetry + optional state dump |
| `mercury editor play control` | Persistent JSON-lines live control loop over stdin/stdout (single warm gRPC connection) |
| `mercury editor play input "<cmd>"` | Send live input (`press`, `release`, `tap`, `hold`, `mouse`, `move`, `click`, `look`, `scroll`, `type`, `pad`, `release_all`, `wait map`) |
| `mercury editor play dump` | Dump live world transforms, rigidbodies, reflected script fields, and UI text |
| `mercury editor play reload status\|asset\|script` | Live hot-reload watcher status, asset reload (`[res://path]\|--all`), or C++ module reload (`--dylib`, `--build-arg`) |
| `mercury editor play tune get\|set\|material\|overrides` | Live-edit running entity fields, `.masset` materials (`--persist`), and `list\|revert\|revert-all\|commit` overrides |
| `mercury editor play capture [--width W --height H] -o frame.png` | Capture next Play frame as PNG (optional GPU resize) |
| `mercury editor play record ...` | Record a 30 fps H.264 MP4 gameplay clip via `ffmpeg` |
| `mercury editor play stop` | Stop the running Play session |
| `mercury editor play inspect --frames N` | Run headlessly for 1–3600 frames with optional input script (`dump`, `dump_input`, `assert_gamepad`, `capture`); keep script output paths inside the project root (use `.mercury/tmp/` for transient artifacts) |
| `mercury editor play test` / `play profile` | Run headless gameplay tests or simulation frame profiling (supports `--background`) |

Run `mercury <command> --help` for exact flags on any subcommand.
