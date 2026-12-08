# Mercury Engine {#mainpage}

@htmlonly
<div class="m-hero">
  <h1 class="m-hero-title">Mercury</h1>
  <p class="m-hero-tagline">
    An open-source C++20 game engine, editor, and CLI for performant simulation games.
  </p>
  <div class="m-hero-actions">
    <a class="m-btn m-btn-primary" href="https://git.smadhur.dev/mercury/mercury/-/releases/permalink/latest">Download</a>
    <a class="m-btn" href="getting_started.html">Quickstart</a>
    <a class="m-btn" href="https://git.smadhur.dev/mercury/mercury">Source</a>
  </div>
  <img class="m-hero-shot" src="cornell_mirror.png" alt="Cornell Box rendered in Mercury"/>
</div>
@endhtmlonly

## What is Mercury? {#landing_about}

%Mercury gives you everything needed to build a simulation game in modern C++,
with an editor you can drive by hand, from scripts, or from an AI agent.

@htmlonly
<div class="m-grid">
  <div class="m-card">
    <h3>Rendering</h3>
    <p>Filament PBR on Vulkan 1.3 (MoltenVK on macOS): soft shadows, light probes, and post-processing.</p>
  </div>
  <div class="m-card">
    <h3>Physics &amp; UI</h3>
    <p>Jolt physics and a Flexbox UI Toolkit with <code>.uxml</code> layouts and a visual UI Builder.</p>
  </div>
  <div class="m-card">
    <h3>C++ gameplay</h3>
    <p>Write <code>Behaviour</code>s and <code>System</code>s against the SDK; scene, map, and asset files are plain TOML.</p>
  </div>
</div>
@endhtmlonly

## The mercury CLI {#landing_cli}

`mercury` is a single binary that sets up your machine, manages SDKs, launches
the editor, and controls any running editor over a local, authenticated gRPC
connection. Everything you can do in the editor (editing scenes, building
scripts, playtesting, capturing screenshots, packaging) can be scripted:

```sh
curl -fsSL https://mercury.smadhur.dev/install.sh | bash  # install the CLI
mercury setup                                   # install the build toolchain
mercury editor examples/pong/pong.mproj -d      # open a project in the editor
mercury editor scene find --name 'Ball*'       # inspect the open scene
mercury editor build                            # compile C++ scripts
mercury editor play inspect --frames 60         # run a headless playtest
mercury editor package --target macos --zip     # ship it
```

Add `--json` to any command for machine-readable output. See the @ref cli_guide
for the full command reference.

## Use Mercury with your AI tools {#landing_ai}

Because the editor is controllable from the CLI, coding agents such as Claude
Code, Gemini CLI, Codex, or Cursor can work on a %Mercury project by running
`mercury` commands, just like you would. All the editor needs to provide is
the context: open your project, then generate the agent guides in the project
folder:

```sh
cd path/to/my_game
mercury editor guides --write .                 # writes AGENTS.md, CLAUDE.md, GEMINI.md, cpp.md
```

The guides are generated from the **live project**: they include the editor's
endpoint, whether edits are allowed, the full list of available tools, and a
summary of your maps, scripts, and assets. Regenerate them after major changes.
Fetch just one with `mercury editor guides CLAUDE.md`.

Agents can also look up context on demand:

```sh
mercury editor api search Behaviour             # search the SDK's C++ headers
mercury editor resources read mercury://project/structure
mercury editor tools                            # list every editor tool and its schema
```

@note Agents can only change the project when the editor's Access Mode allows
it. Switch between Read-Only and Allow Scene Edits in
**File > Preferences > CLI / gRPC**.

## Documentation {#landing_docs}

 - @ref getting_started — from download or source build to your first C++ `Behaviour`
 - @ref cli_guide — setup, SDKs, editor automation, and packaging
 - @ref editor_guide — a tour of the editor workspace, UI Builder, Input Actions, and Play
 - @ref scripting_guide — behaviours, systems, EventBus, UI Toolkit, editor extensions, and file formats
 - <a href="namespaces.html">Namespaces</a>, <a href="annotated.html">Classes</a>, and
   <a href="files.html">Files</a>: the full C++ reference. Good starting points are
   @ref Mercury::Behaviour, @ref Mercury::System, @ref Mercury::MapScene, and
   @ref Mercury::Application.

## Showcase {#landing_showcase}

@htmlonly
<div class="m-gallery">
  <figure>
    <img src="cornell_water.png" alt="Cornell Box Water"/>
    <figcaption><strong>Cornell Box (Water)</strong>: transmissive spheres, reflections, and light probes</figcaption>
  </figure>
  <figure>
    <img src="cornell_mirror.png" alt="Cornell Box Mirror"/>
    <figcaption><strong>Cornell Box (Mirror)</strong>: area lighting, soft shadows, and color bounce</figcaption>
  </figure>
  <figure>
    <img src="breakfast_room.png" alt="Breakfast Room"/>
    <figcaption><strong>Breakfast Room</strong>: slatted shadows, point lights, and interior bounce</figcaption>
  </figure>
  <figure>
    <img src="sponza.png" alt="Crytek Sponza"/>
    <figcaption><strong>Crytek Sponza</strong>: directional sunlight, shadows, and UI overlay</figcaption>
  </figure>
</div>
@endhtmlonly

## Platforms &amp; Source {#landing_platforms}

| Platform | Renderer | Status |
|---|---|---|
| macOS (Apple Silicon, 26+) | Vulkan (MoltenVK) | Supported (CLI, Editor, SDK, `.app` bundles) |
| Linux (X11 / Wayland) | Vulkan 1.3 | Supported (CLI, Editor, SDK, tarballs) |
| Web (export target) | WebGL / Emscripten | Supported via `mercury editor package --target web` |

The main repository is at [git.smadhur.dev/mercury/mercury](https://git.smadhur.dev/mercury/mercury)
([GitHub mirror](https://github.com/siddhantmadhur/mercury-engine)) under the **MPL-2.0** license.
