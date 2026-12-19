// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 port of `tests/editor_version_test.cc` plus SemVer & Updater unit tests.

use mercury_build::{
    EditorVersionInfo, SemVer, UpdaterSettings, UpdaterState, about_snapshot,
    compiled_build_type, compiled_git_commit, compiled_version_string, compiled_version_tag,
    format_editor_version_clipboard_text, format_editor_version_display, get_editor_version_info,
    get_third_party_credits, is_update_available, load_state, parse_iso8601_utc, should_auto_check,
};
use tempfile::TempDir;

#[test]
fn reads_compiled_version_info() {
    let info = get_editor_version_info();
    assert_eq!(info.version, compiled_version_string());
    assert_eq!(info.tag, compiled_version_tag());
    assert_eq!(info.commit, compiled_git_commit());
    assert_eq!(info.build_type, compiled_build_type());
    assert!(!info.version.is_empty());
    assert!(!info.build_type.is_empty());

    let about = about_snapshot();
    assert_eq!(about.version, info.version);
    assert_eq!(about.license, "Mozilla Public License 2.0");
    assert!(!about.credits.is_empty());
}

#[test]
fn formats_tagged_and_dev_versions() {
    let release_tag = EditorVersionInfo {
        version: "1.0".into(),
        tag: "release/1.0".into(),
        commit: "abc1234".into(),
        build_type: "Release".into(),
    };
    assert_eq!(
        format_editor_version_display(&release_tag),
        "Version 1.0 (release/1.0)"
    );
    let clip = format_editor_version_clipboard_text(&release_tag);
    assert!(clip.contains("Mercury Editor 1.0"));
    assert!(clip.contains("Release Tag: release/1.0"));
    assert!(clip.contains("Build: Release"));
    assert!(clip.contains("Commit: abc1234"));

    let rc_tag = EditorVersionInfo {
        version: "1.0-rc.1".into(),
        tag: "1.0-rc.1".into(),
        commit: "def5678".into(),
        build_type: "Release".into(),
    };
    assert_eq!(format_editor_version_display(&rc_tag), "Version 1.0-rc.1");

    let dev_build = EditorVersionInfo {
        version: "1.0.0-dev".into(),
        tag: String::new(),
        commit: "1234567".into(),
        build_type: "Debug".into(),
    };
    assert_eq!(format_editor_version_display(&dev_build), "Version 1.0.0-dev");
    assert!(!format_editor_version_clipboard_text(&dev_build).contains("Release Tag:"));
}

#[test]
fn includes_required_third_party_credits() {
    let credits = get_third_party_credits();
    assert!(!credits.is_empty());
    for expected in [
        "BGFX / bx / bimg",
        "EnTT",
        "Jolt Physics",
        "Assimp",
        "GPUI & gpui-component",
    ] {
        let found = credits.iter().find(|c| c.name == expected);
        let credit = found.unwrap_or_else(|| panic!("missing credit: {expected}"));
        assert!(!credit.license.is_empty());
        assert!(!credit.notice.is_empty());
    }
}

#[test]
fn semver_parsing_and_ordering() {
    let v1_0 = SemVer::parse("1.0").unwrap();
    let v1_0_0 = SemVer::parse("v1.0.0").unwrap();
    let v1_0_rc1 = SemVer::parse("1.0.0-rc.1").unwrap();
    let v1_0_rc2 = SemVer::parse("1.0.0-rc.2").unwrap();
    let v1_0_rc10 = SemVer::parse("1.0.0-rc.10").unwrap();
    let v1_1_0 = SemVer::parse("1.1.0+build.5").unwrap();

    assert_eq!(v1_0, v1_0_0);
    assert!(v1_0_rc1 < v1_0_rc2);
    assert!(v1_0_rc2 < v1_0_rc10);
    assert!(v1_0_rc10 < v1_0_0);
    assert!(v1_0_0 < v1_1_0);

    assert!(is_update_available("1.0.0-rc.1", "1.0.0"));
    assert!(is_update_available("1.0.0", "1.0.1"));
    assert!(!is_update_available("1.2.0", "1.1.9"));
    assert!(!is_update_available("1.0.0", "1.0.0"));
    assert!(SemVer::parse("not-a-version").is_none());
}

#[test]
fn updater_state_iso8601_and_auto_check() {
    // 1970-01-01T00:00:00Z == 0
    assert_eq!(parse_iso8601_utc("1970-01-01T00:00:00Z"), Some(0));
    // 2026-01-01T00:00:00Z
    let t0 = parse_iso8601_utc("2026-01-01T00:00:00Z").unwrap();
    let t1 = parse_iso8601_utc("2026-01-01T04:00:00Z").unwrap();
    assert_eq!(t1 - t0, 4 * 3600);
    assert_eq!(parse_iso8601_utc("invalid"), None);
    assert_eq!(parse_iso8601_utc("2026-13-01T00:00:00Z"), None);

    let tmp = TempDir::new().unwrap();
    let state_file = tmp.path().join("state.json");
    std::fs::write(
        &state_file,
        r#"{
            "last_checked_at": "2026-01-01T00:00:00Z",
            "channel": "stable",
            "latest_version": "2.0.0",
            "latest_tag": "v2.0.0",
            "editor_update_available": true
        }"#,
    )
    .unwrap();

    let state = load_state(Some(&state_file));
    assert!(state.loaded);
    assert_eq!(state.latest_version, "2.0.0");
    assert!(state.editor_update_available);

    let mut settings = UpdaterSettings::default();
    assert!(!should_auto_check(&settings, &state, Some(t0 + 3600)));
    assert!(should_auto_check(&settings, &state, Some(t1)));

    settings.auto_check_updates = false;
    assert!(!should_auto_check(&settings, &state, Some(t1 + 86400)));

    let missing = load_state(Some(&tmp.path().join("missing.json")));
    assert!(!missing.loaded);
    settings.auto_check_updates = true;
    assert!(should_auto_check(&settings, &UpdaterState::default(), Some(t1)));
}
