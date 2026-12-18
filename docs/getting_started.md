# Quickstart {#getting_started}

[TOC]

Install %Mercury, create a project, write a C++20 `Behaviour` component, and run it.

## 1\. Install %Mercury {#gs_install}

You do not need the engine source repository or a local engine build to create and run games.

### Prebuilt binaries (recommended)

Install the `mercury` CLI on macOS (Apple Silicon) or Fedora Linux (`x86_64`):

```sh
curl -fsSL https://reocelot.com/mercury/install.sh | bash
```

Then install the prebuilt Editor and SDK with `mercury update`:

```sh
mercury update                                  # interactive: pick Editor, SDK, or all
mercury update --component all --non-interactive
```

You can also download CLI, Editor, and SDK archives directly from
[Latest Releases](https://github.com/siddhantmadhur/mercury-engine/releases/latest).
Run `mercury doctor` to check that CMake and Ninja are available for compiling C++
game scripts.

### Build from source (optional)

Only needed if you are modifying the engine itself. Requires macOS 26+ (Apple Silicon) or Fedora Linux
(X11/Wayland) with a Vulkan 1.3 GPU:

```sh
mercury setup
cmake --preset release
cmake --build --preset release
cmake --build --preset check            # build and run unit + example tests
```

Run an included example from a source build:

```sh
./build/release/bin/pong
```

## 2\. Create a Project {#gs_project}

Start the editor and click **New Project** (2D or 3D):

```sh
mercury editor
```

A project is a directory rooted at a `.mproj` file. Internal asset references use `res://` paths
relative to that directory:

```text
my_game/
  my_game.mproj          project settings (name, main map, [build] target)
  Content/
    Maps/main.mmap       scene nodes and components (TOML format 2)
    Materials/           materials, physics materials, data assets (.masset)
    Interface/           optional UI Toolkit documents (.uxml, .uss)
  Source/                C++ gameplay behaviours and systems
  Extensions/            optional C++ editor extension modules
  .mercury/              generated CMake, build output, and schema cache
```

New projects include a `.gitignore` covering `.mercury/`, `.clangd`, `compile_commands.json`, and
`Builds/`. Do not commit those generated files.

## 3\. Write a C++ Script {#gs_script}

In the Project Browser, click **+ Create &gt; Script...**, select **C++ Behaviour**, and name it
`Spinner` (or create `Source/spinner.h` and `Source/spinner.cc` by hand):

```cpp
// Source/spinner.h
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
// Source/spinner.cc
#include "spinner.h"

MERCURY_SCRIPT(Spinner);
```

- `MERCURY_SCRIPT(Spinner)` registers the class as a component type.
- `Reflect(...)` exposes `speed` in the Inspector and saves non-default values to `.mmap`.
- `OnFrame(double dt)` runs once per rendered frame; use `OnTick(double dt)` for fixed-step physics
  and simulation updates.
- Do not call engine APIs from constructors; use `Awake()` or `OnStart()`.

## 4\. Attach, Build, and Play {#gs_play}

1. Press `F7` (**Project &gt; Build Project**) to compile the project target and update
   `.mercury/scripts.mschema`.
2. Select the **Cube** node in the **Hierarchy**.
3. In the **Inspector**, click **+ Add Component** and choose **Spinner**.
4. Set **speed**, then press `F5` (**Project &gt; Play / Stop**) to launch the game in a separate
   process.

## 5\. Run Standalone and CLI Flags {#gs_standalone}

Build from the terminal with `mercury build`, then run the compiled binary directly (or use
`mercury_player` for data-only projects without a `[build] target`):

```sh
mercury build ./my_game
./my_game/.mercury/build/debug/bin/my_game my_game/my_game.mproj
./my_game/.mercury/build/debug/bin/my_game my_game/my_game.mproj --map res://Content/Maps/level2.mmap
```

| Flag | Behavior |
|---|---|
| `--map res://...` | Override the project's main map on startup. |
| `--validate [--json]` | Validate project files and exit non-zero on errors. |
| `--headless --frames N` | Render `N` frames offscreen and exit. |
| `--dump-schema <file>` | Write reflected component schemas (used by the Editor). |
| `--metal-hud` | Show Metal's FPS/GPU overlay on macOS. |
| `--user-dir <dir>` | Override the user storage directory (`user://`). |
| `--no-crash-reporting` | Disable crash reporting for this run. |

## Examples {#gs_examples}

Working projects in `examples/`:

- `examples/pong` — 2D arcade game.
- `examples/roll_a_ball` — 3D physics, generated Input Actions, and HUD.
- `examples/monkey_ball` — 3D stage with hazards, collectibles, HUD, and pause menu.
- `examples/breakout` and `examples/space_invaders` — 2D collisions and entity spawning.
- `examples/cpp_hello` — C++ `Behaviour`, `System`, `EventBus`, `AppHook`, `RenderHooks`, and an
  editor extension panel in `Extensions/`.

---

Next: @ref scripting_guide
