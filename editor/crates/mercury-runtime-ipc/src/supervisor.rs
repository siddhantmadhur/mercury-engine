// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! `mercury_runtime_host` child-process supervisor with handshake, stderr tail
//! capture, surface ring management, crash reporting, automatic state resync,
//! and exponential-backoff crash recovery.

use crate::client::WorkerSessionState;
use crate::protocol::{
    BakeProgressEvent, BoundsUpdatedEvent, DecodedFrameMeta, FrameReadyEvent, HandshakeParams,
    HandshakeResult, NodeBoundsEntry, PROTOCOL_VERSION, PingParams, PingResult, PixelFormat,
    RenderTestFrameParams, RenderTestFrameResult, ResizeSurfaceParams, ResizeSurfaceResult,
    ShutdownParams, SurfaceAllocatedEvent, SurfaceKind, TransportKind, decode_frame_meta,
    decode_typed_event_data, decode_typed_response_result, encode_typed_request, events, methods,
};
#[cfg(target_os = "macos")]
use crate::surface_macos::{MachPortReceiver, MacosSurfaceCache};
use crate::surface_shm::ShmSurfaceRing;
use crate::transport::{IpcListener, IpcStream, ReceivedFd};
use serde::Serialize;
use serde::de::DeserializeOwned;
use std::collections::{HashMap, VecDeque};
use std::io::{self, BufRead, BufReader};
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

#[cfg(target_os = "macos")]
static MACOS_SPAWN_MUTEX: Mutex<()> = Mutex::new(());

static ENDPOINT_SEQ: AtomicU64 = AtomicU64::new(1);

/// Configuration for [`RuntimeSupervisor`].
#[derive(Clone, Debug)]
pub struct SupervisorConfig {
    pub worker_binary: PathBuf,
    pub preferred_transport: TransportKind,
    pub connect_timeout: Duration,
    pub request_timeout: Duration,
    /// Read timeout used for long-running GI baking (`BakeLightProbes`).
    pub bake_timeout: Duration,
    pub initial_backoff: Duration,
    pub max_backoff: Duration,
    pub max_respawn_attempts: usize,
    pub stderr_tail_lines: usize,
    /// Skip CPU `IOSurfaceLock` pixel checksum hashing on interactive GPU frames.
    pub skip_frame_checksum: bool,
    /// Extra environment variables passed to spawned `mercury_runtime_host` children.
    pub env: Vec<(String, String)>,
}

impl SupervisorConfig {
    pub fn new(worker_binary: impl Into<PathBuf>) -> Self {
        Self {
            worker_binary: worker_binary.into(),
            preferred_transport: TransportKind::default_for_platform(),
            connect_timeout: Duration::from_secs(5),
            request_timeout: Duration::from_secs(10),
            bake_timeout: Duration::from_secs(120),
            initial_backoff: Duration::from_millis(25),
            max_backoff: Duration::from_millis(500),
            max_respawn_attempts: 5,
            stderr_tail_lines: 64,
            skip_frame_checksum: false,
            env: Vec::new(),
        }
    }

    /// Skip per-frame CPU pixel checksum computation on GPU zero-copy surfaces.
    pub fn with_skip_frame_checksum(mut self, skip: bool) -> Self {
        self.skip_frame_checksum = skip;
        self
    }

    /// Append an environment variable to pass to the spawned worker process.
    pub fn with_env(mut self, key: impl Into<String>, value: impl Into<String>) -> Self {
        self.env.push((key.into(), value.into()));
        self
    }
}

/// Callback invoked right after a worker respawns and finishes `Handshake` so
/// the caller can re-create surfaces or push editor state back to the worker.
pub type ResyncCallback = Box<dyn FnMut(&mut WorkerSession) -> io::Result<()> + Send>;

/// Callback invoked whenever a worker crashes and is respawned, providing a
/// structured [`CrashReport`] for the editor Console / Crash Viewer.
pub type CrashCallback = Box<dyn FnMut(&CrashReport) + Send>;

/// Diagnostic report captured when a worker crashes and is respawned.
#[derive(Clone, Debug)]
pub struct CrashReport {
    pub crashed_pid: Option<u32>,
    pub new_pid: u32,
    pub respawn_number: u64,
    pub exit_status: Option<String>,
    pub reason: String,
    pub stderr_tail: Vec<String>,
    pub recovered_in: Duration,
}

/// Borrowed BGRA8 pixel view of a rendered frame in a mapped SHM ring.
#[derive(Clone, Copy, Debug)]
pub struct ShmFrameView<'a> {
    pub bytes: &'a [u8],
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub frame_id: u64,
    pub generation: u64,
    pub slot: u32,
    pub checksum: u64,
}

/// Borrowed zero-copy macOS `CVPixelBuffer` + raw `IOSurfaceRef` view of a
/// rendered frame.
#[cfg(target_os = "macos")]
pub struct MacosFrameView<'a> {
    pub pixel_buffer: &'a core_video::pixel_buffer::CVPixelBuffer,
    pub iosurface: *mut std::ffi::c_void,
    pub width: u32,
    pub height: u32,
    pub frame_id: u64,
    pub generation: u64,
    pub slot: u32,
    pub checksum: u64,
}

/// Unified latest rendered frame view for either zero-copy macOS `IOSurface`
/// or cross-platform BGRA8 SHM transport.
pub enum LatestSurfaceFrame<'a> {
    #[cfg(target_os = "macos")]
    Macos(MacosFrameView<'a>),
    Shm(ShmFrameView<'a>),
}

/// Live connection + surface caches for a single spawned `mercury_runtime_host` instance.
pub struct WorkerSession {
    child: Child,
    _listener: IpcListener,
    stream: IpcStream,
    #[cfg(target_os = "macos")]
    mach_receiver: Option<MachPortReceiver>,
    #[cfg(target_os = "macos")]
    macos_surfaces: MacosSurfaceCache,
    shm_surfaces: HashMap<(SurfaceKind, u64), ShmSurfaceRing>,
    latest_frames: HashMap<SurfaceKind, FrameReadyEvent>,
    pending_bounds_updates: Vec<NodeBoundsEntry>,
    bake_progress_events: Vec<BakeProgressEvent>,
    stderr_tail: Arc<Mutex<VecDeque<String>>>,
    stderr_thread: Option<JoinHandle<()>>,
    next_request_id: u64,
    request_timeout: Duration,
    bake_timeout: Duration,
    worker_pid: u32,
    engine_version: String,
    active_transport: TransportKind,
}

impl WorkerSession {
    pub fn worker_pid(&self) -> u32 {
        self.worker_pid
    }

    pub fn engine_version(&self) -> &str {
        &self.engine_version
    }

    pub fn active_transport(&self) -> TransportKind {
        self.active_transport
    }

    pub fn stderr_tail(&self) -> Vec<String> {
        self.stderr_tail
            .lock()
            .map(|q| q.iter().cloned().collect())
            .unwrap_or_default()
    }

    pub fn is_child_exited(&mut self) -> bool {
        matches!(self.child.try_wait(), Ok(Some(_)))
    }

    pub fn try_exit_status_string(&mut self) -> Option<String> {
        match self.child.try_wait() {
            Ok(Some(status)) => Some(format!("{status}")),
            _ => None,
        }
    }

    pub fn ping(&mut self, nonce: u64) -> io::Result<PingResult> {
        self.request(methods::PING, &PingParams { nonce })
    }

    pub fn resize_surface(
        &mut self,
        surface: SurfaceKind,
        width: u32,
        height: u32,
        scale_factor: f64,
    ) -> io::Result<ResizeSurfaceResult> {
        self.request(
            methods::RESIZE_SURFACE,
            &ResizeSurfaceParams {
                surface,
                width,
                height,
                scale_factor,
            },
        )
    }

    pub fn render_test_frame(
        &mut self,
        surface: SurfaceKind,
        frame_seed: u64,
    ) -> io::Result<FrameReadyEvent> {
        let res: RenderTestFrameResult = self.request(
            methods::RENDER_TEST_FRAME,
            &RenderTestFrameParams {
                surface,
                frame_seed,
            },
        )?;
        if let Some(ev) = self.latest_frames.get(&surface)
            && ev.frame_id == res.frame_id
            && ev.generation == res.generation
        {
            return Ok(ev.clone());
        }
        Ok(FrameReadyEvent {
            surface,
            generation: res.generation,
            slot: res.slot,
            frame_id: res.frame_id,
            width: res.width.unwrap_or(0),
            height: res.height.unwrap_or(0),
            checksum: res.checksum,
        })
    }

    /// Return metadata for the most recently published `FrameReady` event on `surface`.
    pub fn latest_frame_meta(&self, surface: SurfaceKind) -> Option<&FrameReadyEvent> {
        self.latest_frames.get(&surface)
    }

    /// Read the pixel checksum directly from the mapped SHM or macOS `IOSurface`
    /// ring for `(surface, generation, slot)`.
    pub fn read_slot_checksum(
        &self,
        surface: SurfaceKind,
        generation: u64,
        slot: u32,
    ) -> Option<u64> {
        #[cfg(target_os = "macos")]
        if let Some(ring) = self.macos_surfaces.get(surface, generation) {
            return ring.slot_checksum(slot as usize);
        }
        if let Some(ring) = self.shm_surfaces.get(&(surface, generation)) {
            return ring.slot_checksum(slot as usize);
        }
        None
    }

    /// Borrow the zero-copy `CVPixelBuffer` for `(surface, generation, slot)` on macOS.
    #[cfg(target_os = "macos")]
    pub fn pixel_buffer(
        &self,
        surface: SurfaceKind,
        generation: u64,
        slot: u32,
    ) -> Option<&core_video::pixel_buffer::CVPixelBuffer> {
        self.macos_surfaces
            .get(surface, generation)?
            .pixel_buffer(slot as usize)
    }

    /// Borrow the latest zero-copy `CVPixelBuffer` for `surface` on macOS.
    #[cfg(target_os = "macos")]
    pub fn latest_pixel_buffer(
        &self,
        surface: SurfaceKind,
    ) -> Option<&core_video::pixel_buffer::CVPixelBuffer> {
        let ev = self.latest_frames.get(&surface)?;
        self.pixel_buffer(surface, ev.generation, ev.slot)
    }

    /// Borrow the latest macOS `CVPixelBuffer` + `IOSurfaceRef` + metadata for `surface`.
    #[cfg(target_os = "macos")]
    pub fn latest_macos_frame(&self, surface: SurfaceKind) -> Option<MacosFrameView<'_>> {
        let ev = self.latest_frames.get(&surface)?;
        let ring = self.macos_surfaces.get(surface, ev.generation)?;
        let pixel_buffer = ring.pixel_buffer(ev.slot as usize)?;
        let iosurface = ring.iosurface_raw(ev.slot as usize)?;
        Some(MacosFrameView {
            pixel_buffer,
            iosurface,
            width: ring.width(),
            height: ring.height(),
            frame_id: ev.frame_id,
            generation: ev.generation,
            slot: ev.slot,
            checksum: ev.checksum,
        })
    }

    /// Borrow the mapped SHM surface ring for `(surface, generation)`.
    pub fn shm_ring(&self, surface: SurfaceKind, generation: u64) -> Option<&ShmSurfaceRing> {
        self.shm_surfaces.get(&(surface, generation))
    }

    /// Borrow the raw BGRA8 slice and `(width, height, stride)` for a specific SHM slot.
    pub fn shm_frame(
        &self,
        surface: SurfaceKind,
        generation: u64,
        slot: u32,
    ) -> Option<(&[u8], u32, u32, u32)> {
        let ring = self.shm_surfaces.get(&(surface, generation))?;
        let bytes = ring.slot_bytes(slot as usize)?;
        Some((bytes, ring.width(), ring.height(), ring.stride()))
    }

    /// Borrow the latest rendered BGRA8 SHM frame for `surface`.
    pub fn latest_shm_frame(&self, surface: SurfaceKind) -> Option<ShmFrameView<'_>> {
        let ev = self.latest_frames.get(&surface)?;
        let ring = self.shm_surfaces.get(&(surface, ev.generation))?;
        let bytes = ring.slot_bytes(ev.slot as usize)?;
        Some(ShmFrameView {
            bytes,
            width: ring.width(),
            height: ring.height(),
            stride: ring.stride(),
            frame_id: ev.frame_id,
            generation: ev.generation,
            slot: ev.slot,
            checksum: ev.checksum,
        })
    }

    /// Borrow the latest rendered frame on `surface`, choosing macOS zero-copy
    /// `IOSurface` when active and falling back to SHM BGRA8 otherwise.
    pub fn latest_frame(&self, surface: SurfaceKind) -> Option<LatestSurfaceFrame<'_>> {
        #[cfg(target_os = "macos")]
        if let Some(macos) = self.latest_macos_frame(surface) {
            return Some(LatestSurfaceFrame::Macos(macos));
        }
        self.latest_shm_frame(surface).map(LatestSurfaceFrame::Shm)
    }

    /// Drain any asynchronous `BoundsUpdated` entries emitted by the worker.
    pub fn drain_bounds_updates(&mut self) -> Vec<NodeBoundsEntry> {
        std::mem::take(&mut self.pending_bounds_updates)
    }

    /// Drain recorded `BakeProgress` events emitted during `BakeLightProbes`.
    pub fn drain_bake_progress(&mut self) -> Vec<BakeProgressEvent> {
        std::mem::take(&mut self.bake_progress_events)
    }

    /// Return the configured timeout for long-running GI bakes.
    pub fn bake_timeout(&self) -> Duration {
        self.bake_timeout
    }

    /// Send a typed MessagePack RPC request (preserving true MessagePack `bin`
    /// fields) and pump intervening events until the matching response arrives.
    pub fn request<P: Serialize + ?Sized, R: DeserializeOwned>(
        &mut self,
        method: &str,
        params: &P,
    ) -> io::Result<R> {
        self.request_inner::<P, R, fn(&BakeProgressEvent)>(method, params, None, None)
    }

    pub(crate) fn request_with_progress<P, R, F>(
        &mut self,
        method: &str,
        params: &P,
        timeout_override: Option<Duration>,
        on_bake_progress: Option<&mut F>,
    ) -> io::Result<R>
    where
        P: Serialize + ?Sized,
        R: DeserializeOwned,
        F: FnMut(&BakeProgressEvent),
    {
        self.request_inner(method, params, timeout_override, on_bake_progress)
    }

    fn request_inner<P, R, F>(
        &mut self,
        method: &str,
        params: &P,
        timeout_override: Option<Duration>,
        mut on_bake_progress: Option<&mut F>,
    ) -> io::Result<R>
    where
        P: Serialize + ?Sized,
        R: DeserializeOwned,
        F: FnMut(&BakeProgressEvent),
    {
        let id = self.next_request_id;
        self.next_request_id += 1;

        let payload = encode_typed_request(id, method, params)
            .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e.to_string()))?;

        if let Some(timeout) = timeout_override {
            let _ = self.stream.set_read_timeout(Some(timeout));
        }

        let res = (|| {
            self.stream.send_raw_frame(&payload, None)?;

            loop {
                let (raw_payload, attached_fd) = self.stream.recv_raw_frame()?;
                let meta = decode_frame_meta(&raw_payload)
                    .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e.to_string()))?;
                match meta {
                    DecodedFrameMeta::Event { event } => {
                        self.handle_raw_event(
                            &event,
                            &raw_payload,
                            attached_fd,
                            on_bake_progress.as_deref_mut(),
                        )?;
                    }
                    DecodedFrameMeta::Response {
                        id: resp_id,
                        ok,
                        error,
                    } => {
                        if resp_id != id {
                            return Err(io::Error::new(
                                io::ErrorKind::InvalidData,
                                format!("mismatched response id: expected {id}, got {resp_id}"),
                            ));
                        }
                        if !ok {
                            let msg = error.unwrap_or_else(|| "unknown worker error".into());
                            return Err(io::Error::other(format!("IPC {method} failed: {msg}")));
                        }
                        let parsed: R =
                            decode_typed_response_result(&raw_payload).map_err(|e| {
                                io::Error::new(
                                    io::ErrorKind::InvalidData,
                                    format!("failed to decode {method} response: {e}"),
                                )
                            })?;
                        return Ok(parsed);
                    }
                    DecodedFrameMeta::Request { method: req_m, .. } => {
                        return Err(io::Error::new(
                            io::ErrorKind::InvalidData,
                            format!("unexpected worker-initiated request '{req_m}'"),
                        ));
                    }
                }
            }
        })();

        if timeout_override.is_some() {
            let _ = self.stream.set_read_timeout(Some(self.request_timeout));
        }
        res
    }

    fn handle_raw_event<F>(
        &mut self,
        event: &str,
        raw_payload: &[u8],
        attached_fd: Option<ReceivedFd>,
        on_bake_progress: Option<&mut F>,
    ) -> io::Result<()>
    where
        F: FnMut(&BakeProgressEvent),
    {
        match event {
            events::SURFACE_ALLOCATED => {
                let ev: SurfaceAllocatedEvent =
                    decode_typed_event_data(raw_payload).map_err(|e| {
                        io::Error::new(
                            io::ErrorKind::InvalidData,
                            format!("invalid SurfaceAllocated event: {e}"),
                        )
                    })?;
                match ev.pixel_format {
                    PixelFormat::Bgra8Shm => {
                        #[cfg(unix)]
                        let ring = if let Some(fd) = attached_fd {
                            ShmSurfaceRing::from_fd(
                                fd,
                                ev.generation,
                                ev.width,
                                ev.height,
                                ev.stride,
                                ev.slot_count as usize,
                            )?
                        } else if let Some(name) = ev.shm_name.as_deref() {
                            ShmSurfaceRing::from_shm_name(
                                name,
                                ev.generation,
                                ev.width,
                                ev.height,
                                ev.stride,
                                ev.slot_count as usize,
                            )?
                        } else {
                            return Err(io::Error::new(
                                io::ErrorKind::InvalidData,
                                "SurfaceAllocated (bgra8_shm) missing SCM_RIGHTS FD and shm_name",
                            ));
                        };
                        #[cfg(windows)]
                        let ring = {
                            let _ = attached_fd;
                            let name = ev.shm_name.as_deref().ok_or_else(|| {
                                io::Error::new(
                                    io::ErrorKind::InvalidData,
                                    "SurfaceAllocated (bgra8_shm) missing shm_name on Windows",
                                )
                            })?;
                            ShmSurfaceRing::from_shm_name(
                                name,
                                ev.generation,
                                ev.width,
                                ev.height,
                                ev.stride,
                                ev.slot_count as usize,
                            )?
                        };

                        self.shm_surfaces
                            .retain(|&(s, g), _| s != ev.surface || g >= ev.generation);
                        self.shm_surfaces.insert((ev.surface, ev.generation), ring);
                    }
                    PixelFormat::Nv12IoSurface => {
                        #[cfg(target_os = "macos")]
                        {
                            let rx = self.mach_receiver.as_ref().ok_or_else(|| {
                                io::Error::other(
                                    "received nv12_iosurface event without MachPortReceiver",
                                )
                            })?;
                            self.macos_surfaces.receive_for_generation(
                                rx,
                                ev.surface,
                                ev.generation,
                                self.request_timeout,
                            )?;
                        }
                        #[cfg(not(target_os = "macos"))]
                        {
                            return Err(io::Error::new(
                                io::ErrorKind::Unsupported,
                                "nv12_iosurface is only supported on macOS",
                            ));
                        }
                    }
                }
            }
            events::FRAME_READY => {
                let ev: FrameReadyEvent = decode_typed_event_data(raw_payload).map_err(|e| {
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("invalid FrameReady event: {e}"),
                    )
                })?;
                self.latest_frames.insert(ev.surface, ev);
            }
            events::BOUNDS_UPDATED => {
                let ev: BoundsUpdatedEvent = decode_typed_event_data(raw_payload).map_err(|e| {
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("invalid BoundsUpdated event: {e}"),
                    )
                })?;
                self.pending_bounds_updates.extend(ev.bounds);
            }
            events::BAKE_PROGRESS => {
                let ev: BakeProgressEvent = decode_typed_event_data(raw_payload).map_err(|e| {
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("invalid BakeProgress event: {e}"),
                    )
                })?;
                if let Some(cb) = on_bake_progress {
                    cb(&ev);
                }
                self.bake_progress_events.push(ev);
            }
            _ => {}
        }
        Ok(())
    }

    fn shutdown_gracefully(&mut self) {
        let _: io::Result<serde_json::Value> =
            self.request(methods::SHUTDOWN, &ShutdownParams {});
        let deadline = Instant::now() + Duration::from_millis(500);
        while Instant::now() < deadline {
            if matches!(self.child.try_wait(), Ok(Some(_))) {
                break;
            }
            thread::sleep(Duration::from_millis(10));
        }
        if !matches!(self.child.try_wait(), Ok(Some(_))) {
            let _ = self.child.kill();
            let _ = self.child.wait();
        }
        if let Some(handle) = self.stderr_thread.take() {
            let _ = handle.join();
        }
    }
}

impl Drop for WorkerSession {
    fn drop(&mut self) {
        if !matches!(self.child.try_wait(), Ok(Some(_))) {
            let _ = self.child.kill();
            let _ = self.child.wait();
        }
        if let Some(handle) = self.stderr_thread.take() {
            let _ = handle.join();
        }
    }
}

/// Supervises the `mercury_runtime_host` worker lifecycle, automatically
/// respawning with exponential backoff, replaying cached [`WorkerSessionState`],
/// running optional custom resync hooks, and recording [`CrashReport`]s.
pub struct RuntimeSupervisor {
    config: SupervisorConfig,
    session: Option<WorkerSession>,
    pub(crate) state: WorkerSessionState,
    auto_resync: bool,
    resync: Option<ResyncCallback>,
    crash_callback: Option<CrashCallback>,
    crash_reports: Vec<CrashReport>,
    respawn_count: u64,
    last_stderr_tail: Vec<String>,
}

impl RuntimeSupervisor {
    /// Spawn `mercury_runtime_host` and complete the initial `Handshake`.
    pub fn spawn(config: SupervisorConfig) -> io::Result<Self> {
        let session = spawn_session(&config)?;
        Ok(Self {
            config,
            session: Some(session),
            state: WorkerSessionState::default(),
            auto_resync: true,
            resync: None,
            crash_callback: None,
            crash_reports: Vec::new(),
            respawn_count: 0,
            last_stderr_tail: Vec::new(),
        })
    }

    /// Enable or disable automatic replay of [`WorkerSessionState`] on respawn
    /// (enabled by default).
    pub fn set_auto_resync(&mut self, enabled: bool) {
        self.auto_resync = enabled;
    }

    /// Borrow the tracked [`WorkerSessionState`] snapshot used for automatic
    /// crash-resilience resync.
    pub fn state_snapshot(&self) -> &WorkerSessionState {
        &self.state
    }

    /// Mutably borrow the tracked [`WorkerSessionState`] snapshot.
    pub fn state_snapshot_mut(&mut self) -> &mut WorkerSessionState {
        &mut self.state
    }

    /// Install a resync callback invoked immediately after every automatic respawn
    /// (runs after [`WorkerSessionState`] replay when `auto_resync` is enabled).
    pub fn set_resync_callback<F>(&mut self, callback: F)
    where
        F: FnMut(&mut WorkerSession) -> io::Result<()> + Send + 'static,
    {
        self.resync = Some(Box::new(callback));
    }

    /// Install a callback invoked with a [`CrashReport`] every time the worker
    /// crashes and is respawned (for the editor Console / Crash Viewer).
    pub fn set_crash_callback<F>(&mut self, callback: F)
    where
        F: FnMut(&CrashReport) + Send + 'static,
    {
        self.crash_callback = Some(Box::new(callback));
    }

    /// Drain all recorded [`CrashReport`]s since the last drain.
    pub fn drain_crash_reports(&mut self) -> Vec<CrashReport> {
        std::mem::take(&mut self.crash_reports)
    }

    /// Borrow the most recent [`CrashReport`], if any crash occurred.
    pub fn last_crash_report(&self) -> Option<&CrashReport> {
        self.crash_reports.last()
    }

    pub fn worker_pid(&self) -> Option<u32> {
        self.session.as_ref().map(WorkerSession::worker_pid)
    }

    pub fn active_transport(&self) -> Option<TransportKind> {
        self.session.as_ref().map(WorkerSession::active_transport)
    }

    pub fn engine_version(&self) -> Option<&str> {
        self.session.as_ref().map(WorkerSession::engine_version)
    }

    pub fn respawn_count(&self) -> u64 {
        self.respawn_count
    }

    pub fn stderr_tail(&self) -> Vec<String> {
        if let Some(session) = &self.session {
            let tail = session.stderr_tail();
            if !tail.is_empty() {
                return tail;
            }
        }
        self.last_stderr_tail.clone()
    }

    /// Drain any asynchronous `BoundsUpdated` entries emitted by the active worker.
    pub fn drain_bounds_updates(&mut self) -> Vec<NodeBoundsEntry> {
        self.session
            .as_mut()
            .map(WorkerSession::drain_bounds_updates)
            .unwrap_or_default()
    }

    /// Drain recorded `BakeProgress` events emitted by the active worker.
    pub fn drain_bake_progress(&mut self) -> Vec<BakeProgressEvent> {
        self.session
            .as_mut()
            .map(WorkerSession::drain_bake_progress)
            .unwrap_or_default()
    }

    /// Check if the child has exited; if so, respawn with exponential backoff
    /// and execute state resync + custom resync callback. Returns `Ok(true)` if
    /// a respawn occurred.
    pub fn ensure_alive_and_recover(&mut self) -> io::Result<bool> {
        let needs_respawn = match self.session.as_mut() {
            Some(s) => s.is_child_exited(),
            None => true,
        };
        if !needs_respawn {
            return Ok(false);
        }
        self.respawn_with_backoff("worker process exited unexpectedly")?;
        Ok(true)
    }

    /// Execute a `Ping` RPC, automatically recovering once if the worker died.
    pub fn ping(&mut self, nonce: u64) -> io::Result<PingResult> {
        self.with_recovery(|s| s.ping(nonce))
    }

    /// Execute a `ResizeSurface` RPC, automatically recovering once if the worker died,
    /// and cache the surface dimensions in [`WorkerSessionState`].
    pub fn resize_surface(
        &mut self,
        surface: SurfaceKind,
        width: u32,
        height: u32,
        scale_factor: f64,
    ) -> io::Result<ResizeSurfaceResult> {
        let res = self.with_recovery(|s| s.resize_surface(surface, width, height, scale_factor))?;
        self.state.surfaces.insert(
            surface,
            ResizeSurfaceParams {
                surface,
                width,
                height,
                scale_factor,
            },
        );
        Ok(res)
    }

    /// Execute a `RenderTestFrame` RPC, automatically recovering once if the worker died.
    pub fn render_test_frame(
        &mut self,
        surface: SurfaceKind,
        frame_seed: u64,
    ) -> io::Result<FrameReadyEvent> {
        self.with_recovery(|s| s.render_test_frame(surface, frame_seed))
    }

    /// Return metadata for the latest `FrameReady` event on `surface`.
    pub fn latest_frame_meta(&self, surface: SurfaceKind) -> Option<&FrameReadyEvent> {
        self.session.as_ref()?.latest_frame_meta(surface)
    }

    /// Read the pixel checksum directly from the active surface ring.
    pub fn read_slot_checksum(
        &self,
        surface: SurfaceKind,
        generation: u64,
        slot: u32,
    ) -> Option<u64> {
        self.session
            .as_ref()?
            .read_slot_checksum(surface, generation, slot)
    }

    /// Borrow the zero-copy `CVPixelBuffer` for `(surface, generation, slot)` on macOS.
    #[cfg(target_os = "macos")]
    pub fn pixel_buffer(
        &self,
        surface: SurfaceKind,
        generation: u64,
        slot: u32,
    ) -> Option<&core_video::pixel_buffer::CVPixelBuffer> {
        self.session
            .as_ref()?
            .pixel_buffer(surface, generation, slot)
    }

    /// Borrow the latest zero-copy `CVPixelBuffer` for `surface` on macOS.
    #[cfg(target_os = "macos")]
    pub fn latest_pixel_buffer(
        &self,
        surface: SurfaceKind,
    ) -> Option<&core_video::pixel_buffer::CVPixelBuffer> {
        self.session.as_ref()?.latest_pixel_buffer(surface)
    }

    /// Borrow the latest macOS `CVPixelBuffer` + `IOSurfaceRef` + metadata for `surface`.
    #[cfg(target_os = "macos")]
    pub fn latest_macos_frame(&self, surface: SurfaceKind) -> Option<MacosFrameView<'_>> {
        self.session.as_ref()?.latest_macos_frame(surface)
    }

    /// Borrow the raw BGRA8 slice and `(width, height, stride)` for a specific SHM slot.
    pub fn shm_frame(
        &self,
        surface: SurfaceKind,
        generation: u64,
        slot: u32,
    ) -> Option<(&[u8], u32, u32, u32)> {
        self.session.as_ref()?.shm_frame(surface, generation, slot)
    }

    /// Borrow the latest rendered BGRA8 SHM frame for `surface`.
    pub fn latest_shm_frame(&self, surface: SurfaceKind) -> Option<ShmFrameView<'_>> {
        self.session.as_ref()?.latest_shm_frame(surface)
    }

    /// Borrow the latest rendered frame on `surface` (macOS `IOSurface` or SHM BGRA8).
    pub fn latest_frame(&self, surface: SurfaceKind) -> Option<LatestSurfaceFrame<'_>> {
        self.session.as_ref()?.latest_frame(surface)
    }

    /// Gracefully shut down the worker process.
    pub fn shutdown(&mut self) {
        if let Some(mut session) = self.session.take() {
            session.shutdown_gracefully();
            self.last_stderr_tail = session.stderr_tail();
        }
    }

    pub(crate) fn with_recovery<T>(
        &mut self,
        mut op: impl FnMut(&mut WorkerSession) -> io::Result<T>,
    ) -> io::Result<T> {
        self.ensure_alive_and_recover()?;

        let first = {
            let session = self.session.as_mut().ok_or_else(|| {
                io::Error::new(io::ErrorKind::NotConnected, "no active worker session")
            })?;
            op(session)
        };
        match first {
            Ok(v) => Ok(v),
            Err(err) => {
                let child_dead = self
                    .session
                    .as_mut()
                    .is_none_or(WorkerSession::is_child_exited);
                if child_dead || is_disconnect_error(&err) {
                    let reason = format!("IPC error during call: {err}");
                    self.respawn_with_backoff(&reason)?;
                    let session = self.session.as_mut().ok_or_else(|| {
                        io::Error::new(io::ErrorKind::NotConnected, "no active worker session")
                    })?;
                    op(session)
                } else {
                    Err(err)
                }
            }
        }
    }

    fn respawn_with_backoff(&mut self, reason: &str) -> io::Result<()> {
        let start = Instant::now();
        let mut crashed_pid = None;
        let mut exit_status = None;

        if let Some(mut old) = self.session.take() {
            crashed_pid = Some(old.worker_pid());
            exit_status = old.try_exit_status_string();
            let tail_arc = Arc::clone(&old.stderr_tail);
            // Dropping `old` waits for the child and joins `stderr_thread` so
            // all crash output is flushed before we snapshot `stderr_tail`.
            drop(old);
            self.last_stderr_tail = tail_arc
                .lock()
                .map(|q| q.iter().cloned().collect())
                .unwrap_or_default();
        }

        let mut backoff = self.config.initial_backoff;
        let attempts = self.config.max_respawn_attempts.max(1);
        let mut last_err: Option<io::Error> = None;

        for attempt in 0..attempts {
            if attempt > 0 {
                thread::sleep(backoff);
                backoff = backoff.saturating_mul(2).min(self.config.max_backoff);
            }

            match spawn_session(&self.config) {
                Ok(mut new_session) => {
                    if self.auto_resync
                        && let Err(err) = self.state.resync_session(&mut new_session)
                    {
                        last_err = Some(err);
                        continue;
                    }
                    if let Some(resync) = self.resync.as_mut()
                        && let Err(err) = resync(&mut new_session)
                    {
                        last_err = Some(err);
                        continue;
                    }
                    let new_pid = new_session.worker_pid();
                    self.respawn_count += 1;
                    let report = CrashReport {
                        crashed_pid,
                        new_pid,
                        respawn_number: self.respawn_count,
                        exit_status,
                        reason: reason.to_owned(),
                        stderr_tail: self.last_stderr_tail.clone(),
                        recovered_in: start.elapsed(),
                    };
                    if let Some(cb) = self.crash_callback.as_mut() {
                        cb(&report);
                    }
                    self.crash_reports.push(report);
                    self.session = Some(new_session);
                    return Ok(());
                }
                Err(err) => {
                    last_err = Some(err);
                }
            }
        }

        Err(last_err.unwrap_or_else(|| io::Error::other("failed to respawn mercury_runtime_host")))
    }
}

impl Drop for RuntimeSupervisor {
    fn drop(&mut self) {
        self.shutdown();
    }
}

fn is_disconnect_error(err: &io::Error) -> bool {
    matches!(
        err.kind(),
        io::ErrorKind::UnexpectedEof
            | io::ErrorKind::BrokenPipe
            | io::ErrorKind::ConnectionReset
            | io::ErrorKind::ConnectionAborted
            | io::ErrorKind::NotConnected
    )
}

fn unique_endpoint_path() -> PathBuf {
    let seq = ENDPOINT_SEQ.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    #[cfg(unix)]
    {
        // Keep Unix domain socket path well below macOS's 104-byte sun_path limit.
        PathBuf::from(format!("/tmp/mrc_ipc_{pid}_{seq}.sock"))
    }
    #[cfg(windows)]
    {
        PathBuf::from(format!(r"\\.\pipe\mercury_ipc_{pid}_{seq}"))
    }
}

fn spawn_session(config: &SupervisorConfig) -> io::Result<WorkerSession> {
    let endpoint_path = unique_endpoint_path();
    let listener = IpcListener::bind(&endpoint_path)?;

    #[cfg(target_os = "macos")]
    let mach_receiver = if config.preferred_transport == TransportKind::IoSurface {
        Some(MachPortReceiver::new()?)
    } else {
        None
    };

    let mut cmd = Command::new(&config.worker_binary);
    cmd.arg("--ipc-endpoint")
        .arg(listener.endpoint_string())
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::piped());

    for (k, v) in &config.env {
        cmd.env(k, v);
    }

    #[cfg(target_os = "macos")]
    if let Some(rx) = &mach_receiver {
        cmd.arg("--mach-service").arg(rx.service_name());
    }

    let mut child = {
        #[cfg(target_os = "macos")]
        {
            let _guard = MACOS_SPAWN_MUTEX
                .lock()
                .unwrap_or_else(|e| e.into_inner());
            if let Some(rx) = &mach_receiver {
                let _ = rx.register_for_spawn();
            }
            let spawned = cmd.spawn();
            if let Some(rx) = &mach_receiver {
                rx.unregister_for_spawn();
            }
            spawned?
        }
        #[cfg(not(target_os = "macos"))]
        {
            cmd.spawn()?
        }
    };

    let stderr_tail = Arc::new(Mutex::new(VecDeque::with_capacity(
        config.stderr_tail_lines.max(1),
    )));
    let stderr_thread = child.stderr.take().map(|stderr| {
        let tail_ref = Arc::clone(&stderr_tail);
        let max_lines = config.stderr_tail_lines.max(1);
        thread::spawn(move || {
            let reader = BufReader::new(stderr);
            for line in reader.lines().map_while(Result::ok) {
                if let Ok(mut q) = tail_ref.lock() {
                    if q.len() >= max_lines {
                        q.pop_front();
                    }
                    q.push_back(line);
                }
            }
        })
    });

    let stream = match listener.accept_timeout(config.connect_timeout) {
        Ok(s) => s,
        Err(err) => {
            let _ = child.kill();
            let _ = child.wait();
            if let Some(handle) = stderr_thread {
                let _ = handle.join();
            }
            let tail = stderr_tail
                .lock()
                .map(|q| q.iter().cloned().collect::<Vec<_>>().join("\n"))
                .unwrap_or_default();
            return Err(io::Error::new(
                err.kind(),
                format!("worker failed to connect ({err}); stderr:\n{tail}"),
            ));
        }
    };
    stream.set_read_timeout(Some(config.request_timeout))?;
    stream.set_write_timeout(Some(config.request_timeout))?;

    let mut session = WorkerSession {
        child,
        _listener: listener,
        stream,
        #[cfg(target_os = "macos")]
        mach_receiver,
        #[cfg(target_os = "macos")]
        macos_surfaces: MacosSurfaceCache::new(),
        shm_surfaces: HashMap::new(),
        latest_frames: HashMap::new(),
        pending_bounds_updates: Vec::new(),
        bake_progress_events: Vec::new(),
        stderr_tail,
        stderr_thread,
        next_request_id: 1,
        request_timeout: config.request_timeout,
        bake_timeout: config.bake_timeout,
        worker_pid: 0,
        engine_version: String::new(),
        active_transport: config.preferred_transport,
    };

    let hs: HandshakeResult = session.request(
        methods::HANDSHAKE,
        &HandshakeParams {
            protocol_version: PROTOCOL_VERSION,
            editor_pid: std::process::id(),
            transport: config.preferred_transport,
            skip_frame_checksum: config.skip_frame_checksum,
        },
    )?;
    if hs.protocol_version != PROTOCOL_VERSION {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!(
                "unsupported protocol_version {} (expected {PROTOCOL_VERSION})",
                hs.protocol_version
            ),
        ));
    }

    session.worker_pid = hs.worker_pid;
    session.engine_version = hs.engine_version;
    session.active_transport = hs.transport;

    Ok(session)
}
