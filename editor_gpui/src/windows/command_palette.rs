// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Cross-platform Command Palette (`Ctrl+K` / `⌘K`, `Ctrl+Shift+P` / `⇧⌘P`)
//! rendered as a lightweight in-window modal overlay over the Editor or
//! Project Launcher. Pure GPUI with zero platform-specific chrome.

use crate::store::{EditorStore, is_window_open};
use crate::theme::{self, ThemePreset, icon, icons};
use crate::{
    AboutApp, BakeSceneGi, BuildGame, BuildScripts, CloseProject, CreateAreaLight, CreateCamera,
    CreateCapsule, CreateCube, CreateCylinder, CreateDirLight, CreateEmpty, CreateLightProbe,
    CreatePlane, CreatePointLight, CreateQuad, CreateSphere, CreateSprite, DeleteSelected,
    DuplicateSelected, FrameSelected, NewMap, NewProject, OpenCrashReports, OpenInIde, OpenMap,
    OpenMigration, OpenPreferences, OpenProject, OpenProjectTrust, OpenUpdates, PackageLinux,
    PackageMacOS, PackageWeb, Quit, Redo, ResetWindowLayout, SaveMap, SaveMapAs, SetMainMap,
    ToggleAnimatorWindow, ToggleCameraPreviewWindow, ToggleConsolePanel, ToggleHierarchyPanel,
    ToggleActivityPanel, ToggleInputActionsWindow, ToggleInspectorPanel, TogglePlay,
    ToggleProfilerWindow,
    ToggleProjectPanel, ToggleUiBuilderWindow, ToggleVcsPanel, Undo,
};
use gpui::{
    Action, App, AppContext as _, BoxShadow, Context, Entity, FocusHandle, FontWeight,
    InteractiveElement, IntoElement, KeyDownEvent, MouseButton, ParentElement, Render,
    ScrollHandle, StatefulInteractiveElement, Styled, Window, deferred, div, point,
    prelude::FluentBuilder as _, px,
};
use gpui_component::input::{Input, InputEvent, InputState};

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum PaletteMode {
    Editor,
    Launcher,
}

#[derive(Clone, Copy)]
enum CommandKind {
    Action(fn() -> Box<dyn Action>),
    Theme(ThemePreset),
}

#[derive(Clone, Copy)]
struct PaletteCommand {
    id: &'static str,
    category: &'static str,
    label: &'static str,
    keywords: &'static str,
    icon_path: &'static str,
    shortcut_mac: &'static str,
    shortcut_other: &'static str,
    editor_only: bool,
    kind: CommandKind,
}

impl PaletteCommand {
    const fn action(
        id: &'static str,
        category: &'static str,
        label: &'static str,
        keywords: &'static str,
        icon_path: &'static str,
        shortcut_mac: &'static str,
        shortcut_other: &'static str,
        editor_only: bool,
        ctor: fn() -> Box<dyn Action>,
    ) -> Self {
        Self {
            id,
            category,
            label,
            keywords,
            icon_path,
            shortcut_mac,
            shortcut_other,
            editor_only,
            kind: CommandKind::Action(ctor),
        }
    }

    const fn theme(id: &'static str, label: &'static str, preset: ThemePreset) -> Self {
        Self {
            id,
            category: "Theme",
            label,
            keywords: "appearance color palette dark light style",
            icon_path: icons::SUN,
            shortcut_mac: "",
            shortcut_other: "",
            editor_only: false,
            kind: CommandKind::Theme(preset),
        }
    }

    fn shortcut(&self) -> &'static str {
        theme::shortcut_label(self.shortcut_mac, self.shortcut_other)
    }
}

macro_rules! cmd_action {
    ($id:literal, $cat:literal, $label:literal, $kw:literal, $ico:expr, $mac:literal, $oth:literal, $ed_only:expr, $act:expr) => {
        PaletteCommand::action($id, $cat, $label, $kw, $ico, $mac, $oth, $ed_only, || {
            Box::new($act)
        })
    };
}

const COMMANDS: &[PaletteCommand] = &[
    // File
    cmd_action!("file-save", "File", "Save Map", "write disk", icons::SAVE, "⌘S", "Ctrl+S", true, SaveMap),
    cmd_action!("file-save-as", "File", "Save Map As…", "export copy", icons::SAVE, "⇧⌘S", "Ctrl+Shift+S", true, SaveMapAs),
    cmd_action!("file-new-map", "File", "New Map", "scene level", icons::FILE_PLUS, "⌘N", "Ctrl+N", true, NewMap),
    cmd_action!("file-open-map", "File", "Open Map…", "scene level load", icons::MAP, "⌘O", "Ctrl+O", true, OpenMap),
    cmd_action!("file-main-map", "File", "Set Current Map as Main Map", "startup default scene", icons::MAP, "", "", true, SetMainMap),
    cmd_action!("file-new-project", "File", "New Project…", "create scaffold", icons::FOLDER_PLUS, "⇧⌘N", "Ctrl+Shift+N", false, NewProject),
    cmd_action!("file-open-project", "File", "Open Project…", "browse mproj", icons::FOLDER_OPEN, "⇧⌘O", "Ctrl+Shift+O", false, OpenProject),
    cmd_action!("file-close-project", "File", "Close Project (Return to Launcher)", "launcher switch", icons::LAYOUT_GRID, "", "", true, CloseProject),
    cmd_action!("file-prefs", "File", "Preferences…", "settings config theme", icons::SLIDERS, "⌘,", "Ctrl+,", false, OpenPreferences),
    cmd_action!("file-quit", "File", "Quit Mercury Editor", "exit close app", icons::CLOSE, "⌘Q", "Ctrl+Q", false, Quit),
    // Edit
    cmd_action!("edit-undo", "Edit", "Undo", "revert", icons::UNDO, "⌘Z", "Ctrl+Z", true, Undo),
    cmd_action!("edit-redo", "Edit", "Redo", "repeat", icons::REDO, "⇧⌘Z", "Ctrl+Shift+Z", true, Redo),
    cmd_action!("edit-duplicate", "Edit", "Duplicate Selected", "clone copy node", icons::COPY, "⌘D", "Ctrl+D", true, DuplicateSelected),
    cmd_action!("edit-delete", "Edit", "Delete Selected", "remove node", icons::TRASH, "", "", true, DeleteSelected),
    cmd_action!("edit-frame", "Viewport", "Frame Selected", "focus camera zoom", icons::FOCUS, "⌘F", "Ctrl+F", true, FrameSelected),
    // Project / Build
    cmd_action!("proj-play", "Project", "Play / Stop", "run simulate preview", icons::PLAY, "F5", "F5", true, TogglePlay),
    cmd_action!("proj-build-scripts", "Project", "Build Project Scripts", "compile c++ cmake", icons::HAMMER, "F7", "F7", true, BuildScripts),
    cmd_action!("proj-build-game", "Build", "Build & Package Game…", "release export dist", icons::PACKAGE, "⌘B", "Ctrl+B", true, BuildGame),
    cmd_action!("proj-pkg-linux", "Build", "Package for Linux…", "export dist", icons::PACKAGE, "", "", true, PackageLinux),
    cmd_action!("proj-pkg-web", "Build", "Package for Web (WebAssembly)…", "wasm emscripten html", icons::GLOBE, "", "", true, PackageWeb),
    cmd_action!("proj-pkg-macos", "Build", "Package for macOS…", "app bundle", icons::PACKAGE, "", "", true, PackageMacOS),
    cmd_action!("proj-bake-gi", "Project", "Bake Scene GI (.mgi)", "lighting global illumination sh", icons::SUN, "", "", true, BakeSceneGi),
    cmd_action!("proj-ide", "Project", "Open Project in IDE", "vscode clion editor code", icons::CODE, "⇧⌘I", "Ctrl+Shift+I", true, OpenInIde),
    cmd_action!("proj-trust", "Project", "Trust Project…", "security scripts", icons::LOCK, "", "", true, OpenProjectTrust),
    cmd_action!("proj-migrate", "Project", "Migrate Project Structure…", "upgrade layout", icons::TRIANGLE_ALERT, "", "", true, OpenMigration),
    // GameObject
    cmd_action!("go-empty", "GameObject", "Create Empty", "node object", icons::BOX, "", "", true, CreateEmpty),
    cmd_action!("go-cube", "GameObject", "Create 3D Cube", "box mesh primitive", icons::BOX, "", "", true, CreateCube),
    cmd_action!("go-sphere", "GameObject", "Create 3D Sphere", "ball mesh primitive", icons::CIRCLE, "", "", true, CreateSphere),
    cmd_action!("go-capsule", "GameObject", "Create 3D Capsule", "pill mesh primitive", icons::CYLINDER, "", "", true, CreateCapsule),
    cmd_action!("go-cylinder", "GameObject", "Create 3D Cylinder", "mesh primitive", icons::CYLINDER, "", "", true, CreateCylinder),
    cmd_action!("go-plane", "GameObject", "Create 3D Plane", "floor ground mesh", icons::SQUARE, "", "", true, CreatePlane),
    cmd_action!("go-quad", "GameObject", "Create 3D Quad", "mesh primitive", icons::SQUARE, "", "", true, CreateQuad),
    cmd_action!("go-sprite", "GameObject", "Create Sprite (2D)", "image texture", icons::IMAGE, "", "", true, CreateSprite),
    cmd_action!("go-dir-light", "GameObject", "Create Directional Light", "sun shadow", icons::SUN, "", "", true, CreateDirLight),
    cmd_action!("go-point-light", "GameObject", "Create Point Light", "lamp bulb", icons::SUN, "", "", true, CreatePointLight),
    cmd_action!("go-area-light", "GameObject", "Create Area Light", "rect soft light", icons::SUN, "", "", true, CreateAreaLight),
    cmd_action!("go-light-probe", "GameObject", "Create Light Probe Volume", "gi bounce", icons::SUN, "", "", true, CreateLightProbe),
    cmd_action!("go-camera", "GameObject", "Create Camera", "view perspective", icons::CAMERA, "", "", true, CreateCamera),
    // Window
    cmd_action!("win-hierarchy", "Window", "Toggle Hierarchy Panel", "scene tree dock", icons::LIST_TREE, "", "", true, ToggleHierarchyPanel),
    cmd_action!("win-vcs", "Window", "Toggle Version Control Panel", "git lore diff commit", icons::GIT_BRANCH, "", "", true, ToggleVcsPanel),
    cmd_action!("win-inspector", "Window", "Toggle Inspector Panel", "properties components", icons::SLIDERS, "", "", true, ToggleInspectorPanel),
    cmd_action!("win-activity", "Window", "Toggle Agent Activity Panel", "agent journal revert checkpoint", icons::ACTIVITY, "", "", true, ToggleActivityPanel),
    cmd_action!("win-project", "Window", "Toggle Project Browser Panel", "assets files folders", icons::FOLDER, "", "", true, ToggleProjectPanel),
    cmd_action!("win-console", "Window", "Toggle Console Panel", "logs output terminal", icons::TERMINAL, "", "", true, ToggleConsolePanel),
    cmd_action!("win-ui", "Window", "Toggle UI Builder Window", "uxml uss interface", icons::LAYOUT_TEMPLATE, "", "", true, ToggleUiBuilderWindow),
    cmd_action!("win-input", "Window", "Toggle Input Actions Window", "bindings keyboard gamepad", icons::GAMEPAD, "", "", true, ToggleInputActionsWindow),
    cmd_action!("win-animator", "Window", "Toggle Animator Window", "state machine clip", icons::WORKFLOW, "", "", true, ToggleAnimatorWindow),
    cmd_action!("win-profiler", "Window", "Toggle Flamegraph Profiler Window", "performance fps trace", icons::FLAME, "", "", true, ToggleProfilerWindow),
    cmd_action!("win-cam", "Window", "Toggle Camera Preview Window", "pip preview", icons::VIDEO, "⇧⌘C", "Ctrl+Shift+C", true, ToggleCameraPreviewWindow),
    cmd_action!("win-reset", "Window", "Reset Window Layout", "restore docks default", icons::LAYOUT_GRID, "", "", true, ResetWindowLayout),
    // Themes
    PaletteCommand::theme("theme-dark", "Switch Theme: Mercury Dark", ThemePreset::MercuryDark),
    PaletteCommand::theme("theme-light", "Switch Theme: Mercury Light", ThemePreset::MercuryLight),
    PaletteCommand::theme("theme-dracula", "Switch Theme: Dracula", ThemePreset::Dracula),
    PaletteCommand::theme("theme-catppuccin", "Switch Theme: Catppuccin Mocha", ThemePreset::CatppuccinMocha),
    PaletteCommand::theme("theme-nord", "Switch Theme: Nord", ThemePreset::Nord),
    PaletteCommand::theme("theme-tokyo", "Switch Theme: Tokyo Night", ThemePreset::TokyoNight),
    PaletteCommand::theme("theme-gruvbox", "Switch Theme: Gruvbox Dark", ThemePreset::GruvboxDark),
    PaletteCommand::theme("theme-solarized", "Switch Theme: Solarized Light", ThemePreset::SolarizedLight),
    // Help
    cmd_action!("help-updates", "Help", "Check for Updates…", "version upgrade release", icons::DOWNLOAD, "", "", false, OpenUpdates),
    cmd_action!("help-crashes", "Help", "Crash Reports…", "diagnostics errors logs", icons::CIRCLE_X, "", "", false, OpenCrashReports),
    cmd_action!("help-about", "Help", "About Mercury Editor", "version license info", icons::INFO, "", "", false, AboutApp),
];

/// Scores how well `query` matches a command (higher is better, `None` = no match).
fn match_score(cmd: &PaletteCommand, query: &str) -> Option<i32> {
    let q = query.trim().to_ascii_lowercase();
    if q.is_empty() {
        return Some(0);
    }

    let label = cmd.label.to_ascii_lowercase();
    let category = cmd.category.to_ascii_lowercase();
    let haystack = format!("{} {} {}", category, label, cmd.keywords.to_ascii_lowercase());

    // Every whitespace-separated token must match somewhere in the haystack.
    let mut score = 0i32;
    for token in q.split_whitespace() {
        if label == token {
            score += 200;
        } else if label.starts_with(token) {
            score += 140;
        } else if let Some(pos) = label.find(token) {
            score += 100 - (pos as i32).min(40);
        } else if category.starts_with(token) {
            score += 70;
        } else if haystack.contains(token) {
            score += 45;
        } else if is_subsequence(token, &label) {
            score += 25;
        } else {
            return None;
        }
    }
    Some(score)
}

fn is_subsequence(needle: &str, haystack: &str) -> bool {
    let mut chars = haystack.chars();
    for nc in needle.chars() {
        if !chars.any(|hc| hc == nc) {
            return false;
        }
    }
    true
}

fn filter_commands(mode: PaletteMode, query: &str) -> Vec<usize> {
    let mut scored: Vec<(i32, usize)> = COMMANDS
        .iter()
        .enumerate()
        .filter(|(_, c)| mode == PaletteMode::Editor || !c.editor_only)
        .filter_map(|(ix, c)| match_score(c, query).map(|s| (s, ix)))
        .collect();
    if !query.trim().is_empty() {
        scored.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| a.1.cmp(&b.1)));
    }
    scored.into_iter().map(|(_, ix)| ix).collect()
}

/// Interactive Command Palette overlay owned by a top-level window.
pub struct CommandPalette {
    mode: PaletteMode,
    store: Entity<EditorStore>,
    open: bool,
    query_input: Entity<InputState>,
    prev_focus: Option<FocusHandle>,
    matches: Vec<usize>,
    selected_ix: usize,
    scroll_handle: ScrollHandle,
}

impl CommandPalette {
    pub fn new(
        mode: PaletteMode,
        store: Entity<EditorStore>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let query_input = cx.new(|cx| {
            InputState::new(window, cx).placeholder("Type a command or search…")
        });

        cx.subscribe_in(
            &query_input,
            window,
            |this, input, ev: &InputEvent, window, cx| match ev {
                InputEvent::Change => {
                    let q = input.read(cx).value().to_string();
                    this.matches = filter_commands(this.mode, &q);
                    this.selected_ix = 0;
                    this.scroll_handle.scroll_to_item(0);
                    cx.notify();
                }
                InputEvent::PressEnter { .. } => {
                    this.run_selected(window, cx);
                }
                _ => {}
            },
        )
        .detach();

        let matches = filter_commands(mode, "");
        Self {
            mode,
            store,
            open: false,
            query_input,
            prev_focus: None,
            matches,
            selected_ix: 0,
            scroll_handle: ScrollHandle::new(),
        }
    }

    pub fn open(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.prev_focus = window.focused(cx);
        self.open = true;
        self.selected_ix = 0;
        self.matches = filter_commands(self.mode, "");
        self.query_input.update(cx, |input, cx| {
            input.set_value(String::new(), window, cx);
            input.focus(window, cx);
        });
        self.scroll_handle.scroll_to_item(0);
        cx.notify();
    }

    pub fn close(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if !self.open {
            return;
        }
        self.open = false;
        if let Some(prev) = self.prev_focus.take() {
            prev.focus(window);
        }
        cx.notify();
    }

    pub fn toggle(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.open {
            self.close(window, cx);
        } else {
            self.open(window, cx);
        }
    }

    fn move_selection(&mut self, delta: isize, cx: &mut Context<Self>) {
        let len = self.matches.len();
        if len == 0 {
            self.selected_ix = 0;
            return;
        }
        let next = (self.selected_ix as isize + delta).rem_euclid(len as isize) as usize;
        self.selected_ix = next;
        self.scroll_handle.scroll_to_item(next);
        cx.notify();
    }

    fn run_command(&mut self, cmd_ix: usize, window: &mut Window, cx: &mut Context<Self>) {
        let Some(cmd) = COMMANDS.get(cmd_ix) else {
            return;
        };
        self.close(window, cx);
        match cmd.kind {
            CommandKind::Action(ctor) => {
                window.dispatch_action(ctor(), cx);
            }
            CommandKind::Theme(preset) => {
                theme::apply_theme(preset, cx);
                let _ = self
                    .store
                    .update(cx, |s, _| s.engine_mut().set_theme(preset.id()));
                window.refresh();
            }
        }
    }

    fn run_selected(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(&cmd_ix) = self.matches.get(self.selected_ix) {
            self.run_command(cmd_ix, window, cx);
        }
    }

    fn status_badge(&self, cmd: &PaletteCommand, cx: &App) -> Option<&'static str> {
        match cmd.kind {
            CommandKind::Theme(preset) => {
                if theme::current_theme() == preset {
                    Some("Active")
                } else {
                    None
                }
            }
            CommandKind::Action(_) => {
                let s = self.store.read(cx);
                let on = match cmd.id {
                    "win-hierarchy" => s.panels.hierarchy,
                    "win-vcs" => s.panels.vcs,
                    "win-inspector" => s.panels.inspector,
                    "win-project" => s.panels.project,
                    "win-console" => s.panels.console,
                    "win-ui" => is_window_open(s.ui_builder_window, cx),
                    "win-input" => is_window_open(s.input_actions_window, cx),
                    "win-animator" => is_window_open(s.animator_window, cx),
                    "win-profiler" => is_window_open(s.profiler_window, cx),
                    "win-cam" => is_window_open(s.camera_preview_window, cx),
                    _ => return None,
                };
                if on { Some("Open") } else { None }
            }
        }
    }
}

impl Render for CommandPalette {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        if !self.open {
            return div().into_any_element();
        }

        let selected_ix = self.selected_ix;
        let match_count = self.matches.len();

        let rows: Vec<_> = self
            .matches
            .iter()
            .enumerate()
            .map(|(row_ix, &cmd_ix)| {
                let cmd = &COMMANDS[cmd_ix];
                let selected = row_ix == selected_ix;
                let shortcut = cmd.shortcut();
                let status = self.status_badge(cmd, cx);

                div()
                    .id(("cmd-pal-row", cmd_ix))
                    .w_full()
                    .h(px(32.0))
                    .px(px(10.0))
                    .rounded(px(theme::RADIUS_SM))
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(8.0))
                    .cursor_pointer()
                    .when(selected, |s| {
                        s.bg(theme::bg_selected()).text_color(theme::text_primary())
                    })
                    .when(!selected, |s| {
                        s.text_color(theme::text_secondary())
                            .hover(|h| h.bg(theme::bg_hover()).text_color(theme::text_primary()))
                    })
                    .on_mouse_move(cx.listener(move |this, _, _, cx| {
                        if this.selected_ix != row_ix {
                            this.selected_ix = row_ix;
                            cx.notify();
                        }
                    }))
                    .on_mouse_down(MouseButton::Left, |_, window, cx| {
                        window.prevent_default();
                        cx.stop_propagation();
                    })
                    .on_click(cx.listener(move |this, _, window, cx| {
                        this.run_command(cmd_ix, window, cx);
                    }))
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(icon(
                                cmd.icon_path,
                                13.0,
                                if selected {
                                    theme::accent_text()
                                } else {
                                    theme::text_muted()
                                },
                            ))
                            .child(
                                div()
                                    .flex_none()
                                    .text_size(px(theme::TEXT_XS))
                                    .text_color(theme::text_muted())
                                    .child(cmd.category),
                            )
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .truncate()
                                    .text_size(px(theme::TEXT_MD))
                                    .font_weight(if selected {
                                        FontWeight::MEDIUM
                                    } else {
                                        FontWeight::NORMAL
                                    })
                                    .text_color(if selected {
                                        theme::text_primary()
                                    } else {
                                        theme::text_secondary()
                                    })
                                    .child(cmd.label),
                            ),
                    )
                    .child(
                        div()
                            .flex_none()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .when_some(status, |el, st| {
                                el.child(
                                    div()
                                        .px(px(6.0))
                                        .py(px(1.5))
                                        .rounded(px(theme::RADIUS_SM))
                                        .bg(theme::accent_bg())
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::accent_text())
                                        .child(st),
                                )
                            })
                            .when(!shortcut.is_empty(), |el| {
                                el.child(
                                    div()
                                        .px(px(5.0))
                                        .py(px(1.5))
                                        .rounded(px(theme::RADIUS_SM))
                                        .bg(theme::bg_chrome())
                                        .border_1()
                                        .border_color(theme::border_subtle())
                                        .font_family(theme::font_mono())
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_muted())
                                        .child(shortcut),
                                )
                            }),
                    )
            })
            .collect();

        deferred(
            div()
                .id("command-palette-scrim")
                .occlude()
                .absolute()
                .inset_0()
                .bg(theme::overlay())
                .flex()
                .flex_col()
                .items_center()
                .pt(px(56.0))
                .px(px(16.0))
                .on_mouse_down(
                    MouseButton::Left,
                    cx.listener(|this, _, window, cx| {
                        this.close(window, cx);
                    }),
                )
                .child(
                    div()
                        .id("command-palette-card")
                        .w(px(540.0))
                        .max_w_full()
                        .rounded(px(theme::RADIUS_LG))
                        .bg(theme::bg_elevated())
                        .border_1()
                        .border_color(theme::border_strong())
                        .shadow(vec![BoxShadow {
                            color: theme::overlay(),
                            offset: point(px(0.0), px(12.0)),
                            blur_radius: px(28.0),
                            spread_radius: px(0.0),
                        }])
                        .overflow_hidden()
                        .flex()
                        .flex_col()
                        .on_mouse_down(MouseButton::Left, |_, _, cx| {
                            cx.stop_propagation();
                        })
                        .capture_key_down(cx.listener(|this, ev: &KeyDownEvent, window, cx| {
                            match ev.keystroke.key.as_str() {
                                "escape" => {
                                    window.prevent_default();
                                    cx.stop_propagation();
                                    this.close(window, cx);
                                }
                                "down" => {
                                    window.prevent_default();
                                    cx.stop_propagation();
                                    this.move_selection(1, cx);
                                }
                                "up" => {
                                    window.prevent_default();
                                    cx.stop_propagation();
                                    this.move_selection(-1, cx);
                                }
                                _ => {}
                            }
                        }))
                        // Search input row
                        .child(
                            div()
                                .w_full()
                                .px(px(12.0))
                                .py(px(8.0))
                                .border_b_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .items_center()
                                .gap(px(8.0))
                                .child(icon(icons::SEARCH, 14.0, theme::text_muted()))
                                .child(
                                    div()
                                        .flex_1()
                                        .min_w_0()
                                        .child(Input::new(&self.query_input).appearance(false)),
                                )
                                .child(
                                    div()
                                        .flex_none()
                                        .px(px(5.0))
                                        .py(px(1.5))
                                        .rounded(px(theme::RADIUS_SM))
                                        .bg(theme::bg_chrome())
                                        .border_1()
                                        .border_color(theme::border_subtle())
                                        .font_family(theme::font_mono())
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_muted())
                                        .child("ESC"),
                                ),
                        )
                        // Filtered command list
                        .child(
                            div()
                                .id("command-palette-list")
                                .track_scroll(&self.scroll_handle)
                                .max_h(px(340.0))
                                .overflow_y_scroll()
                                .p(px(6.0))
                                .flex()
                                .flex_col()
                                .gap(px(1.0))
                                .when(rows.is_empty(), |el| {
                                    el.child(
                                        div()
                                            .py(px(20.0))
                                            .text_center()
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(theme::text_muted())
                                            .child("No matching commands"),
                                    )
                                })
                                .children(rows),
                        )
                        // Footer hints
                        .child(
                            div()
                                .w_full()
                                .px(px(12.0))
                                .py(px(6.0))
                                .bg(theme::bg_chrome())
                                .border_t_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .items_center()
                                .justify_between()
                                .text_size(px(theme::TEXT_XS))
                                .text_color(theme::text_muted())
                                .child("↑↓ navigate · ↵ run · esc close")
                                .child(format!("{match_count} commands")),
                        ),
                ),
        )
        .into_any_element()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn filters_editor_vs_launcher_commands() {
        let ed = filter_commands(PaletteMode::Editor, "");
        let ln = filter_commands(PaletteMode::Launcher, "");
        assert!(ed.len() > ln.len());
        assert!(ln.iter().all(|&ix| !COMMANDS[ix].editor_only));
    }

    #[test]
    fn ranks_prefix_and_fuzzy_matches() {
        let save = filter_commands(PaletteMode::Editor, "save");
        assert!(!save.is_empty());
        assert_eq!(COMMANDS[save[0]].id, "file-save");

        let nord = filter_commands(PaletteMode::Launcher, "theme nord");
        assert!(!nord.is_empty());
        assert_eq!(COMMANDS[nord[0]].id, "theme-nord");

        let cube = filter_commands(PaletteMode::Editor, "cube");
        assert!(!cube.is_empty());
        assert_eq!(COMMANDS[cube[0]].id, "go-cube");
    }
}
