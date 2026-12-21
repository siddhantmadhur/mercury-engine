// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Play-in-editor session management, incremental asset cooking & hot-reload watcher,
//! log cursor buffer (`StreamPlayLogs`), and full Play / Hot-Reload / Live-Override /
//! Headless-Simulation control protocol.
//!
//! Mirrors C++ `editor/play_session.{h,cc}`, `editor/rpc/tools/play.cc`,
//! `editor/rpc/tools/hot_reload.cc`, and `editor/rpc/tools/simulation_m6.cc`.

use std::collections::{BTreeMap, VecDeque};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use mercury_cook::{CookOptions, CookReport, TargetProfile, cook_project_dir, watch_project_dir};
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};

use crate::cmake_build::{self, ManagedProcess};
use crate::fs_util::{
    bundle_resources_dir, ensure_project_build_dir, ensure_project_cache_dir,
    ensure_project_cache_subdir, executable_dir, is_on_path, write_file_atomic,
};
use crate::project::{AssetCopySpec, ProjectFile, is_res_path};
use crate::scaffold::{ensure_project_cmake_lists, refresh_project_compile_commands};
use crate::trust::ProjectTrust;

// ---------------------------------------------------------------------------
// Play / Build Console Log Buffer (with monotonic seq cursor for StreamPlayLogs)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum LogLevel {
    Info,
    Warning,
    Error,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum LogSource {
    Editor,
    Build,
    Game,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct LogEntry {
    pub seq: u64,
    pub level: LogLevel,
    pub source: LogSource,
    pub text: String,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct LogPage {
    pub entries: Vec<LogEntry>,
    pub dropped: u64,
    pub truncated: bool,
    pub next_cursor: u64,
}

const DEFAULT_LOG_CAPACITY: usize = 10_000;

/// Thread-safe ring buffer of editor/build/game log entries with monotonic `seq` cursors
/// matching `Console::ReadFrom` and `StreamPlayLogs`.
#[derive(Debug, Clone)]
pub struct PlayLogBuffer {
    inner: Arc<Mutex<LogBufferInner>>,
}

#[derive(Debug)]
struct LogBufferInner {
    entries: VecDeque<LogEntry>,
    next_seq: u64,
    capacity: usize,
}

impl Default for PlayLogBuffer {
    fn default() -> Self {
        Self::with_capacity(DEFAULT_LOG_CAPACITY)
    }
}

impl PlayLogBuffer {
    pub fn with_capacity(capacity: usize) -> Self {
        Self {
            inner: Arc::new(Mutex::new(LogBufferInner {
                entries: VecDeque::new(),
                next_seq: 1,
                capacity: capacity.max(64),
            })),
        }
    }

    pub fn add(&self, level: LogLevel, source: LogSource, text: impl Into<String>) -> u64 {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let seq = g.next_seq;
        g.next_seq += 1;
        g.entries.push_back(LogEntry {
            seq,
            level,
            source,
            text: text.into(),
        });
        while g.entries.len() > g.capacity {
            g.entries.pop_front();
        }
        seq
    }

    pub fn info(&self, source: LogSource, text: impl Into<String>) -> u64 {
        self.add(LogLevel::Info, source, text)
    }

    pub fn warn(&self, source: LogSource, text: impl Into<String>) -> u64 {
        self.add(LogLevel::Warning, source, text)
    }

    pub fn error(&self, source: LogSource, text: impl Into<String>) -> u64 {
        self.add(LogLevel::Error, source, text)
    }

    pub fn add_process_output(&self, source: LogSource, line: String) -> u64 {
        let lower = line.to_ascii_lowercase();
        let level = if lower.contains("error:")
            || lower.contains("fatal:")
            || lower.starts_with("[error]")
            || lower.contains(" [error]")
        {
            LogLevel::Error
        } else if lower.contains("warning:")
            || lower.starts_with("[warn]")
            || lower.contains(" [warn]")
        {
            LogLevel::Warning
        } else {
            LogLevel::Info
        };
        self.add(level, source, line)
    }

    /// Returns the next sequence number that will be assigned (cursor for tailing new logs).
    pub fn latest_cursor(&self) -> u64 {
        self.inner
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .next_seq
    }

    /// Reads play (`Build` + `Game`) logs matching optional `cursor`, `levels`, and `limit`
    /// (matches `play_logs` and `StreamPlayLogs` cursor semantics).
    pub fn read_play_logs(
        &self,
        cursor: Option<u64>,
        levels: Option<&[LogLevel]>,
        limit: usize,
    ) -> LogPage {
        let limit = limit.clamp(1, 1000);
        let g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let earliest_seq = g.entries.front().map(|e| e.seq).unwrap_or(g.next_seq);
        let dropped = cursor
            .filter(|&c| c > 0 && c < earliest_seq)
            .map(|c| earliest_seq - c)
            .unwrap_or(0);

        let mut matches: Vec<LogEntry> = g
            .entries
            .iter()
            .filter(|e| {
                if !matches!(e.source, LogSource::Build | LogSource::Game) {
                    return false;
                }
                if let Some(c) = cursor
                    && e.seq < c
                {
                    return false;
                }
                if let Some(want) = levels
                    && !want.contains(&e.level)
                {
                    return false;
                }
                true
            })
            .cloned()
            .collect();

        let mut page = LogPage {
            entries: Vec::new(),
            dropped,
            truncated: false,
            next_cursor: g.next_seq,
        };
        if cursor.is_some() {
            if matches.len() > limit {
                matches.truncate(limit);
                page.truncated = true;
            }
            if let Some(last) = matches.last() {
                page.next_cursor = last.seq + 1;
            }
            page.entries = matches;
        } else {
            let first = matches.len().saturating_sub(limit);
            page.truncated = first > 0;
            page.entries = matches.split_off(first);
        }
        page
    }

    pub fn snapshot(&self) -> Vec<LogEntry> {
        self.inner
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .entries
            .iter()
            .cloned()
            .collect()
    }
}

// ---------------------------------------------------------------------------
// PlaySession State & Request Types
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum BuildStage {
    PreBuild,
    CmakeConfigure,
    Compile,
    Link,
    Cook,
    SchemaDump,
    Launch,
}

impl BuildStage {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::PreBuild => "pre_build",
            Self::CmakeConfigure => "cmake_configure",
            Self::Compile => "compile",
            Self::Link => "link",
            Self::Cook => "cook",
            Self::SchemaDump => "schema_dump",
            Self::Launch => "launch",
        }
    }
}

/// Classifies a failed CMake/Ninja build step as `BuildStage::Link` or `BuildStage::Compile`
/// based on compiler/linker diagnostic lines.
pub fn classify_build_failure_stage(lines: &[String]) -> BuildStage {
    let mut saw_linking_step = false;
    for line in lines {
        let lower = line.to_ascii_lowercase();
        if lower.contains("linking cxx") || lower.contains("linking c ") {
            saw_linking_step = true;
        }
        if lower.contains("undefined symbols for architecture")
            || lower.contains("undefined reference to")
            || lower.contains("linker command failed")
            || lower.contains("collect2: error: ld")
            || lower.contains("ld: ")
            || lower.contains("ld.lld:")
            || lower.contains("lld-link:")
            || lower.contains("cannot find -l")
            || lower.contains("library not found for -l")
            || lower.contains("lnk2019")
            || lower.contains("lnk2001")
            || lower.contains("lnk1120")
            || lower.contains("fatal error lnk")
        {
            return BuildStage::Link;
        }
    }
    if saw_linking_step {
        // Check if any compile error appeared; if not, failure happened during linking.
        let saw_compile_error = lines.iter().any(|line| {
            let lower = line.to_ascii_lowercase();
            lower.contains("error: ")
                && (lower.contains(".cc:")
                    || lower.contains(".cpp:")
                    || lower.contains(".h:")
                    || lower.contains(".hpp:")
                    || lower.contains("error c"))
        });
        if !saw_compile_error {
            return BuildStage::Link;
        }
    }
    BuildStage::Compile
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum PlayState {
    Idle,
    PreBuild,
    Cooking,
    Building,
    DumpingSchema,
    Running,
}

impl PlayState {
    /// Coarse RPC state string (`idle`, `building`, `running`) matching `play_status`.
    pub const fn rpc_state_name(self) -> &'static str {
        match self {
            Self::Idle => "idle",
            Self::PreBuild | Self::Cooking | Self::Building | Self::DumpingSchema => "building",
            Self::Running => "running",
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct PlayStartOptions {
    pub map: String,
    pub start_paused: bool,
    pub ignore_user_input: bool,
    pub extra_env: Vec<String>,
    /// When true (default), runs incremental `mercury_cook::cook_project_dir` before starting.
    pub cook_before_play: bool,
    /// When true (default), watches project source files during Play to re-cook and hot-reload.
    pub watch_hot_reload: bool,
    /// When true, skips `[build.props] pre_build_commands`.
    pub skip_pre_build: bool,
    /// Whether `play_start` RPC waits until Play reaches `Running` (or fails).
    /// When `None`, defaults to `start_paused`.
    pub wait: Option<bool>,
    /// Maximum wait timeout in seconds when waiting (defaults to 120).
    pub timeout_s: Option<u64>,
}

impl PlayStartOptions {
    pub const DEFAULT_WAIT_TIMEOUT_SECS: u64 = 120;

    pub fn for_map(map: impl Into<String>) -> Self {
        Self {
            map: map.into(),
            start_paused: false,
            ignore_user_input: false,
            extra_env: Vec::new(),
            cook_before_play: true,
            watch_hot_reload: true,
            skip_pre_build: false,
            wait: None,
            timeout_s: None,
        }
    }

    /// Resolves whether `play_start` should wait for Play to reach `Running` (defaults to `start_paused`).
    pub const fn effective_wait(&self) -> bool {
        match self.wait {
            Some(v) => v,
            None => self.start_paused,
        }
    }

    /// Resolves the wait timeout duration (defaults to 120s, minimum 1s).
    pub fn effective_timeout(&self) -> Duration {
        Duration::from_secs(
            self.timeout_s
                .unwrap_or(Self::DEFAULT_WAIT_TIMEOUT_SECS)
                .max(1),
        )
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PlayStepRequest {
    #[serde(default)]
    pub inputs: Vec<String>,
    #[serde(default = "default_one_u32")]
    pub frames: u32,
    #[serde(default = "default_sixty_u32")]
    pub fixed_fps: u32,
    #[serde(default = "default_true")]
    pub spread_look: bool,
    #[serde(default = "default_true")]
    pub wait_map: bool,
    #[serde(default = "default_true")]
    pub pause_after: bool,
    #[serde(default = "default_true")]
    pub ignore_user_input: bool,
    #[serde(default = "default_true")]
    pub capture: bool,
    #[serde(default = "default_capture_w")]
    pub width: u32,
    #[serde(default = "default_capture_h")]
    pub height: u32,
    #[serde(default)]
    pub dump_nodes: Option<Vec<String>>,
}

fn default_one_u32() -> u32 {
    1
}
fn default_sixty_u32() -> u32 {
    60
}
fn default_true() -> bool {
    true
}
fn default_capture_w() -> u32 {
    640
}
fn default_capture_h() -> u32 {
    360
}

impl Default for PlayStepRequest {
    fn default() -> Self {
        Self {
            inputs: Vec::new(),
            frames: 1,
            fixed_fps: 60,
            spread_look: true,
            wait_map: true,
            pause_after: true,
            ignore_user_input: true,
            capture: true,
            width: 640,
            height: 360,
            dump_nodes: None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PlayRecordRequest {
    pub fps: u32,
    pub width: u32,
    pub height: u32,
    pub frames: u32,
}

impl Default for PlayRecordRequest {
    fn default() -> Self {
        Self {
            fps: 30,
            width: 640,
            height: 360,
            frames: 90,
        }
    }
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct HotReloadScriptRequest {
    pub dylib: Option<String>,
    pub build_command: Option<Vec<String>>,
    pub working_dir: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum LiveOverridesAction {
    List,
    RevertNode {
        node: String,
        component: String,
        field: String,
    },
    RevertMaterial {
        path: String,
        field: String,
    },
    RevertAll,
    Commit {
        persist_materials: bool,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct InspectRuntimeEntityRequest {
    pub map: String,
    pub frames: u32,
    pub dump_frames: Vec<u32>,
    pub nodes: Vec<String>,
    pub input_lines: Vec<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AssertionSpec {
    pub at_frame: u32,
    pub node: String,
    #[serde(default)]
    pub component: String,
    #[serde(default)]
    pub field: String,
    pub op: String,
    #[serde(default)]
    pub expected: JsonValue,
    #[serde(default = "default_tolerance")]
    pub tolerance: f64,
}

fn default_tolerance() -> f64 {
    1e-3
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TestGameplayRequest {
    pub map: String,
    pub frames: u32,
    pub input_lines: Vec<String>,
    pub dump_frames: Vec<u32>,
    pub capture_frames: Vec<u32>,
    pub assertions: Vec<AssertionSpec>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ProfileSimRequest {
    pub map: String,
    pub warmup_frames: u32,
    pub frames: u32,
    pub fixed_dt: bool,
}

static IPC_STAMP_COUNTER: AtomicU64 = AtomicU64::new(1);

fn unique_ipc_stamp() -> String {
    let n = IPC_STAMP_COUNTER.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    format!("{pid}_{n}")
}

/// Validates one live input command line for `play_input` / `play_step`
/// (mirrors C++ `InputScript::ValidateLiveCommand(line, allow_control=false)`).
pub fn validate_live_input_line(line: &str) -> Result<(), String> {
    if line.contains('\n') || line.contains('\r') || line.contains('\0') {
        return Err("input lines must be single-line commands".to_string());
    }
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return Err("input lines must not be empty".to_string());
    }
    let cmd = trimmed.split_whitespace().next().unwrap_or_default();
    const ALLOWED: &[&str] = &[
        "press",
        "release",
        "tap",
        "hold",
        "mouse",
        "move",
        "click",
        "look",
        "scroll",
        "type",
        "pad",
        "release_all",
        "wait",
    ];
    if !ALLOWED.contains(&cmd) {
        return Err(format!(
            "input command \"{cmd}\" is not allowed; use press, release, tap, hold, mouse, move, click, look, scroll, type, pad, release_all or wait"
        ));
    }
    Ok(())
}

/// Resolves dotted/indexed JSON paths such as `"position.x"`, `"position[1]"`, or `"score"`
/// (mirrors C++ `ResolveJsonPath` in `simulation_m6.cc`).
pub fn resolve_json_path<'a>(root: &'a JsonValue, path: &str) -> Option<&'a JsonValue> {
    let mut cur = root;
    for seg in path.split('.') {
        if seg.is_empty() {
            continue;
        }
        let (key, index) = if let Some(lb) = seg.find('[')
            && seg.ends_with(']')
        {
            let idx = seg[lb + 1..seg.len() - 1].parse::<usize>().ok()?;
            (&seg[..lb], Some(idx))
        } else {
            (seg, None)
        };

        if !key.is_empty() {
            if let Some(arr) = cur.as_array() {
                let axis = match key {
                    "x" | "r" => 0,
                    "y" | "g" => 1,
                    "z" | "b" => 2,
                    "w" | "a" => 3,
                    _ => return None,
                };
                cur = arr.get(axis)?;
            } else if let Some(obj) = cur.as_object() {
                cur = obj.get(key)?;
            } else {
                return None;
            }
        }
        if let Some(idx) = index {
            cur = cur.as_array()?.get(idx)?;
        }
    }
    Some(cur)
}

fn find_dumped_node<'a>(dump: &'a JsonValue, query: &str) -> Option<&'a JsonValue> {
    let nodes = dump.get("nodes")?.as_array()?;
    let suffix = format!("/{query}");
    for n in nodes {
        let p = n.get("path").and_then(JsonValue::as_str).unwrap_or("");
        let name = n.get("name").and_then(JsonValue::as_str).unwrap_or("");
        if p == query || name == query || (p.len() > query.len() && p.ends_with(&suffix)) {
            return Some(n);
        }
    }
    None
}

/// Evaluates one `test_gameplay` assertion against recorded runtime frame dumps.
pub fn evaluate_assertion(spec: &AssertionSpec, dumps: &BTreeMap<u32, JsonValue>) -> JsonValue {
    let mut res = json!({
        "at_frame": spec.at_frame,
        "node": spec.node,
        "component": spec.component,
        "field": spec.field,
        "op": spec.op,
        "expected": spec.expected,
        "passed": false,
    });
    let Some(dump) = dumps.get(&spec.at_frame) else {
        res["reason"] = json!(format!("no runtime dump recorded at frame {}", spec.at_frame));
        return res;
    };
    let node_j = find_dumped_node(dump, &spec.node);
    if spec.op == "exists" && spec.component.is_empty() && spec.field.is_empty() {
        res["passed"] = json!(node_j.is_some());
        res["actual"] = json!(node_j.is_some());
        return res;
    }
    if spec.op == "not_exists" && spec.component.is_empty() && spec.field.is_empty() {
        res["passed"] = json!(node_j.is_none());
        res["actual"] = json!(node_j.is_some());
        return res;
    }
    let Some(node_j) = node_j else {
        res["reason"] = json!(format!(
            "node '{}' not found in dump at frame {}",
            spec.node, spec.at_frame
        ));
        return res;
    };

    let mut target_val = node_j;
    if !spec.component.is_empty() {
        let mut comp_j: Option<&JsonValue> = None;
        if (spec.component == "Transform" || spec.component == "transform")
            && let Some(tr) = node_j.get("transform")
        {
            comp_j = Some(tr);
        } else if let Some(comps) = node_j.get("components") {
            if let Some(obj) = comps.as_object() {
                comp_j = obj.get(&spec.component);
            } else if let Some(arr) = comps.as_array() {
                for c in arr {
                    if c.get("type").and_then(JsonValue::as_str) == Some(spec.component.as_str()) {
                        comp_j = Some(
                            c.get("fields")
                                .or_else(|| c.get("props"))
                                .unwrap_or(c),
                        );
                        break;
                    }
                }
            }
        }
        if spec.op == "exists" && spec.field.is_empty() {
            res["passed"] = json!(comp_j.is_some());
            res["actual"] = json!(comp_j.is_some());
            return res;
        }
        if spec.op == "not_exists" && spec.field.is_empty() {
            res["passed"] = json!(comp_j.is_none());
            res["actual"] = json!(comp_j.is_some());
            return res;
        }
        let Some(c) = comp_j else {
            res["reason"] = json!(format!(
                "component '{}' not found on node '{}'",
                spec.component, spec.node
            ));
            return res;
        };
        target_val = c;
    }

    if !spec.field.is_empty() {
        let resolved = resolve_json_path(target_val, &spec.field);
        if spec.op == "exists" {
            res["passed"] = json!(resolved.is_some());
            res["actual"] = json!(resolved.is_some());
            return res;
        }
        if spec.op == "not_exists" {
            res["passed"] = json!(resolved.is_none());
            res["actual"] = json!(resolved.is_some());
            return res;
        }
        let Some(v) = resolved else {
            res["reason"] = json!(format!("field '{}' not found", spec.field));
            return res;
        };
        target_val = v;
    }

    res["actual"] = target_val.clone();
    match spec.op.as_str() {
        "eq" => res["passed"] = json!(target_val == &spec.expected),
        "ne" => res["passed"] = json!(target_val != &spec.expected),
        "gt" | "gte" | "lt" | "lte" | "approx" => {
            let (Some(a), Some(e)) = (target_val.as_f64(), spec.expected.as_f64()) else {
                res["reason"] = json!("numeric comparison requires numeric actual and expected");
                return res;
            };
            let ok = match spec.op.as_str() {
                "gt" => a > e,
                "gte" => a >= e,
                "lt" => a < e,
                "lte" => a <= e,
                "approx" => (a - e).abs() <= spec.tolerance,
                _ => false,
            };
            res["passed"] = json!(ok);
        }
        "contains" => {
            if let (Some(a), Some(e)) = (target_val.as_str(), spec.expected.as_str()) {
                res["passed"] = json!(a.contains(e));
            } else if let Some(arr) = target_val.as_array() {
                res["passed"] = json!(arr.contains(&spec.expected));
            } else {
                res["reason"] = json!("contains requires string or array actual value");
            }
        }
        other => {
            res["reason"] = json!(format!("unknown assertion operator '{other}'"));
        }
    }
    res
}

// ---------------------------------------------------------------------------
// PlaySession
// ---------------------------------------------------------------------------

/// Pending file-based IPC request dispatched to a running Play game process so callers
/// can drop external mutexes while polling for the response artifact on disk.
#[derive(Debug, Clone)]
pub struct PendingPlayIpc {
    pub req_abs: Option<PathBuf>,
    pub res_abs: PathBuf,
    pub res_rel: String,
    pub timeout: Duration,
    pub what: &'static str,
}

/// Prepared headless `inspect_runtime_entity` invocation (script written, dump paths assigned)
/// so callers can instrument each stage and run without holding editor locks.
#[derive(Debug, Clone)]
pub struct PreparedInspectRun {
    pub script_path: PathBuf,
    pub dump_paths: Vec<(u32, PathBuf)>,
    pub args: Vec<String>,
    pub env: Vec<String>,
    pub project_root: PathBuf,
    pub frames: u32,
}

/// Drives incremental cooking, CMake configure/build, schema dump, Play launch,
/// hot-reload file watching, and live IPC control for a Mercury project.
pub struct PlaySession {
    console: PlayLogBuffer,
    process: Option<ManagedProcess>,
    source: LogSource,
    state: PlayState,
    run_after_build: bool,
    schema_updated: bool,
    last_build_succeeded: bool,
    last_error: Option<String>,
    last_failed_stage: Option<BuildStage>,
    last_incremental: bool,
    project_root: PathBuf,
    project_file: PathBuf,
    schema_path: PathBuf,
    working_dir: PathBuf,
    cmake_dir: PathBuf,
    build_dir: PathBuf,
    status_path: PathBuf,
    map: String,
    build_target: String,
    native: bool,
    start_paused: bool,
    ignore_user_input: bool,
    extra_env: Vec<String>,
    watch_hot_reload: bool,
    skip_pre_build: bool,
    cook_before_play: bool,
    pending_pre_build: VecDeque<Vec<String>>,
    extra_asset_copies: Vec<AssetCopySpec>,
    build_output_lines: Vec<String>,
    show_metal_hud: bool,
    crash_reports_enabled: bool,
    built_this_session: bool,
    configuring: bool,
    holds_build_lock: bool,
    schema_deadline: Option<Instant>,
    cook_rx: Option<mpsc::Receiver<Result<CookReport, String>>>,
    cook_cancel: Option<Arc<AtomicBool>>,
    watcher_stop: Option<Arc<AtomicBool>>,
    watcher_handle: Option<JoinHandle<()>>,
    pending_reloads: Arc<Mutex<Vec<String>>>,
}

impl Default for PlaySession {
    fn default() -> Self {
        Self::new(PlayLogBuffer::default())
    }
}

impl PlaySession {
    pub fn new(console: PlayLogBuffer) -> Self {
        Self {
            console,
            process: None,
            source: LogSource::Build,
            state: PlayState::Idle,
            run_after_build: false,
            schema_updated: false,
            last_build_succeeded: false,
            last_error: None,
            last_failed_stage: None,
            last_incremental: false,
            project_root: PathBuf::new(),
            project_file: PathBuf::new(),
            schema_path: PathBuf::new(),
            working_dir: PathBuf::new(),
            cmake_dir: PathBuf::new(),
            build_dir: PathBuf::new(),
            status_path: PathBuf::new(),
            map: String::new(),
            build_target: String::new(),
            native: false,
            start_paused: false,
            ignore_user_input: false,
            extra_env: Vec::new(),
            watch_hot_reload: true,
            skip_pre_build: false,
            cook_before_play: true,
            pending_pre_build: VecDeque::new(),
            extra_asset_copies: Vec::new(),
            build_output_lines: Vec::new(),
            show_metal_hud: false,
            crash_reports_enabled: false,
            built_this_session: false,
            configuring: false,
            holds_build_lock: false,
            schema_deadline: None,
            cook_rx: None,
            cook_cancel: None,
            watcher_stop: None,
            watcher_handle: None,
            pending_reloads: Arc::new(Mutex::new(Vec::new())),
        }
    }

    pub fn console(&self) -> &PlayLogBuffer {
        &self.console
    }

    pub fn state(&self) -> PlayState {
        self.state
    }

    pub fn is_busy(&self) -> bool {
        self.state != PlayState::Idle
    }

    pub fn is_running(&self) -> bool {
        self.state == PlayState::Running
    }

    pub fn last_build_succeeded(&self) -> bool {
        self.last_build_succeeded
    }

    pub fn last_error(&self) -> Option<&str> {
        self.last_error.as_deref()
    }

    pub fn last_failed_stage(&self) -> Option<BuildStage> {
        self.last_failed_stage
    }

    pub fn last_incremental(&self) -> bool {
        self.last_incremental
    }

    pub fn status_path(&self) -> &Path {
        &self.status_path
    }

    pub fn map(&self) -> &str {
        &self.map
    }

    pub fn take_schema_updated(&mut self) -> bool {
        let was = self.schema_updated;
        self.schema_updated = false;
        was
    }

    /// Returns `<project>/.mercury/scripts.mschema` if `.mercury` is a valid real directory.
    pub fn schema_path(project: &ProjectFile) -> Option<PathBuf> {
        let cache = project.ensure_cache_dir().ok()?;
        Some(cache.join("scripts.mschema"))
    }

    fn find_engine_tool(env_var: &str, stem: &str) -> Option<PathBuf> {
        #[cfg(windows)]
        let file = format!("{stem}.exe");
        #[cfg(not(windows))]
        let file = stem.to_string();

        if let Ok(override_path) = std::env::var(env_var)
            && !override_path.is_empty()
        {
            let p = PathBuf::from(override_path);
            if p.is_file() {
                return Some(p);
            }
        }
        let mut candidates = Vec::new();
        let dir = executable_dir();
        if !dir.as_os_str().is_empty() {
            candidates.push(dir.join(&file));
        }
        if let Some(resources) = bundle_resources_dir() {
            candidates.push(resources.join("bin").join(&file));
            candidates.push(resources.join("sdk").join("bin").join(&file));
        }
        let build_dir = cmake_build::build_dir();
        if !build_dir.as_os_str().is_empty() {
            candidates.push(build_dir.join("bin").join(&file));
            if let Some(parent) = build_dir.parent() {
                for preset in ["release", "debug", "relwithdebinfo"] {
                    candidates.push(parent.join(preset).join("bin").join(&file));
                }
            }
        }
        candidates.into_iter().find(|c| c.is_file())
    }

    /// Locates the `mercury_player` executable next to the editor, in the app bundle,
    /// or in the dev build tree.
    pub fn player_path() -> Option<PathBuf> {
        Self::find_engine_tool("MERCURY_PLAYER_PATH", "mercury_player")
    }

    /// Locates the `mercury_model_cook` executable next to the editor, in the app bundle,
    /// or in the dev build tree.
    pub fn model_cook_path() -> Option<PathBuf> {
        Self::find_engine_tool("MERCURY_MODEL_COOK_BIN", "mercury_model_cook")
    }

    /// Sends one line to the running game's stdin (`MERCURY_INPUT_STDIN=1`).
    pub fn write_input(&mut self, line: &str) -> bool {
        if self.state != PlayState::Running {
            return false;
        }
        let Some(proc) = self.process.as_mut() else {
            return false;
        };
        proc.write_stdin(&format!("{line}\n"))
    }

    /// Starts a build-only session (no game launch).
    pub fn build(&mut self, project: &ProjectFile, trust: &ProjectTrust) {
        self.build_with_options(project, trust, false);
    }

    /// Starts a build-only session with optional `skip_pre_build` opt-out.
    pub fn build_with_options(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        skip_pre_build: bool,
    ) {
        self.skip_pre_build = skip_pre_build;
        self.begin(project, trust, false, true);
    }

    /// Starts a Play session (pre-build + extra asset copies + incremental cook + optional C++ build + schema dump + launch + hot-reload watch).
    pub fn play(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        opts: PlayStartOptions,
    ) {
        self.map = opts.map;
        self.start_paused = opts.start_paused;
        self.ignore_user_input = opts.ignore_user_input;
        self.extra_env = opts.extra_env;
        self.watch_hot_reload = opts.watch_hot_reload;
        self.skip_pre_build = opts.skip_pre_build;
        self.begin(project, trust, true, opts.cook_before_play);
    }

    fn begin(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        run: bool,
        cook_before: bool,
    ) {
        if self.is_busy() {
            return;
        }
        self.project_root = project.root().to_path_buf();
        self.project_file = project.file().to_path_buf();
        self.working_dir = self.project_root.clone();
        self.build_target = project.build_target();
        self.native = !self.build_target.is_empty();
        self.built_this_session = false;
        self.last_build_succeeded = false;
        self.last_error = None;
        self.last_failed_stage = None;
        self.last_incremental = false;
        self.run_after_build = run;
        self.cook_before_play = cook_before;
        self.pending_pre_build.clear();
        self.extra_asset_copies.clear();
        self.build_output_lines.clear();
        self.show_metal_hud = trust.show_metal_hud;
        self.crash_reports_enabled = trust.telemetry_crash_reports;
        self.status_path.clear();

        let pre_build_cmds = if self.skip_pre_build {
            Vec::new()
        } else {
            project.effective_pre_build_commands()
        };
        let extra_copies = project.extra_asset_copies();

        // Strictly gate pre_build_commands on ProjectTrust (even on data-only projects).
        if !pre_build_cmds.is_empty() && !trust.is_project_trusted(&self.project_root) {
            self.finish_with_stage(
                "This project is not trusted, so its [build.props] pre_build_commands were not run. Use Project > Trust Project… and accept the prompt first (or pass --no-pre-build / skip_pre_build: true to skip).",
                BuildStage::PreBuild,
            );
            return;
        }

        if self.native && !trust.is_project_trusted(&self.project_root) {
            self.finish_with_stage(
                "This project is not trusted, so its C++ build was not run. Use Project > Trust Project… and accept the prompt first.",
                BuildStage::CmakeConfigure,
            );
            return;
        }

        let cache = match project.ensure_cache_dir() {
            Ok(c) => c,
            Err(err) => {
                self.finish_with_stage(&format!("Project cache: {err}"), BuildStage::Cook);
                return;
            }
        };
        self.schema_path = cache.join("scripts.mschema");
        if let Ok(meta) = fs::symlink_metadata(&self.schema_path)
            && meta.file_type().is_symlink()
        {
            let _ = fs::remove_file(&self.schema_path);
            self.console.warn(
                LogSource::Build,
                format!("Removed a symlink at {}", self.schema_path.display()),
            );
        }

        // Validate native/player prerequisites up front (all fast filesystem checks)
        // so untrusted or misconfigured projects fail immediately without cooking.
        if self.native {
            let Some(sdk_cmake) = cmake_build::sdk_cmake_dir() else {
                self.finish_with_stage(
                    "This project names a C++ build target, but the editor's SDK has no CMake package. A development checkout must be configured (and built) once; a packaged editor should include Contents/Resources/sdk.",
                    BuildStage::CmakeConfigure,
                );
                return;
            };
            match ensure_project_cmake_lists(project) {
                Ok(dir) => self.cmake_dir = dir,
                Err(err) => {
                    self.finish_with_stage(
                        &format!("Project build: {err}"),
                        BuildStage::CmakeConfigure,
                    );
                    return;
                }
            }
            match ensure_project_build_dir(&self.project_root, "debug") {
                Ok(dir) => self.build_dir = dir,
                Err(err) => {
                    self.finish_with_stage(
                        &format!("Project build: {err}"),
                        BuildStage::CmakeConfigure,
                    );
                    return;
                }
            }
            self.last_incremental = self.build_dir.join("build.ninja").is_file()
                && !cmake_build::needs_configure(&self.cmake_dir, &self.build_dir, Some(&sdk_cmake));
            self.working_dir = self.build_dir.clone();
            if !cmake_build::try_acquire_project_build(&self.project_root) {
                self.finish_with_stage(
                    "A project build is already running. Wait for it to finish before pressing Play.",
                    BuildStage::CmakeConfigure,
                );
                return;
            }
            self.holds_build_lock = true;
        } else {
            self.last_incremental = cache
                .join("cooked")
                .join("desktop")
                .join("manifest.json")
                .is_file();
            if Self::player_path().is_none() {
                self.finish_with_stage(
                    "mercury_player was not found next to the editor. Install the complete editor release, or build the mercury_player target in the engine checkout.",
                    BuildStage::Launch,
                );
                return;
            }
        }

        self.extra_asset_copies = extra_copies;

        if !pre_build_cmds.is_empty() {
            self.pending_pre_build = pre_build_cmds.into();
            self.start_next_pre_build();
            return;
        }

        self.start_extra_copies_and_cook();
    }

    fn start_next_pre_build(&mut self) -> bool {
        let Some(argv) = self.pending_pre_build.pop_front() else {
            return self.start_extra_copies_and_cook();
        };
        if !ProjectFile::is_valid_pre_build_argv(&argv) {
            self.finish_with_stage(
                "Invalid [build.props] pre_build_commands entry",
                BuildStage::PreBuild,
            );
            return false;
        }
        self.console
            .info(LogSource::Build, format!("> {}", argv.join(" ")));
        // Execute directly via Command::new(&argv[0]).args(&argv[1..]) (NO shell) in project_root.
        match ManagedProcess::start(&argv, Some(&self.project_root), &[]) {
            Ok(proc) => {
                self.process = Some(proc);
                self.source = LogSource::Build;
                self.state = PlayState::PreBuild;
                true
            }
            Err(err) => {
                self.finish_with_stage(&err, BuildStage::PreBuild);
                false
            }
        }
    }

    fn start_extra_copies_and_cook(&mut self) -> bool {
        let copies = std::mem::take(&mut self.extra_asset_copies);
        if !copies.is_empty() {
            match cmake_build::run_extra_asset_copies(&self.project_root, &copies) {
                Ok(n) => {
                    if n > 0 {
                        self.console.info(
                            LogSource::Build,
                            format!("Copied {n} extra asset file(s) from [build.props] extra_asset_copies"),
                        );
                    }
                }
                Err(err) => {
                    self.finish_with_stage(&err, BuildStage::Cook);
                    return false;
                }
            }
        }

        // Incremental asset cook into .mercury/cooked/desktop/ on a background thread
        // so pressing Play/Build NEVER blocks the editor UI thread.
        if self.cook_before_play {
            self.state = PlayState::Cooking;
            let mut cook_opts = CookOptions::new(&self.project_root, TargetProfile::Desktop);
            cook_opts.model_cook_bin = Self::model_cook_path();
            cook_opts.quiet = true;
            cook_opts.continue_on_error = true;

            let (tx, rx) = mpsc::channel();
            let cancel = Arc::new(AtomicBool::new(false));
            let cancel_worker = Arc::clone(&cancel);
            self.cook_rx = Some(rx);
            self.cook_cancel = Some(cancel);

            let spawned = thread::Builder::new()
                .name("mercury-play-cook".into())
                .spawn(move || {
                    if cancel_worker.load(Ordering::Acquire) {
                        return;
                    }
                    let res = cook_project_dir(&cook_opts).map_err(|e| e.to_string());
                    if !cancel_worker.load(Ordering::Acquire) {
                        let _ = tx.send(res);
                    }
                });
            if let Err(err) = spawned {
                self.cook_rx = None;
                self.cook_cancel = None;
                self.console.warn(
                    LogSource::Build,
                    format!("Could not spawn asset cook thread ({err}); continuing without cook"),
                );
                self.continue_after_cook();
            }
            return true;
        }

        self.continue_after_cook();
        true
    }

    fn continue_after_cook(&mut self) {
        if self.native {
            let Some(sdk_cmake) = cmake_build::sdk_cmake_dir() else {
                self.finish_with_stage(
                    "This project names a C++ build target, but the editor's SDK has no CMake package. A development checkout must be configured (and built) once; a packaged editor should include Contents/Resources/sdk.",
                    BuildStage::CmakeConfigure,
                );
                return;
            };
            if cmake_build::needs_configure(&self.cmake_dir, &self.build_dir, Some(&sdk_cmake)) {
                self.console.info(
                    LogSource::Build,
                    format!("Configuring the project build in {}", self.build_dir.display()),
                );
            }
            self.start_build(true);
        } else {
            if Self::player_path().is_none() {
                self.finish_with_stage(
                    "mercury_player was not found next to the editor. Install the complete editor release, or build the mercury_player target in the engine checkout.",
                    BuildStage::Launch,
                );
                return;
            }
            self.built_this_session = true;
            self.start_schema_dump();
        }
    }

    fn launch(
        &mut self,
        args: &[String],
        source: LogSource,
        environment: &[String],
        failure_stage: BuildStage,
    ) -> bool {
        self.console.info(source, format!("> {}", args.join(" ")));
        match ManagedProcess::start(args, Some(&self.working_dir), environment) {
            Ok(proc) => {
                self.process = Some(proc);
                self.source = source;
                true
            }
            Err(err) => {
                self.finish_with_stage(&err, failure_stage);
                false
            }
        }
    }

    fn start_build(&mut self, allow_configure: bool) -> bool {
        self.configuring = false;
        self.build_output_lines.clear();
        let sdk = cmake_build::sdk_cmake_dir().unwrap_or_default();
        let args = if allow_configure
            && cmake_build::needs_configure(&self.cmake_dir, &self.build_dir, Some(&sdk))
        {
            cmake_build::clean_stale_configure(&self.cmake_dir, &self.build_dir, Some(&sdk));
            self.configuring = true;
            cmake_build::configure_arguments(&self.cmake_dir, &self.build_dir, &sdk, "Debug")
        } else {
            cmake_build::build_arguments(&self.build_dir, &self.build_target)
        };
        let stage = if self.configuring {
            BuildStage::CmakeConfigure
        } else {
            BuildStage::Compile
        };
        if !self.launch(&args, LogSource::Build, &[], stage) {
            return false;
        }
        self.state = PlayState::Building;
        true
    }

    fn start_schema_dump(&mut self) -> bool {
        if self.native && !self.built_this_session {
            self.finish_with_stage(
                "Refusing to run a game executable that this Play session did not build.",
                BuildStage::SchemaDump,
            );
            return false;
        }
        self.status_path.clear();
        let exe = if self.native {
            cmake_build::project_executable(&self.build_dir, &self.build_target)
        } else {
            Self::player_path().unwrap_or_default()
        };
        let args = vec![
            exe.to_string_lossy().into_owned(),
            self.project_file.to_string_lossy().into_owned(),
            "--dump-schema".to_string(),
            self.schema_path.to_string_lossy().into_owned(),
        ];
        if !self.launch(&args, LogSource::Build, &[], BuildStage::SchemaDump) {
            return false;
        }
        self.state = PlayState::DumpingSchema;
        self.schema_deadline = Some(Instant::now() + Duration::from_secs(30));
        true
    }

    fn start_game(&mut self) -> bool {
        if self.native && !self.built_this_session {
            self.finish_with_stage(
                "Refusing to run a game executable that this Play session did not build.",
                BuildStage::Launch,
            );
            return false;
        }
        self.status_path.clear();
        let exe = if self.native {
            cmake_build::project_executable(&self.build_dir, &self.build_target)
        } else {
            Self::player_path().unwrap_or_default()
        };
        let mut args = vec![
            exe.to_string_lossy().into_owned(),
            self.project_file.to_string_lossy().into_owned(),
        ];
        if !self.map.is_empty() {
            args.push("--map".to_string());
            args.push(self.map.clone());
        }

        let mut env = vec![
            "MERCURY_INPUT_STDIN=1".to_string(),
            "MERCURY_HOT_RELOAD=1".to_string(),
            "MERCURY_SENTRY_ENVIRONMENT=editor-play".to_string(),
        ];
        if self.start_paused {
            env.push("MERCURY_START_PAUSED=1".to_string());
        }
        if self.ignore_user_input {
            env.push("MERCURY_IGNORE_USER_INPUT=1".to_string());
        }
        for kv in &self.extra_env {
            if let Some((key, _)) = kv.split_once('=')
                && !key.is_empty()
                && key != "MERCURY_INPUT_STDIN"
                && key != "MERCURY_STATUS_FILE"
            {
                env.push(kv.clone());
            }
        }

        let cache = match ensure_project_cache_dir(&self.project_root) {
            Ok(c) => c,
            Err(e) => {
                self.finish_with_stage(&format!("Play status: {e}"), BuildStage::Launch);
                return false;
            }
        };
        let tmp = match ensure_project_cache_subdir(&cache, "tmp") {
            Ok(t) => t,
            Err(e) => {
                self.finish_with_stage(&format!("Play status: {e}"), BuildStage::Launch);
                return false;
            }
        };
        self.status_path = tmp.join("play_status.json");
        if let Ok(meta) = fs::symlink_metadata(&self.status_path)
            && (meta.file_type().is_symlink() || meta.file_type().is_file())
        {
            let _ = fs::remove_file(&self.status_path);
        }
        env.push(format!("MERCURY_STATUS_FILE={}", self.status_path.display()));

        #[cfg(target_os = "macos")]
        {
            if self.show_metal_hud {
                env.push("MTL_HUD_ENABLED=1".to_string());
            } else {
                env.push("MTL_HUD_ENABLED".to_string());
            }
        }
        if !self.crash_reports_enabled {
            env.push("MERCURY_NO_DEFAULT_SENTRY=1".to_string());
        }

        if !self.launch(&args, LogSource::Game, &env, BuildStage::Launch) {
            return false;
        }
        self.state = PlayState::Running;
        if self.watch_hot_reload {
            self.start_hot_reload_watcher();
        }
        true
    }

    fn start_hot_reload_watcher(&mut self) {
        self.stop_hot_reload_watcher();
        let stop = Arc::new(AtomicBool::new(false));
        let stop_bg = Arc::clone(&stop);
        let root = self.project_root.clone();
        let pending = Arc::clone(&self.pending_reloads);
        let console = self.console.clone();

        let model_cook_bin = Self::model_cook_path();
        let handle = thread::spawn(move || {
            let mut opts = CookOptions::new(root, TargetProfile::Desktop);
            opts.model_cook_bin = model_cook_bin;
            opts.quiet = true;
            opts.continue_on_error = true;
            let mut is_first = true;
            let _ = watch_project_dir(&opts, Duration::from_millis(250), stop_bg, |res| {
                if is_first {
                    is_first = false;
                    return;
                }
                match res {
                    Ok(report) if report.cooked > 0 => {
                        console.info(
                            LogSource::Build,
                            format!(
                                "Hot-reload: re-cooked {} changed asset(s) into {}",
                                report.cooked,
                                report.cache_dir.display()
                            ),
                        );
                        if let Ok(mut queue) = pending.lock() {
                            for cooked in report.cooked_paths {
                                queue.push(cooked);
                            }
                        }
                    }
                    Err(err) => {
                        console.warn(
                            LogSource::Build,
                            format!("Hot-reload cook failed: {err}"),
                        );
                    }
                    _ => {}
                }
            });
        });

        self.watcher_stop = Some(stop);
        self.watcher_handle = Some(handle);
    }

    fn stop_hot_reload_watcher(&mut self) {
        if let Some(stop) = self.watcher_stop.take() {
            stop.store(true, Ordering::Relaxed);
        }
        if let Some(handle) = self.watcher_handle.take() {
            let _ = handle.join();
        }
        if let Ok(mut q) = self.pending_reloads.lock() {
            q.clear();
        }
    }

    fn flush_pending_hot_reloads(&mut self) {
        if self.state != PlayState::Running {
            return;
        }
        let paths: Vec<String> = {
            let Ok(mut q) = self.pending_reloads.lock() else {
                return;
            };
            if q.is_empty() {
                return;
            }
            std::mem::take(&mut *q)
        };
        // Notify running game to reload changed assets via hot_reload_req IPC.
        let Ok(cache) = ensure_project_cache_dir(&self.project_root) else {
            return;
        };
        let Ok(tmp) = ensure_project_cache_subdir(&cache, "tmp") else {
            return;
        };
        let _ = tmp;
        if !paths.is_empty() {
            let stamp = unique_ipc_stamp();
            let req_rel = format!(".mercury/tmp/hot_reload_watch_{stamp}_req.json");
            let res_rel = format!(".mercury/tmp/hot_reload_watch_{stamp}_res.json");
            let payload = json!({
                "action": "reload_asset",
                "path": "*",
                "response_path": res_rel,
            });
            if write_file_atomic(&self.project_root.join(&req_rel), format!("{payload}\n")).is_ok()
            {
                let _ = self.write_input(&format!("hot_reload_req {req_rel}"));
            }
        }
    }

    /// Stops any active pre-build, cook, build, or running game process and stops the hot-reload watcher.
    pub fn stop(&mut self) {
        self.stop_hot_reload_watcher();
        self.pending_pre_build.clear();
        self.extra_asset_copies.clear();
        if let Some(cancel) = self.cook_cancel.take() {
            cancel.store(true, Ordering::Release);
        }
        let was_cooking = self.cook_rx.take().is_some() || self.state == PlayState::Cooking;
        let was_running = self.state == PlayState::Running;
        if let Some(mut proc) = self.process.take() {
            proc.kill();
            for line in proc.take_output() {
                self.console.add_process_output(self.source, line);
            }
            self.finish(
                if was_running {
                    "Game stopped"
                } else {
                    "Build cancelled"
                },
                false,
            );
            return;
        }
        if was_cooking {
            self.finish("Build cancelled", false);
            return;
        }
        if self.holds_build_lock {
            cmake_build::release_project_build(&self.project_root);
            self.holds_build_lock = false;
        }
        self.state = PlayState::Idle;
    }

    /// Advances the session state machine and forwards child output into the log buffer.
    pub fn update(&mut self) {
        self.flush_pending_hot_reloads();
        if self.state == PlayState::Cooking {
            let poll = self.cook_rx.as_ref().map(|rx| rx.try_recv());
            match poll {
                Some(Ok(res)) => {
                    self.cook_rx = None;
                    self.cook_cancel = None;
                    match res {
                        Ok(report) => {
                            if report.cooked > 0 {
                                self.console.info(
                                    LogSource::Build,
                                    format!(
                                        "Cooked {} asset(s) ({} cached) in {:.1} ms",
                                        report.cooked, report.skipped, report.elapsed_ms
                                    ),
                                );
                            }
                            for (asset, err) in &report.failed_assets {
                                self.console.warn(
                                    LogSource::Build,
                                    format!("Incremental cook warning ({asset}): {err}"),
                                );
                            }
                        }
                        Err(err) => {
                            self.console.warn(
                                LogSource::Build,
                                format!("Incremental cook warning: {err}"),
                            );
                        }
                    }
                    self.continue_after_cook();
                }
                Some(Err(mpsc::TryRecvError::Empty)) => {
                    return;
                }
                Some(Err(mpsc::TryRecvError::Disconnected)) | None => {
                    self.cook_rx = None;
                    self.cook_cancel = None;
                    self.console.warn(
                        LogSource::Build,
                        "Asset cook worker exited early; continuing build",
                    );
                    self.continue_after_cook();
                }
            }
            return;
        }
        let Some(proc) = self.process.as_mut() else {
            return;
        };
        let collect_build_lines = self.state == PlayState::Building && !self.configuring;
        for line in proc.take_output() {
            if collect_build_lines {
                self.build_output_lines.push(line.clone());
            }
            self.console.add_process_output(self.source, line);
        }
        if proc.is_running() {
            if self.state == PlayState::DumpingSchema
                && self.schema_deadline.is_some_and(|d| Instant::now() >= d)
            {
                proc.kill();
                for line in proc.take_output() {
                    self.console.add_process_output(self.source, line);
                }
                self.process = None;
                self.last_build_succeeded = false;
                self.finish_with_stage(
                    "Timed out while reading the game's script list",
                    BuildStage::SchemaDump,
                );
            }
            return;
        }
        for line in proc.take_output() {
            if collect_build_lines {
                self.build_output_lines.push(line.clone());
            }
            self.console.add_process_output(self.source, line);
        }
        let code = proc.exit_code().unwrap_or(-1);
        let exit_desc = proc.exit_description();
        self.process = None;

        match self.state {
            PlayState::PreBuild => {
                if code != 0 {
                    self.finish_with_stage(
                        &format!("Pre-build command failed ({exit_desc})"),
                        BuildStage::PreBuild,
                    );
                    return;
                }
                self.start_next_pre_build();
            }
            PlayState::Building => {
                if self.configuring {
                    if code != 0 {
                        self.finish_with_stage(
                            "Build configuration failed: fix the errors above",
                            BuildStage::CmakeConfigure,
                        );
                        return;
                    }
                    self.configuring = false;
                    refresh_project_compile_commands(&self.project_root);
                    self.start_build(false);
                    return;
                }
                if code != 0 {
                    let stage = classify_build_failure_stage(&self.build_output_lines);
                    self.finish_with_stage("Build failed: fix the errors above", stage);
                    return;
                }
                if self.holds_build_lock {
                    cmake_build::release_project_build(&self.project_root);
                    self.holds_build_lock = false;
                }
                self.built_this_session = true;
                self.start_schema_dump();
            }
            PlayState::DumpingSchema => {
                if code != 0 {
                    self.last_build_succeeded = false;
                    self.finish_with_stage(
                        &format!("The game could not write its script list ({exit_desc})"),
                        BuildStage::SchemaDump,
                    );
                    return;
                }
                self.schema_updated = true;
                self.last_build_succeeded = true;
                if self.run_after_build {
                    self.console.info(
                        LogSource::Build,
                        if self.native {
                            "Build succeeded; starting the game"
                        } else {
                            "Starting the game"
                        },
                    );
                    self.start_game();
                } else {
                    self.finish(
                        if self.native {
                            "Build succeeded"
                        } else {
                            "No C++ [build] target configured; schema updated"
                        },
                        false,
                    );
                }
            }
            PlayState::Running => {
                self.stop_hot_reload_watcher();
                if code != 0 {
                    self.finish_with_stage(
                        &format!("Game exited with code {code}"),
                        BuildStage::Launch,
                    );
                } else {
                    self.finish(&format!("Game exited with code {code}"), false);
                }
            }
            PlayState::Idle | PlayState::Cooking => {}
        }
    }

    fn finish_with_stage(&mut self, message: &str, stage: BuildStage) {
        self.last_failed_stage = Some(stage);
        self.finish(message, true);
    }

    fn finish(&mut self, message: &str, is_error: bool) {
        self.stop_hot_reload_watcher();
        self.pending_pre_build.clear();
        self.extra_asset_copies.clear();
        if let Some(cancel) = self.cook_cancel.take() {
            cancel.store(true, Ordering::Release);
        }
        self.cook_rx = None;
        if self.holds_build_lock {
            cmake_build::release_project_build(&self.project_root);
            self.holds_build_lock = false;
        }
        if !message.is_empty() {
            if is_error {
                self.last_error = Some(message.to_string());
                self.console.error(LogSource::Build, message);
            } else {
                self.console.info(LogSource::Build, message);
            }
        }
        self.state = PlayState::Idle;
    }

    // -----------------------------------------------------------------------
    // High-level RPC / Control Protocol Operations
    // -----------------------------------------------------------------------

    /// `play_status`: returns session state, build status, executable path, and live
    /// telemetry parsed from `.mercury/tmp/play_status.json`.
    pub fn play_status(&self, project: Option<&ProjectFile>) -> JsonValue {
        let mut result = json!({
            "state": self.state.rpc_state_name(),
            "last_build_succeeded": self.last_build_succeeded,
        });
        if !self.map.is_empty() {
            result["map"] = json!(self.map);
        }
        if let Some(proj) = project {
            let target = proj.build_target();
            result["target"] = json!(target);
            let exe = if !target.is_empty() {
                cmake_build::project_executable(
                    &proj.root().join(".mercury").join("build").join("debug"),
                    &target,
                )
            } else {
                Self::player_path().unwrap_or_default()
            };
            result["executable"] = json!(exe.to_string_lossy());
        }
        if self.is_running()
            && !self.status_path.as_os_str().is_empty()
            && let Ok(text) = fs::read_to_string(&self.status_path)
            && let Ok(status) = serde_json::from_str::<JsonValue>(&text)
        {
            for key in [
                "frames",
                "sim_frames",
                "sim_time",
                "fps",
                "map_loading",
                "paused",
                "user_input_ignored",
                "script_frame",
                "headless",
                "window_width",
                "window_height",
                "held_keys",
                "held_mouse",
                "cursor",
            ] {
                if let Some(v) = status.get(key) {
                    result[key] = v.clone();
                }
            }
        }
        result
    }

    /// `play_logs` / `StreamPlayLogs` cursor read.
    pub fn play_logs(
        &self,
        cursor: Option<u64>,
        levels: Option<&[LogLevel]>,
        limit: usize,
    ) -> JsonValue {
        let page = self.console.read_play_logs(cursor, levels, limit);
        json!({
            "entries": page.entries,
            "dropped": page.dropped,
            "truncated": page.truncated,
            "next_cursor": page.next_cursor,
            "state": self.state.rpc_state_name(),
        })
    }

    /// `play_pause`: pauses simulation in the running game.
    pub fn play_pause(&mut self) -> Result<JsonValue, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        if !self.write_input("pause") {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        Ok(json!({ "paused": true }))
    }

    /// `play_resume`: resumes simulation in the running game.
    pub fn play_resume(&mut self, restore_user_input: bool) -> Result<JsonValue, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        if restore_user_input && !self.write_input("user_input on") {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        if !self.write_input("resume") {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        let mut res = json!({ "paused": false });
        if restore_user_input {
            res["user_input_ignored"] = json!(false);
        }
        Ok(res)
    }

    /// `play_input`: validates and sends live input command lines to the running game.
    pub fn play_input(
        &mut self,
        lines: &[String],
        ignore_user_input: bool,
    ) -> Result<JsonValue, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        for line in lines {
            validate_live_input_line(line)?;
        }
        let ctrl = if ignore_user_input {
            "user_input off"
        } else {
            "user_input on"
        };
        if !self.write_input(ctrl) {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        for line in lines {
            if !self.write_input(line) {
                return Err(
                    "could not write to the game process; is it still running?".to_string(),
                );
            }
        }
        Ok(json!({
            "sent": lines.len(),
            "user_input_ignored": ignore_user_input,
        }))
    }

    fn wait_for_artifact_file(&mut self, file: &Path, timeout: Duration, what: &str) -> Result<(), String> {
        let deadline = Instant::now() + timeout;
        while Instant::now() < deadline {
            self.update();
            if let Ok(meta) = fs::metadata(file)
                && meta.len() > 0
            {
                return Ok(());
            }
            if !self.is_running() {
                return Err(format!("the game exited before {what}"));
            }
            thread::sleep(Duration::from_millis(15));
        }
        Err(format!("timed out waiting for the game to {what}"))
    }

    /// Dispatches a `play_dump` request without waiting so callers can drop external locks while polling.
    pub fn begin_play_dump(
        &mut self,
        nodes: &[String],
        timeout: Duration,
    ) -> Result<PendingPlayIpc, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        for n in nodes {
            if n.contains(';') || n.contains('\n') {
                return Err("a \"nodes\" entry must not contain ';' or a newline".to_string());
            }
        }
        let cache = ensure_project_cache_dir(&self.project_root)?;
        let _ = ensure_project_cache_subdir(&cache, "tmp")?;
        let rel = format!(".mercury/tmp/play_dump_{}.json", unique_ipc_stamp());
        let mut cmd = format!("dump {rel}");
        let wildcard = nodes.iter().any(|n| n == "*");
        if !wildcard && !nodes.is_empty() {
            cmd.push(' ');
            cmd.push_str(&nodes.join(";"));
        }
        if !self.write_input(&cmd) {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        let abs = self.project_root.join(&rel);
        Ok(PendingPlayIpc {
            req_abs: None,
            res_abs: abs,
            res_rel: rel,
            timeout,
            what: "writing the dump",
        })
    }

    /// Reads and parses a completed `play_dump` artifact file (no `PlaySession` lock needed).
    pub fn finish_play_dump(pending: &PendingPlayIpc) -> Result<JsonValue, String> {
        let text =
            fs::read_to_string(&pending.res_abs).map_err(|_| "could not read the dump".to_string())?;
        let doc: JsonValue =
            serde_json::from_str(&text).map_err(|_| "the dump is not valid JSON".to_string())?;
        Ok(json!({
            "ok": true,
            "path": pending.res_rel,
            "absolute_path": pending.res_abs.to_string_lossy(),
            "nodes": doc.get("nodes").cloned().unwrap_or_else(|| json!([])),
            "errors": doc.get("errors").cloned().unwrap_or_else(|| json!([])),
        }))
    }

    /// `play_dump`: requests a JSON scene/entity runtime dump from the running game.
    pub fn play_dump(&mut self, nodes: &[String], timeout: Duration) -> Result<JsonValue, String> {
        let pending = self.begin_play_dump(nodes, timeout)?;
        self.wait_for_artifact_file(&pending.res_abs, pending.timeout, pending.what)?;
        Self::finish_play_dump(&pending)
    }

    /// Dispatches a `play_capture` request without waiting so callers can drop external locks while polling.
    pub fn begin_play_capture(
        &mut self,
        width: u32,
        height: u32,
        timeout: Duration,
    ) -> Result<PendingPlayIpc, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        if (width == 0) != (height == 0) {
            return Err(
                "provide both \"width\" and \"height\", or omit both for native resolution"
                    .to_string(),
            );
        }
        let cache = ensure_project_cache_dir(&self.project_root)?;
        let _ = ensure_project_cache_subdir(&cache, "tmp")?;
        let rel = format!(".mercury/tmp/play_capture_{}.png", unique_ipc_stamp());
        let cmd = if width > 0 && height > 0 {
            format!("capture {rel} {width} {height}")
        } else {
            format!("capture {rel}")
        };
        if !self.write_input(&cmd) {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        let abs = self.project_root.join(&rel);
        Ok(PendingPlayIpc {
            req_abs: None,
            res_abs: abs,
            res_rel: rel,
            timeout,
            what: "capturing a frame",
        })
    }

    /// Summarizes a completed `play_capture` artifact file (no `PlaySession` lock needed).
    pub fn finish_play_capture(pending: &PendingPlayIpc) -> Result<JsonValue, String> {
        let bytes = fs::metadata(&pending.res_abs).map(|m| m.len()).unwrap_or(0);
        Ok(json!({
            "ok": true,
            "path": pending.res_rel,
            "absolute_path": pending.res_abs.to_string_lossy(),
            "bytes": bytes,
        }))
    }

    /// `play_capture`: captures a PNG frame from the running game window.
    pub fn play_capture(
        &mut self,
        width: u32,
        height: u32,
        timeout: Duration,
    ) -> Result<JsonValue, String> {
        let pending = self.begin_play_capture(width, height, timeout)?;
        self.wait_for_artifact_file(&pending.res_abs, pending.timeout, pending.what)?;
        Self::finish_play_capture(&pending)
    }

    /// Dispatches a `play_step` request without waiting so callers can drop external locks while polling.
    pub fn begin_play_step(&mut self, req: &PlayStepRequest) -> Result<PendingPlayIpc, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        for line in &req.inputs {
            validate_live_input_line(line)?;
        }
        let cache = ensure_project_cache_dir(&self.project_root)?;
        let _ = ensure_project_cache_subdir(&cache, "tmp")?;
        let stamp = unique_ipc_stamp();
        let req_rel = format!(".mercury/tmp/play_step_{stamp}_req.json");
        let res_rel = format!(".mercury/tmp/play_step_{stamp}_res.json");
        let cap_rel = if req.capture {
            format!(".mercury/tmp/play_step_{stamp}.png")
        } else {
            String::new()
        };
        let (want_dump, dump_nodes) = match &req.dump_nodes {
            Some(list) if list.iter().any(|n| n == "*") => (true, Vec::new()),
            Some(list) => (true, list.clone()),
            None => (false, Vec::new()),
        };
        let req_doc = json!({
            "inputs": req.inputs,
            "frames": req.frames,
            "fixed_fps": req.fixed_fps,
            "spread_look": req.spread_look,
            "wait_map": req.wait_map,
            "pause_after": req.pause_after,
            "ignore_user_input": req.ignore_user_input,
            "capture_path": cap_rel,
            "capture_width": req.width,
            "capture_height": req.height,
            "want_dump": want_dump,
            "dump_nodes": dump_nodes,
            "response_path": res_rel,
        });
        let req_abs = self.project_root.join(&req_rel);
        let res_abs = self.project_root.join(&res_rel);
        write_file_atomic(&req_abs, format!("{req_doc}\n"))
            .map_err(|_| "could not write play_step request file".to_string())?;
        if !self.write_input(&format!("step_req {req_rel}")) {
            let _ = fs::remove_file(&req_abs);
            return Err("could not write to the game process; is it still running?".to_string());
        }
        let step_secs = (f64::from(req.frames) / f64::from(req.fixed_fps.max(1))).ceil() as u64;
        let timeout = Duration::from_secs((step_secs * 3 + 15).max(20));
        Ok(PendingPlayIpc {
            req_abs: Some(req_abs),
            res_abs,
            res_rel,
            timeout,
            what: "finishing the step",
        })
    }

    /// Reads and parses a completed `play_step` response file (no `PlaySession` lock needed).
    pub fn finish_play_step(pending: &PendingPlayIpc) -> Result<JsonValue, String> {
        let text = fs::read_to_string(&pending.res_abs);
        let _ = fs::remove_file(&pending.res_abs);
        let text = text.map_err(|_| "could not read the step response".to_string())?;
        let mut doc: JsonValue = serde_json::from_str(&text)
            .map_err(|_| "the step response is not valid JSON".to_string())?;
        if let Some(cap) = doc.get("capture").and_then(JsonValue::as_object).cloned() {
            for k in ["path", "absolute_path", "bytes", "width", "height"] {
                if let Some(v) = cap.get(k) {
                    doc[k] = v.clone();
                }
            }
        }
        doc["ok"] = json!(true);
        Ok(doc)
    }

    /// `play_step`: atomically injects inputs, advances fixed frames, and optionally captures/dumps.
    pub fn play_step(&mut self, req: &PlayStepRequest) -> Result<JsonValue, String> {
        let pending = self.begin_play_step(req)?;
        let wait_res =
            self.wait_for_artifact_file(&pending.res_abs, pending.timeout, pending.what);
        if let Some(ref req_abs) = pending.req_abs {
            let _ = fs::remove_file(req_abs);
        }
        wait_res?;
        Self::finish_play_step(&pending)
    }

    /// Dispatches a `play_record` request without waiting so callers can drop external locks while polling.
    pub fn begin_play_record(&mut self, req: &PlayRecordRequest) -> Result<PendingPlayIpc, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        if !is_on_path("ffmpeg") {
            return Err(
                "ffmpeg was not found on PATH; install ffmpeg to record gameplay clips".to_string(),
            );
        }
        let width = req.width & !1;
        let height = req.height & !1;
        let cache = ensure_project_cache_dir(&self.project_root)?;
        let _ = ensure_project_cache_subdir(&cache, "tmp")?;
        let rel = format!(".mercury/tmp/play_record_{}.mp4", unique_ipc_stamp());
        let cmd = format!(
            "record clip {rel} {} {width} {height} {}",
            req.frames, req.fps
        );
        if !self.write_input(&cmd) {
            return Err("could not write to the game process; is it still running?".to_string());
        }
        let clip_secs = (f64::from(req.frames) / f64::from(req.fps.max(1))).ceil() as u64;
        let timeout = Duration::from_secs((clip_secs * 3 + 15).max(20));
        let abs = self.project_root.join(&rel);
        Ok(PendingPlayIpc {
            req_abs: None,
            res_abs: abs,
            res_rel: rel,
            timeout,
            what: "finishing the recording",
        })
    }

    /// Summarizes a completed `play_record` artifact file (no `PlaySession` lock needed).
    pub fn finish_play_record(
        pending: &PendingPlayIpc,
        req: &PlayRecordRequest,
    ) -> Result<JsonValue, String> {
        let width = req.width & !1;
        let height = req.height & !1;
        let bytes = fs::metadata(&pending.res_abs).map(|m| m.len()).unwrap_or(0);
        Ok(json!({
            "ok": true,
            "path": pending.res_rel,
            "absolute_path": pending.res_abs.to_string_lossy(),
            "bytes": bytes,
            "frames": req.frames,
            "fps": req.fps,
            "width": width,
            "height": height,
        }))
    }

    /// `play_record`: records an MP4 gameplay clip via `ffmpeg`.
    pub fn play_record(&mut self, req: &PlayRecordRequest) -> Result<JsonValue, String> {
        let pending = self.begin_play_record(req)?;
        self.wait_for_artifact_file(&pending.res_abs, pending.timeout, pending.what)?;
        Self::finish_play_record(&pending, req)
    }

    // -----------------------------------------------------------------------
    // Hot-Reload & Live-Override IPC Protocol
    // -----------------------------------------------------------------------

    /// `hot_reload_status`: reads live hot-reload telemetry from `play_status.json`.
    pub fn hot_reload_status(&self) -> JsonValue {
        let running = self.is_running();
        let mut result = json!({
            "running": running,
            "hot_reload": {},
        });
        if running
            && !self.status_path.as_os_str().is_empty()
            && let Ok(text) = fs::read_to_string(&self.status_path)
            && let Ok(status) = serde_json::from_str::<JsonValue>(&text)
        {
            if let Some(hr) = status.get("hot_reload") {
                result["hot_reload"] = hr.clone();
            }
            result["frames"] = json!(status.get("frames").and_then(JsonValue::as_u64).unwrap_or(0));
            result["paused"] = json!(status.get("paused").and_then(JsonValue::as_bool).unwrap_or(false));
        }
        result
    }

    /// Dispatches a `hot_reload_req` IPC payload without waiting so callers can drop locks while polling.
    pub fn begin_hot_reload_ipc(
        &mut self,
        mut payload: JsonValue,
        timeout: Duration,
    ) -> Result<PendingPlayIpc, String> {
        if !self.is_running() {
            return Err("no Play session is running; call play_start first".to_string());
        }
        let cache = ensure_project_cache_dir(&self.project_root)?;
        let _ = ensure_project_cache_subdir(&cache, "tmp")?;
        let stamp = unique_ipc_stamp();
        let req_rel = format!(".mercury/tmp/hot_reload_{stamp}_req.json");
        let res_rel = format!(".mercury/tmp/hot_reload_{stamp}_res.json");
        let req_abs = self.project_root.join(&req_rel);
        let res_abs = self.project_root.join(&res_rel);
        payload["response_path"] = json!(res_rel);
        write_file_atomic(&req_abs, format!("{payload}\n"))
            .map_err(|_| "could not write hot-reload request file".to_string())?;
        if !self.write_input(&format!("hot_reload_req {req_rel}")) {
            let _ = fs::remove_file(&req_abs);
            return Err("could not write to the game process; is it still running?".to_string());
        }
        Ok(PendingPlayIpc {
            req_abs: Some(req_abs),
            res_abs,
            res_rel,
            timeout,
            what: "answering the hot-reload request",
        })
    }

    /// Reads and parses a completed `hot_reload_req` response file (no `PlaySession` lock needed).
    pub fn finish_hot_reload_ipc(pending: &PendingPlayIpc) -> Result<JsonValue, String> {
        let text = fs::read_to_string(&pending.res_abs);
        let _ = fs::remove_file(&pending.res_abs);
        let text =
            text.map_err(|_| "could not read hot-reload response from game process".to_string())?;
        let doc: JsonValue = serde_json::from_str(&text)
            .map_err(|_| "game process returned malformed hot-reload response JSON".to_string())?;
        if !doc.is_object() {
            return Err("game process returned malformed hot-reload response JSON".to_string());
        }
        Ok(doc)
    }

    fn dispatch_hot_reload(
        &mut self,
        payload: JsonValue,
        timeout: Duration,
    ) -> Result<JsonValue, String> {
        let pending = self.begin_hot_reload_ipc(payload, timeout)?;
        let wait_res =
            self.wait_for_artifact_file(&pending.res_abs, pending.timeout, pending.what);
        if let Some(ref req_abs) = pending.req_abs {
            let _ = fs::remove_file(req_abs);
        }
        if let Err(err) = wait_res {
            let _ = fs::remove_file(&pending.res_abs);
            return Err(err);
        }
        Self::finish_hot_reload_ipc(&pending)
    }

    /// `hot_reload_asset`: reloads one `res://` asset (or `"*"` for all) in the running game.
    pub fn hot_reload_asset(&mut self, path: &str) -> Result<JsonValue, String> {
        let target = if path.is_empty() { "*" } else { path };
        self.dispatch_hot_reload(
            json!({ "action": "reload_asset", "path": target }),
            Duration::from_secs(30),
        )
    }

    /// `hot_reload_script`: reloads/rebuilds C++ gameplay `.dylib` (gated by `ProjectTrust`!).
    pub fn hot_reload_script(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        req: &HotReloadScriptRequest,
    ) -> Result<JsonValue, String> {
        let (payload, timeout) = Self::build_hot_reload_script_payload(project, trust, req)?;
        self.dispatch_hot_reload(payload, timeout)
    }

    /// Validates trust and builds the IPC payload/timeout for `hot_reload_script`.
    pub fn build_hot_reload_script_payload(
        project: &ProjectFile,
        trust: &ProjectTrust,
        req: &HotReloadScriptRequest,
    ) -> Result<(JsonValue, Duration), String> {
        if !trust.is_project_trusted(project.root()) {
            return Err(
                "this project is not trusted, so its C++ script module was not built or loaded. Use Project > Trust Project… in the editor, then retry."
                    .to_string(),
            );
        }
        let mut payload = json!({ "action": "reload_script" });
        if let Some(dylib) = &req.dylib {
            payload["dylib"] = json!(dylib);
        }
        if let Some(cmd) = &req.build_command {
            payload["build_command"] = json!(cmd);
        }
        if let Some(wd) = &req.working_dir {
            payload["working_dir"] = json!(wd);
        }
        let timeout = if req.build_command.is_some() {
            Duration::from_secs(180)
        } else {
            Duration::from_secs(30)
        };
        Ok((payload, timeout))
    }

    /// `live_get_property`: reads a live entity component/script field from the running game.
    pub fn live_get_property(
        &mut self,
        node: &str,
        component: &str,
        field: &str,
    ) -> Result<JsonValue, String> {
        self.dispatch_hot_reload(
            json!({
                "action": "get_property",
                "node": node,
                "component": component,
                "field": field,
            }),
            Duration::from_secs(20),
        )
    }

    /// `live_set_property`: edits a live entity component/script field in the running game.
    pub fn live_set_property(
        &mut self,
        node: &str,
        component: &str,
        field: &str,
        value: JsonValue,
    ) -> Result<JsonValue, String> {
        self.dispatch_hot_reload(
            json!({
                "action": "set_property",
                "node": node,
                "component": component,
                "field": field,
                "value": value,
            }),
            Duration::from_secs(20),
        )
    }

    /// `live_set_material`: edits a `.masset` material property live across the scene.
    pub fn live_set_material(
        &mut self,
        path: &str,
        field: &str,
        value: JsonValue,
        persist: bool,
    ) -> Result<JsonValue, String> {
        self.dispatch_hot_reload(
            json!({
                "action": "set_material_property",
                "path": path,
                "field": field,
                "value": value,
                "persist": persist,
            }),
            Duration::from_secs(20),
        )
    }

    /// `live_overrides`: lists, reverts, or commits Play-mode overrides.
    pub fn live_overrides(&mut self, action: LiveOverridesAction) -> Result<JsonValue, String> {
        let payload = Self::live_overrides_payload(action);
        self.dispatch_hot_reload(payload, Duration::from_secs(20))
    }

    /// Builds the hot-reload IPC payload for `live_overrides`.
    pub fn live_overrides_payload(action: LiveOverridesAction) -> JsonValue {
        match action {
            LiveOverridesAction::List => json!({ "action": "list_overrides" }),
            LiveOverridesAction::RevertNode {
                node,
                component,
                field,
            } => json!({
                "action": "revert_override",
                "is_material": false,
                "node": node,
                "component": component,
                "field": field,
            }),
            LiveOverridesAction::RevertMaterial { path, field } => json!({
                "action": "revert_override",
                "is_material": true,
                "path": path,
                "field": field,
            }),
            LiveOverridesAction::RevertAll => json!({ "action": "revert_all" }),
            LiveOverridesAction::Commit { persist_materials } => json!({
                "action": "commit_overrides",
                "persist_materials": persist_materials,
            }),
        }
    }

    // -----------------------------------------------------------------------
    // Headless Simulation Runners (`inspect_runtime_entity`, `test_gameplay`, `profile_simulation_frame`)
    // -----------------------------------------------------------------------

    /// Checks whether a headless executable is already available on disk (without touching `PlaySession`).
    /// Returns `Ok(Some(exe))` if ready, `Ok(None)` if a native build is needed first, or `Err` on trust/config error.
    pub fn check_headless_executable_ready(
        project: &ProjectFile,
        trust: &ProjectTrust,
    ) -> Result<Option<PathBuf>, String> {
        let target = project.build_target();
        if target.is_empty() {
            return Self::player_path().map(Some).ok_or_else(|| {
                "mercury_player was not found next to the editor; build the mercury_player target first"
                    .to_string()
            });
        }
        if !trust.is_project_trusted(project.root()) {
            return Err(
                "project is not trusted to run native code; open the editor and confirm the trust prompt"
                    .to_string(),
            );
        }
        let build_dir = ensure_project_build_dir(project.root(), "debug")?;
        let exe = cmake_build::project_executable(&build_dir, &target);
        if exe.is_file() {
            Ok(Some(exe))
        } else {
            Ok(None)
        }
    }

    fn resolve_headless_executable(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
    ) -> Result<PathBuf, String> {
        if let Some(exe) = Self::check_headless_executable_ready(project, trust)? {
            return Ok(exe);
        }
        let target = project.build_target();
        let build_dir = ensure_project_build_dir(project.root(), "debug")?;
        let exe = cmake_build::project_executable(&build_dir, &target);
        self.build(project, trust);
        let deadline = Instant::now() + Duration::from_secs(540);
        while self.is_busy() && Instant::now() < deadline {
            self.update();
            thread::sleep(Duration::from_millis(20));
        }
        if !self.last_build_succeeded {
            return Err(self
                .last_error
                .clone()
                .unwrap_or_else(|| "the C++ build failed; see play_logs for diagnostics".to_string()));
        }
        if !exe.is_file() {
            return Err(format!(
                "the C++ build succeeded but {} was not produced",
                exe.display()
            ));
        }
        Ok(exe)
    }

    /// Writes the headless input/dump script for `inspect_runtime_entity` (no `PlaySession` lock needed).
    pub fn prepare_inspect_runtime_entity(
        project: &ProjectFile,
        exe: &Path,
        req: &InspectRuntimeEntityRequest,
    ) -> Result<PreparedInspectRun, String> {
        if !is_res_path(&req.map) {
            return Err(format!("map not found: {}", req.map));
        }
        let cache = project.ensure_cache_dir()?;
        let tmp = ensure_project_cache_subdir(&cache, "tmp")?;
        let stamp = unique_ipc_stamp();
        let script_path = tmp.join(format!("inspect_{stamp}.txt"));

        let mut script = String::new();
        for line in &req.input_lines {
            script.push_str(line);
            script.push('\n');
        }
        let mut dump_paths = Vec::with_capacity(req.dump_frames.len());
        let node_filter = if !req.nodes.is_empty() && !req.nodes.iter().any(|n| n == "*") {
            Some(req.nodes.join(";"))
        } else {
            None
        };
        for &frame in &req.dump_frames {
            let rel = format!(".mercury/tmp/dump_{stamp}_{frame}.json");
            let abs = project.root().join(&rel);
            script.push_str(&format!("{frame} dump {rel}"));
            if let Some(ref filter) = node_filter {
                script.push(' ');
                script.push_str(filter);
            }
            script.push('\n');
            dump_paths.push((frame, abs));
        }
        script.push_str(&format!("{} quit\n", req.frames));
        write_file_atomic(&script_path, script.as_bytes())
            .map_err(|_| "could not write the input script to the project cache".to_string())?;

        let args = vec![
            exe.to_string_lossy().into_owned(),
            project.file().to_string_lossy().into_owned(),
            "--map".to_string(),
            req.map.clone(),
            "--headless".to_string(),
            "--frames".to_string(),
            (req.frames + 1).to_string(),
        ];
        let env = vec![format!("MERCURY_INPUT_SCRIPT={}", script_path.display())];
        Ok(PreparedInspectRun {
            script_path,
            dump_paths,
            args,
            env,
            project_root: project.root().to_path_buf(),
            frames: req.frames,
        })
    }

    /// Spawns the headless player for a prepared `inspect_runtime_entity` run (no lock needed).
    pub fn run_prepared_inspect_headless(
        prepared: &PreparedInspectRun,
    ) -> Result<(i32, Vec<String>), String> {
        let mut logs = Vec::new();
        let code = cmake_build::run_command_streaming(
            &prepared.args,
            Some(&prepared.project_root),
            &prepared.env,
            None,
            Some(Duration::from_secs(120)),
            |line| logs.push(line),
        );
        let _ = fs::remove_file(&prepared.script_path);
        let exit_code = code?;
        Ok((exit_code, logs))
    }

    /// Reads, parses, and cleans up dump JSON files from a prepared `inspect_runtime_entity` run.
    pub fn collect_inspect_dumps(
        prepared: &PreparedInspectRun,
        exit_code: i32,
        logs: Vec<String>,
    ) -> JsonValue {
        let mut dumps = serde_json::Map::new();
        for (frame, path) in &prepared.dump_paths {
            if let Ok(text) = fs::read_to_string(path)
                && let Ok(val) = serde_json::from_str::<JsonValue>(&text)
            {
                dumps.insert(frame.to_string(), val);
            }
            let _ = fs::remove_file(path);
        }
        json!({
            "ok": exit_code == 0,
            "exit_code": exit_code,
            "frames_run": prepared.frames,
            "dumps": JsonValue::Object(dumps),
            "logs": logs,
        })
    }

    /// `inspect_runtime_entity`: runs a short-lived headless player with `MERCURY_INPUT_SCRIPT`
    /// and collects JSON runtime dumps at the requested frames.
    pub fn inspect_runtime_entity(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        req: &InspectRuntimeEntityRequest,
    ) -> Result<JsonValue, String> {
        if !is_res_path(&req.map) {
            return Err(format!("map not found: {}", req.map));
        }
        let exe = self.resolve_headless_executable(project, trust)?;
        let prepared = Self::prepare_inspect_runtime_entity(project, &exe, req)?;
        let (exit_code, logs) = Self::run_prepared_inspect_headless(&prepared)?;
        Ok(Self::collect_inspect_dumps(&prepared, exit_code, logs))
    }

    /// Runs a headless `test_gameplay` pass using an already-resolved executable (no lock needed).
    pub fn run_test_gameplay_with_exe(
        project: &ProjectFile,
        exe: &Path,
        req: &TestGameplayRequest,
    ) -> Result<JsonValue, String> {
        let cache = project.ensure_cache_dir()?;
        let tmp = ensure_project_cache_subdir(&cache, "tmp")?;
        let stamp = unique_ipc_stamp();
        let script_path = tmp.join(format!("test_gameplay_{stamp}.txt"));

        let mut script = String::new();
        for line in &req.input_lines {
            script.push_str(line);
            script.push('\n');
        }
        let mut dump_frames: BTreeMap<u32, PathBuf> = BTreeMap::new();
        for &f in &req.dump_frames {
            let rel = format!(".mercury/tmp/tg_dump_{stamp}_{f}.json");
            script.push_str(&format!("{f} dump {rel}\n"));
            dump_frames.insert(f, project.root().join(rel));
        }
        for spec in &req.assertions {
            dump_frames.entry(spec.at_frame).or_insert_with(|| {
                let rel = format!(".mercury/tmp/tg_dump_{stamp}_{}.json", spec.at_frame);
                script.push_str(&format!("{} dump {rel}\n", spec.at_frame));
                project.root().join(rel)
            });
        }
        let mut capture_paths: BTreeMap<u32, PathBuf> = BTreeMap::new();
        for &f in &req.capture_frames {
            let rel = format!(".mercury/tmp/tg_cap_{stamp}_{f}.png");
            script.push_str(&format!("{f} capture {rel}\n"));
            capture_paths.insert(f, project.root().join(rel));
        }
        script.push_str(&format!("{} quit\n", req.frames));
        write_file_atomic(&script_path, script.as_bytes())
            .map_err(|_| "could not write gameplay test script".to_string())?;

        let args = vec![
            exe.to_string_lossy().into_owned(),
            project.file().to_string_lossy().into_owned(),
            "--map".to_string(),
            req.map.clone(),
            "--headless".to_string(),
            "--frames".to_string(),
            (req.frames + 5).to_string(),
        ];
        let env = vec![format!("MERCURY_INPUT_SCRIPT={}", script_path.display())];
        let mut logs = Vec::new();
        let code = cmake_build::run_command_streaming(
            &args,
            Some(project.root()),
            &env,
            None,
            Some(Duration::from_secs(180)),
            |line| logs.push(line),
        );
        let _ = fs::remove_file(&script_path);
        let exit_code = code?;

        let mut dumps = BTreeMap::new();
        let mut dumps_json = serde_json::Map::new();
        for (frame, path) in dump_frames {
            if let Ok(text) = fs::read_to_string(&path)
                && let Ok(dj) = serde_json::from_str::<JsonValue>(&text)
            {
                dumps_json.insert(frame.to_string(), dj.clone());
                dumps.insert(frame, dj);
            }
            let _ = fs::remove_file(&path);
        }

        let mut captures = Vec::new();
        for (frame, path) in capture_paths {
            if let Ok(meta) = fs::metadata(&path)
                && meta.len() > 0
            {
                captures.push(json!({
                    "frame": frame,
                    "label": format!("frame_{frame}.png"),
                    "bytes": meta.len(),
                }));
            }
            let _ = fs::remove_file(&path);
        }

        let mut results = Vec::new();
        let mut failed = 0usize;
        for spec in &req.assertions {
            let r = evaluate_assertion(spec, &dumps);
            if !r.get("passed").and_then(JsonValue::as_bool).unwrap_or(false) {
                failed += 1;
            }
            results.push(r);
        }
        Ok(json!({
            "ok": exit_code == 0 && failed == 0,
            "exit_code": exit_code,
            "failed_assertions": failed,
            "assertions": results,
            "dumps": JsonValue::Object(dumps_json),
            "captures": captures,
            "logs": logs,
        }))
    }

    /// `test_gameplay`: runs a scripted headless gameplay test and evaluates all assertions.
    pub fn test_gameplay(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        req: &TestGameplayRequest,
    ) -> Result<JsonValue, String> {
        let exe = self.resolve_headless_executable(project, trust)?;
        Self::run_test_gameplay_with_exe(project, &exe, req)
    }

    /// Runs a headless `profile_simulation_frame` pass using an already-resolved executable (no lock needed).
    pub fn run_profile_simulation_frame_with_exe(
        project: &ProjectFile,
        exe: &Path,
        req: &ProfileSimRequest,
    ) -> Result<JsonValue, String> {
        let cache = project.ensure_cache_dir()?;
        let tmp = ensure_project_cache_subdir(&cache, "tmp")?;
        let bench_path = tmp.join(format!("bench_{}.json", unique_ipc_stamp()));
        let _ = fs::remove_file(&bench_path);

        let total_frames = req.warmup_frames + req.frames + 30;
        let args = vec![
            exe.to_string_lossy().into_owned(),
            project.file().to_string_lossy().into_owned(),
            "--map".to_string(),
            req.map.clone(),
            "--headless".to_string(),
            "--frames".to_string(),
            total_frames.to_string(),
        ];
        let mut env = vec![
            format!("MERCURY_BENCH_WARMUP={}", req.warmup_frames),
            format!("MERCURY_BENCH_FRAMES={}", req.frames),
            format!("MERCURY_BENCH_JSON_OUT={}", bench_path.display()),
        ];
        if req.fixed_dt {
            env.push("MERCURY_FIXED_DT=1".to_string());
        }
        let mut logs = Vec::new();
        let exit_code = cmake_build::run_command_streaming(
            &args,
            Some(project.root()),
            &env,
            None,
            Some(Duration::from_secs(180)),
            |line| logs.push(line),
        )?;
        let bench_text = fs::read_to_string(&bench_path);
        let _ = fs::remove_file(&bench_path);
        let bench_json = bench_text
            .ok()
            .and_then(|t| serde_json::from_str::<JsonValue>(&t).ok())
            .unwrap_or_else(|| json!({}));
        Ok(json!({
            "ok": exit_code == 0,
            "exit_code": exit_code,
            "profile": bench_json,
            "logs": logs,
        }))
    }

    /// `profile_simulation_frame`: runs a headless benchmark pass and returns the bench JSON.
    pub fn profile_simulation_frame(
        &mut self,
        project: &ProjectFile,
        trust: &ProjectTrust,
        req: &ProfileSimRequest,
    ) -> Result<JsonValue, String> {
        let exe = self.resolve_headless_executable(project, trust)?;
        Self::run_profile_simulation_frame_with_exe(project, &exe, req)
    }
}

impl Drop for PlaySession {
    fn drop(&mut self) {
        self.stop();
    }
}
