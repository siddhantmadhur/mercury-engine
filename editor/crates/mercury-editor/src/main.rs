// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

mod assets;
pub mod backend;
mod ffi;
mod panels;
mod platform;
mod store;
mod theme;
mod windows;

/// Reverse-DNS desktop/Wayland app ID and X11 WM_CLASS matching
/// `dev.smadhur.mercury.desktop`.
pub const APP_ID: &str = "dev.smadhur.mercury";

/// Request client-side decorations so Linux uses a single unified custom title
/// bar (Discord / Figma / Zed style). GPUI treats `window_decorations` as a
/// no-op on macOS and Windows, avoiding any OS `cfg!` branching.
pub const fn platform_window_decorations() -> Option<gpui::WindowDecorations> {
    Some(gpui::WindowDecorations::Client)
}

use crate::ffi::MercuryEngine;
use crate::store::{DockPanelId, EditorStore, sync_window_menu_checkmarks};
use crate::windows::animator_window::toggle_animator;
use crate::windows::camera_preview_window::toggle_camera_preview;
use crate::windows::dialogs_window::{
    open_about_window, open_build_window, open_crash_reports_window, open_migration_window,
    open_preferences_window, open_privacy_consent_window, open_project_trust_window,
    open_updates_window,
};
use crate::windows::editor_window::{
    close_project_to_launcher, close_project_to_launcher_tab, open_editor_window,
};
use crate::windows::input_actions_window::toggle_input_actions;
use crate::windows::launcher::{LauncherTab, open_launcher_window, open_launcher_window_on};
use crate::windows::profiler_window::toggle_profiler;
use crate::windows::ui_builder_window::toggle_ui_builder;
use gpui::{
    App, AppContext, Application, Entity, KeyBinding, Menu, MenuItem, PathPromptOptions,
    SystemMenuType, actions,
};

actions!(
    mercury_editor,
    [
        AboutApp,
        OpenPreferences,
        Quit,
        NewProject,
        OpenProject,
        NewMap,
        OpenMap,
        SaveMap,
        SaveMapAs,
        SetMainMap,
        BuildGame,
        PackageMacOS,
        PackageLinux,
        PackageWeb,
        CloseProject,
        Undo,
        Redo,
        DuplicateSelected,
        DeleteSelected,
        CreateEmpty,
        CreateCube,
        CreateSphere,
        CreateCapsule,
        CreateCylinder,
        CreatePlane,
        CreateQuad,
        CreateSprite,
        CreateDirLight,
        CreatePointLight,
        CreateAreaLight,
        CreateLightProbe,
        CreateCamera,
        TogglePlay,
        BakeSceneGi,
        ToggleMetalHud,
        OpenProjectTrust,
        OpenMigration,
        BuildScripts,
        OpenInIde,
        ToggleHierarchyPanel,
        ToggleVcsPanel,
        ToggleInspectorPanel,
        ToggleActivityPanel,
        ToggleProjectPanel,
        ToggleConsolePanel,
        ToggleUiBuilderWindow,
        ToggleInputActionsWindow,
        ToggleAnimatorWindow,
        ToggleProfilerWindow,
        ToggleCameraPreviewWindow,
        ResetWindowLayout,
        OpenUpdates,
        OpenCrashReports,
        OpenCommandPalette,
        FrameSelected,
    ]
);

/// Minimal macOS menu bar while on the Project Launcher / Open Project page
/// (no open scene or editor panels to interact with).
pub fn install_launcher_menus(cx: &mut App) {
    cx.set_menus(vec![
        Menu {
            name: "Mercury Editor".into(),
            items: vec![
                MenuItem::action("About Mercury Editor", AboutApp),
                MenuItem::separator(),
                MenuItem::action("Preferences…", OpenPreferences),
                MenuItem::separator(),
                MenuItem::os_submenu("Services", SystemMenuType::Services),
                MenuItem::separator(),
                MenuItem::action("Quit Mercury Editor", Quit),
            ],
        },
        Menu {
            name: "File".into(),
            items: vec![
                MenuItem::action("Command Palette…", OpenCommandPalette),
                MenuItem::separator(),
                MenuItem::action("New Project…", NewProject),
                MenuItem::action("Open Project…", OpenProject),
            ],
        },
        Menu {
            name: "Help".into(),
            items: vec![
                MenuItem::action("Check for Updates…", OpenUpdates),
                MenuItem::action("Crash Reports…", OpenCrashReports),
                MenuItem::separator(),
                MenuItem::action("About Mercury Editor", AboutApp),
            ],
        },
    ]);
}

/// Full native macOS menu bar while editing a project, with OBS-style
/// toggleable checkmarks in `Window` and no system-injected window clutter.
pub fn install_editor_menus(store: &Entity<EditorStore>, cx: &mut App) {
    cx.set_menus(vec![
        Menu {
            name: "Mercury Editor".into(),
            items: vec![
                MenuItem::action("About Mercury Editor", AboutApp),
                MenuItem::separator(),
                MenuItem::action("Preferences…", OpenPreferences),
                MenuItem::separator(),
                MenuItem::os_submenu("Services", SystemMenuType::Services),
                MenuItem::separator(),
                MenuItem::action("Quit Mercury Editor", Quit),
            ],
        },
        Menu {
            name: "File".into(),
            items: vec![
                MenuItem::action("Command Palette…", OpenCommandPalette),
                MenuItem::separator(),
                MenuItem::action("New Project…", NewProject),
                MenuItem::action("Open Project…", OpenProject),
                MenuItem::separator(),
                MenuItem::action("New Map", NewMap),
                MenuItem::action("Open Map…", OpenMap),
                MenuItem::action("Save", SaveMap),
                MenuItem::action("Save Map As…", SaveMapAs),
                MenuItem::action("Set Current Map as Main Map", SetMainMap),
                MenuItem::separator(),
                MenuItem::action("Build Game…", BuildGame),
                MenuItem::action("Preferences…", OpenPreferences),
                MenuItem::separator(),
                MenuItem::action("Close Project", CloseProject),
            ],
        },
        Menu {
            name: "Edit".into(),
            items: vec![
                MenuItem::action("Undo", Undo),
                MenuItem::action("Redo", Redo),
                MenuItem::separator(),
                MenuItem::action("Duplicate", DuplicateSelected),
                MenuItem::action("Delete", DeleteSelected),
            ],
        },
        Menu {
            name: "GameObject".into(),
            items: vec![
                MenuItem::action("Create Empty", CreateEmpty),
                MenuItem::separator(),
                MenuItem::submenu(Menu {
                    name: "3D Object".into(),
                    items: vec![
                        MenuItem::action("Cube", CreateCube),
                        MenuItem::action("Sphere", CreateSphere),
                        MenuItem::action("Capsule", CreateCapsule),
                        MenuItem::action("Cylinder", CreateCylinder),
                        MenuItem::action("Plane", CreatePlane),
                        MenuItem::action("Quad", CreateQuad),
                    ],
                }),
                MenuItem::action("Sprite (2D)", CreateSprite),
                MenuItem::submenu(Menu {
                    name: "Light".into(),
                    items: vec![
                        MenuItem::action("Directional Light", CreateDirLight),
                        MenuItem::action("Point Light", CreatePointLight),
                        MenuItem::action("Area Light", CreateAreaLight),
                        MenuItem::action("Light Probe Volume", CreateLightProbe),
                    ],
                }),
                MenuItem::action("Camera", CreateCamera),
            ],
        },
        Menu {
            name: "Project".into(),
            items: vec![
                MenuItem::action("Build Project", BuildScripts),
                MenuItem::action("Play / Stop", TogglePlay),
                MenuItem::action("Bake Scene GI (.mgi)", BakeSceneGi),
                MenuItem::action("Open in IDE", OpenInIde),
                MenuItem::action("Metal Performance HUD on Play", ToggleMetalHud),
                MenuItem::separator(),
                MenuItem::action("Trust Project…", OpenProjectTrust),
                MenuItem::action("Migrate Project Structure…", OpenMigration),
            ],
        },
        Menu {
            name: "Build".into(),
            items: vec![
                MenuItem::action("Build & Package…", BuildGame),
                MenuItem::separator(),
                MenuItem::action("Package for macOS…", PackageMacOS),
                MenuItem::action("Package for Linux…", PackageLinux),
                MenuItem::action("Package for Web (WebAssembly)…", PackageWeb),
                MenuItem::separator(),
                MenuItem::action("Build Project Scripts", BuildScripts),
            ],
        },
        Menu {
            name: "Window".into(),
            items: vec![
                MenuItem::action("Hierarchy", ToggleHierarchyPanel),
                MenuItem::action("Version Control", ToggleVcsPanel),
                MenuItem::action("Inspector", ToggleInspectorPanel),
                MenuItem::action("Agent Activity", ToggleActivityPanel),
                MenuItem::action("Project Browser", ToggleProjectPanel),
                MenuItem::action("Console", ToggleConsolePanel),
                MenuItem::separator(),
                MenuItem::action("UI Builder", ToggleUiBuilderWindow),
                MenuItem::action("Input Actions", ToggleInputActionsWindow),
                MenuItem::action("Animator", ToggleAnimatorWindow),
                MenuItem::action("Flamegraph Profiler", ToggleProfilerWindow),
                MenuItem::action("Camera Preview", ToggleCameraPreviewWindow),
                MenuItem::separator(),
                MenuItem::action("Reset Window Layout", ResetWindowLayout),
            ],
        },
        Menu {
            name: "Help".into(),
            items: vec![
                MenuItem::action("Check for Updates…", OpenUpdates),
                MenuItem::action("Crash Reports…", OpenCrashReports),
                MenuItem::separator(),
                MenuItem::action("About Mercury Editor", AboutApp),
            ],
        },
    ]);
    sync_window_menu_checkmarks(store, cx);
}

fn parse_cli_args() -> (Option<String>, Option<String>) {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut project = None;
    let mut map = None;
    let mut i = 0;
    while i < args.len() {
        if args[i] == "--map" && i + 1 < args.len() {
            map = Some(args[i + 1].clone());
            i += 2;
        } else if !args[i].starts_with("--") && project.is_none() {
            project = Some(args[i].clone());
            i += 1;
        } else {
            i += 1;
        }
    }
    (project, map)
}

fn main() {
    let (initial_project, initial_map) = parse_cli_args();

    Application::new()
        .with_assets(assets::Assets)
        .run(move |cx| {
            let _ = cx.text_system().add_fonts(assets::bundled_fonts());
            gpui_component::init(cx);
            theme::apply_editor_theme(cx);

            let Some(engine) =
                MercuryEngine::new(initial_project.as_deref(), initial_map.as_deref())
            else {
                eprintln!("Failed to initialize Mercury Editor backend.");
                cx.quit();
                return;
            };
            let store = cx.new(|cx| EditorStore::from_engine(engine, cx));

            // Global shortcuts matching the Mercury Editor menu bar
            // (`secondary` maps to Cmd on macOS and Ctrl on Linux/Windows).
            cx.bind_keys([
                KeyBinding::new("secondary-q", Quit, None),
                KeyBinding::new("secondary-,", OpenPreferences, None),
                KeyBinding::new("secondary-shift-n", NewProject, None),
                KeyBinding::new("secondary-shift-o", OpenProject, None),
                KeyBinding::new("secondary-n", NewMap, None),
                KeyBinding::new("secondary-o", OpenMap, None),
                KeyBinding::new("secondary-s", SaveMap, None),
                KeyBinding::new("secondary-shift-s", SaveMapAs, None),
                KeyBinding::new("secondary-z", Undo, None),
                KeyBinding::new("secondary-shift-z", Redo, None),
                KeyBinding::new("secondary-y", Redo, None),
                KeyBinding::new("secondary-d", DuplicateSelected, None),
                KeyBinding::new("secondary-p", TogglePlay, None),
                KeyBinding::new("f5", TogglePlay, None),
                KeyBinding::new("f7", BuildScripts, None),
                KeyBinding::new("secondary-b", BuildGame, None),
                KeyBinding::new("secondary-shift-i", OpenInIde, None),
                KeyBinding::new("secondary-shift-c", ToggleCameraPreviewWindow, None),
                KeyBinding::new("secondary-k", OpenCommandPalette, None),
                KeyBinding::new("secondary-shift-p", OpenCommandPalette, None),
                KeyBinding::new("secondary-f", FrameSelected, None),
            ]);

            macro_rules! on_store {
                ($action:ty, |$s:ident, $cx:ident| $body:expr) => {{
                    let st = store.clone();
                    cx.on_action(move |_: &$action, $cx| {
                        st.update($cx, |$s, $cx| $body);
                    });
                }};
            }

            // App / Help / Dialogs
            {
                let st = store.clone();
                cx.on_action(move |_: &AboutApp, cx| open_about_window(st.clone(), cx));
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenPreferences, cx| {
                    open_preferences_window(st.clone(), cx)
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenUpdates, cx| open_updates_window(st.clone(), cx));
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenCrashReports, cx| {
                    open_crash_reports_window(st.clone(), cx)
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenCommandPalette, cx| {
                    st.update(cx, |s, cx| s.request_toggle_palette(cx));
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenProjectTrust, cx| {
                    if st.read(cx).state.has_project {
                        open_project_trust_window(st.clone(), cx);
                    }
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenMigration, cx| {
                    if st.read(cx).state.has_project {
                        open_migration_window(st.clone(), cx);
                    }
                });
            }
            cx.on_action(|_: &Quit, cx| cx.quit());

            // File
            {
                let st = store.clone();
                cx.on_action(move |_: &NewProject, cx| {
                    if st.read(cx).state.has_project {
                        close_project_to_launcher_tab(st.clone(), LauncherTab::Create, cx);
                    } else {
                        open_launcher_window_on(st.clone(), LauncherTab::Create, cx);
                    }
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenProject, cx| {
                    if st.read(cx).state.has_project {
                        close_project_to_launcher_tab(st.clone(), LauncherTab::Projects, cx);
                    } else {
                        open_launcher_window_on(st.clone(), LauncherTab::Projects, cx);
                    }
                });
            }
            on_store!(NewMap, |s, cx| {
                if !s.state.has_project {
                    return;
                }
                let dir = if s.project_dir.is_empty() {
                    "Content/Maps".to_string()
                } else {
                    s.project_dir.clone()
                };
                let existing = s.list_project_files("Map");
                let mut idx = 1usize;
                let res_path = loop {
                    let cand = if idx == 1 {
                        format!("res://{dir}/NewMap.mmap")
                    } else {
                        format!("res://{dir}/NewMap{idx}.mmap")
                    };
                    if !existing.iter().any(|p| p == &cand) {
                        break cand;
                    }
                    idx += 1;
                };
                s.new_map(&res_path, cx);
            });
            {
                let st = store.clone();
                cx.on_action(move |_: &OpenMap, cx| {
                    let root_dir = st.read(cx).state.project_root.clone();
                    if root_dir.is_empty() {
                        return;
                    }
                    st.read(cx).set_modal_dialog(Some("Open Map"));
                    let rx = cx.prompt_for_paths(PathPromptOptions {
                        files: true,
                        directories: false,
                        multiple: false,
                        prompt: Some("Open Map (.mmap)".into()),
                    });
                    let st_async = st.clone();
                    cx.spawn(async move |cx| {
                        let picked = rx.await;
                        let _ = cx.update(|cx| {
                            st_async.read(cx).set_modal_dialog(None);
                        });
                        if let Ok(Ok(Some(paths))) = picked {
                            if let Some(path) = paths.into_iter().next() {
                                let abs = path.to_string_lossy().to_string();
                                let root = std::path::Path::new(&root_dir);
                                let rel = std::path::Path::new(&abs)
                                    .strip_prefix(root)
                                    .ok()
                                    .map(|p| {
                                        format!("res://{}", p.to_string_lossy().replace('\\', "/"))
                                    });
                                if let Some(res_path) = rel {
                                    let _ = cx.update(|cx| {
                                        st_async.update(cx, |s, cx| {
                                            s.open_map_res(&res_path, cx);
                                        });
                                    });
                                }
                            }
                        }
                    })
                    .detach();
                });
            }
            on_store!(SaveMap, |s, cx| s.save_map(cx));
            {
                let st = store.clone();
                cx.on_action(move |_: &SaveMapAs, cx| {
                    let root_dir = st.read(cx).state.project_root.clone();
                    if root_dir.is_empty() {
                        return;
                    }
                    st.read(cx).set_modal_dialog(Some("Save Map As"));
                    let rx = cx.prompt_for_new_path(
                        std::path::Path::new(&root_dir),
                        Some("NewMap.mmap"),
                    );
                    let st_async = st.clone();
                    cx.spawn(async move |cx| {
                        let picked = rx.await;
                        let _ = cx.update(|cx| {
                            st_async.read(cx).set_modal_dialog(None);
                        });
                        if let Ok(Ok(Some(path))) = picked {
                            let root = std::path::Path::new(&root_dir);
                            if let Ok(rel) = path.strip_prefix(root) {
                                let mut rel_s = rel.to_string_lossy().replace('\\', "/");
                                if !rel_s.ends_with(".mmap") {
                                    rel_s.push_str(".mmap");
                                }
                                let res_path = format!("res://{rel_s}");
                                let _ = cx.update(|cx| {
                                    st_async.update(cx, |s, cx| s.save_map_as(&res_path, cx));
                                });
                            }
                        }
                    })
                    .detach();
                });
            }
            on_store!(SetMainMap, |s, cx| s.set_main_map(cx));
            {
                let st = store.clone();
                cx.on_action(move |_: &BuildGame, cx| {
                    if st.read(cx).state.has_project {
                        open_build_window(st.clone(), None, cx);
                    }
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &PackageMacOS, cx| {
                    if st.read(cx).state.has_project {
                        open_build_window(st.clone(), Some("macos"), cx);
                    }
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &PackageLinux, cx| {
                    if st.read(cx).state.has_project {
                        open_build_window(st.clone(), Some("linux"), cx);
                    }
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &PackageWeb, cx| {
                    if st.read(cx).state.has_project {
                        open_build_window(st.clone(), Some("web"), cx);
                    }
                });
            }
            on_store!(BakeSceneGi, |s, cx| {
                let _ = s.bake_scene_gi(cx);
            });
            on_store!(ToggleMetalHud, |s, cx| s.toggle_metal_hud(cx));
            {
                let st = store.clone();
                cx.on_action(move |_: &CloseProject, cx| {
                    if st.read(cx).state.has_project {
                        close_project_to_launcher(st.clone(), cx);
                    }
                });
            }

            // Edit
            on_store!(Undo, |s, cx| s.undo(cx));
            on_store!(Redo, |s, cx| s.redo(cx));
            on_store!(DuplicateSelected, |s, cx| s.duplicate_selected(cx));
            on_store!(DeleteSelected, |s, cx| s.delete_selected(cx));

            // GameObject (all 13 presets)
            on_store!(CreateEmpty, |s, cx| s.create_preset(0, cx));
            on_store!(CreateCube, |s, cx| s.create_preset(1, cx));
            on_store!(CreateSphere, |s, cx| s.create_preset(2, cx));
            on_store!(CreateCapsule, |s, cx| s.create_preset(3, cx));
            on_store!(CreateCylinder, |s, cx| s.create_preset(4, cx));
            on_store!(CreatePlane, |s, cx| s.create_preset(5, cx));
            on_store!(CreateQuad, |s, cx| s.create_preset(6, cx));
            on_store!(CreateSprite, |s, cx| s.create_preset(7, cx));
            on_store!(CreateDirLight, |s, cx| s.create_preset(8, cx));
            on_store!(CreateCamera, |s, cx| s.create_preset(9, cx));
            on_store!(CreatePointLight, |s, cx| s.create_preset(10, cx));
            on_store!(CreateAreaLight, |s, cx| s.create_preset(11, cx));
            on_store!(CreateLightProbe, |s, cx| s.create_preset(12, cx));

            // Project / Build
            on_store!(TogglePlay, |s, cx| s.toggle_play(cx));
            on_store!(BuildScripts, |s, cx| s.build_scripts(cx));
            on_store!(OpenInIde, |s, cx| s.open_project_in_ide(cx));
            on_store!(FrameSelected, |s, cx| {
                if s.state.selected_uid != 0 {
                    s.frame_selected(cx);
                } else {
                    s.frame_map(cx);
                }
            });

            // Window: OBS-style toggleable docked panels
            macro_rules! on_toggle_panel {
                ($action:ty, $panel:expr) => {{
                    let st = store.clone();
                    cx.on_action(move |_: &$action, cx| {
                        st.update(cx, |s, cx| s.toggle_panel($panel, cx));
                        sync_window_menu_checkmarks(&st, cx);
                    });
                }};
            }
            on_toggle_panel!(ToggleHierarchyPanel, DockPanelId::Hierarchy);
            on_toggle_panel!(ToggleVcsPanel, DockPanelId::Vcs);
            on_toggle_panel!(ToggleInspectorPanel, DockPanelId::Inspector);
            on_toggle_panel!(ToggleActivityPanel, DockPanelId::Activity);
            on_toggle_panel!(ToggleProjectPanel, DockPanelId::Project);
            on_toggle_panel!(ToggleConsolePanel, DockPanelId::Console);

            // Window: OBS-style toggleable separate OS windows
            {
                let st = store.clone();
                cx.on_action(move |_: &ToggleUiBuilderWindow, cx| {
                    st.read(cx).record_tool_opened("ui_builder");
                    st.read(cx).record_panel_opened("ui_builder", "popout");
                    toggle_ui_builder(st.clone(), cx);
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &ToggleInputActionsWindow, cx| {
                    st.read(cx).record_tool_opened("input_actions");
                    st.read(cx).record_panel_opened("input_actions", "popout");
                    toggle_input_actions(st.clone(), cx);
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &ToggleAnimatorWindow, cx| {
                    st.read(cx).record_tool_opened("animator");
                    st.read(cx).record_panel_opened("animator", "popout");
                    toggle_animator(st.clone(), cx);
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &ToggleProfilerWindow, cx| {
                    st.read(cx).record_panel_opened("flamegraph", "popout");
                    toggle_profiler(st.clone(), cx);
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &ToggleCameraPreviewWindow, cx| {
                    st.read(cx).record_panel_opened("camera_preview", "popout");
                    toggle_camera_preview(st.clone(), cx);
                });
            }
            {
                let st = store.clone();
                cx.on_action(move |_: &ResetWindowLayout, cx| {
                    st.update(cx, |s, cx| s.reset_window_layout(cx));
                    sync_window_menu_checkmarks(&st, cx);
                });
            }

            // Keep checkmarks and toolbar toggle highlights synced whenever any OS window closes,
            // and completely shut down the editor if the main editor / launcher window was closed.
            let store_on_close = store.clone();
            cx.on_window_closed(move |cx| {
                let main_closed = {
                    let s = store_on_close.read(cx);
                    let editor_gone = s
                        .editor_window
                        .is_some_and(|h| !crate::store::is_window_open(Some(h), cx));
                    let launcher_gone = s
                        .launcher_window
                        .is_some_and(|h| !crate::store::is_window_open(Some(h), cx));
                    editor_gone || launcher_gone
                };
                if main_closed || cx.windows().is_empty() {
                    cx.quit();
                    return;
                }
                if store_on_close.read(cx).state.has_project {
                    sync_window_menu_checkmarks(&store_on_close, cx);
                }
                store_on_close.update(cx, |_, cx| cx.notify());
            })
            .detach();

            let show_privacy_prompt = {
                let needs = store.read(cx).state.needs_privacy_consent;
                needs
                    && !store.update(cx, |s, _| {
                        s.engine_mut().get_preferences().sentry_disabled_by_env
                    })
            };

            if store.read(cx).state.has_project {
                open_editor_window(store.clone(), cx);
            } else {
                open_launcher_window(store.clone(), cx);
            }
            if show_privacy_prompt {
                open_privacy_consent_window(store, cx);
            }
            cx.activate(true);
        });
}
