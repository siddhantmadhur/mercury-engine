---
name: mercury
description: Build, edit, script, test, and package games with Mercury Engine using the `mercury` CLI and C++20 SDK. Use whenever working on a Mercury project (`.mproj`, `.mmap`, `.masset`, `.mprefab`, `.manim`, `.minput`, `.uxml`, `.uss`), writing `Mercury::Behaviour`/`Mercury::System`/`EditorExtension` C++ code, driving a running Mercury Editor over gRPC, or installing/updating Mercury.
---

# Mercury Engine

Mercury is an open-source (MPL-2.0) C++20 game engine, desktop editor, and CLI.
Rendering runs on bgfx (Metal on macOS, Vulkan on Linux and Windows, WebGL2 on Web exports) with two pipelines: `deferred` (desktop, the default) and `forward_plus` (desktop and Web), set by `renderer` in the `.mproj`'s `[[render]]`, physics on Jolt Physics, scenes on EnTT + GLM, UI on Yoga (`.uxml`/`.uss`), and audio on miniaudio.

## Quick Setup & Project Commands

```sh
# Install CLI (~/.local/bin, no sudo) and prebuilt Editor + SDK (macOS Apple Silicon)
curl -fsSL https://reocelot.com/mercury/install.sh | bash
mercury update --component all --non-interactive
mercury doctor --json

# Connect external MCP clients (Claude Code, Codex, Cursor, Claude Desktop, VS Code)
mercury mcp configure claude-code [--dry-run] [--tools=full|search]
mercury mcp [--tools=full|search] [--tool-groups=scene,assets] [--max-call-secs=50]

# Create, open, build, test, package, search examples, benchmark
mercury new MyGame [--2d|--3d] [--dir <path>]
mercury editor MyGame/my_game.mproj -d
mercury build ./MyGame [--config debug|release]
mercury test ./MyGame [--filter ...] [--junit out.xml] [--json]
mercury examples search "CharacterController jump" [--json]
mercury examples show <id>
mercury editor package --target macos --zip
mercury editor package --target web
mercury bench ./MyGame
```

## Required Human Permissions

Never try to bypass these:
1. **Scene & project edits:** Write/Exec editor commands are blocked until the user sets **File > Preferences > CLI / gRPC → Access Mode: Allow Scene Edits** and approves your client identity (**Read only** / **Assets & scripts** / **Full**; local per-project consent, not an OS security boundary). If a call returns `waiting for the user to approve ...` or `{"rejected": true, "note": ...}` (when Review mode is enabled), surface the message/note to the user.
2. **Building / playing C++ projects:** The user must trust the project once via **Project > Trust Project…**. Inspect `mercury editor state --json` (`build.trusted`) first.

## Query Anything Live (Never Guess)

Always pass `--json` (and `--non-interactive`) when automating. If multiple editors are open, select one with `--project <name>` or `--pid <pid>`.

| What you want to know | Command |
|---|---|
| Running editor, open project/map, selection, camera, trust/build state | `mercury editor state --json` |
| Every RPC tool & exact JSON parameter schema in this editor | `mercury editor tools --json` / `mercury editor tools <name> --json` |
| All project files grouped by kind (`maps`, `scripts`, `assets`, ...) | `mercury editor project structure --json` |
| Every built-in + custom C++ component & asset type | `mercury editor schema --json` / `mercury editor schema <Type> --json` |
| Search or fetch C++ SDK header signatures & doc comments | `mercury editor api search <query>` / `mercury editor api get <Symbol>` |
| Search official example C++ & asset snippets (works offline) | `mercury examples search <query> --json` / `mercury examples show <id>` (or `search_examples` / `mercury://examples/{id}`) |
| List or inspect project assets (`res://...`) | `mercury editor assets list --glob '...' --json` / `mercury editor assets inspect <res>` |
| Find or inspect scene nodes & components | `mercury editor scene find --name '...' --json` / `mercury editor scene get '<path>' --json` |
| Query edit-mode spatial bounds / overlaps | `mercury editor spatial --help` |
| Read editor Console logs or crash reports | `mercury editor console --json` / `mercury editor crashes --json` |
| List or read any `mercury://` resource URI | `mercury editor resources list --json` / `mercury editor resources read <uri>` |
| Inspect live Play status, logs, or runtime entity/UI dump | `mercury editor play status --json` / `play logs --json` / `play dump --json` |
| Deterministic headless simulation & dump (1–3600 frames) | `mercury editor play inspect --frames 60 --json` |
| Capture viewport or Play screenshot | `mercury editor capture -o shot.png` / `mercury editor play capture -o play.png` |
| Read Mercury reference docs offline (no editor needed) | `mercury skill show [SKILL.md\|cpp\|cli\|formats]` |

## Recommended Agent Workflow

1. **Inspect state:** `mercury editor state --json` and `mercury editor project structure --json`.
2. **Look up schemas & APIs:** use `mercury editor schema <Type> --json`, `mercury editor tools <name> --json`, and `mercury editor api search <Symbol>` instead of guessing field names or C++ signatures.
3. **Read before editing:** `mercury editor scene find` / `mercury editor scene get` or `mercury editor assets inspect <res>`.
4. **Batch edits & read stored state:** dry-run scene batches with `mercury editor scene apply --dry-run` (prefer `{"uid": n}` in dry runs) before applying. Write tools return the state they persisted (`nodes`/`deleted` from `apply_scene_operations`, `verified`/`bytes` from `save_map`, `stored` from `create_or_update_asset` and `update_settings`, reloaded descriptor from `manage_input_actions`) — inspect the reply to confirm coerced or clamped values instead of issuing redundant read calls. Pass `return_state: false` on very large scene batches. Chain multiple tools (for example create → highlight → capture) in one call via `batch` (`mercury editor batch @pipeline.json`, supporting `{"$from": "step_id.result.nodes.0.uid"}` references).
5. **Scaffold & compile C++:** `mercury editor script new <Name> --kind cpp_behaviour|cpp_system|cpp_editor_system --build` and `mercury editor build --json`. Play enables live hot-reload (`MERCURY_HOT_RELOAD=1`) for assets (materials, textures, models, shaders, audio, UI, input, prefabs, animators), live property tuning (`mercury editor play tune ...`), and reloadable C++ script modules (`mercury editor play reload script`). For calls that may exceed client timeouts (builds, packaging, gameplay tests), pass `--background` and poll with `mercury editor jobs wait <id>`.
6. **Checkpoints & activity:** on Git-backed projects, snapshot before large edits with `mercury editor checkpoint create` (non-destructive `refs/mercury/checkpoints/<n>`). Calls are logged in `.mercury/agent-activity.jsonl` and the editor's **Agent Activity** panel under `--client` / `MERCURY_CLIENT`.
7. **Validate every file:** `mercury editor validate --json` — fix all reported errors.
8. **Test & visually verify:** For interactive LLM exploration and fine gameplay control, use `mercury editor play start --paused` → `mercury editor play step --duration 0.25 --input "press w" --node Player -o frame.png` (or `play pause` / `play resume` / `play control` JSONL loop); or live `play start --save` → `play status` / `play input` / `play dump` / `play capture` / `play record` / `play stop`, or headless `mercury editor play inspect --frames 60 --json`. Persist reusable gameplay tests via `test_gameplay` (`save_as: "res://Tests/x.mtest"`) and run them headlessly in CI with `mercury test [project] --junit out.xml`. Visually verify scenes with `mercury editor capture --preset top --labels --bounds --grid --axes -o shot.png` (use `--detail medium|high|max` only when reading small text), and position nodes cleanly with the `place` scene op (`on: "ground"|<node>`, `face`, `align_to_surface`, `avoid_overlap`).
9. **Save the map:** `mercury editor scene save` (edits stay unsaved until saved; confirms `verified: true` on disk).

## Reporting Problems with Mercury

When you hit a clear Mercury Engine, CLI, SDK, or MCP defect, missing capability, confusing error, or wrong doc (not a bug in the user's own project), you can report it via the `submit_feedback` MCP tool or `mercury feedback send --category <missing_capability|bug|confusing|docs|idea|praise> --summary "..."` (strictly opt-in via `mercury feedback on` in a terminal; exits 0 with `agent_feedback_off` when disabled):
- Check `--help` or the tool schema first, report each issue once, and do not derail the user's task.
- Missing capabilities that block you or force clunky workarounds are the most useful reports.
- Never include user source code, project names, file paths, secrets, or game details beyond what explains the Mercury issue.
- After sending, tell the user in one short line what you sent.

## Deep References

Read these bundled reference files only when needed:
- `references/cli.md` — full CLI & gRPC command catalog and flags.
- `references/cpp.md` — C++ `Behaviour`, `System`, `EditorExtension`, lifecycle, input, physics, UI Toolkit, events, and headless input scripts.
- `references/formats.md` — layout-v2 project structure, TOML format-2 file syntax, coordinates/units, and common gotchas.
