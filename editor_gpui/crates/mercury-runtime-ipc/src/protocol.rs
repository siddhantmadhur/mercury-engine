// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Versioned IPC protocol definitions, MessagePack map encoding/decoding, and
//! deterministic pixel checksum utilities.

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

/// Versioned IPC wire envelope.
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

/// Phase 0 method names.
pub mod methods {
    pub const HANDSHAKE: &str = "Handshake";
    pub const RESIZE_SURFACE: &str = "ResizeSurface";
    pub const RENDER_TEST_FRAME: &str = "RenderTestFrame";
    pub const PING: &str = "Ping";
    pub const SHUTDOWN: &str = "Shutdown";
}

/// Phase 0 event names.
pub mod events {
    pub const SURFACE_ALLOCATED: &str = "SurfaceAllocated";
    pub const FRAME_READY: &str = "FrameReady";
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HandshakeParams {
    pub protocol_version: u32,
    pub editor_pid: u32,
    pub transport: TransportKind,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HandshakeResult {
    pub protocol_version: u32,
    pub engine_version: String,
    pub worker_pid: u32,
    pub transport: TransportKind,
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
