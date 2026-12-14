// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for the UI Builder (.uxml / .uss visual editor).

use crate::panels::viewport::paint_overlays;
use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, ghost_btn, icon, icon_btn, icons, meta_text, segment, segmented,
    vdivider,
};
use gpui::{
    App, AppContext, Bounds, Context, Corners, Entity, FontWeight, InteractiveElement, IntoElement,
    MouseButton, MouseDownEvent, MouseMoveEvent, MouseUpEvent, ParentElement, Pixels, Point,
    Render, RenderImage, ScrollDelta, ScrollWheelEvent, StatefulInteractiveElement, Styled, Window,
    WindowBounds, WindowOptions, canvas, div, point, prelude::FluentBuilder as _, px, size,
};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::{Root, Sizable as _, TitleBar};
use image::{Frame, RgbaImage};
use smallvec::smallvec;
use std::cell::RefCell;
use std::collections::HashSet;
use std::rc::Rc;
use std::sync::Arc;

const CANVAS_PRESETS: &[(&str, i32, i32)] = &[
    ("1080p", 1920, 1080),
    ("720p", 1280, 720),
    ("4:3", 1024, 768),
    ("Portrait", 720, 1280),
];

#[derive(Clone, Copy, PartialEq, Eq)]
enum CenterMode {
    Canvas,
    Code,
}

#[derive(Clone, PartialEq, Eq)]
enum EditTarget {
    Attr(String),
    Classes,
    Style(String),
}

pub struct UiBuilderView {
    store: Entity<EditorStore>,
    image: Option<Arc<RenderImage>>,
    retired_images: Vec<Arc<RenderImage>>,
    last_frame_id: u64,
    canvas_bounds: Rc<RefCell<Bounds<Pixels>>>,
    dragging: bool,
    prev_mouse: (f32, f32),

    center_mode: CenterMode,
    code_tab: usize, // 0 = UXML, 1+ = sheet index + 1
    collapsed_groups: HashSet<String>,

    selector_input: Entity<InputState>,
    edit_target: Option<EditTarget>,
    edit_input: Entity<InputState>,
    last_ui_key: (u64, u64),
}

impl UiBuilderView {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let key = {
                let s = store.read(cx);
                (s.state.ui_builder_rev, s.ui_frame_id)
            };
            let frame_updated = this.sync_frame(cx);
            if frame_updated || key != this.last_ui_key {
                this.last_ui_key = key;
                cx.notify();
            }
        })
        .detach();

        let selector_input =
            cx.new(|cx| InputState::new(window, cx).placeholder(".my-class or #id…"));
        let edit_input = cx.new(|cx| InputState::new(window, cx).placeholder("Value…"));

        cx.subscribe_in(&selector_input, window, |this, _, ev: &InputEvent, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                this.submit_new_rule(window, cx);
            }
        })
        .detach();

        cx.subscribe_in(&edit_input, window, |this, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::PressEnter { .. } | InputEvent::Blur) {
                this.commit_edit_input(cx);
            }
        })
        .detach();

        let mut view = Self {
            store,
            image: None,
            retired_images: Vec::new(),
            last_frame_id: 0,
            canvas_bounds: Rc::new(RefCell::new(Bounds::default())),
            dragging: false,
            prev_mouse: (0.0, 0.0),
            center_mode: CenterMode::Canvas,
            code_tab: 0,
            collapsed_groups: HashSet::new(),
            selector_input,
            edit_target: None,
            edit_input,
            last_ui_key: (u64::MAX, u64::MAX),
        };
        view.sync_frame(cx);
        view
    }

    fn sync_frame(&mut self, cx: &mut Context<Self>) -> bool {
        let store_fid = self.store.read(cx).ui_frame_id;
        if store_fid == 0 || store_fid == self.last_frame_id {
            return false;
        }
        let last_fid = self.last_frame_id;
        let next = self
            .store
            .update(cx, |s, _| s.engine_mut().ui_copy_bgra(last_fid));
        if let Some(frame) = next {
            if let Some(rgba) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra) {
                let img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba)]));
                if let Some(old) = self.image.replace(img) {
                    self.retired_images.push(old);
                }
                self.last_frame_id = frame.frame_id;
                return true;
            }
        }
        false
    }

    fn submit_new_rule(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let sel = self.selector_input.read(cx).value().trim().to_string();
        if sel.is_empty() {
            return;
        }
        self.store.update(cx, |s, cx| {
            s.engine_mut().ui_add_rule(&sel);
            s.refresh_ui_builder(cx);
        });
        self.selector_input
            .update(cx, |st, cx| st.set_value("", window, cx));
    }

    fn begin_edit(
        &mut self,
        target: EditTarget,
        current: &str,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let initial = current.to_string();
        self.edit_target = Some(target);
        self.edit_input.update(cx, |st, cx| {
            st.set_value(initial, window, cx);
            st.focus(window, cx);
        });
        cx.notify();
    }

    fn commit_edit_input(&mut self, cx: &mut Context<Self>) {
        let Some(target) = self.edit_target.take() else {
            return;
        };
        let val = self.edit_input.read(cx).value().to_string();
        self.store.update(cx, |s, cx| {
            match target {
                EditTarget::Attr(name) => s.engine_mut().ui_set_attribute(&name, &val),
                EditTarget::Classes => s.engine_mut().ui_set_classes(&val),
                EditTarget::Style(prop) => {
                    if val.trim().is_empty() {
                        s.engine_mut().ui_unset_style(&prop);
                    } else {
                        s.engine_mut().ui_set_style(&prop, val.trim());
                    }
                }
            }
            s.refresh_ui_builder(cx);
        });
    }

    fn to_local(&self, pos: Point<Pixels>) -> (f32, f32, f32, f32) {
        let b = *self.canvas_bounds.borrow();
        (
            f32::from(pos.x - b.origin.x),
            f32::from(pos.y - b.origin.y),
            f32::from(b.size.width).max(1.0),
            f32::from(b.size.height).max(1.0),
        )
    }

    fn on_canvas_down(&mut self, ev: &MouseDownEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let (lx, ly, vw, vh) = self.to_local(ev.position);
        self.prev_mouse = (lx, ly);
        self.dragging = true;
        let btn = match ev.button {
            MouseButton::Right => 1,
            MouseButton::Middle => 2,
            _ => 0,
        };
        self.store.update(cx, |s, cx| {
            s.engine_mut()
                .ui_canvas_mouse_down(lx, ly, vw, vh, btn, ev.modifiers.alt);
            s.refresh_ui_builder(cx);
        });
    }

    fn on_canvas_move(&mut self, ev: &MouseMoveEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let (lx, ly, vw, vh) = self.to_local(ev.position);
        let dx = lx - self.prev_mouse.0;
        let dy = ly - self.prev_mouse.1;
        self.prev_mouse = (lx, ly);
        if self.dragging {
            if ev.pressed_button.is_none() {
                self.dragging = false;
                self.store.update(cx, |s, cx| {
                    s.engine_mut().ui_canvas_mouse_up();
                    s.refresh_ui_builder(cx);
                });
                return;
            }
            self.store.update(cx, |s, cx| {
                s.engine_mut().ui_canvas_mouse_drag(lx, ly, dx, dy);
                s.refresh_ui_builder(cx);
            });
        } else {
            self.store.update(cx, |s, _| {
                s.engine_mut().ui_canvas_mouse_move(lx, ly, vw, vh);
            });
        }
    }

    fn on_canvas_up(&mut self, _ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        if self.dragging {
            self.dragging = false;
            self.store.update(cx, |s, cx| {
                s.engine_mut().ui_canvas_mouse_up();
                s.refresh_ui_builder(cx);
            });
        }
    }

    fn on_canvas_wheel(
        &mut self,
        ev: &ScrollWheelEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let steps = match ev.delta {
            ScrollDelta::Lines(d) => d.y,
            ScrollDelta::Pixels(d) => f32::from(d.y) / 36.0,
        };
        if steps.abs() > 1e-4 {
            let ctrl = ev.modifiers.control || ev.modifiers.platform;
            self.store.update(cx, |s, cx| {
                s.engine_mut().ui_canvas_wheel(steps, ctrl);
                s.refresh_ui_builder(cx);
            });
        }
    }
}

impl Render for UiBuilderView {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        for old in self.retired_images.drain(..) {
            let _ = window.drop_image(old);
        }

        let ui = self.store.read(cx).ui_builder.clone();
        let filename = if ui.path.is_empty() {
            "No document".to_string()
        } else {
            ui.path
                .rsplit('/')
                .next()
                .unwrap_or(&ui.path)
                .to_string()
        };

        let title_bar = TitleBar::new().child(
            div()
                .size_full()
                .pr(px(10.0))
                .flex()
                .items_center()
                .justify_between()
                .gap(px(8.0))
                // Left: document title + file ops
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .min_w_0()
                        .child(icon(icons::LAYOUT_TEMPLATE, 13.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("UI Builder"),
                        )
                        .child(icon(icons::CHEVRON_RIGHT, 11.0, theme::text_disabled()))
                        .child(
                            div()
                                .truncate()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_secondary())
                                .child(filename),
                        )
                        .when(ui.dirty, |s| {
                            s.child(div().size(px(6.0)).rounded_full().bg(theme::warn_tint()))
                        }),
                )
                // Center: edit & canvas controls
                .when(ui.open, |el| {
                    let bounds_cell = self.canvas_bounds.clone();
                    el.child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(3.0))
                            .child(
                                icon_btn("ui-save", icons::SAVE, "Save document")
                                    .when(!ui.dirty, |s| s.opacity(0.45))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_save();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(icon_btn("ui-revert", icons::ROTATE_CCW, "Revert").on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().ui_revert();
                                        s.refresh_ui_builder(cx);
                                    });
                                }),
                            ))
                            .child(
                                icon_btn("ui-undo", icons::UNDO, "Undo")
                                    .when(!ui.can_undo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_undo();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ui-redo", icons::REDO, "Redo")
                                    .when(!ui.can_redo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_redo();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(vdivider())
                            .child(
                                icon_btn("ui-dup", icons::COPY, "Duplicate selected").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_duplicate();
                                            s.refresh_ui_builder(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(
                                icon_btn("ui-del", icons::TRASH, "Delete selected").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_delete();
                                            s.refresh_ui_builder(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn(
                                    "ui-preview",
                                    Some(icons::PLAY),
                                    "Preview",
                                    ui.preview_mode,
                                )
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().ui_set_preview_mode(!ui.preview_mode);
                                        s.refresh_ui_builder(cx);
                                    });
                                })),
                            )
                            .child(
                                segmented().children(CANVAS_PRESETS.iter().enumerate().map(
                                    |(i, (lbl, w, h))| {
                                        let active = ui.canvas_w == *w && ui.canvas_h == *h;
                                        let (pw, ph) = (*w, *h);
                                        segment(("ui-pre", i), None, *lbl, format!("{pw}×{ph}"), active)
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().ui_set_canvas_size(pw, ph, true);
                                                    s.refresh_ui_builder(cx);
                                                });
                                            }))
                                    },
                                )),
                            )
                            .child(
                                icon_btn("ui-fit", icons::FOCUS, "Fit canvas").on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        let b = *bounds_cell.borrow();
                                        let vw = f32::from(b.size.width).max(100.0);
                                        let vh = f32::from(b.size.height).max(100.0);
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_fit(vw, vh);
                                            s.refresh_ui_builder(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(
                                ghost_btn("ui-1to1", None, "1:1", false).on_click(cx.listener(
                                    |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_reset_zoom();
                                            s.refresh_ui_builder(cx);
                                        });
                                    },
                                )),
                            ),
                    )
                })
                // Right: Canvas | Code switch
                .child(
                    segmented()
                        .child(
                            segment(
                                "ui-mode-canvas",
                                Some(icons::LAYOUT_TEMPLATE),
                                "Canvas",
                                "",
                                self.center_mode == CenterMode::Canvas,
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.center_mode = CenterMode::Canvas;
                                cx.notify();
                            })),
                        )
                        .child(
                            segment(
                                "ui-mode-code",
                                Some(icons::CODE),
                                "Code",
                                "",
                                self.center_mode == CenterMode::Code,
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.center_mode = CenterMode::Code;
                                cx.notify();
                            })),
                        ),
                ),
        );

        // Empty / picker view if no .uxml is open
        if !ui.open {
            return div()
                .size_full()
                .flex()
                .flex_col()
                .bg(theme::bg_panel())
                .text_color(theme::text_primary())
                .font_family(theme::font_sans())
                .child(title_bar)
                .child(if ui.uxml_files.is_empty() {
                    theme::empty_state(
                        icons::LAYOUT_TEMPLATE,
                        "No UI documents in project",
                        "Create a .uxml file in the Project Browser (+ New -> UI Document) and click it to edit here.",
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
                        .p(px(24.0))
                        .child(
                            div()
                                .text_size(px(14.0))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("Open a UI Document (.uxml)"),
                        )
                        .child(
                            div()
                                .w(px(420.0))
                                .rounded(px(theme::RADIUS + 2.0))
                                .border_1()
                                .border_color(theme::border())
                                .bg(theme::bg_chrome())
                                .p(px(6.0))
                                .flex()
                                .flex_col()
                                .gap(px(2.0))
                                .children(ui.uxml_files.into_iter().enumerate().map(|(i, f)| {
                                    let path = f.clone();
                                    div()
                                        .id(("ui-pick-doc", i))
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
                                                s.engine_mut().ui_open(&path);
                                                s.refresh_ui_builder(cx);
                                            });
                                        }))
                                        .child(icon(icons::LAYOUT_TEMPLATE, 14.0, theme::accent_text()))
                                        .child(
                                            div()
                                                .flex_1()
                                                .truncate()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM + 0.5))
                                                .text_color(theme::text_primary())
                                                .child(f),
                                        )
                                })),
                        )
                        .into_any_element()
                });
        }

        // Compute overlays for live canvas
        let b = *self.canvas_bounds.borrow();
        let vw = f32::from(b.size.width).max(1.0);
        let vh = f32::from(b.size.height).max(1.0);
        let overlays = self.store.update(cx, |s, _| s.engine_mut().ui_overlays(vw, vh));
        let image_arc = self.image.clone();
        let bounds_cell = self.canvas_bounds.clone();
        let canvas_w = ui.canvas_w.max(1) as f32;
        let canvas_h = ui.canvas_h.max(1) as f32;
        let zoom = ui.zoom.max(0.05);

        // Left pane: StyleSheets + Hierarchy + Library
        let left_pane = div()
            .flex_none()
            .w(px(260.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_r_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .overflow_hidden()
            // StyleSheets
            .child(
                div()
                    .flex_none()
                    .max_h(px(190.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .h(px(28.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("StyleSheets"),
                            )
                            .child(
                                icon_btn("ui-new-sheet", icons::PLUS, "Create & attach new .uss")
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_create_sheet();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            ),
                    )
                    .child(
                        div()
                            .px(px(8.0))
                            .pb(px(6.0))
                            .flex()
                            .items_center()
                            .gap(px(4.0))
                            .child(div().flex_1().child(Input::new(&self.selector_input).small().h(px(28.0))))
                            .child(icon_btn("ui-add-rule", icons::PLUS, "Add selector").on_click(
                                cx.listener(|this, _, window, cx| {
                                    this.submit_new_rule(window, cx);
                                }),
                            )),
                    )
                    .child(
                        div()
                            .id("ui-sheets-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .px(px(4.0))
                            .pb(px(4.0))
                            .flex()
                            .flex_col()
                            .children(ui.sheets.iter().map(|sh| {
                                let si = sh.index as i32;
                                div()
                                    .flex()
                                    .flex_col()
                                    .child(
                                        div()
                                            .h(px(22.0))
                                            .px(px(6.0))
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .child(
                                                div()
                                                    .truncate()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS + 0.5))
                                                    .text_color(theme::text_muted())
                                                    .child(sh.src.clone()),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("ui-rm-sh", sh.index),
                                                    icons::CLOSE,
                                                    "Detach stylesheet",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().ui_remove_sheet(si);
                                                        s.refresh_ui_builder(cx);
                                                    });
                                                })),
                                            ),
                                    )
                                    .children(sh.rules.iter().map(|r| {
                                        let ri = r.index as i32;
                                        let is_sel = ui.selection.kind == "selector"
                                            && ui.selection.sheet == si
                                            && ui.selection.rule == ri;
                                        div()
                                            .id(("ui-rule", sh.index * 1000 + r.index))
                                            .h(px(22.0))
                                            .pl(px(14.0))
                                            .pr(px(4.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .when(is_sel, |s| s.bg(theme::bg_selected()))
                                            .hover(|s| s.bg(theme::bg_hover()))
                                            .cursor_pointer()
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().ui_select_selector(si, ri);
                                                    s.refresh_ui_builder(cx);
                                                });
                                            }))
                                            .child(
                                                div()
                                                    .truncate()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_SM))
                                                    .text_color(if is_sel {
                                                        theme::text_primary()
                                                    } else {
                                                        theme::accent_text()
                                                    })
                                                    .child(r.selector.clone()),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("ui-del-rule", sh.index * 1000 + r.index),
                                                    icons::TRASH,
                                                    "Delete rule",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().ui_delete_rule(si, ri);
                                                        s.refresh_ui_builder(cx);
                                                    });
                                                })),
                                            )
                                    }))
                            })),
                    ),
            )
            // Hierarchy
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .h(px(28.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Hierarchy"),
                            )
                            .child(meta_text(format!("{}", ui.hierarchy.len()))),
                    )
                    .child(
                        div()
                            .id("ui-hier-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .px(px(4.0))
                            .pb(px(4.0))
                            .flex()
                            .flex_col()
                            .children(ui.hierarchy.iter().enumerate().map(|(ix, n)| {
                                let is_sel = ui.selection.kind == "element"
                                    && ui.selection.element_path == n.path;
                                let p = n.path.clone();
                                let indent = (n.depth as f32) * 12.0 + 6.0;
                                div()
                                    .id(("ui-node", ix))
                                    .h(px(24.0))
                                    .pl(px(indent))
                                    .pr(px(6.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .flex()
                                    .items_center()
                                    .gap(px(5.0))
                                    .when(is_sel, |s| s.bg(theme::bg_selected()))
                                    .hover(|s| s.bg(theme::bg_hover()))
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_select_element(&p);
                                            s.refresh_ui_builder(cx);
                                        });
                                    }))
                                    .child(icon(
                                        icons::LAYERS,
                                        12.0,
                                        if is_sel {
                                            theme::accent_text()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(
                                        div()
                                            .flex_1()
                                            .truncate()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .text_color(if is_sel {
                                                theme::text_primary()
                                            } else {
                                                theme::text_secondary()
                                            })
                                            .child(n.label.clone()),
                                    )
                            })),
                    ),
            )
            // Library (click to insert into selected parent or root)
            .child(
                div()
                    .flex_none()
                    .h(px(210.0))
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .h(px(28.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Library"),
                            )
                            .child(meta_text("Click to add")),
                    )
                    .child(
                        div()
                            .id("ui-lib-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .px(px(6.0))
                            .pb(px(6.0))
                            .flex()
                            .flex_wrap()
                            .gap(px(4.0))
                            .children(ui.library.iter().enumerate().map(|(ix, item)| {
                                let tname = item.name.clone();
                                div()
                                    .id(("ui-lib", ix))
                                    .h(px(24.0))
                                    .px(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .bg(theme::bg_input())
                                    .border_1()
                                    .border_color(theme::border_subtle())
                                    .flex()
                                    .items_center()
                                    .gap(px(4.0))
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_secondary())
                                    .cursor_pointer()
                                    .hover(|s| {
                                        s.bg(theme::bg_hover())
                                            .border_color(theme::border_strong())
                                            .text_color(theme::text_primary())
                                    })
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_add_element(&tname, "");
                                            s.refresh_ui_builder(cx);
                                        });
                                    }))
                                    .child(icon(icons::PLUS, 11.0, theme::text_muted()))
                                    .child(item.name.clone())
                            })),
                    ),
            );

        // Center pane: Live Canvas or Code
        let center_pane = if self.center_mode == CenterMode::Canvas {
            div()
                .flex_1()
                .h_full()
                .relative()
                .bg(theme::bg_canvas())
                .overflow_hidden()
                .on_mouse_down(MouseButton::Left, cx.listener(Self::on_canvas_down))
                .on_mouse_down(MouseButton::Middle, cx.listener(Self::on_canvas_down))
                .on_mouse_move(cx.listener(Self::on_canvas_move))
                .on_mouse_up(MouseButton::Left, cx.listener(Self::on_canvas_up))
                .on_mouse_up(MouseButton::Middle, cx.listener(Self::on_canvas_up))
                .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_canvas_up))
                .on_scroll_wheel(cx.listener(Self::on_canvas_wheel))
                .child(
                    canvas(
                        move |bounds, _, _| {
                            *bounds_cell.borrow_mut() = bounds;
                            bounds
                        },
                        move |bounds, _, window, cx| {
                            if let Some(img) = image_arc.as_ref() {
                                // Match UIBuilder::ComputeCanvasOrigin centering
                                let draw_w = canvas_w * zoom;
                                let draw_h = canvas_h * zoom;
                                let ox = f32::from(bounds.origin.x)
                                    + (f32::from(bounds.size.width) - draw_w) * 0.5;
                                let oy = f32::from(bounds.origin.y)
                                    + (f32::from(bounds.size.height) - draw_h) * 0.5;
                                let img_bounds = Bounds::new(
                                    point(px(ox), px(oy)),
                                    size(px(draw_w), px(draw_h)),
                                );
                                let _ = window.paint_image(
                                    img_bounds,
                                    Corners::all(px(0.0)),
                                    img.clone(),
                                    0,
                                    false,
                                );
                            }
                            paint_overlays(bounds, &overlays, window, cx);
                        },
                    )
                    .size_full(),
                )
                .into_any_element()
        } else {
            let active_tab = self.code_tab.min(ui.sheets.len());
            let code_text = if active_tab == 0 {
                ui.uxml_code.clone()
            } else {
                ui.sheets
                    .get(active_tab - 1)
                    .map(|s| s.code.clone())
                    .unwrap_or_default()
            };
            div()
                .flex_1()
                .h_full()
                .bg(theme::bg_input())
                .flex()
                .flex_col()
                .child(
                    div()
                        .h(px(32.0))
                        .px(px(8.0))
                        .bg(theme::bg_chrome())
                        .border_b_1()
                        .border_color(theme::border_subtle())
                        .flex()
                        .items_center()
                        .gap(px(4.0))
                        .child(
                            ghost_btn("code-uxml", None, "UXML", active_tab == 0).on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.code_tab = 0;
                                    cx.notify();
                                }),
                            ),
                        )
                        .children(ui.sheets.iter().enumerate().map(|(i, sh)| {
                            let idx = i + 1;
                            ghost_btn(("code-sh", i), None, sh.src.clone(), active_tab == idx)
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.code_tab = idx;
                                    cx.notify();
                                }))
                        })),
                )
                .child(
                    div()
                        .id("ui-code-scroll")
                        .flex_1()
                        .overflow_y_scroll()
                        .p(px(12.0))
                        .font_family(theme::font_mono())
                        .text_size(px(11.5))
                        .text_color(theme::text_secondary())
                        .child(code_text),
                )
                .into_any_element()
        };

        // Right pane: Attributes + Classes + Style Groups
        let edit_target = self.edit_target.clone();
        let right_pane = div()
            .flex_none()
            .w(px(320.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_l_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .child(
                div()
                    .h(px(36.0))
                    .px(px(12.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .truncate()
                            .text_size(px(theme::TEXT_MD))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_primary())
                            .child(match ui.selection.kind.as_str() {
                                "element" => {
                                    if ui.selected_name.is_empty() {
                                        ui.selected_type.clone()
                                    } else {
                                        format!("{}  #{}", ui.selected_type, ui.selected_name)
                                    }
                                }
                                "selector" => ui.selected_selector.clone(),
                                _ => "Document".to_string(),
                            }),
                    )
                    .when(ui.selection.kind == "element", |s| {
                        let p = ui.selection.element_path.clone();
                        let p2 = p.clone();
                        s.child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(2.0))
                                .child(
                                    icon_btn("ui-wrap", icons::BOX, "Wrap in VisualElement")
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_wrap_element(&p);
                                                s.refresh_ui_builder(cx);
                                            });
                                        })),
                                )
                                .child(
                                    icon_btn("ui-unwrap", icons::MINUS, "Unwrap element")
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_unwrap_element(&p2);
                                                s.refresh_ui_builder(cx);
                                            });
                                        })),
                                ),
                        )
                    }),
            )
            .child(
                div()
                    .id("ui-insp-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .flex()
                    .flex_col()
                    // Element Attributes & Classes
                    .when(ui.selection.kind == "element", |el| {
                        let classes_val = ui.selected_classes.clone();
                        let editing_classes = edit_target == Some(EditTarget::Classes);
                        el.child(
                            div()
                                .p(px(10.0))
                                .gap(px(6.0))
                                .border_b_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .flex_col()
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_SM))
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text_secondary())
                                        .child("Attributes"),
                                )
                                // Classes row
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(8.0))
                                        .child(
                                            div()
                                                .w(px(84.0))
                                                .text_size(px(theme::TEXT_SM))
                                                .text_color(theme::text_muted())
                                                .child("class"),
                                        )
                                        .child(if editing_classes {
                                            div()
                                                .flex_1()
                                                .child(Input::new(&self.edit_input).small().h(px(28.0)))
                                                .into_any_element()
                                        } else {
                                            let cur = classes_val.clone();
                                            div()
                                                .id("ui-edit-classes")
                                                .flex_1()
                                                .h(px(24.0))
                                                .px(px(6.0))
                                                .rounded(px(theme::RADIUS_SM))
                                                .bg(theme::bg_input())
                                                .border_1()
                                                .border_color(theme::border_subtle())
                                                .flex()
                                                .items_center()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM))
                                                .text_color(if cur.is_empty() {
                                                    theme::text_disabled()
                                                } else {
                                                    theme::text_primary()
                                                })
                                                .cursor_text()
                                                .on_click(cx.listener(move |this, _, window, cx| {
                                                    this.begin_edit(
                                                        EditTarget::Classes,
                                                        &cur,
                                                        window,
                                                        cx,
                                                    );
                                                }))
                                                .child(if classes_val.is_empty() {
                                                    "none".to_string()
                                                } else {
                                                    classes_val
                                                })
                                                .into_any_element()
                                        }),
                                )
                                // Attributes
                                .children(ui.attributes.iter().enumerate().map(|(ai, attr)| {
                                    let aname = attr.name.clone();
                                    let aval = attr.value.clone();
                                    let is_editing =
                                        edit_target == Some(EditTarget::Attr(aname.clone()));
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(8.0))
                                        .child(
                                            div()
                                                .w(px(84.0))
                                                .truncate()
                                                .text_size(px(theme::TEXT_SM))
                                                .text_color(if attr.is_set {
                                                    theme::text_primary()
                                                } else {
                                                    theme::text_muted()
                                                })
                                                .child(aname.clone()),
                                        )
                                        .child(if is_editing {
                                            div()
                                                .flex_1()
                                                .child(Input::new(&self.edit_input).small().h(px(28.0)))
                                                .into_any_element()
                                        } else {
                                            let cur = aval.clone();
                                            let target_name = aname.clone();
                                            div()
                                                .id(("ui-attr", ai))
                                                .flex_1()
                                                .h(px(24.0))
                                                .px(px(6.0))
                                                .rounded(px(theme::RADIUS_SM))
                                                .bg(theme::bg_input())
                                                .border_1()
                                                .border_color(theme::border_subtle())
                                                .flex()
                                                .items_center()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM))
                                                .text_color(if aval.is_empty() {
                                                    theme::text_disabled()
                                                } else {
                                                    theme::text_primary()
                                                })
                                                .cursor_text()
                                                .on_click(cx.listener(move |this, _, window, cx| {
                                                    this.begin_edit(
                                                        EditTarget::Attr(target_name.clone()),
                                                        &cur,
                                                        window,
                                                        cx,
                                                    );
                                                }))
                                                .child(if aval.is_empty() {
                                                    "—".to_string()
                                                } else {
                                                    aval
                                                })
                                                .into_any_element()
                                        })
                                })),
                        )
                    })
                    // Style Groups
                    .children(ui.style_groups.iter().enumerate().map(|(gi, grp)| {
                        let gname = grp.name.clone();
                        let gname_toggle = gname.clone();
                        let collapsed = self.collapsed_groups.contains(&gname);
                        let set_count = grp.properties.iter().filter(|p| p.is_set).count();
                        div()
                            .border_b_1()
                            .border_color(theme::border_subtle())
                            .flex()
                            .flex_col()
                            .child(
                                div()
                                    .id(("ui-sgrp", gi))
                                    .h(px(30.0))
                                    .px(px(10.0))
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .hover(|s| s.bg(theme::bg_hover()))
                                    .cursor_pointer()
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        if !this.collapsed_groups.remove(&gname_toggle) {
                                            this.collapsed_groups.insert(gname_toggle.clone());
                                        }
                                        cx.notify();
                                    }))
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(6.0))
                                            .child(icon(
                                                if collapsed {
                                                    icons::CHEVRON_RIGHT
                                                } else {
                                                    icons::CHEVRON_DOWN
                                                },
                                                11.0,
                                                theme::text_muted(),
                                            ))
                                            .child(
                                                div()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .font_weight(FontWeight::SEMIBOLD)
                                                    .text_color(theme::text_primary())
                                                    .child(gname),
                                            ),
                                    )
                                    .when(set_count > 0, |s| {
                                        s.child(accent_badge(format!("{set_count}")))
                                    }),
                            )
                            .when(!collapsed, |s| {
                                s.child(
                                    div()
                                        .px(px(10.0))
                                        .pb(px(8.0))
                                        .flex()
                                        .flex_col()
                                        .gap(px(4.0))
                                        .children(grp.properties.iter().enumerate().map(
                                            |(pi, prop)| {
                                                let pname = prop.name.clone();
                                                let pval = prop.value.clone();
                                                let is_editing = edit_target
                                                    == Some(EditTarget::Style(pname.clone()));
                                                let pname_unset = pname.clone();
                                                div()
                                                    .flex()
                                                    .items_center()
                                                    .gap(px(6.0))
                                                    .child(
                                                        div()
                                                            .w(px(108.0))
                                                            .truncate()
                                                            .font_family(theme::font_mono())
                                                            .text_size(px(theme::TEXT_XS + 0.5))
                                                            .text_color(if prop.is_set {
                                                                theme::accent_text()
                                                            } else {
                                                                theme::text_muted()
                                                            })
                                                            .child(pname.clone()),
                                                    )
                                                    .child(if is_editing {
                                                        div()
                                                            .flex_1()
                                                            .child(
                                                                Input::new(&self.edit_input)
                                                                    .small()
                                                                    .h(px(28.0)),
                                                            )
                                                            .into_any_element()
                                                    } else {
                                                        let cur = pval.clone();
                                                        let target_prop = pname.clone();
                                                        div()
                                                            .id(("ui-sp", gi * 1000 + pi))
                                                            .flex_1()
                                                            .h(px(22.0))
                                                            .px(px(6.0))
                                                            .rounded(px(theme::RADIUS_SM))
                                                            .bg(theme::bg_input())
                                                            .border_1()
                                                            .border_color(if prop.is_set {
                                                                theme::border_strong()
                                                            } else {
                                                                theme::border_subtle()
                                                            })
                                                            .flex()
                                                            .items_center()
                                                            .font_family(theme::font_mono())
                                                            .text_size(px(theme::TEXT_XS + 0.5))
                                                            .text_color(if prop.is_set {
                                                                theme::text_primary()
                                                            } else {
                                                                theme::text_disabled()
                                                            })
                                                            .cursor_text()
                                                            .on_click(cx.listener(
                                                                move |this, _, window, cx| {
                                                                    this.begin_edit(
                                                                        EditTarget::Style(
                                                                            target_prop.clone(),
                                                                        ),
                                                                        &cur,
                                                                        window,
                                                                        cx,
                                                                    );
                                                                },
                                                            ))
                                                            .child(if pval.is_empty() {
                                                                "auto".to_string()
                                                            } else {
                                                                pval
                                                            })
                                                            .into_any_element()
                                                    })
                                                    .when(prop.is_set, |row| {
                                                        row.child(
                                                            icon_btn(
                                                                ("ui-sp-clr", gi * 1000 + pi),
                                                                icons::CLOSE,
                                                                "Unset style",
                                                            )
                                                            .on_click(cx.listener(
                                                                move |this, _, _, cx| {
                                                                    this.store.update(
                                                                        cx,
                                                                        |s, cx| {
                                                                            s.engine_mut()
                                                                                .ui_unset_style(
                                                                                    &pname_unset,
                                                                                );
                                                                            s.refresh_ui_builder(
                                                                                cx,
                                                                            );
                                                                        },
                                                                    );
                                                                },
                                                            )),
                                                        )
                                                    })
                                            },
                                        )),
                                )
                            })
                    })),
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
                    .child(center_pane)
                    .child(right_pane),
            )
    }
}

pub fn open_or_focus_ui_builder(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).ui_builder_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(1320.0), px(820.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("UI Builder".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(900.0), px(560.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| UiBuilderView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.ui_builder_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_ui_builder(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).ui_builder_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.ui_builder_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_ui_builder(store, cx);
}
