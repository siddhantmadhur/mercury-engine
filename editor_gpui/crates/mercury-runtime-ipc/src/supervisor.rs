// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! `mercury_runtime_host` child-process supervisor with handshake, stderr tail
//! capture, surface ring management, and exponential-backoff crash recovery.

use crate::protocol::{
    Envelope, FrameReadyEvent, HandshakeParams, HandshakeResult, PROTOCOL_VERSION, PingParams,
    PingResult, PixelFormat, RenderTestFrameParams, RenderTestFrameResult, ResizeSurfaceParams,
    ResizeSurfaceResult, ShutdownParams, SurfaceAllocatedEvent, SurfaceKind, TransportKind, events,
    methods,
};
#[cfg(target_os = "macos")]
use crate::surface_macos::{MachPortReceiver, MacosSurfaceCache};
use crate::surface_shm::ShmSurfaceRing;
use crate::transport::{IpcListener, IpcStream, ReceivedFd};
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
    pub initial_backoff: Duration,
    pub max_backoff: Duration,
    pub max_respawn_attempts: usize,
    pub stderr_tail_lines: usize,
}

impl SupervisorConfig {
    pub fn new(worker_binary: impl Into<PathBuf>) -> Self {
        Self {
            worker_binary: worker_binary.into(),
            preferred_transport: TransportKind::default_for_platform(),
            connect_timeout: Duration::from_secs(5),
            request_timeout: Duration::from_secs(5),
            initial_backoff: Duration::from_millis(25),
            max_backoff: Duration::from_millis(500),
            max_respawn_attempts: 5,
            stderr_tail_lines: 64,
        }
    }
}

/// Callback invoked right after a worker respawns and finishes `Handshake` so
/// the caller can re-create surfaces or push editor state back to the worker.
pub type ResyncCallback = Box<dyn FnMut(&mut WorkerSession) -> io::Result<()> + Send>;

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
    stderr_tail: Arc<Mutex<VecDeque<String>>>,
    stderr_thread: Option<JoinHandle<()>>,
    next_request_id: u64,
    request_timeout: Duration,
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

    /// Borrow the mapped SHM surface ring for `(surface, generation)`.
    pub fn shm_ring(&self, surface: SurfaceKind, generation: u64) -> Option<&ShmSurfaceRing> {
        self.shm_surfaces.get(&(surface, generation))
    }

    /// Send an RPC request and pump events until the matching response arrives.
    pub fn request<P: serde::Serialize, R: DeserializeOwned>(
        &mut self,
        method: &str,
        params: &P,
    ) -> io::Result<R> {
        let id = self.next_request_id;
        self.next_request_id += 1;

        let req = Envelope::request(id, method, params)
            .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e.to_string()))?;
        self.stream.send_frame(&req, None)?;

        loop {
            let (envelope, attached_fd) = self.stream.recv_frame()?;
            match envelope {
                Envelope::Event { event, data } => {
                    self.handle_event(&event, data, attached_fd)?;
                }
                Envelope::Response {
                    id: resp_id,
                    ok,
                    result,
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
                    let val = result.unwrap_or_else(|| serde_json::Value::Object(Default::default()));
                    let parsed: R = serde_json::from_value(val).map_err(|e| {
                        io::Error::new(
                            io::ErrorKind::InvalidData,
                            format!("failed to decode {method} response: {e}"),
                        )
                    })?;
                    return Ok(parsed);
                }
                Envelope::Request { method: req_m, .. } => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("unexpected worker-initiated request '{req_m}'"),
                    ));
                }
            }
        }
    }

    fn handle_event(
        &mut self,
        event: &str,
        data: serde_json::Value,
        attached_fd: Option<ReceivedFd>,
    ) -> io::Result<()> {
        match event {
            events::SURFACE_ALLOCATED => {
                let ev: SurfaceAllocatedEvent = serde_json::from_value(data).map_err(|e| {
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
                let ev: FrameReadyEvent = serde_json::from_value(data).map_err(|e| {
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("invalid FrameReady event: {e}"),
                    )
                })?;
                self.latest_frames.insert(ev.surface, ev);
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
/// respawning with exponential backoff and running a resync hook after crashes.
pub struct RuntimeSupervisor {
    config: SupervisorConfig,
    session: Option<WorkerSession>,
    resync: Option<ResyncCallback>,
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
            resync: None,
            respawn_count: 0,
            last_stderr_tail: Vec::new(),
        })
    }

    /// Install a resync callback invoked immediately after every automatic respawn.
    pub fn set_resync_callback<F>(&mut self, callback: F)
    where
        F: FnMut(&mut WorkerSession) -> io::Result<()> + Send + 'static,
    {
        self.resync = Some(Box::new(callback));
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

    /// Check if the child has exited; if so, respawn with exponential backoff
    /// and execute the resync callback. Returns `Ok(true)` if a respawn occurred.
    pub fn ensure_alive_and_recover(&mut self) -> io::Result<bool> {
        let needs_respawn = match self.session.as_mut() {
            Some(s) => s.is_child_exited(),
            None => true,
        };
        if !needs_respawn {
            return Ok(false);
        }
        self.respawn_with_backoff()?;
        Ok(true)
    }

    /// Execute a `Ping` RPC, automatically recovering once if the worker died.
    pub fn ping(&mut self, nonce: u64) -> io::Result<PingResult> {
        self.with_recovery(|s| s.ping(nonce))
    }

    /// Execute a `ResizeSurface` RPC, automatically recovering once if the worker died.
    pub fn resize_surface(
        &mut self,
        surface: SurfaceKind,
        width: u32,
        height: u32,
        scale_factor: f64,
    ) -> io::Result<ResizeSurfaceResult> {
        self.with_recovery(|s| s.resize_surface(surface, width, height, scale_factor))
    }

    /// Execute a `RenderTestFrame` RPC, automatically recovering once if the worker died.
    pub fn render_test_frame(
        &mut self,
        surface: SurfaceKind,
        frame_seed: u64,
    ) -> io::Result<FrameReadyEvent> {
        self.with_recovery(|s| s.render_test_frame(surface, frame_seed))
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

    /// Gracefully shut down the worker process.
    pub fn shutdown(&mut self) {
        if let Some(mut session) = self.session.take() {
            session.shutdown_gracefully();
            self.last_stderr_tail = session.stderr_tail();
        }
    }

    fn with_recovery<T>(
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
                    self.respawn_with_backoff()?;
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

    fn respawn_with_backoff(&mut self) -> io::Result<()> {
        if let Some(old) = self.session.take() {
            self.last_stderr_tail = old.stderr_tail();
            drop(old);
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
                    if let Some(resync) = self.resync.as_mut()
                        && let Err(err) = resync(&mut new_session)
                    {
                        last_err = Some(err);
                        continue;
                    }
                    self.respawn_count += 1;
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
        stderr_tail,
        stderr_thread,
        next_request_id: 1,
        request_timeout: config.request_timeout,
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
