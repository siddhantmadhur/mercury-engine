// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Shared utility functions for timestamps, tokens, constant-time auth checks,
//! glob matching, percent-decoding, `res://` path resolution, and private atomic
//! file writes.

use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use sha2::{Digest, Sha256};

/// `res://` URI scheme prefix.
pub const RES_PREFIX: &str = "res://";

static RANDOM_COUNTER: AtomicU64 = AtomicU64::new(1);

/// Formats `time` as ISO-8601 UTC (`YYYY-MM-DDTHH:MM:SSZ`).
pub fn format_iso_utc(time: SystemTime) -> String {
    let dur = time.duration_since(UNIX_EPOCH).unwrap_or_default();
    let total_secs = dur.as_secs() as i64;
    let days = total_secs.div_euclid(86_400);
    let secs_of_day = total_secs.rem_euclid(86_400);
    let (year, month, day) = civil_from_days(days);
    let hour = secs_of_day / 3_600;
    let minute = (secs_of_day % 3_600) / 60;
    let second = secs_of_day % 60;
    format!("{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}Z")
}

/// Formats the current wall-clock time as ISO-8601 UTC (`YYYY-MM-DDTHH:MM:SSZ`).
pub fn iso_now_utc() -> String {
    format_iso_utc(SystemTime::now())
}

/// Formats `time` as RFC3339Nano UTC (`YYYY-MM-DDTHH:MM:SS[.nnnnnnnnn]Z`), matching
/// Go's `time.RFC3339Nano`.
pub fn format_rfc3339_nano_utc(time: SystemTime) -> String {
    let dur = time.duration_since(UNIX_EPOCH).unwrap_or_default();
    let total_secs = dur.as_secs() as i64;
    let nanos = dur.subsec_nanos();
    let days = total_secs.div_euclid(86_400);
    let secs_of_day = total_secs.rem_euclid(86_400);
    let (year, month, day) = civil_from_days(days);
    let hour = secs_of_day / 3_600;
    let minute = (secs_of_day % 3_600) / 60;
    let second = secs_of_day % 60;
    if nanos == 0 {
        format!("{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}Z")
    } else {
        let frac = format!("{nanos:09}");
        let trimmed = frac.trim_end_matches('0');
        format!("{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}.{trimmed}Z")
    }
}

/// Howard Hinnant's civil-from-days algorithm (days since 1970-01-01).
fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1_460 + doe / 36_524 - doe / 146_096) / 365;
    let y = (yoe as i64) + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = y + i64::from(m <= 2);
    (year, m as u32, d as u32)
}

/// Fills `buf` with cryptographically strong random bytes (`/dev/urandom` on
/// Unix, with a SHA-256 entropy-mixed fallback on platforms without it).
pub fn fill_random_bytes(buf: &mut [u8]) {
    #[cfg(unix)]
    if let Ok(mut f) = File::open("/dev/urandom")
        && f.read_exact(buf).is_ok()
    {
        return;
    }

    let mut offset = 0;
    while offset < buf.len() {
        let mut hasher = Sha256::new();
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        hasher.update(now.to_le_bytes());
        hasher.update(std::process::id().to_le_bytes());
        let counter = RANDOM_COUNTER.fetch_add(1, Ordering::Relaxed);
        hasher.update(counter.to_le_bytes());
        let addr = (&counter as *const u64) as usize;
        hasher.update(addr.to_le_bytes());
        let digest = hasher.finalize();
        let take = (buf.len() - offset).min(digest.len());
        buf[offset..offset + take].copy_from_slice(&digest[..take]);
        offset += take;
    }
}

/// Generates a 64-hex-character (256-bit) bearer token, matching C++
/// `RpcHost::Impl::NewToken`.
pub fn generate_bearer_token() -> String {
    let mut bytes = [0u8; 32];
    fill_random_bytes(&mut bytes);
    hex::encode(bytes)
}

/// Constant-time byte-slice equality check (mirrors Go `subtle.ConstantTimeCompare`).
pub fn constant_time_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff = 0u8;
    for (&x, &y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

/// Truncates `text` to at most `max_bytes` bytes without splitting a UTF-8 codepoint.
pub fn truncate_utf8(text: &str, max_bytes: usize) -> &str {
    if text.len() <= max_bytes {
        return text;
    }
    let mut len = max_bytes;
    while len > 0 && !text.is_char_boundary(len) {
        len -= 1;
    }
    &text[..len]
}

/// Decodes `%XX` escapes in a URI path. Returns `None` on malformed escapes or
/// if a decoded byte is an ASCII control character (`< 0x20` or `0x7f`).
pub fn percent_decode(text: &str) -> Option<String> {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] != b'%' {
            out.push(bytes[i]);
            i += 1;
            continue;
        }
        if i + 2 >= bytes.len() {
            return None;
        }
        let hi = hex_nibble(bytes[i + 1])?;
        let lo = hex_nibble(bytes[i + 2])?;
        let val = (hi << 4) | lo;
        if val < 0x20 || val == 0x7f {
            return None;
        }
        out.push(val);
        i += 3;
    }
    String::from_utf8(out).ok()
}

fn hex_nibble(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

/// Path glob matcher supporting `**/`, `**`, `*` (non-`/`), and `?` (non-`/`).
/// Exact port of `GlobMatchImpl` in `editor/rpc/tools/assets_build.cc`.
pub fn glob_match(pattern: &str, text: &str) -> bool {
    #[derive(Clone, Copy)]
    enum Tok {
        StarStarSlash,
        StarStar,
        Star,
        QMark,
        Literal(u8),
    }

    let mut tokens = Vec::with_capacity(pattern.len());
    let pat = pattern.as_bytes();
    let mut i = 0;
    while i < pat.len() {
        if pat[i] == b'*' {
            let mut stars = 0;
            while i + stars < pat.len() && pat[i + stars] == b'*' {
                stars += 1;
            }
            i += stars;
            if stars > 1 {
                if i < pat.len() && pat[i] == b'/' {
                    i += 1;
                    tokens.push(Tok::StarStarSlash);
                } else {
                    tokens.push(Tok::StarStar);
                }
            } else {
                tokens.push(Tok::Star);
            }
        } else if pat[i] == b'?' {
            i += 1;
            tokens.push(Tok::QMark);
        } else {
            tokens.push(Tok::Literal(pat[i]));
            i += 1;
        }
    }

    let tb = text.as_bytes();
    let n = tb.len();
    let mut cur = vec![false; n + 1];
    let mut next = vec![false; n + 1];
    cur[0] = true;

    for tok in tokens {
        next.fill(false);
        match tok {
            Tok::StarStarSlash => {
                let mut seen = false;
                for j in 0..=n {
                    if cur[j] {
                        next[j] = true;
                        seen = true;
                    } else if seen && j > 0 && tb[j - 1] == b'/' {
                        next[j] = true;
                    }
                }
            }
            Tok::StarStar => {
                let mut seen = false;
                for j in 0..=n {
                    seen |= cur[j];
                    if seen {
                        next[j] = true;
                    }
                }
            }
            Tok::Star => {
                let mut seen = false;
                for j in 0..=n {
                    if j > 0 && tb[j - 1] == b'/' {
                        seen = false;
                    }
                    seen |= cur[j];
                    if seen {
                        next[j] = true;
                    }
                }
            }
            Tok::QMark => {
                for j in 1..=n {
                    if cur[j - 1] && tb[j - 1] != b'/' {
                        next[j] = true;
                    }
                }
            }
            Tok::Literal(ch) => {
                for j in 1..=n {
                    if cur[j - 1] && tb[j - 1] == ch {
                        next[j] = true;
                    }
                }
            }
        }
        std::mem::swap(&mut cur, &mut next);
    }

    cur[n]
}

/// Returns `true` if `path` starts with `res://`.
pub fn is_res_path(path: &str) -> bool {
    path.starts_with(RES_PREFIX)
}

/// Resolves a `res://` path safely within `project_root`. Rejects traversal (`..`),
/// absolute paths after `res://`, and empty relative paths.
pub fn resolve_res_path(project_root: &Path, res_path: &str) -> Option<PathBuf> {
    let rel = res_path.strip_prefix(RES_PREFIX)?;
    if rel.is_empty() || rel.starts_with('/') || rel.starts_with('\\') {
        return None;
    }
    let mut out = project_root.to_path_buf();
    let mut depth: usize = 0;
    for comp in Path::new(&rel.replace('\\', "/")).components() {
        match comp {
            Component::Normal(seg) => {
                out.push(seg);
                depth += 1;
            }
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => return None,
        }
    }
    if depth == 0 {
        return None;
    }
    Some(out)
}

/// Converts a filesystem path inside `project_root` into a `res://` path using
/// forward slashes.
pub fn to_res_path(project_root: &Path, path: &Path) -> Option<String> {
    let rel = path.strip_prefix(project_root).ok()?;
    let mut parts = Vec::new();
    for comp in rel.components() {
        match comp {
            Component::Normal(seg) => parts.push(seg.to_string_lossy().into_owned()),
            Component::CurDir => {}
            _ => return None,
        }
    }
    if parts.is_empty() {
        return None;
    }
    Some(format!("{RES_PREFIX}{}", parts.join("/")))
}

/// Atomically writes `text` to `target` via a sibling temp file + rename.
pub fn write_file_atomic(target: &Path, text: &str) -> std::io::Result<()> {
    if let Some(parent) = target.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
    }
    let counter = RANDOM_COUNTER.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    let tmp_name = format!(
        ".{}.tmp.{pid}.{counter}",
        target
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("mercury")
    );
    let tmp_path = target.with_file_name(tmp_name);
    {
        let mut f = File::create(&tmp_path)?;
        f.write_all(text.as_bytes())?;
        f.sync_all().ok();
    }
    fs::rename(&tmp_path, target).inspect_err(|_| {
        let _ = fs::remove_file(&tmp_path);
    })
}

/// Atomically writes `value` as JSON with owner-only (`0o600` on Unix) file
/// permissions, matching `Mercury::rpc::WritePrivateJsonFile`.
pub fn write_private_json_file(target: &Path, value: &serde_json::Value) -> std::io::Result<()> {
    if let Some(parent) = target.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
        }
    }
    let payload = serde_json::to_string_pretty(value)
        .map_err(|e| std::io::Error::new(std::io::ErrorKind::InvalidData, e))?;

    let counter = RANDOM_COUNTER.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    let tmp_name = format!(
        ".{}.tmp.{pid}.{counter}",
        target
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("instance")
    );
    let tmp_path = target.with_file_name(tmp_name);

    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        let mut f = fs::OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .open(&tmp_path)?;
        f.write_all(payload.as_bytes())?;
        f.write_all(b"\n")?;
        f.sync_all().ok();
    }

    #[cfg(not(unix))]
    {
        let mut f = File::create(&tmp_path)?;
        f.write_all(payload.as_bytes())?;
        f.write_all(b"\n")?;
        f.sync_all().ok();
    }

    fs::rename(&tmp_path, target).inspect_err(|_| {
        let _ = fs::remove_file(&tmp_path);
    })
}

/// Normalizes a C++ `did you mean` suffix matching `editor/rpc/tools/*.cc`.
pub fn did_you_mean(suggestion: Option<&str>) -> String {
    match suggestion {
        Some(s) if !s.is_empty() => format!(" (did you mean \"{s}\"?)"),
        _ => String::new(),
    }
}

/// Recursively walks `root` without following symlinks, invoking `skip_dir` on
/// directory names and returning all regular non-hidden files (or all regular
/// files when `skip_hidden_files` is `false`).
pub fn walk_files<F>(root: &Path, skip_hidden_files: bool, skip_dir: &F) -> Vec<PathBuf>
where
    F: Fn(&str) -> bool,
{
    fn visit<F: Fn(&str) -> bool>(
        dir: &Path,
        skip_hidden_files: bool,
        skip_dir: &F,
        out: &mut Vec<PathBuf>,
    ) {
        let Ok(entries) = fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            let Ok(meta) = fs::symlink_metadata(&path) else {
                continue;
            };
            if meta.file_type().is_symlink() {
                continue;
            }
            let name = entry.file_name();
            let name_str = name.to_string_lossy();
            if meta.is_dir() {
                if !skip_dir(&name_str) {
                    visit(&path, skip_hidden_files, skip_dir, out);
                }
            } else if meta.is_file() {
                if skip_hidden_files && name_str.starts_with('.') {
                    continue;
                }
                out.push(path);
            }
        }
    }

    let mut out = Vec::new();
    if root.is_dir() {
        visit(root, skip_hidden_files, skip_dir, &mut out);
    }
    out
}

/// Returns the single closest candidate to `word`, if any.
pub fn suggest_one<S: AsRef<str>>(word: &str, candidates: &[S]) -> Option<String> {
    mercury_schema::suggest(word, candidates, 1)
        .into_iter()
        .next()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn glob_matching_edge_cases() {
        assert!(glob_match("res://**/*.png", "res://a/b/c.png"));
        assert!(glob_match("res://**/*.png", "res://c.png"));
        assert!(!glob_match("res://*.png", "res://a/c.png"));
        assert!(glob_match("res://a/?oo.mmap", "res://a/foo.mmap"));
        assert!(!glob_match("res://a/?oo.mmap", "res://a//oo.mmap"));
        assert!(glob_match("res://**", "res://any/nested/file.txt"));
    }

    #[test]
    fn percent_decode_valid_and_rejects_control_chars() {
        assert_eq!(percent_decode("a%20b%2Fc").as_deref(), Some("a b/c"));
        assert_eq!(percent_decode("bad%2"), None);
        assert_eq!(percent_decode("bad%ZZ"), None);
        assert_eq!(percent_decode("ctrl%0A"), None);
        assert_eq!(percent_decode("del%7F"), None);
    }

    #[test]
    fn res_path_rejects_traversal() {
        let root = Path::new("/tmp/project");
        assert!(resolve_res_path(root, "res://Content/a.mmap").is_some());
        assert!(resolve_res_path(root, "res://../etc/passwd").is_none());
        assert!(resolve_res_path(root, "res:///abs/path").is_none());
        assert!(resolve_res_path(root, "Content/a.mmap").is_none());
    }

    #[test]
    fn token_and_constant_time_eq() {
        let tok = generate_bearer_token();
        assert_eq!(tok.len(), 64);
        assert!(tok.chars().all(|c| c.is_ascii_hexdigit()));
        assert!(constant_time_eq(b"Bearer abc", b"Bearer abc"));
        assert!(!constant_time_eq(b"Bearer abc", b"Bearer abd"));
        assert!(!constant_time_eq(b"Bearer abc", b"Bearer abcd"));
    }
}
