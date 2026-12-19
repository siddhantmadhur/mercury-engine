// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! [`VcsManager`]: owns registered VCS backends, auto-detects the open
//! project's VCS, gates auto-refresh on project trust, tracks monotonic
//! revisions, and exposes UI/RPC snapshots and command dispatchers.

use std::path::{Path, PathBuf};

use crate::backend::VcsBackend;
use crate::git::GitVcs;
use crate::lore::LoreVcs;
use crate::types::{
    CheckpointListSnapshot, CheckpointOpSnapshot, GitInitOptions, LoreInitOptions,
    SharedVcsSettings, VcsBackendItem, VcsBranchSnapshot, VcsChange, VcsChangeSnapshot,
    VcsLfsRuleItem, VcsLockItem, VcsLogEntry, VcsLogSink, VcsResetMode, VcsRevisionSnapshot,
    VcsSection, VcsSettings, VcsStashItem, VcsStateSnapshot, VcsTagItem,
};

/// Owns registered VCS backends, auto-detects the open project's VCS, and
/// forwards active backend queries for `VcsPanel`, `ProjectBrowserPanel`, and
/// `manage_checkpoints` RPC.
pub struct VcsManager {
    logs: VcsLogSink,
    settings: SharedVcsSettings,
    project_root: Option<PathBuf>,
    backends: Vec<Box<dyn VcsBackend>>,
    active_index: usize,
    revision_offset: u64,
    locks_revision_offset: u64,
    canonical_project_root: String,
    auto_refreshed: bool,
}

impl VcsManager {
    /// Creates an empty manager with no registered backends.
    pub fn new(logs: VcsLogSink, settings: SharedVcsSettings) -> Self {
        Self {
            logs,
            settings,
            project_root: None,
            backends: Vec::new(),
            active_index: 0,
            revision_offset: 0,
            locks_revision_offset: 0,
            canonical_project_root: String::new(),
            auto_refreshed: false,
        }
    }

    /// Creates a manager pre-registered with both [`GitVcs`] and [`LoreVcs`].
    pub fn with_default_backends(logs: VcsLogSink, settings: SharedVcsSettings) -> Self {
        let mut mgr = Self::new(logs.clone(), settings.clone());
        mgr.register_backend(Box::new(GitVcs::new(logs.clone(), settings.clone())));
        mgr.register_backend(Box::new(LoreVcs::new(logs, settings)));
        mgr
    }

    pub fn register_backend(&mut self, backend: Box<dyn VcsBackend>) {
        self.backends.push(backend);
    }

    pub fn set_project(&mut self, project_root: Option<PathBuf>) {
        self.revision_offset = self.state_revision();
        self.locks_revision_offset = self.locks_revision();
        self.project_root = project_root;
        self.canonical_project_root = self
            .project_root
            .as_deref()
            .map(VcsSettings::canonical_project_path)
            .unwrap_or_default();
        self.auto_refreshed = false;

        for b in &mut self.backends {
            b.set_project(self.project_root.clone(), false);
        }
        self.select_auto_backend();

        let should_refresh = self.project_root.is_some()
            && self.is_project_trusted_for_vcs()
            && self.active().is_some_and(|a| a.is_repository());
        if should_refresh {
            self.auto_refreshed = true;
            if let Some(active) = self.active_mut() {
                active.refresh(false);
            }
        }
    }

    fn select_auto_backend(&mut self) {
        if self.backends.is_empty() {
            self.active_index = 0;
            return;
        }

        let index_of = |backends: &[Box<dyn VcsBackend>], id: &str| -> Option<usize> {
            backends.iter().position(|b| b.id() == id)
        };

        let detected: Vec<usize> = self
            .backends
            .iter()
            .enumerate()
            .filter_map(|(i, b)| b.is_repository().then_some(i))
            .collect();

        if detected.len() == 1 {
            self.active_index = detected[0];
            return;
        }

        let pref = self.settings.read().vcs_backend;
        if pref != "auto"
            && let Some(idx) = index_of(&self.backends, &pref)
            && (detected.is_empty() || detected.contains(&idx))
        {
            self.active_index = idx;
            return;
        }

        if let Some(git_idx) = index_of(&self.backends, "git") {
            self.active_index = git_idx;
            return;
        }
        self.active_index = detected.first().copied().unwrap_or(0);
    }

    pub fn update(&mut self) {
        let should_refresh = self.project_root.is_some()
            && !self.auto_refreshed
            && self.is_project_trusted_for_vcs()
            && self.active().is_some_and(|a| a.is_repository());
        if should_refresh {
            self.auto_refreshed = true;
            if let Some(active) = self.active_mut() {
                active.refresh(false);
            }
        }
        if let Some(active) = self.active_mut() {
            active.update();
        }
    }

    pub fn active(&self) -> Option<&dyn VcsBackend> {
        self.backends.get(self.active_index).map(|b| b.as_ref())
    }

    pub fn active_mut(&mut self) -> Option<&mut (dyn VcsBackend + 'static)> {
        match self.backends.get_mut(self.active_index) {
            Some(b) => Some(b.as_mut()),
            None => None,
        }
    }

    pub fn find_backend(&self, id: &str) -> Option<&dyn VcsBackend> {
        self.backends
            .iter()
            .find(|b| b.id() == id)
            .map(|b| b.as_ref())
    }

    pub fn find_backend_mut(&mut self, id: &str) -> Option<&mut (dyn VcsBackend + 'static)> {
        self.backends
            .iter_mut()
            .find(|b| b.id() == id)
            .map(|b| b.as_mut())
    }

    pub fn backends(&self) -> &[Box<dyn VcsBackend>] {
        &self.backends
    }

    /// Switches the active backend and refreshes it if the project holds a repo
    /// for that backend. When `persist_preference` is true, updates
    /// `settings.vcs_backend` and calls `settings.save()`.
    pub fn set_active_backend(&mut self, id: &str, persist_preference: bool) -> bool {
        let Some(idx) = self.backends.iter().position(|b| b.id() == id) else {
            return false;
        };
        if idx != self.active_index {
            self.revision_offset = self.state_revision();
            self.locks_revision_offset = self.locks_revision();
            self.active_index = idx;
            self.auto_refreshed = false;
            if self.backends[idx].is_repository() && self.is_project_trusted_for_vcs() {
                self.auto_refreshed = true;
                self.backends[idx].refresh(false);
            }
        }
        if persist_preference {
            let changed = self.settings.update(|s| {
                if s.vcs_backend != id {
                    s.vcs_backend = id.to_string();
                    true
                } else {
                    false
                }
            });
            if changed {
                self.settings.save();
            }
        }
        true
    }

    /// Strictly monotonic across both backend updates and backend switches.
    pub fn state_revision(&self) -> u64 {
        self.revision_offset + self.active().map_or(1, |a| a.state_revision())
    }

    /// Strictly monotonic counter incremented only when `locks()` changes or on
    /// project/backend transitions.
    pub fn locks_revision(&self) -> u64 {
        self.locks_revision_offset + self.active().map_or(1, |a| a.locks_revision())
    }

    /// Cancels all queued and in-flight VCS subprocesses across all backends.
    pub fn cancel_pending(&mut self) {
        for b in &mut self.backends {
            b.cancel_pending();
        }
    }

    /// Whether the open project is trusted for automatic/interactive VCS
    /// commands (either trusted in settings or initialized in this session).
    pub fn is_project_trusted_for_vcs(&self) -> bool {
        if self.project_root.is_none() {
            return false;
        }
        if self.active().is_some_and(|a| a.was_initialized_in_session()) {
            return true;
        }
        if self.canonical_project_root.is_empty() {
            return false;
        }
        self.settings
            .read()
            .trusted_projects
            .iter()
            .any(|p| p == &self.canonical_project_root)
    }

    /// Marks the open project trusted in settings and refreshes the active
    /// repository.
    pub fn trust_project_and_refresh(&mut self) {
        let Some(root) = self.project_root.clone() else {
            return;
        };
        self.settings.set_project_trusted(&root, true);
        self.settings.save();
        self.revision_offset = self.state_revision();
        if self.active().is_some_and(|a| a.is_repository()) {
            self.auto_refreshed = true;
            if let Some(active) = self.active_mut() {
                active.refresh(true);
            }
        }
    }

    // --- Convenience forwarding for ProjectBrowserPanel ---

    pub fn has_project(&self) -> bool {
        self.project_root.is_some()
    }

    pub fn project_root(&self) -> Option<&Path> {
        self.project_root.as_deref()
    }

    pub fn is_repository(&self) -> bool {
        self.active().is_some_and(|a| a.is_repository())
    }

    pub fn is_locked(&self, path: &Path) -> bool {
        self.active().is_some_and(|a| a.is_locked(path))
    }

    pub fn lock_owner(&self, path: &Path) -> String {
        self.active()
            .map(|a| a.lock_owner(path))
            .unwrap_or_default()
    }

    pub fn lock(&mut self, path: &Path) {
        if let Some(active) = self.active_mut() {
            active.lock(path);
        }
    }

    pub fn unlock(&mut self, path: &Path) {
        if let Some(active) = self.active_mut() {
            active.unlock(path);
        }
    }

    pub fn lock_provider_name(&self) -> &'static str {
        self.active().map_or("VCS", |a| a.lock_provider_name())
    }

    pub fn supports_lfs(&self) -> bool {
        self.active().is_some_and(|a| a.capabilities().lfs)
    }

    pub fn track_path_in_lfs(&mut self, path: &Path, lockable: bool) {
        if let Some(active) = self.active_mut() {
            if !active.capabilities().lfs {
                return;
            }
            let rel = active.relative_path(path);
            if !rel.is_empty() {
                active.lfs_track(&rel, lockable);
            }
        }
    }

    pub fn settings(&self) -> &SharedVcsSettings {
        &self.settings
    }

    pub fn logs(&self) -> &VcsLogSink {
        &self.logs
    }

    pub fn drain_logs(&self) -> Vec<VcsLogEntry> {
        self.logs.drain()
    }

    // ----------------------------------------- UI & RPC Snapshot Constructors

    /// Builds a [`VcsStateSnapshot`] matching `me_vcs_get_state_json` and
    /// `mercury-editor`'s `VcsState` struct field-for-field.
    pub fn state_snapshot(&self) -> VcsStateSnapshot {
        let Some(b) = self.active() else {
            return VcsStateSnapshot {
                has_project: self.has_project(),
                is_repo: false,
                ..Default::default()
            };
        };

        let caps = b.capabilities();
        let changes = b
            .changes()
            .iter()
            .map(|c| VcsChangeSnapshot {
                code: c.code.to_string(),
                path: c.path.clone(),
                section: c.section.as_str().to_string(),
                section_id: c.section.as_i32(),
            })
            .collect();

        let branches = b
            .branch_list()
            .iter()
            .map(|br| VcsBranchSnapshot {
                name: br.name.clone(),
                is_current: br.is_current,
                is_remote: br.is_remote,
                short_id: br.short_id.clone(),
            })
            .collect();

        let history = b
            .history()
            .iter()
            .take(60)
            .map(|r| VcsRevisionSnapshot {
                id: r.id.clone(),
                short_id: r.short_id.clone(),
                author: r.author.clone(),
                date: r.date.clone(),
                message: r.message.clone(),
            })
            .collect();

        let backends = self
            .backends
            .iter()
            .enumerate()
            .map(|(i, bk)| VcsBackendItem {
                id: bk.id().to_string(),
                name: bk.display_name().to_string(),
                active: i == self.active_index,
            })
            .collect();

        let tags = b
            .tags()
            .iter()
            .map(|t| VcsTagItem {
                name: t.name.clone(),
                short_id: t.short_id.clone(),
                date: t.date.clone(),
                message: t.message.clone(),
            })
            .collect();

        let stashes = b
            .stashes()
            .iter()
            .map(|st| VcsStashItem {
                ref_name: st.ref_name.clone(),
                date: st.date.clone(),
                message: st.message.clone(),
            })
            .collect();

        let lfs_rules = b
            .lfs_rules()
            .iter()
            .map(|lr| VcsLfsRuleItem {
                pattern: lr.pattern.clone(),
                lfs: lr.lfs,
                lockable: lr.lockable,
            })
            .collect();

        let locks = b
            .locks()
            .iter()
            .map(|(lpath, lk)| VcsLockItem {
                path: lpath.clone(),
                owner: lk.owner.clone(),
                ours: lk.ours,
                locked_at: lk.locked_at.clone(),
            })
            .collect();

        VcsStateSnapshot {
            has_project: self.has_project(),
            trusted: self.is_project_trusted_for_vcs(),
            is_repo: b.is_repository(),
            backend_id: b.id().to_string(),
            backend: b.display_name().to_string(),
            backends,
            busy: b.is_busy(),
            operation: b.current_operation(),
            op_state: b.operation_state().as_str().to_string(),
            error: b.last_error().to_string(),
            branch: b.current_branch().to_string(),
            sync_summary: b.sync_summary(),
            ahead: b.ahead_count(),
            behind: b.behind_count(),
            can_push: b.can_push(),
            cap_fetch: caps.fetch,
            cap_pull: caps.pull,
            cap_sync: caps.sync,
            cap_amend: caps.inline_amend,
            cap_branches: caps.branches_tab,
            cap_stashes: caps.stashes,
            cap_lfs: caps.lfs,
            cap_locks: caps.locks,
            cap_conflicts: caps.conflicts,
            cap_history_ops: caps.history_ops,
            all_branches: b.show_all_branches(),
            lfs_available: b.is_lfs_available(),
            changes,
            branches,
            tags,
            stashes,
            lfs_rules,
            locks,
            history,
            selected_path: b.selected_path().to_string(),
            diff_lines: b.diff_lines().to_vec(),
            selected_rev_id: b.selected_revision_id().to_string(),
            revision_lines: b.revision_lines().to_vec(),
        }
    }

    pub fn state_json(&self) -> String {
        serde_json::to_string(&self.state_snapshot()).unwrap_or_else(|_| "{}".to_string())
    }

    // ----------------------------- High-Level Action Dispatch (FFI Parity)

    pub fn refresh(&mut self, include_network: bool) {
        if let Some(b) = self.active_mut() {
            b.refresh(include_network);
        }
    }

    pub fn fetch(&mut self) {
        if let Some(b) = self.active_mut() {
            b.fetch();
        }
    }

    pub fn pull(&mut self, rebase: bool) {
        if let Some(b) = self.active_mut() {
            b.pull(rebase);
        }
    }

    pub fn sync(&mut self, revision: &str) {
        if let Some(b) = self.active_mut() {
            b.sync(revision);
        }
    }

    pub fn push(&mut self) {
        if let Some(b) = self.active_mut() {
            b.push();
        }
    }

    pub fn stage(&mut self, path: &str) {
        if let Some(b) = self.active_mut() {
            b.stage(&[path.to_string()]);
        }
    }

    pub fn stage_all(&mut self) {
        if let Some(b) = self.active_mut() {
            b.stage_all();
        }
    }

    pub fn unstage(&mut self, path: &str) {
        if let Some(b) = self.active_mut() {
            b.unstage(&[path.to_string()]);
        }
    }

    pub fn unstage_all(&mut self) {
        if let Some(b) = self.active_mut() {
            b.unstage_all();
        }
    }

    pub fn discard_by_section(&mut self, section_id: i32, path: &str) {
        if let Some(b) = self.active_mut() {
            let section = VcsSection::from_i32(section_id);
            let change = b
                .changes()
                .iter()
                .find(|c| c.section == section && c.path == path)
                .cloned()
                .unwrap_or_else(|| VcsChange {
                    section,
                    path: path.to_string(),
                    ..Default::default()
                });
            b.discard(&change);
        }
    }

    pub fn commit(&mut self, message: &str, amend: bool, then_push: bool) {
        if let Some(b) = self.active_mut() {
            b.commit(message, amend, then_push);
        }
    }

    pub fn switch_branch(&mut self, name: &str, is_remote: bool) {
        if let Some(b) = self.active_mut() {
            b.switch_branch(name, is_remote);
        }
    }

    pub fn select_diff(&mut self, section_id: i32, path: &str) {
        if let Some(b) = self.active_mut() {
            let change = VcsChange {
                section: VcsSection::from_i32(section_id),
                path: path.to_string(),
                ..Default::default()
            };
            b.show_diff(&change);
        }
    }

    pub fn initialize_git(&mut self, options: &GitInitOptions) {
        if let Some(b) = self.active_mut() {
            b.initialize_git(options);
        }
    }

    pub fn initialize_git_json(&mut self, opts_json: &str) {
        let opts: GitInitOptions = serde_json::from_str(opts_json).unwrap_or_default();
        self.initialize_git(&opts);
    }

    pub fn initialize_lore(&mut self, server_url: &str, repo_name: &str) {
        if let Some(b) = self.active_mut() {
            b.initialize_lore(&LoreInitOptions {
                server_url: server_url.to_string(),
                repo_name: repo_name.to_string(),
            });
        }
    }

    pub fn cancel_current(&mut self) {
        if let Some(b) = self.active_mut() {
            b.cancel_current();
        }
    }

    pub fn clear_error(&mut self) {
        if let Some(b) = self.active_mut() {
            b.clear_error();
        }
    }

    pub fn op_action(&mut self, action: &str) {
        if let Some(b) = self.active_mut() {
            match action {
                "continue" => b.continue_operation(),
                "abort" => b.abort_operation(),
                _ => {}
            }
        }
    }

    pub fn resolve_conflict(&mut self, path: &str, mode: &str) {
        if let Some(b) = self.active_mut() {
            match mode {
                "ours" => b.resolve_conflict_ours(path),
                "theirs" => b.resolve_conflict_theirs(path),
                "resolved" => b.mark_resolved(path),
                _ => {}
            }
        }
    }

    pub fn branch_action(&mut self, action: &str, name: &str, extra: &str) {
        if let Some(b) = self.active_mut() {
            match action {
                "create" => b.create_branch(name, extra),
                "delete" => b.delete_branch(name, extra == "force"),
                "rename" if !extra.is_empty() => b.rename_branch(name, extra),
                "merge" => b.merge_branch(name),
                "rebase" => b.rebase_branch(name),
                _ => {}
            }
        }
    }

    pub fn tag_action(&mut self, action: &str, name: &str, target: &str) {
        if let Some(b) = self.active_mut() {
            match action {
                "create" if !name.is_empty() => b.create_tag(name, target, ""),
                "delete" if !name.is_empty() => b.delete_tag(name),
                "push_all" => b.push_tags(""),
                _ => {}
            }
        }
    }

    pub fn stash_action(&mut self, action: &str, arg: &str) {
        if let Some(b) = self.active_mut() {
            match action {
                "push" => b.stash_push(arg, true),
                "apply" => b.stash_apply(arg),
                "pop" => b.stash_pop(arg),
                "drop" => b.stash_drop(arg),
                "show" => b.show_stash(arg),
                _ => {}
            }
        }
    }

    pub fn lfs_action(&mut self, action: &str, arg: &str) {
        if let Some(b) = self.active_mut() {
            match action {
                "install" => b.install_lfs(),
                "presets" => b.apply_mercury_lfs_presets(true, false),
                "track" if !arg.is_empty() => b.lfs_track(arg, true),
                "untrack" if !arg.is_empty() => b.lfs_untrack(arg),
                "pull" => b.lfs_pull(),
                "fetch" => b.lfs_fetch(),
                "refresh_locks" => b.refresh_locks(),
                "lock" if !arg.is_empty() => b.lock_paths(&[arg.to_string()], true, false),
                "unlock" if !arg.is_empty() => b.lock_paths(&[arg.to_string()], false, false),
                "force_unlock" if !arg.is_empty() => {
                    b.lock_paths(&[arg.to_string()], false, true)
                }
                _ => {}
            }
        }
    }

    pub fn add_to_gitignore(&mut self, pattern: &str) -> bool {
        self.active_mut()
            .is_some_and(|b| b.add_to_gitignore(pattern))
    }

    pub fn show_revision_by_id(&mut self, rev_id: &str) {
        if let Some(b) = self.active_mut()
            && let Some(rev) = b
                .history()
                .iter()
                .find(|r| r.id == rev_id || r.short_id == rev_id)
                .cloned()
        {
            b.show_revision(&rev);
        }
    }

    pub fn set_show_all_branches(&mut self, show_all: bool) {
        if let Some(b) = self.active_mut() {
            b.set_show_all_branches(show_all);
        }
    }

    pub fn history_action(&mut self, action: &str, rev_id: &str) {
        if let Some(b) = self.active_mut() {
            match action {
                "cherry_pick" => b.cherry_pick(rev_id),
                "revert" => b.revert_commit(rev_id),
                "reset_soft" => b.reset_to_commit(rev_id, VcsResetMode::Soft),
                "reset_mixed" => b.reset_to_commit(rev_id, VcsResetMode::Mixed),
                "reset_hard" => b.reset_to_commit(rev_id, VcsResetMode::Hard),
                "checkout" => b.checkout_commit(rev_id),
                "sync_rev" => b.sync(rev_id),
                _ => {}
            }
        }
    }

    // ----------------------------------------- Checkpoint Snapshot Dispatchers

    pub fn list_checkpoints_snapshot(&self) -> CheckpointListSnapshot {
        let Some(b) = self.active() else {
            return CheckpointListSnapshot {
                ok: false,
                supported: false,
                backend: String::new(),
                checkpoints: Vec::new(),
                error: "no VCS backend".to_string(),
            };
        };
        match b.list_checkpoints() {
            Ok(checkpoints) => CheckpointListSnapshot {
                ok: true,
                supported: b.supports_checkpoints(),
                backend: b.display_name().to_string(),
                checkpoints,
                error: String::new(),
            },
            Err(error) => CheckpointListSnapshot {
                ok: false,
                supported: b.supports_checkpoints(),
                backend: b.display_name().to_string(),
                checkpoints: Vec::new(),
                error,
            },
        }
    }

    pub fn create_checkpoint_snapshot(&mut self, label: &str) -> CheckpointOpSnapshot {
        let Some(b) = self.active_mut() else {
            return CheckpointOpSnapshot {
                ok: false,
                error: "no VCS backend".to_string(),
                ..Default::default()
            };
        };
        let res = b.create_checkpoint(label);
        CheckpointOpSnapshot {
            ok: res.ok,
            ref_name: res
                .checkpoint
                .as_ref()
                .map(|c| c.ref_name.clone())
                .unwrap_or_default(),
            checkpoint: res.checkpoint,
            reloaded_map: false,
            error: res.error,
        }
    }

    pub fn restore_checkpoint_snapshot(&mut self, ref_name: &str) -> CheckpointOpSnapshot {
        let Some(b) = self.active_mut() else {
            return CheckpointOpSnapshot {
                ok: false,
                ref_name: ref_name.to_string(),
                error: "no VCS backend".to_string(),
                ..Default::default()
            };
        };
        match b.restore_checkpoint(ref_name) {
            Ok(()) => CheckpointOpSnapshot {
                ok: true,
                checkpoint: None,
                ref_name: ref_name.to_string(),
                reloaded_map: false,
                error: String::new(),
            },
            Err(error) => CheckpointOpSnapshot {
                ok: false,
                checkpoint: None,
                ref_name: ref_name.to_string(),
                reloaded_map: false,
                error,
            },
        }
    }

    pub fn delete_checkpoint(&mut self, name_or_ref: &str) -> Result<(), String> {
        let Some(b) = self.active_mut() else {
            return Err("no VCS backend".to_string());
        };
        b.delete_checkpoint(name_or_ref)
    }
}
