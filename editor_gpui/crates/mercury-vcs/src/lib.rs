// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust Git, Git LFS, and Epic Lore version control subsystem for Mercury
//! Editor.
//!
//! Exposes a unified [`VcsBackend`] trait implemented by [`GitVcs`] and
//! [`LoreVcs`], an asynchronous FIFO subprocess runner with cancellation
//! ([`VcsProcessRunner`]), repository auto-detection and trust gating
//! ([`VcsManager`]), Mercury checkpoints (`refs/mercury/checkpoints/<n>`), and
//! `serde` snapshot DTOs matching `mercury-editor` and `manage_checkpoints`.

pub mod backend;
pub mod git;
pub mod lore;
pub mod manager;
pub mod runner;
pub mod security;
pub mod types;

pub use backend::VcsBackend;
pub use git::{GitVcs, ParsedGitStatus};
pub use lore::LoreVcs;
pub use manager::VcsManager;
pub use runner::{
    run_command_sync, CommandSpec, FinishedJob, ProcessResult, RunnerJob, StartEvent,
    VcsProcessRunner,
};
pub use security::{
    is_valid_pattern, is_valid_remote_url, vcs_find_safe_executable, vcs_is_safe_arg_token,
    vcs_resolve_project_file, vcs_strip_ansi, vcs_trim, weakly_canonical, write_file_atomic,
};
pub use types::{
    relative_project_path, CheckpointListSnapshot, CheckpointOpSnapshot, GitInitOptions,
    LoreInitOptions, SharedVcsSettings, VcsBackendItem, VcsBranch, VcsBranchSnapshot,
    VcsCapabilities, VcsChange, VcsChangeSnapshot, VcsCheckpoint, VcsCheckpointResult, VcsError,
    VcsLfsRule, VcsLfsRuleItem, VcsLock, VcsLockItem, VcsLogEntry, VcsLogLevel, VcsLogSink,
    VcsLogSource, VcsOperationState, VcsRemote, VcsResetMode, VcsRevision, VcsRevisionSnapshot,
    VcsSection, VcsSettings, VcsStash, VcsStashItem, VcsStateSnapshot, VcsTag, VcsTagItem,
};
