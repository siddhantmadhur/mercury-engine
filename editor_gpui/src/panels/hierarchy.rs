// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Scene Hierarchy panel: search filter, floating "+ Add ▾" GameObject
//! dropdown with categorized submenus, collapsible tree nodes, and per-node
//! right-click context menu.

use crate::store::EditorStore;
use crate::theme::{
    self, icon, icon_btn, icons, menu_icon, meta_text, panel_title, panel_toolbar,
};
use gpui::{
    App, AppContext, Context, Entity, EventEmitter, FocusHandle, Focusable, InteractiveElement,
    IntoElement, ParentElement, Render, StatefulInteractiveElement, Styled, Window, div,
    prelude::FluentBuilder as _, px,
};
use gpui_component::Sizable as _;
use gpui_component::button::Button;
use gpui_component::dock::{Panel, PanelEvent};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::menu::{ContextMenuExt as _, DropdownMenu as _, PopupMenu, PopupMenuItem};
use std::collections::HashSet;

pub struct HierarchyPanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    search_input: Entity<InputState>,
    collapsed: HashSet<u64>,
    last_key: (bool, u64, u64, u64),
}

impl EventEmitter<PanelEvent> for HierarchyPanel {}

impl Focusable for HierarchyPanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for HierarchyPanel {
    fn panel_name(&self) -> &'static str {
        "Hierarchy"
    }

    fn title(&mut self, _window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        panel_title(icons::LIST_TREE, "Hierarchy")
    }

    fn title_suffix(
        &mut self,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Option<impl IntoElement> {
        let count = self.store.read(cx).hierarchy.len();
        Some(meta_text(format!("{count}")))
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

/// Categorized GameObject creation menu (shared by "+ Add ▾" and right-click "Add Child ▸").
fn populate_create_object_menu(
    menu: PopupMenu,
    store: Entity<EditorStore>,
    parent_uid: Option<u64>,
    window: &mut Window,
    cx: &mut Context<PopupMenu>,
) -> PopupMenu {
    let mk_item = |label: &'static str, icon_path: &'static str, preset_id: i32| {
        let st = store.clone();
        PopupMenuItem::new(label)
            .icon(menu_icon(icon_path))
            .on_click(move |_, _, cx| {
                st.update(cx, |s, cx| {
                    if let Some(uid) = parent_uid {
                        s.select_uid(uid, cx);
                    }
                    s.create_preset(preset_id, cx);
                });
            })
    };

    let st_3d = store.clone();
    let st_light = store.clone();
    let mk_in_sub = move |st: &Entity<EditorStore>, label: &'static str, icon_path: &'static str, pid: i32| {
        let st = st.clone();
        PopupMenuItem::new(label)
            .icon(menu_icon(icon_path))
            .on_click(move |_, _, cx| {
                st.update(cx, |s, cx| {
                    if let Some(uid) = parent_uid {
                        s.select_uid(uid, cx);
                    }
                    s.create_preset(pid, cx);
                });
            })
    };

    menu.min_w(px(190.0))
        .item(mk_item("Empty Object", icons::BOX, 0))
        .separator()
        .submenu_with_icon(
            Some(menu_icon(icons::BOX)),
            "3D Object",
            window,
            cx,
            move |sub, _, _| {
                sub.item(mk_in_sub(&st_3d, "Cube", icons::BOX, 1))
                    .item(mk_in_sub(&st_3d, "Sphere", icons::CIRCLE, 2))
                    .item(mk_in_sub(&st_3d, "Capsule", icons::CYLINDER, 3))
                    .item(mk_in_sub(&st_3d, "Cylinder", icons::CYLINDER, 4))
                    .item(mk_in_sub(&st_3d, "Plane", icons::LAYOUT_GRID, 5))
                    .item(mk_in_sub(&st_3d, "Quad", icons::LAYOUT_GRID, 6))
            },
        )
        .item(mk_item("Sprite (2D)", icons::IMAGE, 7))
        .submenu_with_icon(
            Some(menu_icon(icons::SUN)),
            "Light",
            window,
            cx,
            move |sub, _, _| {
                sub.item(mk_in_sub(&st_light, "Directional Light", icons::SUN, 8))
                    .item(mk_in_sub(&st_light, "Point Light", icons::SUN, 10))
                    .item(mk_in_sub(&st_light, "Area Light", icons::SUN, 11))
                    .item(mk_in_sub(&st_light, "Light Probe Volume", icons::SUN, 12))
            },
        )
        .item(mk_item("Camera", icons::CAMERA, 9))
}

impl HierarchyPanel {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let key = (
                s.state.has_project,
                s.state.hierarchy_revision,
                s.state.selection_revision,
                s.state.selected_uid,
            );
            if key != this.last_key {
                this.last_key = key;
                cx.notify();
            }
        })
        .detach();
        let search_input = cx.new(|cx| InputState::new(window, cx).placeholder("Filter scene…"));
        cx.subscribe_in(&search_input, window, |_, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                cx.notify();
            }
        })
        .detach();
        Self {
            store,
            focus_handle: cx.focus_handle(),
            search_input,
            collapsed: HashSet::new(),
            last_key: (false, u64::MAX, u64::MAX, u64::MAX),
        }
    }
}

impl Render for HierarchyPanel {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let store_ref = self.store.read(cx);
        let selected_uid = store_ref.state.selected_uid;
        let has_selection = selected_uid != 0;
        let all_nodes = store_ref.hierarchy.clone();
        let filter_q = self.search_input.read(cx).value().to_lowercase();

        // Ancestor-preserving search filter (keeps parent hierarchy visible when a child matches)
        let matching_uids: HashSet<u64> = if filter_q.is_empty() {
            HashSet::new()
        } else {
            let parent_map: std::collections::HashMap<u64, u64> = all_nodes
                .iter()
                .map(|n| (n.uid, n.parent_uid))
                .collect();
            let mut keep = HashSet::new();
            for n in &all_nodes {
                if n.name.to_lowercase().contains(&filter_q) {
                    let mut cur = n.uid;
                    while cur != 0 && keep.insert(cur) {
                        cur = parent_map.get(&cur).copied().unwrap_or(0);
                    }
                }
            }
            keep
        };

        let mut visible = Vec::with_capacity(all_nodes.len());
        let mut hidden_depth: Option<usize> = None;
        for node in all_nodes {
            if !filter_q.is_empty() {
                if matching_uids.contains(&node.uid) {
                    visible.push(node);
                }
                continue;
            }
            if let Some(hd) = hidden_depth {
                if node.depth > hd {
                    continue;
                } else {
                    hidden_depth = None;
                }
            }
            if node.has_children && self.collapsed.contains(&node.uid) {
                hidden_depth = Some(node.depth);
            }
            visible.push(node);
        }

        let store_add = self.store.clone();
        let store_empty_ctx = self.store.clone();
        let store_spacer_ctx = self.store.clone();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            .child(
                panel_toolbar()
                    .justify_between()
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .items_center()
                            .gap(px(4.0))
                            .child(
                                Button::new("hier-add-dd")
                                    .outline()
                                    .xsmall()
                                    .icon(menu_icon(icons::PLUS))
                                    .label("Add")
                                    .dropdown_caret(true)
                                    .dropdown_menu(move |menu, window, cx| {
                                        populate_create_object_menu(
                                            menu,
                                            store_add.clone(),
                                            None,
                                            window,
                                            cx,
                                        )
                                    }),
                            )
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .child(Input::new(&self.search_input).small().h(px(28.0))),
                            ),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(2.0))
                            .when(!has_selection, |s| s.opacity(0.4))
                            .child(
                                icon_btn(
                                    "dup-node",
                                    icons::COPY,
                                    theme::shortcut_label("Duplicate  ⌘D", "Duplicate  Ctrl+D"),
                                )
                                .on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| s.duplicate_selected(cx));
                                }),
                            ))
                            .child(icon_btn("del-node", icons::TRASH, "Delete").on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| s.delete_selected(cx));
                                }),
                            )),
                    ),
            )
            .child(if visible.is_empty() {
                div()
                    .id("hier-empty-ctx")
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
                                populate_create_object_menu(
                                    menu,
                                    store_empty_ctx.clone(),
                                    None,
                                    window,
                                    cx,
                                )
                            })
                            .child(theme::empty_state(
                                icons::LIST_TREE,
                                "Empty scene",
                                "Use + Add or right-click here to create an object",
                            )),
                    )
                    .into_any_element()
            } else {
                div()
                    .id("hierarchy-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(4.0))
                    .flex()
                    .flex_col()
                    .children(visible.into_iter().map(|node| {
                        let is_selected = node.uid == selected_uid;
                        let uid = node.uid;
                        let is_collapsed = self.collapsed.contains(&uid);
                        let indent = (node.depth as f32) * 14.0 + 4.0;
                        let name_color = if !node.active {
                            theme::text_disabled()
                        } else if is_selected || node.depth <= 1 {
                            theme::text_primary()
                        } else {
                            theme::text_secondary()
                        };
                        let glyph_color = if is_selected {
                            theme::text_primary()
                        } else {
                            theme::text_muted()
                        };
                        let st_ctx = self.store.clone();
                        // Wrap in a uniquely-keyed parent so each row's ContextMenu gets its own GlobalElementId.
                        div()
                            .id(("hier-ctx-wrap", uid))
                            .w_full()
                            .flex_none()
                            .child(
                                div()
                                    .id(("hier-row", uid))
                                    .w_full()
                                    .flex_none()
                                    .h(px(26.0))
                                    .pl(px(indent))
                                    .pr(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .border_1()
                                    .flex()
                                    .items_center()
                                    .gap(px(4.0))
                                    .when(is_selected, |s| {
                                        s.bg(theme::bg_selected())
                                            .border_color(theme::accent())
                                    })
                                    .when(!is_selected, |s| {
                                        s.border_color(gpui::transparent_black())
                                            .hover(|s| s.bg(theme::bg_elevated()))
                                    })
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.select_uid(uid, cx));
                                    }))
                                    .context_menu(move |menu, window, cx| {
                                        let st_child = st_ctx.clone();
                                        let st_dup = st_ctx.clone();
                                        let st_del = st_ctx.clone();
                                        menu.min_w(px(180.0))
                                            .submenu_with_icon(
                                                Some(menu_icon(icons::PLUS)),
                                                "Add Child",
                                                window,
                                                cx,
                                                move |sub, window, cx| {
                                                    populate_create_object_menu(
                                                        sub,
                                                        st_child.clone(),
                                                        Some(uid),
                                                        window,
                                                        cx,
                                                    )
                                                },
                                            )
                                            .separator()
                                            .item(
                                                PopupMenuItem::new("Duplicate")
                                                    .icon(menu_icon(icons::COPY))
                                                    .on_click(move |_, _, cx| {
                                                        st_dup.update(cx, |s, cx| {
                                                            s.select_uid(uid, cx);
                                                            s.duplicate_selected(cx);
                                                        });
                                                    }),
                                            )
                                            .item(
                                                PopupMenuItem::new("Delete")
                                                    .icon(menu_icon(icons::TRASH))
                                                    .on_click(move |_, _, cx| {
                                                        st_del.update(cx, |s, cx| {
                                                            s.select_uid(uid, cx);
                                                            s.delete_selected(cx);
                                                        });
                                                    }),
                                            )
                                    })
                                    .child(
                                        div()
                                            .id(("hier-fold", uid))
                                            .flex_none()
                                            .w(px(14.0))
                                            .h(px(18.0))
                                            .flex()
                                            .items_center()
                                            .justify_center()
                                            .when(node.has_children, |s| {
                                                s.child(icon(
                                                    if is_collapsed {
                                                        icons::CHEVRON_RIGHT
                                                    } else {
                                                        icons::CHEVRON_DOWN
                                                    },
                                                    11.0,
                                                    theme::text_muted(),
                                                ))
                                                .on_click(cx.listener(
                                                    move |this, _, _, cx| {
                                                        cx.stop_propagation();
                                                        if !this.collapsed.remove(&uid) {
                                                            this.collapsed.insert(uid);
                                                        }
                                                        cx.notify();
                                                    },
                                                ))
                                            }),
                                    )
                                    .child(icon(icons::BOX, 13.0, glyph_color))
                                    .child(
                                        div()
                                            .flex_1()
                                            .min_w_0()
                                            .ml(px(2.0))
                                            .truncate()
                                            .text_size(px(theme::TEXT_MD))
                                            .text_color(name_color)
                                            .child(node.name),
                                    )
                                    .when(node.component_count > 0, |s| {
                                        s.child(
                                            div()
                                                .flex_none()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_XS))
                                                .font_weight(gpui::FontWeight::SEMIBOLD)
                                                .text_color(if is_selected {
                                                    theme::text_primary()
                                                } else {
                                                    theme::text_muted()
                                                })
                                                .child(format!("{}", node.component_count)),
                                        )
                                    }),
                            )
                    }))
                    // Empty space below rows: click deselects, right-click creates top-level object
                    .child(
                        div()
                            .id("hier-bg-ctx")
                            .flex_1()
                            .min_h(px(32.0))
                            .w_full()
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.store.update(cx, |s, cx| s.select_uid(0, cx));
                            }))
                            .child(div().size_full().context_menu(move |menu, window, cx| {
                                populate_create_object_menu(
                                    menu,
                                    store_spacer_ctx.clone(),
                                    None,
                                    window,
                                    cx,
                                )
                            })),
                    )
                    .into_any_element()
            })
    }
}
