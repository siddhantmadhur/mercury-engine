// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Console panel: independent level & source filters, text search, scaled
//! monospace output, and click-to-jump on script file:line diagnostics.

use crate::store::EditorStore;
use crate::theme::{self, ghost_btn, icon, icon_btn, icons, panel_title, panel_toolbar, vdivider};
use gpui::{
    App, AppContext, Context, Entity, EventEmitter, FocusHandle, Focusable, InteractiveElement,
    IntoElement, ParentElement, Render, ScrollHandle, ScrollWheelEvent, StatefulInteractiveElement,
    Styled, Window, div, prelude::FluentBuilder as _, px,
};
use gpui_component::Sizable as _;
use gpui_component::dock::{Panel, PanelEvent};
use gpui_component::input::{Input, InputEvent, InputState};

pub struct ConsolePanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    search_input: Entity<InputState>,
    scroll_handle: ScrollHandle,
    auto_scroll: bool,
    show_info: bool,
    show_warn: bool,
    show_error: bool,
    show_editor: bool,
    show_build: bool,
    show_game: bool,
    show_vcs: bool,
    last_key: (usize, i32),
}

impl EventEmitter<PanelEvent> for ConsolePanel {}

impl Focusable for ConsolePanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for ConsolePanel {
    fn panel_name(&self) -> &'static str {
        "Console"
    }

    fn title(&mut self, _window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        panel_title(icons::TERMINAL, "Console")
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

impl ConsolePanel {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let key = (s.state.console_version, s.state.console_text_scale);
            if key != this.last_key {
                let version_changed = key.0 != this.last_key.0;
                this.last_key = key;
                if version_changed && this.auto_scroll {
                    this.scroll_handle.scroll_to_bottom();
                }
                cx.notify();
            }
        })
        .detach();
        let search_input = cx.new(|cx| InputState::new(window, cx).placeholder("Filter console…"));
        cx.subscribe_in(&search_input, window, |_, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                cx.notify();
            }
        })
        .detach();
        let scroll_handle = ScrollHandle::new();
        scroll_handle.scroll_to_bottom();
        Self {
            store,
            focus_handle: cx.focus_handle(),
            search_input,
            scroll_handle,
            auto_scroll: true,
            show_info: true,
            show_warn: true,
            show_error: true,
            show_editor: true,
            show_build: true,
            show_game: true,
            show_vcs: true,
            last_key: (usize::MAX, 0),
        }
    }
}

impl Render for ConsolePanel {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let (lines, text_scale) = {
            let s = self.store.read(cx);
            (s.console.clone(), s.state.console_text_scale.clamp(50, 300))
        };
        let font_px = (11.5 * (text_scale as f32 / 100.0)).clamp(8.5, 28.0);
        let q = self.search_input.read(cx).value().to_lowercase();

        let n_info = lines.iter().filter(|l| l.level == "info").count();
        let n_warn = lines.iter().filter(|l| l.level == "warn").count();
        let n_err = lines.iter().filter(|l| l.level == "error").count();

        let filtered: Vec<_> = lines
            .into_iter()
            .filter(|l| {
                let lvl_ok = match l.level.as_str() {
                    "error" => self.show_error,
                    "warn" => self.show_warn,
                    _ => self.show_info,
                };
                let src_ok = match l.source.as_str() {
                    "build" => self.show_build,
                    "game" => self.show_game,
                    "git" | "lore" => self.show_vcs,
                    _ => self.show_editor,
                };
                let q_ok = q.is_empty()
                    || l.text.to_lowercase().contains(&q)
                    || l.source.to_lowercase().contains(&q);
                lvl_ok && src_ok && q_ok
            })
            .collect();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            .child(
                panel_toolbar()
                    .bg(theme::bg_chrome())
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(5.0))
                            .child(
                                div()
                                    .id("log-info")
                                    .h(px(22.0))
                                    .px(px(8.0))
                                    .gap(px(5.0))
                                    .rounded_full()
                                    .bg(if self.show_info {
                                        theme::bg_elevated()
                                    } else {
                                        theme::bg_input()
                                    })
                                    .border_1()
                                    .border_color(if self.show_info {
                                        theme::border_strong()
                                    } else {
                                        theme::border()
                                    })
                                    .flex()
                                    .items_center()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .font_weight(gpui::FontWeight::SEMIBOLD)
                                    .text_color(if self.show_info {
                                        theme::text_primary()
                                    } else {
                                        theme::text_muted()
                                    })
                                    .cursor_pointer()
                                    .hover(|s| s.border_color(theme::border_strong()))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.show_info = !this.show_info;
                                        cx.notify();
                                    }))
                                    .child(icon(
                                        icons::INFO,
                                        11.5,
                                        if self.show_info {
                                            theme::text_primary()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(format!("{n_info}")),
                            )
                            .child(
                                div()
                                    .id("log-warn")
                                    .h(px(22.0))
                                    .px(px(8.0))
                                    .gap(px(5.0))
                                    .rounded_full()
                                    .bg(if self.show_warn && n_warn > 0 {
                                        theme::warn_bg()
                                    } else if self.show_warn {
                                        theme::bg_elevated()
                                    } else {
                                        theme::bg_input()
                                    })
                                    .border_1()
                                    .border_color(if self.show_warn {
                                        theme::border_strong()
                                    } else {
                                        theme::border()
                                    })
                                    .flex()
                                    .items_center()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .font_weight(gpui::FontWeight::SEMIBOLD)
                                    .text_color(if self.show_warn && n_warn > 0 {
                                        theme::warn_tint()
                                    } else if self.show_warn {
                                        theme::text_secondary()
                                    } else {
                                        theme::text_muted()
                                    })
                                    .cursor_pointer()
                                    .hover(|s| s.border_color(theme::border_strong()))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.show_warn = !this.show_warn;
                                        cx.notify();
                                    }))
                                    .child(icon(
                                        icons::TRIANGLE_ALERT,
                                        11.5,
                                        if self.show_warn && n_warn > 0 {
                                            theme::warn_tint()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(format!("{n_warn}")),
                            )
                            .child(
                                div()
                                    .id("log-err")
                                    .h(px(22.0))
                                    .px(px(8.0))
                                    .gap(px(5.0))
                                    .rounded_full()
                                    .bg(if self.show_error && n_err > 0 {
                                        theme::err_bg()
                                    } else {
                                        theme::bg_input()
                                    })
                                    .border_1()
                                    .border_color(if self.show_error && n_err > 0 {
                                        theme::err_tint()
                                    } else {
                                        theme::border()
                                    })
                                    .flex()
                                    .items_center()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .font_weight(gpui::FontWeight::SEMIBOLD)
                                    .text_color(if self.show_error && n_err > 0 {
                                        theme::err_fg()
                                    } else {
                                        theme::text_muted()
                                    })
                                    .cursor_pointer()
                                    .hover(|s| s.border_color(theme::border_strong()))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.show_error = !this.show_error;
                                        cx.notify();
                                    }))
                                    .child(icon(
                                        icons::CIRCLE_X,
                                        11.5,
                                        if self.show_error && n_err > 0 {
                                            theme::err_tint()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(format!("{n_err}")),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn("src-ed", None, "Editor", self.show_editor).on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.show_editor = !this.show_editor;
                                        cx.notify();
                                    }),
                                ),
                            )
                            .child(
                                ghost_btn("src-bld", None, "Build", self.show_build).on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.show_build = !this.show_build;
                                        cx.notify();
                                    }),
                                ),
                            )
                            .child(
                                ghost_btn("src-game", None, "Game", self.show_game).on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.show_game = !this.show_game;
                                        cx.notify();
                                    }),
                                ),
                            )
                            .child(
                                ghost_btn("src-vcs", None, "VCS", self.show_vcs).on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.show_vcs = !this.show_vcs;
                                        cx.notify();
                                    }),
                                ),
                            ),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(
                                div()
                                    .w(px(180.0))
                                    .child(Input::new(&self.search_input).small().h(px(28.0))),
                            )
                            .child(
                                ghost_btn(
                                    "log-autoscroll",
                                    Some(icons::ARROW_DOWN),
                                    "Follow",
                                    self.auto_scroll,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.auto_scroll = !this.auto_scroll;
                                    if this.auto_scroll {
                                        this.scroll_handle.scroll_to_bottom();
                                    }
                                    cx.notify();
                                })),
                            )
                            .child(
                                icon_btn("log-clear", icons::TRASH, "Clear console").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.console_clear(cx));
                                    }),
                                ),
                            ),
                    ),
            )
            .child(if filtered.is_empty() {
                theme::empty_state(
                    icons::TERMINAL,
                    "No messages",
                    "Log output will appear here",
                )
                .into_any_element()
            } else {
                div()
                    .id("console-scroll")
                    .flex_1()
                    .bg(theme::bg_canvas())
                    .overflow_y_scroll()
                    .track_scroll(&self.scroll_handle)
                    .on_scroll_wheel(cx.listener(|this, ev: &ScrollWheelEvent, _, cx| {
                        let dy = ev.delta.pixel_delta(px(20.0)).y;
                        let max_y = this.scroll_handle.max_offset().height;
                        let next_y = (this.scroll_handle.offset().y + dy).clamp(-max_y, px(0.0));
                        let at_bottom = max_y <= px(1.0) || next_y <= -(max_y - px(24.0));
                        if dy > px(0.0) && !at_bottom {
                            if this.auto_scroll {
                                this.auto_scroll = false;
                                cx.notify();
                            }
                        } else if dy < px(0.0) && at_bottom && !this.auto_scroll {
                            this.auto_scroll = true;
                            cx.notify();
                        }
                    }))
                    .py(px(4.0))
                    .flex()
                    .flex_col()
                    .children(filtered.into_iter().enumerate().map(|(ix, line)| {
                        let (glyph, tint, text_col) = match line.level.as_str() {
                            "error" => (icons::CIRCLE_X, theme::err_tint(), theme::err_tint()),
                            "warn" => (
                                icons::TRIANGLE_ALERT,
                                theme::warn_tint(),
                                theme::warn_tint(),
                            ),
                            _ => (icons::INFO, theme::text_disabled(), theme::text_secondary()),
                        };
                        let row_bg = match line.level.as_str() {
                            "error" => Some(theme::err_bg().opacity(0.45)),
                            "warn" => Some(theme::warn_bg().opacity(0.6)),
                            _ => None,
                        };
                        let text_for_jump = line.text.clone();
                        div()
                            .id(("log-row", ix))
                            .w_full()
                            .flex_none()
                            .px(px(10.0))
                            .py(px(3.0))
                            .flex()
                            .items_start()
                            .gap(px(8.0))
                            .when_some(row_bg, |s, bg| s.bg(bg))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, _| {
                                    s.console_open_script_location(&text_for_jump);
                                });
                            }))
                            .child(div().pt(px(2.0)).child(icon(glyph, 12.0, tint)))
                            .child(
                                div()
                                    .flex_none()
                                    .pt(px(1.0))
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .font_weight(gpui::FontWeight::SEMIBOLD)
                                    .text_color(theme::text_primary())
                                    .child(format!("[{}]", line.source)),
                            )
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .font_family(theme::font_mono())
                                    .text_size(px(font_px))
                                    .text_color(text_col)
                                    .child(line.text),
                            )
                    }))
                    .into_any_element()
            })
    }
}
