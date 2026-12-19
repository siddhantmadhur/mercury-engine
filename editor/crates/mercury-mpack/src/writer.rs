// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::{BTreeMap, HashMap};
use std::fs::{self, File, OpenOptions};
use std::io::{Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

use crate::error::{PackError, Result};
use crate::format::{
    ARCHIVE_HEADER_SIZE, ArchiveHeader, Compression, CompressionLevel, CompressionMode,
    DEFAULT_MAX_ARCHIVE_BYTES, Entry, FLAG_ENCRYPTED, FLAG_STRIP_PATHS, MAX_SOLID_BLOCK_BYTES,
    MAX_SOLID_ENTRY_BYTES, SolidBlock, VERSION, align_up, apply_chacha20, archive_path,
    blake3_hash, bucket_count, compute_key_check, crc32, derive_blob_nonce,
    encode_archive_header_v2, generate_nonce_salt, hash_path, index_path,
    is_already_compressed_extension, normalize_path,
};

/// Progress snapshot reported during [`PackWriter::write`].
#[derive(Debug, Clone)]
pub struct WriteProgress {
    pub done_files: usize,
    pub total_files: usize,
    pub done_bytes: u64,
    pub total_bytes: u64,
    pub current_path: String,
}

pub type ProgressCallback = Arc<dyn Fn(&WriteProgress) + Send + Sync>;

/// Options controlling `.mpk` v2 archive creation.
#[derive(Clone)]
pub struct WriteOptions {
    /// Maximum byte size per `.mpk` volume before rolling over to `_NNN.mpk`.
    /// `0` (`UNLIMITED_ARCHIVE_BYTES`) disables splitting.
    pub max_archive_bytes: u64,
    /// Compression strategy (`None`, per-entry `Zstd`, or `ZstdSolid`).
    pub compression_mode: CompressionMode,
    /// Zstd effort level (`None`, `Fast`, `Balanced`, `Max`).
    pub compression_level: CompressionLevel,
    /// When `true`, emit a hash-only `.mindex` with zero cleartext path strings.
    pub strip_paths: bool,
    /// Optional 32-byte ChaCha20 encryption key.
    pub encrypt_key: Option<[u8; 32]>,
    /// Optional explicit 12-byte nonce salt (for reproducible encrypted builds/tests).
    /// Ignored when `encrypt_key` is `None`. When `None` and encrypted, a fresh salt is generated.
    pub nonce_salt: Option<[u8; 12]>,
    /// Skip compressing extensions known to already be compressed (`.png`, `.ktx2`, `.ogg`, etc.).
    pub skip_already_compressed_extensions: bool,
    /// Optional cancellation flag checked between entries.
    pub cancel: Option<Arc<AtomicBool>>,
    /// Optional progress callback invoked after each entry.
    pub progress: Option<ProgressCallback>,
}

impl std::fmt::Debug for WriteOptions {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("WriteOptions")
            .field("max_archive_bytes", &self.max_archive_bytes)
            .field("compression_mode", &self.compression_mode)
            .field("compression_level", &self.compression_level)
            .field("strip_paths", &self.strip_paths)
            .field("encrypt_key", &self.encrypt_key.as_ref().map(|_| "[REDACTED]"))
            .field("nonce_salt", &self.nonce_salt)
            .field(
                "skip_already_compressed_extensions",
                &self.skip_already_compressed_extensions,
            )
            .finish()
    }
}

impl Default for WriteOptions {
    fn default() -> Self {
        Self {
            max_archive_bytes: DEFAULT_MAX_ARCHIVE_BYTES,
            compression_mode: CompressionMode::ZstdSolid,
            compression_level: CompressionLevel::Balanced,
            strip_paths: false,
            encrypt_key: None,
            nonce_salt: None,
            skip_already_compressed_extensions: true,
            cancel: None,
            progress: None,
        }
    }
}

/// Summary returned after successfully writing an `.mpk` v2 pack.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WriteReport {
    pub archive_count: u16,
    pub entry_count: usize,
    pub solid_block_count: usize,
    pub total_uncompressed_bytes: u64,
    pub index_path: PathBuf,
    pub archive_paths: Vec<PathBuf>,
}

#[derive(Debug, Clone)]
enum Source {
    File(PathBuf),
    Bytes(Vec<u8>),
}

/// Builder and writer for `.mpk` v2 archives and their `.mindex` index files.
#[derive(Debug, Default, Clone)]
pub struct PackWriter {
    sources: BTreeMap<String, Source>,
}

impl PackWriter {
    pub fn new() -> Self {
        Self::default()
    }

    /// Adds a file on disk to be read and packed under `pack_path`.
    pub fn add_file(&mut self, pack_path: impl Into<String>, source_path: impl Into<PathBuf>) {
        let key = strip_res_prefix(pack_path.into());
        self.sources.insert(key, Source::File(source_path.into()));
    }

    /// Adds an in-memory byte buffer to be packed under `pack_path`.
    pub fn add_bytes(&mut self, pack_path: impl Into<String>, data: impl Into<Vec<u8>>) {
        let key = strip_res_prefix(pack_path.into());
        self.sources.insert(key, Source::Bytes(data.into()));
    }

    /// Recursively adds all regular files under `root_dir`, using forward-slash relative paths.
    pub fn add_directory(&mut self, root_dir: &Path) -> Result<usize> {
        let mut added = 0usize;
        for entry in walkdir::WalkDir::new(root_dir).follow_links(false) {
            let entry = entry.map_err(|e| {
                PackError::Io(std::io::Error::other(format!("walkdir error: {e}")))
            })?;
            if !entry.file_type().is_file() {
                continue;
            }
            let rel = entry.path().strip_prefix(root_dir).map_err(|e| {
                PackError::InvalidPath(format!("{}: {e}", entry.path().display()))
            })?;
            let rel_str = rel
                .components()
                .map(|c| c.as_os_str().to_string_lossy())
                .collect::<Vec<_>>()
                .join("/");
            self.add_file(rel_str, entry.path().to_path_buf());
            added += 1;
        }
        Ok(added)
    }

    /// Number of queued entries.
    pub fn entry_count(&self) -> usize {
        self.sources.len()
    }

    /// Writes `<dir>/<base_name>.mindex`, `<dir>/<base_name>.mpk`, and any `_NNN.mpk` volumes.
    pub fn write(
        &self,
        dir: &Path,
        base_name: &str,
        options: &WriteOptions,
    ) -> Result<WriteReport> {
        // Validate all paths and check for 64-bit hash collisions before touching disk.
        let mut seen_hashes: HashMap<u64, &str> = HashMap::with_capacity(self.sources.len());
        let mut total_bytes: u64 = 0;
        for (path, source) in &self.sources {
            let normalized = normalize_path(path)?;
            let h = hash_path(normalized);
            if let Some(&existing) = seen_hashes.get(&h) {
                return Err(PackError::DuplicatePathHash {
                    hash: h,
                    first: existing.to_string(),
                    second: normalized.to_string(),
                });
            }
            seen_hashes.insert(h, normalized);
            match source {
                Source::Bytes(b) => total_bytes = total_bytes.saturating_add(b.len() as u64),
                Source::File(p) => {
                    if let Ok(meta) = fs::metadata(p) {
                        total_bytes = total_bytes.saturating_add(meta.len());
                    }
                }
            }
        }

        let is_cancelled = || {
            options
                .cancel
                .as_ref()
                .is_some_and(|flag| flag.load(Ordering::Relaxed))
        };

        if is_cancelled() {
            return Err(PackError::Cancelled);
        }

        fs::create_dir_all(dir)?;

        let zstd_level = match options.compression_mode {
            CompressionMode::None => 0,
            CompressionMode::Zstd | CompressionMode::ZstdSolid => {
                options.compression_level.zstd_level()
            }
        };
        let allow_solid = options.compression_mode == CompressionMode::ZstdSolid && zstd_level > 0;

        let mut flags = 0u32;
        if options.encrypt_key.is_some() {
            flags |= FLAG_ENCRYPTED;
        }
        if options.strip_paths {
            flags |= FLAG_STRIP_PATHS;
        }

        let nonce_salt = match options.encrypt_key {
            Some(ref key) => options
                .nonce_salt
                .unwrap_or_else(|| generate_nonce_salt(key, self.sources.len())),
            None => [0u8; 12],
        };

        let mut state = VolumeWriter {
            dir: dir.to_path_buf(),
            base_name: base_name.to_string(),
            max_archive_bytes: options.max_archive_bytes,
            encrypt_key: options.encrypt_key,
            nonce_salt,
            current_archive: None,
            current_file: None,
            pos: 0,
            archive_has_data: false,
        };

        let cleanup_on_cancel = |vol: &mut VolumeWriter| {
            vol.current_file = None;
            if let Some(last) = vol.current_archive {
                for i in 0..=last {
                    let _ = fs::remove_file(archive_path(dir, base_name, i));
                }
            }
            let _ = fs::remove_file(index_path(dir, base_name));
            PackError::Cancelled
        };

        state.open_next()?;

        let mut entries: Vec<Entry> = Vec::with_capacity(self.sources.len());
        let mut solid_blocks: Vec<SolidBlock> = Vec::new();
        let mut pending: Vec<PendingItem> = Vec::new();
        let mut pending_raw_bytes: u64 = 0;
        let mut pending_indiv_bytes: u64 = 0;

        let total_files = self.sources.len();
        let mut done_bytes = 0u64;

        for (file_idx, (path, source)) in self.sources.iter().enumerate() {
            if is_cancelled() {
                return Err(cleanup_on_cancel(&mut state));
            }
            let data: Vec<u8> = match source {
                Source::Bytes(b) => b.clone(),
                Source::File(p) => fs::read(p)?,
            };
            let data_len = data.len() as u64;
            let entry_crc = crc32(&data);
            let entry_blake3 = blake3_hash(&data);
            let entry_hash = hash_path(path);

            let skip_compress = options.skip_already_compressed_extensions
                && is_already_compressed_extension(path);
            let compressed = if zstd_level > 0 && !data.is_empty() && !skip_compress {
                compress_zstd(&data, zstd_level)?
            } else {
                None
            };
            let use_compressed = compressed
                .as_ref()
                .is_some_and(|c| (c.len() as u128) * 100 <= (data.len() as u128) * 95);

            if use_compressed && allow_solid && (data.len() as u64) <= MAX_SOLID_ENTRY_BYTES {
                let comp = compressed.unwrap();
                let would_exceed_block = !pending.is_empty()
                    && pending_raw_bytes + (data.len() as u64) > MAX_SOLID_BLOCK_BYTES;
                let would_exceed_archive = options.max_archive_bytes != 0
                    && !pending.is_empty()
                    && pending_indiv_bytes + (comp.len() as u64) > options.max_archive_bytes;
                if would_exceed_block || would_exceed_archive {
                    if is_cancelled() {
                        return Err(cleanup_on_cancel(&mut state));
                    }
                    flush_pending(
                        &mut pending,
                        &mut pending_raw_bytes,
                        &mut pending_indiv_bytes,
                        zstd_level,
                        options.max_archive_bytes,
                        &mut state,
                        &mut solid_blocks,
                        &mut entries,
                    )?;
                }
                pending_raw_bytes += data.len() as u64;
                pending_indiv_bytes += comp.len() as u64;
                pending.push(PendingItem {
                    path: path.clone(),
                    hash: entry_hash,
                    data,
                    compressed: comp,
                    crc32: entry_crc,
                    blake3: entry_blake3,
                });
            } else {
                if !pending.is_empty() {
                    if is_cancelled() {
                        return Err(cleanup_on_cancel(&mut state));
                    }
                    flush_pending(
                        &mut pending,
                        &mut pending_raw_bytes,
                        &mut pending_indiv_bytes,
                        zstd_level,
                        options.max_archive_bytes,
                        &mut state,
                        &mut solid_blocks,
                        &mut entries,
                    )?;
                }
                let (compression, stored) = if use_compressed {
                    (Compression::Zstd, compressed.unwrap())
                } else {
                    (Compression::Stored, data.clone())
                };
                let (archive, offset) = state.write_blob(&stored)?;
                entries.push(Entry {
                    path: Some(path.clone()),
                    hash: entry_hash,
                    archive,
                    offset,
                    stored_size: stored.len() as u64,
                    size: data.len() as u64,
                    compression,
                    crc32: entry_crc,
                    blake3: entry_blake3,
                });
            }

            let done_files = file_idx + 1;
            done_bytes += data_len;
            if let Some(cb) = &options.progress {
                cb(&WriteProgress {
                    done_files,
                    total_files,
                    done_bytes,
                    total_bytes,
                    current_path: path.clone(),
                });
            }
        }

        if !pending.is_empty() {
            if is_cancelled() {
                return Err(cleanup_on_cancel(&mut state));
            }
            flush_pending(
                &mut pending,
                &mut pending_raw_bytes,
                &mut pending_indiv_bytes,
                zstd_level,
                options.max_archive_bytes,
                &mut state,
                &mut solid_blocks,
                &mut entries,
            )?;
        }

        if is_cancelled() {
            return Err(cleanup_on_cancel(&mut state));
        }

        // Flush and close the last data archive file before finalizing headers.
        if let Some(mut f) = state.current_file.take() {
            f.flush()?;
        }
        let archive_count = state
            .current_archive
            .map(|idx| idx.checked_add(1).ok_or(PackError::TooManyArchives))
            .transpose()?
            .unwrap_or(1);

        // Sort entries reproducibly: by hash when stripped, by path when kept.
        if options.strip_paths {
            entries.sort_by_key(|e| e.hash);
        } else {
            entries.sort_by(|a, b| a.path.cmp(&b.path));
        }

        let b_count = bucket_count(entries.len()).ok_or(PackError::TooManyEntries)?;
        let mut buckets = vec![0u32; b_count as usize];
        let mask = u64::from(b_count - 1);

        let mut records_buf = Vec::with_capacity(entries.len() * 80);
        let mut strings_buf = Vec::new();

        for (i, entry) in entries.iter().enumerate() {
            let mut slot = (entry.hash & mask) as usize;
            loop {
                if buckets[slot] == 0 {
                    buckets[slot] = u32::try_from(i + 1).map_err(|_| PackError::TooManyEntries)?;
                    break;
                }
                slot = (slot + 1) & (mask as usize);
            }

            let (path_offset, path_length) = if options.strip_paths {
                (0u32, 0u16)
            } else {
                let p = entry.path.as_deref().unwrap_or("");
                let off =
                    u32::try_from(strings_buf.len()).map_err(|_| PackError::TooManyEntries)?;
                let len = u16::try_from(p.len()).map_err(|_| PackError::InvalidPath(p.to_string()))?;
                strings_buf.extend_from_slice(p.as_bytes());
                (off, len)
            };

            records_buf.extend_from_slice(&entry.hash.to_le_bytes());
            records_buf.extend_from_slice(&path_offset.to_le_bytes());
            records_buf.extend_from_slice(&path_length.to_le_bytes());
            records_buf.extend_from_slice(&entry.archive.to_le_bytes());
            records_buf.extend_from_slice(&entry.offset.to_le_bytes());
            records_buf.extend_from_slice(&entry.stored_size.to_le_bytes());
            records_buf.extend_from_slice(&entry.size.to_le_bytes());
            records_buf.push(entry.compression as u8);
            records_buf.extend_from_slice(&[0u8; 3]);
            records_buf.extend_from_slice(&entry.crc32.to_le_bytes());
            records_buf.extend_from_slice(&entry.blake3);
        }

        if strings_buf.len() > u32::MAX as usize {
            return Err(PackError::TooManyEntries);
        }

        let mut solid_buf = Vec::with_capacity(solid_blocks.len() * 64);
        for block in &solid_blocks {
            solid_buf.extend_from_slice(&block.archive.to_le_bytes());
            solid_buf.extend_from_slice(&0u16.to_le_bytes()); // flags = 0
            solid_buf.extend_from_slice(&block.crc32.to_le_bytes());
            solid_buf.extend_from_slice(&block.offset.to_le_bytes());
            solid_buf.extend_from_slice(&block.stored_size.to_le_bytes());
            solid_buf.extend_from_slice(&block.size.to_le_bytes());
            solid_buf.extend_from_slice(&block.blake3);
        }

        let key_check = match options.encrypt_key {
            Some(ref key) => compute_key_check(key, &nonce_salt),
            None => [0u8; 16],
        };

        let entry_count_u32 =
            u32::try_from(entries.len()).map_err(|_| PackError::TooManyEntries)?;
        let solid_count_u32 =
            u32::try_from(solid_blocks.len()).map_err(|_| PackError::TooManyEntries)?;

        // Assemble MIDX v2: 64B header + buckets + entries + strings + solid_blocks + 32B BLAKE3 trailer.
        let mut index_bytes = Vec::with_capacity(
            64 + (b_count as usize) * 4
                + records_buf.len()
                + strings_buf.len()
                + solid_buf.len()
                + 32,
        );
        index_bytes.extend_from_slice(b"MIDX");
        index_bytes.extend_from_slice(&VERSION.to_le_bytes());
        index_bytes.extend_from_slice(&u32::from(archive_count).to_le_bytes());
        index_bytes.extend_from_slice(&entry_count_u32.to_le_bytes());
        index_bytes.extend_from_slice(&b_count.to_le_bytes());
        index_bytes.extend_from_slice(&solid_count_u32.to_le_bytes());
        index_bytes.extend_from_slice(&(strings_buf.len() as u64).to_le_bytes());
        index_bytes.extend_from_slice(&flags.to_le_bytes());
        index_bytes.extend_from_slice(&nonce_salt);
        index_bytes.extend_from_slice(&key_check);
        debug_assert_eq!(index_bytes.len(), 64);

        for &b in &buckets {
            index_bytes.extend_from_slice(&b.to_le_bytes());
        }
        index_bytes.extend_from_slice(&records_buf);
        index_bytes.extend_from_slice(&strings_buf);
        index_bytes.extend_from_slice(&solid_buf);

        let index_blake3 = blake3_hash(&index_bytes);
        index_bytes.extend_from_slice(&index_blake3);

        let idx_path = index_path(dir, base_name);
        remove_if_symlink(&idx_path)?;
        fs::write(&idx_path, &index_bytes)?;

        let mut archive_paths = Vec::with_capacity(archive_count as usize);
        for i in 0..archive_count {
            let p = archive_path(dir, base_name, i);
            let header = ArchiveHeader {
                version: VERSION,
                archive_index: i,
                archive_count,
                flags,
                nonce_salt,
            };
            let encoded = encode_archive_header_v2(&header);
            let mut file = OpenOptions::new().read(true).write(true).open(&p)?;
            file.seek(SeekFrom::Start(0))?;
            file.write_all(&encoded)?;
            file.flush()?;
            archive_paths.push(p);
        }

        Ok(WriteReport {
            archive_count,
            entry_count: entries.len(),
            solid_block_count: solid_blocks.len(),
            total_uncompressed_bytes: done_bytes,
            index_path: idx_path,
            archive_paths,
        })
    }
}

struct PendingItem {
    path: String,
    hash: u64,
    data: Vec<u8>,
    compressed: Vec<u8>,
    crc32: u32,
    blake3: [u8; 32],
}

struct VolumeWriter {
    dir: PathBuf,
    base_name: String,
    max_archive_bytes: u64,
    encrypt_key: Option<[u8; 32]>,
    nonce_salt: [u8; 12],
    current_archive: Option<u16>,
    current_file: Option<File>,
    pos: u64,
    archive_has_data: bool,
}

impl VolumeWriter {
    fn open_next(&mut self) -> Result<()> {
        if let Some(mut f) = self.current_file.take() {
            f.flush()?;
        }
        let next_idx = match self.current_archive {
            None => 0u16,
            Some(prev) => prev.checked_add(1).ok_or(PackError::TooManyArchives)?,
        };
        let path = archive_path(&self.dir, &self.base_name, next_idx);
        remove_if_symlink(&path)?;
        let mut file = OpenOptions::new()
            .create(true)
            .truncate(true)
            .write(true)
            .open(&path)?;
        file.write_all(&[0u8; ARCHIVE_HEADER_SIZE])?;
        self.current_archive = Some(next_idx);
        self.current_file = Some(file);
        self.pos = ARCHIVE_HEADER_SIZE as u64;
        self.archive_has_data = false;
        Ok(())
    }

    fn write_blob(&mut self, bytes: &[u8]) -> Result<(u16, u64)> {
        let mut offset = align_up(self.pos);
        if self.max_archive_bytes != 0
            && self.archive_has_data
            && offset.saturating_add(bytes.len() as u64) > self.max_archive_bytes
        {
            self.open_next()?;
            offset = align_up(self.pos);
        }
        let archive_idx = self.current_archive.expect("archive opened");
        let file = self.current_file.as_mut().expect("archive file opened");
        let pad_len = (offset - self.pos) as usize;
        if pad_len > 0 {
            let zeros = [0u8; 16];
            file.write_all(&zeros[..pad_len])?;
        }
        if !bytes.is_empty() {
            if let Some(ref key) = self.encrypt_key {
                let mut encrypted = bytes.to_vec();
                let nonce = derive_blob_nonce(&self.nonce_salt, archive_idx, offset);
                apply_chacha20(key, &nonce, &mut encrypted);
                file.write_all(&encrypted)?;
            } else {
                file.write_all(bytes)?;
            }
        }
        self.pos = offset + bytes.len() as u64;
        self.archive_has_data = true;
        Ok((archive_idx, offset))
    }
}

#[allow(clippy::too_many_arguments)]
fn flush_pending(
    pending: &mut Vec<PendingItem>,
    pending_raw_bytes: &mut u64,
    pending_indiv_bytes: &mut u64,
    zstd_level: i32,
    max_archive_bytes: u64,
    state: &mut VolumeWriter,
    solid_blocks: &mut Vec<SolidBlock>,
    entries: &mut Vec<Entry>,
) -> Result<()> {
    if pending.is_empty() {
        return Ok(());
    }

    let mut wrote_solid = false;
    if pending.len() >= 2 && *pending_raw_bytes <= MAX_SOLID_BLOCK_BYTES {
        let mut solid_raw = Vec::with_capacity(*pending_raw_bytes as usize);
        for item in pending.iter() {
            solid_raw.extend_from_slice(&item.data);
        }
        if let Some(solid_compressed) = compress_zstd(&solid_raw, zstd_level)? {
            let fits_archive = max_archive_bytes == 0
                || (solid_compressed.len() as u64) <= max_archive_bytes;
            if (solid_compressed.len() as u64) < *pending_indiv_bytes && fits_archive {
                let block_crc = crc32(&solid_raw);
                let block_blake3 = blake3_hash(&solid_raw);
                let (archive, offset) = state.write_blob(&solid_compressed)?;
                let block_index = u32::try_from(solid_blocks.len())
                    .map_err(|_| PackError::TooManyEntries)?;
                solid_blocks.push(SolidBlock {
                    archive,
                    crc32: block_crc,
                    offset,
                    stored_size: solid_compressed.len() as u64,
                    size: solid_raw.len() as u64,
                    blake3: block_blake3,
                });

                let mut offset_in_block = 0u64;
                for item in pending.drain(..) {
                    let size = item.data.len() as u64;
                    entries.push(Entry {
                        path: Some(item.path),
                        hash: item.hash,
                        archive,
                        offset: (u64::from(block_index) << 32) | offset_in_block,
                        stored_size: 0,
                        size,
                        compression: Compression::ZstdSolid,
                        crc32: item.crc32,
                        blake3: item.blake3,
                    });
                    offset_in_block += size;
                }
                wrote_solid = true;
            }
        }
    }

    if !wrote_solid {
        for item in pending.drain(..) {
            let (archive, offset) = state.write_blob(&item.compressed)?;
            entries.push(Entry {
                path: Some(item.path),
                hash: item.hash,
                archive,
                offset,
                stored_size: item.compressed.len() as u64,
                size: item.data.len() as u64,
                compression: Compression::Zstd,
                crc32: item.crc32,
                blake3: item.blake3,
            });
        }
    }

    *pending_raw_bytes = 0;
    *pending_indiv_bytes = 0;
    Ok(())
}

fn compress_zstd(data: &[u8], level: i32) -> Result<Option<Vec<u8>>> {
    if data.is_empty() || level <= 0 || data.len() > u32::MAX as usize {
        return Ok(None);
    }
    let compressed = zstd::bulk::compress(data, level)?;
    Ok(Some(compressed))
}

fn strip_res_prefix(path: String) -> String {
    if let Some(stripped) = path.strip_prefix("res://") {
        stripped.to_string()
    } else {
        path
    }
}

fn remove_if_symlink(path: &Path) -> Result<()> {
    match fs::symlink_metadata(path) {
        Ok(meta) if meta.file_type().is_symlink() => {
            fs::remove_file(path)?;
        }
        Ok(_) => {}
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
        Err(e) => return Err(PackError::Io(e)),
    }
    Ok(())
}
