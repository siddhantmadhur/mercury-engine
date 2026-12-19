// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Mercury `.mpk` v2 / `.mindex` archive writer and reader.
//!
//! Interoperates byte-for-byte with C++ `Mercury::mpack::Reader`:
//! - Split-volume `.mpk` archives (`<base>.mpk`, `<base>_001.mpk`, ...) + `<base>.mindex`
//! - `None` (Stored), per-entry `Zstd`, and `ZstdSolid` solid-block compression
//! - CRC32 + BLAKE3 integrity verification over archive headers, index, solid blocks, and entries
//! - Optional `--strip-paths` hash-only `.mindex` (64-bit FNV-1a lookup, zero cleartext paths)
//! - Optional `--encrypt-key` IETF ChaCha20 per-blob encryption with deterministic BLAKE3 nonces

mod error;
mod format;
mod reader;
mod writer;

use std::path::Path;

pub use crate::error::{PackError, Result};
pub use crate::format::{
    Compression, CompressionLevel, CompressionMode, DEFAULT_MAX_ARCHIVE_BYTES,
    ENGINE_MATERIAL_FOLDER, ENGINE_PACK_NAME, ENGINE_UI_FOLDER, EXTENSION, Entry, FLAG_ENCRYPTED,
    FLAG_STRIP_PATHS, GAME_PACK_NAME, INDEX_EXTENSION, LEGACY_EXTENSION, UNLIMITED_ARCHIVE_BYTES,
    VERSION, VERSION_V1, archive_path, hash_path, index_path, is_valid_entry_path, normalize_path,
};
pub use crate::reader::PackReader;
pub use crate::writer::{PackWriter, ProgressCallback, WriteOptions, WriteProgress, WriteReport};

/// Convenience helper to write a configured [`PackWriter`] to `<dir>/<base_name>.mpk`.
pub fn write_pack(
    writer: &PackWriter,
    dir: &Path,
    base_name: &str,
    options: &WriteOptions,
) -> Result<WriteReport> {
    writer.write(dir, base_name, options)
}

/// Convenience helper to open `<archive0>` (e.g. `game.mpk`) with an optional 32-byte ChaCha20 key.
pub fn open_pack(archive0: &Path, encrypt_key: Option<[u8; 32]>) -> Result<PackReader> {
    PackReader::open_with_key(archive0, encrypt_key)
}
