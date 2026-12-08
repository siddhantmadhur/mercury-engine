# CLI Guide {#cli_guide}

[TOC]

`mercury` is a command-line tool for working with %Mercury. You can use it to:

 - **Set up** your machine with everything needed to build games.
 - **Open** projects in the editor.
 - **Control** a running editor from the terminal: edit scenes, build, playtest,
   and take screenshots. Scripts, CI jobs, and AI agents can do the same.
 - **Package** your game for macOS, Linux, or the web.

## Install {#cli_install}

Download `mercury` from
[Latest Releases](https://git.smadhur.dev/mercury/mercury/-/releases/permalink/latest)
and put it on your `PATH`. Then run:

```sh
mercury setup      # install compilers, CMake, Vulkan, and other build tools
mercury doctor     # check that everything is ready
```

Keep it up to date with `mercury update`.

## Open a project {#cli_editor_launch}

```sh
mercury editor                          # open the project launcher
mercury editor path/to/game.mproj       # open a specific project
```

## Control the editor {#cli_editor_commands}

While the editor is open, `mercury editor <command>` talks to it. Run it from
your project folder and it finds the right editor automatically.

```sh
mercury editor state                    # what's open: project, map, selection
mercury editor build                    # compile your C++ scripts
mercury editor play start               # start playtesting
mercury editor capture -o shot.png      # save a screenshot of the viewport
mercury editor console -f               # follow the editor's log
```

What you can control:

| Area | Commands |
|---|---|
| Scenes and maps | `scene`, `map`, `prefab` |
| Assets, UI, and input | `assets`, `ui`, `input`, `animator` |
| Scripts and builds | `script`, `build`, `validate` |
| Playtesting | `play` (start, stop, send input, run tests, record) |
| Debugging | `capture`, `console`, `profile`, `crashes` |

Add `--help` to any command to see its options, and `--json` for output that
scripts can read. If several editors are open, choose one with
`--project <name>`.

Using an AI coding agent? See @ref landing_ai "Use Mercury with your AI tools".

## Package a game {#cli_package}

```sh
mercury editor package --target macos --zip    # .app bundle
mercury editor package --target linux --zip    # Linux build
mercury editor package --target web            # WebAssembly build
```

## Manage SDKs {#cli_sdk}

C++ projects build against a %Mercury SDK. The macOS editor app includes one;
register it with `mercury sdk link-editor`. To manage SDKs by hand:

```sh
mercury sdk list                 # show installed SDKs
mercury sdk install              # install from a release, archive, or local build
mercury sdk use <version>        # switch the active SDK
```

---

Next: @ref editor_guide
