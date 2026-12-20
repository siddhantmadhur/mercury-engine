// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! High-level typed Phase 6 IPC client methods for [`WorkerSession`] and
//! [`RuntimeSupervisor`], plus [`WorkerSessionState`] crash-resilience resync.

use crate::protocol::{
    ApplySceneDeltaResult, BakeLightProbesParams, BakeLightProbesResult, BakeProgressEvent,
    CaptureResult, CaptureViewportParams, GetNodeBoundsParams, GetNodeBoundsResult,
    InspectAssetParams, InspectAssetResult, LoadCookedMapParams, LoadCookedMapResult,
    LoadCookedUiParams, LoadCookedUiResult, NodeBoundsEntry, PickAtParams, PickResult,
    PreviewAudioClipParams, PreviewAudioClipResult, RaycastHit, RaycastParams, RaycastResult,
    ReloadCookedAssetResult, RenderAssetPreviewParams, RenderFrameParams, RenderFrameResult,
    ResizeSurfaceParams, SceneDelta, SetCameraParams, SetCameraResult, SetProjectRootParams,
    SetProjectRootResult, SetSelectedUidParams, SetSelectedUidResult, SetTelemetryParams,
    SetTelemetryResult, StopAudioPreviewParams,
    StopAudioPreviewResult, SurfaceKind, UiPreviewKeyParams, UiPreviewKeyResult,
    UiPreviewPointerParams, UiPreviewPointerResult, methods, msgpack_bytes,
};
use crate::supervisor::{RuntimeSupervisor, WorkerSession};
use serde::Serialize;
use serde::ser::SerializeSeq;
use serde_json::Value;
use std::collections::{BTreeMap, HashMap};
use std::io;

// ============================================================================
// Borrowed zero-copy wire helpers for binary payloads
// ============================================================================

#[derive(Serialize)]
struct LoadCookedMapWire<'a> {
    #[serde(with = "msgpack_bytes")]
    flatbuf_bytes: &'a [u8],
    #[serde(skip_serializing_if = "Option::is_none")]
    map_path: Option<&'a str>,
}

#[derive(Serialize)]
struct ReloadCookedAssetWire<'a> {
    res_path: &'a str,
    #[serde(with = "msgpack_bytes")]
    data: &'a [u8],
}

struct BorrowedBinSlice<'a>(&'a [u8]);

impl Serialize for BorrowedBinSlice<'_> {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: serde::Serializer,
    {
        serializer.serialize_bytes(self.0)
    }
}

struct BorrowedBinSliceVec<'a>(&'a [&'a [u8]]);

impl Serialize for BorrowedBinSliceVec<'_> {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: serde::Serializer,
    {
        let mut seq = serializer.serialize_seq(Some(self.0.len()))?;
        for slice in self.0 {
            seq.serialize_element(&BorrowedBinSlice(slice))?;
        }
        seq.end()
    }
}

#[derive(Serialize)]
struct LoadCookedUiWire<'a> {
    #[serde(with = "msgpack_bytes")]
    uxml_fb: &'a [u8],
    #[serde(skip_serializing_if = "is_empty_slice")]
    uss_fbs: BorrowedBinSliceVec<'a>,
    #[serde(skip_serializing_if = "Option::is_none")]
    canvas_w: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    canvas_h: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    theme: Option<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    background: Option<[f32; 4]>,
}

fn is_empty_slice(v: &BorrowedBinSliceVec<'_>) -> bool {
    v.0.is_empty()
}

// ============================================================================
// WorkerSessionState (crash-resilience snapshot & replay)
// ============================================================================

/// Snapshot of mutable session state tracked by [`RuntimeSupervisor`] so that
/// after an unexpected worker crash (`SIGKILL`), the freshly respawned
/// `mercury_runtime_host` is automatically restored to the exact pre-crash
/// project, surfaces, scene, selection, cameras, cooked UI, and hot-reloaded
/// assets.
#[derive(Clone, Debug, Default)]
pub struct WorkerSessionState {
    pub project_root: Option<SetProjectRootParams>,
    pub cooked_map: Option<LoadCookedMapParams>,
    pub pending_deltas: Vec<SceneDelta>,
    pub selected_uid: Option<u64>,
    pub cameras: HashMap<SurfaceKind, SetCameraParams>,
    pub surfaces: HashMap<SurfaceKind, ResizeSurfaceParams>,
    pub cooked_ui: Option<LoadCookedUiParams>,
    pub reloaded_assets: BTreeMap<String, Vec<u8>>,
    pub telemetry_crash_reports: Option<bool>,
}

impl WorkerSessionState {
    /// Record an applied [`SceneDelta`], coalescing consecutive transform-only
    /// deltas per node UID so long gizmo drags stay bounded in memory.
    pub fn record_scene_delta(&mut self, delta: &SceneDelta) {
        if delta.is_empty() {
            return;
        }
        let is_transform_only = delta.nodes_added.is_empty()
            && delta.nodes_updated.is_empty()
            && delta.nodes_removed.is_empty();

        if is_transform_only
            && let Some(last) = self.pending_deltas.last_mut()
            && last.nodes_added.is_empty()
            && last.nodes_updated.is_empty()
            && last.nodes_removed.is_empty()
        {
            for tr in &delta.set_transforms {
                if let Some(existing) = last.set_transforms.iter_mut().find(|e| e.uid == tr.uid) {
                    if tr.position.is_some() {
                        existing.position = tr.position;
                    }
                    if tr.rotation.is_some() {
                        existing.rotation = tr.rotation;
                        existing.rotation_quat = None;
                    }
                    if tr.rotation_quat.is_some() {
                        existing.rotation_quat = tr.rotation_quat;
                        existing.rotation = None;
                    }
                    if tr.scale.is_some() {
                        existing.scale = tr.scale;
                    }
                } else {
                    last.set_transforms.push(tr.clone());
                }
            }
            return;
        }

        self.pending_deltas.push(delta.clone());
    }

    /// Record a `SetCamera` update into the per-surface camera cache.
    pub fn record_camera(&mut self, params: &SetCameraParams) {
        let surface = params.surface.unwrap_or(SurfaceKind::MainViewport);
        let entry = self
            .cameras
            .entry(surface)
            .or_insert_with(|| SetCameraParams {
                surface: Some(surface),
                ..Default::default()
            });
        entry.merge_from(params);
        entry.surface = Some(surface);
    }

    /// Replay the entire captured session state onto a freshly spawned and
    /// handshaken [`WorkerSession`].
    pub fn resync_session(&self, session: &mut WorkerSession) -> io::Result<()> {
        if let Some(enabled) = self.telemetry_crash_reports {
            let _ = session.set_telemetry(enabled);
        }

        if let Some(proj) = &self.project_root {
            session.set_project_root(&proj.project_root, proj.cooked_profile.as_deref())?;
        }

        let mut surfaces: Vec<&ResizeSurfaceParams> = self.surfaces.values().collect();
        surfaces.sort_by_key(|s| s.surface.to_mach_id());
        for surf in surfaces {
            session.resize_surface(surf.surface, surf.width, surf.height, surf.scale_factor)?;
        }

        if let Some(map) = &self.cooked_map {
            session.load_cooked_map(&map.flatbuf_bytes, map.map_path.as_deref())?;
        }

        for delta in &self.pending_deltas {
            session.apply_scene_delta(delta)?;
        }

        if let Some(uid) = self.selected_uid {
            session.set_selected_uid(Some(uid))?;
        }

        let mut cameras: Vec<(&SurfaceKind, &SetCameraParams)> = self.cameras.iter().collect();
        cameras.sort_by_key(|(k, _)| k.to_mach_id());
        for (surface, cam) in cameras {
            let mut replay_cam = cam.clone();
            replay_cam.surface = Some(*surface);
            replay_cam.render_immediately = Some(false);
            session.set_camera(&replay_cam)?;
        }

        if let Some(ui) = &self.cooked_ui {
            session.load_cooked_ui_with_params(ui)?;
        }

        for (res_path, data) in &self.reloaded_assets {
            session.reload_cooked_asset(res_path, data)?;
        }

        Ok(())
    }
}

// ============================================================================
// WorkerSession Phase 6 Typed Client API
// ============================================================================

impl WorkerSession {
    /// Dynamically toggle opt-in Sentry crash reporting inside `mercury_runtime_host`.
    pub fn set_telemetry(&mut self, crash_reports: bool) -> io::Result<SetTelemetryResult> {
        self.request(
            methods::SET_TELEMETRY,
            &SetTelemetryParams { crash_reports },
        )
    }

    /// Configure the active Mercury project root and optional cooked profile.
    pub fn set_project_root(
        &mut self,
        project_root: &str,
        cooked_profile: Option<&str>,
    ) -> io::Result<SetProjectRootResult> {
        self.request(
            methods::SET_PROJECT_ROOT,
            &SetProjectRootParams {
                project_root: project_root.to_owned(),
                cooked_profile: cooked_profile.map(str::to_owned),
            },
        )
    }

    /// Load a FlatBuffers-cooked `CookedMap` (`"MMAP"`) into the worker scene.
    pub fn load_cooked_map(
        &mut self,
        flatbuf_bytes: &[u8],
        map_path: Option<&str>,
    ) -> io::Result<LoadCookedMapResult> {
        self.request(
            methods::LOAD_COOKED_MAP,
            &LoadCookedMapWire {
                flatbuf_bytes,
                map_path,
            },
        )
    }

    /// Apply an incremental [`SceneDelta`] (transform-only fast path or structural edit).
    pub fn apply_scene_delta(&mut self, delta: &SceneDelta) -> io::Result<ApplySceneDeltaResult> {
        self.request(methods::APPLY_SCENE_DELTA, delta)
    }

    /// Set or clear the selected scene node UID (drives the orange selection outline).
    pub fn set_selected_uid(&mut self, uid: Option<u64>) -> io::Result<SetSelectedUidResult> {
        self.request(methods::SET_SELECTED_UID, &SetSelectedUidParams { uid })
    }

    /// Hot-reload an in-memory cooked asset (`MAST`/`MMDL`/KTX2/`MUIX`/`MUSS`/etc.).
    pub fn reload_cooked_asset(
        &mut self,
        res_path: &str,
        data: &[u8],
    ) -> io::Result<ReloadCookedAssetResult> {
        self.request(
            methods::RELOAD_COOKED_ASSET,
            &ReloadCookedAssetWire { res_path, data },
        )
    }

    /// Update viewport or camera-preview camera state (optionally rendering immediately).
    pub fn set_camera(&mut self, params: &SetCameraParams) -> io::Result<SetCameraResult> {
        self.request(methods::SET_CAMERA, params)
    }

    /// Render the specified surface into its 3-slot ring and wait for `FrameReady`.
    pub fn render_frame(&mut self, surface: SurfaceKind) -> io::Result<RenderFrameResult> {
        self.request(methods::RENDER_FRAME, &RenderFrameParams { surface })
    }

    /// Render an offscreen PNG snapshot of the main viewport (with optional camera override).
    pub fn capture_viewport(
        &mut self,
        params: &CaptureViewportParams,
    ) -> io::Result<CaptureResult> {
        self.request(methods::CAPTURE_VIEWPORT, params)
    }

    /// Render a PNG thumbnail/turntable preview for an asset (`res://...`).
    pub fn render_asset_preview(
        &mut self,
        res_path: &str,
        yaw: f32,
        pitch: f32,
        zoom: f32,
        width: u32,
        height: u32,
    ) -> io::Result<CaptureResult> {
        self.render_asset_preview_with_params(&RenderAssetPreviewParams {
            res_path: res_path.to_owned(),
            yaw: Some(yaw),
            pitch: Some(pitch),
            zoom: Some(zoom),
            width: Some(width),
            height: Some(height),
        })
    }

    /// Render an asset preview using explicit [`RenderAssetPreviewParams`].
    pub fn render_asset_preview_with_params(
        &mut self,
        params: &RenderAssetPreviewParams,
    ) -> io::Result<CaptureResult> {
        self.request(methods::RENDER_ASSET_PREVIEW, params)
    }

    /// Load cooked UXML (`"MUIX"`) + optional USS (`"MUSS"`) buffers into the UI
    /// Builder preview engine, returning Yoga-computed [`ElementLayoutRect`]s.
    pub fn load_cooked_ui(
        &mut self,
        uxml_fb: &[u8],
        uss_fbs: &[&[u8]],
        canvas_w: u32,
        canvas_h: u32,
        theme: Option<&str>,
        background: Option<[f32; 4]>,
    ) -> io::Result<LoadCookedUiResult> {
        self.request(
            methods::LOAD_COOKED_UI,
            &LoadCookedUiWire {
                uxml_fb,
                uss_fbs: BorrowedBinSliceVec(uss_fbs),
                canvas_w: Some(canvas_w),
                canvas_h: Some(canvas_h),
                theme,
                background,
            },
        )
    }

    /// Load cooked UI using owned [`LoadCookedUiParams`].
    pub fn load_cooked_ui_with_params(
        &mut self,
        params: &LoadCookedUiParams,
    ) -> io::Result<LoadCookedUiResult> {
        self.request(methods::LOAD_COOKED_UI, params)
    }

    /// Dispatch a pointer event into the live UI Builder preview.
    pub fn ui_preview_pointer(
        &mut self,
        params: &UiPreviewPointerParams,
    ) -> io::Result<UiPreviewPointerResult> {
        self.request(methods::UI_PREVIEW_POINTER, params)
    }

    /// Dispatch a keyboard event into the live UI Builder preview.
    pub fn ui_preview_key(
        &mut self,
        params: &UiPreviewKeyParams,
    ) -> io::Result<UiPreviewKeyResult> {
        self.request(methods::UI_PREVIEW_KEY, params)
    }

    /// Perform 3-tier viewport picking at screen coordinates `(x, y)`.
    pub fn pick_at(
        &mut self,
        x: f32,
        y: f32,
        viewport_w: f32,
        viewport_h: f32,
    ) -> io::Result<PickResult> {
        self.request(
            methods::PICK_AT,
            &PickAtParams {
                x,
                y,
                viewport_width: (viewport_w > 0.0).then_some(viewport_w),
                viewport_height: (viewport_h > 0.0).then_some(viewport_h),
            },
        )
    }

    /// Cast a world-space ray against scene bounds and triangle meshes.
    pub fn raycast(
        &mut self,
        origin: [f32; 3],
        dir: [f32; 3],
        max_distance: f32,
        exclude_uids: &[u64],
    ) -> io::Result<Option<RaycastHit>> {
        let res: RaycastResult = self.request(
            methods::RAYCAST,
            &RaycastParams {
                origin,
                dir,
                max_distance: Some(max_distance),
                exclude_uids: exclude_uids.to_vec(),
            },
        )?;
        Ok(res.hit)
    }

    /// Query world/local AABBs for specific node UIDs (or all scene nodes if empty).
    pub fn get_node_bounds(&mut self, uids: &[u64]) -> io::Result<Vec<NodeBoundsEntry>> {
        let res: GetNodeBoundsResult = self.request(
            methods::GET_NODE_BOUNDS,
            &GetNodeBoundsParams {
                uids: uids.to_vec(),
            },
        )?;
        Ok(res.bounds)
    }

    /// Run C++ asset introspection on `res_path` and return its metadata JSON.
    pub fn inspect_asset(&mut self, res_path: &str) -> io::Result<Value> {
        let res: InspectAssetResult = self.request(
            methods::INSPECT_ASSET,
            &InspectAssetParams {
                res_path: res_path.to_owned(),
            },
        )?;
        Ok(res.metadata)
    }

    /// Bake Embree GI light probes for the loaded scene, buffering any
    /// interleaved `BakeProgress` events cleanly (retrieve via `drain_bake_progress`).
    pub fn bake_light_probes(
        &mut self,
        params: &BakeLightProbesParams,
    ) -> io::Result<BakeLightProbesResult> {
        let timeout = self.bake_timeout();
        self.request_with_progress::<_, _, fn(&BakeProgressEvent)>(
            methods::BAKE_LIGHT_PROBES,
            params,
            Some(timeout),
            None,
        )
    }

    /// Bake Embree GI light probes while streaming each interleaved
    /// [`BakeProgressEvent`] to `on_progress` as it arrives.
    pub fn bake_light_probes_with_progress<F>(
        &mut self,
        params: &BakeLightProbesParams,
        mut on_progress: F,
    ) -> io::Result<BakeLightProbesResult>
    where
        F: FnMut(&BakeProgressEvent),
    {
        let timeout = self.bake_timeout();
        self.request_with_progress(
            methods::BAKE_LIGHT_PROBES,
            params,
            Some(timeout),
            Some(&mut on_progress),
        )
    }

    /// Start audio clip preview playback via the worker's `AudioSystem`.
    pub fn preview_audio_clip(
        &mut self,
        res_path: &str,
        volume: f32,
        loop_clip: bool,
    ) -> io::Result<PreviewAudioClipResult> {
        self.request(
            methods::PREVIEW_AUDIO_CLIP,
            &PreviewAudioClipParams {
                res_path: res_path.to_owned(),
                volume: Some(volume),
                loop_clip: Some(loop_clip),
            },
        )
    }

    /// Stop any active audio clip preview.
    pub fn stop_audio_preview(&mut self) -> io::Result<StopAudioPreviewResult> {
        self.request(methods::STOP_AUDIO_PREVIEW, &StopAudioPreviewParams {})
    }
}

// ============================================================================
// RuntimeSupervisor Phase 6 Crash-Resilient Client API
// ============================================================================

impl RuntimeSupervisor {
    /// Dynamically toggle opt-in Sentry crash reporting inside `mercury_runtime_host`
    /// and snapshot it for crash resync.
    pub fn set_telemetry(&mut self, crash_reports: bool) -> io::Result<SetTelemetryResult> {
        let res = self.with_recovery(|s| s.set_telemetry(crash_reports))?;
        self.state.telemetry_crash_reports = Some(crash_reports);
        Ok(res)
    }

    /// Configure the active Mercury project root and snapshot it for crash resync.
    pub fn set_project_root(
        &mut self,
        project_root: &str,
        cooked_profile: Option<&str>,
    ) -> io::Result<SetProjectRootResult> {
        let res = self.with_recovery(|s| s.set_project_root(project_root, cooked_profile))?;
        self.state.project_root = Some(SetProjectRootParams {
            project_root: project_root.to_owned(),
            cooked_profile: cooked_profile.map(str::to_owned),
        });
        Ok(res)
    }

    /// Load a cooked FlatBuffers map and snapshot it for crash resync (clearing
    /// prior scene deltas).
    pub fn load_cooked_map(
        &mut self,
        flatbuf_bytes: &[u8],
        map_path: Option<&str>,
    ) -> io::Result<LoadCookedMapResult> {
        let res = self.with_recovery(|s| s.load_cooked_map(flatbuf_bytes, map_path))?;
        self.state.cooked_map = Some(LoadCookedMapParams {
            flatbuf_bytes: flatbuf_bytes.to_vec(),
            map_path: map_path.map(str::to_owned),
        });
        self.state.pending_deltas.clear();
        Ok(res)
    }

    /// Apply an incremental [`SceneDelta`] and record it for crash resync.
    pub fn apply_scene_delta(&mut self, delta: &SceneDelta) -> io::Result<ApplySceneDeltaResult> {
        let res = self.with_recovery(|s| s.apply_scene_delta(delta))?;
        self.state.record_scene_delta(delta);
        Ok(res)
    }

    /// Set or clear the selected node UID and snapshot it for crash resync.
    pub fn set_selected_uid(&mut self, uid: Option<u64>) -> io::Result<SetSelectedUidResult> {
        let res = self.with_recovery(|s| s.set_selected_uid(uid))?;
        self.state.selected_uid = uid.filter(|&u| u != 0);
        Ok(res)
    }

    /// Hot-reload a cooked asset in memory and cache it for crash resync.
    pub fn reload_cooked_asset(
        &mut self,
        res_path: &str,
        data: &[u8],
    ) -> io::Result<ReloadCookedAssetResult> {
        let res = self.with_recovery(|s| s.reload_cooked_asset(res_path, data))?;
        self.state
            .reloaded_assets
            .insert(res_path.to_owned(), data.to_vec());
        Ok(res)
    }

    /// Update viewport/preview camera state and merge it into the crash-resync cache.
    pub fn set_camera(&mut self, params: &SetCameraParams) -> io::Result<SetCameraResult> {
        let res = self.with_recovery(|s| s.set_camera(params))?;
        self.state.record_camera(params);
        Ok(res)
    }

    /// Render the named surface into its 3-slot ring, automatically recovering on crash.
    pub fn render_frame(&mut self, surface: SurfaceKind) -> io::Result<RenderFrameResult> {
        self.with_recovery(|s| s.render_frame(surface))
    }

    /// Capture an offscreen PNG snapshot of the viewport, recovering on crash.
    pub fn capture_viewport(
        &mut self,
        params: &CaptureViewportParams,
    ) -> io::Result<CaptureResult> {
        self.with_recovery(|s| s.capture_viewport(params))
    }

    /// Render an asset preview PNG, recovering on crash.
    pub fn render_asset_preview(
        &mut self,
        res_path: &str,
        yaw: f32,
        pitch: f32,
        zoom: f32,
        width: u32,
        height: u32,
    ) -> io::Result<CaptureResult> {
        self.with_recovery(|s| {
            s.render_asset_preview(res_path, yaw, pitch, zoom, width, height)
        })
    }

    /// Render an asset preview PNG using explicit [`RenderAssetPreviewParams`].
    pub fn render_asset_preview_with_params(
        &mut self,
        params: &RenderAssetPreviewParams,
    ) -> io::Result<CaptureResult> {
        self.with_recovery(|s| s.render_asset_preview_with_params(params))
    }

    /// Load cooked UI (UXML + stylesheets) and snapshot it for crash resync.
    pub fn load_cooked_ui(
        &mut self,
        uxml_fb: &[u8],
        uss_fbs: &[&[u8]],
        canvas_w: u32,
        canvas_h: u32,
        theme: Option<&str>,
        background: Option<[f32; 4]>,
    ) -> io::Result<LoadCookedUiResult> {
        let res = self.with_recovery(|s| {
            s.load_cooked_ui(uxml_fb, uss_fbs, canvas_w, canvas_h, theme, background)
        })?;
        self.state.cooked_ui = Some(LoadCookedUiParams {
            uxml_fb: uxml_fb.to_vec(),
            uss_fbs: uss_fbs.iter().map(|s| s.to_vec()).collect(),
            canvas_w: Some(canvas_w),
            canvas_h: Some(canvas_h),
            theme: theme.map(str::to_owned),
            background,
        });
        Ok(res)
    }

    /// Load cooked UI using owned [`LoadCookedUiParams`] and snapshot for crash resync.
    pub fn load_cooked_ui_with_params(
        &mut self,
        params: &LoadCookedUiParams,
    ) -> io::Result<LoadCookedUiResult> {
        let res = self.with_recovery(|s| s.load_cooked_ui_with_params(params))?;
        self.state.cooked_ui = Some(params.clone());
        Ok(res)
    }

    /// Dispatch a pointer event to the UI Builder preview, recovering on crash.
    pub fn ui_preview_pointer(
        &mut self,
        params: &UiPreviewPointerParams,
    ) -> io::Result<UiPreviewPointerResult> {
        self.with_recovery(|s| s.ui_preview_pointer(params))
    }

    /// Dispatch a keyboard event to the UI Builder preview, recovering on crash.
    pub fn ui_preview_key(
        &mut self,
        params: &UiPreviewKeyParams,
    ) -> io::Result<UiPreviewKeyResult> {
        self.with_recovery(|s| s.ui_preview_key(params))
    }

    /// Perform 3-tier picking at screen coordinates `(x, y)`, recovering on crash.
    pub fn pick_at(
        &mut self,
        x: f32,
        y: f32,
        viewport_w: f32,
        viewport_h: f32,
    ) -> io::Result<PickResult> {
        self.with_recovery(|s| s.pick_at(x, y, viewport_w, viewport_h))
    }

    /// Cast a world-space ray against the scene, recovering on crash.
    pub fn raycast(
        &mut self,
        origin: [f32; 3],
        dir: [f32; 3],
        max_distance: f32,
        exclude_uids: &[u64],
    ) -> io::Result<Option<RaycastHit>> {
        self.with_recovery(|s| s.raycast(origin, dir, max_distance, exclude_uids))
    }

    /// Query node world/local bounds, recovering on crash.
    pub fn get_node_bounds(&mut self, uids: &[u64]) -> io::Result<Vec<NodeBoundsEntry>> {
        self.with_recovery(|s| s.get_node_bounds(uids))
    }

    /// Inspect an asset via the worker's C++ introspection layer, recovering on crash.
    pub fn inspect_asset(&mut self, res_path: &str) -> io::Result<Value> {
        self.with_recovery(|s| s.inspect_asset(res_path))
    }

    /// Bake GI light probes, handling interleaved `BakeProgress` events cleanly.
    pub fn bake_light_probes(
        &mut self,
        params: &BakeLightProbesParams,
    ) -> io::Result<BakeLightProbesResult> {
        self.with_recovery(|s| s.bake_light_probes(params))
    }

    /// Bake GI light probes while streaming interleaved [`BakeProgressEvent`]s
    /// to `on_progress`.
    pub fn bake_light_probes_with_progress<F>(
        &mut self,
        params: &BakeLightProbesParams,
        mut on_progress: F,
    ) -> io::Result<BakeLightProbesResult>
    where
        F: FnMut(&BakeProgressEvent),
    {
        self.with_recovery(|s| s.bake_light_probes_with_progress(params, &mut on_progress))
    }

    /// Start audio clip preview playback, recovering on crash.
    pub fn preview_audio_clip(
        &mut self,
        res_path: &str,
        volume: f32,
        loop_clip: bool,
    ) -> io::Result<PreviewAudioClipResult> {
        self.with_recovery(|s| s.preview_audio_clip(res_path, volume, loop_clip))
    }

    /// Stop audio clip preview playback, recovering on crash.
    pub fn stop_audio_preview(&mut self) -> io::Result<StopAudioPreviewResult> {
        self.with_recovery(WorkerSession::stop_audio_preview)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::protocol::TransformDelta;

    #[test]
    fn session_state_coalesces_consecutive_transform_only_deltas() {
        let mut state = WorkerSessionState::default();
        state.record_scene_delta(&SceneDelta {
            set_transforms: vec![TransformDelta {
                uid: 42,
                position: Some([1.0, 2.0, 3.0]),
                rotation: Some([0.0, 45.0, 0.0]),
                ..Default::default()
            }],
            ..Default::default()
        });
        state.record_scene_delta(&SceneDelta {
            set_transforms: vec![TransformDelta {
                uid: 42,
                position: Some([4.0, 5.0, 6.0]),
                scale: Some([2.0, 2.0, 2.0]),
                ..Default::default()
            }],
            ..Default::default()
        });

        assert_eq!(state.pending_deltas.len(), 1);
        let tr = &state.pending_deltas[0].set_transforms[0];
        assert_eq!(tr.uid, 42);
        assert_eq!(tr.position, Some([4.0, 5.0, 6.0]));
        assert_eq!(tr.rotation, Some([0.0, 45.0, 0.0]));
        assert_eq!(tr.scale, Some([2.0, 2.0, 2.0]));
    }
}
