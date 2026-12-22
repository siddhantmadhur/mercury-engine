// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust central editor engine (`EngineCore`), replacing the entire C++
//! `libmercury_editor_ffi` (`MercuryEditorContext`) backend.

use std::collections::{HashMap, VecDeque};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime};

use glam::{Mat4, Vec2, Vec3};
use mercury_build::play_session::{LogLevel as PlayLogLevel, LogSource as PlayLogSource};
use mercury_build::{
    BuildConfigSnapshot, LATEST_PROJECT_LAYOUT_VERSION, PlayLogBuffer, PlaySession,
    PlayStartOptions, PlayState, ProjectFile, ProjectMigrationOptions, ProjectTrust, ReleaseBuild,
    ReleaseBuildOptions, ReleaseTarget, ScriptKind as BuildScriptKind, UpdaterSettings,
    about_snapshot, apply_project_migration, build_config_snapshot, compression_from_name,
    create_animator_controller, create_asset as scaffold_create_asset, create_input_actions,
    create_project as scaffold_create_project, create_script as scaffold_create_script,
    create_uss, create_uxml, default_output, get_editor_version_info,
    launch_editor_update_and_relaunch, launch_update_check, new_map_text, plan_project_migration,
    set_project_trust, updater_state_snapshot,
};
use mercury_cook::{
    CookOptions, TargetProfile, cook_project_dir, ensure_cooked_assets_for_res_paths,
    ensure_cooked_assets_for_res_paths_with_models,
};
use mercury_mtext::{Color, Value};
use mercury_rpc::{ActivityJournal, ConsentBroker, RpcClientScope as RpcConsentScope};
use mercury_runtime_ipc::{
    BakeLightProbesParams, LoadCookedUiParams, RenderAssetPreviewParams, SetCameraParams,
    SupervisorConfig, SurfaceKind, UiPointerKind, UiPreviewKeyParams, UiPreviewPointerParams,
};
use mercury_scene::animator::{AnimatorConditionMode, AnimatorDoc, AnimatorParameterType};
use mercury_scene::input_actions::{InputActionType, InputActionsDoc};
use mercury_scene::inspector::{
    PropertyContext, build_asset_inspector_json, build_available_components_json,
    build_inspector_json, set_asset_property_coerced, set_component_property_coerced,
    set_component_raw_value,
};
use mercury_scene::map::{DataAsset, EditorScene, Map, NodePreset};
use mercury_scene::scene_view::{
    GizmoTool, NodeWorldBounds, OverlayBatch, SceneView, pick_node,
};
use mercury_scene::ui_builder::{
    ElementLayoutRect as UiLayoutRect, UiBuilder, UiBuilderSelection, UiRect, parse_path_csv,
};
use mercury_schema::SchemaRegistry;
use mercury_vcs::{
    CheckpointListSnapshot, CheckpointOpSnapshot, SharedVcsSettings, VcsLogLevel, VcsLogSink,
    VcsLogSource, VcsManager, VcsSettings, VcsStateSnapshot,
};
use serde_json::Value as JsonValue;
use walkdir::WalkDir;

use crate::backend::console::{Console, ConsoleLevel, ConsoleSource};
use crate::backend::runtime_bridge::{
    collect_pick_candidates, collect_scene_gizmo_nodes, compute_world_transforms,
    decode_image_bytes_to_bgra, decode_image_file_to_bgra, find_examples_dirs,
    find_model_cook_binary, find_runtime_host_binary, ipc_bounds_to_node_world_bounds,
    node_to_transform_delta, scene_has_models, scene_world_aabb, selected_gizmo_target,
    ui_overlay_to_overlay_batch, view_state_to_camera_params,
};
use crate::backend::runtime_worker::RuntimeWorker;
use crate::backend::settings::{
    EditorSettings, PreferencesSnapshotContext, RpcClientScope as SettingsRpcScope,
    load_updater_state,
};
use crate::backend::telemetry::{
    CURRENT_PRIVACY_POLICY_VERSION, CrashReportStore, EDITOR_DEFAULT_DSN, PRIVACY_POLICY_URL,
    SentryTelemetryBackend, SpanStatus, TelemetryConfig, TelemetryLogLevel, TelemetryManager,
    TelemetrySpanHandle, default_render_backend, default_surface_path, is_valid_dsn,
};
use crate::ffi::{
    AboutData, ActivityEntry, ActivityState, AnimatorState, AssetInspector, AssetPreviewImage,
    AvailableComponent, BuildConfigData, CheckpointItem, CheckpointListState, CheckpointOpResult,
    ClientGrantItem, ConsentState, ConsoleEntry, CrashReportItem, CrashReportsData,
    EditorStateSnapshot, FramePixels, HierarchyNode, InputActionsState, InspectorNode,
    ME_TICK_FLAG_CAN_REDO, ME_TICK_FLAG_CAN_UNDO, ME_TICK_FLAG_DIRTY, ME_TICK_FLAG_FOCUS_ANIM,
    ME_TICK_FLAG_FOCUS_INPUT, ME_TICK_FLAG_FOCUS_UI, ME_TICK_FLAG_GPU_BUSY,
    ME_TICK_FLAG_HAS_PROJECT, ME_TICK_FLAG_HAS_UNSAVED, ME_TICK_FLAG_IS_PLAYING,
    ME_TICK_FLAG_MODEL_PRELOADING, ME_TICK_FLAG_RELEASE_BUSY, ME_TICK_FLAG_RENDER_ACTIVE,
    ME_TICK_FLAG_SHOW_METAL_HUD, ME_TICK_FLAG_VIEW_2D, MeFastTickState, MigrationMoveItem,
    MigrationPlanData, MigrationRewriteItem, PendingApprovalItem, PendingReviewItem,
    PreferencesData, ProfFrameSummary, ProfSpan, ProfilerState, ProjectDirEntry, ProjectEntry,
    ProjectTrustData, RevertSessionResult, ThirdPartyCreditItem, UiBuilderState, UpdaterStateData,
    VcsState,
};

#[cfg(target_os = "macos")]
use crate::ffi::MacosSurfaceFrame;

/// Internal profiler frame record captured by `EngineCore::step_frame`.
#[derive(Clone, Debug)]
pub struct ProfFrameRecord {
    pub index: u64,
    pub total_ms: f64,
    pub spans: Vec<ProfSpan>,
}

/// Result delivered asynchronously by the background project asset cooker.
struct CookCompletion {
    generation: u64,
    project_root: PathBuf,
    cooked: usize,
    skipped: usize,
    elapsed_ms: f64,
    quiet_when_noop: bool,
    failed: Vec<(String, String)>,
    error: Option<String>,
}

/// Result delivered asynchronously by per-map asset pre-cooking on map switch.
struct MapPrecookCompletion {
    generation: u64,
    project_root: PathBuf,
    map_path: String,
    cooked_count: usize,
}

/// Cache key for asynchronous 3D/material/shader asset preview renders.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
struct AssetPreviewKey {
    res_path: String,
    max_w: u32,
    max_h: u32,
    yaw_bits: u32,
    pitch_bits: u32,
    zoom_bits: u32,
}

/// Active Sentry performance trace & usage metadata for an async Play/Build run.
struct ActivePlayTrace {
    tx: Option<Box<dyn TelemetrySpanHandle>>,
    mode: &'static str,
    native_cpp: bool,
}

/// Active Sentry performance trace & usage metadata for an async ReleaseBuild run.
struct ActiveReleaseTrace {
    tx: Option<Box<dyn TelemetrySpanHandle>>,
    target: String,
    compression: String,
    pack_all_files: bool,
    create_archive: bool,
    native_cpp: bool,
}

/// Pure-Rust editor engine owning all authoritative state and non-blocking
/// runtime worker IPC handle.
pub struct EngineCore {
    pub settings: EditorSettings,
    pub console: Arc<Console>,
    pub telemetry: Arc<TelemetryManager>,
    pub crashes: Arc<CrashReportStore>,
    pub project: Option<ProjectFile>,
    pub scene: EditorScene,
    pub scene_view: SceneView,
    pub base_schema: SchemaRegistry,
    pub schema: SchemaRegistry,
    scripts_schema_stamp: Option<(SystemTime, u64)>,
    pub ui_builder: UiBuilder,
    pub input_actions: InputActionsDoc,
    pub animator: AnimatorDoc,
    pub vcs: Arc<Mutex<VcsManager>>,
    pub vcs_settings: SharedVcsSettings,
    pub play_session: PlaySession,
    pub play_log_cursor: u64,
    pub release_build: ReleaseBuild,
    pub runtime: Option<Arc<RuntimeWorker>>,
    pub runtime_host_bin: Option<PathBuf>,

    cook_generation: Arc<AtomicU64>,
    cook_completions: Arc<Mutex<Vec<CookCompletion>>>,
    pub cook_in_progress: bool,
    cook_trace: Option<Box<dyn TelemetrySpanHandle>>,
    map_precook_generation: Arc<AtomicU64>,
    map_precook_completions: Arc<Mutex<Vec<MapPrecookCompletion>>>,
    map_precook_in_progress: bool,
    map_precook_trace: Option<Box<dyn TelemetrySpanHandle>>,
    play_trace: Option<ActivePlayTrace>,
    release_trace: Option<ActiveReleaseTrace>,
    animator_inspect_inflight: Option<String>,
    animator_inspect_results: Arc<Mutex<Vec<(String, JsonValue)>>>,
    asset_inspect_inflight: Option<String>,
    asset_inspect_results: Arc<Mutex<Vec<(String, Option<JsonValue>)>>>,
    asset_preview_cache: HashMap<AssetPreviewKey, Option<AssetPreviewImage>>,
    asset_preview_last_by_path: HashMap<String, AssetPreviewImage>,
    asset_preview_inflight: Option<AssetPreviewKey>,
    asset_preview_results: Arc<Mutex<Vec<(AssetPreviewKey, Option<AssetPreviewImage>)>>>,

    pub cached_node_bounds: HashMap<u64, NodeWorldBounds>,
    pub selected_asset_meta: HashMap<String, JsonValue>,
    pub viewport_size: (u32, u32),
    pub preview_size: (u32, u32),
    pub ui_surface_size: (u32, u32),

    pub scene_synced_rev: u64,
    pub scene_synced_path: String,
    pub ui_synced_rev: u64,
    pub camera_dirty: bool,
    pub render_requested: bool,
    pub preview_requested: bool,
    pub ui_render_requested: bool,
    pub scene_frame_id: u64,
    pub preview_frame_id: u64,
    pub ui_frame_id: u64,
    pub asset_preview_rev: u64,

    pub focus_ui_builder: bool,
    pub focus_input_actions: bool,
    pub focus_animator: bool,
    pub model_preloading: bool,
    pub pending_import_path: String,

    pub drag_node_uid: Option<u64>,
    pub drag_active: bool,
    pub last_mouse_viewport: Vec2,

    pub profiler_recording: bool,
    pub profiler_frames: VecDeque<ProfFrameRecord>,
    pub next_prof_frame: u64,
    pub last_step_time: Instant,
    pub last_activity_time: Instant,
    pub was_render_active: bool,
    pub fps: f32,
    pub fps_accum_frames: u32,
    pub fps_window_start: Instant,

    // RPC live state synced by `RpcRuntime`
    pub rpc_running: bool,
    pub rpc_url: String,
    pub rpc_error: String,
    pub rpc_token: String,
    pub rpc_consent: Option<Arc<ConsentBroker>>,
    pub rpc_activity: Option<Arc<ActivityJournal>>,
    pub pending_rpc_restart: bool,
    pub modal_dialog_title: String,
}

impl EngineCore {
    pub fn new(initial_project: Option<&str>, initial_map: Option<&str>) -> Self {
        let mut settings = EditorSettings::default();
        settings.load();

        let console = Arc::new(Console::new());
        let telemetry = Arc::new(TelemetryManager::new(Arc::new(
            SentryTelemetryBackend::new(),
        )));
        let crashes = Arc::new(CrashReportStore::with_default_dir());
        let ver_info = get_editor_version_info();
        crashes.set_app_info("Mercury Editor", &ver_info.version);

        let sentry_db = EditorSettings::config_dir().join("sentry").join("editor");
        let _ = telemetry.init(TelemetryConfig {
            dsn: EDITOR_DEFAULT_DSN.to_owned(),
            release: format!("mercury-editor@{}", ver_info.version),
            environment: String::new(),
            app_name: "mercury_editor".to_owned(),
            component: "editor".to_owned(),
            database_path: sentry_db,
            preferences: settings.effective_telemetry_preferences(),
            ..Default::default()
        });
        CrashReportStore::install_panic_hook(Arc::clone(&crashes), Some(Arc::clone(&telemetry)));
        {
            let log_telemetry = Arc::clone(&telemetry);
            console.set_log_listener(Some(Arc::new(move |line| {
                let level = match line.level {
                    ConsoleLevel::Warning => TelemetryLogLevel::Warn,
                    ConsoleLevel::Error => TelemetryLogLevel::Error,
                    _ => return,
                };
                if let Some(ref cat) = line.category {
                    let _ = log_telemetry.capture_log(
                        level,
                        line.source.as_str(),
                        &line.text,
                        &[("category", cat.as_str())],
                    );
                } else {
                    let _ = log_telemetry.capture_log(level, line.source.as_str(), &line.text, &[]);
                }
            })));
        }

        let initial_view = if initial_project.is_some() {
            "editor"
        } else {
            "launcher"
        };
        let startup_tx = telemetry.start_transaction("editor.startup", "app.startup");
        if let Some(ref tx) = startup_tx {
            tx.set_tag("initial_view", initial_view);
        }
        telemetry.record_usage_count(
            "mercury.editor.session.started",
            1,
            &[("initial_view", initial_view)],
        );

        let runtime_host_bin = find_runtime_host_binary();

        // Load engine schema from `mercury_runtime_host --dump-engine-schema` (cached on disk).
        let base_schema = if let Some(ref bin) = runtime_host_bin {
            match SchemaRegistry::load_from_runtime_host(bin, &ver_info.version) {
                Ok(reg) => reg,
                Err(err) => {
                    console.warn(format!("Engine schema load fallback (empty): {err}"));
                    SchemaRegistry::new()
                }
            }
        } else {
            console.warn(
                "mercury_runtime_host binary not found; viewport rendering disabled until built.",
            );
            SchemaRegistry::new()
        };

        let vcs_settings = SharedVcsSettings::new(vcs_settings_from_editor(&settings));
        let vcs_logs = VcsLogSink::new();
        let vcs = Arc::new(Mutex::new(VcsManager::with_default_backends(
            vcs_logs,
            vcs_settings.clone(),
        )));

        let play_logs = PlayLogBuffer::with_capacity(4096);
        let play_session = PlaySession::new(play_logs);

        let mut core = Self {
            settings,
            console,
            telemetry,
            crashes,
            project: None,
            scene: EditorScene::new(),
            scene_view: SceneView::new_3d(Vec2::new(1280.0, 720.0)),
            schema: base_schema.clone(),
            base_schema,
            scripts_schema_stamp: None,
            ui_builder: UiBuilder::new(),
            input_actions: InputActionsDoc::new(),
            animator: AnimatorDoc::new(),
            vcs,
            vcs_settings,
            play_session,
            play_log_cursor: 1,
            release_build: ReleaseBuild::new(),
            runtime: None,
            runtime_host_bin,
            cook_generation: Arc::new(AtomicU64::new(0)),
            cook_completions: Arc::new(Mutex::new(Vec::new())),
            cook_in_progress: false,
            cook_trace: None,
            map_precook_generation: Arc::new(AtomicU64::new(0)),
            map_precook_completions: Arc::new(Mutex::new(Vec::new())),
            map_precook_in_progress: false,
            map_precook_trace: None,
            play_trace: None,
            release_trace: None,
            animator_inspect_inflight: None,
            animator_inspect_results: Arc::new(Mutex::new(Vec::new())),
            asset_inspect_inflight: None,
            asset_inspect_results: Arc::new(Mutex::new(Vec::new())),
            asset_preview_cache: HashMap::new(),
            asset_preview_last_by_path: HashMap::new(),
            asset_preview_inflight: None,
            asset_preview_results: Arc::new(Mutex::new(Vec::new())),
            cached_node_bounds: HashMap::new(),
            selected_asset_meta: HashMap::new(),
            viewport_size: (1280, 720),
            preview_size: (560, 360),
            ui_surface_size: (1280, 720),
            scene_synced_rev: 0,
            scene_synced_path: String::new(),
            ui_synced_rev: 0,
            camera_dirty: true,
            render_requested: true,
            preview_requested: false,
            ui_render_requested: false,
            scene_frame_id: 0,
            preview_frame_id: 0,
            ui_frame_id: 0,
            asset_preview_rev: 1,
            focus_ui_builder: false,
            focus_input_actions: false,
            focus_animator: false,
            model_preloading: false,
            pending_import_path: String::new(),
            drag_node_uid: None,
            drag_active: false,
            last_mouse_viewport: Vec2::ZERO,
            profiler_recording: false,
            profiler_frames: VecDeque::with_capacity(240),
            next_prof_frame: 1,
            last_step_time: Instant::now(),
            last_activity_time: Instant::now(),
            was_render_active: false,
            fps: 0.0,
            fps_accum_frames: 0,
            fps_window_start: Instant::now(),
            rpc_running: false,
            rpc_url: String::new(),
            rpc_error: String::new(),
            rpc_token: String::new(),
            rpc_consent: None,
            rpc_activity: None,
            pending_rpc_restart: false,
            modal_dialog_title: String::new(),
        };

        core.try_spawn_runtime();

        if let Some(proj_path) = initial_project
            && core.open_project(proj_path)
            && let Some(map_res) = initial_map
        {
            let _ = core.open_map_res(map_res);
        }

        if let Some(tx) = startup_tx {
            tx.set_status(SpanStatus::Ok);
            tx.finish();
        }

        core
    }

    /// Spawns the dedicated background `mercury_runtime_host` IPC worker thread
    /// without blocking the UI thread.
    pub fn try_spawn_runtime(&mut self) {
        if self.runtime.is_some() {
            return;
        }
        let Some(bin) = self.runtime_host_bin.clone() else {
            return;
        };
        let tx = self
            .telemetry
            .start_transaction("editor.runtime_host.start", "runtime_host.start");
        let mut cfg = SupervisorConfig::new(bin).with_skip_frame_checksum(true);
        if self.settings.show_metal_hud {
            cfg = cfg.with_env("MTL_HUD_ENABLED", "1");
        }
        cfg = cfg.with_env(
            "MERCURY_RUNTIME_HOST_CRASH_REPORTS",
            if self.telemetry.crash_reports_enabled() {
                "1"
            } else {
                "0"
            },
        );
        if let Some(user_id) = self.telemetry.installation_user_id() {
            cfg = cfg.with_env("MERCURY_RUNTIME_HOST_USER_ID", user_id);
        }
        let worker = RuntimeWorker::spawn_with_telemetry(
            cfg,
            self.viewport_size,
            Some(Arc::clone(&self.telemetry)),
        );
        let render_backend = worker.render_backend();
        let surface_path = worker.surface_path();
        let render_pipeline = self
            .project
            .as_ref()
            .map(|p| p.render_pipeline())
            .unwrap_or_else(|| "deferred".to_owned());
        self.telemetry.set_tag("render_backend", render_backend);
        self.telemetry.set_tag("surface_path", surface_path);
        self.telemetry.set_tag("render_pipeline", &render_pipeline);
        self.runtime = Some(worker);
        if let Some(tx) = tx {
            tx.set_tag("render_backend", render_backend);
            tx.set_tag("surface_path", surface_path);
            tx.set_tag("render_pipeline", &render_pipeline);
            tx.set_tag("outcome", "ok");
            tx.set_status(SpanStatus::Ok);
            tx.finish();
        }
    }

    pub fn shutdown(&mut self) {
        self.play_session.stop();
        self.release_build.cancel();
        self.cook_generation.fetch_add(1, Ordering::AcqRel);
        if let Some(rt) = self.runtime.take() {
            rt.shutdown();
        }
        let _ = self.settings.save();
        self.telemetry.shutdown();
    }

    // --------------------------------------------------------- Helper getters --

    pub fn project_root(&self) -> Option<&Path> {
        self.project.as_ref().map(|p| p.root())
    }

    pub fn has_project(&self) -> bool {
        self.project.is_some()
    }

    pub fn build_trust(&self) -> ProjectTrust {
        let mut trust = ProjectTrust::new();
        let _ = trust.load();
        trust.pack_size_mb = self.settings.pack_size_mb;
        trust.pack_compression = self.settings.pack_compression.clone();
        trust.pack_all_files = self.settings.pack_all_files;
        trust.show_metal_hud = self.settings.show_metal_hud;
        trust.telemetry_crash_reports = self.telemetry.crash_reports_enabled();
        for p in &self.settings.trusted_projects {
            trust.set_project_trusted(Path::new(p), true);
        }
        for p in &self.settings.distrusted_projects {
            trust.set_project_trusted(Path::new(p), false);
        }
        trust
    }

    pub fn sync_vcs_settings(&self) {
        let next = vcs_settings_from_editor(&self.settings);
        self.vcs_settings.update(|cur| *cur = next);
    }

    fn current_scripts_schema_stamp(root: &Path) -> Option<(SystemTime, u64)> {
        let cache = root.join(".mercury");
        let cache_meta = fs::symlink_metadata(&cache).ok()?;
        if cache_meta.file_type().is_symlink() || !cache_meta.is_dir() {
            return None;
        }
        let schema_path = cache.join("scripts.mschema");
        let meta = fs::symlink_metadata(&schema_path).ok()?;
        if meta.file_type().is_symlink() || !meta.is_file() {
            return None;
        }
        let modified = meta.modified().ok()?;
        Some((modified, meta.len()))
    }

    pub fn reload_project_schema(&mut self) {
        self.schema = self.base_schema.clone();
        self.scripts_schema_stamp = None;
        if let Some(root) = self.project_root().map(Path::to_path_buf) {
            self.scripts_schema_stamp = Self::current_scripts_schema_stamp(&root);
            match self.schema.merge_project_schema(&root) {
                Ok(true) => {
                    self.scene.bump_schema_revision();
                }
                Ok(false) => {}
                Err(err) => {
                    self.console
                        .warn(format!("Failed to parse .mercury/scripts.mschema: {err}"));
                }
            }
        }
    }

    pub fn refresh_project_schema_if_stale(&mut self) {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return;
        };
        let stamp = Self::current_scripts_schema_stamp(&root);
        if stamp != self.scripts_schema_stamp {
            self.reload_project_schema();
        }
    }

    pub fn resolve_res(&self, res_or_rel: &str) -> Option<PathBuf> {
        self.project.as_ref()?.resolve(res_or_rel)
    }

    fn drain_subsystem_logs(&mut self) {
        // Drain VCS logs into editor console.
        if let Ok(vcs) = self.vcs.lock() {
            for entry in vcs.drain_logs() {
                let src = match entry.source {
                    VcsLogSource::Git => ConsoleSource::Git,
                    VcsLogSource::Lore => ConsoleSource::Lore,
                    VcsLogSource::General => ConsoleSource::Editor,
                };
                let lvl = match entry.level {
                    VcsLogLevel::Error => ConsoleLevel::Error,
                    VcsLogLevel::Warning => ConsoleLevel::Warning,
                    VcsLogLevel::Info | VcsLogLevel::ProcessOutput => ConsoleLevel::Info,
                };
                self.console.add(lvl, src, entry.message);
            }
        }

        // Drain PlaySession logs into editor console.
        let play_page = self.play_session.console().read_play_logs(
            Some(self.play_log_cursor),
            None,
            256,
        );
        if !play_page.entries.is_empty() {
            for e in play_page.entries {
                let lvl = match e.level {
                    PlayLogLevel::Error => ConsoleLevel::Error,
                    PlayLogLevel::Warning => ConsoleLevel::Warning,
                    PlayLogLevel::Info => ConsoleLevel::Info,
                };
                let src = match e.source {
                    PlayLogSource::Build => ConsoleSource::Build,
                    PlayLogSource::Game => ConsoleSource::Game,
                    PlayLogSource::Editor => ConsoleSource::Editor,
                };
                self.console.add(lvl, src, e.text);
            }
            self.play_log_cursor = play_page.next_cursor;
        }

        // Drain ReleaseBuild logs into editor console.
        for line in self.release_build.take_logs() {
            self.console.add_process_output(ConsoleSource::Build, line);
        }
    }

    /// Ensures `<root>/.mercury/cooked/desktop/<file>.mproj.mbin` exists before
    /// sending `SetProjectRoot` to `mercury_runtime_host`. Runs in <1ms.
    fn ensure_cooked_mproj(mproj_path: &Path, project_root: &Path) -> Result<(), String> {
        let rel = mproj_path
            .strip_prefix(project_root)
            .ok()
            .or_else(|| mproj_path.file_name().map(Path::new))
            .ok_or_else(|| format!("invalid .mproj path: {}", mproj_path.display()))?
            .to_string_lossy()
            .replace('\\', "/");
        let cache_dir = project_root
            .join(".mercury")
            .join("cooked")
            .join(TargetProfile::Desktop.as_str());
        let cooked_path = cache_dir.join(format!("{rel}.mbin"));

        let needs_cook = match (fs::metadata(mproj_path), fs::metadata(&cooked_path)) {
            (Ok(src_m), Ok(dst_m)) => {
                match (src_m.modified(), dst_m.modified()) {
                    (Ok(st), Ok(dt)) => st > dt || dst_m.len() == 0,
                    _ => dst_m.len() == 0,
                }
            }
            _ => true,
        };
        if !needs_cook {
            return Ok(());
        }

        let text = fs::read_to_string(mproj_path)
            .map_err(|e| format!("failed to read {}: {e}", mproj_path.display()))?;
        let bytes = mercury_cook::tier1::cook_project(&text, mproj_path)
            .map_err(|e| format!("failed to cook project file: {e}"))?;
        if let Some(parent) = cooked_path.parent() {
            fs::create_dir_all(parent)
                .map_err(|e| format!("failed to create {}: {e}", parent.display()))?;
        }
        let tmp_path = cooked_path.with_extension(format!("mbin.tmp.{}", std::process::id()));
        fs::write(&tmp_path, &bytes)
            .map_err(|e| format!("failed to write {}: {e}", tmp_path.display()))?;
        fs::rename(&tmp_path, &cooked_path)
            .map_err(|e| format!("failed to commit {}: {e}", cooked_path.display()))?;
        Ok(())
    }

    /// Launches a non-blocking incremental `mercury_cook::cook_project_dir` pass
    /// on a background thread so opening or saving a project automatically populates
    /// `.mercury/cooked/desktop/` (models, textures, materials, maps, UI, audio).
    pub fn start_background_cook(&mut self, quiet_when_noop: bool) {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return;
        };
        let cook_gen = self.cook_generation.fetch_add(1, Ordering::AcqRel) + 1;
        let completions = Arc::clone(&self.cook_completions);
        let model_cook_bin = find_model_cook_binary();
        self.cook_in_progress = true;
        self.model_preloading = true;
        self.last_activity_time = Instant::now();
        if let Some(prev) = self.cook_trace.take() {
            prev.discard();
        }
        let tx = self
            .telemetry
            .start_transaction("editor.asset.cook.project", "asset.cook");
        if let Some(ref t) = tx {
            t.set_tag("scope", "project");
        }
        self.cook_trace = tx;
        if !quiet_when_noop {
            self.console
                .info("Cooking project assets incrementally (.mercury/cooked/desktop)...");
        }

        let _ = thread::Builder::new()
            .name("mercury-asset-cook".into())
            .spawn(move || {
                let mut opts = CookOptions::new(root.clone(), TargetProfile::Desktop);
                opts.model_cook_bin = model_cook_bin;
                opts.quiet = true;
                opts.continue_on_error = true;
                let event = match cook_project_dir(&opts) {
                    Ok(report) => CookCompletion {
                        generation: cook_gen,
                        project_root: root,
                        cooked: report.cooked,
                        skipped: report.skipped,
                        elapsed_ms: report.elapsed_ms,
                        quiet_when_noop,
                        failed: report.failed_assets,
                        error: None,
                    },
                    Err(err) => CookCompletion {
                        generation: cook_gen,
                        project_root: root,
                        cooked: 0,
                        skipped: 0,
                        elapsed_ms: 0.0,
                        quiet_when_noop,
                        failed: Vec::new(),
                        error: Some(err.to_string()),
                    },
                };
                if let Ok(mut queue) = completions.lock() {
                    queue.push(event);
                }
            });
    }

    /// Pushes the latest camera pose to the background runtime worker immediately
    /// (coalesced in the mailbox; zero blocking).
    fn push_main_camera_now(&mut self, request_render: bool) {
        self.last_activity_time = Instant::now();
        if let Some(ref rt) = self.runtime {
            let cam_params = view_state_to_camera_params(
                &self.scene_view.camera.view,
                SurfaceKind::MainViewport,
            );
            rt.set_main_camera(cam_params, request_render);
            self.camera_dirty = false;
            if request_render {
                self.render_requested = false;
            }
        } else {
            self.camera_dirty = true;
            if request_render {
                self.render_requested = true;
            }
        }
    }

    /// Enqueues the authoritative `EditorScene` to `mercury_runtime_host` if
    /// `map_revision` changed. Strictly non-blocking (pushes to worker mailbox).
    pub fn sync_scene_to_runtime(&mut self) {
        let Some(ref rt) = self.runtime else {
            return;
        };
        let rev = self.scene.map_revision();
        let path = self.scene.map_path().to_string();
        if rev == self.scene_synced_rev && path == self.scene_synced_path {
            return;
        }
        let root = self.project.as_ref().map(|p| p.root());
        let fbs = self.scene.cook_to_fbs(root);
        let map_path_opt = if path.is_empty() {
            None
        } else {
            Some(path.clone())
        };
        let uids: Vec<u64> = self
            .scene
            .to_hierarchy()
            .into_iter()
            .map(|n| n.uid)
            .collect();
        let has_models = scene_has_models(&self.scene);
        rt.load_cooked_map(fbs, map_path_opt, uids, has_models);
        let sel = self.scene.selected_uid();
        rt.set_selected_uid(if sel != 0 { Some(sel) } else { None });
        self.scene_synced_rev = rev;
        self.scene_synced_path = path;
        self.render_requested = true;
        self.preview_requested = true;
        self.last_activity_time = Instant::now();
    }

    pub fn ui_state_rev(&self) -> u64 {
        self.ui_builder
            .doc_revision()
            .wrapping_add(self.ui_builder.selection_revision().wrapping_mul(31))
            .wrapping_add(self.ui_builder.preview_revision().wrapping_mul(997))
    }

    /// Enqueues `UiBuilder` in-memory cooked FlatBuffers to `mercury_runtime_host`
    /// without blocking the UI thread.
    pub fn sync_ui_to_runtime(&mut self) {
        if !self.ui_builder.is_open() {
            return;
        }
        let rev = self.ui_state_rev();
        if rev == self.ui_synced_rev {
            return;
        }
        let Some(bundle) = self.ui_builder.cook_in_memory() else {
            return;
        };
        let cw = self.ui_builder.canvas_size()[0].max(1) as u32;
        let ch = self.ui_builder.canvas_size()[1].max(1) as u32;
        let bg = self.ui_builder.background();
        let theme = self.ui_builder.theme().to_string();

        if let Some(ref rt) = self.runtime {
            if self.ui_surface_size != (cw, ch) {
                rt.resize_surface(SurfaceKind::UiBuilder, cw, ch, 1.0);
                self.ui_surface_size = (cw, ch);
            }
            let params = LoadCookedUiParams {
                uxml_fb: bundle.uxml_bytes,
                uss_fbs: bundle.sheets.into_iter().map(|(_, b)| b).collect(),
                canvas_w: Some(cw),
                canvas_h: Some(ch),
                theme: if theme.is_empty() { None } else { Some(theme) },
                background: Some(bg),
            };
            rt.load_cooked_ui(params);
            self.ui_builder.update_layout_from_styles();
            self.ui_synced_rev = rev;
            self.last_activity_time = Instant::now();
        } else {
            self.ui_builder.update_layout_from_styles();
            self.ui_synced_rev = rev;
        }
    }

    fn ingest_bounds_entries(&mut self, entries: &[mercury_runtime_ipc::NodeBoundsEntry]) {
        let transforms = compute_world_transforms(&self.scene);
        for e in entries {
            let mat = transforms
                .get(&e.uid)
                .map(|(p, r, s, _)| Mat4::from_scale_rotation_translation(*s, *r, *p))
                .unwrap_or(Mat4::IDENTITY);
            if let Some(b) = ipc_bounds_to_node_world_bounds(e, mat) {
                self.cached_node_bounds.insert(e.uid, b);
            }
        }
    }

    // ----------------------------------------------------------- Frame step ---

    pub fn step_frame(&mut self) {
        let frame_start = Instant::now();
        let dt = frame_start
            .duration_since(self.last_step_time)
            .as_secs_f32()
            .clamp(0.0001, 0.1);
        self.last_step_time = frame_start;

        // 1. Tick smooth camera transitions (non-blocking)
        if self.scene_view.camera.tick_smooth(dt) {
            self.scene.request_view_redraw();
            self.push_main_camera_now(true);
        }

        // 2. Tick PlaySession, ReleaseBuild, VCS, ConsentBroker
        let t_sub = Instant::now();
        self.play_session.update();
        if self.play_session.take_schema_updated() {
            self.reload_project_schema();
        }
        if !self.play_session.is_busy()
            && let Some(active) = self.play_trace.take()
        {
            let outcome = if self.play_session.last_build_succeeded() {
                "ok"
            } else {
                "failed"
            };
            let native_str = if active.native_cpp { "true" } else { "false" };
            let incremental_str = if self.play_session.last_incremental() {
                "true"
            } else {
                "false"
            };
            let failed_stage = if outcome == "failed" {
                self.play_session.last_failed_stage().map(|s| s.as_str())
            } else {
                None
            };
            if let Some(tx) = active.tx {
                tx.set_tag("mode", active.mode);
                tx.set_tag("native_cpp", native_str);
                tx.set_tag("outcome", outcome);
                tx.set_tag("incremental", incremental_str);
                if let Some(stage) = failed_stage {
                    tx.set_tag("failed_stage", stage);
                }
                tx.set_status(if outcome == "ok" {
                    SpanStatus::Ok
                } else {
                    SpanStatus::Error
                });
                tx.finish();
            }
            let mut attrs: Vec<(&str, &str)> = vec![
                ("mode", active.mode),
                ("native_cpp", native_str),
                ("outcome", outcome),
                ("incremental", incremental_str),
            ];
            if let Some(stage) = failed_stage {
                attrs.push(("failed_stage", stage));
            }
            self.telemetry
                .record_usage_count("mercury.editor.play.invoked", 1, &attrs);
        }
        self.release_build.update();
        if !self.release_build.is_busy()
            && let Some(active) = self.release_trace.take()
        {
            let outcome = if self.release_build.last_build_succeeded() {
                "ok"
            } else if self
                .release_build
                .last_error()
                .to_ascii_lowercase()
                .contains("cancel")
            {
                "cancelled"
            } else {
                "failed"
            };
            let pack_all_str = if active.pack_all_files {
                "true"
            } else {
                "false"
            };
            let create_arch_str = if active.create_archive {
                "true"
            } else {
                "false"
            };
            let native_str = if active.native_cpp { "true" } else { "false" };
            if let Some(tx) = active.tx {
                tx.set_tag("target", &active.target);
                tx.set_tag("compression", &active.compression);
                tx.set_tag("pack_all_files", pack_all_str);
                tx.set_tag("create_archive", create_arch_str);
                tx.set_tag("native_cpp", native_str);
                tx.set_tag("outcome", outcome);
                tx.set_status(match outcome {
                    "ok" => SpanStatus::Ok,
                    "cancelled" => SpanStatus::Cancelled,
                    _ => SpanStatus::Error,
                });
                tx.finish();
            }
            self.telemetry.record_usage_count(
                "mercury.editor.release.built",
                1,
                &[
                    ("target", &active.target),
                    ("compression", &active.compression),
                    ("pack_all_files", pack_all_str),
                    ("outcome", outcome),
                ],
            );
        }
        if let Ok(mut vcs) = self.vcs.lock() {
            vcs.update();
        }
        if let Some(ref consent) = self.rpc_consent {
            consent.tick();
        }
        self.drain_subsystem_logs();

        // Drain completed background asset cooks without blocking.
        let cook_events: Vec<CookCompletion> = self
            .cook_completions
            .lock()
            .map(|mut q| std::mem::take(&mut *q))
            .unwrap_or_default();
        let current_cook_gen = self.cook_generation.load(Ordering::Acquire);
        for ev in cook_events {
            if ev.generation != current_cook_gen {
                continue;
            }
            self.cook_in_progress = false;
            self.model_preloading = false;
            let cook_outcome = if ev.error.is_some() { "error" } else { "ok" };
            let cache_stats = mercury_cook::CookCacheStats {
                hits: ev.skipped as u64,
                misses: ev.cooked as u64,
            };
            let _ = mercury_cook::record_cook_cache_outcome(cache_stats.hits, cache_stats.misses);
            if let Some(tx) = self.cook_trace.take() {
                tx.set_tag("scope", "project");
                tx.set_tag("outcome", cook_outcome);
                tx.set_data("cooked_count", serde_json::json!(ev.cooked));
                tx.set_data("skipped_count", serde_json::json!(ev.skipped));
                tx.set_data("cache_hits", serde_json::json!(cache_stats.hits));
                tx.set_data("cache_misses", serde_json::json!(cache_stats.misses));
                tx.set_data("cache_hit_rate", serde_json::json!(cache_stats.hit_rate()));
                tx.set_status(if ev.error.is_some() {
                    SpanStatus::Error
                } else {
                    SpanStatus::Ok
                });
                tx.finish();
            }
            self.telemetry.record_usage_count(
                "mercury.editor.assets.cooked",
                1,
                &[("scope", "project"), ("outcome", cook_outcome)],
            );
            if ev.skipped > 0 {
                self.telemetry.record_usage_count(
                    "mercury.editor.cook.cache_hit",
                    ev.skipped as i64,
                    &[("scope", "project")],
                );
            }
            if ev.cooked > 0 {
                self.telemetry.record_usage_count(
                    "mercury.editor.cook.cache_miss",
                    ev.cooked as i64,
                    &[("scope", "project")],
                );
            }
            if let Some(err) = ev.error {
                self.console.add_with_category(
                    ConsoleLevel::Warning,
                    ConsoleSource::Editor,
                    Some("asset_cook".to_owned()),
                    format!("Background project cook failed: {err}"),
                );
            } else {
                if !ev.failed.is_empty() {
                    let preview: Vec<String> = ev
                        .failed
                        .iter()
                        .take(3)
                        .map(|(p, e)| format!("{p} ({e})"))
                        .collect();
                    let extra = if ev.failed.len() > 3 {
                        format!(" (+{} more)", ev.failed.len() - 3)
                    } else {
                        String::new()
                    };
                    self.console.add_with_category(
                        ConsoleLevel::Warning,
                        ConsoleSource::Editor,
                        Some("asset_cook".to_owned()),
                        format!(
                            "Skipped {} asset(s) that failed to cook: {}{extra}",
                            ev.failed.len(),
                            preview.join(", ")
                        ),
                    );
                }
                if ev.cooked > 0 {
                    self.console.info(format!(
                        "Cooked {} asset(s) ({} up-to-date) in {:.0}ms.",
                        ev.cooked, ev.skipped, ev.elapsed_ms
                    ));
                    if let Some(ref rt) = self.runtime {
                        rt.set_project_root(ev.project_root.to_string_lossy().into_owned(), None);
                    }
                    // Force full scene reload + fresh camera/render now that all models,
                    // textures, and materials exist in `.mercury/cooked/desktop/`.
                    self.scene_synced_rev = 0;
                    self.scene_synced_path.clear();
                    self.camera_dirty = true;
                    self.render_requested = true;
                    self.preview_requested = true;
                    self.asset_preview_cache.clear();
                    self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
                    self.last_activity_time = frame_start;
                } else if !ev.quiet_when_noop {
                    self.console.info(format!(
                        "Project assets up-to-date ({} cached) in {:.0}ms.",
                        ev.skipped, ev.elapsed_ms
                    ));
                }
            }
        }

        // Drain completed per-map asset pre-cooks (models, textures, HDR skyboxes).
        let precook_events: Vec<MapPrecookCompletion> = self
            .map_precook_completions
            .lock()
            .map(|mut q| std::mem::take(&mut *q))
            .unwrap_or_default();
        let current_precook_gen = self.map_precook_generation.load(Ordering::Acquire);
        for ev in precook_events {
            if ev.generation != current_precook_gen {
                continue;
            }
            self.map_precook_in_progress = false;
            if let Some(tx) = self.map_precook_trace.take() {
                tx.set_tag("scope", "map");
                tx.set_tag("outcome", "ok");
                tx.set_data("cooked_count", serde_json::json!(ev.cooked_count));
                tx.set_status(SpanStatus::Ok);
                tx.finish();
            }
            self.telemetry.record_usage_count(
                "mercury.editor.assets.cooked",
                1,
                &[("scope", "map"), ("outcome", "ok")],
            );
            if ev.cooked_count > 0 {
                let _ = mercury_cook::record_cook_cache_outcome(0, ev.cooked_count as u64);
                self.telemetry.record_usage_count(
                    "mercury.editor.cook.cache_miss",
                    ev.cooked_count as i64,
                    &[("scope", "map")],
                );
            }
            if ev.cooked_count > 0 && self.scene.map_path() == ev.map_path {
                if let Some(ref rt) = self.runtime {
                    rt.set_project_root(ev.project_root.to_string_lossy().into_owned(), None);
                }
                self.scene_synced_rev = 0;
                self.scene_synced_path.clear();
                self.camera_dirty = true;
                self.render_requested = true;
                self.preview_requested = true;
                self.asset_preview_cache.clear();
                self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
                self.last_activity_time = frame_start;
            }
        }

        // Drain async Inspector `InspectAsset` metadata completions.
        let asset_inspect_events: Vec<(String, Option<JsonValue>)> = self
            .asset_inspect_results
            .lock()
            .map(|mut q| std::mem::take(&mut *q))
            .unwrap_or_default();
        for (res_path, val_opt) in asset_inspect_events {
            if self.asset_inspect_inflight.as_deref() == Some(res_path.as_str()) {
                self.asset_inspect_inflight = None;
            }
            if let Some(val) = val_opt {
                self.selected_asset_meta.insert(res_path.clone(), val);
                if self.scene.selected_asset() == res_path {
                    self.scene.bump_selection_revision();
                }
            }
        }

        // Drain async 3D/material/shader `RenderAssetPreview` completions.
        let preview_events: Vec<(AssetPreviewKey, Option<AssetPreviewImage>)> = self
            .asset_preview_results
            .lock()
            .map(|mut q| std::mem::take(&mut *q))
            .unwrap_or_default();
        if !preview_events.is_empty() {
            for (key, img_opt) in preview_events {
                if self.asset_preview_inflight.as_ref() == Some(&key) {
                    self.asset_preview_inflight = None;
                }
                if self.asset_preview_cache.len() >= 32 {
                    self.asset_preview_cache.clear();
                }
                if let Some(ref img) = img_opt {
                    self.asset_preview_last_by_path
                        .insert(key.res_path.clone(), img.clone());
                }
                self.asset_preview_cache.insert(key, img_opt);
            }
            self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
            self.last_activity_time = frame_start;
        }
        let sub_ms = t_sub.elapsed().as_secs_f64() * 1000.0;

        // 3. Non-blocking Animator model info refresh via background thread
        let anim_results: Vec<(String, JsonValue)> = self
            .animator_inspect_results
            .lock()
            .map(|mut q| std::mem::take(&mut *q))
            .unwrap_or_default();
        for (path, val) in anim_results {
            if self.animator_inspect_inflight.as_deref() == Some(path.as_str()) {
                self.animator_inspect_inflight = None;
            }
            if self.animator.is_open() && self.animator.controller().model == path {
                let _ = self.animator.populate_from_inspect_asset_value(&val);
            }
        }
        if self.animator.is_open() && self.animator.needs_model_info_refresh() {
            let model_path = self.animator.controller().model.clone();
            if !model_path.is_empty()
                && self.animator_inspect_inflight.as_deref() != Some(model_path.as_str())
                && let Some(rt) = self.runtime.clone()
            {
                self.animator_inspect_inflight = Some(model_path.clone());
                let results = Arc::clone(&self.animator_inspect_results);
                let _ = thread::Builder::new()
                    .name("mercury-anim-inspect".into())
                    .spawn(move || {
                        if let Ok(val) = rt.inspect_asset(model_path.clone())
                            && let Ok(mut q) = results.lock()
                        {
                            q.push((model_path, val));
                        }
                    });
            }
        }

        // 4. Non-blocking sync with background runtime IPC worker
        let t_rt = Instant::now();
        let mut presented_delta: u32 = 0;
        if let Some(rt) = self.runtime.clone() {
            for (lvl, msg) in rt.drain_logs() {
                self.console.add_with_category(
                    lvl,
                    ConsoleSource::Editor,
                    Some("runtime_ipc".to_owned()),
                    msg,
                );
            }
            let crashes = rt.drain_crash_reports();
            for cr in crashes {
                let msg = format!(
                    "Runtime worker crashed (respawn #{}, {:?}): {}. Scene & undo history preserved and auto-resynced.",
                    cr.respawn_number, cr.exit_status, cr.reason
                );
                self.console.error(&msg);
                let detail = format!(
                    "Worker PID crash respawn #{}\nExit: {:?}\nReason: {}\nRecovered in: {:?}\n\nStderr tail:\n{}",
                    cr.respawn_number,
                    cr.exit_status,
                    cr.reason,
                    cr.recovered_in,
                    cr.stderr_tail.join("\n")
                );
                let _ = self.crashes.write_report("runtime_worker_crash", &detail);
                let _ = self
                    .telemetry
                    .capture_error("runtime_worker_crash", &detail);
                let reason_bucket = if cr.reason.to_ascii_lowercase().contains("timeout") {
                    "timeout"
                } else if cr.reason.to_ascii_lowercase().contains("eof")
                    || cr.reason.to_ascii_lowercase().contains("closed")
                {
                    "eof"
                } else {
                    "signal_or_exit"
                };
                self.telemetry.record_usage_count(
                    "mercury.editor.runtime_host.crashed",
                    1,
                    &[("reason", reason_bucket)],
                );
                self.render_requested = true;
            }
            let bounds_updates = rt.drain_bounds_updates();
            if !bounds_updates.is_empty() {
                self.ingest_bounds_entries(&bounds_updates);
                self.scene.request_view_redraw();
                self.last_activity_time = frame_start;
            }
            if let Some(rects) = rt.take_ui_layout_rects()
                && self.ui_builder.is_open()
            {
                let mapped = map_ipc_layout_rects(&self.ui_builder, &rects);
                self.ui_builder.set_layout_rects(mapped);
            }

            if self.has_project() {
                self.sync_scene_to_runtime();

                if self.camera_dirty || self.render_requested {
                    if self.camera_dirty {
                        let cam_params = view_state_to_camera_params(
                            &self.scene_view.camera.view,
                            SurfaceKind::MainViewport,
                        );
                        rt.set_main_camera(cam_params, self.render_requested);
                        self.camera_dirty = false;
                        self.render_requested = false;
                    } else if self.render_requested {
                        rt.request_render(SurfaceKind::MainViewport);
                        self.render_requested = false;
                    }
                    self.last_activity_time = frame_start;
                }

                if self.preview_requested {
                    if let Some(cam_uid) = self.find_active_scene_camera_uid() {
                        let preview_cam = SetCameraParams {
                            surface: Some(SurfaceKind::CameraPreview),
                            camera_entity_uid: Some(cam_uid),
                            render_immediately: Some(true),
                            ..SetCameraParams::default()
                        };
                        rt.set_preview_camera(preview_cam);
                    }
                    self.preview_requested = false;
                }

                if self.ui_builder.is_open() {
                    self.sync_ui_to_runtime();
                    if self.ui_render_requested {
                        rt.request_render(SurfaceKind::UiBuilder);
                        self.ui_render_requested = false;
                    }
                }
            }

            let next_scene_fid = rt.frame_id(SurfaceKind::MainViewport);
            if next_scene_fid != self.scene_frame_id {
                presented_delta = next_scene_fid
                    .saturating_sub(self.scene_frame_id)
                    .max(1) as u32;
                self.scene_frame_id = next_scene_fid;
                self.last_activity_time = frame_start;
            }
            let next_preview_fid = rt.frame_id(SurfaceKind::CameraPreview);
            if next_preview_fid != self.preview_frame_id {
                self.preview_frame_id = next_preview_fid;
            }
            let next_ui_fid = rt.frame_id(SurfaceKind::UiBuilder);
            if next_ui_fid != self.ui_frame_id {
                self.ui_frame_id = next_ui_fid;
            }
        } else {
            if self.camera_dirty || self.render_requested {
                presented_delta = 1;
                self.camera_dirty = false;
                self.render_requested = false;
            }
            self.preview_requested = false;
            self.ui_render_requested = false;
        }
        let rt_ms = t_rt.elapsed().as_secs_f64() * 1000.0;

        // Measure true presented FPS while actively rendering; reset the window
        // when waking from idle so static pauses never dilute FPS down to ~60Hz.
        let now_active = self.is_render_active();
        if now_active && !self.was_render_active {
            self.fps_accum_frames = 0;
            self.fps_window_start = frame_start;
        }
        self.was_render_active = now_active;
        if presented_delta > 0 {
            self.fps_accum_frames = self.fps_accum_frames.saturating_add(presented_delta);
        }
        let fps_elapsed = frame_start
            .duration_since(self.fps_window_start)
            .as_secs_f32();
        if now_active && self.fps_accum_frames > 0 && fps_elapsed >= 0.25 {
            let instant = self.fps_accum_frames as f32 / fps_elapsed.max(1e-4);
            self.fps = if self.fps > 0.0 {
                self.fps * 0.65 + instant * 0.35
            } else {
                instant
            };
            self.fps_accum_frames = 0;
            self.fps_window_start = frame_start;
        }

        // 5. Record profiler frame when recording is enabled
        if self.profiler_recording {
            let total_ms = frame_start.elapsed().as_secs_f64() * 1000.0;
            let idx = self.next_prof_frame;
            self.next_prof_frame += 1;
            let spans = vec![
                ProfSpan {
                    name: "EditorFrame".into(),
                    category: "Editor".into(),
                    start_ms: 0.0,
                    duration_ms: total_ms,
                    depth: 0,
                },
                ProfSpan {
                    name: "Subsystems".into(),
                    category: "Editor".into(),
                    start_ms: 0.0,
                    duration_ms: sub_ms,
                    depth: 1,
                },
                ProfSpan {
                    name: "RuntimeIPC".into(),
                    category: "Render".into(),
                    start_ms: sub_ms,
                    duration_ms: rt_ms,
                    depth: 1,
                },
            ];
            if self.profiler_frames.len() >= 240 {
                self.profiler_frames.pop_front();
            }
            self.profiler_frames.push_back(ProfFrameRecord {
                index: idx,
                total_ms,
                spans,
            });
        }
    }

    fn is_render_active(&self) -> bool {
        let worker_busy = self.runtime.as_ref().is_some_and(|r| r.is_busy());
        let recently_active = self.last_activity_time.elapsed() < Duration::from_millis(200);
        worker_busy
            || recently_active
            || self.render_requested
            || self.camera_dirty
            || self.drag_active
            || self.scene_view.camera.is_transitioning()
            || self.play_session.is_busy()
            || self.cook_in_progress
            || self.map_precook_in_progress
            || self.asset_inspect_inflight.is_some()
            || self.asset_preview_inflight.is_some()
            || self.ui_render_requested
    }

    pub fn poll_tick_state(&mut self) -> MeFastTickState {
        let mut flags = 0u32;
        if self.has_project() {
            flags |= ME_TICK_FLAG_HAS_PROJECT;
        }
        if self.scene.is_dirty() {
            flags |= ME_TICK_FLAG_DIRTY;
        }
        let has_unsaved = self.scene.is_dirty()
            || self.ui_builder.is_dirty()
            || self.input_actions.is_dirty()
            || self.animator.is_dirty();
        if has_unsaved {
            flags |= ME_TICK_FLAG_HAS_UNSAVED;
        }
        if self.scene.can_undo() {
            flags |= ME_TICK_FLAG_CAN_UNDO;
        }
        if self.scene.can_redo() {
            flags |= ME_TICK_FLAG_CAN_REDO;
        }
        if self.play_session.is_running() {
            flags |= ME_TICK_FLAG_IS_PLAYING;
        }
        if self.scene_view.camera.view.view_2d {
            flags |= ME_TICK_FLAG_VIEW_2D;
        }
        if self.release_build.is_busy() {
            flags |= ME_TICK_FLAG_RELEASE_BUSY;
        }
        if self.model_preloading {
            flags |= ME_TICK_FLAG_MODEL_PRELOADING;
        }
        if self.focus_ui_builder {
            flags |= ME_TICK_FLAG_FOCUS_UI;
            self.focus_ui_builder = false;
        }
        if self.focus_input_actions {
            flags |= ME_TICK_FLAG_FOCUS_INPUT;
            self.focus_input_actions = false;
        }
        if self.focus_animator {
            flags |= ME_TICK_FLAG_FOCUS_ANIM;
            self.focus_animator = false;
        }
        if self.settings.show_metal_hud {
            flags |= ME_TICK_FLAG_SHOW_METAL_HUD;
        }
        let worker_busy = self.runtime.as_ref().is_some_and(|r| r.is_busy());
        if self.is_render_active() {
            flags |= ME_TICK_FLAG_RENDER_ACTIVE;
        }
        if worker_busy || self.render_requested || self.ui_render_requested {
            flags |= ME_TICK_FLAG_GPU_BUSY;
        }

        let tool = match self.scene_view.gizmo.tool {
            GizmoTool::Select | GizmoTool::Move => 0,
            GizmoTool::Rotate => 1,
            GizmoTool::Scale => 2,
        };
        let handle_space = match self.scene_view.gizmo.space {
            mercury_scene::scene_view::GizmoSpace::Local => 0,
            mercury_scene::scene_view::GizmoSpace::World => 1,
        };
        let play_state = match self.play_session.state() {
            PlayState::Idle => 0,
            PlayState::PreBuild | PlayState::Cooking | PlayState::Building => 1,
            PlayState::DumpingSchema => 2,
            PlayState::Running => 3,
        };
        let vcs_rev = self
            .vcs
            .lock()
            .map(|v| v.state_revision())
            .unwrap_or(0);
        let (activity_rev, agent_edit_count) = self
            .rpc_activity
            .as_ref()
            .map(|a| (a.revision(), a.agent_edit_count()))
            .unwrap_or((1, 0));
        let consent_rev = self
            .rpc_consent
            .as_ref()
            .map(|c| c.revision())
            .unwrap_or(1);

        MeFastTickState {
            hierarchy_revision: self.scene.hierarchy_revision(),
            map_revision: self.scene.map_revision(),
            selection_revision: self.scene.selection_revision(),
            view_revision: self.scene.view_revision(),
            console_version: self.console.revision(),
            selected_uid: self.scene.selected_uid(),
            ui_builder_rev: self.ui_state_rev(),
            input_actions_rev: self.input_actions.state_revision(),
            animator_rev: self.animator.state_revision(),
            vcs_rev,
            activity_rev,
            agent_edit_count,
            consent_rev,
            scene_frame_id: self.scene_frame_id,
            preview_frame_id: self.preview_frame_id,
            ui_frame_id: self.ui_frame_id,
            asset_preview_rev: self.asset_preview_rev,
            fps: self.fps,
            tool,
            handle_space,
            play_state,
            flags,
        }
    }

    pub fn state_snapshot(&mut self) -> EditorStateSnapshot {
        let ver = get_editor_version_info();
        let has_project = self.project.is_some();
        let project_name = self
            .project
            .as_ref()
            .map(|p| p.name())
            .unwrap_or_default();
        let project_root = self
            .project
            .as_ref()
            .map(|p| p.root().to_string_lossy().into_owned())
            .unwrap_or_default();
        let map_path = self.scene.map_path().to_string();
        let map_display_name = if map_path.is_empty() {
            "Untitled".to_string()
        } else {
            Path::new(&map_path)
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or(&map_path)
                .to_string()
        };
        let dirty = self.scene.is_dirty();
        let window_title = if has_project {
            let star = if dirty { " *" } else { "" };
            format!("{project_name} — {map_display_name}{star} — Mercury Editor")
        } else {
            "Mercury Editor".to_string()
        };
        let (project_trusted, has_trust_decision, needs_layout_migration) =
            if let Some(ref proj) = self.project {
                let root = proj.root().to_path_buf();
                let has_dec = self.settings.has_project_trust_decision(&root);
                let trusted = self.settings.is_project_trusted(&root);
                let needs_mig = proj.needs_layout_migration()
                    && !self
                        .settings
                        .is_layout_migration_dismissed(&root, LATEST_PROJECT_LAYOUT_VERSION);
                (trusted, has_dec, needs_mig)
            } else {
                (false, false, false)
            };

        let recent_projects: Vec<ProjectEntry> = self
            .settings
            .recent_projects
            .iter()
            .map(|p| {
                let path = Path::new(p);
                let exists = path.is_file();
                let name = path
                    .file_stem()
                    .and_then(|s| s.to_str())
                    .unwrap_or(p)
                    .to_string();
                ProjectEntry {
                    name,
                    path: p.clone(),
                    exists,
                }
            })
            .collect();

        let example_projects = discover_example_projects();

        let tool = match self.scene_view.gizmo.tool {
            GizmoTool::Select | GizmoTool::Move => "move",
            GizmoTool::Rotate => "rotate",
            GizmoTool::Scale => "scale",
        }
        .to_string();
        let handle_space = match self.scene_view.gizmo.space {
            mercury_scene::scene_view::GizmoSpace::Local => "local",
            mercury_scene::scene_view::GizmoSpace::World => "global",
        }
        .to_string();
        let play_state = match self.play_session.state() {
            PlayState::Idle => "idle",
            PlayState::PreBuild | PlayState::Cooking | PlayState::Building => "building",
            PlayState::DumpingSchema => "schema",
            PlayState::Running => "running",
        }
        .to_string();
        let vcs_rev = self.vcs.lock().map(|v| v.state_revision()).unwrap_or(0);

        EditorStateSnapshot {
            version: ver.version,
            version_tag: ver.tag,
            git_commit: ver.commit,
            build_type: ver.build_type,
            has_project,
            project_name,
            project_root,
            map_display_name,
            map_path,
            window_title,
            dirty,
            has_unsaved_changes: dirty
                || self.ui_builder.is_dirty()
                || self.input_actions.is_dirty()
                || self.animator.is_dirty(),
            release_busy: self.release_build.is_busy(),
            show_metal_hud: self.settings.show_metal_hud,
            needs_privacy_consent: self.settings.needs_privacy_policy_agreement(),
            has_unread_crashes: self.crashes.has_unread_reports(),
            needs_layout_migration,
            project_trusted,
            has_trust_decision,
            model_preloading: self.model_preloading,
            pending_import_path: self.pending_import_path.clone(),
            console_text_scale: self.settings.console_text_scale,
            can_undo: self.scene.can_undo(),
            can_redo: self.scene.can_redo(),
            is_playing: self.play_session.is_running(),
            play_state,
            tool,
            handle_space,
            view_2d: self.scene_view.camera.view.view_2d,
            hint_text: self.scene_view.camera.view.hint_text().to_string(),
            hierarchy_revision: self.scene.hierarchy_revision(),
            map_revision: self.scene.map_revision(),
            selection_revision: self.scene.selection_revision(),
            view_revision: self.scene.view_revision(),
            console_version: self.console.version(),
            selected_uid: self.scene.selected_uid(),
            selected_asset: self.scene.selected_asset().to_string(),
            ui_builder_rev: self.ui_state_rev(),
            input_actions_rev: self.input_actions.state_revision(),
            animator_rev: self.animator.state_revision(),
            vcs_rev,
            focus_ui_builder: self.focus_ui_builder,
            focus_input_actions: self.focus_input_actions,
            focus_animator: self.focus_animator,
            fps: self.fps,
            recent_projects,
            example_projects,
        }
    }

    // --------------------------------------------------- Project operations ---

    pub fn open_project(&mut self, path_str: &str) -> bool {
        let tx = self
            .telemetry
            .start_transaction("editor.project.open", "project.open");
        let candidate = Path::new(path_str);
        let mproj_path = if candidate.is_dir() {
            match mercury_rpc::backend::find_mproj_file(candidate) {
                Some(p) => p,
                None => {
                    self.console
                        .error(format!("No .mproj file found in {}", candidate.display()));
                    if let Some(tx) = tx {
                        tx.set_status(SpanStatus::Error);
                        tx.finish();
                    }
                    return false;
                }
            }
        } else {
            candidate.to_path_buf()
        };

        let proj = match ProjectFile::load(&mproj_path) {
            Ok(p) => p,
            Err(err) => {
                self.console.error(format!("Failed to open project: {err}"));
                if let Some(tx) = tx {
                    tx.set_status(SpanStatus::Error);
                    tx.finish();
                }
                return false;
            }
        };

        let root = proj.root().to_path_buf();
        let proj_file = proj.file().to_path_buf();
        let proj_name = proj.name();
        let layout_ver = proj.layout_version().to_string();
        let has_cpp = root.join("CMakeLists.txt").is_file();
        let has_cpp_str = if has_cpp { "true" } else { "false" };
        let vcs_backend = self.settings.vcs_backend.clone();
        let render_pipeline = proj.render_pipeline();
        let render_backend = self
            .runtime
            .as_ref()
            .map(|r| r.render_backend())
            .unwrap_or_else(default_render_backend);
        let surface_path = self
            .runtime
            .as_ref()
            .map(|r| r.surface_path())
            .unwrap_or_else(default_surface_path);
        let main_map = proj.main_map();
        let input_path = proj.input_actions_path();
        let default_gen_dir = proj.layout().generated_dir.to_string();

        self.settings.add_recent_project(proj.file());
        let _ = self.settings.save();

        self.project = Some(proj);
        self.scene.set_project_root(Some(root.clone()));
        self.ui_builder.close();
        self.ui_builder.set_project_root(Some(root.clone()));
        self.input_actions.close();
        self.input_actions.set_project_root(Some(root.clone()));
        self.input_actions.set_default_generated_dir(default_gen_dir);
        self.input_actions.set_project_actions_path(if input_path.is_empty() {
            None
        } else {
            Some(input_path)
        });
        self.animator.close();
        self.animator.set_project_root(Some(root.clone()));

        self.sync_vcs_settings();
        if let Ok(mut vcs) = self.vcs.lock() {
            vcs.set_project(Some(root.clone()));
        }

        self.reload_project_schema();
        self.cached_node_bounds.clear();
        self.selected_asset_meta.clear();

        // Ensure `<project>.mproj.mbin` exists immediately (<1ms) so `SetProjectRoot`
        // succeeds right away, then launch incremental background cooking of all
        // project models, textures, materials, maps, UI, and audio.
        if let Err(err) = Self::ensure_cooked_mproj(&proj_file, &root) {
            self.console
                .warn(format!("Could not pre-cook project manifest: {err}"));
        }

        if let Some(ref rt) = self.runtime {
            rt.set_project_root(root.to_string_lossy().into_owned(), None);
        }

        if !main_map.is_empty() {
            let _ = self.open_map_res(&main_map);
        } else {
            self.scene = EditorScene::new();
            self.scene.set_project_root(Some(root));
            self.scene_synced_rev = 0;
            self.render_requested = true;
            self.push_main_camera_now(true);
        }

        self.start_background_cook(false);

        self.crashes
            .set_context(&proj_name, self.scene.map_path(), Some(&self.telemetry));
        self.crashes
            .record_breadcrumb("Opened project", Some(&self.telemetry));
        self.telemetry.set_tag("render_backend", render_backend);
        self.telemetry.set_tag("render_pipeline", &render_pipeline);
        self.telemetry.set_tag("surface_path", surface_path);
        if let Some(tx) = tx {
            tx.set_tag("has_cpp_scripts", has_cpp_str);
            tx.set_tag("layout_version", &layout_ver);
            tx.set_tag("vcs_backend", &vcs_backend);
            tx.set_tag("render_backend", render_backend);
            tx.set_tag("render_pipeline", &render_pipeline);
            tx.set_tag("surface_path", surface_path);
            tx.set_status(SpanStatus::Ok);
            tx.finish();
        }
        self.telemetry.record_usage_count(
            "mercury.editor.project.opened",
            1,
            &[
                ("has_cpp", has_cpp_str),
                ("vcs_backend", &vcs_backend),
                ("layout_version", &layout_ver),
                ("render_backend", render_backend),
                ("render_pipeline", &render_pipeline),
                ("surface_path", surface_path),
            ],
        );

        self.console.info(format!(
            "Opened project '{}'",
            self.project.as_ref().map(|p| p.name()).unwrap_or_default()
        ));
        true
    }

    pub fn create_project(
        &mut self,
        parent_folder: &str,
        name: &str,
        is_3d: bool,
    ) -> Result<String, String> {
        let mproj_path = scaffold_create_project(Path::new(parent_folder), name, is_3d)?;
        let path_str = mproj_path.to_string_lossy().into_owned();
        if !self.open_project(&path_str) {
            return Err("Project created on disk but failed to open.".into());
        }
        Ok(path_str)
    }

    pub fn close_project(&mut self) {
        self.play_session.stop();
        self.release_build.cancel();
        self.cook_generation.fetch_add(1, Ordering::AcqRel);
        self.cook_in_progress = false;
        self.map_precook_generation.fetch_add(1, Ordering::AcqRel);
        self.map_precook_in_progress = false;
        self.asset_inspect_inflight = None;
        self.asset_preview_inflight = None;
        self.asset_preview_cache.clear();
        self.asset_preview_last_by_path.clear();
        self.model_preloading = false;
        self.project = None;
        self.scene = EditorScene::new();
        self.ui_builder.close();
        self.ui_builder.set_project_root(None);
        self.input_actions.close();
        self.input_actions.set_project_root(None);
        self.animator.close();
        self.animator.set_project_root(None);
        self.schema = self.base_schema.clone();
        self.scripts_schema_stamp = None;
        self.cached_node_bounds.clear();
        self.selected_asset_meta.clear();
        if let Ok(mut vcs) = self.vcs.lock() {
            vcs.set_project(None);
        }
        self.scene_synced_rev = 0;
        self.scene_synced_path.clear();
        self.crashes.set_context("", "", Some(&self.telemetry));
        self.crashes
            .record_breadcrumb("Closed project", Some(&self.telemetry));
    }

    // ------------------------------------------------------- Map operations ---

    pub fn open_map_res(&mut self, res_path: &str) -> bool {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return false;
        };
        let tx = self
            .telemetry
            .start_transaction("editor.map.open", "map.load");
        match self.scene.open_map(&root, res_path) {
            Ok(()) => {
                // Pre-cook the active map's referenced models, textures, materials,
                // and HDR skyboxes asynchronously on a background thread so switching
                // maps NEVER freezes the UI thread, while loading the map immediately.
                let ext_paths: Vec<String> = self
                    .scene
                    .map()
                    .ext_resources()
                    .into_iter()
                    .map(|r| r.path)
                    .collect();
                if !ext_paths.is_empty() {
                    let precook_gen =
                        self.map_precook_generation.fetch_add(1, Ordering::AcqRel) + 1;
                    let completions = Arc::clone(&self.map_precook_completions);
                    let root_bg = root.clone();
                    let map_path_bg = res_path.to_string();
                    let model_cook_bin = find_model_cook_binary();
                    self.map_precook_in_progress = true;
                    if let Some(prev) = self.map_precook_trace.take() {
                        prev.discard();
                    }
                    let precook_tx = self
                        .telemetry
                        .start_transaction("editor.asset.cook.map", "asset.cook");
                    if let Some(ref t) = precook_tx {
                        t.set_tag("scope", "map");
                    }
                    self.map_precook_trace = precook_tx;
                    let _ = thread::Builder::new()
                        .name("mercury-map-precook".into())
                        .spawn(move || {
                            let cooked = ensure_cooked_assets_for_res_paths_with_models(
                                &root_bg,
                                TargetProfile::Desktop,
                                &ext_paths,
                                model_cook_bin.as_deref(),
                            );
                            if let Ok(mut q) = completions.lock() {
                                q.push(MapPrecookCompletion {
                                    generation: precook_gen,
                                    project_root: root_bg,
                                    map_path: map_path_bg,
                                    cooked_count: cooked.len(),
                                });
                            }
                        });
                }
                self.cached_node_bounds.clear();
                self.scene_synced_rev = 0;
                self.scene_synced_path.clear();
                self.sync_scene_to_runtime();
                self.frame_map();
                self.render_requested = true;
                self.preview_requested = true;
                let proj_name = self
                    .project
                    .as_ref()
                    .map(|p| p.name())
                    .unwrap_or_default();
                self.crashes
                    .set_context(&proj_name, res_path, Some(&self.telemetry));
                self.crashes
                    .record_breadcrumb("Opened map", Some(&self.telemetry));
                if let Some(tx) = tx {
                    tx.set_data("node_count", serde_json::json!(self.scene.map().node_count()));
                    tx.set_data(
                        "view_2d",
                        serde_json::json!(self.scene_view.camera.view.view_2d),
                    );
                    tx.set_status(SpanStatus::Ok);
                    tx.finish();
                }
                true
            }
            Err(err) => {
                self.console
                    .error(format!("Failed to open map {res_path}: {err}"));
                if let Some(tx) = tx {
                    tx.set_status(SpanStatus::Error);
                    tx.finish();
                }
                false
            }
        }
    }

    pub fn new_map(&mut self, res_path: &str) {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return;
        };
        let is_2d = self.scene_view.camera.view.view_2d;
        let stem = Path::new(res_path)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("Root");
        let text = new_map_text(stem, !is_2d);
        if let Some(abs) = self.resolve_res(res_path) {
            if let Some(parent) = abs.parent() {
                let _ = fs::create_dir_all(parent);
            }
            let _ = fs::write(&abs, &text);
        }
        if let Err(err) = self.scene.load_map_str(&text, res_path) {
            self.console
                .error(format!("Failed to create map {res_path}: {err}"));
            return;
        }
        self.scene.set_project_root(Some(root));
        self.scene.set_dirty(false);
        self.cached_node_bounds.clear();
        self.scene_synced_rev = 0;
        self.sync_scene_to_runtime();
        self.frame_map();
        self.render_requested = true;
    }

    pub fn save_map(&mut self) -> bool {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return false;
        };
        let tx = self
            .telemetry
            .start_transaction("editor.map.save", "map.save");
        match self.scene.save_map(&root) {
            Ok(()) => {
                self.console
                    .info(format!("Saved map {}", self.scene.map_path()));
                self.crashes
                    .record_breadcrumb("Saved map", Some(&self.telemetry));
                if let Some(tx) = tx {
                    tx.set_data("node_count", serde_json::json!(self.scene.map().node_count()));
                    tx.set_data(
                        "view_2d",
                        serde_json::json!(self.scene_view.camera.view.view_2d),
                    );
                    tx.set_status(SpanStatus::Ok);
                    tx.finish();
                }
                self.telemetry
                    .record_usage_count("mercury.editor.map.saved", 1, &[]);
                self.start_background_cook(true);
                true
            }
            Err(err) => {
                self.console.error(format!("Failed to save map: {err}"));
                if let Some(tx) = tx {
                    tx.set_status(SpanStatus::Error);
                    tx.finish();
                }
                false
            }
        }
    }

    pub fn save_map_as(&mut self, res_path: &str) -> bool {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return false;
        };
        let tx = self
            .telemetry
            .start_transaction("editor.map.save", "map.save");
        match self.scene.save_map_as(&root, res_path) {
            Ok(()) => {
                self.console.info(format!("Saved map as {res_path}"));
                let proj_name = self
                    .project
                    .as_ref()
                    .map(|p| p.name())
                    .unwrap_or_default();
                self.crashes
                    .set_context(&proj_name, res_path, Some(&self.telemetry));
                self.crashes
                    .record_breadcrumb("Saved map as", Some(&self.telemetry));
                if let Some(tx) = tx {
                    tx.set_data("node_count", serde_json::json!(self.scene.map().node_count()));
                    tx.set_data(
                        "view_2d",
                        serde_json::json!(self.scene_view.camera.view.view_2d),
                    );
                    tx.set_status(SpanStatus::Ok);
                    tx.finish();
                }
                self.telemetry
                    .record_usage_count("mercury.editor.map.saved", 1, &[]);
                self.start_background_cook(true);
                true
            }
            Err(err) => {
                self.console
                    .error(format!("Failed to save map as {res_path}: {err}"));
                if let Some(tx) = tx {
                    tx.set_status(SpanStatus::Error);
                    tx.finish();
                }
                false
            }
        }
    }

    pub fn set_main_map(&mut self) -> bool {
        let map_path = self.scene.map_path().to_string();
        if map_path.is_empty() {
            return false;
        }
        let Some(ref mut proj) = self.project else {
            return false;
        };
        proj.set_main_map(map_path.clone());
        match proj.save() {
            Ok(()) => {
                self.console.info(format!("Set main map to {map_path}"));
                true
            }
            Err(err) => {
                self.console.error(format!("Failed to update .mproj: {err}"));
                false
            }
        }
    }

    pub fn save_all_dirty(&mut self) -> bool {
        let mut ok = true;
        if self.scene.is_dirty() {
            ok &= self.save_map();
        }
        if self.ui_builder.is_open() && self.ui_builder.is_dirty() {
            ok &= self.ui_builder.save();
        }
        if self.input_actions.is_open() && self.input_actions.is_dirty() {
            ok &= self.input_actions.save().is_ok();
        }
        if self.animator.is_open() && self.animator.is_dirty() {
            ok &= self.animator.save().is_ok();
        }
        ok
    }

    pub fn discard_all_changes(&mut self) {
        let map_path = self.scene.map_path().to_string();
        if !map_path.is_empty() {
            let _ = self.open_map_res(&map_path);
        }
        if self.ui_builder.is_open() {
            let _ = self.ui_builder.revert();
        }
        if self.input_actions.is_open() {
            let p = self.input_actions.path().to_string();
            let _ = self.input_actions.open(&p);
        }
        if self.animator.is_open() {
            let p = self.animator.path().to_string();
            let _ = self.animator.open(&p);
        }
    }

    // --------------------------------------------------- Scene & Inspector ---

    pub fn hierarchy(&self) -> Vec<HierarchyNode> {
        self.scene
            .to_hierarchy()
            .into_iter()
            .map(|n| HierarchyNode {
                uid: n.uid,
                parent_uid: n.parent_uid,
                depth: n.depth,
                name: n.name,
                path: n.path,
                active: n.active,
                has_children: n.has_children,
                component_count: n.component_count,
            })
            .collect()
    }

    pub fn inspector(&self) -> Option<InspectorNode> {
        let val = build_inspector_json(&self.scene, &self.schema);
        serde_json::from_value(val).ok().flatten()
    }

    pub fn asset_inspector(&mut self) -> Option<AssetInspector> {
        let res_path = self.scene.selected_asset().to_string();
        if res_path.is_empty() {
            return None;
        }
        let root = self.project_root()?.to_path_buf();
        let val = build_asset_inspector_json(&root, &res_path, &self.schema);
        let mut insp: AssetInspector = serde_json::from_value(val).ok().flatten()?;

        // Enrich with worker `InspectAsset` metadata for models/audio if available.
        let ext = insp.ext.to_ascii_lowercase();
        let wants_worker_meta = matches!(
            ext.as_str(),
            ".glb" | ".gltf" | ".fbx" | ".obj" | ".wav" | ".ogg" | ".mp3" | ".flac"
        );
        if wants_worker_meta {
            if let Some(cached) = self.selected_asset_meta.get(&res_path) {
                apply_worker_asset_meta(&mut insp, cached);
            } else if self.asset_inspect_inflight.as_deref() != Some(res_path.as_str())
                && let Some(rt) = self.runtime.clone()
            {
                // Fetch model/audio metadata on a background thread so clicking a
                // large asset in the Project Browser never blocks the UI thread.
                self.asset_inspect_inflight = Some(res_path.clone());
                let results = Arc::clone(&self.asset_inspect_results);
                let path_bg = res_path.clone();
                let _ = thread::Builder::new()
                    .name("mercury-asset-inspect".into())
                    .spawn(move || {
                        let val = rt.inspect_asset(path_bg.clone()).ok();
                        if let Ok(mut q) = results.lock() {
                            q.push((path_bg, val));
                        }
                    });
            }
        }
        Some(insp)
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
        let mw = max_w.clamp(16, 1024) as u32;
        let mh = max_h.clamp(16, 1024) as u32;

        // Fast local path for standard 2D image files.
        let lower = res_path.to_ascii_lowercase();
        if (lower.ends_with(".png")
            || lower.ends_with(".jpg")
            || lower.ends_with(".jpeg")
            || lower.ends_with(".bmp")
            || lower.ends_with(".tga")
            || lower.ends_with(".webp"))
            && let Some(abs) = self.resolve_res(res_path)
            && let Some((w, h, bgra)) = decode_image_file_to_bgra(&abs, mw, mh)
        {
            return Some(AssetPreviewImage {
                width: w,
                height: h,
                bgra,
            });
        }

        // Non-blocking async cache for 3D models / materials / shaders rendered
        // by `mercury_runtime_host`: never stall the UI thread waiting on IPC.
        let key = AssetPreviewKey {
            res_path: res_path.to_string(),
            max_w: mw,
            max_h: mh,
            yaw_bits: yaw_deg.to_bits(),
            pitch_bits: pitch_deg.to_bits(),
            zoom_bits: zoom.to_bits(),
        };
        if let Some(cached) = self.asset_preview_cache.get(&key) {
            return cached.clone();
        }
        if self.asset_preview_inflight.as_ref() != Some(&key)
            && let Some(rt) = self.runtime.clone()
        {
            self.asset_preview_inflight = Some(key.clone());
            let results = Arc::clone(&self.asset_preview_results);
            let params = RenderAssetPreviewParams {
                res_path: res_path.to_string(),
                yaw: Some(yaw_deg),
                pitch: Some(pitch_deg),
                zoom: Some(zoom),
                width: Some(mw),
                height: Some(mh),
            };
            let _ = thread::Builder::new()
                .name("mercury-asset-preview".into())
                .spawn(move || {
                    let img = rt
                        .render_asset_preview(params)
                        .ok()
                        .and_then(|cap| decode_image_bytes_to_bgra(&cap.png_bytes, mw, mh))
                        .map(|(w, h, bgra)| AssetPreviewImage {
                            width: w,
                            height: h,
                            bgra,
                        });
                    if let Ok(mut q) = results.lock() {
                        q.push((key, img));
                    }
                });
        }
        self.asset_preview_last_by_path.get(res_path).cloned()
    }

    pub fn set_asset_prop(&mut self, prop_name: &str, kind: &str, value_json: &str) -> bool {
        let res_path = self.scene.selected_asset().to_string();
        let Some(abs) = self.resolve_res(&res_path) else {
            return false;
        };
        let Ok(mut asset) = DataAsset::load_from_file(&abs, &res_path) else {
            return false;
        };
        let parsed: JsonValue =
            serde_json::from_str(value_json).unwrap_or_else(|_| JsonValue::String(value_json.into()));
        let kind_hint = if kind.is_empty() { None } else { Some(kind) };
        if set_asset_property_coerced(
            &mut asset,
            prop_name,
            kind_hint,
            &parsed,
            &self.schema,
            self.project_root(),
        )
        .is_err()
        {
            return false;
        }
        if asset.save(&abs).is_err() {
            return false;
        }
        let cooked = asset.cook_to_fbs();
        if let Some(ref rt) = self.runtime {
            rt.reload_cooked_asset(res_path.clone(), cooked.clone());
        }
        // Cook any external texture newly referenced by this material on a
        // background thread so editing material properties never blocks UI.
        if let Some(root) = self.project_root().map(Path::to_path_buf) {
            let rt_bg = self.runtime.clone();
            let res_bg = res_path.clone();
            let _ = thread::Builder::new()
                .name("mercury-asset-prop-cook".into())
                .spawn(move || {
                    let newly_cooked = ensure_cooked_assets_for_res_paths(
                        &root,
                        TargetProfile::Desktop,
                        std::slice::from_ref(&res_bg),
                    );
                    if let Some(rt) = rt_bg {
                        let mut reloaded_any = false;
                        for (cooked_res, bytes) in newly_cooked {
                            if cooked_res != res_bg {
                                rt.reload_cooked_asset(cooked_res, bytes);
                                reloaded_any = true;
                            }
                        }
                        if reloaded_any {
                            rt.reload_cooked_asset(res_bg, cooked);
                        }
                    }
                });
        }
        self.asset_preview_cache
            .retain(|k, _| k.res_path != res_path);
        self.start_background_cook(true);
        self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
        self.render_requested = true;
        self.last_activity_time = Instant::now();
        true
    }

    pub fn available_components(&self) -> Vec<AvailableComponent> {
        let val = build_available_components_json(&self.scene, &self.schema);
        serde_json::from_value(val).unwrap_or_default()
    }

    pub fn select_uid(&mut self, uid: u64) {
        self.scene.select(if uid != 0 { Some(uid) } else { None });
        if let Some(ref rt) = self.runtime {
            rt.set_selected_uid(if uid != 0 { Some(uid) } else { None });
        }
        self.render_requested = true;
        self.last_activity_time = Instant::now();
    }

    pub fn select_asset(&mut self, res_path: &str) {
        self.scene.select_asset(res_path);
        self.asset_preview_rev = self.asset_preview_rev.wrapping_add(1);
    }

    pub fn create_preset(&mut self, preset_id: i32) -> u64 {
        let preset = match preset_id {
            0 => NodePreset::Empty,
            1 => NodePreset::Cube,
            2 => NodePreset::Sphere,
            3 => NodePreset::Capsule,
            4 => NodePreset::Cylinder,
            5 => NodePreset::Plane,
            6 => NodePreset::Quad,
            7 => NodePreset::Sprite,
            8 => NodePreset::DirectionalLight,
            9 => NodePreset::Camera,
            10 => NodePreset::PointLight,
            11 => NodePreset::AreaLight,
            12 => NodePreset::LightProbeVolume,
            _ => NodePreset::Empty,
        };
        let parent = {
            let sel = self.scene.selected_uid();
            if sel != 0 { Some(sel) } else { None }
        };
        let uid = self.scene.create_preset(parent, preset).unwrap_or(0);
        if uid != 0 {
            let preset_name = match preset {
                NodePreset::Empty => "Empty",
                NodePreset::Cube => "Cube",
                NodePreset::Sphere => "Sphere",
                NodePreset::Capsule => "Capsule",
                NodePreset::Cylinder => "Cylinder",
                NodePreset::Plane => "Plane",
                NodePreset::Quad => "Quad",
                NodePreset::Sprite => "Sprite",
                NodePreset::DirectionalLight => "DirectionalLight",
                NodePreset::Camera => "Camera",
                NodePreset::PointLight => "PointLight",
                NodePreset::AreaLight => "AreaLight",
                NodePreset::LightProbeVolume => "LightProbeVolume",
            };
            self.telemetry.record_usage_count(
                "mercury.editor.preset.created",
                1,
                &[("preset", preset_name)],
            );
            self.render_requested = true;
            self.preview_requested = true;
        }
        uid
    }

    pub fn reparent_node(&mut self, uid: u64, new_parent_uid: u64, index: i32) -> bool {
        let idx = if index < 0 { None } else { Some(index as usize) };
        let ok = self.scene.reparent_node(uid, new_parent_uid, idx);
        if ok {
            self.render_requested = true;
        }
        ok
    }

    pub fn delete_selected(&mut self) {
        if self.scene.delete_selected() {
            self.render_requested = true;
            self.preview_requested = true;
        }
    }

    pub fn duplicate_selected(&mut self) {
        if self.scene.duplicate_selected().is_some() {
            self.render_requested = true;
            self.preview_requested = true;
        }
    }

    pub fn undo(&mut self) {
        if self.scene.undo().is_some() {
            self.render_requested = true;
            self.preview_requested = true;
        }
    }

    pub fn redo(&mut self) {
        if self.scene.redo().is_some() {
            self.render_requested = true;
            self.preview_requested = true;
        }
    }

    pub fn set_selected_name(&mut self, name: &str) {
        let uid = self.scene.selected_uid();
        if uid != 0 {
            self.scene.rename_node(uid, name);
        }
    }

    pub fn set_selected_tag(&mut self, tag: &str) {
        let uid = self.scene.selected_uid();
        if uid != 0 {
            self.scene.set_node_tag(uid, tag);
        }
    }

    pub fn set_selected_layer(&mut self, layer: i32) {
        let uid = self.scene.selected_uid();
        if uid != 0 {
            self.scene.set_node_layer(uid, layer);
        }
    }

    pub fn set_selected_active(&mut self, active: bool) {
        let uid = self.scene.selected_uid();
        if uid != 0 {
            self.scene.set_node_active(uid, active);
            self.render_requested = true;
        }
    }

    pub fn set_selected_transform(
        &mut self,
        pos: [f32; 3],
        rot: [f32; 3],
        scale: [f32; 3],
        coalesced: bool,
    ) {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return;
        }
        let prev_rev = self.scene.map_revision();
        if self.scene.set_node_transform(
            uid,
            Vec3::from_array(pos),
            Vec3::from_array(rot),
            Vec3::from_array(scale),
            coalesced,
        ) {
            self.push_fast_transform_delta(uid, prev_rev);
        }
    }

    /// Enqueues a coalesced fast-path `ApplySceneDelta(TransformDelta)` to the
    /// background runtime worker without blocking the UI thread.
    fn push_fast_transform_delta(&mut self, uid: u64, prev_rev: u64) {
        let map_already_synced = self.scene_synced_rev == prev_rev
            && self.scene_synced_path == self.scene.map_path();
        if map_already_synced
            && let Some(node) = self.scene.map().find_by_uid(uid)
            && let Some(ref rt) = self.runtime
        {
            let td = node_to_transform_delta(node);
            rt.push_transform_delta(td);
            self.scene_synced_rev = self.scene.map_revision();
            self.last_activity_time = Instant::now();
            return;
        }
        self.render_requested = true;
        self.preview_requested = true;
        self.last_activity_time = Instant::now();
    }

    pub fn commit_edit(&mut self) {
        self.scene.commit_edit();
    }

    pub fn set_component_value(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        value: Value,
        coalesced: bool,
    ) {
        let uid = self.scene.selected_uid();
        if uid != 0
            && self
                .scene
                .set_component_property(uid, comp_index, prop_name, value, coalesced)
        {
            self.render_requested = true;
            self.preview_requested = true;
        }
    }

    pub fn set_component_raw_value(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        raw_text: &str,
    ) -> bool {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return false;
        }
        let ok = set_component_raw_value(
            &mut self.scene,
            uid,
            comp_index,
            prop_name,
            raw_text,
            &self.schema,
            false,
        )
        .is_ok();
        if ok {
            self.render_requested = true;
            self.preview_requested = true;
        }
        ok
    }

    pub fn add_component(&mut self, comp_type: &str) -> bool {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return false;
        }
        let ok = self.scene.add_component(uid, comp_type);
        if ok {
            self.render_requested = true;
            self.preview_requested = true;
        }
        ok
    }

    pub fn remove_component(&mut self, comp_index: usize) -> bool {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return false;
        }
        let ok = self.scene.remove_component(uid, comp_index);
        if ok {
            self.render_requested = true;
            self.preview_requested = true;
        }
        ok
    }

    pub fn move_component(&mut self, from_index: usize, to_index: usize) -> bool {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return false;
        }
        self.scene.move_component(uid, from_index, to_index)
    }

    pub fn reset_component(&mut self, comp_index: usize) -> bool {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return false;
        }
        let ok = self.scene.reset_component_to_defaults(uid, comp_index);
        if ok {
            self.render_requested = true;
        }
        ok
    }

    pub fn reset_component_prop(&mut self, comp_index: usize, prop_name: &str) -> bool {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            return false;
        }
        let ok = self
            .scene
            .reset_component_property(uid, comp_index, prop_name);
        if ok {
            self.render_requested = true;
        }
        ok
    }

    // ----------------------------------------- Viewport & Camera & Gizmos ---

    pub fn viewport_set_size(&mut self, width: i32, height: i32) {
        let w = width.max(1) as u32;
        let h = height.max(1) as u32;
        if self.viewport_size == (w, h) {
            return;
        }
        self.viewport_size = (w, h);
        self.scene_view
            .camera
            .view
            .set_viewport_size(Vec2::new(w as f32, h as f32));
        if let Some(ref rt) = self.runtime {
            rt.resize_surface(SurfaceKind::MainViewport, w, h, 1.0);
        }
        self.push_main_camera_now(true);
        self.scene.request_view_redraw();
    }

    #[cfg(target_os = "macos")]
    pub fn acquire_macos_surface(
        &mut self,
        surface: SurfaceKind,
        last_frame_id: u64,
    ) -> Option<MacosSurfaceFrame> {
        let rt = self.runtime.as_ref()?;
        let frame = rt.latest_presented(surface)?;
        if frame.frame_id == 0 || frame.frame_id == last_frame_id {
            return None;
        }
        let pb = frame.pixel_buffer?;
        Some(MacosSurfaceFrame {
            width: frame.width,
            height: frame.height,
            frame_id: frame.frame_id,
            pixel_buffer: pb.0,
        })
    }

    pub fn copy_surface_bgra(
        &mut self,
        surface: SurfaceKind,
        last_frame_id: u64,
        label: String,
    ) -> Option<FramePixels> {
        let rt = self.runtime.as_ref()?;
        let frame = rt.latest_presented(surface)?;
        if frame.frame_id == 0 || frame.frame_id == last_frame_id {
            return None;
        }
        let bgra = frame.bgra?.as_ref().clone();
        Some(FramePixels {
            width: frame.width,
            height: frame.height,
            frame_id: frame.frame_id,
            bgra,
            label,
        })
    }

    pub fn ensure_preview_surface(&mut self, req_w: i32, req_h: i32) -> String {
        let w = req_w.max(64) as u32;
        let h = req_h.max(64) as u32;
        if self.preview_size != (w, h) {
            self.preview_size = (w, h);
            if let Some(ref rt) = self.runtime {
                rt.resize_surface(SurfaceKind::CameraPreview, w, h, 1.0);
            }
            self.preview_requested = true;
            self.last_activity_time = Instant::now();
        }
        self.active_camera_label()
    }

    fn find_active_scene_camera_uid(&self) -> Option<u64> {
        let sel = self.scene.selected_uid();
        if sel != 0
            && let Some(n) = self.scene.map().find_by_uid(sel)
            && n.find_component("Camera").is_some()
        {
            return Some(sel);
        }
        let mut found = None;
        self.scene.map().visit(&mut |n: &mercury_scene::map::MapNode| {
            if found.is_none() && n.active && n.find_component("Camera").is_some() {
                found = Some(n.uid);
            }
        });
        found
    }

    pub fn active_camera_label(&self) -> String {
        let Some(uid) = self.find_active_scene_camera_uid() else {
            return String::new();
        };
        self.scene
            .map()
            .find_by_uid(uid)
            .map(|n| n.name.clone())
            .unwrap_or_default()
    }

    pub fn frame_selected(&mut self) {
        let uid = self.scene.selected_uid();
        if uid == 0 {
            self.frame_map();
            return;
        }
        let bounds = self
            .cached_node_bounds
            .get(&uid)
            .map(|b| mercury_scene::scene_view::Aabb::new(b.world_min, b.world_max))
            .or_else(|| {
            let transforms = compute_world_transforms(&self.scene);
            transforms.get(&uid).map(|(p, _, s, _)| {
                let half = (s.abs() * 0.5).max(Vec3::splat(0.75));
                mercury_scene::scene_view::Aabb::new(*p - half, *p + half)
            })
        });
        if let Some(aabb) = bounds {
            self.scene_view.camera.smooth_focus_bounds(aabb, 12.0);
            self.push_main_camera_now(true);
            self.scene.request_view_redraw();
        }
    }

    pub fn frame_map(&mut self) {
        let bounds = scene_world_aabb(&self.scene, &self.cached_node_bounds);
        if self.scene_view.camera.view.view_2d {
            self.scene_view
                .camera
                .view
                .frame_map_2d(Vec2::ZERO, 10.0);
        } else {
            self.scene_view.camera.view.frame_map_3d(bounds);
        }
        self.push_main_camera_now(true);
        self.scene.request_view_redraw();
    }

    pub fn set_tool(&mut self, tool: i32) {
        self.scene_view.gizmo.tool = GizmoTool::from_ffi_index(tool);
        self.scene.request_view_redraw();
    }

    pub fn toggle_handle_space(&mut self) {
        self.scene_view.gizmo.toggle_space();
        self.scene.request_view_redraw();
    }

    pub fn toggle_view_2d(&mut self) {
        let next = !self.scene_view.camera.view.view_2d;
        self.scene_view.camera.view.set_view_2d(next);
        self.push_main_camera_now(true);
        self.scene.request_view_redraw();
    }

    pub fn viewport_mouse_down(&mut self, x: f32, y: f32, button: i32, alt_down: bool) {
        self.last_mouse_viewport = Vec2::new(x, y);
        if button != 0 || alt_down {
            return;
        }
        let mouse = Vec2::new(x, y);
        if let Some(target) = selected_gizmo_target(&self.scene)
            && let Some(handle) =
                self.scene_view
                    .gizmo
                    .hit_test_screen(mouse, &target, &self.scene_view.camera.view)
            && self.scene_view.gizmo.begin_drag(
                handle,
                mouse,
                target,
                &self.scene_view.camera.view,
            )
        {
            self.drag_node_uid = Some(self.scene.selected_uid());
            self.drag_active = true;
            self.scene.begin_edit(Some("gizmo_drag"));
            self.scene.request_view_redraw();
            self.last_activity_time = Instant::now();
            return;
        }

        // Non-blocking instant local picking backed by worker-synced `cached_node_bounds`
        // so clicking in the viewport never stalls the UI thread on IPC.
        let candidates = collect_pick_candidates(&self.scene, &self.cached_node_bounds);
        let picked = pick_node(
            mouse,
            &self.scene_view.camera.view,
            &candidates,
            self.scene_view.game_aspect,
        );
        self.select_uid(picked.unwrap_or(0));
    }

    pub fn viewport_mouse_drag(&mut self, x: f32, y: f32, ctrl_snap: bool) {
        self.last_mouse_viewport = Vec2::new(x, y);
        if !self.drag_active {
            return;
        }
        let Some(uid) = self.drag_node_uid else {
            return;
        };
        let prev_rev = self.scene.map_revision();
        if let Some(res) = self.scene_view.gizmo.update_drag(
            Vec2::new(x, y),
            ctrl_snap,
            &self.scene_view.camera.view,
        ) && self.scene.set_node_transform(
            uid,
            res.position,
            res.rotation_deg,
            res.scale,
            true,
        ) {
            self.push_fast_transform_delta(uid, prev_rev);
            self.scene.request_view_redraw();
        }
    }

    pub fn viewport_mouse_up(&mut self) {
        if self.drag_active {
            self.drag_active = false;
            self.drag_node_uid = None;
            let _ = self.scene_view.gizmo.end_drag();
            self.scene.commit_edit();
            self.scene.request_view_redraw();
            self.render_requested = true;
            self.last_activity_time = Instant::now();
        }
    }

    pub fn viewport_mouse_hover(
        &mut self,
        x: f32,
        y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) {
        self.last_mouse_viewport = Vec2::new(x, y);
        let prev = self.scene_view.gizmo.hovered_handle();
        let target = selected_gizmo_target(&self.scene);
        self.scene_view.gizmo.update_hover(
            Vec2::new(x, y),
            hovered,
            alt_down,
            right_down,
            target.as_ref(),
            &self.scene_view.camera.view,
        );
        if self.scene_view.gizmo.hovered_handle() != prev {
            self.scene.request_view_redraw();
        }
    }

    pub fn viewport_wheel(&mut self, wheel_steps: f32, x: f32, y: f32) {
        if self
            .scene_view
            .camera
            .zoom(wheel_steps, Vec2::new(x, y))
        {
            self.push_main_camera_now(true);
            self.scene.request_view_redraw();
        }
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
        if self.scene_view.camera.update_navigation(
            Vec2::new(dx, dy),
            left_down,
            right_down,
            middle_down,
            wasdqe_mask,
            shift_down,
            dt,
        ) {
            self.push_main_camera_now(true);
            self.scene.request_view_redraw();
        }
    }

    pub fn viewport_overlays(
        &mut self,
        mouse_x: f32,
        mouse_y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) -> OverlayBatch {
        let nodes = collect_scene_gizmo_nodes(&self.scene, &self.cached_node_bounds);
        let target = selected_gizmo_target(&self.scene);
        self.scene_view.build_overlays(
            &nodes,
            target.as_ref(),
            Vec2::new(mouse_x, mouse_y),
            hovered,
            alt_down,
            right_down,
        )
    }

    // --------------------------------------------------------- UI Builder ---

    pub fn ui_state(&self) -> UiBuilderState {
        let val = self.ui_builder.state_json();
        serde_json::from_value(val).unwrap_or_default()
    }

    pub fn ui_overlays(&mut self, vw: f32, vh: f32) -> OverlayBatch {
        if !self.ui_builder.is_open() {
            return OverlayBatch::new();
        }
        let origin = self.ui_builder.compute_canvas_origin([vw, vh]);
        let ui_batch = self.ui_builder.render_canvas_overlay(origin);
        ui_overlay_to_overlay_batch(&ui_batch)
    }

    #[allow(clippy::too_many_arguments)]
    pub fn ui_preview_pointer(
        &mut self,
        lx: f32,
        ly: f32,
        vw: f32,
        vh: f32,
        button: i32,
        action: i32,
        wheel_y: f32,
        wheel_x: f32,
    ) {
        if !self.ui_builder.is_open() {
            return;
        }
        let origin = self.ui_builder.compute_canvas_origin([vw, vh]);
        let pt = self.ui_builder.screen_to_canvas([lx, ly], origin);
        let kind = match action {
            0 => UiPointerKind::Move,
            1 => UiPointerKind::Down,
            2 => UiPointerKind::Up,
            3 => UiPointerKind::Wheel,
            _ => UiPointerKind::Leave,
        };
        let params = UiPreviewPointerParams {
            kind,
            x: pt[0],
            y: pt[1],
            button: Some(button),
            wheel_x: Some(wheel_x),
            wheel_y: Some(wheel_y),
            mods: None,
        };
        if let Some(ref rt) = self.runtime {
            rt.push_ui_pointer(params);
            self.last_activity_time = Instant::now();
        }
    }

    pub fn ui_preview_key(&mut self, key_code: i32, down: bool, mods: i32, ch: u32) {
        if !self.ui_builder.is_open() {
            return;
        }
        let params = UiPreviewKeyParams {
            key: key_code,
            mods: Some(mods),
            pressed: down,
            character: if ch != 0 { Some(ch) } else { None },
        };
        if let Some(ref rt) = self.runtime {
            rt.push_ui_key(params);
            self.last_activity_time = Instant::now();
        }
    }

    // ------------------------------------------------------- Input Actions ---

    pub fn input_state(&self) -> InputActionsState {
        let files = self.list_project_files("InputActions");
        let val = self.input_actions.to_state_json(&files);
        serde_json::from_value(val).unwrap_or_default()
    }

    pub fn input_set_as_project(&mut self) {
        self.input_actions.set_as_project_actions();
        let path = self.input_actions.path().to_string();
        if let Some(ref mut proj) = self.project
            && !path.is_empty()
        {
            let sec = if let Some(s) = proj.document_mut().find_mut("input") {
                s
            } else {
                proj.document_mut().add("input")
            };
            sec.properties.set("actions", Value::String(path));
            let _ = proj.save();
        }
    }

    // ------------------------------------------------------------ Animator ---

    pub fn anim_state(&self) -> AnimatorState {
        let files = self.list_project_files("Animator");
        let models = self.list_project_files("Model");
        let val = self.animator.to_state_json(&files, &models);
        serde_json::from_value(val).unwrap_or_default()
    }

    // ----------------------------------------------------------------- VCS ---

    pub fn vcs_state(&self) -> VcsState {
        let snap: VcsStateSnapshot = self
            .vcs
            .lock()
            .map(|v| v.state_snapshot())
            .unwrap_or_default();
        let val = serde_json::to_value(snap).unwrap_or_default();
        serde_json::from_value(val).unwrap_or_default()
    }

    pub fn list_checkpoints(&self) -> CheckpointListState {
        let snap: CheckpointListSnapshot = self
            .vcs
            .lock()
            .map(|v| v.list_checkpoints_snapshot())
            .unwrap_or_default();
        CheckpointListState {
            ok: snap.ok,
            supported: snap.supported,
            backend: snap.backend,
            checkpoints: snap
                .checkpoints
                .into_iter()
                .map(|c| CheckpointItem {
                    name: c.name,
                    ref_name: c.ref_name,
                    commit: c.commit,
                    date: c.date,
                    message: c.message,
                })
                .collect(),
            error: snap.error,
        }
    }

    pub fn create_checkpoint(&mut self, label: &str) -> CheckpointOpResult {
        let snap: CheckpointOpSnapshot = self
            .vcs
            .lock()
            .map(|mut v| v.create_checkpoint_snapshot(label))
            .unwrap_or_default();
        CheckpointOpResult {
            ok: snap.ok,
            checkpoint: snap.checkpoint.map(|c| CheckpointItem {
                name: c.name,
                ref_name: c.ref_name,
                commit: c.commit,
                date: c.date,
                message: c.message,
            }),
            ref_name: snap.ref_name,
            reloaded_map: false,
            error: snap.error,
        }
    }

    pub fn restore_checkpoint(&mut self, ref_name: &str) -> CheckpointOpResult {
        let snap: CheckpointOpSnapshot = self
            .vcs
            .lock()
            .map(|mut v| v.restore_checkpoint_snapshot(ref_name))
            .unwrap_or_default();
        let mut reloaded_map = false;
        if snap.ok {
            let map_path = self.scene.map_path().to_string();
            if !map_path.is_empty() {
                reloaded_map = self.open_map_res(&map_path);
            }
        }
        CheckpointOpResult {
            ok: snap.ok,
            checkpoint: snap.checkpoint.map(|c| CheckpointItem {
                name: c.name,
                ref_name: c.ref_name,
                commit: c.commit,
                date: c.date,
                message: c.message,
            }),
            ref_name: snap.ref_name,
            reloaded_map,
            error: snap.error,
        }
    }

    // --------------------------------------------------- Project Browser ----

    pub fn list_project_dir(&self, rel_dir: &str) -> Vec<ProjectDirEntry> {
        let Some(root) = self.project_root() else {
            return Vec::new();
        };
        let target = if rel_dir.is_empty() {
            root.to_path_buf()
        } else {
            root.join(rel_dir)
        };
        let Ok(rd) = fs::read_dir(&target) else {
            return Vec::new();
        };
        let mut entries = Vec::new();
        for entry in rd.flatten() {
            let name = entry.file_name().to_string_lossy().into_owned();
            if name.starts_with('.') || name == "build" || name == "target" {
                continue;
            }
            let path = entry.path();
            let is_dir = path.is_dir();
            let rel_path = if rel_dir.is_empty() {
                name.clone()
            } else {
                format!("{rel_dir}/{name}")
            };
            let res_path = format!("res://{rel_path}");
            let ext = if is_dir {
                String::new()
            } else {
                path.extension()
                    .and_then(|e| e.to_str())
                    .map(|e| format!(".{}", e.to_ascii_lowercase()))
                    .unwrap_or_default()
            };
            entries.push(ProjectDirEntry {
                name,
                rel_path,
                res_path,
                ext,
                is_dir,
            });
        }
        entries.sort_by(|a, b| {
            b.is_dir
                .cmp(&a.is_dir)
                .then_with(|| a.name.to_ascii_lowercase().cmp(&b.name.to_ascii_lowercase()))
        });
        entries
    }

    pub fn list_project_files(&self, asset_type: &str) -> Vec<String> {
        let Some(root) = self.project_root() else {
            return Vec::new();
        };
        let mut out = Vec::new();
        for entry in WalkDir::new(root)
            .into_iter()
            .filter_entry(|e| {
                if e.depth() == 0 {
                    return true;
                }
                let name = e.file_name().to_string_lossy();
                !name.starts_with('.') && name != "build" && name != "target"
            })
            .flatten()
        {
            if !entry.file_type().is_file() {
                continue;
            }
            let Ok(rel) = entry.path().strip_prefix(root) else {
                continue;
            };
            let rel_s = rel.to_string_lossy().replace('\\', "/");
            let ext = entry
                .path()
                .extension()
                .and_then(|e| e.to_str())
                .map(|e| format!(".{}", e.to_ascii_lowercase()))
                .unwrap_or_default();
            if matches_asset_type(&ext, asset_type, entry.path()) {
                out.push(format!("res://{rel_s}"));
            }
        }
        out.sort();
        out
    }

    pub fn search_project_files(&self, query: &str) -> Vec<ProjectDirEntry> {
        let Some(root) = self.project_root() else {
            return Vec::new();
        };
        let q = query.trim().to_ascii_lowercase();
        if q.is_empty() {
            return Vec::new();
        }
        let mut out = Vec::new();
        for entry in WalkDir::new(root)
            .into_iter()
            .filter_entry(|e| {
                if e.depth() == 0 {
                    return true;
                }
                let name = e.file_name().to_string_lossy();
                !name.starts_with('.') && name != "build" && name != "target"
            })
            .flatten()
        {
            if entry.depth() == 0 {
                continue;
            }
            let Ok(rel) = entry.path().strip_prefix(root) else {
                continue;
            };
            let rel_s = rel.to_string_lossy().replace('\\', "/");
            let name = entry.file_name().to_string_lossy().into_owned();
            if !rel_s.to_ascii_lowercase().contains(&q) {
                continue;
            }
            let is_dir = entry.file_type().is_dir();
            let ext = if is_dir {
                String::new()
            } else {
                entry
                    .path()
                    .extension()
                    .and_then(|e| e.to_str())
                    .map(|e| format!(".{}", e.to_ascii_lowercase()))
                    .unwrap_or_default()
            };
            out.push(ProjectDirEntry {
                name,
                rel_path: rel_s.clone(),
                res_path: format!("res://{rel_s}"),
                ext,
                is_dir,
            });
            if out.len() >= 200 {
                break;
            }
        }
        out
    }

    pub fn create_folder(&self, rel_dir: &str, name: &str) -> bool {
        let Some(root) = self.project_root() else {
            return false;
        };
        let clean = name.trim();
        if clean.is_empty() || clean.contains('/') || clean.contains('\\') || clean == ".." {
            return false;
        }
        let target = if rel_dir.is_empty() {
            root.join(clean)
        } else {
            root.join(rel_dir).join(clean)
        };
        fs::create_dir_all(target).is_ok()
    }

    pub fn create_asset_in_dir(&mut self, rel_dir: &str, asset_type: &str) {
        let Some(proj) = self.project.as_ref() else {
            return;
        };
        let dir = if rel_dir.is_empty() {
            proj.root().join(proj.layout().assets_dir)
        } else {
            proj.root().join(rel_dir)
        };
        let name = unique_stem(&dir, asset_type, "masset");
        let file = dir.join(format!("{name}.masset"));
        if let Err(err) = scaffold_create_asset(&file, asset_type, Some(&self.schema)) {
            self.console.error(format!("Create asset failed: {err}"));
        } else {
            self.telemetry.record_usage_count(
                "mercury.editor.asset.created",
                1,
                &[("asset_type", asset_type)],
            );
        }
    }

    pub fn create_ui_file_in_dir(&mut self, rel_dir: &str, kind: &str) {
        let Some(proj) = self.project.as_ref() else {
            return;
        };
        let dir = if rel_dir.is_empty() {
            proj.root().join(proj.layout().interface_dir)
        } else {
            proj.root().join(rel_dir)
        };
        let res = if kind.eq_ignore_ascii_case("uss") {
            let name = unique_stem(&dir, "Styles", "uss");
            create_uss(&dir.join(format!("{name}.uss")))
        } else {
            let name = unique_stem(&dir, "Panel", "uxml");
            create_uxml(&dir.join(format!("{name}.uxml")))
        };
        if let Err(err) = res {
            self.console.error(format!("Create UI file failed: {err}"));
        }
    }

    pub fn create_input_actions_in_dir(&mut self, rel_dir: &str) {
        let Some(proj) = self.project.as_ref() else {
            return;
        };
        let dir = if rel_dir.is_empty() {
            proj.root().join(proj.layout().input_dir)
        } else {
            proj.root().join(rel_dir)
        };
        let name = unique_stem(&dir, "actions", "minput");
        let file = dir.join(format!("{name}.minput"));
        if let Err(err) = create_input_actions(&file, proj.layout()) {
            self.console
                .error(format!("Create input actions failed: {err}"));
        }
    }

    pub fn create_animator_in_dir(&mut self, rel_dir: &str) {
        let Some(proj) = self.project.as_ref() else {
            return;
        };
        let dir = if rel_dir.is_empty() {
            proj.root().join(proj.layout().animations_dir)
        } else {
            proj.root().join(rel_dir)
        };
        let name = unique_stem(&dir, "Controller", "manim");
        let file = dir.join(format!("{name}.manim"));
        if let Err(err) = create_animator_controller(&file) {
            self.console.error(format!("Create animator failed: {err}"));
        }
    }

    pub fn create_script(&mut self, kind: i32, class_name: &str) -> bool {
        let Some(proj) = self.project.as_ref() else {
            return false;
        };
        let sk = match kind {
            1 => BuildScriptKind::CppSystem,
            _ => BuildScriptKind::CppBehaviour,
        };
        match scaffold_create_script(proj.root(), class_name, sk, proj.layout()) {
            Ok(source_path) => {
                let kind_name = match sk {
                    BuildScriptKind::CppSystem => "cpp_system",
                    _ => "cpp_behaviour",
                };
                self.telemetry.record_usage_count(
                    "mercury.editor.script.created",
                    1,
                    &[("script_kind", kind_name)],
                );
                self.console.info(format!(
                    "Created script {} ({})",
                    class_name,
                    source_path.display()
                ));
                if self.settings.open_script_after_create {
                    let s = source_path.to_string_lossy().into_owned();
                    self.open_in_external_editor(&s);
                }
                true
            }
            Err(err) => {
                self.console.error(format!("Create script failed: {err}"));
                false
            }
        }
    }

    pub fn delete_project_path(&mut self, rel_path: &str) -> bool {
        let Some(abs) = self.resolve_res(rel_path) else {
            return false;
        };
        let res = if abs.is_dir() {
            fs::remove_dir_all(&abs)
        } else {
            fs::remove_file(&abs)
        };
        if let Err(err) = res {
            self.console.error(format!("Delete failed: {err}"));
            return false;
        }
        true
    }

    pub fn import_model(&mut self, res_path: &str) {
        let tx = self
            .telemetry
            .start_transaction("editor.model.import", "asset.import");
        let name = Path::new(res_path)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("Model");
        let parent = {
            let sel = self.scene.selected_uid();
            if sel != 0 { Some(sel) } else { None }
        };
        if let Some(uid) = self.scene.create_node(parent, name) {
            let _ = self.scene.add_component(uid, "ModelRenderer");
            if let Some(node) = self.scene.map().find_by_uid(uid)
                && let Some(idx) = node
                    .components
                    .iter()
                    .position(|c| c.type_name == "ModelRenderer")
            {
                let _ = self.scene.set_component_property(
                    uid,
                    idx,
                    "model",
                    Value::ResourceRef(res_path.to_string()),
                    false,
                );
            }
            self.select_uid(uid);
            self.render_requested = true;
            if let Some(tx) = tx {
                tx.set_data("part_count", serde_json::json!(1));
                tx.set_status(SpanStatus::Ok);
                tx.finish();
            }
            self.telemetry
                .record_usage_count("mercury.editor.model.imported", 1, &[]);
        } else if let Some(tx) = tx {
            tx.set_status(SpanStatus::Error);
            tx.finish();
        }
    }

    // --------------------------------------------------- Build / Play / GI ---

    pub fn toggle_play(&mut self) {
        if self.play_session.is_busy() {
            if let Some(active) = self.play_trace.take() {
                let native_str = if active.native_cpp { "true" } else { "false" };
                let incremental_str = if self.play_session.last_incremental() {
                    "true"
                } else {
                    "false"
                };
                if let Some(tx) = active.tx {
                    tx.set_tag("mode", active.mode);
                    tx.set_tag("native_cpp", native_str);
                    tx.set_tag("outcome", "cancelled");
                    tx.set_tag("incremental", incremental_str);
                    tx.set_status(SpanStatus::Cancelled);
                    tx.finish();
                }
                self.telemetry.record_usage_count(
                    "mercury.editor.play.invoked",
                    1,
                    &[
                        ("mode", active.mode),
                        ("native_cpp", native_str),
                        ("outcome", "cancelled"),
                        ("incremental", incremental_str),
                    ],
                );
            }
            self.play_session.stop();
            return;
        }
        let Some(proj) = self.project.clone() else {
            return;
        };
        if self.scene.is_dirty() {
            let _ = self.save_map();
        }
        let map = if self.scene.map_path().is_empty() {
            proj.main_map()
        } else {
            self.scene.map_path().to_string()
        };
        let mut opts = PlayStartOptions::for_map(map);
        if self.settings.show_metal_hud {
            opts.extra_env.push("MTL_HUD_ENABLED=1".to_string());
        }
        let trust = self.build_trust();
        let native_cpp = !proj.build_target().is_empty() || proj.root().join("CMakeLists.txt").is_file();
        let tx = self
            .telemetry
            .start_transaction("editor.play.session", "play.session");
        self.play_trace = Some(ActivePlayTrace {
            tx,
            mode: "play",
            native_cpp,
        });
        self.crashes
            .record_breadcrumb("Started Play session", Some(&self.telemetry));
        self.play_session.play(&proj, &trust, opts);
    }

    pub fn build_scripts(&mut self) {
        let Some(proj) = self.project.clone() else {
            return;
        };
        let trust = self.build_trust();
        let native_cpp = !proj.build_target().is_empty() || proj.root().join("CMakeLists.txt").is_file();
        let tx = self
            .telemetry
            .start_transaction("editor.play.build", "play.session");
        self.play_trace = Some(ActivePlayTrace {
            tx,
            mode: "build_only",
            native_cpp,
        });
        self.crashes
            .record_breadcrumb("Started script build", Some(&self.telemetry));
        self.play_session.build(&proj, &trust);
    }

    pub fn build_game(&mut self, output_dir: &str) -> bool {
        let mut cfg = self.get_build_config();
        if !output_dir.is_empty() {
            cfg.output_dir = output_dir.to_string();
        }
        self.build_game_config(&cfg).is_ok()
    }

    pub fn get_build_config(&self) -> BuildConfigData {
        let Some(ref proj) = self.project else {
            return BuildConfigData::default();
        };
        let trust = self.build_trust();
        let snap: BuildConfigSnapshot =
            build_config_snapshot(proj, &trust, self.release_build.is_busy());
        let val = serde_json::to_value(snap).unwrap_or_default();
        serde_json::from_value(val).unwrap_or_default()
    }

    pub fn build_game_config(&mut self, cfg: &BuildConfigData) -> Result<(), String> {
        if self.project.is_none() {
            return Err("No project is open.".into());
        }
        if self.release_build.is_busy() {
            return Err("A release build is already running.".into());
        }
        let trimmed_dsn = cfg.game_sentry_dsn.trim();
        if !trimmed_dsn.is_empty() && !is_valid_dsn(trimmed_dsn) {
            return Err(
                "Invalid Sentry DSN (expected https://<key>@<host>/<project_id> or empty).".into(),
            );
        }
        if let Some(ref mut proj) = self.project {
            let sec = if let Some(s) = proj.document_mut().find_mut("crash_reporting") {
                s
            } else {
                proj.document_mut().add("crash_reporting")
            };
            sec.properties
                .set("enabled", Value::Bool(cfg.game_crash_reporting));
            sec.properties
                .set("sentry_dsn", Value::String(trimmed_dsn.to_owned()));
            let _ = proj.save();
        }
        let Some(proj) = self.project.clone() else {
            return Err("No project is open.".into());
        };
        let target = ReleaseTarget::from_slug(&cfg.target);
        let out_dir = if cfg.output_dir.trim().is_empty() {
            PathBuf::from(default_output(&proj, target))
        } else {
            PathBuf::from(&cfg.output_dir)
        };
        let opts = ReleaseBuildOptions {
            target,
            max_archive_bytes: (cfg.pack_size_mb.max(16) as u64) * 1024 * 1024,
            compression: compression_from_name(&cfg.pack_compression),
            pack_all_files: cfg.pack_all_files,
            create_archive: cfg.create_archive,
            ..ReleaseBuildOptions::default()
        };
        let trust = self.build_trust();
        let native_cpp = proj.root().join("CMakeLists.txt").is_file();
        let tx = self
            .telemetry
            .start_transaction("editor.build.release", "build.release");
        self.release_trace = Some(ActiveReleaseTrace {
            tx,
            target: cfg.target.clone(),
            compression: cfg.pack_compression.clone(),
            pack_all_files: cfg.pack_all_files,
            create_archive: cfg.create_archive,
            native_cpp,
        });
        self.crashes
            .record_breadcrumb("Started release build", Some(&self.telemetry));
        self.release_build.start(&proj, &out_dir, opts, &trust);
        Ok(())
    }

    pub fn bake_scene_gi(&mut self) -> Result<String, String> {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return Err("No project is open.".into());
        };
        let map_path = self.scene.map_path().to_string();
        if map_path.is_empty() {
            return Err("Save the map before baking scene GI.".into());
        }
        self.sync_scene_to_runtime();
        let save_res = map_path
            .strip_suffix(".mmap")
            .map(|s| format!("{s}.mgi"))
            .unwrap_or_else(|| format!("{map_path}.mgi"));
        let save_abs = self
            .resolve_res(&save_res)
            .ok_or_else(|| format!("Invalid GI save path: {save_res}"))?;

        let Some(rt) = self.runtime.clone() else {
            return Err("Runtime worker is not running.".into());
        };
        let params = BakeLightProbesParams {
            save_path: Some(save_abs.to_string_lossy().into_owned()),
            ..BakeLightProbesParams::default()
        };
        let res = rt
            .bake_light_probes(params)
            .map_err(|e| format!("GI bake failed: {e}"))?;
        if !res.cooked_bytes.is_empty() {
            if let Some(parent) = save_abs.parent() {
                let _ = fs::create_dir_all(parent);
            }
            fs::write(&save_abs, &res.cooked_bytes)
                .map_err(|e| format!("Failed to write {}: {e}", save_abs.display()))?;
        }
        let _ = root;
        self.console.info(format!(
            "Baked scene GI: {} probes ({} bricks) -> {save_res}",
            res.probes_count, res.brick_count
        ));
        self.render_requested = true;
        Ok(save_res)
    }

    // --------------------------------------------------------- Audio / OS ---

    pub fn preview_audio_clip(&mut self, res_path: &str) {
        if let Some(ref rt) = self.runtime {
            rt.preview_audio_clip(res_path.to_string(), 1.0, false);
        }
    }

    pub fn stop_audio_preview(&mut self) {
        if let Some(ref rt) = self.runtime {
            rt.stop_audio_preview();
        }
    }

    pub fn open_project_in_ide(&mut self) -> bool {
        let Some(root) = self.project_root().map(Path::to_path_buf) else {
            return false;
        };
        let s = root.to_string_lossy().into_owned();
        self.open_in_external_editor(&s);
        true
    }

    pub fn open_in_external_editor(&self, path_str: &str) {
        let resolved = self
            .resolve_res(path_str)
            .unwrap_or_else(|| PathBuf::from(path_str));
        let editor = self.settings.external_editor.trim();
        if !editor.is_empty() {
            let _ = Command::new(editor).arg(&resolved).spawn();
        } else {
            open_path_in_os(&resolved, false);
        }
    }

    pub fn reveal_in_os(&self, rel_path: &str) {
        let resolved = self
            .resolve_res(rel_path)
            .unwrap_or_else(|| PathBuf::from(rel_path));
        open_path_in_os(&resolved, true);
    }

    pub fn console_open_script_location(&self, line_text: &str) -> bool {
        let Some(loc) = Console::find_script_location(line_text) else {
            return false;
        };
        let target = if Path::new(&loc.path).is_absolute() {
            PathBuf::from(&loc.path)
        } else if let Some(root) = self.project_root() {
            root.join(&loc.path)
        } else {
            PathBuf::from(&loc.path)
        };
        if !target.exists() {
            return false;
        }
        let s = target.to_string_lossy().into_owned();
        self.open_in_external_editor(&s);
        true
    }

    // ----------------------------- Dialogs: Prefs / About / Updates / etc. ---

    pub fn get_preferences(&self) -> PreferencesData {
        let upd = load_updater_state(None);
        let game_dsn = self
            .project
            .as_ref()
            .map(|p| p.crash_reporting_sentry_dsn())
            .unwrap_or_default();
        let ctx = PreferencesSnapshotContext {
            rpc_running: self.rpc_running,
            rpc_url: &self.rpc_url,
            rpc_error: &self.rpc_error,
            updater: &upd,
            has_project: self.has_project(),
            game_crash_reporting: self
                .project
                .as_ref()
                .map(|p| p.crash_reporting_enabled())
                .unwrap_or(false),
            game_sentry_dsn: &game_dsn,
        };
        let val = self.settings.to_preferences_json(&ctx);
        let mut prefs: PreferencesData = serde_json::from_value(val).unwrap_or_default();
        prefs.current_privacy_policy_version = CURRENT_PRIVACY_POLICY_VERSION;
        prefs.privacy_policy_url = PRIVACY_POLICY_URL.to_string();
        prefs.sentry_disabled_by_env = crate::backend::telemetry::is_disabled_by_env();
        prefs
    }

    pub fn save_preferences(&mut self, prefs: &PreferencesData) -> Result<(), String> {
        let trimmed_dsn = prefs.game_sentry_dsn.trim();
        if self.project.is_some() && !trimmed_dsn.is_empty() && !is_valid_dsn(trimmed_dsn) {
            return Err(
                "Invalid Sentry DSN (expected https://<key>@<host>/<project_id> or empty).".into(),
            );
        }
        let old_rpc = (
            self.settings.rpc_enabled,
            self.settings.rpc_port,
            self.settings.rpc_ephemeral,
            self.settings.rpc_allow_edits,
        );
        let patch = serde_json::to_value(prefs).map_err(|e| e.to_string())?;
        self.settings.apply_preferences_json(&patch)?;
        let _ = self.settings.save();
        self.sync_vcs_settings();

        if let Some(ref mut proj) = self.project {
            let sec = if let Some(s) = proj.document_mut().find_mut("crash_reporting") {
                s
            } else {
                proj.document_mut().add("crash_reporting")
            };
            sec.properties
                .set("enabled", Value::Bool(prefs.game_crash_reporting));
            sec.properties
                .set("sentry_dsn", Value::String(trimmed_dsn.to_owned()));
            let _ = proj.save();
        }

        self.telemetry.apply_settings_preferences(
            self.settings.raw_telemetry_preferences(),
            self.settings.privacy_policy_version,
        );
        if let Some(ref rt) = self.runtime {
            rt.set_telemetry_crash_reports(self.telemetry.crash_reports_enabled());
        }

        if let Some(ref consent) = self.rpc_consent {
            consent.set_require_client_approval(self.settings.rpc_require_client_approval);
            consent.set_review_agent_edits(self.settings.rpc_review_edits);
            consent.set_review_timeout_secs(self.settings.rpc_review_timeout_secs.max(10) as u64);
        }

        let new_rpc = (
            self.settings.rpc_enabled,
            self.settings.rpc_port,
            self.settings.rpc_ephemeral,
            self.settings.rpc_allow_edits,
        );
        if new_rpc != old_rpc {
            self.pending_rpc_restart = true;
        }
        Ok(())
    }

    pub fn record_panel_opened(&self, panel: &str, mode: &str) {
        self.telemetry.record_usage_count(
            "mercury.editor.panel.opened",
            1,
            &[("panel", panel), ("mode", mode)],
        );
    }

    pub fn record_tool_opened(&self, tool: &str) {
        self.telemetry
            .record_usage_count("mercury.editor.tool.opened", 1, &[("tool", tool)]);
    }

    pub fn get_about(&self) -> AboutData {
        let snap = about_snapshot();
        AboutData {
            version: snap.version,
            tag: snap.tag,
            commit: snap.commit,
            build_type: snap.build_type,
            display: snap.display,
            clipboard: snap.clipboard,
            license: snap.license,
            credits: snap
                .credits
                .into_iter()
                .map(|c| ThirdPartyCreditItem {
                    name: c.name,
                    license: c.license,
                    notice: c.notice,
                })
                .collect(),
        }
    }

    pub fn get_updater_state(&self) -> UpdaterStateData {
        let snap = updater_state_snapshot(
            &UpdaterSettings {
                auto_check_updates: self.settings.auto_check_updates,
                update_channel: self.settings.update_channel.clone(),
                update_check_interval_hours: self.settings.update_check_interval_hours,
            },
            None,
        );
        UpdaterStateData {
            loaded: snap.loaded,
            has_cli: snap.has_cli,
            channel: snap.channel,
            current_version: snap.current_version,
            latest_version: snap.latest_version,
            latest_tag: snap.latest_tag,
            last_checked_at: snap.last_checked_at,
            release_url: snap.release_url,
            release_notes: snap.release_notes,
            editor_update_available: snap.editor_update_available,
            last_error: snap.last_error,
        }
    }

    pub fn launch_update_check(&self) -> Result<(), String> {
        launch_update_check(&UpdaterSettings {
            auto_check_updates: self.settings.auto_check_updates,
            update_channel: self.settings.update_channel.clone(),
            update_check_interval_hours: self.settings.update_check_interval_hours,
        })
    }

    pub fn launch_update_and_relaunch(&self) -> Result<(), String> {
        let exe = std::env::current_exe().ok();
        launch_editor_update_and_relaunch(
            &UpdaterSettings {
                auto_check_updates: self.settings.auto_check_updates,
                update_channel: self.settings.update_channel.clone(),
                update_check_interval_hours: self.settings.update_check_interval_hours,
            },
            exe.as_deref(),
        )
    }

    pub fn get_crash_reports(&self) -> CrashReportsData {
        let reports = self
            .crashes
            .list_reports(50)
            .into_iter()
            .map(|r| CrashReportItem {
                filename: r.filename,
                timestamp: r.timestamp,
                reason: r.reason,
                full_text: r.full_text,
                unread: r.unread,
            })
            .collect();
        CrashReportsData {
            dir: self.crashes.crash_dir().to_string_lossy().into_owned(),
            reports,
        }
    }

    pub fn get_project_trust(&mut self) -> ProjectTrustData {
        let Some(ref proj) = self.project else {
            return ProjectTrustData::default();
        };
        let root = proj.root().to_path_buf();
        ProjectTrustData {
            has_project: true,
            project_name: proj.name(),
            project_root: root.to_string_lossy().into_owned(),
            has_decision: self.settings.has_project_trust_decision(&root),
            trusted: self.settings.is_project_trusted(&root),
        }
    }

    pub fn set_project_trust(&mut self, trusted: bool) -> Result<(), String> {
        let Some(ref proj) = self.project else {
            return Err("No project is open.".into());
        };
        let root = proj.root().to_path_buf();
        let trust = self.build_trust();
        let outcome = set_project_trust(&trust, &root, trusted);
        trust.set_project_trusted(&root, trusted);
        self.settings.trusted_projects = trust.trusted_projects();
        self.settings.distrusted_projects = trust.distrusted_projects();
        self.settings.set_project_trusted(&root, trusted);
        let _ = self.settings.save();
        self.sync_vcs_settings();
        if trusted && let Ok(mut vcs) = self.vcs.lock() {
            vcs.trust_project_and_refresh();
        }
        for msg in outcome.logs {
            self.console.info(msg.text);
        }
        Ok(())
    }

    pub fn get_migration_plan(
        &self,
        rewrite_cpp: bool,
        create_backup: bool,
    ) -> MigrationPlanData {
        let Some(ref proj) = self.project else {
            return MigrationPlanData::default();
        };
        let plan = plan_project_migration(
            proj.file(),
            &ProjectMigrationOptions {
                rewrite_cpp_sources: rewrite_cpp,
                create_backup,
                ..ProjectMigrationOptions::default()
            },
        );
        let snap = plan.to_snapshot();
        MigrationPlanData {
            has_project: true,
            from_version: snap.from_version,
            to_version: snap.to_version,
            already_up_to_date: snap.already_up_to_date,
            can_apply: snap.can_apply,
            steps: snap.steps,
            folder_moves: snap
                .folder_moves
                .into_iter()
                .map(|m| MigrationMoveItem {
                    from: m.from,
                    to: m.to,
                })
                .collect(),
            file_rewrites: snap
                .file_rewrites
                .into_iter()
                .map(|r| MigrationRewriteItem {
                    path: r.path,
                    count: r.count,
                    is_cpp: r.is_cpp,
                })
                .collect(),
            conflicts: snap.conflicts,
            warnings: snap.warnings,
        }
    }

    pub fn apply_migration(
        &mut self,
        rewrite_cpp: bool,
        create_backup: bool,
    ) -> Result<String, String> {
        let Some(ref mut proj) = self.project else {
            return Err("No project is open.".into());
        };
        let res = apply_project_migration(
            proj.file(),
            &ProjectMigrationOptions {
                rewrite_cpp_sources: rewrite_cpp,
                create_backup,
                ..ProjectMigrationOptions::default()
            },
        );
        if res.ok {
            let root = proj.root().to_path_buf();
            self.settings.clear_layout_migration_dismissal(&root);
            let _ = self.settings.save();
            Ok(format!(
                "Migrated cleanly ({} folders moved, {} files updated).",
                res.folders_moved, res.files_rewritten
            ))
        } else {
            Err(res.error)
        }
    }

    pub fn dismiss_migration(&mut self) {
        if let Some(ref proj) = self.project {
            let root = proj.root().to_path_buf();
            self.settings
                .dismiss_layout_migration(&root, LATEST_PROJECT_LAYOUT_VERSION);
            let _ = self.settings.save();
        }
    }

    // --------------------------------------------------- Profiler / Console ---

    pub fn console_lines(&self) -> Vec<ConsoleEntry> {
        self.console
            .snapshot_ui_entries()
            .into_iter()
            .map(|e| ConsoleEntry {
                level: e.level,
                source: e.source,
                text: e.text,
            })
            .collect()
    }

    pub fn prof_state(&self, selected_frame: u64) -> ProfilerState {
        let frames: Vec<ProfFrameSummary> = self
            .profiler_frames
            .iter()
            .map(|f| ProfFrameSummary {
                index: f.index,
                total_ms: f.total_ms,
            })
            .collect();
        let chosen = if selected_frame != 0 {
            self.profiler_frames
                .iter()
                .find(|f| f.index == selected_frame)
        } else {
            self.profiler_frames.back()
        };
        let (sel_idx, sel_ms, spans) = match chosen {
            Some(f) => (f.index, f.total_ms, f.spans.clone()),
            None => (0, 0.0, Vec::new()),
        };
        ProfilerState {
            recording: self.profiler_recording,
            selected_frame: sel_idx,
            selected_ms: sel_ms,
            frames,
            spans,
        }
    }

    // --------------------------------------------------- Activity & Consent ---

    pub fn activity_state(&self) -> ActivityState {
        let vcs_backend = self
            .vcs
            .lock()
            .ok()
            .and_then(|v| v.active().map(|b| b.display_name().to_string()))
            .unwrap_or_default();
        let checkpoints_supported = self
            .vcs
            .lock()
            .map(|v| v.list_checkpoints_snapshot().supported)
            .unwrap_or(false);
        let undo_depth = self.scene.undo_stack().undo_depth();
        let last_undo_source = self
            .scene
            .undo_stack()
            .last_undo_source()
            .unwrap_or("")
            .to_string();

        if let Some(ref act) = self.rpc_activity {
            let entries = act
                .entries(200)
                .into_iter()
                .map(|e| ActivityEntry {
                    seq: e.seq,
                    time: e.time,
                    client: e.client,
                    tool: e.tool,
                    args_summary: e.args_summary,
                    ok: e.ok,
                    mutating: e.mutating,
                    undo_depth_before: e.undo_depth_before,
                    undo_depth_after: e.undo_depth_after,
                })
                .collect();
            ActivityState {
                revision: act.revision(),
                agent_edit_count: act.agent_edit_count(),
                undo_depth,
                last_undo_source,
                checkpoints_supported,
                vcs_backend,
                entries,
            }
        } else {
            ActivityState {
                revision: 1,
                agent_edit_count: 0,
                undo_depth,
                last_undo_source,
                checkpoints_supported,
                vcs_backend,
                entries: Vec::new(),
            }
        }
    }

    pub fn revert_agent_session(&mut self, client: Option<&str>) -> RevertSessionResult {
        let res = self.scene.revert_client_session(client);
        if res.steps_reverted > 0 {
            self.render_requested = true;
            self.preview_requested = true;
        }
        RevertSessionResult {
            ok: res.ok,
            steps_reverted: res.steps_reverted,
            client: res.client,
            error: res.error.unwrap_or_default(),
        }
    }

    pub fn consent_state(&self) -> ConsentState {
        if let Some(ref consent) = self.rpc_consent {
            let pending_approvals = consent
                .pending_approvals()
                .into_iter()
                .map(|p| PendingApprovalItem {
                    id: p.id,
                    client: p.client,
                    first_tool: p.first_tool,
                    project_root: p.project_root,
                    created_at: p.created_at,
                    waiting_calls: p.waiting_calls,
                })
                .collect();
            let pending_reviews = consent
                .pending_reviews()
                .into_iter()
                .map(|r| PendingReviewItem {
                    id: r.id,
                    client: r.client,
                    tool: r.tool,
                    summary: r.summary,
                    diff_json: r.diff_json,
                    created_at: r.created_at,
                })
                .collect();
            let grants = consent
                .grants()
                .into_iter()
                .map(|g| ClientGrantItem {
                    client: g.client,
                    scope: scope_to_str(g.scope).to_string(),
                    review_edits: g.review_edits,
                })
                .collect();
            ConsentState {
                revision: consent.revision(),
                require_approval: consent.require_client_approval(),
                review_edits: consent.review_agent_edits(),
                review_timeout_secs: consent.review_timeout_secs() as i32,
                pending_approvals,
                pending_reviews,
                grants,
            }
        } else {
            ConsentState {
                revision: 1,
                require_approval: self.settings.rpc_require_client_approval,
                review_edits: self.settings.rpc_review_edits,
                review_timeout_secs: self.settings.rpc_review_timeout_secs,
                pending_approvals: Vec::new(),
                pending_reviews: Vec::new(),
                grants: Vec::new(),
            }
        }
    }

    pub fn resolve_client_approval(&mut self, client: &str, scope_str: &str) -> bool {
        let scope = parse_rpc_scope(scope_str);
        let project_key = mercury_rpc::canonical_project_key(self.project_root());
        if let Some(ref consent) = self.rpc_consent {
            consent.set_grant(&project_key, client, scope, None);
            let _ = consent.resolve_approval(client, scope);
        }
        if let Some(root) = self.project_root().map(Path::to_path_buf) {
            self.settings.set_rpc_client_grant(
                &root,
                client,
                rpc_scope_to_settings(scope),
                None,
            );
            let _ = self.settings.save();
        }
        true
    }

    pub fn resolve_edit_review(&mut self, review_id: u64, accepted: bool, note: &str) -> bool {
        if let Some(ref consent) = self.rpc_consent {
            consent.resolve_review(review_id, accepted, note)
        } else {
            false
        }
    }

    pub fn remove_client_grant(&mut self, client: &str) {
        let project_key = mercury_rpc::canonical_project_key(self.project_root());
        if let Some(ref consent) = self.rpc_consent {
            consent.revoke_grant(&project_key, client);
        }
        if let Some(root) = self.project_root().map(Path::to_path_buf) {
            self.settings.remove_rpc_client_grant(&root, client);
            let _ = self.settings.save();
        }
    }

    pub fn set_review_edits(&mut self, enabled: bool) {
        self.settings.rpc_review_edits = enabled;
        let _ = self.settings.save();
        if let Some(ref consent) = self.rpc_consent {
            consent.set_review_agent_edits(enabled);
        }
    }

    pub fn sync_consent_grants_from_settings(&self) {
        let Some(ref consent) = self.rpc_consent else {
            return;
        };
        consent.set_require_client_approval(self.settings.rpc_require_client_approval);
        consent.set_review_agent_edits(self.settings.rpc_review_edits);
        consent.set_approval_timeout_secs(self.settings.rpc_approval_timeout_secs.max(5) as u64);
        consent.set_review_timeout_secs(self.settings.rpc_review_timeout_secs.max(10) as u64);
        for g in &self.settings.rpc_client_grants {
            consent.set_grant(
                &g.project_root,
                &g.client,
                settings_scope_to_rpc(g.scope),
                g.review_edits,
            );
        }
    }
}

// --------------------------------------------------------------- Utilities ---

pub fn vcs_settings_from_editor(s: &EditorSettings) -> VcsSettings {
    VcsSettings {
        git_executable: s.git_executable.clone(),
        git_pull_rebase: s.git_pull_rebase,
        lore_executable: s.lore_executable.clone(),
        lore_server: s.lore_server.clone(),
        vcs_backend: s.vcs_backend.clone(),
        trusted_projects: s.trusted_projects.clone(),
    }
}

fn default_host_target_slug() -> &'static str {
    #[cfg(target_os = "macos")]
    {
        "macos"
    }
    #[cfg(target_os = "linux")]
    {
        "linux"
    }
    #[cfg(not(any(target_os = "macos", target_os = "linux")))]
    {
        "player"
    }
}

fn open_path_in_os(path: &Path, reveal: bool) {
    #[cfg(target_os = "macos")]
    {
        let mut cmd = Command::new("open");
        if reveal {
            cmd.arg("-R");
        }
        let _ = cmd.arg(path).spawn();
    }
    #[cfg(target_os = "linux")]
    {
        let target = if reveal && path.is_file() {
            path.parent().unwrap_or(path)
        } else {
            path
        };
        let _ = Command::new("xdg-open").arg(target).spawn();
    }
    #[cfg(target_os = "windows")]
    {
        if reveal {
            let _ = Command::new("explorer")
                .arg(format!("/select,{}", path.display()))
                .spawn();
        } else {
            let _ = Command::new("cmd")
                .args(["/C", "start", "", &path.to_string_lossy()])
                .spawn();
        }
    }
}

fn discover_example_projects() -> Vec<ProjectEntry> {
    let mut out = Vec::new();
    let mut seen = std::collections::HashSet::new();
    for dir in find_examples_dirs() {
        let Ok(rd) = fs::read_dir(&dir) else {
            continue;
        };
        for entry in rd.flatten() {
            let p = entry.path();
            if !p.is_dir() {
                continue;
            }
            if let Some(mproj) = mercury_rpc::backend::find_mproj_file(&p) {
                let s = mproj.to_string_lossy().into_owned();
                if seen.insert(s.clone()) {
                    let name = ProjectFile::load(&mproj)
                        .map(|pf| pf.name())
                        .unwrap_or_else(|_| {
                            p.file_name()
                                .and_then(|n| n.to_str())
                                .unwrap_or("Example")
                                .to_string()
                        });
                    out.push(ProjectEntry {
                        name,
                        path: s,
                        exists: true,
                    });
                }
            }
        }
    }
    out.sort_by_key(|a| a.name.to_ascii_lowercase());
    out
}

fn matches_asset_type(ext: &str, asset_type: &str, abs_path: &Path) -> bool {
    if asset_type.is_empty() || asset_type == "*" {
        return true;
    }
    match asset_type {
        "Map" => ext == ".mmap",
        "Prefab" => ext == ".mprefab",
        "Model" | "Mesh" => matches!(ext, ".glb" | ".gltf" | ".fbx" | ".obj"),
        "Texture" | "Image" | "Sprite" => matches!(
            ext,
            ".png" | ".jpg" | ".jpeg" | ".bmp" | ".tga" | ".hdr" | ".exr" | ".webp" | ".ktx2"
        ),
        "Audio" | "AudioClip" => matches!(ext, ".wav" | ".ogg" | ".mp3" | ".flac" | ".maudio"),
        "UI" | "Uxml" | "UiDocument" => ext == ".uxml",
        "Uss" | "StyleSheet" => ext == ".uss",
        "InputActions" => ext == ".minput",
        "Animator" | "AnimatorController" => ext == ".manim",
        "Material" | "PhysicsMaterial" | "DataAsset" => {
            if ext != ".masset" {
                return false;
            }
            if asset_type == "DataAsset" {
                return true;
            }
            if let Ok(text) = fs::read_to_string(abs_path)
                && let Ok(doc) = mercury_mtext::parse(&text)
                && let Some(sec) = doc.find("asset")
            {
                let ty = sec.properties.get_string("type", "");
                return ty.eq_ignore_ascii_case(asset_type);
            }
            false
        }
        other => {
            if ext == ".masset"
                && let Ok(text) = fs::read_to_string(abs_path)
                && let Ok(doc) = mercury_mtext::parse(&text)
                && let Some(sec) = doc.find("asset")
            {
                return sec
                    .properties
                    .get_string("type", "")
                    .eq_ignore_ascii_case(other);
            }
            ext.trim_start_matches('.').eq_ignore_ascii_case(other)
        }
    }
}

fn unique_stem(dir: &Path, base: &str, ext: &str) -> String {
    let clean_base = if base.is_empty() { "NewAsset" } else { base };
    if !dir.join(format!("{clean_base}.{ext}")).exists() {
        return clean_base.to_string();
    }
    for i in 2..1000 {
        let cand = format!("{clean_base}{i}");
        if !dir.join(format!("{cand}.{ext}")).exists() {
            return cand;
        }
    }
    format!("{clean_base}_new")
}

fn apply_worker_asset_meta(insp: &mut AssetInspector, meta: &JsonValue) {
    if let Some(v) = meta.get("meshes").and_then(JsonValue::as_i64) {
        insp.model_meshes = v as i32;
    }
    if let Some(v) = meta.get("vertices").and_then(JsonValue::as_u64) {
        insp.model_vertices = v;
    }
    if let Some(v) = meta.get("triangles").and_then(JsonValue::as_u64) {
        insp.model_triangles = v;
    }
    if let Some(v) = meta.get("materials").and_then(JsonValue::as_i64) {
        insp.model_materials = v as i32;
    }
    if let Some(v) = meta.get("nodes").and_then(JsonValue::as_i64) {
        insp.model_nodes = v as i32;
    }
    if let Some(v) = meta.get("skinned").and_then(JsonValue::as_bool) {
        insp.model_skinned = v;
    }
    if let Some(arr) = meta.get("material_names").and_then(JsonValue::as_array) {
        insp.model_material_names = arr
            .iter()
            .filter_map(JsonValue::as_str)
            .map(String::from)
            .collect();
    }
    if let Some(arr) = meta.get("animations").and_then(JsonValue::as_array) {
        insp.model_animations = arr.len() as i32;
        insp.model_animation_names = arr
            .iter()
            .filter_map(|item| {
                item.as_str()
                    .or_else(|| item.get("name").and_then(JsonValue::as_str))
            })
            .map(String::from)
            .collect();
    }
    if let Some(dur) = meta.get("duration").and_then(JsonValue::as_f64) {
        insp.audio_length = dur as f32;
    }
}

fn map_ipc_layout_rects(
    ui: &UiBuilder,
    ipc_rects: &[mercury_runtime_ipc::ElementLayoutRect],
) -> Vec<UiLayoutRect> {
    // Collect tree paths in pre-order to match element order from worker layout rects.
    let mut paths: Vec<Vec<usize>> = Vec::new();
    if let Some(doc) = ui.doc() {
        fn walk(
            children: &[mercury_scene::ui_builder::UiElement],
            prefix: &mut Vec<usize>,
            out: &mut Vec<Vec<usize>>,
        ) {
            for (i, child) in children.iter().enumerate() {
                prefix.push(i);
                out.push(prefix.clone());
                walk(&child.children, prefix, out);
                prefix.pop();
            }
        }
        let mut prefix = Vec::new();
        walk(&doc.root.children, &mut prefix, &mut paths);
    }

    ipc_rects
        .iter()
        .enumerate()
        .filter_map(|(idx, r)| {
            let path = paths.get(idx)?.clone();
            let is_abs = ui
                .node_at(&path)
                .map(|el| {
                    el.inline_declarations().iter().any(|d| {
                        d.property.eq_ignore_ascii_case("position")
                            && d.value.trim().eq_ignore_ascii_case("absolute")
                    })
                })
                .unwrap_or(false);
            Some(UiLayoutRect::from_bounds(
                path,
                UiRect::new(r.x, r.y, r.width, r.height),
                is_abs,
            ))
        })
        .collect()
}

pub fn parse_rpc_scope(s: &str) -> RpcConsentScope {
    match s.trim().to_ascii_lowercase().as_str() {
        "deny" => RpcConsentScope::Deny,
        "read_only" | "readonly" => RpcConsentScope::ReadOnly,
        "assets_and_scripts" => RpcConsentScope::AssetsAndScripts,
        "full" => RpcConsentScope::Full,
        _ => RpcConsentScope::ReadOnly,
    }
}

pub fn scope_to_str(s: RpcConsentScope) -> &'static str {
    match s {
        RpcConsentScope::Deny => "deny",
        RpcConsentScope::ReadOnly => "read_only",
        RpcConsentScope::AssetsAndScripts => "assets_and_scripts",
        RpcConsentScope::Full => "full",
    }
}

pub fn rpc_scope_to_settings(s: RpcConsentScope) -> SettingsRpcScope {
    match s {
        RpcConsentScope::Deny => SettingsRpcScope::Deny,
        RpcConsentScope::ReadOnly => SettingsRpcScope::ReadOnly,
        RpcConsentScope::AssetsAndScripts => SettingsRpcScope::AssetsAndScripts,
        RpcConsentScope::Full => SettingsRpcScope::Full,
    }
}

pub fn settings_scope_to_rpc(s: SettingsRpcScope) -> RpcConsentScope {
    match s {
        SettingsRpcScope::Deny => RpcConsentScope::Deny,
        SettingsRpcScope::ReadOnly => RpcConsentScope::ReadOnly,
        SettingsRpcScope::AssetsAndScripts => RpcConsentScope::AssetsAndScripts,
        SettingsRpcScope::Full => RpcConsentScope::Full,
    }
}

// Re-export helpers used by ffi.rs for sub-editor mutations.
pub fn parse_ui_path(csv: &str) -> Vec<usize> {
    parse_path_csv(csv)
}

pub fn ui_selection_element(csv: &str) -> UiBuilderSelection {
    let p = parse_path_csv(csv);
    if p.is_empty() {
        UiBuilderSelection::document()
    } else {
        UiBuilderSelection::element(p)
    }
}

pub fn input_action_type_from_id(id: i32) -> InputActionType {
    match id {
        1 => InputActionType::Value,
        2 => InputActionType::PassThrough,
        _ => InputActionType::Button,
    }
}

pub fn anim_param_type_from_id(id: i32) -> AnimatorParameterType {
    match id {
        1 => AnimatorParameterType::Int,
        2 => AnimatorParameterType::Bool,
        3 => AnimatorParameterType::Trigger,
        _ => AnimatorParameterType::Float,
    }
}

pub fn anim_cond_mode_from_id(id: i32) -> AnimatorConditionMode {
    match id {
        0 => AnimatorConditionMode::If,
        1 => AnimatorConditionMode::IfNot,
        2 => AnimatorConditionMode::Greater,
        3 => AnimatorConditionMode::Less,
        4 => AnimatorConditionMode::Equals,
        5 => AnimatorConditionMode::NotEqual,
        _ => AnimatorConditionMode::Greater,
    }
}

pub fn mtext_color_from_rgba(rgba: [f32; 4]) -> Value {
    Value::Color(Color {
        r: rgba[0],
        g: rgba[1],
        b: rgba[2],
        a: rgba[3],
    })
}

pub fn map_is_empty(map: &Map) -> bool {
    map.node_count() <= 1
}

#[allow(clippy::too_many_arguments)]
pub fn coerce_prop_value(
    scene: &mut EditorScene,
    uid: u64,
    comp_index: usize,
    prop_name: &str,
    val: &JsonValue,
    schema: &SchemaRegistry,
    project_root: Option<&Path>,
    coalesced: bool,
) -> bool {
    let ctx = PropertyContext {
        schema,
        project_root,
    };
    set_component_property_coerced(scene, uid, comp_index, prop_name, val, ctx, coalesced).is_ok()
}

pub fn default_rpc_token() -> String {
    let mut seed = Vec::new();
    seed.extend_from_slice(&std::process::id().to_le_bytes());
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or(Duration::ZERO)
        .as_nanos();
    seed.extend_from_slice(&now.to_le_bytes());
    let hash = blake3::hash(&seed);
    hex::encode(&hash.as_bytes()[..24])
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ffi::MercuryEngine;

    #[test]
    fn pure_rust_engine_project_scene_undo_and_overlays() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let mut engine = MercuryEngine::new(None, None).expect("engine init");
        assert!(!engine.has_project());

        let mproj = engine
            .create_project(tmp.path().to_str().unwrap(), "CutoverDemo", true)
            .expect("create_project");
        assert!(engine.has_project());
        assert!(mproj.ends_with(".mproj"));

        let snap = engine.state_snapshot();
        assert_eq!(snap.project_name, "CutoverDemo");
        assert!(snap.has_project);

        let before_count = engine.hierarchy().len();
        let cube_uid = engine.create_preset(1);
        assert_ne!(cube_uid, 0);
        assert_eq!(engine.hierarchy().len(), before_count + 1);

        engine.select_uid(cube_uid);
        engine.set_selected_name("HeroCube");
        engine.set_selected_transform([1.0, 2.0, 3.0], [0.0, 45.0, 0.0], [2.0, 2.0, 2.0], false);
        let insp = engine.inspector().expect("inspector for HeroCube");
        assert_eq!(insp.name, "HeroCube");
        assert_eq!(insp.position, [1.0, 2.0, 3.0]);

        // Undo / redo round-trip
        engine.undo();
        let after_undo = engine.inspector().expect("inspector after undo");
        assert_ne!(after_undo.position, [1.0, 2.0, 3.0]);
        engine.redo();
        let after_redo = engine.inspector().expect("inspector after redo");
        assert_eq!(after_redo.position, [1.0, 2.0, 3.0]);

        // Direct GPUI overlay batch generation (grid + gizmos + axis indicator)
        engine.viewport_set_size(800, 600);
        let overlays = engine.viewport_overlays(400.0, 300.0, true, false, false);
        assert!(
            !overlays.cmds.is_empty(),
            "viewport overlays should emit grid and gizmo commands"
        );

        // Save map cleanly
        assert!(engine.save_map());

        // Step frame (syncs scene to runtime worker if MERCURY_RUNTIME_HOST_BIN is present)
        engine.step_frame();
        let tick = engine.poll_tick_state().expect("tick state");
        assert_ne!(tick.flags & ME_TICK_FLAG_HAS_PROJECT, 0);

        engine.close_project();
        assert!(!engine.has_project());
    }

    #[test]
    fn pure_rust_engine_subeditors_ui_input_animator() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let mut engine = MercuryEngine::new(None, None).expect("engine init");
        engine
            .create_project(tmp.path().to_str().unwrap(), "SubEditorDemo", true)
            .expect("create_project");

        // UI Builder
        engine.create_ui_file("", "uxml");
        let ui_files = engine.list_project_files("UI");
        assert!(!ui_files.is_empty(), "expected created .uxml file");
        assert!(engine.ui_open(&ui_files[0]));
        engine.ui_add_element("Button", "");
        let ui_state = engine.ui_state();
        assert!(ui_state.open);
        assert!(!ui_state.hierarchy.is_empty());
        assert!(engine.ui_save());

        // Input Actions
        engine.create_input_actions_file("");
        let input_files = engine.list_project_files("InputActions");
        assert!(!input_files.is_empty(), "expected created .minput file");
        assert!(engine.input_open(&input_files[0]));
        let map_idx = engine.input_add_map("Gameplay");
        assert!(map_idx >= 0);
        let input_state = engine.input_state();
        assert!(input_state.open);
        assert!(input_state.maps.iter().any(|m| m == "Gameplay"));
        assert!(engine.input_save());

        // Animator
        engine.create_animator_file("");
        let anim_files = engine.list_project_files("Animator");
        assert!(!anim_files.is_empty(), "expected created .manim file");
        assert!(engine.anim_open(&anim_files[0]));
        let st_idx = engine.anim_add_state("Idle", 120.0, 140.0);
        assert!(st_idx >= 0);
        let anim_state = engine.anim_state();
        assert!(anim_state.open);
        assert!(anim_state.states.iter().any(|s| s.name == "Idle"));
        assert!(engine.anim_save());
    }

    #[test]
    fn pure_rust_engine_starts_grpc_rpc_server_and_reports_preferences() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let mut engine = MercuryEngine::new(None, None).expect("engine init");
        let prefs = engine.get_preferences();
        if prefs.rpc_enabled {
            assert!(
                prefs.rpc_running,
                "expected pure-Rust tonic gRPC server to start, err={}",
                prefs.rpc_error
            );
            assert!(prefs.rpc_url.starts_with("http://127.0.0.1:"));
        }
        let about = engine.get_about();
        assert!(!about.version.is_empty());
        assert!(!about.credits.is_empty());
    }

    #[test]
    fn open_project_without_cooked_cache_auto_cooks_and_syncs_runtime() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let mproj = scaffold_create_project(tmp.path(), "UncookedSpace", true)
            .expect("scaffold project");
        let proj_root = mproj.parent().expect("project root").to_path_buf();
        let cooked_dir = proj_root.join(".mercury").join("cooked").join("desktop");
        let _ = fs::remove_dir_all(proj_root.join(".mercury"));
        assert!(!cooked_dir.exists(), "precondition: no .mercury/cooked yet");

        let mut core = EngineCore::new(None, None);
        assert!(
            core.open_project(mproj.to_str().unwrap()),
            "open_project should succeed on an uncooked project"
        );

        // Immediate <1ms bootstrap cook guarantees `.mproj.mbin` exists before SetProjectRoot.
        assert!(
            cooked_dir.join("UncookedSpace.mproj.mbin").is_file(),
            "expected immediate cooked .mproj.mbin in {}",
            cooked_dir.display()
        );

        // Poll step_frame until background incremental cook finishes.
        let deadline = Instant::now() + Duration::from_secs(10);
        while core.cook_in_progress && Instant::now() < deadline {
            core.step_frame();
            thread::sleep(Duration::from_millis(10));
        }
        core.step_frame();
        assert!(
            !core.cook_in_progress,
            "background incremental cook should finish within timeout"
        );
        assert!(
            cooked_dir.join("manifest.json").is_file(),
            "expected cook manifest.json after auto-cook"
        );

        if let Some(rt) = core.runtime.clone() {
            assert!(
                rt.flush(Duration::from_secs(10)),
                "runtime worker flush timed out"
            );
            core.step_frame();
            assert!(
                rt.project_root_sent_count() >= 1,
                "expected SetProjectRoot to be sent to mercury_runtime_host"
            );
            assert!(
                rt.cooked_map_sent_count() >= 1,
                "expected LoadCookedMap to be sent to mercury_runtime_host"
            );
        }

        core.shutdown();
    }

    #[test]
    fn viewport_input_and_tick_are_non_blocking_and_coalesce_camera_updates() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let mproj = scaffold_create_project(tmp.path(), "PerfDemo", true)
            .expect("scaffold project");

        let mut core = EngineCore::new(None, None);
        assert!(core.open_project(mproj.to_str().unwrap()));
        core.viewport_set_size(640, 360);

        // Wait for initial worker connection + initial frame if runtime binary is present.
        if let Some(rt) = core.runtime.clone() {
            let deadline = Instant::now() + Duration::from_secs(10);
            while !rt.is_connected() && Instant::now() < deadline {
                thread::sleep(Duration::from_millis(5));
            }
            let _ = rt.flush(Duration::from_secs(5));
        }

        let submitted_before = core
            .runtime
            .as_ref()
            .map(|r| r.camera_stats().0)
            .unwrap_or(0);
        let sent_before = core
            .runtime
            .as_ref()
            .map(|r| r.camera_stats().1)
            .unwrap_or(0);

        // Hammer 300 rapid mouse camera drags + wheel + ticks on the UI thread.
        const ITERS: usize = 300;
        let t0 = Instant::now();
        for i in 0..ITERS {
            core.viewport_navigate(2.5, -1.0, false, true, false, 0, false, 0.008);
            if i % 10 == 0 {
                core.viewport_wheel(0.25, 320.0, 180.0);
            }
            if i % 5 == 0 {
                core.step_frame();
            }
        }
        let elapsed = t0.elapsed();
        let avg_ms = (elapsed.as_secs_f64() * 1000.0) / (ITERS as f64);
        assert!(
            avg_ms < 0.5,
            "UI-thread viewport navigation + tick must stay non-blocking (<0.5ms/op), got {avg_ms:.3}ms/op (total {elapsed:?})"
        );

        // Render-active flag must remain set during active interaction so GPUI
        // stays at high refresh rate instead of falling back to 16ms (60fps) sleep.
        let tick = core.poll_tick_state();
        assert_ne!(
            tick.flags & ME_TICK_FLAG_RENDER_ACTIVE,
            0,
            "ME_TICK_FLAG_RENDER_ACTIVE must remain active during viewport navigation"
        );

        if let Some(rt) = core.runtime.clone() {
            assert!(
                rt.flush(Duration::from_secs(10)),
                "runtime worker flush timed out after camera burst"
            );
            let (submitted_after, sent_after) = rt.camera_stats();
            let submitted_delta = submitted_after - submitted_before;
            let sent_delta = sent_after - sent_before;
            assert!(
                submitted_delta >= ITERS as u64,
                "expected at least {ITERS} camera updates submitted, got {submitted_delta}"
            );
            assert!(
                sent_delta < submitted_delta,
                "expected background mailbox to coalesce rapid camera updates (sent={sent_delta}, submitted={submitted_delta})"
            );
        }

        core.shutdown();
    }

    #[test]
    fn viewport_presents_macos_pixel_buffer_after_worker_frames() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let mproj = scaffold_create_project(tmp.path(), "SurfaceDemo", true)
            .expect("scaffold project");

        let mut core = EngineCore::new(None, None);
        let Some(rt) = core.runtime.clone() else {
            eprintln!("skipping viewport_presents_macos_pixel_buffer_after_worker_frames: mercury_runtime_host not found");
            return;
        };

        assert!(core.open_project(mproj.to_str().unwrap()));
        core.viewport_set_size(320, 240);
        core.create_preset(1); // Cube so scene has visible geometry
        core.sync_scene_to_runtime();
        core.frame_map();

        let deadline = Instant::now() + Duration::from_secs(10);
        while core.scene_frame_id == 0 && Instant::now() < deadline {
            core.step_frame();
            thread::sleep(Duration::from_millis(5));
        }
        assert!(
            core.scene_frame_id > 0,
            "expected background worker to present at least one MainViewport frame"
        );

        #[cfg(target_os = "macos")]
        {
            let surf = core
                .acquire_macos_surface(SurfaceKind::MainViewport, 0)
                .expect("expected Some(MacosSurfaceFrame) on macOS after worker frames arrive");
            assert!(surf.frame_id > 0);
            assert!(surf.width > 0 && surf.height > 0);

            // Triggering a resize must NOT drop the previously presented CVPixelBuffer
            // before the new generation renders its first frame (zero black flicker).
            core.viewport_set_size(400, 300);
            let still_valid = core
                .acquire_macos_surface(SurfaceKind::MainViewport, 0)
                .expect("expected retained CVPixelBuffer during resize transition");
            assert!(still_valid.frame_id >= surf.frame_id);

            assert!(rt.flush(Duration::from_secs(10)));
            core.step_frame();
            let resized = core
                .acquire_macos_surface(SurfaceKind::MainViewport, surf.frame_id)
                .expect("expected fresh CVPixelBuffer after resize flush");
            assert_eq!(resized.width, 400);
            assert_eq!(resized.height, 300);
        }

        #[cfg(not(target_os = "macos"))]
        {
            let _ = rt;
            let frame = core
                .copy_surface_bgra(SurfaceKind::MainViewport, 0, String::new())
                .expect("expected SHM BGRA frame");
            assert!(frame.frame_id > 0);
            assert!(!frame.bgra.is_empty());
        }

        core.shutdown();
    }

    #[test]
    fn open_uncooked_project_with_external_texture_and_ignored_dir_cooks_immediately() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let root = tmp.path().join("TexProj");
        fs::create_dir_all(root.join("Content/Maps")).unwrap();
        fs::create_dir_all(root.join("Content/Assets")).unwrap();
        fs::create_dir_all(root.join("textures/prototype")).unwrap();
        fs::create_dir_all(root.join("private/raw_pack")).unwrap();

        let mproj = root.join("texproj.mproj");
        fs::write(
            &mproj,
            "[project]\nformat = 2\n[project.props]\nname = \"TexProj\"\nmain_map = \"res://Content/Maps/main.mmap\"\n",
        )
        .unwrap();
        fs::write(root.join(".gitignore"), ".mercury/\nprivate/\nBuilds/\n").unwrap();
        fs::write(root.join("private/raw_pack/corrupt.png"), b"broken png").unwrap();

        // Write a vivid green 8x8 PNG into root `textures/prototype/green.png`
        let img = image::RgbaImage::from_fn(8, 8, |_, _| image::Rgba([15, 240, 20, 255]));
        let mut png_bytes = Vec::new();
        image::DynamicImage::ImageRgba8(img)
            .write_to(&mut std::io::Cursor::new(&mut png_bytes), image::ImageFormat::Png)
            .unwrap();
        fs::write(root.join("textures/prototype/green.png"), &png_bytes).unwrap();

        fs::write(
            root.join("Content/Assets/floor.masset"),
            "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\ncolor = { color = [1.0, 1.0, 1.0, 1.0] }\ntexture = { res = \"res://textures/prototype/green.png\" }\n",
        )
        .unwrap();
        fs::write(
            root.join("Content/Maps/main.mmap"),
            "[mmap]\nformat = 2\n[[ext_resource]]\nid = \"1\"\npath = \"res://Content/Assets/floor.masset\"\ntype = \"Material\"\n[[node]]\nname = \"Root\"\n[[node]]\nname = \"Ground\"\nparent = \".\"\n[[component]]\nnode = \"Ground\"\ntype = \"Transform\"\n[[component]]\nnode = \"Ground\"\ntype = \"MeshRenderer\"\n[component.props]\nmesh = \"cube\"\nmaterial = { ext = \"1\" }\n",
        )
        .unwrap();

        let mut core = EngineCore::new(None, None);
        let t_open = Instant::now();
        assert!(core.open_project(mproj.to_str().unwrap()));
        assert!(
            t_open.elapsed() < Duration::from_secs(2),
            "open_project must return promptly without blocking on texture/model cooking"
        );

        // Wait for async per-map pre-cook (runs off the UI thread).
        let precook_deadline = Instant::now() + Duration::from_secs(10);
        while core.map_precook_in_progress && Instant::now() < precook_deadline {
            core.step_frame();
            thread::sleep(Duration::from_millis(5));
        }
        assert!(
            !core.map_precook_in_progress,
            "per-map async pre-cook did not finish"
        );
        assert!(
            root.join(".mercury/cooked/desktop/Content/Assets/floor.masset.mbin")
                .is_file(),
            "expected active map's material to be pre-cooked asynchronously"
        );
        assert!(
            root.join(".mercury/cooked/desktop/textures/prototype/green.png.ktx2")
                .is_file(),
            "expected active map's external texture to be pre-cooked asynchronously"
        );

        // Wait for background cook to finish cleanly (skipping private/).
        let deadline = Instant::now() + Duration::from_secs(10);
        while core.cook_in_progress && Instant::now() < deadline {
            core.step_frame();
            thread::sleep(Duration::from_millis(10));
        }
        assert!(!core.cook_in_progress, "background cook did not finish");
        assert!(root.join(".mercury/cooked/desktop/manifest.json").is_file());
        assert!(!root.join(".mercury/cooked/desktop/private").exists());

        // Re-running background cook with quiet_when_noop=false when everything is cached
        // MUST log a completion message instead of leaving Console hanging.
        core.start_background_cook(false);
        let deadline2 = Instant::now() + Duration::from_secs(10);
        while core.cook_in_progress && Instant::now() < deadline2 {
            core.step_frame();
            thread::sleep(Duration::from_millis(10));
        }
        assert!(!core.cook_in_progress);
        let entries = core.console_lines();
        assert!(
            entries
                .iter()
                .any(|e| e.text.contains("Project assets up-to-date")),
            "expected completion log when 0 assets needed recooking"
        );

        core.shutdown();
    }

    #[test]
    fn switching_maps_clears_previous_geometry_and_handles_missing_models() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let root = tmp.path().join("MapSwitchProj");
        fs::create_dir_all(root.join("Content/Maps")).unwrap();

        let mproj = root.join("mapswitch.mproj");
        fs::write(
            &mproj,
            "[project]\nformat = 2\n[project.props]\nname = \"MapSwitchProj\"\nmain_map = \"res://Content/Maps/first.mmap\"\n",
        )
        .unwrap();
        // First map: bright red cube right in front of the camera on a black background.
        fs::write(
            root.join("Content/Maps/first.mmap"),
            "[mmap]\nformat = 2\n\
             [[node]]\nname = \"First\"\n\
             [[node]]\nname = \"Camera\"\nparent = \".\"\n\
             [[component]]\nnode = \"Camera\"\ntype = \"Transform\"\n[component.props]\nposition = { vec3 = [0.0, 0.0, 5.0] }\n\
             [[component]]\nnode = \"Camera\"\ntype = \"Camera\"\n[component.props]\nbackground = { color = [0.05, 0.05, 0.05, 1.0] }\nclear = \"color\"\n\
             [[node]]\nname = \"BigRedCube\"\nparent = \".\"\n\
             [[component]]\nnode = \"BigRedCube\"\ntype = \"Transform\"\n[component.props]\nscale = { vec3 = [4.0, 4.0, 4.0] }\n\
             [[component]]\nnode = \"BigRedCube\"\ntype = \"MeshRenderer\"\n[component.props]\nmesh = \"cube\"\ncolor = { color = [1.0, 0.05, 0.05, 1.0] }\n",
        )
        .unwrap();
        // Second map: missing model on a bright cyan background; must NOT retain First's BigRedCube.
        fs::write(
            root.join("Content/Maps/second.mmap"),
            "[mmap]\nformat = 2\n\
             [[node]]\nname = \"Second\"\n\
             [[node]]\nname = \"Camera\"\nparent = \".\"\n\
             [[component]]\nnode = \"Camera\"\ntype = \"Transform\"\n[component.props]\nposition = { vec3 = [0.0, 0.0, 5.0] }\n\
             [[component]]\nnode = \"Camera\"\ntype = \"Camera\"\n[component.props]\nbackground = { color = [0.1, 0.8, 0.9, 1.0] }\nclear = \"color\"\n\
             [[node]]\nname = \"MissingModel\"\nparent = \".\"\n\
             [[component]]\nnode = \"MissingModel\"\ntype = \"Transform\"\n\
             [[component]]\nnode = \"MissingModel\"\ntype = \"MeshRenderer\"\n[component.props]\nmesh = \"model\"\nmodel = { res = \"res://Content/Assets/does_not_exist.gltf\" }\n",
        )
        .unwrap();

        let mut core = EngineCore::new(None, None);
        let Some(rt) = core.runtime.clone() else {
            return;
        };
        assert!(core.open_project(mproj.to_str().unwrap()));
        core.viewport_set_size(256, 256);
        assert!(rt.flush(Duration::from_secs(10)));
        core.step_frame();

        let cap1 = rt
            .capture_viewport(mercury_runtime_ipc::CaptureViewportParams {
                width: Some(128),
                height: Some(128),
                camera_override: Some(mercury_runtime_ipc::SetCameraParams {
                    surface: Some(SurfaceKind::MainViewport),
                    position: Some([0.0, 0.0, 6.0]),
                    target: Some([0.0, 0.0, 0.0]),
                    ..Default::default()
                }),
                ..Default::default()
            })
            .expect("capture first map");
        let img1 = image::load_from_memory(&cap1.png_bytes)
            .expect("decode first png")
            .to_rgba8();
        let center1 = img1.get_pixel(64, 64);

        // Switch to second.mmap — must return fast and clear First's cube from the worker.
        let t_switch = Instant::now();
        assert!(core.open_map_res("res://Content/Maps/second.mmap"));
        assert!(
            t_switch.elapsed() < Duration::from_secs(2),
            "open_map_res must not block UI thread"
        );
        assert!(rt.flush(Duration::from_secs(10)));
        core.step_frame();

        let cap2 = rt
            .capture_viewport(mercury_runtime_ipc::CaptureViewportParams {
                width: Some(128),
                height: Some(128),
                camera_override: Some(mercury_runtime_ipc::SetCameraParams {
                    surface: Some(SurfaceKind::MainViewport),
                    position: Some([0.0, 0.0, 6.0]),
                    target: Some([0.0, 0.0, 0.0]),
                    ..Default::default()
                }),
                ..Default::default()
            })
            .expect("capture second map");
        let img2 = image::load_from_memory(&cap2.png_bytes)
            .expect("decode second png")
            .to_rgba8();
        let center2 = img2.get_pixel(64, 64);
        assert_ne!(
            center1.0, center2.0,
            "switching maps must replace rendered scene (first={:?}, second={:?})",
            center1.0, center2.0
        );
        // Center pixel of second map should be the cyan clear color (B > R), not First's red cube (R > B).
        assert!(
            center2.0[2] > center2.0[0],
            "expected second map's cyan background after clearing first map's red cube, got {:?}",
            center2.0
        );

        core.shutdown();
    }

    #[test]
    fn asset_inspector_and_preview_are_non_blocking() {
        let _cfg_env = crate::backend::settings::tests::ConfigEnvGuard::new();
        let tmp = tempfile::tempdir().expect("tempdir");
        let mproj = scaffold_create_project(tmp.path(), "AsyncPreviewDemo", true)
            .expect("scaffold project");
        let root = mproj.parent().unwrap().to_path_buf();
        fs::create_dir_all(root.join("Content/Assets")).unwrap();
        let mat_res = "res://Content/Assets/shiny.masset";
        fs::write(
            root.join("Content/Assets/shiny.masset"),
            "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\ncolor = { color = [0.2, 0.6, 0.9, 1.0] }\n",
        )
        .unwrap();

        let mut core = EngineCore::new(None, None);
        assert!(core.open_project(mproj.to_str().unwrap()));
        core.select_asset(mat_res);

        // First asset_preview_bgra call must return promptly (non-blocking) and kick off
        // background worker rendering if mercury_runtime_host is available.
        let t0 = Instant::now();
        let _initial = core.asset_preview_bgra(mat_res, 128, 128, 30.0, 20.0, 1.0);
        assert!(
            t0.elapsed() < Duration::from_millis(200),
            "asset_preview_bgra must not block UI thread"
        );

        if core.runtime.is_some() {
            let deadline = Instant::now() + Duration::from_secs(10);
            while core.asset_preview_inflight.is_some() && Instant::now() < deadline {
                core.step_frame();
                thread::sleep(Duration::from_millis(10));
            }
            assert!(
                core.asset_preview_inflight.is_none(),
                "background asset preview did not complete within timeout"
            );
            let cached = core.asset_preview_bgra(mat_res, 128, 128, 30.0, 20.0, 1.0);
            assert!(
                cached.is_some(),
                "expected cached AssetPreviewImage after background render completes"
            );
        }

        core.shutdown();
    }
}
