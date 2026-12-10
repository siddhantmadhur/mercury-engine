# C++ &amp; Scripting Guide {#scripting_guide}

[TOC]

%Mercury gameplay, scene systems, and editor tools are all written in C++20.
Game code in `Source/` (or `src/` in legacy v1 projects) links directly into your project executable via
`mercury_add_game`, while optional editor tools in `Extensions/` (or `system/` in v1) compile as
reloadable dynamic modules loaded by the editor.

## Core Engine Layers {#cpp_layers}

| Type | Responsibility |
|---|---|
| @ref Mercury::Application | Platform window (GLFW), input polling, frame loop, and fixed-step ticking. |
| @ref Mercury::FilamentApplication | Filament/Vulkan renderer implementation (`Mercury::DefaultApplication` alias). |
| @ref Mercury::GameScene | Contract between game state and renderer (never touches Vulkan/GLFW directly). |
| @ref Mercury::MapScene | Loads a `.mmap`, owns physics/UI/audio, and drives registered behaviours and systems. |
| @ref Mercury::Project &amp; @ref Mercury::AssetDatabase | `.mproj` configuration, `res://` resolution, and `.masset` caching. |
| @ref Mercury::Behaviour / @ref Mercury::System | Per-node component scripts (`MERCURY_SCRIPT`) and per-scene subsystems (`MERCURY_SYSTEM`). |

Include headers relative to `mercury/`, e.g. `#include <scripting/behaviour.h>`,
`#include <scene/map_scene.h>`, `#include <storage/user_storage.h>`.

## Per-Node Behaviours {#cpp_behaviour}

Derive from @ref Mercury::Behaviour in `Source/` and register with
`MERCURY_SCRIPT(ClassName)`. Override only the lifecycle hooks you need:

| Callback | When it runs |
|---|---|
| `Awake()` | Immediately after map nodes exist (may run on disabled scripts). |
| `OnEnable()` / `OnDisable()` | When the script becomes active or inactive. |
| `OnStart()` | Once, before the first enabled tick or frame. |
| `OnFrame(double dt)` / `OnLateFrame(double dt)` | Every rendered frame (and after all `OnFrame` calls). |
| `OnTick(double dt)` | Every fixed simulation step before physics — apply forces here. |
| `OnCollisionEnter/Stay/Leave(GameObject)` | Physics contact callbacks (dispatched at start of next tick). |
| `OnTriggerEnter/Stay/Exit(GameObject)` | Trigger overlap callbacks. |
| `OnDestroy()` | When the owning entity is destroyed. |

### Reflection, Events &amp; Data Assets {#cpp_reflection}

Expose fields to the Inspector and `.mmap` serialization via `Reflect`, computed
UI values via `ReflectData`, and Inspector-callable methods via `ReflectMethods`:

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
    m.Method("TakeDamage", &Health::TakeDamage);
  }
  void TakeDamage(float amount) {
    current_ -= amount;
    if (current_ <= 0.0f) on_defeated_.Invoke(GetScene());
  }

 private:
  float max_health_ = 100.0f;
  float current_ = 100.0f;
  Mercury::Event on_defeated_;
};
```

Supported reflected types include `bool`, `int`, `float`, `std::string`,
`glm::vec2`, `glm::vec3`, `Mercury::Color`, `Mercury::NodeRef`,
`Mercury::AssetRef`, `r.Enum(...)`, `Mercury::Event`, and `std::vector<T>`.
Use `MERCURY_DATA_ASSET(MyStruct)` to register a reflected struct as a custom
`.masset` asset type.

### Objects, Components, Physics &amp; Input {#cpp_gameplay}

```cpp
// Scene & components
auto self = GetGameObject();
auto* rb = GetComponent<Mercury::Rigidbody>();
auto* hp = FindWithTag("Player").GetBehaviour<Health>();
auto bullet = Instantiate(bullet_prefab, pos, rot);
LoadMap("res://Content/Maps/level2.mmap");

// Direct keyboard polling (or generated typed GameInput header from .minput)
if (IsKeyJustPressed(Mercury::Key::Space)) jump_queued_ = true;
```

For Unity-style `.minput` actions, enable **Code &gt; Generate C++ Header** in
**Window &gt; Input Actions** and buffer `WasPressedThisFrame()` in `OnFrame`
for consumption in `OnTick`:

```cpp
#include "generated/game_input.h"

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

## UI Toolkit (UXML &amp; USS) {#cpp_ui}

Player HUDs and menus use Flexbox-laid-out `.uxml` documents styled with `.uss`
sheets, attached via a `UIDocument` component (`GetDocument()`):

```cpp
void OnStart() override {
  auto* root = GetDocument()->rootVisualElement();
  root->SetDataSource(AsDataSource());  // binds Reflect & ReflectData fields
  if (auto* btn = root->Q<Mercury::UI::Button>("pause")) {
    btn->RegisterCallback<Mercury::UI::ClickEvent>(
        [this](Mercury::UI::ClickEvent&) { TogglePause(); });
  }
}
```

## Scene Systems, Hooks &amp; Storage {#cpp_systems}

Use these engine extension points when a feature spans an entire scene or process:

- **@ref Mercury::System (`MERCURY_SYSTEM`)** — one instance per `MapScene`
  (networking, replication, streaming). Choose a tick phase via `GetPhase()`:
  `kPreTick` &rarr; behaviours &rarr; `kTick` &rarr; `kPostTick` &rarr; physics
  &rarr; `kPostPhysics`, ordered by `GetOrder()`.
- **@ref Mercury::EventBus** — typed scene-wide pub/sub (`scene.GetEventBus().Publish(evt)`
  and RAII `Subscribe<E>(fn)`).
- **@ref Mercury::AppHook (`MERCURY_APP_HOOK`)** — process-wide lifecycle
  (`OnPreInit(args)`, `OnInit()`, `OnShutdown()`) for parsing custom CLI flags
  or initializing services. Never runs during editor builds or `--dump-schema`.
- **@ref Mercury::RenderHooks** — pre-render callback receiving live
  `filament::Engine&` and `filament::View&` (e.g. toggling bloom or custom view
  options on the render thread).
- **@ref Mercury::TypeRegistry &amp; Stable GUIDs** — `SerializeComponent` /
  `DeserializeComponent` for network or save snapshots, paired with
  `scene.Objects().GetGuid(entity)` / `FindByGuid(guid)`.
- **@ref Mercury::UserStorage** — cross-platform save/preference storage under
  `user://...` (local OS app-data dir on desktop, IndexedDB/IDBFS on Web). Swap
  in Steamworks or EOS cloud storage by installing a custom
  @ref Mercury::UserStorageBackend from a `MERCURY_APP_HOOK`:

```cpp
Mercury::mtext::Document doc;
doc.Add("save").properties.Set("level", 3);
Mercury::UserStorage::SaveMTextAsync("user://slots/slot1.mtext", doc,
    [](Mercury::StorageStatus status) {
      if (!status) PDebug::warn("Save failed: {}", status.error);
    });
```

## Editor Extensions {#cpp_editor_ext}

Place editor tools in `Extensions/`, deriving from
@ref Mercury::EditorUI::EditorExtension and registering with
`MERCURY_EDITOR_EXTENSION(ClassName)`:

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

`EditorContext` supports `AddPanel`, `AddMenuItem`, `AddInspector`,
`AddProjectMenuItem`, `AddViewportTool`, and `AddAssetImporter`.

@warning Never call `wxEvtHandler::Bind` directly on an editor-owned object with
a lambda from a reloadable module — always use `ctx.Bind(...)` and register
top-level windows with `ctx.TrackWindow(...)` so **Project &gt; Reload Systems**
cleans up safely before unloading.

## Build Settings, SDK &amp; CLI Builds {#cpp_cmake}

Game projects do not maintain their own `CMakeLists.txt`. The editor and CLI
generate `.mercury/cmake/CMakeLists.txt` automatically from your `.mproj` file
(so upgrading %Mercury updates the build pipeline automatically). Declare any
extra preprocessor defines, project-relative include paths, or libraries under
`[build]` in your `.mproj`:

```toml
[[build]]
[build.props]
target = "my_game"
defines = ["ENABLE_DEBUG_HUD=1"]
include_dirs = ["third_party/enet/include"]
libraries = ["enet"]
```

Build from the command line against an installed SDK:

```sh
mercury build ./my_game
mercury build ./my_game --config release
```

To embed %Mercury directly without a project file, subclass
@ref Mercury::GameScene and run it on `Mercury::DefaultApplication`, or wrap a
project with @ref Mercury::RunPlayer.

## File Formats Reference {#cpp_formats}

| Extension | Format | Purpose |
|---|---|---|
| `.mproj` | TOML (format 2) | Project metadata, main map, physics, layers/tags, render (TAA/FXAA/FSR), input, and `[build] target`. |
| `.mmap` | TOML (format 2) | Scene hierarchy (`[[node]]`), external assets (`[[ext_resource]]`), and `[[component]]` properties. |
| `.masset` | TOML (format 2) | Materials, physics materials, panel settings, render textures, post-process profiles, and `MERCURY_DATA_ASSET` types. |
| `.mprefab` | TOML (format 2) | Reusable node subtrees instanced with property overrides or `Instantiate(...)`. |
| `.manim` | TOML (format 2) | Animator controllers (parameters, layers, states, 1D/2D blend trees, transitions). |
| `.minput` | TOML (format 2) | Input action maps, keyboard/gamepad bindings, 2D vector composites, and C++ header config. |
| `.mimport` | TOML | Per-model import overrides (axis convention, scale, max texture size). |
| `.uxml` / `.uss` | XML / CSS | UI Toolkit document trees and style sheets. |

---

API Reference: <a href="namespaces.html">Namespaces</a> &middot; <a href="annotated.html">Classes</a> &middot; <a href="files.html">Files</a>
