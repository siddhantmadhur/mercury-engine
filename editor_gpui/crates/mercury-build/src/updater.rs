// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! CLI-driven editor update checker and relaunch orchestration.
//!
//! Mirrors C++ `editor/updater.{h,cc}` and `me_get_updater_state_json`.

use std::fs;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use crate::cmake_build;
use crate::fs_util::{executable_dir, is_on_path, launch_detached};
use crate::trust::config_dir;
use crate::version::{SemVer, compiled_version_string};

/// User preferences controlling automatic update checks.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UpdaterSettings {
    pub auto_check_updates: bool,
    pub update_channel: String,
    pub update_check_interval_hours: i32,
}

impl Default for UpdaterSettings {
    fn default() -> Self {
        Self {
            auto_check_updates: true,
            update_channel: "stable".to_string(),
            update_check_interval_hours: 4,
        }
    }
}

impl UpdaterSettings {
    pub fn normalized_channel(&self) -> &str {
        match self.update_channel.as_str() {
            "rc" => "rc",
            "nightly" => "nightly",
            _ => "stable",
        }
    }
}

/// Cached update-check state written by `mercury update --check` to `<ConfigDir>/updater/state.json`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UpdaterState {
    #[serde(default)]
    pub loaded: bool,
    #[serde(default)]
    pub last_checked_at: String,
    #[serde(default)]
    pub source: String,
    #[serde(default)]
    pub channel: String,
    #[serde(default)]
    pub latest_tag: String,
    #[serde(default)]
    pub latest_version: String,
    #[serde(default)]
    pub release_url: String,
    #[serde(default)]
    pub release_notes: String,
    #[serde(default)]
    pub current_editor_version: String,
    #[serde(default)]
    pub editor_update_available: bool,
    #[serde(default)]
    pub sdk_update_available: bool,
    #[serde(default)]
    pub cli_update_available: bool,
    #[serde(default)]
    pub last_error: String,
}

/// UI snapshot payload matching `me_get_updater_state_json` / `UpdaterStateData`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UpdaterStateSnapshot {
    pub loaded: bool,
    pub has_cli: bool,
    pub channel: String,
    pub current_version: String,
    pub latest_version: String,
    pub latest_tag: String,
    pub last_checked_at: String,
    pub release_url: String,
    pub release_notes: String,
    pub editor_update_available: bool,
    pub last_error: String,
}

/// Returns `<ConfigDir>/updater/state.json`.
pub fn default_state_path() -> PathBuf {
    config_dir().join("updater").join("state.json")
}

/// Loads updater state from `state_path` (or [`default_state_path`] when `None`).
/// Never panics; returns `loaded == false` when the file is missing or invalid.
pub fn load_state(state_path: Option<&Path>) -> UpdaterState {
    let path = state_path
        .filter(|p| !p.as_os_str().is_empty())
        .map(Path::to_path_buf)
        .unwrap_or_else(default_state_path);
    let Ok(text) = fs::read_to_string(&path) else {
        return UpdaterState::default();
    };
    let Ok(val) = serde_json::from_str::<serde_json::Value>(&text) else {
        return UpdaterState::default();
    };
    let Some(obj) = val.as_object() else {
        return UpdaterState::default();
    };
    let str_field = |k: &str| {
        obj.get(k)
            .and_then(serde_json::Value::as_str)
            .unwrap_or_default()
            .to_string()
    };
    let bool_field = |k: &str| {
        obj.get(k)
            .and_then(serde_json::Value::as_bool)
            .unwrap_or(false)
    };
    UpdaterState {
        loaded: true,
        last_checked_at: str_field("last_checked_at"),
        source: str_field("source"),
        channel: str_field("channel"),
        latest_tag: str_field("latest_tag"),
        latest_version: str_field("latest_version"),
        release_url: str_field("release_url"),
        release_notes: str_field("release_notes"),
        current_editor_version: str_field("current_editor_version"),
        editor_update_available: bool_field("editor_update_available"),
        sdk_update_available: bool_field("sdk_update_available"),
        cli_update_available: bool_field("cli_update_available"),
        last_error: str_field("last_error"),
    }
}

/// Builds the UI snapshot matching `me_get_updater_state_json`.
pub fn updater_state_snapshot(
    settings: &UpdaterSettings,
    state_path: Option<&Path>,
) -> UpdaterStateSnapshot {
    let st = load_state(state_path);
    let has_cli = find_mercury_cli().is_some();
    let channel = if st.channel.is_empty() {
        settings.normalized_channel().to_string()
    } else {
        st.channel
    };
    UpdaterStateSnapshot {
        loaded: st.loaded,
        has_cli,
        channel,
        current_version: compiled_version_string().to_string(),
        latest_version: st.latest_version,
        latest_tag: st.latest_tag,
        last_checked_at: st.last_checked_at,
        release_url: st.release_url,
        release_notes: st.release_notes,
        editor_update_available: st.editor_update_available,
        last_error: st.last_error,
    }
}

/// Howard Hinnant's civil calendar algorithm: UTC calendar fields -> days since Unix epoch.
fn days_from_civil(mut y: i64, m: u32, d: u32) -> i64 {
    if m <= 2 {
        y -= 1;
    }
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u64;
    let mp = if m > 2 { m - 3 } else { m + 9 } as u64;
    let doy = (153 * mp + 2) / 5 + (d as u64) - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146_097 + (doe as i64) - 719_468
}

/// Parses an RFC 3339 / ISO 8601 UTC timestamp (`YYYY-MM-DDTHH:MM:SS[...Z]`) into Unix seconds.
pub fn parse_iso8601_utc(timestamp: &str) -> Option<i64> {
    let (date_part, time_part) = timestamp.trim().split_once('T')?;
    let mut date_it = date_part.split('-');
    let y = date_it.next()?.parse::<i64>().ok()?;
    let mo = date_it.next()?.parse::<u32>().ok()?;
    let d = date_it.next()?.parse::<u32>().ok()?;
    if date_it.next().is_some() {
        return None;
    }
    let time_core = time_part
        .trim_end_matches('Z')
        .split(['.', '+', '-'])
        .next()?;
    let mut time_it = time_core.split(':');
    let h = time_it.next()?.parse::<i64>().ok()?;
    let mi = time_it.next()?.parse::<i64>().ok()?;
    let s = time_it.next()?.parse::<i64>().ok()?;
    if time_it.next().is_some() {
        return None;
    }
    if !(1..=12).contains(&mo)
        || !(1..=31).contains(&d)
        || !(0..=23).contains(&h)
        || !(0..=59).contains(&mi)
        || !(0..=60).contains(&s)
    {
        return None;
    }
    let days = days_from_civil(y, mo, d);
    Some(days * 86_400 + h * 3_600 + mi * 60 + s)
}

fn now_unix_seconds() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

/// True when automatic checks are enabled and `state.last_checked_at` is missing,
/// unparseable, or older than `settings.update_check_interval_hours` (clamped 1..=168).
pub fn should_auto_check(
    settings: &UpdaterSettings,
    state: &UpdaterState,
    now_unix: Option<i64>,
) -> bool {
    if !settings.auto_check_updates {
        return false;
    }
    if !state.loaded || state.last_checked_at.is_empty() {
        return true;
    }
    let Some(parsed) = parse_iso8601_utc(&state.last_checked_at) else {
        return true;
    };
    let now = now_unix.filter(|&v| v > 0).unwrap_or_else(now_unix_seconds);
    let hours = settings.update_check_interval_hours.clamp(1, 168) as i64;
    (now - parsed) >= hours * 3600
}

/// Compares `current` and `latest` using SemVer precedence.
pub fn is_update_available(current_version: &str, latest_version: &str) -> bool {
    let (Some(cur), Some(lat)) = (SemVer::parse(current_version), SemVer::parse(latest_version))
    else {
        return false;
    };
    lat.is_newer_than(&cur)
}

/// Locates the `mercury` CLI binary (next to the running editor, dev build tree, or `PATH`).
pub fn find_mercury_cli() -> Option<String> {
    #[cfg(windows)]
    const BIN_NAME: &str = "mercury.exe";
    #[cfg(not(windows))]
    const BIN_NAME: &str = "mercury";

    let exe_dir = executable_dir();
    if !exe_dir.as_os_str().is_empty() {
        let sibling = exe_dir.join(BIN_NAME);
        if sibling.is_file() {
            return Some(sibling.to_string_lossy().into_owned());
        }
    }
    let build_dir = cmake_build::build_dir();
    if !build_dir.as_os_str().is_empty() {
        let dev_bin = build_dir.join("bin").join(BIN_NAME);
        if dev_bin.is_file() {
            return Some(dev_bin.to_string_lossy().into_owned());
        }
    }
    if is_on_path("mercury") {
        return Some("mercury".to_string());
    }
    None
}

fn current_editor_install_target() -> (Option<PathBuf>, Option<PathBuf>) {
    let exe_dir = executable_dir();
    if exe_dir.as_os_str().is_empty() {
        return (None, None);
    }
    #[cfg(target_os = "macos")]
    {
        let mut cur = exe_dir.as_path();
        while let Some(parent) = cur.parent() {
            if cur.extension().and_then(|e| e.to_str()) == Some("app") {
                return (Some(cur.to_path_buf()), Some(parent.to_path_buf()));
            }
            if parent == cur {
                break;
            }
            cur = parent;
        }
    }
    #[cfg(windows)]
    let target = exe_dir.join("mercury_editor.exe");
    #[cfg(not(windows))]
    let target = exe_dir.join("mercury_editor");
    (Some(target), Some(exe_dir))
}

/// Spawns `mercury update --check --component all --channel <ch> --quiet` detached.
pub fn launch_update_check(settings: &UpdaterSettings) -> Result<(), String> {
    let Some(cli) = find_mercury_cli() else {
        return Err(
            "The `mercury` CLI was not found on PATH. Install the Mercury CLI to enable automatic updates."
                .to_string(),
        );
    };
    let args = vec![
        cli,
        "update".to_string(),
        "--check".to_string(),
        "--component".to_string(),
        "all".to_string(),
        "--channel".to_string(),
        settings.normalized_channel().to_string(),
        "--quiet".to_string(),
    ];
    launch_detached(&args)
}

/// Spawns `mercury update --component editor --channel <ch> --wait-pid <pid> ...` detached.
pub fn launch_editor_update_and_relaunch(
    settings: &UpdaterSettings,
    project_mproj: Option<&Path>,
) -> Result<(), String> {
    let Some(cli) = find_mercury_cli() else {
        return Err(
            "The `mercury` CLI was not found on PATH. Run `mercury update --component editor` from a terminal after installing the CLI."
                .to_string(),
        );
    };
    let (target, app_dir) = current_editor_install_target();
    let mut args = vec![
        cli,
        "update".to_string(),
        "--component".to_string(),
        "editor".to_string(),
        "--channel".to_string(),
        settings.normalized_channel().to_string(),
        "--wait-pid".to_string(),
        std::process::id().to_string(),
    ];
    if let Some(dir) = app_dir {
        args.push("--app-dir".to_string());
        args.push(dir.to_string_lossy().into_owned());
    }
    if let Some(t) = target {
        args.push("--relaunch".to_string());
        args.push(t.to_string_lossy().into_owned());
    }
    if let Some(mproj) = project_mproj
        && !mproj.as_os_str().is_empty()
    {
        args.push("--relaunch-project".to_string());
        args.push(mproj.to_string_lossy().into_owned());
    }
    launch_detached(&args)
}
