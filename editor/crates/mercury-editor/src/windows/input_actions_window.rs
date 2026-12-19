// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for the Input Actions (.minput) editor.

use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, badge, ghost_btn, icon, icon_btn, icons, meta_text, segment, segmented,
    switch, vdivider,
};
use gpui::{
    App, AppContext, Bounds, Context, Entity, FontWeight, InteractiveElement, IntoElement,
    ParentElement, Render, StatefulInteractiveElement, Styled, Window, WindowBounds,
    WindowOptions, div, prelude::FluentBuilder as _, px, size,
};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::{Root, Sizable as _, TitleBar};

pub struct InputActionsView {
    store: Entity<EditorStore>,
    control_filter: Entity<InputState>,
    action_name_input: Entity<InputState>,
    editing_action_idx: Option<i32>,
    last_rev: u64,
}

impl InputActionsView {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let rev = store.read(cx).state.input_actions_rev;
            if rev != this.last_rev {
                this.last_rev = rev;
                cx.notify();
            }
        })
        .detach();
        let control_filter =
            cx.new(|cx| InputState::new(window, cx).placeholder("Filter controls (<Keyboard>/…)") );
        let action_name_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("Action name…"));

        cx.subscribe_in(&control_filter, window, |_, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                cx.notify();
            }
        })
        .detach();

        cx.subscribe_in(&action_name_input, window, |this, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::PressEnter { .. } | InputEvent::Blur) {
                if let Some(idx) = this.editing_action_idx.take() {
                    let name = this.action_name_input.read(cx).value().trim().to_string();
                    if !name.is_empty() {
                        this.store.update(cx, |s, cx| {
                            s.engine_mut().input_set_action_name(idx, &name);
                            s.refresh_input_actions(cx);
                        });
                    }
                }
            }
        })
        .detach();

        Self {
            store,
            control_filter,
            action_name_input,
            editing_action_idx: None,
            last_rev: u64::MAX,
        }
    }
}

impl Render for InputActionsView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let ia = self.store.read(cx).input_actions.clone();
        let filename = if ia.path.is_empty() {
            "No file".to_string()
        } else {
            ia.path.rsplit('/').next().unwrap_or(&ia.path).to_string()
        };

        let title_bar = TitleBar::new().child(
            div()
                .size_full()
                .pr(px(10.0))
                .flex()
                .items_center()
                .justify_between()
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .child(icon(icons::GAMEPAD, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("Input Actions"),
                        )
                        .child(icon(icons::CHEVRON_RIGHT, 11.0, theme::text_disabled()))
                        .child(
                            div()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_secondary())
                                .child(filename),
                        )
                        .when(ia.dirty, |s| {
                            s.child(div().size(px(6.0)).rounded_full().bg(theme::warn_tint()))
                        }),
                )
                .when(ia.open, |el| {
                    el.child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(3.0))
                            .child(
                                icon_btn("ia-save", icons::SAVE, "Save")
                                    .when(!ia.dirty, |s| s.opacity(0.45))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_save();
                                            s.refresh_input_actions(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ia-undo", icons::UNDO, "Undo")
                                    .when(!ia.can_undo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_undo();
                                            s.refresh_input_actions(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ia-redo", icons::REDO, "Redo")
                                    .when(!ia.can_redo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_redo();
                                            s.refresh_input_actions(cx);
                                        });
                                    })),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn(
                                    "ia-proj",
                                    Some(icons::CHECK),
                                    if ia.is_project_actions {
                                        "Project Actions"
                                    } else {
                                        "Set as Project Actions"
                                    },
                                    ia.is_project_actions,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().input_set_as_project();
                                        s.refresh_input_actions(cx);
                                    });
                                })),
                            )
                            .child(
                                ghost_btn("ia-gen-hdr", Some(icons::CODE), "Generate C++", false)
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_write_header();
                                            s.refresh_input_actions(cx);
                                        });
                                    })),
                            ),
                    )
                }),
        );

        if !ia.open {
            return div()
                .size_full()
                .flex()
                .flex_col()
                .bg(theme::bg_panel())
                .text_color(theme::text_primary())
                .font_family(theme::font_sans())
                .child(title_bar)
                .child(if ia.files.is_empty() {
                    theme::empty_state(
                        icons::GAMEPAD,
                        "No Input Actions files",
                        "Create a .minput file in the Project Browser (+ New -> Input Actions).",
                    )
                    .into_any_element()
                } else {
                    div()
                        .flex_1()
                        .flex()
                        .flex_col()
                        .items_center()
                        .justify_center()
                        .gap(px(12.0))
                        .child(
                            div()
                                .text_size(px(14.0))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Open an Input Actions file (.minput)"),
                        )
                        .child(
                            div()
                                .w(px(400.0))
                                .rounded(px(theme::RADIUS + 2.0))
                                .border_1()
                                .border_color(theme::border())
                                .bg(theme::bg_chrome())
                                .p(px(6.0))
                                .flex()
                                .flex_col()
                                .gap(px(2.0))
                                .children(ia.files.into_iter().enumerate().map(|(i, f)| {
                                    let p = f.clone();
                                    div()
                                        .id(("ia-pick", i))
                                        .h(px(30.0))
                                        .px(px(10.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .flex()
                                        .items_center()
                                        .gap(px(8.0))
                                        .hover(|s| s.bg(theme::bg_hover()))
                                        .cursor_pointer()
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().input_open(&p);
                                                s.refresh_input_actions(cx);
                                            });
                                        }))
                                        .child(icon(icons::GAMEPAD, 14.0, theme::accent_text()))
                                        .child(
                                            div()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM + 0.5))
                                                .child(f),
                                        )
                                })),
                        )
                        .into_any_element()
                });
        }

        let selected_map_name = ia
            .maps
            .get(ia.selected_map.max(0) as usize)
            .cloned()
            .unwrap_or_default();
        let map_actions: Vec<_> = ia
            .actions
            .iter()
            .filter(|a| a.map == selected_map_name)
            .cloned()
            .collect();

        // Column 1: Action Maps
        let maps_col = div()
            .flex_none()
            .w(px(210.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_r_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .child(
                div()
                    .h(px(32.0))
                    .px(px(10.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM + 0.5))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_secondary())
                            .child("Action Maps"),
                    )
                    .child(icon_btn("ia-add-map", icons::PLUS, "Add action map").on_click(
                        cx.listener(|this, _, _, cx| {
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().input_add_map("");
                                s.refresh_input_actions(cx);
                            });
                        }),
                    )),
            )
            .child(
                div()
                    .id("ia-maps-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(4.0))
                    .flex()
                    .flex_col()
                    .gap(px(2.0))
                    .children(ia.maps.iter().enumerate().map(|(i, m)| {
                        let is_sel = i as i32 == ia.selected_map;
                        let m_del = m.clone();
                        div()
                            .id(("ia-map", i))
                            .h(px(28.0))
                            .px(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .flex()
                            .items_center()
                            .justify_between()
                            .when(is_sel, |s| s.bg(theme::bg_selected()))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().input_select_map(i as i32);
                                    s.refresh_input_actions(cx);
                                });
                            }))
                            .child(
                                div()
                                    .truncate()
                                    .text_size(px(theme::TEXT_MD))
                                    .text_color(if is_sel {
                                        theme::text_primary()
                                    } else {
                                        theme::text_secondary()
                                    })
                                    .child(m.clone()),
                            )
                            .child(
                                icon_btn(("ia-del-map", i), icons::TRASH, "Delete map").on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_delete_map(&m_del);
                                            s.refresh_input_actions(cx);
                                        });
                                    }),
                                ),
                            )
                    })),
            );

        // Column 2: Actions & Bindings
        let map_for_add = selected_map_name.clone();
        let actions_col = div()
            .flex_1()
            .min_w(px(280.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_r_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .child(
                div()
                    .h(px(32.0))
                    .px(px(10.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM + 0.5))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_secondary())
                            .child("Actions"),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(2.0))
                            .child(
                                icon_btn("ia-add-act", icons::PLUS, "Add action").on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_add_action(&map_for_add);
                                            s.refresh_input_actions(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(
                                icon_btn("ia-dup-sel", icons::COPY, "Duplicate selected").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_duplicate_selected();
                                            s.refresh_input_actions(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(
                                icon_btn("ia-del-sel", icons::TRASH, "Delete selected").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_delete_selected();
                                            s.refresh_input_actions(cx);
                                        });
                                    }),
                                ),
                            ),
                    ),
            )
            .child(
                div()
                    .id("ia-actions-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(6.0))
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .children(map_actions.into_iter().map(|act| {
                        let ai = act.index as i32;
                        let is_act_sel =
                            ia.selection.kind == "action" && ia.selection.action == ai;
                        div()
                            .flex()
                            .flex_col()
                            .gap(px(2.0))
                            .child(
                                div()
                                    .id(("ia-act", act.index))
                                    .h(px(28.0))
                                    .px(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .when(is_act_sel, |s| s.bg(theme::bg_selected()))
                                    .hover(|s| s.bg(theme::bg_hover()))
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_select(1, ai, -1);
                                            s.refresh_input_actions(cx);
                                        });
                                    }))
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(6.0))
                                            .child(
                                                div()
                                                    .text_size(px(theme::TEXT_MD))
                                                    .font_weight(FontWeight::MEDIUM)
                                                    .text_color(theme::text_primary())
                                                    .child(act.name.clone()),
                                            )
                                            .child(badge(if act.vector2 {
                                                "Vec2".to_string()
                                            } else {
                                                act.action_type.clone()
                                            })),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(2.0))
                                            .child(
                                                icon_btn(
                                                    ("ia-add-bind", act.index),
                                                    icons::PLUS,
                                                    "Add binding",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().input_add_binding(ai);
                                                        s.refresh_input_actions(cx);
                                                    });
                                                })),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("ia-add-comp", act.index),
                                                    icons::MOVE,
                                                    "Add 2D Vector composite",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().input_add_composite(ai);
                                                        s.refresh_input_actions(cx);
                                                    });
                                                })),
                                            ),
                                    ),
                            )
                            // Bindings under this action
                            .children(act.bindings.into_iter().enumerate().map(|(bi, bpath)| {
                                let is_sel = ia.selection.kind == "binding"
                                    && ia.selection.action == ai
                                    && ia.selection.index == bi as i32;
                                div()
                                    .id(("ia-bind", act.index * 100 + bi))
                                    .h(px(24.0))
                                    .pl(px(24.0))
                                    .pr(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .when(is_sel, |s| s.bg(theme::bg_selected()))
                                    .hover(|s| s.bg(theme::bg_hover()))
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_select(2, ai, bi as i32);
                                            s.refresh_input_actions(cx);
                                        });
                                    }))
                                    .child(icon(icons::GAMEPAD, 11.0, theme::text_muted()))
                                    .child(
                                        div()
                                            .truncate()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(if bpath.is_empty() {
                                                theme::text_disabled()
                                            } else {
                                                theme::accent_text()
                                            })
                                            .child(if bpath.is_empty() {
                                                "<unbound>".to_string()
                                            } else {
                                                bpath
                                            }),
                                    )
                            }))
                            // Composites under this action
                            .children(act.composites.into_iter().enumerate().map(|(ci, comp)| {
                                let is_sel = ia.selection.kind == "composite"
                                    && ia.selection.action == ai
                                    && ia.selection.index == ci as i32;
                                let summary = format!(
                                    "2D Vector (↑{} ↓{} ←{} →{})",
                                    comp.up.first().cloned().unwrap_or_else(|| "—".into()),
                                    comp.down.first().cloned().unwrap_or_else(|| "—".into()),
                                    comp.left.first().cloned().unwrap_or_else(|| "—".into()),
                                    comp.right.first().cloned().unwrap_or_else(|| "—".into()),
                                );
                                div()
                                    .id(("ia-comp", act.index * 100 + ci))
                                    .h(px(24.0))
                                    .pl(px(24.0))
                                    .pr(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .when(is_sel, |s| s.bg(theme::bg_selected()))
                                    .hover(|s| s.bg(theme::bg_hover()))
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().input_select(3, ai, ci as i32);
                                            s.refresh_input_actions(cx);
                                        });
                                    }))
                                    .child(icon(icons::MOVE, 11.0, theme::text_muted()))
                                    .child(
                                        div()
                                            .truncate()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_secondary())
                                            .child(summary),
                                    )
                            }))
                    })),
            );

        // Column 3: Properties & Control Picker
        let filter_q = self.control_filter.read(cx).value().to_lowercase();
        let sel_action = ia
            .actions
            .get(ia.selection.action.max(0) as usize)
            .filter(|_| ia.selection.action >= 0)
            .cloned();

        let props_col = div()
            .flex_none()
            .w(px(340.0))
            .h_full()
            .bg(theme::bg_panel())
            .flex()
            .flex_col()
            .child(
                div()
                    .h(px(32.0))
                    .px(px(12.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM + 0.5))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_secondary())
                            .child("Properties"),
                    )
                    .when(!ia.class_name.is_empty(), |s| {
                        s.child(accent_badge(ia.class_name.clone()))
                    }),
            )
            .child(match (ia.selection.kind.as_str(), sel_action) {
                ("action", Some(act)) => {
                    let ai = act.index as i32;
                    let editing = self.editing_action_idx == Some(ai);
                    let cur_name = act.name.clone();
                    div()
                        .p(px(12.0))
                        .flex()
                        .flex_col()
                        .gap(px(12.0))
                        // Action name
                        .child(
                            div()
                                .flex()
                                .flex_col()
                                .gap(px(4.0))
                                .child(meta_text("Action Name"))
                                .child(if editing {
                                    Input::new(&self.action_name_input)
                                        .small()
                                        .h(px(28.0))
                                        .into_any_element()
                                } else {
                                    let cname = cur_name.clone();
                                    div()
                                        .id("ia-edit-name")
                                        .h(px(26.0))
                                        .px(px(8.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .bg(theme::bg_input())
                                        .border_1()
                                        .border_color(theme::border_subtle())
                                        .flex()
                                        .items_center()
                                        .text_size(px(theme::TEXT_MD))
                                        .cursor_text()
                                        .on_click(cx.listener(move |this, _, window, cx| {
                                            this.editing_action_idx = Some(ai);
                                            this.action_name_input.update(cx, |st, cx| {
                                                st.set_value(&cname, window, cx);
                                                st.focus(window, cx);
                                            });
                                            cx.notify();
                                        }))
                                        .child(cur_name)
                                        .into_any_element()
                                }),
                        )
                        // Type
                        .child(
                            div()
                                .flex()
                                .flex_col()
                                .gap(px(4.0))
                                .child(meta_text("Action Type"))
                                .child(
                                    segmented()
                                        .child(
                                            segment(
                                                "ia-t-btn",
                                                None,
                                                "Button",
                                                "",
                                                act.action_type == "button",
                                            )
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().input_set_action_type(ai, 0);
                                                    s.refresh_input_actions(cx);
                                                });
                                            })),
                                        )
                                        .child(
                                            segment(
                                                "ia-t-val",
                                                None,
                                                "Value",
                                                "",
                                                act.action_type == "value",
                                            )
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().input_set_action_type(ai, 1);
                                                    s.refresh_input_actions(cx);
                                                });
                                            })),
                                        )
                                        .child(
                                            segment(
                                                "ia-t-pt",
                                                None,
                                                "PassThrough",
                                                "",
                                                act.action_type == "passthrough",
                                            )
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().input_set_action_type(ai, 2);
                                                    s.refresh_input_actions(cx);
                                                });
                                            })),
                                        ),
                                ),
                        )
                        // Vector2 toggle
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .justify_between()
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_SM + 0.5))
                                        .text_color(theme::text_secondary())
                                        .child("Vector2 control"),
                                )
                                .child(switch("ia-vec2", act.vector2).on_click(cx.listener(
                                    move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut()
                                                .input_set_action_vector2(ai, !act.vector2);
                                            s.refresh_input_actions(cx);
                                        });
                                    },
                                ))),
                        )
                        // C++ snippet
                        .when(!act.usage.is_empty(), |el| {
                            el.child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(4.0))
                                    .child(meta_text("C++ Usage"))
                                    .child(
                                        div()
                                            .p(px(8.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .bg(theme::bg_input())
                                            .border_1()
                                            .border_color(theme::border_subtle())
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_secondary())
                                            .child(act.usage),
                                    ),
                            )
                        })
                        .into_any_element()
                }
                ("composite", Some(act)) => {
                    let ai = act.index as i32;
                    let ci = ia.selection.index;
                    let comp = act.composites.get(ci.max(0) as usize).cloned();
                    let matches: Vec<String> = ia
                        .known_controls
                        .iter()
                        .filter(|c| filter_q.is_empty() || c.to_lowercase().contains(&filter_q))
                        .take(50)
                        .cloned()
                        .collect();
                    if let Some(c) = comp {
                        let dirs = [
                            ("Up", 0, c.up.clone()),
                            ("Down", 1, c.down.clone()),
                            ("Left", 2, c.left.clone()),
                            ("Right", 3, c.right.clone()),
                        ];
                        div()
                            .flex_1()
                            .min_h_0()
                            .p(px(12.0))
                            .flex()
                            .flex_col()
                            .gap(px(8.0))
                            .child(meta_text("2D Vector Composite Bindings"))
                            .children(dirs.into_iter().map(|(lbl, dir_idx, paths)| {
                                let cur = paths.first().cloned().unwrap_or_else(|| "<unbound>".into());
                                div()
                                    .p(px(6.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .bg(theme::bg_elevated())
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM))
                                            .font_weight(FontWeight::MEDIUM)
                                            .child(lbl),
                                    )
                                    .child(
                                        div()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::accent_text())
                                            .child(cur),
                                    )
                                    .child(
                                        icon_btn(("cmp-clr", dir_idx as usize), icons::CLOSE, "Clear")
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().input_set_composite_part_path(
                                                        ai, ci, dir_idx, 0, "",
                                                    );
                                                    s.refresh_input_actions(cx);
                                                });
                                            })),
                                    )
                            }))
                            .child(Input::new(&self.control_filter).small().h(px(28.0)))
                            .child(
                                div()
                                    .id("ia-comp-ctrls")
                                    .flex_1()
                                    .overflow_y_scroll()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .children(matches.into_iter().enumerate().map(|(ix, ctrl)| {
                                        div()
                                            .id(("ia-cc", ix))
                                            .h(px(24.0))
                                            .px(px(6.0))
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .gap(px(4.0))
                                            .hover(|s| s.bg(theme::bg_hover()))
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .truncate()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS + 0.5))
                                                    .child(ctrl.clone()),
                                            )
                                            .children(["U", "D", "L", "R"].into_iter().enumerate().map(
                                                |(d_idx, dl)| {
                                                    let c_set = ctrl.clone();
                                                    ghost_btn(
                                                        ("ia-cd", ix * 4 + d_idx),
                                                        None,
                                                        dl,
                                                        false,
                                                    )
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut()
                                                                .input_set_composite_part_path(
                                                                    ai,
                                                                    ci,
                                                                    d_idx as i32,
                                                                    0,
                                                                    &c_set,
                                                                );
                                                            s.refresh_input_actions(cx);
                                                        });
                                                    }))
                                                },
                                            ))
                                    })),
                            )
                            .into_any_element()
                    } else {
                        theme::empty_state(
                            icons::GAMEPAD,
                            "No composite selected",
                            "Select a 2D composite to edit its Up/Down/Left/Right controls",
                        )
                        .into_any_element()
                    }
                }
                ("binding", Some(act)) => {
                    let ai = act.index as i32;
                    let bi = ia.selection.index;
                    let cur_path = act
                        .bindings
                        .get(bi.max(0) as usize)
                        .cloned()
                        .unwrap_or_default();
                    let matches: Vec<String> = ia
                        .known_controls
                        .iter()
                        .filter(|c| filter_q.is_empty() || c.to_lowercase().contains(&filter_q))
                        .take(80)
                        .cloned()
                        .collect();
                    div()
                        .flex_1()
                        .min_h_0()
                        .p(px(12.0))
                        .flex()
                        .flex_col()
                        .gap(px(8.0))
                        .child(meta_text("Bound Control Path"))
                        .child(
                            div()
                                .px(px(8.0))
                                .py(px(6.0))
                                .rounded(px(theme::RADIUS_SM))
                                .bg(theme::bg_input())
                                .border_1()
                                .border_color(theme::border())
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::accent_text())
                                .child(if cur_path.is_empty() {
                                    "<unbound>".to_string()
                                } else {
                                    cur_path.clone()
                                }),
                        )
                        .child(Input::new(&self.control_filter).small().h(px(28.0)))
                        .child(
                            div()
                                .id("ia-ctrl-list")
                                .flex_1()
                                .overflow_y_scroll()
                                .flex()
                                .flex_col()
                                .gap(px(1.0))
                                .children(matches.into_iter().enumerate().map(|(ci, ctrl)| {
                                    let is_cur = ctrl == cur_path;
                                    let c_set = ctrl.clone();
                                    div()
                                        .id(("ia-ctrl", ci))
                                        .h(px(24.0))
                                        .px(px(8.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .flex()
                                        .items_center()
                                        .font_family(theme::font_mono())
                                        .text_size(px(theme::TEXT_SM))
                                        .when(is_cur, |s| s.bg(theme::bg_selected()))
                                        .hover(|s| s.bg(theme::bg_hover()))
                                        .text_color(if is_cur {
                                            theme::text_primary()
                                        } else {
                                            theme::text_secondary()
                                        })
                                        .cursor_pointer()
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut()
                                                    .input_set_binding_path(ai, bi, &c_set);
                                                s.refresh_input_actions(cx);
                                            });
                                        }))
                                        .child(ctrl)
                                })),
                        )
                        .into_any_element()
                }
                _ => theme::empty_state(
                    icons::GAMEPAD,
                    "Select an action or binding",
                    "Pick an action or binding in the middle list to configure it.",
                )
                .into_any_element(),
            });

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_chrome())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(title_bar)
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .w_full()
                    .flex()
                    .child(maps_col)
                    .child(actions_col)
                    .child(props_col),
            )
    }
}

pub fn open_or_focus_input_actions(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).input_actions_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(1060.0), px(680.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Input Actions".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(780.0), px(480.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| InputActionsView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.input_actions_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_input_actions(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).input_actions_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.input_actions_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_input_actions(store, cx);
}
