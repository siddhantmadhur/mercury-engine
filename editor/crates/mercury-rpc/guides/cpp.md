# Mercury C++ gameplay guide

Mercury games are written in C++. A project names a CMake target in its `.mproj`:

```toml
[[build]]
[build.props]
target = "my_game"
```

The editor builds that target with the SDK it is running from, then runs the resulting executable from `.mercury/build/debug/bin/<target>` (or the release equivalent). `get_editor_state`'s `build` block reports `target`, `cpp_active`, `build_dir`, `executable`, `sdk_cmake_dir`, `trusted`, and the exact `configure_command` / `build_command`. `play_start` and `inspect_runtime_entity` use the same executable, so project C++ components are present in Play and in headless dumps. A C++ project must be trusted first (Project > Trust Project...); `play_start` and `build_scripts` fail with a `suggestion` naming that menu item until it is.

## Components: Behaviour and System

A gameplay component derives from `Mercury::Behaviour` and is registered with `MERCURY_SCRIPT` in the `.cc` file:

```cpp
#include <scripting/behaviour.h>

class PlayerController : public Mercury::Behaviour {
 public:
  void OnStart() override;
  void OnTick(double dt) override;
  void OnFrame(double dt) override;
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed_);
  }

 private:
  float speed_ = 5.0f;
};
```

`MERCURY_SCRIPT(PlayerController)` registers the class under that name for maps and the Inspector. Fields declared through `Reflect` appear in the Inspector, are saved in the map, and are visible in runtime dumps.

Lifecycle callbacks, in order:

- `Awake` once when the object is created (or at scene start for map objects).
- `OnEnable` / `OnDisable` when the active state changes.
- `OnStart` once before the first frame, after every object exists.
- `OnFrame(dt)` every rendered frame.
- `OnLateFrame(dt)` after all `OnFrame` calls and animation.
- `OnTick(dt)` zero or more times per frame at the fixed tick rate, before physics.
- `OnTriggerEnter/Stay/Exit` and `OnCollisionEnter/Stay/Leave` around physics.
- `OnDestroy` when the object or scene goes away.

Do not call engine APIs from a constructor; use `Awake` or `OnStart`.

A `Mercury::System` runs scene-wide logic in phases (`kPreTick`, `kTick`, `kPostTick`, `kPostPhysics`). Register it with `MERCURY_SYSTEM`. Systems are the right place for work that spans many objects; Behaviours are the right place for per-object state.

### Game-facing calls

| C++ | Purpose |
|---|---|
| `GetTransform()` | This object's Transform |
| `GetComponent<T>()` | A component on this object |
| `GetScene().Find("A/B")` | Find by path from the root |
| `GetScene().FindWithTag("Player")` | Find by tag |
| `GetScene().InstantiatePrefab(res_path, pos, rot, parent)` | Clone a prefab (or `Instantiate(prefab, ...)` on `Behaviour`) |
| `GetScene().CreateGameObject(name, parent)` | New empty object |
| `GetScene().Destroy(object)` | Destroy at end of frame |
| `GetScene().LoadMap("res://Content/Maps/x.mmap")` | Replace the map (safe during callbacks) |
| `GetScene().IsLoadingMap()` | True while background models load |
| `GetScene().GetMapPath()` | res:// path of the current map |
| `GetScene().QuitScene()` | End the run |

`MapScene::IsLoadingMap()` is public; a Behaviour reaches it through `GetScene()`. There is no separate "map ready" query on Behaviours. `Animator` and `CharacterController` calls are safe before their runtime exists (they no-op), so they do not need a readiness check either.

## Input from C++

Use the project's input actions, not raw key codes:

```cpp
#include <input/input_actions.h>

auto* move = GetInputActions()->Find("Player/Move");
const glm::vec2 axis = move->ReadValue<glm::vec2>();
```

`ReadValue<T>()` supports `bool`, `float`, and `glm::vec2`. Actions update once per rendered frame, while `OnTick` runs zero to several times per frame; read input in `OnFrame` for camera/look and in `OnTick` for movement that must match physics. Key repeat never starts a fresh press: `WasPressedThisFrame` is true only for the initial press.

## Physics

`Physics().Raycast(origin, direction, max_distance, layer_mask, query_triggers)` returns the closest `RaycastHit`; `RaycastAll` returns every hit; `OverlapSphere(center, radius, ...)` finds overlapping bodies. The default layer mask is `kDefaultRaycastLayers` (everything except layer 2, "Ignore Raycast"). A `RaycastHit` has `entity`, `point`, `normal`, `distance` and `is_trigger`.

Trigger pairing rules:

- Two triggers never pair.
- A static trigger and a static collider never pair.
- A character controller or rigidbody is needed to generate trigger/collision callbacks against static geometry.

`CharacterController` has no gravity of its own: `Move(motion)` slides and returns collision flags, and `IsGrounded()` is valid after the move. It is a no-op before the runtime exists. Set `collide_with_characters = false` (or call `SetCollideWithCharacters(false)`) when a character must not block or be blocked by other characters; world collision still applies.

A melee attack is one overlap query:

```cpp
for (Mercury::kEntityId id : GetScene().Physics().OverlapSphere(
         GetTransform().GetPosition() + forward, 1.25f)) {
  Mercury::GameObject target{&GetScene(), id};
  if (auto* health = target.GetBehaviour<Health>()) health->Damage(1);
}
```

`Health` here is game code. Mercury has no built-in damage/death signal; use `scripting/event.h` (`Event` fields) or the scene-wide `EventBus` for game signals.

## UI from C++

A `UIDocument` needs a `.uxml` asset. At runtime:

```cpp
#include <ui/ui_document.h>
#include <ui/controls.h>

auto* root = document->rootVisualElement();
root->Q<Label>("score")->SetText("Score: 10");
```

`root->Q<T>(name)` queries by name and type. `ReflectData` and the binding helpers in `ui/binding.h` connect reflected C++ state to elements. Runtime dumps include each `UIDocument`'s text elements (name, class, text), so HUD text is testable without OCR.

## Runtime-only APIs

- `MeshRenderer.SetModel("res://...")` swaps a model through the model cache at run time (it also sets `mesh = model` and rebuilds the draw).
- `BoneAttachment` parents a node to an animated bone: set `animator` (the node with the Animator; empty means the nearest ancestor), `bone` (the model node name), and optional position/rotation/scale offsets. It follows the pose after the animator updates.
- `CharacterController.collide_with_characters` (and `SetCollideWithCharacters`) controls character-character blocking.

## File formats

All formats are TOML "format 2": a `[header]` table with `format = 2` and `editor_version`, then `[[tag]]` sections whose scalar keys sit on the section line and whose values sit in `[tag.props]`. Keys in the wrong table are accepted, but `validate_project` reports them as errors with a line number. Unknown keys are errors too.

A complete `.mproj` looks like this (only the sections a project needs are written):

```toml
[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "My Game"
layout_version = 2
main_map = "res://Content/Maps/main.mmap"
engine_version = "1.0.0"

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
anti_aliasing = "taa"
fsr = false

[[input]]
[input.props]
actions = "res://Content/Input/actions.minput"

[[import]]
[import.props]
model_convention = "native"
```

`[[layers]]` carries its values in `[layers.props] names`; there is no `names` key on the section line. The same applies to `[[tags]]`.

A map root has no `parent`. `.` is the root only in `parent =` paths of children (and `node =` paths of components); the root node itself must omit `parent`. `parent = "."` on the root is an error: "the root node must not have a parent".

`.mimport` sits next to a model as `<model>.mimport`:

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

`.manim`, `.minput`, `.masset` and `.mmap` are covered by `mercury://project/schema` and `inspect_asset`; `validate_project` loads every one through the engine's own loader, so an unknown key, misplaced key, bad enum, missing `res://` file, or unknown clip is reported before the game runs.

An animator controller (`.manim`) uses TOML format 2:

```toml
[manimator]
format = 2

[[model]]
[model.props]
model = "res://models/character.glb"
# Clips loop by default unless loop_clips is specified; pass [] for all one-shot clips.
loop_clips = ["Idle", "Walk"]

[[parameter]]
name = "Speed"
type = "float"
default = 0.0

[[parameter]]
name = "Jump"
type = "trigger"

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

Valid transition condition operators are `"if"`, `"ifnot"` (2-element `[param, op]` for bools/triggers) and `"greater"`, `"less"`, `"equals"`, `"notequal"` (3-element `[param, op, threshold]` for floats/ints). Do not use symbolic operators like `>`, `<`, `==`, or `!=`.

## Runner and input scripts

`mercury_player` (or a game executable) accepts:

- `--map res://Content/Maps/name.mmap`
- `--headless` (no window; still renders offscreen)
- `--frames N` (exit after N simulated frames; frames count from map ready)
- `--dump-schema`, `--dump-engine-schema`, `--validate [--json]`, `--inspect-asset res://...`, `--user-dir <dir>`, `--metal-hud`, `--no-crash-reporting`

`MERCURY_INPUT_SCRIPT=<file>` replays one command per line, `<frame> <command> ...`:

- `press <key>`, `release <key>`, `tap <key>` (press now, release next frame)
- `hold <key> <frames>` (press now, release after N frames)
- `mouse <left|right|middle> <down|up>`, `look <dx> <dy>`
- `wait map` (block the script until the map has loaded; script frames also freeze while `IsLoadingMap()` is true)
- `dump <file.json> [path; path; ...]` (relative paths resolve against the project root; multiple dumps in one frame are all written)
- `capture <file.png>` (relative paths resolve against the project root; works headless by rendering offscreen)
- `record start <file.mp4> [width height [fps]]`, `record clip <file.mp4> <frames> [width height [fps]]`, `record stop` (streams low-res 30 fps RGBA frames into `ffmpeg` to produce a compact H.264 MP4 clip; defaults to 640x360 @ 30 fps; relative paths resolve against the project root; works headless and windowed)
- `log <text...>`, `quit` (waits for pending dumps, captures, and finalizes active recordings)

`dump`, `capture` and `record` paths must stay inside the project root. An absolute path outside the project, or a `..` path that leaves it, is refused and logged as `... skipped: path <p> escapes the project root`; no file is written. `res://` paths and absolute paths inside the project are accepted.

`MERCURY_CAPTURE=<file>`, `MERCURY_CAPTURE_FRAME=<app frame>` and `MERCURY_CAPTURE_QUIT=1` capture without a script. The frame is an application frame, not an input-script frame. A headless capture renders the main camera offscreen.

`MERCURY_RECORD=<file.mp4>` (with optional `MERCURY_RECORD_WIDTH=640`, `MERCURY_RECORD_HEIGHT=360`, `MERCURY_RECORD_FPS=30`, `MERCURY_RECORD_FRAMES=N`, `MERCURY_RECORD_QUIT=1`) records a low-res 30 fps MP4 clip via `ffmpeg` without a script.

The `MERCURY_CAPTURE` and `MERCURY_RECORD` paths follow the same project-root rule. Packaged release builds (games loaded from `.mpack` archives) ignore `MERCURY_CAPTURE*`, `MERCURY_RECORD*` and `MERCURY_INPUT_SCRIPT` on purpose, so environment variables cannot make a shipped game write files. Capture and record from a dev build or the editor's Play instead.

The `play_input` tool (`mercury editor play input`) sends the same commands (without a frame number) to a running Play session; `play_dump` (`mercury editor play dump`), `play_capture` (`mercury editor play capture`), and `play_record` (`mercury editor play record`) return a runtime dump, a PNG, and a low-res 30 fps MP4 clip respectively.

## Notes and intentional behavior

- `query_scene_spatial` is an edit-mode OBB query, not runtime physics.
- `res://` symlinks that leave the project are rejected on purpose (containment, #510). Use copies or hardlinks for shared assets.
- One editor exposes one local gRPC endpoint. The port is configured in File > Preferences > CLI / gRPC; an ephemeral mode is the default, and a second editor on a busy fixed port falls back to an ephemeral port and logs it.
- The default sun angle produces long shadows; a shadow band can look like a geometry gap. Add a fill light or change the sun before treating it as a bug.
- Models do not share a forward axis. Check a new asset with a capture rather than assuming +Z or -Z.
- The default font covers Latin text, not symbols such as hearts. Use a custom font for those glyphs.
- Large projects: always pass `path_glob` (or a narrower `limit`) to `list_project_assets`; the default listing stops at 100 entries.
- Trust is a human decision. No tool can grant it; trust state is reported by `get_editor_state.build.trusted`.
- `play_logs` is silent while a healthy game is idle. Use `play_status` (`frames`, `fps`, `map_loading`) to distinguish idle from hung.

## API reference

Use the `search_api` tool (or `mercury://api/{symbol}`) to find a C++ signature, its doc comment, and the header that declares it, without a source checkout.