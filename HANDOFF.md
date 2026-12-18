# Mercury Engine — AI Agent Handoff Guide

Give this document to an AI coding agent (Claude Code, Codex, Cursor, Claude Desktop, Gemini CLI, VS Code, or any MCP/shell-capable agent) when working on a Mercury Engine game project.

Mercury does **not** bundle a built-in chat panel or host any LLM keys. Instead, you use your own agent externally via **MCP** (`mercury mcp`), the **CLI** (`mercury editor ...`), and the live project guides (`get_agent_guides` / `mercury://guides/*`).

---

## 1. What Mercury Is

Mercury is an open-source (MPL-2.0) C++20 game engine, desktop editor, and CLI:

- **Rendering:** bgfx (Metal on macOS, Vulkan on Linux and Windows, WebGL2 on WebAssembly exports), with a deferred pipeline for desktop and Forward+ for desktop and Web
- **Physics:** Jolt Physics
- **Scene / Math:** EnTT + GLM
- **UI:** Yoga flexbox + tinyxml2 (`.uxml` / `.uss`)
- **Audio:** miniaudio
- **Scripting:** Native C++20 (`Mercury::Behaviour`, `Mercury::System`, `EditorExtension`) compiled via CMake + Ninja, with safe lifetime-checked refs (`BehaviourRef<T>`, `ComponentRef<T>`, `AssetHandle<T>`) and live hot-reload (`MERCURY_HOT_RELOAD=1`) for assets, property tuning, and reloadable C++ script modules

A Mercury project is a directory containing a `.mproj` file (layout v2):

```text
<name>.mproj                Project settings (name, main map, window, physics, build target)
Content/Maps/*.mmap         Maps (node tree + components, TOML format 2)
Content/Materials/*.masset  Materials and physics materials (TOML format 2)
Content/Assets/*            Models, textures, audio, prefabs (.mprefab), animators (.manim)
Content/Interface/*         UI Toolkit .uxml documents and .uss stylesheets
Content/Input/*.minput      Input action maps (generates Source/Generated/game_input.h)
Source/*.h, Source/*.cc     C++ gameplay Behaviours and runtime Systems
Extensions/*.h, *.cc        Optional C++ editor extensions
Tests/*.mtest               Saved headless gameplay tests runnable via `mercury test`
.mercury/                   Generated build/schema/activity caches (git-ignored, do not edit)
```

---

## 2. Install & Connect Your Agent

### Install Mercury CLI, Editor, and SDK

```sh
# Install the `mercury` CLI (~/.local/bin, no sudo)
curl -fsSL https://reocelot.com/mercury/install.sh | bash

# Install or update prebuilt CLI, Editor, and SDK
mercury update --component all --non-interactive
mercury doctor --json

# Install the version-matched agent skill globally (for Claude Code, Codex, Cursor, Gemini, etc.)
mercury skill install
```

### Option A: Connect via MCP (Recommended for IDE & Desktop Agents)

`mercury mcp` is a thin stdio MCP server generated directly from Mercury's 61-tool catalogue. It exposes all editor tools (with `readOnlyHint` / `destructiveHint` annotations), inline PNG captures, `mercury://` resources, and live project guides as MCP prompts, and connects lazily to the running editor on every call (so restarting the editor never breaks your session).

Register Mercury automatically in your client:

```sh
mercury mcp configure claude-code      # ~/.claude.json (pass --project for .mcp.json)
mercury mcp configure codex            # ~/.codex/config.toml
mercury mcp configure cursor           # ~/.cursor/mcp.json
mercury mcp configure claude-desktop   # Claude Desktop config
mercury mcp configure vscode           # .vscode/mcp.json
```

Useful flags:

- `--dry-run` — preview the merged config without writing to disk.
- `--force` — overwrite an existing `mercury` entry (refused by default).
- `--tools=full` (default) — expose all 61 tools directly.
- `--tools=search` — expose 3 compact meta-tools (`list_tool_groups`, `describe_tool`, `call_tool`) to minimize context token usage.
- `--tool-groups=scene,assets,play` / `--exclude-tool-groups=package` — filter exposed groups (`scene`, `assets`, `scripts`, `play`, `test`, `debug`, `docs`, `package`).
- `--max-call-secs=50` — wait up to N seconds on long-running tools while sending MCP progress notifications before handing back a background `job_id` to poll with `wait_job`.

### Option B: Connect via CLI over gRPC (Terminal / Shell Agents)

While Mercury Editor is open (`mercury editor path/to/game.mproj -d`), any `mercury editor ...` command auto-discovers the running instance from the project directory (use `--project <name>` or `--pid <pid>` if multiple editors are open). Always pass `--json --non-interactive` when automating:

```sh
mercury editor state --json
mercury editor tools --json
mercury editor guides --json
```

Pass `--client <name>` (or set `MERCURY_CLIENT`) to tag your calls in the editor's **Agent Activity** panel and `.mercury/agent-activity.jsonl`. MCP clients automatically send their `clientInfo.name`.

---

## 3. Permissions, Safety & Review Mode

Never attempt to bypass human permission gates:

1. **Allow Scene Edits:** Write and Exec tools require **File > Preferences > CLI / gRPC -> Access Mode: Allow Scene Edits**.
2. **Per-Client Consent Scopes:** The first call from an unknown client name prompts the user in Mercury Editor to grant **Read only**, **Assets & scripts**, **Full**, or **Deny** for the current project. If a call returns `waiting for the user to approve <client> in Mercury Editor`, pause and ask the user to approve it. *(Note: this is local user consent, not an OS security boundary — the local bearer token file is readable by the same OS user.)*
3. **Review Mode:** When **Review Agent Edits (Plan Mode)** is enabled, `apply_scene_operations` and `create_or_update_asset` show a before/after **Review card** in the editor. Rejecting returns `{"rejected": true, "note": "..."}` with the project untouched; honor the user's note.
4. **C++ Project Trust:** Building or playing C++ projects requires the user to trust the project once via **Project > Trust Project…** (check `build.trusted` in `get_editor_state`).
5. **Activity Log, Undo & Checkpoints:**
   - Every RPC call is recorded in `.mercury/agent-activity.jsonl` and shown in the editor's **Agent Activity** tab (right dock alongside Inspector).
   - Scene undo steps are tagged by client so the user can revert an entire agent session cleanly if no human edits intervened.
   - On Git-backed projects, snapshot before large edits with `manage_checkpoints` (`mercury editor checkpoint create --label "..."`). Checkpoints use `refs/mercury/checkpoints/<n>` without touching the working tree.
   - If a native OS file dialog is open in the editor, RPC calls fail fast with `editor is showing a modal dialog: <title>` instead of hanging.

---

## 4. Query Everything Live or Offline (Never Guess)

### Live Editor Queries (CLI / MCP)

| Need | CLI Command | RPC / MCP Tool or Resource |
|---|---|---|
| Open project, map, selection, camera, trust state | `mercury editor state --json` | `get_editor_state` |
| Live project handoff guide (map, inputs, layers, tags) | `mercury editor guides --json` | `get_agent_guides` / `mercury://guides/AGENTS.md` |
| All tools & exact JSON parameter schemas | `mercury editor tools --json` | `ListTools` / `describe_tool` |
| All project files by kind (`res://...`) | `mercury editor project structure --json` | `mercury://project/structure` |
| Built-in & reflected C++ component/asset schemas | `mercury editor schema [Type] --json` | `get_component_schema` / `mercury://project/schema` |
| Search or fetch C++ SDK header signatures | `mercury editor api search <q>` | `search_api` / `mercury://api/{symbol}` |
| Search official example C++ & asset snippets | `mercury examples search <q> --json` | `search_examples` / `mercury://examples/{id}` |
| Find or inspect scene nodes & components | `mercury editor scene find --json` | `find_nodes`, `get_node` |
| Read editor Console logs or crash reports | `mercury editor console --json` | `read_console`, `get_crash_reports` |

### Offline Commands (No Running Editor Needed)

```sh
mercury skill show [SKILL.md|cpp|cli|formats]      # Built-in Mercury reference docs
mercury examples search "CharacterController jump" # Search indexed example snippets offline
mercury examples show <snippet-id>                 # Print a full working snippet
mercury build ./MyGame [--config debug|release]    # Build C++ game executable
mercury test ./MyGame [--filter ...] [--junit out.xml] [--json] # Run saved .mtest suites in CI
```

---

## 5. Recommended Agent Workflow

1. **Read context first:** Call `get_editor_state` and `mercury://project/structure` (or `get_agent_guides`) before changing anything.
2. **Look up schemas & working examples:** Use `get_component_schema`, `search_api`, and `search_examples` instead of guessing property names or C++ APIs.
3. **Edit scenes in batches and read returned post-state:**
   - Validate with `apply_scene_operations` (`dry_run: true`) first; prefer `{"uid": n}` in dry runs.
   - Real applies return `nodes` (every touched node's post-state with coerced/clamped values) and `deleted` by default — inspect the reply directly instead of issuing extra `get_node` calls (pass `return_state: false` on huge batches).
   - Use the `place` op to position objects reliably without manual raycast math:
     ```json
     {"op": "place", "node": {"alias": "crate"}, "on": "ground", "offset": [0, 0, 0], "face": {"path": "Player"}, "align_to_surface": false, "avoid_overlap": true}
     ```
4. **Chain multi-tool steps in one call with `batch`:**
   Pass outputs between steps with `{"$from": "step_id.result.nodes.0.uid"}` (or JSON pointer `"/step_id/result/nodes/0/uid"`):
   ```sh
   mercury editor batch @pipeline.json --output-dir ./captures
   ```
5. **Run long operations as background jobs:**
   Pass `--background` (CLI) or `background: true` (gRPC) on slow calls (`build_scripts`, `package_project`, `test_gameplay`, `profile_simulation_frame`, `inspect_runtime_entity`, `play_record`, `bake_light_probes`, `scaffold_script`) and poll with `wait_job` / `get_job` / `list_jobs` (`mercury editor jobs wait <id>`). Results (including PNGs) persist for 10 minutes and survive client disconnects.
6. **Scaffold & build C++ scripts:**
   `scaffold_script` (`mercury editor script new <Name> --kind cpp_behaviour|cpp_system|cpp_editor_system --build`) creates scripts from templates without overwriting existing files.
7. **Visually inspect with annotated captures:**
   `capture_viewport` (`mercury editor capture --preset top --labels --bounds --grid --axes -o shot.png`) supports orthographic top-down (`preset: "top"`), 3D presets (`top_down`, `isometric`, `front`, `player_pov`), and `annotations: {labels, bounds, grid, axes}`. Default `detail: "low"` is 672x378 (~336 visual tokens); raise to `medium`/`high`/`max` only when reading small text.
8. **Validate, playtest & persist regression tests:**
   - Run `validate_project` (`mercury editor validate --json`) and fix every error.
   - Drive live gameplay deterministically one step at a time with `play_start` (`paused: true`) + `play_step`, or run headless assertions via `test_gameplay`.
   - Save passing tests with `save_as: "res://Tests/<name>.mtest"` so they can be re-run in CI without the editor via `mercury test [project] --junit out.xml`.
9. **Save the map:** Call `save_map` (`mercury editor scene save`). It verifies the map is clean and matches the file written to disk (`verified: true`, `bytes`).

---

## 6. Key Engine Conventions & Gotchas

- **Coordinates:** Right-handed, **Y is up**, default gravity `(0, -9.81, 0)`. Cameras and DirectionalLights look along **`-Z`**.
- **Transforms:** Map and tool `Transform` values (`position`, `rotation`, `scale`) are **local** to the parent node. Rotation is Euler degrees `(pitch, yaw, roll)` applied `X -> Y -> Z` (`R = Rz * Ry * Rx`).
- **Paths:** All asset/map paths use `res://` relative to the `.mproj` folder. Node selectors accept `{"uid": 42}` or `{"path": "Root/Child"}`.
- **File formats:** `.mproj`, `.mmap`, `.masset`, `.mprefab`, `.mtest` use TOML format 2 (`format = 2`). Fields left at default values are omitted on save.
- **Live hot-reload & tuning:** Editor Play sets `MERCURY_HOT_RELOAD=1` for live asset reloads (materials, textures, models, shaders, audio, `.uxml`/`.uss`, `.minput`, `.mprefab`, `.manim`), live property/material editing, and reloadable C++ modules (`.dylib`/`.so`/`.dll`). Drive via `mercury editor play reload status|asset|script` and `mercury editor play tune get|set|material|overrides`, or MCP/RPC tools `hot_reload_status`, `hot_reload_asset`, `hot_reload_script` (requires project trust), `live_get_property`, `live_set_property`, `live_set_material`, and `live_overrides`. For static executable edits in `Source/*.{h,cc}`, run `build_scripts` (`mercury editor build`) and restart Play.
- **Safe cross-frame refs:** Include `<scripting/safe_refs.h>` and prefer `BehaviourRef<T>`, `ComponentRef<T>`, and `AssetHandle<T>` (via `GetBehaviourRef`, `GetComponentRef`, `GetTransformRef`, `GetSelfRef`, `FindObjectRefsOfType`) over raw pointers stored across frames.
- **Lifecycle:** Never call engine APIs in a `Behaviour` constructor; use `Awake()` or `OnStart()`. Fixed physics logic goes in `OnTick(double dt)`; input/visual polling in `OnFrame(double dt)`.

---

## 7. Reporting Problems with Mercury (Opt-In Agent Feedback)

If the user has opted in once (`mercury feedback on` in an interactive terminal; off by default and separate from `mercury telemetry on`), agents can report clear Mercury defects, missing capabilities, confusing behavior, or doc errors directly to Sentry's User Feedback inbox without needing a running editor:

- **MCP:** call `submit_feedback` (listed only when feedback is enabled at startup; re-checks consent on every call).
- **CLI:** `mercury feedback send --category missing_capability|bug|confusing|docs|idea|praise --summary "..." [--details ...|@file|-] [--suggestion ...] [--tool ...] [--outcome blocked|worked_around|completed]` (`--dry-run` previews the scrubbed payload; when off, exits 0 with `{"sent": false, "reason": "agent_feedback_off"}`).
- **Rules:** check `--help` / tool schemas first, report each issue once without derailing the user's task, prioritize missing capabilities, never include user source code / project names / paths / secrets, and tell the user in one short line what was sent. Every sent report is logged locally to `~/.config/mercury/feedback.jsonl` (`mercury feedback list`) and can be disabled anytime with `mercury feedback off`.
