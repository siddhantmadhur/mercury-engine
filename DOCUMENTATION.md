# Mercury Engine Documentation

How Mercury works, from the application loop to the renderer. For what Mercury is, how to build it and its license, see the [README](README.md). Planned work is in [GOAL.md](GOAL.md).

## Contents

- [Overview](#overview)
- [Projects and the editor](#projects-and-the-editor)
- [File formats](#file-formats)
- [Components](#components)
- [Rendering](#rendering)
- [Scripts](#scripts)
- [UI Toolkit](#ui-toolkit)
- [Shipping a game](#shipping-a-game)
- [Importing a Unity project](#importing-a-unity-project)
- [Testing](#testing)

## Overview

Mercury is a C++ engine for producing games, covering windowing, input, rendering, physics, audio, UI and memory. Game logic is written in AngelScript, run by an embedded AngelScript engine. Its design has three layers:

- **Application** (`Mercury::Application`) handles the platform-level work: creating the window and taking mouse, keyboard and controller input. Platform-specific code is kept to as little of the codebase as possible.
- **Scenes** (`Mercury::GameScene`) are a state of the game. They manage objects, their properties and physics, and know nothing about drawing or windowing.
- **Primitives** are the minimum a scene must hand over to get an object on screen. The Application turns them into buffers and draws them. How primitives are batched or pooled (for example one texture atlas to cut draw calls) is up to the scene.

Source layout under `mercury/`: `application` (Filament renderer), `materials` (Filament `.mat` definitions), `scene`, `components`, `physics_engine`, `animation`, `audio`, `input`, `ui`, `scripting`, `serialization`, `project`, `pack` and `os`.

## Projects and the editor

Games are projects, like in Unreal Engine, Unity and Godot, rather than hand-written `GameScene`s. `examples/pong` (2D) and `examples/roll_a_ball` (3D, after Unity's tutorial) are complete examples; `examples/breakout` and `examples/space_invaders` are the classic arcade games built the same way. `examples/monkey_ball` is a Super Monkey Ball style stage with a HUD and pause menu. `examples/cpp_hello` is the minimal C++ gameplay example. Every example has a replay in `Tests/`.

```
pong.mproj                    project settings (name, layout_version, main map, window size)
Source/*.cc, Source/*.h       C++ gameplay and runtime systems (Source/Generated/ for codegen)
Extensions/*.cc, *.h          editor extension modules (optional, loaded by the editor)
Content/Maps/main.mmap        maps: nodes and their components
Content/Materials/*.masset    materials and physics materials
Content/Assets/*              textures, models, audio and data assets
Content/Interface/*           UI Toolkit documents (.uxml) and stylesheets (.uss)
Content/Input/*.minput        input action maps (optional)
Content/Animations/*.manim    animator controllers (optional)
Content/Prefabs/*.mprefab     reusable node prefabs (optional)
Tests/*.input                 scripted playback tests (optional, excluded from builds)
Builds/                       packaged release builds (optional, excluded from packs)
.clangd                       generated on every project open
.mercury/                     generated: managed CMakeLists.txt, schema, stamp, build trees (not committed)
```

Older layout v1 projects (`src/`, `system/`, `maps/`, `assets/`, `ui/`, `input/`, `animations/`, `tests/`) remain fully supported without forcing migration. When opening an older project, the editor offers a **Migrate Project Structure** dialog (also available under **Project > Migrate Project Structure...** or via `mercury migrate <project> [--dry-run] [--backup]`) that previews and upgrades folders, `res://` references, and C++ includes across layout versions.

Projects without C++ gameplay can run with the shared executable,
`mercury_player`. A project with C++ gameplay names its own CMake target in
`[build] target` and builds into `.mercury/build/<config>` against the
editor's SDK.

Open a project with the editor:

```sh
mercury editor examples/pong/pong.mproj
# or no argument for the project launcher
```

The editor has a Hierarchy, Inspector, Scene view, Project browser and Console. Double-click a script file (or use **Open** in the Project Browser) to open it in an external editor; **File > Preferences** configures the external editor command, which supports `{project}` and `{file}` placeholders. On macOS, **Project > Metal Performance HUD on Play** (also available on the toolbar as **Metal HUD** and in **File > Preferences**) launches Play with `MTL_HUD_ENABLED=1` for the game process only so Metal's FPS, GPU, and memory statistics overlay is visible over the game without affecting the editor. Lines in the Console that name a C++ source location (`Source/ball.cc:42:5` or legacy `src/ball.cc:42:5`, from a build error or log) open that file when clicked.

- **Creating nodes:** GameObject menu, **+ Create** in the Hierarchy, or right-click a node for a child. You can add empty nodes, 3D objects (cube, sphere, capsule, cylinder, plane, quad, each with a matching collider), 2D sprites, directional lights and cameras. New projects from the launcher start from a 2D or 3D template.
- **Scene view:** opens in 2D or 3D to suit the map (the **2D** button switches). Click to select, drag to move (along the ground in 3D), **Move / Rotate / Scale** handles on W / E / R, Ctrl to snap. F frames the selection.
  - 2D: right or middle drag pans, wheel zooms.
  - 3D: right drag looks around (W/A/S/D/Q/E to fly, Shift for speed), Alt + left drag orbits, middle drag pans, wheel zooms.
- **Play** saves the map, builds the C++ target if present and runs the game as its own process (`<target>` or `mercury_player <project> --map <map>`), with output in the Console. **Build Project** only builds the C++ target, which refreshes the component schema the Inspector uses. There is no hot reload: Play restarts the game.

Run a project without the editor with its built game executable (or `./build/release/bin/mercury_player <project.mproj> [--map res://maps/x.mmap]` for engine-only projects). `--dump-schema file` writes the project's component schema.

The player also has options the `mercury` CLI and other automation use; every one of them that prints does so on stdout, so the output can be parsed:

- `--dump-engine-schema [file|-]` writes the engine's own component types as JSON and exits. `-` or no value means stdout. Unlike `--dump-schema` it needs no project.
- `--validate [--json]` reports the project's problems as text (or JSON) and exits 1 when there are errors, 0 otherwise.
- `--inspect-asset res://assets/x.masset` prints one asset of the project as JSON and exits 1 if the asset does not exist.
- `--headless` renders offscreen without a window (same mechanism as the editor's hosted mode); Vulkan still needs a working driver, so CI images without one fail at start.
- `--frames N` steps exactly N frames and exits 0. With `--headless` this plays a game with no display: `mercury_player examples/roll_a_ball/roll_a_ball.mproj --headless --frames 30`. CTest covers it as `mercury_player_headless_frames`.
- `--metal-hud` sets `MTL_HUD_ENABLED=1` before renderer initialization on macOS so `mercury_player` and game executables show Metal's FPS, GPU, and memory HUD (no-op on other platforms).

A game's app hooks cannot reuse these option names (`--dump-engine-schema`, `--validate`, `--json`, `--inspect-asset`, `--headless`, `--frames`, `--metal-hud`): the player recognizes them itself, so they never reach the hooks' `argv`.

## File formats

`.mproj`, `.mmap` and `.masset` share one text format: TOML, so people and LLMs can read, diff and edit it by hand. A file starts with a header table that names the file type and carries `format = 2` and `editor_version`; sections follow as `[[tag]]` array-of-tables, grouped by tag, with section attributes as scalar keys and section properties in a `[tag.props]` sub-table:

```toml
[mmap]
format = 2
editor_version = "1.0.0"

[[component]]
node = "Ball"
type = "Transform"
[component.props]
scale = { vec3 = [2.0, 2.0, 1.0] }

[[component]]
node = "Ball"
type = "SpriteRenderer"
[component.props]
material = { ext = "1" }

[[component]]
node = "Ball"
type = "Ball"
[component.props]
speed = 60.0

[[ext_resource]]
id = "1"
path = "res://assets/white.masset"
type = "Material"

[[node]]
name = "Pong"

[[node]]
name = "Ball"
parent = "."
```

- Sections are grouped by tag (`[[component]]` before `[[ext_resource]]` before `[[node]]`); within a tag the file's original order is kept, so parent nodes still come before their children.
- `parent` and `node` are paths from the root node: `.` is the root, `Ball` a child of the root, `Walls/Left` a grandchild. Parents come before their children.
- Values are `true`, `3`, `1.5`, `"text"`, `{ vec2 = [x, y] }`, `{ vec3 = [x, y, z] }`, `{ color = [r, g, b, a] }`, `{ path = "Walls/Left" }`, `{ ext = "1" }`, `{ res = "res://..." }` or plain arrays. Comments start with `#` but are not kept when the editor saves.
- `format` and `editor_version` are written by the engine; a file whose `format` is newer than the engine's is rejected. The old format 1 layout is not supported (pre-1.0).
- `res://` paths are relative to the folder holding the `.mproj`.
- Fields left at their default value are omitted.

Other files:

- `.mprefab`: a node tree in the map format. A map node with `instance = "res://gun.mprefab"` copies it (or `instance = { ext = "1" }` pointing at a `[[ext_resource]]`); component sections for the instance (or its children) override single values, and `removed = true` in `[component.props]` drops a component. Scripts copy with `Instantiate(...)`.
- `.manim`: an animator controller (`[[parameter]]`, `[[layer]]`, `[[state]]` with a clip or a 1D/2D blend tree, `[[transition]]` with conditions and exit time).
- `.minput`: input actions (Unity's Input System): `[[action]]` sections (attributes `name`, `type`, `control`) with `bindings` such as `"<Keyboard>/space"` and `"<Gamepad>/buttonSouth"` in `[action.props]`, and 2D vector `composites`. `[[map]]` sections list the action maps, and the `[minput]` header's `class` and `header` name the generated C++ header file and struct. The `.mproj` names it in `[[input]]` (`[input.props]`).
- `.mimport` next to a model: `convention = "unity"` imports it the Unity way (180 degrees about Y, file units); `[[import]]` (`[import.props]`) `model_convention` in the `.mproj` sets the default. `scale` resizes it and `max_texture_size` (default 8192) scales larger textures down.

Models bring their own materials: base color and texture, opacity, emission (`Ke`, `map_Ke`), normal maps (or `bump` height maps, converted to normal maps on import) and, for OBJ, glossiness from `Ns`/`Ks`. Texture names are matched case-insensitively.

`.mproj` sections: `[[physics]]` (`[physics.props]`: `gravity = { vec3 = [0.0, -9.81, 0.0] }`, `tick_rate = 50`), `[[layers]]`, `[[tags]]` (set on a node with `layer =` and `tag =`), `[[render]]` (SSAO and outline settings), `[[input]]`, `[[import]]` and `[[build]]` (`[build.props]`: game output folder, and `target = "my_game"` when the gameplay is C++).

## Components

A node's `position`, `rotation` and `scale` are local: relative to its parent. The node tree is kept when a map loads, and each node's Transform holds both the local values and the world values composed from the parent chain: world position = parent position + parent rotation applied to (parent scale times local position), world rotation = parent rotation times local rotation, and world scale = parent scale times local scale, so rotation and scale are inherited by children. Changing a node moves its children with it. Scripts see the world `position`, `rotation` and `eulerAngles` of a `GameObject`, and its `localScale`. Shapes have unit size at scale 1 (1x1x1 cube, sphere 1 across, capsule 1 across and 2 tall), like Unity's. Asset types are `Material`, `PhysicsMaterial`, `PanelSettings`, `RenderTexture`, `PostProcessProfile` and any data assets scripts declare.

| Component | What it does |
|---|---|
| `Transform` | `position`, `rotation` (Euler degrees, applied X, then Y, then Z) and `scale` |
| `SpriteRenderer` | An unlit quad on the XY plane, sized by the scale (2D) |
| `MeshRenderer` | A lit `mesh`: `cube`, `sphere`, `capsule`, `cylinder`, `plane`, `quad`, or `model` with a `.obj`/`.gltf`/`.glb`/`.fbx` file (node tree, materials, skin and clips; `node` draws one part, `materials` overrides them) |
| `Camera` | Looks along its -Z. `fit_height` makes a 2D camera; also `fov`, clip distances, `background`, `skybox` + `skybox_intensity`, `clear`, `culling_mask`, `depth`, `overlay` (drawn over `base_camera`), `target_texture`, `post_processing` |
| `DirectionalLight` | Sunlight along its -Z: `color`, `intensity`, `ambient`, `ground_ambient`, `cast_shadows` (see [Lighting](#lighting)) |
| `PointLight` | Light in every direction: `color`, `intensity`, `range` (Unity's falloff; up to 16 per map). Soft shadows that widen with `radius`; `shadows = "hard"` or `"none"` changes that |
| `AreaLight` | A glowing rectangle of `size` in the node's XY plane, shining along -Z. `color` * `intensity` is its radiance. The Filament renderer approximates it with a spot light; up to 4 per map |
| `LightProbeVolume` | A room-capture light probe at the node: the renderer draws the scene from it into a cubemap and lights everything with it, so mirrors reflect the room and walls bleed color. `bounces` (captures), `intensity`, `capture_size` (see [Lighting](#lighting)) |
| `Rigidbody` | Static, kinematic or dynamic motion, `mass`, locked axes, damping, gravity |
| `BoxCollider`, `SphereCollider`, `CapsuleCollider`, `CylinderCollider`, `PlaneCollider`, `MeshCollider` | Collision shapes, scaled by the Transform, with a `center`; a node may have several. `is_trigger` reports overlaps without pushing |
| `CharacterController` | Unity's: `Move(displacement)`, `IsGrounded()`, slopes and steps, resizable at run time |
| `Animator` | Plays a `.manim` controller (parameters, blend trees, transitions, layers) on the node's model |
| `AudioSource`, `AudioListener` | Sound playback (miniaudio) with 3D attenuation; `Play`, `Stop`, `PlayOneShot` |
| `TextMesh` | SDF text in the world (TextMeshPro 3D) |
| `PostProcessVolume` | Picks a `PostProcessProfile` asset (see [Post-processing](#post-processing)) |
| `UIDocument` | Shows a `.uxml` document on screen (see [UI Toolkit](#ui-toolkit)) |

## Rendering

Mercury renders with [Filament](https://github.com/google/filament) (Google's
PBR engine), on its Vulkan backend. Filament owns the GPU: device, swapchain,
pipeline state, shadow maps and post-processing are the library's, so the
engine only translates its own world into Filament objects.

- `mercury/application/filament_application.{h,cc}` — the `Application` and
  `RenderHost` implementation: Engine/Renderer/SwapChain lifetime, one `View`
  per output (window, editor viewport, camera preview, UI Builder canvas) and
  the pixel readbacks the editor copies out.
- `mercury/application/filament/filament_renderer.{h,cc}` — mirrors the ECS
  into a Filament `Scene`: `RenderMesh` draws become renderables (with skins),
  `ImageData` becomes textures, `SceneLighting` becomes a sun, point lights and
  a constant ambient `IndirectLight`.
- `mercury/application/filament/filament_ui.{h,cc}` — draws
  `UI::UIDrawData` with Filament (one renderable per command, textures from
  `UITextureRegistry`).
- `mercury/materials/*.mat` — Mercury's material definitions. `matc`
  (built by `//third_party:filament_build`) compiles them to `.filamat` at
  build time; the player and editor read them from `mercury/materials` (or
  from `engine.mpack` in a shipped build).

### Frame outline

1. `FilamentRenderer::SyncScene` reconciles the registry: new/changed
   `RenderMesh` entities are rebuilt, transforms and bones updated, lights
   rebuilt when their values changed.
2. The main camera becomes the window's scene view; the game's
   `UI::UIDrawData`, when there is one, is drawn by a second view over it
   (`BlendMode::TRANSLUCENT`).
3. Editor outputs render into `RenderTarget`s (colour + depth textures) and
   are copied to the CPU with `Renderer::readPixels`; `CopyScenePixels`,
   `CopyPreviewPixels` and `CopyUIPreviewPixels` hand those buffers to the
   editor.
4. Filament's own passes follow: shadow maps, GTAO/SSAO, bloom, tonemapping
   and anti-aliasing are all library features enabled through `View` options.

### Lighting

Materials are Filament's physically-based `lit` model (metallic/roughness,
image-based ambient). `SceneLighting` maps onto:

- **Directional light** → a Filament `SUN` (colour × intensity in lux), with
  shadow maps.
- **Point lights** → Filament `POINT` lights (lumens), with per-light shadow
  bias and bulb radius.
- **Area lights** → a Filament `SPOT` aimed along the rectangle's normal.
  Filament has no rectangle light; the spot is the native approximation.
- **Ambient (`ambient`, `ambient_ground`)** → a constant ambient
  `IndirectLight` built from spherical harmonics; the two colours are
  averaged, so the hemispheric gradient the old renderer had is gone.
- **Skybox panoramas** (`.png`, `.jpg`, `.hdr`) → prefiltered with Filament's
  `IBLPrefilterContext` into a `Skybox` and an `IndirectLight` with specular
  reflections and irradiance. `skybox_intensity` is the `IndirectLight`
  intensity in lux; `clear = "color"` keeps the panorama out of the frame
  while still using it for image-based light and reflections.
- **Soft shadows** → Filament's PCSS (`View::setShadowType`); the light's
  physical size (`radius`, or the area light's rectangle) sets the penumbra.

- **`LightProbeVolume`** → a room-capture probe. The renderer draws the
  scene from the node's position into the six faces of a cubemap (six
  Filament `View`s at 90 degrees, rendered with `renderStandaloneView`),
  filters it with `IBLPrefilterContext` (specular and irradiance) and sets
  the result as the scene's `IndirectLight`. Each of `bounces` captures is
  lit by the one before it. While a probe is in the map it replaces the
  skybox's and the ambient's image-based light (a skybox can still be drawn
  as the background); the ambient only reaches the final image through the
  captured bounces, so raise the probe's `intensity` to compensate. It is
  captured once the scene has been still for a few frames, and again after
  the scene, its lights or the probe change.

### Post-processing

`RenderSettings`/`PostProcessProfile` are applied to each Filament `View`:
tonemap and exposure through `ColorGrading`, bloom, vignette, GTAO,
screen-space reflections (mirrors and glossy surfaces), and PCSS soft
shadows.

Anti-aliasing and upscaling are project options in the `.mproj`'s `[render]`
section (the editor's Build Game dialog writes them), not part of a profile:
`anti_aliasing = "none" | "fxaa" | "taa"` (default `taa`; a legacy `fxaa`
bool is read only when `anti_aliasing` is absent), and the optional AMD FSR 1
upscaler, `fsr = true`, with `fsr_quality = "high" | "ultra"`,
`render_scale` (0.5 to 1, default 0.75) and `fsr_sharpness` (0 to 1, default
0.9). FSR applies to the window's scene view and the editor's scene viewport
only; render textures, previews and the UI stay at native resolution. TAA
adds Filament's motion vectors pass and runs only on the main scene views;
other views (render textures, previews) use FXAA when the project chose TAA.
FSR 1 expects a well anti-aliased image, so pair it with TAA.

The default anti-aliasing is now TAA (it used to be FXAA), and a
`PostProcessProfile`'s `antialiasing` key is no longer read; anti-aliasing
comes only from the project. Filament's motion vectors do not capture skinned
meshes, so animated characters rely on TAA's neighbourhood clamping and may
show slight smearing.

Refraction uses Filament's cubemap mode so it also works on
MoltenVK, where the screen-space refraction pass currently draws nothing.

### Material notes

- `lit_opaque`, `lit_opaque_double_sided`, `lit_transparent`,
  `lit_transparent_double_sided`, `unlit` and `text_sdf` are the shipped
  materials. culling and blending are compile-time material properties, which
  is why each combination exists.
- Parameters set per draw: `baseColor` (linear), `baseColorMap` (always
  bound — Filament panics on unbound samplers), `tiling`, `offset`,
  `metallic`, `roughness` (`1 - smoothness`) and `emissive`.
- Material variables (`uiParams`, `uiOutline` in `ui.mat`) come from custom
  vertex attributes (`CUSTOM0`, `CUSTOM1`); the vertex shader copies them with
  `getCustom0()` so the fragment can read `variable_*`.

## Scripts

Gameplay is written in C++ (`MERCURY_SCRIPT` components, `MERCURY_SYSTEM` runtime systems, and
`MERCURY_EDITOR_EXTENSION` editor systems). Every registered component is recorded in the
`TypeRegistry`, shows its `Reflect` fields in the Inspector, and is saved in a `.mmap` by name.

### C++ scripts

Projects compile C++ gameplay into their own executable. C++ scripts live in
`Source/` (or `Extensions/` for editor extensions; legacy v1 projects use `src/` and `system/`); the editor's **New Script** dialog writes a template pair.
Derive from `Mercury::Behaviour`, describe fields in `Reflect`, and register
the class with `MERCURY_SCRIPT` in its `.cc` file:

```cpp
// src/spinner.h
#pragma once
#include <scripting/behaviour.h>

class Spinner : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("Degrees per second");
  }
  void OnFrame(double dt) override {
    GetTransform().ChangeRotate({0.0f, speed * static_cast<float>(dt), 0.0f});
  }
  float speed = 90.0f;
};
```

```cpp
// src/spinner.cc
#include "spinner.h"
MERCURY_SCRIPT(Spinner);
```

The lifecycle hooks (`Awake`, `OnStart`, `OnFrame`, `OnLateFrame`, `OnTick`,
`OnCollisionEnter`, ...) and `Reflect` fields are serialized to `.mmap` by name.
`MERCURY_DATA_ASSET(T)` registers a reflected struct as a `.masset` type.
`.mercury/` holds generated build outputs and component schemas and should not be committed;
the editor never loads game code, and instead runs the built executable with
`--dump-schema .mercury/scripts.mschema` to inspect components and fields.

A project with C++ gameplay names its executable target (and optional
declarative build settings):

```toml
[[build]]
[build.props]
target = "my_game"
# defines = ["ENABLE_DEBUG_HUD=1"]
# include_dirs = ["third_party/enet/include"]
# libraries = ["enet"]
```

The editor manages `.mercury/cmake/CMakeLists.txt` automatically from `.mproj`
(calling `mercury_add_game` and `mercury_add_editor_system`) so game projects do
not carry their own `CMakeLists.txt` or preset files and automatically inherit
build-pipeline updates when the editor upgrades. Play/Build configure and build
into `.mercury/build/<config>` against the editor's SDK (`-DMercury_DIR=...`),
and from a terminal you can run `mercury build [project]`. C++ sources must be
under `src/`; files left under `scripts/` are not compiled. Projects without
`[build] target` keep using `mercury_player`.

**New Script.** The Project Browser's **Create > Script...** dialog creates
one of four kinds, previews the exact files, validates the class name and
refuses to overwrite; **Create > C++ System...**/**Editor System...** jump
straight to those kinds, and **Add Component > New Script...** offers the two
gameplay kinds. "Open after creating" opens the `.cc` (or the `.as` in the
built-in editor), and the choice plus the last kind are remembered.

| Kind | Files | Registration |
|---|---|---|
| C++ Behaviour | `Source/<snake>.h`, `Source/<snake>.cc` | `MERCURY_SCRIPT` |
| C++ System | `Source/<snake>.h`, `Source/<snake>.cc` | `MERCURY_SYSTEM` |
| C++ Editor System | `Extensions/<snake>.h`, `Extensions/<snake>.cc` | `MERCURY_EDITOR_EXTENSION` |

**Systems and hooks.** A component is one instance per node; a feature such as
networking is one instance per scene. Derive from `Mercury::System`, register
with `MERCURY_SYSTEM`, and choose a tick phase: `kPreTick` (receive, before
gameplay), `kTick`, `kPostTick` (before physics) or `kPostPhysics` (send,
after physics). `OnRegister`/`OnMapLoaded`/`OnTick`/`OnShutdown` receive the
`MapScene`. `Mercury::AppHook` (registered with `MERCURY_APP_HOOK`) runs
process-wide setup and reads custom game options; the player accepts unknown
`--options` only when a hook exists. `scene.GetEventBus()` is a typed
publish/subscribe bus with RAII subscriptions. `Mercury::RenderHooks` receives
Filament's `Engine` and `View` around the main render, and a
`FilamentApplication` exposes `GetEngine`/`GetRenderer`/`GetScene`/`GetView`/
`GetCamera`. `AssetImporterRegistry` maps extensions to asset types;
`TypeRegistry::SerializeComponent`/`DeserializeComponent` snapshot a component
(for replication or saves), and `scene.Objects().GetGuid(entity)` /
`FindByGuid(guid)` give stable entity ids. See `docs/cpp_api.dox` for examples,
including linking a library such as ENet with `target_link_libraries`.

**Editor extensions.** Put an `EditorExtension` (registered with
`MERCURY_EDITOR_EXTENSION`) in `system/`; the editor builds it as a dynamic
MODULE and loads it while the project is open. `EditorContext` registers
panels, menu entries, custom inspectors, Project Browser menu entries, viewport
tools and asset importers. Always bind wx handlers through
`context.Bind(...)` (never directly) and call `context.TrackWindow(...)` for
windows the module creates. `Project > Reload Systems` rebuilds and reloads
the module; the ABI and engine version (major.minor) are checked at load, and
exceptions from module callbacks are logged and eventually fault the module.

**Workspace trust.** Configuring/building a project's CMake tree and loading
its editor modules execute project-supplied code, so both are gated. The first
native build asks; the answer is stored per canonical path in
`~/.config/mercury/editor.cfg` (`[trust] trusted` / `distrusted`) and can be
changed with **Project > Trust Editor Systems**. First trust removes shipped
`.mercury/build` and `.mercury/systems`; after that a build folder must carry
the editor's marker. Opening a project, reading data and generating `.clangd`
do not require trust; the build layer itself also refuses an untrusted project.

**SDK and language server.** A packaged editor ships the SDK in
`Contents/Resources/sdk` (`include/mercury`, `include/editor`, third-party
headers, `lib/` archives and `cmake/MercuryConfig.cmake`). The editor writes
`.clangd` (pointing clangd at `.mercury/build/debug` with fallback include
flags) on every open, and links `compile_commands.json` at the project root
only after a configure it ran. For a command-line build:

```sh
export MERCURY_SDK=/Applications/Mercury.app/Contents/Resources/sdk
cmake --preset debug -DMercury_DIR="$MERCURY_SDK/cmake"
cmake --build --preset debug
```

A Vulkan SDK is required at configure time; the packaged app carries the
MoltenVK runtime, not the headers. `examples/cpp_hello` is a complete C++
project: its `src/hello_system.cc` uses the EventBus, `hello_app_hook.cc` reads
`--greeting`, and `hello_render.cc` toggles Filament bloom with **F2**.

## UI Toolkit

In-game UI (HUDs, menus, inventories) uses Mercury's UI Toolkit, a copy of Unity's: layouts in **UXML**, styles in **USS**, a tree of `VisualElement`s laid out with flexbox (Yoga) and drawn by the engine's renderer with SDF text. The editor itself and its tool windows use GPUI (Rust), not UI Toolkit and not Dear ImGui; UI Toolkit is what players see.

```xml
<!-- ui/hud.uxml -->
<ui:UXML xmlns:ui="Mercury.UI">
    <Style src="hud.uss" />
    <ui:Label name="score" class="score">
        <Bindings><ui:DataBinding property="text" data-source-path="score" /></Bindings>
    </ui:Label>
    <ui:Button name="pause" text="Pause" />
</ui:UXML>
```

```css
/* ui/hud.uss */
.score { font-size: 32px; color: #FFE433; -unity-font-style: bold; }
.unity-button:hover { scale: 1.05 1.05; transition: scale 0.15s ease-out; }
```

Add a `UIDocument` component to a node (`source_asset` is the `.uxml`, `panel_settings` an optional `PanelSettings` asset for scaling and theme), then in a script:

```cpp
void ReflectData(Mercury::Reflector& r) override {  // bindable, not saved
  r.Field("score", score_);
  r.Property("time", [this] { return Mercury::mtext::Variant(FormatTime()); });
}
void OnStart() override {
  auto* root = GetDocument()->rootVisualElement();
  root->SetDataSource(AsDataSource());              // bindings read ReflectData/Reflect
  root->Q<Mercury::UI::Button>("pause")->clicked += [this] { Pause(); };
  root->Q("banner")->EnableInClassList("hidden", false);
}
```

Controls: Label, Button, Toggle, RadioButton, Slider, SliderInt, ProgressBar, TextField, IntegerField, FloatField, ScrollView, ListView, Foldout, GroupBox, Image. Also `Q<T>()`/`Query<T>()`, trickle-down and bubbling events (`RegisterCallback<ClickEvent>`, `ChangeEvent<T>`, pointer, keyboard, navigation, focus), USS selectors with `:hover`/`:active`/`:focus`/`:checked`/`:disabled`, variables, transitions, 9-slicing, rich text, and `generateVisualContent` with a `Painter2D` for custom drawing. The default look is `mercury/ui/resources/default_theme.uss`, after Unity's runtime theme.

**Window > UI Builder** (or double-clicking a `.uxml`) edits documents visually: style sheets and selectors, the element hierarchy, a control library to drag from, a live canvas drawn by the game's renderer (with a Preview mode) and an Inspector for attributes, classes, bindings and styles. **+ Create** in the Project panel makes new UI documents, style sheets and panel settings.

**Window > Input Actions** (or double-clicking a `.minput`) edits input actions like Unity's Input Actions editor: action maps on the left, the selected map's actions with their bindings and 2D vector composites in the middle (right-click an action to add either), and the selection's properties on the right. A binding's control path can be typed, picked from the list (with search), or set with **Listen** by pressing the key or gamepad button. **Save** (Ctrl+S) writes the `.minput` and, if **Code > Generate C++ Header** is on, a C++ header struct with action pointers and constants (rewritten only when it changes). **Use as Project Actions** sets `[input] actions` in the `.mproj`. **+ Create > Input Actions** makes a file with Unity's default Player map (Move, Look, Jump, Fire); the first one becomes the project's actions.

## Shipping a game

**Project > Build Game...** makes a folder you can ship, like Source 2's release builds with `.vpk` files. In a development editor it builds a Release `mercury_player` from the engine checkout; a released editor reuses the Release player bundled with it. It minifies the scripts and packs the assets into a few archives instead of thousands of loose files:

```
Builds/Pong/pong          the game: a copy of mercury_player (pong.exe on Windows)
Builds/Pong/engine.mpack  compiled materials, the default UI theme and fonts
Builds/Pong/engine.mindex index: hash table of path -> archive, offset and size
Builds/Pong/game.mpack    the project: .mproj, maps, assets, UI, textures, models and
                          the minified .mercury/scripts/game.js (+ game.js.map)
Builds/Pong/game.mindex   index of game.mpack and the archives below
                          (game_001.mpack, game_002.mpack, ... past the chosen size)
```

- The dialog's "Split game.mpack into files of" option (single file, 100 MB, 256 MB, 512 MB, 1 GB, 2 GB; 256 MB default) is remembered in the editor settings as `pack_size_mb`.
- The output folder is saved in the `.mproj` as `[build] output`.
- Hidden folders such as `.mercury/` and `Builds/` are left out.
- Each file is compressed with zlib unless that saves under 5% (PNGs and fonts are stored as is), and has a CRC-32 checked on read.
- When the executable starts without a project argument and finds `game.mpack` next to itself, it runs from the packs. Everything else (editor, Play, Build, tests) reads loose files.

The format is described in `mercury/pack/mpack.h`. The reader and the VFS that mounts packs (`mercury/os/filesystem.h`) are in the engine; the packing step is in `editor/release_build.cc`.

On macOS, `mercury editor package` wraps that output in a self-contained `.app` via the running editor's RPC pipeline (or from existing packs with `--packs`):

```sh
mercury editor package --project examples/pong/pong.mproj
open examples/pong/Builds/Pong-macos/Pong.app
```

It packs `game.mpack`/`engine.mpack` via the editor (with the same split, compression and CRC rules as Build Game) and puts them in `Contents/Resources`. The player, the Vulkan loader (`libvulkan`) and MoltenVK are copied into the bundle, their install names are rewritten to `@rpath`, and a relative `vulkan/icd.d/MoltenVK_icd.json` tells the loader to use the bundled driver, so nothing points at the checkout or Homebrew. The bundle is ad-hoc signed by default; pass `--identity "Developer ID Application: ..."` for a distributable, hardened-runtime signature and `--zip` to also produce a zip for `ditto`/notarization.

`--target editor` packages the editor instead, as a complete development and packaging install:

```sh
mercury editor package --target editor --name "Mercury Editor" --zip
```

Its bundle contains the editor and `mercury_player` in `Contents/MacOS`, the loose UI theme/fonts and compiled materials in `Contents/Resources/ui` and `Contents/Resources/materials`, the Vulkan loader and MoltenVK, and the engine's static libraries in `Contents/Resources/engine/lib`. Play therefore runs the bundled player, and Build Game packages a game without a compiler or the engine checkout: it reuses the bundled Release player and engine resources, then copies the player's runtime libraries (`Contents/Resources/engine/player-libs.txt`) and a `vulkan/icd.d` manifest next to the game so the output folder is self-contained. Pass `--no-engine-libs` to leave the static libraries out of an editor bundle.

## Importing a Unity project

`scripts/unity_import/unity_import.py` converts a Unity project's scenes, prefabs, materials, ScriptableObjects, animator controllers, input actions, UXML/USS, panel settings and volume profiles to Mercury files, and copies models, textures, sounds and fonts. Unity's left-handed axes become Mercury's by mirroring Z. Scripts are ported by hand; a Python script map tells the importer which C++ `MERCURY_SCRIPT` class takes each C# script and how to convert its fields. `project-iso-mercury/import/run_import.sh` is a complete example, and `python3 -m unittest discover -s scripts/unity_import` tests the conversions.

## Testing

- `cmake --build --preset check` builds and runs the unit tests for the formats, maps, reflection, primitive meshes, rotations, `.mpack` archives, the UI Toolkit (USS, UXML, cascade, layout, events, bindings, drawing) and gameplay (events, triggers, raycasts, CharacterController, prefabs, models, animator controllers, input scripts). `tests/example_projects_test.cc` builds each example's C++ target, loads its schema and checks that every map component, property and resource exists. Each example has an input script in `examples/<name>/tests/` that plays it.
- `./build/release/bin/editor_smoke <project> <script>` replays scripted input into the editor.
- `MERCURY_INPUT_SCRIPT=walk.txt` does the same for a game (`120 press w`, `200 look 30 0`, `240 tap f`, `260 capture shot.png`, `300 quit`; a missing folder in a capture path is created; see `mercury/input/input_script.h`), stepping exactly 1/60 s per frame so runs repeat. `dump`, `capture` and `record` paths resolve against the project root and must stay inside it: an absolute path outside the project, or a `..` path that leaves it, is refused with an `escapes the project root` error and nothing is written.
- `MERCURY_CAPTURE=frame.png` (plus `MERCURY_CAPTURE_FRAME=n` and `MERCURY_CAPTURE_QUIT=1`) on any Mercury program saves a screenshot of a frame. `MERCURY_CAPTURE` and `MERCURY_RECORD` paths follow the same project-root rule.
- Packaged release builds (games loaded from `.mpack` archives) ignore `MERCURY_CAPTURE*`, `MERCURY_RECORD*` and `MERCURY_INPUT_SCRIPT` on purpose, so environment variables cannot make a shipped game write files. Capture from a dev build or the editor's Play instead.
