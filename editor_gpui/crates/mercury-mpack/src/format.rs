// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use chacha20::ChaCha20;
use chacha20::cipher::{KeyIvInit, StreamCipher};

use crate::error::{PackError, Result};

/// File extension for `.mpk` v2 data archives.
pub const EXTENSION: &str = ".mpk";
/// Legacy v1 file extension (supported for reading).
pub const LEGACY_EXTENSION: &str = ".mpack";
/// File extension for `.mindex` index files.
pub const INDEX_EXTENSION: &str = ".mindex";

/// Current `.mpk` binary format version.
pub const VERSION: u32 = 2;
/// Legacy `.mpack` binary format version (read-only compatibility).
pub const VERSION_V1: u32 = 1;

/// Default maximum size per archive volume before rolling over to `_NNN.mpk` (256 MiB).
pub const DEFAULT_MAX_ARCHIVE_BYTES: u64 = 256 << 20;
/// Pass as `max_archive_bytes` to keep all entries in a single archive volume.
pub const UNLIMITED_ARCHIVE_BYTES: u64 = 0;

/// Standard pack base names used by Build Game and `mercury_player`.
pub const GAME_PACK_NAME: &str = "game";
pub const ENGINE_PACK_NAME: &str = "engine";
pub const ENGINE_UI_FOLDER: &str = "ui/";
pub const ENGINE_MATERIAL_FOLDER: &str = "materials/";

pub(crate) const ARCHIVE_MAGIC: [u8; 4] = *b"MPAK";
pub(crate) const INDEX_MAGIC: [u8; 4] = *b"MIDX";

pub(crate) const ARCHIVE_HEADER_SIZE: usize = 32;
pub(crate) const INDEX_HEADER_SIZE_V1: usize = 32;
pub(crate) const INDEX_HEADER_SIZE_V2: usize = 64;
pub(crate) const INDEX_ENTRY_SIZE_V1: usize = 48;
pub(crate) const INDEX_ENTRY_SIZE_V2: usize = 80;
pub(crate) const SOLID_BLOCK_SIZE_V1: usize = 32;
pub(crate) const SOLID_BLOCK_SIZE_V2: usize = 64;
pub(crate) const INDEX_TRAILER_SIZE_V2: usize = 32;

pub(crate) const MIN_BUCKETS: u32 = 16;
pub(crate) const BLOB_ALIGNMENT: u64 = 16;

/// Maximum single file / whole-index allocation guard (2 GiB).
pub(crate) const MAX_WHOLE_FILE_SIZE: u64 = 2 * 1024 * 1024 * 1024;
/// Maximum uncompressed size of a single entry eligible for solid-block batching (1 MiB).
pub(crate) const MAX_SOLID_ENTRY_BYTES: u64 = 1 << 20;
/// Target maximum uncompressed size of a solid block when writing (4 MiB).
pub(crate) const MAX_SOLID_BLOCK_BYTES: u64 = 4 << 20;
/// Hard cap on uncompressed solid block size accepted when reading (16 MiB).
pub(crate) const MAX_SOLID_BLOCK_CAP: u64 = 16 << 20;

/// Archive/index flag bit 0: payload blocks are encrypted with ChaCha20.
pub const FLAG_ENCRYPTED: u32 = 1 << 0;
/// Archive/index flag bit 1: entry paths are stripped from `.mindex` (hash-only lookup).
pub const FLAG_STRIP_PATHS: u32 = 1 << 1;
pub(crate) const KNOWN_FLAGS_MASK: u32 = FLAG_ENCRYPTED | FLAG_STRIP_PATHS;

const KEY_CHECK_DOMAIN: &[u8] = b"mercury-mpk-v2-key-check";

/// Compression method stored in an entry record.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, serde::Serialize, serde::Deserialize)]
#[repr(u8)]
pub enum Compression {
    Stored = 0,
    Zlib = 1,
    Zstd = 2,
    ZstdSolid = 3,
}

impl Compression {
    pub fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Self::Stored),
            1 => Some(Self::Zlib),
            2 => Some(Self::Zstd),
            3 => Some(Self::ZstdSolid),
            _ => None,
        }
    }
}

/// High-level compression strategy when writing a pack.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, serde::Serialize, serde::Deserialize)]
pub enum CompressionMode {
    /// Store all entries uncompressed (`Compression::Stored`).
    None,
    /// Compress eligible entries individually with Zstd (`Compression::Zstd`).
    Zstd,
    /// Group small/medium compressible entries into solid Zstd blocks (`Compression::ZstdSolid`),
    /// falling back to per-entry Zstd or Stored when more compact.
    #[default]
    ZstdSolid,
}

/// Zstd compression effort presets matching C++ `mpack::CompressionLevel`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, serde::Serialize, serde::Deserialize)]
#[repr(u8)]
pub enum CompressionLevel {
    None = 0,
    Fast = 1,
    #[default]
    Balanced = 2,
    Max = 3,
}

impl CompressionLevel {
    pub fn zstd_level(self) -> i32 {
        match self {
            Self::None => 0,
            Self::Fast => 1,
            Self::Balanced => 3,
            Self::Max => 19,
        }
    }
}

/// Metadata for a single entry inside an `.mpk` pack.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Entry {
    /// Relative `/`-separated path, or `None` when the pack was written with `strip_paths`.
    pub path: Option<String>,
    /// 64-bit FNV-1a hash of the normalized entry path.
    pub hash: u64,
    /// Archive volume index (`0` = `<base>.mpk`, `1` = `<base>_001.mpk`, ...).
    pub archive: u16,
    /// Byte offset inside `archive`, or `(solid_block_index << 32) | offset_in_block` for `ZstdSolid`.
    pub offset: u64,
    /// On-disk byte length (`0` for `ZstdSolid` entries, whose bytes live inside a solid block).
    pub stored_size: u64,
    /// Uncompressed payload length in bytes.
    pub size: u64,
    /// Compression mode used for this entry.
    pub compression: Compression,
    /// CRC32 of the uncompressed entry bytes.
    pub crc32: u32,
    /// BLAKE3 digest of the uncompressed entry bytes (all zeros for legacy v1 packs).
    pub blake3: [u8; 32],
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct SolidBlock {
    pub archive: u16,
    pub crc32: u32,
    pub offset: u64,
    pub stored_size: u64,
    pub size: u64,
    pub blake3: [u8; 32],
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct ArchiveHeader {
    pub version: u32,
    pub archive_index: u16,
    pub archive_count: u16,
    pub flags: u32,
    pub nonce_salt: [u8; 12],
}

/// Returns `<dir>/<base_name>.mpk` for index `0`, or `<dir>/<base_name>_NNN.mpk` for `index > 0`.
pub fn archive_path(dir: &Path, base_name: &str, index: u16) -> PathBuf {
    archive_path_with_ext(dir, base_name, index, EXTENSION)
}

pub(crate) fn archive_path_with_ext(
    dir: &Path,
    base_name: &str,
    index: u16,
    extension: &str,
) -> PathBuf {
    if index == 0 {
        dir.join(format!("{base_name}{extension}"))
    } else {
        dir.join(format!("{base_name}_{index:03}{extension}"))
    }
}

/// Returns `<dir>/<base_name>.mindex`.
pub fn index_path(dir: &Path, base_name: &str) -> PathBuf {
    dir.join(format!("{base_name}{INDEX_EXTENSION}"))
}

/// Normalizes an entry path by stripping an optional leading `res://` prefix
/// and validating it against pack path rules.
pub fn normalize_path(path: &str) -> Result<&str> {
    let trimmed = path.strip_prefix("res://").unwrap_or(path);
    if !is_valid_entry_path(trimmed) {
        return Err(PackError::InvalidPath(path.to_string()));
    }
    Ok(trimmed)
}

/// Returns `true` if `path` is a valid relative pack entry path
/// (matching C++ `Mercury::mpack::IsValidEntryPath`).
pub fn is_valid_entry_path(path: &str) -> bool {
    if path.is_empty() || path.starts_with('/') || path.ends_with('/') {
        return false;
    }
    if path.len() > u16::MAX as usize {
        return false;
    }
    if path.contains('\0') || path.contains('\\') || path.contains(':') {
        return false;
    }
    for part in path.split('/') {
        if part.is_empty() || part == "." || part == ".." {
            return false;
        }
    }
    true
}

/// 64-bit FNV-1a hash of an entry path (strips an optional leading `res://`
/// so `hash_path("res://a/b")` matches `hash_path("a/b")` and C++ `mpack::HashPath("a/b")`).
pub fn hash_path(path: &str) -> u64 {
    let normalized = path.strip_prefix("res://").unwrap_or(path);
    fnv1a_64(normalized.as_bytes())
}

#[inline]
pub(crate) fn fnv1a_64(bytes: &[u8]) -> u64 {
    let mut hash: u64 = 14_695_981_039_346_656_037;
    for &b in bytes {
        hash ^= u64::from(b);
        hash = hash.wrapping_mul(1_099_511_628_211);
    }
    hash
}

#[inline]
pub(crate) fn crc32(data: &[u8]) -> u32 {
    crc32fast::hash(data)
}

#[inline]
pub(crate) fn blake3_hash(data: &[u8]) -> [u8; 32] {
    *blake3::hash(data).as_bytes()
}

/// Computes the 16-byte `key_check` stored in the `.mindex` v2 header:
/// `BLAKE3(key[32] || nonce_salt[12] || b"mercury-mpk-v2-key-check")[0..16]`.
pub(crate) fn compute_key_check(key: &[u8; 32], nonce_salt: &[u8; 12]) -> [u8; 16] {
    let mut hasher = blake3::Hasher::new();
    hasher.update(key);
    hasher.update(nonce_salt);
    hasher.update(KEY_CHECK_DOMAIN);
    let digest = hasher.finalize();
    let mut out = [0u8; 16];
    out.copy_from_slice(&digest.as_bytes()[..16]);
    out
}

/// Derives the 12-byte IETF ChaCha20 nonce for an encrypted blob:
/// `BLAKE3(nonce_salt[12] || archive.to_le_bytes()[2] || offset.to_le_bytes()[8])[0..12]`.
pub(crate) fn derive_blob_nonce(nonce_salt: &[u8; 12], archive: u16, offset: u64) -> [u8; 12] {
    let mut hasher = blake3::Hasher::new();
    hasher.update(nonce_salt);
    hasher.update(&archive.to_le_bytes());
    hasher.update(&offset.to_le_bytes());
    let digest = hasher.finalize();
    let mut nonce = [0u8; 12];
    nonce.copy_from_slice(&digest.as_bytes()[..12]);
    nonce
}

/// Applies IETF ChaCha20 (RFC 8439, counter starting at 0) in place.
pub(crate) fn apply_chacha20(key: &[u8; 32], nonce: &[u8; 12], data: &mut [u8]) {
    if data.is_empty() {
        return;
    }
    let mut cipher = ChaCha20::new(key.into(), nonce.into());
    cipher.apply_keystream(data);
}

/// Generates a fresh 12-byte nonce salt when the caller did not supply an explicit one.
pub(crate) fn generate_nonce_salt(key: &[u8; 32], entry_count: usize) -> [u8; 12] {
    static COUNTER: AtomicU64 = AtomicU64::new(1);
    let seq = COUNTER.fetch_add(1, Ordering::Relaxed);
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let pid = std::process::id();
    let mut hasher = blake3::Hasher::new();
    hasher.update(b"mercury-mpk-v2-salt");
    hasher.update(key);
    hasher.update(&nanos.to_le_bytes());
    hasher.update(&pid.to_le_bytes());
    hasher.update(&seq.to_le_bytes());
    hasher.update(&(entry_count as u64).to_le_bytes());
    let digest = hasher.finalize();
    let mut salt = [0u8; 12];
    salt.copy_from_slice(&digest.as_bytes()[..12]);
    salt
}

/// Constant-time byte slice equality check for cryptographic tags/hashes.
pub(crate) fn ct_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff = 0u8;
    for (&x, &y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

pub(crate) fn encode_archive_header_v2(header: &ArchiveHeader) -> [u8; ARCHIVE_HEADER_SIZE] {
    let mut buf = [0u8; ARCHIVE_HEADER_SIZE];
    buf[0..4].copy_from_slice(&ARCHIVE_MAGIC);
    buf[4..8].copy_from_slice(&VERSION.to_le_bytes());
    buf[8..10].copy_from_slice(&header.archive_index.to_le_bytes());
    buf[10..12].copy_from_slice(&header.archive_count.to_le_bytes());
    buf[12..16].copy_from_slice(&header.flags.to_le_bytes());
    buf[16..28].copy_from_slice(&header.nonce_salt);
    let header_crc = crc32(&buf[0..28]);
    buf[28..32].copy_from_slice(&header_crc.to_le_bytes());
    buf
}

pub(crate) fn decode_archive_header(raw: &[u8; ARCHIVE_HEADER_SIZE]) -> Result<ArchiveHeader> {
    if raw[0..4] != ARCHIVE_MAGIC {
        return Err(PackError::InvalidFormat(
            "missing MPAK archive magic".to_string(),
        ));
    }
    let version = u32::from_le_bytes(raw[4..8].try_into().unwrap());
    let archive_index = u16::from_le_bytes(raw[8..10].try_into().unwrap());
    let archive_count = u16::from_le_bytes(raw[10..12].try_into().unwrap());

    match version {
        VERSION => {
            let expected_crc = u32::from_le_bytes(raw[28..32].try_into().unwrap());
            let actual_crc = crc32(&raw[0..28]);
            if actual_crc != expected_crc {
                return Err(PackError::IntegrityError(format!(
                    "MPAK header CRC32 mismatch (expected 0x{expected_crc:08x}, got 0x{actual_crc:08x})"
                )));
            }
            let flags = u32::from_le_bytes(raw[12..16].try_into().unwrap());
            if flags & !KNOWN_FLAGS_MASK != 0 {
                return Err(PackError::InvalidFormat(format!(
                    "unknown MPAK header flags: 0x{flags:08x}"
                )));
            }
            let mut nonce_salt = [0u8; 12];
            nonce_salt.copy_from_slice(&raw[16..28]);
            if (flags & FLAG_ENCRYPTED) == 0 && nonce_salt != [0u8; 12] {
                return Err(PackError::InvalidFormat(
                    "non-zero nonce_salt in unencrypted MPAK header".to_string(),
                ));
            }
            Ok(ArchiveHeader {
                version,
                archive_index,
                archive_count,
                flags,
                nonce_salt,
            })
        }
        VERSION_V1 => Ok(ArchiveHeader {
            version,
            archive_index,
            archive_count,
            flags: 0,
            nonce_salt: [0u8; 12],
        }),
        other => Err(PackError::UnsupportedVersion(other)),
    }
}

pub(crate) fn bucket_count(entries: usize) -> Option<u32> {
    let mut buckets: u64 = u64::from(MIN_BUCKETS);
    let target = (entries as u64).checked_mul(2)?;
    while buckets < target {
        if buckets > (1u64 << 31) {
            return None;
        }
        buckets *= 2;
    }
    u32::try_from(buckets).ok()
}

pub(crate) fn align_up(value: u64) -> u64 {
    value.div_ceil(BLOB_ALIGNMENT) * BLOB_ALIGNMENT
}

pub(crate) fn is_already_compressed_extension(path: &str) -> bool {
    let file_name = path.rsplit('/').next().unwrap_or(path);
    let Some((_, ext)) = file_name.rsplit_once('.') else {
        return false;
    };
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "png"
            | "jpg"
            | "jpeg"
            | "webp"
            | "gif"
            | "ktx2"
            | "mp3"
            | "ogg"
            | "opus"
            | "aac"
            | "m4a"
            | "mp4"
            | "webm"
            | "mov"
            | "zip"
            | "gz"
            | "tgz"
            | "bz2"
            | "xz"
            | "7z"
            | "zst"
            | "woff2"
            | "mpack"
            | "mpk"
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    fn to_hex(bytes: &[u8]) -> String {
        let mut s = String::with_capacity(bytes.len() * 2);
        for &b in bytes {
            use std::fmt::Write;
            let _ = write!(&mut s, "{b:02x}");
        }
        s
    }

    #[test]
    fn interop_crypto_primitives_vector() {
        let key: [u8; 32] = core::array::from_fn(|i| i as u8);
        let salt: [u8; 12] = core::array::from_fn(|i| 0xA0u8 + i as u8);
        let kc = compute_key_check(&key, &salt);
        let nonce = derive_blob_nonce(&salt, 0, 32);
        let mut ct = b"Hello Mercury v2!".to_vec();
        apply_chacha20(&key, &nonce, &mut ct);

        let hdr = encode_archive_header_v2(&ArchiveHeader {
            version: VERSION,
            archive_index: 0,
            archive_count: 1,
            flags: FLAG_ENCRYPTED | FLAG_STRIP_PATHS,
            nonce_salt: salt,
        });

        assert_eq!(to_hex(&kc), "28570ca563c042369ef65f4418c432cf");
        assert_eq!(to_hex(&nonce), "7d5899fc8abe466aaa7bda81");
        assert_eq!(to_hex(&ct), "619a1551b1d79bf0a05227238b9f2cdb16");
        assert_eq!(
            to_hex(&hdr),
            "4d50414b020000000000010003000000a0a1a2a3a4a5a6a7a8a9aaab440875c0"
        );
        assert_eq!(
            to_hex(&blake3_hash(b"Hello Mercury v2!")),
            "cf2a575e4f328cf6479b12841e89319ad58785b2053a53cb98b31b3aaadd2488"
        );
        assert_eq!(crc32(b"Hello Mercury v2!"), 0x56fc_540a);
        assert_eq!(hash_path("hello.txt"), 0x009a_d276_dc23_282d);

        // Verify decryption round-trips back to plaintext.
        let mut pt = ct.clone();
        apply_chacha20(&key, &nonce, &mut pt);
        assert_eq!(pt, b"Hello Mercury v2!");
    }
}
