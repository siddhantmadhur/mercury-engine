// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Shared string, path-safety, atomic-write, and executable-lookup helpers for
//! CLI-backed VCS implementations.

use std::collections::HashMap;
use std::fs;
use std::io::{self, Write};
use std::path::{Component, Path, PathBuf};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

/// Trims ASCII whitespace (`' '`, `'\t'`, `'\r'`, `'\n'`) from both ends.
pub fn vcs_trim(text: &str) -> String {
    text.trim_matches([' ', '\t', '\r', '\n']).to_string()
}

/// Strips ANSI CSI escape sequences (`ESC [ ... <alpha>`) from a line.
pub fn vcs_strip_ansi(line: &str) -> String {
    let bytes = line.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == 0x1b && i + 1 < bytes.len() && bytes[i + 1] == b'[' {
            i += 2;
            while i < bytes.len() && !bytes[i].is_ascii_alphabetic() {
                i += 1;
            }
            if i < bytes.len() {
                i += 1;
            }
            continue;
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

/// Rust equivalent of C++ `std::filesystem::weakly_canonical`: canonicalizes
/// the longest existing ancestor and lexically normalizes any trailing
/// non-existent components.
pub fn weakly_canonical(path: &Path) -> Option<PathBuf> {
    if path.as_os_str().is_empty() {
        return None;
    }
    if let Ok(canon) = fs::canonicalize(path) {
        return Some(canon);
    }

    let abs = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir().ok()?.join(path)
    };

    let mut cur = abs.as_path();
    let mut tail: Vec<std::ffi::OsString> = Vec::new();
    let base = loop {
        if let Ok(canon) = fs::canonicalize(cur) {
            break canon;
        }
        let Some(name) = cur.file_name() else {
            // Even the root didn't canonicalize; fall back to lexical normalization.
            break cur.to_path_buf();
        };
        tail.push(name.to_os_string());
        match cur.parent() {
            Some(parent) if parent != cur => cur = parent,
            _ => break cur.to_path_buf(),
        }
    };

    let mut resolved = base;
    for part in tail.into_iter().rev() {
        let part_path = Path::new(&part);
        if part_path == Path::new(".") {
            continue;
        } else if part_path == Path::new("..") {
            resolved.pop();
        } else {
            resolved.push(part);
        }
    }
    Some(resolved)
}

/// Returns true if `candidate` is strictly inside `root` (and not equal to `root`).
fn is_strictly_inside(candidate: &Path, root: &Path) -> bool {
    match candidate.strip_prefix(root) {
        Ok(rel) => !rel.as_os_str().is_empty(),
        Err(_) => false,
    }
}

/// Checks if a file has execute permission on Unix (always true on Windows).
fn is_executable_file(path: &Path) -> bool {
    let Ok(meta) = fs::metadata(path) else {
        return false;
    };
    if !meta.is_file() {
        return false;
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        (meta.permissions().mode() & 0o111) != 0
    }
    #[cfg(not(unix))]
    {
        true
    }
}

struct ExecCacheEntry {
    resolved: Option<PathBuf>,
    timestamp: Instant,
}

fn exec_cache() -> &'static Mutex<HashMap<String, ExecCacheEntry>> {
    static CACHE: OnceLock<Mutex<HashMap<String, ExecCacheEntry>>> = OnceLock::new();
    CACHE.get_or_init(|| Mutex::new(HashMap::new()))
}

/// Locates a VCS CLI binary safely outside `project_root`.
///
/// Plain names are searched on `PATH` skipping empty and relative entries;
/// explicit paths must be absolute; any binary resolving inside `project_root`
/// is refused.
pub fn vcs_find_safe_executable(
    configured: &str,
    default_name: &str,
    project_root: &Path,
) -> Option<PathBuf> {
    let name = if configured.is_empty() {
        default_name
    } else {
        configured
    };
    if name.is_empty() {
        return None;
    }

    let path_env = std::env::var("PATH").unwrap_or_default();
    let cache_key = format!(
        "{}\0{}\0{}",
        name,
        path_env,
        project_root.to_string_lossy()
    );
    const CACHE_TTL: Duration = Duration::from_secs(5);
    let now = Instant::now();

    if let Ok(guard) = exec_cache().lock()
        && let Some(entry) = guard.get(&cache_key)
        && now.duration_since(entry.timestamp) < CACHE_TTL
    {
        return entry.resolved.clone();
    }

    let store_cache = |result: Option<PathBuf>| -> Option<PathBuf> {
        if let Ok(mut guard) = exec_cache().lock() {
            if guard.len() > 64 {
                guard.clear();
            }
            guard.insert(
                cache_key,
                ExecCacheEntry {
                    resolved: result.clone(),
                    timestamp: now,
                },
            );
        }
        result
    };

    let real_root = if project_root.as_os_str().is_empty() {
        None
    } else {
        match weakly_canonical(project_root) {
            Some(r) => Some(r),
            None => return store_cache(None),
        }
    };

    let usable = |candidate: &Path| -> Option<PathBuf> {
        if !candidate.is_absolute() || !is_executable_file(candidate) {
            return None;
        }
        let real = weakly_canonical(candidate)?;
        if let Some(root) = &real_root
            && is_strictly_inside(&real, root)
        {
            return None;
        }
        Some(real)
    };

    if name.contains('/') || name.contains('\\') {
        return store_cache(usable(Path::new(name)));
    }

    #[cfg(windows)]
    let (sep, file_name) = (
        ';',
        if name.ends_with(".exe") {
            name.to_string()
        } else {
            format!("{name}.exe")
        },
    );
    #[cfg(not(windows))]
    let (sep, file_name) = (':', name.to_string());

    for dir in path_env.split(sep) {
        if dir.is_empty() {
            continue;
        }
        let dir_path = Path::new(dir);
        if !dir_path.is_absolute() {
            continue;
        }
        if let Some(found) = usable(&dir_path.join(&file_name)) {
            return store_cache(Some(found));
        }
    }

    store_cache(None)
}

/// Resolves a relative path reported by a VCS tool inside `project_root`.
///
/// Returns `None` if empty, absolute, containing `..`, a leaf symlink, or
/// escaping `project_root` (including via a directory symlink).
pub fn vcs_resolve_project_file(root: &Path, text: &str) -> Option<PathBuf> {
    if text.is_empty() || root.as_os_str().is_empty() {
        return None;
    }
    let relative = Path::new(text);
    if relative.is_absolute() || relative.file_name().is_none() {
        return None;
    }
    for part in relative.components() {
        match part {
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => return None,
            Component::CurDir | Component::Normal(_) => {}
        }
    }

    let real_root = weakly_canonical(root)?;
    let file = root.join(relative);

    // Reject leaf symlinks (e.g. an untracked symlink pointing to ~/.ssh/id_rsa)
    // before following them.
    if let Ok(meta) = fs::symlink_metadata(&file)
        && meta.file_type().is_symlink()
    {
        return None;
    }

    let real_file = weakly_canonical(&file)?;
    if !is_strictly_inside(&real_file, &real_root) {
        return None;
    }
    Some(real_file)
}

/// Rejects empty tokens, leading `'-'` (flag injection), whitespace, and
/// control characters for user-supplied ref/branch/remote/tag names.
pub fn vcs_is_safe_arg_token(value: &str) -> bool {
    if value.is_empty() || value.starts_with('-') {
        return false;
    }
    for &b in value.as_bytes() {
        if b <= 0x20 || b == 0x7f {
            return false;
        }
    }
    true
}

/// Validates a remote URL against flag injection and control characters.
pub fn is_valid_remote_url(url: &str) -> bool {
    let trimmed = vcs_trim(url);
    if trimmed.is_empty() || trimmed.starts_with('-') {
        return false;
    }
    for &b in trimmed.as_bytes() {
        if b < 0x20 || b == 0x7f {
            return false;
        }
    }
    true
}

/// Validates a `.gitignore` / Git LFS pattern against flag injection and
/// control characters.
pub fn is_valid_pattern(pattern: &str) -> bool {
    is_valid_remote_url(pattern)
}

/// Atomically writes `content` to `path`, creating parent directories as needed.
pub fn write_file_atomic(path: &Path, content: &[u8]) -> io::Result<()> {
    if let Some(parent) = path.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
    }
    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    let file_name = path
        .file_name()
        .map(|s| s.to_string_lossy().into_owned())
        .unwrap_or_else(|| "tmp".to_string());

    // Generate a unique temporary sibling name in the same directory so rename
    // stays on the same filesystem.
    static COUNTER: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
    let seq = COUNTER.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
    let pid = std::process::id();
    let tmp_path = parent.join(format!(".{file_name}.tmp.{pid}.{seq}"));

    {
        let mut f = fs::File::create(&tmp_path)?;
        f.write_all(content)?;
        f.sync_all()?;
    }

    if let Err(err) = fs::rename(&tmp_path, path) {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }
    Ok(())
}
