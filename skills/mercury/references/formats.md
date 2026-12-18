# Mercury Project Layout, File Formats & Gotchas

## Project Layout (Layout v2)

All paths passed to engine APIs or CLI commands use `res://` relative to the directory holding the `.mproj` file.

```text
my_game/
  my_game.mproj               project settings (name, main map, window, build, physics, render, input)
  Content/
    Maps/main.mmap            scene nodes and components (TOML format 2)
    Materials/*.masset        materials, physics materials, post-process profiles, data assets
    Assets/*                  models (OBJ/glTF/FBX), textures, audio, .mimport overrides
    Interface/*               UI Toolkit .uxml and .uss files
    Input/*.minput            input action maps
  Source/                     C++ Behaviours and Systems (.h / .cc; Source/Generated/ for codegen)
  Extensions/                 optional C++ editor extension modules (.h / .cc)
  .mercury/                   generated CMakeLists, script schema, build caches (do not edit or commit)
```

*(Legacy layout v1 projects using `src/`, `system/`, `maps/`, `assets/`, `ui/`, `input/` remain supported.)*

## TOML Format 2 Rules

- Every `.mproj`, `.mmap`, `.masset`, `.mprefab`, `.manim`, `.minput`, and `.mimport` starts with a header table naming the file type with `format = 2` (and `editor_version` where applicable).
- Sections use `[[tag]]` arrays-of-tables with scalar metadata keys on the section and component/settings properties inside `[tag.props]`.
- Unknown keys or keys in the wrong table are reported with line numbers by `mercury editor validate`.
- Fields left at defaults are omitted. `#` comments are stripped when the editor saves.
- Value encodings in TOML:
  - `true`, `3`, `1.5`, `"text"`, plain arrays
  - `{ vec2 = [x, y] }`, `{ vec3 = [x, y, z] }`, `{ color = [r, g, b, a] }`
  - `{ path = "Walls/Left" }`, `{ ext = "1" }` (an `[[ext_resource]]` id), `{ res = "res://..." }`
- Value encodings in JSON tool calls (over CLI/gRPC):
  - Vectors & colors are plain arrays: `[x, y]`, `[x, y, z]`, `[r, g, b, a]`
  - Node references: `{"uid": 42}` or `{"path": "Root/Child"}` (`"Child"` and `"."` are also accepted)
  - `NodePath` field: `{"path": "Child/Grandchild"}`
  - `Resource` field: `{"res": "res://Content/Materials/white.masset"}`

### `.mproj` Example

```toml
[project]
format = 2
editor_version = "1.0.3"
[project.props]
name = "My Game"
layout_version = 2
main_map = "res://Content/Maps/main.mmap"
engine_version = "1.0.3"

[[window]]
[window.props]
title = "My Game"
width = 1280
height = 720

[[build]]
[build.props]
target = "my_game"
output = "Builds/MyGame"

[[physics]]
[physics.props]
gravity = { vec3 = [0.0, -9.81, 0.0] }
tick_rate = 60
queries_hit_triggers = true

[[layers]]
[layers.props]
names = ["Default", "TransparentFX", "Ignore Raycast", "", "Water", "UI"]

[[tags]]
[tags.props]
names = ["Enemy", "Pickup"]

[[render]]
[render.props]
renderer = "deferred"  # or "forward_plus"
anti_aliasing = "taa"
fsr = false

[[input]]
[input.props]
actions = "res://Content/Input/actions.minput"
```

### `.mmap` Example

```toml
[mmap]
format = 2
editor_version = "1.0.3"

[[ext_resource]]
id = "1"
path = "res://Content/Materials/white.masset"
type = "Material"

[[node]]
name = "World"

[[node]]
name = "Ball"
parent = "."

[[component]]
node = "Ball"
type = "Transform"
[component.props]
scale = { vec3 = [2.0, 2.0, 1.0] }
```

- **Root node rule:** The map root **must omit `parent`**. `parent = "."` on the root is an error. `.` means root only in a child's `parent` or a component's `node`. Parents must precede children.

### `.manim` (Animator Controller) Example

```toml
[manimator]
format = 2

[[model]]
[model.props]
model = "res://Content/Assets/character.glb"
loop_clips = ["Idle", "Walk"]

[[parameter]]
name = "Speed"
type = "float"
default = 0.0

[[state]]
layer = "Base"
name = "Idle"
default = true
[state.props]
clip = "Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Walk"
[transition.props]
duration = 0.2
conditions = [["Speed", "greater", 0.1]]
```

Valid transition condition operators: `"if"`, `"ifnot"` (2-element `[param, op]` for bools/triggers) and `"greater"`, `"less"`, `"equals"`, `"notequal"` (3-element `[param, op, threshold]` for floats/ints). Never use `>`, `<`, `==`, or `!=`.

### `.mimport` (Model Import Override)

Place next to a model as `<model>.mimport`:

```toml
[mimport]
format = 2
convention = "unity"
scale = 1.0
use_file_scale = true
max_texture_size = 8192

[[material]]
name = "Body"
[material.props]
metallic = 0.1
smoothness = 0.6
```

## Coordinates & Units

- **Right-handed, Y-up.** Default gravity is `(0, -9.81, 0)`. `Camera` and `DirectionalLight` look along `-Z`.
- **Units:** 1 unit = 1 metre by convention. Unit shapes at scale `1`: cube `1×1×1`, sphere diameter `1`, capsule diameter `1` × height `2`.
- **Transforms:** Saved and edited as **local** `position`, `rotation` (Euler degrees `(pitch, yaw, roll)` applied `Rz * Ry * Rx`), and `scale` relative to the parent. World transforms compose through the parent chain.

## Common Gotchas

- `query_scene_spatial` (`mercury editor spatial`) is an edit-mode OBB query, not runtime physics.
- `res://` symlinks pointing outside the project directory are rejected by design; copy or hardlink shared assets instead.
- Imported 3D models do not share a single forward axis — verify orientation with `mercury editor capture` rather than assuming `+Z` or `-Z`.
- The default sun angle casts long shadows that can look like geometry gaps; adjust lighting or add fill light before assuming a mesh bug.
- The default font covers Latin text only; use a custom font for symbols/emoji.
- `mercury editor assets list` caps results at 100 entries by default — pass `--glob` on large projects.
- `mercury editor play logs` is silent while a healthy game is idle; check `mercury editor play status --json` (`frames`, `fps`, `map_loading`).
- `mercury editor validate` reports unknown fields/enums on registered types as `error` (dropped at load time) and unknown component types (e.g. unbuilt scripts) as `warning`.
