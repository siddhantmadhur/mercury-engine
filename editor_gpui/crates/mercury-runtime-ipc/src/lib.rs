// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Cross-process IPC transport, protocol framing, shared pixel rings, and
//! worker process supervision for the Mercury Editor <-> `mercury_runtime_host`
//! boundary.

pub mod protocol;
pub mod supervisor;
#[cfg(target_os = "macos")]
pub mod surface_macos;
pub mod surface_shm;
pub mod transport;

pub use protocol::{
    Envelope, FLAG_HAS_FD, FrameReadyEvent, HandshakeParams, HandshakeResult, MAX_PAYLOAD_BYTES,
    PROTOCOL_VERSION, PingParams, PingResult, PixelFormat, ProtocolError, RenderTestFrameParams,
    RenderTestFrameResult, ResizeSurfaceParams, ResizeSurfaceResult, SURFACE_SLOTS, ShutdownParams,
    SurfaceAllocatedEvent, SurfaceKind, TransportKind, fnv1a64, fnv1a64_init, fnv1a64_update,
};
pub use supervisor::{RuntimeSupervisor, SupervisorConfig, WorkerSession};
pub use surface_shm::ShmSurfaceRing;
pub use transport::{IpcListener, IpcStream};
