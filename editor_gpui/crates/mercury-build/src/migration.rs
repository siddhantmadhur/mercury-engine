// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Multi-version game project folder structure migration engine (v1 -> v2).
//!
//! Mirrors C++ `mercury/project/project_migration.{h,cc}` 1:1:
//! - Dry-run planning (`plan_project_migration`) with exact-case checks on case-insensitive FS
//! - Optional pre-migration backup (symlink-safe, recursion-safe, skips >1 MiB untouched binaries)
//! - Two-step case-only renames for APFS/NTFS
//! - `mtext` resource + `[build]` `include_dirs`/`libraries` rewriting
//! - `.uxml` / `.uss` `res://` and relative `../` rewriting
//! - C++ `"res://..."` literal and `#include` rewriting
//! - Read-only file permission preservation (Git LFS lockable assets)
//! - Full atomic rollback on failure

use std::collections::HashSet;
use std::fs::{self, Permissions};
use std::io;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use mercury_mtext::{Document, Value};
use serde::{Deserialize, Serialize};
use walkdir::WalkDir;

use crate::fs_util::{
    ensure_project_cache_dir, ensure_project_cache_subdir, lexically_normal, lexically_relative,
    paths_equivalent, to_generic_string, weakly_canonical, write_file_atomic,
};
use crate::project::{
    LATEST_PROJECT_LAYOUT_VERSION, LEGACY_PROJECT_LAYOUT_VERSION, PROJECT_CACHE_DIR, ProjectFile,
    ProjectLayout, RES_PREFIX, is_supported_project_layout_version,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FolderMoveRule {
    pub from_rel: &'static str,
    pub to_rel: &'static str,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PathPrefixRule {
    pub from_prefix: &'static str,
    pub to_prefix: &'static str,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IncludeRewriteRule {
    pub from_prefix: &'static str,
    pub to_prefix: &'static str,
}

#[derive(Debug, Clone)]
pub struct LayoutMigrationStep {
    pub from_version: i32,
    pub to_version: i32,
    pub title: &'static str,
    pub description: &'static str,
    pub folder_moves: &'static [FolderMoveRule],
    pub res_prefix_rewrites: &'static [PathPrefixRule],
    pub cpp_include_rewrites: &'static [IncludeRewriteRule],
}

const V1_TO_V2_MOVES: &[FolderMoveRule] = &[
    FolderMoveRule { from_rel: "src", to_rel: "Source" },
    FolderMoveRule { from_rel: "Source/generated", to_rel: "Source/Generated" },
    FolderMoveRule { from_rel: "system", to_rel: "Extensions" },
    FolderMoveRule { from_rel: "maps", to_rel: "Content/Maps" },
    FolderMoveRule { from_rel: "assets", to_rel: "Content/Assets" },
    FolderMoveRule { from_rel: "ui", to_rel: "Content/Interface" },
    FolderMoveRule { from_rel: "input", to_rel: "Content/Input" },
    FolderMoveRule { from_rel: "animations", to_rel: "Content/Animations" },
    FolderMoveRule { from_rel: "prefabs", to_rel: "Content/Prefabs" },
    FolderMoveRule { from_rel: "tests", to_rel: "Tests" },
];

const V1_TO_V2_RES_REWRITES: &[PathPrefixRule] = &[
    PathPrefixRule { from_prefix: "src/generated", to_prefix: "Source/Generated" },
    PathPrefixRule { from_prefix: "src", to_prefix: "Source" },
    PathPrefixRule { from_prefix: "system", to_prefix: "Extensions" },
    PathPrefixRule { from_prefix: "maps", to_prefix: "Content/Maps" },
    PathPrefixRule { from_prefix: "assets", to_prefix: "Content/Assets" },
    PathPrefixRule { from_prefix: "ui", to_prefix: "Content/Interface" },
    PathPrefixRule { from_prefix: "input", to_prefix: "Content/Input" },
    PathPrefixRule { from_prefix: "animations", to_prefix: "Content/Animations" },
    PathPrefixRule { from_prefix: "prefabs", to_prefix: "Content/Prefabs" },
    PathPrefixRule { from_prefix: "tests", to_prefix: "Tests" },
];

const V1_TO_V2_INCLUDE_REWRITES: &[IncludeRewriteRule] = &[
    IncludeRewriteRule { from_prefix: "src/generated/", to_prefix: "Source/Generated/" },
    IncludeRewriteRule { from_prefix: "src/", to_prefix: "Source/" },
    IncludeRewriteRule { from_prefix: "system/", to_prefix: "Extensions/" },
    IncludeRewriteRule { from_prefix: "generated/", to_prefix: "Generated/" },
];

const REGISTERED_STEPS: &[LayoutMigrationStep] = &[LayoutMigrationStep {
    from_version: 1,
    to_version: 2,
    title: "v1 -> v2: Capitalized Unreal/Source 2 project structure",
    description: "Moves code into Source/ (with Source/Generated/) and Extensions/, game content into Content/{Maps, Assets, Interface, Input, Animations, Prefabs}, and tests into Tests/.",
    folder_moves: V1_TO_V2_MOVES,
    res_prefix_rewrites: V1_TO_V2_RES_REWRITES,
    cpp_include_rewrites: V1_TO_V2_INCLUDE_REWRITES,
}];

/// Returns the ordered chain of migration steps from `from_version` to `to_version`.
pub fn get_layout_migration_steps(
    from_version: i32,
    to_version: i32,
) -> Vec<&'static LayoutMigrationStep> {
    let mut chain = Vec::new();
    if from_version < LEGACY_PROJECT_LAYOUT_VERSION
        || to_version > LATEST_PROJECT_LAYOUT_VERSION
        || from_version >= to_version
    {
        return chain;
    }
    let mut current = from_version;
    while current < to_version {
        let mut next_step: Option<&'static LayoutMigrationStep> = None;
        for step in REGISTERED_STEPS {
            if step.from_version == current
                && step.to_version <= to_version
                && next_step.is_none_or(|n| step.to_version > n.to_version)
            {
                next_step = Some(step);
            }
        }
        let Some(step) = next_step else {
            chain.clear();
            return chain;
        };
        chain.push(step);
        current = step.to_version;
    }
    chain
}

/// Applies all `res://` path prefix rewrites across `[from_version, to_version]`.
pub fn rewrite_res_path_for_migration(
    res_path: &str,
    from_version: i32,
    to_version: i32,
) -> String {
    let steps = get_layout_migration_steps(from_version, to_version);
    if steps.is_empty() {
        return res_path.to_string();
    }
    rewrite_res_path_across_steps(res_path, &steps)
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PlannedFolderMove {
    pub from_rel: String,
    pub to_rel: String,
    pub case_only: bool,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PlannedFileRewrite {
    pub path_before: String,
    pub path_after: String,
    pub replacement_count: i32,
    pub is_cpp_source: bool,
    pub sample_changes: Vec<String>,
}

#[derive(Debug, Clone)]
pub struct ProjectMigrationOptions {
    pub target_version: i32,
    pub rewrite_cpp_sources: bool,
    pub create_backup: bool,
    pub backup_dir: Option<PathBuf>,
}

impl Default for ProjectMigrationOptions {
    fn default() -> Self {
        Self {
            target_version: LATEST_PROJECT_LAYOUT_VERSION,
            rewrite_cpp_sources: true,
            create_backup: false,
            backup_dir: None,
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct ProjectMigrationPlan {
    pub mproj_file: PathBuf,
    pub project_root: PathBuf,
    pub from_version: i32,
    pub to_version: i32,
    pub steps: Vec<String>,
    pub folder_moves: Vec<PlannedFolderMove>,
    pub file_rewrites: Vec<PlannedFileRewrite>,
    pub conflicts: Vec<String>,
    pub warnings: Vec<String>,
}

impl ProjectMigrationPlan {
    pub fn already_up_to_date(&self) -> bool {
        self.conflicts.is_empty() && self.from_version == self.to_version && self.from_version > 0
    }

    pub fn can_apply(&self) -> bool {
        self.conflicts.is_empty() && self.from_version > 0 && self.from_version < self.to_version
    }

    /// Converts the plan into the UI snapshot payload matching `me_get_migration_plan_json` / `MigrationPlanData`.
    pub fn to_snapshot(&self) -> MigrationPlanSnapshot {
        MigrationPlanSnapshot {
            has_project: true,
            from_version: self.from_version,
            to_version: self.to_version,
            already_up_to_date: self.already_up_to_date(),
            can_apply: self.can_apply(),
            steps: self.steps.clone(),
            folder_moves: self
                .folder_moves
                .iter()
                .map(|m| MigrationMoveSnapshot {
                    from: m.from_rel.clone(),
                    to: m.to_rel.clone(),
                })
                .collect(),
            file_rewrites: self
                .file_rewrites
                .iter()
                .map(|r| MigrationRewriteSnapshot {
                    path: r.path_before.clone(),
                    count: r.replacement_count,
                    is_cpp: r.is_cpp_source,
                })
                .collect(),
            conflicts: self.conflicts.clone(),
            warnings: self.warnings.clone(),
        }
    }
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct MigrationMoveSnapshot {
    pub from: String,
    pub to: String,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct MigrationRewriteSnapshot {
    pub path: String,
    pub count: i32,
    pub is_cpp: bool,
}

/// UI snapshot payload matching `me_get_migration_plan_json` / `MigrationPlanData`.
#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct MigrationPlanSnapshot {
    pub has_project: bool,
    pub from_version: i32,
    pub to_version: i32,
    pub already_up_to_date: bool,
    pub can_apply: bool,
    pub steps: Vec<String>,
    pub folder_moves: Vec<MigrationMoveSnapshot>,
    pub file_rewrites: Vec<MigrationRewriteSnapshot>,
    pub conflicts: Vec<String>,
    pub warnings: Vec<String>,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct ProjectMigrationResult {
    pub ok: bool,
    pub rolled_back: bool,
    pub from_version: i32,
    pub to_version: i32,
    pub folders_moved: i32,
    pub files_rewritten: i32,
    pub references_updated: i32,
    pub backup_path: Option<PathBuf>,
    pub warnings: Vec<String>,
    pub error: String,
}

const MAX_UNTOUCHED_BACKUP_FILE_BYTES: u64 = 1024 * 1024;

fn is_mtext_ext(ext: &str) -> bool {
    matches!(
        ext,
        ".mproj" | ".mmap" | ".mprefab" | ".masset" | ".manim" | ".minput" | ".mimport"
    )
}

fn is_ui_text_ext(ext: &str) -> bool {
    matches!(ext, ".uxml" | ".uss")
}

fn is_cpp_ext(ext: &str) -> bool {
    matches!(ext, ".cc" | ".cpp" | ".cxx" | ".c" | ".h" | ".hh" | ".hpp")
}

fn is_skipped_walk_dir(name: &str) -> bool {
    name.starts_with('.')
        || matches!(name, "Builds" | "build" | "target")
        || name.starts_with("cmake-build")
}

fn matches_path_prefix(path: &str, prefix: &str) -> bool {
    if prefix.is_empty() || !path.starts_with(prefix) {
        return false;
    }
    path.len() == prefix.len() || path.as_bytes()[prefix.len()] == b'/'
}

fn replace_path_prefix(path: &str, from: &str, to: &str) -> String {
    if !matches_path_prefix(path, from) {
        return path.to_string();
    }
    format!("{to}{}", &path[from.len()..])
}

fn rewrite_relative_path_across_steps(
    rel: &str,
    steps: &[&LayoutMigrationStep],
) -> String {
    let mut cur = rel.to_string();
    for step in steps {
        let mut best: Option<&PathPrefixRule> = None;
        for rule in step.res_prefix_rewrites {
            if matches_path_prefix(&cur, rule.from_prefix)
                && best.is_none_or(|b| rule.from_prefix.len() > b.from_prefix.len())
            {
                best = Some(rule);
            }
        }
        if let Some(rule) = best {
            cur = replace_path_prefix(&cur, rule.from_prefix, rule.to_prefix);
        }
    }
    cur
}

fn rewrite_res_path_across_steps(
    res_path: &str,
    steps: &[&LayoutMigrationStep],
) -> String {
    let Some(rel) = res_path.strip_prefix(RES_PREFIX) else {
        return res_path.to_string();
    };
    let rewritten = rewrite_relative_path_across_steps(rel, steps);
    if rewritten == rel {
        res_path.to_string()
    } else {
        format!("{RES_PREFIX}{rewritten}")
    }
}

#[derive(Debug, Default)]
struct ExactLookup {
    exists_exact: bool,
    exists_ci: bool,
    is_symlink: bool,
    is_directory: bool,
    actual_name: String,
}

fn lookup_entry_in_parent(parent: &Path, name: &str) -> ExactLookup {
    let mut result = ExactLookup::default();
    let Ok(entries) = fs::read_dir(parent) else {
        return result;
    };
    let wanted_lower = name.to_ascii_lowercase();
    for entry in entries.flatten() {
        let entry_name = entry.file_name().to_string_lossy().into_owned();
        if entry_name == name {
            result.exists_exact = true;
            result.exists_ci = true;
            result.actual_name = entry_name;
            if let Ok(meta) = fs::symlink_metadata(entry.path()) {
                result.is_symlink = meta.file_type().is_symlink();
                result.is_directory = meta.file_type().is_dir();
            }
            return result;
        }
        if !result.exists_ci && entry_name.to_ascii_lowercase() == wanted_lower {
            result.exists_ci = true;
            result.actual_name = entry_name;
            if let Ok(meta) = fs::symlink_metadata(entry.path()) {
                result.is_symlink = meta.file_type().is_symlink();
                result.is_directory = meta.file_type().is_dir();
            }
        }
    }
    result
}

fn exact_path_exists_on_disk(root: &Path, rel: &str) -> Option<(bool, bool)> {
    let mut cur = root.to_path_buf();
    let mut last_symlink = false;
    let mut last_dir = false;
    for part in rel.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        let lookup = lookup_entry_in_parent(&cur, part);
        if !lookup.exists_exact {
            return None;
        }
        last_symlink = lookup.is_symlink;
        last_dir = lookup.is_directory;
        if lookup.is_symlink {
            return Some((true, last_dir));
        }
        cur.push(part);
    }
    Some((last_symlink, last_dir))
}

fn map_back_to_disk(rel: &str, moves: &[PlannedFolderMove]) -> String {
    let mut cur = rel.to_string();
    for mv in moves.iter().rev() {
        if matches_path_prefix(&cur, &mv.to_rel) {
            cur = replace_path_prefix(&cur, &mv.to_rel, &mv.from_rel);
        }
    }
    cur
}

fn map_forward_after_moves(rel: &str, moves: &[PlannedFolderMove]) -> String {
    let mut cur = rel.to_string();
    for mv in moves {
        if matches_path_prefix(&cur, &mv.from_rel) {
            cur = replace_path_prefix(&cur, &mv.from_rel, &mv.to_rel);
        }
    }
    cur
}

fn add_sample(samples: &mut Vec<String>, before: &str, after: &str) {
    if samples.len() < 5 {
        samples.push(format!("{before} -> {after}"));
    }
}

fn rewrite_mtext_value(
    v: &mut Value,
    steps: &[&LayoutMigrationStep],
    count: &mut i32,
    samples: &mut Vec<String>,
) -> bool {
    match v {
        Value::ResourceRef(path) => {
            let next = rewrite_res_path_across_steps(path, steps);
            if next != *path {
                add_sample(samples, path, &next);
                *path = next;
                *count += 1;
                return true;
            }
            false
        }
        Value::String(s) => {
            let next = rewrite_res_path_across_steps(s, steps);
            if next != *s {
                add_sample(samples, s, &next);
                *s = next;
                *count += 1;
                return true;
            }
            false
        }
        Value::Array(items) => {
            let mut changed = false;
            for item in items {
                if rewrite_mtext_value(item, steps, count, samples) {
                    changed = true;
                }
            }
            changed
        }
        _ => false,
    }
}

#[derive(Default)]
struct RewriteOutcome {
    ok: bool,
    changed: bool,
    replacement_count: i32,
    new_content: String,
    samples: Vec<String>,
    error: String,
}

fn compute_mtext_rewrite(
    file: &Path,
    source: &str,
    is_mproj: bool,
    target_version: i32,
    steps: &[&LayoutMigrationStep],
) -> RewriteOutcome {
    let mut out = RewriteOutcome {
        ok: true,
        ..Default::default()
    };
    let mut doc: Document = match mercury_mtext::parse(source) {
        Ok(d) => d,
        Err(err) => {
            out.ok = false;
            out.error = format!("{}:{err}", file.display());
            return out;
        }
    };

    for sec in &mut doc.sections {
        for prop in sec.attributes.iter_mut() {
            if rewrite_mtext_value(&mut prop.value, steps, &mut out.replacement_count, &mut out.samples) {
                out.changed = true;
            }
        }
        for prop in sec.properties.iter_mut() {
            if rewrite_mtext_value(&mut prop.value, steps, &mut out.replacement_count, &mut out.samples) {
                out.changed = true;
            }
        }
        if is_mproj && sec.tag == "build" {
            for key in ["include_dirs", "libraries"] {
                if let Some(Value::Array(arr)) = sec.properties.get_mut(key) {
                    for item in arr {
                        if let Value::String(s) = item {
                            let next = rewrite_relative_path_across_steps(s, steps);
                            if next != *s {
                                add_sample(&mut out.samples, s, &next);
                                *s = next;
                                out.replacement_count += 1;
                                out.changed = true;
                            }
                        }
                    }
                }
            }
        }
    }

    if is_mproj
        && let Some(proj) = doc.find_mut("project")
    {
        let prev = proj
            .properties
            .get_int("layout_version", i64::from(LEGACY_PROJECT_LAYOUT_VERSION));
        if prev != i64::from(target_version) {
            proj.properties
                .set("layout_version", Value::Int(i64::from(target_version)));
            add_sample(
                &mut out.samples,
                &format!("layout_version = {prev}"),
                &format!("layout_version = {target_version}"),
            );
            out.replacement_count += 1;
            out.changed = true;
        }
    }

    if out.changed {
        out.new_content = mercury_mtext::write(&doc);
    }
    out
}

fn split_slash_path(p: &str) -> Vec<&str> {
    p.split('/')
        .filter(|seg| !seg.is_empty() && *seg != ".")
        .collect()
}

fn parent_dir_rel(rel_file: &str) -> &str {
    match rel_file.rfind('/') {
        Some(idx) => &rel_file[..idx],
        None => "",
    }
}

fn resolve_relative_to_project(base_dir: &str, rel: &str) -> Option<String> {
    let mut parts: Vec<&str> = split_slash_path(base_dir);
    for seg in split_slash_path(rel) {
        if seg == ".." {
            parts.pop()?;
        } else {
            parts.push(seg);
        }
    }
    Some(parts.join("/"))
}

fn relative_path_between_dirs(from_dir: &str, target_rel: &str) -> String {
    let from_parts = split_slash_path(from_dir);
    let target_parts = split_slash_path(target_rel);
    let mut common = 0usize;
    while common < from_parts.len()
        && common < target_parts.len()
        && from_parts[common] == target_parts[common]
    {
        common += 1;
    }
    let mut out = vec![".."; from_parts.len().saturating_sub(common)];
    for part in &target_parts[common..] {
        out.push(*part);
    }
    out.join("/")
}

fn compute_ui_text_rewrite(
    text: &str,
    rel_before: &str,
    rel_after: &str,
    steps: &[&LayoutMigrationStep],
) -> RewriteOutcome {
    let mut out = RewriteOutcome {
        ok: true,
        ..Default::default()
    };

    // Pass 1: Rewrite res://... references.
    let mut working = String::with_capacity(text.len());
    {
        let bytes = text.as_bytes();
        let mut pos = 0usize;
        while pos < text.len() {
            let Some(rel_hit) = text[pos..].find(RES_PREFIX) else {
                working.push_str(&text[pos..]);
                break;
            };
            let hit = pos + rel_hit;
            working.push_str(&text[pos..hit]);
            let mut end = hit + RES_PREFIX.len();
            while end < bytes.len() {
                let b = bytes[end];
                if matches!(b, b'"' | b'\'' | b')' | b'(' | b'<' | b'>' | b';')
                    || b.is_ascii_whitespace()
                {
                    break;
                }
                end += 1;
            }
            let token = &text[hit..end];
            let next = rewrite_res_path_across_steps(token, steps);
            if next != token {
                add_sample(&mut out.samples, token, &next);
                out.replacement_count += 1;
                out.changed = true;
            }
            working.push_str(&next);
            pos = end;
        }
    }

    // Pass 2: Rewrite relative ../... paths in quoted attributes and url(...).
    {
        let dir_before = parent_dir_rel(rel_before);
        let dir_after = parent_dir_rel(rel_after);
        let mut pass = String::with_capacity(working.len());
        let bytes = working.as_bytes();
        let mut pos = 0usize;
        while pos < working.len() {
            let Some(rel_hit) = working[pos..].find("../") else {
                pass.push_str(&working[pos..]);
                break;
            };
            let hit = pos + rel_hit;
            let mut quote_char: Option<u8> = None;
            let mut eligible = false;
            if hit > 0 && matches!(bytes[hit - 1], b'"' | b'\'') {
                quote_char = Some(bytes[hit - 1]);
                eligible = true;
            } else {
                let mut j = hit;
                while j > 0 && matches!(bytes[j - 1], b' ' | b'\t') {
                    j -= 1;
                }
                if j > 0 && bytes[j - 1] == b'(' {
                    eligible = true;
                }
            }
            let mut end = hit + 3;
            while end < bytes.len() {
                let b = bytes[end];
                if matches!(b, b'"' | b'\'' | b')' | b'(' | b'<' | b'>' | b';')
                    || b.is_ascii_whitespace()
                {
                    break;
                }
                end += 1;
            }
            if let Some(q) = quote_char
                && (end >= bytes.len() || bytes[end] != q)
            {
                eligible = false;
            }
            pass.push_str(&working[pos..hit]);
            let token = &working[hit..end];
            if eligible
                && !token.contains("://")
                && let Some(resolved_before) = resolve_relative_to_project(dir_before, token)
            {
                let resolved_after = rewrite_relative_path_across_steps(&resolved_before, steps);
                if resolved_after != resolved_before {
                    let next = relative_path_between_dirs(dir_after, &resolved_after);
                    if !next.is_empty() && next != token {
                        add_sample(&mut out.samples, token, &next);
                        out.replacement_count += 1;
                        out.changed = true;
                        pass.push_str(&next);
                        pos = end;
                        continue;
                    }
                }
            }
            pass.push_str(token);
            pos = end;
        }
        working = pass;
    }

    if out.changed {
        out.new_content = working;
    }
    out
}

fn rewrite_cpp_include_across_steps(
    inc: &str,
    rel_before: &str,
    steps: &[&LayoutMigrationStep],
) -> String {
    let mut ups = 0usize;
    let mut offset = 0usize;
    while inc[offset..].starts_with("../") {
        ups += 1;
        offset += 3;
    }
    let up_prefix = &inc[..offset];
    let mut rest = inc[offset..].to_string();

    let dir_parts = split_slash_path(parent_dir_rel(rel_before));
    let lands_at_project_root = ups > 0 && ups == dir_parts.len();

    for step in steps {
        if lands_at_project_root
            && step.from_version == 1
            && step.to_version == 2
            && let Some(tail) = rest.strip_prefix("generated/")
        {
            rest = format!("Source/Generated/{tail}");
            continue;
        }
        let mut best: Option<&IncludeRewriteRule> = None;
        for rule in step.cpp_include_rewrites {
            if rest.starts_with(rule.from_prefix)
                && best.is_none_or(|b| rule.from_prefix.len() > b.from_prefix.len())
            {
                best = Some(rule);
            }
        }
        if let Some(rule) = best {
            rest = format!("{}{}", rule.to_prefix, &rest[rule.from_prefix.len()..]);
        }
    }
    format!("{up_prefix}{rest}")
}

fn compute_cpp_rewrite(
    text: &str,
    rel_before: &str,
    steps: &[&LayoutMigrationStep],
) -> RewriteOutcome {
    let mut out = RewriteOutcome {
        ok: true,
        ..Default::default()
    };

    // 1. Rewrite quoted "res://..." string literals.
    let mut working = String::with_capacity(text.len());
    {
        let bytes = text.as_bytes();
        let mut pos = 0usize;
        while pos < text.len() {
            let Some(rel_hit) = text[pos..].find(RES_PREFIX) else {
                working.push_str(&text[pos..]);
                break;
            };
            let hit = pos + rel_hit;
            let has_open_quote = hit > 0 && bytes[hit - 1] == b'"';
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
            let has_close_quote = end < bytes.len() && bytes[end] == b'"';
            working.push_str(&text[pos..hit]);
            let token = &text[hit..end];
            if has_open_quote && has_close_quote && end > hit + RES_PREFIX.len() {
                let next = rewrite_res_path_across_steps(token, steps);
                if next != token {
                    add_sample(&mut out.samples, token, &next);
                    out.replacement_count += 1;
                    out.changed = true;
                }
                working.push_str(&next);
            } else {
                working.push_str(token);
            }
            pos = end;
        }
    }

    // 2. Rewrite #include directives.
    let mut pass = String::with_capacity(working.len());
    {
        let mut line_start = 0usize;
        while line_start < working.len() {
            let (line_end, has_newline) = match working[line_start..].find('\n') {
                Some(idx) => (line_start + idx, true),
                None => (working.len(), false),
            };
            let mut line = working[line_start..line_end].to_string();
            let trimmed_start = line.trim_start_matches([' ', '\t']);
            if let Some(after_hash) = trimmed_start.strip_prefix('#') {
                let after_hash_ws = after_hash.trim_start_matches([' ', '\t']);
                if let Some(after_inc) = after_hash_ws.strip_prefix("include") {
                    let after_inc_ws = after_inc.trim_start_matches([' ', '\t']);
                    let open_char = after_inc_ws.as_bytes().first().copied();
                    if matches!(open_char, Some(b'"' | b'<')) {
                        let open = open_char.unwrap() as char;
                        let close = if open == '"' { '"' } else { '>' };
                        let prefix_len = line.len() - after_inc_ws.len();
                        let path_start = prefix_len + 1;
                        if let Some(rel_end) = line[path_start..].find(close) {
                            let path_end = path_start + rel_end;
                            let inc = &line[path_start..path_end];
                            let updated = rewrite_cpp_include_across_steps(inc, rel_before, steps);
                            if updated != inc {
                                add_sample(
                                    &mut out.samples,
                                    &format!("#include {open}{inc}{close}"),
                                    &format!("#include {open}{updated}{close}"),
                                );
                                line.replace_range(path_start..path_end, &updated);
                                out.replacement_count += 1;
                                out.changed = true;
                            }
                        }
                    }
                }
            }

            pass.push_str(&line);
            if has_newline {
                pass.push('\n');
            }
            line_start = if has_newline {
                line_end + 1
            } else {
                working.len()
            };
        }
    }

    if out.changed {
        out.new_content = pass;
    }
    out
}

fn rename_safe(src: &Path, dst: &Path, case_only: bool) -> Result<(), String> {
    if case_only {
        let parent = src.parent().unwrap_or_else(|| Path::new("."));
        let fname = src
            .file_name()
            .map(|n| n.to_string_lossy().into_owned())
            .unwrap_or_default();
        let mut tmp = parent.join(format!("{fname}.__mercury_migrate_tmp__"));
        let mut suffix = 0u32;
        while fs::symlink_metadata(&tmp).is_ok() {
            suffix += 1;
            tmp = parent.join(format!("{fname}.__mercury_migrate_tmp_{suffix}__"));
        }
        fs::rename(src, &tmp)
            .map_err(|e| format!("failed to rename {} to temporary path: {e}", src.display()))?;
        if let Err(err) = fs::rename(&tmp, dst) {
            let _ = fs::rename(&tmp, src);
            return Err(format!(
                "failed to rename temporary path to {}: {err}",
                dst.display()
            ));
        }
        return Ok(());
    }
    fs::rename(src, dst)
        .map_err(|e| format!("failed to move {} to {}: {e}", src.display(), dst.display()))
}

fn current_timestamp_slug() -> String {
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    format!("{secs}")
}

struct PendingFileWrite {
    rel_after: PathBuf,
    original_bytes: String,
    new_bytes: String,
    orig_perms: Option<Permissions>,
    replacement_count: i32,
}

fn is_readonly_perms(perms: &Permissions) -> bool {
    perms.readonly()
}

fn write_file_atomic_preserving_mode(
    path: &Path,
    data: &str,
    orig_perms: Option<&Permissions>,
) -> Result<(), String> {
    let was_readonly = orig_perms.is_some_and(is_readonly_perms);
    if was_readonly {
        let mut writable = orig_perms.unwrap().clone();
        #[allow(clippy::permissions_set_readonly_false)]
        writable.set_readonly(false);
        fs::set_permissions(path, writable).map_err(|e| {
            format!(
                "could not make read-only file writable ({}): {e}",
                path.display()
            )
        })?;
    }
    if let Err(err) = write_file_atomic(path, data.as_bytes()) {
        if was_readonly && let Some(p) = orig_perms {
            let _ = fs::set_permissions(path, p.clone());
        }
        return Err(format!("could not write updated file {}: {err}", path.display()));
    }
    if let Some(p) = orig_perms {
        fs::set_permissions(path, p.clone()).map_err(|e| {
            format!(
                "could not restore file permissions on {}: {e}",
                path.display()
            )
        })?;
    }
    Ok(())
}

fn strip_trailing_slash(p: &Path) -> PathBuf {
    lexically_normal(p)
}

fn create_project_backup(
    root: &Path,
    backup_dir_in: &Path,
    rewritten_rel_paths: &HashSet<String>,
) -> Result<i32, String> {
    let mut skipped_large = 0i32;
    let backup_dir = strip_trailing_slash(backup_dir_in);
    if fs::symlink_metadata(&backup_dir).is_ok() {
        return Err(format!(
            "backup destination already exists: {}",
            backup_dir.display()
        ));
    }

    let root_abs = strip_trailing_slash(&std::path::absolute(root).unwrap_or_else(|_| root.to_path_buf()));
    let backup_abs = strip_trailing_slash(&std::path::absolute(&backup_dir).unwrap_or_else(|_| backup_dir.clone()));

    let mut first_created_in_root: Option<PathBuf> = None;
    {
        let mut tail = Vec::new();
        let mut cur = backup_abs.clone();
        while let Some(parent) = cur.parent() {
            if parent == cur {
                break;
            }
            if let Some(name) = cur.file_name() {
                tail.push(name.to_os_string());
            }
            if paths_equivalent(parent, &root_abs) {
                let mut check = parent.to_path_buf();
                for (i, part) in tail.iter().rev().enumerate() {
                    check.push(part);
                    let is_last = i + 1 == tail.len();
                    match fs::symlink_metadata(&check) {
                        Ok(meta) => {
                            if meta.file_type().is_symlink() {
                                return Err(format!(
                                    "refusing to write backup through symlink: {}",
                                    check.display()
                                ));
                            }
                            if !is_last && !meta.file_type().is_dir() {
                                return Err(format!(
                                    "backup parent is not a directory: {}",
                                    check.display()
                                ));
                            }
                        }
                        Err(e) if e.kind() == io::ErrorKind::NotFound => {
                            if first_created_in_root.is_none() {
                                first_created_in_root = Some(check.clone());
                            }
                        }
                        Err(_) => {
                            return Err(format!(
                                "refusing to write backup through symlink: {}",
                                check.display()
                            ));
                        }
                    }
                }
                break;
            }
            cur = parent.to_path_buf();
        }
    }

    fs::create_dir_all(&backup_dir).map_err(|e| {
        format!(
            "could not create backup directory {}: {e}",
            backup_dir.display()
        )
    })?;

    let backup_canon_str = weakly_canonical(&backup_dir)
        .ok()
        .map(|p| to_generic_string(&p))
        .unwrap_or_default();

    let is_backup_path = |candidate: &Path| -> bool {
        if paths_equivalent(candidate, &backup_dir) {
            return true;
        }
        if let Some(first) = &first_created_in_root
            && paths_equivalent(candidate, first)
        {
            return true;
        }
        if !backup_canon_str.is_empty()
            && let Ok(cand_canon) = weakly_canonical(candidate)
            && matches_path_prefix(&to_generic_string(&cand_canon), &backup_canon_str)
        {
            return true;
        }
        false
    };

    let mut walker = WalkDir::new(root).follow_links(false).into_iter();
    while let Some(entry_res) = walker.next() {
        let Ok(entry) = entry_res else {
            continue;
        };
        let path = entry.path();
        if path == root {
            continue;
        }
        let Some(rel) = lexically_relative(path, root) else {
            continue;
        };
        if rel.as_os_str().is_empty() || rel == Path::new(".") {
            continue;
        }
        let name = path
            .file_name()
            .map(|n| n.to_string_lossy().into_owned())
            .unwrap_or_default();
        let meta = fs::symlink_metadata(path)
            .map_err(|_| format!("backup stat failed for {}", path.display()))?;
        if meta.file_type().is_symlink() {
            if meta.file_type().is_dir() {
                walker.skip_current_dir();
            }
            continue;
        }
        if meta.file_type().is_dir() {
            if is_skipped_walk_dir(&name) || is_backup_path(path) {
                walker.skip_current_dir();
                continue;
            }
            fs::create_dir_all(backup_dir.join(&rel))
                .map_err(|e| format!("backup mkdir failed: {e}"))?;
            continue;
        }
        if meta.file_type().is_file() {
            if name == "compile_commands.json" || name == ".clangd" {
                continue;
            }
            let rel_generic = to_generic_string(&rel);
            if !rewritten_rel_paths.contains(&rel_generic)
                && meta.len() > MAX_UNTOUCHED_BACKUP_FILE_BYTES
            {
                skipped_large += 1;
                continue;
            }
            let dest = backup_dir.join(&rel);
            if let Some(parent) = dest.parent() {
                fs::create_dir_all(parent).map_err(|e| format!("backup mkdir failed: {e}"))?;
            }
            fs::copy(path, &dest)
                .map_err(|e| format!("backup copy failed for {rel_generic}: {e}"))?;
        }
    }

    Ok(skipped_large)
}

fn remove_if_real_dir(dir: &Path) {
    if let Ok(meta) = fs::symlink_metadata(dir)
        && meta.file_type().is_dir()
        && !meta.file_type().is_symlink()
    {
        let _ = fs::remove_dir_all(dir);
    }
}

fn plan_project_migration_internal(
    mproj_file: &Path,
    options: &ProjectMigrationOptions,
    mut pending_out: Option<&mut Vec<PendingFileWrite>>,
) -> ProjectMigrationPlan {
    let mut plan = ProjectMigrationPlan {
        to_version: options.target_version,
        ..Default::default()
    };

    let project = match ProjectFile::load(mproj_file) {
        Ok(p) => p,
        Err(err) => {
            plan.conflicts
                .push(format!("Could not load project: {err}"));
            return plan;
        }
    };

    plan.mproj_file = project.file().to_path_buf();
    plan.project_root = project.root().to_path_buf();
    plan.from_version = project.layout_version();

    if !is_supported_project_layout_version(options.target_version) {
        plan.conflicts.push(format!(
            "Unsupported target layout version {}",
            options.target_version
        ));
        return plan;
    }
    if plan.from_version > options.target_version {
        plan.conflicts.push(format!(
            "Cannot downgrade project layout from v{} to v{} (only upgrades are supported)",
            plan.from_version, options.target_version
        ));
        return plan;
    }
    if plan.from_version == options.target_version {
        return plan;
    }

    let steps = get_layout_migration_steps(plan.from_version, options.target_version);
    if steps.is_empty() {
        plan.conflicts.push(format!(
            "No migration path registered from layout v{} to v{}",
            plan.from_version, options.target_version
        ));
        return plan;
    }
    for step in &steps {
        plan.steps.push(step.title.to_string());
    }

    let root = plan.project_root.clone();

    // 1. Plan folder moves across all chained steps.
    for step in &steps {
        for rule in step.folder_moves {
            let src_on_disk = map_back_to_disk(rule.from_rel, &plan.folder_moves);
            let Some((src_symlink, src_is_dir)) = exact_path_exists_on_disk(&root, &src_on_disk)
            else {
                continue;
            };
            if src_symlink {
                plan.conflicts
                    .push(format!("Refusing to migrate symlink: {src_on_disk}"));
                continue;
            }
            if !src_is_dir {
                plan.conflicts
                    .push(format!("Expected folder but found file: {src_on_disk}"));
                continue;
            }

            // Check destination parent directories (e.g. Content/ for Content/Maps).
            let mut parent_blocked = false;
            let dst_parts = split_slash_path(rule.to_rel);
            let mut ancestor_rel = String::new();
            for &part in dst_parts.iter().take(dst_parts.len().saturating_sub(1)) {
                let parent_of_ancestor = ancestor_rel.clone();
                if !ancestor_rel.is_empty() {
                    ancestor_rel.push('/');
                }
                ancestor_rel.push_str(part);

                if map_back_to_disk(&ancestor_rel, &plan.folder_moves) != ancestor_rel {
                    continue;
                }

                let search_dir = if parent_of_ancestor.is_empty() {
                    root.clone()
                } else {
                    root.join(map_back_to_disk(&parent_of_ancestor, &plan.folder_moves))
                };
                let lookup = lookup_entry_in_parent(&search_dir, part);
                if lookup.exists_exact {
                    if lookup.is_symlink || !lookup.is_directory {
                        plan.conflicts.push(format!(
                            "Destination parent is not a real directory: {ancestor_rel}"
                        ));
                        parent_blocked = true;
                        break;
                    }
                } else if lookup.exists_ci {
                    let actual_rel = if parent_of_ancestor.is_empty() {
                        lookup.actual_name.clone()
                    } else {
                        format!("{parent_of_ancestor}/{}", lookup.actual_name)
                    };
                    if fs::symlink_metadata(search_dir.join(part)).is_ok() {
                        if lookup.is_symlink || !lookup.is_directory {
                            plan.conflicts.push(format!(
                                "Destination parent '{ancestor_rel}' collides with existing entry '{actual_rel}'"
                            ));
                            parent_blocked = true;
                            break;
                        }
                        plan.folder_moves.push(PlannedFolderMove {
                            from_rel: actual_rel.clone(),
                            to_rel: ancestor_rel.clone(),
                            case_only: true,
                        });
                        plan.warnings.push(format!(
                            "Normalizing existing directory case '{actual_rel}' -> '{ancestor_rel}'"
                        ));
                    } else {
                        plan.warnings.push(format!(
                            "Directory '{actual_rel}' differs only in case from target '{ancestor_rel}'"
                        ));
                    }
                }
            }
            if parent_blocked {
                continue;
            }

            let dst_on_disk = map_back_to_disk(rule.to_rel, &plan.folder_moves);
            let src_abs = root.join(&src_on_disk);
            let dst_abs = root.join(&dst_on_disk);

            let mut case_only = false;
            if let Ok(dst_meta) = fs::symlink_metadata(&dst_abs) {
                if dst_meta.file_type().is_symlink() {
                    plan.conflicts
                        .push(format!("Destination is a symlink: {}", rule.to_rel));
                    continue;
                }
                if paths_equivalent(&src_abs, &dst_abs) {
                    case_only = true;
                } else {
                    plan.conflicts.push(format!(
                        "Destination '{}' already exists (cannot move '{}')",
                        rule.to_rel, rule.from_rel
                    ));
                    continue;
                }
            }

            plan.folder_moves.push(PlannedFolderMove {
                from_rel: rule.from_rel.to_string(),
                to_rel: rule.to_rel.to_string(),
                case_only,
            });
        }
    }

    // Warn if legacy scripts/ has C++ files.
    if let Some((false, true)) = exact_path_exists_on_disk(&root, "scripts") {
        for entry in WalkDir::new(root.join("scripts")).into_iter().flatten() {
            if let Some(ext) = entry.path().extension().and_then(|e| e.to_str()) {
                let lower = format!(".{}", ext.to_ascii_lowercase());
                if matches!(lower.as_str(), ".cc" | ".cpp" | ".cxx") {
                    let target_src = ProjectLayout::for_version(options.target_version).source_dir;
                    plan.warnings.push(format!(
                        "Legacy scripts/ folder contains C++ files; move them into {target_src}/ to compile them."
                    ));
                    break;
                }
            }
        }
    }

    // 2. Scan project files for reference rewrites.
    let mut candidate_files = Vec::new();
    {
        let mut walker = WalkDir::new(&root).follow_links(false).into_iter();
        while let Some(entry_res) = walker.next() {
            let Ok(entry) = entry_res else {
                continue;
            };
            let path = entry.path();
            if path == root {
                continue;
            }
            let Ok(meta) = fs::symlink_metadata(path) else {
                continue;
            };
            if meta.file_type().is_symlink() {
                if meta.file_type().is_dir() {
                    walker.skip_current_dir();
                }
                continue;
            }
            if meta.file_type().is_dir() {
                if let Some(name) = path.file_name().and_then(|n| n.to_str())
                    && is_skipped_walk_dir(name)
                {
                    walker.skip_current_dir();
                }
                continue;
            }
            if !meta.file_type().is_file() {
                continue;
            }
            if let Some(ext) = path.extension().and_then(|e| e.to_str()) {
                let dotted = format!(".{}", ext.to_ascii_lowercase());
                if is_mtext_ext(&dotted) || is_ui_text_ext(&dotted) || is_cpp_ext(&dotted) {
                    candidate_files.push(path.to_path_buf());
                }
            }
        }
    }
    candidate_files.sort();

    for file in candidate_files {
        let Some(rel_before_path) = lexically_relative(&file, &root) else {
            continue;
        };
        let rel_before = to_generic_string(&rel_before_path);
        let rel_after = map_forward_after_moves(&rel_before, &plan.folder_moves);
        let dotted_ext = file
            .extension()
            .and_then(|e| e.to_str())
            .map(|e| format!(".{}", e.to_ascii_lowercase()))
            .unwrap_or_default();
        let is_mproj = file == plan.mproj_file || paths_equivalent(&file, &plan.mproj_file);

        let Ok(text) = fs::read_to_string(&file) else {
            continue;
        };

        let (rw, is_cpp) = if is_mtext_ext(&dotted_ext) {
            let r = compute_mtext_rewrite(&file, &text, is_mproj, options.target_version, &steps);
            if !r.ok {
                plan.warnings.push(format!(
                    "Skipped unparseable file {rel_before}: {}",
                    r.error
                ));
                continue;
            }
            (r, false)
        } else if is_ui_text_ext(&dotted_ext) {
            (compute_ui_text_rewrite(&text, &rel_before, &rel_after, &steps), false)
        } else if is_cpp_ext(&dotted_ext) {
            (compute_cpp_rewrite(&text, &rel_before, &steps), true)
        } else {
            continue;
        };

        if !rw.changed {
            continue;
        }
        if is_cpp && !options.rewrite_cpp_sources {
            let sample = rw
                .samples
                .first()
                .map(String::as_str)
                .unwrap_or("res://...");
            plan.warnings.push(format!(
                "{rel_after} has {} reference(s) to update manually (e.g. {sample})",
                rw.replacement_count
            ));
            continue;
        }

        plan.file_rewrites.push(PlannedFileRewrite {
            path_before: rel_before,
            path_after: rel_after.clone(),
            replacement_count: rw.replacement_count,
            is_cpp_source: is_cpp,
            sample_changes: rw.samples,
        });

        if let Some(pending) = pending_out.as_deref_mut() {
            let orig_perms = fs::symlink_metadata(&file).ok().map(|m| m.permissions());
            pending.push(PendingFileWrite {
                rel_after: PathBuf::from(rel_after),
                original_bytes: text,
                new_bytes: rw.new_content,
                orig_perms,
                replacement_count: rw.replacement_count,
            });
        }
    }

    plan
}

/// Inspects a project on disk without modifying anything and produces a migration plan.
pub fn plan_project_migration(
    mproj_file: &Path,
    options: &ProjectMigrationOptions,
) -> ProjectMigrationPlan {
    plan_project_migration_internal(mproj_file, options, None)
}

/// Executes the planned migration, updating folder names, file references, and `layout_version`.
/// Rolls back cleanly on error.
pub fn apply_project_migration(
    mproj_file: &Path,
    options: &ProjectMigrationOptions,
) -> ProjectMigrationResult {
    let mut result = ProjectMigrationResult::default();
    let mut pending_writes = Vec::new();
    let plan = plan_project_migration_internal(mproj_file, options, Some(&mut pending_writes));
    result.from_version = plan.from_version;
    result.to_version = plan.to_version;
    result.warnings = plan.warnings.clone();

    if plan.already_up_to_date() {
        result.ok = true;
        return result;
    }
    if !plan.can_apply() {
        result.error = if plan.conflicts.is_empty() {
            "Migration cannot be applied".to_string()
        } else {
            plan.conflicts.join("; ")
        };
        return result;
    }

    let root = plan.project_root.clone();

    // 1. Optional backup before mutating anything.
    if options.create_backup || options.backup_dir.is_some() {
        let backup_dest = match &options.backup_dir {
            Some(dir) if !dir.as_os_str().is_empty() => dir.clone(),
            _ => {
                let cache = match ensure_project_cache_dir(&root) {
                    Ok(c) => c,
                    Err(err) => {
                        result.error = format!("Could not create backup folder: {err}");
                        return result;
                    }
                };
                let backups_root = match ensure_project_cache_subdir(&cache, "backups") {
                    Ok(b) => b,
                    Err(err) => {
                        result.error = format!("Could not create backup folder: {err}");
                        return result;
                    }
                };
                let slug = current_timestamp_slug();
                let mut candidate = backups_root.join(format!(
                    "layout-v{}-to-v{}-{slug}",
                    plan.from_version, plan.to_version
                ));
                let mut attempt = 0u32;
                while fs::symlink_metadata(&candidate).is_ok() {
                    attempt += 1;
                    candidate = backups_root.join(format!(
                        "layout-v{}-to-v{}-{slug}-{attempt}",
                        plan.from_version, plan.to_version
                    ));
                }
                candidate
            }
        };

        let rewritten_rel_paths: HashSet<String> = plan
            .file_rewrites
            .iter()
            .map(|r| r.path_before.clone())
            .collect();
        match create_project_backup(&root, &backup_dest, &rewritten_rel_paths) {
            Ok(skipped_large) => {
                if skipped_large > 0 {
                    result.warnings.push(format!(
                        "Skipped {skipped_large} unchanged binary file(s) larger than 1 MB in backup (migration does not modify their contents)."
                    ));
                }
                result.backup_path = Some(backup_dest);
            }
            Err(err) => {
                result.error = format!("Backup failed: {err}");
                return result;
            }
        }
    }

    // Rollback tracking
    let mut created_dirs: Vec<PathBuf> = Vec::new();
    let mut executed_moves: Vec<PlannedFolderMove> = Vec::new();
    let mut written_indices: Vec<usize> = Vec::new();

    let rollback = |result: &mut ProjectMigrationResult,
                    created_dirs: &[PathBuf],
                    executed_moves: &[PlannedFolderMove],
                    written_indices: &[usize],
                    pending_writes: &[PendingFileWrite]| {
        let mut all_ok = true;
        let mut rollback_errors = Vec::new();
        for &idx in written_indices.iter().rev() {
            let w = &pending_writes[idx];
            let target = root.join(&w.rel_after);
            let cur_matches = fs::read_to_string(&target)
                .map(|c| c == w.original_bytes)
                .unwrap_or(false);
            let perms_match = match &w.orig_perms {
                None => true,
                Some(orig) => fs::symlink_metadata(&target)
                    .map(|m| m.permissions() == *orig)
                    .unwrap_or(false),
            };
            if cur_matches && perms_match {
                continue;
            }
            if let Err(err) = write_file_atomic_preserving_mode(
                &target,
                &w.original_bytes,
                w.orig_perms.as_ref(),
            ) {
                all_ok = false;
                rollback_errors.push(format!(
                    "restore {}: {err}",
                    to_generic_string(&w.rel_after)
                ));
            }
        }
        for mv in executed_moves.iter().rev() {
            if let Err(err) = rename_safe(
                &root.join(&mv.to_rel),
                &root.join(&mv.from_rel),
                mv.case_only,
            ) {
                all_ok = false;
                rollback_errors.push(format!(
                    "revert move {} -> {}: {err}",
                    mv.to_rel, mv.from_rel
                ));
            }
        }
        for dir in created_dirs.iter().rev() {
            if dir.is_dir()
                && fs::read_dir(dir)
                    .map(|mut it| it.next().is_none())
                    .unwrap_or(false)
                && let Err(err) = fs::remove_dir(dir)
            {
                all_ok = false;
                rollback_errors.push(format!("remove created dir {}: {err}", dir.display()));
            }
        }
        result.rolled_back = all_ok;
        if !all_ok {
            result.error = format!(
                "{} (rollback incomplete: {})",
                result.error,
                rollback_errors.join("; ")
            );
        }
    };

    // 2. Execute folder moves in order.
    for mv in &plan.folder_moves {
        let src = root.join(&mv.from_rel);
        let dst = root.join(&mv.to_rel);
        if let Some(dst_parent) = dst.parent()
            && dst_parent != root
        {
            let mut to_create = Vec::new();
            let mut cur = dst_parent.to_path_buf();
            while cur != root && !cur.as_os_str().is_empty() && fs::symlink_metadata(&cur).is_err()
            {
                to_create.push(cur.clone());
                match cur.parent() {
                    Some(p) if p != cur => cur = p.to_path_buf(),
                    _ => break,
                }
            }
            for dir in to_create.into_iter().rev() {
                if let Err(err) = fs::create_dir(&dir) {
                    result.error = format!("Could not create directory {}: {err}", dir.display());
                    rollback(
                        &mut result,
                        &created_dirs,
                        &executed_moves,
                        &written_indices,
                        &pending_writes,
                    );
                    return result;
                }
                created_dirs.push(dir);
            }
        }

        if let Err(err) = rename_safe(&src, &dst, mv.case_only) {
            result.error = err;
            rollback(
                &mut result,
                &created_dirs,
                &executed_moves,
                &written_indices,
                &pending_writes,
            );
            return result;
        }
        executed_moves.push(mv.clone());
    }

    // 3. Write all rewritten files in their post-move locations, preserving permissions.
    for (idx, write) in pending_writes.iter().enumerate() {
        let target = root.join(&write.rel_after);
        written_indices.push(idx);
        if let Err(err) = write_file_atomic_preserving_mode(
            &target,
            &write.new_bytes,
            write.orig_perms.as_ref(),
        ) {
            result.error = err;
            rollback(
                &mut result,
                &created_dirs,
                &executed_moves,
                &written_indices,
                &pending_writes,
            );
            return result;
        }
        result.references_updated += write.replacement_count;
    }

    // 4. Clear stale generated build/cmake/systems caches under .mercury/.
    let cache_dir = root.join(PROJECT_CACHE_DIR);
    remove_if_real_dir(&cache_dir.join("cmake"));
    remove_if_real_dir(&cache_dir.join("build"));
    remove_if_real_dir(&cache_dir.join("systems"));

    result.ok = true;
    result.folders_moved = executed_moves.len() as i32;
    result.files_rewritten = written_indices.len() as i32;
    result
}
