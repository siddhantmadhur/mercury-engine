// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Non-blocking floating overlay cards for Phase B:
//! - B1: Per-client connection approval ("Pending agent connection: <client>")
//!   with Read only / Assets & scripts / Full / Deny choices.
//! - B2: Plan/review cards showing operations and before/after diffs with
//!   Accept / Reject / Reject with note.

use crate::store::EditorStore;
use crate::theme::{self, accent_badge, badge, ghost_btn, icon, icons, primary_btn};
use gpui::{
    AppContext, Context, Entity, FontWeight, InteractiveElement, IntoElement, ParentElement, Render,
    StatefulInteractiveElement, Styled, Window, div, prelude::FluentBuilder as _, px,
};
use gpui_component::Sizable as _;
use gpui_component::input::{Input, InputState};

pub struct ReviewCardOverlay {
    store: Entity<EditorStore>,
    note_input: Entity<InputState>,
    last_consent_rev: u64,
}

impl ReviewCardOverlay {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let last_consent_rev = store.read(cx).consent_rev;
        cx.observe(&store, |this, store, cx| {
            let rev = store.read(cx).consent_rev;
            if rev != this.last_consent_rev {
                this.last_consent_rev = rev;
                cx.notify();
            }
        })
        .detach();
        let note_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("Optional rejection note…"));
        Self {
            store,
            note_input,
            last_consent_rev,
        }
    }

    fn format_diff_lines(diff_json: &str) -> Vec<(String, String)> {
        let Ok(val) = serde_json::from_str::<serde_json::Value>(diff_json) else {
            return vec![("diff".to_string(), diff_json.to_string())];
        };
        let mut out = Vec::new();
        if let Some(changes) = val.get("changes").and_then(|c| c.as_array()) {
            for ch in changes.iter().take(12) {
                let title = if let Some(field) = ch.get("field").and_then(|f| f.as_str()) {
                    let target = ch
                        .get("target")
                        .and_then(|t| t.as_str())
                        .map(|t| format!("{t}: "))
                        .unwrap_or_default();
                    format!("{target}{field}")
                } else {
                    let op = ch.get("op").and_then(|o| o.as_str()).unwrap_or("edit");
                    let target = ch.get("target").and_then(|t| t.as_str()).unwrap_or("");
                    if target.is_empty() {
                        op.to_string()
                    } else {
                        format!("{op} {target}")
                    }
                };
                let before = ch.get("before").filter(|v| !v.is_null());
                let after = ch.get("after").filter(|v| !v.is_null());
                let detail = match (before, after) {
                    (Some(b), Some(a)) => format!("{b} → {a}"),
                    (None, Some(a)) => format!("+ {a}"),
                    (Some(b), None) => format!("- {b}"),
                    (None, None) => String::new(),
                };
                out.push((title, detail));
            }
            if changes.len() > 12 {
                out.push((
                    format!("+{} more change(s)", changes.len() - 12),
                    String::new(),
                ));
            }
        }
        out
    }
}

impl Render for ReviewCardOverlay {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let consent = self.store.read(cx).consent.clone();
        if consent.pending_approvals.is_empty() && consent.pending_reviews.is_empty() {
            return div().into_any_element();
        }

        let mut cards = div()
            .absolute()
            .top(px(44.0))
            .right(px(14.0))
            .w(px(390.0))
            .max_h(px(560.0))
            .flex()
            .flex_col()
            .gap(px(10.0));

        // B1: Pending agent connection approvals
        for approval in consent.pending_approvals {
            let client = approval.client.clone();
            let c_read = client.clone();
            let c_assets = client.clone();
            let c_full = client.clone();
            let c_deny = client.clone();
            let id_prefix = format!("approve-{}", approval.id);

            cards = cards.child(
                div()
                    .w_full()
                    .p(px(12.0))
                    .rounded(px(theme::RADIUS_MD))
                    .bg(theme::bg_chrome())
                    .border_1()
                    .border_color(theme::accent())
                    .flex()
                    .flex_col()
                    .gap(px(8.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(icon(icons::LOCK, 14.0, theme::accent()))
                            .child(
                                div()
                                    .flex_1()
                                    .font_family(theme::font_title())
                                    .text_size(px(14.0))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_primary())
                                    .child(format!("Pending agent connection: {client}")),
                            ),
                    )
                    .child(
                        div()
                            .text_size(px(theme::TEXT_XS + 0.5))
                            .text_color(theme::text_secondary())
                            .child(format!(
                                "Requested `{}`. Choose a per-project scope (local consent, not an OS security boundary):",
                                approval.first_tool
                            )),
                    )
                    .child(
                        div()
                            .flex()
                            .flex_wrap()
                            .items_center()
                            .gap(px(6.0))
                            .child(
                                ghost_btn(
                                    gpui::SharedString::from(format!("{id_prefix}-read")),
                                    None,
                                    "Read only",
                                    false,
                                )
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.resolve_client_approval(&c_read, "read", cx);
                                    });
                                })),
                            )
                            .child(
                                ghost_btn(
                                    gpui::SharedString::from(format!("{id_prefix}-assets")),
                                    None,
                                    "Assets & scripts",
                                    false,
                                )
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.resolve_client_approval(&c_assets, "assets", cx);
                                    });
                                })),
                            )
                            .child(
                                primary_btn(
                                    gpui::SharedString::from(format!("{id_prefix}-full")),
                                    Some(icons::CHECK),
                                    "Full",
                                )
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.resolve_client_approval(&c_full, "full", cx);
                                    });
                                })),
                            )
                            .child(
                                ghost_btn(
                                    gpui::SharedString::from(format!("{id_prefix}-deny")),
                                    Some(icons::CIRCLE_X),
                                    "Deny",
                                    false,
                                )
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.resolve_client_approval(&c_deny, "deny", cx);
                                    });
                                })),
                            ),
                    ),
            );
        }

        // B2: Pending edit review card (show the oldest pending review first)
        if let Some(review) = consent.pending_reviews.first().cloned() {
            let diff_lines = Self::format_diff_lines(&review.diff_json);
            let rev_id_accept = review.id;
            let rev_id_reject = review.id;
            let note_in = self.note_input.clone();
            let note_in_clear = self.note_input.clone();
            let win_h = window.window_handle();

            cards = cards.child(
                div()
                    .w_full()
                    .p(px(12.0))
                    .rounded(px(theme::RADIUS_MD))
                    .bg(theme::bg_chrome())
                    .border_1()
                    .border_color(theme::border_strong())
                    .flex()
                    .flex_col()
                    .gap(px(8.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(icon(icons::PENCIL, 14.0, theme::accent()))
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .truncate()
                                    .font_family(theme::font_title())
                                    .text_size(px(14.0))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_primary())
                                    .child("Review agent edit"),
                            )
                            .child(accent_badge(review.client.clone()))
                            .when(consent.pending_reviews.len() > 1, |el| {
                                el.child(badge(format!(
                                    "+{}",
                                    consent.pending_reviews.len() - 1
                                )))
                            }),
                    )
                    .child(
                        div()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_secondary())
                            .child(review.summary.clone()),
                    )
                    .when(!diff_lines.is_empty(), |el| {
                        el.child(
                            div()
                                .id("review-card-diff-scroll")
                                .w_full()
                                .max_h(px(210.0))
                                .overflow_y_scroll()
                                .p(px(8.0))
                                .rounded(px(theme::RADIUS))
                                .bg(theme::bg_panel())
                                .border_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .flex_col()
                                .gap(px(4.0))
                                .children(diff_lines.into_iter().map(|(title, detail)| {
                                    div()
                                        .flex()
                                        .flex_col()
                                        .gap(px(1.0))
                                        .child(
                                            div()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_XS + 0.5))
                                                .font_weight(FontWeight::MEDIUM)
                                                .text_color(theme::text_primary())
                                                .child(title),
                                        )
                                        .when(!detail.is_empty(), |el| {
                                            el.child(
                                                div()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .text_color(theme::text_secondary())
                                                    .truncate()
                                                    .child(detail),
                                            )
                                        })
                                })),
                        )
                    })
                    .child(Input::new(&self.note_input).small().h(px(28.0)))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(
                                primary_btn(
                                    "review-accept",
                                    Some(icons::CHECK),
                                    "Accept",
                                )
                                .on_click(cx.listener(move |this, _, window, cx| {
                                    note_in_clear.update(cx, |st, cx| {
                                        st.set_value(String::new(), window, cx);
                                    });
                                    this.store.update(cx, |s, cx| {
                                        s.resolve_edit_review(rev_id_accept, true, "", cx);
                                    });
                                })),
                            )
                            .child(
                                ghost_btn(
                                    "review-reject",
                                    Some(icons::CIRCLE_X),
                                    "Reject",
                                    false,
                                )
                                .on_click(cx.listener(move |this, _, window, cx| {
                                    let note = note_in.read(cx).value().trim().to_string();
                                    note_in.update(cx, |st, cx| {
                                        st.set_value(String::new(), window, cx);
                                    });
                                    let _ = win_h;
                                    this.store.update(cx, |s, cx| {
                                        s.resolve_edit_review(rev_id_reject, false, &note, cx);
                                    });
                                })),
                            ),
                    ),
            );
        }

        cards.into_any_element()
    }
}
