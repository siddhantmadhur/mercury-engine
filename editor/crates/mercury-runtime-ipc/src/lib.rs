// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Cross-process IPC transport, protocol framing, shared pixel rings, typed
//! Phase 6 client API, and crash-resilient worker process supervision for the
//! Mercury Editor <-> `mercury_runtime_host` boundary.

pub mod client;
pub mod protocol;
pub mod supervisor;
#[cfg(target_os = "macos")]
pub mod surface_macos;
pub mod surface_shm;
pub mod transport;

pub use client::WorkerSessionState;
pub use protocol::{
    ApplySceneDeltaResult, BakeLightProbesParams, BakeLightProbesResult, BakeProgressEvent,
    BoundsUpdatedEvent, CaptureResult, CaptureViewportParams, ComponentDelta, DecodedFrameMeta,
    ElementLayoutRect, Envelope, FLAG_HAS_FD, FrameReadyEvent, GetNodeBoundsParams,
    GetNodeBoundsResult, HandshakeParams, HandshakeResult, InspectAssetParams, InspectAssetResult,
    LoadCookedMapParams, LoadCookedMapResult, LoadCookedUiParams, LoadCookedUiResult,
    MAX_PAYLOAD_BYTES, NodeAddedDelta, NodeBoundsEntry, NodeUpdatedDelta, PROTOCOL_VERSION,
    PickAtParams, PickResult, PingParams, PingResult, PixelFormat, PreviewAudioClipParams,
    PreviewAudioClipResult, ProtocolError, RaycastHit, RaycastParams, RaycastResult,
    ReloadCookedAssetParams, ReloadCookedAssetResult, RenderAssetPreviewParams, RenderFrameParams,
    RenderFrameResult, RenderMode, RenderTestFrameParams, RenderTestFrameResult,
    ResizeSurfaceParams, ResizeSurfaceResult, SURFACE_SLOTS, SceneDelta, SetCameraParams,
    SetCameraResult, SetProjectRootParams, SetProjectRootResult, SetSelectedUidParams,
    SetSelectedUidResult, SetTelemetryParams, SetTelemetryResult, ShutdownParams,
    StopAudioPreviewParams, StopAudioPreviewResult,
    SurfaceAllocatedEvent, SurfaceKind, TransformDelta, TransportKind, UiPointerKind,
    UiPreviewKeyParams, UiPreviewKeyResult, UiPreviewPointerParams, UiPreviewPointerResult,
    fnv1a64, fnv1a64_init, fnv1a64_update,
};
#[cfg(target_os = "macos")]
pub use supervisor::MacosFrameView;
pub use supervisor::{
    CrashCallback, CrashReport, LatestSurfaceFrame, ResyncCallback, RuntimeSupervisor,
    ShmFrameView, SupervisorConfig, WorkerSession,
};
pub use surface_shm::ShmSurfaceRing;
pub use transport::{IpcListener, IpcStream};
