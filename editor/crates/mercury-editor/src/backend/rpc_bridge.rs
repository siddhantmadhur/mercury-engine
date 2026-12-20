// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `tonic` gRPC server bridge (`RpcRuntime`) wiring `CoreUiHost`,
//! `BuildPlayHost`, and `SceneRuntimeHost` directly to `EngineCore` with ZERO
//! `LegacyToolFallback` and ZERO C++ FFI.

use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use glam::{Mat4, Vec3};
use mercury_build::{
    AssertionSpec, HotReloadScriptRequest, InspectRuntimeEntityRequest, LiveOverridesAction,
    PlayRecordRequest, PlaySession, PlayStartOptions, PlayStepRequest, ProfileSimRequest,
    ReleaseBuildOptions, ReleaseTarget, ScriptKind, TestGameplayRequest, compression_from_name,
    create_script, default_output, get_editor_version_info, sdk_cmake_dir,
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
use crate::backend::telemetry::{SpanStatus, TelemetryManager};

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
            let tx = telemetry.start_transaction(&tool_name, "rpc.tool");
            let out = inner.invoke(ctx, &tool_name, &args).await;
            let ok_str = if out.ok { "true" } else { "false" };
            if let Some(tx) = tx {
                tx.set_tag("tool", &tool_name);
                tx.set_tag("ok", ok_str);
                tx.set_status(if out.ok {
                    SpanStatus::Ok
                } else {
                    SpanStatus::Error
                });
                tx.finish();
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
        let g = self.core.lock().unwrap_or_else(|e| e.into_inner());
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
        Box::pin(async move {
            tokio::task::spawn_blocking(move || dispatch_build_play_sync(&core, &tool_name, &args_owned))
                .await
                .unwrap_or_else(|e| ToolOutput::err(format!("build/play worker panicked: {e}")))
        })
    }
}

fn dispatch_build_play_sync(
    core_arc: &Arc<Mutex<EngineCore>>,
    tool: &str,
    args: &JsonValue,
) -> ToolOutput {
    if tool == "play_logs" {
        let host = EditorCoreUiHost {
            core: core_arc.clone(),
        };
        return handle_play_logs_from_console(&host, args);
    }

    let mut g = core_arc.lock().unwrap_or_else(|e| e.into_inner());
    match tool {
        "build_scripts" => {
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
            let trust = g.build_trust();
            g.play_session.build(&proj, &trust);
            ToolOutput::ok(json!({"started": true, "state": "building"}))
        }
        "scaffold_script" => {
            let Some(proj) = g.project.as_ref() else {
                return ToolOutput::err("no project is open");
            };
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
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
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
            if let Some(p) = args.get("start_paused").and_then(JsonValue::as_bool) {
                opts.start_paused = p;
            }
            if let Some(ign) = args.get("ignore_user_input").and_then(JsonValue::as_bool) {
                opts.ignore_user_input = ign;
            }
            if g.settings.show_metal_hud {
                opts.extra_env.push("MTL_HUD_ENABLED=1".to_string());
            }
            let trust = g.build_trust();
            g.play_session.play(&proj, &trust, opts);
            ToolOutput::ok(g.play_session.play_status(Some(&proj)))
        }
        "play_stop" => {
            g.play_session.stop();
            ToolOutput::ok(json!({"stopped": true}))
        }
        "play_status" => {
            let proj = g.project.as_ref();
            ToolOutput::ok(g.play_session.play_status(proj))
        }
        "play_pause" => match g.play_session.play_pause() {
            Ok(v) => ToolOutput::ok(v),
            Err(e) => ToolOutput::err(e),
        },
        "play_resume" => {
            let restore = args
                .get("restore_user_input")
                .and_then(JsonValue::as_bool)
                .unwrap_or(true);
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
            match g.play_session.play_dump(&nodes, Duration::from_secs(10)) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_capture" => {
            let w = args.get("width").and_then(JsonValue::as_u64).unwrap_or(1280) as u32;
            let h = args.get("height").and_then(JsonValue::as_u64).unwrap_or(720) as u32;
            match g.play_session.play_capture(w, h, Duration::from_secs(15)) {
                Ok(v) => {
                    let mut images = Vec::new();
                    if let Some(p) = v.get("path").and_then(JsonValue::as_str)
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
            let req: PlayStepRequest =
                serde_json::from_value(args.clone()).unwrap_or_default();
            match g.play_session.play_step(&req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "play_record" => {
            let req: PlayRecordRequest =
                serde_json::from_value(args.clone()).unwrap_or_default();
            match g.play_session.play_record(&req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "inspect_runtime_entity" => {
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
            let req = InspectRuntimeEntityRequest {
                map: args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .map(String::from)
                    .unwrap_or_else(|| proj.main_map()),
                frames: args.get("frames").and_then(JsonValue::as_u64).unwrap_or(10) as u32,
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
                input_lines: args
                    .get("input_lines")
                    .and_then(JsonValue::as_array)
                    .map(|a| {
                        a.iter()
                            .filter_map(JsonValue::as_str)
                            .map(String::from)
                            .collect()
                    })
                    .unwrap_or_default(),
            };
            let trust = g.build_trust();
            match g.play_session.inspect_runtime_entity(&proj, &trust, &req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "hot_reload_status" => ToolOutput::ok(g.play_session.hot_reload_status()),
        "hot_reload_asset" => {
            let path = args.get("path").and_then(JsonValue::as_str).unwrap_or("");
            match g.play_session.hot_reload_asset(path) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "hot_reload_script" => {
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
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
            let trust = g.build_trust();
            match g.play_session.hot_reload_script(&proj, &trust, &req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "live_get_property" => {
            let node = args.get("node").and_then(JsonValue::as_str).unwrap_or("");
            let comp = args
                .get("component")
                .and_then(JsonValue::as_str)
                .unwrap_or("");
            let field = args.get("field").and_then(JsonValue::as_str).unwrap_or("");
            match g.play_session.live_get_property(node, comp, field) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "live_set_property" => {
            let node = args.get("node").and_then(JsonValue::as_str).unwrap_or("");
            let comp = args
                .get("component")
                .and_then(JsonValue::as_str)
                .unwrap_or("");
            let field = args.get("field").and_then(JsonValue::as_str).unwrap_or("");
            let val = args.get("value").cloned().unwrap_or(JsonValue::Null);
            match g.play_session.live_set_property(node, comp, field, val) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "live_set_material" => {
            let path = args.get("path").and_then(JsonValue::as_str).unwrap_or("");
            let field = args.get("field").and_then(JsonValue::as_str).unwrap_or("");
            let val = args.get("value").cloned().unwrap_or(JsonValue::Null);
            let persist = args
                .get("persist")
                .and_then(JsonValue::as_bool)
                .unwrap_or(false);
            match g.play_session.live_set_material(path, field, val, persist) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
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
            match g.play_session.live_overrides(action) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "test_gameplay" => {
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
            let assertions: Vec<AssertionSpec> = args
                .get("assertions")
                .and_then(|v| serde_json::from_value(v.clone()).ok())
                .unwrap_or_default();
            let req = TestGameplayRequest {
                map: args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .map(String::from)
                    .unwrap_or_else(|| proj.main_map()),
                frames: args.get("frames").and_then(JsonValue::as_u64).unwrap_or(60) as u32,
                input_lines: args
                    .get("input_lines")
                    .and_then(JsonValue::as_array)
                    .map(|a| {
                        a.iter()
                            .filter_map(JsonValue::as_str)
                            .map(String::from)
                            .collect()
                    })
                    .unwrap_or_default(),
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
                    .get("capture_frames")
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
            let trust = g.build_trust();
            match g.play_session.test_gameplay(&proj, &trust, &req) {
                Ok(v) => ToolOutput::ok(v),
                Err(e) => ToolOutput::err(e),
            }
        }
        "profile_simulation_frame" => {
            let Some(proj) = g.project.clone() else {
                return ToolOutput::err("no project is open");
            };
            let req = ProfileSimRequest {
                map: args
                    .get("map")
                    .and_then(JsonValue::as_str)
                    .map(String::from)
                    .unwrap_or_else(|| proj.main_map()),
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
            let trust = g.build_trust();
            match g.play_session.profile_simulation_frame(&proj, &trust, &req) {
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
        Box::pin(async move {
            tokio::task::spawn_blocking(move || dispatch_scene_sync(&core, &tool_name, &args_owned))
                .await
                .unwrap_or_else(|e| ToolOutput::err(format!("scene worker panicked: {e}")))
        })
    }
}

fn dispatch_scene_sync(
    core_arc: &Arc<Mutex<EngineCore>>,
    tool: &str,
    args: &JsonValue,
) -> ToolOutput {
    let mut g = core_arc.lock().unwrap_or_else(|e| e.into_inner());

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
