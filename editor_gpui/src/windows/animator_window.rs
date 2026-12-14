// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for the Animator Controller (.manim) visual state
//! machine editor.

use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, badge, ghost_btn, icon, icon_btn, icons, meta_text, switch, vdivider,
};
use gpui::{
    App, AppContext, Bounds, Context, Entity, FontWeight, InteractiveElement, IntoElement,
    MouseButton, MouseDownEvent, MouseMoveEvent, MouseUpEvent, ParentElement, PathBuilder, Render,
    StatefulInteractiveElement, Styled, Window, WindowBounds, WindowOptions, canvas, div, point,
    prelude::FluentBuilder as _, px, rgb, size,
};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::{Root, Sizable as _, TitleBar};

const NODE_W: f32 = 160.0;
const NODE_H: f32 = 44.0;

pub struct AnimatorView {
    store: Entity<EditorStore>,
    dragging_state: Option<(i32, f32, f32, f32, f32)>,
    connecting_from: Option<i32>,
    rename_input: Entity<InputState>,
    renaming_state: Option<i32>,
    last_rev: u64,
}

impl AnimatorView {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let rev = store.read(cx).state.animator_rev;
            if rev != this.last_rev {
                this.last_rev = rev;
                cx.notify();
            }
        })
        .detach();
        let rename_input = cx.new(|cx| InputState::new(window, cx).placeholder("State name…"));
        cx.subscribe_in(&rename_input, window, |this, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::PressEnter { .. } | InputEvent::Blur) {
                if let Some(si) = this.renaming_state.take() {
                    let name = this.rename_input.read(cx).value().trim().to_string();
                    if !name.is_empty() {
                        this.store.update(cx, |s, cx| {
                            s.engine_mut().anim_rename_state(si, &name);
                            s.refresh_animator(cx);
                        });
                    }
                }
            }
        })
        .detach();

        Self {
            store,
            dragging_state: None,
            connecting_from: None,
            rename_input,
            renaming_state: None,
            last_rev: u64::MAX,
        }
    }

    fn on_graph_move(&mut self, ev: &MouseMoveEvent, _window: &mut Window, cx: &mut Context<Self>) {
        if let Some((si, sx, sy, orig_x, orig_y)) = self.dragging_state {
            if ev.pressed_button.is_none() {
                self.dragging_state = None;
                return;
            }
            let nx = orig_x + (f32::from(ev.position.x) - sx);
            let ny = orig_y + (f32::from(ev.position.y) - sy);
            self.store.update(cx, |s, cx| {
                s.engine_mut().anim_set_state_pos(si, nx, ny, true);
                s.refresh_animator(cx);
            });
        }
    }

    fn on_graph_up(&mut self, _ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        if self.dragging_state.take().is_some() {
            self.store.update(cx, |s, cx| s.refresh_animator(cx));
        }
    }
}

impl Render for AnimatorView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let anim = self.store.read(cx).animator.clone();
        let filename = if anim.path.is_empty() {
            "No controller".to_string()
        } else {
            anim.path
                .rsplit('/')
                .next()
                .unwrap_or(&anim.path)
                .to_string()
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
                        .child(icon(icons::WORKFLOW, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("Animator"),
                        )
                        .child(icon(icons::CHEVRON_RIGHT, 11.0, theme::text_disabled()))
                        .child(
                            div()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_secondary())
                                .child(filename),
                        )
                        .when(anim.dirty, |s| {
                            s.child(div().size(px(6.0)).rounded_full().bg(theme::warn_tint()))
                        }),
                )
                .when(anim.open, |el| {
                    let state_count = anim.states.len();
                    el.child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(3.0))
                            .child(
                                icon_btn("an-save", icons::SAVE, "Save controller")
                                    .when(!anim.dirty, |s| s.opacity(0.45))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_save();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("an-undo", icons::UNDO, "Undo")
                                    .when(!anim.can_undo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_undo();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("an-redo", icons::REDO, "Redo")
                                    .when(!anim.can_redo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_redo();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn("an-add-state", Some(icons::PLUS), "State", false)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        let x = 220.0 + (state_count as f32 % 3.0) * 190.0;
                                        let y = 100.0 + ((state_count / 3) as f32) * 90.0;
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_add_state("New State", x, y);
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(
                                ghost_btn("an-layout", Some(icons::LAYOUT_GRID), "Auto Layout", false)
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_auto_layout();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("an-del", icons::TRASH, "Delete selected").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_delete_selected();
                                            s.refresh_animator(cx);
                                        });
                                    }),
                                ),
                            ),
                    )
                }),
        );

        if !anim.open {
            return div()
                .size_full()
                .flex()
                .flex_col()
                .bg(theme::bg_panel())
                .text_color(theme::text_primary())
                .font_family(theme::font_sans())
                .child(title_bar)
                .child(if anim.files.is_empty() {
                    theme::empty_state(
                        icons::WORKFLOW,
                        "No Animator Controllers",
                        "Create a .manim file in the Project Browser (+ New -> Animator Controller).",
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
                                .child("Open an Animator Controller (.manim)"),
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
                                .children(anim.files.into_iter().enumerate().map(|(i, f)| {
                                    let p = f.clone();
                                    div()
                                        .id(("an-pick", i))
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
                                                s.engine_mut().anim_open(&p);
                                                s.refresh_animator(cx);
                                            });
                                        }))
                                        .child(icon(icons::WORKFLOW, 14.0, theme::accent_text()))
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

        // Left pane: Layers + Parameters
        let left_pane = div()
            .flex_none()
            .w(px(240.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_r_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            // Layers
            .child(
                div()
                    .flex_none()
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .p(px(8.0))
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Layers"),
                            )
                            .child(icon_btn("an-add-layer", icons::PLUS, "Add layer").on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().anim_add_layer("");
                                        s.refresh_animator(cx);
                                    });
                                }),
                            )),
                    )
                    .children(anim.layers.iter().map(|l| {
                        let li = l.index as i32;
                        let is_sel = li == anim.selected_layer;
                        div()
                            .id(("an-layer", l.index))
                            .h(px(26.0))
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
                                    s.engine_mut().anim_select_layer(li);
                                    s.refresh_animator(cx);
                                });
                            }))
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM + 0.5))
                                    .text_color(theme::text_primary())
                                    .child(l.name.clone()),
                            )
                            .child(badge(format!("{:.0}%", l.weight * 100.0)))
                    })),
            )
            // Parameters
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .p(px(8.0))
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
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Parameters"),
                            )
                            .child(
                                div()
                                    .flex()
                                    .gap(px(2.0))
                                    .child(
                                        ghost_btn("an-p-f", None, "+F", false).on_click(
                                            cx.listener(|this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_add_param(0, "Float");
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    )
                                    .child(
                                        ghost_btn("an-p-b", None, "+B", false).on_click(
                                            cx.listener(|this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_add_param(2, "Bool");
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    )
                                    .child(
                                        ghost_btn("an-p-t", None, "+T", false).on_click(
                                            cx.listener(|this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_add_param(3, "Trigger");
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    ),
                            ),
                    )
                    .child(
                        div()
                            .id("an-params-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .flex()
                            .flex_col()
                            .gap(px(2.0))
                            .children(anim.parameters.iter().map(|p| {
                                let pi = p.index as i32;
                                div()
                                    .id(("an-param", p.index))
                                    .h(px(26.0))
                                    .px(px(6.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .hover(|s| s.bg(theme::bg_hover()))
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
                                            .child(badge(p.param_type.clone()))
                                            .child(
                                                div()
                                                    .truncate()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .text_color(theme::text_primary())
                                                    .child(p.name.clone()),
                                            ),
                                    )
                                    .child(
                                        icon_btn(("an-rm-p", p.index), icons::TRASH, "Remove")
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_remove_param(pi);
                                                    s.refresh_animator(cx);
                                                });
                                            })),
                                    )
                            })),
                    ),
            );

        // Center: State Machine Graph
        let states_for_edges = anim.states.clone();
        let transitions_for_edges = anim.transitions.clone();
        let entry_pos = anim.entry_pos;
        let any_pos = anim.any_state_pos;
        let def_state = anim.default_state;
        let sel_kind = anim.selection.kind.clone();
        let sel_idx = anim.selection.index;

        let graph_pane = div()
            .flex_1()
            .h_full()
            .relative()
            .bg(theme::bg_canvas())
            .overflow_hidden()
            .on_mouse_move(cx.listener(Self::on_graph_move))
            .on_mouse_up(MouseButton::Left, cx.listener(Self::on_graph_up))
            .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_graph_up))
            // Transition lines painted on canvas
            .child(
                canvas(
                    |bounds, _, _| bounds,
                    move |bounds, _, window, _| {
                        let ox = f32::from(bounds.origin.x);
                        let oy = f32::from(bounds.origin.y);
                        let center_of = |idx: i32| -> Option<(f32, f32)> {
                            if idx == -1 {
                                Some((any_pos[0] + NODE_W * 0.5, any_pos[1] + NODE_H * 0.5))
                            } else {
                                states_for_edges
                                    .get(idx as usize)
                                    .map(|s| (s.x + NODE_W * 0.5, s.y + NODE_H * 0.5))
                            }
                        };
                        // Entry -> default state line
                        if let Some((tx, ty)) = center_of(def_state) {
                            let mut pb = PathBuilder::stroke(px(2.0));
                            pb.move_to(point(
                                px(ox + entry_pos[0] + NODE_W * 0.5),
                                px(oy + entry_pos[1] + NODE_H * 0.5),
                            ));
                            pb.line_to(point(px(ox + tx), px(oy + ty)));
                            if let Ok(path) = pb.build() {
                                window.paint_path(path, theme::success());
                            }
                        }
                        // Transitions
                        for tr in &transitions_for_edges {
                            if let (Some((x0, y0)), Some((x1, y1))) =
                                (center_of(tr.from), center_of(tr.to))
                            {
                                let is_sel =
                                    sel_kind == "transition" && sel_idx == tr.index as i32;
                                let mut pb = PathBuilder::stroke(px(if is_sel { 2.5 } else { 1.5 }));
                                pb.move_to(point(px(ox + x0), px(oy + y0)));
                                pb.line_to(point(px(ox + x1), px(oy + y1)));
                                if let Ok(path) = pb.build() {
                                    window.paint_path(
                                        path,
                                        if is_sel {
                                            theme::accent()
                                        } else {
                                            theme::border_strong()
                                        },
                                    );
                                }
                            }
                        }
                    },
                )
                .absolute()
                .size_full(),
            )
            // Entry node
            .child(
                div()
                    .absolute()
                    .left(px(entry_pos[0]))
                    .top(px(entry_pos[1]))
                    .w(px(NODE_W))
                    .h(px(NODE_H))
                    .rounded(px(theme::RADIUS))
                    .bg(theme::bg_elevated())
                    .border_1()
                    .border_color(theme::success())
                    .px(px(10.0))
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(div().size(px(8.0)).rounded_full().bg(theme::success()))
                    .child(
                        div()
                            .text_size(px(theme::TEXT_MD))
                            .font_weight(FontWeight::SEMIBOLD)
                            .child("Entry"),
                    ),
            )
            // Any State node
            .child(
                div()
                    .id("an-any-state")
                    .absolute()
                    .left(px(any_pos[0]))
                    .top(px(any_pos[1]))
                    .w(px(NODE_W))
                    .h(px(NODE_H))
                    .rounded(px(theme::RADIUS))
                    .bg(theme::bg_elevated())
                    .border_1()
                    .border_color(if self.connecting_from == Some(-1) {
                        theme::accent()
                    } else {
                        theme::info_tint()
                    })
                    .px(px(10.0))
                    .flex()
                    .items_center()
                    .justify_between()
                    .cursor_pointer()
                    .on_click(cx.listener(|this, _, _, cx| {
                        this.connecting_from = Some(-1);
                        cx.notify();
                    }))
                    .child(
                        div()
                            .text_size(px(theme::TEXT_MD))
                            .font_weight(FontWeight::SEMIBOLD)
                            .child("Any State"),
                    )
                    .child(meta_text("→")),
            )
            // State nodes
            .children(anim.states.iter().map(|st| {
                let si = st.index as i32;
                let is_sel = anim.selection.kind == "state" && anim.selection.index == si;
                let (sx, sy) = (st.x, st.y);
                let border_col = if is_sel {
                    theme::accent()
                } else if st.is_default {
                    theme::warn_tint()
                } else {
                    theme::border_strong()
                };
                div()
                    .id(("an-st", st.index))
                    .absolute()
                    .left(px(sx))
                    .top(px(sy))
                    .w(px(NODE_W))
                    .h(px(NODE_H))
                    .rounded(px(theme::RADIUS))
                    .bg(theme::bg_panel())
                    .border_1()
                    .border_color(border_col)
                    .px(px(10.0))
                    .flex()
                    .flex_col()
                    .justify_center()
                    .cursor_pointer()
                    .on_mouse_down(
                        MouseButton::Left,
                        cx.listener(move |this, ev: &MouseDownEvent, _, cx| {
                            if let Some(from) = this.connecting_from.take() {
                                if from != si {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().anim_add_transition(from, si);
                                        s.refresh_animator(cx);
                                    });
                                }
                                return;
                            }
                            this.dragging_state = Some((
                                si,
                                f32::from(ev.position.x),
                                f32::from(ev.position.y),
                                sx,
                                sy,
                            ));
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().anim_select(1, si);
                                s.refresh_animator(cx);
                            });
                        }),
                    )
                    .child(
                        div()
                            .truncate()
                            .text_size(px(theme::TEXT_MD))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_primary())
                            .child(st.name.clone()),
                    )
                    .child(
                        div()
                            .truncate()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS))
                            .text_color(theme::text_muted())
                            .child(if st.clip.is_empty() {
                                "(no clip)".to_string()
                            } else {
                                st.clip.clone()
                            }),
                    )
            }))
            .when_some(self.connecting_from, |el, _| {
                el.child(
                    div()
                        .absolute()
                        .left(px(12.0))
                        .bottom(px(12.0))
                        .px(px(10.0))
                        .py(px(6.0))
                        .rounded(px(theme::RADIUS))
                        .bg(theme::accent())
                        .text_size(px(theme::TEXT_SM))
                        .text_color(rgb(0xffffff))
                        .child("Click a target state to create transition"),
                )
            });

        // Right pane: State / Transition Inspector
        let right_pane = div()
            .flex_none()
            .w(px(300.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_l_1()
            .border_color(theme::border_subtle())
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
                            .child("Inspector"),
                    )
                    .when(!anim.model.is_empty(), |s| {
                        s.child(badge(
                            anim.model
                                .rsplit('/')
                                .next()
                                .unwrap_or(&anim.model)
                                .to_string(),
                        ))
                    }),
            )
            .child(
                div()
                    .id("an-insp-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(12.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(match anim.selection.kind.as_str() {
                        "state" => {
                            if let Some(st) =
                                anim.states.get(anim.selection.index.max(0) as usize).cloned()
                            {
                                let si = st.index as i32;
                                let editing = self.renaming_state == Some(si);
                                let cur_name = st.name.clone();
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(10.0))
                                    .child(meta_text("State Name"))
                                    .child(if editing {
                                        Input::new(&self.rename_input).small().h(px(28.0)).into_any_element()
                                    } else {
                                        let cname = cur_name.clone();
                                        div()
                                            .id("an-st-rename")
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
                                                this.renaming_state = Some(si);
                                                this.rename_input.update(cx, |s, cx| {
                                                    s.set_value(&cname, window, cx);
                                                    s.focus(window, cx);
                                                });
                                                cx.notify();
                                            }))
                                            .child(cur_name)
                                            .into_any_element()
                                    })
                                    .child(
                                        div()
                                            .flex()
                                            .gap(px(6.0))
                                            .child(
                                                ghost_btn(
                                                    "an-mk-def",
                                                    Some(icons::CHECK),
                                                    if st.is_default {
                                                        "Default State"
                                                    } else {
                                                        "Set Default"
                                                    },
                                                    st.is_default,
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_set_default_state(si);
                                                        s.refresh_animator(cx);
                                                    });
                                                })),
                                            )
                                            .child(
                                                ghost_btn(
                                                    "an-mk-tr",
                                                    Some(icons::PLUS),
                                                    "Make Transition",
                                                    self.connecting_from == Some(si),
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.connecting_from = Some(si);
                                                    cx.notify();
                                                })),
                                            ),
                                    )
                                    .child(meta_text(format!("Speed: {:.2}x", st.speed)))
                                    .child(
                                        div()
                                            .flex()
                                            .gap(px(4.0))
                                            .child(
                                                ghost_btn("an-spd-dec", Some(icons::MINUS), "-0.1", false)
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        let next = (st.speed - 0.1).max(-5.0);
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().anim_set_state_speed(si, next);
                                                            s.refresh_animator(cx);
                                                        });
                                                    })),
                                            )
                                            .child(
                                                ghost_btn("an-spd-1", None, "1.0x", false)
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().anim_set_state_speed(si, 1.0);
                                                            s.refresh_animator(cx);
                                                        });
                                                    })),
                                            )
                                            .child(
                                                ghost_btn("an-spd-inc", Some(icons::PLUS), "+0.1", false)
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        let next = (st.speed + 0.1).min(5.0);
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().anim_set_state_speed(si, next);
                                                            s.refresh_animator(cx);
                                                        });
                                                    })),
                                            ),
                                    )
                                    .child(meta_text("Animation Clip"))
                                    .child(
                                        div()
                                            .flex()
                                            .flex_col()
                                            .gap(px(2.0))
                                            .children(anim.available_clips.iter().enumerate().map(
                                                |(ci, clip)| {
                                                    let is_cur = *clip == st.clip;
                                                    let c = clip.clone();
                                                    div()
                                                        .id(("an-clip", ci))
                                                        .h(px(24.0))
                                                        .px(px(8.0))
                                                        .rounded(px(theme::RADIUS_SM))
                                                        .flex()
                                                        .items_center()
                                                        .when(is_cur, |s| {
                                                            s.bg(theme::bg_selected())
                                                        })
                                                        .hover(|s| s.bg(theme::bg_hover()))
                                                        .font_family(theme::font_mono())
                                                        .text_size(px(theme::TEXT_SM))
                                                        .text_color(if is_cur {
                                                            theme::text_primary()
                                                        } else {
                                                            theme::text_secondary()
                                                        })
                                                        .cursor_pointer()
                                                        .on_click(cx.listener(
                                                            move |this, _, _, cx| {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .anim_set_state_clip(
                                                                            si, &c,
                                                                        );
                                                                    s.refresh_animator(cx);
                                                                });
                                                            },
                                                        ))
                                                        .child(clip.clone())
                                                },
                                            )),
                                    )
                                    .into_any_element()
                            } else {
                                meta_text("No state selected").into_any_element()
                            }
                        }
                        "transition" => {
                            let ti = anim.selection.index;
                            if let Some(tr) = anim.transitions.get(ti.max(0) as usize).cloned() {
                                let from_name = if tr.from < 0 {
                                    "Any State".to_string()
                                } else {
                                    anim.states
                                        .get(tr.from as usize)
                                        .map(|s| s.name.clone())
                                        .unwrap_or_else(|| "?".into())
                                };
                                let to_name = anim
                                    .states
                                    .get(tr.to as usize)
                                    .map(|s| s.name.clone())
                                    .unwrap_or_else(|| "?".into());
                                let param_names: Vec<String> =
                                    anim.parameters.iter().map(|p| p.name.clone()).collect();
                                let modes = ["If", "IfNot", "Greater", "Less", "Equals", "NotEqual"];
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(10.0))
                                    .child(
                                        div()
                                            .text_size(px(13.0))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .child(format!("{from_name} → {to_name}")),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .child(meta_text(format!("Duration: {:.2}s", tr.duration)))
                                            .child(
                                                div()
                                                    .flex()
                                                    .gap(px(4.0))
                                                    .child(
                                                        ghost_btn("tr-dur-d", Some(icons::MINUS), "", false)
                                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                                let next = (tr.duration - 0.05).max(0.0);
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut().anim_set_transition_duration(ti, next);
                                                                    s.refresh_animator(cx);
                                                                });
                                                            })),
                                                    )
                                                    .child(
                                                        ghost_btn("tr-dur-i", Some(icons::PLUS), "", false)
                                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                                let next = tr.duration + 0.05;
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut().anim_set_transition_duration(ti, next);
                                                                    s.refresh_animator(cx);
                                                                });
                                                            })),
                                                    ),
                                            ),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .child(
                                                div()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .text_color(theme::text_secondary())
                                                    .child("Has Exit Time"),
                                            )
                                            .child(switch("tr-het", tr.has_exit_time).on_click(
                                                cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_set_transition_exit_time(
                                                            ti,
                                                            !tr.has_exit_time,
                                                            tr.exit_time,
                                                        );
                                                        s.refresh_animator(cx);
                                                    });
                                                }),
                                            )),
                                    )
                                    .when(tr.has_exit_time, |el| {
                                        el.child(
                                            div()
                                                .flex()
                                                .items_center()
                                                .justify_between()
                                                .child(meta_text(format!("Exit Time: {:.2}", tr.exit_time)))
                                                .child(
                                                    div()
                                                        .flex()
                                                        .gap(px(4.0))
                                                        .child(
                                                            ghost_btn("tr-et-d", Some(icons::MINUS), "", false)
                                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                                    let next = (tr.exit_time - 0.1).max(0.0);
                                                                    this.store.update(cx, |s, cx| {
                                                                        s.engine_mut().anim_set_transition_exit_time(ti, true, next);
                                                                        s.refresh_animator(cx);
                                                                    });
                                                                })),
                                                        )
                                                        .child(
                                                            ghost_btn("tr-et-i", Some(icons::PLUS), "", false)
                                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                                    let next = (tr.exit_time + 0.1).min(1.0);
                                                                    this.store.update(cx, |s, cx| {
                                                                        s.engine_mut().anim_set_transition_exit_time(ti, true, next);
                                                                        s.refresh_animator(cx);
                                                                    });
                                                                })),
                                                        ),
                                                ),
                                        )
                                    })
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .child(meta_text(format!("Conditions ({})", tr.conditions.len())))
                                            .child(
                                                ghost_btn("tr-add-c", Some(icons::PLUS), "Add", false)
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().anim_add_condition(ti);
                                                            s.refresh_animator(cx);
                                                        });
                                                    })),
                                            ),
                                    )
                                    .children(tr.conditions.into_iter().map(|cd| {
                                        let ci = cd.index as i32;
                                        let cur_mode_id = modes
                                            .iter()
                                            .position(|m| *m == cd.mode)
                                            .unwrap_or(0) as i32;
                                        let next_mode_id = (cur_mode_id + 1) % (modes.len() as i32);
                                        let next_param = if param_names.is_empty() {
                                            cd.parameter.clone()
                                        } else {
                                            let idx = param_names
                                                .iter()
                                                .position(|p| *p == cd.parameter)
                                                .map(|i| (i + 1) % param_names.len())
                                                .unwrap_or(0);
                                            param_names[idx].clone()
                                        };
                                        let p_mode = cd.parameter.clone();
                                        let p_th_d = cd.parameter.clone();
                                        let p_th_i = cd.parameter.clone();
                                        let thresh = cd.threshold;
                                        div()
                                            .p(px(6.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .bg(theme::bg_elevated())
                                            .border_1()
                                            .border_color(theme::border_subtle())
                                            .flex()
                                            .flex_col()
                                            .gap(px(4.0))
                                            .child(
                                                div()
                                                    .flex()
                                                    .items_center()
                                                    .justify_between()
                                                    .gap(px(4.0))
                                                    .child(
                                                        ghost_btn(("cd-p", ci as usize), None, cd.parameter.clone(), false)
                                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut().anim_set_condition(ti, ci, &next_param, cur_mode_id, thresh);
                                                                    s.refresh_animator(cx);
                                                                });
                                                            })),
                                                    )
                                                    .child(
                                                        ghost_btn(("cd-m", ci as usize), None, cd.mode.clone(), true)
                                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut().anim_set_condition(ti, ci, &p_mode, next_mode_id, thresh);
                                                                    s.refresh_animator(cx);
                                                                });
                                                            })),
                                                    )
                                                    .child(
                                                        icon_btn(("cd-rm", ci as usize), icons::CLOSE, "Remove condition")
                                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut().anim_remove_condition(ti, ci);
                                                                    s.refresh_animator(cx);
                                                                });
                                                            })),
                                                    ),
                                            )
                                            .child(
                                                div()
                                                    .flex()
                                                    .items_center()
                                                    .justify_between()
                                                    .child(meta_text(format!("Threshold: {thresh:.2}")))
                                                    .child(
                                                        div()
                                                            .flex()
                                                            .gap(px(2.0))
                                                            .child(
                                                                ghost_btn(("cd-td", ci as usize), Some(icons::MINUS), "", false)
                                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                                        this.store.update(cx, |s, cx| {
                                                                            s.engine_mut().anim_set_condition(ti, ci, &p_th_d, cur_mode_id, thresh - 0.5);
                                                                            s.refresh_animator(cx);
                                                                        });
                                                                    })),
                                                            )
                                                            .child(
                                                                ghost_btn(("cd-ti", ci as usize), Some(icons::PLUS), "", false)
                                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                                        this.store.update(cx, |s, cx| {
                                                                            s.engine_mut().anim_set_condition(ti, ci, &p_th_i, cur_mode_id, thresh + 0.5);
                                                                            s.refresh_animator(cx);
                                                                        });
                                                                    })),
                                                            ),
                                                    ),
                                            )
                                    }))
                                    .into_any_element()
                            } else {
                                meta_text("No transition selected").into_any_element()
                            }
                        }
                        _ => div()
                            .flex()
                            .flex_col()
                            .gap(px(10.0))
                            .child(meta_text("Controller Settings"))
                            .when(!anim.models.is_empty(), |el| {
                                el.child(meta_text(format!(
                                    "Model: {}",
                                    if anim.model.is_empty() { "(none)" } else { &anim.model }
                                )))
                                .child(
                                    div().flex().flex_wrap().gap(px(4.0)).children(
                                        anim.models.iter().enumerate().map(|(mi, m)| {
                                            let ms = m.clone();
                                            let short = m.rsplit('/').next().unwrap_or(m).to_string();
                                            ghost_btn(("an-mdl", mi), None, short, *m == anim.model)
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_set_model(&ms);
                                                        s.refresh_animator(cx);
                                                    });
                                                }))
                                        }),
                                    ),
                                )
                            })
                            .when(!anim.warnings.is_empty(), |el| {
                                el.child(meta_text("Warnings")).children(anim.warnings.iter().map(
                                    |w| {
                                        div()
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::warn_tint())
                                            .child(w.clone())
                                    },
                                ))
                            })
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .text_color(theme::text_secondary())
                                            .child("Loop All Clips"),
                                    )
                                    .child(switch("an-loop-all", anim.loop_all).on_click(
                                        cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().anim_set_loop_all(!anim.loop_all);
                                                s.refresh_animator(cx);
                                            });
                                        }),
                                    )),
                            )
                            .child(meta_text("Transitions"))
                            .children(anim.transitions.iter().map(|tr| {
                                let ti = tr.index as i32;
                                let from_name = if tr.from < 0 {
                                    "Any State".to_string()
                                } else {
                                    anim.states
                                        .get(tr.from as usize)
                                        .map(|s| s.name.clone())
                                        .unwrap_or_else(|| "?".into())
                                };
                                let to_name = anim
                                    .states
                                    .get(tr.to as usize)
                                    .map(|s| s.name.clone())
                                    .unwrap_or_else(|| "?".into());
                                div()
                                    .id(("an-tr-row", tr.index))
                                    .h(px(24.0))
                                    .px(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .hover(|s| s.bg(theme::bg_hover()))
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_select(2, ti);
                                            s.refresh_animator(cx);
                                        });
                                    }))
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(theme::text_secondary())
                                            .child(format!("{from_name} → {to_name}")),
                                    )
                                    .child(accent_badge(format!("{:.2}s", tr.duration)))
                            }))
                            .into_any_element(),
                    }),
            );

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
                    .child(left_pane)
                    .child(graph_pane)
                    .child(right_pane),
            )
    }
}

pub fn open_or_focus_animator(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).animator_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(1200.0), px(740.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Animator".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(860.0), px(520.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| AnimatorView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.animator_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_animator(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).animator_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.animator_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_animator(store, cx);
}
