// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Clean trait-backed RPC host backends (`RpcHost`, `CoreUiHost`, `BuildPlayHost`,
//! `SceneRuntimeHost`, and optional `LegacyToolFallback`), plus built-in console
//! ring buffer and project snapshot DTOs.

use std::collections::VecDeque;
use std::future::Future;
use std::path::{Path, PathBuf};
use std::pin::Pin;
use std::sync::{Arc, Mutex};

use mercury_schema::SchemaRegistry;
use mercury_vcs::VcsManager;
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};

/// One PNG image returned alongside a tool's JSON payload.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ToolImage {
    pub data: Vec<u8>,
    pub label: String,
}

/// Result of invoking one editor RPC tool.
#[derive(Debug, Clone, PartialEq)]
pub struct ToolOutput {
    pub ok: bool,
    pub result: JsonValue,
    pub images: Vec<ToolImage>,
}

impl ToolOutput {
    pub fn ok(result: JsonValue) -> Self {
        Self {
            ok: true,
            result,
            images: Vec::new(),
        }
    }

    pub fn ok_with_images(result: JsonValue, images: Vec<ToolImage>) -> Self {
        Self {
            ok: true,
            result,
            images,
        }
    }

    pub fn err(message: impl Into<String>) -> Self {
        Self {
            ok: false,
            result: json!({"error": message.into()}),
            images: Vec::new(),
        }
    }

    pub fn err_with_suggestion(
        message: impl Into<String>,
        suggestion: impl Into<String>,
    ) -> Self {
        let sug = suggestion.into();
        let mut obj = json!({"error": message.into()});
        if !sug.is_empty() {
            obj["suggestion"] = JsonValue::String(sug);
        }
        Self {
            ok: false,
            result: obj,
            images: Vec::new(),
        }
    }

    pub fn result_json(&self) -> String {
        serde_json::to_string(&self.result).unwrap_or_else(|_| "{}".to_owned())
    }
}

/// Per-call context passed by the gRPC server to [`RpcHost::invoke`].
#[derive(Debug, Clone)]
pub struct CallContext {
    pub client: String,
    pub read_only: bool,
    pub server_endpoint: String,
    pub editor_version: String,
}

/// Boxed async future returned by [`RpcHost::invoke`].
pub type ToolFuture<'a> = Pin<Box<dyn Future<Output = ToolOutput> + Send + 'a>>;

/// Lowest-level host interface called by `RpcServer` for each tool/resource call.
///
/// [`crate::tools::RpcToolRouter`] implements `RpcHost` using the clean domain
/// traits below; tests can also supply lightweight mock `RpcHost` implementations.
pub trait RpcHost: Send + Sync {
    fn invoke<'a>(
        &'a self,
        ctx: CallContext,
        tool: &'a str,
        args_json: &'a str,
    ) -> ToolFuture<'a>;

    /// Optional hook to report current scene undo depth for `ActivityJournal`.
    fn undo_depth(&self) -> usize {
        0
    }

    /// Optional hook to report the currently open project root (used for consent
    /// grant scoping and activity journal JSONL path).
    fn project_root(&self) -> Option<PathBuf> {
        None
    }
}

// ------------------------------------------------------------ Console model --

/// Log severity level matching C++ `Mercury::Console::Level`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ConsoleLevel {
    Info,
    Warning,
    Error,
}

impl ConsoleLevel {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Info => "info",
            Self::Warning => "warning",
            Self::Error => "error",
        }
    }

    pub fn parse_str(s: &str) -> Option<Self> {
        match s {
            "info" => Some(Self::Info),
            "warning" => Some(Self::Warning),
            "error" => Some(Self::Error),
            _ => None,
        }
    }
}

/// Log source matching C++ `Mercury::Console::Source`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ConsoleSource {
    Editor,
    Build,
    Game,
    Lore,
    Git,
}

impl ConsoleSource {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Editor => "editor",
            Self::Build => "build",
            Self::Game => "game",
            Self::Lore => "lore",
            Self::Git => "git",
        }
    }
}

/// One structured console log entry.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsoleEntryData {
    pub seq: u64,
    pub level: ConsoleLevel,
    pub source: ConsoleSource,
    pub text: String,
}

/// Paginated console slice returned by `read_console` / `play_logs`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConsolePage {
    pub entries: Vec<ConsoleEntryData>,
    pub next_cursor: u64,
    pub truncated: bool,
    pub dropped: u64,
}

impl ConsolePage {
    pub fn to_json(&self) -> JsonValue {
        let entries: Vec<JsonValue> = self
            .entries
            .iter()
            .map(|e| {
                json!({
                    "seq": e.seq,
                    "level": e.level.as_str(),
                    "source": e.source.as_str(),
                    "text": e.text,
                })
            })
            .collect();
        json!({
            "entries": entries,
            "next_cursor": self.next_cursor,
            "truncated": self.truncated,
            "dropped": self.dropped,
        })
    }
}

/// Thread-safe ring buffer of console entries usable by `mercury-editor` and tests.
pub struct ConsoleBuffer {
    capacity: usize,
    inner: Mutex<ConsoleBufferInner>,
}

struct ConsoleBufferInner {
    next_seq: u64,
    entries: VecDeque<ConsoleEntryData>,
}

impl Default for ConsoleBuffer {
    fn default() -> Self {
        Self::new(4096)
    }
}

impl ConsoleBuffer {
    pub fn new(capacity: usize) -> Self {
        Self {
            capacity: capacity.max(1),
            inner: Mutex::new(ConsoleBufferInner {
                next_seq: 1,
                entries: VecDeque::new(),
            }),
        }
    }

    pub fn push(&self, level: ConsoleLevel, source: ConsoleSource, text: impl Into<String>) -> u64 {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let seq = g.next_seq;
        g.next_seq += 1;
        if g.entries.len() >= self.capacity {
            g.entries.pop_front();
        }
        g.entries.push_back(ConsoleEntryData {
            seq,
            level,
            source,
            text: text.into(),
        });
        seq
    }

    pub fn latest_cursor(&self) -> u64 {
        let g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        g.next_seq
    }

    pub fn read_from(
        &self,
        cursor: Option<u64>,
        min_level: ConsoleLevel,
        sources: Option<&[ConsoleSource]>,
        levels: Option<&[ConsoleLevel]>,
        limit: usize,
    ) -> ConsolePage {
        let g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let oldest_seq = g.entries.front().map(|e| e.seq).unwrap_or(g.next_seq);
        let dropped = match cursor {
            Some(c) if c > 0 && c < oldest_seq => oldest_seq - c,
            _ => 0,
        };

        let matching: Vec<&ConsoleEntryData> = g
            .entries
            .iter()
            .filter(|e| {
                if let Some(c) = cursor
                    && e.seq < c
                {
                    return false;
                }
                if e.level < min_level {
                    return false;
                }
                if let Some(srcs) = sources
                    && !srcs.contains(&e.source)
                {
                    return false;
                }
                if let Some(lvls) = levels
                    && !lvls.contains(&e.level)
                {
                    return false;
                }
                true
            })
            .collect();

        let (selected, truncated) = if cursor.is_some() {
            if matching.len() > limit {
                (&matching[..limit], true)
            } else {
                (&matching[..], false)
            }
        } else if matching.len() > limit {
            (&matching[matching.len() - limit..], true)
        } else {
            (&matching[..], false)
        };

        let entries: Vec<ConsoleEntryData> = selected.iter().map(|e| (*e).clone()).collect();
        let next_cursor = if truncated && cursor.is_some() {
            entries.last().map(|e| e.seq + 1).unwrap_or(g.next_seq)
        } else {
            g.next_seq
        };

        ConsolePage {
            entries,
            next_cursor,
            truncated,
            dropped,
        }
    }
}

// ----------------------------------------------------------- Project snapshot

/// Open project metadata exposed by [`CoreUiHost`].
#[derive(Debug, Clone, PartialEq)]
pub struct ProjectSnapshot {
    pub name: String,
    pub root: PathBuf,
    pub project_file: PathBuf,
    pub main_map: String,
    pub open_map: String,
    pub map_dirty: bool,
    pub window_width: i32,
    pub window_height: i32,
    pub gravity: [f32; 3],
    pub tick_rate: i32,
    pub build_target: String,
    pub layer_names: Vec<String>,
    pub tags: Vec<String>,
    pub input_actions_path: String,
}

impl Default for ProjectSnapshot {
    fn default() -> Self {
        Self {
            name: String::new(),
            root: PathBuf::new(),
            project_file: PathBuf::new(),
            main_map: String::new(),
            open_map: String::new(),
            map_dirty: false,
            window_width: 1280,
            window_height: 720,
            gravity: [0.0, -9.81, 0.0],
            tick_rate: 60,
            build_target: String::new(),
            layer_names: Vec::new(),
            tags: Vec::new(),
            input_actions_path: String::new(),
        }
    }
}

impl ProjectSnapshot {
    /// Loads a `ProjectSnapshot` directly from a `.mproj` file on disk using
    /// `mercury-mtext`.
    pub fn load_from_dir(project_root: &Path) -> Option<Self> {
        let project_file = find_mproj_file(project_root)?;
        let doc = mercury_mtext::load_file(&project_file).ok()?;
        let mut snap = Self {
            root: project_root.to_path_buf(),
            project_file,
            ..Self::default()
        };

        if let Some(sec) = doc.find("project") {
            let n = mercury_mtext::get_string_key(sec, "name", "");
            if !n.is_empty() {
                snap.name = n;
            }
            let m = mercury_mtext::get_string_key(sec, "main_map", "");
            if !m.is_empty() {
                snap.main_map = m;
            }
            if let Some(mercury_mtext::Value::Int(w)) = mercury_mtext::find_key(sec, "window_width")
            {
                snap.window_width = *w as i32;
            }
            if let Some(mercury_mtext::Value::Int(h)) =
                mercury_mtext::find_key(sec, "window_height")
            {
                snap.window_height = *h as i32;
            }
        }
        if let Some(sec) = doc.find("window") {
            if let Some(mercury_mtext::Value::Int(w)) = mercury_mtext::find_key(sec, "width") {
                snap.window_width = *w as i32;
            }
            if let Some(mercury_mtext::Value::Int(h)) = mercury_mtext::find_key(sec, "height") {
                snap.window_height = *h as i32;
            }
        }
        if let Some(sec) = doc.find("physics") {
            if let Some(mercury_mtext::Value::Vec3(v)) = mercury_mtext::find_key(sec, "gravity") {
                snap.gravity = [v.x, v.y, v.z];
            }
            if let Some(mercury_mtext::Value::Int(r)) = mercury_mtext::find_key(sec, "tick_rate") {
                snap.tick_rate = *r as i32;
            }
        }
        if let Some(sec) = doc.find("build") {
            let t = mercury_mtext::get_string_key(sec, "target", "");
            if !t.is_empty() {
                snap.build_target = t;
            }
        }
        if let Some(sec) = doc.find("input") {
            let p = mercury_mtext::get_string_key(sec, "actions", "");
            if !p.is_empty() {
                snap.input_actions_path = p;
            }
        }
        if let Some(sec) = doc.find("layers")
            && let Some(mercury_mtext::Value::Array(arr)) = mercury_mtext::find_key(sec, "names")
        {
            snap.layer_names = arr
                .iter()
                .map(|v| match v {
                    mercury_mtext::Value::String(s) => s.clone(),
                    _ => String::new(),
                })
                .collect();
        }
        if let Some(sec) = doc.find("tags")
            && let Some(mercury_mtext::Value::Array(arr)) = mercury_mtext::find_key(sec, "names")
        {
            snap.tags = arr
                .iter()
                .filter_map(|v| match v {
                    mercury_mtext::Value::String(s) if !s.is_empty() => Some(s.clone()),
                    _ => None,
                })
                .collect();
        }
        Some(snap)
    }
}

/// Finds the first `.mproj` file in `dir`.
pub fn find_mproj_file(dir: &Path) -> Option<PathBuf> {
    let entries = std::fs::read_dir(dir).ok()?;
    let mut candidates: Vec<PathBuf> = entries
        .flatten()
        .map(|e| e.path())
        .filter(|p| p.is_file() && p.extension().and_then(|s| s.to_str()) == Some("mproj"))
        .collect();
    candidates.sort();
    candidates.into_iter().next()
}

// ------------------------------------------------------------ Domain traits --

/// Core editor/UI state, console, crash reports, flamegraph, SDK/examples paths,
/// schema registry, and VCS hooks.
pub trait CoreUiHost: Send + Sync {
    /// Returns the currently open project snapshot, if any.
    fn project(&self) -> Option<ProjectSnapshot> {
        None
    }

    /// Returns the live component/asset `SchemaRegistry` used by
    /// `validate_project`, `get_component_schema`, and `mercury://project/schema`.
    fn schema_registry(&self) -> SchemaRegistry {
        SchemaRegistry::new()
    }

    /// Reads console entries (for `read_console` and `play_logs`).
    fn read_console(
        &self,
        _cursor: Option<u64>,
        _min_level: ConsoleLevel,
        _sources: Option<&[ConsoleSource]>,
        _levels: Option<&[ConsoleLevel]>,
        _limit: usize,
    ) -> ConsolePage {
        ConsolePage {
            entries: Vec::new(),
            next_cursor: 1,
            truncated: false,
            dropped: 0,
        }
    }

    /// Returns the latest console sequence cursor (for cursor-ahead validation).
    fn console_latest_cursor(&self) -> u64 {
        1
    }

    /// Opens or reloads a map by `res://` path (used by `manage_maps_and_settings`
    /// and `manage_checkpoints` restore).
    fn open_map(&self, _res_path: &str) -> Result<(), String> {
        Err("open_map is not implemented in this host".to_owned())
    }

    /// Notifies the host that `.mproj` settings were updated on disk.
    fn reload_project_metadata(&self) {}

    /// Current scene undo depth for `ActivityJournal`.
    fn undo_depth(&self) -> usize {
        0
    }

    /// Optional currently-open Input Actions editor path (for UI warning).
    fn open_input_actions_window_path(&self) -> Option<String> {
        None
    }

    /// Directories containing Mercury public C++ SDK headers (for `search_api`).
    fn sdk_include_dirs(&self) -> Vec<PathBuf> {
        Vec::new()
    }

    /// Optional path to `examples-index.json` (for `search_examples`).
    fn examples_index_path(&self) -> Option<PathBuf> {
        None
    }

    /// Optional directory containing crash report `.txt` files (for `get_crash_reports`).
    fn crash_reports_dir(&self) -> Option<PathBuf> {
        None
    }

    /// Optional custom flamegraph handler (overrides default empty summary).
    fn get_editor_flamegraph(&self, _args: &JsonValue) -> Option<ToolOutput> {
        None
    }

    /// Optional custom panel capture handler (overrides default panel list / error).
    fn capture_editor_panel(&self, _args: &JsonValue) -> Option<ToolOutput> {
        None
    }

    /// Optional VCS manager handle for `manage_checkpoints`. When `None`, the
    /// tool auto-detects Git in `project.root` using `mercury_vcs::VcsManager`.
    fn vcs_manager(&self) -> Option<Arc<Mutex<VcsManager>>> {
        None
    }
}

/// Build, script scaffolding, packaging, Play session, live hot-reload, and
/// headless gameplay testing / profiling backend.
pub trait BuildPlayHost: Send + Sync {
    fn invoke_build_play<'a>(
        &'a self,
        tool: &'a str,
        args: &'a JsonValue,
    ) -> ToolFuture<'a> {
        let tool_name = tool.to_owned();
        let _ = args;
        Box::pin(async move {
            ToolOutput::err(format!(
                "tool '{tool_name}' is not supported by this BuildPlayHost"
            ))
        })
    }
}

/// Scene inspection, scene editing, spatial queries, asset preview/creation,
/// UI preview, viewport capture, and light-probe baking backend.
pub trait SceneRuntimeHost: Send + Sync {
    fn invoke_scene<'a>(
        &'a self,
        tool: &'a str,
        args: &'a JsonValue,
    ) -> ToolFuture<'a> {
        let tool_name = tool.to_owned();
        let _ = args;
        Box::pin(async move {
            ToolOutput::err(format!(
                "tool '{tool_name}' is not supported by this SceneRuntimeHost"
            ))
        })
    }
}

/// Optional fallback callback invoked during transition when a scene/build tool
/// is not handled directly by `BuildPlayHost` or `SceneRuntimeHost`.
pub type LegacyToolFallback =
    Arc<dyn Fn(&str, &str) -> Result<ToolOutput, String> + Send + Sync>;

/// Wraps a simple JSON-only fallback `Fn(&str, &str) -> Result<String, String>`
/// into a [`LegacyToolFallback`].
pub fn legacy_json_fallback<F>(f: F) -> LegacyToolFallback
where
    F: Fn(&str, &str) -> Result<String, String> + Send + Sync + 'static,
{
    Arc::new(move |tool: &str, args_json: &str| {
        let raw = f(tool, args_json)?;
        let parsed = serde_json::from_str::<JsonValue>(&raw)
            .unwrap_or_else(|_| json!({"raw": raw}));
        Ok(ToolOutput::ok(parsed))
    })
}

/// Default no-op `CoreUiHost` useful for tests and minimal servers.
#[derive(Default)]
pub struct DefaultCoreUiHost {
    pub project: Mutex<Option<ProjectSnapshot>>,
    pub console: ConsoleBuffer,
    pub schema: Mutex<SchemaRegistry>,
    pub sdk_dirs: Mutex<Vec<PathBuf>>,
    pub examples_index: Mutex<Option<PathBuf>>,
    pub crash_dir: Mutex<Option<PathBuf>>,
}

impl DefaultCoreUiHost {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn with_project_dir(project_root: &Path) -> Self {
        let host = Self::new();
        if let Some(snap) = ProjectSnapshot::load_from_dir(project_root) {
            *host.project.lock().unwrap_or_else(|e| e.into_inner()) = Some(snap);
        }
        host
    }
}

impl CoreUiHost for DefaultCoreUiHost {
    fn project(&self) -> Option<ProjectSnapshot> {
        self.project.lock().unwrap_or_else(|e| e.into_inner()).clone()
    }

    fn schema_registry(&self) -> SchemaRegistry {
        self.schema.lock().unwrap_or_else(|e| e.into_inner()).clone()
    }

    fn read_console(
        &self,
        cursor: Option<u64>,
        min_level: ConsoleLevel,
        sources: Option<&[ConsoleSource]>,
        levels: Option<&[ConsoleLevel]>,
        limit: usize,
    ) -> ConsolePage {
        self.console
            .read_from(cursor, min_level, sources, levels, limit)
    }

    fn console_latest_cursor(&self) -> u64 {
        self.console.latest_cursor()
    }

    fn reload_project_metadata(&self) {
        let root = self
            .project
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .as_ref()
            .map(|p| p.root.clone());
        if let Some(root) = root
            && let Some(mut reloaded) = ProjectSnapshot::load_from_dir(&root)
        {
            let mut g = self.project.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(prev) = g.as_ref() {
                reloaded.open_map = prev.open_map.clone();
                reloaded.map_dirty = prev.map_dirty;
            }
            *g = Some(reloaded);
        }
    }

    fn open_map(&self, res_path: &str) -> Result<(), String> {
        let mut g = self.project.lock().unwrap_or_else(|e| e.into_inner());
        let Some(proj) = g.as_mut() else {
            return Err("no project is open".to_owned());
        };
        let Some(abs) = crate::util::resolve_res_path(&proj.root, res_path) else {
            return Err(format!("invalid map path: {res_path}"));
        };
        if !abs.is_file() {
            return Err(format!("could not open {res_path}"));
        }
        proj.open_map = res_path.to_owned();
        proj.map_dirty = false;
        Ok(())
    }

    fn sdk_include_dirs(&self) -> Vec<PathBuf> {
        self.sdk_dirs
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    fn examples_index_path(&self) -> Option<PathBuf> {
        self.examples_index
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    fn crash_reports_dir(&self) -> Option<PathBuf> {
        self.crash_dir
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }
}
