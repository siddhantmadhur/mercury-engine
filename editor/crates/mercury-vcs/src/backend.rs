// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Unified [`VcsBackend`] trait shared by Git and Lore implementations.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use crate::types::{
    relative_project_path, GitInitOptions, LoreInitOptions, VcsBranch, VcsCapabilities, VcsChange,
    VcsCheckpoint, VcsCheckpointResult, VcsLfsRule, VcsLock, VcsLogSource, VcsOperationState,
    VcsRemote, VcsResetMode, VcsRevision, VcsStash, VcsTag,
};

/// Abstract version-control backend (Git, Lore, ...).
pub trait VcsBackend: Send {
    // --- Identity & capabilities ---
    fn id(&self) -> &'static str;
    fn display_name(&self) -> &'static str;
    fn lock_provider_name(&self) -> &'static str;
    fn log_source(&self) -> VcsLogSource;
    fn capabilities(&self) -> VcsCapabilities;

    // --- Lifecycle ---
    fn set_project(&mut self, project_root: Option<PathBuf>, auto_refresh: bool);
    fn project_root(&self) -> Option<&Path>;
    fn has_project(&self) -> bool {
        self.project_root().is_some()
    }
    fn update(&mut self);
    fn is_repository(&self) -> bool;

    /// When the project itself is not a repository root, returns the enclosing
    /// parent repository root if one exists (e.g. a project inside a monorepo).
    fn parent_repository_root(&self) -> Option<PathBuf> {
        None
    }

    fn state_revision(&self) -> u64;
    fn locks_revision(&self) -> u64;
    fn commit_success_revision(&self) -> u64;
    fn amend_success_revision(&self) -> u64;
    fn stash_success_revision(&self) -> u64;
    fn was_initialized_in_session(&self) -> bool;

    fn is_busy(&self) -> bool;
    fn is_loaded(&self) -> bool;
    fn current_operation(&self) -> String;
    fn cancel_current(&mut self);
    fn cancel_pending(&mut self) {
        self.cancel_current();
    }
    fn last_error(&self) -> &str;
    fn clear_error(&mut self);
    fn refresh(&mut self, include_network: bool);

    // --- Common status & data queries ---
    fn current_branch(&self) -> &str;
    fn head_summary(&self) -> String;
    fn sync_summary(&self) -> String;
    fn ahead_count(&self) -> i32 {
        0
    }
    fn behind_count(&self) -> i32 {
        0
    }
    fn can_push(&self) -> bool;
    fn has_unpushed_commit(&self) -> bool {
        false
    }
    fn operation_state(&self) -> VcsOperationState {
        VcsOperationState::None
    }

    fn changes(&self) -> &[VcsChange];
    fn history(&self) -> &[VcsRevision];
    fn branch_list(&self) -> &[VcsBranch];
    fn locks(&self) -> &BTreeMap<String, VcsLock>;

    fn tags(&self) -> &[VcsTag] {
        &[]
    }
    fn remotes(&self) -> &[VcsRemote] {
        &[]
    }
    fn stashes(&self) -> &[VcsStash] {
        &[]
    }
    fn lfs_rules(&self) -> &[VcsLfsRule] {
        &[]
    }

    fn selected_path(&self) -> &str;
    fn diff_lines(&self) -> &[String];
    fn selected_revision_id(&self) -> &str;
    fn revision_lines(&self) -> &[String];
    fn stash_diff_lines(&self) -> &[String] {
        &[]
    }

    // --- Project Browser lock helpers (`path` is absolute inside the project) ---
    fn relative_path(&self, path: &Path) -> String {
        let Some(root) = self.project_root() else {
            return String::new();
        };
        relative_project_path(root, path)
    }

    fn is_locked(&self, path: &Path) -> bool {
        let locks = self.locks();
        if locks.is_empty() || !self.has_project() {
            return false;
        }
        locks.contains_key(&self.relative_path(path))
    }

    fn lock_owner(&self, path: &Path) -> String {
        let locks = self.locks();
        if locks.is_empty() || !self.has_project() {
            return String::new();
        }
        locks
            .get(&self.relative_path(path))
            .map(|l| l.owner.clone())
            .unwrap_or_default()
    }

    fn lock(&mut self, path: &Path) {
        let rel = self.relative_path(path);
        if !rel.is_empty() {
            self.lock_paths(&[rel], true, false);
        }
    }

    fn unlock(&mut self, path: &Path) {
        let rel = self.relative_path(path);
        if !rel.is_empty() {
            self.lock_paths(&[rel], false, false);
        }
    }

    // --- Core actions implemented by all backends ---
    fn stage(&mut self, paths: &[String]);
    fn stage_all(&mut self);
    fn unstage(&mut self, paths: &[String]);
    fn unstage_all(&mut self) {}
    fn discard(&mut self, change: &VcsChange);
    fn commit(&mut self, message: &str, amend: bool, then_push: bool);
    fn push(&mut self);
    fn switch_branch(&mut self, name: &str, is_remote: bool);
    fn create_branch(&mut self, name: &str, start_point: &str);
    fn show_diff(&mut self, change: &VcsChange);
    fn show_revision(&mut self, revision: &VcsRevision);
    fn lock_paths(&mut self, paths: &[String], lock: bool, force: bool);

    // --- Optional capability-gated actions (no-ops by default) ---
    fn initialize_git(&mut self, _options: &GitInitOptions) {}
    fn initialize_lore(&mut self, _options: &LoreInitOptions) {}

    // Lore-specific optional actions
    fn sync(&mut self, _revision: &str) {}
    fn amend_message(&mut self, _message: &str) {}
    fn read_remote_url(&self) -> String {
        String::new()
    }
    fn write_remote_url(&mut self, _url: &str) -> bool {
        false
    }

    // Git-specific optional actions
    fn fetch(&mut self) {}
    fn fetch_remote(&mut self, _remote: &str) {}
    fn pull(&mut self, _rebase: bool) {}
    fn add_remote(&mut self, _name: &str, _url: &str) {}
    fn set_remote_url(&mut self, _name: &str, _fetch_url: &str, _push_url: &str) {}
    fn rename_remote(&mut self, _old_name: &str, _new_name: &str) {}
    fn remove_remote(&mut self, _name: &str) {}
    fn set_upstream(&mut self, _branch: &str, _remote: &str, _remote_branch: &str) {}

    fn delete_branch(&mut self, _name: &str, _force: bool) {}
    fn rename_branch(&mut self, _old_name: &str, _new_name: &str) {}
    fn merge_branch(&mut self, _name: &str) {}
    fn rebase_branch(&mut self, _onto: &str) {}
    fn continue_operation(&mut self) {}
    fn abort_operation(&mut self) {}

    fn resolve_conflict_ours(&mut self, _path: &str) {}
    fn resolve_conflict_theirs(&mut self, _path: &str) {}
    fn mark_resolved(&mut self, _path: &str) {}
    fn add_to_gitignore(&mut self, _pattern: &str) -> bool {
        false
    }

    fn show_all_branches(&self) -> bool {
        false
    }
    fn set_show_all_branches(&mut self, _show_all: bool) {}
    fn read_last_commit_message(&self) -> String {
        String::new()
    }
    fn checkout_commit(&mut self, _hash: &str) {}
    fn create_tag(&mut self, _name: &str, _target: &str, _message: &str) {}
    fn delete_tag(&mut self, _name: &str) {}
    fn push_tags(&mut self, _remote: &str) {}
    fn cherry_pick(&mut self, _hash: &str) {}
    fn revert_commit(&mut self, _hash: &str) {}
    fn reset_to_commit(&mut self, _hash: &str, _mode: VcsResetMode) {}

    fn stash_push(&mut self, _message: &str, _include_untracked: bool) {}
    fn stash_apply(&mut self, _ref_name: &str) {}
    fn stash_pop(&mut self, _ref_name: &str) {}
    fn stash_drop(&mut self, _ref_name: &str) {}
    fn show_stash(&mut self, _ref_name: &str) {}

    // Agent safety checkpoints (supported by Git; Lore returns not supported).
    fn supports_checkpoints(&self) -> bool {
        false
    }
    fn create_checkpoint(&mut self, _label: &str) -> VcsCheckpointResult {
        VcsCheckpointResult {
            ok: false,
            checkpoint: None,
            error: format!(
                "Checkpoints are not supported by {}.",
                self.display_name()
            ),
        }
    }
    fn list_checkpoints(&self) -> Result<Vec<VcsCheckpoint>, String> {
        Err(format!(
            "Checkpoints are not supported by {}.",
            self.display_name()
        ))
    }
    fn restore_checkpoint(&mut self, _name_or_ref: &str) -> Result<(), String> {
        Err(format!(
            "Checkpoints are not supported by {}.",
            self.display_name()
        ))
    }
    fn delete_checkpoint(&mut self, _name_or_ref: &str) -> Result<(), String> {
        Err(format!(
            "Checkpoints are not supported by {}.",
            self.display_name()
        ))
    }

    // Git LFS & file locking
    fn is_lfs_available(&self) -> bool {
        false
    }
    fn lfs_version(&self) -> &str {
        ""
    }
    fn lfs_status_message(&self) -> &str {
        ""
    }
    fn install_lfs(&mut self) {}
    fn apply_mercury_lfs_presets(&mut self, _lockable_binaries: bool, _lockable_scenes: bool) {}
    fn lfs_track(&mut self, _pattern: &str, _lockable: bool) {}
    fn lfs_untrack(&mut self, _pattern: &str) {}
    fn lfs_pull(&mut self) {}
    fn lfs_fetch(&mut self) {}
    fn refresh_locks(&mut self) {}

    // User identity
    fn read_user_name(&self) -> &str {
        ""
    }
    fn read_user_email(&self) -> &str {
        ""
    }
    fn write_user_identity(&mut self, _name: &str, _email: &str, _global: bool) {}
}
