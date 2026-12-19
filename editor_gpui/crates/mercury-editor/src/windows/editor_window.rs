// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Main Mercury Editor OS window: integrated title bar, DockArea workspace
//! (Left: Hierarchy + Git/VCS over Project, Center: Scene Viewport,
//! Bottom: Console, Right: Inspector), separate OS windows for
//! UI Builder, Input Actions, Animator, Profiler, and Camera Preview, and a
//! quiet status bar.

use crate::ffi;
use crate::panels::activity::ActivityPanel;
use crate::panels::console::ConsolePanel;
use crate::panels::hierarchy::HierarchyPanel;
use crate::panels::inspector::InspectorPanel;
use crate::panels::project_browser::ProjectBrowserPanel;
use crate::panels::vcs::VcsPanel;
use crate::panels::viewport::SceneViewportPanel;
use crate::store::{
    EditorStore, PanelVisibility, close_window_deferred, is_window_open,
    sync_window_menu_checkmarks,
};
use crate::theme::{self, icon, icon_btn, icon_toggle, icons, play_btn, vdivider};
use crate::windows::animator_window::{open_or_focus_animator, toggle_animator};
use crate::windows::camera_preview_window::toggle_camera_preview;
use crate::windows::command_palette::{CommandPalette, PaletteMode};
use crate::windows::dialogs_window::{
    open_build_window, open_crash_reports_window, open_migration_window, open_preferences_window,
};
use crate::windows::input_actions_window::{open_or_focus_input_actions, toggle_input_actions};
use crate::windows::launcher::{LauncherTab, open_launcher_window_on};
use crate::windows::menu_bar::{AppMenuButton, AppMenuMode};
use crate::windows::profiler_window::toggle_profiler;
use crate::windows::review_card::ReviewCardOverlay;
use crate::windows::ui_builder_window::{open_or_focus_ui_builder, toggle_ui_builder};
use crate::OpenCommandPalette;
use gpui::{
    App, AppContext, Bounds, Context, Entity, FontWeight, InteractiveElement, IntoElement,
    MouseButton, ParentElement, Render, StatefulInteractiveElement, Styled, WeakEntity, Window,
    WindowBounds, WindowOptions, div, prelude::FluentBuilder as _, px, size,
};
use gpui_component::dock::{DockArea, DockItem, PanelView};
use gpui_component::{Root, TitleBar};
use std::sync::Arc;

const LEFT_DOCK_WIDTH: f32 = 290.0;

fn build_left_dock(
    panels: PanelVisibility,
    hierarchy: &Entity<HierarchyPanel>,
    vcs: &Entity<VcsPanel>,
    project: &Entity<ProjectBrowserPanel>,
    weak_dock: &WeakEntity<DockArea>,
    window: &mut Window,
    cx: &mut App,
) -> (DockItem, bool) {
    let mut top_tabs: Vec<Arc<dyn PanelView>> = Vec::new();
    if panels.hierarchy {
        top_tabs.push(Arc::new(hierarchy.clone()));
    }
    if panels.vcs {
        top_tabs.push(Arc::new(vcs.clone()));
    }
    match (!top_tabs.is_empty(), panels.project) {
        (true, true) => (
            DockItem::v_split(
                vec![
                    DockItem::tabs(top_tabs, weak_dock, window, cx),
                    DockItem::tab(project.clone(), weak_dock, window, cx),
                ],
                weak_dock,
                window,
                cx,
            ),
            true,
        ),
        (true, false) => (DockItem::tabs(top_tabs, weak_dock, window, cx), true),
        (false, true) => (DockItem::tab(project.clone(), weak_dock, window, cx), true),
        (false, false) => (DockItem::tabs(vec![], weak_dock, window, cx), false),
    }
}

fn build_right_dock(
    panels: PanelVisibility,
    inspector: &Entity<InspectorPanel>,
    activity: &Entity<ActivityPanel>,
    weak_dock: &WeakEntity<DockArea>,
    window: &mut Window,
    cx: &mut App,
) -> (DockItem, bool) {
    let mut tabs: Vec<Arc<dyn PanelView>> = Vec::new();
    if panels.inspector {
        tabs.push(Arc::new(inspector.clone()));
    }
    if panels.activity {
        tabs.push(Arc::new(activity.clone()));
    }
    if tabs.is_empty() {
        (DockItem::tabs(vec![], weak_dock, window, cx), false)
    } else {
        (DockItem::tabs(tabs, weak_dock, window, cx), true)
    }
}

struct FpsIndicator {
    store: Entity<EditorStore>,
    last_fps_rev: u64,
}

impl FpsIndicator {
    fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        let last_fps_rev = store.read(cx).fps_rev;
        cx.observe(&store, |this, store, cx| {
            let rev = store.read(cx).fps_rev;
            if rev != this.last_fps_rev {
                this.last_fps_rev = rev;
                cx.notify();
            }
        })
        .detach();
        Self {
            store,
            last_fps_rev,
        }
    }
}

impl Render for FpsIndicator {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let fps = self.store.read(cx).state.fps;
        div()
            .font_family(theme::font_mono())
            .font_weight(FontWeight::SEMIBOLD)
            .text_color(theme::text_primary())
            .child(format!("{fps:.0} fps"))
    }
}

pub struct EditorWindowView {
    store: Entity<EditorStore>,
    app_menu: Entity<AppMenuButton>,
    palette: Entity<CommandPalette>,
    review_card: Entity<ReviewCardOverlay>,
    dock_area: Entity<DockArea>,
    hierarchy: Entity<HierarchyPanel>,
    vcs: Entity<VcsPanel>,
    inspector: Entity<InspectorPanel>,
    activity: Entity<ActivityPanel>,
    project: Entity<ProjectBrowserPanel>,
    console: Entity<ConsolePanel>,
    fps_indicator: Entity<FpsIndicator>,
    applied_panels: PanelVisibility,
    last_layout_rev: u64,
    last_chrome_key: (u64, u8),
}

impl EditorWindowView {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            // Honour focus requests emitted from C++ / RPC (e.g. OpenInUIBuilder).
            let (open_ui, open_inp, open_anim, chrome_key) = {
                let s = store.read(cx);
                let win_bits = (if is_window_open(s.ui_builder_window, cx) { 1u8 } else { 0 })
                    | (if is_window_open(s.input_actions_window, cx) { 2u8 } else { 0 })
                    | (if is_window_open(s.animator_window, cx) { 4u8 } else { 0 })
                    | (if is_window_open(s.profiler_window, cx) { 8u8 } else { 0 })
                    | (if is_window_open(s.camera_preview_window, cx) { 16u8 } else { 0 });
                (
                    s.pending_open_ui_builder,
                    s.pending_open_input_actions,
                    s.pending_open_animator,
                    (s.chrome_rev, win_bits),
                )
            };
            if open_ui || open_inp || open_anim {
                store.update(cx, |s, _| {
                    s.pending_open_ui_builder = false;
                    s.pending_open_input_actions = false;
                    s.pending_open_animator = false;
                });
                let st = this.store.clone();
                if open_ui {
                    open_or_focus_ui_builder(st.clone(), cx);
                }
                if open_inp {
                    open_or_focus_input_actions(st.clone(), cx);
                }
                if open_anim {
                    open_or_focus_animator(st, cx);
                }
            }
            if chrome_key != this.last_chrome_key || open_ui || open_inp || open_anim {
                this.last_chrome_key = chrome_key;
                cx.notify();
            }
        })
        .detach();

        let hierarchy = cx.new(|cx| HierarchyPanel::new(store.clone(), window, cx));
        let vcs = cx.new(|cx| VcsPanel::new(store.clone(), window, cx));
        let viewport = cx.new(|cx| SceneViewportPanel::new(store.clone(), cx));
        let inspector = cx.new(|cx| InspectorPanel::new(store.clone(), window, cx));
        let activity = cx.new(|cx| ActivityPanel::new(store.clone(), window, cx));
        let project = cx.new(|cx| ProjectBrowserPanel::new(store.clone(), window, cx));
        let console = cx.new(|cx| ConsolePanel::new(store.clone(), window, cx));
        let fps_indicator = cx.new(|cx| FpsIndicator::new(store.clone(), cx));

        let (applied_panels, last_layout_rev) = {
            let s = store.read(cx);
            (s.panels, s.layout_rev)
        };

        let dock_area = cx.new(|cx| DockArea::new("mercury-editor-dock", Some(3), window, cx));
        let weak_dock = dock_area.downgrade();

        let center = DockItem::tab(viewport, &weak_dock, window, cx);
        // Left dock: Hierarchy + Git/VCS tabs above Project Browser.
        let (left, left_open) = build_left_dock(
            applied_panels,
            &hierarchy,
            &vcs,
            &project,
            &weak_dock,
            window,
            cx,
        );
        let (right, right_open) = build_right_dock(
            applied_panels,
            &inspector,
            &activity,
            &weak_dock,
            window,
            cx,
        );
        // Bottom middle dock: Console gets the full width between left and right docks.
        let (bottom, bottom_open) = if applied_panels.console {
            (DockItem::tab(console.clone(), &weak_dock, window, cx), true)
        } else {
            (DockItem::tabs(vec![], &weak_dock, window, cx), false)
        };

        dock_area.update(cx, |area, cx| {
            area.set_center(center, window, cx);
            area.set_left_dock(left, Some(px(LEFT_DOCK_WIDTH)), left_open, window, cx);
            area.set_right_dock(right, Some(px(330.0)), right_open, window, cx);
            area.set_bottom_dock(bottom, Some(px(220.0)), bottom_open, window, cx);
        });

        let app_menu = AppMenuButton::new(AppMenuMode::Editor, store.clone(), cx);
        let palette = cx.new(|cx| CommandPalette::new(PaletteMode::Editor, store.clone(), window, cx));
        let review_card = cx.new(|cx| ReviewCardOverlay::new(store.clone(), window, cx));

        Self {
            store,
            app_menu,
            palette,
            review_card,
            dock_area,
            hierarchy,
            vcs,
            inspector,
            activity,
            project,
            console,
            fps_indicator,
            applied_panels,
            last_layout_rev,
            last_chrome_key: (0, 0),
        }
    }

    fn sync_docks_if_needed(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let (panels, layout_rev, reset) = {
            let s = self.store.read(cx);
            (s.panels, s.layout_rev, s.layout_reset_requested)
        };
        if layout_rev == self.last_layout_rev && !reset {
            return;
        }
        let prev = self.applied_panels;
        self.applied_panels = panels;
        self.last_layout_rev = layout_rev;
        if reset {
            self.store.update(cx, |s, _| {
                s.layout_reset_requested = false;
            });
        }

        let weak_dock = self.dock_area.downgrade();

        let left_changed = reset
            || prev.hierarchy != panels.hierarchy
            || prev.vcs != panels.vcs
            || prev.project != panels.project;
        if left_changed {
            let (item, open) = build_left_dock(
                panels,
                &self.hierarchy,
                &self.vcs,
                &self.project,
                &weak_dock,
                window,
                cx,
            );
            self.dock_area.update(cx, |area, cx| {
                area.set_left_dock(item, Some(px(LEFT_DOCK_WIDTH)), open, window, cx);
            });
        }

        let right_changed =
            reset || prev.inspector != panels.inspector || prev.activity != panels.activity;
        if right_changed {
            let (item, open) = build_right_dock(
                panels,
                &self.inspector,
                &self.activity,
                &weak_dock,
                window,
                cx,
            );
            self.dock_area.update(cx, |area, cx| {
                area.set_right_dock(item, Some(px(330.0)), open, window, cx);
            });
        }

        let bottom_changed = reset || prev.console != panels.console;
        if bottom_changed {
            let (item, open) = if panels.console {
                (
                    DockItem::tab(self.console.clone(), &weak_dock, window, cx),
                    true,
                )
            } else {
                (DockItem::tabs(vec![], &weak_dock, window, cx), false)
            };
            self.dock_area.update(cx, |area, cx| {
                area.set_bottom_dock(item, Some(px(220.0)), open, window, cx);
            });
        }

        sync_window_menu_checkmarks(&self.store, cx);
    }
}

/// Title-bar action that dims when unavailable.
fn titlebar_action(
    id: &'static str,
    icon_path: &'static str,
    tooltip: &'static str,
    enabled: bool,
) -> gpui::Stateful<gpui::Div> {
    icon_btn(id, icon_path, tooltip).when(!enabled, |s| s.opacity(0.4))
}

impl Render for EditorWindowView {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        self.sync_docks_if_needed(window, cx);
        if self.store.read(cx).pending_toggle_palette {
            self.store.update(cx, |s, _| s.pending_toggle_palette = false);
            self.palette.update(cx, |p, cx| p.toggle(window, cx));
        }
        let (state, ui_open, inp_open, anim_open, prof_open, cam_open) = {
            let s = self.store.read(cx);
            (
                s.state.clone(),
                is_window_open(s.ui_builder_window, cx),
                is_window_open(s.input_actions_window, cx),
                is_window_open(s.animator_window, cx),
                is_window_open(s.profiler_window, cx),
                is_window_open(s.camera_preview_window, cx),
            )
        };
        let proj_name = if state.project_name.is_empty() {
            "Untitled".to_string()
        } else {
            state.project_name.clone()
        };
        let map_label = if state.map_display_name.is_empty() {
            "No map".to_string()
        } else {
            state.map_display_name.clone()
        };
        let busy = matches!(state.play_state.as_str(), "building" | "schema");
        let play_label = match state.play_state.as_str() {
            "building" => "Building…",
            "schema" => "Preparing…",
            "running" => "Stop",
            _ => "Play",
        };
        let (mode_label, mode_color) = if busy {
            (play_label, theme::warn_tint())
        } else if state.is_playing {
            ("Playing", theme::accent())
        } else {
            ("Editing", theme::accent())
        };
        let backend_badge = if cfg!(target_os = "macos") {
            "Metal"
        } else {
            "Vulkan"
        };
        let hint = if state.hint_text.is_empty() {
            "RMB drag look · RMB + WASDQE fly · MMB pan · Alt + LMB orbit · Scroll zoom · F frame"
                .to_string()
        } else {
            state.hint_text.clone()
        };

        let store_ui = self.store.clone();
        let store_inp = self.store.clone();
        let store_anim = self.store.clone();
        let store_prof = self.store.clone();
        let store_cam = self.store.clone();
        let store_launcher = self.store.clone();

        let breadcrumb = div()
            .flex()
            .items_center()
            .gap(px(6.0))
            .min_w_0()
            .overflow_hidden()
            .child(
                div()
                    .font_family(theme::font_title())
                    .text_size(px(14.0))
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text_primary())
                    .whitespace_nowrap()
                    .child(proj_name),
            )
            .child(icon(icons::CHEVRON_RIGHT, 12.0, theme::text_muted()))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(5.0))
                    .px(px(8.0))
                    .h(px(24.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_elevated())
                    .border_1()
                    .border_color(theme::border())
                    .min_w_0()
                    .child(icon(icons::MAP, 12.5, theme::text_secondary()))
                    .child(
                        div()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_SM))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_primary())
                            .whitespace_nowrap()
                            .truncate()
                            .child(map_label),
                    )
                    .when(state.dirty, |el| {
                        el.child(
                            div()
                                .flex_none()
                                .size(px(6.0))
                                .rounded_full()
                                .bg(theme::warn_tint()),
                        )
                    }),
            );

        let command_pill = div()
            .id("tb-cmd-palette")
            .h(px(theme::CONTROL_H))
            .px(px(8.0))
            .mr(px(4.0))
            .gap(px(6.0))
            .rounded(px(theme::RADIUS_SM))
            .bg(theme::bg_panel())
            .border_1()
            .border_color(theme::border())
            .flex()
            .items_center()
            .cursor_pointer()
            .text_size(px(theme::TEXT_SM))
            .text_color(theme::text_secondary())
            .hover(|h| {
                h.bg(theme::bg_elevated())
                    .border_color(theme::border_strong())
                    .text_color(theme::text_primary())
            })
            .on_mouse_down(MouseButton::Left, |_, window, cx| {
                window.prevent_default();
                cx.stop_propagation();
            })
            .on_click(cx.listener(|this, _, window, cx| {
                this.palette.update(cx, |p, cx| p.toggle(window, cx));
            }))
            .child(icon(icons::SEARCH, 12.0, theme::text_muted()))
            .child(
                div()
                    .font_family(theme::font_mono())
                    .font_weight(FontWeight::SEMIBOLD)
                    .child(theme::shortcut_label("⌘K", "Ctrl+K")),
            );

        let left_actions = div()
            .flex()
            .items_center()
            .gap(px(4.0))
            .child(
                titlebar_action(
                    "tb-save",
                    icons::SAVE,
                    theme::shortcut_label("Save map  ⌘S", "Save map  Ctrl+S"),
                    state.dirty,
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    this.store.update(cx, |s, cx| s.save_map(cx));
                })),
            )
            .child(
                titlebar_action(
                    "tb-undo",
                    icons::UNDO,
                    theme::shortcut_label("Undo  ⌘Z", "Undo  Ctrl+Z"),
                    state.can_undo,
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    this.store.update(cx, |s, cx| s.undo(cx));
                })),
            )
            .child(
                titlebar_action(
                    "tb-redo",
                    icons::REDO,
                    theme::shortcut_label("Redo  ⇧⌘Z", "Redo  Ctrl+Shift+Z"),
                    state.can_redo,
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    this.store.update(cx, |s, cx| s.redo(cx));
                })),
            );

        let center_actions = div()
            .flex_none()
            .flex()
            .items_center()
            .gap(px(6.0))
            .child(
                play_btn("tb-play", play_label, state.is_playing, busy).on_click(
                    cx.listener(|this, _, _, cx| {
                        this.store.update(cx, |s, cx| s.toggle_play(cx));
                    }),
                ),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(2.0))
                    .p(px(2.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_panel())
                    .border_1()
                    .border_color(theme::border())
                    .child(
                        icon_btn("tb-build", icons::HAMMER, "Build scripts  F7")
                            .size(px(22.0))
                            .border_0()
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.store.update(cx, |s, cx| s.build_scripts(cx));
                            })),
                    )
                    .child(
                        icon_btn(
                            "tb-ide",
                            icons::CODE,
                            theme::shortcut_label(
                                "Open project in IDE  ⇧⌘I",
                                "Open project in IDE  Ctrl+Shift+I",
                            ),
                        )
                        .size(px(22.0))
                        .border_0()
                        .on_click(cx.listener(|this, _, _, cx| {
                            this.store.update(cx, |s, cx| s.open_project_in_ide(cx));
                        })),
                    )
                    .child(
                        icon_btn(
                            "tb-pkg",
                            icons::PACKAGE,
                            theme::shortcut_label(
                                "Build & Package…  ⌘B",
                                "Build & Package…  Ctrl+B",
                            ),
                        )
                        .size(px(22.0))
                        .border_0()
                        .when(state.release_busy, |s| s.opacity(0.4))
                        .on_click(cx.listener(|this, _, _, cx| {
                            if !this.store.read(cx).state.release_busy {
                                open_build_window(this.store.clone(), None, cx);
                            }
                        })),
                    )
                    .when(cfg!(target_os = "macos"), |el| {
                        el.child(
                            icon_toggle(
                                "tb-metal-hud",
                                icons::ACTIVITY,
                                "Metal Performance HUD on Play",
                                state.show_metal_hud,
                            )
                            .size(px(22.0))
                            .border_0()
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.store.update(cx, |s, cx| s.toggle_metal_hud(cx));
                            })),
                        )
                    }),
            );

        let right_actions = div()
            .flex_1()
            .flex()
            .items_center()
            .justify_end()
            .gap(px(4.0))
            .child(command_pill)
            .child(
                icon_toggle(
                    "tb-ui-win",
                    icons::LAYOUT_TEMPLATE,
                    "Toggle UI Builder window",
                    ui_open,
                )
                .on_click(move |_, _, cx| {
                    toggle_ui_builder(store_ui.clone(), cx);
                }),
            )
            .child(
                icon_toggle(
                    "tb-inp-win",
                    icons::GAMEPAD,
                    "Toggle Input Actions window",
                    inp_open,
                )
                .on_click(move |_, _, cx| {
                    toggle_input_actions(store_inp.clone(), cx);
                }),
            )
            .child(
                icon_toggle(
                    "tb-anim-win",
                    icons::WORKFLOW,
                    "Toggle Animator window",
                    anim_open,
                )
                .on_click(move |_, _, cx| {
                    toggle_animator(store_anim.clone(), cx);
                }),
            )
            .child(
                icon_toggle(
                    "tb-prof-win",
                    icons::FLAME,
                    "Toggle Flamegraph Profiler window",
                    prof_open,
                )
                .on_click(move |_, _, cx| {
                    toggle_profiler(store_prof.clone(), cx);
                }),
            )
            .child(
                icon_toggle(
                    "tb-cam-win",
                    icons::VIDEO,
                    theme::shortcut_label(
                        "Toggle Camera Preview  ⇧⌘C",
                        "Toggle Camera Preview  Ctrl+Shift+C",
                    ),
                    cam_open,
                )
                .on_click(move |_, _, cx| {
                    toggle_camera_preview(store_cam.clone(), cx);
                }),
            )
            .child(
                icon_btn(
                    "tb-prefs",
                    icons::SLIDERS,
                    theme::shortcut_label("Preferences  ⌘,", "Preferences  Ctrl+,"),
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    open_preferences_window(this.store.clone(), cx);
                })),
            )
            .when(state.has_unread_crashes, |el| {
                el.child(
                    icon_btn("tb-crashes", icons::CIRCLE_X, "Unread Crash Reports").on_click(
                        cx.listener(|this, _, _, cx| {
                            open_crash_reports_window(this.store.clone(), cx);
                        }),
                    ),
                )
            })
            .when(state.needs_layout_migration, |el| {
                el.child(
                    icon_btn(
                        "tb-migrate",
                        icons::TRIANGLE_ALERT,
                        "Project layout upgrade available",
                    )
                    .on_click(cx.listener(|this, _, _, cx| {
                        open_migration_window(this.store.clone(), cx);
                    })),
                )
            })
            .child(vdivider())
            .child(
                icon_btn("tb-launcher", icons::LAYOUT_GRID, "Close project").on_click(
                    move |_, _, cx| {
                        close_project_to_launcher(store_launcher.clone(), cx);
                    },
                ),
            );

        // Unified single-row title bar across macOS, Linux, and Windows:
        // [Hg ▾] menu + breadcrumb + Save/Undo/Redo | Play/Build/IDE/Package | Ctrl+K + tool toggles.
        let title_bar = TitleBar::new()
            .on_close_window(|_, window, cx| {
                window.remove_window();
                cx.quit();
            })
            .child(
                div()
                    .size_full()
                    .pr(px(8.0))
                    .flex()
                    .items_center()
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(self.app_menu.clone())
                            .child(breadcrumb)
                            .child(vdivider())
                            .child(left_actions),
                    )
                    .child(center_actions)
                    .child(right_actions),
            );

        div()
            .relative()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_chrome())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .on_action(cx.listener(|this, _: &OpenCommandPalette, window, cx| {
                this.palette.update(cx, |p, cx| p.toggle(window, cx));
            }))
            .child(title_bar)
            // DockArea workspace
            .child(
                div()
                    .flex_1()
                    .w_full()
                    .overflow_hidden()
                    .child(self.dock_area.clone()),
            )
            // Status bar
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .h(px(28.0))
                    .px(px(12.0))
                    .gap(px(14.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border())
                    .flex()
                    .items_center()
                    .justify_between()
                    .text_size(px(theme::TEXT_XS))
                    .text_color(theme::text_muted())
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(14.0))
                            .min_w_0()
                            .overflow_hidden()
                            .child(
                                div()
                                    .flex_none()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .child(div().size(px(7.0)).rounded_full().bg(mode_color))
                                    .child(
                                        div()
                                            .font_weight(FontWeight::MEDIUM)
                                            .text_color(theme::text_primary())
                                            .child(mode_label),
                                    ),
                            )
                            .child(
                                div()
                                    .font_family(theme::font_mono())
                                    .font_weight(FontWeight::MEDIUM)
                                    .truncate()
                                    .child(hint),
                            ),
                    )
                    .child(
                        div()
                            .flex_none()
                            .flex()
                            .items_center()
                            .gap(px(14.0))
                            .font_family(theme::font_mono())
                            .font_weight(FontWeight::SEMIBOLD)
                            .child(format!("BGFX · {backend_badge}"))
                            .child(self.fps_indicator.clone()),
                    ),
            )
            .child(self.palette.clone())
            .child(self.review_card.clone())
    }
}

pub fn open_editor_window(store: Entity<EditorStore>, cx: &mut App) {
    let existing = store.read(cx).editor_window;
    let title = store.read(cx).state.window_title.clone();
    let bounds = Bounds::centered(None, size(px(1520.0), px(920.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some(title.into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(960.0), px(600.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        window.on_window_should_close(cx, |_window, cx| {
            cx.defer(|cx| cx.quit());
            true
        });
        let view = cx.new(|cx| EditorWindowView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| {
            s.editor_window = Some(handle);
        });
        if let Some(old) = existing {
            close_window_deferred(old, cx);
        }
        crate::install_editor_menus(&store, cx);
    }
    ffi::install_macos_gpui_drag_fix();
}

pub fn close_project_to_launcher(store: Entity<EditorStore>, cx: &mut App) {
    close_project_to_launcher_tab(store, LauncherTab::Projects, cx);
}

pub fn close_project_to_launcher_tab(
    store: Entity<EditorStore>,
    tab: LauncherTab,
    cx: &mut App,
) {
    let handles = {
        let s = store.read(cx);
        [
            s.ui_builder_window,
            s.input_actions_window,
            s.animator_window,
            s.profiler_window,
            s.camera_preview_window,
            s.build_window,
            s.trust_window,
            s.migration_window,
            s.editor_window,
        ]
    };
    store.update(cx, |s, cx| {
        s.close_project(cx);
        s.ui_builder_window = None;
        s.input_actions_window = None;
        s.animator_window = None;
        s.profiler_window = None;
        s.camera_preview_window = None;
        s.build_window = None;
        s.trust_window = None;
        s.migration_window = None;
        s.editor_window = None;
    });
    open_launcher_window_on(store.clone(), tab, cx);
    for h in handles.into_iter().flatten() {
        close_window_deferred(h, cx);
    }
    sync_window_menu_checkmarks(&store, cx);
}
