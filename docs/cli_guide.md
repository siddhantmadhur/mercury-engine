# CLI Guide {#cli_guide}

[TOC]

`mercury` is a command-line tool for working with %Mercury. You can use it to:

 - **Set up** your machine with everything needed to build games.
 - **Check versions and install SDKs** directly from GitLab releases (including
   browsing every published version via the GitLab RSS feed).
 - **Open** projects in the editor.
 - **Control** a running editor from the terminal: edit scenes, build, playtest,
   and take screenshots. Scripts, CI jobs, and AI agents can do the same.
 - **Package** your game for macOS, Linux, or the web.

## Install {#cli_install}

Install `mercury` on macOS (Apple Silicon) or Linux (`x86_64`) with `curl`:

```sh
curl -fsSL https://smadhur.dev/mercury/install.sh | bash
```

The installer downloads the latest release from GitLab, verifies its SHA-256
checksum against `SHA256SUMS`, and places `mercury` in `/usr/local/bin`
(using `sudo` only if required). You can also pin a version or pick another
install directory:

```sh
curl -fsSL https://smadhur.dev/mercury/install.sh | bash -s -- 1.0-rc.3
curl -fsSL https://smadhur.dev/mercury/install.sh | INSTALL_DIR="$HOME/.local/bin" bash
```

Or download a prebuilt binary directly from
[Latest Releases](https://git.smadhur.dev/mercury/mercury/-/releases/permalink/latest)
and put it on your `PATH`. Then run:

```sh
mercury setup      # install compilers, CMake, Vulkan, and other build tools
mercury doctor     # check that everything is ready
```

Check all published versions from GitLab's RSS feed and keep everything up to
date:

```sh
mercury versions               # list all published versions via GitLab RSS
mercury update                 # interactively choose component and version to update
mercury update --check         # check for updates non-interactively
```

### Installing from a local dev branch {#cli_update_local}

When developing on an untagged branch (such as `release/1.0.1` or a feature
branch), you can build, package (full `Mercury.app` bundle on macOS or staged
directory on Linux), and install locally without tagging a release:

```sh
mercury update --local                                             # build, package, and install CLI, SDK, and Editor
mercury update --local --component editor                          # package and install only Mercury Editor
mercury update --local --component editor --app-dir ~/Applications/Mercury-Dev.app  # install side-by-side
mercury update --local --skip-build                                # re-package & install from existing build/release binaries
mercury update --local --check                                     # preview resolved dev version and install paths
```

## Interactive mode {#cli_interactive}

When you run a command with many options (such as `mercury editor package`,
`mercury sdk install`, `mercury update`, `mercury setup`, or
`mercury editor capture`) in a terminal without passing flags, `mercury` walks
you through the options one by one.

 - Pass `-i` / `--interactive` to prompt for any flags you did not specify on
   the command line.
 - Pass `--non-interactive` or `--json` in scripts and CI to disable all
   prompts and use flag defaults.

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
| Scenes and maps | `scene`, `map`, `prefab`, `spatial` |
| Assets, UI, and input | `assets`, `ui`, `input`, `animator`, `settings` |
| Scripts and builds | `script`, `build`, `validate`, `api`, `guides` |
| Playtesting | `play` (start, stop, send input, run tests, record, profile) |
| Debugging | `capture`, `console`, `panel`, `profile`, `crashes`, `light-probes` |
| Project inspection | `project` (`structure`, `schema`), `resources` |

Add `--help` to any command to see its options, and `--json` for output that
scripts can read. If several editors are open, choose one with
`--project <name>`.

Using an AI coding agent? See @ref landing_ai "Use Mercury with your AI tools".

## Package a game {#cli_package}

Run `mercury package` (or `mercury editor package`) with no flags in a terminal
to walk through target, metadata, compression, signing, and archive options
interactively, or pass flags directly:

```sh
mercury package                                # interactive packaging wizard
mercury editor package --target macos --zip    # .app bundle
mercury editor package --target linux --zip    # Linux build
mercury editor package --target web            # WebAssembly build
```

## Manage SDKs {#cli_sdk}

C++ projects build against a %Mercury SDK. You can install any version directly
from GitLab releases, link the SDK bundled inside Mercury Editor, or install
from a local build:

```sh
mercury sdk versions              # list all versions from GitLab RSS feed
mercury sdk install               # interactive wizard (pick a version from GitLab RSS)
mercury sdk install 1.0-rc.3      # install a specific version from GitLab
mercury sdk list                  # show installed SDKs
mercury sdk use                   # interactively switch the active SDK (or pass <version>)
mercury sdk link-editor           # link the SDK bundled with Mercury Editor
mercury sdk env                   # print `export MERCURY_SDK=...`
```

---

Next: @ref editor_guide
