// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Opt-in Telemetry consent gating, PII scrubbing, pluggable Sentry backend
//! trait, and cross-format Crash Report discovery/reading/writing.
//!
//! Ported from C++ `mercury/debugger/sentry_reporting.{h,cc}` and
//! `mercury/debugger/crash_reporter.{h,cc}`, extended to discover both Rust
//! panic text/JSON reports and C++ `mercury_runtime_host` `.dmp`/`.json`
//! minidump crash artifacts in the crash directory.

use std::backtrace::Backtrace;
use std::borrow::Cow;
use std::collections::{BTreeMap, HashSet, VecDeque};
use std::env;
use std::fs;
use std::io::{self, Write as _};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};
use sha2::{Digest, Sha256};

/// Current Privacy Policy version (matches `PRIVACY.md` and C++
/// `Mercury::Sentry::kCurrentPrivacyPolicyVersion`).
pub const CURRENT_PRIVACY_POLICY_VERSION: i32 = 5;

/// Domain separation prefix for hashing the local random editor installation
/// UUID (`did`) into an opaque `user.id` for `mercury-editor` Sentry scopes.
pub const EDITOR_INSTALLATION_ID_DOMAIN: &str = "mercury-editor-did-v1:";

/// Public URL to Mercury's Privacy Policy document.
pub const PRIVACY_POLICY_URL: &str =
    "https://github.com/siddhantmadhur/mercury-engine/blob/main/PRIVACY.md";

/// Default Sentry DSN for Mercury Editor crash, trace & telemetry reports.
pub const EDITOR_DEFAULT_DSN: &str = "https://dbea1f225d8ad562e8251277e8ece18b@o4512579225845760.ingest.us.sentry.io/4512579385491456";

/// Default Sentry DSN for games built with Mercury Engine unless overridden.
pub const GAMES_DEFAULT_DSN: &str = "https://4be7aba72324fa16ab67364432d679ba@o4512579225845760.ingest.us.sentry.io/4512579385556992";

pub const DEFAULT_FLUSH_TIMEOUT_MS: u64 = 2000;
pub const SHUTDOWN_TIMEOUT_MS: u64 = 500;
pub const DEFAULT_TRACES_SAMPLE_RATE: f64 = 1.0;

const MAX_BREADCRUMBS: usize = 32;
const LAST_SEEN_MARKER: &str = ".last_seen";

/// Granular opt-in telemetry categories matching `Mercury::Sentry::TelemetryPreferences`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TelemetryPreferences {
    pub crash_reports: bool,
    pub session_health: bool,
    pub performance_traces: bool,
    pub product_usage: bool,
}

impl TelemetryPreferences {
    pub const fn all_disabled() -> Self {
        Self {
            crash_reports: false,
            session_health: false,
            performance_traces: false,
            product_usage: false,
        }
    }

    pub const fn any_enabled(&self) -> bool {
        self.crash_reports || self.session_health || self.performance_traces || self.product_usage
    }
}

/// Returns `true` when the user must review and agree/decline the current
/// Privacy Policy version before any telemetry may be sent.
pub const fn needs_privacy_policy_agreement(policy_version: i32) -> bool {
    policy_version < CURRENT_PRIVACY_POLICY_VERSION
}

/// Applies the Privacy Policy version gate to raw preference toggles.
pub const fn effective_telemetry_preferences(
    raw: TelemetryPreferences,
    policy_version: i32,
) -> TelemetryPreferences {
    if needs_privacy_policy_agreement(policy_version) {
        TelemetryPreferences::all_disabled()
    } else {
        raw
    }
}

/// Validates a Sentry DSN string matching C++ `Mercury::Sentry::IsValidDsn`.
///
/// Empty string is accepted (meaning "use Mercury default" in project settings).
/// Non-empty strings must match:
/// `http(s)://<public_key>[:<secret>]@<host>[:<port>]/[<prefix>/]<numeric_id>`
/// with no whitespace, control characters, query, fragment, or backslashes.
pub fn is_valid_dsn(dsn: &str) -> bool {
    if dsn.is_empty() {
        return true;
    }
    if dsn
        .bytes()
        .any(|b| b.is_ascii_whitespace() || b.is_ascii_control())
    {
        return false;
    }

    let rest = if let Some(r) = dsn.strip_prefix("https://") {
        r
    } else if let Some(r) = dsn.strip_prefix("http://") {
        r
    } else {
        return false;
    };

    if rest.contains(['?', '#', '\\']) {
        return false;
    }

    let Some(first_slash) = rest.find('/') else {
        return false;
    };
    if first_slash == 0 {
        return false;
    }

    let authority = &rest[..first_slash];
    let mut path = &rest[first_slash..];

    let Some(at_pos) = authority.find('@') else {
        return false;
    };
    if at_pos == 0 || authority[at_pos + 1..].contains('@') {
        return false;
    }

    let userinfo = &authority[..at_pos];
    let hostport = &authority[at_pos + 1..];
    if hostport.is_empty() {
        return false;
    }

    if let Some(colon) = userinfo.find(':') {
        let public_key = &userinfo[..colon];
        let secret = &userinfo[colon + 1..];
        if public_key.is_empty() || secret.is_empty() || secret.contains(':') {
            return false;
        }
    } else if userinfo.is_empty() {
        return false;
    }

    let (host, port) = if let Some(after_bracket) = hostport.strip_prefix('[') {
        let Some(close) = after_bracket.find(']') else {
            return false;
        };
        if close == 0 {
            return false;
        }
        let h = &after_bracket[..close];
        let rem = &after_bracket[close + 1..];
        let p = if rem.is_empty() {
            ""
        } else if let Some(p) = rem.strip_prefix(':') {
            if p.is_empty() {
                return false;
            }
            p
        } else {
            return false;
        };
        (h, p)
    } else if let Some(colon) = hostport.find(':') {
        let h = &hostport[..colon];
        let p = &hostport[colon + 1..];
        if p.is_empty() {
            return false;
        }
        (h, p)
    } else {
        (hostport, "")
    };

    if host.is_empty() {
        return false;
    }
    if !port.is_empty() {
        let mut port_num: u32 = 0;
        for b in port.bytes() {
            if !b.is_ascii_digit() {
                return false;
            }
            port_num = port_num * 10 + (b - b'0') as u32;
            if port_num > 65535 {
                return false;
            }
        }
        if port_num == 0 {
            return false;
        }
    }

    while let Some(stripped) = path.strip_suffix('/') {
        path = stripped;
    }
    if path.is_empty() || path.contains("//") {
        return false;
    }
    let Some(last_slash) = path.rfind('/') else {
        return false;
    };
    let project_id = &path[last_slash + 1..];
    if project_id.is_empty() || !project_id.bytes().all(|b| b.is_ascii_digit()) {
        return false;
    }
    true
}

fn is_truthy_env(key: &str) -> bool {
    let Ok(raw) = env::var(key) else {
        return false;
    };
    matches!(
        raw.trim().to_ascii_lowercase().as_str(),
        "1" | "true" | "yes" | "on"
    )
}

/// Returns `true` when telemetry is disabled via `MERCURY_DISABLE_SENTRY`,
/// `DO_NOT_TRACK`, or an explicitly empty `MERCURY_SENTRY_DSN`.
pub fn is_disabled_by_env() -> bool {
    if is_truthy_env("MERCURY_DISABLE_SENTRY") || is_truthy_env("DO_NOT_TRACK") {
        return true;
    }
    if let Ok(env_dsn) = env::var("MERCURY_SENTRY_DSN")
        && env_dsn.trim().is_empty()
    {
        return true;
    }
    false
}

/// Resolves the Sentry environment (`"development"` for dev builds, `"production"`
/// otherwise, unless overridden explicitly or via `MERCURY_SENTRY_ENVIRONMENT`).
/// Deliberately ignores generic `SENTRY_ENVIRONMENT`.
pub fn resolve_environment(explicit_env: &str, version: &str) -> String {
    let trimmed_explicit = explicit_env.trim();
    if !trimmed_explicit.is_empty() {
        return trimmed_explicit.to_owned();
    }
    if let Ok(env_val) = env::var("MERCURY_SENTRY_ENVIRONMENT") {
        let trimmed = env_val.trim();
        if !trimmed.is_empty() {
            return trimmed.to_owned();
        }
    }
    let lower_ver = version.trim().to_ascii_lowercase();
    if lower_ver.is_empty() || lower_ver == "dev" || lower_ver.contains("-dev") {
        "development".to_owned()
    } else {
        "production".to_owned()
    }
}

/// Resolves the traces sample rate in `[0.0, 1.0]`, honoring
/// `MERCURY_SENTRY_TRACES_SAMPLE_RATE` when set to a valid finite number.
pub fn resolve_traces_sample_rate(configured_rate: f64) -> f64 {
    let mut rate = if configured_rate.is_finite() {
        configured_rate
    } else {
        DEFAULT_TRACES_SAMPLE_RATE
    };
    if let Ok(raw) = env::var("MERCURY_SENTRY_TRACES_SAMPLE_RATE") {
        let trimmed = raw.trim();
        if !trimmed.is_empty()
            && let Ok(parsed) = trimmed.parse::<f64>()
            && parsed.is_finite()
        {
            rate = parsed;
        }
    }
    rate.clamp(0.0, 1.0)
}

/// Resolves the effective Sentry DSN for a game project.
pub fn resolve_game_dsn(enabled: bool, custom_dsn: &str) -> String {
    if !enabled {
        return String::new();
    }
    let trimmed = custom_dsn.trim();
    if !trimmed.is_empty() {
        return if is_valid_dsn(trimmed) {
            trimmed.to_owned()
        } else {
            String::new()
        };
    }
    if is_truthy_env("MERCURY_NO_DEFAULT_SENTRY") {
        return String::new();
    }
    GAMES_DEFAULT_DSN.to_owned()
}

fn current_home_dir_string() -> String {
    #[cfg(target_os = "windows")]
    let raw = env::var("USERPROFILE").ok();
    #[cfg(not(target_os = "windows"))]
    let raw = env::var("HOME").ok();

    let mut h = raw.unwrap_or_default();
    while h.len() > 1 && (h.ends_with('/') || h.ends_with('\\')) {
        h.pop();
    }
    h
}

fn is_path_boundary(b: u8) -> bool {
    matches!(
        b,
        b'/' | b'\\' | b':' | b'"' | b'\'' | b')' | b']' | b',' | b';'
    ) || b.is_ascii_whitespace()
}

fn is_windows_style_home(h: &str) -> bool {
    #[cfg(target_os = "windows")]
    {
        let _ = h;
        true
    }
    #[cfg(not(target_os = "windows"))]
    {
        let bytes = h.as_bytes();
        if bytes.len() >= 3
            && bytes[0].is_ascii_alphabetic()
            && bytes[1] == b':'
            && (bytes[2] == b'\\' || bytes[2] == b'/')
        {
            return true;
        }
        h.contains('\\')
    }
}

fn match_home_at(input: &[u8], pos: usize, home: &[u8], windows_style: bool) -> bool {
    if pos + home.len() > input.len() {
        return false;
    }
    if !windows_style {
        return &input[pos..pos + home.len()] == home;
    }
    for i in 0..home.len() {
        let a = input[pos + i];
        let b = home[i];
        if (a == b'/' || a == b'\\') && (b == b'/' || b == b'\\') {
            continue;
        }
        if !a.eq_ignore_ascii_case(&b) {
            return false;
        }
    }
    true
}

/// Replaces the current user's home directory (`$HOME` / `%USERPROFILE%`) with `~`.
pub fn scrub_home_path(input: &str) -> String {
    let home = current_home_dir_string();
    scrub_home_path_with(input, &home)
}

/// Testable overload of [`scrub_home_path`] using an explicit `home_override`.
pub fn scrub_home_path_with(input: &str, home_override: &str) -> String {
    if input.is_empty() || home_override.is_empty() {
        return input.to_owned();
    }
    let mut home = home_override;
    while home.len() > 1 && (home.ends_with('/') || home.ends_with('\\')) {
        home = &home[..home.len() - 1];
    }
    // Ignore root-only home paths ("/", "\\", or bare Windows drive "C:").
    if home.len() <= 1 {
        return input.to_owned();
    }
    if home.len() == 2 && home.as_bytes()[1] == b':' {
        return input.to_owned();
    }

    let windows_style = is_windows_style_home(home);
    let in_bytes = input.as_bytes();
    let home_bytes = home.as_bytes();
    let mut out = Vec::with_capacity(in_bytes.len());
    let mut pos = 0usize;
    while pos < in_bytes.len() {
        if match_home_at(in_bytes, pos, home_bytes, windows_style) {
            let end = pos + home_bytes.len();
            if end == in_bytes.len() || is_path_boundary(in_bytes[end]) {
                out.push(b'~');
                pos = end;
                continue;
            }
        }
        out.push(in_bytes[pos]);
        pos += 1;
    }
    String::from_utf8(out).unwrap_or_else(|_| input.to_owned())
}

/// Computes the domain-separated lowercase hex SHA-256 installation ID
/// (`SHA-256("mercury-editor-did-v1:" + did)`) attached as `user.id` on
/// opted-in `mercury-editor` Sentry scopes.
pub fn hash_editor_installation_id(did: &str) -> String {
    let mut hasher = Sha256::new();
    hasher.update(EDITOR_INSTALLATION_ID_DOMAIN.as_bytes());
    hasher.update(did.as_bytes());
    hex::encode(hasher.finalize())
}

/// Normalized `<os>/<arch>` platform identifier matching Go CLI telemetry
/// (`darwin/arm64`, `linux/amd64`, `windows/amd64`, etc.).
pub const fn normalized_platform() -> &'static str {
    #[cfg(all(target_os = "macos", target_arch = "aarch64"))]
    {
        "darwin/arm64"
    }
    #[cfg(all(target_os = "macos", target_arch = "x86_64"))]
    {
        "darwin/amd64"
    }
    #[cfg(all(target_os = "linux", target_arch = "aarch64"))]
    {
        "linux/arm64"
    }
    #[cfg(all(target_os = "linux", target_arch = "x86_64"))]
    {
        "linux/amd64"
    }
    #[cfg(all(target_os = "windows", target_arch = "aarch64"))]
    {
        "windows/arm64"
    }
    #[cfg(all(target_os = "windows", target_arch = "x86_64"))]
    {
        "windows/amd64"
    }
    #[cfg(not(any(
        all(target_os = "macos", target_arch = "aarch64"),
        all(target_os = "macos", target_arch = "x86_64"),
        all(target_os = "linux", target_arch = "aarch64"),
        all(target_os = "linux", target_arch = "x86_64"),
        all(target_os = "windows", target_arch = "aarch64"),
        all(target_os = "windows", target_arch = "x86_64"),
    )))]
    {
        "unknown/unknown"
    }
}

/// Normalized OS name (`macOS`, `Linux`, `Windows`) for `os.name` tags/attributes.
pub const fn normalized_os_name() -> &'static str {
    platform_name()
}

/// Normalized CPU architecture (`arm64`, `amd64`) for `device.arch` tags/attributes.
pub const fn normalized_device_arch() -> &'static str {
    #[cfg(target_arch = "aarch64")]
    {
        "arm64"
    }
    #[cfg(target_arch = "x86_64")]
    {
        "amd64"
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
    {
        "unknown"
    }
}

/// Resolves the normalized default GPU render backend (`metal`, `vulkan`, `dx12`,
/// or `software` when forced via `MERCURY_BGFX_BACKEND`/`MERCURY_RUNTIME_HOST_SOFTWARE`).
pub fn default_render_backend() -> &'static str {
    if is_truthy_env("MERCURY_RUNTIME_HOST_SOFTWARE") {
        return "software";
    }
    if let Ok(raw) = env::var("MERCURY_BGFX_BACKEND") {
        match raw.trim().to_ascii_lowercase().as_str() {
            "metal" => return "metal",
            "vulkan" | "vk" => return "vulkan",
            "dx12" | "d3d12" | "direct3d12" => return "dx12",
            "dx11" | "d3d11" | "direct3d11" => return "dx11",
            "opengl" | "gl" => return "opengl",
            "noop" | "software" => return "software",
            _ => {}
        }
    }
    #[cfg(target_os = "macos")]
    {
        "metal"
    }
    #[cfg(target_os = "windows")]
    {
        "dx12"
    }
    #[cfg(target_os = "linux")]
    {
        "vulkan"
    }
    #[cfg(not(any(target_os = "macos", target_os = "windows", target_os = "linux")))]
    {
        "unknown"
    }
}

/// Normalized default viewport surface path for the current host OS.
pub const fn default_surface_path() -> &'static str {
    #[cfg(target_os = "macos")]
    {
        "iosurface_zero_copy"
    }
    #[cfg(not(target_os = "macos"))]
    {
        "cpu_readback"
    }
}

fn scrub_prefix_at_boundary(input: &str, prefix: &str, replacement: &str) -> String {
    if input.is_empty() || prefix.is_empty() || !input.contains(prefix) {
        return input.to_owned();
    }
    let bytes = input.as_bytes();
    let pbytes = prefix.as_bytes();
    let mut out = String::with_capacity(input.len());
    let mut pos = 0usize;
    while pos < bytes.len() {
        if pos + pbytes.len() <= bytes.len() && &bytes[pos..pos + pbytes.len()] == pbytes {
            let start_ok = pos == 0 || is_path_boundary(bytes[pos - 1]) || bytes[pos - 1] == b'=';
            let end = pos + pbytes.len();
            let end_ok = end == bytes.len() || is_path_boundary(bytes[end]);
            if start_ok && end_ok {
                out.push_str(replacement);
                pos = end;
                continue;
            }
        }
        let ch = input[pos..].chars().next().unwrap();
        out.push(ch);
        pos += ch.len_utf8();
    }
    out
}

fn is_token_delim(b: u8) -> bool {
    b.is_ascii_whitespace()
        || matches!(
            b,
            b'"' | b'\'' | b'&' | b';' | b',' | b')' | b']' | b'}' | b'>'
        )
}

fn scrub_token_patterns(input: &str) -> String {
    let mut s = input.to_owned();

    // 1. Redact URL credentials (`scheme://userinfo@host` -> `scheme://[REDACTED]@host`).
    if s.contains("://") && s.contains('@') {
        let mut out = String::with_capacity(s.len());
        let mut i = 0usize;
        let bytes = s.as_bytes();
        while i < bytes.len() {
            if let Some(rel) = s[i..].find("://") {
                let scheme_end = i + rel + 3;
                out.push_str(&s[i..scheme_end]);
                let rest = &s[scheme_end..];
                // Scan authority up to first '/', '?', '#', or whitespace.
                let auth_len = rest
                    .bytes()
                    .position(|b| matches!(b, b'/' | b'?' | b'#') || b.is_ascii_whitespace())
                    .unwrap_or(rest.len());
                let authority = &rest[..auth_len];
                if let Some(at) = authority.rfind('@') {
                    out.push_str("[REDACTED]@");
                    out.push_str(&authority[at + 1..]);
                } else {
                    out.push_str(authority);
                }
                i = scheme_end + auth_len;
            } else {
                out.push_str(&s[i..]);
                break;
            }
        }
        s = out;
    }

    // 2. Redact `Bearer <token>`, `MERCURY_TOKEN=<val>`, `--token=<val>`, `--token <val>`,
    //    `?token=<val>`, and `&token=<val>`.
    let mut out = String::with_capacity(s.len());
    let bytes = s.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() {
        let rest = &s[i..];

        // Case-insensitive prefixes for Bearer / query token / MERCURY_TOKEN / --token
        let matched_prefix: Option<usize> = if rest.len() >= 7
            && rest[..7].eq_ignore_ascii_case("bearer ")
            && (i == 0 || !bytes[i - 1].is_ascii_alphanumeric())
        {
            Some(7)
        } else if rest.len() >= 14 && rest[..14].eq_ignore_ascii_case("mercury_token=") {
            Some(14)
        } else if rest.len() >= 14 && rest[..14].eq_ignore_ascii_case("mercury_token ") {
            Some(14)
        } else if rest.starts_with("--token=") {
            Some(8)
        } else if rest.starts_with("--token ") {
            Some(8)
        } else if rest.len() >= 7
            && (bytes[i] == b'?' || bytes[i] == b'&')
            && rest[1..7].eq_ignore_ascii_case("token=")
        {
            Some(7)
        } else {
            None
        };

        if let Some(plen) = matched_prefix {
            out.push_str(&s[i..i + plen]);
            let mut val_start = i + plen;
            // Skip any extra horizontal spaces after `--token ` or `Bearer `.
            while val_start < bytes.len() && bytes[val_start] == b' ' {
                out.push(' ');
                val_start += 1;
            }
            if val_start < bytes.len() && (bytes[val_start] == b'"' || bytes[val_start] == b'\'') {
                let quote = bytes[val_start];
                let mut j = val_start + 1;
                while j < bytes.len() && bytes[j] != quote {
                    j += 1;
                }
                if j < bytes.len() {
                    j += 1;
                }
                out.push_str("[REDACTED]");
                i = j;
            } else {
                let mut j = val_start;
                while j < bytes.len() && !is_token_delim(bytes[j]) {
                    j += 1;
                }
                if j > val_start {
                    out.push_str("[REDACTED]");
                    i = j;
                } else {
                    i = val_start;
                }
            }
            continue;
        }

        let ch = rest.chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

/// Scrubs user home directory (`$HOME` / `%USERPROFILE%`), temp directories
/// (`/private/tmp`, `/tmp`), and sensitive tokens/credentials from telemetry
/// messages, logs, breadcrumbs, and attributes.
pub fn scrub_telemetry_text(input: &str) -> String {
    let home = current_home_dir_string();
    scrub_telemetry_text_with(input, &home)
}

/// Testable overload of [`scrub_telemetry_text`] using an explicit `home_override`.
pub fn scrub_telemetry_text_with(input: &str, home_override: &str) -> String {
    if input.is_empty() {
        return String::new();
    }
    let home_scrubbed = scrub_home_path_with(input, home_override);
    let priv_tmp_scrubbed = scrub_prefix_at_boundary(&home_scrubbed, "/private/tmp", "<tmp>");
    let tmp_scrubbed = scrub_prefix_at_boundary(&priv_tmp_scrubbed, "/tmp", "<tmp>");
    scrub_token_patterns(&tmp_scrubbed)
}

/// Scrubs a loaded module or debug file path to its basename when it resides
/// under the user's home directory or a project `.mercury/` directory.
pub fn scrub_module_path(path: &str) -> String {
    let home = current_home_dir_string();
    scrub_module_path_with(path, &home)
}

/// Testable overload of [`scrub_module_path`].
pub fn scrub_module_path_with(path: &str, home_override: &str) -> String {
    if path.is_empty() {
        return String::new();
    }
    let home_scrubbed = scrub_home_path_with(path, home_override);
    let under_home = home_scrubbed != path;
    let in_mercury_cache = path.contains("/.mercury/") || path.contains("\\.mercury\\");
    if !under_home && !in_mercury_cache {
        return path.to_owned();
    }
    if let Some(sep) = path.rfind(['/', '\\'])
        && sep + 1 < path.len()
    {
        return path[sep + 1..].to_owned();
    }
    home_scrubbed
}

fn fnv1a64(text: &str) -> u64 {
    let mut hash: u64 = 0xcbf29ce484222325;
    for b in text.bytes() {
        hash ^= b as u64;
        hash = hash.wrapping_mul(0x100000001b3);
    }
    hash
}

/// Builds an isolated per-game/per-DSN Sentry database directory under `base_dir`
/// matching C++ `Mercury::Sentry::GameDatabasePath`.
pub fn game_database_path(base_dir: &Path, game_identifier: &str, effective_dsn: &str) -> PathBuf {
    let mut slug = String::with_capacity(48);
    let mut prev_dash = false;
    for b in game_identifier.bytes() {
        if b.is_ascii_alphanumeric() || b == b'_' || b == b'-' {
            if b == b'-' {
                if !slug.is_empty() && !prev_dash {
                    slug.push('-');
                    prev_dash = true;
                }
            } else {
                slug.push(b.to_ascii_lowercase() as char);
                prev_dash = false;
            }
        } else if !slug.is_empty() && !prev_dash {
            slug.push('-');
            prev_dash = true;
        }
        if slug.len() >= 48 {
            break;
        }
    }
    while slug.ends_with('-') {
        slug.pop();
    }
    if slug.is_empty() {
        slug.push_str("game");
    }
    let dsn_hash = format!("{:016x}", fnv1a64(effective_dsn));
    base_dir.join(format!("{slug}-{dsn_hash}"))
}

// ============================================================================
// Pluggable Telemetry / Sentry Backend & Manager
// ============================================================================

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SpanStatus {
    Ok,
    Error,
    Cancelled,
    Unknown,
}

/// Severity for opt-in structured Sentry Logs (only warn/error are forwarded).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TelemetryLogLevel {
    Warn,
    Error,
}

/// Configuration passed to [`TelemetryManager::init`].
#[derive(Clone, Debug)]
pub struct TelemetryConfig {
    pub dsn: String,
    pub release: String,
    pub environment: String,
    pub app_name: String,
    pub component: String,
    pub database_path: PathBuf,
    pub preferences: TelemetryPreferences,
    /// Legacy single-boolean consent (enables `crash_reports` and `session_health`).
    pub consent_given: bool,
    pub traces_sample_rate: f64,
    pub debug: bool,
}

impl Default for TelemetryConfig {
    fn default() -> Self {
        Self {
            dsn: String::new(),
            release: String::new(),
            environment: String::new(),
            app_name: String::new(),
            component: String::new(),
            database_path: PathBuf::new(),
            preferences: TelemetryPreferences::default(),
            consent_given: false,
            traces_sample_rate: DEFAULT_TRACES_SAMPLE_RATE,
            debug: false,
        }
    }
}

/// Resolved configuration handed to a [`TelemetryBackend`] once consent is granted.
#[derive(Clone, Debug)]
pub struct ResolvedTelemetryConfig {
    pub dsn: String,
    pub release: String,
    pub environment: String,
    pub app_name: String,
    pub component: String,
    pub database_path: PathBuf,
    pub traces_sample_rate: f64,
    pub debug: bool,
}

/// Handle representing an active performance transaction or child span.
pub trait TelemetrySpanHandle: Send + Sync {
    fn set_tag(&self, key: &str, value: &str);
    fn set_data(&self, key: &str, value: JsonValue);
    fn set_status(&self, status: SpanStatus);
    fn start_child(&self, op: &str, description: &str) -> Option<Box<dyn TelemetrySpanHandle>>;
    fn finish(self: Box<Self>);
    fn discard(self: Box<Self>);
}

/// Transport/SDK abstraction allowing optional integration with the `sentry` crate
/// (or a recording mock in tests) without coupling core logic to network crates.
pub trait TelemetryBackend: Send + Sync {
    fn start(&self, config: &ResolvedTelemetryConfig, prefs: TelemetryPreferences) -> bool;
    fn update_preferences(&self, prefs: TelemetryPreferences);
    fn set_tag(&self, key: &str, value: &str);
    fn add_breadcrumb(&self, category: &str, message: &str);
    fn capture_error(&self, logger: &str, message: &str) -> bool;
    fn capture_panic(&self, detail: &str) -> bool {
        self.capture_error("rust::panic", detail)
    }
    fn capture_log(
        &self,
        _level: TelemetryLogLevel,
        _source: &str,
        _message: &str,
        _attrs: &[(&str, &str)],
    ) -> bool {
        false
    }
    fn installation_user_id(&self) -> Option<String> {
        None
    }
    fn start_transaction(&self, name: &str, op: &str) -> Option<Box<dyn TelemetrySpanHandle>>;
    fn record_usage_count(&self, name: &str, value: i64, attrs: &[(&str, &str)]) -> bool;
    fn record_usage_distribution(
        &self,
        name: &str,
        value: f64,
        unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool;
    fn record_usage_gauge(
        &self,
        name: &str,
        value: f64,
        unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool;
    fn flush(&self, timeout_ms: u64) -> bool;
    fn shutdown(&self, end_session: bool);
}

/// Default no-op backend used when no external Sentry transport is registered.
#[derive(Default)]
pub struct NoopTelemetryBackend;

impl TelemetryBackend for NoopTelemetryBackend {
    fn start(&self, _config: &ResolvedTelemetryConfig, _prefs: TelemetryPreferences) -> bool {
        true
    }
    fn update_preferences(&self, _prefs: TelemetryPreferences) {}
    fn set_tag(&self, _key: &str, _value: &str) {}
    fn add_breadcrumb(&self, _category: &str, _message: &str) {}
    fn capture_error(&self, _logger: &str, _message: &str) -> bool {
        true
    }
    fn start_transaction(&self, _name: &str, _op: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
        None
    }
    fn record_usage_count(&self, _name: &str, _value: i64, _attrs: &[(&str, &str)]) -> bool {
        true
    }
    fn record_usage_distribution(
        &self,
        _name: &str,
        _value: f64,
        _unit: Option<&str>,
        _attrs: &[(&str, &str)],
    ) -> bool {
        true
    }
    fn record_usage_gauge(
        &self,
        _name: &str,
        _value: f64,
        _unit: Option<&str>,
        _attrs: &[(&str, &str)],
    ) -> bool {
        true
    }
    fn flush(&self, _timeout_ms: u64) -> bool {
        true
    }
    fn shutdown(&self, _end_session: bool) {}
}

// ============================================================================
// Real Sentry Rust SDK Backend (`SentryTelemetryBackend`)
// ============================================================================

struct SentryAtomicPrefs {
    crash_reports: AtomicBool,
    session_health: AtomicBool,
    performance_traces: AtomicBool,
    product_usage: AtomicBool,
    session_active: AtomicBool,
    allow_user_id: AtomicBool,
    traces_sample_rate_bits: AtomicU64,
}

impl SentryAtomicPrefs {
    fn new() -> Self {
        Self {
            crash_reports: AtomicBool::new(false),
            session_health: AtomicBool::new(false),
            performance_traces: AtomicBool::new(false),
            product_usage: AtomicBool::new(false),
            session_active: AtomicBool::new(false),
            allow_user_id: AtomicBool::new(false),
            traces_sample_rate_bits: AtomicU64::new(DEFAULT_TRACES_SAMPLE_RATE.to_bits()),
        }
    }

    fn store(&self, prefs: TelemetryPreferences) {
        self.crash_reports
            .store(prefs.crash_reports, Ordering::Release);
        self.session_health
            .store(prefs.session_health, Ordering::Release);
        self.performance_traces
            .store(prefs.performance_traces, Ordering::Release);
        self.product_usage
            .store(prefs.product_usage, Ordering::Release);
    }
}

fn to_sentry_span_status(status: SpanStatus) -> sentry::protocol::SpanStatus {
    match status {
        SpanStatus::Ok => sentry::protocol::SpanStatus::Ok,
        SpanStatus::Error => sentry::protocol::SpanStatus::InternalError,
        SpanStatus::Cancelled => sentry::protocol::SpanStatus::Cancelled,
        SpanStatus::Unknown => sentry::protocol::SpanStatus::UnknownError,
    }
}

fn scrub_json_value(v: JsonValue) -> JsonValue {
    match v {
        JsonValue::String(s) => JsonValue::String(scrub_home_path(&s)),
        JsonValue::Array(arr) => JsonValue::Array(arr.into_iter().map(scrub_json_value).collect()),
        JsonValue::Object(map) => JsonValue::Object(
            map.into_iter()
                .map(|(k, val)| (k, scrub_json_value(val)))
                .collect(),
        ),
        other => other,
    }
}

fn scrub_sentry_stacktrace(st: &mut sentry::protocol::Stacktrace) {
    for frame in &mut st.frames {
        if let Some(ref mut p) = frame.abs_path {
            *p = scrub_home_path(p);
        }
        if let Some(ref mut p) = frame.filename {
            *p = scrub_home_path(p);
        }
        if let Some(ref mut line) = frame.context_line {
            *line = scrub_home_path(line);
        }
        for line in &mut frame.pre_context {
            *line = scrub_home_path(line);
        }
        for line in &mut frame.post_context {
            *line = scrub_home_path(line);
        }
    }
}

fn should_attach_installation_user(config: &ResolvedTelemetryConfig) -> bool {
    if config.dsn.trim() == GAMES_DEFAULT_DSN {
        return false;
    }
    if config.component.eq_ignore_ascii_case("player")
        || config.component.eq_ignore_ascii_case("game")
        || config.app_name.eq_ignore_ascii_case("mercury_player")
    {
        return false;
    }
    true
}

fn scrub_sentry_event(mut event: sentry::protocol::Event<'static>) -> sentry::protocol::Event<'static> {
    // Preserve ONLY the opaque hashed installation `id` (when present) and strip
    // email, username, ip_address, geo, and all other fields (PRIVACY.md v5).
    event.user = event.user.and_then(|u| {
        u.id.filter(|id| !id.is_empty()).map(|id| sentry::User {
            id: Some(id),
            ..Default::default()
        })
    });

    if let Some(ref mut msg) = event.message {
        *msg = scrub_telemetry_text(msg);
    }
    if let Some(ref mut logentry) = event.logentry {
        logentry.message = scrub_telemetry_text(&logentry.message);
    }
    for exc in &mut event.exception.values {
        if let Some(ref mut val) = exc.value {
            *val = scrub_telemetry_text(val);
        }
        if let Some(ref mut st) = exc.stacktrace {
            scrub_sentry_stacktrace(st);
        }
    }
    for thread in &mut event.threads.values {
        if let Some(ref mut st) = thread.stacktrace {
            scrub_sentry_stacktrace(st);
        }
    }
    for crumb in &mut event.breadcrumbs.values {
        if let Some(ref mut msg) = crumb.message {
            *msg = scrub_telemetry_text(msg);
        }
    }
    for val in event.tags.values_mut() {
        *val = scrub_telemetry_text(val);
    }
    for img in &mut event.debug_meta.to_mut().images {
        match img {
            sentry::protocol::DebugImage::Apple(a) => {
                a.name = scrub_module_path(&a.name);
            }
            sentry::protocol::DebugImage::Symbolic(s) => {
                s.name = scrub_module_path(&s.name);
                if let Some(ref mut df) = s.debug_file {
                    *df = scrub_module_path(df);
                }
            }
            sentry::protocol::DebugImage::Wasm(w) => {
                w.name = scrub_module_path(&w.name);
                if let Some(ref mut df) = w.debug_file {
                    *df = scrub_module_path(df);
                }
            }
            sentry::protocol::DebugImage::Proguard(_) => {}
        }
    }
    event
}

fn scrub_sentry_log(mut log: sentry::protocol::Log) -> sentry::protocol::Log {
    log.body = scrub_telemetry_text(&log.body);
    for attr in log.attributes.values_mut() {
        if let sentry::protocol::Value::String(ref s) = attr.0 {
            attr.0 = sentry::protocol::Value::String(scrub_telemetry_text(s));
        }
    }
    log
}

fn scrub_sentry_metric(mut metric: sentry::protocol::Metric) -> sentry::protocol::Metric {
    for attr in metric.attributes.values_mut() {
        if let sentry::protocol::Value::String(ref s) = attr.0 {
            attr.0 = sentry::protocol::Value::String(scrub_telemetry_text(s));
        }
    }
    metric
}

fn parse_sentry_unit(unit: &str) -> Option<sentry::protocol::Unit> {
    let trimmed = unit.trim();
    if trimmed.is_empty() || trimmed.eq_ignore_ascii_case("none") {
        return None;
    }
    Some(sentry::protocol::Unit::from(Cow::Owned(trimmed.to_owned())))
}

/// Loads or lazily generates a local anonymous random installation UUID (`did`)
/// inside `database_path` only once `session_health` is opted in.
fn load_or_create_installation_id(database_path: &Path) -> String {
    let id_path = if database_path.as_os_str().is_empty() {
        None
    } else {
        Some(database_path.join("installation_id"))
    };
    if let Some(ref p) = id_path
        && let Ok(existing) = fs::read_to_string(p)
    {
        let trimmed = existing.trim();
        if !trimmed.is_empty() && trimmed.len() <= 64 {
            return trimmed.to_owned();
        }
    }
    let generated = sentry::types::Uuid::new_v4().to_string();
    if let Some(ref p) = id_path {
        if let Some(parent) = p.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let _ = write_file_atomic(p, format!("{generated}\n").as_bytes());
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt as _;
            let _ = fs::set_permissions(p, fs::Permissions::from_mode(0o600));
        }
    }
    generated
}

struct SentrySpanHandle {
    inner: Mutex<Option<sentry::TransactionOrSpan>>,
}

impl SentrySpanHandle {
    fn new(tx_or_span: sentry::TransactionOrSpan) -> Self {
        Self {
            inner: Mutex::new(Some(tx_or_span)),
        }
    }
}

impl TelemetrySpanHandle for SentrySpanHandle {
    fn set_tag(&self, key: &str, value: &str) {
        if key.is_empty() {
            return;
        }
        let scrubbed = scrub_home_path(value);
        if let Ok(guard) = self.inner.lock()
            && let Some(ref handle) = *guard
        {
            handle.set_tag(key, scrubbed);
        }
    }

    fn set_data(&self, key: &str, value: JsonValue) {
        if key.is_empty() {
            return;
        }
        let scrubbed = scrub_json_value(value);
        if let Ok(guard) = self.inner.lock()
            && let Some(ref handle) = *guard
        {
            handle.set_data(key, scrubbed);
        }
    }

    fn set_status(&self, status: SpanStatus) {
        if let Ok(guard) = self.inner.lock()
            && let Some(ref handle) = *guard
        {
            handle.set_status(to_sentry_span_status(status));
        }
    }

    fn start_child(&self, op: &str, description: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
        let scrubbed = scrub_home_path(description);
        let guard = self.inner.lock().ok()?;
        let handle = guard.as_ref()?;
        let child = handle.start_child(op, &scrubbed);
        Some(Box::new(SentrySpanHandle::new(
            sentry::TransactionOrSpan::Span(child),
        )))
    }

    fn finish(self: Box<Self>) {
        if let Ok(mut guard) = self.inner.lock()
            && let Some(handle) = guard.take()
        {
            handle.finish();
        }
    }

    fn discard(self: Box<Self>) {
        if let Ok(mut guard) = self.inner.lock() {
            // Dropping TransactionOrSpan without calling `.finish()` discards it.
            let _ = guard.take();
        }
    }
}

/// Real Sentry Rust SDK backend implementing [`TelemetryBackend`].
///
/// Enforces strict per-category gating (`crash_reports`, `session_health`,
/// `performance_traces`, `product_usage`), home-path & debug-image scrubbing,
/// anonymous release-health sessions without user IDs on crash events, and
/// clean flushing on shutdown.
pub struct SentryTelemetryBackend {
    guard: Mutex<Option<sentry::ClientInitGuard>>,
    database_path: Mutex<PathBuf>,
    hashed_user_id: Mutex<Option<String>>,
    prefs: Arc<SentryAtomicPrefs>,
    transport_factory: Option<Arc<dyn sentry::TransportFactory>>,
}

impl Default for SentryTelemetryBackend {
    fn default() -> Self {
        Self::new()
    }
}

impl SentryTelemetryBackend {
    pub fn new() -> Self {
        Self {
            guard: Mutex::new(None),
            database_path: Mutex::new(PathBuf::new()),
            hashed_user_id: Mutex::new(None),
            prefs: Arc::new(SentryAtomicPrefs::new()),
            transport_factory: None,
        }
    }

    /// Creates a backend with a custom Sentry [`sentry::TransportFactory`]
    /// (for offline/mock-transport integration tests).
    pub fn with_transport_factory(factory: Arc<dyn sentry::TransportFactory>) -> Self {
        Self {
            guard: Mutex::new(None),
            database_path: Mutex::new(PathBuf::new()),
            hashed_user_id: Mutex::new(None),
            prefs: Arc::new(SentryAtomicPrefs::new()),
            transport_factory: Some(factory),
        }
    }

    fn apply_scope_user(&self) {
        if !self.prefs.allow_user_id.load(Ordering::Acquire) {
            *self
                .hashed_user_id
                .lock()
                .unwrap_or_else(|e| e.into_inner()) = None;
            sentry::configure_scope(|scope| {
                scope.set_user(None);
            });
            return;
        }
        let hashed = {
            let mut slot = self
                .hashed_user_id
                .lock()
                .unwrap_or_else(|e| e.into_inner());
            if let Some(ref existing) = *slot {
                existing.clone()
            } else {
                let db_path = self
                    .database_path
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .clone();
                let did = load_or_create_installation_id(&db_path);
                let h = hash_editor_installation_id(&did);
                *slot = Some(h.clone());
                h
            }
        };
        sentry::configure_scope(move |scope| {
            scope.set_user(Some(sentry::User {
                id: Some(hashed),
                ..Default::default()
            }));
        });
    }

    fn start_session_if_needed(&self) {
        if !self.prefs.session_health.load(Ordering::Acquire) {
            return;
        }
        if self.prefs.session_active.swap(true, Ordering::AcqRel) {
            return;
        }
        if self.prefs.allow_user_id.load(Ordering::Acquire) {
            self.apply_scope_user();
            sentry::start_session();
        } else {
            // Keep mercury-games strictly anonymous (user = None).
            sentry::configure_scope(|scope| {
                scope.set_user(None);
            });
            sentry::start_session();
        }
    }

    fn end_session_if_active(&self, status: Option<sentry::protocol::SessionStatus>) {
        if !self.prefs.session_active.swap(false, Ordering::AcqRel) {
            return;
        }
        match status {
            Some(st) => sentry::end_session_with_status(st),
            None => sentry::end_session(),
        }
    }
}

impl TelemetryBackend for SentryTelemetryBackend {
    fn start(&self, config: &ResolvedTelemetryConfig, prefs: TelemetryPreferences) -> bool {
        let Ok(parsed_dsn) = config.dsn.parse::<sentry::types::Dsn>() else {
            return false;
        };

        let allow_user_id = should_attach_installation_user(config);
        self.prefs.store(prefs);
        self.prefs
            .allow_user_id
            .store(allow_user_id, Ordering::Release);
        self.prefs
            .traces_sample_rate_bits
            .store(config.traces_sample_rate.to_bits(), Ordering::Release);
        *self
            .database_path
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = config.database_path.clone();

        let before_send_prefs = Arc::clone(&self.prefs);
        let sampler_prefs = Arc::clone(&self.prefs);
        let metric_prefs = Arc::clone(&self.prefs);
        let log_prefs = Arc::clone(&self.prefs);

        let mut opts = sentry::ClientOptions::new();
        opts.dsn = Some(parsed_dsn);
        opts.debug = config.debug;
        opts.release = if config.release.is_empty() {
            None
        } else {
            Some(Cow::Owned(config.release.clone()))
        };
        opts.environment = if config.environment.is_empty() {
            None
        } else {
            Some(Cow::Owned(config.environment.clone()))
        };
        opts.attach_stacktrace = true;
        opts.send_default_pii = false;
        opts.server_name = Some(Cow::Borrowed("mercury-editor"));
        opts.auto_session_tracking = false;
        opts.session_mode = sentry::SessionMode::Application;
        opts.shutdown_timeout = Duration::from_millis(SHUTDOWN_TIMEOUT_MS);
        opts.traces_sampling_strategy =
            sentry::TracesSamplingStrategy::Function(Arc::new(move |ctx| {
                if !sampler_prefs.performance_traces.load(Ordering::Acquire) {
                    return 0.0;
                }
                if ctx.sampled() == Some(false) {
                    return 0.0;
                }
                f64::from_bits(
                    sampler_prefs
                        .traces_sample_rate_bits
                        .load(Ordering::Acquire),
                ) as f32
            }));
        opts.before_send = Some(Arc::new(move |event| {
            if !before_send_prefs.crash_reports.load(Ordering::Acquire) {
                return None;
            }
            let mut scrubbed = scrub_sentry_event(event);
            if !before_send_prefs.allow_user_id.load(Ordering::Acquire) {
                scrubbed.user = None;
            }
            Some(scrubbed)
        }));
        opts.before_send_log = Some(Arc::new(move |log| {
            if !log_prefs.crash_reports.load(Ordering::Acquire) || is_disabled_by_env() {
                return None;
            }
            if !matches!(
                log.level,
                sentry::protocol::LogLevel::Warn
                    | sentry::protocol::LogLevel::Error
                    | sentry::protocol::LogLevel::Fatal
            ) {
                return None;
            }
            Some(scrub_sentry_log(log))
        }));
        opts.before_send_metric = Some(Arc::new(move |metric| {
            if !metric_prefs.product_usage.load(Ordering::Acquire) {
                return None;
            }
            Some(scrub_sentry_metric(metric))
        }));
        opts.transport = self.transport_factory.clone();
        // Keep default integrations (backtrace, contexts, debug-images); panic
        // feature is disabled in Cargo.toml so our CrashReportStore panic hook
        // captures panics once without duplicates.
        opts.default_integrations = true;

        let client_guard = sentry::init(opts);
        if !client_guard.is_enabled() {
            return false;
        }
        self.apply_scope_user();
        *self.guard.lock().unwrap_or_else(|e| e.into_inner()) = Some(client_guard);

        if prefs.session_health {
            self.start_session_if_needed();
        }
        true
    }

    fn update_preferences(&self, prefs: TelemetryPreferences) {
        self.prefs.store(prefs);
        if prefs.session_health {
            self.start_session_if_needed();
        } else {
            self.end_session_if_active(None);
        }
    }

    fn set_tag(&self, key: &str, value: &str) {
        if key.is_empty() {
            return;
        }
        let k = key.to_owned();
        let v = scrub_home_path(value);
        sentry::configure_scope(move |scope| {
            scope.set_tag(&k, v);
        });
    }

    fn add_breadcrumb(&self, category: &str, message: &str) {
        if !self.prefs.crash_reports.load(Ordering::Acquire) || message.is_empty() {
            return;
        }
        sentry::add_breadcrumb(sentry::Breadcrumb {
            category: if category.is_empty() {
                None
            } else {
                Some(category.to_owned())
            },
            message: Some(scrub_home_path(message)),
            level: sentry::Level::Info,
            ..Default::default()
        });
    }

    fn capture_error(&self, logger: &str, message: &str) -> bool {
        if !self.prefs.crash_reports.load(Ordering::Acquire) || message.is_empty() {
            return false;
        }
        let scrubbed = scrub_home_path(message);
        let event = sentry::protocol::Event {
            logger: if logger.is_empty() {
                None
            } else {
                Some(logger.to_owned())
            },
            message: Some(scrubbed),
            level: sentry::Level::Error,
            ..Default::default()
        };
        sentry::capture_event(event);
        true
    }

    fn capture_panic(&self, detail: &str) -> bool {
        if !self.prefs.crash_reports.load(Ordering::Acquire) || detail.is_empty() {
            return false;
        }
        let scrubbed = scrub_telemetry_text(detail);
        let event = sentry::protocol::Event {
            logger: Some("rust::panic".to_owned()),
            level: sentry::Level::Fatal,
            exception: vec![sentry::protocol::Exception {
                ty: "panic".to_owned(),
                value: Some(scrubbed),
                mechanism: Some(sentry::protocol::Mechanism {
                    ty: "panic".to_owned(),
                    handled: Some(false),
                    ..Default::default()
                }),
                stacktrace: sentry::integrations::backtrace::current_stacktrace(),
                ..Default::default()
            }]
            .into(),
            ..Default::default()
        };
        sentry::capture_event(event);
        self.end_session_if_active(Some(sentry::protocol::SessionStatus::Crashed));
        true
    }

    fn capture_log(
        &self,
        level: TelemetryLogLevel,
        source: &str,
        message: &str,
        attrs: &[(&str, &str)],
    ) -> bool {
        if !self.prefs.crash_reports.load(Ordering::Acquire)
            || is_disabled_by_env()
            || message.is_empty()
        {
            return false;
        }
        let mut attributes = sentry::protocol::Map::new();
        if !source.is_empty() {
            attributes.insert(
                "log.source".to_owned(),
                sentry::protocol::LogAttribute(sentry::protocol::Value::from(
                    scrub_telemetry_text(source),
                )),
            );
        }
        for (k, v) in attrs {
            if !k.is_empty() {
                attributes.insert(
                    (*k).to_owned(),
                    sentry::protocol::LogAttribute(sentry::protocol::Value::from(
                        scrub_telemetry_text(v),
                    )),
                );
            }
        }
        let log = sentry::protocol::Log {
            level: match level {
                TelemetryLogLevel::Warn => sentry::protocol::LogLevel::Warn,
                TelemetryLogLevel::Error => sentry::protocol::LogLevel::Error,
            },
            body: scrub_telemetry_text(message),
            trace_id: None,
            timestamp: SystemTime::now(),
            severity_number: None,
            attributes,
        };
        sentry::Hub::current().capture_log(log);
        true
    }

    fn installation_user_id(&self) -> Option<String> {
        self.hashed_user_id
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    fn start_transaction(&self, name: &str, op: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
        if !self.prefs.performance_traces.load(Ordering::Acquire) {
            return None;
        }
        let scrubbed_name = scrub_telemetry_text(name);
        // When running inside a distributed trace (e.g. CLI -> Editor gRPC call
        // continued in `mercury-rpc`), attach as a child span of the active trace
        // so `rpc.tool` spans appear under the caller's trace tree.
        let active_parent = sentry::configure_scope(|scope| scope.get_span());
        let handle = if let Some(parent) = active_parent {
            sentry::TransactionOrSpan::Span(parent.start_child(op, &scrubbed_name))
        } else {
            let ctx = sentry::TransactionContext::new(&scrubbed_name, op);
            sentry::TransactionOrSpan::Transaction(sentry::start_transaction(ctx))
        };
        Some(Box::new(SentrySpanHandle::new(handle)))
    }

    fn record_usage_count(&self, name: &str, value: i64, attrs: &[(&str, &str)]) -> bool {
        if !self.prefs.product_usage.load(Ordering::Acquire) || name.is_empty() {
            return false;
        }
        let mut m = sentry::metrics::counter(name.to_owned(), value as f64);
        for (k, v) in attrs {
            if !k.is_empty() {
                m = m.attribute((*k).to_owned(), scrub_home_path(v));
            }
        }
        m.capture();
        true
    }

    fn record_usage_distribution(
        &self,
        name: &str,
        value: f64,
        unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool {
        if !self.prefs.product_usage.load(Ordering::Acquire) || name.is_empty() || !value.is_finite()
        {
            return false;
        }
        let mut m = sentry::metrics::distribution(name.to_owned(), value);
        if let Some(u) = unit.and_then(parse_sentry_unit) {
            m = m.unit(u);
        }
        for (k, v) in attrs {
            if !k.is_empty() {
                m = m.attribute((*k).to_owned(), scrub_home_path(v));
            }
        }
        m.capture();
        true
    }

    fn record_usage_gauge(
        &self,
        name: &str,
        value: f64,
        unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool {
        if !self.prefs.product_usage.load(Ordering::Acquire) || name.is_empty() || !value.is_finite()
        {
            return false;
        }
        let mut m = sentry::metrics::gauge(name.to_owned(), value);
        if let Some(u) = unit.and_then(parse_sentry_unit) {
            m = m.unit(u);
        }
        for (k, v) in attrs {
            if !k.is_empty() {
                m = m.attribute((*k).to_owned(), scrub_home_path(v));
            }
        }
        m.capture();
        true
    }

    fn flush(&self, timeout_ms: u64) -> bool {
        let guard = self.guard.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(ref client_guard) = *guard {
            return client_guard.flush(Some(Duration::from_millis(timeout_ms)));
        }
        true
    }

    fn shutdown(&self, end_session: bool) {
        if end_session {
            self.end_session_if_active(None);
        } else {
            self.prefs.session_active.store(false, Ordering::Release);
        }
        self.prefs.store(TelemetryPreferences::all_disabled());
        self.prefs.allow_user_id.store(false, Ordering::Release);
        *self
            .hashed_user_id
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = None;
        sentry::configure_scope(|scope| {
            scope.set_user(None);
        });
        let taken = self.guard.lock().unwrap_or_else(|e| e.into_inner()).take();
        if let Some(client_guard) = taken {
            let _ = client_guard.flush(Some(Duration::from_millis(SHUTDOWN_TIMEOUT_MS)));
            drop(client_guard);
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct RecordedTelemetryState {
    pub started_count: usize,
    pub shutdown_count: usize,
    pub last_config_dsn: Option<String>,
    pub tags: BTreeMap<String, String>,
    pub breadcrumbs: Vec<(String, String)>,
    pub errors: Vec<(String, String)>,
    pub logs: Vec<(TelemetryLogLevel, String, String, Vec<(String, String)>)>,
    pub transactions: Vec<(String, String)>,
    pub span_tags: Vec<(String, String)>,
    pub metrics: Vec<String>,
    pub metric_attrs: Vec<(String, Vec<(String, String)>)>,
}

struct RecordingSpan {
    state: Arc<Mutex<RecordedTelemetryState>>,
}

impl TelemetrySpanHandle for RecordingSpan {
    fn set_tag(&self, key: &str, value: &str) {
        if let Ok(mut st) = self.state.lock() {
            st.span_tags.push((key.to_owned(), value.to_owned()));
        }
    }
    fn set_data(&self, _key: &str, _value: JsonValue) {}
    fn set_status(&self, _status: SpanStatus) {}
    fn start_child(&self, _op: &str, _description: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
        Some(Box::new(RecordingSpan {
            state: Arc::clone(&self.state),
        }))
    }
    fn finish(self: Box<Self>) {}
    fn discard(self: Box<Self>) {}
}

/// In-memory recording backend useful for tests and local telemetry diagnostics.
#[derive(Default)]
pub struct RecordingTelemetryBackend {
    pub state: Arc<Mutex<RecordedTelemetryState>>,
}

impl TelemetryBackend for RecordingTelemetryBackend {
    fn start(&self, config: &ResolvedTelemetryConfig, _prefs: TelemetryPreferences) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.started_count += 1;
        st.last_config_dsn = Some(config.dsn.clone());
        true
    }

    fn update_preferences(&self, _prefs: TelemetryPreferences) {}

    fn set_tag(&self, key: &str, value: &str) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.tags.insert(key.to_owned(), value.to_owned());
    }

    fn add_breadcrumb(&self, category: &str, message: &str) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.breadcrumbs
            .push((category.to_owned(), message.to_owned()));
    }

    fn capture_error(&self, logger: &str, message: &str) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.errors.push((logger.to_owned(), message.to_owned()));
        true
    }

    fn capture_log(
        &self,
        level: TelemetryLogLevel,
        source: &str,
        message: &str,
        attrs: &[(&str, &str)],
    ) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.logs.push((
            level,
            source.to_owned(),
            message.to_owned(),
            attrs
                .iter()
                .map(|(k, v)| ((*k).to_owned(), (*v).to_owned()))
                .collect(),
        ));
        true
    }

    fn start_transaction(&self, name: &str, op: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.transactions.push((name.to_owned(), op.to_owned()));
        Some(Box::new(RecordingSpan {
            state: Arc::clone(&self.state),
        }))
    }

    fn record_usage_count(&self, name: &str, value: i64, attrs: &[(&str, &str)]) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.metrics.push(format!("count:{name}={value}"));
        st.metric_attrs.push((
            name.to_owned(),
            attrs
                .iter()
                .map(|(k, v)| ((*k).to_owned(), (*v).to_owned()))
                .collect(),
        ));
        true
    }

    fn record_usage_distribution(
        &self,
        name: &str,
        value: f64,
        _unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.metrics.push(format!("dist:{name}={value}"));
        st.metric_attrs.push((
            name.to_owned(),
            attrs
                .iter()
                .map(|(k, v)| ((*k).to_owned(), (*v).to_owned()))
                .collect(),
        ));
        true
    }

    fn record_usage_gauge(
        &self,
        name: &str,
        value: f64,
        _unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.metrics.push(format!("gauge:{name}={value}"));
        st.metric_attrs.push((
            name.to_owned(),
            attrs
                .iter()
                .map(|(k, v)| ((*k).to_owned(), (*v).to_owned()))
                .collect(),
        ));
        true
    }

    fn flush(&self, _timeout_ms: u64) -> bool {
        true
    }

    fn shutdown(&self, _end_session: bool) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.shutdown_count += 1;
    }
}

struct TelemetryInner {
    config: Option<TelemetryConfig>,
    pending_tags: BTreeMap<String, String>,
    prefs: TelemetryPreferences,
    initialized: bool,
}

/// Strictly opt-in telemetry controller matching C++ `Mercury::Sentry`.
///
/// Enforces lazy initialization (never initializes backend or creates database
/// directory on disk until at least one category is enabled and env opt-outs
/// are absent), independent per-category gating, and home-path scrubbing.
pub struct TelemetryManager {
    backend: Arc<dyn TelemetryBackend>,
    inner: Mutex<TelemetryInner>,
}

impl TelemetryManager {
    pub fn new(backend: Arc<dyn TelemetryBackend>) -> Self {
        Self {
            backend,
            inner: Mutex::new(TelemetryInner {
                config: None,
                pending_tags: BTreeMap::new(),
                prefs: TelemetryPreferences::default(),
                initialized: false,
            }),
        }
    }

    pub fn noop() -> Self {
        Self::new(Arc::new(NoopTelemetryBackend))
    }

    fn effective_config_prefs(config: &TelemetryConfig) -> TelemetryPreferences {
        if config.preferences.any_enabled() {
            config.preferences
        } else if config.consent_given {
            TelemetryPreferences {
                crash_reports: true,
                session_health: true,
                performance_traces: false,
                product_usage: false,
            }
        } else {
            TelemetryPreferences::all_disabled()
        }
    }

    fn start_locked(&self, inner: &mut TelemetryInner, prefs: TelemetryPreferences) -> bool {
        if inner.initialized {
            return true;
        }
        let Some(cfg) = inner.config.as_ref() else {
            inner.prefs = TelemetryPreferences::all_disabled();
            return false;
        };
        if is_disabled_by_env() || !prefs.any_enabled() {
            inner.prefs = TelemetryPreferences::all_disabled();
            return false;
        }
        let mut effective_dsn = cfg.dsn.trim().to_owned();
        if let Ok(env_dsn) = env::var("MERCURY_SENTRY_DSN") {
            let trimmed = env_dsn.trim();
            if !trimmed.is_empty() {
                effective_dsn = trimmed.to_owned();
            }
        }
        if effective_dsn.is_empty() || !is_valid_dsn(&effective_dsn) {
            inner.prefs = TelemetryPreferences::all_disabled();
            return false;
        }

        if !cfg.database_path.as_os_str().is_empty() {
            let _ = fs::create_dir_all(&cfg.database_path);
        }

        let resolved = ResolvedTelemetryConfig {
            dsn: effective_dsn,
            release: cfg.release.clone(),
            environment: resolve_environment(&cfg.environment, &cfg.release),
            app_name: cfg.app_name.clone(),
            component: cfg.component.clone(),
            database_path: cfg.database_path.clone(),
            traces_sample_rate: resolve_traces_sample_rate(cfg.traces_sample_rate),
            debug: cfg.debug || is_truthy_env("MERCURY_SENTRY_DEBUG"),
        };

        if !self.backend.start(&resolved, prefs) {
            inner.prefs = TelemetryPreferences::all_disabled();
            return false;
        }

        inner.initialized = true;
        inner.prefs = prefs;

        if !resolved.component.is_empty() {
            self.backend.set_tag("component", &resolved.component);
        }
        if !resolved.app_name.is_empty() {
            self.backend.set_tag("app_name", &resolved.app_name);
        }
        self.backend.set_tag("platform", normalized_platform());
        self.backend.set_tag("os.name", normalized_os_name());
        self.backend.set_tag("device.arch", normalized_device_arch());
        self.backend.set_tag("os_name", platform_name());
        self.backend.set_tag("arch", arch_name());

        for (k, v) in &inner.pending_tags {
            self.backend.set_tag(k, v);
        }
        true
    }

    /// Configures telemetry. Returns `true` if the backend started immediately.
    pub fn init(&self, config: TelemetryConfig) -> bool {
        let mut inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if inner.initialized {
            return true;
        }
        if is_disabled_by_env() {
            inner.prefs = TelemetryPreferences::all_disabled();
            inner.config = None;
            return false;
        }
        let mut effective_dsn = config.dsn.trim().to_owned();
        if let Ok(env_dsn) = env::var("MERCURY_SENTRY_DSN") {
            let trimmed = env_dsn.trim();
            if !trimmed.is_empty() {
                effective_dsn = trimmed.to_owned();
            }
        }
        if effective_dsn.is_empty() || !is_valid_dsn(&effective_dsn) {
            inner.prefs = TelemetryPreferences::all_disabled();
            inner.config = None;
            return false;
        }

        let prefs = Self::effective_config_prefs(&config);
        inner.config = Some(config);
        if !prefs.any_enabled() {
            inner.prefs = TelemetryPreferences::all_disabled();
            return false;
        }
        self.start_locked(&mut inner, prefs)
    }

    /// Dynamically updates the 4 granular telemetry toggles.
    pub fn set_preferences(&self, prefs: TelemetryPreferences) {
        let mut inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !prefs.any_enabled() || is_disabled_by_env() {
            inner.prefs = TelemetryPreferences::all_disabled();
            if inner.initialized {
                inner.initialized = false;
                self.backend.shutdown(false);
            }
            return;
        }
        if !inner.initialized {
            let _ = self.start_locked(&mut inner, prefs);
            return;
        }
        inner.prefs = prefs;
        self.backend.update_preferences(prefs);
    }

    /// Applies preferences gated by `policy_version >= CURRENT_PRIVACY_POLICY_VERSION`.
    pub fn apply_settings_preferences(&self, raw: TelemetryPreferences, policy_version: i32) {
        self.set_preferences(effective_telemetry_preferences(raw, policy_version));
    }

    /// Legacy single-boolean consent toggle (`true` -> crash_reports + session_health).
    pub fn set_consent(&self, allowed: bool) {
        let prefs = if allowed {
            TelemetryPreferences {
                crash_reports: true,
                session_health: true,
                performance_traces: false,
                product_usage: false,
            }
        } else {
            TelemetryPreferences::all_disabled()
        };
        self.set_preferences(prefs);
    }

    pub fn preferences(&self) -> TelemetryPreferences {
        self.inner.lock().unwrap_or_else(|e| e.into_inner()).prefs
    }

    pub fn has_consent(&self) -> bool {
        self.preferences().any_enabled()
    }

    pub fn is_initialized(&self) -> bool {
        self.inner
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .initialized
    }

    pub fn crash_reports_enabled(&self) -> bool {
        self.preferences().crash_reports
    }

    pub fn session_health_enabled(&self) -> bool {
        self.preferences().session_health
    }

    pub fn performance_traces_enabled(&self) -> bool {
        self.preferences().performance_traces
    }

    pub fn product_usage_enabled(&self) -> bool {
        self.preferences().product_usage
    }

    pub fn set_tag(&self, key: &str, value: &str) {
        if key.is_empty() {
            return;
        }
        let scrubbed = scrub_home_path(value);
        let mut inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        inner.pending_tags.insert(key.to_owned(), scrubbed.clone());
        if inner.initialized {
            self.backend.set_tag(key, &scrubbed);
        }
    }

    pub fn add_breadcrumb(&self, category: &str, message: &str) {
        if message.is_empty() {
            return;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.crash_reports {
            return;
        }
        let scrubbed = scrub_home_path(message);
        self.backend.add_breadcrumb(category, &scrubbed);
    }

    pub fn capture_error(&self, logger: &str, message: &str) -> bool {
        if message.is_empty() {
            return false;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.crash_reports {
            return false;
        }
        let scrubbed = scrub_home_path(message);
        self.backend.capture_error(logger, &scrubbed)
    }

    pub fn capture_panic(&self, detail: &str) -> bool {
        if detail.is_empty() {
            return false;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.crash_reports {
            return false;
        }
        let scrubbed = scrub_telemetry_text(detail);
        self.backend.capture_panic(&scrubbed)
    }

    /// Forwards a scrubbed warn/error diagnostic log to Sentry Logs, correlated
    /// to the active trace and strictly gated on `crash_reports` consent and
    /// environment opt-outs (`MERCURY_DISABLE_SENTRY`, `DO_NOT_TRACK`).
    pub fn capture_log(
        &self,
        level: TelemetryLogLevel,
        source: &str,
        message: &str,
        attrs: &[(&str, &str)],
    ) -> bool {
        if message.is_empty() || is_disabled_by_env() {
            return false;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.crash_reports {
            return false;
        }
        let scrubbed_msg = scrub_telemetry_text(message);
        let owned = Self::enrich_platform_attrs(attrs);
        let refs: Vec<(&str, &str)> = owned.iter().map(|(k, v)| (*k, v.as_str())).collect();
        self.backend.capture_log(level, source, &scrubbed_msg, &refs)
    }

    pub fn log_warn(&self, source: &str, message: &str) -> bool {
        self.capture_log(TelemetryLogLevel::Warn, source, message, &[])
    }

    pub fn log_error(&self, source: &str, message: &str) -> bool {
        self.capture_log(TelemetryLogLevel::Error, source, message, &[])
    }

    /// Returns the opaque hashed installation ID attached to the active
    /// `mercury-editor` Sentry scope (`None` when disabled or for `mercury-games`).
    pub fn installation_user_id(&self) -> Option<String> {
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.any_enabled() {
            return None;
        }
        self.backend.installation_user_id()
    }

    fn enrich_platform_attrs<'a>(attrs: &[(&'a str, &str)]) -> Vec<(&'a str, String)> {
        let mut owned: Vec<(&'a str, String)> = Vec::with_capacity(attrs.len() + 3);
        let mut has_platform = false;
        let mut has_os_name = false;
        let mut has_device_arch = false;
        for (k, v) in attrs {
            if k.is_empty() {
                continue;
            }
            match *k {
                "platform" => has_platform = true,
                "os.name" => has_os_name = true,
                "device.arch" => has_device_arch = true,
                _ => {}
            }
            owned.push((*k, scrub_telemetry_text(v)));
        }
        if !has_platform {
            owned.push(("platform", normalized_platform().to_owned()));
        }
        if !has_os_name {
            owned.push(("os.name", normalized_os_name().to_owned()));
        }
        if !has_device_arch {
            owned.push(("device.arch", normalized_device_arch().to_owned()));
        }
        owned
    }

    pub fn start_transaction(&self, name: &str, op: &str) -> Option<Box<dyn TelemetrySpanHandle>> {
        if name.is_empty() || op.is_empty() {
            return None;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.performance_traces {
            return None;
        }
        let scrubbed = scrub_telemetry_text(name);
        let handle = self.backend.start_transaction(&scrubbed, op)?;
        handle.set_tag("platform", normalized_platform());
        handle.set_tag("os.name", normalized_os_name());
        handle.set_tag("device.arch", normalized_device_arch());
        Some(handle)
    }

    pub fn record_usage_count(&self, name: &str, value: i64, attrs: &[(&str, &str)]) -> bool {
        if name.is_empty() {
            return false;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.product_usage {
            return false;
        }
        let owned = Self::enrich_platform_attrs(attrs);
        let refs: Vec<(&str, &str)> = owned.iter().map(|(k, v)| (*k, v.as_str())).collect();
        self.backend.record_usage_count(name, value, &refs)
    }

    pub fn record_usage_distribution(
        &self,
        name: &str,
        value: f64,
        unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool {
        if name.is_empty() || !value.is_finite() {
            return false;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.product_usage {
            return false;
        }
        let owned = Self::enrich_platform_attrs(attrs);
        let refs: Vec<(&str, &str)> = owned.iter().map(|(k, v)| (*k, v.as_str())).collect();
        self.backend
            .record_usage_distribution(name, value, unit, &refs)
    }

    pub fn record_usage_gauge(
        &self,
        name: &str,
        value: f64,
        unit: Option<&str>,
        attrs: &[(&str, &str)],
    ) -> bool {
        if name.is_empty() || !value.is_finite() {
            return false;
        }
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.product_usage {
            return false;
        }
        let owned = Self::enrich_platform_attrs(attrs);
        let refs: Vec<(&str, &str)> = owned.iter().map(|(k, v)| (*k, v.as_str())).collect();
        self.backend.record_usage_gauge(name, value, unit, &refs)
    }

    pub fn flush(&self, timeout_ms: u64) -> bool {
        let inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if !inner.initialized || !inner.prefs.any_enabled() {
            return true;
        }
        let timeout = if timeout_ms == 0 {
            DEFAULT_FLUSH_TIMEOUT_MS
        } else {
            timeout_ms
        };
        self.backend.flush(timeout)
    }

    pub fn shutdown(&self) {
        let mut inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if inner.initialized {
            let end_session = inner.prefs.session_health;
            inner.initialized = false;
            inner.prefs = TelemetryPreferences::all_disabled();
            self.backend.shutdown(end_session);
        }
        inner.config = None;
        inner.pending_tags.clear();
    }
}

// ============================================================================
// Crash Reports (Rust panics + C++ text reports + runtime_host .dmp / .json)
// ============================================================================

/// Kind of crash artifact discovered in the crash directory.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum CrashReportKind {
    #[default]
    TextReport,
    JsonReport,
    Minidump,
}

/// Metadata and contents of a single crash report.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct CrashReportInfo {
    pub filename: String,
    pub path: PathBuf,
    pub kind: CrashReportKind,
    pub timestamp: String,
    pub reason: String,
    pub full_text: String,
    pub unread: bool,
    pub size_bytes: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub minidump_path: Option<PathBuf>,
}

impl CrashReportInfo {
    /// Formats this report for `me_get_crash_reports_json` / `ffi::CrashReportItem`.
    pub fn to_ui_json(&self) -> JsonValue {
        json!({
            "filename": self.filename,
            "timestamp": self.timestamp,
            "reason": self.reason,
            "full_text": self.full_text,
            "unread": self.unread,
        })
    }

    /// Formats this report for `mercury-rpc` `get_crash_reports`.
    pub fn to_rpc_json(&self, include_text: bool) -> JsonValue {
        let mut item = json!({
            "filename": self.filename,
            "path": self.path.to_string_lossy(),
            "kind": self.kind,
            "timestamp": self.timestamp,
            "reason": self.reason,
            "unread": self.unread,
            "size_bytes": self.size_bytes,
        });
        if let Some(dmp) = &self.minidump_path {
            item["minidump_path"] = JsonValue::String(dmp.to_string_lossy().into_owned());
        }
        if include_text {
            item["report"] = JsonValue::String(self.full_text.clone());
        }
        item
    }
}

struct CrashContextState {
    app_name: String,
    version: String,
    project: String,
    map: String,
    breadcrumbs: VecDeque<String>,
}

/// Manages crash report discovery, reading, writing, exporting, and read-state
/// tracking inside a crash directory (`~/.config/mercury/crashes` by default).
pub struct CrashReportStore {
    dir: PathBuf,
    context: Mutex<CrashContextState>,
}

static REPORT_SEQ: AtomicU32 = AtomicU32::new(0);
static PANIC_HOOK_INSTALLED: AtomicBool = AtomicBool::new(false);
static PANIC_HOOK_STATE: OnceLock<Mutex<Option<PanicHookContext>>> = OnceLock::new();

struct PanicHookContext {
    store: Arc<CrashReportStore>,
    telemetry: Option<Arc<TelemetryManager>>,
}

impl CrashReportStore {
    /// Resolves the platform crash directory matching C++ `CrashReporter::CrashDirectory()`.
    pub fn default_crash_directory() -> PathBuf {
        #[cfg(target_os = "windows")]
        let base = env::var_os("APPDATA")
            .filter(|v| !v.is_empty())
            .map(|v| PathBuf::from(v).join("Mercury"))
            .unwrap_or_else(|| env::temp_dir().join("Mercury"));

        #[cfg(not(target_os = "windows"))]
        let base = env::var_os("XDG_CONFIG_HOME")
            .filter(|v| !v.is_empty())
            .map(|v| PathBuf::from(v).join("mercury"))
            .or_else(|| {
                env::var_os("HOME")
                    .filter(|v| !v.is_empty())
                    .map(|v| PathBuf::from(v).join(".config").join("mercury"))
            })
            .unwrap_or_else(|| env::temp_dir().join("mercury"));

        base.join("crashes")
    }

    pub fn new(dir: impl Into<PathBuf>) -> Self {
        Self {
            dir: dir.into(),
            context: Mutex::new(CrashContextState {
                app_name: "mercury_editor".to_owned(),
                version: env!("CARGO_PKG_VERSION").to_owned(),
                project: String::new(),
                map: String::new(),
                breadcrumbs: VecDeque::with_capacity(MAX_BREADCRUMBS),
            }),
        }
    }

    pub fn with_default_dir() -> Self {
        Self::new(Self::default_crash_directory())
    }

    pub fn crash_dir(&self) -> &Path {
        &self.dir
    }

    pub fn set_app_info(&self, app_name: impl Into<String>, version: impl Into<String>) {
        let mut ctx = self.context.lock().unwrap_or_else(|e| e.into_inner());
        ctx.app_name = app_name.into();
        ctx.version = version.into();
    }

    /// Updates open project/map context (also forwarding scrubbed tags to `telemetry` if provided).
    pub fn set_context(
        &self,
        project_name: &str,
        map_path: &str,
        telemetry: Option<&TelemetryManager>,
    ) {
        {
            let mut ctx = self.context.lock().unwrap_or_else(|e| e.into_inner());
            ctx.project = project_name.to_owned();
            ctx.map = map_path.to_owned();
        }
        if let Some(t) = telemetry {
            t.set_tag(
                "project",
                if project_name.is_empty() {
                    "(none)"
                } else {
                    project_name
                },
            );
            let safe_map = if map_path.is_empty() {
                "(none)".to_owned()
            } else if map_path.starts_with("res://") {
                map_path.to_owned()
            } else {
                Path::new(map_path)
                    .file_name()
                    .and_then(|n| n.to_str())
                    .filter(|n| !n.is_empty())
                    .unwrap_or("(local)")
                    .to_owned()
            };
            t.set_tag("map", &safe_map);
        }
    }

    /// Records a breadcrumb into the fixed 32-entry ring buffer (and active telemetry).
    pub fn record_breadcrumb(&self, message: &str, telemetry: Option<&TelemetryManager>) {
        if message.is_empty() {
            return;
        }
        {
            let mut ctx = self.context.lock().unwrap_or_else(|e| e.into_inner());
            if ctx.breadcrumbs.len() >= MAX_BREADCRUMBS {
                ctx.breadcrumbs.pop_front();
            }
            ctx.breadcrumbs.push_back(message.to_owned());
        }
        if let Some(t) = telemetry {
            t.add_breadcrumb("mercury", message);
        }
    }

    /// Writes a structured crash report atomically to `<crash_dir>/crash_<slug>_<seq>.txt`
    /// matching C++ `CrashReporter::WriteReport`.
    pub fn write_report(&self, reason: &str, detail: &str) -> io::Result<PathBuf> {
        let bt = Backtrace::force_capture();
        self.write_report_with_backtrace(reason, detail, &bt.to_string())
    }

    /// Writes a structured crash report with an explicit backtrace string.
    pub fn write_report_with_backtrace(
        &self,
        reason: &str,
        detail: &str,
        backtrace: &str,
    ) -> io::Result<PathBuf> {
        fs::create_dir_all(&self.dir)?;
        let seq = REPORT_SEQ.fetch_add(1, Ordering::Relaxed) + 1;
        let now = SystemTime::now();
        let slug = format_timestamp_slug(now);
        let iso = format_iso_timestamp(now);
        let path = self.dir.join(format!("crash_{slug}_{seq}.txt"));

        let (app_name, version, project, map, breadcrumbs) = {
            let ctx = self.context.lock().unwrap_or_else(|e| e.into_inner());
            (
                if ctx.app_name.is_empty() {
                    "mercury".to_owned()
                } else {
                    ctx.app_name.clone()
                },
                ctx.version.clone(),
                if ctx.project.is_empty() {
                    "(none)".to_owned()
                } else {
                    ctx.project.clone()
                },
                if ctx.map.is_empty() {
                    "(none)".to_owned()
                } else {
                    ctx.map.clone()
                },
                ctx.breadcrumbs.iter().cloned().collect::<Vec<_>>(),
            )
        };

        let mut out = String::new();
        out.push_str("Mercury Crash Report\n");
        out.push_str("====================\n");
        out.push_str(&format!("Timestamp: {iso}\n"));
        out.push_str(&format!("Application: {app_name} {version}\n"));
        out.push_str(&format!(
            "Platform: {} ({})\n",
            platform_name(),
            arch_name()
        ));
        out.push_str(&format!("Reason: {reason}\n"));
        if !detail.is_empty() {
            out.push_str(&format!("Detail: {detail}\n"));
        }
        out.push_str(&format!("Project: {project}\n"));
        out.push_str(&format!("Map: {map}\n"));
        out.push_str("\nRecent Breadcrumbs:\n");
        for crumb in &breadcrumbs {
            out.push_str(&format!("  - {crumb}\n"));
        }
        out.push_str("\nStack Trace:\n");
        if !backtrace.is_empty() {
            for line in backtrace.lines() {
                out.push_str("  ");
                out.push_str(line);
                out.push('\n');
            }
        }

        write_file_atomic(&path, out.as_bytes())?;
        Ok(path)
    }

    /// Lists stored crash reports (C++/Rust `.txt`, `.json`, and `mercury_runtime_host`
    /// `.dmp` minidumps), sorted newest first.
    pub fn list_reports(&self, max_count: usize) -> Vec<CrashReportInfo> {
        if !self.dir.exists() {
            return Vec::new();
        }
        let last_seen = fs::metadata(self.dir.join(LAST_SEEN_MARKER))
            .and_then(|m| m.modified())
            .ok();

        let Ok(read_dir) = fs::read_dir(&self.dir) else {
            return Vec::new();
        };

        struct DiscoveredFile {
            path: PathBuf,
            name: String,
            mtime: SystemTime,
            size_bytes: u64,
            kind: CrashReportKind,
        }

        let mut files = Vec::new();
        let mut dmp_stems: HashSet<String> = HashSet::new();
        let mut json_by_stem: BTreeMap<String, PathBuf> = BTreeMap::new();

        for entry in read_dir.flatten() {
            let path = entry.path();
            let Ok(meta) = entry.metadata() else {
                continue;
            };
            if !meta.is_file() {
                continue;
            }
            let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
                continue;
            };
            if name == LAST_SEEN_MARKER {
                continue;
            }
            let Some(kind) = classify_crash_file(name) else {
                continue;
            };
            if kind == CrashReportKind::Minidump
                && let Some(stem) = path.file_stem().and_then(|s| s.to_str())
            {
                dmp_stems.insert(stem.to_owned());
            } else if kind == CrashReportKind::JsonReport
                && let Some(stem) = path.file_stem().and_then(|s| s.to_str())
            {
                json_by_stem.insert(stem.to_owned(), path.clone());
            }
            let name = name.to_owned();
            files.push(DiscoveredFile {
                path,
                name,
                mtime: meta.modified().unwrap_or(UNIX_EPOCH),
                size_bytes: meta.len(),
                kind,
            });
        }

        // If a `.json` sidecar belongs to a `.dmp` minidump with the same stem,
        // merge it into the minidump entry instead of showing two duplicate entries.
        files.retain(|f| {
            if f.kind == CrashReportKind::JsonReport
                && let Some(stem) = f.path.file_stem().and_then(|s| s.to_str())
                && dmp_stems.contains(stem)
            {
                return false;
            }
            true
        });

        files.sort_by(|a, b| b.mtime.cmp(&a.mtime).then_with(|| b.name.cmp(&a.name)));

        let mut result = Vec::with_capacity(files.len().min(max_count));
        for file in files.into_iter().take(max_count) {
            let unread = match last_seen {
                None => true,
                Some(seen) => file.mtime > seen,
            };
            let info = match file.kind {
                CrashReportKind::TextReport => {
                    read_text_report(&file.path, &file.name, file.size_bytes, unread)
                }
                CrashReportKind::JsonReport => {
                    read_json_report(&file.path, &file.name, file.size_bytes, unread)
                }
                CrashReportKind::Minidump => {
                    let sidecar = file
                        .path
                        .file_stem()
                        .and_then(|s| s.to_str())
                        .and_then(|stem| json_by_stem.get(stem))
                        .map(PathBuf::as_path);
                    read_minidump_report(
                        &file.path,
                        &file.name,
                        file.mtime,
                        file.size_bytes,
                        unread,
                        sidecar,
                    )
                }
            };
            result.push(info);
        }
        result
    }

    /// Returns `true` if at least one crash file is newer than `.last_seen`.
    pub fn has_unread_reports(&self) -> bool {
        if !self.dir.exists() {
            return false;
        }
        let last_seen = fs::metadata(self.dir.join(LAST_SEEN_MARKER))
            .and_then(|m| m.modified())
            .ok();
        let Ok(read_dir) = fs::read_dir(&self.dir) else {
            return false;
        };
        for entry in read_dir.flatten() {
            let Ok(meta) = entry.metadata() else {
                continue;
            };
            if !meta.is_file() {
                continue;
            }
            let path = entry.path();
            let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
                continue;
            };
            if name == LAST_SEEN_MARKER || classify_crash_file(name).is_none() {
                continue;
            }
            match last_seen {
                None => return true,
                Some(seen) => {
                    if meta.modified().is_ok_and(|mt| mt > seen) {
                        return true;
                    }
                }
            }
        }
        false
    }

    /// Marks all currently stored crash reports as read by updating `.last_seen`.
    pub fn mark_all_read(&self) -> io::Result<()> {
        fs::create_dir_all(&self.dir)?;
        let content = format!("{}\n", format_iso_timestamp(SystemTime::now()));
        write_file_atomic(&self.dir.join(LAST_SEEN_MARKER), content.as_bytes())
    }

    /// Deletes all recognized crash report artifacts (`.txt`, `.json`, `.dmp`).
    /// Returns the number of files removed.
    pub fn clear_reports(&self) -> io::Result<usize> {
        if !self.dir.exists() {
            return Ok(0);
        }
        let mut removed = 0usize;
        for entry in fs::read_dir(&self.dir)? {
            let Ok(entry) = entry else { continue };
            let path = entry.path();
            let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
                continue;
            };
            if classify_crash_file(name).is_some() && fs::remove_file(&path).is_ok() {
                removed += 1;
            }
        }
        Ok(removed)
    }

    /// Exports a crash report by `filename` to `dest_path`, rejecting path traversal.
    pub fn export_report(&self, filename: &str, dest_path: &Path) -> io::Result<PathBuf> {
        if filename.is_empty()
            || filename.contains('/')
            || filename.contains('\\')
            || filename == "."
            || filename == ".."
            || classify_crash_file(filename).is_none()
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "invalid crash report filename",
            ));
        }
        let src = self.dir.join(filename);
        if !src.is_file() {
            return Err(io::Error::new(
                io::ErrorKind::NotFound,
                format!("crash report not found: {filename}"),
            ));
        }
        if let Some(parent) = dest_path.parent()
            && !parent.as_os_str().is_empty()
        {
            fs::create_dir_all(parent)?;
        }
        fs::copy(&src, dest_path)?;
        Ok(dest_path.to_path_buf())
    }

    /// Formats the UI snapshot JSON matching `me_get_crash_reports_json`.
    pub fn to_ui_json(&self, max_count: usize) -> JsonValue {
        let reports = self.list_reports(max_count);
        json!({
            "dir": self.dir.to_string_lossy(),
            "reports": reports.iter().map(CrashReportInfo::to_ui_json).collect::<Vec<_>>(),
        })
    }

    /// Formats the RPC tool payload matching `get_crash_reports`.
    pub fn to_rpc_json(&self, limit: usize, include_text: bool) -> JsonValue {
        let clamped = limit.clamp(1, 50);
        let reports = self.list_reports(clamped);
        json!({
            "crash_dir": self.dir.to_string_lossy(),
            "count": reports.len(),
            "has_unread": self.has_unread_reports(),
            "reports": reports.iter().map(|r| r.to_rpc_json(include_text)).collect::<Vec<_>>(),
        })
    }

    /// Installs a process-wide Rust panic hook that writes a structured crash report
    /// into `store` and forwards to `telemetry` (only when `crash_reports` consent
    /// is granted), then invokes the previous panic hook.
    pub fn install_panic_hook(
        store: Arc<CrashReportStore>,
        telemetry: Option<Arc<TelemetryManager>>,
    ) {
        let slot = PANIC_HOOK_STATE.get_or_init(|| Mutex::new(None));
        *slot.lock().unwrap_or_else(|e| e.into_inner()) =
            Some(PanicHookContext { store, telemetry });

        if PANIC_HOOK_INSTALLED.swap(true, Ordering::AcqRel) {
            return;
        }
        let prev = std::panic::take_hook();
        std::panic::set_hook(Box::new(move |info| {
            let payload = if let Some(s) = info.payload().downcast_ref::<&str>() {
                (*s).to_owned()
            } else if let Some(s) = info.payload().downcast_ref::<String>() {
                s.clone()
            } else {
                "unknown panic payload".to_owned()
            };
            let location = info
                .location()
                .map(|l| format!("{}:{}:{}", l.file(), l.line(), l.column()))
                .unwrap_or_else(|| "<unknown>".to_owned());
            let detail = format!("panic at {location}: {payload}");
            let bt = Backtrace::force_capture().to_string();

            if let Some(cell) = PANIC_HOOK_STATE.get()
                && let Ok(guard) = cell.lock()
                && let Some(ctx) = guard.as_ref()
            {
                let _ = ctx
                    .store
                    .write_report_with_backtrace("rust::panic", &detail, &bt);
                if let Some(t) = &ctx.telemetry {
                    let _ = t.capture_panic(&detail);
                    let _ = t.flush(DEFAULT_FLUSH_TIMEOUT_MS);
                }
            }
            prev(info);
        }));
    }
}

fn classify_crash_file(name: &str) -> Option<CrashReportKind> {
    if name.starts_with('.') {
        return None;
    }
    if name.starts_with("crash_") && name.ends_with(".txt") {
        Some(CrashReportKind::TextReport)
    } else if name.ends_with(".dmp") {
        Some(CrashReportKind::Minidump)
    } else if (name.starts_with("crash_")
        || name.ends_with(".crash.json")
        || name.contains("minidump"))
        && name.ends_with(".json")
    {
        Some(CrashReportKind::JsonReport)
    } else if name.ends_with(".json") {
        // Sidecar JSON for a `.dmp` file in the crash dir (e.g. `runtime_host_1234.json`).
        Some(CrashReportKind::JsonReport)
    } else {
        None
    }
}

fn read_text_report(path: &Path, name: &str, size_bytes: u64, unread: bool) -> CrashReportInfo {
    let mut info = CrashReportInfo {
        filename: name.to_owned(),
        path: path.to_path_buf(),
        kind: CrashReportKind::TextReport,
        timestamp: String::new(),
        reason: String::new(),
        full_text: String::new(),
        unread,
        size_bytes,
        minidump_path: None,
    };
    if let Ok(txt) = fs::read_to_string(path) {
        for line in txt.lines() {
            if let Some(ts) = line.strip_prefix("Timestamp: ") {
                info.timestamp = ts.trim().to_owned();
            } else if let Some(reason) = line.strip_prefix("Reason: ") {
                info.reason = reason.trim().to_owned();
            }
        }
        info.full_text = txt;
    }
    info
}

fn read_json_report(path: &Path, name: &str, size_bytes: u64, unread: bool) -> CrashReportInfo {
    let mut info = CrashReportInfo {
        filename: name.to_owned(),
        path: path.to_path_buf(),
        kind: CrashReportKind::JsonReport,
        timestamp: String::new(),
        reason: String::new(),
        full_text: String::new(),
        unread,
        size_bytes,
        minidump_path: None,
    };
    if let Ok(txt) = fs::read_to_string(path) {
        if let Ok(v) = serde_json::from_str::<JsonValue>(&txt) {
            if let Some(ts) = v.get("timestamp").and_then(JsonValue::as_str) {
                info.timestamp = ts.to_owned();
            }
            if let Some(reason) = v
                .get("reason")
                .or_else(|| v.get("signal"))
                .or_else(|| v.get("error"))
                .and_then(JsonValue::as_str)
            {
                info.reason = reason.to_owned();
            }
            if let Some(dmp) = v.get("minidump").and_then(JsonValue::as_str)
                && !dmp.is_empty()
            {
                info.minidump_path = Some(PathBuf::from(dmp));
            }
        }
        info.full_text = txt;
    }
    info
}

fn read_minidump_report(
    path: &Path,
    name: &str,
    mtime: SystemTime,
    size_bytes: u64,
    unread: bool,
    sidecar_json: Option<&Path>,
) -> CrashReportInfo {
    let mut timestamp = format_iso_timestamp(mtime);
    let mut reason = format!("Native minidump crash ({size_bytes} bytes)");
    let mut sidecar_text = None;

    if let Some(sidecar) = sidecar_json
        && let Ok(raw) = fs::read_to_string(sidecar)
    {
        if let Ok(v) = serde_json::from_str::<JsonValue>(&raw) {
            if let Some(ts) = v.get("timestamp").and_then(JsonValue::as_str)
                && !ts.is_empty()
            {
                timestamp = ts.to_owned();
            }
            if let Some(r) = v
                .get("reason")
                .or_else(|| v.get("signal"))
                .or_else(|| v.get("error"))
                .and_then(JsonValue::as_str)
                && !r.is_empty()
            {
                reason = r.to_owned();
            }
        }
        sidecar_text = Some(raw);
    }

    let mut full_text = format!(
        "Mercury Minidump Crash Report\n\
         =============================\n\
         Timestamp: {timestamp}\n\
         Reason: {reason}\n\
         Minidump: {}\n\
         Size: {size_bytes} bytes\n",
        path.display()
    );
    if let Some(json_raw) = sidecar_text {
        full_text.push_str("\nMetadata:\n");
        full_text.push_str(&json_raw);
        if !full_text.ends_with('\n') {
            full_text.push('\n');
        }
    }

    CrashReportInfo {
        filename: name.to_owned(),
        path: path.to_path_buf(),
        kind: CrashReportKind::Minidump,
        timestamp,
        reason,
        full_text,
        unread,
        size_bytes,
        minidump_path: Some(path.to_path_buf()),
    }
}

pub(crate) fn write_file_atomic(path: &Path, bytes: &[u8]) -> io::Result<()> {
    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    if !parent.as_os_str().is_empty() {
        fs::create_dir_all(parent)?;
    }
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let file_name = path
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("mercury");
    let tmp_path = parent.join(format!(".{file_name}.{}.{stamp}.tmp", std::process::id()));

    let write_res = (|| -> io::Result<()> {
        let mut f = fs::File::create(&tmp_path)?;
        f.write_all(bytes)?;
        f.flush()?;
        let _ = f.sync_all();
        Ok(())
    })();
    if let Err(err) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }

    if let Err(err) = fs::rename(&tmp_path, path) {
        #[cfg(target_os = "windows")]
        {
            if path.exists() {
                let _ = fs::remove_file(path);
                if fs::rename(&tmp_path, path).is_ok() {
                    return Ok(());
                }
            }
        }
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }
    Ok(())
}

const fn platform_name() -> &'static str {
    #[cfg(target_os = "macos")]
    {
        "macOS"
    }
    #[cfg(target_os = "windows")]
    {
        "Windows"
    }
    #[cfg(target_os = "linux")]
    {
        "Linux"
    }
    #[cfg(not(any(target_os = "macos", target_os = "windows", target_os = "linux")))]
    {
        "Unknown"
    }
}

fn arch_name() -> &'static str {
    #[cfg(target_arch = "aarch64")]
    {
        "arm64"
    }
    #[cfg(target_arch = "x86_64")]
    {
        "x86_64"
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
    {
        "unknown"
    }
}

/// Converts Unix epoch seconds to UTC `(year, month, day, hour, minute, second)`
/// using Howard Hinnant's civil-from-days algorithm.
fn unix_to_utc(secs: i64) -> (i32, u32, u32, u32, u32, u32) {
    let days = secs.div_euclid(86_400);
    let rem = secs.rem_euclid(86_400) as u32;
    let hour = rem / 3600;
    let minute = (rem % 3600) / 60;
    let second = rem % 60;

    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u32;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = (y + i64::from(m <= 2)) as i32;
    (year, m, d, hour, minute, second)
}

fn format_timestamp_slug(time: SystemTime) -> String {
    let secs = time
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);
    let (y, mo, d, h, mi, s) = unix_to_utc(secs);
    format!("{y:04}{mo:02}{d:02}-{h:02}{mi:02}{s:02}")
}

fn format_iso_timestamp(time: SystemTime) -> String {
    let secs = time
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);
    let (y, mo, d, h, mi, s) = unix_to_utc(secs);
    format!("{y:04}-{mo:02}-{d:02} {h:02}:{mi:02}:{s:02}")
}

#[cfg(test)]
pub(crate) mod test_support {
    use std::sync::Mutex;

    /// Global lock serializing tests that mutate process-wide environment variables.
    pub static ENV_LOCK: Mutex<()> = Mutex::new(());

    pub struct ScopedEnvVar {
        key: String,
        prev: Option<String>,
    }

    impl ScopedEnvVar {
        pub fn set(key: &str, value: Option<&str>) -> Self {
            let prev = std::env::var(key).ok();
            // SAFETY: Callers hold `ENV_LOCK` for the lifetime of the guard.
            unsafe {
                match value {
                    Some(v) => std::env::set_var(key, v),
                    None => std::env::remove_var(key),
                }
            }
            Self {
                key: key.to_owned(),
                prev,
            }
        }
    }

    impl Drop for ScopedEnvVar {
        fn drop(&mut self) {
            // SAFETY: Callers hold `ENV_LOCK` for the lifetime of the guard.
            unsafe {
                match &self.prev {
                    Some(v) => std::env::set_var(&self.key, v),
                    None => std::env::remove_var(&self.key),
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::test_support::{ENV_LOCK, ScopedEnvVar};
    use super::*;
    use std::thread;
    use std::time::Duration;

    fn temp_test_dir(prefix: &str) -> PathBuf {
        let stamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        let dir = env::temp_dir().join(format!(
            "mercury_telemetry_test_{prefix}_{}_{stamp}",
            std::process::id()
        ));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn validates_dsn_strings_parity_with_cpp() {
        assert!(is_valid_dsn(""));
        assert!(is_valid_dsn(EDITOR_DEFAULT_DSN));
        assert!(is_valid_dsn(GAMES_DEFAULT_DSN));
        assert!(is_valid_dsn("http://abc123@localhost:9000/1"));
        assert!(is_valid_dsn("https://key:secret@sentry.example.com/sub/42"));
        assert!(is_valid_dsn("http://abc123@[::1]:9000/7"));

        for invalid in [
            "not-a-url",
            "ftp://key@sentry.io/123",
            "https://sentry.io/123",
            "https://@sentry.io/123",
            "https://key@sentry.io/",
            "https://key@sentry.io",
            "https://key@sentry.io/123 extra",
            "https://key@sentry.io/123\n",
            "https://sentry.io/path/@foo",
            "https://:secret@sentry.io/1",
            "https://key:@sentry.io/1",
            "https://key@sentry.io/?a=1",
            "https://key@sentry.io/1?a=1",
            "https://key@sentry.io/1#frag",
            "https://key@sentry.io/notanumber",
            "https://key@@sentry.io/1",
            "https://key@/1",
            "https://key@sentry.io:0/1",
            "https://key@sentry.io:99999/1",
            "https://key@sentry.io:abc/1",
        ] {
            assert!(!is_valid_dsn(invalid), "expected invalid DSN: {invalid}");
        }
    }

    #[test]
    fn resolves_game_dsn_and_environment_and_sample_rate() {
        let _lock = ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        {
            let _g = ScopedEnvVar::set("MERCURY_NO_DEFAULT_SENTRY", None);
            assert_eq!(resolve_game_dsn(true, ""), GAMES_DEFAULT_DSN);
            assert_eq!(resolve_game_dsn(false, ""), "");
            assert_eq!(resolve_game_dsn(false, "https://dev@example.com/42"), "");
            assert_eq!(
                resolve_game_dsn(true, "  https://dev@example.com/42  "),
                "https://dev@example.com/42"
            );
            assert_eq!(resolve_game_dsn(true, "invalid-dsn"), "");
        }
        {
            let _g = ScopedEnvVar::set("MERCURY_NO_DEFAULT_SENTRY", Some("1"));
            assert_eq!(resolve_game_dsn(true, ""), "");
            assert_eq!(
                resolve_game_dsn(true, "https://dev@example.com/42"),
                "https://dev@example.com/42"
            );
        }
        {
            let _g1 = ScopedEnvVar::set("MERCURY_SENTRY_ENVIRONMENT", None);
            let _g2 = ScopedEnvVar::set("SENTRY_ENVIRONMENT", Some("foreign-app"));
            assert_eq!(resolve_environment("staging", "1.0.1"), "staging");
            assert_eq!(resolve_environment("", "1.0.1-dev.abc"), "development");
            assert_eq!(resolve_environment("", "dev"), "development");
            assert_eq!(resolve_environment("", "1.0.1"), "production");

            let _g3 = ScopedEnvVar::set("MERCURY_SENTRY_ENVIRONMENT", Some("qa"));
            assert_eq!(resolve_environment("", "1.0.1"), "qa");
        }
        {
            let _g = ScopedEnvVar::set("MERCURY_SENTRY_TRACES_SAMPLE_RATE", None);
            assert_eq!(resolve_traces_sample_rate(1.0), 1.0);
            assert_eq!(resolve_traces_sample_rate(0.25), 0.25);
            assert_eq!(resolve_traces_sample_rate(-0.5), 0.0);
            assert_eq!(resolve_traces_sample_rate(2.5), 1.0);
        }
        {
            let _g = ScopedEnvVar::set("MERCURY_SENTRY_TRACES_SAMPLE_RATE", Some("0.4"));
            assert_eq!(resolve_traces_sample_rate(1.0), 0.4);
        }
    }

    #[test]
    fn scrubs_home_and_module_paths() {
        assert_eq!(
            scrub_home_path_with("/Users/alice/proj/a.mmap", "/Users/al"),
            "/Users/alice/proj/a.mmap"
        );
        assert_eq!(
            scrub_home_path_with("/Users/al/proj/a.mmap", "/Users/al"),
            "~/proj/a.mmap"
        );
        assert_eq!(scrub_home_path_with("/Users/al", "/Users/al"), "~");
        assert_eq!(scrub_home_path_with("(/Users/al)", "/Users/al"), "(~)");
        assert_eq!(
            scrub_home_path_with("res://Content/Maps/main.mmap", "/"),
            "res://Content/Maps/main.mmap"
        );
        assert_eq!(scrub_home_path_with("C:\\foo\\bar", "C:\\"), "C:\\foo\\bar");
        assert_eq!(
            scrub_home_path_with("at C:/Users/Alice/proj/a.mmap", "C:\\Users\\Alice"),
            "at ~/proj/a.mmap"
        );
        assert_eq!(
            scrub_home_path_with("at C:\\Users\\AliceSmith\\proj", "C:\\Users\\Alice"),
            "at C:\\Users\\AliceSmith\\proj"
        );

        assert_eq!(
            scrub_module_path_with(
                "/Users/alice/projects/secret/.mercury/systems/libext.dylib",
                "/Users/alice"
            ),
            "libext.dylib"
        );
        assert_eq!(
            scrub_module_path_with(
                "/Volumes/Work/secret/.mercury/systems/libext.dylib",
                "/Users/alice"
            ),
            "libext.dylib"
        );
        assert_eq!(
            scrub_module_path_with("/usr/lib/system/libsystem_c.dylib", "/Users/alice"),
            "/usr/lib/system/libsystem_c.dylib"
        );
    }

    #[test]
    fn namespaces_game_database_path_safely() {
        let base = Path::new("/tmp/sentry/player");
        let a1 = game_database_path(base, "com.studio.gameA", "https://key1@sentry.io/111");
        let a2 = game_database_path(base, "com.studio.gameA", "https://key2@sentry.io/222");
        let b1 = game_database_path(base, "com.studio.gameB", "https://key1@sentry.io/111");
        assert_eq!(
            a1,
            game_database_path(base, "com.studio.gameA", "https://key1@sentry.io/111")
        );
        assert_ne!(a1, a2);
        assert_ne!(a1, b1);
        assert_eq!(a1.parent(), Some(base));

        let escaped = game_database_path(base, "../../Evil Game!!", "https://key1@sentry.io/111");
        assert_eq!(escaped.parent(), Some(base));
        let name = escaped.file_name().unwrap().to_str().unwrap();
        assert!(!name.contains(".."));
        assert!(!name.contains('/'));
    }

    #[test]
    fn lazy_init_granular_gating_and_dnt_enforcement() {
        let _lock = ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let _g1 = ScopedEnvVar::set("MERCURY_DISABLE_SENTRY", None);
        let _g2 = ScopedEnvVar::set("DO_NOT_TRACK", None);
        let _g3 = ScopedEnvVar::set("MERCURY_SENTRY_DSN", None);

        let dir = temp_test_dir("lazy");
        let db_dir = dir.join("db");
        let backend = Arc::new(RecordingTelemetryBackend::default());
        let mgr = TelemetryManager::new(backend.clone());

        let cfg = TelemetryConfig {
            dsn: "http://testkey@127.0.0.1:9/1".to_owned(),
            release: "mercury-test@1.0.2-dev".to_owned(),
            environment: "test".to_owned(),
            app_name: "mercury_test".to_owned(),
            component: "editor".to_owned(),
            database_path: db_dir.clone(),
            ..Default::default()
        };

        // Opt-in by default: does not start backend or create db dir.
        assert!(!mgr.init(cfg));
        assert!(!mgr.is_initialized());
        assert!(!mgr.has_consent());
        assert!(!db_dir.exists());
        assert!(!mgr.capture_error("test", "blocked"));

        // Policy gate blocks sending when policy_version < CURRENT_PRIVACY_POLICY_VERSION.
        mgr.apply_settings_preferences(
            TelemetryPreferences {
                crash_reports: true,
                session_health: true,
                performance_traces: true,
                product_usage: true,
            },
            CURRENT_PRIVACY_POLICY_VERSION - 1,
        );
        assert!(!mgr.is_initialized());
        assert!(!mgr.has_consent());

        // Enable ONLY performance_traces with current policy version.
        mgr.apply_settings_preferences(
            TelemetryPreferences {
                performance_traces: true,
                ..Default::default()
            },
            CURRENT_PRIVACY_POLICY_VERSION,
        );
        assert!(mgr.is_initialized());
        assert!(mgr.performance_traces_enabled());
        assert!(!mgr.crash_reports_enabled());
        assert!(!mgr.capture_error("test", "still blocked"));
        assert!(!mgr.record_usage_count("mercury.test", 1, &[]));
        assert!(mgr.start_transaction("tx", "op").is_some());

        // Switch to ONLY product_usage.
        mgr.set_preferences(TelemetryPreferences {
            product_usage: true,
            ..Default::default()
        });
        assert!(mgr.start_transaction("tx2", "op").is_none());
        assert!(mgr.record_usage_count("mercury.feature", 1, &[("panel", "console")]));
        assert!(mgr.record_usage_distribution("mercury.ms", 12.5, Some("ms"), &[]));
        assert!(mgr.record_usage_gauge("mercury.gauge", 3.0, None, &[]));

        // Revoking all 4 shuts down cleanly.
        mgr.set_preferences(TelemetryPreferences::all_disabled());
        assert!(!mgr.is_initialized());
        assert!(!mgr.has_consent());

        // DO_NOT_TRACK blocks re-enabling.
        {
            let _dnt = ScopedEnvVar::set("DO_NOT_TRACK", Some("1"));
            assert!(is_disabled_by_env());
            mgr.set_consent(true);
            assert!(!mgr.is_initialized());
            assert!(!mgr.has_consent());
        }

        let recorded = backend.state.lock().unwrap();
        assert_eq!(recorded.started_count, 1);
        assert_eq!(recorded.shutdown_count, 1);
        assert_eq!(recorded.transactions.len(), 1);
        assert_eq!(recorded.metrics.len(), 3);

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn crash_store_discovers_text_json_and_runtime_host_minidumps() {
        let dir = temp_test_dir("crashes");
        let store = CrashReportStore::new(&dir);
        store.set_app_info("mercury_editor", "1.0.0");
        store.set_context("DemoProject", "res://Maps/main.mmap", None);
        store.record_breadcrumb("Opened scene", None);

        // 1. Write a structured text report (Rust panic / C++ CrashReporter format).
        let txt_path = store
            .write_report_with_backtrace("rust::panic", "index out of bounds", "frame 0\nframe 1")
            .unwrap();
        assert!(txt_path.exists());
        assert!(store.has_unread_reports());

        // 2. Drop a C++ mercury_runtime_host minidump + sidecar JSON metadata.
        thread::sleep(Duration::from_millis(20));
        let dmp_path = dir.join("runtime_host_4242.dmp");
        let sidecar_path = dir.join("runtime_host_4242.json");
        fs::write(&dmp_path, b"MDMP\x93\xa7\x00\x00dummy-minidump-bytes").unwrap();
        fs::write(
            &sidecar_path,
            r#"{"timestamp":"2026-12-19 20:00:00","reason":"SIGSEGV in mercury_runtime_host"}"#,
        )
        .unwrap();

        // 3. Drop a standalone JSON crash report.
        thread::sleep(Duration::from_millis(20));
        let json_path = dir.join("crash_20261219_99.json");
        fs::write(
            &json_path,
            r#"{"timestamp":"2026-12-19 20:01:00","reason":"GPU device lost"}"#,
        )
        .unwrap();

        // Sidecar JSON should be merged into the `.dmp` entry -> 3 total reports, not 4.
        let reports = store.list_reports(20);
        assert_eq!(reports.len(), 3);
        assert!(reports.iter().all(|r| r.unread));

        let dmp_report = reports
            .iter()
            .find(|r| r.kind == CrashReportKind::Minidump)
            .expect("minidump report discovered");
        assert_eq!(dmp_report.reason, "SIGSEGV in mercury_runtime_host");
        assert_eq!(
            dmp_report.minidump_path.as_deref(),
            Some(dmp_path.as_path())
        );
        assert!(dmp_report.full_text.contains("Metadata:"));

        let txt_report = reports
            .iter()
            .find(|r| r.kind == CrashReportKind::TextReport)
            .expect("text report discovered");
        assert_eq!(txt_report.reason, "rust::panic");
        assert!(txt_report.full_text.contains("Opened scene"));

        // Export works and rejects path traversal.
        let export_dest = dir.join("exported/copy.dmp");
        store
            .export_report("runtime_host_4242.dmp", &export_dest)
            .unwrap();
        assert!(export_dest.is_file());
        assert!(store.export_report("../escape.txt", &export_dest).is_err());

        // Mark read clears unread flag.
        thread::sleep(Duration::from_millis(20));
        store.mark_all_read().unwrap();
        assert!(!store.has_unread_reports());
        assert!(store.list_reports(20).iter().all(|r| !r.unread));

        // RPC JSON shape check.
        let rpc = store.to_rpc_json(10, true);
        assert_eq!(rpc["count"], 3);
        assert_eq!(rpc["has_unread"], false);

        // Clear removes all crash files.
        let removed = store.clear_reports().unwrap();
        assert_eq!(removed, 4); // txt + dmp + sidecar json + standalone json
        assert!(store.list_reports(20).is_empty());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn sentry_backend_enforces_category_gates_scrubbing_and_envelopes() {
        let _env_lock = test_support::ENV_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let _g1 = test_support::ScopedEnvVar::set("MERCURY_DISABLE_SENTRY", None);
        let _g2 = test_support::ScopedEnvVar::set("DO_NOT_TRACK", None);
        let _g3 = test_support::ScopedEnvVar::set("MERCURY_SENTRY_DSN", None);

        #[derive(Default)]
        struct CaptureTransport {
            envelopes: Arc<Mutex<Vec<sentry::Envelope>>>,
        }
        impl sentry::Transport for CaptureTransport {
            fn send_envelope(&self, envelope: sentry::Envelope) {
                self.envelopes
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .push(envelope);
            }
        }
        struct CaptureFactory {
            envelopes: Arc<Mutex<Vec<sentry::Envelope>>>,
        }
        impl sentry::TransportFactory for CaptureFactory {
            fn create_transport(
                &self,
                _options: &sentry::ClientOptions,
            ) -> Arc<dyn sentry::Transport> {
                Arc::new(CaptureTransport {
                    envelopes: Arc::clone(&self.envelopes),
                })
            }
        }

        let captured: Arc<Mutex<Vec<sentry::Envelope>>> = Arc::new(Mutex::new(Vec::new()));
        let backend = Arc::new(SentryTelemetryBackend::with_transport_factory(Arc::new(
            CaptureFactory {
                envelopes: Arc::clone(&captured),
            },
        )));
        let mgr = TelemetryManager::new(backend);
        let dir = temp_test_dir("sentry_sdk");
        let db_dir = dir.join("db");

        let started = mgr.init(TelemetryConfig {
            dsn: EDITOR_DEFAULT_DSN.to_owned(),
            release: "mercury-editor@1.2.3-dev.abc".to_owned(),
            environment: String::new(),
            app_name: "mercury_editor".to_owned(),
            component: "editor".to_owned(),
            database_path: db_dir.clone(),
            preferences: TelemetryPreferences::all_disabled(),
            ..Default::default()
        });
        assert!(!started);
        assert!(!db_dir.exists());

        // Enable all 4 categories at current policy version.
        mgr.apply_settings_preferences(
            TelemetryPreferences {
                crash_reports: true,
                session_health: true,
                performance_traces: true,
                product_usage: true,
            },
            CURRENT_PRIVACY_POLICY_VERSION,
        );
        assert!(mgr.is_initialized());
        assert!(db_dir.join("installation_id").is_file());

        let home = current_home_dir_string();
        let leaked = if home.len() > 1 {
            format!("boom at {home}/secret_project/main.mmap")
        } else {
            "boom at /tmp/main.mmap".to_owned()
        };
        mgr.add_breadcrumb("editor", &leaked);
        assert!(mgr.capture_error("editor", &leaked));
        assert!(mgr.capture_log(
            TelemetryLogLevel::Warn,
            "editor.console",
            &format!("warn at /private/tmp/work/file.mmap Bearer secret123 {leaked}"),
            &[("category", "asset_cook")],
        ));

        if let Some(tx) = mgr.start_transaction("editor.map.open", "map.load") {
            tx.set_tag("view_2d", "false");
            tx.set_data("node_count", json!(42));
            tx.set_status(SpanStatus::Ok);
            tx.finish();
        }
        assert!(mgr.record_usage_count(
            "mercury.editor.map.saved",
            1,
            &[("scope", "test")]
        ));
        let expected_did = fs::read_to_string(db_dir.join("installation_id"))
            .unwrap()
            .trim()
            .to_owned();
        let expected_hashed = hash_editor_installation_id(&expected_did);
        assert_eq!(mgr.installation_user_id().as_deref(), Some(expected_hashed.as_str()));

        assert!(mgr.flush(1000));
        mgr.shutdown();

        let envs = captured.lock().unwrap();
        let mut saw_error = false;
        let mut saw_transaction = false;
        let mut saw_session = false;
        let mut saw_metric = false;
        let mut saw_log = false;

        for env in envs.iter() {
            for item in env.items() {
                match item {
                    sentry::protocol::EnvelopeItem::Event(ev) => {
                        saw_error = true;
                        let user = ev.user.as_ref().expect("mercury-editor event should carry hashed user.id");
                        assert_eq!(user.id.as_deref(), Some(expected_hashed.as_str()));
                        assert!(user.email.is_none());
                        assert!(user.username.is_none());
                        assert!(user.ip_address.is_none());
                        assert!(user.other.is_empty());
                        assert_eq!(ev.environment.as_deref(), Some("development"));
                        assert_eq!(ev.release.as_deref(), Some("mercury-editor@1.2.3-dev.abc"));
                        assert_eq!(ev.server_name.as_deref(), Some("mercury-editor"));
                        if home.len() > 1 {
                            let msg = ev.message.as_deref().unwrap_or("");
                            assert!(
                                !msg.contains(&home),
                                "home directory leaked into event message: {msg}"
                            );
                            assert!(msg.contains('~'), "expected ~ placeholder in {msg}");
                        }
                    }
                    sentry::protocol::EnvelopeItem::Transaction(tx) => {
                        saw_transaction = true;
                        assert_eq!(tx.name.as_deref(), Some("editor.map.open"));
                        assert_eq!(
                            tx.tags.get("platform").map(String::as_str),
                            Some(normalized_platform())
                        );
                        assert_eq!(
                            tx.tags.get("os.name").map(String::as_str),
                            Some(normalized_os_name())
                        );
                        assert_eq!(
                            tx.tags.get("device.arch").map(String::as_str),
                            Some(normalized_device_arch())
                        );
                    }
                    sentry::protocol::EnvelopeItem::SessionUpdate(sess) => {
                        saw_session = true;
                        assert_eq!(sess.distinct_id.as_deref(), Some(expected_hashed.as_str()));
                    }
                    sentry::protocol::EnvelopeItem::ItemContainer(
                        sentry::protocol::ItemContainer::Metrics(metrics),
                    ) => {
                        saw_metric = true;
                        for m in metrics {
                            assert!(m.attributes.contains_key("platform"));
                            assert!(m.attributes.contains_key("os.name"));
                            assert!(m.attributes.contains_key("device.arch"));
                        }
                    }
                    sentry::protocol::EnvelopeItem::ItemContainer(
                        sentry::protocol::ItemContainer::Logs(logs),
                    ) => {
                        saw_log = true;
                        for l in logs {
                            assert!(!l.body.contains("/private/tmp"));
                            assert!(!l.body.contains("secret123"));
                            assert!(l.body.contains("<tmp>/work/file.mmap"));
                            assert!(l.body.contains("Bearer [REDACTED]"));
                            if home.len() > 1 {
                                assert!(!l.body.contains(&home));
                            }
                        }
                    }
                    _ => {}
                }
            }
        }
        assert!(saw_error, "expected captured error event envelope");
        assert!(saw_transaction, "expected captured transaction envelope");
        assert!(saw_session, "expected captured release-health session envelope");
        assert!(saw_metric, "expected captured product-usage metric envelope");
        assert!(saw_log, "expected captured structured Sentry log envelope");

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn privacy_v5_hashing_user_scrubbing_and_games_anonymity() {
        assert_eq!(CURRENT_PRIVACY_POLICY_VERSION, 5);

        // Domain-separated SHA-256("mercury-editor-did-v1:" + did)
        let h1 = hash_editor_installation_id("test-uuid-1234");
        let h2 = hash_editor_installation_id("test-uuid-1234");
        assert_eq!(h1, h2);
        assert_eq!(h1.len(), 64);
        assert!(h1.bytes().all(|b| b.is_ascii_hexdigit()));
        assert_ne!(h1, hash_editor_installation_id("other-uuid"));

        // scrub_sentry_event preserves ONLY user.id and strips email/username/ip_address/other.
        let mut other = BTreeMap::new();
        other.insert("hostname".to_owned(), json!("alice-macbook"));
        let raw_event = sentry::protocol::Event {
            user: Some(sentry::User {
                id: Some(h1.clone()),
                email: Some("alice@example.com".to_owned()),
                username: Some("alice".to_owned()),
                ip_address: Some(sentry::protocol::IpAddress::Auto),
                other,
                ..Default::default()
            }),
            message: Some("failed at /private/tmp/a --token=tok123 https://u:p@host.io/x?token=q9".to_owned()),
            ..Default::default()
        };
        let scrubbed = scrub_sentry_event(raw_event);
        let u = scrubbed.user.expect("id should be preserved");
        assert_eq!(u.id.as_deref(), Some(h1.as_str()));
        assert!(u.email.is_none());
        assert!(u.username.is_none());
        assert!(u.ip_address.is_none());
        assert!(u.other.is_empty());
        let msg = scrubbed.message.unwrap();
        assert!(!msg.contains("/private/tmp"));
        assert!(!msg.contains("tok123"));
        assert!(!msg.contains("u:p"));
        assert!(!msg.contains("q9"));

        // mercury-games MUST stay strictly anonymous (user = None).
        let games_cfg = ResolvedTelemetryConfig {
            dsn: GAMES_DEFAULT_DSN.to_owned(),
            release: "demo@1.0.0".to_owned(),
            environment: "production".to_owned(),
            app_name: "mercury_player".to_owned(),
            component: "player".to_owned(),
            database_path: PathBuf::new(),
            traces_sample_rate: 0.0,
            debug: false,
        };
        assert!(!should_attach_installation_user(&games_cfg));

        // mercury-editor attaches hashed installation user ID.
        let editor_cfg = ResolvedTelemetryConfig {
            dsn: EDITOR_DEFAULT_DSN.to_owned(),
            release: "mercury-editor@1.0.0".to_owned(),
            environment: "production".to_owned(),
            app_name: "mercury_editor".to_owned(),
            component: "editor".to_owned(),
            database_path: PathBuf::new(),
            traces_sample_rate: 1.0,
            debug: false,
        };
        assert!(should_attach_installation_user(&editor_cfg));
    }

    #[test]
    fn scrubs_tmp_and_tokens_and_gates_structured_logs() {
        let _lock = ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let _g1 = ScopedEnvVar::set("MERCURY_DISABLE_SENTRY", None);
        let _g2 = ScopedEnvVar::set("DO_NOT_TRACK", None);
        let _g3 = ScopedEnvVar::set("MERCURY_SENTRY_DSN", None);

        let cleaned = scrub_telemetry_text_with(
            "err /Users/alice/p /private/tmp/run/a.txt /tmp/b.txt /tmpfoo Bearer abc.def MERCURY_TOKEN=secret1 --token secret2 --token=secret3 https://user:pass@example.com/p?token=secret4&ok=1",
            "/Users/alice",
        );
        assert!(cleaned.contains("~/p"), "{cleaned}");
        assert!(cleaned.contains("<tmp>/run/a.txt"), "{cleaned}");
        assert!(cleaned.contains("<tmp>/b.txt"), "{cleaned}");
        assert!(cleaned.contains("/tmpfoo"), "{cleaned}");
        assert!(cleaned.contains("Bearer [REDACTED]"), "{cleaned}");
        assert!(cleaned.contains("MERCURY_TOKEN=[REDACTED]"), "{cleaned}");
        assert!(cleaned.contains("--token [REDACTED]"), "{cleaned}");
        assert!(cleaned.contains("--token=[REDACTED]"), "{cleaned}");
        assert!(cleaned.contains("https://[REDACTED]@example.com/p?token=[REDACTED]&ok=1"), "{cleaned}");
        for secret in ["alice", "abc.def", "secret1", "secret2", "secret3", "secret4", "user:pass"] {
            assert!(!cleaned.contains(secret), "leaked {secret} in {cleaned}");
        }

        // Structured logs are strictly gated on crash_reports consent and env opt-outs.
        let backend = Arc::new(RecordingTelemetryBackend::default());
        let mgr = TelemetryManager::new(backend.clone());
        let _ = mgr.init(TelemetryConfig {
            dsn: "http://testkey@127.0.0.1:9/1".to_owned(),
            release: "mercury-editor@1.0.0".to_owned(),
            app_name: "mercury_editor".to_owned(),
            component: "editor".to_owned(),
            ..Default::default()
        });
        assert!(!mgr.log_warn("console", "blocked before consent"));

        // Enable only product_usage -> logs stay blocked.
        mgr.apply_settings_preferences(
            TelemetryPreferences {
                product_usage: true,
                ..Default::default()
            },
            CURRENT_PRIVACY_POLICY_VERSION,
        );
        assert!(!mgr.log_error("console", "blocked without crash_reports"));

        // Enable crash_reports -> logs forward with normalized platform attrs.
        mgr.apply_settings_preferences(
            TelemetryPreferences {
                crash_reports: true,
                ..Default::default()
            },
            CURRENT_PRIVACY_POLICY_VERSION,
        );
        assert!(mgr.log_warn("cook", "failed at /tmp/foo.png"));
        {
            let _dnt = ScopedEnvVar::set("DO_NOT_TRACK", Some("1"));
            assert!(!mgr.log_error("cook", "blocked by DO_NOT_TRACK"));
        }
        {
            let _dis = ScopedEnvVar::set("MERCURY_DISABLE_SENTRY", Some("1"));
            assert!(!mgr.log_error("cook", "blocked by MERCURY_DISABLE_SENTRY"));
        }
        let st = backend.state.lock().unwrap();
        assert_eq!(st.logs.len(), 1);
        assert_eq!(st.logs[0].0, TelemetryLogLevel::Warn);
        assert_eq!(st.logs[0].1, "cook");
        assert_eq!(st.logs[0].2, "failed at <tmp>/foo.png");
        assert!(st.logs[0].3.iter().any(|(k, v)| k == "platform" && v == normalized_platform()));
        assert!(st.logs[0].3.iter().any(|(k, v)| k == "os.name" && v == normalized_os_name()));
        assert!(st.logs[0].3.iter().any(|(k, v)| k == "device.arch" && v == normalized_device_arch()));
    }
}
