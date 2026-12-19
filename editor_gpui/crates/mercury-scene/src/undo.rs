// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Per-client tagged undo/redo history with edit coalescing and agent session revert.
//!
//! Mirrors C++ `Mercury::EditorScene` undo/redo semantics (`editor/editor_scene.{h,cc}`):
//! - Each undo entry is tagged with `source` (`"human"` or an RPC `client_id`),
//!   a human-readable `description`, and a Unix epoch timestamp in milliseconds.
//! - Continuous inspector/gizmo drags coalesce into a single undo step via
//!   `begin_edit(key)` / `record_change(..., coalesced)` / `commit_edit(...)`.
//! - `revert_client_session` reverts a contiguous trailing session of edits by an
//!   agent client, refusing if a human edit (or another client's edit) occurred
//!   after or between that agent's edits.

use std::mem;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};

/// Default maximum undo depth (matches C++ `kMaxUndoSteps = 200`).
pub const DEFAULT_MAX_UNDO_STEPS: usize = 200;

/// Canonical source tag for manual interactive editor edits.
pub const HUMAN_SOURCE: &str = "human";

/// Fallback source tag when an empty source string is supplied.
pub const UNKNOWN_SOURCE: &str = "unknown";

fn now_epoch_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn normalize_source(source: &str) -> String {
    if source.is_empty() {
        UNKNOWN_SOURCE.to_owned()
    } else {
        source.to_owned()
    }
}

/// One stored snapshot on the undo or redo stack.
#[derive(Debug, Clone, PartialEq)]
pub struct UndoEntry<T> {
    /// Snapshot of the state before the edit (on undo stack) or after the edit (on redo stack).
    pub snapshot: T,
    /// Origin of the edit: `"human"` or an RPC client identity.
    pub source: String,
    /// Human-readable description of the edit (e.g. `"Move node"`, `"Add component"`).
    pub description: String,
    /// Unix epoch timestamp in milliseconds when the edit was recorded.
    pub timestamp_ms: u64,
    /// Optional coalescing key associated with this edit while open.
    pub edit_key: Option<String>,
}

/// Lightweight serializable summary of one entry in the undo or redo stack.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UndoHistoryEntry {
    pub index: usize,
    pub source: String,
    pub description: String,
    pub timestamp_ms: u64,
}

/// Complete serializable snapshot of the undo/redo stack state.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UndoHistorySnapshot {
    pub undo_depth: usize,
    pub redo_depth: usize,
    pub can_undo: bool,
    pub can_redo: bool,
    pub edit_open: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_edit_key: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub last_source: Option<String>,
    pub undo_entries: Vec<UndoHistoryEntry>,
    pub redo_entries: Vec<UndoHistoryEntry>,
}

/// Outcome of [`UndoStack::revert_client_session`], mirroring `EditorScene::RevertResult`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct RevertResult {
    pub ok: bool,
    pub steps_reverted: usize,
    pub client: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
}

/// Snapshot-based undo/redo stack with per-client source tagging, keyed edit
/// coalescing, and agent session revert.
#[derive(Debug, Clone)]
pub struct UndoStack<T: Clone> {
    undo: Vec<UndoEntry<T>>,
    redo: Vec<UndoEntry<T>>,
    last_committed: T,
    last_observed: T,
    max_steps: usize,
    active_source: String,
    edit_open: bool,
    coalesced_session: bool,
    active_edit_key: Option<String>,
}

impl<T: Clone> UndoStack<T> {
    /// Creates a new undo stack seeded with `initial` state and [`DEFAULT_MAX_UNDO_STEPS`].
    pub fn new(initial: T) -> Self {
        Self::with_max_steps(initial, DEFAULT_MAX_UNDO_STEPS)
    }

    /// Creates a new undo stack with a custom maximum depth (`max_steps >= 1`).
    pub fn with_max_steps(initial: T, max_steps: usize) -> Self {
        Self {
            undo: Vec::new(),
            redo: Vec::new(),
            last_committed: initial.clone(),
            last_observed: initial,
            max_steps: max_steps.max(1),
            active_source: HUMAN_SOURCE.to_owned(),
            edit_open: false,
            coalesced_session: false,
            active_edit_key: None,
        }
    }

    /// Clears all undo/redo history and resets the committed baseline to `initial`.
    pub fn reset(&mut self, initial: T) {
        self.undo.clear();
        self.redo.clear();
        self.last_committed = initial.clone();
        self.last_observed = initial;
        self.edit_open = false;
        self.coalesced_session = false;
        self.active_edit_key = None;
    }

    /// Maximum number of retained undo steps.
    pub fn max_steps(&self) -> usize {
        self.max_steps
    }

    /// Current edit source tag (`"human"` or RPC client identity).
    pub fn active_source(&self) -> &str {
        &self.active_source
    }

    /// Replaces the active edit source, returning the previous source.
    /// An empty string is normalized to `"unknown"`, matching `ScopedEditSource`.
    pub fn set_active_source(&mut self, source: impl Into<String>) -> String {
        let next = normalize_source(&source.into());
        mem::replace(&mut self.active_source, next)
    }

    /// Runs `f` with `source` temporarily installed as the active edit source.
    pub fn with_source<R>(&mut self, source: impl Into<String>, f: impl FnOnce(&mut Self) -> R) -> R {
        let prev = self.set_active_source(source);
        let result = f(self);
        self.active_source = prev;
        result
    }

    /// Opens a coalesced edit session (e.g., for an inspector scrub or gizmo drag).
    ///
    /// If an edit session with a different `key` is already open, the previous
    /// open edit is automatically committed at its last observed state before
    /// opening the new session.
    pub fn begin_edit(&mut self, key: Option<&str>) {
        let next_key = key.map(ToOwned::to_owned);
        if self.edit_open && next_key.is_some() && self.active_edit_key != next_key {
            self.last_committed = self.last_observed.clone();
            self.edit_open = false;
        }
        self.coalesced_session = true;
        if next_key.is_some() {
            self.active_edit_key = next_key;
        }
    }

    /// Commits any currently open coalesced edit session using `current_state`.
    pub fn commit_edit(&mut self, current_state: &T) {
        if self.edit_open {
            self.last_committed = current_state.clone();
            self.last_observed = current_state.clone();
            self.edit_open = false;
        }
        self.coalesced_session = false;
        self.active_edit_key = None;
    }

    /// Commits any currently open coalesced edit session using the most recent
    /// state passed to [`Self::record_change`] or [`Self::record_change_with_key`].
    pub fn commit_edit_latest(&mut self) {
        if self.edit_open {
            self.last_committed = self.last_observed.clone();
            self.edit_open = false;
        }
        self.coalesced_session = false;
        self.active_edit_key = None;
    }

    /// Records a mutation that has just been applied to `current_state`.
    ///
    /// - When `coalesced` is `true` (or inside [`Self::begin_edit`] .. [`Self::commit_edit`]),
    ///   repeated calls collapse into a single undo entry preserving the pre-edit snapshot.
    /// - When `coalesced` is `false` outside a `begin_edit` session, the edit is committed
    ///   immediately as one discrete undo step.
    pub fn record_change(
        &mut self,
        current_state: &T,
        description: impl Into<String>,
        coalesced: bool,
    ) {
        let key = self.active_edit_key.clone();
        self.record_change_inner(current_state, description.into(), coalesced, key, None);
    }

    /// Records a mutation with an explicit coalescing key.
    ///
    /// Consecutive calls with the same `Some(key)` and the same active source
    /// coalesce into a single undo step; changing keys or sources commits the
    /// prior step automatically.
    pub fn record_change_with_key(
        &mut self,
        current_state: &T,
        description: impl Into<String>,
        key: Option<&str>,
    ) {
        let coalesced = key.is_some() || self.coalesced_session;
        let key_owned = key.map(ToOwned::to_owned);
        self.record_change_inner(current_state, description.into(), coalesced, key_owned, None);
    }

    /// Same as [`Self::record_change`] but with an explicit timestamp (useful for deterministic tests).
    pub fn record_change_at(
        &mut self,
        current_state: &T,
        description: impl Into<String>,
        coalesced: bool,
        timestamp_ms: u64,
    ) {
        let key = self.active_edit_key.clone();
        self.record_change_inner(
            current_state,
            description.into(),
            coalesced,
            key,
            Some(timestamp_ms),
        );
    }

    fn record_change_inner(
        &mut self,
        current_state: &T,
        description: String,
        coalesced: bool,
        key: Option<String>,
        timestamp_override: Option<u64>,
    ) {
        let source = if self.active_source.is_empty() {
            HUMAN_SOURCE.to_owned()
        } else {
            self.active_source.clone()
        };

        let key_changed = self.edit_open && key.is_some() && self.active_edit_key != key;
        let source_changed =
            self.edit_open && self.undo.last().is_some_and(|e| e.source != source);

        if (!coalesced && !self.coalesced_session && self.edit_open) || key_changed || source_changed
        {
            self.last_committed = self.last_observed.clone();
            self.edit_open = false;
            self.active_edit_key = None;
        }

        if !self.edit_open {
            let desc = if description.is_empty() {
                "Manual scene edit".to_owned()
            } else {
                description
            };
            self.undo.push(UndoEntry {
                snapshot: self.last_committed.clone(),
                source,
                description: desc,
                timestamp_ms: timestamp_override.unwrap_or_else(now_epoch_ms),
                edit_key: key.clone(),
            });
            if self.undo.len() > self.max_steps {
                let overflow = self.undo.len() - self.max_steps;
                self.undo.drain(0..overflow);
            }
            self.redo.clear();
            self.edit_open = true;
            self.active_edit_key = key;
        } else if let Some(last) = self.undo.last_mut()
            && !description.is_empty()
        {
            last.description = description;
        }

        self.last_observed = current_state.clone();

        if !coalesced && !self.coalesced_session {
            self.last_committed = current_state.clone();
            self.edit_open = false;
            self.active_edit_key = None;
        }
    }

    /// Undoes the most recent edit, replacing `current_state` with the pre-edit snapshot.
    ///
    /// Returns metadata for the undone step, or `None` if there is nothing to undo.
    pub fn undo(&mut self, current_state: &mut T) -> Option<UndoHistoryEntry> {
        self.commit_edit(current_state);
        let entry = self.undo.pop()?;
        let meta = UndoHistoryEntry {
            index: self.undo.len(),
            source: entry.source.clone(),
            description: entry.description.clone(),
            timestamp_ms: entry.timestamp_ms,
        };
        let post_snapshot = mem::replace(current_state, entry.snapshot);
        self.redo.push(UndoEntry {
            snapshot: post_snapshot,
            source: entry.source,
            description: entry.description,
            timestamp_ms: entry.timestamp_ms,
            edit_key: None,
        });
        self.last_committed = current_state.clone();
        self.last_observed = current_state.clone();
        Some(meta)
    }

    /// Redoes the most recently undone edit, replacing `current_state` with the post-edit snapshot.
    ///
    /// Returns metadata for the redone step, or `None` if there is nothing to redo.
    pub fn redo(&mut self, current_state: &mut T) -> Option<UndoHistoryEntry> {
        self.commit_edit(current_state);
        let entry = self.redo.pop()?;
        let pre_snapshot = mem::replace(current_state, entry.snapshot);
        self.undo.push(UndoEntry {
            snapshot: pre_snapshot,
            source: entry.source.clone(),
            description: entry.description.clone(),
            timestamp_ms: entry.timestamp_ms,
            edit_key: None,
        });
        let meta = UndoHistoryEntry {
            index: self.undo.len() - 1,
            source: entry.source,
            description: entry.description,
            timestamp_ms: entry.timestamp_ms,
        };
        self.last_committed = current_state.clone();
        self.last_observed = current_state.clone();
        Some(meta)
    }

    /// True if at least one edit can be undone.
    pub fn can_undo(&self) -> bool {
        !self.undo.is_empty() || self.edit_open
    }

    /// True if at least one undone edit can be redone.
    pub fn can_redo(&self) -> bool {
        !self.redo.is_empty()
    }

    /// Number of stored undo steps.
    pub fn undo_depth(&self) -> usize {
        self.undo.len()
    }

    /// Number of stored redo steps.
    pub fn redo_depth(&self) -> usize {
        self.redo.len()
    }

    /// Source tag of the top undo entry, if any.
    pub fn last_undo_source(&self) -> Option<&str> {
        self.undo.last().map(|e| e.source.as_str())
    }

    /// Direct read access to undo stack entries (oldest first).
    pub fn undo_entries(&self) -> &[UndoEntry<T>] {
        &self.undo
    }

    /// Direct read access to redo stack entries (oldest undone first, next redo at back).
    pub fn redo_entries(&self) -> &[UndoEntry<T>] {
        &self.redo
    }

    /// Reverts the contiguous trailing session of edits made by an agent client
    /// (the most recent non-human source if `client` is `None` or empty, or the
    /// specified `client` if non-empty).
    ///
    /// Matches `EditorScene::RevertAgentSession` (`editor/editor_scene.cc`):
    /// refuses with a clear error if a human edit (or another client's edit)
    /// occurred after or between the agent's edits.
    pub fn revert_client_session(
        &mut self,
        current_state: &mut T,
        client: Option<&str>,
    ) -> RevertResult {
        self.commit_edit(current_state);
        let requested = client.unwrap_or("");

        // Find the most recent non-human edit matching `requested` (if non-empty).
        let last_agent_idx = self.undo.iter().rposition(|entry| {
            if entry.source == HUMAN_SOURCE {
                return false;
            }
            requested.is_empty() || entry.source == requested
        });

        let Some(last_agent_idx) = last_agent_idx else {
            return RevertResult {
                ok: false,
                steps_reverted: 0,
                client: requested.to_owned(),
                error: Some(if requested.is_empty() {
                    "No agent edits in undo history to revert.".to_owned()
                } else {
                    format!("No undo steps from '{requested}' to revert.")
                }),
            };
        };

        let target = if requested.is_empty() {
            self.undo[last_agent_idx].source.clone()
        } else {
            requested.to_owned()
        };

        // Refuse if a human edit (or another source's edit) happened after the
        // agent's last edit.
        if last_agent_idx + 1 < self.undo.len() {
            for entry in &self.undo[(last_agent_idx + 1)..] {
                if entry.source == HUMAN_SOURCE {
                    return RevertResult {
                        ok: false,
                        steps_reverted: 0,
                        client: target,
                        error: Some(
                            "Cannot revert agent session: a human edit was made after the agent's changes."
                                .to_owned(),
                        ),
                    };
                }
            }
            let trailing_src = self
                .undo
                .last()
                .map(|e| e.source.as_str())
                .unwrap_or(UNKNOWN_SOURCE);
            return RevertResult {
                ok: false,
                steps_reverted: 0,
                client: target.clone(),
                error: Some(format!(
                    "Cannot revert session for '{target}': edits from '{trailing_src}' occurred afterwards."
                )),
            };
        }

        // Count contiguous trailing edits belonging to `target`.
        let mut first_idx = last_agent_idx;
        while first_idx > 0 && self.undo[first_idx - 1].source == target {
            first_idx -= 1;
        }

        // Also refuse if an earlier edit by the same agent sits behind a human edit in between.
        let mut saw_human = false;
        for entry in self.undo[..first_idx].iter().rev() {
            if entry.source == HUMAN_SOURCE {
                saw_human = true;
            } else if entry.source == target && saw_human {
                return RevertResult {
                    ok: false,
                    steps_reverted: 0,
                    client: target,
                    error: Some(
                        "Cannot revert agent session: a human edit occurred between agent edits."
                            .to_owned(),
                    ),
                };
            }
        }

        let steps = self.undo.len() - first_idx;
        for _ in 0..steps {
            self.undo(current_state);
        }

        RevertResult {
            ok: true,
            steps_reverted: steps,
            client: target,
            error: None,
        }
    }

    /// Builds a serializable metadata snapshot of the undo and redo stacks.
    pub fn history_snapshot(&self) -> UndoHistorySnapshot {
        let undo_entries = self
            .undo
            .iter()
            .enumerate()
            .map(|(index, entry)| UndoHistoryEntry {
                index,
                source: entry.source.clone(),
                description: entry.description.clone(),
                timestamp_ms: entry.timestamp_ms,
            })
            .collect();
        let redo_entries = self
            .redo
            .iter()
            .enumerate()
            .map(|(index, entry)| UndoHistoryEntry {
                index,
                source: entry.source.clone(),
                description: entry.description.clone(),
                timestamp_ms: entry.timestamp_ms,
            })
            .collect();
        UndoHistorySnapshot {
            undo_depth: self.undo.len(),
            redo_depth: self.redo.len(),
            can_undo: self.can_undo(),
            can_redo: self.can_redo(),
            edit_open: self.edit_open,
            active_edit_key: self.active_edit_key.clone(),
            last_source: self.last_undo_source().map(ToOwned::to_owned),
            undo_entries,
            redo_entries,
        }
    }

    /// Serializes [`Self::history_snapshot`] to JSON.
    pub fn history_snapshot_json(&self) -> JsonValue {
        serde_json::to_value(self.history_snapshot()).unwrap_or_else(|_| json!({}))
    }
}
