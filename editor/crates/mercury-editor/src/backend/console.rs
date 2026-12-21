// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Thread-safe ring-buffer Console backend with monotonic revisions,
//! non-reusable sequence cursors, script `file:line` extraction, filtering,
//! and subscriber/stream cursor support for GPUI and `mercury-rpc`.

use std::collections::VecDeque;
use std::sync::mpsc::{self, Receiver, SyncSender, TrySendError};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};

/// Default ring-buffer capacity matching C++ `Console::kMaxLines`.
pub const DEFAULT_MAX_LINES: usize = 5000;

/// Default per-subscriber bounded channel capacity.
const DEFAULT_SUBSCRIBER_CAPACITY: usize = 1024;

/// Severity level of a console line.
///
/// Ordered from lowest (`Trace`) to highest (`Error`) so `level >= min_level`
/// matches C++ `Console::ReadFrom` semantics.
#[derive(
    Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize,
)]
#[serde(rename_all = "lowercase")]
pub enum ConsoleLevel {
    Trace = 0,
    #[default]
    Info = 1,
    Warning = 2,
    Error = 3,
}

impl ConsoleLevel {
    /// Short spelling used by the GPUI Console panel (`"trace"`, `"info"`, `"warn"`, `"error"`).
    pub const fn as_ui_str(self) -> &'static str {
        match self {
            Self::Trace => "trace",
            Self::Info => "info",
            Self::Warning => "warn",
            Self::Error => "error",
        }
    }

    /// Canonical spelling used by `mercury-rpc` (`"trace"`, `"info"`, `"warning"`, `"error"`).
    pub const fn as_rpc_str(self) -> &'static str {
        match self {
            Self::Trace => "trace",
            Self::Info => "info",
            Self::Warning => "warning",
            Self::Error => "error",
        }
    }

    /// Parses a level name (case-insensitive, accepting both `"warn"` and `"warning"`).
    pub fn from_name(name: &str) -> Option<Self> {
        match name.trim().to_ascii_lowercase().as_str() {
            "trace" => Some(Self::Trace),
            "info" => Some(Self::Info),
            "warn" | "warning" => Some(Self::Warning),
            "error" => Some(Self::Error),
            _ => None,
        }
    }
}

/// Origin subsystem of a console line.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ConsoleSource {
    #[default]
    Editor,
    Build,
    Game,
    Lore,
    Git,
}

impl ConsoleSource {
    /// Canonical lowercase name matching C++ `SourceName` and `me_get_console_json`.
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Editor => "editor",
            Self::Build => "build",
            Self::Game => "game",
            Self::Lore => "lore",
            Self::Git => "git",
        }
    }

    /// Parses a source name (case-insensitive).
    pub fn from_name(name: &str) -> Option<Self> {
        match name.trim().to_ascii_lowercase().as_str() {
            "editor" => Some(Self::Editor),
            "build" => Some(Self::Build),
            "game" => Some(Self::Game),
            "lore" => Some(Self::Lore),
            "git" => Some(Self::Git),
            _ => None,
        }
    }
}

/// Project-relative script path and line/column extracted from a diagnostic line.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ScriptLocation {
    pub path: String,
    pub line: i32,
    pub column: i32,
}

/// A single log line held in the console buffer.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsoleLine {
    pub level: ConsoleLevel,
    pub source: ConsoleSource,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub category: Option<String>,
    pub text: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub script_location: Option<ScriptLocation>,
}

/// A sequenced console entry returned by cursor reads and stream subscriptions.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsoleEntry {
    pub seq: u64,
    pub line: ConsoleLine,
}

impl ConsoleEntry {
    /// Formats this entry to match `Mercury::rpc::ConsoleEntryToJson`.
    pub fn to_rpc_json(&self) -> JsonValue {
        let mut obj = json!({
            "seq": self.seq,
            "level": self.line.level.as_rpc_str(),
            "source": self.line.source.as_str(),
            "text": self.line.text,
        });
        if let Some(cat) = &self.line.category {
            obj["category"] = JsonValue::String(cat.clone());
        }
        if let Some(loc) = &self.line.script_location {
            obj["script_location"] = json!({
                "path": loc.path,
                "line": loc.line,
                "column": loc.column,
            });
        }
        obj
    }

    /// Formats this entry to match GPUI's `ffi::ConsoleEntry` UI model.
    pub fn to_ui_entry(&self) -> ConsoleUiEntry {
        ConsoleUiEntry {
            level: self.line.level.as_ui_str().to_owned(),
            source: self.line.source.as_str().to_owned(),
            text: self.line.text.clone(),
        }
    }
}

/// Flat JSON-compatible console item matching `ffi::ConsoleEntry` / `me_get_console_json`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsoleUiEntry {
    pub level: String,
    pub source: String,
    pub text: String,
}

/// Paginated cursor read response matching C++ `Console::Page`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsolePage {
    pub entries: Vec<ConsoleEntry>,
    /// Sequence number to pass as `cursor` on the next poll.
    pub next_cursor: u64,
    /// True if the caller's cursor predates the oldest line still buffered.
    pub dropped: bool,
    /// True if more matching lines exist beyond `limit`.
    pub truncated: bool,
}

impl ConsolePage {
    /// Formats this page to match `Mercury::rpc::ConsolePageToJson`.
    pub fn to_rpc_json(&self) -> JsonValue {
        json!({
            "entries": self.entries.iter().map(ConsoleEntry::to_rpc_json).collect::<Vec<_>>(),
            "next_cursor": self.next_cursor,
            "truncated": self.truncated,
            "dropped": self.dropped,
        })
    }
}

/// Snapshot of held line counts by severity plus the latest cursor.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsoleCounts {
    pub trace: usize,
    pub info: usize,
    pub warnings: usize,
    pub errors: usize,
    pub latest_cursor: u64,
}

/// Filtering criteria for querying console entries (used by UI and RPC).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConsoleFilter {
    pub show_trace: bool,
    pub show_info: bool,
    pub show_warning: bool,
    pub show_error: bool,
    pub show_editor: bool,
    pub show_build: bool,
    pub show_game: bool,
    pub show_vcs: bool,
    pub category: Option<String>,
    pub search_query: String,
}

impl Default for ConsoleFilter {
    fn default() -> Self {
        Self {
            show_trace: true,
            show_info: true,
            show_warning: true,
            show_error: true,
            show_editor: true,
            show_build: true,
            show_game: true,
            show_vcs: true,
            category: None,
            search_query: String::new(),
        }
    }
}

impl ConsoleFilter {
    /// Returns `true` when `line` satisfies every active filter predicate.
    pub fn matches(&self, line: &ConsoleLine) -> bool {
        let level_ok = match line.level {
            ConsoleLevel::Trace => self.show_trace,
            ConsoleLevel::Info => self.show_info,
            ConsoleLevel::Warning => self.show_warning,
            ConsoleLevel::Error => self.show_error,
        };
        if !level_ok {
            return false;
        }

        let source_ok = match line.source {
            ConsoleSource::Editor => self.show_editor,
            ConsoleSource::Build => self.show_build,
            ConsoleSource::Game => self.show_game,
            ConsoleSource::Lore | ConsoleSource::Git => self.show_vcs,
        };
        if !source_ok {
            return false;
        }

        if let Some(required_cat) = &self.category {
            match &line.category {
                Some(cat) if cat.eq_ignore_ascii_case(required_cat) => {}
                _ => return false,
            }
        }

        if !self.search_query.is_empty() {
            let needle = self.search_query.to_ascii_lowercase();
            let text_match = contains_ascii_case_insensitive(&line.text, &needle);
            let source_match = contains_ascii_case_insensitive(line.source.as_str(), &needle);
            let category_match = line
                .category
                .as_deref()
                .is_some_and(|c| contains_ascii_case_insensitive(c, &needle));
            if !text_match && !source_match && !category_match {
                return false;
            }
        }

        true
    }
}

struct SubscriberSlot {
    id: u64,
    min_level: ConsoleLevel,
    tx: SyncSender<ConsoleEntry>,
}

/// Optional callback invoked synchronously (outside the console mutex)
/// whenever a new line is appended, enabling trace-correlated warn/error
/// forwarding to opt-in Sentry Logs.
pub type LogListener = Arc<dyn Fn(&ConsoleLine) + Send + Sync>;

struct ConsoleInner {
    max_lines: usize,
    lines: VecDeque<ConsoleLine>,
    revision: u64,
    /// `lines[i]` has sequence number `next_seq - lines.len() + i`.
    next_seq: u64,
    next_subscriber_id: u64,
    subscribers: Vec<SubscriberSlot>,
    log_listener: Option<LogListener>,
}

struct ConsoleShared {
    inner: Mutex<ConsoleInner>,
    wakeup: Condvar,
}

/// Thread-safe, cheaply cloneable Console log buffer.
#[derive(Clone)]
pub struct Console {
    shared: Arc<ConsoleShared>,
}

impl Default for Console {
    fn default() -> Self {
        Self::new()
    }
}

impl std::fmt::Debug for Console {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        f.debug_struct("Console")
            .field("len", &guard.lines.len())
            .field("max_lines", &guard.max_lines)
            .field("revision", &guard.revision)
            .field("next_seq", &guard.next_seq)
            .finish()
    }
}

impl Console {
    /// Creates a console with the default capacity (`5000` lines).
    pub fn new() -> Self {
        Self::with_capacity(DEFAULT_MAX_LINES)
    }

    /// Creates a console holding at most `max_lines` entries (clamped to >= 1).
    pub fn with_capacity(max_lines: usize) -> Self {
        Self {
            shared: Arc::new(ConsoleShared {
                inner: Mutex::new(ConsoleInner {
                    max_lines: max_lines.max(1),
                    lines: VecDeque::new(),
                    revision: 0,
                    next_seq: 0,
                    next_subscriber_id: 1,
                    subscribers: Vec::new(),
                    log_listener: None,
                }),
                wakeup: Condvar::new(),
            }),
        }
    }

    /// Appends a line with the given severity and source, returning its sequence number.
    pub fn add(&self, level: ConsoleLevel, source: ConsoleSource, text: impl Into<String>) -> u64 {
        self.add_with_category(level, source, None, text)
    }

    /// Registers (or clears) a synchronous log listener invoked after each line
    /// is recorded (outside the console lock).
    pub fn set_log_listener(&self, listener: Option<LogListener>) {
        let mut guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard.log_listener = listener;
    }

    /// Appends a line with an optional category/subsystem tag, returning its sequence number.
    pub fn add_with_category(
        &self,
        level: ConsoleLevel,
        source: ConsoleSource,
        category: Option<String>,
        text: impl Into<String>,
    ) -> u64 {
        let text = text.into();
        let script_location = Self::find_script_location(&text);
        let line = ConsoleLine {
            level,
            source,
            category,
            text,
            script_location,
        };

        let (seq, listener) = {
            let mut guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
            let seq = guard.next_seq;
            guard.next_seq = guard.next_seq.saturating_add(1);
            guard.lines.push_back(line.clone());
            while guard.lines.len() > guard.max_lines {
                guard.lines.pop_front();
            }
            guard.revision = guard.revision.saturating_add(1);

            let entry = ConsoleEntry {
                seq,
                line: line.clone(),
            };
            guard.subscribers.retain(|sub| {
                if entry.line.level < sub.min_level {
                    return true;
                }
                match sub.tx.try_send(entry.clone()) {
                    Ok(()) | Err(TrySendError::Full(_)) => true,
                    Err(TrySendError::Disconnected(_)) => false,
                }
            });
            let listener = guard.log_listener.clone();
            self.shared.wakeup.notify_all();
            (seq, listener)
        };
        if let Some(cb) = listener {
            cb(&line);
        }
        seq
    }

    /// Guesses severity from process output text matching C++ `Console::AddProcessOutput`.
    pub fn add_process_output(&self, source: ConsoleSource, text: impl Into<String>) -> u64 {
        let text = text.into();
        let level = if contains_ascii_case_insensitive(&text, "error")
            || contains_ascii_case_insensitive(&text, "failed")
        {
            ConsoleLevel::Error
        } else if contains_ascii_case_insensitive(&text, "warn") {
            ConsoleLevel::Warning
        } else {
            ConsoleLevel::Info
        };
        self.add(level, source, text)
    }

    pub fn trace(&self, text: impl Into<String>) -> u64 {
        self.add(ConsoleLevel::Trace, ConsoleSource::Editor, text)
    }

    pub fn info(&self, text: impl Into<String>) -> u64 {
        self.add(ConsoleLevel::Info, ConsoleSource::Editor, text)
    }

    pub fn warn(&self, text: impl Into<String>) -> u64 {
        self.add(ConsoleLevel::Warning, ConsoleSource::Editor, text)
    }

    pub fn error(&self, text: impl Into<String>) -> u64 {
        self.add(ConsoleLevel::Error, ConsoleSource::Editor, text)
    }

    /// Clears all buffered lines while advancing `revision` and preserving `next_seq`.
    pub fn clear(&self) {
        let mut guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard.lines.clear();
        guard.revision = guard.revision.saturating_add(1);
        self.shared.wakeup.notify_all();
    }

    /// Returns a cloned snapshot of all currently buffered lines (oldest first).
    pub fn snapshot(&self) -> Vec<ConsoleLine> {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard.lines.iter().cloned().collect()
    }

    /// Returns all currently buffered lines paired with their monotonic sequence numbers.
    pub fn snapshot_entries(&self) -> Vec<ConsoleEntry> {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        let oldest = guard.next_seq - guard.lines.len() as u64;
        guard
            .lines
            .iter()
            .enumerate()
            .map(|(i, line)| ConsoleEntry {
                seq: oldest + i as u64,
                line: line.clone(),
            })
            .collect()
    }

    /// Returns entries formatted for the GPUI Console panel (`me_get_console_json` shape).
    pub fn snapshot_ui_entries(&self) -> Vec<ConsoleUiEntry> {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard
            .lines
            .iter()
            .map(|line| ConsoleUiEntry {
                level: line.level.as_ui_str().to_owned(),
                source: line.source.as_str().to_owned(),
                text: line.text.clone(),
            })
            .collect()
    }

    /// Returns buffered entries matching `filter`, oldest first.
    pub fn read_filtered(&self, filter: &ConsoleFilter) -> Vec<ConsoleEntry> {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        let oldest = guard.next_seq - guard.lines.len() as u64;
        guard
            .lines
            .iter()
            .enumerate()
            .filter(|(_, line)| filter.matches(line))
            .map(|(i, line)| ConsoleEntry {
                seq: oldest + i as u64,
                line: line.clone(),
            })
            .collect()
    }

    /// Monotonic revision counter incremented on every `add` or `clear`.
    pub fn revision(&self) -> u64 {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard.revision
    }

    /// Alias for `revision()` matching C++ `Console::GetVersion()`.
    pub fn version(&self) -> usize {
        self.revision() as usize
    }

    /// Sequence number the next appended line will receive.
    pub fn latest_cursor(&self) -> u64 {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard.next_seq
    }

    /// Cursor-paginated read matching C++ `Console::ReadFrom`.
    ///
    /// - When `cursor` is `None`: returns the newest `limit` entries with
    ///   `level >= min_level` in oldest-first order.
    /// - When `cursor` is `Some(c)`: returns up to `limit` entries with
    ///   `seq >= c` and `level >= min_level` in oldest-first order.
    pub fn read_from(
        &self,
        cursor: Option<u64>,
        min_level: ConsoleLevel,
        limit: usize,
    ) -> ConsolePage {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        let len = guard.lines.len();
        let oldest = guard.next_seq - len as u64;
        let seq_of = |idx: usize| oldest + idx as u64;
        let wanted = |line: &ConsoleLine| line.level >= min_level;

        let mut page = ConsolePage {
            entries: Vec::new(),
            next_cursor: guard.next_seq,
            dropped: false,
            truncated: false,
        };

        let Some(cursor) = cursor else {
            let mut from = len;
            let mut found = 0usize;
            while from > 0 && found < limit {
                from -= 1;
                if wanted(&guard.lines[from]) {
                    found += 1;
                }
            }
            for i in from..len {
                if wanted(&guard.lines[i]) {
                    page.entries.push(ConsoleEntry {
                        seq: seq_of(i),
                        line: guard.lines[i].clone(),
                    });
                }
            }
            for i in (0..from).rev() {
                if wanted(&guard.lines[i]) {
                    page.truncated = true;
                    break;
                }
            }
            return page;
        };

        page.dropped = cursor < oldest;
        let start = if cursor > oldest {
            (cursor - oldest).min(len as u64) as usize
        } else {
            0
        };
        for i in start..len {
            if !wanted(&guard.lines[i]) {
                continue;
            }
            if page.entries.len() >= limit {
                page.truncated = true;
                page.next_cursor = seq_of(i);
                break;
            }
            page.entries.push(ConsoleEntry {
                seq: seq_of(i),
                line: guard.lines[i].clone(),
            });
        }
        page
    }

    /// Counts currently held lines by severity along with `latest_cursor`.
    pub fn count_levels(&self) -> ConsoleCounts {
        let guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        let mut counts = ConsoleCounts {
            latest_cursor: guard.next_seq,
            ..Default::default()
        };
        for line in &guard.lines {
            match line.level {
                ConsoleLevel::Trace => counts.trace += 1,
                ConsoleLevel::Info => counts.info += 1,
                ConsoleLevel::Warning => counts.warnings += 1,
                ConsoleLevel::Error => counts.errors += 1,
            }
        }
        counts
    }

    /// Validates a requested cursor against `latest_cursor()` matching
    /// `Mercury::rpc::ParseConsoleCursor`.
    pub fn validate_cursor(&self, cursor: u64) -> Result<(), String> {
        let latest = self.latest_cursor();
        if cursor > latest {
            return Err(format!(
                "cursor {cursor} is ahead of the console (its latest cursor is {latest}); it \
                 probably came from an earlier editor session. Omit \"cursor\" to read the most \
                 recent entries"
            ));
        }
        Ok(())
    }

    /// Creates a push-based subscriber receiving all future entries with `level >= min_level`.
    pub fn subscribe(&self, min_level: ConsoleLevel) -> ConsoleSubscriber {
        self.subscribe_with_capacity(min_level, DEFAULT_SUBSCRIBER_CAPACITY)
    }

    /// Creates a push-based subscriber with a custom channel buffer size.
    pub fn subscribe_with_capacity(
        &self,
        min_level: ConsoleLevel,
        capacity: usize,
    ) -> ConsoleSubscriber {
        let (tx, rx) = mpsc::sync_channel(capacity.max(1));
        let mut guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        let id = guard.next_subscriber_id;
        guard.next_subscriber_id = guard.next_subscriber_id.saturating_add(1);
        guard.subscribers.push(SubscriberSlot { id, min_level, tx });
        ConsoleSubscriber {
            id,
            rx,
            shared: Arc::clone(&self.shared),
        }
    }

    /// Creates a pull/wait cursor stream starting at `cursor` (or the current head if `None`).
    ///
    /// Designed for `mercury-rpc` `StreamConsole` handlers that resume from a cursor
    /// and block/yield until new matching lines arrive.
    pub fn stream_from(&self, cursor: Option<u64>, min_level: ConsoleLevel) -> ConsoleCursorStream {
        let start = cursor.unwrap_or_else(|| self.latest_cursor());
        ConsoleCursorStream {
            console: self.clone(),
            cursor: start,
            min_level,
        }
    }

    /// Blocks until `latest_cursor() > cursor` or `timeout` elapses.
    ///
    /// Returns `true` if new lines arrived before the timeout.
    pub fn wait_for_cursor_advance(&self, cursor: u64, timeout: Duration) -> bool {
        let deadline = Instant::now() + timeout;
        let mut guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        while guard.next_seq <= cursor {
            let now = Instant::now();
            if now >= deadline {
                return false;
            }
            let remaining = deadline - now;
            let (new_guard, wait_res) = self
                .shared
                .wakeup
                .wait_timeout(guard, remaining)
                .unwrap_or_else(|e| e.into_inner());
            guard = new_guard;
            if wait_res.timed_out() && guard.next_seq <= cursor {
                return false;
            }
        }
        true
    }

    /// Extracts the project-relative script path referenced by a diagnostic line,
    /// matching C++ `Console::FindScriptFile`.
    pub fn find_script_file(text: &str) -> Option<String> {
        Self::find_script_location(text).map(|loc| loc.path)
    }

    /// Extracts a project-relative script `path`, `line`, and optional `column`
    /// from compiler or runtime diagnostics (e.g. `Source/ball.cc:42:5` or
    /// `src/ball.cc(42)`), matching C++ `Console::FindScriptLocation`.
    pub fn find_script_location(text: &str) -> Option<ScriptLocation> {
        const FOLDERS: &[&str] = &[
            "Source/",
            "Source\\",
            "Extensions/",
            "Extensions\\",
            "src/",
            "src\\",
            "system/",
            "system\\",
        ];
        const EXTS: &[&str] = &[".cc", ".cpp", ".h", ".hpp"];

        let bytes = text.as_bytes();
        let mut from = 0usize;
        while from < bytes.len() {
            let mut at = None;
            for folder in FOLDERS {
                if let Some(rel) = text[from..].find(folder) {
                    let pos = from + rel;
                    if at.is_none_or(|best| pos < best) {
                        at = Some(pos);
                    }
                }
            }
            let at = at?;
            from = at + 1;

            let mut end = None;
            for ext in EXTS {
                if let Some(rel) = text[at..].find(ext) {
                    let candidate = at + rel + ext.len();
                    if candidate < bytes.len()
                        && (bytes[candidate] == b':' || bytes[candidate] == b'(')
                        && end.is_none_or(|best| candidate < best)
                    {
                        end = Some(candidate);
                    }
                }
            }
            let Some(end) = end else {
                continue;
            };
            if end + 1 >= bytes.len() || !bytes[end + 1].is_ascii_digit() {
                continue;
            }

            let path = text[at..end].replace('\\', "/");
            let mut cursor = end + 1;
            let mut line: i32 = 0;
            while cursor < bytes.len() && bytes[cursor].is_ascii_digit() {
                line = line
                    .saturating_mul(10)
                    .saturating_add((bytes[cursor] - b'0') as i32);
                cursor += 1;
            }
            let mut column: i32 = 0;
            if cursor < bytes.len() && bytes[cursor] == b':' {
                cursor += 1;
                while cursor < bytes.len() && bytes[cursor].is_ascii_digit() {
                    column = column
                        .saturating_mul(10)
                        .saturating_add((bytes[cursor] - b'0') as i32);
                    cursor += 1;
                }
            }
            return Some(ScriptLocation { path, line, column });
        }
        None
    }
}

/// Push-based subscription handle to a [`Console`]. Unregisters automatically on drop.
pub struct ConsoleSubscriber {
    id: u64,
    rx: Receiver<ConsoleEntry>,
    shared: Arc<ConsoleShared>,
}

impl ConsoleSubscriber {
    pub fn try_recv(&self) -> Option<ConsoleEntry> {
        self.rx.try_recv().ok()
    }

    pub fn recv_timeout(&self, timeout: Duration) -> Option<ConsoleEntry> {
        self.rx.recv_timeout(timeout).ok()
    }

    pub fn drain(&self) -> Vec<ConsoleEntry> {
        let mut out = Vec::new();
        while let Ok(entry) = self.rx.try_recv() {
            out.push(entry);
        }
        out
    }
}

impl Drop for ConsoleSubscriber {
    fn drop(&mut self) {
        let mut guard = self.shared.inner.lock().unwrap_or_else(|e| e.into_inner());
        guard.subscribers.retain(|s| s.id != self.id);
    }
}

/// Cursor-based pull/wait stream over a [`Console`] (suitable for RPC `StreamConsole`).
pub struct ConsoleCursorStream {
    console: Console,
    cursor: u64,
    min_level: ConsoleLevel,
}

impl ConsoleCursorStream {
    pub fn cursor(&self) -> u64 {
        self.cursor
    }

    /// Reads the next batch of up to `limit` matching entries and advances the stream cursor.
    pub fn next_page(&mut self, limit: usize) -> ConsolePage {
        let page = self
            .console
            .read_from(Some(self.cursor), self.min_level, limit);
        self.cursor = page.next_cursor;
        page
    }

    /// Waits up to `timeout` for at least one matching entry after the current cursor,
    /// returning the next page if available (or an empty page on timeout).
    pub fn wait_next_page(&mut self, limit: usize, timeout: Duration) -> ConsolePage {
        let deadline = Instant::now() + timeout;
        loop {
            let page = self.next_page(limit);
            if !page.entries.is_empty() {
                return page;
            }
            let now = Instant::now();
            if now >= deadline {
                return page;
            }
            if !self
                .console
                .wait_for_cursor_advance(self.cursor, deadline - now)
            {
                return self.next_page(limit);
            }
        }
    }
}

fn contains_ascii_case_insensitive(haystack: &str, lowercase_needle: &str) -> bool {
    if lowercase_needle.is_empty() {
        return true;
    }
    let h = haystack.as_bytes();
    let n = lowercase_needle.as_bytes();
    if h.len() < n.len() {
        return false;
    }
    h.windows(n.len()).any(|w| {
        w.iter()
            .zip(n.iter())
            .all(|(&a, &b)| a.to_ascii_lowercase() == b)
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::thread;

    #[test]
    fn ring_buffer_evicts_oldest_and_keeps_monotonic_cursors() {
        let console = Console::with_capacity(3);
        assert_eq!(console.revision(), 0);
        assert_eq!(console.latest_cursor(), 0);

        for i in 0..5 {
            let seq = console.info(format!("line {i}"));
            assert_eq!(seq, i);
        }
        assert_eq!(console.revision(), 5);
        assert_eq!(console.latest_cursor(), 5);

        let entries = console.snapshot_entries();
        assert_eq!(entries.len(), 3);
        assert_eq!(entries[0].seq, 2);
        assert_eq!(entries[0].line.text, "line 2");
        assert_eq!(entries[2].seq, 4);
        assert_eq!(entries[2].line.text, "line 4");

        // Reading from evicted cursor 0 marks dropped=true and returns from seq 2.
        let page = console.read_from(Some(0), ConsoleLevel::Trace, 10);
        assert!(page.dropped);
        assert!(!page.truncated);
        assert_eq!(page.next_cursor, 5);
        assert_eq!(page.entries.len(), 3);
        assert_eq!(page.entries[0].seq, 2);
    }

    #[test]
    fn clear_preserves_monotonic_seq_and_bumps_revision() {
        let console = Console::new();
        assert_eq!(console.info("first"), 0);
        assert_eq!(console.warn("second"), 1);
        let rev_before = console.revision();

        console.clear();
        assert_eq!(console.revision(), rev_before + 1);
        assert_eq!(console.latest_cursor(), 2);
        assert!(console.snapshot().is_empty());

        assert_eq!(console.error("third"), 2);
        let page = console.read_from(Some(0), ConsoleLevel::Info, 10);
        assert!(page.dropped);
        assert_eq!(page.entries.len(), 1);
        assert_eq!(page.entries[0].seq, 2);
        assert_eq!(page.entries[0].line.text, "third");
    }

    #[test]
    fn read_from_tail_and_cursor_pagination_with_level_filter() {
        let console = Console::new();
        console.trace("t0");
        console.info("i1");
        console.warn("w2");
        console.info("i3");
        console.error("e4");
        console.warn("w5");

        // Tail read of at most 2 warnings/errors -> returns w5 and e4 in oldest-first order, truncated=true (w2 older).
        let tail = console.read_from(None, ConsoleLevel::Warning, 2);
        assert!(!tail.dropped);
        assert!(tail.truncated);
        assert_eq!(tail.next_cursor, 6);
        assert_eq!(tail.entries.len(), 2);
        assert_eq!(tail.entries[0].seq, 4);
        assert_eq!(tail.entries[1].seq, 5);

        // Cursor read from 0, limit 2 warnings/errors -> returns w2 (seq 2) and e4 (seq 4), next_cursor=5, truncated=true.
        let page1 = console.read_from(Some(0), ConsoleLevel::Warning, 2);
        assert!(!page1.dropped);
        assert!(page1.truncated);
        assert_eq!(page1.next_cursor, 5);
        assert_eq!(page1.entries.len(), 2);
        assert_eq!(page1.entries[0].seq, 2);
        assert_eq!(page1.entries[1].seq, 4);

        let page2 = console.read_from(Some(page1.next_cursor), ConsoleLevel::Warning, 2);
        assert!(!page2.dropped);
        assert!(!page2.truncated);
        assert_eq!(page2.next_cursor, 6);
        assert_eq!(page2.entries.len(), 1);
        assert_eq!(page2.entries[0].seq, 5);

        assert!(console.validate_cursor(6).is_ok());
        assert!(console.validate_cursor(7).is_err());
    }

    #[test]
    fn process_output_classifies_severity_case_insensitively() {
        let console = Console::new();
        console.add_process_output(ConsoleSource::Build, "Compiling Source/player.cc");
        console.add_process_output(ConsoleSource::Build, "WARNING: unused variable");
        console.add_process_output(ConsoleSource::Build, "Fatal ERROR: missing semicolon");
        console.add_process_output(ConsoleSource::Git, "Push FAILED with exit code 1");

        let lines = console.snapshot();
        assert_eq!(lines[0].level, ConsoleLevel::Info);
        assert_eq!(lines[1].level, ConsoleLevel::Warning);
        assert_eq!(lines[2].level, ConsoleLevel::Error);
        assert_eq!(lines[3].level, ConsoleLevel::Error);

        let counts = console.count_levels();
        assert_eq!(counts.info, 1);
        assert_eq!(counts.warnings, 1);
        assert_eq!(counts.errors, 2);
        assert_eq!(counts.latest_cursor, 4);
    }

    #[test]
    fn script_location_extracts_path_line_and_column() {
        let clang = "/Users/dev/game/Source/ball.cc:42:15: error: undeclared identifier";
        let loc = Console::find_script_location(clang).expect("should parse clang diagnostic");
        assert_eq!(
            loc,
            ScriptLocation {
                path: "Source/ball.cc".to_owned(),
                line: 42,
                column: 15,
            }
        );
        assert_eq!(
            Console::find_script_file(clang).as_deref(),
            Some("Source/ball.cc")
        );

        let msvc = r"C:\proj\Extensions\tool.hpp(108): warning C4100";
        let loc2 = Console::find_script_location(msvc).expect("should parse msvc diagnostic");
        assert_eq!(
            loc2,
            ScriptLocation {
                path: "Extensions/tool.hpp".to_owned(),
                line: 108,
                column: 0,
            }
        );

        let legacy = "system/editor_ext.cpp:7: error";
        let loc3 = Console::find_script_location(legacy).expect("should parse legacy path");
        assert_eq!(loc3.path, "system/editor_ext.cpp");
        assert_eq!(loc3.line, 7);
        assert_eq!(loc3.column, 0);

        assert!(Console::find_script_location("plain log line without file").is_none());
        assert!(Console::find_script_location("Source/ball.cc:not_a_number").is_none());
    }

    #[test]
    fn filter_matches_level_source_category_and_search_query() {
        let console = Console::new();
        console.add_with_category(
            ConsoleLevel::Info,
            ConsoleSource::Editor,
            Some("physics".to_owned()),
            "Jolt initialized",
        );
        console.add_with_category(
            ConsoleLevel::Warning,
            ConsoleSource::Git,
            Some("vcs".to_owned()),
            "Detached HEAD",
        );
        console.add(ConsoleLevel::Error, ConsoleSource::Game, "Crash in AI");

        let filter = ConsoleFilter {
            show_info: false,
            show_game: false,
            ..Default::default()
        };
        let res = console.read_filtered(&filter);
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].line.text, "Detached HEAD");

        let cat_filter = ConsoleFilter {
            category: Some("PHYSICS".to_owned()),
            ..Default::default()
        };
        let cat_res = console.read_filtered(&cat_filter);
        assert_eq!(cat_res.len(), 1);
        assert_eq!(cat_res[0].line.text, "Jolt initialized");

        let search_filter = ConsoleFilter {
            search_query: "detached".to_owned(),
            ..Default::default()
        };
        assert_eq!(console.read_filtered(&search_filter).len(), 1);
    }

    #[test]
    fn subscriber_and_cursor_stream_receive_live_updates_across_threads() {
        let console = Console::new();
        let sub = console.subscribe(ConsoleLevel::Warning);
        let mut stream = console.stream_from(Some(0), ConsoleLevel::Info);

        let producer = console.clone();
        let handle = thread::spawn(move || {
            thread::sleep(Duration::from_millis(15));
            producer.info("hello from thread");
            producer.error("boom from thread");
        });

        let page = stream.wait_next_page(10, Duration::from_secs(2));
        assert!(!page.entries.is_empty());
        handle.join().unwrap();

        let remaining = stream.next_page(10);
        let total = page.entries.len() + remaining.entries.len();
        assert_eq!(total, 2);
        assert_eq!(stream.cursor(), 2);

        // Subscriber filtered for >= Warning only received the error entry.
        let sub_entry = sub
            .recv_timeout(Duration::from_secs(1))
            .expect("subscriber should receive error");
        assert_eq!(sub_entry.line.level, ConsoleLevel::Error);
        assert_eq!(sub_entry.line.text, "boom from thread");
        assert!(sub.try_recv().is_none());
    }

    #[test]
    fn rpc_and_ui_json_shapes_match_existing_contracts() {
        let console = Console::new();
        console.warn("Source/player.cc:12:4: unused var");

        let ui = console.snapshot_ui_entries();
        assert_eq!(ui.len(), 1);
        assert_eq!(ui[0].level, "warn");
        assert_eq!(ui[0].source, "editor");

        let page = console.read_from(Some(0), ConsoleLevel::Info, 10);
        let rpc = page.to_rpc_json();
        assert_eq!(rpc["next_cursor"], 1);
        assert_eq!(rpc["truncated"], false);
        assert_eq!(rpc["dropped"], false);
        assert_eq!(rpc["entries"][0]["level"], "warning");
        assert_eq!(rpc["entries"][0]["source"], "editor");
        assert_eq!(
            rpc["entries"][0]["script_location"]["path"],
            "Source/player.cc"
        );
        assert_eq!(rpc["entries"][0]["script_location"]["line"], 12);
    }
}
