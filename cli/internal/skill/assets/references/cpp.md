# Mercury C++ Gameplay, Systems & Extensions Reference

## Project Build Target

A C++ game project declares its CMake target in `<name>.mproj`:

```toml
[[build]]
[build.props]
target = "my_game"
```

The editor builds into `.mercury/build/debug/bin/<target>` (or `release`) and runs the binary with `--dump-schema` to refresh `.mercury/scripts.mschema`. Play enables live hot-reload (`MERCURY_HOT_RELOAD=1`) for assets (materials, textures, models, shaders, audio, `.uxml`/`.uss`, `.minput`, `.mprefab`, `.manim`), live property/material tuning, and reloadable C++ script modules (`.dylib`/`.so`/`.dll` exporting `MERCURY_HOT_RELOAD_MODULE_BEGIN()` / `MERCURY_HOT_RELOAD_REGISTER(Type)` / `MERCURY_HOT_RELOAD_MODULE_END()`). Trigger reloads and tuning via `mercury editor play reload ...` and `mercury editor play tune ...` (or rebuild and restart Play for static executable changes).

## `Mercury::Behaviour` (Per-Object Gameplay)

Place headers and sources in `Source/` (legacy layout v1: `src/`), or scaffold via `mercury editor script new <ClassName> --kind cpp_behaviour [--build]`:

```cpp
// Source/player_controller.h
#pragma once
#include <scripting/behaviour.h>

class PlayerController : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed_).Tooltip("Movement speed in m/s");
  }

  void OnStart() override;
  void OnFrame(double dt) override;
  void OnTick(double dt) override;

 private:
  float speed_ = 5.0f;
};
```

```cpp
// Source/player_controller.cc
#include "player_controller.h"

MERCURY_SCRIPT(PlayerController);
```

- `MERCURY_SCRIPT(ClassName)` registers the component for maps and the Inspector.
- Fields exposed via `Reflect(Mercury::Reflector&)` appear in the Inspector, serialize to `.mmap`, and appear in runtime JSON dumps.
- **Never call engine APIs in a constructor** — use `Awake()` or `OnStart()`.

### Lifecycle Order

1. `Awake()` — once when created (or at scene start).
2. `OnEnable()` / `OnDisable()` — active state transitions.
3. `OnStart()` — once before the first frame, after all objects exist.
4. `OnFrame(double dt)` — every rendered frame.
5. `OnLateFrame(double dt)` — after all `OnFrame` calls and animation.
6. `OnTick(double dt)` — fixed-step simulation before physics (`Mercury::Time::GetFixedDeltaTime()`).
7. `OnTriggerEnter/Stay/Exit` and `OnCollisionEnter/Stay/Leave` — around physics.
8. `OnDestroy()` — object or scene teardown.

## `Mercury::System` & `Mercury::EditorUI::EditorExtension`

- **Runtime system (`Source/`):** Subclass `Mercury::System` for scene-wide phase logic (`kPreTick`, `kTick`, `kPostTick`, `kPostPhysics`) and register with `MERCURY_SYSTEM(ClassName)`.
- **Editor extension (`Extensions/`):** Subclass `Mercury::EditorUI::EditorExtension` (`OnLoad(EditorContext&)`) and register with `MERCURY_EDITOR_EXTENSION(ClassName)`. `EditorContext` exposes `GetConsole()`, `GetScene()`, `GetSettings()`, `AddMenuItem(...)`, `AddProjectMenuItem(...)`, and `AddAssetImporter(...)`.

## Common Runtime APIs

Query exact signatures anytime with `mercury editor api search <Symbol>` or `mercury editor api get <Symbol>`.

| Call | Purpose |
|---|---|
| `GetTransform()` / `GetTransformRef()` | This object's `Transform` (or lifetime-checked `ComponentRef<Transform>`) |
| `GetComponent<T>()` / `GetComponentRef<T>()` | Component on this object (prefer `*Ref` when storing across frames) |
| `GetBehaviour<B>()` / `GetBehaviourRef<B>()` | Behaviour on this object (or `GetSelfRef()` on `Behaviour`) |
| `FindObjectRefsOfType<B>()` | All live behaviours of type `B` as `std::vector<BehaviourRef<B>>` |
| `AssetHandle<T>` | Weak handle to a cached asset with its `res://` path (`Lock()`) |
| `GetScene().Find("A/B")` | Find node by path from root |
| `GetScene().FindWithTag("Player")` | Find node by tag |
| `GetScene().InstantiatePrefab(res_path, pos, rot, parent)` | Clone a `.mprefab` (or `Instantiate(prefab, ...)` on `Behaviour`) |
| `GetScene().CreateGameObject(name, parent)` | Create empty node |
| `GetScene().Destroy(object)` | Destroy at end of frame |
| `GetScene().LoadMap("res://Content/Maps/x.mmap")` | Switch map (safe during callbacks) |
| `GetScene().IsLoadingMap()` | True while background models load |
| `GetScene().GetMapPath()` | Current map `res://` path |
| `GetScene().QuitScene()` | End the run |

### Input Actions

Prefer project input actions (`.minput`) over raw key codes:

```cpp
#include <input/input_actions.h>

auto* move = GetInputActions()->Find("Player/Move");
const glm::vec2 axis = move->ReadValue<glm::vec2>();
```

- `ReadValue<T>()` supports `bool`, `float`, and `glm::vec2`.
- Read input in `OnFrame` for camera/look and in `OnTick` for physics-coupled movement.
- `IsKeyJustPressed` is true once in `OnFrame` and once in `OnTick` per press; key repeat never starts a fresh press (`WasPressedThisFrame`).

### Physics

- `GetScene().Physics().Raycast(origin, direction, max_distance, layer_mask, query_triggers)` → closest `RaycastHit` (`entity`, `point`, `normal`, `distance`, `is_trigger`). Default mask excludes layer 2 (`Ignore Raycast`).
- `RaycastAll(...)` returns every hit; `OverlapSphere(center, radius, ...)` returns overlapping bodies.
- **Trigger pairing rules:** Two triggers never pair; a static trigger and static collider never pair. At least one side needs a `Rigidbody` or `CharacterController`.
- **`CharacterController`:** Has no built-in gravity. `Move(motion)` slides and returns collision flags; `IsGrounded()` is valid after `Move`. Use `SetCollideWithCharacters(false)` to prevent character-character blocking while keeping world collision.

### UI Toolkit (`.uxml` / `.uss`)

```cpp
#include <ui/ui_document.h>
#include <ui/controls.h>

auto* root = document->rootVisualElement();
root->Q<Label>("score")->SetText("Score: 10");
```

- Use `ui/binding.h` + `ReflectData` for data binding.
- Runtime dumps (`mercury editor play dump` / `play inspect`) include all `UIDocument` text elements (`name`, `class`, `text`), so HUD state can be verified directly in JSON without OCR.

### Events & Runtime-Only APIs

- Use `scripting/event.h` (`Event` fields, wireable via `mercury editor scene wire-event`) or scene-wide `EventBus`.
- `MeshRenderer.SetModel("res://...")` swaps a model at runtime through the model cache.
- `BoneAttachment` attaches a node to an animated bone (`animator`, `bone`, and transform offsets).
- Runtime-writable render fields: `SpriteRenderer` and `MeshRenderer` `color` and `visible`, plus `SpriteRenderer.sorting_order` (`-16384..16383`). Changing alpha on an opaque `MeshRenderer` material does not enable transparency.
- `Mercury::Random::Range(int min, int max)` excludes `max`; `Range(float min, float max)` includes `max`.

- `InputManager` hardware cursor API: `SetStandardCursor(Mercury::StandardCursor::PointingHand)` (supports `Arrow`, `IBeam`, `Crosshair`, `PointingHand`, `ResizeEW`, `ResizeNS`, `ResizeNWSE`, `ResizeNESW`, `ResizeAll`, `NotAllowed`), `SetCustomCursor(image_data, hot_x, hot_y)`, and `ResetCursor()`. In UI Toolkit, elements also support USS `cursor:` (`auto`, `default`, `pointer`, `text`, `crosshair`, `move`, `ew-resize`, `ns-resize`, `nwse-resize`, `nesw-resize`, `not-allowed`) and `VisualElement::SetCursor(CursorStyle)` with automatic hover dispatch and restore on leave.

## Headless Runner & Input Scripts

Run any compiled game executable (or `mercury_player`) directly:

```sh
./my_game/.mercury/build/debug/bin/my_game my_game/my_game.mproj \
  --map res://Content/Maps/main.mmap --headless --frames 120
```

Flags: `--map res://...`, `--headless`, `--frames N`, `--validate [--json]`, `--dump-schema <file>`, `--dump-engine-schema [file|-]`, `--inspect-asset res://...`, `--metal-hud`.

### `MERCURY_INPUT_SCRIPT=<file>`

One command per line: `<frame> <command> ...`

- `press <key>`, `release <key>`, `tap <key>`, `hold <key> <frames>`
- `mouse <left|right|middle> <down|up>`, `look <dx> <dy>`
- `wait map` (pause script until `IsLoadingMap()` is false)
- `dump <file.json> [path; path; ...]`
- `dump_input <file.json>` (writes connected gamepads, active button states, axis values, held keys/mouse, and active input actions as JSON)
- `assert_gamepad button <name> <pressed|released|down|up>` / `assert_gamepad axis <name> [<op>] <value> [tolerance]` (logs a clear diagnostic and exits non-zero on mismatch)
- `capture <file.png>`
- `record start <file.mp4> [w h [fps]]`, `record clip <file.mp4> <frames> [w h [fps]]`, `record stop`
- `log <text...>`, `quit`

`dump`, `dump_input`, `capture` and `record` output paths must stay strictly inside the project root. Relative paths resolve against the project root (not the working directory), and `res://` paths are accepted. Use `.mercury/tmp/` inside the project root for transient script artifacts (e.g. `.mercury/tmp/shot.png`, `.mercury/tmp/input.json`). An absolute path outside the project, a symlink escape, or a `..` path that leaves it is refused and logged as `... skipped: path <p> escapes the project root`; no file is written.

One-shot environment variables without a script:
- `MERCURY_CAPTURE=<file.png>`, `MERCURY_CAPTURE_FRAME=<app_frame>`, `MERCURY_CAPTURE_QUIT=1`
- `MERCURY_RECORD=<file.mp4>`, `MERCURY_RECORD_WIDTH=640`, `MERCURY_RECORD_HEIGHT=360`, `MERCURY_RECORD_FPS=30`, `MERCURY_RECORD_FRAMES=N`, `MERCURY_RECORD_QUIT=1`

The `MERCURY_CAPTURE` and `MERCURY_RECORD` paths follow the same project-root rule. Packaged release builds (games loaded from `.mpack` archives) ignore `MERCURY_CAPTURE*`, `MERCURY_RECORD*` and `MERCURY_INPUT_SCRIPT` on purpose, so environment variables cannot make a shipped game write files. Capture and record from a dev build or the editor's Play instead.
