// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for the Flamegraph CPU Profiler.

use crate::store::EditorStore;
use crate::theme::{self, badge, ghost_btn, icon, icon_btn, icons};
use gpui::{
    App, AppContext, Bounds, Context, Entity, FontWeight, Hsla, InteractiveElement, IntoElement,
    ParentElement, Render, StatefulInteractiveElement, Styled, Window, WindowBounds,
    WindowOptions, div, prelude::FluentBuilder as _, px, rgb, size,
};
use gpui_component::{Root, TitleBar};

pub struct ProfilerView {
    store: Entity<EditorStore>,
    selected_frame: u64,
    zoom_range: Option<(f64, f64)>,
    selected_span: Option<(String, String, f64, f64)>,
    last_rev: u64,
}

fn category_color(cat: &str) -> Hsla {
    match cat {
        "render" | "gpu" => rgb(0xe5e2e1).into(),
        "physics" => rgb(0xc6c6cb).into(),
        "ui" => rgb(0xd1c4be).into(),
        "editor" => rgb(0x909095).into(),
        _ => rgb(0xa8a8ad).into(),
    }
}

impl ProfilerView {
    pub fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let rev = store.read(cx).profiler_rev;
            if rev != this.last_rev {
                this.last_rev = rev;
                cx.notify();
            }
        })
        .detach();
        Self {
            store,
            selected_frame: 0,
            zoom_range: None,
            selected_span: None,
            last_rev: u64::MAX,
        }
    }
}

impl Render for ProfilerView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let prof = self
            .store
            .update(cx, |s, _| s.prof_state(self.selected_frame));

        let max_ms = prof
            .frames
            .iter()
            .map(|f| f.total_ms)
            .fold(16.7f64, f64::max);
        let slowest = prof
            .frames
            .iter()
            .max_by(|a, b| a.total_ms.total_cmp(&b.total_ms))
            .map(|f| f.index);
        let frame_total = prof.selected_ms.max(0.01);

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
                        .child(icon(icons::FLAME, 14.0, theme::text_secondary()))
                        .child(
                            div()
                                .font_family(theme::font_title())
                                .text_size(px(14.0))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("Flamegraph Profiler"),
                        )
                        .child(badge(format!("{:.2} ms", prof.selected_ms)))
                        .when(self.zoom_range.is_some(), |el| {
                            el.child(
                                ghost_btn("prof-rzoom", Some(icons::ROTATE_CCW), "Reset Zoom", false)
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.zoom_range = None;
                                        cx.notify();
                                    })),
                            )
                        }),
                )
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(4.0))
                        .child(
                            ghost_btn(
                                "prof-rec",
                                Some(if prof.recording {
                                    icons::PAUSE
                                } else {
                                    icons::PLAY
                                }),
                                if prof.recording { "Pause" } else { "Resume" },
                                !prof.recording,
                            )
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().prof_set_recording(!prof.recording);
                                    cx.notify();
                                });
                            })),
                        )
                        .when_some(slowest, |el, sidx| {
                            el.child(
                                ghost_btn("prof-slow", Some(icons::ACTIVITY), "Slowest", false)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.selected_frame = sidx;
                                        cx.notify();
                                    })),
                            )
                        })
                        .child(
                            ghost_btn("prof-live", None, "Live", self.selected_frame == 0)
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.selected_frame = 0;
                                    cx.notify();
                                })),
                        )
                        .child(icon_btn("prof-clear", icons::TRASH, "Clear history").on_click(
                            cx.listener(|this, _, _, cx| {
                                this.selected_frame = 0;
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().prof_clear();
                                    cx.notify();
                                });
                            }),
                        )),
                ),
        );

        // Group spans by depth for clean flamegraph rows
        let max_depth = prof.spans.iter().map(|s| s.depth).max().unwrap_or(0).min(12);

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(title_bar)
            // Rolling frame-time bar chart
            .child(
                div()
                    .flex_none()
                    .h(px(110.0))
                    .px(px(10.0))
                    .py(px(8.0))
                    .bg(theme::bg_input())
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_end()
                    .gap(px(1.0))
                    .children(prof.frames.iter().enumerate().map(|(i, fr)| {
                        let ratio = (fr.total_ms / max_ms).clamp(0.04, 1.0) as f32;
                        let is_sel = fr.index == prof.selected_frame;
                        let fidx = fr.index;
                        let bar_col = if is_sel {
                            theme::accent()
                        } else if fr.total_ms > 16.7 {
                            theme::err_tint()
                        } else if fr.total_ms > 8.3 {
                            theme::warn_tint()
                        } else {
                            theme::success()
                        };
                        div()
                            .id(("prof-bar", i))
                            .flex_1()
                            .h(px(ratio * 88.0))
                            .rounded_t(px(2.0))
                            .bg(bar_col.opacity(if is_sel { 1.0 } else { 0.72 }))
                            .hover(|s| s.bg(theme::accent_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.selected_frame = fidx;
                                cx.notify();
                            }))
                    })),
            )
            // Hierarchical flamegraph rows (exact start_ms horizontal layout + click-to-zoom)
            .child({
                let (view_start, view_end) = self.zoom_range.unwrap_or((0.0, frame_total));
                let view_span = (view_end - view_start).max(0.001);
                div()
                    .id("prof-spans-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(12.0))
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .when_some(self.selected_span.clone(), |el, (sname, scat, sdur, sstart)| {
                        let pct = (sdur / frame_total) * 100.0;
                        el.child(
                            div()
                                .px(px(10.0))
                                .py(px(6.0))
                                .mb(px(4.0))
                                .rounded(px(theme::RADIUS_SM))
                                .bg(theme::bg_chrome())
                                .border_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .items_center()
                                .gap(px(10.0))
                                .text_size(px(theme::TEXT_SM))
                                .child(badge(scat))
                                .child(
                                    div()
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text_primary())
                                        .child(sname),
                                )
                                .child(
                                    div()
                                        .font_family(theme::font_mono())
                                        .text_color(theme::text_secondary())
                                        .child(format!(
                                            "{sdur:.3} ms ({pct:.1}%) · @{sstart:.2} ms"
                                        )),
                                ),
                        )
                    })
                    .children((0..=max_depth).map(|depth| {
                        let row_spans: Vec<_> = prof
                            .spans
                            .iter()
                            .filter(|s| {
                                s.depth == depth
                                    && s.duration_ms > 0.005
                                    && s.start_ms + s.duration_ms >= view_start
                                    && s.start_ms <= view_end
                            })
                            .cloned()
                            .collect();
                        div()
                            .w_full()
                            .h(px(24.0))
                            .relative()
                            .children(row_spans.into_iter().enumerate().map(|(si, sp)| {
                                let clamped_start = sp.start_ms.max(view_start);
                                let clamped_end = (sp.start_ms + sp.duration_ms).min(view_end);
                                let left_frac =
                                    ((clamped_start - view_start) / view_span).clamp(0.0, 0.99)
                                        as f32;
                                let width_frac =
                                    ((clamped_end - clamped_start) / view_span).clamp(0.006, 1.0)
                                        as f32;
                                let col = category_color(&sp.category);
                                let sp_start = sp.start_ms;
                                let sp_dur = sp.duration_ms;
                                let sp_name = sp.name.clone();
                                let sp_cat = sp.category.clone();
                                div()
                                    .id(("prof-sp", (depth as usize) * 1000 + si))
                                    .absolute()
                                    .top(px(0.0))
                                    .bottom(px(0.0))
                                    .left(gpui::relative(left_frac))
                                    .w(gpui::relative(width_frac))
                                    .px(px(5.0))
                                    .rounded(px(3.0))
                                    .bg(col.opacity(0.30))
                                    .border_1()
                                    .border_color(col.opacity(0.65))
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .gap(px(4.0))
                                    .overflow_hidden()
                                    .cursor_pointer()
                                    .hover(|s| s.bg(col.opacity(0.48)))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.selected_span = Some((
                                            sp_name.clone(),
                                            sp_cat.clone(),
                                            sp_dur,
                                            sp_start,
                                        ));
                                        this.zoom_range = Some((sp_start, sp_start + sp_dur));
                                        cx.notify();
                                    }))
                                    .child(
                                        div()
                                            .truncate()
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_primary())
                                            .child(sp.name),
                                    )
                                    .child(
                                        div()
                                            .flex_none()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .text_color(theme::text_secondary())
                                            .child(format!("{:.2}ms", sp.duration_ms)),
                                    )
                            }))
                    }))
            })
    }
}

pub fn open_or_focus_profiler(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).profiler_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(980.0), px(580.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Flamegraph Profiler".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(680.0), px(400.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| ProfilerView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.profiler_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_profiler(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).profiler_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.profiler_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_profiler(store, cx);
}
