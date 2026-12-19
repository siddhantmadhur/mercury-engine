## What Mercury is

Mercury is a C++ game engine (windowing, input, rendering, physics, audio, UI). A game is a *project*: a folder with a `.mproj` file at its root. Gameplay is written in C++ against the Mercury engine SDK. External agents interact with the running Mercury editor either via the `mercury` CLI over its local gRPC tunnel or via `mercury mcp` (stdio MCP adapter; run `mercury mcp configure claude-code|codex|cursor|claude-desktop|vscode` to register it in your agent client).

A project looks like this (optional parts are marked):

```
<name>.mproj            project settings (name, main map, window size, ...)
Content/Maps/main.mmap          a map: nodes and their components
Content/Materials/*.masset      materials and physics materials
Content/Assets/*                models, textures, audio and data assets
Content/Interface/*             UI Toolkit .uxml and .uss files
Content/Input/*.minput          input action maps
Source/*.cc, Source/*.h         C++ gameplay and runtime systems (Source/Generated/ for codegen)
Extensions/*.cc, *.h            editor extension modules (optional)
(Legacy layout v1 projects use src/, system/, maps/, assets/, ui/, input/ and remain supported.)
.mercury/               generated: managed CMakeLists.txt, script schema, build caches (do not edit, not committed)
```

## File formats

- `.mproj`, `.mmap` and `.masset` are TOML, "format 2". A file starts with a header table that names the file type and carries `format = 2` and `editor_version`; sections follow as `[[tag]]` array-of-tables, grouped by tag, with section attributes as scalar keys and section properties in a `[tag.props]` sub-table. A file whose `format` is newer than the engine's is rejected; the old format 1 layout is not supported.
- A map example:

  ```toml
  [mmap]
  format = 2
  editor_version = "1.0.0"

  [[component]]
  node = "Ball"
  type = "Transform"
  [component.props]
  scale = { vec3 = [2.0, 2.0, 1.0] }

  [[ext_resource]]
  id = "1"
  path = "res://Content/Materials/white.masset"
  type = "Material"

  [[node]]
  name = "Pong"

  [[node]]
  name = "Ball"
  parent = "."
  ```

- In a map, `parent` and `node` are paths from the root node: `.` is the root, `Ball` a child of the root, `Walls/Left` a grandchild. Parents come before their children.
- Values in files are `true`, `3`, `1.5`, `"text"`, `{ vec2 = [x, y] }`, `{ vec3 = [x, y, z] }`, `{ color = [r, g, b, a] }`, `{ path = "Walls/Left" }`, `{ ext = "1" }` (an `[[ext_resource]]` id), `{ res = "res://..." }` or plain arrays. Fields left at their default value are omitted. Comments start with `#` but are not kept when the editor saves.
- `res://` paths are relative to the folder that holds the `.mproj`. Every path you pass to a command or read from a resource uses `res://`.
- Other files: `.mprefab` (a node tree in the map format; a node with `instance = "res://gun.mprefab"` copies it), `.manim` (an animator controller), `.minput` (input actions: `[[action]]` sections with `bindings` such as `"<Keyboard>/space"`, and `[[map]]` sections for the action maps), `.uxml` and `.uss` (UI documents and style sheets), `.mimport` (import settings next to a model).
- `.mproj` sections and their `[tag.props]` keys: `[[physics]]` (`gravity`, `tick_rate`, `queries_hit_triggers`), `[[layers]]` (`names`, an array whose index is the layer), `[[tags]]` (`names`, custom tags in addition to the built-ins), `[[render]]` (`renderer`, `anti_aliasing`, `fsr`, `fsr_quality`, `render_scale`, `fsr_sharpness`, `gi_auto_bake`, `gi_follow_lights`, etc.), `[[input]]` (`actions` names the `.minput`), `[[import]]` (`model_convention`), `[[build]]` (`target`, `systems_target`, `output`) and `[[window]]` (`title`, `width`, `height`). A node gets a layer and a tag with `layer =` and `tag =` on its `[[node]]` line. `mercury editor resources read mercury://guides/cpp` has a complete format-2 example.
- A map root has no `parent`. `.` means the root only in a child's `parent =` path or a component's `node =` path; a root with `parent = "."` is an error. Keys in the wrong table are accepted, but `mercury editor validate` reports them (with a line number) as errors, along with unknown keys.

## Coordinates and units

- Y is up. The default gravity is `(0, -9.81, 0)`, in units per second squared. A Camera and a DirectionalLight look along their own -Z. The axes are right-handed: Mercury's importer turns Unity's left-handed axes into Mercury's by mirroring Z.
- Distances are in world units. By convention the unit is a metre: the physics treats world units as metres, and the default gravity is 9.81 units per second squared. Nothing enforces a physical unit beyond that. Shapes have unit size at scale 1: a cube is 1x1x1, a sphere is 1 across, a capsule is 1 across and 2 tall.
- A Transform has `position`, `rotation` and `scale`. Rotation is stored as Euler angles in degrees, `(pitch, yaw, roll)` around X, Y and Z, applied X first, then Y, then Z (R = Rz * Ry * Rx).
- The Transform values saved in a map, and the ones the scene commands read and write, are LOCAL: position, rotation and scale are all relative to the node's parent. The world transform composes the parent chain: world position = parent position + parent rotation applied to (parent scale times local position); world rotation = parent rotation composed with the local rotation; world scale = parent scale times local scale. Rotation and scale are therefore inherited by children. A node directly under the root is local to the root node's own Transform.
- In tool arguments and results, values use the introspection encoding: bool, int, float, string and enum as themselves; Vector2 / Vector3 / Color as arrays `[x, y]`, `[x, y, z]`, `[r, g, b, a]`; a NodePath field as `{"path": "Child/Grandchild"}`; a Resource field as `{"res": "res://assets/x.masset"}`; a list as an array.
- A node is named in tool calls as `{"uid": 42}` or `{"path": "Root/Child/Grandchild"}`. The path form starts at the root node's name; the engine's own form without the root (`Child/Grandchild`, `.` for the root) is accepted too.

## Scripts

Gameplay is C++ classes in `Source/` (or `src/` in legacy v1 projects) derived from `Mercury::Behaviour` and registered with `MERCURY_SCRIPT(ClassName)` (with `[build] target` set in the `.mproj`). Building compiles the project's CMake target into `.mercury/build/`; there is no hot reload (Play restarts the game). See `mercury editor resources read mercury://guides/cpp` for full examples, lifecycle callbacks, reflection, physics and input.

- `validate_project` (`mercury editor validate`) reports an unknown field or enum value on a registered type (a built-in, or a script whose schema has loaded) as `error`, because the loader silently drops it; an unknown component or asset **type** (for example a script whose schema has not loaded yet) is only `warning`, since it may still be valid after a build.
- Lifecycle: `Awake`, `OnEnable`/`OnDisable`, `OnStart`, `OnFrame`, `OnLateFrame`, `OnTick` (fixed step, `Mercury::Time::GetFixedDeltaTime()`), `OnTriggerEnter/Stay/Exit`, `OnCollisionEnter/Stay/Leave` and `OnDestroy`. Define only the ones you override. Do not call engine APIs from a constructor (the object does not exist yet); use `Awake` or `OnStart`.
- Random: `Mercury::Random::Range(int min, int max)` excludes `max`, and `Mercury::Random::Range(float min, float max)` includes `max`.
- Runtime-writable fields: `SpriteRenderer` and `MeshRenderer` `color` and `visible`, plus `SpriteRenderer.sorting_order` (-16384..16383; higher draws on top, equal orders fall back to depth). `get_component_schema` (`mercury editor schema`) reports `runtime_writable`. A runtime `MeshRenderer` colour write updates the base colour only, so changing its alpha does not make an opaque material blend.
- `IsKeyJustPressed` is true once in `OnFrame` and once in `OnTick` per press at any frame/tick rate; a tap within one frame still counts in both phases.

## Recommended workflow

1. `mercury editor state` (`get_editor_state`): see what the editor has open before you change anything.
2. `mercury editor scene find` / `mercury editor scene get` (`find_nodes` / `get_node`): look at the nodes you are about to touch.
3. `mercury editor scene apply` (`apply_scene_operations`): make the changes, in one batch where you can. Start with `--dry-run` to validate the batch without changing the map; prefer `{"uid": n}` references in a dry run, because a path that an earlier operation in the same batch would create or rename cannot be resolved yet (a real apply resolves it afterwards). Every applied batch returns `nodes` (each touched node's post-state with components, including coerced or clamped values) and `deleted` (deleted uids) by default -- inspect them instead of calling `get_node`, or pass `return_state: false` on very large batches. Look up component and field names with `mercury editor schema` or `mercury editor resources read mercury://project/schema` instead of guessing.
4. Run the game: `mercury editor play start --save`, then `mercury editor play status` and `mercury editor play logs --follow` (or `play_logs` with `cursor`), and `mercury editor play stop` when finished. For deterministic verification without the editor's Play session, use `mercury editor play inspect` (`inspect_runtime_entity`).
5. `mercury editor capture` (`capture_viewport`): look at the result and check it is what you meant. Images are low resolution by default (`detail: "low"`, 672x378, about 336 visual tokens); ask for `--detail medium`, `high`, or `max` only to read small text or fine detail.
6. `mercury editor validate` (`validate_project`): load every project file through the engine's own loaders and report parse errors, unknown component or field names and `res://` references to files that do not exist. Fix every error.
7. `mercury editor scene save` (`save_map`): save the open map to its file. Changes in the editor are unsaved until this call. `save_map` verifies the map is clean and matches the file written to disk, returning `verified` and `bytes`.

## Authoring and runtime tools

- `scaffold_script` (`mercury editor script new <Name> --kind ...`): creates a C++ script from the editor's template (`cpp_behaviour`, `cpp_system` or `cpp_editor_system`) and never overwrites existing files. With `--build` it then builds and waits (up to five minutes).
- `create_or_update_asset` (`mercury editor assets write`): creates or updates a `.masset`; every type and field name is checked against the live registry (with a suggestion for a close name), and the saved asset is reloaded and returned as `stored`.
- `manage_input_actions` (`mercury editor input ...`): reads or atomically edits the project's `.minput`, re-parses the saved file for its reply, and regenerates the `GameInput` C++ header.
- `manage_maps_and_settings` (`mercury editor map ...` / `mercury editor settings update`): `create_map`, `open_map`, `set_main_map`, or `update_settings` (which reloads `.mproj` and returns `stored` per key).
- `manage_checkpoints` (`mercury editor checkpoint create|list|restore`): snapshots Git-backed projects under `refs/mercury/checkpoints/<n>` without modifying the working tree on create. Restore runs `git restore --source=<ref>` on project files and requires explicit confirmation (`confirm: true` / `--yes`). Lore repositories return a not-supported error.
- **Spatial placement & annotated capture**: use the `place` op inside `apply_scene_operations` (`{"op": "place", "node": ..., "on": "ground"|<node>, "offset": [x,y,z], "face": <node>|[x,y,z], "align_to_surface": true, "avoid_overlap": true}`) to snap objects onto floors/surfaces without manual raycast math. `capture_viewport` (`mercury editor capture`) supports `preset: "top"` (orthographic top-down plan view) and `annotations: {"labels": true, "bounds": true, "grid": true, "axes": true}` (`--labels --bounds --grid --axes`).
- **Saved gameplay tests (`mercury test`)**: pass `save_as: "res://Tests/<name>.mtest"` to `test_gameplay` to persist a format-2 `.mtest` file runnable headlessly in CI without the editor via `mercury test [project] [--filter ...] [--junit out.xml] [--json]`.
- **Example snippet search**: run `mercury examples search <query>` / `mercury examples show <id>` offline, or call `search_examples` and read `mercury://examples/{id}` over RPC/MCP to copy working patterns from official Mercury examples.
- **Batch pipelines** (`batch` / `mercury editor batch <json | @file | ->`): run an ordered sequence of tools in one call, passing earlier outputs forward via `{"$from": "step_id.result.path"}` (or JSON pointer `"/step_id/result/path"`). Stops on first failure, enforces per-step read-only/scope/review checks, and aggregates captured PNG images.
- **MCP server** (`mercury mcp [--tools=full|search] [--tool-groups=...] [--max-call-secs=50]`): exposes all catalogue tools, `mercury://` resources, and live project guides as MCP prompts over stdio, connecting lazily to the running editor on each call and propagating MCP `clientInfo.name` for consent and activity logging. Use `mercury mcp configure <claude-code|codex|cursor|claude-desktop|vscode> [--dry-run] [--force]` to wire up external agent clients.
- **Background jobs** (`list_jobs`, `get_job`, `wait_job` / `mercury editor jobs list|get|wait <id>`): pass `--background` on long calls (`build`, `package`, `play test`, `play profile`, `play inspect`, `play record`, `light-probes bake`, `script new`, or `call`) to start the call asynchronously and get a `job_id` immediately. Background jobs survive client disconnects and retain their results (including PNG images) for 10 minutes after completion.
- **Activity journal & client identity**: pass `--client <name>` (or set `MERCURY_CLIENT`) to tag your calls in the editor's **Agent Activity** panel and `.mercury/agent-activity.jsonl`. Scene undo steps are tagged with the client identity so the user can revert an agent session cleanly if no human edits occurred afterwards. If a native OS file dialog is open in the editor, RPC calls fail fast with `editor is showing a modal dialog: <title>` instead of timing out.
- **Per-client consent & review mode**: the first call from an unknown client name prompts the user in Mercury Editor to choose a per-project scope (**Read only**, **Assets & scripts**, **Full**, or **Deny**); calls waiting on the prompt return `waiting for the user to approve <client> in Mercury Editor` after 30 s so you can ask the user to approve it. This is local user consent, not a security boundary (the local bearer token file is readable by the same OS user). When **Review agent edits** is enabled, `apply_scene_operations` and `create_or_update_asset` show a before/after Review card; rejecting returns `{"rejected": true, "note": "..."}` with the project unchanged.
- `package_project` (`mercury editor package`): packages the open project for macOS (.app bundle), Linux, or WebAssembly via ReleaseBuild.
- `inspect_runtime_entity` (`mercury editor play inspect`): runs the map headlessly for `frames` frames (1 to 3600, default 60), replays scripted input, writes dumps at `dump_at` frames, and returns live world transforms, rigidbody velocities, script fields, and UI text.
- `play_input` (`mercury editor play input`): sends live input commands to a running Play session (`press`, `release`, `tap`, `hold <key> <frames>`, `mouse`, `move <x> <y>` with optional `0..1` `n` suffix, `click <btn> [x y]`, `look <dx> <dy>`, `scroll <dx> <dy>`, `type <text>`, `pad button|axis|reset`, `release_all`, `wait map`).
- **Live step-by-step control for agents**: start with `play_start` (`paused: true` / `mercury editor play start --paused`), pause/resume any time with `play_pause` / `play_resume`, and drive the game one think-act-observe turn at a time with `play_step` (`mercury editor play step --duration 0.25 --input "press w" --input "look 20 0" --node Player -o frame.png`), which applies inputs, advances deterministically at `fixed_fps` (default 60 Hz), auto-pauses so the game never drifts while you inspect, and atomically returns a compact PNG screenshot + held-input telemetry + optional scene node state. While the agent is controlling (`play_start --paused`, `play_step`, or `play_input`), physical user keyboard, mouse, and gamepad input is automatically ignored (window shows `[LLM Control]`) to prevent conflicting inputs; pass `restore_user_input: true` to `play_resume` to hand control back. For external harnesses, `mercury editor play control` keeps a single warm gRPC connection open as a JSON-lines stdin/stdout loop. `play_dump` (`mercury editor play dump`), `play_capture` (`mercury editor play capture [--width W --height H]`), and `play_record` (`mercury editor play record`) remain available for standalone dumps, screenshots, and MP4 clips.

Tools that are not in the catalogue below are not available in this editor build; use the ones that are. Read tools only look. Write and Exec tools change the project or run code and are refused unless **File > Preferences > CLI / gRPC** has Access Mode set to "Allow Scene Edits". A failed call returns `{"error": "...", "suggestion": "..."}` (the suggestion is present when a close name exists).

## Resources

- `mercury://guides/AGENTS.md`, `mercury://guides/CLAUDE.md`, `mercury://guides/GEMINI.md`: this guide, with the agent-specific setup at the top (also `mercury editor guides`). They are never written to disk by the editor.
- `mercury://guides/cpp`: the C++ gameplay guide, full format-2 file reference, runner/input-script reference, and intentional-behavior notes.
- `mercury://api/{symbol}`: a C++ API signature, doc comment and header from the SDK's public headers (also `mercury editor api search`).
- `mercury://examples/{id}`: a working code or asset snippet from the official example index (find IDs with `search_examples` or offline `mercury examples search <query>`).
- `mercury://project/structure`: the project's files by kind as `res://` paths (`mercury editor project structure`).
- `mercury://project/schema`: every component, script and asset type the engine knows, with their fields, types, defaults and enum values.
- `mercury://asset/{+path}`: what is inside one file, e.g. `mercury://asset/assets/player.masset`.

## Tools in this editor

{{tools}}

## This project

{{project}}
