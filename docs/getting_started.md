# Quickstart {#getting_started}

[TOC]

This guide takes you from zero to a running %Mercury project with your first
C++20 component script.

@image html mercury_demo_rc1.gif "Mercury Engine demo"

## 1\. Install or Build %Mercury {#gs_install}

**Option A — Install the CLI and prebuilt binaries (recommended):**
Install the `mercury` CLI on macOS (Apple Silicon) or Linux (`x86_64`):

```sh
curl -fsSL https://mercury.smadhur.dev/install.sh | bash
```

Or download prebuilt CLI, Editor, and SDK archives directly from
[Latest Releases](https://git.smadhur.dev/mercury/mercury/-/releases/permalink/latest).
Then install system build dependencies (CMake, Ninja, Vulkan/MoltenVK, DXC)
with:

```sh
mercury setup
mercury doctor
```

**Option B — Build from source:**
Requires macOS 26+ (Apple Silicon) or Linux (X11/Wayland) with a Vulkan 1.3 GPU:

```sh
mercury setup
cmake --preset release
cmake --build --preset release
cmake --build --preset check            # build and run unit + example tests
```

Run an included example immediately:

```sh
./build/release/bin/pong
```

## 2\. Create a Project {#gs_project}

Launch the editor and click **New Project** (choose **2D** or **3D**):

```sh
mercury editor
```

A project is a plain folder rooted at a `.mproj` file. All internal references
use `res://` paths relative to that folder:

```text
my_game/
  my_game.mproj          project settings (name, main map, [build] target)
  maps/main.mmap         scene nodes and components (TOML format 2)
  src/                   C++ gameplay behaviours and systems
  system/                optional C++ editor extension modules
  assets/                materials, physics materials, data assets (.masset)
  ui/                    optional UI Toolkit documents (.uxml, .uss)
  CMakeLists.txt         generated once; owned by your project
  CMakePresets.json      generated once; owned by your project
  .mercury/              generated build & schema cache (do not commit)
```

Do not commit `.mercury/`, `.clangd`, `compile_commands.json`, or `Builds/` —
new projects include a `.gitignore` covering them.

## 3\. Write Your First C++ Script {#gs_script}

In the Project Browser, click **+ Create &gt; Script...**, pick **C++ Behaviour**,
and name it `Spinner` (or create `src/spinner.h` and `src/spinner.cc` manually):

```cpp
// src/spinner.h
#pragma once
#include <scripting/behaviour.h>

class Spinner : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("speed", speed).Tooltip("Degrees per second");
  }

  void OnStart() override {
    PDebug::info("Spinner started on {}", GetGameObject().GetName());
  }

  void OnFrame(double dt) override {
    auto& tf = GetTransform();
    tf.SetRotate(tf.GetRotate() +
                 glm::vec3(0.0f, speed * static_cast<float>(dt), 0.0f));
  }

  float speed = 90.0f;
};
```

```cpp
// src/spinner.cc
#include "spinner.h"

MERCURY_SCRIPT(Spinner);
```

- `MERCURY_SCRIPT(Spinner)` registers the class as a component type.
- `Reflect(...)` exposes `speed` in the Inspector and persists it in `.mmap`.
- `OnFrame(double dt)` runs once per rendered frame; use `OnTick(double dt)`
  for fixed-step physics and simulation.
- Avoid calling engine APIs from constructors — use `Awake()` or `OnStart()`.

## 4\. Attach, Build &amp; Play {#gs_play}

1. Press `F7` (**Project &gt; Build Project**) to compile your target and
   refresh the component schema.
2. Select the **Cube** node in the **Hierarchy**.
3. In the **Inspector**, click **+ Add Component** and choose **Spinner**.
4. Adjust **speed**, then press `F5` (**Project &gt; Play / Stop**) to run
   your game.

## 5\. Run Standalone &amp; Useful Flags {#gs_standalone}

Run your built game executable (or `mercury_player` for data-only projects)
directly from the terminal:

```sh
./build/release/bin/my_game my_game/my_game.mproj
./build/release/bin/my_game my_game/my_game.mproj --map res://maps/level2.mmap
```

| Flag | Purpose |
|---|---|
| `--map res://...` | Override the project's main map on startup. |
| `--validate [--json]` | Validate project files and exit non-zero on errors. |
| `--headless --frames N` | Render offscreen for `N` frames and exit (great for CI). |
| `--dump-schema <file>` | Write reflected component schemas (used by the Editor). |
| `--metal-hud` | Enable Metal's FPS/GPU HUD on macOS. |

## Examples to Study {#gs_examples}

Complete working projects live in `examples/`:

- `examples/pong` — minimal 2D arcade game.
- `examples/roll_a_ball` — 3D physics, generated Input Actions, and HUD.
- `examples/monkey_ball` — 3D stage with hazards, collectibles, HUD, and pause menu.
- `examples/breakout` &amp; `examples/space_invaders` — 2D collisions and spawning.
- `examples/cpp_hello` — C++ `Behaviour`, `System`, `EventBus`, `AppHook`, `RenderHooks`, and an Editor Extension panel in `system/`.

---

Next: @ref scripting_guide
