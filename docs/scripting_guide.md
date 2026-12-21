# C++ &amp; Scripting Guide {#scripting_guide}

[TOC]

Gameplay code, scene systems, and editor extensions are written in C++20. Sources in `Source/`
(or `src/` in legacy v1 projects) link into the game executable via `mercury_add_game`. Optional
editor tools in `Extensions/` (or `system/` in v1) build as reloadable dynamic modules loaded by
the editor.

## Engine Layers {#cpp_layers}

| Type | Responsibility |
|---|---|
| @ref Mercury::Application | Platform window (GLFW), input polling, frame loop, and fixed-step ticking. |
| @ref Mercury::BgfxApplication | Renderer implementation on bgfx (`Mercury::DefaultApplication` alias). |
| @ref Mercury::GameScene | Interface between game state and renderer (no direct graphics API or GLFW calls). |
| @ref Mercury::MapScene | Loads a `.mmap`, owns physics, UI, and audio, and ticks registered behaviours and systems. |
| @ref Mercury::Project &amp; @ref Mercury::AssetDatabase | `.mproj` settings, `res://` resolution, and `.masset` caching. |
| @ref Mercury::Behaviour / @ref Mercury::System | Per-node component scripts (`MERCURY_SCRIPT`) and per-scene subsystems (`MERCURY_SYSTEM`). |

Include headers relative to `mercury/`, for example `#include <scripting/behaviour.h>`,
`#include <scene/map_scene.h>`, and `#include <storage/user_storage.h>`.

## Per-Node Behaviours {#cpp_behaviour}

Subclass @ref Mercury::Behaviour in `Source/` and register it with `MERCURY_SCRIPT(ClassName)`.
Override only the callbacks you need:

| Callback | When it runs |
|---|---|
| `Awake()` | After map nodes are created (runs even on disabled scripts). |
| `OnEnable()` / `OnDisable()` | When the script transitions active or inactive. |
| `OnStart()` | Once, before the first enabled tick or frame. |
| `OnFrame(double dt)` / `OnLateFrame(double dt)` | Once per rendered frame (`OnLateFrame` runs after all `OnFrame` calls). |
| `OnTick(double dt)` | Each fixed simulation step before physics; apply forces here. |
| `OnCollisionEnter/Stay/Leave(GameObject)` | Physics contact callbacks (dispatched at the start of the next tick). |
| `OnTriggerEnter/Stay/Exit(GameObject)` | Trigger overlap callbacks. |
| `OnDestroy()` | When the owning entity is destroyed. |

### Reflection, Events, and Data Assets {#cpp_reflection}

Expose persisted fields via `Reflect`, computed UI values via `ReflectData`, and Inspector-callable
methods via `ReflectMethods`:

```cpp
class Health : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("maxHealth", max_health_).Tooltip("Starting hit points");
    r.Field("onDefeated", on_defeated_);
  }
  void ReflectData(Mercury::Reflector& r) override {
    r.Field("currentHealth", current_);
  }
  void ReflectMethods(Mercury::MethodReflector& m) override {
    m.Method("TakeDamage", [this](float amount) { TakeDamage(amount); });
  }
  void TakeDamage(float amount) {
    current_ -= amount;
    if (current_ <= 0.0f) on_defeated_.Invoke();
  }

 private:
  float max_health_ = 100.0f;
  float current_ = 100.0f;
  Mercury::Event on_defeated_;
};
```

Reflected field types include `bool`, `int`, `float`, `std::string`, `glm::vec2`, `glm::vec3`,
`Mercury::Color`, `Mercury::NodeRef`, `Mercury::AssetRef`, `r.Enum(...)`, `Mercury::Event`, and
`std::vector<T>` (`int`, `float`, `std::string`, `NodeRef`, or `AssetRef`). Register a reflected struct as a custom `.masset` type with
`MERCURY_DATA_ASSET(MyStruct)`.

### Safe Cross-Frame Handles {#cpp_safe_refs}

Raw pointers from `GetComponent<T>()`, `GetBehaviour<B>()`, `GetTransform()`, and `FindObjectsOfType<B>()` can dangle when entities or scenes are destroyed or EnTT pools reallocate. When caching references across frames, prefer the handles in `<scripting/safe_refs.h>`:

- `BehaviourRef<T>` — via `GetBehaviourRef<B>()`, `GetSelfRef()`, or `scene.FindObjectRefsOfType<B>()`. Expires as soon as the behaviour begins destruction.
- `ComponentRef<T>` — via `GetComponentRef<T>()` or `GetTransformRef()`. Re-resolves safely by generational entity ID across EnTT pool reallocations, removal, and scene teardown.
- `AssetHandle<T>` — weak handle to a cached asset with its `res://` path (`Lock()` returns `std::shared_ptr<const T>`).

### Live Hot-Reload & Property Tuning {#cpp_hot_reload}

Play sessions launched by the editor set `MERCURY_HOT_RELOAD=1` (also supported when running a game binary directly with `MERCURY_HOT_RELOAD=1`). `HotReloadManager` watches project files on a background thread and swaps reloaded state at safe `MapScene::OnFrame` boundaries:

- **Assets:** materials (`.masset`), textures, models, shaders (`.shbin`), audio (`.wav`, `.ogg`, `.mp3`, `.flac`, `.maudio`), UI (`.uxml`, `.uss`), input actions (`.minput`), prefabs (`.mprefab`), and animators (`.manim`).
- **Reloadable C++ script modules (`.dylib`/`.so`/`.dll`):** export behaviours using:

```cpp
#include <hot_reload/script_module_abi.h>

MERCURY_HOT_RELOAD_MODULE_BEGIN()
  MERCURY_HOT_RELOAD_REGISTER(PlayerController)
MERCURY_HOT_RELOAD_MODULE_END()
```

- **CLI / MCP control:** `mercury editor play reload status|asset|script` and `mercury editor play tune get|set|material|overrides` wrap the 7 RPC/MCP tools `hot_reload_status`, `hot_reload_asset`, `hot_reload_script` (requires a trusted project), `live_get_property`, `live_set_property`, `live_set_material`, and `live_overrides`.

### Objects, Components, Physics, and Input {#cpp_gameplay}

```cpp
// Scene and components
auto self = GetGameObject();
auto* rb = GetComponent<Mercury::Rigidbody>();
auto* hp = FindWithTag("Player").GetBehaviour<Health>();
auto bullet = Instantiate(bullet_prefab, pos, rot);
LoadMap("res://Content/Maps/level2.mmap");

// Direct key polling (or generated typed GameInput header from .minput)
if (IsKeyJustPressed(Mercury::Key::Space)) jump_queued_ = true;
```

For `.minput` action maps, enable **Code &gt; Generate C++ Header** in **Window &gt; Input Actions**
and buffer `WasPressedThisFrame()` in `OnFrame` for consumption in `OnTick`:

```cpp
#include "Generated/game_input.h"

void OnStart() override {
  if (auto* actions = GetInputActions()) input_.emplace(*actions);
}
void OnFrame(double) override {
  if (input_ && input_->Player.Jump->WasPressedThisFrame()) jump_ = true;
}
void OnTick(double) override {
  if (!input_) return;
  glm::vec2 move = input_->Player.Move->ReadValue<glm::vec2>();
  AddForce(glm::vec3(move.x, 0.0f, -move.y) * force_);
  if (jump_) { /* apply jump */ jump_ = false; }
}
```

## UI Toolkit (UXML and USS) {#cpp_ui}

HUDs and menus are Flexbox `.uxml` documents styled with `.uss` style sheets, attached via a
`UIDocument` component (`GetDocument()`):

```cpp
void OnStart() override {
  auto* root = GetDocument()->rootVisualElement();
  root->SetDataSource(AsDataSource());  // binds Reflect & ReflectData fields
  if (auto* btn = root->Q<Mercury::UI::Button>("pause")) {
    btn->SetCursor(Mercury::UI::CursorStyle::kPointer);
    btn->RegisterCallback<Mercury::UI::ClickEvent>(
        [this](Mercury::UI::ClickEvent&) { TogglePause(); });
  }
}
```

USS supports the inherited `cursor:` property (`auto`, `default`, `pointer`, `text`, `crosshair`,
`move`, `ew-resize`, `ns-resize`, `nwse-resize`, `nesw-resize`, `not-allowed`), automatically
updating the native OS cursor on hover and restoring it on leave. Gameplay scripts can also set
cursors directly through `InputManager::SetStandardCursor(StandardCursor)`,
`SetCustomCursor(const ImageData&, int hot_x, int hot_y)`, and `ResetCursor()`.

## Scene Systems, Hooks, and Storage {#cpp_systems}

Use these extension points for code that spans an entire scene or process:

- **@ref Mercury::System (`MERCURY_SYSTEM`)** — one instance per `MapScene` (networking,
  replication, streaming). Pick a tick phase via `GetPhase()`: `kPreTick` &rarr; behaviours &rarr;
  `kTick` &rarr; `kPostTick` &rarr; physics &rarr; `kPostPhysics`, ordered by `GetOrder()`.
- **@ref Mercury::EventBus** — typed scene-wide pub/sub (`scene.GetEventBus().Publish(evt)` and
  RAII `Subscribe<E>(fn)`).
- **@ref Mercury::AppHook (`MERCURY_APP_HOOK`)** — process-wide lifecycle (`OnPreInit(args)`,
  `OnInit()`, `OnShutdown()`) for CLI flag parsing or service setup. Skipped during editor builds
  and `--dump-schema`.
- **@ref Mercury::RenderHooks** — callbacks at points of the frame (`RenderPassEvent`) that can
  change its `RenderSettings` or add a bgfx view.
- **@ref Mercury::TypeRegistry and Stable GUIDs** — `SerializeComponent` / `DeserializeComponent`
  for network or save snapshots, paired with `scene.Objects().GetGuid(entity)` /
  `FindByGuid(guid)`.
- **@ref Mercury::UserStorage** — cross-platform save and preference storage under `user://...`
  (OS app-data directory on desktop, IndexedDB/IDBFS on Web). Install a custom
  @ref Mercury::UserStorageBackend from a `MERCURY_APP_HOOK` to route saves to Steamworks or EOS:

```cpp
Mercury::mtext::Document doc;
doc.Add("save").properties.Set("level", 3);
Mercury::UserStorage::SaveMTextAsync("user://slots/slot1.mtext", doc,
    [](Mercury::StorageStatus status) {
      if (!status) PDebug::warn("Save failed: {}", status.error);
    });
```

## Editor Extensions {#cpp_editor_ext}

Place editor extensions in `Extensions/`, subclassing @ref Mercury::EditorUI::EditorExtension and
registering with `MERCURY_EDITOR_EXTENSION(ClassName)`:

```cpp
// Extensions/my_tool.cc
#include <extension.h>
#include <console.h>

class MyTool : public Mercury::EditorUI::EditorExtension {
 public:
  void OnLoad(Mercury::EditorUI::EditorContext& ctx) override {
    auto* console = &ctx.GetConsole();
    ctx.AddMenuItem({.menu = "Extensions", .label = "Hello Tool",
                     .callback = [console] { console->Info("Hello!"); }});
  }
};
MERCURY_EDITOR_EXTENSION(MyTool);
```

`EditorContext` exposes `GetConsole()`, `GetScene()`, `GetSettings()`, `AddMenuItem`,
`AddProjectMenuItem`, and `AddAssetImporter`.

@warning Exceptions thrown by extension callbacks are caught and logged; repeated failures fault
and disable the extension.

## Build Settings, SDK, and CLI Builds {#cpp_cmake}

Projects do not keep a `CMakeLists.txt` at the project root. The editor and CLI generate
`.mercury/cmake/CMakeLists.txt` from the `.mproj` file so SDK upgrades update the build rules
automatically. Declare extra preprocessor defines, project-relative include directories, or
libraries under `[build]` in `.mproj`:

```toml
[[build]]
[build.props]
target = "my_game"
defines = ["ENABLE_DEBUG_HUD=1"]
include_dirs = ["third_party/enet/include"]
libraries = ["enet"]
```

Build from the terminal against an installed SDK:

```sh
mercury build ./my_game
mercury build ./my_game --config release
```

To embed %Mercury without a project file, subclass @ref Mercury::GameScene and run it on
`Mercury::DefaultApplication`, or wrap a project with @ref Mercury::RunPlayer.

## File Formats {#cpp_formats}

| Extension | Format | Contents |
|---|---|---|
| `.mproj` | TOML (format 2) | Project metadata, main map, physics, layers/tags, render (TAA/FXAA/FSR), input, crash reporting, and `[build]` settings. |
| `.mmap` | TOML (format 2) | Scene hierarchy (`[[node]]`), external assets (`[[ext_resource]]`), and `[[component]]` properties. |
| `.masset` | TOML (format 2) | Materials, physics materials, panel settings, render textures, post-process profiles, and `MERCURY_DATA_ASSET` types. |
| `.mprefab` | TOML (format 2) | Reusable node subtrees instanced with overrides or via `Instantiate(...)`. |
| `.manim` | TOML (format 2) | Animator controllers (parameters, layers, states, 1D/2D blend trees, transitions). |
| `.minput` | TOML (format 2) | Input action maps, keyboard/gamepad bindings, 2D vector composites, and C++ header config. |
| `.mimport` | TOML | Per-model import overrides (axis convention, scale, max texture size). |
| `.uxml` / `.uss` | XML / CSS | UI Toolkit document trees and style sheets. |

---

API Reference: <a href="namespaces.html">Namespaces</a> &middot; <a href="annotated.html">Classes</a> &middot; <a href="files.html">Files</a>
