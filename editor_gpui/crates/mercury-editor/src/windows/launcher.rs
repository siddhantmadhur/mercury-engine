// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Project Launcher OS window: Mercury brand sidebar with New Project creation
//! (3D / 2D template + native parent folder picker), native Open Project picker,
//! and recent projects list.

use crate::ffi::ProjectEntry;
use crate::store::EditorStore;
use crate::theme::{self, badge, ghost_btn, icon, icon_btn, icons, primary_btn};
use crate::windows::command_palette::{CommandPalette, PaletteMode};
use crate::windows::dialogs_window::{open_about_window, open_preferences_window};
use crate::windows::editor_window::open_editor_window;
use crate::windows::menu_bar::{AppMenuButton, AppMenuMode};
use crate::OpenCommandPalette;
use gpui::{
    App, AppContext, Bounds, Context, Entity, FontWeight, InteractiveElement, IntoElement,
    MouseButton, ParentElement, PathPromptOptions, Render, StatefulInteractiveElement, Styled,
    Window, WindowBounds, WindowOptions, div, prelude::FluentBuilder as _, px, size,
};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::{Root, TitleBar};

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum LauncherTab {
    Projects,
    Create,
}

pub struct LauncherView {
    store: Entity<EditorStore>,
    app_menu: Entity<AppMenuButton>,
    palette: Entity<CommandPalette>,
    tab: LauncherTab,
    name_input: Entity<InputState>,
    folder_input: Entity<InputState>,
    is_3d: bool,
    error_msg: Option<String>,
}

fn default_projects_folder() -> String {
    std::env::var("HOME")
        .or_else(|_| std::env::var("USERPROFILE"))
        .unwrap_or_else(|_| ".".to_string())
}

impl LauncherView {
    pub fn new(
        store: Entity<EditorStore>,
        initial_tab: LauncherTab,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        cx.observe(&store, |_, _, cx| cx.notify()).detach();

        let name_input = cx.new(|cx| {
            let mut st = InputState::new(window, cx).placeholder("MyGame");
            st.set_value("MyGame".to_string(), window, cx);
            st
        });
        let folder_input = cx.new(|cx| {
            let mut st = InputState::new(window, cx).placeholder("Choose parent folder…");
            st.set_value(default_projects_folder(), window, cx);
            st
        });

        cx.subscribe_in(
            &name_input,
            window,
            |this, _, ev: &InputEvent, window, cx| match ev {
                InputEvent::Change => {
                    this.error_msg = None;
                    cx.notify();
                }
                InputEvent::PressEnter { .. } => {
                    this.submit_create_project(window, cx);
                }
                _ => {}
            },
        )
        .detach();

        cx.subscribe_in(
            &folder_input,
            window,
            |this, _, ev: &InputEvent, window, cx| match ev {
                InputEvent::Change => {
                    this.error_msg = None;
                    cx.notify();
                }
                InputEvent::PressEnter { .. } => {
                    this.submit_create_project(window, cx);
                }
                _ => {}
            },
        )
        .detach();

        if initial_tab == LauncherTab::Create {
            name_input.update(cx, |st, cx| st.focus(window, cx));
        }

        let app_menu = AppMenuButton::new(AppMenuMode::Launcher, store.clone(), cx);
        let palette =
            cx.new(|cx| CommandPalette::new(PaletteMode::Launcher, store.clone(), window, cx));

        Self {
            store,
            app_menu,
            palette,
            tab: initial_tab,
            name_input,
            folder_input,
            is_3d: true,
            error_msg: None,
        }
    }

    fn switch_to_create(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.tab = LauncherTab::Create;
        self.error_msg = None;
        self.name_input.update(cx, |st, cx| st.focus(window, cx));
        cx.notify();
    }

    fn browse_for_project(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.store
            .read(cx)
            .set_modal_dialog(Some("Open Project"));
        let rx = cx.prompt_for_paths(PathPromptOptions {
            files: true,
            directories: true,
            multiple: false,
            prompt: Some("Select a Mercury project folder or .mproj file".into()),
        });
        let store = self.store.clone();
        let win_handle = window.window_handle();
        cx.spawn(async move |_, cx| {
            let picked = rx.await;
            let _ = cx.update(|cx| {
                store.read(cx).set_modal_dialog(None);
            });
            if let Ok(Ok(Some(paths))) = picked {
                if let Some(first) = paths.first() {
                    let path_str = first.to_string_lossy().into_owned();
                    let _ = cx.update(|cx| {
                        let opened = store.update(cx, |s, cx| s.open_project(&path_str, cx));
                        if opened {
                            store.update(cx, |s, _| {
                                s.launcher_window = None;
                            });
                            open_editor_window(store.clone(), cx);
                            let _ = win_handle.update(cx, |_, window, _| {
                                window.remove_window();
                            });
                        }
                    });
                }
            }
        })
        .detach();
    }

    fn browse_parent_folder(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.store
            .read(cx)
            .set_modal_dialog(Some("Choose Parent Folder"));
        let rx = cx.prompt_for_paths(PathPromptOptions {
            files: false,
            directories: true,
            multiple: false,
            prompt: Some("Choose parent folder for the new project".into()),
        });
        let folder_input = self.folder_input.clone();
        let store = self.store.clone();
        let win_handle = window.window_handle();
        cx.spawn(async move |this, cx| {
            let picked = rx.await;
            let _ = cx.update(|cx| {
                store.read(cx).set_modal_dialog(None);
            });
            if let Ok(Ok(Some(paths))) = picked {
                if let Some(first) = paths.first() {
                    let dir_str = first.to_string_lossy().into_owned();
                    let _ = win_handle.update(cx, |_, window, cx| {
                        folder_input.update(cx, |st, cx| {
                            st.set_value(dir_str, window, cx);
                        });
                    });
                    let _ = this.update(cx, |view, cx| {
                        view.error_msg = None;
                        cx.notify();
                    });
                }
            }
        })
        .detach();
    }

    fn submit_create_project(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let name = self.name_input.read(cx).value().trim().to_string();
        let folder = self.folder_input.read(cx).value().trim().to_string();
        if name.is_empty() {
            self.error_msg = Some("Please enter a project name.".to_string());
            cx.notify();
            return;
        }
        if folder.is_empty() {
            self.error_msg = Some("Please choose a parent folder.".to_string());
            cx.notify();
            return;
        }
        let is_3d = self.is_3d;
        let res = self
            .store
            .update(cx, |s, cx| s.create_project(&folder, &name, is_3d, cx));
        match res {
            Ok(_) => {
                self.store.update(cx, |s, _| {
                    s.launcher_window = None;
                });
                open_editor_window(self.store.clone(), cx);
                window.remove_window();
            }
            Err(err) => {
                self.error_msg = Some(err);
                cx.notify();
            }
        }
    }

    fn render_section(
        &self,
        id_prefix: &'static str,
        title: &'static str,
        empty_msg: &'static str,
        items: Vec<ProjectEntry>,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        div()
            .w_full()
            .flex()
            .flex_col()
            .gap(px(6.0))
            .child(
                div()
                    .px(px(10.0))
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(
                        div()
                            .font_family(theme::font_title())
                            .text_size(px(13.5))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_primary())
                            .child(title),
                    )
                    .child(badge(format!("{}", items.len()))),
            )
            .child(if items.is_empty() {
                div()
                    .mx(px(10.0))
                    .px(px(14.0))
                    .py(px(14.0))
                    .rounded(px(theme::RADIUS + 2.0))
                    .border_1()
                    .border_dashed()
                    .border_color(theme::border())
                    .text_size(px(theme::TEXT_MD))
                    .text_color(theme::text_muted())
                    .child(empty_msg)
                    .into_any_element()
            } else {
                div()
                    .flex()
                    .flex_col()
                    .children(items.into_iter().enumerate().map(|(ix, entry)| {
                        let path_for_open = entry.path.clone();
                        let path_for_rm = entry.path.clone();
                        let initial = entry
                            .name
                            .chars()
                            .next()
                            .map(|c| c.to_uppercase().to_string())
                            .unwrap_or_else(|| "?".into());
                        let exists = entry.exists;
                        div()
                            .id((id_prefix, ix))
                            .w_full()
                            .px(px(10.0))
                            .py(px(8.0))
                            .rounded(px(theme::RADIUS_MD))
                            .border_1()
                            .border_color(gpui::transparent_black())
                            .flex()
                            .items_center()
                            .gap(px(12.0))
                            .group("proj-row")
                            .hover(|s| {
                                s.bg(theme::bg_elevated())
                                    .border_color(theme::border())
                            })
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, window, cx| {
                                let opened = this
                                    .store
                                    .update(cx, |s, cx| s.open_project(&path_for_open, cx));
                                if opened {
                                    this.store.update(cx, |s, _| {
                                        s.launcher_window = None;
                                    });
                                    open_editor_window(this.store.clone(), cx);
                                    window.remove_window();
                                } else {
                                    this.error_msg = Some(format!(
                                        "Could not open project: {}",
                                        path_for_open
                                    ));
                                    cx.notify();
                                }
                            }))
                            .child(
                                div()
                                    .flex_none()
                                    .size(px(34.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .bg(theme::bg_chrome())
                                    .border_1()
                                    .border_color(theme::border())
                                    .flex()
                                    .items_center()
                                    .justify_center()
                                    .font_family(theme::font_title())
                                    .text_size(px(15.0))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_primary())
                                    .child(initial),
                            )
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(8.0))
                                            .child(
                                                div()
                                                    .truncate()
                                                    .text_size(px(13.0))
                                                    .font_weight(FontWeight::MEDIUM)
                                                    .text_color(if exists {
                                                        theme::text_primary()
                                                    } else {
                                                        theme::text_disabled()
                                                    })
                                                    .child(entry.name),
                                            )
                                            .when(!exists, |s| s.child(badge("missing"))),
                                    )
                                    .child(
                                        div()
                                            .truncate()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .text_color(theme::text_muted())
                                            .child(entry.path),
                                    ),
                            )
                            .child(
                                icon_btn(("rm-rec", ix), icons::CLOSE, "Remove from Recent")
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        cx.stop_propagation();
                                        this.store.update(cx, |s, cx| {
                                            s.remove_recent_project(&path_for_rm, cx);
                                        });
                                    })),
                            )
                            .child(
                                gpui::svg()
                                    .path(icons::CHEVRON_RIGHT)
                                    .flex_none()
                                    .size(px(14.0))
                                    .text_color(theme::text_disabled())
                                    .group_hover("proj-row", |s| {
                                        s.text_color(theme::text_secondary())
                                    }),
                            )
                    }))
                    .into_any_element()
            })
    }

    fn render_create_form(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let name_val = self.name_input.read(cx).value().trim().to_string();
        let folder_val = self.folder_input.read(cx).value().trim().to_string();
        let preview_name = if name_val.is_empty() {
            "MyGame"
        } else {
            &name_val
        };
        let preview_path = format!(
            "{}/{}/{}.mproj",
            folder_val.trim_end_matches('/'),
            preview_name,
            preview_name
        );

        let template_card = |id: &'static str,
                             icon_path: &'static str,
                             title: &'static str,
                             desc: &'static str,
                             selected: bool,
                             target_3d: bool,
                             cx: &mut Context<Self>| {
            div()
                .id(id)
                .flex_1()
                .p(px(12.0))
                .rounded(px(theme::RADIUS + 2.0))
                .border_1()
                .border_color(if selected {
                    theme::accent()
                } else {
                    theme::border()
                })
                .bg(if selected {
                    theme::accent_bg()
                } else {
                    theme::bg_elevated()
                })
                .hover(|s| {
                    if selected {
                        s
                    } else {
                        s.bg(theme::bg_hover()).border_color(theme::border_strong())
                    }
                })
                .cursor_pointer()
                .on_click(cx.listener(move |this, _, _, cx| {
                    this.is_3d = target_3d;
                    cx.notify();
                }))
                .flex()
                .flex_col()
                .gap(px(6.0))
                .child(
                    div()
                        .flex()
                        .items_center()
                        .justify_between()
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(8.0))
                                .child(icon(
                                    icon_path,
                                    16.0,
                                    if selected {
                                        theme::accent_text()
                                    } else {
                                        theme::text_secondary()
                                    },
                                ))
                                .child(
                                    div()
                                        .text_size(px(13.5))
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text_primary())
                                        .child(title),
                                ),
                        )
                        .when(selected, |el| {
                            el.child(icon(icons::CHECK, 14.0, theme::accent_text()))
                        }),
                )
                .child(
                    div()
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::text_muted())
                        .child(desc),
                )
        };

        div()
            .id("launcher-create-scroll")
            .flex_1()
            .h_full()
            .overflow_y_scroll()
            .px(px(28.0))
            .py(px(24.0))
            .flex()
            .flex_col()
            .gap(px(18.0))
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(
                        div()
                            .text_size(px(17.0))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_primary())
                            .child("Create New Project"),
                    )
                    .child(
                        div()
                            .text_size(px(theme::TEXT_MD))
                            .text_color(theme::text_muted())
                            .child("Scaffold a new Mercury project with a starter map, content folders, and C++ setup."),
                    ),
            )
            // Project Name
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(6.0))
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .font_weight(FontWeight::MEDIUM)
                            .text_color(theme::text_secondary())
                            .child("Project Name"),
                    )
                    .child(Input::new(&self.name_input).h(px(32.0))),
            )
            // Template Mode (3D / 2D)
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(6.0))
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .font_weight(FontWeight::MEDIUM)
                            .text_color(theme::text_secondary())
                            .child("Template Mode"),
                    )
                    .child(
                        div()
                            .flex()
                            .gap(px(10.0))
                            .child(template_card(
                                "tpl-3d",
                                icons::BOX,
                                "3D",
                                "Perspective viewport with lighting & 3D scene starter.",
                                self.is_3d,
                                true,
                                cx,
                            ))
                            .child(template_card(
                                "tpl-2d",
                                icons::IMAGE,
                                "2D",
                                "Orthographic 2D workspace for sprites & UI.",
                                !self.is_3d,
                                false,
                                cx,
                            )),
                    ),
            )
            // Parent Folder
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(6.0))
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .font_weight(FontWeight::MEDIUM)
                            .text_color(theme::text_secondary())
                            .child("Parent Folder"),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(div().flex_1().min_w_0().child(Input::new(&self.folder_input).h(px(32.0))))
                            .child(
                                ghost_btn(
                                    "create-browse-dir",
                                    Some(icons::FOLDER_OPEN),
                                    "Browse…",
                                    false,
                                )
                                .h(px(32.0))
                                .px(px(10.0))
                                .border_1()
                                .border_color(theme::border())
                                .on_click(cx.listener(|this, _, window, cx| {
                                    this.browse_parent_folder(window, cx);
                                })),
                            ),
                    )
                    .child(
                        div()
                            .px(px(8.0))
                            .py(px(5.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_chrome())
                            .border_1()
                            .border_color(theme::border_subtle())
                            .truncate()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS))
                            .text_color(theme::text_muted())
                            .child(preview_path),
                    ),
            )
            // Error banner
            .when_some(self.error_msg.clone(), |el, err| {
                el.child(
                    div()
                        .px(px(10.0))
                        .py(px(8.0))
                        .rounded(px(theme::RADIUS))
                        .bg(theme::err_tint().opacity(0.14))
                        .border_1()
                        .border_color(theme::err_tint().opacity(0.35))
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::err_tint())
                        .child(err),
                )
            })
            // Actions
            .child(
                div()
                    .pt(px(6.0))
                    .flex()
                    .items_center()
                    .justify_end()
                    .gap(px(8.0))
                    .child(
                        ghost_btn("create-cancel", None, "Cancel", false)
                            .h(px(32.0))
                            .px(px(14.0))
                            .border_1()
                            .border_color(theme::border())
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.tab = LauncherTab::Projects;
                                this.error_msg = None;
                                cx.notify();
                            })),
                    )
                    .child(
                        primary_btn(
                            "create-submit",
                            Some(icons::PLUS),
                            "Create Project",
                        )
                        .h(px(32.0))
                        .px(px(14.0))
                        .on_click(cx.listener(|this, _, window, cx| {
                            this.submit_create_project(window, cx);
                        })),
                    ),
            )
    }
}

impl Render for LauncherView {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        if self.store.read(cx).pending_toggle_palette {
            self.store.update(cx, |s, _| s.pending_toggle_palette = false);
            self.palette.update(cx, |p, cx| p.toggle(window, cx));
        }
        let state = self.store.read(cx).state.clone();
        let version_label = {
            let ver = if state.version.is_empty() {
                "dev"
            } else {
                state.version.as_str()
            };
            if !state.version_tag.is_empty() && state.version_tag != ver {
                format!("Version {ver} ({})", state.version_tag)
            } else {
                format!("Version {ver}")
            }
        };
        let git_commit = state.git_commit.clone();
        let is_projects = self.tab == LauncherTab::Projects;
        let is_create = self.tab == LauncherTab::Create;

        let nav_item = |id: &'static str,
                        icon_path: &'static str,
                        label: &'static str,
                        active: bool| {
            div()
                .id(id)
                .w_full()
                .h(px(30.0))
                .px(px(10.0))
                .rounded(px(theme::RADIUS))
                .flex()
                .items_center()
                .gap(px(8.0))
                .cursor_pointer()
                .when(active, |s| {
                    s.bg(theme::bg_selected()).text_color(theme::text_primary())
                })
                .when(!active, |s| {
                    s.text_color(theme::text_secondary())
                        .hover(|h| h.bg(theme::bg_hover()).text_color(theme::text_primary()))
                })
                .text_size(px(theme::TEXT_MD))
                .font_weight(if active {
                    FontWeight::MEDIUM
                } else {
                    FontWeight::NORMAL
                })
                .child(icon(
                    icon_path,
                    14.0,
                    if active {
                        theme::accent_text()
                    } else {
                        theme::text_muted()
                    },
                ))
                .child(label)
        };

        let command_pill = div()
            .id("launcher-cmd-palette")
            .h(px(theme::CONTROL_H))
            .w(px(240.0))
            .px(px(8.0))
            .rounded(px(theme::RADIUS_SM))
            .bg(theme::bg_panel())
            .border_1()
            .border_color(theme::border())
            .flex()
            .items_center()
            .justify_between()
            .cursor_pointer()
            .text_size(px(theme::TEXT_SM))
            .text_color(theme::text_muted())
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
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(6.0))
                    .child(icon(icons::SEARCH, 11.0, theme::text_muted()))
                    .child("Search commands…"),
            )
            .child(
                div()
                    .font_family(theme::font_mono())
                    .child(theme::shortcut_label("⌘K", "Ctrl+K")),
            );

        // Unified single-row title bar across macOS, Linux, and Windows.
        let title_bar = TitleBar::new()
            .bg(theme::bg_chrome())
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
                            .flex()
                            .items_center()
                            .child(self.app_menu.clone()),
                    )
                    .child(command_pill)
                    .child(div().flex_1()),
            );

        div()
            .relative()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .on_action(cx.listener(|this, _: &OpenCommandPalette, window, cx| {
                this.palette.update(cx, |p, cx| p.toggle(window, cx));
            }))
            .child(title_bar)
            .child(
                div()
                    .flex_1()
                    .w_full()
                    .flex()
                    .overflow_hidden()
                    // Sidebar
                    .child(
                        div()
                            .flex_none()
                            .w(px(260.0))
                            .h_full()
                            .p(px(20.0))
                            .bg(theme::bg_chrome())
                            .border_r_1()
                            .border_color(theme::border())
                            .flex()
                            .flex_col()
                            .justify_between()
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(14.0))
                                    // Mercury brand mark
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(10.0))
                                            .child(theme::mercury_logo_badge(38.0))
                                            .child(
                                                div()
                                                    .flex()
                                                    .flex_col()
                                                    .gap(px(1.0))
                                                    .child(
                                                        div()
                                                            .font_family(theme::font_title())
                                                            .text_size(px(18.0))
                                                            .font_weight(FontWeight::SEMIBOLD)
                                                            .text_color(theme::text_primary())
                                                            .child("Mercury"),
                                                    )
                                                    .child(
                                                        div()
                                                            .text_size(px(theme::TEXT_SM))
                                                            .text_color(theme::text_muted())
                                                            .child("Game Engine"),
                                                    ),
                                            ),
                                    )
                                    // Primary CTAs: New Project + Open Project
                                    .child(
                                        div()
                                            .pt(px(6.0))
                                            .flex()
                                            .flex_col()
                                            .gap(px(6.0))
                                            .child(
                                                primary_btn(
                                                    "launch-new",
                                                    Some(icons::PLUS),
                                                    "New Project",
                                                )
                                                .w_full()
                                                .on_click(cx.listener(|this, _, window, cx| {
                                                    this.switch_to_create(window, cx);
                                                })),
                                            )
                                            .child(
                                                ghost_btn(
                                                    "launch-browse",
                                                    Some(icons::FOLDER_OPEN),
                                                    "Open Project…",
                                                    false,
                                                )
                                                .w_full()
                                                .h(px(28.0))
                                                .justify_center()
                                                .border_1()
                                                .border_color(theme::border())
                                                .on_click(cx.listener(|this, _, window, cx| {
                                                    this.browse_for_project(window, cx);
                                                })),
                                            ),
                                    )
                                    // Navigation tabs
                                    .child(
                                        div()
                                            .pt(px(8.0))
                                            .border_t_1()
                                            .border_color(theme::border_subtle())
                                            .flex()
                                            .flex_col()
                                            .gap(px(2.0))
                                            .child(
                                                nav_item(
                                                    "nav-projects",
                                                    icons::LAYOUT_GRID,
                                                    "Projects",
                                                    is_projects,
                                                )
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    this.tab = LauncherTab::Projects;
                                                    this.error_msg = None;
                                                    cx.notify();
                                                })),
                                            )
                                            .child(
                                                nav_item(
                                                    "nav-create",
                                                    icons::FOLDER_PLUS,
                                                    "New Project",
                                                    is_create,
                                                )
                                                .on_click(cx.listener(|this, _, window, cx| {
                                                    this.switch_to_create(window, cx);
                                                })),
                                            ),
                                    ),
                            )
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .gap(px(6.0))
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(6.0))
                                            .min_w_0()
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_muted())
                                            .child(badge(version_label))
                                            .when(!git_commit.is_empty(), |el| {
                                                el.child(
                                                    div()
                                                        .font_family(theme::font_mono())
                                                        .text_size(px(theme::TEXT_XS))
                                                        .text_color(theme::text_disabled())
                                                        .child(git_commit),
                                                )
                                            }),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(2.0))
                                            .child(
                                                icon_btn(
                                                    "launch-prefs",
                                                    icons::SLIDERS,
                                                    theme::shortcut_label(
                                                        "Preferences  ⌘,",
                                                        "Preferences  Ctrl+,",
                                                    ),
                                                )
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    open_preferences_window(this.store.clone(), cx);
                                                })),
                                            )
                                            .child(
                                                icon_btn(
                                                    "launch-about",
                                                    icons::INFO,
                                                    "About Mercury Editor",
                                                )
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    open_about_window(this.store.clone(), cx);
                                                })),
                                            ),
                                    ),
                            ),
                    )
                    // Main pane: Projects list or New Project form
                    .child(if is_create {
                        self.render_create_form(cx).into_any_element()
                    } else {
                        div()
                            .id("launcher-scroll")
                            .flex_1()
                            .h_full()
                            .overflow_y_scroll()
                            .px(px(18.0))
                            .py(px(20.0))
                            .flex()
                            .flex_col()
                            .gap(px(22.0))
                            .when_some(self.error_msg.clone(), |el, err| {
                                el.child(
                                    div()
                                        .mx(px(10.0))
                                        .px(px(10.0))
                                        .py(px(8.0))
                                        .rounded(px(theme::RADIUS))
                                        .bg(theme::err_tint().opacity(0.14))
                                        .border_1()
                                        .border_color(theme::err_tint().opacity(0.35))
                                        .text_size(px(theme::TEXT_SM))
                                        .text_color(theme::err_tint())
                                        .child(err),
                                )
                            })
                            .child(self.render_section(
                                "recent-proj",
                                "Recent",
                                "No recent projects yet — create a new project or open an existing folder.",
                                state.recent_projects,
                                cx,
                            ))
                            .into_any_element()
                    }),
            )
            .child(self.palette.clone())
    }
}

pub fn open_launcher_window(store: Entity<EditorStore>, cx: &mut App) {
    open_launcher_window_on(store, LauncherTab::Projects, cx);
}

pub fn open_launcher_window_on(
    store: Entity<EditorStore>,
    initial_tab: LauncherTab,
    cx: &mut App,
) {
    crate::install_launcher_menus(cx);

    // Open the replacement launcher before closing any previous instance so
    // replacing the launcher never leaves the application with zero windows.
    let existing = store.read(cx).launcher_window;

    let bounds = Bounds::centered(None, size(px(920.0), px(600.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Mercury Engine — Project Launcher".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(740.0), px(480.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        window.on_window_should_close(cx, |_window, cx| {
            cx.defer(|cx| cx.quit());
            true
        });
        let view = cx.new(|cx| LauncherView::new(store.clone(), initial_tab, window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| {
            s.launcher_window = Some(handle);
        });
        if let Some(old) = existing {
            crate::store::close_window_deferred(old, cx);
        }
    }
}
