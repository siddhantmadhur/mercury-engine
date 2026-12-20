// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::BTreeMap;
use std::fs;
use std::io::Write as _;
use std::path::{Path, PathBuf};
use std::str::FromStr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use crate::error::{CookError, Result};

/// Current cooker pipeline version. Bumping this invalidates all cached cooked outputs.
/// v2: external texture refs (`--external-textures`) for 3D models + RGBA16F `.hdr` KTX2 skyboxes.
pub const COOKER_VERSION: u32 = 2;

/// Manifest schema version.
pub const MANIFEST_SCHEMA_VERSION: u32 = 1;

/// Target platform profile for cooked assets.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize, Default)]
#[serde(rename_all = "lowercase")]
pub enum TargetProfile {
    #[default]
    Desktop,
    Web,
}

impl TargetProfile {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Desktop => "desktop",
            Self::Web => "web",
        }
    }
}

impl std::fmt::Display for TargetProfile {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.as_str())
    }
}

impl FromStr for TargetProfile {
    type Err = CookError;

    fn from_str(s: &str) -> Result<Self> {
        match s.trim().to_ascii_lowercase().as_str() {
            "desktop" => Ok(Self::Desktop),
            "web" => Ok(Self::Web),
            _ => Err(CookError::InvalidProfile(s.to_owned())),
        }
    }
}

/// Asset classification across all 3 cooking tiers (plus passthrough media like fonts).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AssetKind {
    // Tier 1: mtext -> FlatBuffers
    Project,
    Map,
    Prefab,
    Asset,
    Animator,
    InputActions,
    // Tier 2: UI -> FlatBuffers
    Uxml,
    Uss,
    // Tier 3: Binary media / GPU assets
    Texture,
    Audio,
    Model,
    // Passthrough assets (fonts, vector graphics)
    Font,
    Svg,
}

impl AssetKind {
    /// Classifies a file path by its lowercase extension.
    pub fn from_path(path: &Path) -> Option<Self> {
        let ext = path.extension()?.to_str()?.to_ascii_lowercase();
        match ext.as_str() {
            "mproj" => Some(Self::Project),
            "mmap" => Some(Self::Map),
            "mprefab" => Some(Self::Prefab),
            "masset" => Some(Self::Asset),
            "manim" => Some(Self::Animator),
            "minput" => Some(Self::InputActions),
            "uxml" => Some(Self::Uxml),
            "uss" => Some(Self::Uss),
            "png" | "jpg" | "jpeg" | "tga" | "bmp" | "webp" | "hdr" => Some(Self::Texture),
            "wav" | "ogg" | "mp3" | "flac" => Some(Self::Audio),
            "glb" | "gltf" | "fbx" | "obj" | "dae" => Some(Self::Model),
            "ttf" | "otf" => Some(Self::Font),
            "svg" => Some(Self::Svg),
            _ => None,
        }
    }

    /// Relative output path inside `<project>/.mercury/cooked/<profile>/`.
    ///
    /// Matches C++ `TryReadCookedBytes` / `Texture2D::LoadCookedKtx2` / `miniaudio`:
    /// - FlatBuffers assets (Tier 1, Tier 2, Models): `<rel>.mbin`
    /// - Textures: `<rel>.ktx2`
    /// - Audio / Font / SVG: `<rel>` (validated pass-through)
    pub fn cooked_rel_path(self, source_rel_path: &str) -> String {
        match self {
            Self::Project
            | Self::Map
            | Self::Prefab
            | Self::Asset
            | Self::Animator
            | Self::InputActions
            | Self::Uxml
            | Self::Uss
            | Self::Model => format!("{source_rel_path}.mbin"),
            Self::Texture => format!("{source_rel_path}.ktx2"),
            Self::Audio | Self::Font | Self::Svg => source_rel_path.to_owned(),
        }
    }

    pub const fn tier(self) -> u8 {
        match self {
            Self::Project
            | Self::Map
            | Self::Prefab
            | Self::Asset
            | Self::Animator
            | Self::InputActions => 1,
            Self::Uxml | Self::Uss => 2,
            Self::Texture | Self::Audio | Self::Model | Self::Font | Self::Svg => 3,
        }
    }
}

/// Extracted metadata for cooked audio streams.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AudioMetadata {
    pub format: String,
    pub channels: u16,
    pub sample_rate: u32,
    pub frame_count: u64,
    pub duration_secs: f64,
}

/// Extracted metadata for cooked KTX2 textures.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TextureMetadata {
    pub width: u32,
    pub height: u32,
    pub mip_levels: u32,
    pub vk_format: u32,
    pub supercompression: u32,
}

/// One cooked asset record in `manifest.json`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct ManifestEntry {
    /// Canonical `res://...` source path.
    pub source_path: String,
    /// Forward-slash relative path from project root (without `res://`).
    pub relative_path: String,
    /// 64-bit FNV-1a hash of `relative_path` (matches `.mpk` v2 lookup).
    pub path_hash: u64,
    /// 64-bit FNV-1a hash of `source_path` (`res://...`, matches FlatBuffers `ResourceRef`).
    pub res_path_hash: u64,
    /// Cooked output path relative to `.mercury/cooked/<profile>/`.
    pub cooked_path: String,
    /// Asset kind.
    pub kind: AssetKind,
    /// Unkeyed BLAKE3 hex digest of the source file bytes.
    pub source_blake3: String,
    /// BLAKE3 hex digest of sibling `<file>.mimport` (empty if none).
    pub import_settings_hash: String,
    /// Cooker version that produced this output.
    pub cooker_version: u32,
    /// Profile that produced this output.
    pub target_profile: TargetProfile,
    /// Transitive `res://...` dependencies (e.g. `.mprefab`s used by a `.mmap`, `.mtl`s used by `.obj`).
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub dependencies: Vec<String>,
    /// BLAKE3 hex digest of each dependency at the time this asset was cooked.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub dependency_hashes: BTreeMap<String, String>,
    /// Size in bytes of the cooked output file.
    pub cooked_size: u64,
    /// Optional audio metadata for Tier 3 audio assets.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub audio_meta: Option<AudioMetadata>,
    /// Optional texture metadata for Tier 3 KTX2 texture assets.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub texture_meta: Option<TextureMetadata>,
}

/// Content-hashed incremental cook manifest persisted at `<project>/.mercury/cooked/<profile>/manifest.json`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct CookManifest {
    pub version: u32,
    pub cooker_version: u32,
    pub target_profile: TargetProfile,
    /// Keyed by canonical `res://...` path.
    pub entries: BTreeMap<String, ManifestEntry>,
    /// Maps lowercase 16-hex-digit `fnv1a_64` path hashes (both `relative_path` and `res://...`) -> `cooked_path`.
    #[serde(default)]
    pub path_hashes: BTreeMap<String, String>,
}

impl CookManifest {
    pub fn new(profile: TargetProfile) -> Self {
        Self {
            version: MANIFEST_SCHEMA_VERSION,
            cooker_version: COOKER_VERSION,
            target_profile: profile,
            entries: BTreeMap::new(),
            path_hashes: BTreeMap::new(),
        }
    }

    /// Rebuilds the `path_hashes` lookup index from `entries`.
    pub fn rebuild_hash_index(&mut self) {
        self.path_hashes.clear();
        for entry in self.entries.values() {
            self.path_hashes
                .insert(format!("{:016x}", entry.path_hash), entry.cooked_path.clone());
            self.path_hashes.insert(
                format!("{:016x}", entry.res_path_hash),
                entry.cooked_path.clone(),
            );
        }
    }

    /// Loads `manifest.json` if it exists and is valid; returns an empty manifest on missing or corrupt files.
    pub fn load_or_default(manifest_path: &Path, profile: TargetProfile) -> Self {
        let Ok(text) = fs::read_to_string(manifest_path) else {
            return Self::new(profile);
        };
        match serde_json::from_str::<Self>(&text) {
            Ok(m)
                if m.version == MANIFEST_SCHEMA_VERSION
                    && m.cooker_version == COOKER_VERSION
                    && m.target_profile == profile =>
            {
                m
            }
            _ => Self::new(profile),
        }
    }

    /// Loads `manifest.json` strictly (failing if missing or invalid).
    pub fn load(manifest_path: &Path) -> Result<Self> {
        let text = fs::read_to_string(manifest_path).map_err(|source| CookError::Io {
            path: manifest_path.to_path_buf(),
            source,
        })?;
        serde_json::from_str(&text).map_err(|e| CookError::Manifest {
            path: manifest_path.to_path_buf(),
            message: e.to_string(),
        })
    }

    /// Atomically writes `manifest.json` to disk.
    pub fn save(&mut self, manifest_path: &Path) -> Result<()> {
        self.rebuild_hash_index();
        let json = serde_json::to_string_pretty(self).map_err(|e| CookError::Manifest {
            path: manifest_path.to_path_buf(),
            message: e.to_string(),
        })?;
        write_bytes_atomic(manifest_path, json.as_bytes())
    }
}

/// Computes the standard unkeyed BLAKE3 hex digest of `bytes`.
pub fn blake3_hex(bytes: &[u8]) -> String {
    blake3::hash(bytes).to_hex().to_string()
}

/// Computes the standard unkeyed BLAKE3 hex digest of a file on disk.
pub fn hash_file_blake3(path: &Path) -> Result<String> {
    let bytes = fs::read(path).map_err(|source| CookError::Io {
        path: path.to_path_buf(),
        source,
    })?;
    Ok(blake3_hex(&bytes))
}

/// Returns the sibling `.mimport` path for `source_path` (e.g. `foo.png` -> `foo.png.mimport`).
pub fn mimport_path_for(source_path: &Path) -> PathBuf {
    let mut os = source_path.as_os_str().to_os_string();
    os.push(".mimport");
    PathBuf::from(os)
}

/// Computes the BLAKE3 hash of `<source_path>.mimport` if it exists, otherwise empty string.
pub fn hash_import_settings(source_path: &Path) -> Result<String> {
    let mimport = mimport_path_for(source_path);
    if !mimport.is_file() {
        return Ok(String::new());
    }
    hash_file_blake3(&mimport)
}

/// Atomically writes `bytes` to `path` via a sibling temporary file + rename.
pub fn write_bytes_atomic(path: &Path, bytes: &[u8]) -> Result<()> {
    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    if !parent.as_os_str().is_empty() {
        fs::create_dir_all(parent).map_err(|source| CookError::Io {
            path: parent.to_path_buf(),
            source,
        })?;
    }
    static ATOMIC_TMP_SEQ: AtomicU64 = AtomicU64::new(0);
    let seq = ATOMIC_TMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let file_name = path
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("cooked");
    let tmp_path = parent.join(format!(
        ".{file_name}.{}.{stamp}.{seq}.tmp",
        std::process::id()
    ));

    let write_res = (|| -> std::io::Result<()> {
        let mut f = fs::File::create(&tmp_path)?;
        f.write_all(bytes)?;
        f.flush()?;
        Ok(())
    })();

    if let Err(source) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(CookError::Io {
            path: tmp_path,
            source,
        });
    }

    fs::rename(&tmp_path, path).map_err(|source| {
        let _ = fs::remove_file(&tmp_path);
        CookError::Io {
            path: path.to_path_buf(),
            source,
        }
    })
}

/// Normalizes a relative path to forward slashes and strips leading `./` or `/`.
pub fn normalize_rel_path(path: &str) -> String {
    let replaced = path.replace('\\', "/");
    let trimmed = replaced.trim_start_matches("./").trim_start_matches('/');
    trimmed.to_owned()
}

/// Converts a project-relative forward-slash path to a canonical `res://...` URI.
pub fn to_res_path(rel_path: &str) -> String {
    if rel_path.starts_with("res://") {
        rel_path.to_owned()
    } else {
        format!("res://{}", normalize_rel_path(rel_path))
    }
}

/// Strips `res://` from a path if present and normalizes slashes.
pub fn strip_res_prefix(path: &str) -> String {
    let stripped = path.strip_prefix("res://").unwrap_or(path);
    normalize_rel_path(stripped)
}
