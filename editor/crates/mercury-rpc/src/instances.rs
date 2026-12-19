// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Per-process instance descriptor (`<ConfigDir>/instances/<pid>.json`) matching
//! `cli/internal/discovery/discovery.go` and `editor/rpc/rpc_host.cc`.

use std::env;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

use crate::util::{iso_now_utc, write_private_json_file};

/// Describes one running Mercury Editor gRPC endpoint written to
/// `<ConfigDir>/instances/<pid>.json`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct InstanceDescriptor {
    pub pid: u32,
    pub endpoint: String,
    pub token: String,
    pub project_name: String,
    pub project_root: String,
    pub editor_version: String,
    pub read_only: bool,
    pub started_at: String,
}

impl InstanceDescriptor {
    /// Creates a new descriptor stamped with the current UTC time.
    pub fn new(
        pid: u32,
        endpoint: impl Into<String>,
        token: impl Into<String>,
        project_name: impl Into<String>,
        project_root: impl Into<String>,
        editor_version: impl Into<String>,
        read_only: bool,
    ) -> Self {
        Self {
            pid,
            endpoint: endpoint.into(),
            token: token.into(),
            project_name: project_name.into(),
            project_root: project_root.into(),
            editor_version: editor_version.into(),
            read_only,
            started_at: iso_now_utc(),
        }
    }
}

/// Returns the Mercury configuration directory, matching `EditorSettings::ConfigDir()`
/// in C++ and `discovery.ConfigDir()` in Go.
pub fn config_dir() -> io::Result<PathBuf> {
    #[cfg(windows)]
    {
        if let Some(app_data) = env::var_os("APPDATA")
            && !app_data.is_empty()
        {
            return Ok(PathBuf::from(app_data).join("Mercury"));
        }
    }
    #[cfg(not(windows))]
    {
        if let Some(xdg) = env::var_os("XDG_CONFIG_HOME")
            && !xdg.is_empty()
        {
            return Ok(PathBuf::from(xdg).join("mercury"));
        }
        if let Some(home) = env::var_os("HOME")
            && !home.is_empty()
        {
            return Ok(PathBuf::from(home).join(".config").join("mercury"));
        }
    }
    Ok(env::current_dir()?.join(".mercury-editor"))
}

/// Returns `<ConfigDir>/instances`.
pub fn instances_dir() -> io::Result<PathBuf> {
    Ok(config_dir()?.join("instances"))
}

/// Returns the descriptor file path for `pid` inside `dir`.
pub fn instance_file_path(dir: &Path, pid: u32) -> PathBuf {
    dir.join(format!("{pid}.json"))
}

/// Writes `desc` atomically with private (`0o600` on Unix) permissions to
/// `<dir>/<desc.pid>.json` and returns the written path.
pub fn write_instance_file(dir: &Path, desc: &InstanceDescriptor) -> io::Result<PathBuf> {
    let target = instance_file_path(dir, desc.pid);
    let val = serde_json::to_value(desc)
        .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e))?;
    write_private_json_file(&target, &val)?;
    Ok(target)
}

/// Removes an instance descriptor file if present.
pub fn remove_instance_file(path: &Path) {
    let _ = fs::remove_file(path);
}

/// Reports whether a process with `pid` is currently alive.
pub fn is_process_alive(pid: u32) -> bool {
    if pid == 0 {
        return false;
    }
    #[cfg(unix)]
    {
        let rc = unsafe { libc::kill(pid as libc::pid_t, 0) };
        if rc == 0 {
            return true;
        }
        let err = io::Error::last_os_error();
        err.raw_os_error() == Some(libc::EPERM)
    }
    #[cfg(not(unix))]
    {
        pid == std::process::id()
    }
}

/// Reads all live instance descriptors in `dir`, pruning stale descriptors whose
/// PIDs are no longer alive, sorted by PID ascending (mirrors `discovery.ListLiveInDir`).
pub fn list_live_in_dir(dir: &Path) -> io::Result<Vec<InstanceDescriptor>> {
    let entries = match fs::read_dir(dir) {
        Ok(e) => e,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(Vec::new()),
        Err(e) => return Err(e),
    };

    let mut live = Vec::new();
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() || path.extension().and_then(|s| s.to_str()) != Some("json") {
            continue;
        }
        let Ok(raw) = fs::read_to_string(&path) else {
            continue;
        };
        let Ok(inst) = serde_json::from_str::<InstanceDescriptor>(&raw) else {
            continue;
        };
        if inst.pid == 0 || inst.endpoint.is_empty() {
            continue;
        }
        if !is_process_alive(inst.pid) {
            let _ = fs::remove_file(&path);
            continue;
        }
        live.push(inst);
    }

    live.sort_by_key(|i| i.pid);
    Ok(live)
}
