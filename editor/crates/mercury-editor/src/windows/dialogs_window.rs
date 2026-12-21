// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Native OS dialog windows providing full feature parity with Mercury Editor:
//! Preferences, Build & Package, About & Third-Party Credits, Check for Updates,
//! Crash Reports, Project Trust, and Project Layout Migration.

use crate::ffi::{
    AboutData, BuildConfigData, CrashReportsData, MigrationPlanData, PreferencesData,
    ProjectTrustData, UpdaterStateData,
};
use crate::store::EditorStore;
use crate::theme::{self, badge, ghost_btn, icon, icons, primary_btn, switch};
use gpui::{
    App, AppContext, Bounds, ClipboardItem, Context, Entity, FontWeight, InteractiveElement,
    IntoElement, ParentElement, PathPromptOptions, Render, StatefulInteractiveElement, Styled,
    Window, WindowBounds, WindowOptions, div, prelude::FluentBuilder as _, px, size,
};
use gpui_component::input::{Input, InputState};
use gpui_component::{Root, TitleBar};

fn section_heading(title: &'static str) -> gpui::Div {
    div()
        .pt(px(6.0))
        .pb(px(5.0))
        .border_b_1()
        .border_color(theme::border())
        .font_family(theme::font_title())
        .text_size(px(14.0))
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(theme::text_primary())
        .child(title)
}

fn form_row(label: &'static str, control: impl IntoElement) -> gpui::Div {
    div()
        .w_full()
        .flex()
        .items_center()
        .gap(px(12.0))
        .child(
            div()
                .flex_none()
                .w(px(175.0))
                .text_size(px(theme::TEXT_SM + 0.5))
                .text_color(theme::text_secondary())
                .child(label),
        )
        .child(div().flex_1().min_w_0().child(control))
}

fn toggle_row(
    id: &'static str,
    label: &'static str,
    desc: &'static str,
    checked: bool,
    on_toggle: impl Fn(&gpui::ClickEvent, &mut Window, &mut App) + 'static,
) -> gpui::Div {
    div()
        .w_full()
        .py(px(4.0))
        .flex()
        .items_center()
        .justify_between()
        .gap(px(12.0))
        .child(
            div()
                .flex_1()
                .min_w_0()
                .flex()
                .flex_col()
                .gap(px(1.0))
                .child(
                    div()
                        .text_size(px(theme::TEXT_MD))
                        .text_color(theme::text_primary())
                        .child(label),
                )
                .when(!desc.is_empty(), |el| {
                    el.child(
                        div()
                            .text_size(px(theme::TEXT_XS + 0.5))
                            .text_color(theme::text_muted())
                            .child(desc),
                    )
                }),
        )
        .child(switch(id, checked).on_click(on_toggle))
}

fn pill_choice(
    id: impl Into<gpui::ElementId>,
    label: impl Into<gpui::SharedString>,
    selected: bool,
) -> gpui::Stateful<gpui::Div> {
    div()
        .id(id)
        .h(px(28.0))
        .px(px(10.0))
        .rounded(px(theme::RADIUS_SM))
        .border_1()
        .border_color(if selected {
            theme::accent()
        } else {
            theme::border()
        })
        .bg(if selected {
            theme::bg_selected()
        } else {
            theme::bg_elevated()
        })
        .flex()
        .items_center()
        .text_size(px(theme::TEXT_SM))
        .font_weight(FontWeight::MEDIUM)
        .text_color(if selected {
            theme::text_primary()
        } else {
            theme::text_secondary()
        })
        .cursor_pointer()
        .hover(move |s| {
            if selected {
                s
            } else {
                s.bg(theme::bg_selected())
                    .border_color(theme::border_strong())
                    .text_color(theme::text_primary())
            }
        })
        .child(label.into())
}

// ============================================================================
// 1. Preferences Window (General · CLI / gRPC · Updates · Privacy & Telemetry)
// ============================================================================

#[derive(Clone, Copy, PartialEq, Eq)]
enum PrefsTab {
    General,
    Rpc,
    Updates,
    Privacy,
}

pub struct PreferencesView {
    store: Entity<EditorStore>,
    tab: PrefsTab,
    data: PreferencesData,
    ext_editor_in: Entity<InputState>,
    console_scale_in: Entity<InputState>,
    git_exe_in: Entity<InputState>,
    lore_exe_in: Entity<InputState>,
    lore_srv_in: Entity<InputState>,
    rpc_port_in: Entity<InputState>,
    upd_hours_in: Entity<InputState>,
    game_dsn_in: Entity<InputState>,
    status: Option<(bool, String)>,
}

impl PreferencesView {
    fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let data = store.update(cx, |s, _| s.engine_mut().get_preferences());
        let mk_in = |val: String, ph: &'static str, window: &mut Window, cx: &mut Context<Self>| {
            cx.new(|cx| {
                let mut st = InputState::new(window, cx).placeholder(ph);
                st.set_value(val, window, cx);
                st
            })
        };
        let ext_editor_in = mk_in(
            data.external_editor.clone(),
            "e.g. code {project} {file} (blank = system default)",
            window,
            cx,
        );
        let console_scale_in = mk_in(data.console_text_scale.to_string(), "100", window, cx);
        let git_exe_in = mk_in(data.git_executable.clone(), "git (from PATH)", window, cx);
        let lore_exe_in = mk_in(data.lore_executable.clone(), "lore (from PATH)", window, cx);
        let lore_srv_in = mk_in(data.lore_server.clone(), "lore://127.0.0.1:41337", window, cx);
        let rpc_port_in = mk_in(data.rpc_port.to_string(), "49152", window, cx);
        let upd_hours_in = mk_in(
            data.update_check_interval_hours.to_string(),
            "4",
            window,
            cx,
        );
        let game_dsn_in = mk_in(
            data.game_sentry_dsn.clone(),
            "https://<key>@<host>/<project_id>",
            window,
            cx,
        );

        Self {
            store,
            tab: PrefsTab::General,
            data,
            ext_editor_in,
            console_scale_in,
            git_exe_in,
            lore_exe_in,
            lore_srv_in,
            rpc_port_in,
            upd_hours_in,
            game_dsn_in,
            status: None,
        }
    }

    fn collect_and_save(&mut self, close_on_ok: bool, window: &mut Window, cx: &mut Context<Self>) {
        self.data.external_editor = self.ext_editor_in.read(cx).value().to_string();
        if let Ok(v) = self.console_scale_in.read(cx).value().trim().parse::<i32>() {
            self.data.console_text_scale = v.clamp(50, 300);
        }
        self.data.git_executable = self.git_exe_in.read(cx).value().to_string();
        self.data.lore_executable = self.lore_exe_in.read(cx).value().to_string();
        self.data.lore_server = self.lore_srv_in.read(cx).value().to_string();
        if let Ok(v) = self.rpc_port_in.read(cx).value().trim().parse::<i32>() {
            self.data.rpc_port = v.clamp(1024, 65535);
        }
        if let Ok(v) = self.upd_hours_in.read(cx).value().trim().parse::<i32>() {
            self.data.update_check_interval_hours = v.clamp(1, 168);
        }
        self.data.game_sentry_dsn = self.game_dsn_in.read(cx).value().trim().to_string();
        self.data.accept_privacy_policy = true;

        let payload = self.data.clone();
        let res = self.store.update(cx, |s, cx| {
            let r = s.engine_mut().save_preferences(&payload);
            s.force_refresh(cx);
            r
        });
        match res {
            Ok(()) => {
                self.data = self.store.update(cx, |s, _| s.engine_mut().get_preferences());
                self.status = Some((true, "Preferences saved.".into()));
                if close_on_ok {
                    window.remove_window();
                } else {
                    cx.notify();
                }
            }
            Err(e) => {
                self.status = Some((false, e));
                cx.notify();
            }
        }
    }
}

impl Render for PreferencesView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let tabs = [
            (PrefsTab::General, "General", icons::SLIDERS),
            (PrefsTab::Rpc, "CLI / gRPC", icons::TERMINAL),
            (PrefsTab::Updates, "Updates", icons::REFRESH),
            (PrefsTab::Privacy, "Privacy & Telemetry", icons::INFO),
        ];

        let content: gpui::AnyElement = match self.tab {
            PrefsTab::General => div()
                .flex()
                .flex_col()
                .gap(px(12.0))
                .child(section_heading("External Editor"))
                .child(form_row(
                    "Editor Command",
                    Input::new(&self.ext_editor_in).h(px(32.0)),
                ))
                .child(
                    div()
                        .pl(px(187.0))
                        .flex()
                        .flex_wrap()
                        .gap(px(6.0))
                        .children(
                            [
                                ("System Default", ""),
                                ("VS Code", "code {project} {file}"),
                                ("Cursor", "cursor {project} {file}"),
                                ("CLion", "clion {project} {file}"),
                                ("Zed", "zed {project} {file}"),
                            ]
                            .into_iter()
                            .enumerate()
                            .map(|(i, (lbl, cmd))| {
                                let cmd_s = cmd.to_string();
                                pill_choice(("ed-pre", i), lbl, false).on_click(cx.listener(
                                    move |this, _, window, cx| {
                                        this.ext_editor_in.update(cx, |st, cx| {
                                            st.set_value(cmd_s.clone(), window, cx);
                                        });
                                        cx.notify();
                                    },
                                ))
                            }),
                        ),
                )
                .child(toggle_row(
                    "pref-open-script",
                    "Open new scripts after creation",
                    "Automatically launch your external editor when creating a C++ script.",
                    self.data.open_script_after_create,
                    cx.listener(|this, _, _, cx| {
                        this.data.open_script_after_create = !this.data.open_script_after_create;
                        cx.notify();
                    }),
                ))
                .child(section_heading("Display & Runtime"))
                .child(form_row(
                    "Console Text Scale (%)",
                    Input::new(&self.console_scale_in).h(px(32.0)),
                ))
                .when(cfg!(target_os = "macos"), |el| {
                    el.child(toggle_row(
                        "pref-metal-hud",
                        "Metal Performance HUD on Play",
                        "Show macOS Metal FPS, GPU, and memory overlay on the game window.",
                        self.data.show_metal_hud,
                        cx.listener(|this, _, _, cx| {
                            this.data.show_metal_hud = !this.data.show_metal_hud;
                            cx.notify();
                        }),
                    ))
                })
                .child(section_heading("Version Control"))
                .child(form_row("Git Executable", Input::new(&self.git_exe_in).h(px(32.0))))
                .child(toggle_row(
                    "pref-git-rebase",
                    "Git Pull with --rebase",
                    "Use rebase instead of merge commits when pulling.",
                    self.data.git_pull_rebase,
                    cx.listener(|this, _, _, cx| {
                        this.data.git_pull_rebase = !this.data.git_pull_rebase;
                        cx.notify();
                    }),
                ))
                .child(form_row("Lore Executable", Input::new(&self.lore_exe_in).h(px(32.0))))
                .child(form_row("Lore Server URL", Input::new(&self.lore_srv_in).h(px(32.0))))
                .into_any_element(),

            PrefsTab::Rpc => {
                let rpc_url = self.data.rpc_url.clone();
                let rpc_url_copy = rpc_url.clone();
                div()
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(section_heading("Local CLI / gRPC Server"))
                    .child(
                        div()
                            .p(px(10.0))
                            .rounded(px(theme::RADIUS))
                            .bg(theme::bg_chrome())
                            .border_1()
                            .border_color(theme::border_subtle())
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap(px(8.0))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(8.0))
                                    .child(badge(if self.data.rpc_running {
                                        "Running"
                                    } else {
                                        "Stopped"
                                    }))
                                    .child(
                                        div()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(theme::text_secondary())
                                            .child(if rpc_url.is_empty() {
                                                "Not listening".to_string()
                                            } else {
                                                rpc_url
                                            }),
                                    ),
                            )
                            .when(!rpc_url_copy.is_empty(), |el| {
                                el.child(
                                    ghost_btn("rpc-copy", Some(icons::COPY), "Copy URL", false)
                                        .on_click(move |_, _, cx| {
                                            cx.write_to_clipboard(ClipboardItem::new_string(
                                                rpc_url_copy.clone(),
                                            ));
                                        }),
                                )
                            }),
                    )
                    .child(toggle_row(
                        "pref-rpc-en",
                        "Enable Local CLI / gRPC Server",
                        "Allow `mercury` CLI and AI coding agents to connect to this editor.",
                        self.data.rpc_enabled,
                        cx.listener(|this, _, _, cx| {
                            this.data.rpc_enabled = !this.data.rpc_enabled;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "pref-rpc-eph",
                        "Use Ephemeral Loopback Port",
                        "Recommended: lets multiple editor windows run without port conflicts.",
                        self.data.rpc_ephemeral,
                        cx.listener(|this, _, _, cx| {
                            this.data.rpc_ephemeral = !this.data.rpc_ephemeral;
                            cx.notify();
                        }),
                    ))
                    .when(!self.data.rpc_ephemeral, |el| {
                        el.child(form_row("Fixed Port", Input::new(&self.rpc_port_in).h(px(32.0))))
                    })
                    .child(toggle_row(
                        "pref-rpc-edits",
                        "Allow Edits Over RPC",
                        "Master switch. When off, CLI tools are restricted to read-only inspection.",
                        self.data.rpc_allow_edits,
                        cx.listener(|this, _, _, cx| {
                            this.data.rpc_allow_edits = !this.data.rpc_allow_edits;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "pref-rpc-approval",
                        "Require Per-Client Approval",
                        "Prompt for Read only / Assets & scripts / Full / Deny the first time a client connects to a project (local consent, not an OS security boundary).",
                        self.data.rpc_require_client_approval,
                        cx.listener(|this, _, _, cx| {
                            this.data.rpc_require_client_approval =
                                !this.data.rpc_require_client_approval;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "pref-rpc-review",
                        "Review Agent Edits (Plan Mode)",
                        "Show a before/after Review card before applying scene operations or writing .masset files.",
                        self.data.rpc_review_edits,
                        cx.listener(|this, _, _, cx| {
                            this.data.rpc_review_edits = !this.data.rpc_review_edits;
                            cx.notify();
                        }),
                    ))
                    .into_any_element()
            }

            PrefsTab::Updates => div()
                .flex()
                .flex_col()
                .gap(px(12.0))
                .child(section_heading("Automatic Updates"))
                .child(toggle_row(
                    "pref-upd-auto",
                    "Check for updates on startup",
                    "Runs `mercury update --check` in the background when the cache is stale.",
                    self.data.auto_check_updates,
                    cx.listener(|this, _, _, cx| {
                        this.data.auto_check_updates = !this.data.auto_check_updates;
                        cx.notify();
                    }),
                ))
                .child(form_row(
                    "Release Channel",
                    div()
                        .flex()
                        .gap(px(6.0))
                        .child(
                            pill_choice(
                                "ch-stable",
                                "Stable",
                                self.data.update_channel != "rc"
                                    && self.data.update_channel != "nightly",
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.data.update_channel = "stable".into();
                                cx.notify();
                            })),
                        )
                        .child(
                            pill_choice(
                                "ch-rc",
                                "Release Candidate (rc)",
                                self.data.update_channel == "rc",
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.data.update_channel = "rc".into();
                                cx.notify();
                            })),
                        )
                        .child(
                            pill_choice(
                                "ch-nightly",
                                "Nightly",
                                self.data.update_channel == "nightly",
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.data.update_channel = "nightly".into();
                                cx.notify();
                            })),
                        ),
                ))
                .child(form_row(
                    "Check Interval (hours)",
                    Input::new(&self.upd_hours_in).h(px(32.0)),
                ))
                .child(
                    div()
                        .pt(px(4.0))
                        .flex()
                        .items_center()
                        .gap(px(10.0))
                        .child(
                            ghost_btn("pref-upd-now", Some(icons::REFRESH), "Check Now", false)
                                .h(px(30.0))
                                .px(px(12.0))
                                .border_1()
                                .border_color(theme::border())
                                .on_click(cx.listener(|this, _, _, cx| {
                                    let r = this
                                        .store
                                        .update(cx, |s, _| s.engine_mut().launch_update_check());
                                    this.status = Some(match r {
                                        Ok(()) => (true, "Background update check started.".into()),
                                        Err(e) => (false, e),
                                    });
                                    cx.notify();
                                })),
                        )
                        .child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_muted())
                                .child(if self.data.update_last_checked.is_empty() {
                                    "Not checked yet".to_string()
                                } else {
                                    format!("Last checked: {}", self.data.update_last_checked)
                                }),
                        ),
                )
                .into_any_element(),

            PrefsTab::Privacy => div()
                .flex()
                .flex_col()
                .gap(px(12.0))
                .child(section_heading("Mercury Editor Telemetry (Opt-in)"))
                .when(self.data.sentry_disabled_by_env, |el| {
                    el.child(
                        div()
                            .p(px(10.0))
                            .rounded(px(theme::RADIUS))
                            .bg(theme::bg_chrome())
                            .border_1()
                            .border_color(theme::border())
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::warn_tint())
                            .child("Telemetry is disabled by environment variable (MERCURY_DISABLE_SENTRY, DO_NOT_TRACK, or empty MERCURY_SENTRY_DSN)."),
                    )
                })
                .child(toggle_row(
                    "pref-tel-crash",
                    "Crash & Error Reports",
                    "Send crash traces and scrubbed warn/error diagnostic logs to help fix Mercury Editor stability issues.",
                    self.data.telemetry_crash_reports,
                    cx.listener(|this, _, _, cx| {
                        this.data.telemetry_crash_reports = !this.data.telemetry_crash_reports;
                        cx.notify();
                    }),
                ))
                .child(toggle_row(
                    "pref-tel-sess",
                    "Session & Release Health",
                    "Crash-free session rates and opaque hashed installation ID for unique user impact (never name, email, or IP).",
                    self.data.telemetry_session_health,
                    cx.listener(|this, _, _, cx| {
                        this.data.telemetry_session_health = !this.data.telemetry_session_health;
                        cx.notify();
                    }),
                ))
                .child(toggle_row(
                    "pref-tel-perf",
                    "Performance Traces",
                    "Startup, build, and map load timing spans.",
                    self.data.telemetry_performance_traces,
                    cx.listener(|this, _, _, cx| {
                        this.data.telemetry_performance_traces =
                            !this.data.telemetry_performance_traces;
                        cx.notify();
                    }),
                ))
                .child(toggle_row(
                    "pref-tel-usage",
                    "Product Usage",
                    "Anonymous feature counts (never includes file paths or source code).",
                    self.data.telemetry_product_usage,
                    cx.listener(|this, _, _, cx| {
                        this.data.telemetry_product_usage = !this.data.telemetry_product_usage;
                        cx.notify();
                    }),
                ))
                .when(self.data.has_project, |el| {
                    el.child(section_heading("Current Project Game Crash Reporting"))
                        .child(toggle_row(
                            "pref-game-crash",
                            "Enable Crash Reporting in Packaged Game",
                            "Opt-in Sentry reporting for builds shipped from this project.",
                            self.data.game_crash_reporting,
                            cx.listener(|this, _, _, cx| {
                                this.data.game_crash_reporting = !this.data.game_crash_reporting;
                                cx.notify();
                            }),
                        ))
                        .child(form_row(
                            "Custom Sentry DSN",
                            Input::new(&self.game_dsn_in).h(px(32.0)),
                        ))
                })
                .into_any_element(),
        };

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::SLIDERS, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Preferences"),
                        ),
                ),
            )
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .flex()
                    // Left tab rail
                    .child(
                        div()
                            .flex_none()
                            .w(px(180.0))
                            .p(px(10.0))
                            .bg(theme::bg_chrome())
                            .border_r_1()
                            .border_color(theme::border_subtle())
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .children(tabs.into_iter().enumerate().map(|(i, (t, lbl, ic))| {
                                let active = self.tab == t;
                                div()
                                    .id(("prefs-tab", i))
                                    .h(px(30.0))
                                    .px(px(10.0))
                                    .rounded(px(theme::RADIUS))
                                    .flex()
                                    .items_center()
                                    .gap(px(8.0))
                                    .cursor_pointer()
                                    .when(active, |s| {
                                        s.bg(theme::bg_selected())
                                            .text_color(theme::text_primary())
                                    })
                                    .when(!active, |s| {
                                        s.text_color(theme::text_secondary())
                                            .hover(|h| h.bg(theme::bg_hover()))
                                    })
                                    .text_size(px(theme::TEXT_SM + 0.5))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.tab = t;
                                        cx.notify();
                                    }))
                                    .child(icon(
                                        ic,
                                        14.0,
                                        if active {
                                            theme::accent_text()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(lbl)
                            })),
                    )
                    // Right scrollable form
                    .child(
                        div()
                            .id("prefs-body")
                            .flex_1()
                            .min_w_0()
                            .h_full()
                            .overflow_y_scroll()
                            .p(px(20.0))
                            .child(content),
                    ),
            )
            // Footer bar
            .child(
                div()
                    .h(px(50.0))
                    .px(px(16.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .text_color(match &self.status {
                                Some((true, _)) => theme::success(),
                                Some((false, _)) => theme::err_tint(),
                                None => theme::text_muted(),
                            })
                            .child(
                                self.status
                                    .as_ref()
                                    .map(|(_, m)| m.clone())
                                    .unwrap_or_default(),
                            ),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(
                                ghost_btn("prefs-cancel", None, "Close", false)
                                    .h(px(30.0))
                                    .px(px(12.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(|_, window, _| window.remove_window()),
                            )
                            .child(
                                primary_btn("prefs-save", Some(icons::CHECK), "Save Preferences")
                                    .h(px(30.0))
                                    .px(px(14.0))
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.collect_and_save(true, window, cx);
                                    })),
                            ),
                    ),
            )
    }
}

pub fn open_preferences_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).prefs_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(740.0), px(540.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Preferences".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(620.0), px(440.0))),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| PreferencesView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.prefs_window = Some(handle));
    }
}

// ============================================================================
// 2. Build & Package Window (Target · Packing · Metadata · Rendering · Sentry)
// ============================================================================

pub struct BuildPackageView {
    store: Entity<EditorStore>,
    cfg: BuildConfigData,
    out_dir_in: Entity<InputState>,
    title_in: Entity<InputState>,
    publisher_in: Entity<InputState>,
    version_in: Entity<InputState>,
    bundle_id_in: Entity<InputState>,
    desc_in: Entity<InputState>,
    icon_in: Entity<InputState>,
    scale_in: Entity<InputState>,
    sharp_in: Entity<InputState>,
    dsn_in: Entity<InputState>,
    status: Option<(bool, String)>,
}

impl BuildPackageView {
    fn new(
        store: Entity<EditorStore>,
        preset_target: Option<&str>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let mut cfg = store.update(cx, |s, _| s.engine_mut().get_build_config());
        if cfg.render_pipeline.is_empty() {
            cfg.render_pipeline = "deferred".to_string();
        }
        cfg.web_supported = cfg.render_pipeline == "forward_plus";
        if let Some(t) = preset_target {
            if t != "web" || cfg.web_supported {
                cfg.target = t.to_string();
            }
        }
        if !cfg.web_supported && cfg.target == "web" {
            cfg.target = if cfg!(target_os = "linux") {
                "linux".to_string()
            } else {
                "macos".to_string()
            };
        }
        let mk_in = |val: String, ph: &'static str, window: &mut Window, cx: &mut Context<Self>| {
            cx.new(|cx| {
                let mut st = InputState::new(window, cx).placeholder(ph);
                st.set_value(val, window, cx);
                st
            })
        };
        let out_dir_in = mk_in(cfg.output_dir.clone(), "Builds/MyGame", window, cx);
        let title_in = mk_in(cfg.title.clone(), "Game Title", window, cx);
        let publisher_in = mk_in(cfg.publisher.clone(), "Publisher", window, cx);
        let version_in = mk_in(cfg.version.clone(), "1.0.0", window, cx);
        let bundle_id_in = mk_in(cfg.bundle_id.clone(), "com.studio.game", window, cx);
        let desc_in = mk_in(cfg.description.clone(), "Short description", window, cx);
        let icon_in = mk_in(cfg.icon_path.clone(), "res://icon.png", window, cx);
        let scale_in = mk_in(format!("{:.2}", cfg.render_scale), "1.00", window, cx);
        let sharp_in = mk_in(
            format!("{:.2}", cfg.render_fsr_sharpness),
            "0.20",
            window,
            cx,
        );
        let dsn_in = mk_in(
            cfg.game_sentry_dsn.clone(),
            "https://<key>@<host>/<project_id>",
            window,
            cx,
        );
        Self {
            store,
            cfg,
            out_dir_in,
            title_in,
            publisher_in,
            version_in,
            bundle_id_in,
            desc_in,
            icon_in,
            scale_in,
            sharp_in,
            dsn_in,
            status: None,
        }
    }

    fn browse_output(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.store
            .read(cx)
            .set_modal_dialog(Some("Choose Build Output Folder"));
        let rx = cx.prompt_for_paths(PathPromptOptions {
            files: false,
            directories: true,
            multiple: false,
            prompt: Some("Choose Build Output Folder".into()),
        });
        let out_in = self.out_dir_in.clone();
        let store = self.store.clone();
        let win_h = window.window_handle();
        cx.spawn(async move |_, cx| {
            let picked = rx.await;
            let _ = cx.update(|cx| {
                store.read(cx).set_modal_dialog(None);
            });
            if let Ok(Ok(Some(paths))) = picked {
                if let Some(first) = paths.first() {
                    let s = first.to_string_lossy().into_owned();
                    let _ = win_h.update(cx, |_, window, cx| {
                        out_in.update(cx, |st, cx| st.set_value(s, window, cx));
                    });
                }
            }
        })
        .detach();
    }

    fn start_build(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.cfg.output_dir = self.out_dir_in.read(cx).value().trim().to_string();
        self.cfg.title = self.title_in.read(cx).value().trim().to_string();
        self.cfg.publisher = self.publisher_in.read(cx).value().trim().to_string();
        self.cfg.version = self.version_in.read(cx).value().trim().to_string();
        self.cfg.bundle_id = self.bundle_id_in.read(cx).value().trim().to_string();
        self.cfg.description = self.desc_in.read(cx).value().trim().to_string();
        self.cfg.icon_path = self.icon_in.read(cx).value().trim().to_string();
        if let Ok(v) = self.scale_in.read(cx).value().trim().parse::<f32>() {
            self.cfg.render_scale = v.clamp(0.25, 2.0);
        }
        if let Ok(v) = self.sharp_in.read(cx).value().trim().parse::<f32>() {
            self.cfg.render_fsr_sharpness = v.clamp(0.0, 2.0);
        }
        self.cfg.game_sentry_dsn = self.dsn_in.read(cx).value().trim().to_string();

        let payload = self.cfg.clone();
        let res = self.store.update(cx, |s, cx| {
            let r = s.engine_mut().build_game_config(&payload);
            s.force_refresh(cx);
            r
        });
        match res {
            Ok(()) => {
                window.remove_window();
            }
            Err(e) => {
                self.status = Some((false, e));
                cx.notify();
            }
        }
    }
}

impl Render for BuildPackageView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let pack_sizes = [
            ("Single Pack", 0),
            ("64 MiB", 64),
            ("256 MiB", 256),
            ("512 MiB", 512),
            ("1 GiB", 1024),
        ];
        let comps = ["none", "fast", "balanced", "max"];
        let aas = ["none", "fxaa", "taa"];
        let fsr_quals = ["ultra_quality", "quality", "balanced", "performance"];

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::PACKAGE, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Build & Package Game"),
                        ),
                ),
            )
            .child(
                div()
                    .id("build-pkg-scroll")
                    .flex_1()
                    .min_h_0()
                    .overflow_y_scroll()
                    .p(px(20.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(section_heading("Target & Output"))
                    .child(form_row(
                        "Platform Target",
                        div()
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .child(
                                div().flex().gap(px(6.0)).children(
                                    [("macos", "macOS"), ("linux", "Linux"), ("web", "Web (WASM)")]
                                        .into_iter()
                                        .enumerate()
                                        .map(|(i, (slug, lbl))| {
                                            let slug_s = slug.to_string();
                                            let disabled = slug == "web"
                                                && self.cfg.render_pipeline != "forward_plus";
                                            pill_choice(
                                                ("bt", i),
                                                lbl,
                                                !disabled && self.cfg.target == slug,
                                            )
                                            .when(disabled, |el| el.opacity(0.4))
                                            .on_click(cx.listener(
                                                move |this, _, _, cx| {
                                                    if slug_s == "web"
                                                        && this.cfg.render_pipeline
                                                            != "forward_plus"
                                                    {
                                                        return;
                                                    }
                                                    this.cfg.target = slug_s.clone();
                                                    cx.notify();
                                                },
                                            ))
                                        }),
                                ),
                            )
                            .when(self.cfg.render_pipeline != "forward_plus", |el| {
                                el.child(
                                    div()
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_muted())
                                        .child(
                                            "Web (WASM) export requires the Forward+ renderer.",
                                        ),
                                )
                            }),
                    ))
                    .child(form_row(
                        "Output Folder",
                        div()
                            .flex()
                            .gap(px(8.0))
                            .child(div().flex_1().min_w_0().child(Input::new(&self.out_dir_in).h(px(32.0))))
                            .child(
                                ghost_btn("bld-browse", Some(icons::FOLDER_OPEN), "Browse…", false)
                                    .h(px(32.0))
                                    .px(px(10.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.browse_output(window, cx);
                                    })),
                            ),
                    ))
                    .child(form_row(
                        "Pack Split Size",
                        div().flex().flex_wrap().gap(px(6.0)).children(
                            pack_sizes.into_iter().enumerate().map(|(i, (lbl, mb))| {
                                pill_choice(("psz", i), lbl, self.cfg.pack_size_mb == mb).on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        this.cfg.pack_size_mb = mb;
                                        cx.notify();
                                    }),
                                )
                            }),
                        ),
                    ))
                    .child(form_row(
                        "Compression",
                        div().flex().gap(px(6.0)).children(comps.into_iter().enumerate().map(
                            |(i, c)| {
                                let cs = c.to_string();
                                pill_choice(("cmp", i), c, self.cfg.pack_compression == c)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.cfg.pack_compression = cs.clone();
                                        cx.notify();
                                    }))
                            },
                        )),
                    ))
                    .child(toggle_row(
                        "bld-all-files",
                        "Pack All Project Files",
                        "When off, packs only assets reachable from maps and C++ references.",
                        self.cfg.pack_all_files,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.pack_all_files = !this.cfg.pack_all_files;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "bld-archive",
                        "Create Distribution Archive (.zip / .tar.gz)",
                        "Also package the output folder into a ready-to-share archive.",
                        self.cfg.create_archive,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.create_archive = !this.cfg.create_archive;
                            cx.notify();
                        }),
                    ))
                    .child(section_heading("Package Metadata"))
                    .child(form_row("Title", Input::new(&self.title_in).h(px(32.0))))
                    .child(form_row("Publisher", Input::new(&self.publisher_in).h(px(32.0))))
                    .child(form_row("Version", Input::new(&self.version_in).h(px(32.0))))
                    .child(form_row("Bundle ID", Input::new(&self.bundle_id_in).h(px(32.0))))
                    .child(form_row("Description", Input::new(&self.desc_in).h(px(32.0))))
                    .child(form_row("Icon (res://)", Input::new(&self.icon_in).h(px(32.0))))
                    .child(section_heading("Rendering Settings"))
                    .child(form_row(
                        "Render Pipeline",
                        div().flex().gap(px(6.0)).children(
                            [
                                ("deferred", "Deferred (Desktop)"),
                                ("forward_plus", "Forward+ (Desktop & Web)"),
                            ]
                            .into_iter()
                            .enumerate()
                            .map(|(i, (slug, lbl))| {
                                let s = slug.to_string();
                                pill_choice(("rpipe", i), lbl, self.cfg.render_pipeline == slug)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.cfg.render_pipeline = s.clone();
                                        this.cfg.web_supported = s == "forward_plus";
                                        if !this.cfg.web_supported && this.cfg.target == "web" {
                                            this.cfg.target = if cfg!(target_os = "linux") {
                                                "linux".to_string()
                                            } else {
                                                "macos".to_string()
                                            };
                                        }
                                        cx.notify();
                                    }))
                            }),
                        ),
                    ))
                    .child(form_row(
                        "Anti-Aliasing",
                        div().flex().gap(px(6.0)).children(aas.into_iter().enumerate().map(
                            |(i, aa)| {
                                let s = aa.to_string();
                                pill_choice(("aa", i), aa.to_uppercase(), self.cfg.render_aa == aa)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.cfg.render_aa = s.clone();
                                        cx.notify();
                                    }))
                            },
                        )),
                    ))
                    .child(toggle_row(
                        "bld-fsr",
                        "AMD FSR 1.0 Upscaling",
                        "",
                        self.cfg.render_fsr,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.render_fsr = !this.cfg.render_fsr;
                            cx.notify();
                        }),
                    ))
                    .when(self.cfg.render_fsr, |el| {
                        el.child(form_row(
                            "FSR Quality",
                            div().flex().flex_wrap().gap(px(6.0)).children(
                                fsr_quals.into_iter().enumerate().map(|(i, q)| {
                                    let qs = q.to_string();
                                    pill_choice(("fsrq", i), q, self.cfg.render_fsr_quality == q)
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.cfg.render_fsr_quality = qs.clone();
                                            cx.notify();
                                        }))
                                }),
                            ),
                        ))
                        .child(form_row("Render Scale", Input::new(&self.scale_in).h(px(32.0))))
                        .child(form_row("FSR Sharpness", Input::new(&self.sharp_in).h(px(32.0))))
                    })
                    .child(toggle_row(
                        "bld-gi",
                        "Global Illumination (GI)",
                        "",
                        self.cfg.render_gi,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.render_gi = !this.cfg.render_gi;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "bld-sky",
                        "Procedural Sky",
                        "",
                        self.cfg.render_sky,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.render_sky = !this.cfg.render_sky;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "bld-ao",
                        "High-Quality AO + Bent Normals",
                        "",
                        self.cfg.render_hq_ao,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.render_hq_ao = !this.cfg.render_hq_ao;
                            this.cfg.render_ao_bent_normals = this.cfg.render_hq_ao;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "bld-cs",
                        "Contact Shadows & SSCT",
                        "",
                        self.cfg.render_contact_shadows,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.render_contact_shadows = !this.cfg.render_contact_shadows;
                            this.cfg.render_ssct = this.cfg.render_contact_shadows;
                            cx.notify();
                        }),
                    ))
                    .child(section_heading("Crash Reporting"))
                    .child(toggle_row(
                        "bld-sentry",
                        "Enable Game Crash Reporting",
                        "",
                        self.cfg.game_crash_reporting,
                        cx.listener(|this, _, _, cx| {
                            this.cfg.game_crash_reporting = !this.cfg.game_crash_reporting;
                            cx.notify();
                        }),
                    ))
                    .when(self.cfg.game_crash_reporting, |el| {
                        el.child(form_row("Sentry DSN", Input::new(&self.dsn_in).h(px(32.0))))
                    }),
            )
            .child(
                div()
                    .h(px(50.0))
                    .px(px(16.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::err_tint())
                            .child(
                                self.status
                                    .as_ref()
                                    .map(|(_, m)| m.clone())
                                    .unwrap_or_default(),
                            ),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(
                                ghost_btn("bld-cancel", None, "Cancel", false)
                                    .h(px(30.0))
                                    .px(px(12.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(|_, window, _| window.remove_window()),
                            )
                            .child(
                                primary_btn("bld-run", Some(icons::PACKAGE), "Build & Package")
                                    .h(px(30.0))
                                    .px(px(14.0))
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.start_build(window, cx);
                                    })),
                            ),
                    ),
            )
    }
}

pub fn open_build_window(
    store: Entity<EditorStore>,
    preset_target: Option<&str>,
    cx: &mut App,
) {
    if let Some(existing) = store.read(cx).build_window {
        crate::store::close_window_deferred(existing, cx);
    }
    let bounds = Bounds::centered(None, size(px(680.0), px(640.0)), cx);
    let target_owned = preset_target.map(|s| s.to_string());
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Build & Package Game".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(560.0), px(480.0))),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| {
            BuildPackageView::new(store.clone(), target_owned.as_deref(), window, cx)
        });
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.build_window = Some(handle));
    }
}

// ============================================================================
// 3. About Mercury Editor & Third-Party Credits Window
// ============================================================================

pub struct AboutView {
    data: AboutData,
    selected_credit: usize,
    copied: bool,
}

impl AboutView {
    fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        let data = store.update(cx, |s, _| s.engine_mut().get_about());
        Self {
            data,
            selected_credit: 0,
            copied: false,
        }
    }
}

impl Render for AboutView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let clip_text = self.data.clipboard.clone();
        let active_notice = self
            .data
            .credits
            .get(self.selected_credit)
            .map(|c| c.notice.clone())
            .unwrap_or_default();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(TitleBar::new().bg(theme::bg_chrome()).child(div()))
            .child(
                div()
                    .p(px(20.0))
                    .flex()
                    .items_center()
                    .justify_between()
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(14.0))
                            .child(theme::mercury_logo_badge(44.0))
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .text_size(px(17.0))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .child("Mercury Editor"),
                                    )
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .text_color(theme::text_secondary())
                                            .child(self.data.display.clone()),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(8.0))
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_muted())
                                            .when(!self.data.build_type.is_empty(), |el| {
                                                el.child(badge(self.data.build_type.clone()))
                                            })
                                            .when(!self.data.commit.is_empty(), |el| {
                                                el.child(
                                                    div()
                                                        .font_family(theme::font_mono())
                                                        .child(self.data.commit.clone()),
                                                )
                                            })
                                            .child(self.data.license.clone()),
                                    ),
                            ),
                    )
                    .child(
                        ghost_btn(
                            "about-copy",
                            Some(icons::COPY),
                            if self.copied { "Copied" } else { "Copy Version" },
                            self.copied,
                        )
                        .h(px(30.0))
                        .px(px(10.0))
                        .border_1()
                        .border_color(theme::border())
                        .on_click(cx.listener(move |this, _, _, cx| {
                            cx.write_to_clipboard(ClipboardItem::new_string(clip_text.clone()));
                            this.copied = true;
                            cx.notify();
                        })),
                    ),
            )
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .p(px(16.0))
                    .flex()
                    .flex_col()
                    .gap(px(8.0))
                    .child(section_heading("Third-Party Credits"))
                    .child(
                        div()
                            .id("about-credits-list")
                            .flex_1()
                            .min_h_0()
                            .overflow_y_scroll()
                            .flex()
                            .flex_col()
                            .gap(px(2.0))
                            .children(self.data.credits.iter().enumerate().map(|(ix, c)| {
                                let sel = ix == self.selected_credit;
                                div()
                                    .id(("cred-row", ix))
                                    .h(px(26.0))
                                    .px(px(10.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .cursor_pointer()
                                    .when(sel, |s| s.bg(theme::bg_selected()))
                                    .when(!sel, |s| s.hover(|h| h.bg(theme::bg_hover())))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.selected_credit = ix;
                                        cx.notify();
                                    }))
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .font_weight(FontWeight::MEDIUM)
                                            .child(c.name.clone()),
                                    )
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_muted())
                                            .child(c.license.clone()),
                                    )
                            })),
                    )
                    .child(
                        div()
                            .h(px(76.0))
                            .p(px(10.0))
                            .rounded(px(theme::RADIUS))
                            .bg(theme::bg_input())
                            .border_1()
                            .border_color(theme::border_subtle())
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_secondary())
                            .child(active_notice),
                    ),
            )
    }
}

pub fn open_about_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).about_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(580.0), px(480.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("About Mercury Editor".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| AboutView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.about_window = Some(handle));
    }
}

// ============================================================================
// 4. Check for Updates Window
// ============================================================================

pub struct UpdatesView {
    store: Entity<EditorStore>,
    state: UpdaterStateData,
    status: Option<(bool, String)>,
}

impl UpdatesView {
    fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        let state = store.update(cx, |s, _| s.engine_mut().get_updater_state());
        Self {
            store,
            state,
            status: None,
        }
    }
}

impl Render for UpdatesView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::REFRESH, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Check for Updates"),
                        ),
                ),
            )
            .child(
                div()
                    .flex_1()
                    .p(px(20.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(10.0))
                            .child(badge(format!("Installed: {}", self.state.current_version)))
                            .child(badge(format!("Channel: {}", self.state.channel)))
                            .when(!self.state.latest_version.is_empty(), |el| {
                                el.child(badge(format!("Latest: {}", self.state.latest_version)))
                            }),
                    )
                    .child(
                        div()
                            .text_size(px(theme::TEXT_MD))
                            .text_color(if self.state.editor_update_available {
                                theme::success()
                            } else {
                                theme::text_secondary()
                            })
                            .child(if self.state.editor_update_available {
                                format!("Mercury {} is available.", self.state.latest_version)
                            } else if !self.state.last_error.is_empty() {
                                format!("Last check error: {}", self.state.last_error)
                            } else if self.state.loaded {
                                "You are on the latest version.".to_string()
                            } else {
                                "No cached update check yet. Click Check Now.".to_string()
                            }),
                    )
                    .when(!self.state.release_notes.is_empty(), |el| {
                        el.child(
                            div()
                                .id("upd-notes")
                                .flex_1()
                                .overflow_y_scroll()
                                .p(px(10.0))
                                .rounded(px(theme::RADIUS))
                                .bg(theme::bg_input())
                                .border_1()
                                .border_color(theme::border_subtle())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_secondary())
                                .child(self.state.release_notes.clone()),
                        )
                    })
                    .when_some(self.status.clone(), |el, (ok, msg)| {
                        el.child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .text_color(if ok { theme::success() } else { theme::err_tint() })
                                .child(msg),
                        )
                    }),
            )
            .child(
                div()
                    .h(px(50.0))
                    .px(px(16.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        ghost_btn("upd-refresh", Some(icons::REFRESH), "Check Now", false)
                            .h(px(30.0))
                            .px(px(12.0))
                            .border_1()
                            .border_color(theme::border())
                            .on_click(cx.listener(|this, _, _, cx| {
                                let r = this
                                    .store
                                    .update(cx, |s, _| s.engine_mut().launch_update_check());
                                this.state = this
                                    .store
                                    .update(cx, |s, _| s.engine_mut().get_updater_state());
                                this.status = Some(match r {
                                    Ok(()) => (true, "Update check started in background.".into()),
                                    Err(e) => (false, e),
                                });
                                cx.notify();
                            })),
                    )
                    .child(
                        div()
                            .flex()
                            .gap(px(8.0))
                            .when(self.state.editor_update_available, |el| {
                                el.child(
                                    primary_btn(
                                        "upd-install",
                                        Some(icons::DOWNLOAD),
                                        "Update & Restart",
                                    )
                                    .h(px(30.0))
                                    .px(px(14.0))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        let r = this.store.update(cx, |s, _| {
                                            s.engine_mut().launch_update_and_relaunch()
                                        });
                                        match r {
                                            Ok(()) => cx.quit(),
                                            Err(e) => {
                                                this.status = Some((false, e));
                                                cx.notify();
                                            }
                                        }
                                    })),
                                )
                            })
                            .child(
                                ghost_btn("upd-close", None, "Close", false)
                                    .h(px(30.0))
                                    .px(px(12.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(|_, window, _| window.remove_window()),
                            ),
                    ),
            )
    }
}

pub fn open_updates_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).updates_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(520.0), px(360.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Check for Updates".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| UpdatesView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.updates_window = Some(handle));
    }
}

// ============================================================================
// 5. Crash Reports Window
// ============================================================================

pub struct CrashReportsView {
    store: Entity<EditorStore>,
    data: CrashReportsData,
    selected: usize,
}

impl CrashReportsView {
    fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        let data = store.update(cx, |s, cx| {
            let d = s.engine_mut().get_crash_reports();
            s.engine_mut().mark_crashes_read();
            s.force_refresh(cx);
            d
        });
        Self {
            store,
            data,
            selected: 0,
        }
    }
}

impl Render for CrashReportsView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let cur_text = self
            .data
            .reports
            .get(self.selected)
            .map(|r| r.full_text.clone())
            .unwrap_or_default();
        let copy_text = cur_text.clone();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::TRIANGLE_ALERT, 14.0, theme::err_tint()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Crash Reports"),
                        ),
                ),
            )
            .child(if self.data.reports.is_empty() {
                theme::empty_state(
                    icons::CHECK,
                    "No crash reports",
                    "Mercury Editor has no recorded crash reports.",
                )
                .into_any_element()
            } else {
                div()
                    .flex_1()
                    .min_h_0()
                    .flex()
                    .child(
                        div()
                            .id("crash-list")
                            .flex_none()
                            .w(px(230.0))
                            .h_full()
                            .overflow_y_scroll()
                            .p(px(8.0))
                            .bg(theme::bg_chrome())
                            .border_r_1()
                            .border_color(theme::border_subtle())
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .children(self.data.reports.iter().enumerate().map(|(ix, r)| {
                                let sel = ix == self.selected;
                                div()
                                    .id(("cr-item", ix))
                                    .p(px(8.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .cursor_pointer()
                                    .when(sel, |s| s.bg(theme::bg_selected()))
                                    .when(!sel, |s| s.hover(|h| h.bg(theme::bg_hover())))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.selected = ix;
                                        cx.notify();
                                    }))
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .truncate()
                                            .text_size(px(theme::TEXT_SM))
                                            .font_weight(FontWeight::MEDIUM)
                                            .child(if r.unread {
                                                format!("• {}", r.reason)
                                            } else {
                                                r.reason.clone()
                                            }),
                                    )
                                    .child(
                                        div()
                                            .truncate()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .text_color(theme::text_muted())
                                            .child(r.timestamp.clone()),
                                    )
                            })),
                    )
                    .child(
                        div()
                            .id("crash-body")
                            .flex_1()
                            .min_w_0()
                            .h_full()
                            .overflow_y_scroll()
                            .p(px(14.0))
                            .bg(theme::bg_input())
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS + 0.5))
                            .text_color(theme::text_secondary())
                            .child(cur_text),
                    )
                    .into_any_element()
            })
            .child(
                div()
                    .h(px(48.0))
                    .px(px(14.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .gap(px(6.0))
                            .child(
                                ghost_btn("cr-open", Some(icons::FOLDER_OPEN), "Open Folder", false)
                                    .h(px(28.0))
                                    .px(px(10.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store
                                            .update(cx, |s, _| s.engine_mut().open_crash_folder());
                                    })),
                            )
                            .when(!copy_text.is_empty(), |el| {
                                el.child(
                                    ghost_btn("cr-copy", Some(icons::COPY), "Copy Report", false)
                                        .h(px(28.0))
                                        .px(px(10.0))
                                        .border_1()
                                        .border_color(theme::border())
                                        .on_click(move |_, _, cx| {
                                            cx.write_to_clipboard(ClipboardItem::new_string(
                                                copy_text.clone(),
                                            ));
                                        }),
                                )
                            })
                            .when(!self.data.reports.is_empty(), |el| {
                                el.child(
                                    ghost_btn("cr-clear", Some(icons::TRASH), "Clear All", false)
                                        .h(px(28.0))
                                        .px(px(10.0))
                                        .border_1()
                                        .border_color(theme::border())
                                        .on_click(cx.listener(|this, _, _, cx| {
                                            this.store.update(cx, |s, _| {
                                                s.engine_mut().clear_crash_reports();
                                            });
                                            this.data.reports.clear();
                                            this.selected = 0;
                                            cx.notify();
                                        })),
                                )
                            }),
                    )
                    .child(
                        ghost_btn("cr-close", None, "Close", false)
                            .h(px(28.0))
                            .px(px(12.0))
                            .border_1()
                            .border_color(theme::border())
                            .on_click(|_, window, _| window.remove_window()),
                    ),
            )
    }
}

pub fn open_crash_reports_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).crashes_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(760.0), px(500.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Crash Reports".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| CrashReportsView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.crashes_window = Some(handle));
    }
}

// ============================================================================
// 6. Project Trust Window
// ============================================================================

pub struct ProjectTrustView {
    store: Entity<EditorStore>,
    data: ProjectTrustData,
    error: Option<String>,
}

impl ProjectTrustView {
    fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        let data = store.update(cx, |s, _| s.engine_mut().get_project_trust());
        Self {
            store,
            data,
            error: None,
        }
    }

    fn set_trust(&mut self, trusted: bool, window: &mut Window, cx: &mut Context<Self>) {
        let res = self.store.update(cx, |s, cx| {
            let r = s.engine_mut().set_project_trust(trusted);
            s.force_refresh(cx);
            r
        });
        match res {
            Ok(()) => window.remove_window(),
            Err(e) => {
                self.error = Some(e);
                cx.notify();
            }
        }
    }
}

impl Render for ProjectTrustView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::TRIANGLE_ALERT, 14.0, theme::warn_tint()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Project Trust"),
                        ),
                ),
            )
            .child(
                div()
                    .flex_1()
                    .p(px(20.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(
                        div()
                            .text_size(px(14.5))
                            .font_weight(FontWeight::SEMIBOLD)
                            .child(format!("Trust \"{}\"?", self.data.project_name)),
                    )
                    .child(
                        div()
                            .text_size(px(theme::TEXT_MD))
                            .text_color(theme::text_secondary())
                            .child("Trusted projects may build and execute native C++ code, run Play sessions, and execute Git/Lore commands. Only trust projects from sources you know."),
                    )
                    .child(
                        div()
                            .p(px(10.0))
                            .rounded(px(theme::RADIUS))
                            .bg(theme::bg_chrome())
                            .border_1()
                            .border_color(theme::border_subtle())
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS + 0.5))
                            .text_color(theme::text_muted())
                            .child(self.data.project_root.clone()),
                    )
                    .child(badge(if self.data.trusted {
                        "Currently Trusted"
                    } else {
                        "Currently Untrusted"
                    }))
                    .when_some(self.error.clone(), |el, e| {
                        el.child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::err_tint())
                                .child(e),
                        )
                    }),
            )
            .child(
                div()
                    .h(px(50.0))
                    .px(px(16.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_end()
                    .gap(px(8.0))
                    .child(
                        ghost_btn("trust-no", None, "Don't Trust", false)
                            .h(px(30.0))
                            .px(px(12.0))
                            .border_1()
                            .border_color(theme::border())
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.set_trust(false, window, cx);
                            })),
                    )
                    .child(
                        primary_btn("trust-yes", Some(icons::CHECK), "Trust Project")
                            .h(px(30.0))
                            .px(px(14.0))
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.set_trust(true, window, cx);
                            })),
                    ),
            )
    }
}

pub fn open_project_trust_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).trust_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(500.0), px(310.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Project Trust".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| ProjectTrustView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.trust_window = Some(handle));
    }
}

// ============================================================================
// 7. Migrate Project Structure Window
// ============================================================================

pub struct MigrationView {
    store: Entity<EditorStore>,
    rewrite_cpp: bool,
    create_backup: bool,
    plan: MigrationPlanData,
    status: Option<(bool, String)>,
}

impl MigrationView {
    fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        let plan = store.update(cx, |s, _| s.engine_mut().get_migration_plan(true, true));
        Self {
            store,
            rewrite_cpp: true,
            create_backup: true,
            plan,
            status: None,
        }
    }

    fn refresh_plan(&mut self, cx: &mut Context<Self>) {
        let rw = self.rewrite_cpp;
        let bk = self.create_backup;
        self.plan = self
            .store
            .update(cx, |s, _| s.engine_mut().get_migration_plan(rw, bk));
        cx.notify();
    }
}

impl Render for MigrationView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::FOLDER_OPEN, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Migrate Project Structure"),
                        ),
                ),
            )
            .child(
                div()
                    .id("mig-scroll")
                    .flex_1()
                    .min_h_0()
                    .overflow_y_scroll()
                    .p(px(20.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(badge(format!("Current: v{}", self.plan.from_version)))
                            .child(icon(icons::CHEVRON_RIGHT, 12.0, theme::text_muted()))
                            .child(badge(format!("Target: v{}", self.plan.to_version))),
                    )
                    .child(if self.plan.already_up_to_date {
                        div()
                            .text_size(px(theme::TEXT_MD))
                            .text_color(theme::success())
                            .child("This project is already using the latest layout version.")
                            .into_any_element()
                    } else {
                        div()
                            .flex()
                            .flex_col()
                            .gap(px(10.0))
                            .child(toggle_row(
                                "mig-backup",
                                "Create Pre-Migration Backup",
                                "Saves a copy under .mercury/backups/ before modifying files.",
                                self.create_backup,
                                cx.listener(|this, _, _, cx| {
                                    this.create_backup = !this.create_backup;
                                    this.refresh_plan(cx);
                                }),
                            ))
                            .child(toggle_row(
                                "mig-cpp",
                                "Rewrite C++ Source Paths",
                                "Updates res:// literals and includes inside Source/.",
                                self.rewrite_cpp,
                                cx.listener(|this, _, _, cx| {
                                    this.rewrite_cpp = !this.rewrite_cpp;
                                    this.refresh_plan(cx);
                                }),
                            ))
                            .when(!self.plan.folder_moves.is_empty(), |el| {
                                el.child(section_heading("Planned Folder Moves")).children(
                                    self.plan.folder_moves.iter().map(|m| {
                                        div()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(theme::text_secondary())
                                            .child(format!("{}  →  {}", m.from, m.to))
                                    }),
                                )
                            })
                            .when(!self.plan.file_rewrites.is_empty(), |el| {
                                el.child(section_heading("Files to Rewrite")).children(
                                    self.plan.file_rewrites.iter().take(20).map(|r| {
                                        div()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS + 0.5))
                                            .text_color(theme::text_muted())
                                            .child(format!("{} ({} refs)", r.path, r.count))
                                    }),
                                )
                            })
                            .when(!self.plan.conflicts.is_empty(), |el| {
                                el.child(section_heading("Conflicts")).children(
                                    self.plan.conflicts.iter().map(|c| {
                                        div()
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(theme::err_tint())
                                            .child(c.clone())
                                    }),
                                )
                            })
                            .into_any_element()
                    })
                    .when_some(self.status.clone(), |el, (ok, msg)| {
                        el.child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .text_color(if ok { theme::success() } else { theme::err_tint() })
                                .child(msg),
                        )
                    }),
            )
            .child(
                div()
                    .h(px(50.0))
                    .px(px(16.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        ghost_btn("mig-dismiss", None, "Don't Ask Again", false)
                            .h(px(30.0))
                            .px(px(10.0))
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().dismiss_migration();
                                    s.force_refresh(cx);
                                });
                                window.remove_window();
                            })),
                    )
                    .child(
                        div()
                            .flex()
                            .gap(px(8.0))
                            .child(
                                ghost_btn("mig-close", None, "Close", false)
                                    .h(px(30.0))
                                    .px(px(12.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(|_, window, _| window.remove_window()),
                            )
                            .when(self.plan.can_apply, |el| {
                                el.child(
                                    primary_btn("mig-apply", Some(icons::CHECK), "Migrate Project")
                                        .h(px(30.0))
                                        .px(px(14.0))
                                        .on_click(cx.listener(|this, _, _, cx| {
                                            let rw = this.rewrite_cpp;
                                            let bk = this.create_backup;
                                            let res = this.store.update(cx, |s, cx| {
                                                let r = s.engine_mut().apply_migration(rw, bk);
                                                s.force_refresh(cx);
                                                r
                                            });
                                            match res {
                                                Ok(msg) => {
                                                    this.status = Some((true, msg));
                                                    this.refresh_plan(cx);
                                                }
                                                Err(e) => {
                                                    this.status = Some((false, e));
                                                    cx.notify();
                                                }
                                            }
                                        })),
                                )
                            }),
                    ),
            )
    }
}

pub fn open_migration_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).migration_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(580.0), px(480.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Migrate Project Structure".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        ..Default::default()
    };
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| MigrationView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.migration_window = Some(handle));
    }
}

// ============================================================================
// 8. First-Startup / Policy-Update Privacy & Telemetry Consent Window
// ============================================================================

struct PrivacyConsentView {
    store: Entity<EditorStore>,
    data: PreferencesData,
    is_update: bool,
    submitted: std::sync::Arc<std::sync::atomic::AtomicBool>,
}

impl PrivacyConsentView {
    fn new(
        store: Entity<EditorStore>,
        submitted: std::sync::Arc<std::sync::atomic::AtomicBool>,
        cx: &mut Context<Self>,
    ) -> Self {
        let mut data = store.update(cx, |s, _| s.engine_mut().get_preferences());
        let is_update = data.privacy_policy_version > 0
            || data.telemetry_crash_reports
            || data.telemetry_session_health
            || data.telemetry_performance_traces
            || data.telemetry_product_usage;
        if !is_update {
            data.telemetry_crash_reports = false;
            data.telemetry_session_health = false;
            data.telemetry_performance_traces = false;
            data.telemetry_product_usage = false;
        }
        Self {
            store,
            data,
            is_update,
            submitted,
        }
    }

    fn save_and_close(
        &mut self,
        override_all: Option<bool>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if let Some(val) = override_all {
            self.data.telemetry_crash_reports = val;
            self.data.telemetry_session_health = val;
            self.data.telemetry_performance_traces = val;
            self.data.telemetry_product_usage = val;
        }
        self.data.accept_privacy_policy = true;
        self.submitted
            .store(true, std::sync::atomic::Ordering::Release);
        let payload = self.data.clone();
        self.store.update(cx, |s, cx| {
            let _ = s.engine_mut().save_preferences(&payload);
            s.privacy_window = None;
            s.force_refresh(cx);
        });
        window.remove_window();
    }
}

impl Render for PrivacyConsentView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let ver = self.data.current_privacy_policy_version;
        let heading = if self.is_update {
            format!("Privacy Policy Updated (v{ver})")
        } else {
            format!("Help Improve Mercury Engine (Privacy Policy v{ver})")
        };
        let subtitle = if self.is_update {
            "Telemetry is paused until you review and confirm your preferences for the updated policy. Previously enabled categories are pre-filled below."
        } else {
            "All telemetry in Mercury Editor is strictly opt-in and off by default. Nothing is sent unless you enable one or more categories below. You can change these anytime in Preferences > Privacy & Telemetry."
        };
        let policy_url = self.data.privacy_policy_url.clone();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().bg(theme::bg_chrome()).child(
                    div()
                        .size_full()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(icon(icons::INFO, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Privacy & Telemetry"),
                        ),
                ),
            )
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .p(px(18.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(
                        div()
                            .text_size(px(theme::TEXT_MD + 2.0))
                            .font_weight(FontWeight::SEMIBOLD)
                            .child(heading),
                    )
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_secondary())
                            .child(subtitle),
                    )
                    .child(toggle_row(
                        "consent-crash",
                        "Crash & Error Reports",
                        "Rust panics in Mercury Editor, native C++/GPU crashes in mercury_runtime_host, scrubbed warn/error diagnostic logs, and recent breadcrumbs (home/tmp paths and tokens are scrubbed).",
                        self.data.telemetry_crash_reports,
                        cx.listener(|this, _, _, cx| {
                            this.data.telemetry_crash_reports = !this.data.telemetry_crash_reports;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "consent-session",
                        "Session & Release Health",
                        "Healthy vs. crashed session status with an opaque hashed installation ID for unique user impact and normalized OS/architecture metadata (games built with Mercury stay strictly anonymous).",
                        self.data.telemetry_session_health,
                        cx.listener(|this, _, _, cx| {
                            this.data.telemetry_session_health =
                                !this.data.telemetry_session_health;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "consent-traces",
                        "Performance Traces",
                        "Timing spans for startup, project/map load & save, asset cooking, builds, Play, and RPC tool calls (never per-frame render ticks).",
                        self.data.telemetry_performance_traces,
                        cx.listener(|this, _, _, cx| {
                            this.data.telemetry_performance_traces =
                                !this.data.telemetry_performance_traces;
                            cx.notify();
                        }),
                    ))
                    .child(toggle_row(
                        "consent-usage",
                        "Product Usage Analytics",
                        "Anonymous feature counts (panels, tools, build targets, presets — never project files, source code, or paths).",
                        self.data.telemetry_product_usage,
                        cx.listener(|this, _, _, cx| {
                            this.data.telemetry_product_usage = !this.data.telemetry_product_usage;
                            cx.notify();
                        }),
                    ))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .pt(px(4.0))
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_XS))
                                    .text_color(theme::text_muted())
                                    .child("Never collects source code, project assets, names, emails, IP addresses, credentials, or screenshots."),
                            )
                            .child(
                                ghost_btn("consent-policy-link", None, "Read Privacy Policy", false)
                                    .h(px(26.0))
                                    .px(px(10.0))
                                    .on_click(move |_, _, cx| {
                                        if !policy_url.is_empty() {
                                            cx.open_url(&policy_url);
                                        }
                                    }),
                            ),
                    ),
            )
            .child(
                div()
                    .flex_none()
                    .px(px(16.0))
                    .py(px(10.0))
                    .bg(theme::bg_chrome())
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        ghost_btn("consent-decline", None, "Keep All Disabled", false)
                            .h(px(30.0))
                            .px(px(12.0))
                            .border_1()
                            .border_color(theme::border())
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.save_and_close(Some(false), window, cx);
                            })),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(8.0))
                            .child(
                                ghost_btn("consent-save", None, "Save Selection", false)
                                    .h(px(30.0))
                                    .px(px(12.0))
                                    .border_1()
                                    .border_color(theme::border())
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.save_and_close(None, window, cx);
                                    })),
                            )
                            .child(
                                primary_btn("consent-enable-all", Some(icons::CHECK), "Enable All")
                                    .h(px(30.0))
                                    .px(px(14.0))
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.save_and_close(Some(true), window, cx);
                                    })),
                            ),
                    ),
            )
    }
}

pub fn open_privacy_consent_window(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).privacy_window {
        if existing
            .update(cx, |_, window, _| window.activate_window())
            .is_ok()
        {
            return;
        }
    }
    let bounds = Bounds::centered(None, size(px(620.0), px(520.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Privacy & Telemetry".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(540.0), px(460.0))),
        ..Default::default()
    };
    let submitted = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let st_close = store.clone();
        let sub_close = submitted.clone();
        window.on_window_should_close(cx, move |_window, cx| {
            if !sub_close.swap(true, std::sync::atomic::Ordering::AcqRel) {
                st_close.update(cx, |s, cx| {
                    let mut prefs = s.engine_mut().get_preferences();
                    prefs.telemetry_crash_reports = false;
                    prefs.telemetry_session_health = false;
                    prefs.telemetry_performance_traces = false;
                    prefs.telemetry_product_usage = false;
                    prefs.accept_privacy_policy = true;
                    let _ = s.engine_mut().save_preferences(&prefs);
                    s.privacy_window = None;
                    s.force_refresh(cx);
                });
            }
            true
        });
        let view = cx.new(|cx| PrivacyConsentView::new(store.clone(), submitted, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, _| s.privacy_window = Some(handle));
    }
}
