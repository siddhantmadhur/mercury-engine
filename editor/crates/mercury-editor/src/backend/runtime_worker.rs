// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Dedicated non-blocking background IPC worker for `mercury_runtime_host`.
//!
//! All Unix-socket / Mach-port IPC with `mercury_runtime_host` runs strictly on
//! this worker thread so the GPUI UI thread NEVER blocks on socket I/O during
//! `render()`, `tick()`, mouse navigation, gizmo drags, or viewport resizes.
//!
//! Desired state updates (camera pose, surface dimensions, scene transforms,
//! cooked map reloads, selection, asset hot-reloads) are coalesced in a
//! latest-wins mailbox protected by a short-held `Mutex` + `Condvar`, while
//! presented frames (`CVPixelBuffer` on macOS, `Arc<Vec<u8>>` BGRA on SHM) are
//! published into a fast read-mostly store for zero-stall GPUI painting.

use std::collections::{BTreeMap, HashMap, VecDeque};
use std::io;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, RwLock, mpsc};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use mercury_runtime_ipc::{
    BakeLightProbesParams, BakeLightProbesResult, CaptureResult, CaptureViewportParams,
    CrashReport, ElementLayoutRect, LoadCookedUiParams, LoadCookedUiResult, NodeBoundsEntry,
    PickResult, RaycastHit, RenderAssetPreviewParams, RuntimeSupervisor, SceneDelta,
    SetCameraParams, SupervisorConfig, SurfaceKind, TransformDelta, TransportKind,
    UiPreviewKeyParams, UiPreviewPointerParams,
};
use serde_json::Value as JsonValue;

use crate::backend::console::ConsoleLevel;
use crate::backend::runtime_bridge::copy_shm_bgra;
use crate::backend::telemetry::{TelemetryManager, default_render_backend};

const SURFACE_PATH_CPU_READBACK: u8 = 0;
const SURFACE_PATH_IOSURFACE_ZERO_COPY: u8 = 1;

/// Maps an active IPC transport kind to the normalized `surface_path` tag.
pub const fn surface_path_for_transport(transport: TransportKind) -> &'static str {
    match transport {
        TransportKind::IoSurface => "iosurface_zero_copy",
        TransportKind::Shm => "cpu_readback",
    }
}

fn surface_path_code_to_str(code: u8) -> &'static str {
    match code {
        SURFACE_PATH_IOSURFACE_ZERO_COPY => "iosurface_zero_copy",
        _ => "cpu_readback",
    }
}

#[cfg(target_os = "macos")]
use core_video::pixel_buffer::CVPixelBuffer;

/// Thread-safe wrapper around macOS `CVPixelBuffer` (`CFRetain`/`CFRelease` and
/// `IOSurface` sharing are thread-safe across CoreVideo / Metal / GPUI).
#[cfg(target_os = "macos")]
#[derive(Clone)]
pub struct SendCvPixelBuffer(pub CVPixelBuffer);

#[cfg(target_os = "macos")]
unsafe impl Send for SendCvPixelBuffer {}
#[cfg(target_os = "macos")]
unsafe impl Sync for SendCvPixelBuffer {}

/// Latest presented frame published by the background IPC worker for a surface.
///
/// Retained independently of `MacosSurfaceCache` generation eviction so window
/// resizes never flash black before the new generation renders its first frame.
#[derive(Clone)]
pub struct PresentedSurfaceFrame {
    pub frame_id: u64,
    pub width: u32,
    pub height: u32,
    #[cfg(target_os = "macos")]
    pub pixel_buffer: Option<SendCvPixelBuffer>,
    pub bgra: Option<Arc<Vec<u8>>>,
}

#[derive(Default)]
struct PresentedFrames {
    main_viewport: Option<PresentedSurfaceFrame>,
    camera_preview: Option<PresentedSurfaceFrame>,
    ui_builder: Option<PresentedSurfaceFrame>,
}

impl PresentedFrames {
    fn slot_mut(&mut self, surface: SurfaceKind) -> &mut Option<PresentedSurfaceFrame> {
        match surface {
            SurfaceKind::MainViewport => &mut self.main_viewport,
            SurfaceKind::CameraPreview => &mut self.camera_preview,
            SurfaceKind::UiBuilder => &mut self.ui_builder,
        }
    }

    fn slot(&self, surface: SurfaceKind) -> Option<&PresentedSurfaceFrame> {
        match surface {
            SurfaceKind::MainViewport => self.main_viewport.as_ref(),
            SurfaceKind::CameraPreview => self.camera_preview.as_ref(),
            SurfaceKind::UiBuilder => self.ui_builder.as_ref(),
        }
    }
}

struct PendingMapLoad {
    seq: u64,
    flatbuf_bytes: Vec<u8>,
    map_path: Option<String>,
    bounds_uids: Vec<u64>,
    has_models: bool,
}

enum UiInputEvent {
    Pointer(UiPreviewPointerParams),
    Key(UiPreviewKeyParams),
}

enum AudioCommand {
    Play {
        res_path: String,
        volume: f32,
        loop_clip: bool,
    },
    Stop,
}

enum SyncRpcCommand {
    CaptureViewport {
        params: CaptureViewportParams,
        reply: mpsc::Sender<io::Result<CaptureResult>>,
    },
    RenderAssetPreview {
        params: RenderAssetPreviewParams,
        reply: mpsc::Sender<io::Result<CaptureResult>>,
    },
    InspectAsset {
        res_path: String,
        reply: mpsc::Sender<io::Result<JsonValue>>,
    },
    Raycast {
        origin: [f32; 3],
        dir: [f32; 3],
        max_distance: f32,
        exclude_uids: Vec<u64>,
        reply: mpsc::Sender<io::Result<Option<RaycastHit>>>,
    },
    GetNodeBounds {
        uids: Vec<u64>,
        reply: mpsc::Sender<io::Result<Vec<NodeBoundsEntry>>>,
    },
    BakeLightProbes {
        params: BakeLightProbesParams,
        reply: mpsc::Sender<io::Result<BakeLightProbesResult>>,
    },
    PreviewUiDocument {
        params: LoadCookedUiParams,
        reply: mpsc::Sender<io::Result<LoadCookedUiResult>>,
    },
    PickAt {
        x: f32,
        y: f32,
        w: f32,
        h: f32,
        reply: mpsc::Sender<io::Result<PickResult>>,
    },
    Flush {
        reply: mpsc::Sender<()>,
    },
}

#[derive(Default)]
struct RuntimeMailbox {
    next_seq: u64,

    project_root: Option<(u64, String, Option<String>)>,
    project_root_applied_seq: u64,

    telemetry_crash_reports: Option<(u64, bool)>,
    telemetry_applied_seq: u64,

    surfaces: HashMap<SurfaceKind, (u32, u32, f64)>,
    surfaces_applied: HashMap<SurfaceKind, (u32, u32, f64)>,

    cooked_map: Option<PendingMapLoad>,
    cooked_map_applied_seq: u64,

    reload_assets: BTreeMap<String, Vec<u8>>,

    transform_deltas: HashMap<u64, TransformDelta>,

    selected_uid: Option<(u64, Option<u64>)>,
    selected_uid_applied_seq: u64,

    main_camera: Option<(u64, SetCameraParams)>,
    main_camera_applied_seq: u64,
    main_render_seq: u64,
    main_render_applied_seq: u64,

    preview_camera: Option<(u64, SetCameraParams)>,
    preview_camera_applied_seq: u64,
    preview_render_seq: u64,
    preview_render_applied_seq: u64,

    ui_doc: Option<(u64, LoadCookedUiParams)>,
    ui_doc_applied_seq: u64,
    ui_render_seq: u64,
    ui_render_applied_seq: u64,
    ui_events: VecDeque<UiInputEvent>,

    audio_cmd: Option<AudioCommand>,

    rpc_queue: VecDeque<SyncRpcCommand>,

    shutdown: bool,
}

impl RuntimeMailbox {
    fn bump_seq(&mut self) -> u64 {
        self.next_seq = self.next_seq.wrapping_add(1).max(1);
        self.next_seq
    }

    fn has_pending_work(&self) -> bool {
        if self.shutdown {
            return true;
        }
        if let Some((seq, _, _)) = &self.project_root
            && *seq != self.project_root_applied_seq
        {
            return true;
        }
        if let Some((seq, _)) = self.telemetry_crash_reports
            && seq != self.telemetry_applied_seq
        {
            return true;
        }
        for (kind, desired) in &self.surfaces {
            if self.surfaces_applied.get(kind) != Some(desired) {
                return true;
            }
        }
        if let Some(map) = &self.cooked_map
            && map.seq != self.cooked_map_applied_seq
        {
            return true;
        }
        if !self.reload_assets.is_empty() || !self.transform_deltas.is_empty() {
            return true;
        }
        if let Some((seq, _)) = self.selected_uid
            && seq != self.selected_uid_applied_seq
        {
            return true;
        }
        if let Some((seq, _)) = &self.main_camera
            && *seq != self.main_camera_applied_seq
        {
            return true;
        }
        if self.main_render_seq != self.main_render_applied_seq {
            return true;
        }
        if let Some((seq, _)) = &self.preview_camera
            && *seq != self.preview_camera_applied_seq
        {
            return true;
        }
        if self.preview_render_seq != self.preview_render_applied_seq {
            return true;
        }
        if let Some((seq, _)) = &self.ui_doc
            && *seq != self.ui_doc_applied_seq
        {
            return true;
        }
        if self.ui_render_seq != self.ui_render_applied_seq || !self.ui_events.is_empty() {
            return true;
        }
        if self.audio_cmd.is_some() || !self.rpc_queue.is_empty() {
            return true;
        }
        false
    }
}

struct SharedWorkerState {
    mailbox: Mutex<RuntimeMailbox>,
    wake: Condvar,
    presented: RwLock<PresentedFrames>,
    bounds_updates: Mutex<Vec<NodeBoundsEntry>>,
    crash_reports: Mutex<Vec<CrashReport>>,
    ui_layout_rects: Mutex<Option<Vec<ElementLayoutRect>>>,
    logs: Mutex<Vec<(ConsoleLevel, String)>>,

    main_frame_id: AtomicU64,
    preview_frame_id: AtomicU64,
    ui_frame_id: AtomicU64,

    connected: AtomicBool,
    in_flight: AtomicBool,
    has_pending: AtomicBool,
    surface_path: AtomicU8,
    telemetry: Option<Arc<TelemetryManager>>,

    // Diagnostic & test observability counters
    camera_submitted_count: AtomicU64,
    camera_sent_count: AtomicU64,
    project_root_sent_count: AtomicU64,
    cooked_map_sent_count: AtomicU64,
}

impl SharedWorkerState {
    fn new(initial_viewport: (u32, u32), telemetry: Option<Arc<TelemetryManager>>) -> Self {
        let mut mailbox = RuntimeMailbox::default();
        mailbox.surfaces.insert(
            SurfaceKind::MainViewport,
            (initial_viewport.0.max(1), initial_viewport.1.max(1), 1.0),
        );
        let initial_surface_path = if cfg!(target_os = "macos") {
            SURFACE_PATH_IOSURFACE_ZERO_COPY
        } else {
            SURFACE_PATH_CPU_READBACK
        };
        Self {
            mailbox: Mutex::new(mailbox),
            wake: Condvar::new(),
            presented: RwLock::new(PresentedFrames::default()),
            bounds_updates: Mutex::new(Vec::new()),
            crash_reports: Mutex::new(Vec::new()),
            ui_layout_rects: Mutex::new(None),
            logs: Mutex::new(Vec::new()),
            main_frame_id: AtomicU64::new(0),
            preview_frame_id: AtomicU64::new(0),
            ui_frame_id: AtomicU64::new(0),
            connected: AtomicBool::new(false),
            in_flight: AtomicBool::new(false),
            has_pending: AtomicBool::new(true),
            surface_path: AtomicU8::new(initial_surface_path),
            telemetry,
            camera_submitted_count: AtomicU64::new(0),
            camera_sent_count: AtomicU64::new(0),
            project_root_sent_count: AtomicU64::new(0),
            cooked_map_sent_count: AtomicU64::new(0),
        }
    }

    fn set_surface_path(&self, code: u8) {
        let prev = self.surface_path.swap(code, Ordering::AcqRel);
        if prev != code
            && let Some(ref t) = self.telemetry
        {
            t.set_tag("surface_path", surface_path_code_to_str(code));
        }
    }

    fn push_log(&self, level: ConsoleLevel, msg: impl Into<String>) {
        if let Ok(mut logs) = self.logs.lock() {
            if logs.len() >= 256 {
                logs.drain(..64);
            }
            logs.push((level, msg.into()));
        }
    }

    fn publish_surface_frame(&self, sup: &RuntimeSupervisor, surface: SurfaceKind) -> Option<u64> {
        #[cfg(target_os = "macos")]
        if let Some(view) = sup.latest_macos_frame(surface)
            && view.frame_id != 0
        {
            let frame = PresentedSurfaceFrame {
                frame_id: view.frame_id,
                width: view.width,
                height: view.height,
                pixel_buffer: Some(SendCvPixelBuffer(view.pixel_buffer.clone())),
                bgra: None,
            };
            if let Ok(mut pres) = self.presented.write() {
                *pres.slot_mut(surface) = Some(frame);
            }
            if surface == SurfaceKind::MainViewport {
                self.set_surface_path(SURFACE_PATH_IOSURFACE_ZERO_COPY);
            }
            self.store_frame_id(surface, view.frame_id);
            return Some(view.frame_id);
        }

        if let Some(view) = sup.latest_shm_frame(surface)
            && view.frame_id != 0
        {
            let bgra = Arc::new(copy_shm_bgra(&view));
            let frame = PresentedSurfaceFrame {
                frame_id: view.frame_id,
                width: view.width,
                height: view.height,
                #[cfg(target_os = "macos")]
                pixel_buffer: None,
                bgra: Some(bgra),
            };
            if let Ok(mut pres) = self.presented.write() {
                *pres.slot_mut(surface) = Some(frame);
            }
            if surface == SurfaceKind::MainViewport {
                self.set_surface_path(SURFACE_PATH_CPU_READBACK);
            }
            self.store_frame_id(surface, view.frame_id);
            return Some(view.frame_id);
        }
        None
    }

    fn store_frame_id(&self, surface: SurfaceKind, frame_id: u64) {
        match surface {
            SurfaceKind::MainViewport => self.main_frame_id.store(frame_id, Ordering::Release),
            SurfaceKind::CameraPreview => self.preview_frame_id.store(frame_id, Ordering::Release),
            SurfaceKind::UiBuilder => self.ui_frame_id.store(frame_id, Ordering::Release),
        }
    }
}

/// Non-blocking handle to the background `mercury_runtime_host` IPC worker thread.
pub struct RuntimeWorker {
    shared: Arc<SharedWorkerState>,
    thread: Mutex<Option<JoinHandle<()>>>,
}

impl RuntimeWorker {
    /// Spawns the dedicated background IPC worker thread which starts and
    /// supervises `mercury_runtime_host`. Never blocks the caller on process
    /// startup or socket I/O.
    pub fn spawn(config: SupervisorConfig, initial_viewport: (u32, u32)) -> Arc<Self> {
        Self::spawn_with_telemetry(config, initial_viewport, None)
    }

    /// Variant of [`Self::spawn`] that updates normalized renderer/surface tags
    /// on `telemetry` once `mercury_runtime_host` connects.
    pub fn spawn_with_telemetry(
        config: SupervisorConfig,
        initial_viewport: (u32, u32),
        telemetry: Option<Arc<TelemetryManager>>,
    ) -> Arc<Self> {
        let shared = Arc::new(SharedWorkerState::new(initial_viewport, telemetry));
        let worker_shared = Arc::clone(&shared);
        let handle = thread::Builder::new()
            .name("mercury-runtime-ipc".into())
            .spawn(move || worker_thread_main(config, worker_shared))
            .ok();

        Arc::new(Self {
            shared,
            thread: Mutex::new(handle),
        })
    }

    /// Returns the normalized active viewport surface path (`iosurface_zero_copy`
    /// or `cpu_readback`).
    pub fn surface_path(&self) -> &'static str {
        surface_path_code_to_str(self.shared.surface_path.load(Ordering::Acquire))
    }

    /// Returns the normalized GPU render backend (`metal`, `vulkan`, `dx12`, etc.).
    pub fn render_backend(&self) -> &'static str {
        default_render_backend()
    }

    // -------------------------------------------------- Non-blocking mailbox --

    pub fn set_telemetry_crash_reports(&self, enabled: bool) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.telemetry_crash_reports = Some((seq, enabled));
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn set_project_root(&self, root: String, cooked_profile: Option<String>) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.project_root = Some((seq, root, cooked_profile));
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn resize_surface(&self, surface: SurfaceKind, width: u32, height: u32, scale_factor: f64) {
        let w = width.max(1);
        let h = height.max(1);
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        if mb.surfaces.get(&surface) == Some(&(w, h, scale_factor)) {
            return;
        }
        mb.surfaces.insert(surface, (w, h, scale_factor));
        if surface == SurfaceKind::MainViewport {
            mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
        } else if surface == SurfaceKind::CameraPreview {
            mb.preview_render_seq = mb.preview_render_seq.wrapping_add(1).max(1);
        } else if surface == SurfaceKind::UiBuilder {
            mb.ui_render_seq = mb.ui_render_seq.wrapping_add(1).max(1);
        }
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn load_cooked_map(
        &self,
        flatbuf_bytes: Vec<u8>,
        map_path: Option<String>,
        bounds_uids: Vec<u64>,
        has_models: bool,
    ) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.cooked_map = Some(PendingMapLoad {
            seq,
            flatbuf_bytes,
            map_path,
            bounds_uids,
            has_models,
        });
        // A full cooked map supersedes any earlier incremental transform deltas.
        mb.transform_deltas.clear();
        mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
        mb.preview_render_seq = mb.preview_render_seq.wrapping_add(1).max(1);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn push_transform_delta(&self, delta: TransformDelta) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        mb.transform_deltas.insert(delta.uid, delta);
        mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
        mb.preview_render_seq = mb.preview_render_seq.wrapping_add(1).max(1);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn set_selected_uid(&self, uid: Option<u64>) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.selected_uid = Some((seq, uid.filter(|&u| u != 0)));
        mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn reload_cooked_asset(&self, res_path: String, data: Vec<u8>) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        mb.reload_assets.insert(res_path, data);
        mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
        mb.preview_render_seq = mb.preview_render_seq.wrapping_add(1).max(1);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    /// Coalescing main-viewport camera update (always latest-wins; zero blocking).
    pub fn set_main_camera(&self, params: SetCameraParams, request_render: bool) {
        self.shared
            .camera_submitted_count
            .fetch_add(1, Ordering::Relaxed);
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.main_camera = Some((seq, params));
        if request_render {
            mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
        }
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn request_render(&self, surface: SurfaceKind) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        match surface {
            SurfaceKind::MainViewport => {
                mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
            }
            SurfaceKind::CameraPreview => {
                mb.preview_render_seq = mb.preview_render_seq.wrapping_add(1).max(1);
            }
            SurfaceKind::UiBuilder => {
                mb.ui_render_seq = mb.ui_render_seq.wrapping_add(1).max(1);
            }
        }
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn set_preview_camera(&self, params: SetCameraParams) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.preview_camera = Some((seq, params));
        mb.preview_render_seq = mb.preview_render_seq.wrapping_add(1).max(1);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn load_cooked_ui(&self, params: LoadCookedUiParams) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        let seq = mb.bump_seq();
        mb.ui_doc = Some((seq, params));
        mb.ui_render_seq = mb.ui_render_seq.wrapping_add(1).max(1);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn push_ui_pointer(&self, params: UiPreviewPointerParams) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        // Coalesce consecutive pointer moves so UI hover never backs up.
        if params.kind == mercury_runtime_ipc::UiPointerKind::Move
            && matches!(
                mb.ui_events.back(),
                Some(UiInputEvent::Pointer(prev)) if prev.kind == mercury_runtime_ipc::UiPointerKind::Move
            )
        {
            mb.ui_events.pop_back();
        }
        mb.ui_events.push_back(UiInputEvent::Pointer(params));
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn push_ui_key(&self, params: UiPreviewKeyParams) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        mb.ui_events.push_back(UiInputEvent::Key(params));
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn preview_audio_clip(&self, res_path: String, volume: f32, loop_clip: bool) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        mb.audio_cmd = Some(AudioCommand::Play {
            res_path,
            volume,
            loop_clip,
        });
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    pub fn stop_audio_preview(&self) {
        let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
        mb.audio_cmd = Some(AudioCommand::Stop);
        self.shared.has_pending.store(true, Ordering::Release);
        self.shared.wake.notify_one();
    }

    // ----------------------------------------- Lock-free / fast UI readers ---

    pub fn frame_id(&self, surface: SurfaceKind) -> u64 {
        match surface {
            SurfaceKind::MainViewport => self.shared.main_frame_id.load(Ordering::Acquire),
            SurfaceKind::CameraPreview => self.shared.preview_frame_id.load(Ordering::Acquire),
            SurfaceKind::UiBuilder => self.shared.ui_frame_id.load(Ordering::Acquire),
        }
    }

    pub fn is_busy(&self) -> bool {
        self.shared.in_flight.load(Ordering::Acquire)
            || self.shared.has_pending.load(Ordering::Acquire)
    }

    pub fn is_connected(&self) -> bool {
        self.shared.connected.load(Ordering::Acquire)
    }

    pub fn camera_stats(&self) -> (u64, u64) {
        (
            self.shared.camera_submitted_count.load(Ordering::Relaxed),
            self.shared.camera_sent_count.load(Ordering::Relaxed),
        )
    }

    pub fn project_root_sent_count(&self) -> u64 {
        self.shared.project_root_sent_count.load(Ordering::Relaxed)
    }

    pub fn cooked_map_sent_count(&self) -> u64 {
        self.shared.cooked_map_sent_count.load(Ordering::Relaxed)
    }

    pub fn latest_presented(&self, surface: SurfaceKind) -> Option<PresentedSurfaceFrame> {
        let pres = self.shared.presented.read().ok()?;
        pres.slot(surface).cloned()
    }

    pub fn drain_bounds_updates(&self) -> Vec<NodeBoundsEntry> {
        self.shared
            .bounds_updates
            .lock()
            .map(|mut v| std::mem::take(&mut *v))
            .unwrap_or_default()
    }

    pub fn drain_crash_reports(&self) -> Vec<CrashReport> {
        self.shared
            .crash_reports
            .lock()
            .map(|mut v| std::mem::take(&mut *v))
            .unwrap_or_default()
    }

    pub fn take_ui_layout_rects(&self) -> Option<Vec<ElementLayoutRect>> {
        self.shared
            .ui_layout_rects
            .lock()
            .ok()
            .and_then(|mut opt| opt.take())
    }

    pub fn drain_logs(&self) -> Vec<(ConsoleLevel, String)> {
        self.shared
            .logs
            .lock()
            .map(|mut v| std::mem::take(&mut *v))
            .unwrap_or_default()
    }

    // ----------------------------- Synchronous RPCs (for RPC/background use) --

    fn enqueue_rpc<T>(
        &self,
        make_cmd: impl FnOnce(mpsc::Sender<io::Result<T>>) -> SyncRpcCommand,
        timeout: Duration,
    ) -> io::Result<T> {
        let (tx, rx) = mpsc::channel();
        {
            let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
            if mb.shutdown {
                return Err(io::Error::new(
                    io::ErrorKind::NotConnected,
                    "runtime worker is shutting down",
                ));
            }
            mb.rpc_queue.push_back(make_cmd(tx));
            self.shared.has_pending.store(true, Ordering::Release);
            self.shared.wake.notify_one();
        }
        rx.recv_timeout(timeout).map_err(|_| {
            io::Error::new(
                io::ErrorKind::TimedOut,
                "timed out waiting for runtime worker RPC response",
            )
        })?
    }

    pub fn capture_viewport(&self, params: CaptureViewportParams) -> io::Result<CaptureResult> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::CaptureViewport { params, reply },
            Duration::from_secs(15),
        )
    }

    pub fn render_asset_preview(
        &self,
        params: RenderAssetPreviewParams,
    ) -> io::Result<CaptureResult> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::RenderAssetPreview { params, reply },
            Duration::from_secs(15),
        )
    }

    pub fn inspect_asset(&self, res_path: String) -> io::Result<JsonValue> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::InspectAsset { res_path, reply },
            Duration::from_secs(10),
        )
    }

    pub fn raycast(
        &self,
        origin: [f32; 3],
        dir: [f32; 3],
        max_distance: f32,
        exclude_uids: Vec<u64>,
    ) -> io::Result<Option<RaycastHit>> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::Raycast {
                origin,
                dir,
                max_distance,
                exclude_uids,
                reply,
            },
            Duration::from_secs(10),
        )
    }

    pub fn get_node_bounds(&self, uids: Vec<u64>) -> io::Result<Vec<NodeBoundsEntry>> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::GetNodeBounds { uids, reply },
            Duration::from_secs(10),
        )
    }

    pub fn bake_light_probes(
        &self,
        params: BakeLightProbesParams,
    ) -> io::Result<BakeLightProbesResult> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::BakeLightProbes { params, reply },
            Duration::from_secs(130),
        )
    }

    pub fn preview_ui_document(
        &self,
        params: LoadCookedUiParams,
    ) -> io::Result<LoadCookedUiResult> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::PreviewUiDocument { params, reply },
            Duration::from_secs(15),
        )
    }

    pub fn pick_at(&self, x: f32, y: f32, w: f32, h: f32) -> io::Result<PickResult> {
        self.enqueue_rpc(
            |reply| SyncRpcCommand::PickAt { x, y, w, h, reply },
            Duration::from_secs(5),
        )
    }

    /// Waits until all mailbox updates submitted before this call have been
    /// processed by the worker thread (useful for tests & sync RPC boundaries).
    pub fn flush(&self, timeout: Duration) -> bool {
        let (tx, rx) = mpsc::channel();
        {
            let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
            if mb.shutdown {
                return false;
            }
            mb.rpc_queue.push_back(SyncRpcCommand::Flush { reply: tx });
            self.shared.has_pending.store(true, Ordering::Release);
            self.shared.wake.notify_one();
        }
        rx.recv_timeout(timeout).is_ok()
    }

    pub fn shutdown(&self) {
        {
            let mut mb = self.shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
            mb.shutdown = true;
            self.shared.wake.notify_all();
        }
        if let Ok(mut guard) = self.thread.lock()
            && let Some(handle) = guard.take()
        {
            let _ = handle.join();
        }
    }
}

impl Drop for RuntimeWorker {
    fn drop(&mut self) {
        self.shutdown();
    }
}

fn worker_thread_main(config: SupervisorConfig, shared: Arc<SharedWorkerState>) {
    let mut sup = match RuntimeSupervisor::spawn(config) {
        Ok(mut s) => {
            s.set_auto_resync(true);
            let transport = s.active_transport();
            let sp_code = match transport {
                Some(TransportKind::IoSurface) => SURFACE_PATH_IOSURFACE_ZERO_COPY,
                Some(TransportKind::Shm) | None => SURFACE_PATH_CPU_READBACK,
            };
            shared.surface_path.store(sp_code, Ordering::Release);
            if let Some(ref t) = shared.telemetry {
                t.set_tag("render_backend", default_render_backend());
                t.set_tag("surface_path", surface_path_code_to_str(sp_code));
            }
            shared.connected.store(true, Ordering::Release);
            shared.push_log(
                ConsoleLevel::Info,
                format!(
                    "Runtime worker connected (mercury_runtime_host, transport={transport:?}).",
                ),
            );
            s
        }
        Err(err) => {
            shared.push_log(
                ConsoleLevel::Warning,
                format!("Failed to start mercury_runtime_host worker: {err}"),
            );
            // Fail any queued sync RPCs cleanly and exit.
            let mut mb = shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
            while let Some(cmd) = mb.rpc_queue.pop_front() {
                fail_sync_rpc(cmd, format!("runtime worker unavailable: {err}"));
            }
            shared.has_pending.store(false, Ordering::Release);
            return;
        }
    };

    // After LoadCookedMap on a scene with models, poll async C++ model preloading
    // briefly so freshly loaded models pop in without requiring mouse movement.
    let mut model_settle_deadline: Option<Instant> = None;
    let mut last_frame_err_log: Option<Instant> = None;

    loop {
        // 1. Wait until mailbox has work or async model settle poll is due.
        let (
            telemetry_crash_reports,
            proj_root,
            surface_resizes,
            cooked_map,
            reload_assets,
            transform_deltas,
            selected_uid,
            main_cam,
            want_main_render,
            preview_cam,
            want_preview_render,
            ui_doc,
            ui_events,
            want_ui_render,
            audio_cmd,
            rpc_cmd,
            should_shutdown,
        ) = {
            let mut mb = shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
            loop {
                if mb.has_pending_work() {
                    break;
                }
                shared.has_pending.store(false, Ordering::Release);
                if let Some(deadline) = model_settle_deadline {
                    let now = Instant::now();
                    if now >= deadline {
                        model_settle_deadline = None;
                        mb = shared.wake.wait(mb).unwrap_or_else(|e| e.into_inner());
                    } else {
                        let wait_for = (deadline - now).min(Duration::from_millis(75));
                        let (guard, timeout_res) = shared
                            .wake
                            .wait_timeout(mb, wait_for)
                            .unwrap_or_else(|e| e.into_inner());
                        mb = guard;
                        if timeout_res.timed_out() && !mb.has_pending_work() {
                            break;
                        }
                    }
                } else {
                    mb = shared.wake.wait(mb).unwrap_or_else(|e| e.into_inner());
                }
            }

            if mb.shutdown {
                while let Some(cmd) = mb.rpc_queue.pop_front() {
                    fail_sync_rpc(cmd, "runtime worker shutting down".into());
                }
                (
                    None,
                    None,
                    Vec::new(),
                    None,
                    BTreeMap::new(),
                    Vec::new(),
                    None,
                    None,
                    false,
                    None,
                    false,
                    None,
                    Vec::new(),
                    false,
                    None,
                    None,
                    true,
                )
            } else {
                shared.in_flight.store(true, Ordering::Release);

                let telemetry_crash_reports = if let Some((seq, enabled)) =
                    mb.telemetry_crash_reports
                    && seq != mb.telemetry_applied_seq
                {
                    mb.telemetry_applied_seq = seq;
                    Some(enabled)
                } else {
                    None
                };

                let proj_root = if let Some((seq, ref root, ref profile)) = mb.project_root
                    && seq != mb.project_root_applied_seq
                {
                    let val = (root.clone(), profile.clone());
                    mb.project_root_applied_seq = seq;
                    Some(val)
                } else {
                    None
                };

                let mut surface_resizes = Vec::new();
                for (&kind, &desired) in &mb.surfaces {
                    if mb.surfaces_applied.get(&kind) != Some(&desired) {
                        surface_resizes.push((kind, desired));
                    }
                }
                for &(kind, desired) in &surface_resizes {
                    mb.surfaces_applied.insert(kind, desired);
                }

                let cooked_map = if let Some(ref map) = mb.cooked_map
                    && map.seq != mb.cooked_map_applied_seq
                {
                    mb.cooked_map_applied_seq = map.seq;
                    mb.cooked_map.take()
                } else {
                    None
                };

                let reload_assets = std::mem::take(&mut mb.reload_assets);
                let transform_deltas: Vec<TransformDelta> =
                    mb.transform_deltas.drain().map(|(_, v)| v).collect();

                let selected_uid = if let Some((seq, uid)) = mb.selected_uid
                    && seq != mb.selected_uid_applied_seq
                {
                    mb.selected_uid_applied_seq = seq;
                    Some(uid)
                } else {
                    None
                };

                let main_cam = if let Some((seq, ref cam)) = mb.main_camera
                    && seq != mb.main_camera_applied_seq
                {
                    let val = cam.clone();
                    mb.main_camera_applied_seq = seq;
                    Some(val)
                } else {
                    None
                };
                let want_main_render = mb.main_render_seq != mb.main_render_applied_seq;
                mb.main_render_applied_seq = mb.main_render_seq;

                let preview_cam = if let Some((seq, ref cam)) = mb.preview_camera
                    && seq != mb.preview_camera_applied_seq
                {
                    let val = cam.clone();
                    mb.preview_camera_applied_seq = seq;
                    Some(val)
                } else {
                    None
                };
                let want_preview_render = mb.preview_render_seq != mb.preview_render_applied_seq;
                mb.preview_render_applied_seq = mb.preview_render_seq;

                let ui_doc = if let Some((seq, ref doc)) = mb.ui_doc
                    && seq != mb.ui_doc_applied_seq
                {
                    let val = doc.clone();
                    mb.ui_doc_applied_seq = seq;
                    Some(val)
                } else {
                    None
                };
                let ui_events: Vec<UiInputEvent> = mb.ui_events.drain(..).collect();
                let want_ui_render = mb.ui_render_seq != mb.ui_render_applied_seq;
                mb.ui_render_applied_seq = mb.ui_render_seq;

                let audio_cmd = mb.audio_cmd.take();
                let rpc_cmd = mb.rpc_queue.pop_front();
                let still_pending = mb.has_pending_work();
                shared.has_pending.store(still_pending, Ordering::Release);

                (
                    telemetry_crash_reports,
                    proj_root,
                    surface_resizes,
                    cooked_map,
                    reload_assets,
                    transform_deltas,
                    selected_uid,
                    main_cam,
                    want_main_render,
                    preview_cam,
                    want_preview_render,
                    ui_doc,
                    ui_events,
                    want_ui_render,
                    audio_cmd,
                    rpc_cmd,
                    false,
                )
            }
        };

        if should_shutdown {
            break;
        }

        // 2. Execute state sync & render requests in deterministic dependency order.
        if let Some(enabled) = telemetry_crash_reports
            && let Err(err) = sup.set_telemetry(enabled)
        {
            shared.push_log(
                ConsoleLevel::Warning,
                format!("Runtime worker SetTelemetry({enabled}) failed: {err}"),
            );
        }

        if let Some((root, profile)) = proj_root {
            match sup.set_project_root(&root, profile.as_deref()) {
                Ok(_) => {
                    shared
                        .project_root_sent_count
                        .fetch_add(1, Ordering::Relaxed);
                }
                Err(err) => {
                    shared.push_log(
                        ConsoleLevel::Warning,
                        format!("Runtime worker SetProjectRoot failed for {root}: {err}"),
                    );
                }
            }
        }

        for (kind, (w, h, scale)) in surface_resizes {
            if let Err(err) = sup.resize_surface(kind, w, h, scale) {
                shared.push_log(
                    ConsoleLevel::Warning,
                    format!("Runtime worker ResizeSurface({kind:?} {w}x{h}) failed: {err}"),
                );
            }
        }

        if let Some(map) = cooked_map {
            match sup.load_cooked_map(&map.flatbuf_bytes, map.map_path.as_deref()) {
                Ok(_) => {
                    shared.cooked_map_sent_count.fetch_add(1, Ordering::Relaxed);
                    if let Ok(entries) = sup.get_node_bounds(&map.bounds_uids)
                        && !entries.is_empty()
                        && let Ok(mut b) = shared.bounds_updates.lock()
                    {
                        b.extend(entries);
                    }
                    if map.has_models {
                        model_settle_deadline = Some(Instant::now() + Duration::from_millis(2500));
                    } else {
                        model_settle_deadline = None;
                    }
                }
                Err(err) => {
                    shared.push_log(
                        ConsoleLevel::Warning,
                        format!("Runtime worker LoadCookedMap failed: {err}"),
                    );
                }
            }
        }

        for (res_path, data) in reload_assets {
            if let Err(err) = sup.reload_cooked_asset(&res_path, &data) {
                shared.push_log(
                    ConsoleLevel::Warning,
                    format!("Runtime worker ReloadCookedAsset({res_path}) failed: {err}"),
                );
            }
        }

        if !transform_deltas.is_empty() {
            let delta = SceneDelta {
                set_transforms: transform_deltas,
                ..SceneDelta::default()
            };
            if let Err(err) = sup.apply_scene_delta(&delta) {
                shared.push_log(
                    ConsoleLevel::Warning,
                    format!("Runtime worker ApplySceneDelta failed: {err}"),
                );
            }
        }

        if let Some(uid) = selected_uid {
            let _ = sup.set_selected_uid(uid);
        }

        // Single-roundtrip camera + render for MainViewport!
        if let Some(mut cam) = main_cam {
            cam.render_immediately = Some(want_main_render);
            shared.camera_sent_count.fetch_add(1, Ordering::Relaxed);
            match sup.set_camera(&cam) {
                Ok(res) => {
                    if want_main_render {
                        if res.rendered {
                            shared.publish_surface_frame(&sup, SurfaceKind::MainViewport);
                        } else if sup.render_frame(SurfaceKind::MainViewport).is_ok() {
                            shared.publish_surface_frame(&sup, SurfaceKind::MainViewport);
                        }
                    }
                }
                Err(err) => {
                    log_rate_limited(
                        &shared,
                        &mut last_frame_err_log,
                        format!("Runtime worker SetCamera failed: {err}"),
                    );
                }
            }
        } else if want_main_render {
            match sup.render_frame(SurfaceKind::MainViewport) {
                Ok(_) => {
                    shared.publish_surface_frame(&sup, SurfaceKind::MainViewport);
                }
                Err(err) => {
                    log_rate_limited(
                        &shared,
                        &mut last_frame_err_log,
                        format!("Runtime worker RenderFrame(MainViewport) failed: {err}"),
                    );
                }
            }
        }

        // CameraPreview surface
        if let Some(mut pcam) = preview_cam {
            pcam.render_immediately = Some(want_preview_render);
            if let Ok(res) = sup.set_camera(&pcam)
                && want_preview_render
            {
                if res.rendered {
                    shared.publish_surface_frame(&sup, SurfaceKind::CameraPreview);
                } else if sup.render_frame(SurfaceKind::CameraPreview).is_ok() {
                    shared.publish_surface_frame(&sup, SurfaceKind::CameraPreview);
                }
            }
        } else if want_preview_render && sup.render_frame(SurfaceKind::CameraPreview).is_ok() {
            shared.publish_surface_frame(&sup, SurfaceKind::CameraPreview);
        }

        // UI Builder surface
        let mut ui_rendered_this_iter = false;
        if let Some(doc) = ui_doc {
            match sup.load_cooked_ui_with_params(&doc) {
                Ok(res) => {
                    if !res.layout_rects.is_empty()
                        && let Ok(mut slot) = shared.ui_layout_rects.lock()
                    {
                        *slot = Some(res.layout_rects);
                    }
                    if res.frame_id.is_some() {
                        shared.publish_surface_frame(&sup, SurfaceKind::UiBuilder);
                        ui_rendered_this_iter = true;
                    }
                }
                Err(err) => {
                    shared.push_log(
                        ConsoleLevel::Warning,
                        format!("Runtime worker LoadCookedUi failed: {err}"),
                    );
                }
            }
        }
        for ev in ui_events {
            match ev {
                UiInputEvent::Pointer(params) => {
                    if let Ok(res) = sup.ui_preview_pointer(&params) {
                        if !res.layout_rects.is_empty()
                            && let Ok(mut slot) = shared.ui_layout_rects.lock()
                        {
                            *slot = Some(res.layout_rects);
                        }
                        if res.frame_id.is_some() {
                            shared.publish_surface_frame(&sup, SurfaceKind::UiBuilder);
                            ui_rendered_this_iter = true;
                        }
                    }
                }
                UiInputEvent::Key(params) => {
                    if let Ok(res) = sup.ui_preview_key(&params)
                        && res.frame_id.is_some()
                    {
                        shared.publish_surface_frame(&sup, SurfaceKind::UiBuilder);
                        ui_rendered_this_iter = true;
                    }
                }
            }
        }
        if want_ui_render && !ui_rendered_this_iter && sup.render_frame(SurfaceKind::UiBuilder).is_ok()
        {
            shared.publish_surface_frame(&sup, SurfaceKind::UiBuilder);
        }

        // Audio preview commands
        if let Some(cmd) = audio_cmd {
            match cmd {
                AudioCommand::Play {
                    res_path,
                    volume,
                    loop_clip,
                } => {
                    if let Err(err) = sup.preview_audio_clip(&res_path, volume, loop_clip) {
                        shared.push_log(
                            ConsoleLevel::Warning,
                            format!("Audio preview failed for {res_path}: {err}"),
                        );
                    }
                }
                AudioCommand::Stop => {
                    let _ = sup.stop_audio_preview();
                }
            }
        }

        // Poll async C++ model preloading during settle window so models pop into
        // the viewport automatically once background loading completes.
        if let Some(deadline) = model_settle_deadline {
            if Instant::now() >= deadline {
                model_settle_deadline = None;
            } else if !want_main_render && rpc_cmd.is_none() {
                let _ = sup.get_node_bounds(&[]);
                let async_bounds = sup.drain_bounds_updates();
                if !async_bounds.is_empty() {
                    if let Ok(mut b) = shared.bounds_updates.lock() {
                        b.extend(async_bounds);
                    }
                    if sup.render_frame(SurfaceKind::MainViewport).is_ok() {
                        shared.publish_surface_frame(&sup, SurfaceKind::MainViewport);
                    }
                    model_settle_deadline = None;
                }
            }
        }

        // Service one queued synchronous RPC (capture, asset preview, inspect, raycast, bake, flush)
        if let Some(cmd) = rpc_cmd {
            match cmd {
                SyncRpcCommand::CaptureViewport { params, reply } => {
                    let _ = reply.send(sup.capture_viewport(&params));
                }
                SyncRpcCommand::RenderAssetPreview { params, reply } => {
                    let _ = reply.send(sup.render_asset_preview_with_params(&params));
                }
                SyncRpcCommand::InspectAsset { res_path, reply } => {
                    let _ = reply.send(sup.inspect_asset(&res_path));
                }
                SyncRpcCommand::Raycast {
                    origin,
                    dir,
                    max_distance,
                    exclude_uids,
                    reply,
                } => {
                    let _ = reply.send(sup.raycast(origin, dir, max_distance, &exclude_uids));
                }
                SyncRpcCommand::GetNodeBounds { uids, reply } => {
                    let _ = reply.send(sup.get_node_bounds(&uids));
                }
                SyncRpcCommand::BakeLightProbes { params, reply } => {
                    let _ = reply.send(sup.bake_light_probes(&params));
                }
                SyncRpcCommand::PreviewUiDocument { params, reply } => {
                    let _ = reply.send(sup.load_cooked_ui_with_params(&params));
                }
                SyncRpcCommand::PickAt { x, y, w, h, reply } => {
                    let _ = reply.send(sup.pick_at(x, y, w, h));
                }
                SyncRpcCommand::Flush { reply } => {
                    let _ = reply.send(());
                }
            }
        }

        // Drain async events & crash reports from supervisor
        let bounds = sup.drain_bounds_updates();
        if !bounds.is_empty()
            && let Ok(mut b) = shared.bounds_updates.lock()
        {
            b.extend(bounds);
        }
        let crashes = sup.drain_crash_reports();
        if !crashes.is_empty() {
            if let Ok(mut c) = shared.crash_reports.lock() {
                c.extend(crashes);
            }
            // Request a fresh frame after crash recovery resyncs the scene.
            let mut mb = shared.mailbox.lock().unwrap_or_else(|e| e.into_inner());
            mb.main_render_seq = mb.main_render_seq.wrapping_add(1).max(1);
            shared.has_pending.store(true, Ordering::Release);
        }

        shared.in_flight.store(false, Ordering::Release);
    }

    sup.shutdown();
    shared.connected.store(false, Ordering::Release);
    shared.in_flight.store(false, Ordering::Release);
    shared.has_pending.store(false, Ordering::Release);
}

fn log_rate_limited(
    shared: &SharedWorkerState,
    last_logged: &mut Option<Instant>,
    msg: String,
) {
    let now = Instant::now();
    let should_log = match *last_logged {
        None => true,
        Some(prev) => now.duration_since(prev) >= Duration::from_secs(2),
    };
    if should_log {
        *last_logged = Some(now);
        shared.push_log(ConsoleLevel::Warning, msg);
    }
}

fn fail_sync_rpc(cmd: SyncRpcCommand, msg: String) {
    let err = || io::Error::new(io::ErrorKind::NotConnected, msg.clone());
    match cmd {
        SyncRpcCommand::CaptureViewport { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::RenderAssetPreview { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::InspectAsset { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::Raycast { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::GetNodeBounds { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::BakeLightProbes { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::PreviewUiDocument { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::PickAt { reply, .. } => {
            let _ = reply.send(Err(err()));
        }
        SyncRpcCommand::Flush { reply } => {
            let _ = reply.send(());
        }
    }
}
