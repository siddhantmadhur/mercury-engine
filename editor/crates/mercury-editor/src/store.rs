// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Central GPUI state store wrapping the C++ `MercuryEngine` FFI bridge.
//! All panels and separate OS windows observe this single `Entity<EditorStore>`.

#![allow(dead_code)]

use crate::ffi::{
    self, ActivityState, AnimatorState, AssetInspector, AssetPreviewImage, AvailableComponent,
    CheckpointListState, CheckpointOpResult, ConsentState, ConsoleEntry, EditorStateSnapshot,
    FramePixels, HierarchyNode, InputActionsState, InspectorNode, ME_TICK_FLAG_CAN_REDO, ME_TICK_FLAG_CAN_UNDO,
    ME_TICK_FLAG_DIRTY, ME_TICK_FLAG_FOCUS_ANIM, ME_TICK_FLAG_FOCUS_INPUT, ME_TICK_FLAG_FOCUS_UI,
    ME_TICK_FLAG_GPU_BUSY, ME_TICK_FLAG_HAS_PROJECT, ME_TICK_FLAG_HAS_UNSAVED,
    ME_TICK_FLAG_IS_PLAYING, ME_TICK_FLAG_MODEL_PRELOADING, ME_TICK_FLAG_RELEASE_BUSY,
    ME_TICK_FLAG_RENDER_ACTIVE, ME_TICK_FLAG_SHOW_METAL_HUD, ME_TICK_FLAG_VIEW_2D,
    MeFastTickState, MercuryEngine, OverlayBatch, ProfilerState, ProjectDirEntry,
    RevertSessionResult, UiBuilderState, VcsState,
};
use gpui::{App, Context, Entity, WindowHandle};
use std::time::{Duration, Instant};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DockPanelId {
    Hierarchy,
    Vcs,
    Inspector,
    Activity,
    Project,
    Console,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PanelVisibility {
    pub hierarchy: bool,
    pub vcs: bool,
    pub inspector: bool,
    pub activity: bool,
    pub project: bool,
    pub console: bool,
}

impl Default for PanelVisibility {
    fn default() -> Self {
        Self {
            hierarchy: true,
            vcs: true,
            inspector: true,
            activity: true,
            project: true,
            console: true,
        }
    }
}

pub struct EditorStore {
    engine: MercuryEngine,
    pub state: EditorStateSnapshot,
    pub hierarchy: Vec<HierarchyNode>,
    pub inspector: Option<InspectorNode>,
    pub asset_inspector: Option<AssetInspector>,
    pub available_components: Vec<AvailableComponent>,
    pub console: Vec<ConsoleEntry>,
    pub project_dir: String,
    pub project_entries: Vec<ProjectDirEntry>,
    pub ui_builder: UiBuilderState,
    pub input_actions: InputActionsState,
    pub animator: AnimatorState,
    pub vcs: VcsState,
    pub activity: ActivityState,
    pub checkpoints: CheckpointListState,
    pub consent: ConsentState,

    last_hierarchy_rev: u64,
    last_inspector_key: (u64, u64),
    last_console_ver: usize,
    last_ui_rev: u64,
    last_input_rev: u64,
    last_anim_rev: u64,
    last_vcs_rev: u64,
    last_activity_rev: u64,
    last_consent_rev: u64,
    last_engine_asset_preview_rev: u64,
    last_dir_poll: Instant,
    last_profiler_notify: Instant,

    // Fine-grained revision/frame tokens so each panel only re-renders when
    // its own data changes instead of re-rendering the entire UI at 120Hz.
    pub scene_frame_id: u64,
    pub preview_frame_id: u64,
    pub ui_frame_id: u64,
    pub project_entries_rev: u64,
    pub asset_preview_rev: u64,
    pub activity_rev: u64,
    pub consent_rev: u64,
    pub agent_edit_count: u64,
    pub activity_seen_edit_count: u64,
    pub chrome_rev: u64,
    pub fps_rev: u64,
    pub profiler_rev: u64,
    pub render_active: bool,
    pub gpu_busy: bool,

    // Pending window open/focus requests emitted by C++ (`Consume*FocusRequest`).
    pub pending_open_ui_builder: bool,
    pub pending_open_input_actions: bool,
    pub pending_open_animator: bool,
    pub pending_toggle_palette: bool,

    // Docked panel visibility (toggled via the OBS-style Window menu).
    pub panels: PanelVisibility,
    pub layout_rev: u64,
    pub layout_reset_requested: bool,

    // Single-instance handles for the main editor window, launcher, secondary windows, and dialogs.
    pub launcher_window: Option<WindowHandle<gpui_component::Root>>,
    pub editor_window: Option<WindowHandle<gpui_component::Root>>,
    pub camera_preview_window: Option<WindowHandle<gpui_component::Root>>,
    pub ui_builder_window: Option<WindowHandle<gpui_component::Root>>,
    pub input_actions_window: Option<WindowHandle<gpui_component::Root>>,
    pub animator_window: Option<WindowHandle<gpui_component::Root>>,
    pub profiler_window: Option<WindowHandle<gpui_component::Root>>,
    pub prefs_window: Option<WindowHandle<gpui_component::Root>>,
    pub build_window: Option<WindowHandle<gpui_component::Root>>,
    pub about_window: Option<WindowHandle<gpui_component::Root>>,
    pub updates_window: Option<WindowHandle<gpui_component::Root>>,
    pub crashes_window: Option<WindowHandle<gpui_component::Root>>,
    pub trust_window: Option<WindowHandle<gpui_component::Root>>,
    pub migration_window: Option<WindowHandle<gpui_component::Root>>,
    pub privacy_window: Option<WindowHandle<gpui_component::Root>>,
}

impl EditorStore {
    pub fn from_engine(mut engine: MercuryEngine, cx: &mut Context<Self>) -> Self {
        let state = engine.state_snapshot();
        let has_proj = state.has_project;
        let hierarchy = if has_proj {
            engine.hierarchy()
        } else {
            Vec::new()
        };
        let inspector = if has_proj { engine.inspector() } else { None };
        let asset_inspector = if has_proj && !state.selected_asset.is_empty() {
            engine.asset_inspector()
        } else {
            None
        };
        let available_components = if has_proj {
            engine.available_components()
        } else {
            Vec::new()
        };
        let console = engine.console_lines();
        let project_entries = if has_proj {
            engine.list_project_dir("")
        } else {
            Vec::new()
        };
        let ui_builder = if has_proj {
            engine.ui_state()
        } else {
            UiBuilderState::default()
        };
        let input_actions = if has_proj {
            engine.input_state()
        } else {
            InputActionsState::default()
        };
        let animator = if has_proj {
            engine.anim_state()
        } else {
            AnimatorState::default()
        };
        let vcs = if has_proj {
            engine.vcs_state()
        } else {
            VcsState::default()
        };
        let activity = engine.activity_state();
        let init_activity_rev = activity.revision;
        let init_agent_edits = activity.agent_edit_count;
        let consent = engine.consent_state();
        let init_consent_rev = consent.revision;

        let store = Self {
            last_hierarchy_rev: state.hierarchy_revision,
            last_inspector_key: (state.map_revision, state.selection_revision),
            last_console_ver: state.console_version,
            last_ui_rev: state.ui_builder_rev,
            last_input_rev: state.input_actions_rev,
            last_anim_rev: state.animator_rev,
            last_vcs_rev: state.vcs_rev,
            last_activity_rev: init_activity_rev,
            last_consent_rev: init_consent_rev,
            last_engine_asset_preview_rev: 0,
            last_dir_poll: Instant::now(),
            last_profiler_notify: Instant::now(),
            scene_frame_id: 0,
            preview_frame_id: 0,
            ui_frame_id: 0,
            project_entries_rev: 1,
            asset_preview_rev: 1,
            activity_rev: init_activity_rev,
            consent_rev: init_consent_rev,
            agent_edit_count: init_agent_edits,
            activity_seen_edit_count: init_agent_edits,
            chrome_rev: 1,
            fps_rev: 1,
            profiler_rev: 1,
            render_active: has_proj,
            gpu_busy: false,
            pending_open_ui_builder: state.focus_ui_builder,
            pending_open_input_actions: state.focus_input_actions,
            pending_open_animator: state.focus_animator,
            pending_toggle_palette: false,
            engine,
            state,
            hierarchy,
            inspector,
            asset_inspector,
            available_components,
            console,
            project_dir: String::new(),
            project_entries,
            ui_builder,
            input_actions,
            animator,
            vcs,
            activity,
            checkpoints: CheckpointListState::default(),
            consent,
            panels: PanelVisibility::default(),
            layout_rev: 0,
            layout_reset_requested: false,
            launcher_window: None,
            editor_window: None,
            camera_preview_window: None,
            ui_builder_window: None,
            input_actions_window: None,
            animator_window: None,
            profiler_window: None,
            prefs_window: None,
            build_window: None,
            about_window: None,
            updates_window: None,
            crashes_window: None,
            trust_window: None,
            migration_window: None,
            privacy_window: None,
        };

        // Adaptive deadline-paced frame loop: high-rate (~400Hz ceiling,
        // naturally paced by the GPU queue) while rendering/interacting,
        // relaxing to ~60Hz lightweight idle ticks when static so CPU/GPU stay quiet.
        cx.spawn(async move |this, cx| {
            let mut next_tick = Instant::now();
            loop {
                let (active, gpu_busy) = this
                    .update(cx, |store, cx| {
                        store.tick(cx);
                        (store.render_active, store.gpu_busy)
                    })
                    .unwrap_or((false, false));
                if this.upgrade().is_none() {
                    break;
                }
                let period = if active {
                    if gpu_busy {
                        Duration::from_micros(1_500)
                    } else {
                        Duration::from_micros(2_500)
                    }
                } else {
                    Duration::from_millis(16)
                };
                let now = Instant::now();
                next_tick += period;
                if next_tick <= now {
                    if now.duration_since(next_tick) > period * 4 {
                        next_tick = now + period;
                    } else {
                        next_tick = now + Duration::from_micros(500);
                    }
                }
                cx.background_executor()
                    .timer(next_tick.saturating_duration_since(now))
                    .await;
            }
        })
        .detach();

        store
    }

    pub fn engine_mut(&mut self) -> &mut MercuryEngine {
        &mut self.engine
    }

    pub fn set_modal_dialog(&self, title: Option<&str>) {
        self.engine.set_modal_dialog(title);
    }

    pub fn record_panel_opened(&self, panel: &str, mode: &str) {
        self.engine.record_panel_opened(panel, mode);
    }

    pub fn record_tool_opened(&self, tool: &str) {
        self.engine.record_tool_opened(tool);
    }

    pub fn toggle_panel(&mut self, panel: DockPanelId, cx: &mut Context<Self>) {
        let (opened, name) = match panel {
            DockPanelId::Hierarchy => {
                self.panels.hierarchy = !self.panels.hierarchy;
                (self.panels.hierarchy, "hierarchy")
            }
            DockPanelId::Vcs => {
                self.panels.vcs = !self.panels.vcs;
                (self.panels.vcs, "vcs")
            }
            DockPanelId::Inspector => {
                self.panels.inspector = !self.panels.inspector;
                (self.panels.inspector, "inspector")
            }
            DockPanelId::Activity => {
                self.panels.activity = !self.panels.activity;
                (self.panels.activity, "activity")
            }
            DockPanelId::Project => {
                self.panels.project = !self.panels.project;
                (self.panels.project, "project")
            }
            DockPanelId::Console => {
                self.panels.console = !self.panels.console;
                (self.panels.console, "console")
            }
        };
        if opened {
            self.engine.record_panel_opened(name, "docked");
        }
        self.layout_rev = self.layout_rev.wrapping_add(1);
        self.chrome_rev = self.chrome_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn unread_agent_edits(&self) -> u64 {
        self.agent_edit_count
            .saturating_sub(self.activity_seen_edit_count)
    }

    pub fn mark_activity_seen(&mut self, cx: &mut Context<Self>) {
        if self.activity_seen_edit_count != self.agent_edit_count {
            self.activity_seen_edit_count = self.agent_edit_count;
            self.chrome_rev = self.chrome_rev.wrapping_add(1);
            cx.notify();
        }
    }

    pub fn clear_activity(&mut self, cx: &mut Context<Self>) {
        self.engine.clear_activity();
        self.activity = self.engine.activity_state();
        self.last_activity_rev = self.activity.revision;
        self.activity_rev = self.activity.revision;
        self.activity_seen_edit_count = self.agent_edit_count;
        self.chrome_rev = self.chrome_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn revert_agent_session(
        &mut self,
        client: Option<&str>,
        cx: &mut Context<Self>,
    ) -> RevertSessionResult {
        let res = self.engine.revert_agent_session(client);
        self.force_refresh(cx);
        res
    }

    pub fn refresh_checkpoints(&mut self, cx: &mut Context<Self>) {
        self.checkpoints = self.engine.list_checkpoints();
        self.activity_rev = self.activity_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn create_checkpoint(&mut self, label: &str, cx: &mut Context<Self>) -> CheckpointOpResult {
        let res = self.engine.create_checkpoint(label);
        if res.ok {
            self.checkpoints = self.engine.list_checkpoints();
        }
        self.activity = self.engine.activity_state();
        self.last_activity_rev = self.activity.revision;
        self.activity_rev = self.activity_rev.wrapping_add(1);
        cx.notify();
        res
    }

    pub fn restore_checkpoint(
        &mut self,
        ref_name: &str,
        cx: &mut Context<Self>,
    ) -> CheckpointOpResult {
        let res = self.engine.restore_checkpoint(ref_name);
        if res.ok {
            self.checkpoints = self.engine.list_checkpoints();
            self.force_refresh(cx);
        } else {
            self.activity_rev = self.activity_rev.wrapping_add(1);
            cx.notify();
        }
        res
    }

    pub fn resolve_client_approval(&mut self, client: &str, scope: &str, cx: &mut Context<Self>) {
        self.engine.resolve_client_approval(client, scope);
        self.consent = self.engine.consent_state();
        self.last_consent_rev = self.consent.revision;
        self.consent_rev = self.consent.revision;
        cx.notify();
    }

    pub fn resolve_edit_review(
        &mut self,
        review_id: u64,
        accepted: bool,
        note: &str,
        cx: &mut Context<Self>,
    ) {
        self.engine.resolve_edit_review(review_id, accepted, note);
        self.consent = self.engine.consent_state();
        self.last_consent_rev = self.consent.revision;
        self.consent_rev = self.consent.revision;
        self.force_refresh(cx);
    }

    pub fn remove_client_grant(&mut self, client: &str, cx: &mut Context<Self>) {
        self.engine.remove_client_grant(client);
        self.consent = self.engine.consent_state();
        self.last_consent_rev = self.consent.revision;
        self.consent_rev = self.consent.revision;
        cx.notify();
    }

    pub fn set_review_edits(&mut self, enabled: bool, cx: &mut Context<Self>) {
        self.engine.set_review_edits(enabled);
        self.consent = self.engine.consent_state();
        self.last_consent_rev = self.consent.revision;
        self.consent_rev = self.consent.revision;
        cx.notify();
    }

    pub fn reset_window_layout(&mut self, cx: &mut Context<Self>) {
        self.panels = PanelVisibility::default();
        self.layout_reset_requested = true;
        self.layout_rev = self.layout_rev.wrapping_add(1);
        self.chrome_rev = self.chrome_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn tick(&mut self, cx: &mut Context<Self>) {
        self.engine.step_frame();
        let Some(fast) = self.engine.poll_tick_state() else {
            return;
        };
        self.apply_fast_tick(fast, cx);
    }

    fn apply_fast_tick(&mut self, fast: MeFastTickState, cx: &mut Context<Self>) {
        let has_project = (fast.flags & ME_TICK_FLAG_HAS_PROJECT) != 0;
        let dirty = (fast.flags & ME_TICK_FLAG_DIRTY) != 0;
        let has_unsaved = (fast.flags & ME_TICK_FLAG_HAS_UNSAVED) != 0;
        let can_undo = (fast.flags & ME_TICK_FLAG_CAN_UNDO) != 0;
        let can_redo = (fast.flags & ME_TICK_FLAG_CAN_REDO) != 0;
        let is_playing = (fast.flags & ME_TICK_FLAG_IS_PLAYING) != 0;
        let view_2d = (fast.flags & ME_TICK_FLAG_VIEW_2D) != 0;
        let release_busy = (fast.flags & ME_TICK_FLAG_RELEASE_BUSY) != 0;
        let model_preloading = (fast.flags & ME_TICK_FLAG_MODEL_PRELOADING) != 0;
        let focus_ui = (fast.flags & ME_TICK_FLAG_FOCUS_UI) != 0;
        let focus_input = (fast.flags & ME_TICK_FLAG_FOCUS_INPUT) != 0;
        let focus_anim = (fast.flags & ME_TICK_FLAG_FOCUS_ANIM) != 0;
        let show_metal_hud = (fast.flags & ME_TICK_FLAG_SHOW_METAL_HUD) != 0;
        self.render_active = (fast.flags & ME_TICK_FLAG_RENDER_ACTIVE) != 0;
        self.gpu_busy = (fast.flags & ME_TICK_FLAG_GPU_BUSY) != 0;

        let tool_str = match fast.tool {
            1 => "rotate",
            2 => "scale",
            _ => "move",
        };
        let space_str = if fast.handle_space != 0 {
            "global"
        } else {
            "local"
        };
        let play_str = match fast.play_state {
            1 => "building",
            2 => "schema",
            3 => "running",
            _ => "idle",
        };

        let mut any_changed = false;
        let mut chrome_changed = false;

        // Only pay for full JSON state snapshot when project/map/selection
        // metadata changes (not on every 120Hz camera/render tick).
        let need_full_snapshot = has_project != self.state.has_project
            || fast.map_revision != self.state.map_revision
            || fast.selection_revision != self.state.selection_revision
            || view_2d != self.state.view_2d
            || model_preloading != self.state.model_preloading;

        if focus_ui {
            self.pending_open_ui_builder = true;
            chrome_changed = true;
            any_changed = true;
        }
        if focus_input {
            self.pending_open_input_actions = true;
            chrome_changed = true;
            any_changed = true;
        }
        if focus_anim {
            self.pending_open_animator = true;
            chrome_changed = true;
            any_changed = true;
        }

        if fast.scene_frame_id != self.scene_frame_id {
            self.scene_frame_id = fast.scene_frame_id;
            any_changed = true;
        }
        if fast.preview_frame_id != self.preview_frame_id {
            self.preview_frame_id = fast.preview_frame_id;
            any_changed = true;
        }
        if fast.ui_frame_id != self.ui_frame_id {
            self.ui_frame_id = fast.ui_frame_id;
            any_changed = true;
        }
        if fast.asset_preview_rev != self.last_engine_asset_preview_rev {
            self.last_engine_asset_preview_rev = fast.asset_preview_rev;
            if has_project && !self.state.selected_asset.is_empty() {
                self.asset_inspector = self.engine.asset_inspector();
            }
            self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
            any_changed = true;
        }

        if need_full_snapshot {
            self.refresh_cached_models();
            chrome_changed = true;
            any_changed = true;
        } else {
            // Fast POD update of scalar fields without allocating JSON.
            if self.state.dirty != dirty
                || self.state.has_unsaved_changes != has_unsaved
                || self.state.can_undo != can_undo
                || self.state.can_redo != can_redo
                || self.state.is_playing != is_playing
                || self.state.play_state != play_str
                || self.state.release_busy != release_busy
                || self.state.show_metal_hud != show_metal_hud
            {
                chrome_changed = true;
                any_changed = true;
            }
            if (self.state.fps as i32) != (fast.fps as i32) {
                self.fps_rev = self.fps_rev.wrapping_add(1);
                any_changed = true;
            }
            if self.state.view_revision != fast.view_revision
                || self.state.tool != tool_str
                || self.state.handle_space != space_str
                || self.state.selected_uid != fast.selected_uid
            {
                any_changed = true;
            }

            self.state.dirty = dirty;
            self.state.has_unsaved_changes = has_unsaved;
            self.state.can_undo = can_undo;
            self.state.can_redo = can_redo;
            self.state.is_playing = is_playing;
            if self.state.play_state != play_str {
                self.state.play_state = play_str.to_string();
            }
            if self.state.tool != tool_str {
                self.state.tool = tool_str.to_string();
            }
            if self.state.handle_space != space_str {
                self.state.handle_space = space_str.to_string();
            }
            self.state.release_busy = release_busy;
            self.state.show_metal_hud = show_metal_hud;
            self.state.view_revision = fast.view_revision;
            self.state.hierarchy_revision = fast.hierarchy_revision;
            self.state.console_version = fast.console_version as usize;
            self.state.selected_uid = fast.selected_uid;
            self.state.ui_builder_rev = fast.ui_builder_rev;
            self.state.input_actions_rev = fast.input_actions_rev;
            self.state.animator_rev = fast.animator_rev;
            self.state.vcs_rev = fast.vcs_rev;
            self.state.fps = fast.fps;

            if has_project {
                if self.state.hierarchy_revision != self.last_hierarchy_rev {
                    self.hierarchy = self.engine.hierarchy();
                    self.last_hierarchy_rev = self.state.hierarchy_revision;
                    any_changed = true;
                }
                if self.state.console_version != self.last_console_ver {
                    self.console = self.engine.console_lines();
                    self.last_console_ver = self.state.console_version;
                    any_changed = true;
                }
                if self.state.ui_builder_rev != self.last_ui_rev {
                    self.ui_builder = self.engine.ui_state();
                    self.last_ui_rev = self.state.ui_builder_rev;
                    any_changed = true;
                }
                if self.state.input_actions_rev != self.last_input_rev {
                    self.input_actions = self.engine.input_state();
                    self.last_input_rev = self.state.input_actions_rev;
                    any_changed = true;
                }
                if self.state.animator_rev != self.last_anim_rev {
                    self.animator = self.engine.anim_state();
                    self.last_anim_rev = self.state.animator_rev;
                    any_changed = true;
                }
                if self.state.vcs_rev != self.last_vcs_rev {
                    self.vcs = self.engine.vcs_state();
                    self.last_vcs_rev = self.state.vcs_rev;
                    any_changed = true;
                }
            }
        }

        if fast.activity_rev != self.last_activity_rev {
            self.activity = self.engine.activity_state();
            self.last_activity_rev = fast.activity_rev;
            self.activity_rev = fast.activity_rev;
            any_changed = true;
        }
        if fast.agent_edit_count != self.agent_edit_count {
            self.agent_edit_count = fast.agent_edit_count;
            chrome_changed = true;
            any_changed = true;
        }
        if fast.consent_rev != self.last_consent_rev {
            self.consent = self.engine.consent_state();
            self.last_consent_rev = fast.consent_rev;
            self.consent_rev = fast.consent_rev;
            any_changed = true;
        }

        // Poll current project folder every ~2s while the viewport is idle (never
        // run synchronous directory scans on the UI thread mid-camera navigation).
        let now = Instant::now();
        if has_project
            && !self.render_active
            && now.duration_since(self.last_dir_poll) >= Duration::from_secs(2)
        {
            self.last_dir_poll = now;
            let next_entries = self.engine.list_project_dir(&self.project_dir);
            if next_entries != self.project_entries {
                self.project_entries = next_entries;
                self.project_entries_rev = self.project_entries_rev.wrapping_add(1);
                any_changed = true;
            }
        }

        // Refresh profiler window at ~10Hz only while it is open and rendering.
        if self.profiler_window.is_some()
            && self.render_active
            && now.duration_since(self.last_profiler_notify) >= Duration::from_millis(100)
        {
            self.last_profiler_notify = now;
            self.profiler_rev = self.profiler_rev.wrapping_add(1);
            any_changed = true;
        }

        if chrome_changed {
            self.chrome_rev = self.chrome_rev.wrapping_add(1);
        }
        if any_changed {
            cx.notify();
        }
    }

    pub fn refresh_cached_models(&mut self) {
        self.state = self.engine.state_snapshot();
        if self.state.focus_ui_builder {
            self.pending_open_ui_builder = true;
        }
        if self.state.focus_input_actions {
            self.pending_open_input_actions = true;
        }
        if self.state.focus_animator {
            self.pending_open_animator = true;
        }
        if !self.state.has_project {
            self.hierarchy.clear();
            self.inspector = None;
            self.asset_inspector = None;
            self.available_components.clear();
            self.project_entries.clear();
            self.ui_builder = UiBuilderState::default();
            self.input_actions = InputActionsState::default();
            self.animator = AnimatorState::default();
            self.vcs = VcsState::default();
            return;
        }
        if self.state.hierarchy_revision != self.last_hierarchy_rev || self.hierarchy.is_empty() {
            self.hierarchy = self.engine.hierarchy();
            self.last_hierarchy_rev = self.state.hierarchy_revision;
        }
        let insp_key = (self.state.map_revision, self.state.selection_revision);
        if insp_key != self.last_inspector_key {
            self.inspector = self.engine.inspector();
            self.asset_inspector = if !self.state.selected_asset.is_empty() {
                self.engine.asset_inspector()
            } else {
                None
            };
            self.available_components = self.engine.available_components();
            self.last_inspector_key = insp_key;
        }
        if self.state.console_version != self.last_console_ver {
            self.console = self.engine.console_lines();
            self.last_console_ver = self.state.console_version;
        }
        if self.state.ui_builder_rev != self.last_ui_rev {
            self.ui_builder = self.engine.ui_state();
            self.last_ui_rev = self.state.ui_builder_rev;
        }
        if self.state.input_actions_rev != self.last_input_rev {
            self.input_actions = self.engine.input_state();
            self.last_input_rev = self.state.input_actions_rev;
        }
        if self.state.animator_rev != self.last_anim_rev {
            self.animator = self.engine.anim_state();
            self.last_anim_rev = self.state.animator_rev;
        }
        if self.state.vcs_rev != self.last_vcs_rev {
            self.vcs = self.engine.vcs_state();
            self.last_vcs_rev = self.state.vcs_rev;
        }
        let next_activity = self.engine.activity_state();
        if next_activity.revision != self.last_activity_rev || self.activity.entries.len() != next_activity.entries.len() {
            self.last_activity_rev = next_activity.revision;
            self.activity_rev = next_activity.revision;
            self.agent_edit_count = next_activity.agent_edit_count;
            self.activity = next_activity;
        }
    }

    pub fn force_refresh(&mut self, cx: &mut Context<Self>) {
        self.last_hierarchy_rev = u64::MAX;
        self.last_inspector_key = (u64::MAX, u64::MAX);
        self.last_console_ver = usize::MAX;
        self.last_ui_rev = u64::MAX;
        self.last_input_rev = u64::MAX;
        self.last_anim_rev = u64::MAX;
        self.last_vcs_rev = u64::MAX;
        self.last_activity_rev = u64::MAX;
        self.last_consent_rev = u64::MAX;
        self.consent = self.engine.consent_state();
        self.consent_rev = self.consent.revision;
        self.last_consent_rev = self.consent.revision;
        self.refresh_cached_models();
        if self.state.has_project {
            let next_entries = self.engine.list_project_dir(&self.project_dir);
            if next_entries != self.project_entries {
                self.project_entries = next_entries;
                self.project_entries_rev = self.project_entries_rev.wrapping_add(1);
            }
        }
        self.chrome_rev = self.chrome_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn refresh_ui_builder(&mut self, cx: &mut Context<Self>) {
        self.ui_builder = self.engine.ui_state();
        if let Some(fast) = self.engine.poll_tick_state() {
            self.state.ui_builder_rev = fast.ui_builder_rev;
        }
        self.last_ui_rev = self.state.ui_builder_rev;
        self.render_active = true;
        cx.notify();
    }

    pub fn ui_canvas_mouse_drag_local(
        &mut self,
        lx: f32,
        ly: f32,
        dx: f32,
        dy: f32,
        is_pan: bool,
    ) {
        self.engine.ui_canvas_mouse_drag(lx, ly, dx, dy);
        if !is_pan {
            self.render_active = true;
            if let Some(fast) = self.engine.poll_tick_state() {
                self.state.ui_builder_rev = fast.ui_builder_rev;
                self.last_ui_rev = fast.ui_builder_rev;
            }
        }
    }

    pub fn refresh_input_actions(&mut self, cx: &mut Context<Self>) {
        self.input_actions = self.engine.input_state();
        self.last_input_rev = self.state.input_actions_rev;
        cx.notify();
    }

    pub fn refresh_animator(&mut self, cx: &mut Context<Self>) {
        self.animator = self.engine.anim_state();
        if let Some(fast) = self.engine.poll_tick_state() {
            self.state.animator_rev = fast.animator_rev;
        }
        self.last_anim_rev = self.state.animator_rev;
        cx.notify();
    }

    pub fn move_anim_node_local(&mut self, nid: i32, nx: f32, ny: f32) {
        match nid {
            -2 => {
                self.engine.anim_set_entry_pos(nx, ny, true);
                self.animator.entry_pos = [nx, ny];
            }
            -1 => {
                self.engine.anim_set_any_state_pos(nx, ny, true);
                self.animator.any_state_pos = [nx, ny];
            }
            _ => {
                self.engine.anim_set_state_pos(nid, nx, ny, true);
                if let Some(st) = self.animator.states.get_mut(nid as usize) {
                    st.x = nx;
                    st.y = ny;
                }
            }
        }
        if let Some(fast) = self.engine.poll_tick_state() {
            self.state.animator_rev = fast.animator_rev;
            self.last_anim_rev = fast.animator_rev;
        }
    }

    pub fn refresh_vcs(&mut self, cx: &mut Context<Self>) {
        self.vcs = self.engine.vcs_state();
        self.last_vcs_rev = self.state.vcs_rev;
        cx.notify();
    }

    pub fn open_project(&mut self, path: &str, cx: &mut Context<Self>) -> bool {
        let ok = self.engine.open_project(path);
        if ok {
            self.project_dir.clear();
            self.force_refresh(cx);
        }
        ok
    }

    pub fn create_project(
        &mut self,
        parent_folder: &str,
        name: &str,
        is_3d: bool,
        cx: &mut Context<Self>,
    ) -> Result<String, String> {
        let res = self.engine.create_project(parent_folder, name, is_3d);
        if res.is_ok() {
            self.project_dir.clear();
            self.force_refresh(cx);
        }
        res
    }

    pub fn close_project(&mut self, cx: &mut Context<Self>) {
        self.engine.close_project();
        self.project_dir.clear();
        self.force_refresh(cx);
    }

    pub fn open_project_dir(&mut self, rel_dir: String, cx: &mut Context<Self>) {
        self.project_dir = rel_dir;
        self.project_entries = self.engine.list_project_dir(&self.project_dir);
        self.project_entries_rev = self.project_entries_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn list_project_files(&mut self, asset_type: &str) -> Vec<String> {
        self.engine.list_project_files(asset_type)
    }

    pub fn open_map_res(&mut self, res_path: &str, cx: &mut Context<Self>) -> bool {
        let ok = self.engine.open_map_res(res_path);
        if ok {
            self.force_refresh(cx);
        }
        ok
    }

    pub fn new_map(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.new_map(res_path);
        self.force_refresh(cx);
    }

    pub fn save_map(&mut self, cx: &mut Context<Self>) {
        self.engine.save_map();
        self.force_refresh(cx);
    }

    pub fn save_map_as(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.save_map_as(res_path);
        self.force_refresh(cx);
    }

    pub fn set_main_map(&mut self, cx: &mut Context<Self>) {
        self.engine.set_main_map();
        self.force_refresh(cx);
    }

    pub fn undo(&mut self, cx: &mut Context<Self>) {
        self.engine.undo();
        self.force_refresh(cx);
    }

    pub fn redo(&mut self, cx: &mut Context<Self>) {
        self.engine.redo();
        self.force_refresh(cx);
    }

    pub fn toggle_play(&mut self, cx: &mut Context<Self>) {
        self.engine.toggle_play();
        self.force_refresh(cx);
    }

    pub fn build_scripts(&mut self, cx: &mut Context<Self>) {
        self.engine.build_scripts();
        self.force_refresh(cx);
    }

    pub fn build_game(&mut self, output_dir: &str, cx: &mut Context<Self>) {
        self.engine.build_game(output_dir);
        self.force_refresh(cx);
    }

    pub fn open_project_in_ide(&mut self, cx: &mut Context<Self>) {
        self.engine.open_project_in_ide();
        self.force_refresh(cx);
    }

    pub fn open_in_external_editor(&mut self, path: &str) {
        self.engine.open_in_external_editor(path);
    }

    pub fn import_model(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.import_model(res_path);
        self.force_refresh(cx);
    }

    pub fn open_in_ui_builder(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.open_in_ui_builder(res_path);
        self.pending_open_ui_builder = true;
        self.force_refresh(cx);
    }

    pub fn open_in_input_actions(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.open_in_input_actions(res_path);
        self.pending_open_input_actions = true;
        self.force_refresh(cx);
    }

    pub fn request_toggle_palette(&mut self, cx: &mut Context<Self>) {
        self.pending_toggle_palette = true;
        self.chrome_rev = self.chrome_rev.wrapping_add(1);
        cx.notify();
    }

    pub fn open_in_animator(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.open_in_animator(res_path);
        self.pending_open_animator = true;
        self.force_refresh(cx);
    }

    pub fn select_asset(&mut self, res_path: &str, cx: &mut Context<Self>) {
        self.engine.select_asset(res_path);
        self.force_refresh(cx);
    }

    pub fn set_asset_prop(
        &mut self,
        prop_name: &str,
        kind: &str,
        value_json: &str,
        cx: &mut Context<Self>,
    ) {
        self.engine.set_asset_prop(prop_name, kind, value_json);
        self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
        self.force_refresh(cx);
    }

    pub fn asset_preview_bgra(
        &mut self,
        res_path: &str,
        max_w: i32,
        max_h: i32,
        yaw_deg: f32,
        pitch_deg: f32,
        zoom: f32,
    ) -> Option<AssetPreviewImage> {
        self.engine
            .asset_preview_bgra(res_path, max_w, max_h, yaw_deg, pitch_deg, zoom)
    }

    pub fn create_folder(&mut self, rel_dir: &str, name: &str, cx: &mut Context<Self>) {
        self.engine.create_folder(rel_dir, name);
        self.force_refresh(cx);
    }

    pub fn create_asset(&mut self, rel_dir: &str, asset_type: &str, cx: &mut Context<Self>) {
        self.engine.create_asset(rel_dir, asset_type);
        self.force_refresh(cx);
    }

    pub fn create_ui_file(&mut self, rel_dir: &str, kind: &str, cx: &mut Context<Self>) {
        self.engine.create_ui_file(rel_dir, kind);
        self.force_refresh(cx);
    }

    pub fn create_input_actions_file(&mut self, rel_dir: &str, cx: &mut Context<Self>) {
        self.engine.create_input_actions_file(rel_dir);
        self.force_refresh(cx);
    }

    pub fn create_animator_file(&mut self, rel_dir: &str, cx: &mut Context<Self>) {
        self.engine.create_animator_file(rel_dir);
        self.force_refresh(cx);
    }

    pub fn create_script(&mut self, kind: i32, class_name: &str, cx: &mut Context<Self>) {
        self.engine.create_script(kind, class_name);
        self.force_refresh(cx);
    }

    pub fn delete_project_path(&mut self, rel_path: &str, cx: &mut Context<Self>) {
        self.engine.delete_project_path(rel_path);
        self.force_refresh(cx);
    }

    pub fn frame_selected(&mut self, cx: &mut Context<Self>) {
        self.engine.frame_selected();
        cx.notify();
    }

    pub fn frame_map(&mut self, cx: &mut Context<Self>) {
        self.engine.frame_map();
        cx.notify();
    }

    pub fn set_tool(&mut self, tool: i32, cx: &mut Context<Self>) {
        self.engine.set_tool(tool);
        self.refresh_cached_models();
        cx.notify();
    }

    pub fn toggle_handle_space(&mut self, cx: &mut Context<Self>) {
        self.engine.toggle_handle_space();
        self.refresh_cached_models();
        cx.notify();
    }

    pub fn toggle_view_2d(&mut self, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.toggle_view_2d();
        self.sync_fast(cx);
    }

    pub fn select_uid(&mut self, uid: u64, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.select_uid(uid);
        self.sync_fast(cx);
    }

    pub fn create_preset(&mut self, preset_id: i32, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.create_preset(preset_id);
        self.sync_fast(cx);
    }

    pub fn delete_selected(&mut self, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.delete_selected();
        self.sync_fast(cx);
    }

    pub fn duplicate_selected(&mut self, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.duplicate_selected();
        self.sync_fast(cx);
    }

    pub fn set_selected_name(&mut self, name: &str, cx: &mut Context<Self>) {
        self.engine.set_selected_name(name);
        self.sync_fast(cx);
    }

    pub fn set_selected_tag(&mut self, tag: &str, cx: &mut Context<Self>) {
        self.engine.set_selected_tag(tag);
        self.sync_fast(cx);
    }

    pub fn set_selected_layer(&mut self, layer: i32, cx: &mut Context<Self>) {
        self.engine.set_selected_layer(layer);
        self.sync_fast(cx);
    }

    pub fn set_selected_active(&mut self, active: bool, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.set_selected_active(active);
        self.sync_fast(cx);
    }

    pub fn set_selected_transform(
        &mut self,
        pos: [f32; 3],
        rot: [f32; 3],
        scale: [f32; 3],
        coalesced: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine.set_selected_transform(pos, rot, scale, coalesced);
        self.sync_fast(cx);
    }

    pub fn commit_edit(&mut self, cx: &mut Context<Self>) {
        self.engine.commit_edit();
        self.sync_fast(cx);
    }

    pub fn set_component_bool(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine.set_component_bool(comp_index, prop_name, val);
        self.sync_fast(cx);
    }

    pub fn set_component_float(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: f64,
        coalesced: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_float(comp_index, prop_name, val, coalesced);
        self.sync_fast(cx);
    }

    pub fn set_component_int(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: i64,
        coalesced: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_int(comp_index, prop_name, val, coalesced);
        self.sync_fast(cx);
    }

    pub fn set_component_string(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: &str,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine.set_component_string(comp_index, prop_name, val);
        self.sync_fast(cx);
    }

    pub fn set_component_vec2(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        v: [f32; 2],
        coalesced: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_vec2(comp_index, prop_name, v, coalesced);
        self.sync_fast(cx);
    }

    pub fn set_component_vec3(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        v: [f32; 3],
        coalesced: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_vec3(comp_index, prop_name, v, coalesced);
        self.sync_fast(cx);
    }

    pub fn set_component_color(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        rgba: [f32; 4],
        coalesced: bool,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_color(comp_index, prop_name, rgba, coalesced);
        self.sync_fast(cx);
    }

    pub fn set_component_resource(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        res_path: &str,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_resource(comp_index, prop_name, res_path);
        self.sync_fast(cx);
    }

    pub fn set_component_node_path(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        node_path: &str,
        cx: &mut Context<Self>,
    ) {
        self.render_active = true;
        self.engine
            .set_component_node_path(comp_index, prop_name, node_path);
        self.sync_fast(cx);
    }

    pub fn add_component(&mut self, comp_type: &str, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.add_component(comp_type);
        self.sync_fast(cx);
    }

    pub fn remove_component(&mut self, comp_index: usize, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.remove_component(comp_index);
        self.sync_fast(cx);
    }

    pub fn move_component(&mut self, from_index: usize, to_index: usize, cx: &mut Context<Self>) {
        self.engine.move_component(from_index, to_index);
        self.sync_fast(cx);
    }

    pub fn reset_component(&mut self, comp_index: usize, cx: &mut Context<Self>) {
        self.render_active = true;
        self.engine.reset_component(comp_index);
        self.sync_fast(cx);
    }

    pub fn console_clear(&mut self, cx: &mut Context<Self>) {
        self.engine.console_clear();
        self.sync_fast(cx);
    }

    // --- Viewport & Camera Preview passthroughs ---

    pub fn sync_fast(&mut self, cx: &mut Context<Self>) {
        if let Some(fast) = self.engine.poll_tick_state() {
            self.apply_fast_tick(fast, cx);
        }
    }

    pub fn viewport_set_size(&mut self, width: i32, height: i32) {
        self.engine.viewport_set_size(width, height);
    }

    pub fn viewport_copy_bgra(&mut self, last_frame_id: u64) -> Option<FramePixels> {
        self.engine.viewport_copy_bgra(last_frame_id)
    }

    #[cfg(target_os = "macos")]
    pub fn viewport_acquire_macos_surface(
        &mut self,
        last_frame_id: u64,
    ) -> Option<ffi::MacosSurfaceFrame> {
        self.engine.viewport_acquire_macos_surface(last_frame_id)
    }

    #[cfg(target_os = "macos")]
    pub fn preview_acquire_macos_surface(
        &mut self,
        req_w: i32,
        req_h: i32,
        last_frame_id: u64,
    ) -> (Option<ffi::MacosSurfaceFrame>, String) {
        self.engine
            .preview_acquire_macos_surface(req_w, req_h, last_frame_id)
    }

    #[cfg(target_os = "macos")]
    pub fn ui_acquire_macos_surface(
        &mut self,
        last_frame_id: u64,
    ) -> Option<ffi::MacosSurfaceFrame> {
        self.engine.ui_acquire_macos_surface(last_frame_id)
    }

    pub fn preview_copy_bgra(
        &mut self,
        req_w: i32,
        req_h: i32,
        last_frame_id: u64,
    ) -> Option<FramePixels> {
        self.engine.preview_copy_bgra(req_w, req_h, last_frame_id)
    }

    pub fn viewport_mouse_down(&mut self, x: f32, y: f32, button: i32, alt_down: bool) {
        self.render_active = true;
        self.engine.viewport_mouse_down(x, y, button, alt_down);
    }

    pub fn viewport_mouse_drag(&mut self, x: f32, y: f32, ctrl_snap: bool) {
        self.render_active = true;
        self.engine.viewport_mouse_drag(x, y, ctrl_snap);
    }

    pub fn viewport_mouse_up(&mut self) {
        self.render_active = true;
        self.engine.viewport_mouse_up();
    }

    pub fn viewport_mouse_hover(
        &mut self,
        x: f32,
        y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) -> bool {
        let prev = self.state.view_revision;
        self.engine
            .viewport_mouse_hover(x, y, hovered, alt_down, right_down);
        if let Some(fast) = self.engine.poll_tick_state() {
            if fast.view_revision != prev {
                self.state.view_revision = fast.view_revision;
                return true;
            }
        }
        false
    }

    pub fn viewport_wheel(&mut self, wheel_steps: f32, x: f32, y: f32) {
        self.render_active = true;
        self.engine.viewport_wheel(wheel_steps, x, y);
    }

    #[allow(clippy::too_many_arguments)]
    pub fn viewport_navigate(
        &mut self,
        dx: f32,
        dy: f32,
        left_down: bool,
        right_down: bool,
        middle_down: bool,
        wasdqe_mask: i32,
        shift_down: bool,
        dt: f32,
    ) {
        self.render_active = true;
        self.engine.viewport_navigate(
            dx,
            dy,
            left_down,
            right_down,
            middle_down,
            wasdqe_mask,
            shift_down,
            dt,
        );
    }

    pub fn viewport_overlays(
        &mut self,
        mouse_x: f32,
        mouse_y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) -> OverlayBatch {
        self.engine
            .viewport_overlays(mouse_x, mouse_y, hovered, alt_down, right_down)
    }

    // --- Profiler ---

    pub fn remove_recent_project(&mut self, path: &str, cx: &mut Context<Self>) {
        self.engine.remove_recent_project(path);
        self.force_refresh(cx);
    }

    pub fn toggle_metal_hud(&mut self, cx: &mut Context<Self>) {
        let next = !self.state.show_metal_hud;
        self.engine.set_metal_hud(next);
        self.force_refresh(cx);
    }

    pub fn bake_scene_gi(&mut self, cx: &mut Context<Self>) -> Result<String, String> {
        let res = self.engine.bake_scene_gi();
        self.force_refresh(cx);
        res
    }

    pub fn reset_component_prop(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        cx: &mut Context<Self>,
    ) {
        self.engine.reset_component_prop(comp_index, prop_name);
        self.force_refresh(cx);
    }

    pub fn set_component_raw_value(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        raw_text: &str,
        cx: &mut Context<Self>,
    ) {
        self.engine
            .set_component_raw_value(comp_index, prop_name, raw_text);
        self.force_refresh(cx);
    }

    pub fn preview_audio_clip(&mut self, res_path: &str) {
        self.engine.preview_audio_clip(res_path);
    }

    pub fn stop_audio_preview(&mut self) {
        self.engine.stop_audio_preview();
    }

    pub fn console_open_script_location(&mut self, line_text: &str) -> bool {
        self.engine.console_open_script_location(line_text)
    }

    pub fn search_project_files(&mut self, query: &str) -> Vec<ProjectDirEntry> {
        self.engine.search_project_files(query)
    }

    pub fn reveal_in_os(&mut self, rel_path: &str) {
        self.engine.reveal_in_os(rel_path);
    }

    pub fn prof_state(&mut self, selected_frame: u64) -> ProfilerState {
        self.engine.prof_state(selected_frame)
    }
}

pub fn is_window_open(handle: Option<WindowHandle<gpui_component::Root>>, cx: &App) -> bool {
    let Some(h) = handle else {
        return false;
    };
    let target_id = h.window_id();
    cx.windows().iter().any(|w| w.window_id() == target_id)
}

/// Safely closes a GPUI window even when called from inside that window's own
/// click/action handler (where `handle.update` would fail because the window is
/// currently taken onto GPUI's update stack).
pub fn close_window_deferred(handle: WindowHandle<gpui_component::Root>, cx: &mut App) {
    cx.defer(move |cx| {
        let _ = handle.update(cx, |_, window, _| {
            window.remove_window();
        });
    });
}

/// Syncs native macOS `Window` menu checkmarks with currently visible docked
/// panels and open secondary OS windows (OBS-style toggleable list).
pub fn sync_window_menu_checkmarks(store: &Entity<EditorStore>, cx: &App) {
    let s = store.read(cx);
    let mut checked: Vec<&'static str> = Vec::with_capacity(10);
    if s.panels.hierarchy {
        checked.push("Hierarchy");
    }
    if s.panels.vcs {
        checked.push("Version Control");
    }
    if s.panels.inspector {
        checked.push("Inspector");
    }
    if s.panels.activity {
        checked.push("Agent Activity");
    }
    if s.panels.project {
        checked.push("Project Browser");
    }
    if s.panels.console {
        checked.push("Console");
    }
    if is_window_open(s.ui_builder_window, cx) {
        checked.push("UI Builder");
    }
    if is_window_open(s.input_actions_window, cx) {
        checked.push("Input Actions");
    }
    if is_window_open(s.animator_window, cx) {
        checked.push("Animator");
    }
    if is_window_open(s.profiler_window, cx) {
        checked.push("Flamegraph Profiler");
    }
    if is_window_open(s.camera_preview_window, cx) {
        checked.push("Camera Preview");
    }
    crate::platform::sync_window_menu(&checked);
}
