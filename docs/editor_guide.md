# Editor Guide {#editor_guide}

[TOC]

The %Mercury Editor is a GPU-accelerated GPUI application for editing maps, materials, UI documents, input
actions, and C++ gameplay. Project files (`.mproj`, `.mmap`, `.masset`, `.mprefab`, `.manim`,
`.uxml`, `.minput`) are plain text so they can be diffed and merged in version control.

@image html editor_workspace.png "Mercury Editor with Hierarchy, 3D Scene Viewport, Inspector, Project Browser, and Console" width=100%

## Launching and Project Launcher {#editor_launch}

Open a project directly or start with no arguments to show the Project Launcher:

```sh
mercury editor examples/monkey_ball/monkey_ball.mproj
mercury editor                                           # open Project Launcher
```

The launcher lists recent projects, accepts dropped `.mproj` files or project directories, and
creates new **2D** or **3D** projects. New projects contain a starter map under `Content/Maps/`,
`Source/`, `Extensions/`, and a `.gitignore` covering generated `.mercury/` build files.

## Workspace Panels {#editor_panels}

| Panel | Role |
|---|---|
| Hierarchy | Node tree for the active map. Use **+ Create** or right-click to add empties, 3D primitives, lights, 2D sprites, and cameras. Drag nodes to reparent. |
| Scene Viewport | 3D viewport with Move, Rotate, and Scale gizmos, Local/Global toggle, 2D/3D camera toggle, and selection framing. |
| Inspector | Edits the selected node's `Transform`, built-in components, and reflected C++ fields (`Reflect`). Use **+ Add Component** to attach built-in or project scripts. |
| Project Browser | Project file tree (`res://`). Double-click maps, `.uxml`, `.minput`, or C++ files to open them; **+ Create** adds scripts, maps, materials, and UI files. |
| Console | Engine, game, and compiler logs with severity and source filters. Clicking a `Source/file.cc:line:col` diagnostic opens that file and line in your external editor. |

Additional dockable panels live under the **Window** menu:

- **UI Builder** — edits `.uxml` layouts and `.uss` style sheets against the engine's UI renderer
  with a live preview toggle.
- **Input Actions** — edits `.minput` action maps, keyboard and gamepad bindings (with **Listen**
  capture), 2D vector composites, and optional C++ `GameInput` header generation.
- **Animator** — edits `.manim` state machines with clips, parameters, 1D/2D blend trees, and
  conditional transitions.
- **Flamegraph Profiler** — displays per-frame CPU timings and hotspots.
- **Version Control** — Git (including Git LFS tracking, file locking, remotes, branches, tags,
  stashes, and binary conflict resolution) and Lore backends, auto-detected per project with lock
  badges in the Project Browser.

## Scene Viewport Controls {#editor_viewport}

| Action | 2D Mode | 3D Mode |
|---|---|---|
| Select / Drag | Left-click / drag | Left-click / drag |
| Move / Rotate / Scale | `W` / `E` / `R` | `W` / `E` / `R` |
| Local / Global space | `X` | `X` |
| Snap while dragging | Hold `Ctrl` | Hold `Ctrl` |
| Frame selection | `F` | `F` |
| Pan | Right or middle drag | Middle drag |
| Zoom | Mouse wheel | Mouse wheel |
| Fly / Look | — | Right-drag + `W`/`A`/`S`/`D`/`Q`/`E` (`Shift` for speed) |
| Orbit | — | `Alt` + left-drag |

## Authoring Scripts and External IDE {#editor_scripts}

Use **Project Browser &gt; + Create &gt; Script...** (or **Add Component &gt; New Script...**) to
create a `.h`/`.cc` pair for a **C++ Behaviour** (`Source/`), **C++ System** (`Source/`), or
**Editor System** (`Extensions/`).

- Configure an external IDE command in **File &gt; Preferences...** using `{project}` and `{file}`
  placeholders, then open the project with **Project &gt; Open in IDE** (`Ctrl+Shift+I`).
- When a project opens, the editor maintains `.clangd` pointing at the active SDK and links
  `compile_commands.json` after CMake configure so clangd resolves engine and project headers.
- **Workspace Trust:** Because CMake builds and `Extensions/` modules execute project code, the
  editor prompts for trust once per project before running native builds or VCS commands. Change
  trust decisions under **Project &gt; Trust Project…**.
- Game code never loads inside the editor process. After compiling, the editor runs the built game
  executable with `--dump-schema` to read reflected component definitions.

## Play, Build, and Package {#editor_play_build}

- **Build Project** (`F7`) configures `.mercury/cmake/CMakeLists.txt` if needed, builds the C++
  target into `.mercury/build/debug`, and refreshes component schemas in the Inspector.
- **Play / Stop** (`F5`) saves the open map, builds if needed, and runs the game in a separate
  process with stdout/stderr routed to the Console. On macOS, toggle **Metal HUD** in the toolbar
  to show Metal's FPS/GPU overlay during Play.
- **Build &amp; Package...** (`Ctrl+B`) or **Build &gt; Package for macOS / Linux / Web
  (WebAssembly)...** compiles a Release build and packs referenced assets into `.mpack` / `.mindex`
  archives:

```text
Builds/MyGame/
  MyGame              game executable (or .app bundle / WebAssembly output)
  engine.mpack        compiled shaders, default UI theme, and fonts
  game.mpack          project maps, assets, UI, textures, and models
  *.mindex            hash indexes mapping res:// paths to archive offsets
```

## Menus and Shortcuts {#editor_shortcuts}

| Menu | Actions |
|---|---|
| File | New/Open/Save Map, Set Main Map, Build Game, Preferences, Close Project |
| Edit | Undo, Redo, Duplicate, Delete |
| GameObject | Empty Node, 3D Objects, Lights, 2D Sprite, Camera |
| Project | Build Project, Play / Stop, Bake Scene GI (.mgi), Open in IDE, Metal Performance HUD on Play, Trust Project…, Migrate Project Structure… |
| Build | Build &amp; Package, Package for macOS / Linux / Web (WebAssembly), Build Project Scripts |
| Window | Hierarchy, Version Control, Inspector, Agent Activity, Project Browser, Console, UI Builder, Input Actions, Animator, Flamegraph Profiler, Camera Preview, Reset Window Layout |
| Help | Check for Updates…, Crash Reports, About Mercury Editor |

| Shortcut | Action |
|---|---|
| `Ctrl+N` / `Ctrl+O` | New map / Open map |
| `Ctrl+S` / `Ctrl+Shift+S` | Save / Save map as |
| `Ctrl+Z` / `Ctrl+Shift+Z` | Undo / Redo |
| `Ctrl+D` / `Del` | Duplicate / Delete node |
| `F5` / `F7` | Play / Stop, Build Project |
| `Ctrl+B` | Build &amp; Package |
| `Ctrl+Shift+I` | Open project in external IDE |

---

Next: @ref getting_started
