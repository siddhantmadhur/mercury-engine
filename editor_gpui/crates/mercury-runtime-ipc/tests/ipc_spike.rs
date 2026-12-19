// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Phase 0 end-to-end vertical-slice IPC spike integration tests against the
//! C++ `mercury_runtime_host` binary.
//!
//! Automatically discovers `mercury_runtime_host` from `MERCURY_RUNTIME_HOST_BIN`
//! or `<repo_root>/build/{release,debug,relwithdebinfo,}/bin/mercury_runtime_host`
//! (and `build/{release,}/mercury_runtime_host`). Skips cleanly if the binary
//! has not been built yet.

use mercury_runtime_ipc::{
    RuntimeSupervisor, SupervisorConfig, SurfaceKind, TransportKind,
};
use std::path::PathBuf;
use std::process::Command;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

fn discover_runtime_host_binary() -> Option<PathBuf> {
    if let Ok(path) = std::env::var("MERCURY_RUNTIME_HOST_BIN") {
        let p = PathBuf::from(path);
        if p.is_file() {
            return Some(p);
        }
    }

    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let repo_root = manifest_dir.ancestors().nth(3)?;
    let exe_suffix = std::env::consts::EXE_SUFFIX;
    let bin_name = format!("mercury_runtime_host{exe_suffix}");

    let candidates = [
        repo_root.join("build/release/bin").join(&bin_name),
        repo_root.join("build/release").join(&bin_name),
        repo_root.join("build/debug/bin").join(&bin_name),
        repo_root.join("build/debug").join(&bin_name),
        repo_root.join("build/relwithdebinfo/bin").join(&bin_name),
        repo_root.join("build/bin").join(&bin_name),
        repo_root.join("build").join(&bin_name),
    ];

    candidates.into_iter().find(|p| p.is_file())
}

#[test]
fn dump_engine_schema_exits_zero_with_valid_json() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!(
            "skipping dump_engine_schema_exits_zero_with_valid_json: mercury_runtime_host binary not found"
        );
        return;
    };

    let t0 = Instant::now();
    let output = Command::new(&bin)
        .arg("--dump-engine-schema")
        .output()
        .expect("failed to execute mercury_runtime_host --dump-engine-schema");
    let elapsed = t0.elapsed();

    assert!(
        output.status.success(),
        "--dump-engine-schema failed (status={:?}):\nstderr={}",
        output.status,
        String::from_utf8_lossy(&output.stderr)
    );
    let stdout = String::from_utf8(output.stdout).expect("stdout must be UTF-8");
    let parsed: serde_json::Value =
        serde_json::from_str(&stdout).expect("engine schema output must be valid JSON");
    assert!(
        parsed.is_object(),
        "expected JSON object from --dump-engine-schema"
    );
    eprintln!(
        "mercury_runtime_host --dump-engine-schema succeeded in {:?}",
        elapsed
    );
}

fn run_resize_and_frame_cycles(bin: PathBuf, transport: TransportKind) {
    let mut cfg = SupervisorConfig::new(bin);
    cfg.preferred_transport = transport;
    let mut sup = RuntimeSupervisor::spawn(cfg).expect("failed to spawn runtime host");
    assert_eq!(
        sup.active_transport(),
        Some(transport),
        "expected worker to negotiate {transport:?}, stderr={:?}",
        sup.stderr_tail()
    );

    let ping = sup.ping(0x1234_5678_9abc_def0).expect("Ping failed");
    assert_eq!(ping.nonce, 0x1234_5678_9abc_def0);

    let mut prev_checksum = 0u64;
    for i in 0..100u32 {
        let width = 64 + ((i * 13) % 256);
        let height = 48 + ((i * 17) % 192);
        let resized = sup
            .resize_surface(SurfaceKind::MainViewport, width, height, 1.0)
            .unwrap_or_else(|e| {
                panic!(
                    "ResizeSurface #{i} ({width}x{height}, {transport:?}) failed: {e}\nstderr={:?}",
                    sup.stderr_tail()
                )
            });
        assert_eq!(resized.slot_count, 3);
        assert!(resized.generation > 0);

        let frame = sup
            .render_test_frame(SurfaceKind::MainViewport, u64::from(i) + 1)
            .unwrap_or_else(|e| {
                panic!(
                    "RenderTestFrame #{i} ({transport:?}) failed: {e}\nstderr={:?}",
                    sup.stderr_tail()
                )
            });
        assert_eq!(frame.generation, resized.generation);
        assert_ne!(frame.checksum, 0, "expected non-zero pixel checksum");

        let readback = sup
            .read_slot_checksum(SurfaceKind::MainViewport, frame.generation, frame.slot)
            .unwrap_or_else(|| {
                panic!(
                    "missing mapped surface ring for gen={} slot={} ({transport:?})",
                    frame.generation, frame.slot
                )
            });
        assert_eq!(
            readback, frame.checksum,
            "checksum mismatch on cycle #{i} ({transport:?}): reader=0x{readback:016x} worker=0x{:016x}",
            frame.checksum
        );
        if i > 0 {
            assert_ne!(
                frame.checksum, prev_checksum,
                "expected distinct checksum across resize/seed cycles"
            );
        }
        prev_checksum = frame.checksum;
    }

    sup.shutdown();
}

#[test]
fn hundred_resize_cycles_shm_transport() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!(
            "skipping hundred_resize_cycles_shm_transport: mercury_runtime_host binary not found"
        );
        return;
    };
    run_resize_and_frame_cycles(bin, TransportKind::Shm);
}

#[cfg(target_os = "macos")]
#[test]
fn hundred_resize_cycles_macos_iosurface_transport() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!(
            "skipping hundred_resize_cycles_macos_iosurface_transport: mercury_runtime_host binary not found"
        );
        return;
    };
    run_resize_and_frame_cycles(bin, TransportKind::IoSurface);
}

#[cfg(unix)]
#[test]
fn sigkill_triggers_auto_respawn_and_frame_recovery_under_one_second() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!(
            "skipping sigkill_triggers_auto_respawn_and_frame_recovery_under_one_second: mercury_runtime_host binary not found"
        );
        return;
    };

    let cfg = SupervisorConfig::new(bin);
    let mut sup = RuntimeSupervisor::spawn(cfg).expect("failed to spawn runtime host");
    let first_pid = sup.worker_pid().expect("missing worker pid");

    let resync_count = Arc::new(Mutex::new(0u32));
    let resync_count_cb = Arc::clone(&resync_count);
    sup.set_resync_callback(move |session| {
        *resync_count_cb.lock().unwrap() += 1;
        session.resize_surface(SurfaceKind::MainViewport, 128, 96, 1.0)?;
        Ok(())
    });

    let initial_resize = sup
        .resize_surface(SurfaceKind::MainViewport, 128, 96, 1.0)
        .expect("initial ResizeSurface failed");
    let initial_frame = sup
        .render_test_frame(SurfaceKind::MainViewport, 100)
        .expect("initial RenderTestFrame failed");
    assert_eq!(
        sup.read_slot_checksum(
            SurfaceKind::MainViewport,
            initial_frame.generation,
            initial_frame.slot
        ),
        Some(initial_frame.checksum)
    );
    assert_eq!(initial_frame.generation, initial_resize.generation);

    // Hard-kill the worker with SIGKILL and measure end-to-end recovery time.
    let kill_time = Instant::now();
    let kill_rc = unsafe { libc::kill(first_pid as libc::pid_t, libc::SIGKILL) };
    assert_eq!(kill_rc, 0, "failed to SIGKILL worker pid {first_pid}");

    // Render a new frame: supervisor must detect the dead worker, respawn it,
    // run the resync callback to reallocate the surface, and render a verified frame.
    let recovered_frame = sup
        .render_test_frame(SurfaceKind::MainViewport, 200)
        .expect("RenderTestFrame after SIGKILL failed");
    let recovery_elapsed = kill_time.elapsed();

    let new_pid = sup.worker_pid().expect("missing respawned worker pid");
    assert_ne!(new_pid, first_pid, "expected a fresh worker PID after SIGKILL");
    assert_eq!(sup.respawn_count(), 1);
    assert_eq!(*resync_count.lock().unwrap(), 1);
    assert_ne!(recovered_frame.checksum, 0);
    assert_eq!(
        sup.read_slot_checksum(
            SurfaceKind::MainViewport,
            recovered_frame.generation,
            recovered_frame.slot
        ),
        Some(recovered_frame.checksum)
    );
    assert!(
        recovery_elapsed < Duration::from_secs(1),
        "SIGKILL recovery took {:?}, expected < 1s",
        recovery_elapsed
    );

    eprintln!(
        "SIGKILL recovered pid {first_pid} -> {new_pid} with verified frame in {:?}",
        recovery_elapsed
    );
    sup.shutdown();
}
