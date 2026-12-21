// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tests for PlaySession, PlayLogBuffer (`StreamPlayLogs` cursor), live input validation,
//! Play/Hot-Reload/Live-Override IPC protocol, `hot_reload_script` trust gate, and
//! `test_gameplay` assertion evaluation.

use std::collections::BTreeMap;
use std::fs;
use std::path::PathBuf;
use std::sync::Mutex;
use std::time::Duration;

static PLAYER_ENV_LOCK: Mutex<()> = Mutex::new(());

use mercury_build::{
    AssertionSpec, AssetCopySpec, BuildStage, HotReloadScriptRequest, LiveOverridesAction,
    LogLevel, LogSource, PlayLogBuffer, PlaySession, PlayStartOptions, PlayState, PlayStepRequest,
    ProjectFile, ProjectTrust, classify_build_failure_stage, create_project, evaluate_assertion,
    resolve_json_path, run_extra_asset_copies, run_pre_build_commands, validate_live_input_line,
};
use serde_json::json;
use tempfile::TempDir;

#[test]
fn play_log_buffer_cursor_pagination_and_level_filtering() {
    let buf = PlayLogBuffer::default();
    let c0 = buf.latest_cursor();
    assert_eq!(c0, 1);

    buf.info(LogSource::Editor, "editor noise");
    buf.info(LogSource::Build, "configuring");
    buf.warn(LogSource::Build, "minor warning");
    buf.error(LogSource::Game, "null deref");
    buf.info(LogSource::Game, "frame 1");

    // Without cursor, returns only Build + Game entries.
    let page = buf.read_play_logs(None, None, 200);
    assert_eq!(page.entries.len(), 4);
    assert!(!page.truncated);
    assert_eq!(page.entries[0].text, "configuring");
    assert_eq!(page.entries[3].text, "frame 1");

    // With cursor + limit=2, paginates cleanly via next_cursor.
    let p1 = buf.read_play_logs(Some(c0), None, 2);
    assert_eq!(p1.entries.len(), 2);
    assert!(p1.truncated);
    assert_eq!(p1.entries[0].text, "configuring");
    assert_eq!(p1.entries[1].text, "minor warning");

    let p2 = buf.read_play_logs(Some(p1.next_cursor), None, 10);
    assert_eq!(p2.entries.len(), 2);
    assert!(!p2.truncated);
    assert_eq!(p2.entries[0].text, "null deref");
    assert_eq!(p2.entries[1].text, "frame 1");

    // Level filtering.
    let errs = buf.read_play_logs(None, Some(&[LogLevel::Error]), 200);
    assert_eq!(errs.entries.len(), 1);
    assert_eq!(errs.entries[0].text, "null deref");
}

#[test]
fn validate_live_input_line_accepts_input_and_rejects_control() {
    assert!(validate_live_input_line("tap Space").is_ok());
    assert!(validate_live_input_line("look 12.5 -4").is_ok());
    assert!(validate_live_input_line("pad button a tap").is_ok());
    assert!(validate_live_input_line("release_all").is_ok());

    assert!(validate_live_input_line("").is_err());
    assert!(validate_live_input_line("tap Space\nquit").is_err());
    assert!(validate_live_input_line("dump foo.json").is_err());
    assert!(validate_live_input_line("pause").is_err());
    assert!(validate_live_input_line("hot_reload_req foo").is_err());
}

#[test]
fn resolve_json_path_and_evaluate_assertion_work() {
    let dump = json!({
        "nodes": [
            {
                "name": "Player",
                "path": "Root/Player",
                "transform": {
                    "position": [1.5, 2.0, -3.25]
                },
                "components": {
                    "Health": {
                        "hp": 75,
                        "tags": ["alive", "hero"],
                        "label": "Knight"
                    }
                }
            }
        ]
    });

    assert_eq!(
        resolve_json_path(&dump["nodes"][0]["transform"], "position.x"),
        Some(&json!(1.5))
    );
    assert_eq!(
        resolve_json_path(&dump["nodes"][0]["transform"], "position[2]"),
        Some(&json!(-3.25))
    );

    let mut dumps = BTreeMap::new();
    dumps.insert(30, dump);

    let check = |spec: AssertionSpec| {
        evaluate_assertion(&spec, &dumps)["passed"]
            .as_bool()
            .unwrap()
    };

    assert!(check(AssertionSpec {
        at_frame: 30,
        node: "Player".into(),
        component: String::new(),
        field: String::new(),
        op: "exists".into(),
        expected: json!(null),
        tolerance: 1e-3,
    }));
    assert!(check(AssertionSpec {
        at_frame: 30,
        node: "Ghost".into(),
        component: String::new(),
        field: String::new(),
        op: "not_exists".into(),
        expected: json!(null),
        tolerance: 1e-3,
    }));
    assert!(check(AssertionSpec {
        at_frame: 30,
        node: "Player".into(),
        component: "Transform".into(),
        field: "position.y".into(),
        op: "approx".into(),
        expected: json!(2.0005),
        tolerance: 1e-2,
    }));
    assert!(check(AssertionSpec {
        at_frame: 30,
        node: "Root/Player".into(),
        component: "Health".into(),
        field: "hp".into(),
        op: "gt".into(),
        expected: json!(50),
        tolerance: 1e-3,
    }));
    assert!(check(AssertionSpec {
        at_frame: 30,
        node: "Player".into(),
        component: "Health".into(),
        field: "tags".into(),
        op: "contains".into(),
        expected: json!("hero"),
        tolerance: 1e-3,
    }));
    assert!(check(AssertionSpec {
        at_frame: 30,
        node: "Player".into(),
        component: "Health".into(),
        field: "label".into(),
        op: "contains".into(),
        expected: json!("igh"),
        tolerance: 1e-3,
    }));
}

#[test]
fn hot_reload_script_enforces_project_trust() {
    let tmp = TempDir::new().unwrap();
    let project = ProjectFile::create(tmp.path().join("game.mproj"), "Game", 2);
    let trust = ProjectTrust::with_config_dir(tmp.path().join("cfg"));
    let mut session = PlaySession::new(PlayLogBuffer::default());
    let err = session
        .hot_reload_script(&project, &trust, &HotReloadScriptRequest::default())
        .unwrap_err();
    assert!(err.contains("not trusted"), "{err}");
}

#[cfg(unix)]
#[test]
fn mock_player_end_to_end_play_hot_reload_and_live_override_ipc() {
    use std::os::unix::fs::PermissionsExt;

    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "MockPlay", false).unwrap();
    let root = mproj.parent().unwrap();
    let project = ProjectFile::load(&mproj).unwrap();

    // Create a tiny shell-based mock mercury_player that handles --dump-schema and
    // stdin IPC commands (pause, resume, dump, capture, step_req, hot_reload_req).
    let mock_player: PathBuf = tmp.path().join("mock_mercury_player");
    let script = r#"#!/usr/bin/env sh
if [ "$2" = "--dump-schema" ]; then
  printf '[mschema]\nformat = 2\n' > "$3"
  exit 0
fi
if [ -n "$MERCURY_STATUS_FILE" ]; then
  printf '{"frames":42,"paused":false,"hot_reload":{"enabled":true,"reloads":1}}\n' > "$MERCURY_STATUS_FILE"
fi
echo "mock_player started hot_reload=$MERCURY_HOT_RELOAD"
while IFS= read -r line; do
  case "$line" in
    pause)
      if [ -n "$MERCURY_STATUS_FILE" ]; then
        printf '{"frames":42,"paused":true,"hot_reload":{"enabled":true,"reloads":1}}\n' > "$MERCURY_STATUS_FILE"
      fi
      ;;
    resume)
      if [ -n "$MERCURY_STATUS_FILE" ]; then
        printf '{"frames":43,"paused":false,"hot_reload":{"enabled":true,"reloads":1}}\n' > "$MERCURY_STATUS_FILE"
      fi
      ;;
    dump\ *)
      out_rel=$(printf '%s' "$line" | awk '{print $2}')
      printf '{"nodes":[{"name":"Camera","path":"MockPlay/Camera"}],"errors":[]}\n' > "$out_rel"
      ;;
    capture\ *)
      out_rel=$(printf '%s' "$line" | awk '{print $2}')
      printf 'PNGDATA' > "$out_rel"
      ;;
    step_req\ *)
      req_rel=$(printf '%s' "$line" | awk '{print $2}')
      res_rel=$(sed -n 's/.*"response_path":"\([^"]*\)".*/\1/p' "$req_rel")
      printf '{"ok":true,"frames_advanced":3,"capture":{"path":".mercury/tmp/s.png","bytes":7,"width":640,"height":360}}\n' > "$res_rel"
      ;;
    hot_reload_req\ *)
      req_rel=$(printf '%s' "$line" | awk '{print $2}')
      res_rel=$(sed -n 's/.*"response_path":"\([^"]*\)".*/\1/p' "$req_rel")
      printf '{"ok":true,"echo_req":"%s"}\n' "$req_rel" > "$res_rel"
      ;;
  esac
done
"#;
    fs::write(&mock_player, script).unwrap();
    fs::set_permissions(&mock_player, fs::Permissions::from_mode(0o755)).unwrap();

    // Point PlaySession at our mock player via MERCURY_PLAYER_PATH.
    let _env_guard = PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    // SAFETY: serialized by PLAYER_ENV_LOCK and restored before returning.
    unsafe {
        std::env::set_var("MERCURY_PLAYER_PATH", &mock_player);
    }

    let trust = ProjectTrust::with_config_dir(tmp.path().join("cfg"));
    let mut session = PlaySession::new(PlayLogBuffer::default());

    // 1. Data-only build works without a trust decision and writes scripts.mschema.
    assert!(!trust.has_project_trust_decision(root));
    session.build(&project, &trust);
    let deadline = std::time::Instant::now() + Duration::from_secs(10);
    while session.is_busy() && std::time::Instant::now() < deadline {
        session.update();
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(!session.is_busy());
    assert!(session.last_build_succeeded());
    assert!(session.take_schema_updated());
    assert!(root.join(".mercury/scripts.mschema").is_file());
    assert!(root.join(".mercury/cooked/desktop/manifest.json").is_file());

    // 2. Play session launches with MERCURY_HOT_RELOAD=1 and answers full IPC protocol.
    let mut opts = PlayStartOptions::for_map("res://Content/Maps/main.mmap");
    opts.watch_hot_reload = false; // keep deterministic in unit test
    session.play(&project, &trust, opts);
    let deadline = std::time::Instant::now() + Duration::from_secs(10);
    while session.state() != PlayState::Running && std::time::Instant::now() < deadline {
        session.update();
        std::thread::sleep(Duration::from_millis(10));
    }
    assert_eq!(session.state(), PlayState::Running);

    // Wait briefly for mock player to write play_status.json.
    for _ in 0..40 {
        session.update();
        if session.status_path().is_file() {
            break;
        }
        std::thread::sleep(Duration::from_millis(15));
    }

    let status = session.play_status(Some(&project));
    assert_eq!(status["state"], "running");
    assert_eq!(status["frames"], 42);

    let hr_status = session.hot_reload_status();
    assert_eq!(hr_status["running"], true);
    assert_eq!(hr_status["hot_reload"]["enabled"], true);

    assert_eq!(session.play_pause().unwrap()["paused"], true);
    assert_eq!(session.play_resume(true).unwrap()["paused"], false);
    assert_eq!(
        session
            .play_input(&["tap Space".to_string()], true)
            .unwrap()["sent"],
        1
    );

    let dump = session.play_dump(&[], Duration::from_secs(5)).unwrap();
    assert_eq!(dump["ok"], true);
    assert_eq!(dump["nodes"][0]["name"], "Camera");

    let cap = session.play_capture(640, 360, Duration::from_secs(5)).unwrap();
    assert_eq!(cap["ok"], true);
    assert_eq!(cap["bytes"], 7);

    let step = session
        .play_step(&PlayStepRequest {
            frames: 3,
            ..Default::default()
        })
        .unwrap();
    assert_eq!(step["ok"], true);
    assert_eq!(step["frames_advanced"], 3);

    let hr_asset = session.hot_reload_asset("res://Content/Materials/default.masset").unwrap();
    assert_eq!(hr_asset["ok"], true);

    let live_get = session.live_get_property("Camera", "Transform", "position").unwrap();
    assert_eq!(live_get["ok"], true);
    let live_set = session
        .live_set_property("Camera", "Transform", "position", json!([1, 2, 3]))
        .unwrap();
    assert_eq!(live_set["ok"], true);
    let live_mat = session
        .live_set_material("res://Content/Materials/default.masset", "roughness", json!(0.4), false)
        .unwrap();
    assert_eq!(live_mat["ok"], true);
    let live_ovr = session.live_overrides(LiveOverridesAction::List).unwrap();
    assert_eq!(live_ovr["ok"], true);

    session.stop();
    assert_eq!(session.state(), PlayState::Idle);

    unsafe {
        std::env::remove_var("MERCURY_PLAYER_PATH");
    }
}

#[test]
fn process_output_classifies_pdebug_error_and_warn_lines() {
    let buf = PlayLogBuffer::default();
    buf.add_process_output(
        LogSource::Build,
        "[ERROR] 2026-12-20 00:00:00 Could not open project".to_string(),
    );
    buf.add_process_output(
        LogSource::Build,
        "[WARN] 2026-12-20 00:00:00 Deprecated option".to_string(),
    );
    buf.add_process_output(
        LogSource::Build,
        "[INFO] 2026-12-20 00:00:00 Ready".to_string(),
    );

    let snap = buf.snapshot();
    assert_eq!(snap.len(), 3);
    assert_eq!(snap[0].level, LogLevel::Error);
    assert_eq!(snap[1].level, LogLevel::Warning);
    assert_eq!(snap[2].level, LogLevel::Info);
}

#[cfg(unix)]
#[test]
fn play_session_cook_continues_past_broken_asset_and_writes_parseable_schema() {
    use mercury_schema::SchemaRegistry;
    use std::os::unix::fs::PermissionsExt;

    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "PartialCook", false).unwrap();
    let root = mproj.parent().unwrap();

    // Plant a malformed map that sorts ahead of `<name>.mproj`; cooking must
    // still continue (`continue_on_error = true`) so `.mproj.mbin` and
    // `manifest.json` are written and schema dump succeeds.
    fs::write(
        root.join("Content/Maps/aaa_broken.mmap"),
        "not valid toml = [[[\n",
    )
    .unwrap();

    let project = ProjectFile::load(&mproj).unwrap();
    let mock_player: PathBuf = tmp.path().join("mock_schema_player");
    let script = r#"#!/usr/bin/env sh
if [ "$2" = "--dump-schema" ]; then
  cat > "$3" <<'EOF'
[mschema]
format = 2
editor_version = "1.0.0"

[[field]]
name = "speed"
script = "HeroController"
[field.props]
default = 7.5
tooltip = "Run speed"

[[script]]
name = "HeroController"
EOF
  exit 0
fi
exit 0
"#;
    fs::write(&mock_player, script).unwrap();
    fs::set_permissions(&mock_player, fs::Permissions::from_mode(0o755)).unwrap();

    let _env_guard = PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    unsafe {
        std::env::set_var("MERCURY_PLAYER_PATH", &mock_player);
    }

    let trust = ProjectTrust::with_config_dir(tmp.path().join("cfg"));
    let mut session = PlaySession::new(PlayLogBuffer::default());
    session.build(&project, &trust);

    let deadline = std::time::Instant::now() + Duration::from_secs(10);
    while session.is_busy() && std::time::Instant::now() < deadline {
        session.update();
        std::thread::sleep(Duration::from_millis(10));
    }

    unsafe {
        std::env::remove_var("MERCURY_PLAYER_PATH");
    }

    assert!(!session.is_busy());
    assert!(session.last_build_succeeded());
    let cooked_mproj = root.join(".mercury/cooked/desktop/PartialCook.mproj.mbin");
    assert!(
        cooked_mproj.is_file(),
        "expected .mproj.mbin to be cooked despite unrelated broken asset"
    );
    let schema_path = root.join(".mercury/scripts.mschema");
    assert!(schema_path.is_file());

    let mut reg = SchemaRegistry::new();
    reg.merge_scripts_mschema(&schema_path)
        .expect("scripts.mschema should parse cleanly");
    let comp = reg
        .find_component("HeroController")
        .expect("HeroController script registered");
    assert!(comp.is_script);
    assert_eq!(comp.fields.len(), 1);
    assert_eq!(comp.fields[0].name, "speed");
}

#[test]
fn real_player_dump_schema_parses_cleanly_on_uncooked_project() {
    use mercury_schema::SchemaRegistry;

    let _env_guard = PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    let Some(player) = PlaySession::player_path() else {
        // Skip only if no real mercury_player binary has been built yet.
        return;
    };
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "UncookedRealPlayer", false).unwrap();
    let root = mproj.parent().unwrap();
    let schema_path = root.join(".mercury/scripts.mschema");
    assert!(!root.join(".mercury/cooked").exists());

    let mut lines = Vec::new();
    mercury_build::cmake_build::dump_script_schema(
        &player,
        &mproj,
        &schema_path,
        root,
        Duration::from_secs(15),
        None,
        |line| lines.push(line),
    )
    .unwrap_or_else(|e| panic!("real mercury_player --dump-schema failed: {e}\n{}", lines.join("\n")));

    assert!(schema_path.is_file());
    let text = fs::read_to_string(&schema_path).unwrap();
    assert!(text.contains("[mschema]"), "{text}");

    let mut reg = SchemaRegistry::new();
    reg.merge_scripts_mschema(&schema_path)
        .expect("SchemaRegistry must parse real mercury_player --dump-schema output");
}

#[test]
fn dev_build_dir_prefers_running_exe_preset_over_stale_debug_dir() {
    let tmp = TempDir::new().unwrap();
    let engine = tmp.path().join("engine");
    let debug_dir = engine.join("build/debug");
    let release_dir = engine.join("build/release");
    fs::create_dir_all(debug_dir.join("dev-sdk")).unwrap();
    fs::create_dir_all(debug_dir.join("lib")).unwrap();
    fs::create_dir_all(release_dir.join("dev-sdk")).unwrap();
    fs::create_dir_all(release_dir.join("lib")).unwrap();
    fs::create_dir_all(release_dir.join("bin")).unwrap();

    fs::write(debug_dir.join("dev-sdk/MercuryConfig.cmake"), "# debug\n").unwrap();
    fs::write(debug_dir.join("lib/libmercury.a"), b"old").unwrap();
    // Sleep briefly so release/lib/libmercury.a has a strictly newer mtime.
    std::thread::sleep(Duration::from_millis(20));
    fs::write(release_dir.join("dev-sdk/MercuryConfig.cmake"), "# release\n").unwrap();
    fs::write(release_dir.join("lib/libmercury.a"), b"new").unwrap();

    // 1. Running from build/release/bin MUST select build/release (never stale build/debug).
    let detected = mercury_build::fs_util::detect_dev_build_dir_from(
        &release_dir.join("bin"),
        &engine,
    );
    assert_eq!(detected.as_deref(), Some(release_dir.as_path()));

    // 2. Running outside build/ (e.g. cargo test in editor/target/debug/deps) selects the
    //    most recently built preset (build/release), not stale build/debug.
    let outside = engine.join("editor/target/debug/deps");
    fs::create_dir_all(&outside).unwrap();
    let detected_fallback =
        mercury_build::fs_util::detect_dev_build_dir_from(&outside, &engine);
    assert_eq!(detected_fallback.as_deref(), Some(release_dir.as_path()));
}

#[cfg(unix)]
#[test]
fn play_session_cooks_asynchronously_without_blocking_and_cancels_cleanly() {
    use std::os::unix::fs::PermissionsExt;

    let _env_guard = PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "AsyncPlayCook", false).unwrap();
    let root = mproj.parent().unwrap();
    let project = ProjectFile::load(&mproj).unwrap();

    // Plant multiple material assets so cooking runs real work on the background thread.
    let assets_dir = root.join("Content/Assets");
    fs::create_dir_all(&assets_dir).unwrap();
    for i in 0..16 {
        fs::write(
            assets_dir.join(format!("mat_{i}.masset")),
            "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\ncolor = { color = [0.5, 0.6, 0.7, 1.0] }\n",
        )
        .unwrap();
    }

    let mock_player = tmp.path().join("mock_async_player.sh");
    let script = r#"#!/bin/sh
if [ "$2" = "--dump-schema" ]; then
  printf '[mschema]\nformat = 1\n' > "$3"
  exit 0
fi
exit 0
"#;
    fs::write(&mock_player, script).unwrap();
    fs::set_permissions(&mock_player, fs::Permissions::from_mode(0o755)).unwrap();

    let prev = std::env::var_os("MERCURY_PLAYER_PATH");
    // SAFETY: serialized by PLAYER_ENV_LOCK and restored below.
    unsafe {
        std::env::set_var("MERCURY_PLAYER_PATH", &mock_player);
    }

    let trust = ProjectTrust::with_config_dir(tmp.path().join("cfg"));
    let mut session = PlaySession::new(PlayLogBuffer::default());

    // 1. build() must return immediately in PlayState::Cooking without blocking caller.
    let t0 = std::time::Instant::now();
    session.build(&project, &trust);
    let call_elapsed = t0.elapsed();
    assert_eq!(
        session.state(),
        PlayState::Cooking,
        "build() must transition to async PlayState::Cooking immediately"
    );
    assert!(
        call_elapsed < Duration::from_millis(200),
        "build() must not block caller while cooking (took {call_elapsed:?})"
    );

    // 2. Cancelling while in PlayState::Cooking transitions cleanly to Idle.
    session.stop();
    assert_eq!(session.state(), PlayState::Idle);
    assert!(!session.is_busy());

    // 3. Running build() again and polling update() completes cooking + schema dump.
    session.build(&project, &trust);
    assert_eq!(session.state(), PlayState::Cooking);
    let deadline = std::time::Instant::now() + Duration::from_secs(15);
    while session.is_busy() && std::time::Instant::now() < deadline {
        session.update();
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(!session.is_busy());
    assert!(session.last_build_succeeded());
    assert!(root.join(".mercury/cooked/desktop/manifest.json").is_file());
    assert!(root.join(".mercury/scripts.mschema").is_file());

    // SAFETY: serialized by PLAYER_ENV_LOCK.
    unsafe {
        if let Some(v) = prev {
            std::env::set_var("MERCURY_PLAYER_PATH", v);
        } else {
            std::env::remove_var("MERCURY_PLAYER_PATH");
        }
    }
}

#[test]
fn play_start_options_wait_contract_defaults_and_overrides() {
    let mut opts = PlayStartOptions::for_map("res://Content/Maps/main.mmap");
    assert!(!opts.effective_wait(), "default paused=false -> wait=false");
    assert_eq!(opts.effective_timeout(), Duration::from_secs(120));

    opts.start_paused = true;
    assert!(opts.effective_wait(), "paused=true with wait=None -> wait=true");

    opts.wait = Some(false);
    assert!(!opts.effective_wait(), "explicit wait=false overrides paused=true");

    opts.start_paused = false;
    opts.wait = Some(true);
    opts.timeout_s = Some(45);
    assert!(opts.effective_wait(), "explicit wait=true overrides paused=false");
    assert_eq!(opts.effective_timeout(), Duration::from_secs(45));
}

#[test]
fn classify_build_failure_stage_distinguishes_compile_and_link() {
    assert_eq!(
        classify_build_failure_stage(&[
            "Source/player.cc:14:9: error: use of undeclared identifier 'foo'".to_string(),
        ]),
        BuildStage::Compile
    );
    assert_eq!(
        classify_build_failure_stage(&[
            "[2/2] Linking CXX executable bin/game".to_string(),
            "Undefined symbols for architecture arm64:".to_string(),
            "ld: symbol(s) not found for architecture arm64".to_string(),
        ]),
        BuildStage::Link
    );
    assert_eq!(
        classify_build_failure_stage(&[
            "collect2: error: ld returned 1 exit status".to_string(),
        ]),
        BuildStage::Link
    );
}

#[test]
fn mproj_pre_build_commands_os_overrides_and_extra_asset_copies_round_trip() {
    let tmp = TempDir::new().unwrap();
    let mproj = tmp.path().join("hooks.mproj");
    fs::write(
        &mproj,
        r#"[project]
format = 2
[project.props]
name = "Hooks"
layout_version = 2

[[build]]
[build.props]
pre_build_commands = [["cmake", "--build", "native"]]
pre_build_commands_macos = [["/usr/bin/true", "mac"]]
pre_build_commands_linux = [["/bin/true", "lin"]]
pre_build_commands_windows = [["cmd.exe", "/c", "echo"]]
extra_asset_copies = [
  { src = "native/a.bin", dst = "Content/Assets/a.bin" },
  "native/b.bin:Content/Assets/b.bin"
]
"#,
    )
    .unwrap();

    let proj = ProjectFile::load(&mproj).unwrap();
    assert_eq!(
        proj.effective_pre_build_commands_for_os("macos"),
        vec![vec!["/usr/bin/true".to_string(), "mac".to_string()]]
    );
    assert_eq!(
        proj.effective_pre_build_commands_for_os("linux"),
        vec![vec!["/bin/true".to_string(), "lin".to_string()]]
    );
    assert_eq!(
        proj.effective_pre_build_commands_for_os("windows"),
        vec![vec!["cmd.exe".to_string(), "/c".to_string(), "echo".to_string()]]
    );
    assert_eq!(
        proj.extra_asset_copies(),
        vec![
            AssetCopySpec {
                src: "native/a.bin".into(),
                dst: "Content/Assets/a.bin".into(),
            },
            AssetCopySpec {
                src: "native/b.bin".into(),
                dst: "Content/Assets/b.bin".into(),
            },
        ]
    );

    // Save and reload preserves both pre_build_commands and extra_asset_copies.
    proj.save().unwrap();
    let reloaded = ProjectFile::load(&mproj).unwrap();
    assert_eq!(reloaded.extra_asset_copies(), proj.extra_asset_copies());
    assert_eq!(reloaded.pre_build_commands(), proj.pre_build_commands());
}

#[cfg(unix)]
#[test]
fn pre_build_commands_trust_gate_no_shell_and_extra_asset_copies_security() {
    use std::os::unix::fs::{PermissionsExt, symlink};

    let _env_guard = PLAYER_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "HookPlay", false).unwrap();
    let root = mproj.parent().unwrap().to_path_buf();

    // Helper script inside project that writes its cwd + literal argv to a file.
    let helper = root.join("tools/gen_asset.sh");
    fs::create_dir_all(helper.parent().unwrap()).unwrap();
    fs::write(
        &helper,
        "#!/bin/sh\npwd > native_out/cwd.txt\nprintf '%s' \"$1\" > native_out/arg1.txt\n",
    )
    .unwrap();
    fs::set_permissions(&helper, fs::Permissions::from_mode(0o755)).unwrap();
    fs::create_dir_all(root.join("native_out")).unwrap();

    // Write project with pre_build_commands containing shell metacharacters in argv[1]
    // and extra_asset_copies copying the generated file into Content/Assets/.
    let mut project = ProjectFile::load(&mproj).unwrap();
    assert!(project.set_pre_build_commands(&[vec![
        helper.to_string_lossy().into_owned(),
        "literal;touch_should_not_run".to_string(),
    ]]));
    assert!(project.set_extra_asset_copies(&[AssetCopySpec {
        src: "native_out/arg1.txt".to_string(),
        dst: "Content/Assets/generated.txt".to_string(),
    }]));
    project.save().unwrap();
    let project = ProjectFile::load(&mproj).unwrap();

    let mock_player = tmp.path().join("mock_hook_player.sh");
    fs::write(
        &mock_player,
        "#!/bin/sh\nif [ \"$2\" = \"--dump-schema\" ]; then printf '[mschema]\\nformat = 2\\n' > \"$3\"; exit 0; fi\nexit 0\n",
    )
    .unwrap();
    fs::set_permissions(&mock_player, fs::Permissions::from_mode(0o755)).unwrap();

    let prev = std::env::var_os("MERCURY_PLAYER_PATH");
    // SAFETY: serialized by PLAYER_ENV_LOCK.
    unsafe {
        std::env::set_var("MERCURY_PLAYER_PATH", &mock_player);
    }

    let trust = ProjectTrust::with_config_dir(tmp.path().join("cfg"));
    let mut session = PlaySession::new(PlayLogBuffer::default());

    // 1. Untrusted project MUST fail fast at BuildStage::PreBuild and NOT execute command.
    session.build(&project, &trust);
    assert!(!session.is_busy());
    assert!(!session.last_build_succeeded());
    assert_eq!(session.last_failed_stage(), Some(BuildStage::PreBuild));
    assert!(
        session
            .last_error()
            .unwrap_or("")
            .contains("not trusted"),
        "expected untrusted error, got {:?}",
        session.last_error()
    );
    assert!(!root.join("native_out/arg1.txt").exists());

    // Direct helper also enforces trust gate.
    let err = run_pre_build_commands(
        &root,
        &project.effective_pre_build_commands(),
        &trust,
        false,
        None,
        None,
        |_| {},
    )
    .unwrap_err();
    assert!(err.contains("not trusted"), "{err}");

    // 2. skip_pre_build = true skips pre_build_commands without executing them.
    assert!(run_pre_build_commands(
        &root,
        &project.effective_pre_build_commands(),
        &trust,
        true,
        None,
        None,
        |_| {},
    )
    .is_ok());

    // 3. Trust the project -> PlaySession runs pre_build_commands (in project_root, NO shell!)
    //    and then extra_asset_copies BEFORE cooking!
    trust.set_project_trusted(&root, true);
    session.build(&project, &trust);
    assert_eq!(session.state(), PlayState::PreBuild);

    let deadline = std::time::Instant::now() + Duration::from_secs(10);
    while session.is_busy() && std::time::Instant::now() < deadline {
        session.update();
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(!session.is_busy());
    assert!(session.last_build_succeeded(), "err={:?}", session.last_error());

    // Verify no shell interpretation happened and extra_asset_copies copied the generated file.
    let copied = fs::read_to_string(root.join("Content/Assets/generated.txt")).unwrap();
    assert_eq!(copied, "literal;touch_should_not_run");
    let ran_cwd = fs::read_to_string(root.join("native_out/cwd.txt")).unwrap();
    assert_eq!(
        fs::canonicalize(ran_cwd.trim()).unwrap(),
        fs::canonicalize(&root).unwrap()
    );

    // 4. extra_asset_copies security: reject absolute paths, .. traversal, and symlink escapes.
    let outside = TempDir::new().unwrap();
    let secret = outside.path().join("secret.txt");
    fs::write(&secret, "top-secret").unwrap();
    symlink(&secret, root.join("native_out/sym_leak.txt")).unwrap();
    symlink(outside.path(), root.join("native_out/sym_dir")).unwrap();

    assert!(run_extra_asset_copies(
        &root,
        &[AssetCopySpec {
            src: "/etc/hosts".into(),
            dst: "Content/Assets/x.txt".into(),
        }]
    )
    .is_err());
    assert!(run_extra_asset_copies(
        &root,
        &[AssetCopySpec {
            src: "../escape.txt".into(),
            dst: "Content/Assets/x.txt".into(),
        }]
    )
    .is_err());
    assert!(run_extra_asset_copies(
        &root,
        &[AssetCopySpec {
            src: "native_out/arg1.txt".into(),
            dst: "../escape_out.txt".into(),
        }]
    )
    .is_err());
    assert!(run_extra_asset_copies(
        &root,
        &[AssetCopySpec {
            src: "native_out/sym_leak.txt".into(),
            dst: "Content/Assets/leak.txt".into(),
        }]
    )
    .is_err());
    assert!(run_extra_asset_copies(
        &root,
        &[AssetCopySpec {
            src: "native_out/arg1.txt".into(),
            dst: "native_out/sym_dir/pwned.txt".into(),
        }]
    )
    .is_err());
    assert!(!outside.path().join("pwned.txt").exists());

    // SAFETY: serialized by PLAYER_ENV_LOCK.
    unsafe {
        if let Some(v) = prev {
            std::env::set_var("MERCURY_PLAYER_PATH", v);
        } else {
            std::env::remove_var("MERCURY_PLAYER_PATH");
        }
    }
}
