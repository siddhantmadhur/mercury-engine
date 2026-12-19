// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Compact Discord / Figma-style Mercury application menu button (`[Hg ▾]`)
//! hosted inside the single-row title bar on every platform. Opens a cascading
//! menu mirroring all Editor / Launcher commands with live checkmarks on
//! `Window` toggles and a shortcut to the Command Palette.

use crate::store::{EditorStore, is_window_open};
use crate::theme::{self, icon, icons};
use crate::{
    AboutApp, BakeSceneGi, BuildGame, BuildScripts, CloseProject, CreateAreaLight, CreateCamera,
    CreateCapsule, CreateCube, CreateCylinder, CreateDirLight, CreateEmpty, CreateLightProbe,
    CreatePlane, CreatePointLight, CreateQuad, CreateSphere, CreateSprite, DeleteSelected,
    DuplicateSelected, NewMap, NewProject, OpenCommandPalette, OpenCrashReports, OpenInIde,
    OpenMap, OpenMigration, OpenPreferences, OpenProject, OpenProjectTrust, OpenUpdates,
    PackageLinux, PackageMacOS, PackageWeb, Quit, Redo, ResetWindowLayout, SaveMap, SaveMapAs,
    SetMainMap, ToggleAnimatorWindow, ToggleCameraPreviewWindow, ToggleConsolePanel,
    ToggleActivityPanel, ToggleHierarchyPanel, ToggleInputActionsWindow, ToggleInspectorPanel,
    ToggleMetalHud,
    TogglePlay, ToggleProfilerWindow, ToggleProjectPanel, ToggleUiBuilderWindow, ToggleVcsPanel,
    Undo,
};
use gpui::{
    App, AppContext as _, Context, Corner, DismissEvent, Entity, Focusable, InteractiveElement,
    IntoElement, MouseButton, ParentElement, Render, StatefulInteractiveElement, Styled,
    Subscription, Window, anchored, deferred, div, prelude::FluentBuilder as _, px,
};
use gpui_component::menu::PopupMenu;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum AppMenuMode {
    Editor,
    Launcher,
}

/// Compact clickable Mercury logo (`[Hg ▾]`) that opens the full application
/// menu as a cascading popup—identical across macOS, Linux, and Windows.
pub struct AppMenuButton {
    mode: AppMenuMode,
    store: Entity<EditorStore>,
    open: bool,
    popup: Option<Entity<PopupMenu>>,
    _popup_sub: Option<Subscription>,
}

impl AppMenuButton {
    pub fn new(mode: AppMenuMode, store: Entity<EditorStore>, cx: &mut App) -> Entity<Self> {
        cx.new(|_| Self {
            mode,
            store,
            open: false,
            popup: None,
            _popup_sub: None,
        })
    }

    fn close(&mut self, cx: &mut Context<Self>) {
        self.open = false;
        self.popup = None;
        self._popup_sub = None;
        cx.notify();
    }

    fn open_popup(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let mode = self.mode;
        let store = self.store.clone();
        let prev_focus = window.focused(cx);

        let popup = PopupMenu::build(window, cx, move |menu, window, cx| {
            let menu = menu.when_some(prev_focus.clone(), |m, handle| m.action_context(handle));
            match mode {
                AppMenuMode::Editor => build_editor_app_menu(menu, &store, window, cx),
                AppMenuMode::Launcher => build_launcher_app_menu(menu),
            }
        });

        popup.read(cx).focus_handle(cx).focus(window);
        self._popup_sub = Some(cx.subscribe_in(
            &popup,
            window,
            |this, _, _: &DismissEvent, _, cx| {
                this.close(cx);
            },
        ));
        self.open = true;
        self.popup = Some(popup);
        cx.notify();
    }

    fn toggle(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.open {
            self.close(cx);
        } else {
            self.open_popup(window, cx);
        }
    }
}

fn build_launcher_app_menu(menu: PopupMenu) -> PopupMenu {
    menu.menu("Command Palette…", Box::new(OpenCommandPalette))
        .separator()
        .menu("New Project…", Box::new(NewProject))
        .menu("Open Project…", Box::new(OpenProject))
        .separator()
        .menu("Preferences…", Box::new(OpenPreferences))
        .separator()
        .menu("Check for Updates…", Box::new(OpenUpdates))
        .menu("Crash Reports…", Box::new(OpenCrashReports))
        .menu("About Mercury Editor", Box::new(AboutApp))
        .separator()
        .menu("Quit Mercury Editor", Box::new(Quit))
}

fn build_editor_app_menu(
    menu: PopupMenu,
    store: &Entity<EditorStore>,
    window: &mut Window,
    cx: &mut Context<PopupMenu>,
) -> PopupMenu {
    let store_win = store.clone();
    menu.menu("Command Palette…", Box::new(OpenCommandPalette))
        .separator()
        .submenu("File", window, cx, |sub, _, _| {
            sub.menu("New Project…", Box::new(NewProject))
                .menu("Open Project…", Box::new(OpenProject))
                .separator()
                .menu("New Map", Box::new(NewMap))
                .menu("Open Map…", Box::new(OpenMap))
                .menu("Save", Box::new(SaveMap))
                .menu("Save Map As…", Box::new(SaveMapAs))
                .menu("Set Current Map as Main Map", Box::new(SetMainMap))
                .separator()
                .menu("Build Game…", Box::new(BuildGame))
                .menu("Preferences…", Box::new(OpenPreferences))
                .separator()
                .menu("Close Project", Box::new(CloseProject))
                .menu("Quit Mercury Editor", Box::new(Quit))
        })
        .submenu("Edit", window, cx, |sub, _, _| {
            sub.menu("Undo", Box::new(Undo))
                .menu("Redo", Box::new(Redo))
                .separator()
                .menu("Duplicate", Box::new(DuplicateSelected))
                .menu("Delete", Box::new(DeleteSelected))
        })
        .submenu("GameObject", window, cx, |sub, window, cx| {
            sub.menu("Create Empty", Box::new(CreateEmpty))
                .separator()
                .submenu("3D Object", window, cx, |obj, _, _| {
                    obj.menu("Cube", Box::new(CreateCube))
                        .menu("Sphere", Box::new(CreateSphere))
                        .menu("Capsule", Box::new(CreateCapsule))
                        .menu("Cylinder", Box::new(CreateCylinder))
                        .menu("Plane", Box::new(CreatePlane))
                        .menu("Quad", Box::new(CreateQuad))
                })
                .menu("Sprite (2D)", Box::new(CreateSprite))
                .submenu("Light", window, cx, |light, _, _| {
                    light
                        .menu("Directional Light", Box::new(CreateDirLight))
                        .menu("Point Light", Box::new(CreatePointLight))
                        .menu("Area Light", Box::new(CreateAreaLight))
                        .menu("Light Probe Volume", Box::new(CreateLightProbe))
                })
                .menu("Camera", Box::new(CreateCamera))
        })
        .submenu("Project", window, cx, |sub, _, _| {
            sub.menu("Build Project", Box::new(BuildScripts))
                .menu("Play / Stop", Box::new(TogglePlay))
                .menu("Bake Scene GI (.mgi)", Box::new(BakeSceneGi))
                .menu("Open in IDE", Box::new(OpenInIde))
                .when(cfg!(target_os = "macos"), |m| {
                    m.menu("Metal Performance HUD on Play", Box::new(ToggleMetalHud))
                })
                .separator()
                .menu("Trust Project…", Box::new(OpenProjectTrust))
                .menu("Migrate Project Structure…", Box::new(OpenMigration))
        })
        .submenu("Build", window, cx, |sub, _, _| {
            sub.menu("Build & Package…", Box::new(BuildGame))
                .separator()
                .menu("Package for Linux…", Box::new(PackageLinux))
                .menu("Package for Web (WebAssembly)…", Box::new(PackageWeb))
                .menu("Package for macOS…", Box::new(PackageMacOS))
                .separator()
                .menu("Build Project Scripts", Box::new(BuildScripts))
        })
        .submenu("Window", window, cx, move |sub, _, cx| {
            let (panels, ui, inp, anim, prof, cam) = {
                let s = store_win.read(cx);
                (
                    s.panels,
                    is_window_open(s.ui_builder_window, cx),
                    is_window_open(s.input_actions_window, cx),
                    is_window_open(s.animator_window, cx),
                    is_window_open(s.profiler_window, cx),
                    is_window_open(s.camera_preview_window, cx),
                )
            };
            sub.menu_with_check("Hierarchy", panels.hierarchy, Box::new(ToggleHierarchyPanel))
                .menu_with_check("Version Control", panels.vcs, Box::new(ToggleVcsPanel))
                .menu_with_check("Inspector", panels.inspector, Box::new(ToggleInspectorPanel))
                .menu_with_check(
                    "Agent Activity",
                    panels.activity,
                    Box::new(ToggleActivityPanel),
                )
                .menu_with_check(
                    "Project Browser",
                    panels.project,
                    Box::new(ToggleProjectPanel),
                )
                .menu_with_check("Console", panels.console, Box::new(ToggleConsolePanel))
                .separator()
                .menu_with_check("UI Builder", ui, Box::new(ToggleUiBuilderWindow))
                .menu_with_check("Input Actions", inp, Box::new(ToggleInputActionsWindow))
                .menu_with_check("Animator", anim, Box::new(ToggleAnimatorWindow))
                .menu_with_check("Flamegraph Profiler", prof, Box::new(ToggleProfilerWindow))
                .menu_with_check("Camera Preview", cam, Box::new(ToggleCameraPreviewWindow))
                .separator()
                .menu("Reset Window Layout", Box::new(ResetWindowLayout))
        })
        .submenu("Help", window, cx, |sub, _, _| {
            sub.menu("Check for Updates…", Box::new(OpenUpdates))
                .menu("Crash Reports…", Box::new(OpenCrashReports))
                .separator()
                .menu("About Mercury Editor", Box::new(AboutApp))
        })
}

impl Render for AppMenuButton {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let is_open = self.open;
        let popup = self.popup.clone();

        div()
            .id("mercury-app-menu-wrap")
            .relative()
            .flex_none()
            .child(
                div()
                    .id("mercury-app-menu-btn")
                    .h(px(theme::CONTROL_H))
                    .px(px(4.0))
                    .gap(px(4.0))
                    .rounded(px(theme::RADIUS_SM))
                    .flex()
                    .items_center()
                    .cursor_pointer()
                    .when(is_open, |s| s.bg(theme::bg_elevated()))
                    .when(!is_open, |s| s.hover(|h| h.bg(theme::bg_elevated())))
                    .on_mouse_down(MouseButton::Left, |_, window, cx| {
                        // Stop TitleBar's drag handler from capturing menu button clicks.
                        window.prevent_default();
                        cx.stop_propagation();
                    })
                    .on_click(cx.listener(|this, _, window, cx| {
                        this.toggle(window, cx);
                    }))
                    .child(theme::mercury_logo_badge(22.0))
                    .child(icon(icons::CHEVRON_DOWN, 11.0, theme::text_muted())),
            )
            .when(is_open, |el| {
                el.when_some(popup, |el, popup| {
                    el.child(deferred(
                        anchored()
                            .anchor(Corner::TopLeft)
                            .snap_to_window_with_margin(px(8.0))
                            .child(div().pt(px(2.0)).occlude().child(popup)),
                    ))
                })
            })
    }
}
