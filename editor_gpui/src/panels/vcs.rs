// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Version Control panel (Git / Lore), docked on the left alongside Hierarchy
//! (Visual Studio 2022 Git Changes style).

use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, badge, ghost_btn, icon, icon_btn, icons, meta_text, panel_title,
    panel_toolbar, primary_btn, segment, segmented,
};
use gpui::{
    App, AppContext, Context, Entity, EventEmitter, FocusHandle, Focusable, FontWeight,
    InteractiveElement, IntoElement, ParentElement, Render, StatefulInteractiveElement, Styled,
    Window, div, prelude::FluentBuilder as _, px,
};
use gpui_component::Sizable as _;
use gpui_component::dock::{Panel, PanelEvent};
use gpui_component::input::{Input, InputState};

#[derive(Clone, Copy, PartialEq, Eq)]
enum VcsTab {
    Changes,
    Branches,
    History,
    Stashes,
    Locks,
}

pub struct VcsPanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    tab: VcsTab,
    commit_input: Entity<InputState>,
    amend: bool,
    last_key: (bool, u64),
}

impl EventEmitter<PanelEvent> for VcsPanel {}

impl Focusable for VcsPanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for VcsPanel {
    fn panel_name(&self) -> &'static str {
        "VersionControl"
    }

    fn title(&mut self, _window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        panel_title(icons::GIT_BRANCH, "Git")
    }

    fn title_suffix(
        &mut self,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Option<impl IntoElement> {
        let vcs = &self.store.read(cx).vcs;
        if vcs.is_repo && !vcs.changes.is_empty() {
            Some(meta_text(format!("{}", vcs.changes.len())))
        } else {
            None
        }
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

impl VcsPanel {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let key = (s.state.has_project, s.state.vcs_rev);
            if key != this.last_key {
                this.last_key = key;
                cx.notify();
            }
        })
        .detach();
        let commit_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("Commit message…"));
        Self {
            store,
            focus_handle: cx.focus_handle(),
            tab: VcsTab::Changes,
            commit_input,
            amend: false,
            last_key: (false, u64::MAX),
        }
    }

    fn do_commit(&mut self, then_push: bool, window: &mut Window, cx: &mut Context<Self>) {
        let msg = self.commit_input.read(cx).value().trim().to_string();
        if msg.is_empty() && !self.amend {
            return;
        }
        let amend = self.amend;
        self.store.update(cx, |s, cx| {
            s.engine_mut().vcs_commit(&msg, amend, then_push);
            s.refresh_vcs(cx);
        });
        self.amend = false;
        self.commit_input
            .update(cx, |st, cx| st.set_value("", window, cx));
    }
}

impl Render for VcsPanel {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let vcs = self.store.read(cx).vcs.clone();

        if !vcs.has_project {
            return div()
                .size_full()
                .bg(theme::bg_panel())
                .track_focus(&self.focus_handle)
                .child(theme::empty_state(
                    icons::GIT_BRANCH,
                    "No project open",
                    "Open a project to inspect version control",
                ));
        }

        if !vcs.trusted {
            return div()
                .size_full()
                .bg(theme::bg_panel())
                .track_focus(&self.focus_handle)
                .flex()
                .flex_col()
                .items_center()
                .justify_center()
                .gap(px(12.0))
                .p(px(20.0))
                .child(icon(icons::LOCK, 22.0, theme::text_muted()))
                .child(
                    div()
                        .text_size(px(theme::TEXT_MD))
                        .font_weight(FontWeight::MEDIUM)
                        .text_color(theme::text_primary())
                        .child("Trust project for VCS"),
                )
                .child(
                    div()
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::text_muted())
                        .text_center()
                        .child("Running Git or Lore commands requires trusting this workspace."),
                )
                .child(
                    primary_btn("vcs-trust", Some(icons::CHECK), "Trust & Refresh").on_click(
                        cx.listener(|this, _, _, cx| {
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().vcs_trust();
                                s.refresh_vcs(cx);
                            });
                        }),
                    ),
                );
        }

        if !vcs.is_repo {
            return div()
                .size_full()
                .bg(theme::bg_panel())
                .track_focus(&self.focus_handle)
                .flex()
                .flex_col()
                .items_center()
                .justify_center()
                .gap(px(12.0))
                .p(px(20.0))
                .child(icon(icons::GIT_BRANCH, 22.0, theme::text_muted()))
                .child(
                    div()
                        .text_size(px(theme::TEXT_MD))
                        .font_weight(FontWeight::MEDIUM)
                        .text_color(theme::text_primary())
                        .child("Not a repository"),
                )
                .child(
                    div()
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::text_muted())
                        .text_center()
                        .child("Initialize Git (with .gitignore & LFS) or switch VCS backend."),
                )
                .child(
                    div()
                        .flex()
                        .gap(px(8.0))
                        .child(
                            primary_btn("vcs-init-git", Some(icons::GIT_BRANCH), "Initialize Git")
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().vcs_set_backend("git");
                                        s.engine_mut().vcs_init_git(
                                            r#"{"default_branch":"main","create_gitignore":true,"setup_lfs":true,"lfs_lockable":true}"#,
                                        );
                                        s.refresh_vcs(cx);
                                    });
                                })),
                        )
                        .child(
                            ghost_btn("vcs-init-lore", Some(icons::GIT_BRANCH), "Init Lore", false)
                                .border_1()
                                .border_color(theme::border())
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().vcs_set_backend("lore");
                                        s.engine_mut().vcs_init_lore("", "");
                                        s.refresh_vcs(cx);
                                    });
                                })),
                        ),
                );
        }

        let staged: Vec<_> = vcs
            .changes
            .iter()
            .filter(|c| c.section == "staged")
            .cloned()
            .collect();
        let unstaged: Vec<_> = vcs
            .changes
            .iter()
            .filter(|c| c.section != "staged")
            .cloned()
            .collect();

        let branch_label = if vcs.branch.is_empty() {
            "HEAD".to_string()
        } else {
            vcs.branch.clone()
        };

        let tab = self.tab;
        let seg_btn = |id: &'static str, label: &'static str, which: VcsTab, cx: &mut Context<Self>| {
            segment(id, None, label, "", tab == which).on_click(cx.listener(
                move |this, _, _, cx| {
                    this.tab = which;
                    cx.notify();
                },
            ))
        };

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            // Branch + network actions bar
            .child(
                panel_toolbar()
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .min_w_0()
                            .child(icon(icons::GIT_BRANCH, 13.0, theme::accent_text()))
                            .child(
                                div()
                                    .truncate()
                                    .text_size(px(theme::TEXT_SM + 0.5))
                                    .font_weight(FontWeight::MEDIUM)
                                    .text_color(theme::text_primary())
                                    .child(branch_label),
                            )
                            .when(vcs.ahead > 0 || vcs.behind > 0, |s| {
                                s.child(badge(format!("↑{} ↓{}", vcs.ahead, vcs.behind)))
                            }),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(2.0))
                            .child(icon_btn("vcs-refresh", icons::REFRESH, "Refresh").on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().vcs_refresh(false);
                                        s.refresh_vcs(cx);
                                    });
                                }),
                            ))
                            .when(vcs.cap_fetch, |s| {
                                s.child(icon_btn("vcs-fetch", icons::REFRESH, "Fetch").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_fetch();
                                            s.refresh_vcs(cx);
                                        });
                                    }),
                                ))
                            })
                            .when(vcs.cap_pull, |s| {
                                s.child(icon_btn("vcs-pull", icons::DOWNLOAD, "Pull").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_pull();
                                            s.refresh_vcs(cx);
                                        });
                                    }),
                                ))
                            })
                            .when(vcs.cap_sync, |s| {
                                s.child(icon_btn("vcs-sync", icons::REFRESH, "Sync").on_click(
                                    cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_sync();
                                            s.refresh_vcs(cx);
                                        });
                                    }),
                                ))
                            })
                            .child(
                                icon_btn("vcs-push", icons::UPLOAD, "Push")
                                    .when(!vcs.can_push, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_push();
                                            s.refresh_vcs(cx);
                                        });
                                    })),
                            ),
                    ),
            )
            // Tab strip: Changes | Branches | History
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .px(px(8.0))
                    .py(px(6.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        segmented()
                            .child(seg_btn("vcs-t-changes", "Changes", VcsTab::Changes, cx))
                            .child(seg_btn("vcs-t-branches", "Branches", VcsTab::Branches, cx))
                            .child(seg_btn("vcs-t-history", "History", VcsTab::History, cx))
                            .when(vcs.cap_stashes, |s| {
                                s.child(seg_btn("vcs-t-stashes", "Stash", VcsTab::Stashes, cx))
                            })
                            .when(vcs.cap_lfs || vcs.cap_locks, |s| {
                                s.child(seg_btn("vcs-t-locks", "Locks", VcsTab::Locks, cx))
                            }),
                    )
                    .when(vcs.busy, |s| {
                        s.child(
                            ghost_btn("vcs-cancel-op", Some(icons::CLOSE), "Cancel", false)
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().vcs_cancel();
                                        s.refresh_vcs(cx);
                                    });
                                })),
                        )
                    }),
            )
            // Merge/Rebase in-progress banner
            .when(vcs.op_state != "none" && !vcs.op_state.is_empty(), |s| {
                s.child(
                    div()
                        .w_full()
                        .px(px(10.0))
                        .py(px(6.0))
                        .bg(theme::warn_tint().opacity(0.12))
                        .border_b_1()
                        .border_color(theme::warn_tint().opacity(0.28))
                        .flex()
                        .items_center()
                        .justify_between()
                        .child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::warn_tint())
                                .child(format!("In progress: {}", vcs.op_state)),
                        )
                        .child(
                            div()
                                .flex()
                                .gap(px(4.0))
                                .child(
                                    ghost_btn("vcs-op-cont", None, "Continue", true).on_click(
                                        cx.listener(|this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().vcs_op_action("continue");
                                                s.refresh_vcs(cx);
                                            });
                                        }),
                                    ),
                                )
                                .child(
                                    ghost_btn("vcs-op-abort", None, "Abort", false).on_click(
                                        cx.listener(|this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().vcs_op_action("abort");
                                                s.refresh_vcs(cx);
                                            });
                                        }),
                                    ),
                                ),
                        ),
                )
            })
            // Error banner if any
            .when(!vcs.error.is_empty(), |s| {
                s.child(
                    div()
                        .w_full()
                        .px(px(10.0))
                        .py(px(6.0))
                        .bg(theme::err_tint().opacity(0.12))
                        .border_b_1()
                        .border_color(theme::err_tint().opacity(0.28))
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap(px(6.0))
                        .child(
                            div()
                                .flex_1()
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::err_tint())
                                .child(vcs.error.clone()),
                        )
                        .child(
                            icon_btn("vcs-clr-err", icons::CLOSE, "Dismiss").on_click(cx.listener(
                                |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().vcs_clear_error();
                                        s.refresh_vcs(cx);
                                    });
                                },
                            )),
                        ),
                )
            })
            // Body
            .child(match tab {
                VcsTab::Changes => div()
                    .flex_1()
                    .min_h_0()
                    .flex()
                    .flex_col()
                    // Commit box
                    .child(
                        div()
                            .w_full()
                            .flex_none()
                            .p(px(8.0))
                            .gap(px(6.0))
                            .border_b_1()
                            .border_color(theme::border_subtle())
                            .flex()
                            .flex_col()
                            .child(Input::new(&self.commit_input).small().h(px(30.0)))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .child(
                                        primary_btn("vcs-commit", Some(icons::GIT_COMMIT), "Commit")
                                            .flex_1()
                                            .h(px(24.0))
                                            .on_click(cx.listener(|this, _, window, cx| {
                                                this.do_commit(false, window, cx);
                                            })),
                                    )
                                    .child(
                                        icon_btn(
                                            "vcs-commit-push",
                                            icons::UPLOAD,
                                            "Commit & Push",
                                        )
                                        .on_click(cx.listener(|this, _, window, cx| {
                                            this.do_commit(true, window, cx);
                                        })),
                                    ),
                            ),
                    )
                    // Staged & Unstaged lists
                    .child(
                        div()
                            .id("vcs-changes-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .p(px(6.0))
                            .flex()
                            .flex_col()
                            .gap(px(8.0))
                            // Staged section
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .px(px(4.0))
                                            .h(px(22.0))
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .child(
                                                div()
                                                    .flex()
                                                    .items_center()
                                                    .gap(px(6.0))
                                                    .child(
                                                        div()
                                                            .text_size(px(theme::TEXT_SM))
                                                            .font_weight(FontWeight::SEMIBOLD)
                                                            .text_color(theme::text_secondary())
                                                            .child("Staged"),
                                                    )
                                                    .child(badge(format!("{}", staged.len()))),
                                            )
                                            .when(!staged.is_empty(), |s| {
                                                s.child(
                                                    icon_btn(
                                                        "vcs-unstage-all",
                                                        icons::MINUS,
                                                        "Unstage all",
                                                    )
                                                    .on_click(cx.listener(|this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().vcs_unstage_all();
                                                            s.refresh_vcs(cx);
                                                        });
                                                    })),
                                                )
                                            }),
                                    )
                                    .children(staged.into_iter().enumerate().map(|(ix, ch)| {
                                        let p_diff = ch.path.clone();
                                        let p_unstage = ch.path.clone();
                                        let sec_id = ch.section_id;
                                        let selected = vcs.selected_path == ch.path;
                                        div()
                                            .id(("vcs-staged", ix))
                                            .h(px(24.0))
                                            .px(px(6.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .flex()
                                            .items_center()
                                            .gap(px(6.0))
                                            .when(selected, |s| s.bg(theme::bg_selected()))
                                            .hover(|s| s.bg(theme::bg_hover()))
                                            .cursor_pointer()
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().vcs_select_diff(sec_id, &p_diff);
                                                    s.refresh_vcs(cx);
                                                });
                                            }))
                                            .child(
                                                div()
                                                    .flex_none()
                                                    .w(px(14.0))
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .font_weight(FontWeight::BOLD)
                                                    .text_color(theme::success())
                                                    .child(ch.code),
                                            )
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .min_w_0()
                                                    .truncate()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .text_color(theme::text_primary())
                                                    .child(ch.path),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("vcs-unstage", ix),
                                                    icons::MINUS,
                                                    "Unstage",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().vcs_unstage(&p_unstage);
                                                        s.refresh_vcs(cx);
                                                    });
                                                })),
                                            )
                                    })),
                            )
                            // Unstaged section
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .px(px(4.0))
                                            .h(px(22.0))
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .child(
                                                div()
                                                    .flex()
                                                    .items_center()
                                                    .gap(px(6.0))
                                                    .child(
                                                        div()
                                                            .text_size(px(theme::TEXT_SM))
                                                            .font_weight(FontWeight::SEMIBOLD)
                                                            .text_color(theme::text_secondary())
                                                            .child("Changes"),
                                                    )
                                                    .child(badge(format!("{}", unstaged.len()))),
                                            )
                                            .when(!unstaged.is_empty(), |s| {
                                                s.child(
                                                    icon_btn(
                                                        "vcs-stage-all",
                                                        icons::PLUS,
                                                        "Stage all",
                                                    )
                                                    .on_click(cx.listener(|this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().vcs_stage_all();
                                                            s.refresh_vcs(cx);
                                                        });
                                                    })),
                                                )
                                            }),
                                    )
                                    .children(unstaged.into_iter().enumerate().map(|(ix, ch)| {
                                        let p_diff = ch.path.clone();
                                        let p_stage = ch.path.clone();
                                        let p_disc = ch.path.clone();
                                        let sec_id = ch.section_id;
                                        let selected = vcs.selected_path == ch.path;
                                        let code_col = match ch.code.as_str() {
                                            "D" => theme::err_tint(),
                                            "?" | "A" => theme::success(),
                                            _ => theme::warn_tint(),
                                        };
                                        div()
                                            .id(("vcs-unstaged", ix))
                                            .h(px(24.0))
                                            .px(px(6.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .flex()
                                            .items_center()
                                            .gap(px(4.0))
                                            .when(selected, |s| s.bg(theme::bg_selected()))
                                            .hover(|s| s.bg(theme::bg_hover()))
                                            .cursor_pointer()
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().vcs_select_diff(sec_id, &p_diff);
                                                    s.refresh_vcs(cx);
                                                });
                                            }))
                                            .child(
                                                div()
                                                    .flex_none()
                                                    .w(px(14.0))
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .font_weight(FontWeight::BOLD)
                                                    .text_color(code_col)
                                                    .child(ch.code),
                                            )
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .min_w_0()
                                                    .truncate()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .text_color(theme::text_secondary())
                                                    .child(ch.path),
                                            )
                                            .child(
                                                icon_btn(("vcs-stage", ix), icons::PLUS, "Stage")
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().vcs_stage(&p_stage);
                                                            s.refresh_vcs(cx);
                                                        });
                                                    })),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("vcs-disc", ix),
                                                    icons::ROTATE_CCW,
                                                    "Discard changes",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().vcs_discard(sec_id, &p_disc);
                                                        s.refresh_vcs(cx);
                                                    });
                                                })),
                                            )
                                    })),
                            ),
                    )
                    // Inline Diff preview when a file is clicked
                    .when(!vcs.diff_lines.is_empty(), |el| {
                        el.child(
                            div()
                                .flex_none()
                                .h(px(180.0))
                                .border_t_1()
                                .border_color(theme::border())
                                .bg(theme::bg_input())
                                .flex()
                                .flex_col()
                                .child(
                                    div()
                                        .h(px(24.0))
                                        .px(px(8.0))
                                        .border_b_1()
                                        .border_color(theme::border_subtle())
                                        .flex()
                                        .items_center()
                                        .text_size(px(theme::TEXT_XS))
                                        .font_family(theme::font_mono())
                                        .text_color(theme::text_muted())
                                        .truncate()
                                        .child(vcs.selected_path.clone()),
                                )
                                .child(
                                    div()
                                        .id("vcs-diff-scroll")
                                        .flex_1()
                                        .overflow_y_scroll()
                                        .p(px(4.0))
                                        .flex()
                                        .flex_col()
                                        .children(vcs.diff_lines.into_iter().take(200).map(|ln| {
                                            let (col, bg) = if ln.starts_with('+')
                                                && !ln.starts_with("+++")
                                            {
                                                (
                                                    theme::success(),
                                                    Some(theme::success().opacity(0.09)),
                                                )
                                            } else if ln.starts_with('-')
                                                && !ln.starts_with("---")
                                            {
                                                (
                                                    theme::err_tint(),
                                                    Some(theme::err_tint().opacity(0.09)),
                                                )
                                            } else if ln.starts_with("@@") {
                                                (theme::accent_text(), None)
                                            } else {
                                                (theme::text_muted(), None)
                                            };
                                            div()
                                                .px(px(4.0))
                                                .font_family(theme::font_mono())
                                                .text_size(px(10.5))
                                                .text_color(col)
                                                .when_some(bg, |s, b| s.bg(b))
                                                .whitespace_nowrap()
                                                .child(ln)
                                        })),
                                ),
                        )
                    })
                    .into_any_element(),

                VcsTab::Branches => div()
                    .id("vcs-branches-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(6.0))
                    .flex()
                    .flex_col()
                    .gap(px(2.0))
                    .children(vcs.branches.into_iter().enumerate().map(|(ix, br)| {
                        let name = br.name.clone();
                        let is_remote = br.is_remote;
                        div()
                            .id(("vcs-br", ix))
                            .h(px(26.0))
                            .px(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap(px(6.0))
                            .when(br.is_current, |s| s.bg(theme::bg_selected()))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().vcs_switch_branch(&name, is_remote);
                                    s.refresh_vcs(cx);
                                });
                            }))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .min_w_0()
                                    .child(icon(
                                        icons::GIT_BRANCH,
                                        12.0,
                                        if br.is_current {
                                            theme::accent_text()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(
                                        div()
                                            .truncate()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .text_color(if br.is_current {
                                                theme::text_primary()
                                            } else {
                                                theme::text_secondary()
                                            })
                                            .child(br.name),
                                    ),
                            )
                            .when(br.is_current, |s| s.child(accent_badge("head")))
                    }))
                    .into_any_element(),

                VcsTab::History => div()
                    .id("vcs-hist-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(6.0))
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(
                        div()
                            .px(px(6.0))
                            .pb(px(4.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(meta_text("Commits"))
                            .child(
                                ghost_btn("vcs-all-br", None, "All Branches", vcs.all_branches)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_set_all_branches(!vcs.all_branches);
                                            s.refresh_vcs(cx);
                                        });
                                    })),
                            ),
                    )
                    .children(vcs.history.into_iter().enumerate().map(|(ix, rev)| {
                        let rid = rev.id.clone();
                        div()
                            .id(("vcs-rev", ix))
                            .px(px(8.0))
                            .py(px(6.0))
                            .rounded(px(theme::RADIUS_SM))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().vcs_show_revision(&rid);
                                    s.refresh_vcs(cx);
                                });
                            }))
                            .flex()
                            .flex_col()
                            .gap(px(2.0))
                            .child(
                                div()
                                    .truncate()
                                    .text_size(px(theme::TEXT_SM + 0.5))
                                    .text_color(theme::text_primary())
                                    .child(rev.message),
                            )
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .text_color(theme::text_muted())
                                    .child(rev.short_id)
                                    .child("·")
                                    .child(rev.author)
                                    .child("·")
                                    .child(rev.date),
                            )
                    }))
                    .into_any_element(),

                VcsTab::Stashes => div()
                    .id("vcs-stash-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(8.0))
                    .flex()
                    .flex_col()
                    .gap(px(6.0))
                    .child(
                        ghost_btn("vcs-stash-push", Some(icons::PLUS), "Stash Changes", false)
                            .w_full()
                            .justify_center()
                            .border_1()
                            .border_color(theme::border())
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().vcs_stash_action("push", "WIP");
                                    s.refresh_vcs(cx);
                                });
                            })),
                    )
                    .children(vcs.stashes.into_iter().enumerate().map(|(ix, st)| {
                        let r_pop = st.ref_name.clone();
                        let r_drop = st.ref_name.clone();
                        div()
                            .id(("vcs-st", ix))
                            .p(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_elevated())
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap(px(6.0))
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .truncate()
                                    .text_size(px(theme::TEXT_SM))
                                    .child(format!("{} · {}", st.ref_name, st.message)),
                            )
                            .child(
                                ghost_btn(("st-pop", ix), None, "Pop", false).on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_stash_action("pop", &r_pop);
                                            s.refresh_vcs(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(
                                icon_btn(("st-drop", ix), icons::TRASH, "Drop").on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_stash_action("drop", &r_drop);
                                            s.refresh_vcs(cx);
                                        });
                                    }),
                                ),
                            )
                    }))
                    .into_any_element(),

                VcsTab::Locks => div()
                    .id("vcs-locks-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(8.0))
                    .flex()
                    .flex_col()
                    .gap(px(8.0))
                    .child(
                        div()
                            .flex()
                            .flex_wrap()
                            .gap(px(4.0))
                            .child(
                                ghost_btn("lfs-ref", Some(icons::REFRESH), "Refresh Locks", false)
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_lfs_action("refresh_locks", "");
                                            s.refresh_vcs(cx);
                                        });
                                    })),
                            )
                            .when(vcs.cap_lfs, |el| {
                                el.child(
                                    ghost_btn("lfs-pre", Some(icons::LOCK), "Mercury LFS Presets", false)
                                        .on_click(cx.listener(|this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().vcs_lfs_action("presets", "");
                                                s.refresh_vcs(cx);
                                            });
                                        })),
                                )
                            }),
                    )
                    .child(meta_text(format!("Active Locks ({})", vcs.locks.len())))
                    .children(vcs.locks.into_iter().enumerate().map(|(ix, lk)| {
                        let p_un = lk.path.clone();
                        div()
                            .id(("vcs-lk", ix))
                            .p(px(6.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_elevated())
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap(px(6.0))
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .truncate()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS + 0.5))
                                    .child(format!("{} ({})", lk.path, lk.owner)),
                            )
                            .child(
                                ghost_btn(("lk-un", ix), Some(icons::LOCK), "Unlock", false)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().vcs_lfs_action("unlock", &p_un);
                                            s.refresh_vcs(cx);
                                        });
                                    })),
                            )
                    }))
                    .into_any_element(),
            })
    }
}
