// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::fs::{self, File};
use std::io::{Cursor, Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use flate2::read::ZlibDecoder;

use crate::error::{PackError, Result};
use crate::format::{
    ARCHIVE_HEADER_SIZE, ArchiveHeader, Compression, EXTENSION, Entry, FLAG_ENCRYPTED,
    FLAG_STRIP_PATHS, INDEX_ENTRY_SIZE_V1, INDEX_ENTRY_SIZE_V2, INDEX_HEADER_SIZE_V1,
    INDEX_HEADER_SIZE_V2, INDEX_MAGIC, INDEX_TRAILER_SIZE_V2, KNOWN_FLAGS_MASK,
    MAX_SOLID_BLOCK_CAP, MAX_WHOLE_FILE_SIZE, SOLID_BLOCK_SIZE_V1, SOLID_BLOCK_SIZE_V2,
    SolidBlock, VERSION, VERSION_V1, apply_chacha20, archive_path_with_ext, blake3_hash,
    compute_key_check, crc32, ct_eq, decode_archive_header, derive_blob_nonce, hash_path,
    index_path, is_valid_entry_path,
};

struct CachedSolidBlock {
    block_index: u32,
    data: Vec<u8>,
}

/// Thread-safe reader for `.mpk` v2 (and legacy `.mpack` v1) archive packs.
pub struct PackReader {
    dir: PathBuf,
    base_name: String,
    archive_ext: String,
    version: u32,
    flags: u32,
    archive_count: u32,
    nonce_salt: [u8; 12],
    encrypt_key: Option<[u8; 32]>,
    entries: Vec<Entry>,
    buckets: Vec<u32>,
    solid_blocks: Vec<SolidBlock>,
    archives: Mutex<Vec<Option<File>>>,
    solid_cache: Mutex<Option<CachedSolidBlock>>,
}

impl PackReader {
    /// Opens an unencrypted archive pack from volume 0 (e.g., `game.mpk`).
    pub fn open(archive0: &Path) -> Result<Self> {
        Self::open_with_key(archive0, None)
    }

    /// Opens an archive pack from volume 0, supplying an optional 32-byte ChaCha20 key.
    pub fn open_with_key(archive0: &Path, encrypt_key: Option<[u8; 32]>) -> Result<Self> {
        let mut file0 = File::open(archive0)?;
        let header0 = read_and_decode_archive_header(&mut file0)?;
        if header0.archive_index != 0 {
            return Err(PackError::InvalidFormat(
                "cannot open overflow volume directly; open archive 0".to_string(),
            ));
        }
        if header0.archive_count == 0 {
            return Err(PackError::InvalidFormat(
                "archive_count must be >= 1".to_string(),
            ));
        }

        let dir = archive0
            .parent()
            .map(Path::to_path_buf)
            .unwrap_or_else(|| PathBuf::from("."));
        let base_name = archive0
            .file_stem()
            .and_then(|s| s.to_str())
            .ok_or_else(|| {
                PackError::InvalidFormat(format!("invalid archive filename: {}", archive0.display()))
            })?
            .to_string();
        let archive_ext = archive0
            .extension()
            .and_then(|s| s.to_str())
            .map(|e| format!(".{e}"))
            .unwrap_or_else(|| EXTENSION.to_string());

        let idx_path = index_path(&dir, &base_name);
        let idx_meta = fs::metadata(&idx_path)?;
        if idx_meta.len() > MAX_WHOLE_FILE_SIZE {
            return Err(PackError::InvalidFormat(
                "index file exceeds maximum allowed size".to_string(),
            ));
        }
        let index_bytes = fs::read(&idx_path)?;

        let mut reader = match header0.version {
            VERSION => parse_index_v2(
                &dir,
                &base_name,
                &archive_ext,
                &header0,
                &index_bytes,
                encrypt_key,
            )?,
            VERSION_V1 => parse_index_v1(&dir, &base_name, &archive_ext, &header0, &index_bytes)?,
            other => return Err(PackError::UnsupportedVersion(other)),
        };

        let mut archives = vec![];
        archives.resize_with(reader.archive_count as usize, || None);
        archives[0] = Some(file0);
        reader.archives = Mutex::new(archives);
        Ok(reader)
    }

    pub fn version(&self) -> u32 {
        self.version
    }

    pub fn flags(&self) -> u32 {
        self.flags
    }

    pub fn is_encrypted(&self) -> bool {
        (self.flags & FLAG_ENCRYPTED) != 0
    }

    pub fn is_paths_stripped(&self) -> bool {
        (self.flags & FLAG_STRIP_PATHS) != 0
    }

    pub fn archive_count(&self) -> u32 {
        self.archive_count
    }

    /// Lists all entries recorded in `.mindex`.
    pub fn list_entries(&self) -> &[Entry] {
        &self.entries
    }

    /// Returns `true` if an entry matching `path` exists in the index.
    pub fn contains(&self, path: &str) -> bool {
        self.find(path).is_some()
    }

    /// Returns `true` if an entry matching `hash` exists in the index.
    pub fn contains_hash(&self, hash: u64) -> bool {
        self.find_by_hash(hash).is_some()
    }

    /// Finds an entry by path (normalizing any leading `res://` prefix).
    /// Works for both normal packs and `--strip-paths` packs.
    pub fn find(&self, path: &str) -> Option<&Entry> {
        let normalized = path.strip_prefix("res://").unwrap_or(path);
        let hash = hash_path(normalized);
        if self.is_paths_stripped() {
            return self.find_by_hash(hash);
        }
        let mask = (self.buckets.len() - 1) as u64;
        let mut b = (hash & mask) as usize;
        for _ in 0..self.buckets.len() {
            let slot = self.buckets[b];
            if slot == 0 {
                return None;
            }
            let entry = &self.entries[(slot - 1) as usize];
            if entry.hash == hash && entry.path.as_deref() == Some(normalized) {
                return Some(entry);
            }
            b = (b + 1) & (mask as usize);
        }
        None
    }

    /// Finds an entry by its 64-bit FNV-1a path hash.
    pub fn find_by_hash(&self, hash: u64) -> Option<&Entry> {
        let mask = (self.buckets.len() - 1) as u64;
        let mut b = (hash & mask) as usize;
        for _ in 0..self.buckets.len() {
            let slot = self.buckets[b];
            if slot == 0 {
                return None;
            }
            let entry = &self.entries[(slot - 1) as usize];
            if entry.hash == hash {
                return Some(entry);
            }
            b = (b + 1) & (mask as usize);
        }
        None
    }

    /// Reads, decrypts (if encrypted), decompresses, and integrity-verifies an entry by path.
    pub fn read_by_path(&self, path: &str) -> Result<Vec<u8>> {
        let entry = self
            .find(path)
            .ok_or_else(|| PackError::NotFound(path.to_string()))?;
        self.read_entry(entry)
    }

    /// Reads, decrypts (if encrypted), decompresses, and integrity-verifies an entry by 64-bit path hash.
    pub fn read_by_hash(&self, hash: u64) -> Result<Vec<u8>> {
        let entry = self
            .find_by_hash(hash)
            .ok_or_else(|| PackError::NotFound(format!("hash 0x{hash:016x}")))?;
        self.read_entry(entry)
    }

    /// Verifies every archive volume header, every solid block, and every entry's
    /// CRC32 + BLAKE3 integrity digests.
    pub fn verify_all(&self) -> Result<()> {
        // 1. Verify every archive volume header (0..archive_count).
        for idx in 0..self.archive_count {
            self.ensure_archive_open(idx as u16)?;
        }

        // 2. Verify every solid block once, retaining each decompressed block while
        //    verifying solid entries referencing it.
        let mut verified_blocks: Vec<Vec<u8>> = Vec::with_capacity(self.solid_blocks.len());
        for block_idx in 0..self.solid_blocks.len() {
            let block_data = self.read_solid_block(block_idx as u32)?;
            verified_blocks.push(block_data);
        }

        // 3. Verify every entry.
        for entry in &self.entries {
            if entry.compression == Compression::ZstdSolid {
                let block_idx = (entry.offset >> 32) as usize;
                let offset_in_block = (entry.offset & 0xFFFF_FFFF) as usize;
                let size = entry.size as usize;
                let block = verified_blocks.get(block_idx).ok_or_else(|| {
                    PackError::IntegrityError("entry references missing solid block".to_string())
                })?;
                let end = offset_in_block.checked_add(size).ok_or_else(|| {
                    PackError::IntegrityError("solid entry slice overflow".to_string())
                })?;
                if end > block.len() {
                    return Err(PackError::IntegrityError(
                        "entry lies outside its solid block".to_string(),
                    ));
                }
                self.verify_entry_bytes(entry, &block[offset_in_block..end])?;
            } else {
                let _ = self.read_entry(entry)?;
            }
        }
        Ok(())
    }

    fn read_entry(&self, entry: &Entry) -> Result<Vec<u8>> {
        if entry.stored_size > MAX_WHOLE_FILE_SIZE || entry.size > MAX_WHOLE_FILE_SIZE {
            return Err(PackError::IntegrityError(
                "entry size exceeds maximum allowed".to_string(),
            ));
        }

        if entry.compression == Compression::ZstdSolid {
            let block_index = (entry.offset >> 32) as u32;
            let offset_in_block = (entry.offset & 0xFFFF_FFFF) as usize;
            let entry_size = entry.size as usize;

            let mut cached_slice = None;
            {
                let guard = self.solid_cache.lock().unwrap();
                if let Some(ref cached) = *guard
                    && cached.block_index == block_index
                {
                    let end = offset_in_block.checked_add(entry_size).ok_or_else(|| {
                        PackError::IntegrityError("solid entry slice overflow".to_string())
                    })?;
                    if end <= cached.data.len() {
                        cached_slice = Some(cached.data[offset_in_block..end].to_vec());
                    }
                }
            }

            let data = if let Some(slice) = cached_slice {
                slice
            } else {
                let block_data = self.read_solid_block(block_index)?;
                let end = offset_in_block.checked_add(entry_size).ok_or_else(|| {
                    PackError::IntegrityError("solid entry slice overflow".to_string())
                })?;
                if end > block_data.len() {
                    return Err(PackError::IntegrityError(
                        "entry lies outside its solid block".to_string(),
                    ));
                }
                let slice = block_data[offset_in_block..end].to_vec();
                let mut guard = self.solid_cache.lock().unwrap();
                *guard = Some(CachedSolidBlock {
                    block_index,
                    data: block_data,
                });
                slice
            };

            self.verify_entry_bytes(entry, &data)?;
            return Ok(data);
        }

        if entry.compression == Compression::Zlib && entry.size / 1032 > entry.stored_size {
            return Err(PackError::IntegrityError(
                "zlib entry claims implausible expansion ratio".to_string(),
            ));
        }

        let mut stored = self.read_archive_slice(entry.archive, entry.offset, entry.stored_size)?;
        if self.is_encrypted() && !stored.is_empty() {
            let key = self
                .encrypt_key
                .as_ref()
                .ok_or(PackError::EncryptionKeyRequired)?;
            let nonce = derive_blob_nonce(&self.nonce_salt, entry.archive, entry.offset);
            apply_chacha20(key, &nonce, &mut stored);
        }

        let data = match entry.compression {
            Compression::Stored => {
                if stored.len() as u64 != entry.size {
                    return Err(PackError::IntegrityError(
                        "stored entry length mismatch".to_string(),
                    ));
                }
                stored
            }
            Compression::Zlib => decompress_zlib(&stored, entry.size)?,
            Compression::Zstd => decompress_zstd(&stored, entry.size)?,
            Compression::ZstdSolid => unreachable!(),
        };

        self.verify_entry_bytes(entry, &data)?;
        Ok(data)
    }

    fn verify_entry_bytes(&self, entry: &Entry, data: &[u8]) -> Result<()> {
        if data.len() as u64 != entry.size {
            return Err(PackError::IntegrityError(format!(
                "entry size mismatch (expected {}, got {})",
                entry.size,
                data.len()
            )));
        }
        let actual_crc = crc32(data);
        if actual_crc != entry.crc32 {
            return Err(PackError::IntegrityError(format!(
                "entry CRC32 mismatch (expected 0x{:08x}, got 0x{actual_crc:08x})",
                entry.crc32
            )));
        }
        if self.version >= VERSION {
            let actual_b3 = blake3_hash(data);
            if !ct_eq(&actual_b3, &entry.blake3) {
                return Err(PackError::IntegrityError(
                    "entry BLAKE3 digest mismatch".to_string(),
                ));
            }
        }
        Ok(())
    }

    fn read_solid_block(&self, block_index: u32) -> Result<Vec<u8>> {
        let block = self
            .solid_blocks
            .get(block_index as usize)
            .ok_or_else(|| PackError::IntegrityError("solid block index out of range".to_string()))?;

        let mut stored =
            self.read_archive_slice(block.archive, block.offset, block.stored_size)?;
        if self.is_encrypted() && !stored.is_empty() {
            let key = self
                .encrypt_key
                .as_ref()
                .ok_or(PackError::EncryptionKeyRequired)?;
            let nonce = derive_blob_nonce(&self.nonce_salt, block.archive, block.offset);
            apply_chacha20(key, &nonce, &mut stored);
        }

        let decompressed = decompress_zstd(&stored, block.size)?;
        let actual_crc = crc32(&decompressed);
        if actual_crc != block.crc32 {
            return Err(PackError::IntegrityError(format!(
                "solid block {block_index} CRC32 mismatch (expected 0x{:08x}, got 0x{actual_crc:08x})",
                block.crc32
            )));
        }
        if self.version >= VERSION {
            let actual_b3 = blake3_hash(&decompressed);
            if !ct_eq(&actual_b3, &block.blake3) {
                return Err(PackError::IntegrityError(format!(
                    "solid block {block_index} BLAKE3 digest mismatch"
                )));
            }
        }
        Ok(decompressed)
    }

    fn ensure_archive_open(&self, archive_index: u16) -> Result<()> {
        let mut guard = self.archives.lock().unwrap();
        let slot = guard.get_mut(archive_index as usize).ok_or_else(|| {
            PackError::IntegrityError(format!("archive index {archive_index} out of range"))
        })?;
        if slot.is_some() {
            return Ok(());
        }
        let path = archive_path_with_ext(&self.dir, &self.base_name, archive_index, &self.archive_ext);
        let mut file = File::open(&path)?;
        let header = read_and_decode_archive_header(&mut file)?;
        if header.version != self.version
            || header.archive_index != archive_index
            || u32::from(header.archive_count) != self.archive_count
            || header.flags != self.flags
            || header.nonce_salt != self.nonce_salt
        {
            return Err(PackError::IntegrityError(format!(
                "volume {archive_index} header does not match pack metadata"
            )));
        }
        *slot = Some(file);
        Ok(())
    }

    fn read_archive_slice(&self, archive_index: u16, offset: u64, size: u64) -> Result<Vec<u8>> {
        self.ensure_archive_open(archive_index)?;
        let mut guard = self.archives.lock().unwrap();
        let file = guard[archive_index as usize]
            .as_mut()
            .expect("archive opened");
        let file_len = file.metadata()?.len();
        if size > 0 && offset < ARCHIVE_HEADER_SIZE as u64 {
            return Err(PackError::IntegrityError(
                "blob offset overlaps archive header".to_string(),
            ));
        }
        if offset > file_len || size > file_len - offset {
            return Err(PackError::IntegrityError(format!(
                "slice [{offset}..+{size}] lies outside archive volume {archive_index} (len {file_len})"
            )));
        }
        let mut buf = vec![0u8; size as usize];
        if !buf.is_empty() {
            file.seek(SeekFrom::Start(offset))?;
            file.read_exact(&mut buf)?;
        }
        Ok(buf)
    }
}

fn read_and_decode_archive_header(file: &mut File) -> Result<ArchiveHeader> {
    let mut raw = [0u8; ARCHIVE_HEADER_SIZE];
    file.seek(SeekFrom::Start(0))?;
    file.read_exact(&mut raw).map_err(|e| {
        if e.kind() == std::io::ErrorKind::UnexpectedEof {
            PackError::InvalidFormat("truncated MPAK archive header".to_string())
        } else {
            PackError::Io(e)
        }
    })?;
    decode_archive_header(&raw)
}

fn parse_index_v2(
    dir: &Path,
    base_name: &str,
    archive_ext: &str,
    header0: &ArchiveHeader,
    index_bytes: &[u8],
    encrypt_key: Option<[u8; 32]>,
) -> Result<PackReader> {
    if index_bytes.len() < INDEX_HEADER_SIZE_V2 + INDEX_TRAILER_SIZE_V2 {
        return Err(PackError::IntegrityError(
            "MIDX v2 index file is truncated".to_string(),
        ));
    }
    let payload_len = index_bytes.len() - INDEX_TRAILER_SIZE_V2;
    let payload = &index_bytes[..payload_len];
    let expected_index_blake3 = &index_bytes[payload_len..];
    let actual_index_blake3 = blake3_hash(payload);
    if !ct_eq(&actual_index_blake3, expected_index_blake3) {
        return Err(PackError::IntegrityError(
            "MIDX index BLAKE3 digest mismatch".to_string(),
        ));
    }

    let mut cur = ByteCursor::new(payload);
    if cur.read_bytes(4)? != INDEX_MAGIC {
        return Err(PackError::InvalidFormat("missing MIDX magic".to_string()));
    }
    let version = cur.read_u32()?;
    if version != VERSION {
        return Err(PackError::UnsupportedVersion(version));
    }
    let archive_count = cur.read_u32()?;
    let entry_count = cur.read_u32()?;
    let bucket_count = cur.read_u32()?;
    let solid_block_count = cur.read_u32()?;
    let strings_size = cur.read_u64()?;
    let flags = cur.read_u32()?;
    let nonce_salt: [u8; 12] = cur.read_bytes(12)?.try_into().unwrap();
    let key_check: [u8; 16] = cur.read_bytes(16)?.try_into().unwrap();

    if flags & !KNOWN_FLAGS_MASK != 0 {
        return Err(PackError::InvalidFormat(format!(
            "unknown MIDX flags: 0x{flags:08x}"
        )));
    }
    if archive_count == 0
        || archive_count != u32::from(header0.archive_count)
        || flags != header0.flags
        || nonce_salt != header0.nonce_salt
    {
        return Err(PackError::IntegrityError(
            "MIDX header does not match MPAK archive 0 header".to_string(),
        ));
    }
    if bucket_count == 0 || !bucket_count.is_power_of_two() || bucket_count <= entry_count {
        return Err(PackError::IntegrityError(
            "invalid MIDX hash bucket count".to_string(),
        ));
    }

    let is_encrypted = (flags & FLAG_ENCRYPTED) != 0;
    let is_stripped = (flags & FLAG_STRIP_PATHS) != 0;

    if is_encrypted {
        let key = encrypt_key
            .as_ref()
            .ok_or(PackError::EncryptionKeyRequired)?;
        let expected_check = compute_key_check(key, &nonce_salt);
        if !ct_eq(&expected_check, &key_check) {
            return Err(PackError::InvalidEncryptionKey);
        }
    } else if nonce_salt != [0u8; 12] || key_check != [0u8; 16] {
        return Err(PackError::InvalidFormat(
            "non-zero crypto metadata in unencrypted MIDX header".to_string(),
        ));
    }

    if is_stripped && strings_size != 0 {
        return Err(PackError::IntegrityError(
            "STRIP_PATHS index must have strings_size == 0".to_string(),
        ));
    }

    // Safe subtraction check against u64 wraparound.
    let table_size = u64::from(bucket_count) * 4;
    let records_size = u64::from(entry_count) * (INDEX_ENTRY_SIZE_V2 as u64);
    let solid_table_size = u64::from(solid_block_count) * (SOLID_BLOCK_SIZE_V2 as u64);
    let remaining = (payload_len as u64)
        .checked_sub(INDEX_HEADER_SIZE_V2 as u64)
        .and_then(|v| v.checked_sub(table_size))
        .and_then(|v| v.checked_sub(records_size))
        .and_then(|v| v.checked_sub(solid_table_size))
        .ok_or_else(|| PackError::IntegrityError("MIDX v2 index is truncated".to_string()))?;
    if strings_size != remaining {
        return Err(PackError::IntegrityError(
            "MIDX v2 index section sizes do not match file length".to_string(),
        ));
    }

    let mut buckets = Vec::with_capacity(bucket_count as usize);
    for _ in 0..bucket_count {
        buckets.push(cur.read_u32()?);
    }

    // Parse solid blocks first so entries can validate against them.
    let solid_offset = (INDEX_HEADER_SIZE_V2 as u64 + table_size + records_size + strings_size)
        as usize;
    let mut solid_cur = ByteCursor::new(&payload[solid_offset..solid_offset + solid_table_size as usize]);
    let mut solid_blocks = Vec::with_capacity(solid_block_count as usize);
    for _ in 0..solid_block_count {
        let archive = solid_cur.read_u16()?;
        let block_flags = solid_cur.read_u16()?;
        let block_crc = solid_cur.read_u32()?;
        let offset = solid_cur.read_u64()?;
        let stored_size = solid_cur.read_u64()?;
        let size = solid_cur.read_u64()?;
        let block_blake3: [u8; 32] = solid_cur.read_bytes(32)?.try_into().unwrap();
        if block_flags != 0
            || u32::from(archive) >= archive_count
            || size == 0
            || size > MAX_SOLID_BLOCK_CAP
            || stored_size == 0
            || stored_size > MAX_WHOLE_FILE_SIZE
        {
            return Err(PackError::IntegrityError(
                "MIDX solid block record is corrupt".to_string(),
            ));
        }
        solid_blocks.push(SolidBlock {
            archive,
            crc32: block_crc,
            offset,
            stored_size,
            size,
            blake3: block_blake3,
        });
    }

    let strings_offset = (INDEX_HEADER_SIZE_V2 as u64 + table_size + records_size) as usize;
    let strings_slice = &payload[strings_offset..strings_offset + strings_size as usize];

    let mut entries = Vec::with_capacity(entry_count as usize);
    for _ in 0..entry_count {
        let hash = cur.read_u64()?;
        let path_offset = cur.read_u32()?;
        let path_length = cur.read_u16()?;
        let archive = cur.read_u16()?;
        let offset = cur.read_u64()?;
        let stored_size = cur.read_u64()?;
        let size = cur.read_u64()?;
        let comp_raw = cur.read_u8()?;
        let reserved = cur.read_bytes(3)?;
        let entry_crc = cur.read_u32()?;
        let entry_blake3: [u8; 32] = cur.read_bytes(32)?.try_into().unwrap();

        if reserved != [0u8; 3] {
            return Err(PackError::IntegrityError(
                "non-zero reserved bytes in MIDX entry".to_string(),
            ));
        }
        let compression = Compression::from_u8(comp_raw).ok_or_else(|| {
            PackError::IntegrityError(format!("unknown compression mode {comp_raw}"))
        })?;
        if u32::from(archive) >= archive_count {
            return Err(PackError::IntegrityError(
                "entry archive index out of range".to_string(),
            ));
        }

        let path = if is_stripped {
            if path_offset != 0 || path_length != 0 {
                return Err(PackError::IntegrityError(
                    "STRIP_PATHS entry has non-zero path metadata".to_string(),
                ));
            }
            None
        } else {
            let start = path_offset as usize;
            let len = path_length as usize;
            let end = start
                .checked_add(len)
                .ok_or_else(|| PackError::IntegrityError("path slice overflow".to_string()))?;
            if end > strings_slice.len() {
                return Err(PackError::IntegrityError(
                    "entry path lies outside string table".to_string(),
                ));
            }
            let p = std::str::from_utf8(&strings_slice[start..end])
                .map_err(|_| PackError::IntegrityError("entry path is not valid UTF-8".to_string()))?;
            if !is_valid_entry_path(p) || hash_path(p) != hash {
                return Err(PackError::IntegrityError(format!(
                    "entry path {p:?} failed validation or hash check"
                )));
            }
            Some(p.to_string())
        };

        if compression == Compression::ZstdSolid {
            let block_idx = (offset >> 32) as usize;
            let offset_in_block = offset & 0xFFFF_FFFF;
            let block = solid_blocks.get(block_idx).ok_or_else(|| {
                PackError::IntegrityError("solid entry references invalid block index".to_string())
            })?;
            if archive != block.archive
                || size > block.size
                || offset_in_block > block.size - size
            {
                return Err(PackError::IntegrityError(
                    "solid entry lies outside its solid block".to_string(),
                ));
            }
        }

        entries.push(Entry {
            path,
            hash,
            archive,
            offset,
            stored_size,
            size,
            compression,
            crc32: entry_crc,
            blake3: entry_blake3,
        });
    }

    validate_buckets(&buckets, entry_count)?;

    Ok(PackReader {
        dir: dir.to_path_buf(),
        base_name: base_name.to_string(),
        archive_ext: archive_ext.to_string(),
        version: VERSION,
        flags,
        archive_count,
        nonce_salt,
        encrypt_key: if is_encrypted { encrypt_key } else { None },
        entries,
        buckets,
        solid_blocks,
        archives: Mutex::new(Vec::new()),
        solid_cache: Mutex::new(None),
    })
}

fn parse_index_v1(
    dir: &Path,
    base_name: &str,
    archive_ext: &str,
    header0: &ArchiveHeader,
    index_bytes: &[u8],
) -> Result<PackReader> {
    if index_bytes.len() < INDEX_HEADER_SIZE_V1 {
        return Err(PackError::IntegrityError(
            "MIDX v1 index file is truncated".to_string(),
        ));
    }
    let mut cur = ByteCursor::new(index_bytes);
    if cur.read_bytes(4)? != INDEX_MAGIC {
        return Err(PackError::InvalidFormat("missing MIDX magic".to_string()));
    }
    let version = cur.read_u32()?;
    if version != VERSION_V1 {
        return Err(PackError::UnsupportedVersion(version));
    }
    let archive_count = cur.read_u32()?;
    let entry_count = cur.read_u32()?;
    let bucket_count = cur.read_u32()?;
    let solid_block_count = cur.read_u32()?;
    let strings_size = cur.read_u64()?;

    if archive_count == 0
        || archive_count != u32::from(header0.archive_count)
        || bucket_count == 0
        || !bucket_count.is_power_of_two()
        || bucket_count <= entry_count
    {
        return Err(PackError::IntegrityError(
            "MIDX v1 header does not match archive".to_string(),
        ));
    }

    let table_size = u64::from(bucket_count) * 4;
    let records_size = u64::from(entry_count) * (INDEX_ENTRY_SIZE_V1 as u64);
    let solid_table_size = u64::from(solid_block_count) * (SOLID_BLOCK_SIZE_V1 as u64);
    let remaining = (index_bytes.len() as u64)
        .checked_sub(INDEX_HEADER_SIZE_V1 as u64)
        .and_then(|v| v.checked_sub(table_size))
        .and_then(|v| v.checked_sub(records_size))
        .and_then(|v| v.checked_sub(solid_table_size))
        .ok_or_else(|| PackError::IntegrityError("MIDX v1 index is truncated".to_string()))?;
    if strings_size != remaining {
        return Err(PackError::IntegrityError(
            "MIDX v1 index is truncated".to_string(),
        ));
    }

    let mut buckets = Vec::with_capacity(bucket_count as usize);
    for _ in 0..bucket_count {
        buckets.push(cur.read_u32()?);
    }

    let solid_offset = (INDEX_HEADER_SIZE_V1 as u64 + table_size + records_size + strings_size)
        as usize;
    let mut solid_cur =
        ByteCursor::new(&index_bytes[solid_offset..solid_offset + solid_table_size as usize]);
    let mut solid_blocks = Vec::with_capacity(solid_block_count as usize);
    for _ in 0..solid_block_count {
        let archive = solid_cur.read_u16()?;
        let block_flags = solid_cur.read_u16()?;
        let block_crc = solid_cur.read_u32()?;
        let offset = solid_cur.read_u64()?;
        let stored_size = solid_cur.read_u64()?;
        let size = solid_cur.read_u64()?;
        if block_flags != 0
            || u32::from(archive) >= archive_count
            || size == 0
            || size > MAX_SOLID_BLOCK_CAP
            || stored_size == 0
            || stored_size > MAX_WHOLE_FILE_SIZE
        {
            return Err(PackError::IntegrityError(
                "MIDX v1 solid block is corrupt".to_string(),
            ));
        }
        solid_blocks.push(SolidBlock {
            archive,
            crc32: block_crc,
            offset,
            stored_size,
            size,
            blake3: [0u8; 32],
        });
    }

    let strings_offset = (INDEX_HEADER_SIZE_V1 as u64 + table_size + records_size) as usize;
    let strings_slice = &index_bytes[strings_offset..strings_offset + strings_size as usize];

    let mut entries = Vec::with_capacity(entry_count as usize);
    for _ in 0..entry_count {
        let hash = cur.read_u64()?;
        let path_offset = cur.read_u32()?;
        let path_length = cur.read_u16()?;
        let archive = cur.read_u16()?;
        let offset = cur.read_u64()?;
        let stored_size = cur.read_u64()?;
        let size = cur.read_u64()?;
        let comp_raw = cur.read_u8()?;
        let _ = cur.read_bytes(3)?;
        let entry_crc = cur.read_u32()?;

        let compression = Compression::from_u8(comp_raw).ok_or_else(|| {
            PackError::IntegrityError(format!("unknown compression mode {comp_raw}"))
        })?;
        let start = path_offset as usize;
        let len = path_length as usize;
        let end = start
            .checked_add(len)
            .ok_or_else(|| PackError::IntegrityError("path slice overflow".to_string()))?;
        if end > strings_slice.len() || u32::from(archive) >= archive_count {
            return Err(PackError::IntegrityError(
                "MIDX v1 entry is corrupt".to_string(),
            ));
        }
        let p = std::str::from_utf8(&strings_slice[start..end])
            .map_err(|_| PackError::IntegrityError("entry path is not valid UTF-8".to_string()))?;
        if !is_valid_entry_path(p) || hash_path(p) != hash {
            return Err(PackError::IntegrityError(format!(
                "MIDX v1 entry {p:?} is corrupt"
            )));
        }
        if compression == Compression::ZstdSolid {
            let block_idx = (offset >> 32) as usize;
            let offset_in_block = offset & 0xFFFF_FFFF;
            let block = solid_blocks.get(block_idx).ok_or_else(|| {
                PackError::IntegrityError("solid entry references invalid block".to_string())
            })?;
            if archive != block.archive
                || size > block.size
                || offset_in_block > block.size - size
            {
                return Err(PackError::IntegrityError(
                    "solid entry lies outside its solid block".to_string(),
                ));
            }
        }
        entries.push(Entry {
            path: Some(p.to_string()),
            hash,
            archive,
            offset,
            stored_size,
            size,
            compression,
            crc32: entry_crc,
            blake3: [0u8; 32],
        });
    }

    validate_buckets(&buckets, entry_count)?;

    Ok(PackReader {
        dir: dir.to_path_buf(),
        base_name: base_name.to_string(),
        archive_ext: archive_ext.to_string(),
        version: VERSION_V1,
        flags: 0,
        archive_count,
        nonce_salt: [0u8; 12],
        encrypt_key: None,
        entries,
        buckets,
        solid_blocks,
        archives: Mutex::new(Vec::new()),
        solid_cache: Mutex::new(None),
    })
}

fn validate_buckets(buckets: &[u32], entry_count: u32) -> Result<()> {
    let mut used = 0u32;
    let mut seen = vec![false; entry_count as usize];
    for &slot in buckets {
        if slot > entry_count {
            return Err(PackError::IntegrityError(
                "bucket slot exceeds entry_count".to_string(),
            ));
        }
        if slot != 0 {
            let idx = (slot - 1) as usize;
            if seen[idx] {
                return Err(PackError::IntegrityError(
                    "duplicate entry index in bucket table".to_string(),
                ));
            }
            seen[idx] = true;
            used += 1;
        }
    }
    if used != entry_count {
        return Err(PackError::IntegrityError(
            "bucket table entry count mismatch".to_string(),
        ));
    }
    Ok(())
}

fn decompress_zstd(stored: &[u8], expected_size: u64) -> Result<Vec<u8>> {
    if expected_size == 0 || expected_size > MAX_WHOLE_FILE_SIZE || stored.is_empty() {
        return Err(PackError::IntegrityError(
            "invalid zstd compressed blob sizes".to_string(),
        ));
    }
    let mut decoder = zstd::stream::read::Decoder::new(Cursor::new(stored))
        .map_err(|e| PackError::IntegrityError(format!("zstd init failed: {e}")))?;
    let mut out = Vec::with_capacity(expected_size.min(1 << 20) as usize);
    let mut chunk = [0u8; 64 * 1024];
    loop {
        let n = decoder
            .read(&mut chunk)
            .map_err(|e| PackError::IntegrityError(format!("zstd decompress failed: {e}")))?;
        if n == 0 {
            break;
        }
        let new_len = (out.len() as u64).saturating_add(n as u64);
        if new_len > expected_size {
            return Err(PackError::IntegrityError(
                "zstd stream produced more bytes than expected".to_string(),
            ));
        }
        out.extend_from_slice(&chunk[..n]);
    }
    if out.len() as u64 != expected_size {
        return Err(PackError::IntegrityError(format!(
            "zstd stream length mismatch (expected {expected_size}, got {})",
            out.len()
        )));
    }
    let remaining_input = decoder.finish().into_inner();
    if remaining_input.position() as usize != stored.len() {
        return Err(PackError::IntegrityError(
            "trailing bytes after zstd frame".to_string(),
        ));
    }
    Ok(out)
}

fn decompress_zlib(stored: &[u8], expected_size: u64) -> Result<Vec<u8>> {
    if expected_size > u32::MAX as u64
        || stored.len() > u32::MAX as usize
        || expected_size / 1032 > stored.len() as u64
    {
        return Err(PackError::IntegrityError(
            "invalid zlib compressed blob sizes".to_string(),
        ));
    }
    let mut decoder = ZlibDecoder::new(Cursor::new(stored));
    let mut out = Vec::with_capacity(expected_size.min(1 << 20) as usize);
    let mut chunk = [0u8; 64 * 1024];
    loop {
        let n = decoder
            .read(&mut chunk)
            .map_err(|e| PackError::IntegrityError(format!("zlib decompress failed: {e}")))?;
        if n == 0 {
            break;
        }
        let new_len = (out.len() as u64).saturating_add(n as u64);
        if new_len > expected_size {
            return Err(PackError::IntegrityError(
                "zlib stream produced more bytes than expected".to_string(),
            ));
        }
        out.extend_from_slice(&chunk[..n]);
    }
    if out.len() as u64 != expected_size {
        return Err(PackError::IntegrityError(format!(
            "zlib stream length mismatch (expected {expected_size}, got {})",
            out.len()
        )));
    }
    Ok(out)
}

struct ByteCursor<'a> {
    data: &'a [u8],
    pos: usize,
}

impl<'a> ByteCursor<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self { data, pos: 0 }
    }

    fn read_bytes(&mut self, len: usize) -> Result<&'a [u8]> {
        let end = self
            .pos
            .checked_add(len)
            .ok_or_else(|| PackError::IntegrityError("cursor overflow".to_string()))?;
        if end > self.data.len() {
            return Err(PackError::IntegrityError(
                "unexpected end of index buffer".to_string(),
            ));
        }
        let slice = &self.data[self.pos..end];
        self.pos = end;
        Ok(slice)
    }

    fn read_u8(&mut self) -> Result<u8> {
        Ok(self.read_bytes(1)?[0])
    }

    fn read_u16(&mut self) -> Result<u16> {
        Ok(u16::from_le_bytes(self.read_bytes(2)?.try_into().unwrap()))
    }

    fn read_u32(&mut self) -> Result<u32> {
        Ok(u32::from_le_bytes(self.read_bytes(4)?.try_into().unwrap()))
    }

    fn read_u64(&mut self) -> Result<u64> {
        Ok(u64::from_le_bytes(self.read_bytes(8)?.try_into().unwrap()))
    }
}
