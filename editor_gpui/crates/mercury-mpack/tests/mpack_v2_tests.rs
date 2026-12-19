// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::fs::{self, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use mercury_mpack::{
    Compression, CompressionLevel, CompressionMode, FLAG_ENCRYPTED, FLAG_STRIP_PATHS, PackError,
    PackReader, PackWriter, UNLIMITED_ARCHIVE_BYTES, VERSION, WriteOptions, archive_path,
    hash_path, index_path, is_valid_entry_path, open_pack, write_pack,
};
use tempfile::TempDir;

fn noise(len: usize, seed: u64) -> Vec<u8> {
    let mut state = seed.wrapping_add(0x9E37_79B9_7F4A_7C15);
    let mut out = Vec::with_capacity(len);
    for _ in 0..len {
        state = state
            .wrapping_mul(6_364_136_223_846_793_005)
            .wrapping_add(1_442_695_040_888_963_407);
        out.push((state >> 56) as u8);
    }
    out
}

fn contains_subslice(haystack: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() {
        return true;
    }
    haystack.windows(needle.len()).any(|w| w == needle)
}

fn flip_byte(path: &Path, offset: u64) {
    let mut file = OpenOptions::new()
        .read(true)
        .write(true)
        .open(path)
        .expect("open file to flip byte");
    file.seek(SeekFrom::Start(offset)).expect("seek");
    let mut b = [0u8; 1];
    file.read_exact(&mut b).expect("read byte");
    b[0] ^= 0x01;
    file.seek(SeekFrom::Start(offset)).expect("seek back");
    file.write_all(&b).expect("write flipped byte");
    file.flush().expect("flush");
}

#[test]
fn roundtrip_uncompressed_mode() {
    let tmp = TempDir::new().unwrap();
    let text = vec![b'a'; 4096];
    let rand_blob = noise(2048, 42);

    let mut writer = PackWriter::new();
    writer.add_bytes("maps/main.mmap", text.clone());
    writer.add_bytes("assets/noise.bin", rand_blob.clone());
    writer.add_bytes("empty.txt", Vec::new());

    let opts = WriteOptions {
        compression_mode: CompressionMode::None,
        ..Default::default()
    };
    let report = write_pack(&writer, tmp.path(), "game", &opts).unwrap();
    assert_eq!(report.archive_count, 1);
    assert_eq!(report.entry_count, 3);
    assert_eq!(report.solid_block_count, 0);
    assert!(archive_path(tmp.path(), "game", 0).exists());
    assert!(index_path(tmp.path(), "game").exists());

    let reader = open_pack(&archive_path(tmp.path(), "game", 0), None).unwrap();
    assert_eq!(reader.version(), VERSION);
    assert!(!reader.is_encrypted());
    assert!(!reader.is_paths_stripped());
    assert_eq!(reader.list_entries().len(), 3);

    for entry in reader.list_entries() {
        assert_eq!(entry.compression, Compression::Stored);
    }
    assert_eq!(reader.read_by_path("maps/main.mmap").unwrap(), text);
    assert_eq!(reader.read_by_path("res://maps/main.mmap").unwrap(), text);
    assert_eq!(reader.read_by_path("assets/noise.bin").unwrap(), rand_blob);
    assert_eq!(reader.read_by_path("empty.txt").unwrap(), Vec::<u8>::new());
    assert!(matches!(
        reader.read_by_path("missing.txt"),
        Err(PackError::NotFound(_))
    ));
    reader.verify_all().unwrap();
}

#[test]
fn roundtrip_per_entry_zstd_and_compression_levels() {
    let tmp = TempDir::new().unwrap();
    let payload = vec![b'm'; 16_384];
    let incompressible = noise(4096, 7);

    for (name, level, expected_comp) in [
        ("lvl_none", CompressionLevel::None, Compression::Stored),
        ("lvl_fast", CompressionLevel::Fast, Compression::Zstd),
        ("lvl_bal", CompressionLevel::Balanced, Compression::Zstd),
        ("lvl_max", CompressionLevel::Max, Compression::Zstd),
    ] {
        let mut writer = PackWriter::new();
        writer.add_bytes("maps/main.mmap", payload.clone());
        writer.add_bytes("maps/other.mmap", payload.clone());
        writer.add_bytes("data/noise.bin", incompressible.clone());

        let opts = WriteOptions {
            compression_mode: CompressionMode::Zstd,
            compression_level: level,
            ..Default::default()
        };
        let report = write_pack(&writer, tmp.path(), name, &opts).unwrap();
        assert_eq!(report.solid_block_count, 0, "Zstd mode must not create solid blocks");

        let reader = open_pack(&archive_path(tmp.path(), name, 0), None).unwrap();
        assert_eq!(
            reader.find("maps/main.mmap").unwrap().compression,
            expected_comp
        );
        assert_eq!(
            reader.find("maps/other.mmap").unwrap().compression,
            expected_comp
        );
        assert_eq!(
            reader.find("data/noise.bin").unwrap().compression,
            Compression::Stored
        );
        assert_eq!(reader.read_by_path("maps/main.mmap").unwrap(), payload);
        assert_eq!(reader.read_by_path("maps/other.mmap").unwrap(), payload);
        assert_eq!(reader.read_by_path("data/noise.bin").unwrap(), incompressible);
        reader.verify_all().unwrap();
    }
}

#[test]
fn roundtrip_zstd_solid_block_deduplicates_similar_entries() {
    let tmp = TempDir::new().unwrap();
    let mut shared = vec![0u8; 8192];
    for (i, b) in shared.iter_mut().enumerate() {
        *b = b'A' + ((i * 7 + (i >> 3)) % 26) as u8;
    }

    let mut writer = PackWriter::new();
    for i in 0..8 {
        let mut content = shared.clone();
        content.extend_from_slice(format!("variant={i}").as_bytes());
        writer.add_bytes(format!("materials/mat_{i}.shbin"), content);
    }

    let opts = WriteOptions {
        compression_mode: CompressionMode::ZstdSolid,
        compression_level: CompressionLevel::Balanced,
        ..Default::default()
    };
    let report = write_pack(&writer, tmp.path(), "engine", &opts).unwrap();
    assert!(report.solid_block_count >= 1);

    let archive_size = fs::metadata(archive_path(tmp.path(), "engine", 0))
        .unwrap()
        .len();
    assert!(
        archive_size < 4096,
        "solid compression should deduplicate 8x8KB payload, got {archive_size} bytes"
    );

    let reader = open_pack(&archive_path(tmp.path(), "engine", 0), None).unwrap();
    for i in 0..8 {
        let path = format!("materials/mat_{i}.shbin");
        let entry = reader.find(&path).unwrap();
        assert_eq!(entry.compression, Compression::ZstdSolid);
        let mut expected = shared.clone();
        expected.extend_from_slice(format!("variant={i}").as_bytes());
        assert_eq!(reader.read_by_path(&path).unwrap(), expected);
        assert_eq!(reader.read_by_hash(hash_path(&path)).unwrap(), expected);
    }
    reader.verify_all().unwrap();
}

#[test]
fn multi_volume_split_pack_and_overflow_rejection() {
    let tmp = TempDir::new().unwrap();
    let mut writer = PackWriter::new();
    for i in 0..6 {
        writer.add_bytes(format!("assets/file_{i}.bin"), noise(1000, i as u64));
    }

    let opts = WriteOptions {
        max_archive_bytes: 2500,
        compression_mode: CompressionMode::None,
        ..Default::default()
    };
    let report = write_pack(&writer, tmp.path(), "game", &opts).unwrap();
    assert_eq!(report.archive_count, 3);
    assert!(archive_path(tmp.path(), "game", 0).exists());
    assert!(archive_path(tmp.path(), "game", 1).exists());
    assert!(archive_path(tmp.path(), "game", 2).exists());
    assert!(!archive_path(tmp.path(), "game", 3).exists());

    // Opening overflow volume directly must fail.
    assert!(matches!(
        open_pack(&archive_path(tmp.path(), "game", 1), None),
        Err(PackError::InvalidFormat(_))
    ));

    let reader = open_pack(&archive_path(tmp.path(), "game", 0), None).unwrap();
    assert_eq!(reader.archive_count(), 3);
    for i in 0..6 {
        assert_eq!(
            reader.read_by_path(&format!("assets/file_{i}.bin")).unwrap(),
            noise(1000, i as u64)
        );
    }
    reader.verify_all().unwrap();

    // Unlimited max_archive_bytes keeps everything in volume 0.
    let single_opts = WriteOptions {
        max_archive_bytes: UNLIMITED_ARCHIVE_BYTES,
        compression_mode: CompressionMode::None,
        ..Default::default()
    };
    let single_report = write_pack(&writer, tmp.path(), "single", &single_opts).unwrap();
    assert_eq!(single_report.archive_count, 1);
    assert!(!archive_path(tmp.path(), "single", 1).exists());
}

#[test]
fn strip_paths_emits_zero_cleartext_paths_and_resolves_by_path_and_hash() {
    let tmp = TempDir::new().unwrap();
    let mut writer = PackWriter::new();
    let paths = [
        "res://maps/secret_boss_arena.mmap",
        "res://Content/Assets/hero_character.masset",
        "res://ui/screens/secret_ending.uxml",
        "shaders/pbr_uber_variant.shbin",
    ];
    for (i, p) in paths.iter().enumerate() {
        writer.add_bytes(*p, format!("payload_content_{i}_").repeat(64).into_bytes());
    }

    let opts = WriteOptions {
        strip_paths: true,
        compression_mode: CompressionMode::ZstdSolid,
        ..Default::default()
    };
    write_pack(&writer, tmp.path(), "stripped", &opts).unwrap();

    // Assert zero cleartext `res://` or entry path substrings exist in .mpk or .mindex!
    let mpk_bytes = fs::read(archive_path(tmp.path(), "stripped", 0)).unwrap();
    let idx_bytes = fs::read(index_path(tmp.path(), "stripped")).unwrap();
    for needle in [
        "res://",
        "maps/secret_boss_arena.mmap",
        "secret_boss_arena",
        "Content/Assets/hero_character.masset",
        "hero_character",
        "secret_ending.uxml",
        "pbr_uber_variant.shbin",
    ] {
        assert!(
            !contains_subslice(&mpk_bytes, needle.as_bytes()),
            "found cleartext {needle:?} inside .mpk"
        );
        assert!(
            !contains_subslice(&idx_bytes, needle.as_bytes()),
            "found cleartext {needle:?} inside .mindex"
        );
    }

    let reader = open_pack(&archive_path(tmp.path(), "stripped", 0), None).unwrap();
    assert!(reader.is_paths_stripped());
    assert_eq!(reader.flags() & FLAG_STRIP_PATHS, FLAG_STRIP_PATHS);
    for entry in reader.list_entries() {
        assert!(entry.path.is_none());
    }

    for (i, p) in paths.iter().enumerate() {
        let expected = format!("payload_content_{i}_").repeat(64).into_bytes();
        let bare = p.strip_prefix("res://").unwrap_or(p);
        assert_eq!(reader.read_by_path(p).unwrap(), expected);
        assert_eq!(reader.read_by_path(bare).unwrap(), expected);
        assert_eq!(reader.read_by_hash(hash_path(p)).unwrap(), expected);
        assert_eq!(reader.read_by_hash(hash_path(bare)).unwrap(), expected);
        assert!(reader.contains(p));
        assert!(reader.contains_hash(hash_path(p)));
    }
    assert!(!reader.contains("res://maps/does_not_exist.mmap"));
    reader.verify_all().unwrap();
}

#[test]
fn encrypted_pack_hides_plaintext_and_rejects_missing_or_wrong_key() {
    let tmp = TempDir::new().unwrap();
    let key: [u8; 32] = *blake3::hash(b"mercury-test-encryption-key").as_bytes();
    let mut wrong_key = key;
    wrong_key[0] ^= 0x80;

    let secret_stored = b"CLEARTEXT_STORED_SECRET_SENTINEL_1234567890".to_vec();
    let secret_zstd = b"CLEARTEXT_ZSTD_SECRET_SENTINEL_".repeat(128);
    let secret_solid_a = b"CLEARTEXT_SOLID_SHADER_A_SHARED_".repeat(128);
    let secret_solid_b = b"CLEARTEXT_SOLID_SHADER_B_SHARED_".repeat(128);

    // 1) Uncompressed encrypted pack: assert cleartext sentinel is absent on disk.
    {
        let mut writer = PackWriter::new();
        writer.add_bytes("secret.txt", secret_stored.clone());
        let opts = WriteOptions {
            compression_mode: CompressionMode::None,
            encrypt_key: Some(key),
            ..Default::default()
        };
        write_pack(&writer, tmp.path(), "enc_stored", &opts).unwrap();

        let disk_bytes = fs::read(archive_path(tmp.path(), "enc_stored", 0)).unwrap();
        assert!(!contains_subslice(&disk_bytes, b"CLEARTEXT_STORED_SECRET"));

        assert!(matches!(
            open_pack(&archive_path(tmp.path(), "enc_stored", 0), None),
            Err(PackError::EncryptionKeyRequired)
        ));
        assert!(matches!(
            open_pack(&archive_path(tmp.path(), "enc_stored", 0), Some(wrong_key)),
            Err(PackError::InvalidEncryptionKey)
        ));

        let reader = open_pack(&archive_path(tmp.path(), "enc_stored", 0), Some(key)).unwrap();
        assert!(reader.is_encrypted());
        assert_eq!(reader.flags() & FLAG_ENCRYPTED, FLAG_ENCRYPTED);
        assert_eq!(reader.read_by_path("secret.txt").unwrap(), secret_stored);
        reader.verify_all().unwrap();
    }

    // 2) Full combo: encrypted + stripped + ZstdSolid + per-entry Zstd + Stored + multi-volume!
    {
        let mut writer = PackWriter::new();
        writer.add_bytes("res://textures/raw.png", secret_stored.clone());
        writer.add_bytes("res://shaders/a.shbin", secret_solid_a.clone());
        writer.add_bytes("res://shaders/b.shbin", secret_solid_b.clone());
        writer.add_bytes("res://data/noise_big.bin", noise(3000, 99));
        writer.add_bytes("res://maps/solo.mmap", secret_zstd.clone());
        writer.add_bytes("res://empty.bin", Vec::new());

        let opts = WriteOptions {
            max_archive_bytes: 2048,
            compression_mode: CompressionMode::ZstdSolid,
            compression_level: CompressionLevel::Balanced,
            strip_paths: true,
            encrypt_key: Some(key),
            ..Default::default()
        };
        let report = write_pack(&writer, tmp.path(), "combo", &opts).unwrap();
        assert!(report.archive_count >= 2);
        assert!(report.solid_block_count >= 1);

        // Verify zero cleartext paths or payloads across every volume & index.
        for p in &report.archive_paths {
            let raw = fs::read(p).unwrap();
            assert!(!contains_subslice(&raw, b"CLEARTEXT_"));
            assert!(!contains_subslice(&raw, b"res://"));
        }
        let idx_raw = fs::read(&report.index_path).unwrap();
        assert!(!contains_subslice(&idx_raw, b"res://"));
        assert!(!contains_subslice(&idx_raw, b"shaders/a.shbin"));

        assert!(matches!(
            open_pack(&archive_path(tmp.path(), "combo", 0), None),
            Err(PackError::EncryptionKeyRequired)
        ));
        assert!(matches!(
            open_pack(&archive_path(tmp.path(), "combo", 0), Some(wrong_key)),
            Err(PackError::InvalidEncryptionKey)
        ));

        let reader = open_pack(&archive_path(tmp.path(), "combo", 0), Some(key)).unwrap();
        assert!(reader.is_encrypted());
        assert!(reader.is_paths_stripped());
        assert_eq!(
            reader.read_by_path("res://textures/raw.png").unwrap(),
            secret_stored
        );
        assert_eq!(
            reader.read_by_path("res://shaders/a.shbin").unwrap(),
            secret_solid_a
        );
        assert_eq!(
            reader.read_by_path("res://shaders/b.shbin").unwrap(),
            secret_solid_b
        );
        assert_eq!(
            reader.read_by_path("res://data/noise_big.bin").unwrap(),
            noise(3000, 99)
        );
        assert_eq!(
            reader.read_by_path("res://maps/solo.mmap").unwrap(),
            secret_zstd
        );
        assert_eq!(
            reader.read_by_path("res://empty.bin").unwrap(),
            Vec::<u8>::new()
        );
        reader.verify_all().unwrap();
    }
}

#[test]
fn tamper_bit_flip_in_header_index_and_payload_blocks_fails_integrity() {
    let tmp = TempDir::new().unwrap();
    let key: [u8; 32] = [0x42; 32];

    let build_pack = |dir: &Path, encrypt: bool| {
        let mut writer = PackWriter::new();
        writer.add_bytes("raw.bin", noise(256, 11));
        writer.add_bytes("solid_a.txt", b"shared_solid_block_data_".repeat(128));
        writer.add_bytes("solid_b.txt", b"shared_solid_block_data_".repeat(128));
        writer.add_bytes("overflow.bin", noise(1200, 22));
        let opts = WriteOptions {
            max_archive_bytes: 1024,
            compression_mode: CompressionMode::ZstdSolid,
            encrypt_key: if encrypt { Some(key) } else { None },
            ..Default::default()
        };
        write_pack(&writer, dir, "tamper", &opts).unwrap()
    };

    // 1. Flip EVERY single byte (0..32) of archive 0's MPAK header.
    for byte_pos in 0..32u64 {
        let sub = tmp.path().join(format!("hdr0_{byte_pos}"));
        build_pack(&sub, false);
        let mpk0 = archive_path(&sub, "tamper", 0);
        flip_byte(&mpk0, byte_pos);
        let err = open_pack(&mpk0, None)
            .err()
            .unwrap_or_else(|| panic!("flip at archive 0 header byte {byte_pos} must fail"));
        assert!(
            matches!(
                err,
                PackError::IntegrityError(_)
                    | PackError::InvalidFormat(_)
                    | PackError::UnsupportedVersion(_)
            ),
            "unexpected error at byte {byte_pos}: {err:?}"
        );
    }

    // 2. Flip a byte in overflow volume (_001.mpk) MPAK header.
    {
        let sub = tmp.path().join("hdr1");
        let report = build_pack(&sub, false);
        assert!(report.archive_count >= 2);
        flip_byte(&archive_path(&sub, "tamper", 1), 29);
        let reader = open_pack(&archive_path(&sub, "tamper", 0), None).unwrap();
        assert!(matches!(
            reader.verify_all(),
            Err(PackError::IntegrityError(_))
        ));
    }

    // 3. Flip bytes across .mindex (header, buckets, entries, strings, solid blocks, trailer).
    {
        let sub = tmp.path().join("idx_probe");
        build_pack(&sub, false);
        let idx_len = fs::metadata(index_path(&sub, "tamper")).unwrap().len();
        let probe_offsets = [0, 4, 16, 40, 64, idx_len / 3, idx_len / 2, idx_len - 40, idx_len - 1];
        for (k, &off) in probe_offsets.iter().enumerate() {
            let case_dir = tmp.path().join(format!("idx_{k}"));
            build_pack(&case_dir, false);
            flip_byte(&index_path(&case_dir, "tamper"), off);
            let err = open_pack(&archive_path(&case_dir, "tamper", 0), None)
                .err()
                .unwrap_or_else(|| panic!("flip at .mindex byte {off} must fail"));
            assert!(
                matches!(err, PackError::IntegrityError(_)),
                "expected IntegrityError for .mindex flip at {off}, got {err:?}"
            );
        }
    }

    // 4. Flip 1 byte in Stored payload, ZstdSolid block payload, and Encrypted payload.
    for encrypt in [false, true] {
        let sub = tmp.path().join(format!("payload_enc_{encrypt}"));
        build_pack(&sub, encrypt);
        let k = if encrypt { Some(key) } else { None };
        let mpk0 = archive_path(&sub, "tamper", 0);

        // Locate raw.bin on disk and flip a byte inside its payload.
        let (raw_archive, raw_offset) = {
            let r = open_pack(&mpk0, k).unwrap();
            let e = r.find("raw.bin").unwrap();
            (e.archive, e.offset)
        };
        flip_byte(&archive_path(&sub, "tamper", raw_archive), raw_offset + 10);
        let r = open_pack(&mpk0, k).unwrap();
        assert!(matches!(
            r.read_by_path("raw.bin"),
            Err(PackError::IntegrityError(_))
        ));
        assert!(matches!(r.verify_all(), Err(PackError::IntegrityError(_))));

        // Now test flipping 1 byte inside the solid block payload.
        let sub_solid = tmp.path().join(format!("solid_enc_{encrypt}"));
        build_pack(&sub_solid, encrypt);
        let mpk0_s = archive_path(&sub_solid, "tamper", 0);
        // Flip the last byte of whichever volume holds the solid block (entries in solid_a.txt).
        let solid_archive = {
            let r = open_pack(&mpk0_s, k).unwrap();
            let e = r.find("solid_a.txt").unwrap();
            assert_eq!(e.compression, Compression::ZstdSolid);
            e.archive
        };
        let solid_vol_path = archive_path(&sub_solid, "tamper", solid_archive);
        let vol_len = fs::metadata(&solid_vol_path).unwrap().len();
        flip_byte(&solid_vol_path, vol_len - 1);
        let r = open_pack(&mpk0_s, k).unwrap();
        assert!(matches!(
            r.read_by_path("solid_a.txt"),
            Err(PackError::IntegrityError(_))
        ));
        assert!(matches!(r.verify_all(), Err(PackError::IntegrityError(_))));
    }
}

#[test]
fn skips_already_compressed_extensions_and_validates_paths() {
    assert!(is_valid_entry_path("maps/main.mmap"));
    assert!(!is_valid_entry_path(""));
    assert!(!is_valid_entry_path("/etc/passwd"));
    assert!(!is_valid_entry_path("../secret"));
    assert!(!is_valid_entry_path("a//b"));
    assert!(!is_valid_entry_path("a\\b"));
    assert!(!is_valid_entry_path("C:/x"));

    let tmp = TempDir::new().unwrap();
    let mut bad = PackWriter::new();
    bad.add_bytes("../escape", b"nope".to_vec());
    assert!(matches!(
        write_pack(&bad, tmp.path(), "bad", &WriteOptions::default()),
        Err(PackError::InvalidPath(_))
    ));

    let mut writer = PackWriter::new();
    let repetitive = vec![b'a'; 8192];
    writer.add_bytes("textures/hero.PNG", repetitive.clone());
    writer.add_bytes("textures/albedo.ktx2", repetitive.clone());
    writer.add_bytes("packs/nested.mpk", repetitive.clone());
    writer.add_bytes("maps/main.mmap", repetitive.clone());

    write_pack(&writer, tmp.path(), "ext", &WriteOptions::default()).unwrap();
    let reader = open_pack(&archive_path(tmp.path(), "ext", 0), None).unwrap();
    assert_eq!(
        reader.find("textures/hero.PNG").unwrap().compression,
        Compression::Stored
    );
    assert_eq!(
        reader.find("textures/albedo.ktx2").unwrap().compression,
        Compression::Stored
    );
    assert_eq!(
        reader.find("packs/nested.mpk").unwrap().compression,
        Compression::Stored
    );
    assert_eq!(
        reader.find("maps/main.mmap").unwrap().compression,
        Compression::Zstd
    );
    reader.verify_all().unwrap();
}

#[test]
fn progress_cancellation_directory_empty_pack_and_multithreaded_reads() {
    let tmp = TempDir::new().unwrap();

    // 1. Empty pack round-trips cleanly.
    let empty_writer = PackWriter::new();
    let rep = write_pack(&empty_writer, tmp.path(), "empty", &WriteOptions::default()).unwrap();
    assert_eq!(rep.archive_count, 1);
    assert_eq!(rep.entry_count, 0);
    let empty_reader = open_pack(&archive_path(tmp.path(), "empty", 0), None).unwrap();
    assert!(empty_reader.list_entries().is_empty());
    empty_reader.verify_all().unwrap();

    // 2. add_directory + progress + cancellation.
    let src_dir = tmp.path().join("src_tree");
    fs::create_dir_all(src_dir.join("sub")).unwrap();
    for i in 0..4 {
        fs::write(src_dir.join("sub").join(format!("f{i}.txt")), vec![b'z'; 4096]).unwrap();
    }
    let mut dir_writer = PackWriter::new();
    assert_eq!(dir_writer.add_directory(&src_dir).unwrap(), 4);

    let seen = Arc::new(AtomicUsize::new(0));
    let seen_cb = Arc::clone(&seen);
    let cancel = Arc::new(AtomicBool::new(false));
    let opts = WriteOptions {
        cancel: Some(Arc::clone(&cancel)),
        progress: Some(Arc::new(move |p| {
            assert_eq!(p.total_files, 4);
            seen_cb.fetch_add(1, Ordering::Relaxed);
        })),
        ..Default::default()
    };
    write_pack(&dir_writer, tmp.path(), "tree", &opts).unwrap();
    assert_eq!(seen.load(Ordering::Relaxed), 4);

    // Cancel halfway through and verify partial files are cleaned up.
    let cancel_early = Arc::new(AtomicBool::new(false));
    let cancel_trigger = Arc::clone(&cancel_early);
    let cancel_opts = WriteOptions {
        cancel: Some(cancel_early),
        progress: Some(Arc::new(move |p| {
            if p.done_files >= 2 {
                cancel_trigger.store(true, Ordering::Relaxed);
            }
        })),
        ..Default::default()
    };
    assert!(matches!(
        write_pack(&dir_writer, tmp.path(), "aborted", &cancel_opts),
        Err(PackError::Cancelled)
    ));
    assert!(!archive_path(tmp.path(), "aborted", 0).exists());
    assert!(!index_path(tmp.path(), "aborted").exists());

    // 3. Concurrent multi-threaded reads on Arc<PackReader>.
    let reader = Arc::new(PackReader::open(&archive_path(tmp.path(), "tree", 0)).unwrap());
    let mut handles = Vec::new();
    for t in 0..4 {
        let r = Arc::clone(&reader);
        handles.push(std::thread::spawn(move || {
            for i in 0..4 {
                let data = r.read_by_path(&format!("sub/f{i}.txt")).unwrap();
                assert_eq!(data, vec![b'z'; 4096], "thread {t}");
            }
        }));
    }
    for h in handles {
        h.join().unwrap();
    }
}

#[test]
fn deterministic_v2_interop_vector() {
    // Deterministic test vector for cross-verifying Rust mercury-mpack <-> C++ mpack::Reader.
    let tmp = TempDir::new().unwrap();
    let key: [u8; 32] = core::array::from_fn(|i| i as u8);
    let salt: [u8; 12] = core::array::from_fn(|i| 0xA0u8 + i as u8);

    let mut writer = PackWriter::new();
    writer.add_bytes("hello.txt", b"Hello Mercury v2!".to_vec());
    writer.add_bytes("shaders/a.shbin", b"shader_common_prefix_".repeat(64));
    writer.add_bytes("shaders/b.shbin", b"shader_common_prefix_".repeat(64));

    let opts = WriteOptions {
        max_archive_bytes: UNLIMITED_ARCHIVE_BYTES,
        compression_mode: CompressionMode::ZstdSolid,
        compression_level: CompressionLevel::Balanced,
        strip_paths: true,
        encrypt_key: Some(key),
        nonce_salt: Some(salt),
        ..Default::default()
    };
    write_pack(&writer, tmp.path(), "vec", &opts).unwrap();

    let mpk = fs::read(archive_path(tmp.path(), "vec", 0)).unwrap();
    let idx = fs::read(index_path(tmp.path(), "vec")).unwrap();

    // Check exact header fields on disk against #26 spec:
    assert_eq!(&mpk[0..4], b"MPAK");
    assert_eq!(u32::from_le_bytes(mpk[4..8].try_into().unwrap()), 2);
    assert_eq!(u16::from_le_bytes(mpk[8..10].try_into().unwrap()), 0);
    assert_eq!(u16::from_le_bytes(mpk[10..12].try_into().unwrap()), 1);
    assert_eq!(
        u32::from_le_bytes(mpk[12..16].try_into().unwrap()),
        FLAG_ENCRYPTED | FLAG_STRIP_PATHS
    );
    assert_eq!(&mpk[16..28], &salt);
    assert_eq!(
        u32::from_le_bytes(mpk[28..32].try_into().unwrap()),
        crc32fast::hash(&mpk[0..28])
    );

    assert_eq!(&idx[0..4], b"MIDX");
    assert_eq!(u32::from_le_bytes(idx[4..8].try_into().unwrap()), 2);
    assert_eq!(u64::from_le_bytes(idx[24..32].try_into().unwrap()), 0); // strings_size == 0
    assert_eq!(
        u32::from_le_bytes(idx[32..36].try_into().unwrap()),
        FLAG_ENCRYPTED | FLAG_STRIP_PATHS
    );
    assert_eq!(&idx[36..48], &salt);
    assert_eq!(
        &idx[idx.len() - 32..],
        blake3::hash(&idx[..idx.len() - 32]).as_bytes()
    );

    // Verify exact deterministic hashes & key_check for C++ interop check.
    assert_eq!(hash_path("hello.txt"), 0x009a_d276_dc23_282d);
    let mut kc_hasher = blake3::Hasher::new();
    kc_hasher.update(&key);
    kc_hasher.update(&salt);
    kc_hasher.update(b"mercury-mpk-v2-key-check");
    let kc_digest = kc_hasher.finalize();
    let expected_kc = &kc_digest.as_bytes()[..16];
    assert_eq!(&idx[48..64], expected_kc);

    // Also verify exact ciphertext of the first entry ("hello.txt" stored at archive=0, offset=32).
    let reader = open_pack(&archive_path(tmp.path(), "vec", 0), Some(key)).unwrap();
    let hello_entry = reader.find("hello.txt").unwrap();
    assert_eq!(hello_entry.archive, 0);
    assert_eq!(hello_entry.offset, 32);
    assert_eq!(hello_entry.compression, Compression::Stored);
    assert_eq!(hello_entry.stored_size, 17);
    assert_eq!(reader.read_by_path("hello.txt").unwrap(), b"Hello Mercury v2!");
    assert_eq!(
        reader.read_by_path("shaders/a.shbin").unwrap(),
        b"shader_common_prefix_".repeat(64)
    );
    assert_eq!(
        reader.read_by_path("shaders/b.shbin").unwrap(),
        b"shader_common_prefix_".repeat(64)
    );
    reader.verify_all().unwrap();
}

#[test]
fn reads_legacy_v1_archive_with_stored_zlib_zstd_and_solid() {
    use flate2::Compression as ZlibCompression;
    use flate2::write::ZlibEncoder;

    let tmp = TempDir::new().unwrap();
    let stored_data = b"legacy-v1-stored".to_vec();
    let zlib_plain = b"legacy-v1-zlib-payload-".repeat(64);
    let mut zenc = ZlibEncoder::new(Vec::new(), ZlibCompression::default());
    zenc.write_all(&zlib_plain).unwrap();
    let zlib_comp = zenc.finish().unwrap();

    let zstd_plain = b"legacy-v1-zstd-payload-".repeat(64);
    let zstd_comp = zstd::bulk::compress(&zstd_plain, 3).unwrap();

    let solid_a = b"legacy-v1-solid-part-a-".repeat(32);
    let solid_b = b"legacy-v1-solid-part-b-".repeat(32);
    let mut solid_raw = Vec::new();
    solid_raw.extend_from_slice(&solid_a);
    solid_raw.extend_from_slice(&solid_b);
    let solid_comp = zstd::bulk::compress(&solid_raw, 3).unwrap();

    // Build legacy v1 archive0 ("legacy.mpack").
    let mut mpack = vec![0u8; 32];
    mpack[0..4].copy_from_slice(b"MPAK");
    mpack[4..8].copy_from_slice(&1u32.to_le_bytes());
    mpack[8..10].copy_from_slice(&0u16.to_le_bytes());
    mpack[10..12].copy_from_slice(&1u16.to_le_bytes());

    let push_blob = |buf: &mut Vec<u8>, data: &[u8]| -> u64 {
        let off = buf.len() as u64;
        buf.extend_from_slice(data);
        while !buf.len().is_multiple_of(16) {
            buf.push(0);
        }
        off
    };

    let off_stored = push_blob(&mut mpack, &stored_data);
    let off_zlib = push_blob(&mut mpack, &zlib_comp);
    let off_zstd = push_blob(&mut mpack, &zstd_comp);
    let off_solid = push_blob(&mut mpack, &solid_comp);

    let mpack_path = tmp.path().join("legacy.mpack");
    fs::write(&mpack_path, &mpack).unwrap();

    // Build legacy v1 index ("legacy.mindex").
    let items: [(&str, u64, u64, u64, u8, u32); 5] = [
        ("a_stored.bin", off_stored, stored_data.len() as u64, stored_data.len() as u64, 0, crc32fast::hash(&stored_data)),
        ("b_zlib.txt", off_zlib, zlib_comp.len() as u64, zlib_plain.len() as u64, 1, crc32fast::hash(&zlib_plain)),
        ("c_zstd.txt", off_zstd, zstd_comp.len() as u64, zstd_plain.len() as u64, 2, crc32fast::hash(&zstd_plain)),
        ("d_solid_a.txt", 0, 0, solid_a.len() as u64, 3, crc32fast::hash(&solid_a)),
        ("e_solid_b.txt", solid_a.len() as u64, 0, solid_b.len() as u64, 3, crc32fast::hash(&solid_b)),
    ];

    let bucket_count = 16u32;
    let mut buckets = [0u32; 16];
    let mut records = Vec::new();
    let mut strings = Vec::new();
    for (i, (path, off, stored_sz, sz, comp, crc)) in items.iter().enumerate() {
        let h = hash_path(path);
        let mut slot = (h & 15) as usize;
        while buckets[slot] != 0 {
            slot = (slot + 1) & 15;
        }
        buckets[slot] = (i + 1) as u32;
        records.extend_from_slice(&h.to_le_bytes());
        records.extend_from_slice(&(strings.len() as u32).to_le_bytes());
        records.extend_from_slice(&(path.len() as u16).to_le_bytes());
        records.extend_from_slice(&0u16.to_le_bytes());
        records.extend_from_slice(&off.to_le_bytes());
        records.extend_from_slice(&stored_sz.to_le_bytes());
        records.extend_from_slice(&sz.to_le_bytes());
        records.push(*comp);
        records.extend_from_slice(&[0u8; 3]);
        records.extend_from_slice(&crc.to_le_bytes());
        strings.extend_from_slice(path.as_bytes());
    }

    let mut solid_table = Vec::new();
    solid_table.extend_from_slice(&0u16.to_le_bytes());
    solid_table.extend_from_slice(&0u16.to_le_bytes());
    solid_table.extend_from_slice(&crc32fast::hash(&solid_raw).to_le_bytes());
    solid_table.extend_from_slice(&off_solid.to_le_bytes());
    solid_table.extend_from_slice(&(solid_comp.len() as u64).to_le_bytes());
    solid_table.extend_from_slice(&(solid_raw.len() as u64).to_le_bytes());

    let mut idx = Vec::new();
    idx.extend_from_slice(b"MIDX");
    idx.extend_from_slice(&1u32.to_le_bytes());
    idx.extend_from_slice(&1u32.to_le_bytes());
    idx.extend_from_slice(&(items.len() as u32).to_le_bytes());
    idx.extend_from_slice(&bucket_count.to_le_bytes());
    idx.extend_from_slice(&1u32.to_le_bytes());
    idx.extend_from_slice(&(strings.len() as u64).to_le_bytes());
    for b in buckets {
        idx.extend_from_slice(&b.to_le_bytes());
    }
    idx.extend_from_slice(&records);
    idx.extend_from_slice(&strings);
    idx.extend_from_slice(&solid_table);
    fs::write(tmp.path().join("legacy.mindex"), &idx).unwrap();

    let reader = PackReader::open(&mpack_path).unwrap();
    assert_eq!(reader.version(), 1);
    assert_eq!(reader.read_by_path("a_stored.bin").unwrap(), stored_data);
    assert_eq!(reader.read_by_path("b_zlib.txt").unwrap(), zlib_plain);
    assert_eq!(reader.read_by_path("c_zstd.txt").unwrap(), zstd_plain);
    assert_eq!(reader.read_by_path("d_solid_a.txt").unwrap(), solid_a);
    assert_eq!(reader.read_by_path("e_solid_b.txt").unwrap(), solid_b);
    reader.verify_all().unwrap();
}

#[test]
fn rejects_hostile_index_even_with_forged_blake3_trailer() {
    let tmp = TempDir::new().unwrap();
    let mut writer = PackWriter::new();
    writer.add_bytes("a.txt", b"hello".to_vec());
    write_pack(&writer, tmp.path(), "hostile", &WriteOptions::default()).unwrap();

    let idx_path = index_path(tmp.path(), "hostile");
    let mpk_path = archive_path(tmp.path(), "hostile", 0);

    // Forge a valid BLAKE3 trailer over an index whose buckets are all occupied (no empty slot).
    let mut raw = fs::read(&idx_path).unwrap();
    let payload_len = raw.len() - 32;
    let bucket_count = u32::from_le_bytes(raw[16..20].try_into().unwrap()) as usize;
    for i in 0..bucket_count {
        let off = 64 + i * 4;
        raw[off..off + 4].copy_from_slice(&1u32.to_le_bytes());
    }
    let forged = *blake3::hash(&raw[..payload_len]).as_bytes();
    raw[payload_len..].copy_from_slice(&forged);
    fs::write(&idx_path, &raw).unwrap();

    assert!(matches!(
        open_pack(&mpk_path, None),
        Err(PackError::IntegrityError(_))
    ));

    // Forge a valid BLAKE3 trailer with wrapping strings_size + huge bucket_count.
    let mut raw2 = fs::read(&idx_path).unwrap();
    let huge_buckets: u32 = 1u32 << 31;
    let table_sz: u64 = u64::from(huge_buckets) * 4;
    let records_sz: u64 = 80;
    let wrapped_strings = (payload_len as u64)
        .wrapping_sub(64)
        .wrapping_sub(table_sz)
        .wrapping_sub(records_sz);
    raw2[16..20].copy_from_slice(&huge_buckets.to_le_bytes());
    raw2[24..32].copy_from_slice(&wrapped_strings.to_le_bytes());
    let forged2 = *blake3::hash(&raw2[..payload_len]).as_bytes();
    raw2[payload_len..].copy_from_slice(&forged2);
    fs::write(&idx_path, &raw2).unwrap();

    assert!(matches!(
        open_pack(&mpk_path, None),
        Err(PackError::IntegrityError(_))
    ));
}
