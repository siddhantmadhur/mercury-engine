# Editor Guide {#editor_guide}

[TOC]

The %Mercury Editor is a native wxWidgets application for assembling maps,
materials, UI, input bindings, and C++ gameplay. Every project file it edits
(`.mproj`, `.mmap`, `.masset`, `.mprefab`, `.uxml`, `.minput`) is plain text,
so projects diff cleanly in version control.

@image html editor_workspace.png "Mercury Editor editing examples/monkey_ball with Hierarchy, 3D Scene Viewport, Inspector, Project Browser, and Console" width=100%

## Launching &amp; Project Launcher {#editor_launch}

Open a project directly or launch with no arguments to open the Project Launcher:

```sh
mercury editor examples/monkey_ball/monkey_ball.mproj
mercury editor                                           # opens Project Launcher
```

The launcher lists recent projects, lets you open any `.mproj` or folder (or
drag-and-drop it), and provides a **New Project** wizard with **2D** and **3D**
templates. New projects include a starter map, `src/`, `system/`, `assets/`,
CMake files, and a `.gitignore` that excludes generated build folders.

## Workspace Panels {#editor_panels}

| Panel | Role |
|---|---|
| **Hierarchy** | Tree of nodes in the open map. Use **+ Create** or right-click to add empties, 3D primitives, lights, 2D sprites, and cameras. Drag nodes to re-parent. |
| **Scene Viewport** | Live Filament view of the map with Move/Rotate/Scale gizmos, Local/Global toggle, 2D/3D camera toggle, and selection framing. |
| **Inspector** | Edits the selected node's `Transform`, built-in components, and reflected C++ script fields (`Reflect`). Use **+ Add Component** to attach built-ins or project scripts. |
| **Project Browser** | File tree for the project (`res://`). Double-click maps, `.uxml`, `.minput`, or C++ sources to open them; **+ Create** scaffolds scripts, maps, materials, and UI files. |
| **Console** | Engine, game, and compiler output with severity/source filters. Click any `src/file.cc:line:col` diagnostic to jump straight to that file in your external editor. |

Additional dockable panels are available under the **Window** menu:

- **UI Builder** — visual editor for `.uxml` documents and `.uss` style sheets, rendered live by the engine's UI renderer with a preview toggle.
- **Input Actions** — edits `.minput` action maps, bindings (with **Listen** key/gamepad capture), 2D vector composites, and optional typed C++ `GameInput` header generation.
- **Flamegraph Profiler** — live frame-time breakdown and hotspots.
- **Version Control** — unified VCS panel with pluggable **Git** (including Git LFS tracking & file locking, remote management, branching, tags, stashes, and binary conflict resolution) and **Lore** backends, auto-detected per project with live lock badges in the Project Browser.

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

## Authoring Scripts &amp; External IDE {#editor_scripts}

Use **Project Browser &gt; + Create &gt; Script...** (or **Add Component &gt;
New Script...**) to scaffold a matched `.h`/`.cc` pair for a **C++ Behaviour**
(`src/`), **C++ System** (`src/`), or **Editor System** (`system/`).

- Configure your IDE or editor command in **File &gt; Preferences...** using
  `{project}` and `{file}` placeholders, then open the project anytime with
  **Project &gt; Open in IDE** (`Ctrl+Shift+I`).
- On every project open, the editor writes `.clangd` pointing at the SDK and
  links `compile_commands.json` after configure so C++ code completion works
  out of the box.
- **Workspace Trust:** Because building CMake targets and loading `system/`
  modules executes project code, the editor asks for trust once per project
  before the first native build. Manage decisions via **Project &gt; Trust
  Editor Systems...**.
- The editor never runs game code in-process: after building, it invokes the
  game binary with `--dump-schema` to populate Inspector fields safely.

## Play, Build &amp; Package {#editor_play_build}

- **Build Project** (`F7`) compiles the project's C++ target in
  `.mercury/build/debug` and refreshes script schemas in the Inspector.
- **Play / Stop** (`F5`) saves the map, builds if needed, and runs the game in
  a separate process with logs routed to the Console. On macOS, toggle
  **Metal HUD** in the toolbar to display Metal's FPS/GPU overlay during Play.
- **Build &amp; Package...** (`Ctrl+B`) or **Build &gt; Package for macOS /
  Linux / Web (WebAssembly)...** compiles a Release build and packs assets into
  compressed `.mpack` / `.mindex` archives:

```text
Builds/MyGame/
  MyGame              game executable (or .app bundle / WebAssembly output)
  engine.mpack        compiled Filament materials, default UI theme, and fonts
  game.mpack          project maps, assets, UI, textures, and models
  *.mindex            hash indexes mapping res:// paths to archive offsets
```

## Menus &amp; Shortcuts {#editor_shortcuts}

| Menu | Highlights |
|---|---|
| **File** | New/Open/Save Map, Set Main Map, Build Game, Preferences, Close Project |
| **Edit** | Undo, Redo, Duplicate, Delete |
| **GameObject** | Empty Node, 3D Objects, Lights, 2D Sprite, Camera |
| **Project** | Build Project, Play / Stop, Open in IDE, Reload Systems, Trust Editor Systems |
| **Build** | Build &amp; Package, Package for macOS / Linux / Web (WebAssembly) |
| **Window** | Toggle panels, Pop out UI Builder / Input Actions, Dock All, Reset Layout |
| **Help** | Crash Reports, About Mercury Editor |

| Shortcut | Action |
|---|---|
| `Ctrl+N` / `Ctrl+O` | New map / Open map |
| `Ctrl+S` / `Ctrl+Shift+S` | Save / Save map as |
| `Ctrl+Z` / `Ctrl+Shift+Z` | Undo / Redo |
| `Ctrl+D` / `Del` | Duplicate / Delete node |
| `F5` / `F7` | Play / Stop &nbsp;&middot;&nbsp; Build Project |
| `Ctrl+B` | Build &amp; Package |
| `Ctrl+Shift+I` | Open project in external IDE |

---

Next: @ref getting_started
