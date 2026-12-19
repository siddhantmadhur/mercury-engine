// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Project Browser panel: clickable breadcrumbs, search filter, floating
//! "+ New ▾" dropdown menu (with UI Toolkit, Assets, and Scripts submenus),
//! and per-file Actions dropdown (`⋯`) + right-click context menu.

use crate::ffi::ProjectDirEntry;
use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, icon, icon_btn, icons, menu_icon, meta_text, panel_title, panel_toolbar,
};
use crate::windows::animator_window::open_or_focus_animator;
use crate::windows::input_actions_window::open_or_focus_input_actions;
use crate::windows::ui_builder_window::open_or_focus_ui_builder;
use gpui::{
    App, AppContext, ClickEvent, ClipboardItem, Context, Corner, Entity, EventEmitter, FocusHandle,
    Focusable, FontWeight, Hsla, InteractiveElement, IntoElement, KeyDownEvent, ParentElement,
    Render, StatefulInteractiveElement, Styled, Window, div, prelude::FluentBuilder as _, px,
};
use gpui_component::Sizable as _;
use gpui_component::button::{Button, ButtonVariants as _};
use gpui_component::dock::{Panel, PanelEvent};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::menu::{ContextMenuExt as _, DropdownMenu as _, PopupMenu, PopupMenuItem};

#[derive(Clone, Copy, PartialEq, Eq)]
enum PromptKind {
    Folder,
    Map,
    Script(i32), // 0=Behaviour, 1=System, 2=EditorSystem
}

pub struct ProjectBrowserPanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    search_input: Entity<InputState>,
    prompt_kind: Option<PromptKind>,
    prompt_input: Entity<InputState>,
    last_key: (bool, u64, String),
}

impl EventEmitter<PanelEvent> for ProjectBrowserPanel {}

impl Focusable for ProjectBrowserPanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for ProjectBrowserPanel {
    fn panel_name(&self) -> &'static str {
        "ProjectBrowser"
    }

    fn title(&mut self, _window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        panel_title(icons::FOLDER, "Project")
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

impl ProjectBrowserPanel {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let changed = this.last_key.0 != s.state.has_project
                || this.last_key.1 != s.project_entries_rev
                || this.last_key.2 != s.state.selected_asset;
            if changed {
                this.last_key = (
                    s.state.has_project,
                    s.project_entries_rev,
                    s.state.selected_asset.clone(),
                );
                cx.notify();
            }
        })
        .detach();
        let search_input = cx.new(|cx| InputState::new(window, cx).placeholder("Filter files…"));
        let prompt_input = cx.new(|cx| InputState::new(window, cx).placeholder("Name…"));

        cx.subscribe_in(&search_input, window, |_, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                cx.notify();
            }
        })
        .detach();

        cx.subscribe_in(&prompt_input, window, |this, _, ev: &InputEvent, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                this.commit_prompt(window, cx);
            }
        })
        .detach();

        Self {
            store,
            focus_handle: cx.focus_handle(),
            search_input,
            prompt_kind: None,
            prompt_input,
            last_key: (false, u64::MAX, String::new()),
        }
    }

    fn start_prompt(&mut self, kind: PromptKind, window: &mut Window, cx: &mut Context<Self>) {
        self.prompt_kind = Some(kind);
        self.prompt_input.update(cx, |s, cx| {
            s.set_value("", window, cx);
            s.focus(window, cx);
        });
        cx.notify();
    }

    fn commit_prompt(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(kind) = self.prompt_kind.take() else {
            return;
        };
        let raw = self.prompt_input.read(cx).value().trim().to_string();
        self.prompt_input
            .update(cx, |s, cx| s.set_value("", window, cx));
        if raw.is_empty() {
            cx.notify();
            return;
        }
        let cur_dir = self.store.read(cx).project_dir.clone();
        match kind {
            PromptKind::Folder => {
                self.store
                    .update(cx, |s, cx| s.create_folder(&cur_dir, &raw, cx));
            }
            PromptKind::Map => {
                let mut fname = raw;
                if !fname.ends_with(".mmap") {
                    fname.push_str(".mmap");
                }
                let res_path = if cur_dir.is_empty() {
                    format!("res://{fname}")
                } else {
                    format!("res://{cur_dir}/{fname}")
                };
                self.store.update(cx, |s, cx| s.new_map(&res_path, cx));
            }
            PromptKind::Script(sk) => {
                self.store.update(cx, |s, cx| s.create_script(sk, &raw, cx));
            }
        }
        cx.notify();
    }
}

/// Monochromatic icon + luminance tier for a directory entry, keyed by extension.
fn entry_glyph(is_dir: bool, ext: &str) -> (&'static str, Hsla) {
    if is_dir {
        return (icons::FOLDER, theme::text_secondary());
    }
    let glyph = match ext.trim_start_matches('.').to_ascii_lowercase().as_str() {
        "mmap" => icons::MAP,
        "uxml" => icons::LAYOUT_TEMPLATE,
        "uss" => icons::CODE,
        "minput" => icons::GAMEPAD,
        "manim" => icons::WORKFLOW,
        "masset" => icons::COMPONENT,
        "cc" | "cpp" | "cxx" | "c" | "h" | "hpp" | "hh" | "lua" | "as" | "js" | "ts" | "py"
        | "rs" | "glsl" | "sc" => icons::FILE_CODE,
        "png" | "jpg" | "jpeg" | "tga" | "bmp" | "gif" | "psd" | "svg" | "ktx" | "ktx2" | "hdr"
        | "webp" | "exr" => icons::IMAGE,
        "mprefab" | "glb" | "gltf" | "obj" | "fbx" | "dae" => icons::BOX,
        "wav" | "mp3" | "ogg" | "flac" => icons::PLAY,
        _ => icons::FILE,
    };
    (glyph, theme::text_muted())
}

/// Builds a compact, tail-anchored breadcrumb trail that always keeps the
/// latest folder(s) visible within `max_chars` instead of clipping them off
/// the right edge on deep paths. When earlier ancestors are elided, a leading
/// `"…"` crumb is prepended that navigates to the parent of the first shown
/// segment.
fn visible_breadcrumbs(cur_dir: &str, max_chars: usize) -> Vec<(String, String)> {
    let mut all: Vec<(String, String)> = vec![("res://".into(), String::new())];
    let mut acc = String::new();
    for seg in cur_dir.split('/').filter(|s| !s.is_empty()) {
        if !acc.is_empty() {
            acc.push('/');
        }
        acc.push_str(seg);
        all.push((seg.to_string(), acc.clone()));
    }

    if all.len() <= 1 {
        return all;
    }

    // Reserve space for a leading `… > ` indicator whenever earlier crumbs may be elided.
    let mut start = all.len() - 1;
    let mut used = all[start].0.chars().count();
    while start > 0 {
        let prev_len = all[start - 1].0.chars().count();
        let ellipsis_reserve = if start - 1 > 0 { 3 } else { 0 };
        if used + 2 + prev_len + ellipsis_reserve <= max_chars {
            used += 2 + prev_len;
            start -= 1;
        } else {
            break;
        }
    }

    let mut out = Vec::with_capacity(all.len() - start + usize::from(start > 0));
    if start > 0 {
        out.push(("…".into(), all[start - 1].1.clone()));
    }
    out.extend(all.into_iter().skip(start));
    out
}

/// Activates the default action for a project entry (on double-click or Enter).
fn activate_entry(store: &Entity<EditorStore>, entry: &ProjectDirEntry, cx: &mut App) {
    let ext_low = entry.ext.to_ascii_lowercase();
    if entry.is_dir {
        let rel = entry.rel_path.clone();
        store.update(cx, |s, cx| s.open_project_dir(rel, cx));
    } else if ext_low == ".mmap" {
        let res = entry.res_path.clone();
        store.update(cx, |s, cx| {
            s.open_map_res(&res, cx);
        });
    } else if ext_low == ".uxml" {
        let res = entry.res_path.clone();
        store.update(cx, |s, cx| s.open_in_ui_builder(&res, cx));
        open_or_focus_ui_builder(store.clone(), cx);
    } else if ext_low == ".minput" {
        let res = entry.res_path.clone();
        store.update(cx, |s, cx| s.open_in_input_actions(&res, cx));
        open_or_focus_input_actions(store.clone(), cx);
    } else if ext_low == ".manim" {
        let res = entry.res_path.clone();
        store.update(cx, |s, cx| s.open_in_animator(&res, cx));
        open_or_focus_animator(store.clone(), cx);
    } else if ext_low == ".masset" {
        let res = entry.res_path.clone();
        store.update(cx, |s, cx| s.select_asset(&res, cx));
    } else if matches!(ext_low.as_str(), ".obj" | ".glb" | ".gltf" | ".fbx" | ".dae") {
        let res = entry.res_path.clone();
        store.update(cx, |s, cx| s.import_model(&res, cx));
    } else {
        let rel = entry.rel_path.clone();
        store.update(cx, |s, _| s.open_in_external_editor(&rel));
    }
}

/// Builds the "+ New" menu shared by the toolbar dropdown and folder context menu.
fn populate_create_menu(
    menu: PopupMenu,
    panel: Entity<ProjectBrowserPanel>,
    store: Entity<EditorStore>,
    cur_dir: String,
    window: &mut Window,
    cx: &mut Context<PopupMenu>,
) -> PopupMenu {
    let p_folder = panel.clone();
    let p_map = panel.clone();
    let p_scripts = panel.clone();

    let s_ui = store.clone();
    let d_ui = cur_dir.clone();
    let s_assets = store.clone();
    let d_assets = cur_dir.clone();
    let s_inp = store.clone();
    let d_inp = cur_dir.clone();
    let s_anim = store.clone();
    let d_anim = cur_dir;

    menu.min_w(px(210.0))
        .item(
            PopupMenuItem::new("New Folder…")
                .icon(menu_icon(icons::FOLDER_PLUS))
                .on_click(move |_, window, cx| {
                    p_folder.update(cx, |p, cx| p.start_prompt(PromptKind::Folder, window, cx));
                }),
        )
        .item(
            PopupMenuItem::new("New Map…")
                .icon(menu_icon(icons::MAP))
                .on_click(move |_, window, cx| {
                    p_map.update(cx, |p, cx| p.start_prompt(PromptKind::Map, window, cx));
                }),
        )
        .separator()
        .submenu_with_icon(
            Some(menu_icon(icons::LAYOUT_TEMPLATE)),
            "UI Toolkit",
            window,
            cx,
            move |sub, _, _| {
                let s1 = s_ui.clone();
                let d1 = d_ui.clone();
                let s2 = s_ui.clone();
                let d2 = d_ui.clone();
                let s3 = s_ui.clone();
                let d3 = d_ui.clone();
                sub.item(
                    PopupMenuItem::new("UI Document (.uxml)")
                        .icon(menu_icon(icons::LAYOUT_TEMPLATE))
                        .on_click(move |_, _, cx| {
                            s1.update(cx, |s, cx| s.create_ui_file(&d1, "uxml", cx));
                        }),
                )
                .item(
                    PopupMenuItem::new("Style Sheet (.uss)")
                        .icon(menu_icon(icons::CODE))
                        .on_click(move |_, _, cx| {
                            s2.update(cx, |s, cx| s.create_ui_file(&d2, "uss", cx));
                        }),
                )
                .item(
                    PopupMenuItem::new("Panel Settings (.masset)")
                        .icon(menu_icon(icons::COMPONENT))
                        .on_click(move |_, _, cx| {
                            s3.update(cx, |s, cx| s.create_asset(&d3, "PanelSettings", cx));
                        }),
                )
            },
        )
        .submenu_with_icon(
            Some(menu_icon(icons::COMPONENT)),
            "Assets",
            window,
            cx,
            move |sub, _, _| {
                let s1 = s_assets.clone();
                let d1 = d_assets.clone();
                let s2 = s_assets.clone();
                let d2 = d_assets.clone();
                sub.item(
                    PopupMenuItem::new("Material (.masset)")
                        .icon(menu_icon(icons::COMPONENT))
                        .on_click(move |_, _, cx| {
                            s1.update(cx, |s, cx| s.create_asset(&d1, "Material", cx));
                        }),
                )
                .item(
                    PopupMenuItem::new("Physics Material (.masset)")
                        .icon(menu_icon(icons::COMPONENT))
                        .on_click(move |_, _, cx| {
                            s2.update(cx, |s, cx| s.create_asset(&d2, "PhysicsMaterial", cx));
                        }),
                )
            },
        )
        .item(
            PopupMenuItem::new("Input Actions (.minput)")
                .icon(menu_icon(icons::GAMEPAD))
                .on_click(move |_, _, cx| {
                    s_inp.update(cx, |s, cx| s.create_input_actions_file(&d_inp, cx));
                }),
        )
        .item(
            PopupMenuItem::new("Animator Controller (.manim)")
                .icon(menu_icon(icons::WORKFLOW))
                .on_click(move |_, _, cx| {
                    s_anim.update(cx, |s, cx| s.create_animator_file(&d_anim, cx));
                }),
        )
        .separator()
        .submenu_with_icon(
            Some(menu_icon(icons::FILE_CODE)),
            "C++ Script",
            window,
            cx,
            move |sub, _, _| {
                let p1 = p_scripts.clone();
                let p2 = p_scripts.clone();
                let p3 = p_scripts.clone();
                sub.item(
                    PopupMenuItem::new("Behaviour…")
                        .icon(menu_icon(icons::FILE_CODE))
                        .on_click(move |_, window, cx| {
                            p1.update(cx, |p, cx| p.start_prompt(PromptKind::Script(0), window, cx));
                        }),
                )
                .item(
                    PopupMenuItem::new("System…")
                        .icon(menu_icon(icons::FILE_CODE))
                        .on_click(move |_, window, cx| {
                            p2.update(cx, |p, cx| p.start_prompt(PromptKind::Script(1), window, cx));
                        }),
                )
                .item(
                    PopupMenuItem::new("Editor System…")
                        .icon(menu_icon(icons::FILE_CODE))
                        .on_click(move |_, window, cx| {
                            p3.update(cx, |p, cx| p.start_prompt(PromptKind::Script(2), window, cx));
                        }),
                )
            },
        )
}

/// Builds the per-entry File Actions menu (shared by the `⋯` button and right-click context menu).
fn populate_entry_menu(mut menu: PopupMenu, store: Entity<EditorStore>, entry: ProjectDirEntry) -> PopupMenu {
    let ext_low = entry.ext.to_ascii_lowercase();
    let is_dir = entry.is_dir;
    let rel = entry.rel_path.clone();
    let res = entry.res_path.clone();

    menu = menu.min_w(px(200.0));

    if is_dir {
        let st = store.clone();
        let r = rel.clone();
        menu = menu.item(
            PopupMenuItem::new("Open Folder")
                .icon(menu_icon(icons::FOLDER_OPEN))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| s.open_project_dir(r.clone(), cx));
                }),
        );
    } else if ext_low == ".mmap" {
        let st = store.clone();
        let rp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Open Map")
                .icon(menu_icon(icons::MAP))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| {
                        s.open_map_res(&rp, cx);
                    });
                }),
        );
    } else if ext_low == ".uxml" {
        let st = store.clone();
        let rp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Open in UI Builder")
                .icon(menu_icon(icons::LAYOUT_TEMPLATE))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| s.open_in_ui_builder(&rp, cx));
                    open_or_focus_ui_builder(st.clone(), cx);
                }),
        );
    } else if ext_low == ".minput" {
        let st = store.clone();
        let rp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Open in Input Actions")
                .icon(menu_icon(icons::GAMEPAD))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| s.open_in_input_actions(&rp, cx));
                    open_or_focus_input_actions(st.clone(), cx);
                }),
        );
    } else if ext_low == ".manim" {
        let st = store.clone();
        let rp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Open in Animator")
                .icon(menu_icon(icons::WORKFLOW))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| s.open_in_animator(&rp, cx));
                    open_or_focus_animator(st.clone(), cx);
                }),
        );
    } else if ext_low == ".masset" {
        let st = store.clone();
        let rp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Inspect Asset")
                .icon(menu_icon(icons::SLIDERS))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| s.select_asset(&rp, cx));
                }),
        );
    } else if matches!(ext_low.as_str(), ".obj" | ".glb" | ".gltf" | ".fbx" | ".dae") {
        let st = store.clone();
        let rp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Import into Scene")
                .icon(menu_icon(icons::BOX))
                .on_click(move |_, _, cx| {
                    st.update(cx, |s, cx| s.import_model(&rp, cx));
                }),
        );
    }

    if ext_low != ".masset" {
        let st_insp = store.clone();
        let rp_insp = res.clone();
        menu = menu.item(
            PopupMenuItem::new("Inspect")
                .icon(menu_icon(icons::INFO))
                .on_click(move |_, _, cx| {
                    st_insp.update(cx, |s, cx| s.select_asset(&rp_insp, cx));
                }),
        );
    }

    if !is_dir {
        let st_ext = store.clone();
        let rel_ext = rel.clone();
        menu = menu.separator().item(
            PopupMenuItem::new("Open in External Editor")
                .icon(menu_icon(icons::EXTERNAL_LINK))
                .on_click(move |_, _, cx| {
                    st_ext.update(cx, |s, _| s.open_in_external_editor(&rel_ext));
                }),
        );
    }

    let st_rev = store.clone();
    let rel_rev = rel.clone();
    menu = menu.item(
        PopupMenuItem::new("Reveal in File Manager")
            .icon(menu_icon(icons::FOLDER_OPEN))
            .on_click(move |_, _, cx| {
                st_rev.update(cx, |s, _| s.reveal_in_os(&rel_rev));
            }),
    );

    let res_copy = res.clone();
    menu = menu.item(
        PopupMenuItem::new("Copy res:// Path")
            .icon(menu_icon(icons::COPY))
            .on_click(move |_, _, cx| {
                cx.write_to_clipboard(ClipboardItem::new_string(res_copy.clone()));
            }),
    );

    let st_del = store;
    let rel_del = rel;
    menu.separator().item(
        PopupMenuItem::new("Delete")
            .icon(menu_icon(icons::TRASH))
            .on_click(move |_, _, cx| {
                st_del.update(cx, |s, cx| s.delete_project_path(&rel_del, cx));
            }),
    )
}

impl Render for ProjectBrowserPanel {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let store_ref = self.store.read(cx);
        let cur_dir = store_ref.project_dir.clone();
        let selected_asset = store_ref.state.selected_asset.clone();
        let all_entries = store_ref.project_entries.clone();
        let filter_q = self.search_input.read(cx).value().trim().to_string();
        let entries: Vec<_> = if filter_q.is_empty() {
            all_entries
        } else {
            self.store
                .update(cx, |s, _| s.search_project_files(&filter_q))
        };
        let entries_for_keys = entries.clone();
        let parent_for_keys = if cur_dir.is_empty() {
            None
        } else {
            Some(
                std::path::Path::new(&cur_dir)
                    .parent()
                    .map(|p| p.to_string_lossy().into_owned())
                    .unwrap_or_default(),
            )
        };

        let parent_dir = if cur_dir.is_empty() {
            None
        } else {
            let p = std::path::Path::new(&cur_dir)
                .parent()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default();
            Some(p)
        };

        let crumbs = visible_breadcrumbs(&cur_dir, 20);
        let last_ix = crumbs.len() - 1;

        let panel_for_new = cx.entity().clone();
        let store_for_new = self.store.clone();
        let dir_for_new = cur_dir.clone();

        let panel_for_ctx = cx.entity().clone();
        let store_for_ctx = self.store.clone();
        let dir_for_ctx = cur_dir.clone();

        let prompt_label = match self.prompt_kind {
            Some(PromptKind::Folder) => Some("New Folder:"),
            Some(PromptKind::Map) => Some("New Map:"),
            Some(PromptKind::Script(0)) => Some("New Behaviour class:"),
            Some(PromptKind::Script(1)) => Some("New System class:"),
            Some(PromptKind::Script(_)) => Some("New Editor System class:"),
            None => None,
        };

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            .on_key_down(cx.listener(move |this, ev: &KeyDownEvent, window, cx| {
                // Do not intercept keys while typing in search or prompt inputs.
                if this.prompt_kind.is_some()
                    || this.search_input.focus_handle(cx).is_focused(window)
                {
                    return;
                }
                let key = ev.keystroke.key.as_str();
                if entries_for_keys.is_empty() {
                    if key == "backspace"
                        && let Some(parent) = parent_for_keys.clone()
                    {
                        this.store
                            .update(cx, |s, cx| s.open_project_dir(parent, cx));
                    }
                    return;
                }
                let cur_sel = this.store.read(cx).state.selected_asset.clone();
                let cur_ix = entries_for_keys
                    .iter()
                    .position(|e| e.res_path == cur_sel);
                match key {
                    "down" => {
                        let next_ix = match cur_ix {
                            Some(i) => (i + 1).min(entries_for_keys.len() - 1),
                            None => 0,
                        };
                        let rp = entries_for_keys[next_ix].res_path.clone();
                        this.store.update(cx, |s, cx| s.select_asset(&rp, cx));
                    }
                    "up" => {
                        let prev_ix = match cur_ix {
                            Some(i) => i.saturating_sub(1),
                            None => entries_for_keys.len() - 1,
                        };
                        let rp = entries_for_keys[prev_ix].res_path.clone();
                        this.store.update(cx, |s, cx| s.select_asset(&rp, cx));
                    }
                    "enter" => {
                        if let Some(i) = cur_ix {
                            activate_entry(&this.store, &entries_for_keys[i], cx);
                        }
                    }
                    "backspace" => {
                        if let Some(parent) = parent_for_keys.clone() {
                            this.store
                                .update(cx, |s, cx| s.open_project_dir(parent, cx));
                        }
                    }
                    _ => {}
                }
            }))
            // Row 1: Up button + breadcrumbs + "+ New ▾" floating dropdown
            .child(
                panel_toolbar()
                    .justify_between()
                    .gap(px(6.0))
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .overflow_hidden()
                            .flex()
                            .items_center()
                            .gap(px(2.0))
                            .child(
                                icon_btn("proj-up", icons::CORNER_LEFT_UP, "Parent folder")
                                    .flex_none()
                                    .when(parent_dir.is_none(), |s| s.opacity(0.35))
                                    .when_some(parent_dir, |el, parent| {
                                        el.on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.open_project_dir(parent.clone(), cx)
                                            });
                                        }))
                                    }),
                            )
                            .child(div().w(px(2.0)).flex_none())
                            .children(crumbs.into_iter().enumerate().map(|(ix, (label, rel))| {
                                let is_last = ix == last_ix;
                                div()
                                    .when(is_last, |s| s.flex_1().min_w_0())
                                    .when(!is_last, |s| s.flex_none())
                                    .flex()
                                    .items_center()
                                    .gap(px(1.0))
                                    .when(ix > 0, |s| {
                                        s.child(icon(
                                            icons::CHEVRON_RIGHT,
                                            11.0,
                                            theme::text_disabled(),
                                        ))
                                    })
                                    .child(
                                        div()
                                            .id(("crumb", ix))
                                            .px(px(4.0))
                                            .h(px(22.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .flex()
                                            .items_center()
                                            .when(is_last, |s| s.flex_1().min_w_0())
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .when(is_last, |s| s.text_color(theme::text_primary()))
                                            .when(!is_last, |s| {
                                                s.text_color(theme::text_muted())
                                                    .cursor_pointer()
                                                    .hover(|s| {
                                                        s.bg(theme::bg_elevated())
                                                            .text_color(theme::text_primary())
                                                    })
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.open_project_dir(rel.clone(), cx)
                                                        });
                                                    }))
                                            })
                                            .child(
                                                div()
                                                    .when(is_last, |s| s.min_w_0().truncate())
                                                    .child(label),
                                            ),
                                    )
                            })),
                    )
                    .child(
                        div().flex_none().child(
                            Button::new("proj-new-dd")
                                .outline()
                                .xsmall()
                                .icon(menu_icon(icons::PLUS))
                                .label("New")
                                .dropdown_caret(true)
                                .dropdown_menu_with_anchor(
                                    Corner::TopRight,
                                    move |menu, window, cx| {
                                        populate_create_menu(
                                            menu,
                                            panel_for_new.clone(),
                                            store_for_new.clone(),
                                            dir_for_new.clone(),
                                            window,
                                            cx,
                                        )
                                    },
                                ),
                        ),
                    ),
            )
            // Row 2: Full-width search filter (fits cleanly in the left sidebar dock)
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .px(px(8.0))
                    .py(px(5.0))
                    .bg(theme::bg_chrome())
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .child(Input::new(&self.search_input).small().h(px(28.0))),
                    ),
            )
            // Compact name prompt bar (only shown when New Folder / New Map / New Script is chosen)
            .when_some(prompt_label, |el, lbl| {
                el.child(
                    div()
                        .w_full()
                        .flex_none()
                        .px(px(8.0))
                        .py(px(6.0))
                        .gap(px(5.0))
                        .bg(theme::bg_chrome())
                        .border_b_1()
                        .border_color(theme::border_subtle())
                        .flex()
                        .flex_col()
                        .child(
                            div()
                                .w_full()
                                .flex()
                                .items_center()
                                .justify_between()
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_SM))
                                        .text_color(theme::text_secondary())
                                        .child(lbl),
                                )
                                .child(
                                    icon_btn("prompt-cancel", icons::CLOSE, "Cancel").on_click(
                                        cx.listener(|this, _, _, cx| {
                                            this.prompt_kind = None;
                                            cx.notify();
                                        }),
                                    ),
                                ),
                        )
                        .child(
                            div()
                                .w_full()
                                .flex()
                                .items_center()
                                .gap(px(6.0))
                                .child(
                                    div()
                                        .flex_1()
                                        .min_w_0()
                                        .child(Input::new(&self.prompt_input).small().h(px(28.0))),
                                )
                                .child(
                                    div().flex_none().child(
                                        Button::new("prompt-ok")
                                            .outline()
                                            .xsmall()
                                            .label("Create")
                                            .on_click(cx.listener(|this, _, window, cx| {
                                                this.commit_prompt(window, cx);
                                            })),
                                    ),
                                ),
                        ),
                )
            })
            // File rows (empty space / empty folder right-click opens Create menu; row right-click opens File Actions)
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .w_full()
                    .flex()
                    .flex_col()
                    .child(if entries.is_empty() {
                        div()
                            .id("proj-empty-ctx")
                            .flex_1()
                            .w_full()
                            .flex()
                            .flex_col()
                            .child(
                                div()
                                    .flex_1()
                                    .w_full()
                                    .flex()
                                    .flex_col()
                                    .context_menu(move |menu, window, cx| {
                                        populate_create_menu(
                                            menu,
                                            panel_for_ctx.clone(),
                                            store_for_ctx.clone(),
                                            dir_for_ctx.clone(),
                                            window,
                                            cx,
                                        )
                                    })
                                    .child(theme::empty_state(
                                        icons::FOLDER_OPEN,
                                        "Empty folder",
                                        "Use + New or right-click here to create assets",
                                    )),
                            )
                            .into_any_element()
                    } else {
                        div()
                            .id("project-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .p(px(4.0))
                            .flex()
                            .flex_col()
                            .children(entries.into_iter().enumerate().map(|(ix, entry)| {
                                let is_dir = entry.is_dir;
                                let is_selected =
                                    !selected_asset.is_empty() && selected_asset == entry.res_path;
                                let rel = entry.rel_path.clone();
                                let res = entry.res_path.clone();
                                let ext_low = entry.ext.to_ascii_lowercase();
                                let is_map = ext_low == ".mmap";
                                let is_uxml = ext_low == ".uxml";
                                let is_minput = ext_low == ".minput";
                                let is_manim = ext_low == ".manim";
                                let (glyph, tint) = entry_glyph(is_dir, &entry.ext);
                                let ext_label = entry.ext.trim_start_matches('.').to_lowercase();

                                let entry_for_click = entry.clone();
                                let entry_for_dd = entry.clone();
                                let entry_for_ctx = entry.clone();
                                let store_dd = self.store.clone();
                                let store_ctx = self.store.clone();

                                // Uniquely-keyed wrapper ensures each row's ContextMenu has its own GlobalElementId.
                                div()
                                    .id(("proj-row-wrap", ix))
                                    .w_full()
                                    .flex_none()
                                    .child(
                                        div()
                                            .w_full()
                                            .flex_none()
                                            .h(px(28.0))
                                            .pr(px(4.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .border_1()
                                            .flex()
                                            .items_center()
                                            .when(is_selected, |s| {
                                                s.bg(theme::bg_selected())
                                                    .border_color(theme::accent())
                                            })
                                            .when(!is_selected, |s| {
                                                s.border_color(gpui::transparent_black())
                                                    .hover(|s| s.bg(theme::bg_elevated()))
                                            })
                                            .context_menu(move |menu, _, _| {
                                                populate_entry_menu(
                                                    menu,
                                                    store_ctx.clone(),
                                                    entry_for_ctx.clone(),
                                                )
                                            })
                                            .child(
                                                div()
                                                    .id(("proj-item", ix))
                                                    .flex_1()
                                                    .min_w_0()
                                                    .h_full()
                                                    .px(px(8.0))
                                                    .gap(px(8.0))
                                                    .flex()
                                                    .items_center()
                                                    .cursor_pointer()
                                                    .on_click(cx.listener(
                                                        move |this, ev: &ClickEvent, window, cx| {
                                                            this.focus_handle.focus(window);
                                                            if entry_for_click.is_dir {
                                                                if ev.click_count() == 1 {
                                                                    activate_entry(
                                                                        &this.store,
                                                                        &entry_for_click,
                                                                        cx,
                                                                    );
                                                                }
                                                            } else if ev.click_count() >= 2 {
                                                                activate_entry(
                                                                    &this.store,
                                                                    &entry_for_click,
                                                                    cx,
                                                                );
                                                            } else {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.select_asset(&res, cx)
                                                                });
                                                            }
                                                        },
                                                    ))
                                                    .child(icon(
                                                        glyph,
                                                        14.0,
                                                        if is_selected {
                                                            theme::text_primary()
                                                        } else {
                                                            tint
                                                        },
                                                    ))
                                                    .child(
                                                        div()
                                                            .flex_1()
                                                            .min_w_0()
                                                            .truncate()
                                                            .text_size(px(theme::TEXT_SM + 0.5))
                                                            .when(is_selected, |s| {
                                                                s.font_weight(FontWeight::MEDIUM)
                                                            })
                                                            .text_color(
                                                                if is_selected
                                                                    || is_dir
                                                                    || is_map
                                                                    || is_uxml
                                                                    || is_minput
                                                                    || is_manim
                                                                {
                                                                    theme::text_primary()
                                                                } else {
                                                                    theme::text_secondary()
                                                                },
                                                            )
                                                            .child(entry.name),
                                                    )
                                                    .map(|s| {
                                                        if is_map {
                                                            s.child(accent_badge("map"))
                                                        } else if is_uxml {
                                                            s.child(accent_badge("UI Builder"))
                                                        } else if is_minput {
                                                            s.child(accent_badge("Input"))
                                                        } else if is_manim {
                                                            s.child(accent_badge("Animator"))
                                                        } else if is_dir {
                                                            let rel_open = rel.clone();
                                                            s.child(
                                                                div()
                                                                    .id(("proj-dir-go", ix))
                                                                    .size(px(18.0))
                                                                    .rounded(px(theme::RADIUS_SM))
                                                                    .flex()
                                                                    .items_center()
                                                                    .justify_center()
                                                                    .hover(|s| {
                                                                        s.bg(theme::bg_hover())
                                                                    })
                                                                    .on_click(cx.listener(
                                                                        move |this, _, _, cx| {
                                                                            cx.stop_propagation();
                                                                            this.store.update(
                                                                                cx,
                                                                                |s, cx| {
                                                                                    s.open_project_dir(
                                                                                        rel_open
                                                                                            .clone(),
                                                                                        cx,
                                                                                    )
                                                                                },
                                                                            );
                                                                        },
                                                                    ))
                                                                    .child(icon(
                                                                        icons::CHEVRON_RIGHT,
                                                                        12.0,
                                                                        theme::text_disabled(),
                                                                    )),
                                                            )
                                                        } else if !ext_label.is_empty() {
                                                            s.child(meta_text(ext_label))
                                                        } else {
                                                            s
                                                        }
                                                    }),
                                            )
                                            // Per-file Actions dropdown (`⋯`)
                                            .child(
                                                Button::new(("proj-act-dd", ix))
                                                    .ghost()
                                                    .xsmall()
                                                    .icon(menu_icon(icons::ELLIPSIS))
                                                    .dropdown_menu_with_anchor(
                                                        Corner::TopRight,
                                                        move |menu, _, _| {
                                                            populate_entry_menu(
                                                                menu,
                                                                store_dd.clone(),
                                                                entry_for_dd.clone(),
                                                            )
                                                        },
                                                    ),
                                            ),
                                    )
                            }))
                            // Empty space below file rows: right-click opens folder Create menu without overlapping rows
                            .child(
                                div()
                                    .id("proj-bg-ctx")
                                    .flex_1()
                                    .min_h(px(32.0))
                                    .w_full()
                                    .child(div().size_full().context_menu(
                                        move |menu, window, cx| {
                                            populate_create_menu(
                                                menu,
                                                panel_for_ctx.clone(),
                                                store_for_ctx.clone(),
                                                dir_for_ctx.clone(),
                                                window,
                                                cx,
                                            )
                                        },
                                    )),
                            )
                            .into_any_element()
                    }),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn breadcrumbs_keep_latest_folders_for_long_paths() {
        assert_eq!(visible_breadcrumbs("", 20), vec![("res://".into(), "".into())]);
        assert_eq!(
            visible_breadcrumbs("Builds", 20),
            vec![("res://".into(), "".into()), ("Builds".into(), "Builds".into())]
        );
        assert_eq!(
            visible_breadcrumbs("Builds/WrenchingSpace", 20),
            vec![
                ("…".into(), "Builds".into()),
                ("WrenchingSpace".into(), "Builds/WrenchingSpace".into()),
            ]
        );
        assert_eq!(
            visible_breadcrumbs("Builds/WrenchingSpace.app/Contents/MacOS", 20),
            vec![
                ("…".into(), "Builds/WrenchingSpace.app".into()),
                ("Contents".into(), "Builds/WrenchingSpace.app/Contents".into()),
                (
                    "MacOS".into(),
                    "Builds/WrenchingSpace.app/Contents/MacOS".into()
                ),
            ]
        );
    }
}
