// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Data models, settings, logging types, and UI/RPC snapshot DTOs for
//! `mercury-vcs`.

use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, RwLock};

use serde::{Deserialize, Serialize};
use thiserror::Error;

use crate::security::weakly_canonical;

/// Errors returned by synchronous VCS operations.
#[derive(Debug, Error)]
pub enum VcsError {
    #[error("No project is open.")]
    NoProject,
    #[error("The open project is not a {0} repository.")]
    NotARepository(String),
    #[error("Unsupported operation: {0}")]
    Unsupported(String),
    #[error("Invalid argument: {0}")]
    InvalidArgument(String),
    #[error("VCS command failed: {0}")]
    CommandFailed(String),
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
}

/// Feature flags inspected by the VCS panel to expose only the workflows
/// supported by the active VCS backend.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsCapabilities {
    pub fetch: bool,
    pub pull: bool,
    /// Lore-style single Sync action.
    pub sync: bool,
    /// Manage multiple remotes (Git).
    pub multi_remote: bool,
    /// Single `remote_url` in Options (Lore).
    pub single_remote_url: bool,
    /// Amend checkbox in Changes tab (Git).
    pub inline_amend: bool,
    /// Amend unpushed message in History (Lore).
    pub history_amend_msg: bool,
    /// Conflict list + Ours/Theirs + Continue/Abort.
    pub conflicts: bool,
    /// Branches + Tags tab (Git).
    pub branches_tab: bool,
    /// Stashes tab (Git).
    pub stashes: bool,
    /// Git LFS tracking & presets in Locks tab.
    pub lfs: bool,
    /// File locking (Lore & Git LFS).
    pub locks: bool,
    /// Force unlock stale remote lock (Git LFS).
    pub force_unlock: bool,
    /// Add file/pattern to `.gitignore`.
    pub gitignore: bool,
    /// Branch/Tag/Cherry-Pick/Revert/Reset/Checkout.
    pub history_ops: bool,
    /// Sync working copy to revision (Lore).
    pub sync_to_revision: bool,
    /// All-branches filter in History (Git).
    pub history_all_branches: bool,
}

/// Working-tree section for a changed file.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum VcsSection {
    Conflicted = 0,
    Staged = 1,
    #[default]
    Unstaged = 2,
    Untracked = 3,
}

impl VcsSection {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Conflicted => "conflicted",
            Self::Staged => "staged",
            Self::Unstaged => "unstaged",
            Self::Untracked => "untracked",
        }
    }

    pub fn as_i32(self) -> i32 {
        self as i32
    }

    pub fn from_i32(value: i32) -> Self {
        match value {
            0 => Self::Conflicted,
            1 => Self::Staged,
            3 => Self::Untracked,
            _ => Self::Unstaged,
        }
    }
}

/// In-progress multi-step repository operation (merge, rebase, etc.).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum VcsOperationState {
    #[default]
    None,
    Merging,
    Rebasing,
    CherryPicking,
    Reverting,
}

impl VcsOperationState {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::Merging => "merging",
            Self::Rebasing => "rebasing",
            Self::CherryPicking => "cherry_picking",
            Self::Reverting => "reverting",
        }
    }
}

/// Reset mode for `reset_to_commit`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum VcsResetMode {
    Soft,
    #[default]
    Mixed,
    Hard,
}

/// A single working-tree or staged change entry.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsChange {
    /// Status code: `M`, `A`, `D`, `R`, `C`, `V` (move), `T`, `U`, `?`.
    pub code: char,
    /// Two-character unmerged conflict pair (e.g. `"UU"`, `"AA"`).
    pub status_pair: String,
    pub path: String,
    /// Original path for moves/renames/copies.
    pub from: String,
    pub section: VcsSection,
}

impl Default for VcsChange {
    fn default() -> Self {
        Self {
            code: 'M',
            status_pair: String::new(),
            path: String::new(),
            from: String::new(),
            section: VcsSection::Unstaged,
        }
    }
}

/// A commit (Git) or revision (Lore) in history.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsRevision {
    /// Full commit hash (Git) or signature (Lore).
    pub id: String,
    /// Short hash (Git) or `"rN"` (Lore).
    pub short_id: String,
    /// Author name (Git) or signature (Lore).
    pub author: String,
    pub date: String,
    /// Branch/tag decorations (Git).
    pub refs: String,
    pub message: String,
    /// Monotonic revision number (Lore).
    pub number: i32,
}

/// A local or remote branch entry.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsBranch {
    pub name: String,
    pub upstream: String,
    pub track_summary: String,
    pub short_id: String,
    pub is_remote: bool,
    pub is_current: bool,
}

/// A Git tag entry.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsTag {
    pub name: String,
    pub short_id: String,
    pub date: String,
    pub message: String,
}

/// A configured Git remote.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsRemote {
    pub name: String,
    pub fetch_url: String,
    pub push_url: String,
}

/// A Git stash entry.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsStash {
    /// e.g. `"stash@{0}"`.
    #[serde(rename = "ref")]
    pub ref_name: String,
    pub date: String,
    pub message: String,
}

/// A Mercury agent safety checkpoint (`refs/mercury/checkpoints/<n>`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsCheckpoint {
    /// Monotonic id, e.g. `"1"`.
    pub name: String,
    /// Full ref name, e.g. `"refs/mercury/checkpoints/1"`.
    #[serde(rename = "ref")]
    pub ref_name: String,
    pub commit: String,
    pub date: String,
    pub message: String,
}

/// Result of creating a Mercury checkpoint.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsCheckpointResult {
    pub ok: bool,
    pub checkpoint: Option<VcsCheckpoint>,
    pub error: String,
}

/// A Git LFS / lockable rule parsed from `.gitattributes`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsLfsRule {
    pub pattern: String,
    pub lfs: bool,
    pub lockable: bool,
}

/// A file lock held in Git LFS or Lore.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsLock {
    pub id: String,
    pub owner: String,
    /// Lore branch id (empty for Git LFS).
    pub branch: String,
    /// Git LFS timestamp (empty for Lore).
    pub locked_at: String,
    pub ours: bool,
}

fn default_branch_name() -> String {
    "main".to_string()
}

fn default_remote_name() -> String {
    "origin".to_string()
}

fn default_true() -> bool {
    true
}

/// Options for initializing a new Git repository.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct GitInitOptions {
    #[serde(default = "default_branch_name")]
    pub default_branch: String,
    #[serde(default = "default_remote_name")]
    pub remote_name: String,
    #[serde(default)]
    pub remote_url: String,
    #[serde(default = "default_true")]
    pub create_gitignore: bool,
    #[serde(default = "default_true")]
    pub setup_lfs: bool,
    #[serde(default = "default_true")]
    pub lfs_lockable: bool,
    #[serde(default)]
    pub lockable_scenes: bool,
    #[serde(default)]
    pub initial_commit: bool,
}

impl Default for GitInitOptions {
    fn default() -> Self {
        Self {
            default_branch: default_branch_name(),
            remote_name: default_remote_name(),
            remote_url: String::new(),
            create_gitignore: true,
            setup_lfs: true,
            lfs_lockable: true,
            lockable_scenes: false,
            initial_commit: false,
        }
    }
}

/// Options for initializing a new Lore repository.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct LoreInitOptions {
    pub server_url: String,
    pub repo_name: String,
}

// ------------------------------------------------------------ Logging & Config

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum VcsLogLevel {
    Info,
    Warning,
    Error,
    ProcessOutput,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum VcsLogSource {
    General,
    Git,
    Lore,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct VcsLogEntry {
    pub level: VcsLogLevel,
    pub source: VcsLogSource,
    pub message: String,
}

/// Shared log sink collected by [`crate::VcsManager`].
#[derive(Clone, Default)]
pub struct VcsLogSink {
    entries: Arc<Mutex<Vec<VcsLogEntry>>>,
}

impl VcsLogSink {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn push(&self, level: VcsLogLevel, source: VcsLogSource, message: impl Into<String>) {
        if let Ok(mut guard) = self.entries.lock() {
            guard.push(VcsLogEntry {
                level,
                source,
                message: message.into(),
            });
        }
    }

    pub fn info(&self, source: VcsLogSource, message: impl Into<String>) {
        self.push(VcsLogLevel::Info, source, message);
    }

    pub fn warning(&self, source: VcsLogSource, message: impl Into<String>) {
        self.push(VcsLogLevel::Warning, source, message);
    }

    pub fn error(&self, source: VcsLogSource, message: impl Into<String>) {
        self.push(VcsLogLevel::Error, source, message);
    }

    pub fn process_output(&self, source: VcsLogSource, line: impl Into<String>) {
        self.push(VcsLogLevel::ProcessOutput, source, line);
    }

    pub fn drain(&self) -> Vec<VcsLogEntry> {
        if let Ok(mut guard) = self.entries.lock() {
            std::mem::take(&mut *guard)
        } else {
            Vec::new()
        }
    }
}

/// VCS-related editor preferences shared across [`crate::VcsManager`] and its
/// backends.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsSettings {
    pub git_executable: String,
    pub git_pull_rebase: bool,
    pub lore_executable: String,
    pub lore_server: String,
    /// `"auto"`, `"git"`, or `"lore"`.
    pub vcs_backend: String,
    pub trusted_projects: Vec<String>,
}

impl Default for VcsSettings {
    fn default() -> Self {
        Self {
            git_executable: String::new(),
            git_pull_rebase: false,
            lore_executable: String::new(),
            lore_server: String::new(),
            vcs_backend: "auto".to_string(),
            trusted_projects: Vec::new(),
        }
    }
}

impl VcsSettings {
    /// Returns a normalized canonical string representation of a project root
    /// matching C++ `EditorSettings::CanonicalProjectPath`.
    pub fn canonical_project_path(root: &Path) -> String {
        if root.as_os_str().is_empty() {
            return String::new();
        }
        let canon = weakly_canonical(root).unwrap_or_else(|| root.to_path_buf());
        canon.to_string_lossy().into_owned()
    }

    pub fn is_project_trusted(&self, root: &Path) -> bool {
        let canon = Self::canonical_project_path(root);
        if canon.is_empty() {
            return false;
        }
        self.trusted_projects.iter().any(|p| p == &canon)
    }

    pub fn set_project_trusted(&mut self, root: &Path, trusted: bool) {
        let canon = Self::canonical_project_path(root);
        if canon.is_empty() {
            return;
        }
        if trusted {
            if !self.trusted_projects.iter().any(|p| p == &canon) {
                self.trusted_projects.push(canon);
            }
        } else {
            self.trusted_projects.retain(|p| p != &canon);
        }
    }
}

type SettingsSaveHook = Arc<dyn Fn(&VcsSettings) + Send + Sync>;

/// Thread-safe handle to shared [`VcsSettings`] with an optional persistence
/// callback invoked when settings change (e.g. backend preference or Lore server).
#[derive(Clone)]
pub struct SharedVcsSettings {
    inner: Arc<RwLock<VcsSettings>>,
    on_save: Option<SettingsSaveHook>,
}

impl Default for SharedVcsSettings {
    fn default() -> Self {
        Self::new(VcsSettings::default())
    }
}

impl SharedVcsSettings {
    pub fn new(settings: VcsSettings) -> Self {
        Self {
            inner: Arc::new(RwLock::new(settings)),
            on_save: None,
        }
    }

    pub fn with_save_hook(
        settings: VcsSettings,
        on_save: impl Fn(&VcsSettings) + Send + Sync + 'static,
    ) -> Self {
        Self {
            inner: Arc::new(RwLock::new(settings)),
            on_save: Some(Arc::new(on_save)),
        }
    }

    pub fn read(&self) -> VcsSettings {
        self.inner
            .read()
            .map(|g| g.clone())
            .unwrap_or_default()
    }

    pub fn update<R>(&self, f: impl FnOnce(&mut VcsSettings) -> R) -> R {
        let mut guard = self
            .inner
            .write()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        f(&mut guard)
    }

    pub fn save(&self) {
        if let Some(hook) = &self.on_save {
            let snapshot = self.read();
            hook(&snapshot);
        }
    }

    pub fn is_project_trusted(&self, root: &Path) -> bool {
        self.inner
            .read()
            .map(|g| g.is_project_trusted(root))
            .unwrap_or(false)
    }

    pub fn set_project_trusted(&self, root: &Path, trusted: bool) {
        self.update(|s| s.set_project_trusted(root, trusted));
    }
}

// ------------------------------------------------ UI & RPC Snapshot JSON DTOs

/// Matches `VcsChange` in `mercury-editor/src/ffi.rs` and `me_vcs_get_state_json`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsChangeSnapshot {
    pub code: String,
    pub path: String,
    pub section: String,
    pub section_id: i32,
}

/// Matches `VcsBranch` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsBranchSnapshot {
    pub name: String,
    pub is_current: bool,
    pub is_remote: bool,
    pub short_id: String,
}

/// Matches `VcsRevision` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsRevisionSnapshot {
    pub id: String,
    pub short_id: String,
    pub author: String,
    pub date: String,
    pub message: String,
}

/// Matches `VcsBackendItem` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsBackendItem {
    pub id: String,
    pub name: String,
    pub active: bool,
}

/// Matches `VcsTagItem` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsTagItem {
    pub name: String,
    pub short_id: String,
    pub date: String,
    pub message: String,
}

/// Matches `VcsStashItem` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsStashItem {
    #[serde(rename = "ref")]
    pub ref_name: String,
    pub date: String,
    pub message: String,
}

/// Matches `VcsLfsRuleItem` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsLfsRuleItem {
    pub pattern: String,
    pub lfs: bool,
    pub lockable: bool,
}

/// Matches `VcsLockItem` in `mercury-editor/src/ffi.rs`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsLockItem {
    pub path: String,
    pub owner: String,
    pub ours: bool,
    pub locked_at: String,
}

/// Exact JSON/snapshot shape consumed by `mercury-editor`'s `VcsPanel` and
/// `EditorStore` (1:1 parity with `me_vcs_get_state_json`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct VcsStateSnapshot {
    pub has_project: bool,
    pub trusted: bool,
    pub is_repo: bool,
    pub backend_id: String,
    pub backend: String,
    pub backends: Vec<VcsBackendItem>,
    pub busy: bool,
    pub operation: String,
    pub op_state: String,
    pub error: String,
    pub branch: String,
    pub sync_summary: String,
    pub ahead: i32,
    pub behind: i32,
    pub can_push: bool,
    pub cap_fetch: bool,
    pub cap_pull: bool,
    pub cap_sync: bool,
    pub cap_amend: bool,
    pub cap_branches: bool,
    pub cap_stashes: bool,
    pub cap_lfs: bool,
    pub cap_locks: bool,
    pub cap_conflicts: bool,
    pub cap_history_ops: bool,
    pub all_branches: bool,
    pub lfs_available: bool,
    pub changes: Vec<VcsChangeSnapshot>,
    pub branches: Vec<VcsBranchSnapshot>,
    pub tags: Vec<VcsTagItem>,
    pub stashes: Vec<VcsStashItem>,
    pub lfs_rules: Vec<VcsLfsRuleItem>,
    pub locks: Vec<VcsLockItem>,
    pub history: Vec<VcsRevisionSnapshot>,
    pub selected_path: String,
    pub diff_lines: Vec<String>,
    pub selected_rev_id: String,
    pub revision_lines: Vec<String>,
}

/// Matches `CheckpointListState` in `mercury-editor/src/ffi.rs` and
/// `me_list_checkpoints_json` / `manage_checkpoints` (`list`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct CheckpointListSnapshot {
    pub ok: bool,
    pub supported: bool,
    pub backend: String,
    pub checkpoints: Vec<VcsCheckpoint>,
    pub error: String,
}

/// Matches `CheckpointOpResult` in `mercury-editor/src/ffi.rs` and
/// `me_create_checkpoint_json` / `me_restore_checkpoint_json` /
/// `manage_checkpoints` (`create` / `restore`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct CheckpointOpSnapshot {
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub checkpoint: Option<VcsCheckpoint>,
    #[serde(rename = "ref")]
    pub ref_name: String,
    pub reloaded_map: bool,
    pub error: String,
}

/// Helper for computing a project-relative forward-slash path inside `root`.
pub fn relative_project_path(root: &Path, path: &Path) -> String {
    if root.as_os_str().is_empty() {
        return String::new();
    }
    let base = weakly_canonical(root).unwrap_or_else(|| root.to_path_buf());
    let target = weakly_canonical(path).unwrap_or_else(|| path.to_path_buf());
    let Ok(rel) = target.strip_prefix(&base) else {
        return String::new();
    };
    if rel.as_os_str().is_empty() {
        return String::new();
    }
    let mut parts = Vec::new();
    for comp in rel.components() {
        match comp {
            std::path::Component::Normal(s) => parts.push(s.to_string_lossy().into_owned()),
            std::path::Component::ParentDir => return String::new(),
            _ => {}
        }
    }
    if parts.is_empty() {
        String::new()
    } else {
        parts.join("/")
    }
}

/// Helper to normalize a `PathBuf` into forward-slash generic string.
pub fn to_generic_string(path: &Path) -> String {
    let mut out = String::new();
    for (idx, comp) in path.components().enumerate() {
        if idx > 0 {
            out.push('/');
        }
        out.push_str(&comp.as_os_str().to_string_lossy());
    }
    out
}

/// Normalize a path for equality checks in tests and parent repo detection.
pub fn normalize_existing_or_weak(path: &Path) -> PathBuf {
    weakly_canonical(path).unwrap_or_else(|| path.to_path_buf())
}
