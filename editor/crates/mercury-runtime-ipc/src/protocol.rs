// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Versioned IPC protocol definitions, MessagePack map & binary (`bin`)
//! encoding/decoding, and deterministic pixel checksum utilities.

use serde::de::DeserializeOwned;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::fmt;

/// Current IPC wire protocol version.
pub const PROTOCOL_VERSION: u32 = 1;

/// Maximum wire frame payload size (64 MiB).
pub const MAX_PAYLOAD_BYTES: usize = 64 * 1024 * 1024;

/// Wire frame flag indicating an attached OS descriptor (`SCM_RIGHTS` on POSIX).
pub const FLAG_HAS_FD: u8 = 0x01;

/// Number of buffers in each viewport surface ring.
pub const SURFACE_SLOTS: usize = 3;

/// FNV-1a 64-bit offset basis.
const FNV1A_64_OFFSET_BASIS: u64 = 0xcbf2_9ce4_8422_2325;
/// FNV-1a 64-bit prime.
const FNV1A_64_PRIME: u64 = 0x0000_0100_0000_01b3;

/// Initialize a 64-bit FNV-1a hash state.
#[inline]
pub const fn fnv1a64_init() -> u64 {
    FNV1A_64_OFFSET_BASIS
}

/// Update a 64-bit FNV-1a hash state with a slice of bytes.
#[inline]
pub fn fnv1a64_update(mut state: u64, bytes: &[u8]) -> u64 {
    for &b in bytes {
        state ^= u64::from(b);
        state = state.wrapping_mul(FNV1A_64_PRIME);
    }
    state
}

/// Compute a 64-bit FNV-1a hash over `bytes`.
#[inline]
pub fn fnv1a64(bytes: &[u8]) -> u64 {
    fnv1a64_update(fnv1a64_init(), bytes)
}

/// Protocol encoding/decoding error.
#[derive(Debug)]
pub enum ProtocolError {
    Encode(rmp_serde::encode::Error),
    Decode(rmp_serde::decode::Error),
    Json(serde_json::Error),
    InvalidEnvelope(String),
    PayloadTooLarge(usize),
}

impl fmt::Display for ProtocolError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Encode(e) => write!(f, "msgpack encode error: {e}"),
            Self::Decode(e) => write!(f, "msgpack decode error: {e}"),
            Self::Json(e) => write!(f, "value conversion error: {e}"),
            Self::InvalidEnvelope(msg) => write!(f, "invalid IPC envelope: {msg}"),
            Self::PayloadTooLarge(len) => {
                write!(f, "IPC payload too large: {len} > {MAX_PAYLOAD_BYTES}")
            }
        }
    }
}

impl std::error::Error for ProtocolError {}

impl From<rmp_serde::encode::Error> for ProtocolError {
    fn from(err: rmp_serde::encode::Error) -> Self {
        Self::Encode(err)
    }
}

impl From<rmp_serde::decode::Error> for ProtocolError {
    fn from(err: rmp_serde::decode::Error) -> Self {
        Self::Decode(err)
    }
}

impl From<serde_json::Error> for ProtocolError {
    fn from(err: serde_json::Error) -> Self {
        Self::Json(err)
    }
}

/// Serde helper that serializes byte slices/vectors as true MessagePack `bin`
/// (`0xc4`/`0xc5`/`0xc6`) rather than integer arrays, and deserializes either
/// MessagePack `bin` or uint8 sequences.
pub mod msgpack_bytes {
    use serde::de::{self, SeqAccess, Visitor};
    use serde::{Deserializer, Serializer};
    use std::fmt;

    pub fn serialize<S, T>(bytes: &T, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: Serializer,
        T: AsRef<[u8]> + ?Sized,
    {
        serializer.serialize_bytes(bytes.as_ref())
    }

    pub fn deserialize<'de, D>(deserializer: D) -> Result<Vec<u8>, D::Error>
    where
        D: Deserializer<'de>,
    {
        struct BytesVisitor;

        impl<'de> Visitor<'de> for BytesVisitor {
            type Value = Vec<u8>;

            fn expecting(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
                formatter.write_str("a MessagePack binary buffer or byte sequence")
            }

            fn visit_bytes<E>(self, v: &[u8]) -> Result<Self::Value, E>
            where
                E: de::Error,
            {
                Ok(v.to_vec())
            }

            fn visit_byte_buf<E>(self, v: Vec<u8>) -> Result<Self::Value, E>
            where
                E: de::Error,
            {
                Ok(v)
            }

            fn visit_seq<A>(self, mut seq: A) -> Result<Self::Value, A::Error>
            where
                A: SeqAccess<'de>,
            {
                let mut out = Vec::with_capacity(seq.size_hint().unwrap_or(0));
                while let Some(b) = seq.next_element::<u8>()? {
                    out.push(b);
                }
                Ok(out)
            }
        }

        deserializer.deserialize_byte_buf(BytesVisitor)
    }
}

/// Serde helper for `Vec<Vec<u8>>` where each element is encoded as MessagePack `bin`.
pub mod msgpack_bytes_vec {
    use super::msgpack_bytes;
    use serde::de::{SeqAccess, Visitor};
    use serde::ser::SerializeSeq;
    use serde::{Deserialize, Deserializer, Serialize, Serializer};
    use std::fmt;

    struct BorrowedBin<'a>(&'a [u8]);

    impl Serialize for BorrowedBin<'_> {
        fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
        where
            S: Serializer,
        {
            serializer.serialize_bytes(self.0)
        }
    }

    struct OwnedBin(Vec<u8>);

    impl<'de> Deserialize<'de> for OwnedBin {
        fn deserialize<D>(deserializer: D) -> Result<Self, D::Error>
        where
            D: Deserializer<'de>,
        {
            msgpack_bytes::deserialize(deserializer).map(Self)
        }
    }

    pub fn serialize<S>(items: &[Vec<u8>], serializer: S) -> Result<S::Ok, S::Error>
    where
        S: Serializer,
    {
        let mut seq = serializer.serialize_seq(Some(items.len()))?;
        for item in items {
            seq.serialize_element(&BorrowedBin(item.as_slice()))?;
        }
        seq.end()
    }

    pub fn deserialize<'de, D>(deserializer: D) -> Result<Vec<Vec<u8>>, D::Error>
    where
        D: Deserializer<'de>,
    {
        struct BinVecVisitor;

        impl<'de> Visitor<'de> for BinVecVisitor {
            type Value = Vec<Vec<u8>>;

            fn expecting(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
                formatter.write_str("a sequence of MessagePack binary buffers")
            }

            fn visit_seq<A>(self, mut seq: A) -> Result<Self::Value, A::Error>
            where
                A: SeqAccess<'de>,
            {
                let mut out = Vec::with_capacity(seq.size_hint().unwrap_or(0));
                while let Some(OwnedBin(bytes)) = seq.next_element::<OwnedBin>()? {
                    out.push(bytes);
                }
                Ok(out)
            }
        }

        deserializer.deserialize_seq(BinVecVisitor)
    }
}

/// Logical surface targets rendered by `mercury_runtime_host`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum SurfaceKind {
    #[serde(rename = "main_viewport")]
    MainViewport,
    #[serde(rename = "camera_preview")]
    CameraPreview,
    #[serde(rename = "ui_builder")]
    UiBuilder,
}

impl SurfaceKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::MainViewport => "main_viewport",
            Self::CameraPreview => "camera_preview",
            Self::UiBuilder => "ui_builder",
        }
    }

    pub const fn to_mach_id(self) -> u32 {
        match self {
            Self::MainViewport => 0,
            Self::CameraPreview => 1,
            Self::UiBuilder => 2,
        }
    }

    pub const fn from_mach_id(id: u32) -> Option<Self> {
        match id {
            0 => Some(Self::MainViewport),
            1 => Some(Self::CameraPreview),
            2 => Some(Self::UiBuilder),
            _ => None,
        }
    }
}

/// Pixel-sharing transport negotiated during `Handshake`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum TransportKind {
    #[serde(rename = "iosurface")]
    IoSurface,
    #[serde(rename = "shm")]
    Shm,
}

impl TransportKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::IoSurface => "iosurface",
            Self::Shm => "shm",
        }
    }

    /// Preferred transport for the current host OS.
    pub const fn default_for_platform() -> Self {
        #[cfg(target_os = "macos")]
        {
            Self::IoSurface
        }
        #[cfg(not(target_os = "macos"))]
        {
            Self::Shm
        }
    }
}

/// Pixel format reported by `SurfaceAllocated` / `ResizeSurface`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum PixelFormat {
    #[serde(rename = "nv12_iosurface")]
    Nv12IoSurface,
    #[serde(rename = "bgra8_shm")]
    Bgra8Shm,
}

/// Viewport rendering shading mode for `SetCamera`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum RenderMode {
    #[serde(rename = "lit")]
    Lit,
    #[serde(rename = "wireframe")]
    Wireframe,
    #[serde(rename = "unlit")]
    Unlit,
}

/// Pointer event kind for `UiPreviewPointer`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum UiPointerKind {
    #[serde(rename = "move")]
    Move,
    #[serde(rename = "down")]
    Down,
    #[serde(rename = "up")]
    Up,
    #[serde(rename = "wheel")]
    Wheel,
    #[serde(rename = "leave")]
    Leave,
}

/// Versioned IPC wire envelope (JSON-value form for generic inspection & Phase 0 tests).
#[derive(Clone, Debug, PartialEq)]
pub enum Envelope {
    Request {
        id: u64,
        method: String,
        params: Value,
    },
    Response {
        id: u64,
        ok: bool,
        result: Option<Value>,
        error: Option<String>,
    },
    Event {
        event: String,
        data: Value,
    },
}

impl Envelope {
    pub fn request<P: Serialize>(
        id: u64,
        method: impl Into<String>,
        params: &P,
    ) -> Result<Self, ProtocolError> {
        Ok(Self::Request {
            id,
            method: method.into(),
            params: serde_json::to_value(params)?,
        })
    }

    pub fn response_ok<R: Serialize>(id: u64, result: &R) -> Result<Self, ProtocolError> {
        Ok(Self::Response {
            id,
            ok: true,
            result: Some(serde_json::to_value(result)?),
            error: None,
        })
    }

    pub fn response_err(id: u64, error: impl Into<String>) -> Self {
        Self::Response {
            id,
            ok: false,
            result: None,
            error: Some(error.into()),
        }
    }

    pub fn event<D: Serialize>(event: impl Into<String>, data: &D) -> Result<Self, ProtocolError> {
        Ok(Self::Event {
            event: event.into(),
            data: serde_json::to_value(data)?,
        })
    }
}

/// Flat wire representation serialized as a MessagePack map with string keys
/// (`rmp_serde::to_vec_named`) to match C++ `nlohmann::json::to_msgpack`.
#[derive(Serialize, Deserialize)]
struct RawEnvelope {
    kind: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    id: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    method: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    params: Option<Value>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    ok: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    result: Option<Value>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    error: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    event: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    data: Option<Value>,
}

/// Encode an [`Envelope`] as a MessagePack map with string keys.
pub fn encode_envelope(envelope: &Envelope) -> Result<Vec<u8>, ProtocolError> {
    let raw = match envelope {
        Envelope::Request { id, method, params } => RawEnvelope {
            kind: "req".to_owned(),
            id: Some(*id),
            method: Some(method.clone()),
            params: Some(params.clone()),
            ok: None,
            result: None,
            error: None,
            event: None,
            data: None,
        },
        Envelope::Response {
            id,
            ok,
            result,
            error,
        } => RawEnvelope {
            kind: "resp".to_owned(),
            id: Some(*id),
            method: None,
            params: None,
            ok: Some(*ok),
            result: result.clone(),
            error: error.clone(),
            event: None,
            data: None,
        },
        Envelope::Event { event, data } => RawEnvelope {
            kind: "event".to_owned(),
            id: None,
            method: None,
            params: None,
            ok: None,
            result: None,
            error: None,
            event: Some(event.clone()),
            data: Some(data.clone()),
        },
    };
    let bytes = rmp_serde::to_vec_named(&raw)?;
    if bytes.len() > MAX_PAYLOAD_BYTES {
        return Err(ProtocolError::PayloadTooLarge(bytes.len()));
    }
    Ok(bytes)
}

/// Decode a MessagePack map payload into an [`Envelope`].
pub fn decode_envelope(bytes: &[u8]) -> Result<Envelope, ProtocolError> {
    if bytes.len() > MAX_PAYLOAD_BYTES {
        return Err(ProtocolError::PayloadTooLarge(bytes.len()));
    }
    let raw: RawEnvelope = rmp_serde::from_slice(bytes)?;
    match raw.kind.as_str() {
        "req" => Ok(Envelope::Request {
            id: raw
                .id
                .ok_or_else(|| ProtocolError::InvalidEnvelope("req missing 'id'".into()))?,
            method: raw
                .method
                .ok_or_else(|| ProtocolError::InvalidEnvelope("req missing 'method'".into()))?,
            params: raw.params.unwrap_or_else(|| Value::Object(Default::default())),
        }),
        "resp" => Ok(Envelope::Response {
            id: raw
                .id
                .ok_or_else(|| ProtocolError::InvalidEnvelope("resp missing 'id'".into()))?,
            ok: raw
                .ok
                .ok_or_else(|| ProtocolError::InvalidEnvelope("resp missing 'ok'".into()))?,
            result: raw.result,
            error: raw.error,
        }),
        "event" => Ok(Envelope::Event {
            event: raw
                .event
                .ok_or_else(|| ProtocolError::InvalidEnvelope("event missing 'event'".into()))?,
            data: raw.data.unwrap_or_else(|| Value::Object(Default::default())),
        }),
        other => Err(ProtocolError::InvalidEnvelope(format!(
            "unknown envelope kind '{other}'"
        ))),
    }
}

/// Lightweight frame header metadata decoded without allocating `params`,
/// `result`, or `data` (and safely skipping binary MessagePack `bin` fields).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DecodedFrameMeta {
    Request {
        id: u64,
        method: String,
    },
    Response {
        id: u64,
        ok: bool,
        error: Option<String>,
    },
    Event {
        event: String,
    },
}

#[derive(Serialize)]
struct TypedRequestWire<'a, P: Serialize + ?Sized> {
    kind: &'static str,
    id: u64,
    method: &'a str,
    params: &'a P,
}

#[derive(Deserialize)]
struct RawFrameMeta {
    kind: String,
    #[serde(default)]
    id: Option<u64>,
    #[serde(default)]
    method: Option<String>,
    #[serde(default)]
    ok: Option<bool>,
    #[serde(default)]
    error: Option<String>,
    #[serde(default)]
    event: Option<String>,
}

fn option_none<T>() -> Option<T> {
    None
}

#[derive(Deserialize)]
struct TypedResponseWire<R> {
    #[serde(default = "option_none")]
    result: Option<R>,
}

#[derive(Deserialize)]
struct TypedEventWire<E> {
    #[serde(default = "option_none")]
    data: Option<E>,
}

/// Encode a typed RPC request directly to MessagePack, preserving true
/// MessagePack `bin` encoding for any `#[serde(with = "msgpack_bytes")]` fields.
pub fn encode_typed_request<P: Serialize + ?Sized>(
    id: u64,
    method: &str,
    params: &P,
) -> Result<Vec<u8>, ProtocolError> {
    let wire = TypedRequestWire {
        kind: "req",
        id,
        method,
        params,
    };
    let bytes = rmp_serde::to_vec_named(&wire)?;
    if bytes.len() > MAX_PAYLOAD_BYTES {
        return Err(ProtocolError::PayloadTooLarge(bytes.len()));
    }
    Ok(bytes)
}

/// Decode envelope metadata from a raw MessagePack frame without copying
/// payload fields (supports MessagePack `bin` inside `result` / `data`).
pub fn decode_frame_meta(bytes: &[u8]) -> Result<DecodedFrameMeta, ProtocolError> {
    if bytes.len() > MAX_PAYLOAD_BYTES {
        return Err(ProtocolError::PayloadTooLarge(bytes.len()));
    }
    let raw: RawFrameMeta = rmp_serde::from_slice(bytes)?;
    match raw.kind.as_str() {
        "req" => Ok(DecodedFrameMeta::Request {
            id: raw
                .id
                .ok_or_else(|| ProtocolError::InvalidEnvelope("req missing 'id'".into()))?,
            method: raw
                .method
                .ok_or_else(|| ProtocolError::InvalidEnvelope("req missing 'method'".into()))?,
        }),
        "resp" => Ok(DecodedFrameMeta::Response {
            id: raw
                .id
                .ok_or_else(|| ProtocolError::InvalidEnvelope("resp missing 'id'".into()))?,
            ok: raw
                .ok
                .ok_or_else(|| ProtocolError::InvalidEnvelope("resp missing 'ok'".into()))?,
            error: raw.error,
        }),
        "event" => Ok(DecodedFrameMeta::Event {
            event: raw
                .event
                .ok_or_else(|| ProtocolError::InvalidEnvelope("event missing 'event'".into()))?,
        }),
        other => Err(ProtocolError::InvalidEnvelope(format!(
            "unknown envelope kind '{other}'"
        ))),
    }
}

/// Decode the `result` field of an OK response frame directly from MessagePack
/// into `R` (preserving true MessagePack `bin` fields).
pub fn decode_typed_response_result<R: DeserializeOwned>(
    bytes: &[u8],
) -> Result<R, ProtocolError> {
    if bytes.len() > MAX_PAYLOAD_BYTES {
        return Err(ProtocolError::PayloadTooLarge(bytes.len()));
    }
    let wire: TypedResponseWire<R> = rmp_serde::from_slice(bytes)?;
    match wire.result {
        Some(result) => Ok(result),
        None => {
            // Empty MessagePack fixmap `{}` for unit/empty responses.
            Ok(rmp_serde::from_slice(&[0x80])?)
        }
    }
}

/// Decode the `data` field of an event frame directly from MessagePack into `E`.
pub fn decode_typed_event_data<E: DeserializeOwned>(bytes: &[u8]) -> Result<E, ProtocolError> {
    if bytes.len() > MAX_PAYLOAD_BYTES {
        return Err(ProtocolError::PayloadTooLarge(bytes.len()));
    }
    let wire: TypedEventWire<E> = rmp_serde::from_slice(bytes)?;
    match wire.data {
        Some(data) => Ok(data),
        None => Ok(rmp_serde::from_slice(&[0x80])?),
    }
}

/// IPC RPC method names (Phase 0 + Phase 6).
pub mod methods {
    // Phase 0
    pub const HANDSHAKE: &str = "Handshake";
    pub const RESIZE_SURFACE: &str = "ResizeSurface";
    pub const RENDER_TEST_FRAME: &str = "RenderTestFrame";
    pub const PING: &str = "Ping";
    pub const SHUTDOWN: &str = "Shutdown";

    // Phase 6: Project & Scene Mirror
    pub const SET_PROJECT_ROOT: &str = "SetProjectRoot";
    pub const LOAD_COOKED_MAP: &str = "LoadCookedMap";
    pub const APPLY_SCENE_DELTA: &str = "ApplySceneDelta";
    pub const SET_SELECTED_UID: &str = "SetSelectedUid";
    pub const RELOAD_COOKED_ASSET: &str = "ReloadCookedAsset";

    // Phase 6: Surfaces & Rendering
    pub const SET_CAMERA: &str = "SetCamera";
    pub const RENDER_FRAME: &str = "RenderFrame";
    pub const CAPTURE_VIEWPORT: &str = "CaptureViewport";
    pub const RENDER_ASSET_PREVIEW: &str = "RenderAssetPreview";

    // Phase 6: UI Builder Live Preview
    pub const LOAD_COOKED_UI: &str = "LoadCookedUi";
    pub const UI_PREVIEW_POINTER: &str = "UiPreviewPointer";
    pub const UI_PREVIEW_KEY: &str = "UiPreviewKey";

    // Phase 6: Spatial, Introspection, GI & Audio
    pub const PICK_AT: &str = "PickAt";
    pub const RAYCAST: &str = "Raycast";
    pub const GET_NODE_BOUNDS: &str = "GetNodeBounds";
    pub const INSPECT_ASSET: &str = "InspectAsset";
    pub const BAKE_LIGHT_PROBES: &str = "BakeLightProbes";
    pub const PREVIEW_AUDIO_CLIP: &str = "PreviewAudioClip";
    pub const STOP_AUDIO_PREVIEW: &str = "StopAudioPreview";
    pub const SET_TELEMETRY: &str = "SetTelemetry";
}

/// IPC event names (Phase 0 + Phase 6).
pub mod events {
    pub const SURFACE_ALLOCATED: &str = "SurfaceAllocated";
    pub const FRAME_READY: &str = "FrameReady";
    pub const BOUNDS_UPDATED: &str = "BoundsUpdated";
    pub const BAKE_PROGRESS: &str = "BakeProgress";
}

// ============================================================================
// Phase 0 Request / Response / Event Structs
// ============================================================================

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HandshakeParams {
    pub protocol_version: u32,
    pub editor_pid: u32,
    pub transport: TransportKind,
    /// When `true`, instructs `mercury_runtime_host` to skip CPU `IOSurfaceLock`
    /// pixel checksum hashing on interactive GPU viewport frames (returning
    /// `checksum: 0` for maximum 120fps throughput).
    #[serde(default, skip_serializing_if = "is_false")]
    pub skip_frame_checksum: bool,
}

fn is_false(v: &bool) -> bool {
    !*v
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HandshakeResult {
    pub protocol_version: u32,
    pub engine_version: String,
    pub worker_pid: u32,
    pub transport: TransportKind,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetTelemetryParams {
    pub crash_reports: bool,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetTelemetryResult {
    #[serde(default)]
    pub ok: bool,
    #[serde(default)]
    pub crash_reports: bool,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct ResizeSurfaceParams {
    pub surface: SurfaceKind,
    pub width: u32,
    pub height: u32,
    pub scale_factor: f64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ResizeSurfaceResult {
    pub generation: u64,
    pub width: u32,
    pub height: u32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub stride: Option<u32>,
    pub pixel_format: PixelFormat,
    pub slot_count: u32,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SurfaceAllocatedEvent {
    pub surface: SurfaceKind,
    pub generation: u64,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub slot_count: u32,
    pub pixel_format: PixelFormat,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub shm_name: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mach_slot_count: Option<u32>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RenderTestFrameParams {
    pub surface: SurfaceKind,
    pub frame_seed: u64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RenderTestFrameResult {
    pub frame_id: u64,
    pub generation: u64,
    pub slot: u32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub width: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub height: Option<u32>,
    pub checksum: u64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FrameReadyEvent {
    pub surface: SurfaceKind,
    pub generation: u64,
    pub slot: u32,
    pub frame_id: u64,
    pub width: u32,
    pub height: u32,
    pub checksum: u64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PingParams {
    pub nonce: u64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PingResult {
    pub nonce: u64,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ShutdownParams {}

// ============================================================================
// Phase 6: Project & Scene Mirror Structs
// ============================================================================

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetProjectRootParams {
    pub project_root: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub cooked_profile: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetProjectRootResult {
    pub project_root: String,
    pub project_name: String,
    pub cooked_profile: String,
    pub has_mproj: bool,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct LoadCookedMapParams {
    #[serde(with = "msgpack_bytes")]
    pub flatbuf_bytes: Vec<u8>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub map_path: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct LoadCookedMapResult {
    pub node_count: u64,
    pub root_uid: u64,
    pub map_path: String,
}

/// Component definition sent inside `NodeAddedDelta` / `NodeUpdatedDelta`.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct ComponentDelta {
    #[serde(rename = "type")]
    pub component_type: String,
    #[serde(default)]
    pub properties: Value,
}

impl ComponentDelta {
    pub fn new(component_type: impl Into<String>, properties: Value) -> Self {
        Self {
            component_type: component_type.into(),
            properties,
        }
    }
}

/// Node insertion entry for `ApplySceneDelta`.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct NodeAddedDelta {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub uid: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub parent_uid: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub index: Option<i32>,
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub tag: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub layer: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active: Option<bool>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub components: Vec<ComponentDelta>,
}

/// Node metadata/reparent/component update entry for `ApplySceneDelta`.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct NodeUpdatedDelta {
    pub uid: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub name: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub parent_uid: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub index: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub tag: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub layer: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub components: Option<Vec<ComponentDelta>>,
}

/// Fast-path transform update entry for `ApplySceneDelta`.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct TransformDelta {
    pub uid: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub position: Option<[f32; 3]>,
    /// Euler rotation in degrees `[x, y, z]`.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rotation: Option<[f32; 3]>,
    /// Quaternion rotation `[x, y, z, w]`.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rotation_quat: Option<[f32; 4]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub scale: Option<[f32; 3]>,
}

/// Incremental scene mutation payload for `ApplySceneDelta`.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct SceneDelta {
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub nodes_added: Vec<NodeAddedDelta>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub nodes_updated: Vec<NodeUpdatedDelta>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub nodes_removed: Vec<u64>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub set_transforms: Vec<TransformDelta>,
}

impl SceneDelta {
    pub fn is_empty(&self) -> bool {
        self.nodes_added.is_empty()
            && self.nodes_updated.is_empty()
            && self.nodes_removed.is_empty()
            && self.set_transforms.is_empty()
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ApplySceneDeltaResult {
    pub applied_added: u64,
    pub applied_updated: u64,
    pub applied_removed: u64,
    pub applied_transforms: u64,
    pub node_count: u64,
    pub fast_path: bool,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetSelectedUidParams {
    pub uid: Option<u64>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetSelectedUidResult {
    pub selected_uid: u64,
    pub found: bool,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ReloadCookedAssetParams {
    pub res_path: String,
    #[serde(with = "msgpack_bytes")]
    pub data: Vec<u8>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ReloadCookedAssetResult {
    pub res_path: String,
    pub kind: String,
    pub reloaded_count: u64,
}

// ============================================================================
// Phase 6: Surfaces, Camera & Offscreen Capture Structs
// ============================================================================

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct SetCameraParams {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub surface: Option<SurfaceKind>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub view_2d: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub orthographic: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ortho_size: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub target: Option<[f32; 3]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub position: Option<[f32; 3]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub distance: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub yaw: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pitch: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub fov: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub near_clip: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub far_clip: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub view_matrix: Option<[f32; 16]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub proj_matrix: Option<[f32; 16]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub render_mode: Option<RenderMode>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lighting_enabled: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub grid_enabled: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub skybox_enabled: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub background: Option<[f32; 4]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub camera_entity_uid: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub render_immediately: Option<bool>,
}

impl SetCameraParams {
    /// Merge an incremental `SetCamera` update into this cached camera state,
    /// mirroring `HostMapScene::ApplyCameraParams` precedence rules for
    /// explicit position/matrices vs. orbit parameters.
    pub fn merge_from(&mut self, update: &Self) {
        if let Some(v) = update.surface {
            self.surface = Some(v);
        }
        if let Some(v) = update.view_2d {
            self.view_2d = Some(v);
        }
        if let Some(v) = update.orthographic {
            self.orthographic = Some(v);
        }
        if let Some(v) = update.ortho_size {
            self.ortho_size = Some(v);
        }
        if let Some(v) = update.target {
            self.target = Some(v);
            if update.position.is_none() {
                self.position = None;
            }
        }
        if let Some(v) = update.distance {
            self.distance = Some(v);
            if update.position.is_none() {
                self.position = None;
            }
        }
        if let Some(v) = update.yaw {
            self.yaw = Some(v);
        }
        if let Some(v) = update.pitch {
            self.pitch = Some(v);
        }
        if let Some(v) = update.position {
            self.position = Some(v);
        }
        if let Some(v) = update.fov {
            self.fov = Some(v);
        }
        if let Some(v) = update.near_clip {
            self.near_clip = Some(v);
        }
        if let Some(v) = update.far_clip {
            self.far_clip = Some(v);
        }
        if let Some(v) = update.view_matrix {
            self.view_matrix = Some(v);
        } else if update.target.is_some()
            || update.position.is_some()
            || update.yaw.is_some()
            || update.pitch.is_some()
            || update.distance.is_some()
            || update.view_2d.is_some()
        {
            self.view_matrix = None;
        }
        if let Some(v) = update.proj_matrix {
            self.proj_matrix = Some(v);
        } else if update.fov.is_some()
            || update.orthographic.is_some()
            || update.ortho_size.is_some()
            || update.near_clip.is_some()
            || update.far_clip.is_some()
        {
            self.proj_matrix = None;
        }
        if let Some(v) = update.render_mode {
            self.render_mode = Some(v);
        }
        if let Some(v) = update.lighting_enabled {
            self.lighting_enabled = Some(v);
        }
        if let Some(v) = update.grid_enabled {
            self.grid_enabled = Some(v);
        }
        if let Some(v) = update.skybox_enabled {
            self.skybox_enabled = Some(v);
        }
        if let Some(v) = update.background {
            self.background = Some(v);
        }
        if let Some(v) = update.camera_entity_uid {
            self.camera_entity_uid = Some(v);
        }
        if let Some(v) = update.render_immediately {
            self.render_immediately = Some(v);
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SetCameraResult {
    pub surface: SurfaceKind,
    pub rendered: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub frame_id: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub generation: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub slot: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub checksum: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub backend: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RenderFrameParams {
    pub surface: SurfaceKind,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RenderFrameResult {
    pub frame_id: u64,
    pub generation: u64,
    pub slot: u32,
    pub width: u32,
    pub height: u32,
    pub checksum: u64,
    pub backend: String,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct CaptureViewportParams {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub camera_override: Option<SetCameraParams>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub width: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub height: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub format: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct CaptureResult {
    #[serde(with = "msgpack_bytes")]
    pub png_bytes: Vec<u8>,
    pub width: u32,
    pub height: u32,
    pub format: String,
    pub backend: String,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RenderAssetPreviewParams {
    pub res_path: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub yaw: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pitch: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub zoom: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub width: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub height: Option<u32>,
}

// ============================================================================
// Phase 6: UI Builder Live Preview Structs
// ============================================================================

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct ElementLayoutRect {
    pub element_id: u64,
    pub name: String,
    #[serde(rename = "type")]
    pub element_type: String,
    pub x: f32,
    pub y: f32,
    pub width: f32,
    pub height: f32,
    pub depth: u32,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct LoadCookedUiParams {
    #[serde(with = "msgpack_bytes")]
    pub uxml_fb: Vec<u8>,
    #[serde(
        default,
        with = "msgpack_bytes_vec",
        skip_serializing_if = "Vec::is_empty"
    )]
    pub uss_fbs: Vec<Vec<u8>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub canvas_w: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub canvas_h: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub theme: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub background: Option<[f32; 4]>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct LoadCookedUiResult {
    #[serde(default)]
    pub layout_rects: Vec<ElementLayoutRect>,
    pub canvas_w: u32,
    pub canvas_h: u32,
    pub rendered: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub frame_id: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub generation: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub slot: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub checksum: Option<u64>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct UiPreviewPointerParams {
    pub kind: UiPointerKind,
    pub x: f32,
    pub y: f32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub button: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub wheel_x: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub wheel_y: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mods: Option<i32>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct UiPreviewPointerResult {
    pub rendered: bool,
    #[serde(default)]
    pub hovered_name: String,
    #[serde(default)]
    pub focused_name: String,
    #[serde(default)]
    pub layout_rects: Vec<ElementLayoutRect>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub frame_id: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub checksum: Option<u64>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiPreviewKeyParams {
    pub key: i32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mods: Option<i32>,
    pub pressed: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub character: Option<u32>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiPreviewKeyResult {
    pub rendered: bool,
    #[serde(default)]
    pub focused_name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub frame_id: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub checksum: Option<u64>,
}

// ============================================================================
// Phase 6: Spatial, Introspection, GI Baking & Audio Structs
// ============================================================================

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PickAtParams {
    pub x: f32,
    pub y: f32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub viewport_width: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub viewport_height: Option<f32>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PickResult {
    #[serde(default)]
    pub uid: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub distance: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub point: Option<[f32; 3]>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RaycastParams {
    pub origin: [f32; 3],
    pub dir: [f32; 3],
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub max_distance: Option<f32>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub exclude_uids: Vec<u64>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RaycastHit {
    pub uid: u64,
    pub point: [f32; 3],
    pub normal: [f32; 3],
    pub distance: f32,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RaycastResult {
    #[serde(default)]
    pub hit: Option<RaycastHit>,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct GetNodeBoundsParams {
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub uids: Vec<u64>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct NodeBoundsEntry {
    pub uid: u64,
    pub min: [f32; 3],
    pub max: [f32; 3],
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub local_min: Option<[f32; 3]>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub local_max: Option<[f32; 3]>,
    pub valid: bool,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct GetNodeBoundsResult {
    #[serde(default)]
    pub bounds: Vec<NodeBoundsEntry>,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct BoundsUpdatedEvent {
    #[serde(default)]
    pub bounds: Vec<NodeBoundsEntry>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct InspectAssetParams {
    pub res_path: String,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct InspectAssetResult {
    pub res_path: String,
    pub metadata: Value,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct BakeLightProbesParams {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub min_spacing: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub max_bricks: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rays_per_probe: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub bounces: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub fit_density: Option<f32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub fit_rays: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub save_path: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct BakeLightProbesResult {
    pub probes_count: u64,
    pub brick_count: u32,
    pub cells: [i32; 3],
    #[serde(with = "msgpack_bytes")]
    pub cooked_bytes: Vec<u8>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct BakeProgressEvent {
    pub stage: String,
    pub progress: f32,
    pub probes_count: u64,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PreviewAudioClipParams {
    pub res_path: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub volume: Option<f32>,
    #[serde(rename = "loop", default, skip_serializing_if = "Option::is_none")]
    pub loop_clip: Option<bool>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PreviewAudioClipResult {
    pub res_path: String,
    pub playing: bool,
    pub duration: f32,
    pub backend: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct StopAudioPreviewParams {}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct StopAudioPreviewResult {
    pub stopped: bool,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip_request_response_and_event_msgpack() {
        let req = Envelope::request(
            42,
            methods::HANDSHAKE,
            &HandshakeParams {
                protocol_version: PROTOCOL_VERSION,
                editor_pid: 12345,
                transport: TransportKind::IoSurface,
                skip_frame_checksum: false,
            },
        )
        .unwrap();
        let encoded = encode_envelope(&req).unwrap();
        // First byte of a MsgPack map must be fixmap (0x80..=0x8f) or map16 (0xde).
        assert!(
            (0x80..=0x8f).contains(&encoded[0]) || encoded[0] == 0xde,
            "expected MsgPack map tag, got 0x{:02x}",
            encoded[0]
        );
        let decoded = decode_envelope(&encoded).unwrap();
        assert_eq!(req, decoded);

        let resp = Envelope::response_ok(
            42,
            &HandshakeResult {
                protocol_version: 1,
                engine_version: "1.0.0".into(),
                worker_pid: 99999,
                transport: TransportKind::Shm,
            },
        )
        .unwrap();
        let resp_bytes = encode_envelope(&resp).unwrap();
        assert_eq!(resp, decode_envelope(&resp_bytes).unwrap());

        let err_resp = Envelope::response_err(43, "bad surface");
        let err_bytes = encode_envelope(&err_resp).unwrap();
        assert_eq!(err_resp, decode_envelope(&err_bytes).unwrap());

        let ev = Envelope::event(
            events::SURFACE_ALLOCATED,
            &SurfaceAllocatedEvent {
                surface: SurfaceKind::MainViewport,
                generation: 7,
                width: 1280,
                height: 720,
                stride: 5120,
                slot_count: 3,
                pixel_format: PixelFormat::Bgra8Shm,
                shm_name: None,
                mach_slot_count: None,
            },
        )
        .unwrap();
        let ev_bytes = encode_envelope(&ev).unwrap();
        assert_eq!(ev, decode_envelope(&ev_bytes).unwrap());
    }

    #[test]
    fn typed_request_encodes_true_msgpack_bin_and_meta_skips_binary() {
        let payload_bytes: Vec<u8> = (0..300u32).map(|i| (i & 0xff) as u8).collect();
        let req_bytes = encode_typed_request(
            7,
            methods::LOAD_COOKED_MAP,
            &LoadCookedMapParams {
                flatbuf_bytes: payload_bytes.clone(),
                map_path: Some("res://maps/main.mmap".into()),
            },
        )
        .unwrap();

        // Compact MessagePack bin16 (0xc5) keeps encoded size close to payload_bytes.len()
        // rather than ~2x for an array of uint8 integers.
        assert!(
            req_bytes.len() < payload_bytes.len() + 128,
            "expected compact msgpack bin encoding, got {} bytes for {} payload",
            req_bytes.len(),
            payload_bytes.len()
        );
        // bin16 marker (0xc5) followed by big-endian length 300 (0x01, 0x2c) must appear.
        assert!(
            req_bytes.windows(3).any(|w| w == [0xc5, 0x01, 0x2c]),
            "expected MsgPack bin16 tag [0xc5, 0x01, 0x2c] in encoded request"
        );

        let meta = decode_frame_meta(&req_bytes).unwrap();
        assert_eq!(
            meta,
            DecodedFrameMeta::Request {
                id: 7,
                method: methods::LOAD_COOKED_MAP.into(),
            }
        );

        // Verify a response carrying a MsgPack `bin` `png_bytes` field decodes
        // cleanly through `decode_frame_meta` + `decode_typed_response_result`.
        #[derive(Serialize)]
        struct FakeResp<'a> {
            kind: &'static str,
            id: u64,
            ok: bool,
            result: &'a CaptureResult,
        }
        let capture = CaptureResult {
            png_bytes: vec![0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3, 4],
            width: 320,
            height: 240,
            format: "png".into(),
            backend: "bgfx".into(),
        };
        let wire = rmp_serde::to_vec_named(&FakeResp {
            kind: "resp",
            id: 99,
            ok: true,
            result: &capture,
        })
        .unwrap();
        assert_eq!(
            decode_frame_meta(&wire).unwrap(),
            DecodedFrameMeta::Response {
                id: 99,
                ok: true,
                error: None,
            }
        );
        let decoded: CaptureResult = decode_typed_response_result(&wire).unwrap();
        assert_eq!(decoded, capture);
    }

    #[test]
    fn load_cooked_ui_params_roundtrips_multiple_binary_stylesheets() {
        let params = LoadCookedUiParams {
            uxml_fb: vec![1, 2, 3, 4, 5],
            uss_fbs: vec![vec![10, 20, 30], vec![40, 50]],
            canvas_w: Some(1280),
            canvas_h: Some(720),
            theme: Some("res://ui/dark.uss".into()),
            background: Some([0.1, 0.2, 0.3, 1.0]),
        };
        let encoded = rmp_serde::to_vec_named(&params).unwrap();
        let decoded: LoadCookedUiParams = rmp_serde::from_slice(&encoded).unwrap();
        assert_eq!(decoded, params);
    }

    #[test]
    fn preview_audio_params_uses_loop_wire_key() {
        let params = PreviewAudioClipParams {
            res_path: "res://audio/click.wav".into(),
            volume: Some(0.75),
            loop_clip: Some(true),
        };
        let val = serde_json::to_value(&params).unwrap();
        assert_eq!(val["loop"], Value::Bool(true));
        assert!(val.get("loop_clip").is_none());
    }

    #[test]
    fn set_camera_merge_clears_overridden_explicit_fields() {
        let mut cam = SetCameraParams {
            surface: Some(SurfaceKind::MainViewport),
            position: Some([0.0, 2.0, 5.0]),
            fov: Some(60.0),
            view_matrix: Some([1.0; 16]),
            ..Default::default()
        };
        cam.merge_from(&SetCameraParams {
            target: Some([0.0, 0.0, 0.0]),
            distance: Some(10.0),
            render_mode: Some(RenderMode::Wireframe),
            ..Default::default()
        });
        assert_eq!(cam.position, None);
        assert_eq!(cam.view_matrix, None);
        assert_eq!(cam.target, Some([0.0, 0.0, 0.0]));
        assert_eq!(cam.distance, Some(10.0));
        assert_eq!(cam.fov, Some(60.0));
        assert_eq!(cam.render_mode, Some(RenderMode::Wireframe));
    }

    #[test]
    fn fnv1a64_matches_standard_test_vectors() {
        assert_eq!(fnv1a64(b""), 0xcbf2_9ce4_8422_2325);
        assert_eq!(fnv1a64(b"a"), 0xaf63_dc4c_8601_ec8c);
        assert_eq!(fnv1a64(b"foobar"), 0x8594_4171_f739_67e8);
    }

    #[test]
    fn surface_kind_mach_ids_roundtrip() {
        for kind in [
            SurfaceKind::MainViewport,
            SurfaceKind::CameraPreview,
            SurfaceKind::UiBuilder,
        ] {
            assert_eq!(SurfaceKind::from_mach_id(kind.to_mach_id()), Some(kind));
        }
        assert_eq!(SurfaceKind::from_mach_id(99), None);
    }
}
