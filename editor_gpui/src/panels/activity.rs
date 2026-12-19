// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Agent Activity panel: displays the RPC & manual-edit activity journal,
//! provides one-click Revert Session (with human-edit safety check) and Git
//! Checkpoint creation/restoration (always confirming before restoring).
//!
//! Docked alongside the Inspector on the right dock. When an agent edit arrives
//! while Inspector is active, the tab title displays an unread badge without
//! stealing focus.

use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, badge, empty_state, ghost_btn, icon, icon_btn, icons, panel_title,
    panel_toolbar, primary_btn, segment, segmented,
};
use gpui::{
    App, Context, Entity, EventEmitter, FocusHandle, Focusable, FontWeight, InteractiveElement,
    IntoElement, ParentElement, Render, StatefulInteractiveElement, Styled, Window, div,
    prelude::FluentBuilder as _, px,
};
use gpui_component::dock::{Panel, PanelEvent};

#[derive(Clone, Copy, PartialEq, Eq)]
enum ActivityTab {
    Journal,
    Checkpoints,
}

#[derive(Clone)]
struct StatusBanner {
    ok: bool,
    text: String,
}

pub struct ActivityPanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    tab: ActivityTab,
    status: Option<StatusBanner>,
    confirm_restore_ref: Option<String>,
    checkpoints_loaded: bool,
    last_key: (u64, u64, u64),
}

impl EventEmitter<PanelEvent> for ActivityPanel {}

impl Focusable for ActivityPanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for ActivityPanel {
    fn panel_name(&self) -> &'static str {
        "AgentActivity"
    }

    fn title(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let unread = self.store.read(cx).unread_agent_edits();
        panel_title(icons::ACTIVITY, "Agent Activity").when(unread > 0, |el| {
            el.child(accent_badge(format!("{unread}")))
        })
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

impl ActivityPanel {
    pub fn new(store: Entity<EditorStore>, _window: &mut Window, cx: &mut Context<Self>) -> Self {
        let init_key = {
            let s = store.read(cx);
            (s.activity_rev, s.agent_edit_count, s.activity_seen_edit_count)
        };
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let key = (s.activity_rev, s.agent_edit_count, s.activity_seen_edit_count);
            if key != this.last_key {
                this.last_key = key;
                cx.notify();
            }
        })
        .detach();
        Self {
            store,
            focus_handle: cx.focus_handle(),
            tab: ActivityTab::Journal,
            status: None,
            confirm_restore_ref: None,
            checkpoints_loaded: false,
            last_key: init_key,
        }
    }

    fn short_time(iso: &str) -> &str {
        if let Some(idx) = iso.find('T') {
            let rest = &iso[idx + 1..];
            return rest.trim_end_matches('Z');
        }
        iso
    }

    fn handle_revert_session(&mut self, cx: &mut Context<Self>) {
        let res = self
            .store
            .update(cx, |s, cx| s.revert_agent_session(None, cx));
        if res.ok {
            self.status = Some(StatusBanner {
                ok: true,
                text: format!(
                    "Reverted {} step{} from {}.",
                    res.steps_reverted,
                    if res.steps_reverted == 1 { "" } else { "s" },
                    res.client
                ),
            });
        } else {
            self.status = Some(StatusBanner {
                ok: false,
                text: if res.error.is_empty() {
                    "Could not revert agent session.".to_string()
                } else {
                    res.error
                },
            });
        }
        cx.notify();
    }

    fn handle_create_checkpoint(&mut self, cx: &mut Context<Self>) {
        let res = self
            .store
            .update(cx, |s, cx| s.create_checkpoint("", cx));
        if res.ok {
            self.checkpoints_loaded = true;
            let name = res
                .checkpoint
                .as_ref()
                .map(|c| c.name.as_str())
                .unwrap_or("?");
            self.status = Some(StatusBanner {
                ok: true,
                text: format!("Created checkpoint #{name}."),
            });
        } else {
            self.status = Some(StatusBanner {
                ok: false,
                text: if res.error.is_empty() {
                    "Could not create checkpoint.".to_string()
                } else {
                    res.error
                },
            });
        }
        cx.notify();
    }

    fn handle_confirm_restore(&mut self, ref_name: String, cx: &mut Context<Self>) {
        self.confirm_restore_ref = None;
        let res = self
            .store
            .update(cx, |s, cx| s.restore_checkpoint(&ref_name, cx));
        if res.ok {
            self.status = Some(StatusBanner {
                ok: true,
                text: format!("Restored checkpoint {ref_name}."),
            });
        } else {
            self.status = Some(StatusBanner {
                ok: false,
                text: if res.error.is_empty() {
                    "Could not restore checkpoint.".to_string()
                } else {
                    res.error
                },
            });
        }
        cx.notify();
    }
}

impl Render for ActivityPanel {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        // Viewing this panel clears any unread agent-edit badge without mutating
        // EditorStore synchronously during render.
        if self.store.read(cx).unread_agent_edits() > 0 {
            let store = self.store.clone();
            cx.defer(move |cx| {
                store.update(cx, |s, cx| s.mark_activity_seen(cx));
            });
        }

        if self.tab == ActivityTab::Checkpoints && !self.checkpoints_loaded {
            self.checkpoints_loaded = true;
            let store = self.store.clone();
            cx.defer(move |cx| {
                store.update(cx, |s, cx| s.refresh_checkpoints(cx));
            });
        }

        let (activity, checkpoints, has_project) = {
            let s = self.store.read(cx);
            (
                s.activity.clone(),
                s.checkpoints.clone(),
                s.state.has_project,
            )
        };

        let status = self.status.clone();
        let confirm_ref = self.confirm_restore_ref.clone();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            // Primary action toolbar
            .child(
                panel_toolbar()
                    .child(
                        ghost_btn(
                            "activity-revert-session",
                            Some(icons::UNDO),
                            "Revert session",
                            false,
                        )
                        .on_click(cx.listener(|this, _, _, cx| {
                            this.handle_revert_session(cx);
                        })),
                    )
                    .child(
                        ghost_btn(
                            "activity-create-checkpoint",
                            Some(icons::GIT_COMMIT),
                            "Checkpoint",
                            false,
                        )
                        .on_click(cx.listener(|this, _, _, cx| {
                            this.handle_create_checkpoint(cx);
                        })),
                    )
                    .child(div().flex_1())
                    .child(
                        icon_btn("activity-clear", icons::TRASH, "Clear activity list").on_click(
                            cx.listener(|this, _, _, cx| {
                                this.status = None;
                                this.store.update(cx, |s, cx| s.clear_activity(cx));
                            }),
                        ),
                    ),
            )
            // Sub-tab switcher: Journal | Checkpoints
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .px(px(8.0))
                    .py(px(6.0))
                    .flex()
                    .items_center()
                    .justify_between()
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .child(
                        segmented()
                            .child(
                                segment(
                                    "activity-tab-journal",
                                    None,
                                    "Activity",
                                    "",
                                    self.tab == ActivityTab::Journal,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.tab = ActivityTab::Journal;
                                    this.confirm_restore_ref = None;
                                    cx.notify();
                                })),
                            )
                            .child(
                                segment(
                                    "activity-tab-checkpoints",
                                    None,
                                    "Checkpoints",
                                    "",
                                    self.tab == ActivityTab::Checkpoints,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.tab = ActivityTab::Checkpoints;
                                    this.checkpoints_loaded = true;
                                    this.store.update(cx, |s, cx| s.refresh_checkpoints(cx));
                                    cx.notify();
                                })),
                            ),
                    )
                    .child(badge(format!("undo: {}", activity.undo_depth))),
            )
            // Status / refusal feedback banner
            .when_some(status, |el, st| {
                let bg = if st.ok {
                    theme::accent_bg()
                } else {
                    theme::err_bg()
                };
                let fg = if st.ok {
                    theme::accent_text()
                } else {
                    theme::err_fg()
                };
                el.child(
                    div()
                        .w_full()
                        .flex_none()
                        .px(px(10.0))
                        .py(px(6.0))
                        .bg(bg)
                        .border_b_1()
                        .border_color(theme::border_subtle())
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap(px(6.0))
                        .child(
                            div()
                                .flex_1()
                                .min_w_0()
                                .text_size(px(theme::TEXT_XS + 0.5))
                                .text_color(fg)
                                .child(st.text),
                        )
                        .child(
                            icon_btn("activity-dismiss-status", icons::CLOSE, "Dismiss").on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.status = None;
                                    cx.notify();
                                }),
                            ),
                        ),
                )
            })
            // Inline confirmation prompt before restoring a checkpoint
            .when_some(confirm_ref, |el, ref_to_restore| {
                let ref_confirm = ref_to_restore.clone();
                el.child(
                    div()
                        .w_full()
                        .flex_none()
                        .px(px(10.0))
                        .py(px(8.0))
                        .bg(theme::warn_tint())
                        .border_b_1()
                        .border_color(theme::border())
                        .flex()
                        .flex_col()
                        .gap(px(6.0))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .font_weight(FontWeight::MEDIUM)
                                .text_color(theme::text_primary())
                                .child(format!(
                                    "Restore checkpoint {ref_to_restore}? Modified project files will be overwritten."
                                )),
                        )
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(6.0))
                                .child(
                                    primary_btn(
                                        "activity-confirm-restore",
                                        Some(icons::ROTATE_CCW),
                                        "Confirm Restore",
                                    )
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.handle_confirm_restore(ref_confirm.clone(), cx);
                                    })),
                                )
                                .child(
                                    ghost_btn("activity-cancel-restore", None, "Cancel", false)
                                        .on_click(cx.listener(|this, _, _, cx| {
                                            this.confirm_restore_ref = None;
                                            cx.notify();
                                        })),
                                ),
                        ),
                )
            })
            // Body
            .child(match self.tab {
                ActivityTab::Journal => {
                    if activity.entries.is_empty() {
                        div()
                            .flex_1()
                            .min_h_0()
                            .child(empty_state(
                                icons::ACTIVITY,
                                "No agent activity yet",
                                "RPC tool calls and manual edits will appear here.",
                            ))
                            .into_any_element()
                    } else {
                        let rows: Vec<_> = activity.entries.iter().rev().cloned().collect();
                        div()
                            .id("activity-journal-scroll")
                            .flex_1()
                            .min_h_0()
                            .overflow_y_scroll()
                            .flex()
                            .flex_col()
                            .children(rows.into_iter().map(|entry| {
                                let is_human = entry.client == "human";
                                let client_pill = if is_human {
                                    badge(entry.client.clone())
                                } else {
                                    accent_badge(entry.client.clone())
                                };
                                let status_icon = if entry.ok {
                                    icon(icons::CHECK, 12.0, theme::success())
                                } else {
                                    icon(icons::CIRCLE_X, 12.0, theme::err_tint())
                                };
                                let undo_changed =
                                    entry.undo_depth_before != entry.undo_depth_after;
                                let undo_label = format!(
                                    "u:{}→{}",
                                    entry.undo_depth_before, entry.undo_depth_after
                                );
                                let short_t = Self::short_time(&entry.time).to_string();

                                div()
                                    .w_full()
                                    .px(px(10.0))
                                    .py(px(7.0))
                                    .border_b_1()
                                    .border_color(theme::border_subtle())
                                    .flex()
                                    .flex_col()
                                    .gap(px(3.0))
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(6.0))
                                            .child(status_icon)
                                            .child(client_pill)
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .min_w_0()
                                                    .truncate()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_SM))
                                                    .font_weight(FontWeight::MEDIUM)
                                                    .text_color(theme::text_primary())
                                                    .child(entry.tool.clone()),
                                            )
                                            .when(undo_changed, |el| el.child(badge(undo_label)))
                                            .child(
                                                div()
                                                    .flex_none()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .text_color(theme::text_muted())
                                                    .child(short_t),
                                            ),
                                    )
                                    .when(!entry.args_summary.is_empty(), |el| {
                                        el.child(
                                            div()
                                                .pl(px(18.0))
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_XS))
                                                .text_color(theme::text_secondary())
                                                .truncate()
                                                .child(entry.args_summary.clone()),
                                        )
                                    })
                            }))
                            .into_any_element()
                    }
                }
                ActivityTab::Checkpoints => {
                    if !has_project {
                        div()
                            .flex_1()
                            .min_h_0()
                            .child(empty_state(
                                icons::GIT_COMMIT,
                                "No project open",
                                "Open a Git-backed project to create checkpoints.",
                            ))
                            .into_any_element()
                    } else if !checkpoints.supported && !checkpoints.error.is_empty() {
                        div()
                            .flex_1()
                            .min_h_0()
                            .child(empty_state(
                                icons::GIT_COMMIT,
                                "Checkpoints unavailable",
                                "Git repository required (not supported for Lore).",
                            ))
                            .into_any_element()
                    } else if checkpoints.checkpoints.is_empty() {
                        div()
                            .flex_1()
                            .min_h_0()
                            .child(empty_state(
                                icons::GIT_COMMIT,
                                "No checkpoints yet",
                                "Click Checkpoint above to snapshot tracked project files.",
                            ))
                            .into_any_element()
                    } else {
                        div()
                            .id("activity-checkpoints-scroll")
                            .flex_1()
                            .min_h_0()
                            .overflow_y_scroll()
                            .flex()
                            .flex_col()
                            .children(checkpoints.checkpoints.into_iter().map(|cp| {
                                let short_oid: String = cp.commit.chars().take(8).collect();
                                let restore_name = cp.name.clone();
                                let btn_id = format!("cp-restore-{}", cp.name);
                                div()
                                    .w_full()
                                    .px(px(10.0))
                                    .py(px(7.0))
                                    .border_b_1()
                                    .border_color(theme::border_subtle())
                                    .flex()
                                    .items_center()
                                    .gap(px(8.0))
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
                                                    .gap(px(6.0))
                                                    .child(accent_badge(format!("#{}", cp.name)))
                                                    .child(badge(short_oid))
                                                    .child(
                                                        div()
                                                            .flex_1()
                                                            .min_w_0()
                                                            .truncate()
                                                            .text_size(px(theme::TEXT_SM))
                                                            .text_color(theme::text_primary())
                                                            .child(cp.message.clone()),
                                                    ),
                                            )
                                            .when(!cp.date.is_empty(), |el| {
                                                el.child(
                                                    div()
                                                        .font_family(theme::font_mono())
                                                        .text_size(px(theme::TEXT_XS))
                                                        .text_color(theme::text_muted())
                                                        .child(cp.date.clone()),
                                                )
                                            }),
                                    )
                                    .child(
                                        ghost_btn(
                                            gpui::SharedString::from(btn_id),
                                            Some(icons::ROTATE_CCW),
                                            "Restore",
                                            false,
                                        )
                                        .on_click(cx.listener(
                                            move |this, _, _, cx| {
                                                this.confirm_restore_ref =
                                                    Some(restore_name.clone());
                                                cx.notify();
                                            },
                                        )),
                                    )
                            }))
                            .into_any_element()
                    }
                }
            })
    }
}
