// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `tonic` gRPC server bridge (`RpcRuntime`) wiring `CoreUiHost`,
//! `BuildPlayHost`, and `SceneRuntimeHost` directly to `EngineCore` with ZERO
//! `LegacyToolFallback` and ZERO C++ FFI.

use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use glam::{Mat4, Vec3};
use mercury_build::{
    AssertionSpec, BuildStage, HotReloadScriptRequest, InspectRuntimeEntityRequest,
    LiveOverridesAction, PendingPlayIpc, PlayRecordRequest, PlaySession, PlayStartOptions,
    PlayState, PlayStepRequest, ProfileSimRequest, ProjectFile, ProjectTrust, ReleaseBuildOptions,
    ReleaseTarget, ScriptKind, TestGameplayRequest, compression_from_name, create_script,
    default_output, ensure_project_build_dir, get_editor_version_info, project_executable,
    sdk_cmake_dir,
};
use mercury_cook::tier2::uss::cook_uss;
use mercury_cook::tier2::uxml::cook_uxml;
use mercury_rpc::backend::{
    BuildPlayHost, CallContext, ConsoleEntryData, ConsoleLevel as RpcConsoleLevel,
    ConsolePage as RpcConsolePage, ConsoleSource as RpcConsoleSource, CoreUiHost, ProjectSnapshot,
    RpcHost, SceneRuntimeHost, ToolFuture, ToolImage, ToolOutput,
};
use mercury_rpc::tools::assets::inspect_asset_local;
use mercury_rpc::tools::build_play::handle_play_logs_from_console;
use mercury_rpc::{RpcServer, RpcToolRouter, ServerConfig, instances_dir};
use mercury_runtime_ipc::{
    BakeLightProbesParams, CaptureViewportParams, LoadCookedUiParams, RenderAssetPreviewParams,
    SetCameraParams,
};
use mercury_scene::scene_ops::{
    EditorStateMeta, RaycastHit, SceneToolContext, SpatialNodeBounds, SpatialQueryProvider,
    dispatch_scene_tool, is_scene_tool as is_scene_authoring_tool,
};
use mercury_scene::scene_view::NodeWorldBounds;
use mercury_schema::SchemaRegistry;
use mercury_vcs::VcsManager;
use serde_json::{Value as JsonValue, json};

use crate::backend::console::{ConsoleLevel, ConsoleSource};
use crate::backend::engine::{EngineCore, default_rpc_token};
use crate::backend::runtime_bridge::{
    compute_world_transforms, find_examples_index_path, find_sdk_include_dirs,
    ipc_bounds_to_node_world_bounds,
};
use crate::backend::runtime_worker::RuntimeWorker;
use crate::backend::telemetry::{SpanStatus, TelemetryManager, TelemetrySpanHandle};

type ActiveTxHolder = Arc<Mutex<Option<Box<dyn TelemetrySpanHandle>>>>;

tokio::task_local! {
    static ACTIVE_RPC_TX: ActiveTxHolder;
}

const RPC_STALL_WARN_THRESHOLD: Duration = Duration::from_secs(1);

fn start_child_span(
    parent_tx: Option<&ActiveTxHolder>,
    op: &str,
    description: &str,
) -> Option<Box<dyn TelemetrySpanHandle>> {
    let holder = parent_tx?;
    let guard = holder.lock().unwrap_or_else(|e| e.into_inner());
    guard.as_ref()?.start_child(op, description)
}

fn set_tx_tag(parent_tx: Option<&ActiveTxHolder>, key: &str, value: &str) {
    if let Some(holder) = parent_tx {
        let guard = holder.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(tx) = guard.as_ref() {
            tx.set_tag(key, value);
        }
    }
}

fn lock_core_instrumented<'a>(
    core_arc: &'a Arc<Mutex<EngineCore>>,
    tool: &str,
    parent_tx: Option<&ActiveTxHolder>,
) -> std::sync::MutexGuard<'a, EngineCore> {
    let t0 = Instant::now();
    let guard = core_arc.lock().unwrap_or_else(|e| e.into_inner());
    let wait = t0.elapsed();
    if wait >= RPC_STALL_WARN_THRESHOLD {
        let wait_ms = wait.as_millis() as u64;
        if let Some(span) = start_child_span(
            parent_tx,
            "rpc.lock_stall",
            &format!("{tool} waited {wait_ms}ms for EngineCore mutex"),
        ) {
            span.set_tag("tool", tool);
            span.set_data("wait_ms", json!(wait_ms));
            span.set_status(SpanStatus::Error);
            span.finish();
        }
        guard.console.warn(format!(
            "RPC '{tool}' waited {wait_ms}ms for EngineCore lock (>1s stall)"
        ));
        guard.telemetry.record_usage_count(
            "mercury.editor.rpc.lock_stall",
            1,
            &[("tool", tool)],
        );
    }
    guard
}

fn record_play_invoked_telemetry(
    telemetry: &TelemetryManager,
    parent_tx: Option<&ActiveTxHolder>,
    mode: &str,
    native_cpp: bool,
    outcome: &str,
    incremental: bool,
    failed_stage: Option<BuildStage>,
) {
    let native_str = if native_cpp { "true" } else { "false" };
    let incremental_str = if incremental { "true" } else { "false" };
    set_tx_tag(parent_tx, "mode", mode);
    set_tx_tag(parent_tx, "native_cpp", native_str);
    set_tx_tag(parent_tx, "outcome", outcome);
    set_tx_tag(parent_tx, "incremental", incremental_str);
    if let Some(stage) = failed_stage {
        set_tx_tag(parent_tx, "failed_stage", stage.as_str());
    }
    let mut attrs: Vec<(&str, &str)> = vec![
        ("mode", mode),
        ("native_cpp", native_str),
        ("outcome", outcome),
        ("incremental", incremental_str),
    ];
    if let Some(stage) = failed_stage {
        attrs.push(("failed_stage", stage.as_str()));
    }
    telemetry.record_usage_count("mercury.editor.play.invoked", 1, &attrs);
}

struct InstrumentedRpcHost {
    inner: Arc<RpcToolRouter>,
    telemetry: Arc<TelemetryManager>,
}

impl RpcHost for InstrumentedRpcHost {
    fn invoke<'a>(
        &'a self,
        ctx: CallContext,
        tool: &'a str,
        args_json: &'a str,
    ) -> ToolFuture<'a> {
        let inner = Arc::clone(&self.inner);
        let telemetry = Arc::clone(&self.telemetry);
        let tool_name = tool.to_owned();
        let args = args_json.to_owned();
        Box::pin(async move {
            let started = Instant::now();
            let tx_holder: ActiveTxHolder =
                Arc::new(Mutex::new(telemetry.start_transaction(&tool_name, "rpc.tool")));
            let out = ACTIVE_RPC_TX
                .scope(Arc::clone(&tx_holder), inner.invoke(ctx, &tool_name, &args))
                .await;
            let elapsed = started.elapsed();
            let ok_str = if out.ok { "true" } else { "false" };
            let stalled = tool_name == "get_editor_state" && elapsed >= RPC_STALL_WARN_THRESHOLD;
            if let Some(tx) = tx_holder.lock().unwrap_or_else(|e| e.into_inner()).take() {
                if stalled {
                    let elapsed_ms = elapsed.as_millis() as u64;
                    if let Some(span) = tx.start_child(
                        "rpc.stall",
                        &format!("get_editor_state exceeded 1s threshold ({elapsed_ms}ms)"),
                    ) {
                        span.set_tag("tool", "get_editor_state");
                        span.set_data("elapsed_ms", json!(elapsed_ms));
                        span.set_status(SpanStatus::Error);
                        span.finish();
                    }
                    tx.set_tag("stalled", "true");
                    telemetry.add_breadcrumb(
                        "rpc.stall",
                        &format!("get_editor_state stalled for {elapsed_ms}ms"),
                    );
                    telemetry.record_usage_count(
                        "mercury.editor.rpc.stall",
                        1,
                        &[("tool", "get_editor_state")],
                    );
                }
                tx.set_tag("tool", &tool_name);
                tx.set_tag("ok", ok_str);
                tx.set_status(if out.ok {
                    SpanStatus::Ok
                } else {
                    SpanStatus::Error
                });
                tx.finish();
            } else if stalled {
                let elapsed_ms = elapsed.as_millis() as u64;
                telemetry.add_breadcrumb(
                    "rpc.stall",
                    &format!("get_editor_state stalled for {elapsed_ms}ms"),
                );
                telemetry.record_usage_count(
                    "mercury.editor.rpc.stall",
                    1,
                    &[("tool", "get_editor_state")],
                );
            }
            telemetry.record_usage_count(
                "mercury.editor.rpc.tool",
                1,
                &[("tool", &tool_name), ("ok", ok_str)],
            );
            out
        })
    }

    fn undo_depth(&self) -> usize {
        self.inner.undo_depth()
    }

    fn project_root(&self) -> Option<PathBuf> {
        self.inner.project_root()
    }
}

/// Owns the background Tokio runtime and the active `mercury_rpc::RpcServer`.
pub struct RpcRuntime {
    rt: tokio::runtime::Runtime,
    server: Option<RpcServer>,
    core: Arc<Mutex<EngineCore>>,
}

impl RpcRuntime {
    pub fn new(core: Arc<Mutex<EngineCore>>) -> Self {
        let rt = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .thread_name("mercury-rpc")
            .enable_all()
            .build()
            .expect("failed to start Tokio runtime for Mercury RPC server");
        let mut this = Self {
            rt,
            server: None,
            core,
        };
        this.restart_from_settings();
        this
    }

    pub fn restart_from_settings(&mut self) {
        self.stop();

        let (enabled, port, ephemeral, read_only, proj_name, proj_root, token) = {
            let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
            g.pending_rpc_restart = false;
            if g.rpc_token.is_empty() {
                g.rpc_token = default_rpc_token();
            }
            let pn = g
                .project
                .as_ref()
                .map(|p| p.name())
                .unwrap_or_default();
            let pr = g
                .project
                .as_ref()
                .map(|p| p.root().to_string_lossy().into_owned())
                .unwrap_or_default();
            (
                g.settings.rpc_enabled,
                g.settings.rpc_port,
                g.settings.rpc_ephemeral,
                !g.settings.rpc_allow_edits,
                pn,
                pr,
                g.rpc_token.clone(),
            )
        };

        if !enabled {
            let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
            g.rpc_running = false;
            g.rpc_url.clear();
            g.rpc_error.clear();
            g.rpc_consent = None;
            g.rpc_activity = None;
            return;
        }

        let core_host = Arc::new(EditorCoreUiHost {
            core: self.core.clone(),
        });
        let build_host = Arc::new(EditorBuildPlayHost {
            core: self.core.clone(),
        });
        let scene_host = Arc::new(EditorSceneRuntimeHost {
            core: self.core.clone(),
        });

        let router = Arc::new(
            RpcToolRouter::new(core_host)
                .with_build_play(build_host)
                .with_scene(scene_host),
        );
        let telemetry = {
            let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
            Arc::clone(&g.telemetry)
        };
        let host: Arc<dyn RpcHost> = Arc::new(InstrumentedRpcHost {
            inner: router,
            telemetry,
        });

        let bind_port = if ephemeral {
            0
        } else {
            port.clamp(1024, 65535) as u16
        };
        let mut cfg = ServerConfig::new(token);
        cfg.port = bind_port;
        cfg.read_only = read_only;
        cfg.editor_version = get_editor_version_info().version;
        cfg.project_name = proj_name;
        cfg.project_root = proj_root;
        cfg.instances_dir = instances_dir().ok();

        match self.rt.block_on(RpcServer::start(cfg, host)) {
            Ok(srv) => {
                let url = srv.endpoint().to_string();
                let consent = srv.consent().clone();
                let activity = srv.activity().clone();
                {
                    let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
                    g.rpc_running = true;
                    g.rpc_url = url.clone();
                    g.rpc_error.clear();
                    g.rpc_consent = Some(consent);
                    g.rpc_activity = Some(activity);
                    g.sync_consent_grants_from_settings();
                    g.console.info(format!("Editor gRPC server listening on {url}"));
                }
                self.server = Some(srv);
            }
            Err(err) => {
                let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
                g.rpc_running = false;
                g.rpc_url.clear();
                g.rpc_error = err.to_string();
                g.console
                    .warn(format!("Failed to start Editor gRPC server: {err}"));
            }
        }
    }

    pub fn update_metadata(&self) {
        let Some(ref srv) = self.server else {
            return;
        };
        let (pn, pr, ro) = {
            let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
            let pn = g
                .project
                .as_ref()
                .map(|p| p.name())
                .unwrap_or_default();
            let pr = g
                .project
                .as_ref()
                .map(|p| p.root().to_string_lossy().into_owned())
                .unwrap_or_default();
            (pn, pr, !g.settings.rpc_allow_edits)
        };
        srv.update_metadata(pn, pr, ro);
    }

    pub fn set_modal_dialog(&self, title: Option<&str>) {
        if let Some(ref srv) = self.server {
            srv.set_modal_dialog(title.unwrap_or(""));
        }
        if let Ok(mut g) = self.core.lock() {
            g.modal_dialog_title = title.unwrap_or("").to_string();
        }
    }

    pub fn poll_restart_if_needed(&mut self) {
        let needs = self
            .core
            .lock()
            .map(|g| g.pending_rpc_restart)
            .unwrap_or(false);
        if needs {
            self.restart_from_settings();
        }
    }

    pub fn stop(&mut self) {
        if let Some(srv) = self.server.take() {
            self.rt.block_on(srv.stop());
        }
    }
}

impl Drop for RpcRuntime {
    fn drop(&mut self) {
        self.stop();
    }
}

// ------------------------------------------------------------- CoreUiHost ---

struct EditorCoreUiHost {
    core: Arc<Mutex<EngineCore>>,
}

impl CoreUiHost for EditorCoreUiHost {
    fn project(&self) -> Option<ProjectSnapshot> {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        let proj = g.project.as_ref()?;
        let mut snap = ProjectSnapshot::load_from_dir(proj.root())?;
        snap.open_map = g.scene.map_path().to_string();
        snap.map_dirty = g.scene.is_dirty();
        Some(snap)
    }

    fn schema_registry(&self) -> SchemaRegistry {
        let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        g.refresh_project_schema_if_stale();
        g.schema.clone()
    }

    fn read_console(
        &self,
        cursor: Option<u64>,
        min_level: RpcConsoleLevel,
        sources: Option<&[RpcConsoleSource]>,
        levels: Option<&[RpcConsoleLevel]>,
        limit: usize,
    ) -> RpcConsolePage {
        let console = {
            let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
            g.console.clone()
        };
        let min_lvl = match min_level {
            RpcConsoleLevel::Info => ConsoleLevel::Info,
            RpcConsoleLevel::Warning => ConsoleLevel::Warning,
            RpcConsoleLevel::Error => ConsoleLevel::Error,
        };
        let mapped_sources: Option<Vec<ConsoleSource>> = sources.map(|list| {
            list.iter()
                .map(|s| match s {
                    RpcConsoleSource::Editor => ConsoleSource::Editor,
                    RpcConsoleSource::Build => ConsoleSource::Build,
                    RpcConsoleSource::Game => ConsoleSource::Game,
                    RpcConsoleSource::Lore => ConsoleSource::Lore,
                    RpcConsoleSource::Git => ConsoleSource::Git,
                })
                .collect()
        });
        let mapped_levels: Option<Vec<ConsoleLevel>> = levels.map(|list| {
            list.iter()
                .map(|l| match l {
                    RpcConsoleLevel::Info => ConsoleLevel::Info,
                    RpcConsoleLevel::Warning => ConsoleLevel::Warning,
                    RpcConsoleLevel::Error => ConsoleLevel::Error,
                })
                .collect()
        });
        let page = console.read_from(cursor, min_lvl, limit);
        let filtered_entries: Vec<ConsoleEntryData> = page
            .entries
            .into_iter()
            .filter(|e| {
                if let Some(ref srcs) = mapped_sources
                    && !srcs.contains(&e.line.source)
                {
                    return false;
                }
                if let Some(ref lvls) = mapped_levels
                    && !lvls.contains(&e.line.level)
                {
                    return false;
                }
                true
            })
            .map(|e| ConsoleEntryData {
                seq: e.seq,
                level: match e.line.level {
                    ConsoleLevel::Error => RpcConsoleLevel::Error,
                    ConsoleLevel::Warning => RpcConsoleLevel::Warning,
                    ConsoleLevel::Trace | ConsoleLevel::Info => RpcConsoleLevel::Info,
                },
                source: match e.line.source {
                    ConsoleSource::Editor => RpcConsoleSource::Editor,
                    ConsoleSource::Build => RpcConsoleSource::Build,
                    ConsoleSource::Game => RpcConsoleSource::Game,
                    ConsoleSource::Lore => RpcConsoleSource::Lore,
                    ConsoleSource::Git => RpcConsoleSource::Git,
                },
                text: e.line.text,
            })
            .collect();
        RpcConsolePage {
            entries: filtered_entries,
            next_cursor: page.next_cursor,
            truncated: page.truncated,
            dropped: page.dropped as u64,
        }
    }

    fn console_latest_cursor(&self) -> u64 {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        g.console.latest_cursor()
    }

    fn open_map(&self, res_path: &str) -> Result<(), String> {
        let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        if g.open_map_res(res_path) {
            Ok(())
        } else {
            Err(format!("could not open {res_path}"))
        }
    }

    fn reload_project_metadata(&self) {
        let mut g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(file) = g.project.as_ref().map(|p| p.file().to_path_buf())
            && let Ok(reloaded) = mercury_build::ProjectFile::load(&file)
        {
            g.project = Some(reloaded);
        }
    }

    fn undo_depth(&self) -> usize {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        g.scene.undo_stack().undo_depth()
    }

    fn open_input_actions_window_path(&self) -> Option<String> {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        if g.input_actions.is_open() {
            Some(g.input_actions.path().to_string())
        } else {
            None
        }
    }

    fn sdk_include_dirs(&self) -> Vec<PathBuf> {
        find_sdk_include_dirs()
    }

    fn examples_index_path(&self) -> Option<PathBuf> {
        find_examples_index_path()
    }

    fn crash_reports_dir(&self) -> Option<PathBuf> {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        Some(g.crashes.crash_dir().to_path_buf())
    }

    fn get_editor_flamegraph(&self, args: &JsonValue) -> Option<ToolOutput> {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        let frame_idx = args.get("frame").and_then(JsonValue::as_u64).unwrap_or(0);
        let prof = g.prof_state(frame_idx);
        let frames: Vec<JsonValue> = prof
            .frames
            .iter()
            .map(|f| json!({"index": f.index, "total_ms": f.total_ms}))
            .collect();
        let spans: Vec<JsonValue> = prof
            .spans
            .iter()
            .map(|s| {
                json!({
                    "name": s.name,
                    "category": s.category,
                    "start_ms": s.start_ms,
                    "duration_ms": s.duration_ms,
                    "depth": s.depth,
                })
            })
            .collect();
        Some(ToolOutput::ok(json!({
            "recording": prof.recording,
            "selected_frame": prof.selected_frame,
            "selected_ms": prof.selected_ms,
            "frames": frames,
            "spans": spans,
        })))
    }

    fn vcs_manager(&self) -> Option<Arc<Mutex<VcsManager>>> {
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
        Some(g.vcs.clone())
    }
}

// ----------------------------------------------------------- BuildPlayHost ---

struct EditorBuildPlayHost {
    core: Arc<Mutex<EngineCore>>,
}

impl BuildPlayHost for EditorBuildPlayHost {
    fn invoke_build_play<'a>(&'a self, tool: &'a str, args: &'a JsonValue) -> ToolFuture<'a> {
        let core = self.core.clone();
        let tool_name = tool.to_string();
        let args_owned = args.clone();
        let parent_tx = ACTIVE_RPC_TX.try_with(Arc::clone).ok();
        Box::pin(async move {
            tokio::task::spawn_blocking(move || {
                dispatch_build_play_sync(&core, &tool_name, &args_owned, parent_tx.as_ref())
            })
            .await
            .unwrap_or_else(|e| ToolOutput::err(format!("build/play worker panicked: {e}")))
        })
    }
}

/// Polls a pending live-Play file IPC artifact WITHOUT holding `EngineCore`'s mutex across sleeps.
fn wait_for_pending_ipc_unlocked(
    core_arc: &Arc<Mutex<EngineCore>>,
    pending: &PendingPlayIpc,
    tool: &str,
    parent_tx: Option<&ActiveTxHolder>,
) -> Result<(), String> {
    let deadline = Instant::now() + pending.timeout;
    let res = loop {
        if let Ok(meta) = std::fs::metadata(&pending.res_abs)
            && meta.len() > 0
        {
            break Ok(());
        }
        let running = {
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            g.play_session.update();
            g.play_session.is_running()
        };
        if !running {
            if let Ok(meta) = std::fs::metadata(&pending.res_abs)
                && meta.len() > 0
            {
                break Ok(());
            }
            break Err(format!("the game exited before {}", pending.what));
        }
        if Instant::now() >= deadline {
            break Err(format!("timed out waiting for the game to {}", pending.what));
        }
        std::thread::sleep(Duration::from_millis(15));
    };
    if let Some(ref req_abs) = pending.req_abs {
        let _ = std::fs::remove_file(req_abs);
    }
    if res.is_err() && pending.req_abs.is_some() {
        let _ = std::fs::remove_file(&pending.res_abs);
    }
    res
}

/// Resolves the headless executable for `inspect_runtime_entity`, `test_gameplay`, or
/// `profile_simulation_frame` WITHOUT holding `EngineCore`'s mutex while building.
fn resolve_headless_executable_unlocked(
    core_arc: &Arc<Mutex<EngineCore>>,
    proj: &ProjectFile,
    trust: &ProjectTrust,
    tool: &str,
    parent_tx: Option<&ActiveTxHolder>,
) -> Result<PathBuf, String> {
    if let Some(exe) = PlaySession::check_headless_executable_ready(proj, trust)? {
        return Ok(exe);
    }
    let target = proj.build_target();
    let build_dir = ensure_project_build_dir(proj.root(), "debug")?;
    let exe = project_executable(&build_dir, &target);

    {
        let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
        if g.play_session.is_busy() {
            return Err("a build or Play session is already in progress".to_string());
        }
        g.play_session.build(proj, trust);
    }

    let deadline = Instant::now() + Duration::from_secs(540);
    loop {
        let done = {
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            g.play_session.update();
            if g.play_session.take_schema_updated() {
                g.reload_project_schema();
            }
            if !g.play_session.is_busy() {
                Some((
                    g.play_session.last_build_succeeded(),
                    g.play_session.last_error().map(str::to_owned),
                ))
            } else {
                None
            }
        };
        if let Some((ok, err_msg)) = done {
            if !ok {
                return Err(err_msg.unwrap_or_else(|| {
                    "the C++ build failed; see play_logs for diagnostics".to_string()
                }));
            }
            break;
        }
        if Instant::now() >= deadline {
            return Err("timed out waiting for the C++ build to finish".to_string());
        }
        std::thread::sleep(Duration::from_millis(20));
    }

    if !exe.is_file() {
        return Err(format!(
            "the C++ build succeeded but {} was not produced",
            exe.display()
        ));
    }
    Ok(exe)
}

fn parse_structured_input_lines(args: &JsonValue) -> Vec<String> {
    let mut lines = Vec::new();
    if let Some(raw) = args.get("input_script").and_then(JsonValue::as_str) {
        for line in raw.lines() {
            let trimmed = line.trim();
            if !trimmed.is_empty() && !trimmed.starts_with('#') {
                lines.push(trimmed.to_string());
            }
        }
    }
    if let Some(arr) = args.get("input_lines").and_then(JsonValue::as_array) {
        for item in arr {
            if let Some(s) = item.as_str() {
                lines.push(s.to_string());
            }
        }
    }
    if let Some(arr) = args.get("inputs").and_then(JsonValue::as_array) {
        for item in arr {
            if let Some(s) = item.as_str() {
                lines.push(s.to_string());
            } else if let Some(obj) = item.as_object()
                && let Some(frame) = obj.get("frame").and_then(JsonValue::as_u64)
                && let Some(cmd) = obj.get("command").and_then(JsonValue::as_str)
            {
                let mut line = format!("{frame} {cmd}");
                if let Some(cmd_args) = obj.get("args").and_then(JsonValue::as_array) {
                    for a in cmd_args {
                        if let Some(as_str) = a.as_str() {
                            line.push(' ');
                            line.push_str(as_str);
                        }
                    }
                }
                lines.push(line);
            }
        }
    }
    lines
}

fn dispatch_hot_reload_unlocked(
    core_arc: &Arc<Mutex<EngineCore>>,
    tool: &str,
    parent_tx: Option<&ActiveTxHolder>,
    payload: JsonValue,
    timeout: Duration,
) -> ToolOutput {
    let pending = {
        let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
        match g.play_session.begin_hot_reload_ipc(payload, timeout) {
            Ok(p) => p,
            Err(e) => return ToolOutput::err(e),
        }
    };
    if let Err(e) = wait_for_pending_ipc_unlocked(core_arc, &pending, tool, parent_tx) {
        return ToolOutput::err(e);
    }
    match PlaySession::finish_hot_reload_ipc(&pending) {
        Ok(v) => ToolOutput::ok(v),
        Err(e) => ToolOutput::err(e),
    }
}

fn dispatch_build_play_sync(
    core_arc: &Arc<Mutex<EngineCore>>,
    tool: &str,
    args: &JsonValue,
    parent_tx: Option<&ActiveTxHolder>,
) -> ToolOutput {
    if tool == "play_logs" {
        let host = EditorCoreUiHost {
            core: core_arc.clone(),
        };
        return handle_play_logs_from_console(&host, args);
    }

    match tool {
        "build_scripts" => {
            let skip_pre_build = args
                .get("skip_pre_build")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let (telemetry, native_cpp, start_cursor) = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                let Some(proj) = g.project.clone() else {
                    return ToolOutput::err("no project is open");
                };
                if g.play_session.is_busy() {
                    return ToolOutput::err("a build or Play session is already running");
                }
                let trust = g.build_trust();
                let telemetry = Arc::clone(&g.telemetry);
                let native_cpp = !proj.build_target().is_empty()
                    || proj.root().join("CMakeLists.txt").is_file();
                let cursor = g.play_session.console().latest_cursor();
                g.play_session
                    .build_with_options(&proj, &trust, skip_pre_build);
                (telemetry, native_cpp, cursor)
            };

            let deadline = Instant::now() + Duration::from_secs(295);
            loop {
                let done = {
                    let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                    g.play_session.update();
                    if g.play_session.take_schema_updated() {
                        g.reload_project_schema();
                    }
                    if !g.play_session.is_busy() {
                        let ok = g.play_session.last_build_succeeded();
                        let err = g.play_session.last_error().map(str::to_owned);
                        let stage = g.play_session.last_failed_stage();
                        let incremental = g.play_session.last_incremental();
                        let page = g
                            .play_session
                            .console()
                            .read_play_logs(Some(start_cursor), None, 200);
                        let log_tail: Vec<String> = page
                            .entries
                            .into_iter()
                            .map(|e| e.text)
                            .collect();
                        Some((ok, err, stage, incremental, log_tail))
                    } else {
                        None
                    }
                };
                if let Some((ok, err, stage, incremental, log_tail)) = done {
                    record_play_invoked_telemetry(
                        &telemetry,
                        parent_tx,
                        "build_only",
                        native_cpp,
                        if ok { "ok" } else { "failed" },
                        incremental,
                        if ok { None } else { stage },
                    );
                    if ok {
                        let msg = if native_cpp {
                            "Build succeeded"
                        } else {
                            "No C++ [build] target configured; schema updated"
                        };
                        return ToolOutput::ok(json!({
                            "ok": true,
                            "started": true,
                            "state": "idle",
                            "message": msg,
                            "incremental": incremental,
                            "diagnostics": [],
                            "log_tail": log_tail,
                        }));
                    }
                    let err_msg =
                        err.unwrap_or_else(|| "build_scripts failed; see play_logs".to_string());
                    let mut body = json!({
                        "ok": false,
                        "error": err_msg,
                        "message": err_msg,
                        "incremental": incremental,
                        "diagnostics": [],
                        "log_tail": log_tail,
                    });
                    if let Some(st) = stage {
                        body["failed_stage"] = json!(st.as_str());
                    }
                    return ToolOutput {
                        ok: false,
                        result: body,
                        images: Vec::new(),
                    };
                }
                if Instant::now() >= deadline {
                    record_play_invoked_telemetry(
                        &telemetry,
                        parent_tx,
                        "build_only",
                        native_cpp,
                        "failed",
                        false,
                        Some(BuildStage::Compile),
                    );
                    return ToolOutput::err("timed out waiting for build_scripts to finish");
                }
                std::thread::sleep(Duration::from_millis(20));
            }
        }
        "scaffold_script" => {
            let g = lock_core_instrumented(core_arc, tool, parent_tx);
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
            drop(g);
            let name = args.get("name").and_then(JsonValue::as_str).unwrap_or("");
            let kind_str = args.get("kind").and_then(JsonValue::as_str).unwrap_or("");
            let kind = match kind_str {
                "cpp_system" => ScriptKind::CppSystem,
                _ => ScriptKind::CppBehaviour,
            };
            match create_script(proj.root(), name, kind, proj.layout()) {
                Ok(source_path) => ToolOutput::ok(json!({
                    "path": source_path.to_string_lossy(),
                })),
                Err(e) => ToolOutput::err(e),
            }
        }
        "package_project" => {
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
            let target_str = args
                .get("target")
                .and_then(JsonValue::as_str)
                .unwrap_or("macos");
            let target = ReleaseTarget::from_slug(target_str);
            let output_dir = args
                .get("output_dir")
                .and_then(JsonValue::as_str)
                .map(PathBuf::from)
                .unwrap_or_else(|| PathBuf::from(default_output(&proj, target)));
            let compression = args
                .get("compression")
                .and_then(JsonValue::as_str)
                .map(compression_from_name)
                .unwrap_or_else(|| compression_from_name(&g.settings.pack_compression));
            let pack_mb = args
                .get("pack_size_mb")
                .and_then(JsonValue::as_u64)
                .unwrap_or(g.settings.pack_size_mb.max(16) as u64);
            let opts = ReleaseBuildOptions {
                target,
                max_archive_bytes: pack_mb * 1024 * 1024,
                compression,
                pack_all_files: args
                    .get("pack_all_files")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(g.settings.pack_all_files),
                create_archive: args
                    .get("create_archive")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(false),
                ..ReleaseBuildOptions::default()
            };
            let trust = g.build_trust();
            g.release_build.start(&proj, &output_dir, opts, &trust);
            ToolOutput::ok(json!({
                "started": true,
                "output_dir": output_dir.to_string_lossy(),
            }))
        }
        "play_start" => {
            let save = args
                .get("save")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let paused = args
                .get("paused")
                .or_else(|| args.get("start_paused"))
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let ignore_user_input = args
                .get("ignore_user_input")
                .and_then(JsonValue::as_bool)
                .unwrap_or(paused);
            let skip_pre_build = args
                .get("skip_pre_build")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let wait = args.get("wait").and_then(JsonValue::as_bool);
            let timeout_s = args.get("timeout_s").and_then(JsonValue::as_u64);
            let extra_env: Vec<String> = args
                .get("env")
                .and_then(JsonValue::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(JsonValue::as_str)
                        .map(String::from)
                        .collect()
                })
                .unwrap_or_default();

            let (should_wait, timeout, telemetry, native_cpp, start_cursor) = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                let Some(proj) = g.project.clone() else {
                    return ToolOutput::err("no project is open");
                };
                if g.play_session.is_busy() {
                    return ToolOutput::err("a Play or build session is already running");
                }
                if save && g.scene.is_dirty() {
                    let _ = g.save_map();
                }
                let map = args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .filter(|s| !s.is_empty())
                    .map(String::from)
                    .unwrap_or_else(|| {
                        if !g.scene.map_path().is_empty() {
                            g.scene.map_path().to_string()
                        } else {
                            proj.main_map()
                        }
                    });
                let mut opts = PlayStartOptions::for_map(map);
                opts.start_paused = paused;
                opts.ignore_user_input = ignore_user_input;
                opts.skip_pre_build = skip_pre_build;
                opts.wait = wait;
                opts.timeout_s = timeout_s;
                opts.extra_env.extend(extra_env);
                if g.settings.show_metal_hud {
                    opts.extra_env.push("MTL_HUD_ENABLED=1".to_string());
                }
                let should_wait = opts.effective_wait();
                let timeout = opts.effective_timeout();
                let telemetry = Arc::clone(&g.telemetry);
                let native_cpp = !proj.build_target().is_empty()
                    || proj.root().join("CMakeLists.txt").is_file();
                let cursor = g.play_session.console().latest_cursor();
                let trust = g.build_trust();
                g.play_session.play(&proj, &trust, opts);

                // Check for immediate synchronous rejection (e.g. untrusted project, missing player).
                if g.play_session.state() == PlayState::Idle
                    && let Some(err_msg) = g.play_session.last_error().map(str::to_owned)
                {
                    let stage = g.play_session.last_failed_stage();
                    let incremental = g.play_session.last_incremental();
                    drop(g);
                    record_play_invoked_telemetry(
                        &telemetry,
                        parent_tx,
                        "play",
                        native_cpp,
                        "failed",
                        incremental,
                        stage,
                    );
                    let mut body = json!({
                        "error": err_msg,
                        "incremental": incremental,
                    });
                    if let Some(st) = stage {
                        body["failed_stage"] = json!(st.as_str());
                    }
                    return ToolOutput {
                        ok: false,
                        result: body,
                        images: Vec::new(),
                    };
                }

                if !should_wait {
                    let mut status = g.play_session.play_status(Some(&proj));
                    status["console_cursor"] = json!(cursor);
                    if status.get("paused").is_none() {
                        status["paused"] = json!(paused);
                    }
                    if status.get("user_input_ignored").is_none() {
                        status["user_input_ignored"] = json!(ignore_user_input);
                    }
                    return ToolOutput::ok(status);
                }

                (should_wait, timeout, telemetry, native_cpp, cursor)
            };

            debug_assert!(should_wait);
            let deadline = Instant::now() + timeout;
            loop {
                let step_result = {
                    let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                    g.play_session.update();
                    if g.play_session.take_schema_updated() {
                        g.reload_project_schema();
                    }
                    match g.play_session.state() {
                        PlayState::Running => {
                            let mut status = g.play_session.play_status(g.project.as_ref());
                            status["console_cursor"] = json!(start_cursor);
                            if status.get("paused").is_none() {
                                status["paused"] = json!(paused);
                            }
                            if status.get("user_input_ignored").is_none() {
                                status["user_input_ignored"] = json!(ignore_user_input);
                            }
                            let incremental = g.play_session.last_incremental();
                            Some(Ok((status, incremental)))
                        }
                        PlayState::Idle => {
                            let err_msg = g
                                .play_session
                                .last_error()
                                .map(str::to_owned)
                                .unwrap_or_else(|| {
                                    "Play session failed before reaching running state".to_string()
                                });
                            let stage = g.play_session.last_failed_stage();
                            let incremental = g.play_session.last_incremental();
                            let page = g
                                .play_session
                                .console()
                                .read_play_logs(Some(start_cursor), None, 200);
                            let log_tail: Vec<String> =
                                page.entries.into_iter().map(|e| e.text).collect();
                            Some(Err((err_msg, stage, incremental, log_tail)))
                        }
                        PlayState::PreBuild
                        | PlayState::Cooking
                        | PlayState::Building
                        | PlayState::DumpingSchema => None,
                    }
                };
                match step_result {
                    Some(Ok((status, incremental))) => {
                        record_play_invoked_telemetry(
                            &telemetry,
                            parent_tx,
                            "play",
                            native_cpp,
                            "ok",
                            incremental,
                            None,
                        );
                        return ToolOutput::ok(status);
                    }
                    Some(Err((err_msg, stage, incremental, log_tail))) => {
                        record_play_invoked_telemetry(
                            &telemetry,
                            parent_tx,
                            "play",
                            native_cpp,
                            "failed",
                            incremental,
                            stage,
                        );
                        let mut body = json!({
                            "error": err_msg,
                            "incremental": incremental,
                            "log_tail": log_tail,
                        });
                        if let Some(st) = stage {
                            body["failed_stage"] = json!(st.as_str());
                        }
                        return ToolOutput {
                            ok: false,
                            result: body,
                            images: Vec::new(),
                        };
                    }
                    None => {
                        if Instant::now() >= deadline {
                            let incremental = {
                                let g = lock_core_instrumented(core_arc, tool, parent_tx);
                                g.play_session.last_incremental()
                            };
                            record_play_invoked_telemetry(
                                &telemetry,
                                parent_tx,
                                "play",
                                native_cpp,
                                "failed",
                                incremental,
                                Some(BuildStage::Launch),
                            );
                            return ToolOutput::err(format!(
                                "timed out after {}s waiting for Play session to reach running state (check play_logs for progress)",
                                timeout.as_secs()
                            ));
                        }
                        std::thread::sleep(Duration::from_millis(20));
                    }
                }
            }
        }
        "play_stop" => {
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            g.play_session.stop();
            ToolOutput::ok(json!({"stopped": true, "state": "idle"}))
        }
        "play_status" => {
            let g = lock_core_instrumented(core_arc, tool, parent_tx);
            let proj = g.project.as_ref();
            ToolOutput::ok(g.play_session.play_status(proj))
        }
        "play_pause" => {
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            match g.play_session.play_pause() {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_resume" => {
            let restore = args
                .get("restore_user_input")
                .and_then(JsonValue::as_bool)
                .unwrap_or(true);
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            match g.play_session.play_resume(restore) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_input" => {
            let lines: Vec<String> = args
                .get("lines")
                .and_then(JsonValue::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(JsonValue::as_str)
                        .map(String::from)
                        .collect()
                })
                .unwrap_or_default();
            let ignore = args
                .get("ignore_user_input")
                .and_then(JsonValue::as_bool)
                .unwrap_or(true);
            let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
            match g.play_session.play_input(&lines, ignore) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_dump" => {
            let nodes: Vec<String> = args
                .get("nodes")
                .and_then(JsonValue::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(JsonValue::as_str)
                        .map(String::from)
                        .collect()
                })
                .unwrap_or_default();
            let pending = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                match g
                    .play_session
                    .begin_play_dump(&nodes, Duration::from_secs(10))
                {
                    Ok(p) => p,
                    Err(e) => return ToolOutput::err(e),
                }
            };
            if let Err(e) = wait_for_pending_ipc_unlocked(core_arc, &pending, tool, parent_tx) {
                return ToolOutput::err(e);
            }
            match PlaySession::finish_play_dump(&pending) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_capture" => {
            let w = args.get("width").and_then(JsonValue::as_u64).unwrap_or(0) as u32;
            let h = args.get("height").and_then(JsonValue::as_u64).unwrap_or(0) as u32;
            let pending = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                match g
                    .play_session
                    .begin_play_capture(w, h, Duration::from_secs(15))
                {
                    Ok(p) => p,
                    Err(e) => return ToolOutput::err(e),
                }
            };
            if let Err(e) = wait_for_pending_ipc_unlocked(core_arc, &pending, tool, parent_tx) {
                return ToolOutput::err(e);
            }
            match PlaySession::finish_play_capture(&pending) {
                Ok(v) => {
                    let mut images = Vec::new();
                    let read_path = v
                        .get("absolute_path")
                        .or_else(|| v.get("path"))
                        .and_then(JsonValue::as_str);
                    if let Some(p) = read_path
                        && let Ok(bytes) = std::fs::read(p)
                    {
                        images.push(ToolImage {
                            data: bytes,
                            label: "play_capture".into(),
                        });
                    }
                    ToolOutput::ok_with_images(v, images)
                }
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_step" => {
            let mut req: PlayStepRequest =
                serde_json::from_value(args.clone()).unwrap_or_default();
            if args.get("frames").is_none()
                && let Some(dur) = args.get("duration").and_then(JsonValue::as_f64)
            {
                req.frames = (dur * f64::from(req.fixed_fps.max(1)))
                    .round()
                    .clamp(0.0, 1800.0) as u32;
            }
            if req.dump_nodes.is_none()
                && let Some(nodes_arr) = args.get("nodes").and_then(JsonValue::as_array)
            {
                req.dump_nodes = Some(
                    nodes_arr
                        .iter()
                        .filter_map(JsonValue::as_str)
                        .map(String::from)
                        .collect(),
                );
            }
            let pending = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                match g.play_session.begin_play_step(&req) {
                    Ok(p) => p,
                    Err(e) => return ToolOutput::err(e),
                }
            };
            if let Err(e) = wait_for_pending_ipc_unlocked(core_arc, &pending, tool, parent_tx) {
                return ToolOutput::err(e);
            }
            match PlaySession::finish_play_step(&pending) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_record" => {
            let fps = args.get("fps").and_then(JsonValue::as_u64).unwrap_or(30) as u32;
            let width = args.get("width").and_then(JsonValue::as_u64).unwrap_or(640) as u32;
            let height = args.get("height").and_then(JsonValue::as_u64).unwrap_or(360) as u32;
            let frames = if let Some(f) = args.get("frames").and_then(JsonValue::as_u64) {
                f as u32
            } else {
                let dur = args.get("duration").and_then(JsonValue::as_f64).unwrap_or(3.0);
                (dur * f64::from(fps.max(1))).round().clamp(1.0, 1800.0) as u32
            };
            let req = PlayRecordRequest {
                fps,
                width,
                height,
                frames,
            };
            let pending = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                match g.play_session.begin_play_record(&req) {
                    Ok(p) => p,
                    Err(e) => return ToolOutput::err(e),
                }
            };
            if let Err(e) = wait_for_pending_ipc_unlocked(core_arc, &pending, tool, parent_tx) {
                return ToolOutput::err(e);
            }
            match PlaySession::finish_play_record(&pending, &req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "inspect_runtime_entity" => {
            let save = args
                .get("save")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let (proj, trust, default_map) = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                let Some(proj) = g.project.clone() else {
                    return ToolOutput::err("no project is open");
                };
                if save && g.scene.is_dirty() {
                    let _ = g.save_map();
                }
                let default_map = if !g.scene.map_path().is_empty() {
                    g.scene.map_path().to_string()
                } else {
                    proj.main_map()
                };
                let trust = g.build_trust();
                (proj, trust, default_map)
            };

            let frames = args.get("frames").and_then(JsonValue::as_u64).unwrap_or(60) as u32;
            let mut dump_frames: Vec<u32> = args
                .get("dump_at")
                .or_else(|| args.get("dump_frames"))
                .and_then(JsonValue::as_array)
                .map(|a| {
                    a.iter()
                        .filter_map(JsonValue::as_u64)
                        .map(|v| v as u32)
                        .collect()
                })
                .unwrap_or_default();
            if dump_frames.is_empty() {
                dump_frames.push(frames);
            }
            let req = InspectRuntimeEntityRequest {
                map: args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .filter(|s| !s.is_empty())
                    .map(String::from)
                    .unwrap_or(default_map),
                frames,
                dump_frames,
                nodes: args
                    .get("nodes")
                    .and_then(JsonValue::as_array)
                    .map(|a| {
                        a.iter()
                            .filter_map(JsonValue::as_str)
                            .map(String::from)
                            .collect()
                    })
                    .unwrap_or_default(),
                input_lines: parse_structured_input_lines(args),
            };

            // Child span 1: resolve_executable
            let exe = {
                let span = start_child_span(
                    parent_tx,
                    "inspect.resolve_executable",
                    "resolve_executable",
                );
                let res =
                    resolve_headless_executable_unlocked(core_arc, &proj, &trust, tool, parent_tx);
                if let Some(s) = span {
                    s.set_status(if res.is_ok() {
                        SpanStatus::Ok
                    } else {
                        SpanStatus::Error
                    });
                    s.finish();
                }
                match res {
                    Ok(e) => e,
                    Err(e) => return ToolOutput::err(e),
                }
            };

            // Child span 2: write_script
            let prepared = {
                let span = start_child_span(parent_tx, "inspect.write_script", "write_script");
                let res = PlaySession::prepare_inspect_runtime_entity(&proj, &exe, &req);
                if let Some(s) = span {
                    s.set_data("frames", json!(req.frames));
                    s.set_data("dump_count", json!(req.dump_frames.len()));
                    s.set_status(if res.is_ok() {
                        SpanStatus::Ok
                    } else {
                        SpanStatus::Error
                    });
                    s.finish();
                }
                match res {
                    Ok(p) => p,
                    Err(e) => return ToolOutput::err(e),
                }
            };

            // Child span 3: spawn_headless
            let (exit_code, logs) = {
                let span =
                    start_child_span(parent_tx, "inspect.spawn_headless", "spawn_headless");
                let res = PlaySession::run_prepared_inspect_headless(&prepared);
                if let Some(s) = span {
                    if let Ok((code, _)) = &res {
                        s.set_data("exit_code", json!(code));
                    }
                    s.set_status(match &res {
                        Ok((0, _)) => SpanStatus::Ok,
                        _ => SpanStatus::Error,
                    });
                    s.finish();
                }
                match res {
                    Ok(r) => r,
                    Err(e) => return ToolOutput::err(e),
                }
            };

            // Child span 4: parse_dumps
            let result = {
                let span = start_child_span(parent_tx, "inspect.parse_dumps", "parse_dumps");
                let val = PlaySession::collect_inspect_dumps(&prepared, exit_code, logs);
                if let Some(s) = span {
                    let count = val
                        .get("dumps")
                        .and_then(JsonValue::as_object)
                        .map(|m| m.len())
                        .unwrap_or(0);
                    s.set_data("parsed_dumps", json!(count));
                    s.set_status(SpanStatus::Ok);
                    s.finish();
                }
                val
            };
            ToolOutput::ok(result)
        }
        "hot_reload_status" => {
            let g = lock_core_instrumented(core_arc, tool, parent_tx);
            ToolOutput::ok(g.play_session.hot_reload_status())
        }
        "hot_reload_asset" => {
            let path = args.get("path").and_then(JsonValue::as_str).unwrap_or("");
            let target = if path.is_empty() { "*" } else { path };
            dispatch_hot_reload_unlocked(
                core_arc,
                tool,
                parent_tx,
                json!({ "action": "reload_asset", "path": target }),
                Duration::from_secs(30),
            )
        }
        "hot_reload_script" => {
            let (proj, trust) = {
                let g = lock_core_instrumented(core_arc, tool, parent_tx);
                let Some(proj) = g.project.clone() else {
                    return ToolOutput::err("no project is open");
                };
                (proj, g.build_trust())
            };
            let req = HotReloadScriptRequest {
                dylib: args.get("dylib").and_then(JsonValue::as_str).map(String::from),
                build_command: args
                    .get("build_command")
                    .and_then(JsonValue::as_array)
                    .map(|a| {
                        a.iter()
                            .filter_map(JsonValue::as_str)
                            .map(String::from)
                            .collect()
                    }),
                working_dir: args
                    .get("working_dir")
                    .and_then(JsonValue::as_str)
                    .map(String::from),
            };
            let (payload, timeout) =
                match PlaySession::build_hot_reload_script_payload(&proj, &trust, &req) {
                    Ok(p) => p,
                    Err(e) => return ToolOutput::err(e),
                };
            dispatch_hot_reload_unlocked(core_arc, tool, parent_tx, payload, timeout)
        }
        "live_get_property" => {
            let node = args.get("node").and_then(JsonValue::as_str).unwrap_or("");
            let comp = args
                .get("component")
                .and_then(JsonValue::as_str)
                .unwrap_or("");
            let field = args.get("field").and_then(JsonValue::as_str).unwrap_or("");
            dispatch_hot_reload_unlocked(
                core_arc,
                tool,
                parent_tx,
                json!({
                    "action": "get_property",
                    "node": node,
                    "component": comp,
                    "field": field,
                }),
                Duration::from_secs(20),
            )
        }
        "live_set_property" => {
            let node = args.get("node").and_then(JsonValue::as_str).unwrap_or("");
            let comp = args
                .get("component")
                .and_then(JsonValue::as_str)
                .unwrap_or("");
            let field = args.get("field").and_then(JsonValue::as_str).unwrap_or("");
            let val = args.get("value").cloned().unwrap_or(JsonValue::Null);
            dispatch_hot_reload_unlocked(
                core_arc,
                tool,
                parent_tx,
                json!({
                    "action": "set_property",
                    "node": node,
                    "component": comp,
                    "field": field,
                    "value": val,
                }),
                Duration::from_secs(20),
            )
        }
        "live_set_material" => {
            let path = args.get("path").and_then(JsonValue::as_str).unwrap_or("");
            let field = args.get("field").and_then(JsonValue::as_str).unwrap_or("");
            let val = args.get("value").cloned().unwrap_or(JsonValue::Null);
            let persist = args
                .get("persist")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            dispatch_hot_reload_unlocked(
                core_arc,
                tool,
                parent_tx,
                json!({
                    "action": "set_material_property",
                    "path": path,
                    "field": field,
                    "value": val,
                    "persist": persist,
                }),
                Duration::from_secs(20),
            )
        }
        "live_overrides" => {
            let action_str = args
                .get("action")
                .and_then(JsonValue::as_str)
                .unwrap_or("list");
            let action = match action_str {
                "revert" => {
                    if let Some(p) = args.get("path").and_then(JsonValue::as_str) {
                        LiveOverridesAction::RevertMaterial {
                            path: p.to_string(),
                            field: args
                                .get("field")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_string(),
                        }
                    } else {
                        LiveOverridesAction::RevertNode {
                            node: args
                                .get("node")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_string(),
                            component: args
                                .get("component")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_string(),
                            field: args
                                .get("field")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_string(),
                        }
                    }
                }
                "revert_all" => LiveOverridesAction::RevertAll,
                "commit" => LiveOverridesAction::Commit {
                    persist_materials: args
                        .get("persist_materials")
                        .and_then(JsonValue::as_bool)
                        .unwrap_or(true),
                },
                _ => LiveOverridesAction::List,
            };
            let payload = PlaySession::live_overrides_payload(action);
            dispatch_hot_reload_unlocked(core_arc, tool, parent_tx, payload, Duration::from_secs(20))
        }
        "test_gameplay" => {
            let save = args
                .get("save")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let (proj, trust, default_map) = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                let Some(proj) = g.project.clone() else {
                    return ToolOutput::err("no project is open");
                };
                if save && g.scene.is_dirty() {
                    let _ = g.save_map();
                }
                let default_map = if !g.scene.map_path().is_empty() {
                    g.scene.map_path().to_string()
                } else {
                    proj.main_map()
                };
                (proj, g.build_trust(), default_map)
            };
            let assertions: Vec<AssertionSpec> = args
                .get("assertions")
                .and_then(|v| serde_json::from_value(v.clone()).ok())
                .unwrap_or_default();
            let req = TestGameplayRequest {
                map: args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .filter(|s| !s.is_empty())
                    .map(String::from)
                    .unwrap_or(default_map),
                frames: args.get("frames").and_then(JsonValue::as_u64).unwrap_or(60) as u32,
                input_lines: parse_structured_input_lines(args),
                dump_frames: args
                    .get("dump_frames")
                    .and_then(JsonValue::as_array)
                    .map(|a| {
                        a.iter()
                            .filter_map(JsonValue::as_u64)
                            .map(|v| v as u32)
                            .collect()
                    })
                    .unwrap_or_default(),
                capture_frames: args
                    .get("capture_at")
                    .or_else(|| args.get("capture_frames"))
                    .and_then(JsonValue::as_array)
                    .map(|a| {
                        a.iter()
                            .filter_map(JsonValue::as_u64)
                            .map(|v| v as u32)
                            .collect()
                    })
                    .unwrap_or_default(),
                assertions,
            };
            let exe = match resolve_headless_executable_unlocked(
                core_arc, &proj, &trust, tool, parent_tx,
            ) {
                Ok(e) => e,
                Err(e) => return ToolOutput::err(e),
            };
            match PlaySession::run_test_gameplay_with_exe(&proj, &exe, &req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "profile_simulation_frame" => {
            let save = args
                .get("save")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            let (proj, trust, default_map) = {
                let mut g = lock_core_instrumented(core_arc, tool, parent_tx);
                let Some(proj) = g.project.clone() else {
                    return ToolOutput::err("no project is open");
                };
                if save && g.scene.is_dirty() {
                    let _ = g.save_map();
                }
                let default_map = if !g.scene.map_path().is_empty() {
                    g.scene.map_path().to_string()
                } else {
                    proj.main_map()
                };
                (proj, g.build_trust(), default_map)
            };
            let req = ProfileSimRequest {
                map: args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .filter(|s| !s.is_empty())
                    .map(String::from)
                    .unwrap_or(default_map),
                warmup_frames: args
                    .get("warmup_frames")
                    .and_then(JsonValue::as_u64)
                    .unwrap_or(5) as u32,
                frames: args.get("frames").and_then(JsonValue::as_u64).unwrap_or(60) as u32,
                fixed_dt: args
                    .get("fixed_dt")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(true),
            };
            let exe = match resolve_headless_executable_unlocked(
                core_arc, &proj, &trust, tool, parent_tx,
            ) {
                Ok(e) => e,
                Err(e) => return ToolOutput::err(e),
            };
            match PlaySession::run_profile_simulation_frame_with_exe(&proj, &exe, &req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        other => ToolOutput::err(format!("unsupported build/play tool '{other}'")),
    }
}

// -------------------------------------------------------- SceneRuntimeHost ---

struct EditorSceneRuntimeHost {
    core: Arc<Mutex<EngineCore>>,
}

struct RuntimeSpatialProvider {
    runtime: Arc<RuntimeWorker>,
    transforms: HashMap<u64, (Vec3, glam::Quat, Vec3, Mat4)>,
}

impl SpatialQueryProvider for RuntimeSpatialProvider {
    fn raycast(
        &self,
        origin: Vec3,
        dir: Vec3,
        max_dist: f32,
        exclude_uids: &[u64],
    ) -> Option<RaycastHit> {
        let hit = self
            .runtime
            .raycast(
                origin.to_array(),
                dir.to_array(),
                max_dist,
                exclude_uids.to_vec(),
            )
            .ok()??;
        Some(RaycastHit {
            point: Vec3::from_array(hit.point),
            normal: Vec3::from_array(hit.normal),
            distance: hit.distance,
            hit_uid: if hit.uid != 0 { Some(hit.uid) } else { None },
        })
    }

    fn node_bounds(&self, uids: &[u64]) -> Vec<SpatialNodeBounds> {
        let Ok(entries) = self.runtime.get_node_bounds(uids.to_vec()) else {
            return Vec::new();
        };
        entries
            .into_iter()
            .filter_map(|e| {
                let mat = self
                    .transforms
                    .get(&e.uid)
                    .map(|(p, r, s, _)| Mat4::from_scale_rotation_translation(*s, *r, *p))
                    .unwrap_or(Mat4::IDENTITY);
                let bounds: NodeWorldBounds = ipc_bounds_to_node_world_bounds(&e, mat)?;
                Some(SpatialNodeBounds { uid: e.uid, bounds })
            })
            .collect()
    }
}

impl SceneRuntimeHost for EditorSceneRuntimeHost {
    fn invoke_scene<'a>(&'a self, tool: &'a str, args: &'a JsonValue) -> ToolFuture<'a> {
        let core = self.core.clone();
        let tool_name = tool.to_string();
        let args_owned = args.clone();
        let parent_tx = ACTIVE_RPC_TX.try_with(Arc::clone).ok();
        Box::pin(async move {
            tokio::task::spawn_blocking(move || {
                dispatch_scene_sync(&core, &tool_name, &args_owned, parent_tx.as_ref())
            })
            .await
            .unwrap_or_else(|e| ToolOutput::err(format!("scene worker panicked: {e}")))
        })
    }
}

fn dispatch_scene_sync(
    core_arc: &Arc<Mutex<EngineCore>>,
    tool: &str,
    args: &JsonValue,
    parent_tx: Option<&ActiveTxHolder>,
) -> ToolOutput {
    let mut g = lock_core_instrumented(core_arc, tool, parent_tx);

    // 1. All 12 pure-Rust scene authoring tools via `mercury_scene::scene_ops::dispatch_scene_tool`!
    if is_scene_authoring_tool(tool) {
        let proj_root = g.project_root().map(PathBuf::from);
        let counts = g.console.count_levels();
        let trusted = proj_root
            .as_ref()
            .map(|r| g.settings.is_project_trusted(r))
            .unwrap_or(false);
        let meta = EditorStateMeta {
            camera: g.scene_view.camera.view,
            play_session_running: g.play_session.is_running(),
            read_only: !g.settings.rpc_allow_edits,
            console_errors: counts.errors as u64,
            console_warnings: counts.warnings as u64,
            console_latest_cursor: g.console.latest_cursor(),
            editor_version: get_editor_version_info().version,
            player_path: PlaySession::player_path()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default(),
            sdk_cmake_dir: sdk_cmake_dir()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default(),
            trusted,
        };

        let transforms = compute_world_transforms(&g.scene);
        let spatial_opt = g.runtime.clone().map(|rt| RuntimeSpatialProvider {
            runtime: rt,
            transforms,
        });
        let EngineCore {
            ref mut scene,
            ref schema,
            ..
        } = *g;

        let mut ctx = match proj_root.as_deref() {
            Some(root) => SceneToolContext::new(scene, schema, root, "agent"),
            None => SceneToolContext::without_project(scene, schema, "agent"),
        };
        ctx = ctx.with_state(meta);
        if let Some(ref sp) = spatial_opt {
            ctx = ctx.with_spatial(sp);
        }

        let res = dispatch_scene_tool(tool, args, &mut ctx);
        drop(spatial_opt);

        return match res {
            Ok(val) => {
                g.render_requested = true;
                g.preview_requested = true;
                ToolOutput::ok(val)
            }
            Err(err) => ToolOutput {
                ok: false,
                result: err.to_json(),
                images: Vec::new(),
            },
        };
    }

    // 2. The 6 runtime / visual / spatial / UI / GI tools backed directly by `mercury-runtime-ipc`!
    // Drop `Mutex<EngineCore>` before waiting on the background runtime worker so
    // RPC calls never block GPUI frame rendering or mouse input.
    match tool {
        "capture_viewport" => {
            g.sync_scene_to_runtime();
            let width = args.get("width").and_then(JsonValue::as_u64).map(|v| v as u32);
            let height = args
                .get("height")
                .and_then(JsonValue::as_u64)
                .map(|v| v as u32);
            let camera_override = parse_camera_override(args);
            let Some(rt) = g.runtime.clone() else {
                return ToolOutput::err("runtime worker is not running");
            };
            drop(g);
            let params = CaptureViewportParams {
                camera_override,
                width,
                height,
                format: Some("png".into()),
            };
            match rt.capture_viewport(params) {
                Ok(cap) => {
                    let meta = json!({
                        "width": cap.width,
                        "height": cap.height,
                        "format": cap.format,
                        "backend": cap.backend,
                    });
                    ToolOutput::ok_with_images(
                        meta,
                        vec![ToolImage {
                            data: cap.png_bytes,
                            label: "viewport".into(),
                        }],
                    )
                }
                Err(e) => ToolOutput::err(format!("capture_viewport failed: {e}")),
            }
        }
        "render_asset_preview" => {
            let Some(res_path) = args.get("res_path").and_then(JsonValue::as_str) else {
                return ToolOutput::err("res_path is required");
            };
            let Some(rt) = g.runtime.clone() else {
                return ToolOutput::err("runtime worker is not running");
            };
            let res_path_owned = res_path.to_string();
            drop(g);
            let params = RenderAssetPreviewParams {
                res_path: res_path_owned.clone(),
                yaw: args.get("yaw").and_then(JsonValue::as_f64).map(|v| v as f32),
                pitch: args
                    .get("pitch")
                    .and_then(JsonValue::as_f64)
                    .map(|v| v as f32),
                zoom: args
                    .get("zoom")
                    .and_then(JsonValue::as_f64)
                    .map(|v| v as f32),
                width: args.get("width").and_then(JsonValue::as_u64).map(|v| v as u32),
                height: args
                    .get("height")
                    .and_then(JsonValue::as_u64)
                    .map(|v| v as u32),
            };
            match rt.render_asset_preview(params) {
                Ok(cap) => ToolOutput::ok_with_images(
                    json!({
                        "res_path": res_path_owned,
                        "width": cap.width,
                        "height": cap.height,
                    }),
                    vec![ToolImage {
                        data: cap.png_bytes,
                        label: res_path_owned,
                    }],
                ),
                Err(e) => ToolOutput::err(format!("render_asset_preview failed: {e}")),
            }
        }
        "inspect_asset" => {
            let Some(res_path) = args.get("res_path").and_then(JsonValue::as_str) else {
                return ToolOutput::err("res_path is required");
            };
            let Some(root) = g.project_root().map(PathBuf::from) else {
                return ToolOutput::err("no project is open");
            };
            let rt_opt = g.runtime.clone();
            let res_path_owned = res_path.to_string();
            drop(g);
            if let Some(rt) = rt_opt
                && let Ok(val) = rt.inspect_asset(res_path_owned.clone())
            {
                return ToolOutput::ok(val);
            }
            match inspect_asset_local(&root, &res_path_owned) {
                Ok(val) => ToolOutput::ok(val),
                Err(err) => ToolOutput::err(err),
            }
        }
        "query_scene_spatial" => {
            g.sync_scene_to_runtime();
            let mode = args
                .get("mode")
                .and_then(JsonValue::as_str)
                .unwrap_or("bounds");
            match mode {
                "raycast" => {
                    let Some(rt) = g.runtime.clone() else {
                        return ToolOutput::err("runtime worker is not running");
                    };
                    drop(g);
                    let origin = parse_vec3_field(args, "origin").unwrap_or([0.0, 0.0, 0.0]);
                    let dir = parse_vec3_field(args, "direction")
                        .or_else(|| parse_vec3_field(args, "dir"))
                        .unwrap_or([0.0, -1.0, 0.0]);
                    let max_distance = args
                        .get("max_distance")
                        .and_then(JsonValue::as_f64)
                        .unwrap_or(1000.0) as f32;
                    let exclude_uids: Vec<u64> = args
                        .get("exclude_uids")
                        .and_then(JsonValue::as_array)
                        .map(|a| a.iter().filter_map(JsonValue::as_u64).collect())
                        .unwrap_or_default();
                    match rt.raycast(origin, dir, max_distance, exclude_uids) {
                        Ok(hit) => ToolOutput::ok(json!({ "hit": hit })),
                        Err(e) => ToolOutput::err(format!("raycast failed: {e}")),
                    }
                }
                _ => {
                    let uids: Vec<u64> = args
                        .get("uids")
                        .and_then(JsonValue::as_array)
                        .map(|a| a.iter().filter_map(JsonValue::as_u64).collect())
                        .unwrap_or_else(|| {
                            g.scene
                                .to_hierarchy()
                                .into_iter()
                                .map(|n| n.uid)
                                .collect()
                        });
                    let Some(rt) = g.runtime.clone() else {
                        return ToolOutput::err("runtime worker is not running");
                    };
                    drop(g);
                    match rt.get_node_bounds(uids) {
                        Ok(bounds) => ToolOutput::ok(json!({ "bounds": bounds })),
                        Err(e) => ToolOutput::err(format!("get_node_bounds failed: {e}")),
                    }
                }
            }
        }
        "preview_ui_document" => {
            let Some(res_path) = args
                .get("path")
                .or_else(|| args.get("res_path"))
                .and_then(JsonValue::as_str)
            else {
                return ToolOutput::err("path is required");
            };
            let Some(abs) = g.resolve_res(res_path) else {
                return ToolOutput::err(format!("invalid UI path: {res_path}"));
            };
            let Ok(uxml_text) = std::fs::read_to_string(&abs) else {
                return ToolOutput::err(format!("failed to read {res_path}"));
            };
            let uxml_fb = match cook_uxml(&uxml_text, res_path, &abs) {
                Ok(out) => out.bytes,
                Err(e) => return ToolOutput::err(format!("failed to cook UXML: {e}")),
            };
            let mut uss_fbs = Vec::new();
            if let Some(sheets) = args.get("stylesheets").and_then(JsonValue::as_array) {
                for s in sheets {
                    if let Some(sp) = s.as_str()
                        && let Some(sabs) = g.resolve_res(sp)
                        && let Ok(stxt) = std::fs::read_to_string(&sabs)
                        && let Ok(out) = cook_uss(&stxt, sp, &sabs)
                    {
                        uss_fbs.push(out.bytes);
                    }
                }
            }
            let width = args.get("width").and_then(JsonValue::as_u64).unwrap_or(1280) as u32;
            let height = args.get("height").and_then(JsonValue::as_u64).unwrap_or(720) as u32;
            let Some(rt) = g.runtime.clone() else {
                return ToolOutput::err("runtime worker is not running");
            };
            drop(g);
            let params = LoadCookedUiParams {
                uxml_fb,
                uss_fbs,
                canvas_w: Some(width),
                canvas_h: Some(height),
                theme: args.get("theme").and_then(JsonValue::as_str).map(String::from),
                background: None,
            };
            match rt.preview_ui_document(params) {
                Ok(res) => ToolOutput::ok(serde_json::to_value(res).unwrap_or_default()),
                Err(e) => ToolOutput::err(format!("preview_ui_document failed: {e}")),
            }
        }
        "bake_light_probes" => {
            g.sync_scene_to_runtime();
            let params = BakeLightProbesParams {
                min_spacing: args
                    .get("min_spacing")
                    .and_then(JsonValue::as_f64)
                    .map(|v| v as f32),
                max_bricks: args
                    .get("max_bricks")
                    .and_then(JsonValue::as_u64)
                    .map(|v| v as u32),
                rays_per_probe: args
                    .get("rays_per_probe")
                    .and_then(JsonValue::as_u64)
                    .map(|v| v as u32),
                bounces: args.get("bounces").and_then(JsonValue::as_i64).map(|v| v as i32),
                fit_density: args
                    .get("fit_density")
                    .and_then(JsonValue::as_f64)
                    .map(|v| v as f32),
                fit_rays: args
                    .get("fit_rays")
                    .and_then(JsonValue::as_i64)
                    .map(|v| v as i32),
                save_path: args
                    .get("save_path")
                    .and_then(JsonValue::as_str)
                    .map(String::from),
            };
            let Some(rt) = g.runtime.clone() else {
                return ToolOutput::err("runtime worker is not running");
            };
            drop(g);
            match rt.bake_light_probes(params) {
                Ok(res) => ToolOutput::ok(json!({
                    "probes_count": res.probes_count,
                    "brick_count": res.brick_count,
                    "cells": res.cells,
                    "bytes": res.cooked_bytes.len(),
                })),
                Err(e) => ToolOutput::err(format!("bake_light_probes failed: {e}")),
            }
        }
        other => ToolOutput::err(format!("unsupported scene tool '{other}'")),
    }
}

fn parse_vec3_field(args: &JsonValue, key: &str) -> Option<[f32; 3]> {
    let arr = args.get(key)?.as_array()?;
    if arr.len() < 3 {
        return None;
    }
    Some([
        arr[0].as_f64()? as f32,
        arr[1].as_f64()? as f32,
        arr[2].as_f64()? as f32,
    ])
}

fn parse_camera_override(args: &JsonValue) -> Option<SetCameraParams> {
    let cam = args.get("camera")?;
    let mut p = SetCameraParams::default();
    if let Some(pos) = parse_vec3_field(cam, "position") {
        p.position = Some(pos);
    }
    if let Some(target) = parse_vec3_field(cam, "target") {
        p.target = Some(target);
    }
    if let Some(fov) = cam.get("fov").and_then(JsonValue::as_f64) {
        p.fov = Some(fov as f32);
    }
    if let Some(yaw) = cam.get("yaw").and_then(JsonValue::as_f64) {
        p.yaw = Some(yaw as f32);
    }
    if let Some(pitch) = cam.get("pitch").and_then(JsonValue::as_f64) {
        p.pitch = Some(pitch as f32);
    }
    if let Some(dist) = cam.get("distance").and_then(JsonValue::as_f64) {
        p.distance = Some(dist as f32);
    }
    Some(p)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::backend::telemetry::{
        ResolvedTelemetryConfig, TelemetryBackend, TelemetryConfig, TelemetryPreferences,
    };
    use mercury_build::create_project;
    use tempfile::TempDir;

    static TEST_PLAYER_ENV_LOCK: Mutex<()> = Mutex::new(());

    #[derive(Default)]
    struct RecordedTelemetry {
        spans: Mutex<Vec<(String, String)>>,
        span_tags: Mutex<Vec<(String, String)>>,
        usage_counts: Mutex<Vec<(String, Vec<(String, String)>)>>,
    }

    struct MockSpan {
        store: Arc<RecordedTelemetry>,
    }

    impl TelemetrySpanHandle for MockSpan {
        fn set_tag(&self, key: &str, value: &str) {
            self.store
                .span_tags
                .lock()
                .unwrap()
                .push((key.to_owned(), value.to_owned()));
        }
        fn set_data(&self, _key: &str, _value: JsonValue) {}
        fn set_status(&self, _status: SpanStatus) {}
        fn start_child(&self, op: &str, description: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
            self.store
                .spans
                .lock()
                .unwrap()
                .push((op.to_owned(), description.to_owned()));
            Some(Box::new(MockSpan {
                store: Arc::clone(&self.store),
            }))
        }
        fn finish(self: Box<Self>) {}
        fn discard(self: Box<Self>) {}
    }

    struct MockTelemetryBackend {
        store: Arc<RecordedTelemetry>,
    }

    impl TelemetryBackend for MockTelemetryBackend {
        fn start(&self, _config: &ResolvedTelemetryConfig, _prefs: TelemetryPreferences) -> bool {
            true
        }
        fn update_preferences(&self, _prefs: TelemetryPreferences) {}
        fn set_tag(&self, _key: &str, _value: &str) {}
        fn add_breadcrumb(&self, _category: &str, _message: &str) {}
        fn capture_error(&self, _logger: &str, _message: &str) -> bool {
            true
        }
        fn start_transaction(&self, name: &str, op: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
            self.store
                .spans
                .lock()
                .unwrap()
                .push((op.to_owned(), name.to_owned()));
            Some(Box::new(MockSpan {
                store: Arc::clone(&self.store),
            }))
        }
        fn record_usage_count(&self, name: &str, _value: i64, attrs: &[(&str, &str)]) -> bool {
            self.store.usage_counts.lock().unwrap().push((
                name.to_owned(),
                attrs
                    .iter()
                    .map(|(k, v)| ((*k).to_owned(), (*v).to_owned()))
                    .collect(),
            ));
            true
        }
        fn record_usage_distribution(
            &self,
            _name: &str,
            _value: f64,
            _unit: Option<&str>,
            _attrs: &[(&str, &str)],
        ) -> bool {
            true
        }
        fn record_usage_gauge(
            &self,
            _name: &str,
            _value: f64,
            _unit: Option<&str>,
            _attrs: &[(&str, &str)],
        ) -> bool {
            true
        }
        fn flush(&self, _timeout_ms: u64) -> bool {
            true
        }
        fn shutdown(&self, _end_session: bool) {}
    }

    fn make_test_core(project_dir: &std::path::Path) -> (Arc<Mutex<EngineCore>>, Arc<RecordedTelemetry>) {
        let store = Arc::new(RecordedTelemetry::default());
        let telemetry = Arc::new(TelemetryManager::new(Arc::new(MockTelemetryBackend {
            store: Arc::clone(&store),
        })));
        let prefs = TelemetryPreferences {
            crash_reports: true,
            session_health: true,
            performance_traces: true,
            product_usage: true,
        };
        let _ = telemetry.init(TelemetryConfig {
            dsn: "https://abc@example.com/1".to_owned(),
            release: "1.0.0".to_owned(),
            environment: "test".to_owned(),
            app_name: "mercury_editor".to_owned(),
            component: "editor".to_owned(),
            preferences: prefs,
            ..Default::default()
        });

        let mut core = EngineCore::new(None, None);
        core.telemetry = telemetry;
        let mproj = std::fs::read_dir(project_dir)
            .unwrap()
            .filter_map(Result::ok)
            .map(|e| e.path())
            .find(|p| p.extension().and_then(|e| e.to_str()) == Some("mproj"))
            .unwrap();
        let proj = ProjectFile::load(&mproj).unwrap();
        core.project = Some(proj);
        (Arc::new(Mutex::new(core)), store)
    }

    fn test_ctx() -> CallContext {
        CallContext {
            client: "test".to_owned(),
            read_only: false,
            server_endpoint: "127.0.0.1:0".to_owned(),
            editor_version: "1.0.0-test".to_owned(),
        }
    }

    fn make_instrumented_host(core: Arc<Mutex<EngineCore>>) -> Arc<InstrumentedRpcHost> {
        let core_host = Arc::new(EditorCoreUiHost { core: core.clone() });
        let build_host = Arc::new(EditorBuildPlayHost { core: core.clone() });
        let scene_host = Arc::new(EditorSceneRuntimeHost { core: core.clone() });
        let router = Arc::new(
            RpcToolRouter::new(core_host)
                .with_build_play(build_host)
                .with_scene(scene_host),
        );
        let telemetry = Arc::clone(&core.lock().unwrap().telemetry);
        Arc::new(InstrumentedRpcHost {
            inner: router,
            telemetry,
        })
    }

    #[cfg(unix)]
    #[tokio::test(flavor = "multi_thread", worker_threads = 4)]
    async fn get_editor_state_stays_fast_while_inspect_and_play_start_block() {
        use std::os::unix::fs::PermissionsExt;

        let _env_guard = TEST_PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let tmp = TempDir::new().unwrap();
        let mproj = create_project(tmp.path(), "ConcTest", false).unwrap();
        let proj_dir = mproj.parent().unwrap().to_path_buf();

        // Mock player sleeps 0.4s during headless inspect and --dump-schema so we can prove
        // concurrent get_editor_state RPCs do NOT stall on the global EngineCore mutex.
        let mock_player = tmp.path().join("mock_slow_player.sh");
        let script = r#"#!/bin/sh
if [ "$2" = "--dump-schema" ]; then
  sleep 0.35
  printf '[mschema]\nformat = 2\n' > "$3"
  exit 0
fi
if [ "$4" = "--headless" ] || [ "$5" = "--headless" ]; then
  sleep 0.45
  if [ -n "$MERCURY_INPUT_SCRIPT" ] && [ -f "$MERCURY_INPUT_SCRIPT" ]; then
    while IFS= read -r line; do
      case "$line" in
        *\ dump\ *)
          rel=$(printf '%s' "$line" | awk '{print $3}')
          printf '{"nodes":[{"name":"Root","path":"Root"}]}\n' > "$rel"
          ;;
      esac
    done < "$MERCURY_INPUT_SCRIPT"
  fi
  exit 0
fi
if [ -n "$MERCURY_STATUS_FILE" ]; then
  printf '{"frames":1,"paused":true}\n' > "$MERCURY_STATUS_FILE"
fi
while IFS= read -r _line; do :; done
"#;
        std::fs::write(&mock_player, script).unwrap();
        std::fs::set_permissions(&mock_player, std::fs::Permissions::from_mode(0o755)).unwrap();

        let prev = std::env::var_os("MERCURY_PLAYER_PATH");
        // SAFETY: serialized by TEST_PLAYER_ENV_LOCK.
        unsafe {
            std::env::set_var("MERCURY_PLAYER_PATH", &mock_player);
        }

        let (core, telemetry_store) = make_test_core(&proj_dir);
        let host = make_instrumented_host(core.clone());

        // 1. Fire slow inspect_runtime_entity and concurrent get_editor_state in parallel.
        let h_inspect = Arc::clone(&host);
        let inspect_task = tokio::spawn(async move {
            h_inspect
                .invoke(
                    test_ctx(),
                    "inspect_runtime_entity",
                    &json!({"frames": 5, "dump_at": [5]}).to_string(),
                )
                .await
        });

        tokio::time::sleep(Duration::from_millis(60)).await;
        let t_state = Instant::now();
        let state_out = host
            .invoke(test_ctx(), "get_editor_state", "{}")
            .await;
        let state_elapsed = t_state.elapsed();
        assert!(state_out.ok, "get_editor_state failed: {:?}", state_out.result);
        assert!(
            state_elapsed < Duration::from_millis(150),
            "get_editor_state must not stall behind inspect_runtime_entity (took {state_elapsed:?})"
        );

        let inspect_out = inspect_task.await.unwrap();
        assert!(inspect_out.ok, "inspect failed: {:?}", inspect_out.result);
        assert_eq!(inspect_out.result["ok"], true);
        assert!(inspect_out.result["dumps"].get("5").is_some());

        // Verify all 4 child Sentry spans were recorded inside inspect_runtime_entity.
        let spans = telemetry_store.spans.lock().unwrap().clone();
        for expected_op in [
            "inspect.resolve_executable",
            "inspect.write_script",
            "inspect.spawn_headless",
            "inspect.parse_dumps",
        ] {
            assert!(
                spans.iter().any(|(op, _)| op == expected_op),
                "missing expected child span {expected_op} in {spans:?}"
            );
        }

        // 2. Fire play_start with paused=true (wait omitted -> defaults to wait=true)
        //    and verify get_editor_state remains unblocked while play_start waits!
        let h_play = Arc::clone(&host);
        let play_task = tokio::spawn(async move {
            h_play
                .invoke(
                    test_ctx(),
                    "play_start",
                    &json!({"paused": true, "timeout_s": 15}).to_string(),
                )
                .await
        });

        tokio::time::sleep(Duration::from_millis(60)).await;
        let t_state2 = Instant::now();
        let state_out2 = host
            .invoke(test_ctx(), "get_editor_state", "{}")
            .await;
        let state_elapsed2 = t_state2.elapsed();
        assert!(state_out2.ok);
        assert!(
            state_elapsed2 < Duration::from_millis(150),
            "get_editor_state must not stall behind play_start wait (took {state_elapsed2:?})"
        );

        let play_out = play_task.await.unwrap();
        assert!(play_out.ok, "play_start failed: {:?}", play_out.result);
        assert_eq!(play_out.result["state"], "running");

        // Stop play session cleanly.
        let stop_out = host
            .invoke(test_ctx(), "play_stop", "{}")
            .await;
        assert!(stop_out.ok);

        // 3. Explicit wait=false with paused=true returns immediately while still building.
        let t_nowait = Instant::now();
        let nowait_out = host
            .invoke(
                test_ctx(),
                "play_start",
                &json!({"paused": true, "wait": false}).to_string(),
            )
            .await;
        let nowait_elapsed = t_nowait.elapsed();
        assert!(nowait_out.ok, "play_start wait=false failed: {:?}", nowait_out.result);
        assert_eq!(nowait_out.result["state"], "building");
        assert!(
            nowait_elapsed < Duration::from_millis(200),
            "play_start wait=false should return immediately (took {nowait_elapsed:?})"
        );
        let _ = host.invoke(test_ctx(), "play_stop", "{}").await;

        // SAFETY: serialized by TEST_PLAYER_ENV_LOCK.
        unsafe {
            if let Some(v) = prev {
                std::env::set_var("MERCURY_PLAYER_PATH", v);
            } else {
                std::env::remove_var("MERCURY_PLAYER_PATH");
            }
        }
    }

    #[cfg(unix)]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn play_start_and_build_scripts_record_failed_stage_and_incremental_telemetry() {
        use std::os::unix::fs::PermissionsExt;

        let _env_guard = TEST_PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let tmp = TempDir::new().unwrap();
        let mproj = create_project(tmp.path(), "StageTel", false).unwrap();
        let proj_dir = mproj.parent().unwrap().to_path_buf();

        // Add pre_build_commands to an untrusted project -> must fail at stage=pre_build.
        let mut proj = ProjectFile::load(&mproj).unwrap();
        assert!(proj.set_pre_build_commands(&[vec!["/usr/bin/true".to_string()]]));
        proj.save().unwrap();

        let mock_player = tmp.path().join("mock_fail_schema.sh");
        std::fs::write(&mock_player, "#!/bin/sh\nexit 1\n").unwrap();
        std::fs::set_permissions(&mock_player, std::fs::Permissions::from_mode(0o755)).unwrap();

        let prev = std::env::var_os("MERCURY_PLAYER_PATH");
        // SAFETY: serialized by TEST_PLAYER_ENV_LOCK.
        unsafe {
            std::env::set_var("MERCURY_PLAYER_PATH", &mock_player);
        }

        let (core, telemetry_store) = make_test_core(&proj_dir);
        let host = make_instrumented_host(core.clone());

        // 1. Untrusted build_scripts fails at failed_stage=pre_build.
        let out = host
            .invoke(test_ctx(), "build_scripts", "{}")
            .await;
        assert!(!out.ok);
        assert_eq!(out.result["failed_stage"], "pre_build");

        // 2. skip_pre_build=true skips pre_build and reaches schema_dump, which fails with exit 1 -> failed_stage=schema_dump.
        let out2 = host
            .invoke(
                test_ctx(),
                "play_start",
                &json!({"paused": true, "skip_pre_build": true, "timeout_s": 10}).to_string(),
            )
            .await;
        assert!(!out2.ok);
        assert_eq!(out2.result["failed_stage"], "schema_dump");

        let counts = telemetry_store.usage_counts.lock().unwrap().clone();
        let has_pre_build = counts.iter().any(|(name, attrs)| {
            name == "mercury.editor.play.invoked"
                && attrs.iter().any(|(k, v)| k == "mode" && v == "build_only")
                && attrs.iter().any(|(k, v)| k == "failed_stage" && v == "pre_build")
                && attrs.iter().any(|(k, v)| k == "incremental" && (v == "true" || v == "false"))
        });
        assert!(
            has_pre_build,
            "expected mercury.editor.play.invoked with failed_stage=pre_build and incremental in {counts:?}"
        );

        let has_schema_dump = counts.iter().any(|(name, attrs)| {
            name == "mercury.editor.play.invoked"
                && attrs.iter().any(|(k, v)| k == "mode" && v == "play")
                && attrs.iter().any(|(k, v)| k == "failed_stage" && v == "schema_dump")
                && attrs.iter().any(|(k, v)| k == "incremental" && (v == "true" || v == "false"))
        });
        assert!(
            has_schema_dump,
            "expected mercury.editor.play.invoked with failed_stage=schema_dump and incremental in {counts:?}"
        );

        // SAFETY: serialized by TEST_PLAYER_ENV_LOCK.
        unsafe {
            if let Some(v) = prev {
                std::env::set_var("MERCURY_PLAYER_PATH", v);
            } else {
                std::env::remove_var("MERCURY_PLAYER_PATH");
            }
        }
    }

    #[tokio::test]
    async fn validate_project_reloads_updated_scripts_mschema_from_disk() {
        let tmp = tempfile::tempdir().unwrap();
        let proj_dir = tmp.path().join("schema_refresh_proj");
        std::fs::create_dir_all(proj_dir.join("maps")).unwrap();
        std::fs::create_dir_all(proj_dir.join(".mercury")).unwrap();
        std::fs::write(
            proj_dir.join("game.mproj"),
            "[project]\nformat = 2\n\n[project.props]\nname = \"SchemaRefresh\"\nmain_map = \"res://maps/main.mmap\"\n",
        )
        .unwrap();
        std::fs::write(
            proj_dir.join(".mercury").join("scripts.mschema"),
            "[mschema]\nformat = 2\n\n[[script]]\nname = \"Thruster\"\n\n[[field]]\nscript = \"Thruster\"\nname = \"speed\"\n[field.props]\ndefault = 5.0\n",
        )
        .unwrap();
        std::fs::write(
            proj_dir.join("maps").join("main.mmap"),
            "[mmap]\nformat = 2\n\n[[node]]\nname = \"Ship\"\n\n[[component]]\nnode = \".\"\ntype = \"Thruster\"\n[component.props]\nspeed = 5.0\n",
        )
        .unwrap();

        let (core, _telemetry) = make_test_core(&proj_dir);
        let host = make_instrumented_host(core.clone());

        // Initial validate_project succeeds against the initial scripts.mschema.
        let out1 = host.invoke(test_ctx(), "validate_project", "{}").await;
        assert!(out1.ok, "initial validate failed: {:?}", out1.result);
        assert_eq!(
            out1.result["has_errors"].as_bool(),
            Some(false),
            "{}",
            out1.result
        );

        // Referencing an unknown field `boost` before scripts.mschema is updated
        // must be flagged as an error by the cached schema.
        std::fs::write(
            proj_dir.join("maps").join("main.mmap"),
            "[mmap]\nformat = 2\n\n[[node]]\nname = \"Ship\"\n\n[[component]]\nnode = \".\"\ntype = \"Thruster\"\n[component.props]\nspeed = 5.0\nboost = 2.5\n",
        )
        .unwrap();
        let out_err = host.invoke(test_ctx(), "validate_project", "{}").await;
        assert!(out_err.ok);
        assert_eq!(
            out_err.result["has_errors"].as_bool(),
            Some(true),
            "expected unknown field error before schema refresh, got: {}",
            out_err.result
        );

        // Simulate an external `mercury build` adding a new Reflect() field to
        // .mercury/scripts.mschema without running `mercury editor build`.
        std::fs::write(
            proj_dir.join(".mercury").join("scripts.mschema"),
            "[mschema]\nformat = 2\n\n[[script]]\nname = \"Thruster\"\n\n[[field]]\nscript = \"Thruster\"\nname = \"speed\"\n[field.props]\ndefault = 5.0\n\n[[field]]\nscript = \"Thruster\"\nname = \"boost\"\n[field.props]\ndefault = 1.0\n",
        )
        .unwrap();

        // Editor must automatically refresh scripts.mschema from disk so
        // `boost` is recognized rather than flagged as an unknown field.
        let out2 = host.invoke(test_ctx(), "validate_project", "{}").await;
        assert!(out2.ok, "second validate failed: {:?}", out2.result);
        assert_eq!(
            out2.result["has_errors"].as_bool(),
            Some(false),
            "expected zero errors after external scripts.mschema refresh, got: {}",
            out2.result
        );
    }
}
