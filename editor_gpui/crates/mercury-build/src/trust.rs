// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Workspace trust persistence (`editor.cfg`), cross-instance trust sync, and first-grant build cache purge.
//!
//! Mirrors C++ `editor/project_trust.{h,cc}` and the settings/trust persistence of
//! `editor/editor_settings.{h,cc}`.

use std::cell::RefCell;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::time::SystemTime;

use mercury_mtext::{Document, Value};
use serde::{Deserialize, Serialize};

use crate::fs_util::{ensure_project_cache_dir, lexically_normal, weakly_canonical};
use crate::templates::ScriptKind;
use crate::updater::UpdaterSettings;
use crate::version::compiled_version_string;

pub const MIN_CONSOLE_TEXT_SCALE: i32 = 50;
pub const MAX_CONSOLE_TEXT_SCALE: i32 = 300;
const MAX_RECENT_PROJECTS: usize = 10;

/// UI snapshot payload matching `me_get_project_trust_json` / `ProjectTrustData`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ProjectTrustSnapshot {
    pub has_project: bool,
    pub project_name: String,
    pub project_root: String,
    pub has_decision: bool,
    pub trusted: bool,
}

/// Returns the per-user Mercury editor config directory (`$XDG_CONFIG_HOME/mercury`,
/// `~/.config/mercury`, or `%APPDATA%\Mercury` on Windows).
pub fn config_dir() -> PathBuf {
    #[cfg(windows)]
    {
        if let Ok(appdata) = std::env::var("APPDATA")
            && !appdata.is_empty()
        {
            return PathBuf::from(appdata).join("Mercury");
        }
    }
    #[cfg(not(windows))]
    {
        if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME")
            && !xdg.is_empty()
        {
            return PathBuf::from(xdg).join("mercury");
        }
        if let Ok(home) = std::env::var("HOME")
            && !home.is_empty()
        {
            return PathBuf::from(home).join(".config").join("mercury");
        }
    }
    std::env::current_dir()
        .unwrap_or_default()
        .join(".mercury-editor")
}

/// Returns the canonical path key stored in `editor.cfg` for a project root.
pub fn canonical_project_path(root: &Path) -> String {
    if let Ok(canon) = weakly_canonical(root) {
        return lexically_normal(&canon).to_string_lossy().into_owned();
    }
    let abs = if root.is_absolute() {
        root.to_path_buf()
    } else {
        std::env::current_dir()
            .map(|cwd| cwd.join(root))
            .unwrap_or_else(|_| root.to_path_buf())
    };
    lexically_normal(&abs).to_string_lossy().into_owned()
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct CfgStamp {
    mtime: SystemTime,
    size: u64,
}

fn read_cfg_stamp(path: &Path) -> Option<CfgStamp> {
    let meta = fs::metadata(path).ok()?;
    if !meta.is_file() {
        return None;
    }
    let mtime = meta.modified().ok()?;
    Some(CfgStamp {
        mtime,
        size: meta.len(),
    })
}

fn read_trust_from_file(path: &Path) -> Option<(Vec<String>, Vec<String>)> {
    let doc = mercury_mtext::load_file(path).ok()?;
    let mut trusted = Vec::new();
    let mut distrusted = Vec::new();
    if let Some(trust) = doc.find("trust") {
        if let Some(arr) = trust.properties.get("trusted").and_then(Value::as_array) {
            for item in arr {
                if let Some(s) = item.as_str() {
                    trusted.push(s.to_string());
                }
            }
        }
        if let Some(arr) = trust.properties.get("distrusted").and_then(Value::as_array) {
            for item in arr {
                if let Some(s) = item.as_str() {
                    distrusted.push(s.to_string());
                }
            }
        }
    }
    Some((trusted, distrusted))
}

fn apply_trust_overrides(
    trusted: &mut Vec<String>,
    distrusted: &mut Vec<String>,
    overrides: &[(String, bool)],
) {
    for (path, decision) in overrides {
        trusted.retain(|p| p != path);
        distrusted.retain(|p| p != path);
        if *decision {
            trusted.push(path.clone());
        } else {
            distrusted.push(path.clone());
        }
    }
}

#[derive(Debug, Clone, Default)]
struct TrustCache {
    trusted: Vec<String>,
    distrusted: Vec<String>,
    loaded_from_disk: bool,
    disk_stamp: Option<CfgStamp>,
    dirty_decisions: Vec<(String, bool)>,
}

/// Persistent editor settings and workspace trust state backed by `<ConfigDir>/editor.cfg`.
#[derive(Debug, Clone)]
pub struct ProjectTrust {
    pub external_editor: String,
    pub open_script_after_create: bool,
    pub new_script_kind: ScriptKind,
    pub console_text_scale: i32,
    pub theme: String,
    pub show_metal_hud: bool,
    pub pack_size_mb: i32,
    pub pack_compression: String,
    pub pack_all_files: bool,
    pub recent_projects: Vec<String>,
    pub updater: UpdaterSettings,
    pub telemetry_crash_reports: bool,
    pub dismissed_layout_migrations: Vec<String>,
    config_dir_override: Option<PathBuf>,
    trust_cache: RefCell<TrustCache>,
}

impl Default for ProjectTrust {
    fn default() -> Self {
        Self {
            external_editor: String::new(),
            open_script_after_create: true,
            new_script_kind: ScriptKind::CppBehaviour,
            console_text_scale: 100,
            theme: "dark".to_string(),
            show_metal_hud: false,
            pack_size_mb: 256,
            pack_compression: "balanced".to_string(),
            pack_all_files: false,
            recent_projects: Vec::new(),
            updater: UpdaterSettings::default(),
            telemetry_crash_reports: false,
            dismissed_layout_migrations: Vec::new(),
            config_dir_override: None,
            trust_cache: RefCell::new(TrustCache::default()),
        }
    }
}

impl ProjectTrust {
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates a `ProjectTrust` pinned to a specific config directory (ideal for isolated tests).
    pub fn with_config_dir(dir: impl Into<PathBuf>) -> Self {
        Self {
            config_dir_override: Some(dir.into()),
            ..Self::default()
        }
    }

    pub fn effective_config_dir(&self) -> PathBuf {
        self.config_dir_override
            .clone()
            .unwrap_or_else(config_dir)
    }

    pub fn cfg_path(&self) -> PathBuf {
        self.effective_config_dir().join("editor.cfg")
    }

    /// Loads `editor.cfg` from disk. Missing files are treated as first run; unparseable files
    /// return `Some(warning)` while keeping defaults intact.
    pub fn load(&mut self) -> Option<String> {
        let path = self.cfg_path();
        {
            let mut cache = self.trust_cache.borrow_mut();
            cache.loaded_from_disk = true;
            cache.dirty_decisions.clear();
        }
        if !path.exists() {
            self.trust_cache.borrow_mut().disk_stamp = None;
            return None;
        }
        self.trust_cache.borrow_mut().disk_stamp = read_cfg_stamp(&path);

        let doc = match mercury_mtext::load_file(&path) {
            Ok(doc) => doc,
            Err(err) => {
                return Some(format!(
                    "{}: the editor settings could not be read ({err}); using the defaults (the next save rewrites the file)",
                    path.display()
                ));
            }
        };

        if let Some(editor) = doc.find("editor") {
            self.external_editor = editor.properties.get_string("external_editor", "").to_string();
            self.open_script_after_create =
                editor.properties.get_bool("open_script_after_create", true);
            self.new_script_kind = ScriptKind::from_name_lossy(
                editor
                    .properties
                    .get_str("new_script_kind", "cpp_behaviour"),
            );
            self.console_text_scale = editor
                .properties
                .get_int("console_text_scale", 100)
                .clamp(i64::from(MIN_CONSOLE_TEXT_SCALE), i64::from(MAX_CONSOLE_TEXT_SCALE))
                as i32;
            let theme = editor.properties.get_string("theme", "dark");
            self.theme = if theme.is_empty() {
                "dark".to_string()
            } else {
                theme.to_string()
            };
            self.show_metal_hud = editor.properties.get_bool("show_metal_hud", false);
            self.pack_size_mb = editor.properties.get_int("pack_size_mb", 256).max(0) as i32;
            let comp = editor.properties.get_str("pack_compression", "balanced");
            self.pack_compression = match comp {
                "none" | "fast" | "balanced" | "max" => comp.to_string(),
                _ => "balanced".to_string(),
            };
            self.pack_all_files = editor.properties.get_bool("pack_all_files", false);
            self.telemetry_crash_reports = editor
                .properties
                .get_bool("telemetry_crash_reports", false);
        }

        if let Some(updates) = doc.find("updates") {
            self.updater.auto_check_updates = updates.properties.get_bool("auto_check", true);
            let ch = updates.properties.get_str("channel", "stable");
            self.updater.update_channel = match ch {
                "rc" | "nightly" => ch.to_string(),
                _ => "stable".to_string(),
            };
            self.updater.update_check_interval_hours = updates
                .properties
                .get_int("interval_hours", 4)
                .clamp(1, 168) as i32;
        }

        if let Some(trust) = doc.find("trust") {
            let mut cache = self.trust_cache.borrow_mut();
            cache.trusted.clear();
            cache.distrusted.clear();
            if let Some(arr) = trust.properties.get("trusted").and_then(Value::as_array) {
                for item in arr {
                    if let Some(s) = item.as_str() {
                        cache.trusted.push(s.to_string());
                    }
                }
            }
            if let Some(arr) = trust.properties.get("distrusted").and_then(Value::as_array) {
                for item in arr {
                    if let Some(s) = item.as_str() {
                        cache.distrusted.push(s.to_string());
                    }
                }
            }
        }

        if let Some(mig) = doc.find("migration")
            && let Some(arr) = mig.properties.get("dismissed").and_then(Value::as_array)
        {
            self.dismissed_layout_migrations.clear();
            for item in arr {
                if let Some(s) = item.as_str() {
                    self.dismissed_layout_migrations.push(s.to_string());
                }
            }
        }

        if let Some(recent) = doc.find("recent")
            && let Some(arr) = recent.properties.get("projects").and_then(Value::as_array)
        {
            self.recent_projects.clear();
            for item in arr {
                if let Some(s) = item.as_str() {
                    self.recent_projects.push(s.to_string());
                }
            }
        }

        None
    }

    /// Reloads `[trust]` from `editor.cfg` when another editor instance changed it on disk.
    pub fn reload_trust_if_changed(&self) -> bool {
        let loaded = self.trust_cache.borrow().loaded_from_disk;
        if !loaded {
            return false;
        }
        let path = self.cfg_path();
        let Some(stamp) = read_cfg_stamp(&path) else {
            return false;
        };
        if self.trust_cache.borrow().disk_stamp == Some(stamp) {
            return false;
        }
        let Some((mut disk_trusted, mut disk_distrusted)) = read_trust_from_file(&path) else {
            return false;
        };
        let mut cache = self.trust_cache.borrow_mut();
        apply_trust_overrides(
            &mut disk_trusted,
            &mut disk_distrusted,
            &cache.dirty_decisions,
        );
        let changed = disk_trusted != cache.trusted || disk_distrusted != cache.distrusted;
        cache.trusted = disk_trusted;
        cache.distrusted = disk_distrusted;
        cache.disk_stamp = Some(stamp);
        changed
    }

    /// Persists settings and trust lists to `<ConfigDir>/editor.cfg` in mtext format 2,
    /// merging any concurrent trust updates from other editor instances.
    pub fn save(&self) -> Result<(), String> {
        let cfg_path = self.cfg_path();
        let (mut save_trusted, mut save_distrusted) = {
            let cache = self.trust_cache.borrow();
            (cache.trusted.clone(), cache.distrusted.clone())
        };

        if self.trust_cache.borrow().loaded_from_disk
            && let Some(stamp) = read_cfg_stamp(&cfg_path)
            && self.trust_cache.borrow().disk_stamp != Some(stamp)
            && let Some((mut disk_trusted, mut disk_distrusted)) = read_trust_from_file(&cfg_path)
        {
            let dirty = self.trust_cache.borrow().dirty_decisions.clone();
            apply_trust_overrides(&mut disk_trusted, &mut disk_distrusted, &dirty);
            save_trusted = disk_trusted;
            save_distrusted = disk_distrusted;
        }

        let mut doc = Document::new();
        {
            let editor = &mut doc.add("editor").properties;
            editor.set(
                "external_editor",
                Value::String(self.external_editor.clone()),
            );
            editor.set(
                "open_script_after_create",
                Value::Bool(self.open_script_after_create),
            );
            editor.set(
                "new_script_kind",
                Value::String(self.new_script_kind.as_str().to_string()),
            );
            editor.set(
                "console_text_scale",
                Value::Int(i64::from(
                    self.console_text_scale
                        .clamp(MIN_CONSOLE_TEXT_SCALE, MAX_CONSOLE_TEXT_SCALE),
                )),
            );
            editor.set(
                "theme",
                Value::String(if self.theme.is_empty() {
                    "dark".to_string()
                } else {
                    self.theme.clone()
                }),
            );
            #[cfg(target_os = "macos")]
            editor.set("show_metal_hud", Value::Bool(self.show_metal_hud));
            editor.set("pack_size_mb", Value::Int(i64::from(self.pack_size_mb.max(0))));
            editor.set(
                "pack_compression",
                Value::String(self.pack_compression.clone()),
            );
            editor.set("pack_all_files", Value::Bool(self.pack_all_files));
            editor.set(
                "telemetry_crash_reports",
                Value::Bool(self.telemetry_crash_reports),
            );
        }
        {
            let projects: Vec<Value> = self
                .recent_projects
                .iter()
                .cloned()
                .map(Value::String)
                .collect();
            doc.add("recent")
                .properties
                .set("projects", Value::Array(projects));
        }
        {
            let trust = &mut doc.add("trust").properties;
            trust.set(
                "trusted",
                Value::Array(save_trusted.iter().cloned().map(Value::String).collect()),
            );
            trust.set(
                "distrusted",
                Value::Array(save_distrusted.iter().cloned().map(Value::String).collect()),
            );
        }
        if !self.dismissed_layout_migrations.is_empty() {
            doc.add("migration").properties.set(
                "dismissed",
                Value::Array(
                    self.dismissed_layout_migrations
                        .iter()
                        .cloned()
                        .map(Value::String)
                        .collect(),
                ),
            );
        }
        {
            let updates = &mut doc.add("updates").properties;
            updates.set("auto_check", Value::Bool(self.updater.auto_check_updates));
            updates.set(
                "channel",
                Value::String(self.updater.normalized_channel().to_string()),
            );
            updates.set(
                "interval_hours",
                Value::Int(i64::from(
                    self.updater.update_check_interval_hours.clamp(1, 168),
                )),
            );
        }

        let content = mercury_mtext::write_with_editor_version(&doc, compiled_version_string());
        crate::fs_util::write_file_atomic(&cfg_path, content.as_bytes())
            .map_err(|e| format!("could not save {}: {e}", cfg_path.display()))?;

        let mut cache = self.trust_cache.borrow_mut();
        cache.trusted = save_trusted;
        cache.distrusted = save_distrusted;
        cache.loaded_from_disk = true;
        cache.dirty_decisions.clear();
        cache.disk_stamp = read_cfg_stamp(&cfg_path);
        Ok(())
    }

    pub fn add_recent_project(&mut self, mproj: &Path) {
        let path = mproj.to_string_lossy().into_owned();
        self.recent_projects.retain(|p| p != &path);
        self.recent_projects.insert(0, path);
        if self.recent_projects.len() > MAX_RECENT_PROJECTS {
            self.recent_projects.truncate(MAX_RECENT_PROJECTS);
        }
    }

    /// Whether the user has already answered the trust prompt for `root`.
    pub fn has_project_trust_decision(&self, root: &Path) -> bool {
        self.reload_trust_if_changed();
        let key = canonical_project_path(root);
        let cache = self.trust_cache.borrow();
        cache.trusted.iter().any(|p| p == &key) || cache.distrusted.iter().any(|p| p == &key)
    }

    /// True only when `root` was explicitly trusted.
    pub fn is_project_trusted(&self, root: &Path) -> bool {
        self.reload_trust_if_changed();
        let key = canonical_project_path(root);
        self.trust_cache
            .borrow()
            .trusted
            .iter()
            .any(|p| p == &key)
    }

    /// Records (and replaces) the in-memory trust decision for `root`.
    pub fn set_project_trusted(&self, root: &Path, trusted: bool) {
        let key = canonical_project_path(root);
        let mut cache = self.trust_cache.borrow_mut();
        cache.trusted.retain(|p| p != &key);
        cache.distrusted.retain(|p| p != &key);
        if trusted {
            cache.trusted.push(key.clone());
        } else {
            cache.distrusted.push(key.clone());
        }
        cache.dirty_decisions.retain(|(p, _)| p != &key);
        cache.dirty_decisions.push((key, trusted));
    }

    pub fn trusted_projects(&self) -> Vec<String> {
        self.reload_trust_if_changed();
        self.trust_cache.borrow().trusted.clone()
    }

    pub fn distrusted_projects(&self) -> Vec<String> {
        self.reload_trust_if_changed();
        self.trust_cache.borrow().distrusted.clone()
    }

    pub fn is_layout_migration_dismissed(&self, root: &Path, target_version: i32) -> bool {
        let key = canonical_project_path(root);
        for entry in &self.dismissed_layout_migrations {
            if let Some((ver_str, path)) = entry.split_once('|')
                && path == key
                && let Ok(ver) = ver_str.parse::<i32>()
                && ver >= target_version
            {
                return true;
            }
        }
        false
    }

    pub fn dismiss_layout_migration(&mut self, root: &Path, target_version: i32) {
        self.clear_layout_migration_dismissal(root);
        self.dismissed_layout_migrations
            .push(format!("{target_version}|{}", canonical_project_path(root)));
    }

    pub fn clear_layout_migration_dismissal(&mut self, root: &Path) {
        let key = canonical_project_path(root);
        self.dismissed_layout_migrations.retain(|entry| {
            entry
                .split_once('|')
                .map(|(_, path)| path != key)
                .unwrap_or(true)
        });
    }

    pub fn snapshot(&self, project_name: &str, project_root: &Path) -> ProjectTrustSnapshot {
        ProjectTrustSnapshot {
            has_project: true,
            project_name: project_name.to_string(),
            project_root: project_root.to_string_lossy().into_owned(),
            has_decision: self.has_project_trust_decision(project_root),
            trusted: self.is_project_trusted(project_root),
        }
    }
}

/// Log severity emitted by [`set_project_trust`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrustLogLevel {
    Info,
    Error,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TrustLogMessage {
    pub level: TrustLogLevel,
    pub text: String,
}

/// Outcome of [`set_project_trust`].
#[derive(Debug, Clone, Default)]
pub struct SetTrustOutcome {
    pub ok: bool,
    pub cleared_build_output: bool,
    pub saved: bool,
    pub error: Option<String>,
    pub logs: Vec<TrustLogMessage>,
}

enum WipeResult {
    Nothing,
    Removed,
    Failed(String),
}

fn remove_entry_no_follow(path: &Path) -> WipeResult {
    let meta = match fs::symlink_metadata(path) {
        Ok(m) => m,
        Err(err) if err.kind() == io::ErrorKind::NotFound => return WipeResult::Nothing,
        Err(err) => {
            return WipeResult::Failed(format!("could not inspect {}: {err}", path.display()));
        }
    };
    let res = if meta.file_type().is_symlink() || meta.file_type().is_file() {
        fs::remove_file(path)
    } else if meta.file_type().is_dir() {
        fs::remove_dir_all(path)
    } else {
        fs::remove_file(path)
    };
    match res {
        Ok(()) => WipeResult::Removed,
        Err(err) => WipeResult::Failed(format!("could not remove {}: {err}", path.display())),
    }
}

fn save_decision(trust: &ProjectTrust, outcome: &mut SetTrustOutcome) {
    match trust.save() {
        Ok(()) => {
            outcome.saved = true;
        }
        Err(_) => {
            let msg = format!(
                "Could not save the trust decision to {}; the editor will ask again next time. Check the folder's permissions.",
                trust.cfg_path().display()
            );
            outcome.logs.push(TrustLogMessage {
                level: TrustLogLevel::Error,
                text: msg.clone(),
            });
            outcome.error = Some(msg);
            outcome.saved = false;
        }
    }
}

/// Records a trust decision and purges pre-existing `.mercury/build` and `.mercury/systems`
/// on first trust without following symlinks.
///
/// Mirrors C++ `Mercury::EditorUI::SetProjectTrust` 1:1.
pub fn set_project_trust(
    trust: &ProjectTrust,
    root: &Path,
    trusted: bool,
) -> SetTrustOutcome {
    let mut outcome = SetTrustOutcome::default();
    let was_trusted = trust.is_project_trusted(root);
    if !trusted || was_trusted {
        trust.set_project_trusted(root, trusted);
        save_decision(trust, &mut outcome);
        outcome.ok = true;
        return outcome;
    }

    // First grant: .mercury must be a real directory, and any pre-existing build output
    // shipped with the project is removed before it could be configured or executed.
    let cache = match ensure_project_cache_dir(root) {
        Ok(c) => c,
        Err(err) => {
            let msg = format!("Cannot trust this project: {err}");
            outcome.logs.push(TrustLogMessage {
                level: TrustLogLevel::Error,
                text: msg.clone(),
            });
            outcome.logs.push(TrustLogMessage {
                level: TrustLogLevel::Error,
                text: "The trust decision was not saved; fix or remove .mercury and try again."
                    .to_string(),
            });
            outcome.error = Some(msg);
            outcome.ok = false;
            return outcome;
        }
    };

    let mut removed = false;
    for name in ["build", "systems"] {
        match remove_entry_no_follow(&cache.join(name)) {
            WipeResult::Nothing => {}
            WipeResult::Removed => removed = true,
            WipeResult::Failed(err) => {
                let msg = format!("Cannot trust this project: {err}");
                outcome.logs.push(TrustLogMessage {
                    level: TrustLogLevel::Error,
                    text: msg.clone(),
                });
                outcome.logs.push(TrustLogMessage {
                    level: TrustLogLevel::Error,
                    text: "The trust decision was not saved; remove that folder and try again."
                        .to_string(),
                });
                outcome.error = Some(msg);
                outcome.ok = false;
                return outcome;
            }
        }
    }

    if removed {
        outcome.cleared_build_output = true;
        outcome.logs.push(TrustLogMessage {
            level: TrustLogLevel::Info,
            text: format!(
                "Cleared pre-existing build output in {} before the first trusted build.",
                cache.display()
            ),
        });
    }

    trust.set_project_trusted(root, true);
    save_decision(trust, &mut outcome);
    outcome.ok = true;
    outcome
}
