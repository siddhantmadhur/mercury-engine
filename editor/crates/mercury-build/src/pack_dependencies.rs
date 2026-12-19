// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Walks referenced assets starting from a project's `.mproj` and C++ source literals
//! so release packaging includes only files the game actually uses.
//!
//! Mirrors C++ `editor/pack_dependencies.{h,cc}` 1:1.

use std::collections::{HashSet, VecDeque};
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};

use mercury_mtext::Value;
use walkdir::WalkDir;

use crate::fs_util::{lexically_relative, to_generic_string, weakly_canonical};
use crate::project::{ProjectFile, RES_PREFIX};

/// Result of [`collect_referenced_project_files`].
#[derive(Debug, Clone, Default)]
pub struct PackDependencyResult {
    /// Project-relative generic paths (sorted, deduplicated) to pack into `game.mpk`.
    pub files: Vec<PathBuf>,
    pub warnings: Vec<String>,
    pub cancelled: bool,
}

fn is_source_extension(ext: &str) -> bool {
    matches!(
        ext,
        ".cc" | ".cpp" | ".cxx" | ".c" | ".h" | ".hh" | ".hpp" | ".tmp" | ".bzl"
    )
}

fn is_skipped_at_root(name: &str) -> bool {
    matches!(
        name,
        "CMakeLists.txt"
            | "CMakePresets.json"
            | "CMakeUserPresets.json"
            | "CMakeCache.txt"
            | "CMakeFiles"
            | "Cargo.toml"
            | "Cargo.lock"
            | "build"
            | "target"
            | "compile_commands.json"
            | "imgui.ini"
            | "tests"
            | "system"
            | "Tests"
            | "Extensions"
            | "Builds"
    ) || name.starts_with("cmake-build")
}

fn is_text_mtext_extension(ext: &str) -> bool {
    matches!(
        ext,
        ".mproj" | ".mmap" | ".mprefab" | ".masset" | ".manim" | ".minput" | ".mimport"
    )
}

fn dotted_lower_ext(path: &Path) -> String {
    path.extension()
        .and_then(|e| e.to_str())
        .map(|e| format!(".{}", e.to_ascii_lowercase()))
        .unwrap_or_default()
}

fn percent_decode(text: &str) -> Option<String> {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let hex_val = |b: u8| -> Option<u8> {
        match b {
            b'0'..=b'9' => Some(b - b'0'),
            b'a'..=b'f' => Some(b - b'a' + 10),
            b'A'..=b'F' => Some(b - b'A' + 10),
            _ => None,
        }
    };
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
        let hi = hex_val(bytes[i + 1])?;
        let lo = hex_val(bytes[i + 2])?;
        let val = (hi << 4) | lo;
        if val == 0 {
            return None;
        }
        out.push(val);
        i += 3;
    }
    String::from_utf8(out).ok()
}

/// Mirrors `UI::ResolveRelativePath(base_res, ref)`.
fn resolve_relative_ui_path(base_res: &str, raw_ref: &str) -> String {
    if raw_ref.starts_with(RES_PREFIX)
        || raw_ref.starts_with("mercury://")
        || raw_ref.starts_with("http://")
        || raw_ref.starts_with("https://")
    {
        return raw_ref.to_string();
    }
    let Some(base_rel) = base_res.strip_prefix(RES_PREFIX) else {
        return raw_ref.to_string();
    };
    let base_dir = match base_rel.rfind('/') {
        Some(idx) => &base_rel[..idx],
        None => "",
    };
    let mut parts: Vec<&str> = base_dir
        .split('/')
        .filter(|s| !s.is_empty() && *s != ".")
        .collect();
    for seg in raw_ref.split('/') {
        if seg.is_empty() || seg == "." {
            continue;
        }
        if seg == ".." {
            parts.pop();
        } else {
            parts.push(seg);
        }
    }
    format!("{RES_PREFIX}{}", parts.join("/"))
}

struct DependencyWalker<'a> {
    real_root: PathBuf,
    cancel: Option<&'a AtomicBool>,
    visited: HashSet<String>,
    warned: HashSet<String>,
    queue: VecDeque<PathBuf>,
    files: Vec<PathBuf>,
    warnings: Vec<String>,
}

impl<'a> DependencyWalker<'a> {
    fn new(real_root: PathBuf, cancel: Option<&'a AtomicBool>) -> Self {
        Self {
            real_root,
            cancel,
            visited: HashSet::new(),
            warned: HashSet::new(),
            queue: VecDeque::new(),
            files: Vec::new(),
            warnings: Vec::new(),
        }
    }

    fn cancelled(&self) -> bool {
        self.cancel.is_some_and(|c| c.load(Ordering::Relaxed))
    }

    fn normalize_ref(raw: &str) -> String {
        raw.trim().replace('\\', "/")
    }

    fn warn_once(&mut self, msg: String) {
        if self.warned.insert(msg.clone()) {
            self.warnings.push(msg);
        }
    }

    fn seed_path(&mut self, abs_or_rel: &Path, origin: &str) {
        if abs_or_rel.as_os_str().is_empty() {
            return;
        }
        let candidate = if abs_or_rel.is_absolute() {
            abs_or_rel.to_path_buf()
        } else {
            self.real_root.join(abs_or_rel)
        };
        self.enqueue_filesystem_path(&candidate, origin, true);
    }

    fn seed_res(&mut self, raw_ref: &str, origin: &str, warn_if_missing: bool) {
        let normalized = Self::normalize_ref(raw_ref);
        let Some(rel) = normalized.strip_prefix(RES_PREFIX) else {
            return;
        };
        if rel.is_empty() || rel.ends_with('/') {
            return;
        }
        let desc = format!("{origin} -> {normalized}");
        let candidate = self.real_root.join(rel);
        self.enqueue_filesystem_path(&candidate, &desc, warn_if_missing);
    }

    fn seed_source_directory_literals(&mut self, source_dir_name: &str) {
        let src_dir = self.real_root.join(source_dir_name);
        let Ok(meta) = fs::symlink_metadata(&src_dir) else {
            return;
        };
        if meta.file_type().is_symlink() || !meta.file_type().is_dir() {
            return;
        }
        let mut walker = WalkDir::new(&src_dir).follow_links(false).into_iter();
        while let Some(entry_res) = walker.next() {
            if self.cancelled() {
                return;
            }
            let Ok(entry) = entry_res else {
                continue;
            };
            let path = entry.path();
            if entry.path_is_symlink() {
                if entry.file_type().is_dir() {
                    walker.skip_current_dir();
                }
                continue;
            }
            if entry.file_type().is_dir() {
                if path != src_dir
                    && path
                        .file_name()
                        .and_then(|n| n.to_str())
                        .is_some_and(|n| n.starts_with('.'))
                {
                    walker.skip_current_dir();
                }
                continue;
            }
            if !entry.file_type().is_file() {
                continue;
            }
            let ext = dotted_lower_ext(path);
            if !is_source_extension(&ext) {
                continue;
            }
            let Ok(text) = fs::read_to_string(path) else {
                continue;
            };
            let origin = lexically_relative(path, &self.real_root)
                .map(|r| to_generic_string(&r))
                .unwrap_or_default();
            self.scan_source_literals(&text, &origin);
        }
    }

    fn is_allowed_relative_path(rel: &Path) -> bool {
        if rel.as_os_str().is_empty() || rel == Path::new(".") {
            return false;
        }
        let mut first = true;
        for comp in rel.components() {
            match comp {
                Component::Normal(seg) => {
                    let s = seg.to_string_lossy();
                    if s.is_empty() || s.starts_with('.') {
                        return false;
                    }
                    if first && is_skipped_at_root(&s) {
                        return false;
                    }
                    first = false;
                }
                _ => return false,
            }
        }
        !is_source_extension(&dotted_lower_ext(rel))
    }

    fn find_in_directory(dir: &Path, filename: &Path) -> Option<PathBuf> {
        let exact = dir.join(filename);
        if exact.exists() {
            return Some(exact);
        }
        if !dir.is_dir() {
            return None;
        }
        let wanted = filename.to_string_lossy().to_ascii_lowercase();
        for entry in fs::read_dir(dir).ok()?.flatten() {
            if entry.file_name().to_string_lossy().to_ascii_lowercase() == wanted {
                return Some(entry.path());
            }
        }
        None
    }

    fn find_model_dependency(
        &self,
        model_dir: &Path,
        raw_ref: &str,
        search_texture_dirs: bool,
    ) -> Option<PathBuf> {
        let r = Self::normalize_ref(raw_ref);
        if r.is_empty() || r.starts_with("data:") {
            return None;
        }
        if let Some(rel) = r.strip_prefix(RES_PREFIX) {
            return Some(self.real_root.join(rel));
        }
        let rel_ref = Path::new(&r);
        if rel_ref.is_absolute() {
            return None;
        }
        let file = rel_ref.file_name()?;
        let direct_parent = model_dir
            .join(rel_ref)
            .parent()
            .map(Path::to_path_buf)
            .unwrap_or_else(|| model_dir.to_path_buf());
        if let Some(found) = Self::find_in_directory(&direct_parent, Path::new(file)) {
            return Some(found);
        }
        if !search_texture_dirs {
            return Some(model_dir.join(rel_ref));
        }

        let mut dir = model_dir.to_path_buf();
        for _ in 0..6 {
            for sub in ["", "Textures", "textures", "Texture", "texture"] {
                let candidate_dir = if sub.is_empty() {
                    dir.clone()
                } else {
                    dir.join(sub)
                };
                if let Some(found) = Self::find_in_directory(&candidate_dir, Path::new(file)) {
                    return Some(found);
                }
            }
            if dir == self.real_root {
                break;
            }
            match dir.parent() {
                Some(p) if p != dir => dir = p.to_path_buf(),
                _ => break,
            }
        }
        Some(model_dir.join(rel_ref))
    }

    fn enqueue_filesystem_path(&mut self, candidate: &Path, desc: &str, warn_if_missing: bool) {
        let meta = match fs::symlink_metadata(candidate) {
            Ok(m) => m,
            Err(_) => {
                if warn_if_missing {
                    self.warn_once(format!("Referenced asset not found: {desc}"));
                }
                return;
            }
        };
        if meta.file_type().is_symlink() {
            self.warn_once(format!("Skipped symlink referenced asset: {desc}"));
            return;
        }
        if !meta.file_type().is_file() {
            return;
        }
        let Ok(real_file) = weakly_canonical(candidate) else {
            return;
        };
        let Some(rel) = lexically_relative(&real_file, &self.real_root) else {
            return;
        };
        if !Self::is_allowed_relative_path(&rel) {
            return;
        }
        let key = to_generic_string(&rel);
        if self.visited.insert(key.clone()) {
            self.files.push(rel.clone());
            self.queue.push_back(rel.clone());
            if dotted_lower_ext(&rel) != ".mimport" {
                let mut sidecar_os = real_file.into_os_string();
                sidecar_os.push(".mimport");
                let sidecar = PathBuf::from(sidecar_os);
                self.enqueue_filesystem_path(&sidecar, &format!("{key}.mimport"), false);
            }
        }
    }

    fn enqueue_resolved_ref(&mut self, base_res: &str, raw_ref: &str, origin: &str) {
        let clean = Self::normalize_ref(raw_ref);
        if clean.is_empty()
            || clean.starts_with("mercury://")
            || clean.starts_with("data:")
            || clean.starts_with("http://")
            || clean.starts_with("https://")
        {
            return;
        }
        let resolved = resolve_relative_ui_path(base_res, &clean);
        if resolved.starts_with(RES_PREFIX) {
            self.seed_res(&resolved, origin, true);
        }
    }

    fn scan_source_literals(&mut self, text: &str, origin: &str) {
        let bytes = text.as_bytes();
        let mut pos = 0usize;
        while pos < text.len() {
            let Some(rel_hit) = text[pos..].find(RES_PREFIX) else {
                break;
            };
            let hit = pos + rel_hit;
            let mut end = hit + RES_PREFIX.len();
            while end < bytes.len() {
                let b = bytes[end];
                if matches!(
                    b,
                    b'"' | b'\'' | b'\n' | b'\r' | b'\\' | b'<' | b'>' | b'*' | b'?'
                ) {
                    break;
                }
                end += 1;
            }
            if end < bytes.len() && bytes[end] == b'"' && end > hit + RES_PREFIX.len() {
                self.seed_res(&text[hit..end], origin, false);
            }
            pos = end + 1;
        }
    }

    fn run(mut self) -> PackDependencyResult {
        while let Some(rel) = self.queue.pop_front() {
            if self.cancelled() {
                return PackDependencyResult {
                    cancelled: true,
                    ..Default::default()
                };
            }
            self.inspect_file(&rel);
        }
        if self.cancelled() {
            return PackDependencyResult {
                cancelled: true,
                ..Default::default()
            };
        }
        self.files.sort();
        PackDependencyResult {
            files: self.files,
            warnings: self.warnings,
            cancelled: false,
        }
    }

    fn inspect_file(&mut self, rel: &Path) {
        let abs_path = self.real_root.join(rel);
        let rel_generic = to_generic_string(rel);
        let res_path = format!("{RES_PREFIX}{rel_generic}");
        let ext = dotted_lower_ext(rel);

        if is_text_mtext_extension(&ext) {
            self.inspect_mtext(&abs_path, &res_path);
        } else if ext == ".uxml" {
            self.inspect_uxml(&abs_path, &res_path);
        } else if ext == ".uss" {
            self.inspect_uss(&abs_path, &res_path);
        } else if ext == ".obj" {
            self.inspect_obj(&abs_path, &res_path);
        } else if ext == ".mtl" {
            self.inspect_mtl(&abs_path, &res_path);
        } else if ext == ".gltf" {
            self.inspect_gltf(&abs_path, &res_path);
        } else if ext == ".dae" {
            self.inspect_dae(&abs_path, &res_path);
        }
    }

    fn collect_mtext_value(&mut self, v: &Value, origin: &str) {
        match v {
            Value::ResourceRef(path) => self.seed_res(path, origin, true),
            Value::String(s) => {
                if s.starts_with(RES_PREFIX) {
                    self.seed_res(s, origin, true);
                }
            }
            Value::Array(items) => {
                for item in items {
                    self.collect_mtext_value(item, origin);
                }
            }
            _ => {}
        }
    }

    fn inspect_mtext(&mut self, abs_path: &Path, origin: &str) {
        let Ok(doc) = mercury_mtext::load_file(abs_path) else {
            return;
        };
        for sec in &doc.sections {
            for prop in sec.attributes.iter() {
                self.collect_mtext_value(&prop.value, origin);
            }
            for prop in sec.properties.iter() {
                self.collect_mtext_value(&prop.value, origin);
            }
        }
    }

    fn extract_css_urls(&mut self, text: &str, base_res: &str, origin: &str) {
        let lower = text.to_ascii_lowercase();
        let bytes = text.as_bytes();
        let mut pos = 0usize;
        while pos < lower.len() {
            let Some(rel_hit) = lower[pos..].find("url(") else {
                break;
            };
            let start = pos + rel_hit + 4;
            let Some(rel_end) = text[start..].find(')') else {
                break;
            };
            let raw = text[start..start + rel_end].trim();
            let unquoted = if (raw.starts_with('"') && raw.ends_with('"') && raw.len() >= 2)
                || (raw.starts_with('\'') && raw.ends_with('\'') && raw.len() >= 2)
            {
                &raw[1..raw.len() - 1]
            } else {
                raw
            };
            if !unquoted.is_empty() {
                self.enqueue_resolved_ref(base_res, unquoted, origin);
            }
            pos = start + rel_end + 1;
        }
        // Also scan any quoted "res://..." string literals.
        let mut qpos = 0usize;
        while qpos < text.len() {
            let Some(rel_hit) = text[qpos..].find(RES_PREFIX) else {
                break;
            };
            let hit = qpos + rel_hit;
            let mut end = hit + RES_PREFIX.len();
            while end < bytes.len() {
                let b = bytes[end];
                if matches!(b, b'"' | b'\'' | b')' | b';' | b'<' | b'>') || b.is_ascii_whitespace()
                {
                    break;
                }
                end += 1;
            }
            self.enqueue_resolved_ref(base_res, &text[hit..end], origin);
            qpos = end;
        }
    }

    fn inspect_uxml(&mut self, abs_path: &Path, base_res: &str) {
        let Ok(text) = fs::read_to_string(abs_path) else {
            return;
        };
        // Parse XML tag attributes cleanly (handles src="...", style="...", res://...).
        let bytes = text.as_bytes();
        let mut i = 0usize;
        while i < bytes.len() {
            if bytes[i] != b'<' {
                i += 1;
                continue;
            }
            // Skip comments
            if text[i..].starts_with("<!--") {
                if let Some(end) = text[i + 4..].find("-->") {
                    i = i + 4 + end + 3;
                    continue;
                }
                break;
            }
            let Some(rel_close) = text[i..].find('>') else {
                break;
            };
            let tag_body = &text[i + 1..i + rel_close];
            self.inspect_uxml_tag_attrs(tag_body, base_res);
            i += rel_close + 1;
        }
    }

    fn inspect_uxml_tag_attrs(&mut self, tag_body: &str, base_res: &str) {
        let bytes = tag_body.as_bytes();
        // Skip tag name
        let mut i = 0usize;
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i < bytes.len() && (bytes[i] == b'/' || bytes[i] == b'?' || bytes[i] == b'!') {
            return;
        }
        while i < bytes.len() && !bytes[i].is_ascii_whitespace() && bytes[i] != b'/' {
            i += 1;
        }
        while i < bytes.len() {
            while i < bytes.len() && (bytes[i].is_ascii_whitespace() || bytes[i] == b'/') {
                i += 1;
            }
            let name_start = i;
            while i < bytes.len()
                && !bytes[i].is_ascii_whitespace()
                && bytes[i] != b'='
                && bytes[i] != b'/'
            {
                i += 1;
            }
            let attr_name = &tag_body[name_start..i];
            if attr_name.is_empty() {
                break;
            }
            while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            if i >= bytes.len() || bytes[i] != b'=' {
                continue;
            }
            i += 1;
            while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            if i >= bytes.len() {
                break;
            }
            let quote = bytes[i];
            if quote != b'"' && quote != b'\'' {
                continue;
            }
            i += 1;
            let val_start = i;
            while i < bytes.len() && bytes[i] != quote {
                i += 1;
            }
            let val = &tag_body[val_start..i];
            if i < bytes.len() {
                i += 1;
            }

            if attr_name == "style" {
                self.extract_css_urls(val, base_res, base_res);
            } else if attr_name == "src" || val.starts_with(RES_PREFIX) {
                self.enqueue_resolved_ref(base_res, val, base_res);
            }
        }
    }

    fn inspect_uss(&mut self, abs_path: &Path, base_res: &str) {
        let Ok(text) = fs::read_to_string(abs_path) else {
            return;
        };
        // Strip /* ... */ comments
        let mut stripped = String::with_capacity(text.len());
        let mut pos = 0usize;
        while pos < text.len() {
            if let Some(rel) = text[pos..].find("/*") {
                stripped.push_str(&text[pos..pos + rel]);
                if let Some(end) = text[pos + rel + 2..].find("*/") {
                    pos = pos + rel + 2 + end + 2;
                } else {
                    break;
                }
            } else {
                stripped.push_str(&text[pos..]);
                break;
            }
        }

        // Handle @import "foo.uss"; (not wrapped in url(...))
        let lower = stripped.to_ascii_lowercase();
        let mut ipos = 0usize;
        while ipos < lower.len() {
            let Some(rel) = lower[ipos..].find("@import") else {
                break;
            };
            let start = ipos + rel + 7;
            let rest = stripped[start..].trim_start();
            if let Some(q) = rest.as_bytes().first().copied().filter(|&b| b == b'"' || b == b'\'')
                && let Some(end) = rest[1..].find(q as char)
            {
                let imp = &rest[1..1 + end];
                self.enqueue_resolved_ref(base_res, imp, base_res);
            }
            ipos = start;
        }

        self.extract_css_urls(&stripped, base_res, base_res);
    }

    fn inspect_obj(&mut self, abs_path: &Path, origin: &str) {
        let Ok(text) = fs::read_to_string(abs_path) else {
            return;
        };
        let model_dir = abs_path.parent().unwrap_or_else(|| Path::new("."));
        for line in text.lines() {
            let trimmed = line.trim();
            if trimmed.len() < 7 {
                continue;
            }
            if !trimmed[..6].eq_ignore_ascii_case("mtllib")
                || !trimmed.as_bytes()[6].is_ascii_whitespace()
            {
                continue;
            }
            let mut mtl_ref = trimmed[6..].trim();
            if mtl_ref.len() >= 2 && mtl_ref.starts_with('"') && mtl_ref.ends_with('"') {
                mtl_ref = &mtl_ref[1..mtl_ref.len() - 1];
            }
            if mtl_ref.is_empty() {
                continue;
            }
            if let Some(target) = self.find_model_dependency(model_dir, mtl_ref, false) {
                self.enqueue_filesystem_path(&target, &format!("{origin} -> {mtl_ref}"), true);
            }
        }
    }

    fn is_mtl_texture_directive(lower_kw: &str) -> bool {
        matches!(
            lower_kw,
            "map_ka"
                | "map_kd"
                | "map_ks"
                | "map_ke"
                | "map_ns"
                | "map_d"
                | "map_bump"
                | "bump"
                | "disp"
                | "decal"
                | "refl"
                | "norm"
                | "map_pr"
                | "map_pm"
                | "map_ps"
                | "map_ao"
                | "map_roughness"
                | "map_metallic"
                | "map_normal"
                | "map_tr"
        )
    }

    fn mtl_option_arg_count(lower_opt: &str) -> i32 {
        match lower_opt {
            "-mm" => 2,
            "-o" | "-s" | "-t" => -3,
            "-bm" | "-boost" | "-blendu" | "-blendv" | "-cc" | "-clamp" | "-imfchan"
            | "-texres" | "-type" => 1,
            _ => 0,
        }
    }

    fn extract_mtl_texture_ref(args: &str) -> String {
        let bytes = args.as_bytes();
        let mut i = 0usize;
        let skip_ws = |idx: &mut usize| {
            while *idx < bytes.len() && bytes[*idx].is_ascii_whitespace() {
                *idx += 1;
            }
        };
        let next_token = |idx: &mut usize| -> &str {
            skip_ws(idx);
            let start = *idx;
            while *idx < bytes.len() && !bytes[*idx].is_ascii_whitespace() {
                *idx += 1;
            }
            &args[start..*idx]
        };

        while i < bytes.len() {
            skip_ws(&mut i);
            if i >= bytes.len() || bytes[i] != b'-' {
                break;
            }
            let saved = i;
            let opt = next_token(&mut i).to_ascii_lowercase();
            let count = Self::mtl_option_arg_count(&opt);
            if count == 0 {
                i = saved;
                break;
            }
            if count > 0 {
                for _ in 0..count {
                    let _ = next_token(&mut i);
                }
            } else {
                for _ in 0..(-count) {
                    let before = i;
                    let tok = next_token(&mut i);
                    if tok.parse::<f64>().is_err() {
                        i = before;
                        break;
                    }
                }
            }
        }
        let mut rest = args[i..].trim();
        if rest.len() >= 2 && rest.starts_with('"') && rest.ends_with('"') {
            rest = &rest[1..rest.len() - 1];
        }
        rest.to_string()
    }

    fn inspect_mtl(&mut self, abs_path: &Path, origin: &str) {
        let Ok(text) = fs::read_to_string(abs_path) else {
            return;
        };
        let model_dir = abs_path.parent().unwrap_or_else(|| Path::new("."));
        for line in text.lines() {
            let trimmed = line.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            let split = trimmed
                .find(|c: char| c.is_ascii_whitespace())
                .unwrap_or(trimmed.len());
            let directive = trimmed[..split].to_ascii_lowercase();
            if !Self::is_mtl_texture_directive(&directive) {
                continue;
            }
            let tex_ref = Self::extract_mtl_texture_ref(&trimmed[split..]);
            if tex_ref.is_empty() {
                continue;
            }
            if let Some(target) = self.find_model_dependency(model_dir, &tex_ref, true) {
                self.enqueue_filesystem_path(&target, &format!("{origin} -> {tex_ref}"), true);
            }
        }
    }

    fn inspect_gltf(&mut self, abs_path: &Path, origin: &str) {
        let Ok(text) = fs::read_to_string(abs_path) else {
            return;
        };
        let Ok(doc) = serde_json::from_str::<serde_json::Value>(&text) else {
            return;
        };
        let Some(obj) = doc.as_object() else {
            return;
        };
        let model_dir = abs_path.parent().unwrap_or_else(|| Path::new("."));
        for (key, search_textures) in [("buffers", false), ("images", true)] {
            let Some(arr) = obj.get(key).and_then(serde_json::Value::as_array) else {
                continue;
            };
            for item in arr {
                let Some(raw) = item.get("uri").and_then(serde_json::Value::as_str) else {
                    continue;
                };
                if raw.is_empty() || raw.starts_with("data:") {
                    continue;
                }
                let decoded = percent_decode(raw).unwrap_or_else(|| raw.to_string());
                if let Some(target) = self.find_model_dependency(model_dir, &decoded, search_textures) {
                    self.enqueue_filesystem_path(&target, &format!("{origin} -> {decoded}"), true);
                }
            }
        }
    }

    fn inspect_dae(&mut self, abs_path: &Path, origin: &str) {
        let Ok(text) = fs::read_to_string(abs_path) else {
            return;
        };
        let model_dir = abs_path.parent().unwrap_or_else(|| Path::new("."));
        let lower = text.to_ascii_lowercase();
        let mut pos = 0usize;
        while pos < lower.len() {
            let Some(rel_open) = lower[pos..].find("<init_from") else {
                break;
            };
            let tag_start = pos + rel_open;
            let Some(rel_gt) = text[tag_start..].find('>') else {
                break;
            };
            let content_start = tag_start + rel_gt + 1;
            let Some(rel_close) = lower[content_start..].find("</init_from>") else {
                break;
            };
            let raw = text[content_start..content_start + rel_close].trim();
            if !raw.is_empty() {
                let decoded = percent_decode(raw).unwrap_or_else(|| raw.to_string());
                if let Some(target) = self.find_model_dependency(model_dir, &decoded, true) {
                    self.enqueue_filesystem_path(&target, &format!("{origin} -> {decoded}"), true);
                }
            }
            pos = content_start + rel_close + "</init_from>".len();
        }
    }
}

/// Collects all project files reachable from `project_file` (plus literal `res://` asset
/// references in `Source/` or `src/` and `extra_icon`).
pub fn collect_referenced_project_files(
    project_root: &Path,
    project_file: &Path,
    extra_icon: Option<&Path>,
    cancel: Option<&AtomicBool>,
) -> PackDependencyResult {
    let Ok(real_root) = weakly_canonical(project_root) else {
        return PackDependencyResult::default();
    };
    if real_root.as_os_str().is_empty() || !real_root.is_dir() {
        return PackDependencyResult::default();
    }

    let mut walker = DependencyWalker::new(real_root.clone(), cancel);
    walker.seed_path(project_file, "project file");
    if let Some(icon) = extra_icon
        && !icon.as_os_str().is_empty()
    {
        let icon_str = to_generic_string(icon);
        if icon_str.starts_with(RES_PREFIX) {
            walker.seed_res(&icon_str, "package icon", true);
        } else {
            walker.seed_path(icon, "package icon");
        }
    }

    let source_dir = if let Ok(proj) = ProjectFile::load(project_file) {
        proj.layout().source_dir.to_string()
    } else if real_root.join("Source").is_dir() {
        "Source".to_string()
    } else {
        "src".to_string()
    };
    walker.seed_source_directory_literals(&source_dir);
    walker.run()
}
