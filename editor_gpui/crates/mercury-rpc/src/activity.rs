// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust port of `editor/rpc/activity_journal.{h,cc}`: structured in-memory
//! and JSONL (`.mercury/agent-activity.jsonl`) audit log of RPC tool invocations,
//! timings, diffs, and revert hooks.

use std::collections::VecDeque;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};

use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};

use crate::util::iso_now_utc;

/// Maximum number of entries retained in memory (mirrors `kMaxInMemoryEntries`).
pub const MAX_IN_MEMORY_ENTRIES: usize = 1000;

/// One recorded agent RPC or manual human edit entry.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ActivityEntry {
    pub seq: u64,
    pub time: String,
    pub client: String,
    pub tool: String,
    pub args_summary: String,
    pub ok: bool,
    pub mutating: bool,
    pub undo_depth_before: usize,
    pub undo_depth_after: usize,
    #[serde(default)]
    pub duration_ms: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub diff_summary: Option<String>,
}

impl Default for ActivityEntry {
    fn default() -> Self {
        Self {
            seq: 0,
            time: String::new(),
            client: String::new(),
            tool: String::new(),
            args_summary: String::new(),
            ok: true,
            mutating: false,
            undo_depth_before: 0,
            undo_depth_after: 0,
            duration_ms: 0,
            diff_summary: None,
        }
    }
}

/// Optional revert callback invoked by [`ActivityJournal::revert_to_entry`].
pub type RevertHook = Arc<dyn Fn(&ActivityEntry) -> Result<(), String> + Send + Sync>;

struct JournalState {
    project_root: Option<PathBuf>,
    entries: VecDeque<ActivityEntry>,
    next_seq: u64,
    revision: u64,
    agent_edit_count: u64,
    revert_hook: Option<RevertHook>,
}

impl Default for JournalState {
    fn default() -> Self {
        Self {
            project_root: None,
            entries: VecDeque::new(),
            next_seq: 1,
            revision: 1,
            agent_edit_count: 0,
            revert_hook: None,
        }
    }
}

/// Thread-safe activity journal mirroring `Mercury::rpc::ActivityJournal`.
pub struct ActivityJournal {
    state: Mutex<JournalState>,
}

impl Default for ActivityJournal {
    fn default() -> Self {
        Self::new()
    }
}

impl ActivityJournal {
    pub fn new() -> Self {
        Self {
            state: Mutex::new(JournalState::default()),
        }
    }

    /// Sets the project root where `.mercury/agent-activity.jsonl` is appended.
    /// Pass `None` when no project is open.
    pub fn set_project_root(&self, project_root: Option<PathBuf>) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.project_root = project_root.filter(|p| !p.as_os_str().is_empty());
    }

    /// Returns `<project_root>/.mercury/agent-activity.jsonl`, or `None` when no
    /// project is open.
    pub fn log_path(&self) -> Option<PathBuf> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.project_root
            .as_ref()
            .map(|r| r.join(".mercury").join("agent-activity.jsonl"))
    }

    /// Registers an optional revert hook used by [`Self::revert_to_entry`].
    pub fn set_revert_hook(&self, hook: Option<RevertHook>) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.revert_hook = hook;
    }

    /// Records `entry` in memory and appends it as a JSONL line when a project
    /// is open. Returns the assigned monotonic sequence number.
    pub fn record(&self, mut entry: ActivityEntry) -> u64 {
        if entry.time.is_empty() {
            entry.time = iso_now_utc();
        }
        if entry.client.is_empty() {
            entry.client = "unknown".to_owned();
        }

        let (assigned_seq, log_path, snapshot) = {
            let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let seq = st.next_seq;
            st.next_seq += 1;
            entry.seq = seq;

            if st.entries.len() >= MAX_IN_MEMORY_ENTRIES {
                st.entries.pop_front();
            }
            st.entries.push_back(entry.clone());
            st.revision += 1;
            if entry.mutating && entry.client != "human" {
                st.agent_edit_count += 1;
            }
            let log_path = st
                .project_root
                .as_ref()
                .map(|r| r.join(".mercury").join("agent-activity.jsonl"));
            (seq, log_path, entry)
        };

        if let Some(path) = log_path {
            append_jsonl_row(&path, &snapshot);
        }
        assigned_seq
    }

    /// Clears the in-memory list (does not truncate the on-disk JSONL file).
    pub fn clear(&self) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.entries.clear();
        st.revision += 1;
    }

    /// Returns the most recent `limit` entries (or all entries when `limit == 0`).
    pub fn entries(&self, limit: usize) -> Vec<ActivityEntry> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if limit == 0 || limit >= st.entries.len() {
            return st.entries.iter().cloned().collect();
        }
        let skip = st.entries.len() - limit;
        st.entries.iter().skip(skip).cloned().collect()
    }

    /// Finds an in-memory entry by sequence number.
    pub fn find_entry(&self, seq: u64) -> Option<ActivityEntry> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.entries.iter().find(|e| e.seq == seq).cloned()
    }

    /// Invokes the configured revert hook for entry `seq`.
    pub fn revert_to_entry(&self, seq: u64) -> Result<(), String> {
        let (entry, hook) = {
            let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let entry = st
                .entries
                .iter()
                .find(|e| e.seq == seq)
                .cloned()
                .ok_or_else(|| format!("activity entry #{seq} not found"))?;
            let hook = st
                .revert_hook
                .clone()
                .ok_or_else(|| "no revert hook configured".to_owned())?;
            (entry, hook)
        };
        hook(&entry)
    }

    pub fn revision(&self) -> u64 {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .revision
    }

    pub fn agent_edit_count(&self) -> u64 {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .agent_edit_count
    }

    /// Produces a compact single-line summary of raw JSON tool arguments,
    /// mirroring `ActivityJournal::SummarizeArgs`.
    pub fn summarize_args(tool: &str, args_json: &str) -> String {
        if args_json.is_empty() {
            return String::new();
        }
        let Ok(parsed) = serde_json::from_str::<JsonValue>(args_json) else {
            return truncate_single_line(args_json, 140);
        };
        let Some(obj) = parsed.as_object() else {
            return String::new();
        };
        if obj.is_empty() {
            return String::new();
        }

        if tool == "apply_scene_operations"
            && let Some(ops) = obj.get("operations").and_then(JsonValue::as_array)
        {
            let mut summary = format!(
                "{} {}",
                ops.len(),
                if ops.len() == 1 { "op" } else { "ops" }
            );
            if obj.get("dry_run").and_then(JsonValue::as_bool) == Some(true) {
                summary.push_str(" (dry_run)");
            }
            if !ops.is_empty() {
                summary.push_str(": ");
                let show = ops.len().min(4);
                for (i, item) in ops.iter().take(show).enumerate() {
                    if i > 0 {
                        summary.push_str(", ");
                    }
                    if let Some(op_name) = item.get("op").and_then(JsonValue::as_str) {
                        summary.push_str(op_name);
                    } else {
                        summary.push('?');
                    }
                }
                if ops.len() > show {
                    summary.push_str(", ...");
                }
            }
            return truncate_single_line(&summary, 140);
        }

        let compact = serde_json::to_string(&parsed).unwrap_or_default();
        truncate_single_line(&compact, 140)
    }
}

fn append_jsonl_row(path: &Path, entry: &ActivityEntry) {
    if let Some(parent) = path.parent()
        && fs::create_dir_all(parent).is_err()
    {
        return;
    }
    let mut row = json!({
        "seq": entry.seq,
        "time": entry.time,
        "client": entry.client,
        "tool": entry.tool,
        "args": entry.args_summary,
        "ok": entry.ok,
        "mutating": entry.mutating,
        "undo_depth_before": entry.undo_depth_before,
        "undo_depth_after": entry.undo_depth_after,
        "duration_ms": entry.duration_ms,
    });
    if let Some(diff) = &entry.diff_summary {
        row["diff"] = JsonValue::String(diff.clone());
    }
    if let Ok(mut file) = OpenOptions::new().create(true).append(true).open(path)
        && let Ok(line) = serde_json::to_string(&row)
    {
        let _ = writeln!(file, "{line}");
    }
}

fn truncate_single_line(text: &str, max_chars: usize) -> String {
    let mut out = String::with_capacity(text.len().min(max_chars + 3));
    let mut prev_space = false;
    let mut chars = 0usize;
    for mut ch in text.chars() {
        if ch == '\r' || ch == '\n' || ch == '\t' {
            ch = ' ';
        }
        if ch == ' ' {
            if prev_space || out.is_empty() {
                continue;
            }
            prev_space = true;
        } else {
            prev_space = false;
        }
        if chars >= max_chars {
            out.push_str("...");
            break;
        }
        out.push(ch);
        chars += 1;
    }
    while out.ends_with(' ') {
        out.pop();
    }
    out
}
