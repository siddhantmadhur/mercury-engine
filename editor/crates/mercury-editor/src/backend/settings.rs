// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Per-user Mercury Editor preferences (`editor.cfg` in canonical `mtext` TOML
//! format 2) and CLI updater state helpers.
//!
//! Ported 1:1 from C++ `editor/editor_settings.{h,cc}` and `editor/updater.{h,cc}`.

use std::collections::BTreeMap;
use std::env;
use std::fmt::Write as _;
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};

use super::telemetry::{
    CURRENT_PRIVACY_POLICY_VERSION, PRIVACY_POLICY_URL, TelemetryPreferences,
    effective_telemetry_preferences, is_disabled_by_env, needs_privacy_policy_agreement,
    write_file_atomic,
};

pub const MIN_CONSOLE_TEXT_SCALE: i32 = 50;
pub const MAX_CONSOLE_TEXT_SCALE: i32 = 300;
pub const MAX_RECENT_PROJECTS: usize = 10;
pub const DEFAULT_RPC_PORT: i32 = 49152;
pub const DEFAULT_LORE_SERVER: &str = "lore://127.0.0.1:41337";

const MTEXT_FORMAT_VERSION: i64 = 2;
const EDITOR_VERSION: &str = env!("CARGO_PKG_VERSION");

/// Saved position, size, and maximized state for a top-level editor window.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct WindowGeometry {
    pub has_geometry: bool,
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
    pub maximized: bool,
}

/// Script kind remembered for the New Script dialog (`editor/templates.h`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum ScriptKind {
    #[default]
    CppBehaviour,
    CppSystem,
    CppEditorSystem,
}

impl ScriptKind {
    pub const fn as_name(self) -> &'static str {
        match self {
            Self::CppBehaviour => "cpp_behaviour",
            Self::CppSystem => "cpp_system",
            Self::CppEditorSystem => "cpp_editor_system",
        }
    }

    /// Parses a config spelling; unknown names (including legacy `"angel_script"`)
    /// fall back to [`ScriptKind::CppBehaviour`].
    pub fn from_name(name: &str) -> Self {
        match name {
            "cpp_system" => Self::CppSystem,
            "cpp_editor_system" => Self::CppEditorSystem,
            _ => Self::CppBehaviour,
        }
    }
}

/// Local consent scope granted to an RPC client for a specific project.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum RpcClientScope {
    Deny,
    #[default]
    ReadOnly,
    AssetsAndScripts,
    Full,
}

impl RpcClientScope {
    pub const fn as_name(self) -> &'static str {
        match self {
            Self::Deny => "deny",
            Self::ReadOnly => "read",
            Self::AssetsAndScripts => "assets",
            Self::Full => "full",
        }
    }

    pub fn from_name(name: &str) -> Self {
        match name {
            "deny" => Self::Deny,
            "assets" => Self::AssetsAndScripts,
            "full" => Self::Full,
            _ => Self::ReadOnly,
        }
    }
}

/// Per-project, per-client local RPC consent grant.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RpcClientGrant {
    /// Canonical project root, or `"*"` when no project is open.
    pub project_root: String,
    pub client: String,
    pub scope: RpcClientScope,
    /// Optional per-client override for global `rpc_review_edits`.
    pub review_edits: Option<bool>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct CfgStamp {
    mtime: SystemTime,
    size: u64,
}

/// Per-user editor preferences persisted at `~/.config/mercury/editor.cfg`
/// (`$XDG_CONFIG_HOME/mercury/editor.cfg` on Unix/macOS,
/// `%APPDATA%\Mercury\editor.cfg` on Windows).
#[derive(Clone, Debug)]
pub struct EditorSettings {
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

    // Docked panel open/closed state
    pub show_hierarchy: bool,
    pub show_scene: bool,
    pub show_inspector: bool,
    pub show_project: bool,
    pub show_console: bool,
    pub show_vcs: bool,
    pub show_ui_builder: bool,
    pub show_input_actions: bool,
    pub show_animator: bool,
    pub show_flamegraph: bool,

    // Detached popout window open/closed state
    pub popout_camera_preview: bool,
    pub popout_ui_builder: bool,
    pub popout_input_actions: bool,
    pub popout_animator: bool,

    // Legacy / docked layout perspective string
    pub aui_perspective: String,

    // Top-level window geometries
    pub editor_window: WindowGeometry,
    pub launcher_window: WindowGeometry,
    pub camera_preview_window: WindowGeometry,
    pub ui_builder_window: WindowGeometry,
    pub input_actions_window: WindowGeometry,
    pub animator_window: WindowGeometry,

    // VCS preferences
    pub lore_executable: String,
    pub lore_server: String,
    pub git_executable: String,
    pub git_pull_rebase: bool,
    pub vcs_backend: String,

    // Local RPC server preferences
    pub rpc_enabled: bool,
    pub rpc_port: i32,
    pub rpc_ephemeral: bool,
    pub rpc_allow_edits: bool,
    pub rpc_require_client_approval: bool,
    pub rpc_approval_timeout_secs: i32,
    pub rpc_review_edits: bool,
    pub rpc_review_timeout_secs: i32,
    pub rpc_client_grants: Vec<RpcClientGrant>,

    // Granular opt-in telemetry preferences & Privacy Policy tracking
    pub telemetry_crash_reports: bool,
    pub telemetry_session_health: bool,
    pub telemetry_performance_traces: bool,
    pub telemetry_product_usage: bool,
    pub privacy_policy_version: i32,

    // Legacy opt-in flags kept in sync for v1 migration & backwards compatibility
    pub error_reporting_enabled: bool,
    pub error_reporting_prompted: bool,

    // CLI-driven updater settings
    pub auto_check_updates: bool,
    pub update_channel: String,
    pub update_check_interval_hours: i32,

    // Project trust & layout migration dismissals
    pub trusted_projects: Vec<String>,
    pub distrusted_projects: Vec<String>,
    pub dismissed_layout_migrations: Vec<String>,

    // Disk-stamp tracking for multi-instance trust merging
    loaded_from_disk: bool,
    disk_cfg_stamp: Option<CfgStamp>,
    dirty_trust_decisions: Vec<(String, bool)>,
}

impl Default for EditorSettings {
    fn default() -> Self {
        Self {
            external_editor: String::new(),
            open_script_after_create: true,
            new_script_kind: ScriptKind::CppBehaviour,
            console_text_scale: 100,
            theme: "dark".to_owned(),
            show_metal_hud: false,
            pack_size_mb: 256,
            pack_compression: "balanced".to_owned(),
            pack_all_files: false,
            recent_projects: Vec::new(),

            show_hierarchy: true,
            show_scene: true,
            show_inspector: true,
            show_project: true,
            show_console: true,
            show_vcs: true,
            show_ui_builder: false,
            show_input_actions: false,
            show_animator: false,
            show_flamegraph: false,

            popout_camera_preview: false,
            popout_ui_builder: false,
            popout_input_actions: false,
            popout_animator: false,

            aui_perspective: String::new(),

            editor_window: WindowGeometry::default(),
            launcher_window: WindowGeometry::default(),
            camera_preview_window: WindowGeometry::default(),
            ui_builder_window: WindowGeometry::default(),
            input_actions_window: WindowGeometry::default(),
            animator_window: WindowGeometry::default(),

            lore_executable: String::new(),
            lore_server: DEFAULT_LORE_SERVER.to_owned(),
            git_executable: String::new(),
            git_pull_rebase: false,
            vcs_backend: "auto".to_owned(),

            rpc_enabled: true,
            rpc_port: DEFAULT_RPC_PORT,
            rpc_ephemeral: true,
            rpc_allow_edits: true,
            rpc_require_client_approval: true,
            rpc_approval_timeout_secs: 30,
            rpc_review_edits: false,
            rpc_review_timeout_secs: 600,
            rpc_client_grants: Vec::new(),

            telemetry_crash_reports: false,
            telemetry_session_health: false,
            telemetry_performance_traces: false,
            telemetry_product_usage: false,
            privacy_policy_version: 0,

            error_reporting_enabled: false,
            error_reporting_prompted: false,

            auto_check_updates: true,
            update_channel: "stable".to_owned(),
            update_check_interval_hours: 4,

            trusted_projects: Vec::new(),
            distrusted_projects: Vec::new(),
            dismissed_layout_migrations: Vec::new(),

            loaded_from_disk: false,
            disk_cfg_stamp: None,
            dirty_trust_decisions: Vec::new(),
        }
    }
}

impl EditorSettings {
    /// Resolves the platform config directory matching C++ `EditorSettings::ConfigDir()`.
    pub fn config_dir() -> PathBuf {
        #[cfg(target_os = "windows")]
        {
            if let Some(appdata) = env::var_os("APPDATA")
                && !appdata.is_empty()
            {
                return PathBuf::from(appdata).join("Mercury");
            }
        }
        #[cfg(not(target_os = "windows"))]
        {
            if let Some(xdg) = env::var_os("XDG_CONFIG_HOME")
                && !xdg.is_empty()
            {
                return PathBuf::from(xdg).join("mercury");
            }
            if let Some(home) = env::var_os("HOME")
                && !home.is_empty()
            {
                return PathBuf::from(home).join(".config").join("mercury");
            }
        }
        env::current_dir()
            .unwrap_or_else(|_| PathBuf::from("."))
            .join(".mercury-editor")
    }

    /// Resolves the user's home directory matching C++ `EditorSettings::HomeDir()`.
    pub fn home_dir() -> PathBuf {
        #[cfg(target_os = "windows")]
        let home = env::var_os("USERPROFILE");
        #[cfg(not(target_os = "windows"))]
        let home = env::var_os("HOME");

        home.filter(|h| !h.is_empty())
            .map(PathBuf::from)
            .unwrap_or_else(|| env::current_dir().unwrap_or_else(|_| PathBuf::from(".")))
    }

    pub fn config_file_path() -> PathBuf {
        Self::config_dir().join("editor.cfg")
    }

    /// Canonical project path key matching C++ `EditorSettings::CanonicalProjectPath`.
    ///
    /// Performs `weakly_canonical` semantics (canonicalizing the longest existing
    /// prefix, then lexically normalizing any remaining components).
    pub fn canonical_project_path(root: &Path) -> String {
        let abs = if root.is_absolute() {
            root.to_path_buf()
        } else {
            env::current_dir()
                .map(|cwd| cwd.join(root))
                .unwrap_or_else(|_| root.to_path_buf())
        };

        let mut existing = abs.clone();
        let mut suffix_parts: Vec<std::ffi::OsString> = Vec::new();
        while !existing.exists() {
            let Some(name) = existing.file_name() else {
                break;
            };
            suffix_parts.push(name.to_os_string());
            if !existing.pop() {
                break;
            }
        }

        let mut base = fs::canonicalize(&existing).unwrap_or(existing);
        for part in suffix_parts.into_iter().rev() {
            base.push(part);
        }
        lexically_normalize(&base).to_string_lossy().into_owned()
    }

    pub fn needs_privacy_policy_agreement(&self) -> bool {
        needs_privacy_policy_agreement(self.privacy_policy_version)
    }

    pub fn any_telemetry_enabled(&self) -> bool {
        self.telemetry_crash_reports
            || self.telemetry_session_health
            || self.telemetry_performance_traces
            || self.telemetry_product_usage
    }

    pub fn raw_telemetry_preferences(&self) -> TelemetryPreferences {
        TelemetryPreferences {
            crash_reports: self.telemetry_crash_reports,
            session_health: self.telemetry_session_health,
            performance_traces: self.telemetry_performance_traces,
            product_usage: self.telemetry_product_usage,
        }
    }

    pub fn effective_telemetry_preferences(&self) -> TelemetryPreferences {
        effective_telemetry_preferences(
            self.raw_telemetry_preferences(),
            self.privacy_policy_version,
        )
    }

    /// Loads `editor.cfg` from the platform config directory. Missing or unparseable
    /// files leave defaults intact.
    pub fn load(&mut self) {
        self.load_from_dir(&Self::config_dir());
    }

    /// Loads `editor.cfg` from an explicit directory (useful for isolated tests).
    pub fn load_from_dir(&mut self, dir: &Path) {
        let path = dir.join("editor.cfg");
        self.loaded_from_disk = true;
        self.dirty_trust_decisions.clear();

        if !path.exists() {
            self.disk_cfg_stamp = None;
            return;
        }
        self.disk_cfg_stamp = read_cfg_stamp(&path);

        let Ok(text) = fs::read_to_string(&path) else {
            return;
        };
        let Ok(doc) = mtext_cfg::parse(&text) else {
            return;
        };

        if let Some(editor) = doc.find("editor") {
            self.external_editor = editor.props.get_string("external_editor", "");
            self.open_script_after_create = editor.props.get_bool("open_script_after_create", true);
            self.new_script_kind =
                ScriptKind::from_name(&editor.props.get_string("new_script_kind", "cpp_behaviour"));
            self.console_text_scale = editor
                .props
                .get_int("console_text_scale", 100)
                .clamp(MIN_CONSOLE_TEXT_SCALE as i64, MAX_CONSOLE_TEXT_SCALE as i64)
                as i32;
            let saved_theme = editor.props.get_string("theme", "dark");
            self.theme = if saved_theme.is_empty() {
                "dark".to_owned()
            } else {
                saved_theme
            };
            #[cfg(target_os = "macos")]
            {
                self.show_metal_hud = editor.props.get_bool("show_metal_hud", false);
            }
            self.pack_size_mb = editor.props.get_int("pack_size_mb", 256).max(0) as i32;
            let comp = editor.props.get_string("pack_compression", "balanced");
            self.pack_compression = match comp.as_str() {
                "none" | "fast" | "balanced" | "max" => comp,
                _ => "balanced".to_owned(),
            };
            self.pack_all_files = editor.props.get_bool("pack_all_files", false);
            self.rpc_enabled = editor.props.get_bool("rpc_enabled", true);
            self.rpc_port = editor
                .props
                .get_int("rpc_port", DEFAULT_RPC_PORT as i64)
                .clamp(0, 65535) as i32;
            self.rpc_ephemeral = editor.props.get_bool("rpc_ephemeral", true);
            self.rpc_allow_edits = editor.props.get_bool("rpc_allow_edits", true);
            self.rpc_require_client_approval =
                editor.props.get_bool("rpc_require_client_approval", true);
            self.rpc_approval_timeout_secs = editor
                .props
                .get_int("rpc_approval_timeout_secs", 30)
                .clamp(1, 600) as i32;
            self.rpc_review_edits = editor.props.get_bool("rpc_review_edits", false);
            self.rpc_review_timeout_secs = editor
                .props
                .get_int("rpc_review_timeout_secs", 600)
                .clamp(5, 3600) as i32;
            self.error_reporting_enabled = editor.props.get_bool("error_reporting_enabled", false);
            self.error_reporting_prompted =
                editor.props.get_bool("error_reporting_prompted", false);
            self.privacy_policy_version =
                editor.props.get_int("privacy_policy_version", 0).max(0) as i32;

            let has_granular_telemetry = editor.props.has("telemetry_crash_reports")
                || editor.props.has("telemetry_session_health")
                || editor.props.has("telemetry_performance_traces")
                || editor.props.has("telemetry_product_usage");
            if has_granular_telemetry {
                self.telemetry_crash_reports =
                    editor.props.get_bool("telemetry_crash_reports", false);
                self.telemetry_session_health =
                    editor.props.get_bool("telemetry_session_health", false);
                self.telemetry_performance_traces =
                    editor.props.get_bool("telemetry_performance_traces", false);
                self.telemetry_product_usage =
                    editor.props.get_bool("telemetry_product_usage", false);
            } else {
                // Legacy v1 migration: carry forward crash + session for pre-filling
                // while keeping privacy_policy_version = 0 so sending stays paused.
                self.telemetry_crash_reports = self.error_reporting_enabled;
                self.telemetry_session_health = self.error_reporting_enabled;
                self.telemetry_performance_traces = false;
                self.telemetry_product_usage = false;
            }
        }

        if let Some(windows) = doc.find("windows") {
            self.show_hierarchy = windows.props.get_bool("hierarchy", true);
            self.show_scene = windows.props.get_bool("scene", true);
            self.show_inspector = windows.props.get_bool("inspector", true);
            self.show_project = windows.props.get_bool("project", true);
            self.show_console = windows.props.get_bool("console", true);
            self.show_vcs = if windows.props.has("vcs") {
                windows.props.get_bool("vcs", true)
            } else {
                windows.props.get_bool("lore", true)
            };
            self.show_ui_builder = windows.props.get_bool("ui_builder", false);
            self.show_input_actions = windows.props.get_bool("input_actions", false);
            self.show_animator = windows.props.get_bool("animator", false);
            self.show_flamegraph = windows.props.get_bool("flamegraph", false);
            self.popout_camera_preview = windows.props.get_bool("popout_camera_preview", false);
            self.popout_ui_builder = windows.props.get_bool("popout_ui_builder", false);
            self.popout_input_actions = windows.props.get_bool("popout_input_actions", false);
            self.popout_animator = windows.props.get_bool("popout_animator", false);
            self.aui_perspective = windows.props.get_string("aui_perspective", "");
        }

        for sec in doc.find_all("window_geometry") {
            let id = sec.attrs.get_string("id", "");
            let geom = match id.as_str() {
                "editor" => Some(&mut self.editor_window),
                "launcher" => Some(&mut self.launcher_window),
                "camera_preview" => Some(&mut self.camera_preview_window),
                "ui_builder" => Some(&mut self.ui_builder_window),
                "input_actions" => Some(&mut self.input_actions_window),
                "animator" => Some(&mut self.animator_window),
                _ => None,
            };
            let Some(geom) = geom else { continue };
            let width = sec.props.get_int("width", 0) as i32;
            let height = sec.props.get_int("height", 0) as i32;
            if width <= 0 || height <= 0 {
                continue;
            }
            *geom = WindowGeometry {
                has_geometry: true,
                x: sec.props.get_int("x", 0) as i32,
                y: sec.props.get_int("y", 0) as i32,
                width,
                height,
                maximized: sec.props.get_bool("maximized", false),
            };
        }

        if let Some(lore) = doc.find("lore") {
            self.lore_executable = lore.props.get_string("executable", "");
            let server = lore.props.get_string("server", "");
            if !server.is_empty() {
                self.lore_server = server;
            }
        }

        if let Some(git) = doc.find("git") {
            self.git_executable = git.props.get_string("executable", "");
            self.git_pull_rebase = git.props.get_bool("pull_rebase", false);
        }

        if let Some(vcs) = doc.find("vcs") {
            let backend = vcs.props.get_string("backend", "auto");
            self.vcs_backend = match backend.as_str() {
                "auto" | "git" | "lore" => backend,
                _ => "auto".to_owned(),
            };
        }

        if let Some(updates) = doc.find("updates") {
            self.auto_check_updates = updates.props.get_bool("auto_check", true);
            let ch = updates.props.get_string("channel", "stable");
            self.update_channel = match ch.as_str() {
                "rc" | "nightly" => ch,
                _ => "stable".to_owned(),
            };
            self.update_check_interval_hours =
                updates.props.get_int("interval_hours", 4).clamp(1, 168) as i32;
        }

        self.rpc_client_grants.clear();
        for sec in doc.find_all("rpc_client_grant") {
            let client = sec.props.get_string("client", "");
            if client.is_empty() {
                continue;
            }
            let review_edits = if sec.props.has("review_edits") {
                Some(sec.props.get_bool("review_edits", false))
            } else {
                None
            };
            self.rpc_client_grants.push(RpcClientGrant {
                project_root: sec.props.get_string("project", ""),
                client,
                scope: RpcClientScope::from_name(&sec.props.get_string("scope", "read")),
                review_edits,
            });
        }

        if let Some(trust) = doc.find("trust") {
            self.trusted_projects = trust.props.get_string_array("trusted");
            self.distrusted_projects = trust.props.get_string_array("distrusted");
        }

        if let Some(migration) = doc.find("migration") {
            self.dismissed_layout_migrations = migration.props.get_string_array("dismissed");
        }

        if let Some(recent) = doc.find("recent") {
            self.recent_projects = recent.props.get_string_array("projects");
        }
    }

    /// Reloads `[trust]` from `editor.cfg` when another editor instance changed it
    /// on disk, preserving any unsaved local trust overrides.
    pub fn reload_trust_if_changed(&mut self) -> bool {
        self.reload_trust_if_changed_in(&Self::config_dir())
    }

    pub fn reload_trust_if_changed_in(&mut self, dir: &Path) -> bool {
        if !self.loaded_from_disk {
            return false;
        }
        let path = dir.join("editor.cfg");
        let Some(stamp) = read_cfg_stamp(&path) else {
            return false;
        };
        if self.disk_cfg_stamp == Some(stamp) {
            return false;
        }
        let Some((mut disk_trusted, mut disk_distrusted)) = read_trust_from_file(&path) else {
            return false;
        };
        apply_trust_overrides(
            &mut disk_trusted,
            &mut disk_distrusted,
            &self.dirty_trust_decisions,
        );
        let changed =
            disk_trusted != self.trusted_projects || disk_distrusted != self.distrusted_projects;
        self.trusted_projects = disk_trusted;
        self.distrusted_projects = disk_distrusted;
        self.disk_cfg_stamp = Some(stamp);
        changed
    }

    /// Atomically writes `editor.cfg` into the platform config directory.
    pub fn save(&mut self) -> bool {
        self.save_to_dir(&Self::config_dir())
    }

    /// Atomically writes `editor.cfg` into `dir`.
    pub fn save_to_dir(&mut self, dir: &Path) -> bool {
        let cfg_path = dir.join("editor.cfg");
        let mut save_trusted = self.trusted_projects.clone();
        let mut save_distrusted = self.distrusted_projects.clone();

        if self.loaded_from_disk
            && let Some(stamp) = read_cfg_stamp(&cfg_path)
            && self.disk_cfg_stamp != Some(stamp)
            && let Some((mut disk_trusted, mut disk_distrusted)) = read_trust_from_file(&cfg_path)
        {
            apply_trust_overrides(
                &mut disk_trusted,
                &mut disk_distrusted,
                &self.dirty_trust_decisions,
            );
            save_trusted = disk_trusted;
            save_distrusted = disk_distrusted;
        }

        let mut doc = mtext_cfg::Document::default();
        {
            let editor = doc.add("editor");
            editor.props.set(
                "external_editor",
                mtext_cfg::Value::Str(self.external_editor.clone()),
            );
            editor.props.set(
                "open_script_after_create",
                mtext_cfg::Value::Bool(self.open_script_after_create),
            );
            editor.props.set(
                "new_script_kind",
                mtext_cfg::Value::Str(self.new_script_kind.as_name().to_owned()),
            );
            editor.props.set(
                "console_text_scale",
                mtext_cfg::Value::Int(self.console_text_scale as i64),
            );
            editor.props.set(
                "theme",
                mtext_cfg::Value::Str(if self.theme.is_empty() {
                    "dark".to_owned()
                } else {
                    self.theme.clone()
                }),
            );
            #[cfg(target_os = "macos")]
            editor.props.set(
                "show_metal_hud",
                mtext_cfg::Value::Bool(self.show_metal_hud),
            );
            editor.props.set(
                "pack_size_mb",
                mtext_cfg::Value::Int(self.pack_size_mb as i64),
            );
            editor.props.set(
                "pack_compression",
                mtext_cfg::Value::Str(self.pack_compression.clone()),
            );
            editor.props.set(
                "pack_all_files",
                mtext_cfg::Value::Bool(self.pack_all_files),
            );
            editor
                .props
                .set("rpc_enabled", mtext_cfg::Value::Bool(self.rpc_enabled));
            editor
                .props
                .set("rpc_port", mtext_cfg::Value::Int(self.rpc_port as i64));
            editor
                .props
                .set("rpc_ephemeral", mtext_cfg::Value::Bool(self.rpc_ephemeral));
            editor.props.set(
                "rpc_allow_edits",
                mtext_cfg::Value::Bool(self.rpc_allow_edits),
            );
            editor.props.set(
                "rpc_require_client_approval",
                mtext_cfg::Value::Bool(self.rpc_require_client_approval),
            );
            editor.props.set(
                "rpc_approval_timeout_secs",
                mtext_cfg::Value::Int(self.rpc_approval_timeout_secs.clamp(1, 600) as i64),
            );
            editor.props.set(
                "rpc_review_edits",
                mtext_cfg::Value::Bool(self.rpc_review_edits),
            );
            editor.props.set(
                "rpc_review_timeout_secs",
                mtext_cfg::Value::Int(self.rpc_review_timeout_secs.clamp(5, 3600) as i64),
            );
            editor.props.set(
                "telemetry_crash_reports",
                mtext_cfg::Value::Bool(self.telemetry_crash_reports),
            );
            editor.props.set(
                "telemetry_session_health",
                mtext_cfg::Value::Bool(self.telemetry_session_health),
            );
            editor.props.set(
                "telemetry_performance_traces",
                mtext_cfg::Value::Bool(self.telemetry_performance_traces),
            );
            editor.props.set(
                "telemetry_product_usage",
                mtext_cfg::Value::Bool(self.telemetry_product_usage),
            );
            editor.props.set(
                "privacy_policy_version",
                mtext_cfg::Value::Int(self.privacy_policy_version.max(0) as i64),
            );
            editor.props.set(
                "error_reporting_enabled",
                mtext_cfg::Value::Bool(self.any_telemetry_enabled()),
            );
            editor.props.set(
                "error_reporting_prompted",
                mtext_cfg::Value::Bool(
                    self.error_reporting_prompted || self.privacy_policy_version > 0,
                ),
            );
        }

        doc.add("recent").props.set(
            "projects",
            mtext_cfg::Value::Array(
                self.recent_projects
                    .iter()
                    .cloned()
                    .map(mtext_cfg::Value::Str)
                    .collect(),
            ),
        );

        {
            let trust = doc.add("trust");
            trust.props.set(
                "trusted",
                mtext_cfg::Value::Array(
                    save_trusted
                        .iter()
                        .cloned()
                        .map(mtext_cfg::Value::Str)
                        .collect(),
                ),
            );
            trust.props.set(
                "distrusted",
                mtext_cfg::Value::Array(
                    save_distrusted
                        .iter()
                        .cloned()
                        .map(mtext_cfg::Value::Str)
                        .collect(),
                ),
            );
        }

        if !self.dismissed_layout_migrations.is_empty() {
            doc.add("migration").props.set(
                "dismissed",
                mtext_cfg::Value::Array(
                    self.dismissed_layout_migrations
                        .iter()
                        .cloned()
                        .map(mtext_cfg::Value::Str)
                        .collect(),
                ),
            );
        }

        {
            let windows = doc.add("windows");
            windows
                .props
                .set("hierarchy", mtext_cfg::Value::Bool(self.show_hierarchy));
            windows
                .props
                .set("scene", mtext_cfg::Value::Bool(self.show_scene));
            windows
                .props
                .set("inspector", mtext_cfg::Value::Bool(self.show_inspector));
            windows
                .props
                .set("project", mtext_cfg::Value::Bool(self.show_project));
            windows
                .props
                .set("console", mtext_cfg::Value::Bool(self.show_console));
            windows
                .props
                .set("vcs", mtext_cfg::Value::Bool(self.show_vcs));
            windows
                .props
                .set("ui_builder", mtext_cfg::Value::Bool(self.show_ui_builder));
            windows.props.set(
                "input_actions",
                mtext_cfg::Value::Bool(self.show_input_actions),
            );
            windows
                .props
                .set("animator", mtext_cfg::Value::Bool(self.show_animator));
            windows
                .props
                .set("flamegraph", mtext_cfg::Value::Bool(self.show_flamegraph));
            windows.props.set(
                "popout_camera_preview",
                mtext_cfg::Value::Bool(self.popout_camera_preview),
            );
            windows.props.set(
                "popout_ui_builder",
                mtext_cfg::Value::Bool(self.popout_ui_builder),
            );
            windows.props.set(
                "popout_input_actions",
                mtext_cfg::Value::Bool(self.popout_input_actions),
            );
            windows.props.set(
                "popout_animator",
                mtext_cfg::Value::Bool(self.popout_animator),
            );
            windows.props.set(
                "aui_perspective",
                mtext_cfg::Value::Str(self.aui_perspective.clone()),
            );
        }

        for (id, geom) in [
            ("editor", self.editor_window),
            ("launcher", self.launcher_window),
            ("camera_preview", self.camera_preview_window),
            ("ui_builder", self.ui_builder_window),
            ("input_actions", self.input_actions_window),
            ("animator", self.animator_window),
        ] {
            if !geom.has_geometry || geom.width <= 0 || geom.height <= 0 {
                continue;
            }
            let sec = doc.add("window_geometry");
            sec.attrs.set("id", mtext_cfg::Value::Str(id.to_owned()));
            sec.props.set("x", mtext_cfg::Value::Int(geom.x as i64));
            sec.props.set("y", mtext_cfg::Value::Int(geom.y as i64));
            sec.props
                .set("width", mtext_cfg::Value::Int(geom.width as i64));
            sec.props
                .set("height", mtext_cfg::Value::Int(geom.height as i64));
            sec.props
                .set("maximized", mtext_cfg::Value::Bool(geom.maximized));
        }

        {
            let lore = doc.add("lore");
            lore.props.set(
                "executable",
                mtext_cfg::Value::Str(self.lore_executable.clone()),
            );
            lore.props
                .set("server", mtext_cfg::Value::Str(self.lore_server.clone()));
        }

        {
            let git = doc.add("git");
            git.props.set(
                "executable",
                mtext_cfg::Value::Str(self.git_executable.clone()),
            );
            git.props
                .set("pull_rebase", mtext_cfg::Value::Bool(self.git_pull_rebase));
        }

        doc.add("vcs")
            .props
            .set("backend", mtext_cfg::Value::Str(self.vcs_backend.clone()));

        {
            let updates = doc.add("updates");
            updates.props.set(
                "auto_check",
                mtext_cfg::Value::Bool(self.auto_check_updates),
            );
            let ch = match self.update_channel.as_str() {
                "rc" | "nightly" => self.update_channel.clone(),
                _ => "stable".to_owned(),
            };
            updates.props.set("channel", mtext_cfg::Value::Str(ch));
            updates.props.set(
                "interval_hours",
                mtext_cfg::Value::Int(self.update_check_interval_hours.clamp(1, 168) as i64),
            );
        }

        for grant in &self.rpc_client_grants {
            if grant.client.is_empty() {
                continue;
            }
            let sec = doc.add("rpc_client_grant");
            sec.props
                .set("project", mtext_cfg::Value::Str(grant.project_root.clone()));
            sec.props
                .set("client", mtext_cfg::Value::Str(grant.client.clone()));
            sec.props.set(
                "scope",
                mtext_cfg::Value::Str(grant.scope.as_name().to_owned()),
            );
            if let Some(rev) = grant.review_edits {
                sec.props.set("review_edits", mtext_cfg::Value::Bool(rev));
            }
        }

        let serialized = mtext_cfg::write(&doc);
        if write_file_atomic(&cfg_path, serialized.as_bytes()).is_err() {
            return false;
        }

        self.error_reporting_enabled = self.any_telemetry_enabled();
        self.error_reporting_prompted =
            self.error_reporting_prompted || self.privacy_policy_version > 0;
        self.trusted_projects = save_trusted;
        self.distrusted_projects = save_distrusted;
        self.loaded_from_disk = true;
        self.dirty_trust_decisions.clear();
        self.disk_cfg_stamp = read_cfg_stamp(&cfg_path);
        true
    }

    /// Prepends `mproj` to `recent_projects` (deduplicating and capping at 10).
    pub fn add_recent_project(&mut self, mproj: &Path) {
        let path = mproj.to_string_lossy().into_owned();
        self.recent_projects.retain(|p| p != &path);
        self.recent_projects.insert(0, path);
        self.recent_projects.truncate(MAX_RECENT_PROJECTS);
    }

    /// Removes `mproj` from `recent_projects` (matching `me_remove_recent_project`).
    pub fn remove_recent_project(&mut self, mproj: &str) {
        self.recent_projects.retain(|p| p != mproj);
    }

    pub fn has_project_trust_decision(&mut self, root: &Path) -> bool {
        self.reload_trust_if_changed();
        let path = Self::canonical_project_path(root);
        self.trusted_projects.contains(&path) || self.distrusted_projects.contains(&path)
    }

    pub fn is_project_trusted(&mut self, root: &Path) -> bool {
        self.reload_trust_if_changed();
        let path = Self::canonical_project_path(root);
        self.trusted_projects.contains(&path)
    }

    pub fn set_project_trusted(&mut self, root: &Path, trusted: bool) {
        let path = Self::canonical_project_path(root);
        self.trusted_projects.retain(|p| p != &path);
        self.distrusted_projects.retain(|p| p != &path);
        if trusted {
            self.trusted_projects.push(path.clone());
        } else {
            self.distrusted_projects.push(path.clone());
        }
        self.dirty_trust_decisions.retain(|(p, _)| p != &path);
        self.dirty_trust_decisions.push((path, trusted));
    }

    pub fn is_layout_migration_dismissed(&self, root: &Path, target_version: i32) -> bool {
        let path = Self::canonical_project_path(root);
        for entry in &self.dismissed_layout_migrations {
            let Some((ver_str, entry_path)) = entry.split_once('|') else {
                continue;
            };
            if entry_path != path {
                continue;
            }
            if let Ok(dismissed_ver) = ver_str.parse::<i32>()
                && dismissed_ver >= target_version
            {
                return true;
            }
        }
        false
    }

    pub fn dismiss_layout_migration(&mut self, root: &Path, target_version: i32) {
        self.clear_layout_migration_dismissal(root);
        self.dismissed_layout_migrations.push(format!(
            "{target_version}|{}",
            Self::canonical_project_path(root)
        ));
    }

    pub fn clear_layout_migration_dismissal(&mut self, root: &Path) {
        let path = Self::canonical_project_path(root);
        self.dismissed_layout_migrations.retain(|entry| {
            entry
                .split_once('|')
                .is_none_or(|(_, entry_path)| entry_path != path)
        });
    }

    fn grant_project_key(project_root: &Path) -> String {
        if project_root.as_os_str().is_empty() {
            "*".to_owned()
        } else {
            Self::canonical_project_path(project_root)
        }
    }

    pub fn find_rpc_client_grant(
        &self,
        project_root: &Path,
        client: &str,
    ) -> Option<RpcClientGrant> {
        let key = Self::grant_project_key(project_root);
        self.rpc_client_grants
            .iter()
            .find(|g| g.project_root == key && g.client == client)
            .cloned()
    }

    pub fn set_rpc_client_grant(
        &mut self,
        project_root: &Path,
        client: impl Into<String>,
        scope: RpcClientScope,
        review_edits: Option<bool>,
    ) {
        let client = client.into();
        if client.is_empty() {
            return;
        }
        let key = Self::grant_project_key(project_root);
        if let Some(existing) = self
            .rpc_client_grants
            .iter_mut()
            .find(|g| g.project_root == key && g.client == client)
        {
            existing.scope = scope;
            if review_edits.is_some() {
                existing.review_edits = review_edits;
            }
            return;
        }
        self.rpc_client_grants.push(RpcClientGrant {
            project_root: key,
            client,
            scope,
            review_edits,
        });
    }

    pub fn remove_rpc_client_grant(&mut self, project_root: &Path, client: &str) {
        let key = Self::grant_project_key(project_root);
        self.rpc_client_grants
            .retain(|g| !(g.project_root == key && g.client == client));
    }

    pub fn list_rpc_client_grants_for_project(&self, project_root: &Path) -> Vec<RpcClientGrant> {
        let key = Self::grant_project_key(project_root);
        self.rpc_client_grants
            .iter()
            .filter(|g| g.project_root == key)
            .cloned()
            .collect()
    }

    pub fn should_review_agent_edits(&self, project_root: &Path, client: &str) -> bool {
        if let Some(grant) = self.find_rpc_client_grant(project_root, client)
            && let Some(override_val) = grant.review_edits
        {
            return override_val;
        }
        self.rpc_review_edits
    }

    /// Serializes preferences to the exact JSON payload expected by GPUI's
    /// `PreferencesData` (`me_get_preferences_json`).
    pub fn to_preferences_json(&self, ctx: &PreferencesSnapshotContext<'_>) -> JsonValue {
        let metal_hud = {
            #[cfg(target_os = "macos")]
            {
                self.show_metal_hud
            }
            #[cfg(not(target_os = "macos"))]
            {
                false
            }
        };
        json!({
            "external_editor": self.external_editor,
            "console_text_scale": self.console_text_scale,
            "theme": self.theme,
            "open_script_after_create": self.open_script_after_create,
            "show_metal_hud": metal_hud,
            "git_executable": self.git_executable,
            "git_pull_rebase": self.git_pull_rebase,
            "lore_executable": self.lore_executable,
            "lore_server": self.lore_server,
            "vcs_backend": self.vcs_backend,
            "rpc_enabled": self.rpc_enabled,
            "rpc_port": self.rpc_port,
            "rpc_ephemeral": self.rpc_ephemeral,
            "rpc_allow_edits": self.rpc_allow_edits,
            "rpc_require_client_approval": self.rpc_require_client_approval,
            "rpc_review_edits": self.rpc_review_edits,
            "rpc_review_timeout_secs": self.rpc_review_timeout_secs,
            "rpc_running": ctx.rpc_running,
            "rpc_url": ctx.rpc_url,
            "rpc_error": ctx.rpc_error,
            "auto_check_updates": self.auto_check_updates,
            "update_channel": self.update_channel,
            "update_check_interval_hours": self.update_check_interval_hours,
            "update_last_checked": ctx.updater.last_checked_at,
            "update_latest": ctx.updater.latest_version,
            "update_available": ctx.updater.editor_update_available,
            "telemetry_crash_reports": self.telemetry_crash_reports,
            "telemetry_session_health": self.telemetry_session_health,
            "telemetry_performance_traces": self.telemetry_performance_traces,
            "telemetry_product_usage": self.telemetry_product_usage,
            "privacy_policy_version": self.privacy_policy_version,
            "current_privacy_policy_version": CURRENT_PRIVACY_POLICY_VERSION,
            "privacy_policy_url": PRIVACY_POLICY_URL,
            "sentry_disabled_by_env": is_disabled_by_env(),
            "has_project": ctx.has_project,
            "game_crash_reporting": ctx.game_crash_reporting,
            "game_sentry_dsn": ctx.game_sentry_dsn,
        })
    }

    /// Applies a JSON preferences patch matching `me_save_preferences_json`.
    pub fn apply_preferences_json(&mut self, patch: &JsonValue) -> Result<(), String> {
        let Some(obj) = patch.as_object() else {
            return Err("Invalid JSON.".to_owned());
        };
        if let Some(v) = obj.get("external_editor").and_then(JsonValue::as_str) {
            self.external_editor = v.to_owned();
        }
        if let Some(v) = obj.get("console_text_scale").and_then(JsonValue::as_i64) {
            self.console_text_scale =
                v.clamp(MIN_CONSOLE_TEXT_SCALE as i64, MAX_CONSOLE_TEXT_SCALE as i64) as i32;
        }
        if let Some(v) = obj.get("theme").and_then(JsonValue::as_str)
            && !v.is_empty()
        {
            self.theme = v.to_owned();
        }
        if let Some(v) = obj
            .get("open_script_after_create")
            .and_then(JsonValue::as_bool)
        {
            self.open_script_after_create = v;
        }
        #[cfg(target_os = "macos")]
        if let Some(v) = obj.get("show_metal_hud").and_then(JsonValue::as_bool) {
            self.show_metal_hud = v;
        }
        if let Some(v) = obj.get("git_executable").and_then(JsonValue::as_str) {
            self.git_executable = v.to_owned();
        }
        if let Some(v) = obj.get("git_pull_rebase").and_then(JsonValue::as_bool) {
            self.git_pull_rebase = v;
        }
        if let Some(v) = obj.get("lore_executable").and_then(JsonValue::as_str) {
            self.lore_executable = v.to_owned();
        }
        if let Some(v) = obj.get("lore_server").and_then(JsonValue::as_str) {
            self.lore_server = v.to_owned();
        }
        if let Some(v) = obj.get("vcs_backend").and_then(JsonValue::as_str) {
            self.vcs_backend = v.to_owned();
        }
        if let Some(v) = obj.get("rpc_enabled").and_then(JsonValue::as_bool) {
            self.rpc_enabled = v;
        }
        if let Some(v) = obj.get("rpc_port").and_then(JsonValue::as_i64) {
            self.rpc_port = v.clamp(1024, 65535) as i32;
        }
        if let Some(v) = obj.get("rpc_ephemeral").and_then(JsonValue::as_bool) {
            self.rpc_ephemeral = v;
        }
        if let Some(v) = obj.get("rpc_allow_edits").and_then(JsonValue::as_bool) {
            self.rpc_allow_edits = v;
        }
        if let Some(v) = obj
            .get("rpc_require_client_approval")
            .and_then(JsonValue::as_bool)
        {
            self.rpc_require_client_approval = v;
        }
        if let Some(v) = obj.get("rpc_review_edits").and_then(JsonValue::as_bool) {
            self.rpc_review_edits = v;
        }
        if let Some(v) = obj
            .get("rpc_review_timeout_secs")
            .and_then(JsonValue::as_i64)
        {
            self.rpc_review_timeout_secs = v.clamp(5, 3600) as i32;
        }
        if let Some(v) = obj.get("auto_check_updates").and_then(JsonValue::as_bool) {
            self.auto_check_updates = v;
        }
        if let Some(v) = obj.get("update_channel").and_then(JsonValue::as_str) {
            self.update_channel = v.to_owned();
        }
        if let Some(v) = obj
            .get("update_check_interval_hours")
            .and_then(JsonValue::as_i64)
        {
            self.update_check_interval_hours = v.clamp(1, 168) as i32;
        }
        if let Some(v) = obj
            .get("telemetry_crash_reports")
            .and_then(JsonValue::as_bool)
        {
            self.telemetry_crash_reports = v;
        }
        if let Some(v) = obj
            .get("telemetry_session_health")
            .and_then(JsonValue::as_bool)
        {
            self.telemetry_session_health = v;
        }
        if let Some(v) = obj
            .get("telemetry_performance_traces")
            .and_then(JsonValue::as_bool)
        {
            self.telemetry_performance_traces = v;
        }
        if let Some(v) = obj
            .get("telemetry_product_usage")
            .and_then(JsonValue::as_bool)
        {
            self.telemetry_product_usage = v;
        }
        if obj
            .get("accept_privacy_policy")
            .and_then(JsonValue::as_bool)
            .unwrap_or(false)
        {
            self.privacy_policy_version = CURRENT_PRIVACY_POLICY_VERSION;
        }
        Ok(())
    }
}

// ============================================================================
// Updater State Helpers (ported from editor/updater.{h,cc})
// ============================================================================

/// Runtime context combined with [`EditorSettings`] when producing the JSON
/// snapshot expected by GPUI's `PreferencesData`.
pub struct PreferencesSnapshotContext<'a> {
    pub rpc_running: bool,
    pub rpc_url: &'a str,
    pub rpc_error: &'a str,
    pub updater: &'a UpdaterState,
    pub has_project: bool,
    pub game_crash_reporting: bool,
    pub game_sentry_dsn: &'a str,
}

/// Cached CLI updater state read from `<ConfigDir>/updater/state.json`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UpdaterState {
    #[serde(default)]
    pub loaded: bool,
    #[serde(default)]
    pub last_checked_at: String,
    #[serde(default)]
    pub source: String,
    #[serde(default)]
    pub channel: String,
    #[serde(default)]
    pub latest_tag: String,
    #[serde(default)]
    pub latest_version: String,
    #[serde(default)]
    pub release_url: String,
    #[serde(default)]
    pub release_notes: String,
    #[serde(default)]
    pub current_editor_version: String,
    #[serde(default)]
    pub editor_update_available: bool,
    #[serde(default)]
    pub sdk_update_available: bool,
    #[serde(default)]
    pub cli_update_available: bool,
    #[serde(default)]
    pub last_error: String,
}

/// Returns `<ConfigDir>/updater/state.json`.
pub fn default_updater_state_path() -> PathBuf {
    EditorSettings::config_dir()
        .join("updater")
        .join("state.json")
}

/// Loads CLI updater state from `state_path` (or [`default_updater_state_path`]
/// when `None`). Returns `loaded = false` when missing or invalid.
pub fn load_updater_state(state_path: Option<&Path>) -> UpdaterState {
    let path = state_path
        .map(Path::to_path_buf)
        .unwrap_or_else(default_updater_state_path);
    let Ok(text) = fs::read_to_string(path) else {
        return UpdaterState::default();
    };
    let Ok(val) = serde_json::from_str::<JsonValue>(&text) else {
        return UpdaterState::default();
    };
    let Some(obj) = val.as_object() else {
        return UpdaterState::default();
    };
    let get_str = |k: &str| {
        obj.get(k)
            .and_then(JsonValue::as_str)
            .unwrap_or("")
            .to_owned()
    };
    let get_bool = |k: &str| obj.get(k).and_then(JsonValue::as_bool).unwrap_or(false);
    UpdaterState {
        loaded: true,
        last_checked_at: get_str("last_checked_at"),
        source: get_str("source"),
        channel: get_str("channel"),
        latest_tag: get_str("latest_tag"),
        latest_version: get_str("latest_version"),
        release_url: get_str("release_url"),
        release_notes: get_str("release_notes"),
        current_editor_version: get_str("current_editor_version"),
        editor_update_available: get_bool("editor_update_available"),
        sdk_update_available: get_bool("sdk_update_available"),
        cli_update_available: get_bool("cli_update_available"),
        last_error: get_str("last_error"),
    }
}

fn days_from_civil(mut y: i64, m: u32, d: u32) -> i64 {
    if m <= 2 {
        y -= 1;
    }
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u64;
    let doy = (153 * (if m > 2 { m - 3 } else { m + 9 }) as u64 + 2) / 5 + d as u64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146_097 + doe as i64 - 719_468
}

/// Parses an RFC 3339 / ISO 8601 UTC timestamp (`YYYY-MM-DDTHH:MM:SS...`) into
/// Unix seconds, matching C++ `EditorUpdater::ParseIso8601Utc`.
pub fn parse_iso8601_utc(timestamp: &str) -> Option<i64> {
    let bytes = timestamp.as_bytes();
    if bytes.len() < 19 {
        return None;
    }
    if bytes[4] != b'-'
        || bytes[7] != b'-'
        || bytes[10] != b'T'
        || bytes[13] != b':'
        || bytes[16] != b':'
    {
        return None;
    }
    let y: i64 = timestamp[0..4].parse().ok()?;
    let mo: u32 = timestamp[5..7].parse().ok()?;
    let d: u32 = timestamp[8..10].parse().ok()?;
    let h: i64 = timestamp[11..13].parse().ok()?;
    let mi: i64 = timestamp[14..16].parse().ok()?;
    let s: i64 = timestamp[17..19].parse().ok()?;

    if !(1..=12).contains(&mo)
        || !(1..=31).contains(&d)
        || !(0..=23).contains(&h)
        || !(0..=59).contains(&mi)
        || !(0..=60).contains(&s)
    {
        return None;
    }
    let days = days_from_civil(y, mo, d);
    Some(days * 86_400 + h * 3600 + mi * 60 + s)
}

/// Returns `true` when automatic update checks are enabled and `state.last_checked_at`
/// is missing, unparseable, or older than `settings.update_check_interval_hours`.
pub fn should_auto_check(
    settings: &EditorSettings,
    state: &UpdaterState,
    now_unix_seconds: Option<i64>,
) -> bool {
    if !settings.auto_check_updates {
        return false;
    }
    if !state.loaded || state.last_checked_at.is_empty() {
        return true;
    }
    let Some(parsed) = parse_iso8601_utc(&state.last_checked_at) else {
        return true;
    };
    let now = now_unix_seconds.filter(|&t| t > 0).unwrap_or_else(|| {
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs() as i64)
            .unwrap_or(0)
    });
    let hours = settings.update_check_interval_hours.clamp(1, 168) as i64;
    (now - parsed) >= hours * 3600
}

// ============================================================================
// Internal Helpers (disk stamp, trust merge, path normalization, mtext codec)
// ============================================================================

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
    let text = fs::read_to_string(path).ok()?;
    let doc = mtext_cfg::parse(&text).ok()?;
    let mut trusted = Vec::new();
    let mut distrusted = Vec::new();
    if let Some(trust) = doc.find("trust") {
        trusted = trust.props.get_string_array("trusted");
        distrusted = trust.props.get_string_array("distrusted");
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

fn lexically_normalize(path: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    for comp in path.components() {
        match comp {
            Component::CurDir => {}
            Component::ParentDir => {
                if !out.pop() {
                    out.push(comp.as_os_str());
                }
            }
            other => out.push(other.as_os_str()),
        }
    }
    out
}

/// Self-contained canonical `mtext` (TOML format 2) codec compatible with C++
/// `Mercury::mtext` and `mercury-mtext`, requiring no extra crate dependencies.
mod mtext_cfg {
    use super::*;

    #[derive(Clone, Debug, PartialEq)]
    pub enum Value {
        Bool(bool),
        Int(i64),
        Float(f64),
        Str(String),
        Array(Vec<Value>),
        InlineTable,
    }

    impl Value {
        fn to_bool(&self) -> Option<bool> {
            match self {
                Self::Bool(b) => Some(*b),
                Self::Int(i) => Some(*i != 0),
                _ => None,
            }
        }

        fn to_int(&self) -> Option<i64> {
            match self {
                Self::Int(i) => Some(*i),
                Self::Float(f) => Some(f.round() as i64),
                Self::Bool(b) => Some(i64::from(*b)),
                _ => None,
            }
        }

        fn to_str(&self) -> Option<&str> {
            match self {
                Self::Str(s) => Some(s.as_str()),
                _ => None,
            }
        }
    }

    #[derive(Clone, Debug, Default)]
    pub struct PropMap {
        items: BTreeMap<String, Value>,
    }

    impl PropMap {
        pub fn set(&mut self, key: impl Into<String>, value: Value) {
            self.items.insert(key.into(), value);
        }

        pub fn has(&self, key: &str) -> bool {
            self.items.contains_key(key)
        }

        pub fn is_empty(&self) -> bool {
            self.items.is_empty()
        }

        pub fn get_string(&self, key: &str, fallback: &str) -> String {
            self.items
                .get(key)
                .and_then(Value::to_str)
                .unwrap_or(fallback)
                .to_owned()
        }

        pub fn get_int(&self, key: &str, fallback: i64) -> i64 {
            self.items
                .get(key)
                .and_then(Value::to_int)
                .unwrap_or(fallback)
        }

        pub fn get_bool(&self, key: &str, fallback: bool) -> bool {
            self.items
                .get(key)
                .and_then(Value::to_bool)
                .unwrap_or(fallback)
        }

        pub fn get_string_array(&self, key: &str) -> Vec<String> {
            let Some(Value::Array(arr)) = self.items.get(key) else {
                return Vec::new();
            };
            arr.iter()
                .filter_map(|v| v.to_str().map(str::to_owned))
                .collect()
        }
    }

    #[derive(Clone, Debug)]
    pub struct Section {
        pub tag: String,
        pub attrs: PropMap,
        pub props: PropMap,
    }

    #[derive(Clone, Debug, Default)]
    pub struct Document {
        pub sections: Vec<Section>,
    }

    impl Document {
        pub fn add(&mut self, tag: impl Into<String>) -> &mut Section {
            self.sections.push(Section {
                tag: tag.into(),
                attrs: PropMap::default(),
                props: PropMap::default(),
            });
            self.sections.last_mut().expect("just pushed")
        }

        pub fn find(&self, tag: &str) -> Option<&Section> {
            self.sections.iter().find(|s| s.tag == tag)
        }

        pub fn find_all(&self, tag: &str) -> Vec<&Section> {
            self.sections.iter().filter(|s| s.tag == tag).collect()
        }
    }

    struct Parser<'a> {
        src: &'a [u8],
        pos: usize,
    }

    impl<'a> Parser<'a> {
        fn new(input: &'a str) -> Self {
            Self {
                src: input.as_bytes(),
                pos: 0,
            }
        }

        fn peek(&self) -> Option<u8> {
            self.src.get(self.pos).copied()
        }

        fn skip_ws_inline(&mut self) {
            while let Some(b) = self.peek() {
                if b == b' ' || b == b'\t' {
                    self.pos += 1;
                } else {
                    break;
                }
            }
        }

        fn skip_ws_and_comments(&mut self) {
            loop {
                while let Some(b) = self.peek() {
                    if b == b' ' || b == b'\t' || b == b'\r' || b == b'\n' {
                        self.pos += 1;
                    } else {
                        break;
                    }
                }
                if self.peek() == Some(b'#') {
                    while let Some(b) = self.peek() {
                        self.pos += 1;
                        if b == b'\n' {
                            break;
                        }
                    }
                } else {
                    break;
                }
            }
        }

        fn skip_to_eol(&mut self) -> Result<(), String> {
            self.skip_ws_inline();
            if self.peek() == Some(b'#') {
                while let Some(b) = self.peek() {
                    self.pos += 1;
                    if b == b'\n' {
                        return Ok(());
                    }
                }
                return Ok(());
            }
            match self.peek() {
                None => Ok(()),
                Some(b'\n') => {
                    self.pos += 1;
                    Ok(())
                }
                Some(b'\r') => {
                    self.pos += 1;
                    if self.peek() == Some(b'\n') {
                        self.pos += 1;
                    }
                    Ok(())
                }
                Some(other) => Err(format!("unexpected trailing byte 0x{other:02x}")),
            }
        }

        fn parse_bare_key(&mut self) -> Result<String, String> {
            let start = self.pos;
            while let Some(b) = self.peek() {
                if b.is_ascii_alphanumeric() || b == b'_' || b == b'-' {
                    self.pos += 1;
                } else {
                    break;
                }
            }
            if self.pos == start {
                return Err("expected key".to_owned());
            }
            Ok(String::from_utf8_lossy(&self.src[start..self.pos]).into_owned())
        }

        fn parse_key(&mut self) -> Result<String, String> {
            self.skip_ws_inline();
            match self.peek() {
                Some(b'"') => self.parse_basic_string(),
                Some(b'\'') => self.parse_literal_string(),
                _ => self.parse_bare_key(),
            }
        }

        fn parse_basic_string(&mut self) -> Result<String, String> {
            if self.peek() != Some(b'"') {
                return Err("expected '\"'".to_owned());
            }
            self.pos += 1;
            let mut out = String::new();
            while let Some(b) = self.peek() {
                self.pos += 1;
                match b {
                    b'"' => return Ok(out),
                    b'\\' => {
                        let esc = self.peek().ok_or("unterminated escape")?;
                        self.pos += 1;
                        match esc {
                            b'"' => out.push('"'),
                            b'\\' => out.push('\\'),
                            b'b' => out.push('\u{0008}'),
                            b't' => out.push('\t'),
                            b'n' => out.push('\n'),
                            b'f' => out.push('\u{000C}'),
                            b'r' => out.push('\r'),
                            b'u' => out.push(self.parse_unicode_escape(4)?),
                            b'U' => out.push(self.parse_unicode_escape(8)?),
                            other => return Err(format!("invalid escape \\{}", other as char)),
                        }
                    }
                    b'\n' | b'\r' => return Err("unterminated string literal".to_owned()),
                    byte => {
                        // Preserve multi-byte UTF-8 sequences cleanly.
                        self.pos -= 1;
                        let s = std::str::from_utf8(&self.src[self.pos..])
                            .map_err(|_| "invalid UTF-8 in string".to_owned())?;
                        let ch = s.chars().next().ok_or("unexpected EOF")?;
                        out.push(ch);
                        self.pos += ch.len_utf8();
                        let _ = byte;
                    }
                }
            }
            Err("unterminated basic string".to_owned())
        }

        fn parse_unicode_escape(&mut self, digits: usize) -> Result<char, String> {
            if self.pos + digits > self.src.len() {
                return Err("short unicode escape".to_owned());
            }
            let hex = std::str::from_utf8(&self.src[self.pos..self.pos + digits])
                .map_err(|_| "invalid unicode escape".to_owned())?;
            self.pos += digits;
            let cp = u32::from_str_radix(hex, 16)
                .map_err(|_| "invalid hex in unicode escape".to_owned())?;
            char::from_u32(cp).ok_or_else(|| "invalid unicode scalar".to_owned())
        }

        fn parse_literal_string(&mut self) -> Result<String, String> {
            if self.peek() != Some(b'\'') {
                return Err("expected '\\''".to_owned());
            }
            self.pos += 1;
            let start = self.pos;
            while let Some(b) = self.peek() {
                if b == b'\'' {
                    let s = std::str::from_utf8(&self.src[start..self.pos])
                        .map_err(|_| "invalid UTF-8".to_owned())?;
                    self.pos += 1;
                    return Ok(s.to_owned());
                }
                if b == b'\n' || b == b'\r' {
                    return Err("unterminated literal string".to_owned());
                }
                self.pos += 1;
            }
            Err("unterminated literal string".to_owned())
        }

        fn parse_value(&mut self) -> Result<Value, String> {
            self.skip_ws_inline();
            match self.peek() {
                Some(b'"') => self.parse_basic_string().map(Value::Str),
                Some(b'\'') => self.parse_literal_string().map(Value::Str),
                Some(b'[') => self.parse_array(),
                Some(b'{') => self.parse_inline_table(),
                Some(_) => self.parse_scalar(),
                None => Err("expected value".to_owned()),
            }
        }

        fn parse_array(&mut self) -> Result<Value, String> {
            self.pos += 1; // '['
            let mut items = Vec::new();
            loop {
                self.skip_ws_and_comments();
                if self.peek() == Some(b']') {
                    self.pos += 1;
                    return Ok(Value::Array(items));
                }
                let val = self.parse_value()?;
                items.push(val);
                self.skip_ws_and_comments();
                match self.peek() {
                    Some(b',') => self.pos += 1,
                    Some(b']') => {
                        self.pos += 1;
                        return Ok(Value::Array(items));
                    }
                    _ => return Err("expected ',' or ']' in array".to_owned()),
                }
            }
        }

        fn parse_inline_table(&mut self) -> Result<Value, String> {
            self.pos += 1; // '{'
            loop {
                self.skip_ws_inline();
                if self.peek() == Some(b'}') {
                    self.pos += 1;
                    return Ok(Value::InlineTable);
                }
                let _k = self.parse_key()?;
                self.skip_ws_inline();
                if self.peek() != Some(b'=') {
                    return Err("expected '=' in inline table".to_owned());
                }
                self.pos += 1;
                let _v = self.parse_value()?;
                self.skip_ws_inline();
                match self.peek() {
                    Some(b',') => self.pos += 1,
                    Some(b'}') => {
                        self.pos += 1;
                        return Ok(Value::InlineTable);
                    }
                    _ => return Err("expected ',' or '}' in inline table".to_owned()),
                }
            }
        }

        fn parse_scalar(&mut self) -> Result<Value, String> {
            let start = self.pos;
            while let Some(b) = self.peek() {
                if b == b' '
                    || b == b'\t'
                    || b == b'\r'
                    || b == b'\n'
                    || b == b'#'
                    || b == b','
                    || b == b']'
                    || b == b'}'
                {
                    break;
                }
                self.pos += 1;
            }
            let token = std::str::from_utf8(&self.src[start..self.pos])
                .map_err(|_| "invalid UTF-8 token".to_owned())?;
            if token == "true" {
                return Ok(Value::Bool(true));
            }
            if token == "false" {
                return Ok(Value::Bool(false));
            }
            let cleaned: String = token.chars().filter(|&c| c != '_').collect();
            if let Ok(i) = cleaned.parse::<i64>() {
                return Ok(Value::Int(i));
            }
            if let Ok(f) = cleaned.parse::<f64>() {
                return Ok(Value::Float(f));
            }
            Err(format!("invalid scalar value: {token}"))
        }
    }

    pub fn parse(input: &str) -> Result<Document, String> {
        let mut p = Parser::new(input);
        let mut doc = Document::default();
        let mut current_idx: Option<usize> = None;
        let mut in_props = false;

        loop {
            p.skip_ws_and_comments();
            let Some(b) = p.peek() else {
                break;
            };
            if b == b'[' {
                p.pos += 1;
                let is_array = if p.peek() == Some(b'[') {
                    p.pos += 1;
                    true
                } else {
                    false
                };
                let first = p.parse_key()?;
                p.skip_ws_inline();
                let second = if p.peek() == Some(b'.') {
                    p.pos += 1;
                    Some(p.parse_key()?)
                } else {
                    None
                };
                p.skip_ws_inline();
                if p.peek() != Some(b']') {
                    return Err("expected ']'".to_owned());
                }
                p.pos += 1;
                if is_array {
                    if p.peek() != Some(b']') {
                        return Err("expected ']]'".to_owned());
                    }
                    p.pos += 1;
                }
                p.skip_to_eol()?;

                match second.as_deref() {
                    Some("props") => {
                        let Some(idx) = current_idx else {
                            return Err("orphan .props table".to_owned());
                        };
                        if doc.sections[idx].tag != first {
                            return Err("mismatched .props table tag".to_owned());
                        }
                        in_props = true;
                    }
                    None => {
                        doc.add(first);
                        current_idx = Some(doc.sections.len() - 1);
                        in_props = false;
                    }
                    Some(other) => {
                        return Err(format!("unexpected subtable '.{other}'"));
                    }
                }
            } else {
                let key = p.parse_key()?;
                p.skip_ws_inline();
                if p.peek() != Some(b'=') {
                    return Err("expected '='".to_owned());
                }
                p.pos += 1;
                let val = p.parse_value()?;
                p.skip_to_eol()?;

                let Some(idx) = current_idx else {
                    return Err("key outside section".to_owned());
                };
                if in_props {
                    doc.sections[idx].props.set(key, val);
                } else {
                    doc.sections[idx].attrs.set(key, val);
                }
            }
        }

        // Verify format = 2 on the header section (matching C++ mtext::Parse).
        let Some(header) = doc.sections.first() else {
            return Err("empty document".to_owned());
        };
        if header.attrs.get_int("format", 0) != MTEXT_FORMAT_VERSION {
            return Err("unsupported mtext format version".to_owned());
        }
        Ok(doc)
    }

    fn toml_quote(s: &str) -> String {
        let mut out = String::with_capacity(s.len() + 2);
        out.push('"');
        for ch in s.chars() {
            match ch {
                '"' => out.push_str("\\\""),
                '\\' => out.push_str("\\\\"),
                '\u{0008}' => out.push_str("\\b"),
                '\t' => out.push_str("\\t"),
                '\n' => out.push_str("\\n"),
                '\u{000C}' => out.push_str("\\f"),
                '\r' => out.push_str("\\r"),
                c if (c as u32) < 0x20 || (c as u32) == 0x7f => {
                    let _ = write!(out, "\\u{:04x}", c as u32);
                }
                c => out.push(c),
            }
        }
        out.push('"');
        out
    }

    fn toml_key(key: &str) -> String {
        if !key.is_empty()
            && key
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
        {
            key.to_owned()
        } else {
            toml_quote(key)
        }
    }

    fn format_value(v: &Value) -> String {
        match v {
            Value::Bool(b) => if *b { "true" } else { "false" }.to_owned(),
            Value::Int(i) => i.to_string(),
            Value::Float(f) => {
                let s = format!("{f}");
                if s.contains(['.', 'e', 'E']) {
                    s
                } else {
                    format!("{s}.0")
                }
            }
            Value::Str(s) => toml_quote(s),
            Value::Array(items) => {
                let mut out = String::from("[");
                for (i, item) in items.iter().enumerate() {
                    if i > 0 {
                        out.push_str(", ");
                    }
                    out.push_str(&format_value(item));
                }
                out.push(']');
                out
            }
            Value::InlineTable => "{ }".to_owned(),
        }
    }

    fn write_section(out: &mut String, sec: &Section, is_header: bool) {
        let tag = toml_key(&sec.tag);
        if is_header {
            let _ = writeln!(out, "[{tag}]");
            let _ = writeln!(out, "format = {MTEXT_FORMAT_VERSION}");
            let _ = writeln!(out, "editor_version = {}", toml_quote(EDITOR_VERSION));
        } else {
            let _ = writeln!(out, "[[{tag}]]");
        }
        for (k, v) in &sec.attrs.items {
            if is_header && (k == "format" || k == "editor_version") {
                continue;
            }
            let _ = writeln!(out, "{} = {}", toml_key(k), format_value(v));
        }
        if !sec.props.is_empty() {
            let _ = writeln!(out, "[{tag}.props]");
            for (k, v) in &sec.props.items {
                let _ = writeln!(out, "{} = {}", toml_key(k), format_value(v));
            }
        }
    }

    pub fn write(doc: &Document) -> String {
        let Some((header, rest)) = doc.sections.split_first() else {
            return String::new();
        };
        let mut out = String::new();
        write_section(&mut out, header, true);

        let mut remaining: Vec<&Section> = rest.iter().collect();
        remaining.sort_by(|a, b| a.tag.cmp(&b.tag));
        for sec in remaining {
            out.push('\n');
            write_section(&mut out, sec, false);
        }
        out
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::super::telemetry::test_support::{ENV_LOCK, ScopedEnvVar};
    use super::*;
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::thread;
    use std::time::Duration;

    static TEST_DIR_COUNTER: AtomicU64 = AtomicU64::new(0);

    pub(crate) struct ConfigEnvGuard {
        dir: PathBuf,
        _env: ScopedEnvVar,
        _lock: std::sync::MutexGuard<'static, ()>,
    }

    impl ConfigEnvGuard {
        pub(crate) fn new() -> Self {
            let lock = ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
            let id = TEST_DIR_COUNTER.fetch_add(1, Ordering::Relaxed);
            let stamp = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .map(|d| d.as_nanos())
                .unwrap_or(0);
            let dir = env::temp_dir().join(format!(
                "mercury_editor_settings_test_{}_{id}_{stamp}",
                std::process::id()
            ));
            fs::create_dir_all(&dir).unwrap();

            #[cfg(target_os = "windows")]
            let env_name = "APPDATA";
            #[cfg(not(target_os = "windows"))]
            let env_name = "XDG_CONFIG_HOME";

            let env_guard = ScopedEnvVar::set(env_name, Some(&dir.to_string_lossy()));
            Self {
                dir,
                _env: env_guard,
                _lock: lock,
            }
        }
    }

    impl Drop for ConfigEnvGuard {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.dir);
        }
    }

    // -----------------------------------------------------------------------
    // 1:1 Port of EVERY test case from tests/editor_settings_test.cc
    // -----------------------------------------------------------------------

    #[test]
    fn defaults_are_sensible_when_config_missing() {
        let _env = ConfigEnvGuard::new();
        let mut settings = EditorSettings::default();
        settings.load();

        assert!(settings.show_hierarchy);
        assert!(settings.show_scene);
        assert!(settings.show_inspector);
        assert!(settings.show_project);
        assert!(settings.show_console);
        assert!(settings.show_vcs);
        assert_eq!(settings.vcs_backend, "auto");
        assert!(settings.git_executable.is_empty());
        assert!(!settings.git_pull_rebase);
        assert!(!settings.show_ui_builder);
        assert!(!settings.show_input_actions);
        assert!(!settings.popout_camera_preview);
        assert!(!settings.popout_ui_builder);
        assert!(!settings.popout_input_actions);
        assert!(settings.aui_perspective.is_empty());
        assert!(!settings.editor_window.has_geometry);
        assert!(!settings.launcher_window.has_geometry);
        assert_eq!(settings.rpc_port, 49152);
        assert!(settings.rpc_enabled);
        assert!(settings.rpc_ephemeral);
        assert!(settings.rpc_allow_edits);
    }

    #[test]
    fn persists_windows_layout_geometries_and_rpc_config() {
        let _env = ConfigEnvGuard::new();

        let mut saved = EditorSettings {
            external_editor: "code {project} {file}".to_owned(),
            console_text_scale: 140,
            pack_size_mb: 512,
            pack_compression: "fast".to_owned(),
            pack_all_files: true,
            rpc_enabled: false,
            rpc_port: 51234,
            rpc_ephemeral: false,
            rpc_allow_edits: false,
            lore_executable: "/usr/local/bin/lore".to_owned(),
            lore_server: "lore://127.0.0.1:42000".to_owned(),
            git_executable: "/usr/bin/git".to_owned(),
            git_pull_rebase: true,
            vcs_backend: "git".to_owned(),
            show_hierarchy: false,
            show_scene: true,
            show_inspector: false,
            show_project: true,
            show_console: false,
            show_vcs: false,
            show_ui_builder: true,
            show_input_actions: true,
            popout_camera_preview: true,
            popout_ui_builder: true,
            popout_input_actions: false,
            aui_perspective: "layout2|name=scene;caption=Scene Viewport;state=2044;dir=5;layer=0|\
                 name=inspector;caption=Inspector;state=2099198;dir=2;layer=1|\
                 dock_size(5,0,0)=800|"
                .to_owned(),
            editor_window: WindowGeometry {
                has_geometry: true,
                x: 120,
                y: 60,
                width: 1440,
                height: 900,
                maximized: true,
            },
            launcher_window: WindowGeometry {
                has_geometry: true,
                x: 200,
                y: 140,
                width: 900,
                height: 600,
                maximized: false,
            },
            camera_preview_window: WindowGeometry {
                has_geometry: true,
                x: 1600,
                y: 100,
                width: 480,
                height: 320,
                maximized: false,
            },
            ui_builder_window: WindowGeometry {
                has_geometry: true,
                x: 40,
                y: 80,
                width: 1280,
                height: 800,
                maximized: false,
            },
            input_actions_window: WindowGeometry {
                has_geometry: true,
                x: 80,
                y: 120,
                width: 1000,
                height: 640,
                maximized: true,
            },
            ..Default::default()
        };

        assert!(saved.save());
        assert!(EditorSettings::config_file_path().exists());

        let mut loaded = EditorSettings::default();
        loaded.load();

        assert_eq!(loaded.external_editor, "code {project} {file}");
        assert_eq!(loaded.console_text_scale, 140);
        assert_eq!(loaded.pack_size_mb, 512);
        assert_eq!(loaded.pack_compression, "fast");
        assert!(loaded.pack_all_files);
        assert!(!loaded.rpc_enabled);
        assert_eq!(loaded.rpc_port, 51234);
        assert!(!loaded.rpc_ephemeral);
        assert!(!loaded.rpc_allow_edits);
        assert_eq!(loaded.lore_executable, "/usr/local/bin/lore");
        assert_eq!(loaded.lore_server, "lore://127.0.0.1:42000");
        assert_eq!(loaded.git_executable, "/usr/bin/git");
        assert!(loaded.git_pull_rebase);
        assert_eq!(loaded.vcs_backend, "git");

        assert!(!loaded.show_hierarchy);
        assert!(loaded.show_scene);
        assert!(!loaded.show_inspector);
        assert!(loaded.show_project);
        assert!(!loaded.show_console);
        assert!(!loaded.show_vcs);
        assert!(loaded.show_ui_builder);
        assert!(loaded.show_input_actions);
        assert!(loaded.popout_camera_preview);
        assert!(loaded.popout_ui_builder);
        assert!(!loaded.popout_input_actions);
        assert_eq!(loaded.aui_perspective, saved.aui_perspective);

        assert_eq!(loaded.editor_window, saved.editor_window);
        assert_eq!(loaded.launcher_window, saved.launcher_window);
        assert_eq!(loaded.camera_preview_window, saved.camera_preview_window);
        assert_eq!(loaded.ui_builder_window, saved.ui_builder_window);
        assert_eq!(loaded.input_actions_window, saved.input_actions_window);
    }

    #[test]
    fn ignores_invalid_window_geometry_entries() {
        let _env = ConfigEnvGuard::new();
        fs::create_dir_all(EditorSettings::config_dir()).unwrap();
        fs::write(
            EditorSettings::config_file_path(),
            "[editor]\n\
             format = 2\n\
             [[window_geometry]]\n\
             id = \"editor\"\n\
             [window_geometry.props]\n\
             x = 10\n\
             y = 20\n\
             width = 0\n\
             height = -50\n\
             [[window_geometry]]\n\
             id = \"unknown_window\"\n\
             [window_geometry.props]\n\
             width = 500\n\
             height = 400\n",
        )
        .unwrap();

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert!(!loaded.editor_window.has_geometry);
    }

    #[test]
    fn persists_updater_settings_and_reads_cached_state() {
        let _env = ConfigEnvGuard::new();

        let mut saved = EditorSettings {
            auto_check_updates: false,
            update_channel: "rc".to_owned(),
            update_check_interval_hours: 12,
            ..Default::default()
        };
        assert!(saved.save());

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert!(!loaded.auto_check_updates);
        assert_eq!(loaded.update_channel, "rc");
        assert_eq!(loaded.update_check_interval_hours, 12);

        saved.update_channel = "nightly".to_owned();
        assert!(saved.save());
        let mut loaded_nightly = EditorSettings::default();
        loaded_nightly.load();
        assert_eq!(loaded_nightly.update_channel, "nightly");

        saved.update_channel = "unknown".to_owned();
        assert!(saved.save());
        let mut loaded_invalid = EditorSettings::default();
        loaded_invalid.load();
        assert_eq!(loaded_invalid.update_channel, "stable");

        let state_path = default_updater_state_path();
        fs::create_dir_all(state_path.parent().unwrap()).unwrap();
        fs::write(
            &state_path,
            r#"{
              "last_checked_at": "2026-12-07T10:00:00Z",
              "source": "https://git.smadhur.dev/api/v4/projects/mercury%2Fmercury/releases",
              "channel": "rc",
              "latest_tag": "v1.1.0-rc1",
              "latest_version": "1.1.0-rc1",
              "release_notes": "New updater",
              "editor_update_available": true,
              "sdk_update_available": false,
              "cli_update_available": true
            }"#,
        )
        .unwrap();

        let st = load_updater_state(None);
        assert!(st.loaded);
        assert_eq!(st.latest_tag, "v1.1.0-rc1");
        assert_eq!(st.latest_version, "1.1.0-rc1");
        assert_eq!(st.release_notes, "New updater");
        assert!(st.editor_update_available);
        assert!(!st.sdk_update_available);
        assert!(st.cli_update_available);

        let ts = parse_iso8601_utc(&st.last_checked_at).expect("valid iso8601");

        // Disabled auto-check -> never checks.
        assert!(!should_auto_check(&loaded, &st, Some(ts + 100_000)));

        // Enabled auto-check -> fresh within 12h interval, stale after 12h.
        loaded.auto_check_updates = true;
        assert!(!should_auto_check(&loaded, &st, Some(ts + 6 * 3600)));
        assert!(should_auto_check(&loaded, &st, Some(ts + 12 * 3600)));
    }

    #[test]
    fn persists_layout_migration_dismissal_per_version() {
        let _env = ConfigEnvGuard::new();
        let proj_a = EditorSettings::config_dir().join("proj_a");
        let proj_b = EditorSettings::config_dir().join("proj_b");
        fs::create_dir_all(&proj_a).unwrap();
        fs::create_dir_all(&proj_b).unwrap();

        let mut saved = EditorSettings::default();
        assert!(!saved.is_layout_migration_dismissed(&proj_a, 2));
        saved.dismiss_layout_migration(&proj_a, 2);
        assert!(saved.is_layout_migration_dismissed(&proj_a, 2));
        // Dismissing v2 must not suppress a future v3 layout migration.
        assert!(!saved.is_layout_migration_dismissed(&proj_a, 3));
        assert!(!saved.is_layout_migration_dismissed(&proj_b, 2));
        assert!(saved.save());

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert!(loaded.is_layout_migration_dismissed(&proj_a, 2));
        assert!(!loaded.is_layout_migration_dismissed(&proj_a, 3));
        assert!(!loaded.is_layout_migration_dismissed(&proj_b, 2));

        loaded.clear_layout_migration_dismissal(&proj_a);
        assert!(!loaded.is_layout_migration_dismissed(&proj_a, 2));
    }

    #[test]
    fn migrates_legacy_lore_window_flag_to_vcs() {
        let _env = ConfigEnvGuard::new();
        fs::create_dir_all(EditorSettings::config_dir()).unwrap();
        fs::write(
            EditorSettings::config_file_path(),
            "[editor]\n\
             format = 2\n\
             [[windows]]\n\
             [windows.props]\n\
             lore = false\n",
        )
        .unwrap();

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert!(!loaded.show_vcs);
    }

    #[test]
    fn persists_error_reporting_consent_opt_in_and_prompt_state() {
        let _env = ConfigEnvGuard::new();

        let mut defaults = EditorSettings::default();
        assert!(!defaults.telemetry_crash_reports);
        assert!(!defaults.telemetry_session_health);
        assert!(!defaults.telemetry_performance_traces);
        assert!(!defaults.telemetry_product_usage);
        assert_eq!(defaults.privacy_policy_version, 0);
        assert!(defaults.needs_privacy_policy_agreement());
        assert!(!defaults.effective_telemetry_preferences().any_enabled());
        assert!(!defaults.error_reporting_enabled);
        assert!(!defaults.error_reporting_prompted);

        // Even if flags are enabled, telemetry stays paused until policy version
        // matches CURRENT_PRIVACY_POLICY_VERSION.
        defaults.telemetry_crash_reports = true;
        defaults.telemetry_performance_traces = true;
        defaults.privacy_policy_version = CURRENT_PRIVACY_POLICY_VERSION - 1;
        assert!(defaults.needs_privacy_policy_agreement());
        assert!(!defaults.effective_telemetry_preferences().any_enabled());

        // Agreeing to the current policy version unlocks the selected categories.
        defaults.privacy_policy_version = CURRENT_PRIVACY_POLICY_VERSION;
        defaults.telemetry_product_usage = true;
        assert!(!defaults.needs_privacy_policy_agreement());
        let eff = defaults.effective_telemetry_preferences();
        assert!(eff.crash_reports);
        assert!(!eff.session_health);
        assert!(eff.performance_traces);
        assert!(eff.product_usage);
        assert!(defaults.save());

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert!(loaded.telemetry_crash_reports);
        assert!(!loaded.telemetry_session_health);
        assert!(loaded.telemetry_performance_traces);
        assert!(loaded.telemetry_product_usage);
        assert_eq!(
            loaded.privacy_policy_version,
            CURRENT_PRIVACY_POLICY_VERSION
        );
        assert!(!loaded.needs_privacy_policy_agreement());
        assert!(loaded.error_reporting_enabled);
        assert!(loaded.error_reporting_prompted);
    }

    #[test]
    fn migrates_legacy_v1_telemetry_config_and_pauses_until_v2() {
        let _env = ConfigEnvGuard::new();
        fs::create_dir_all(EditorSettings::config_dir()).unwrap();
        fs::write(
            EditorSettings::config_file_path(),
            "[editor]\n\
             format = 2\n\
             [editor.props]\n\
             error_reporting_enabled = true\n\
             error_reporting_prompted = true\n",
        )
        .unwrap();

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert!(loaded.telemetry_crash_reports);
        assert!(loaded.telemetry_session_health);
        assert!(!loaded.telemetry_performance_traces);
        assert!(!loaded.telemetry_product_usage);
        assert_eq!(loaded.privacy_policy_version, 0);
        assert!(loaded.needs_privacy_policy_agreement());
        assert!(!loaded.effective_telemetry_preferences().any_enabled());
    }

    #[test]
    fn persists_selected_theme() {
        let _env = ConfigEnvGuard::new();
        let defaults = EditorSettings::default();
        assert_eq!(defaults.theme, "dark");

        let mut saved = EditorSettings {
            theme: "dracula".to_owned(),
            ..Default::default()
        };
        assert!(saved.save());

        let mut loaded = EditorSettings::default();
        loaded.load();
        assert_eq!(loaded.theme, "dracula");
    }

    // -----------------------------------------------------------------------
    // Additional coverage: recent projects, RPC grants, trust merge, JSON patch
    // -----------------------------------------------------------------------

    #[test]
    fn recent_projects_dedupes_moves_to_front_and_caps_at_ten() {
        let mut settings = EditorSettings::default();
        for i in 0..12 {
            settings.add_recent_project(Path::new(&format!("/games/proj_{i}/game.mproj")));
        }
        assert_eq!(settings.recent_projects.len(), MAX_RECENT_PROJECTS);
        assert_eq!(settings.recent_projects[0], "/games/proj_11/game.mproj");
        assert_eq!(settings.recent_projects[9], "/games/proj_2/game.mproj");

        // Re-adding an existing project moves it to index 0 without duplicating.
        settings.add_recent_project(Path::new("/games/proj_5/game.mproj"));
        assert_eq!(settings.recent_projects.len(), MAX_RECENT_PROJECTS);
        assert_eq!(settings.recent_projects[0], "/games/proj_5/game.mproj");
        assert_eq!(
            settings
                .recent_projects
                .iter()
                .filter(|p| p.as_str() == "/games/proj_5/game.mproj")
                .count(),
            1
        );

        settings.remove_recent_project("/games/proj_5/game.mproj");
        assert_eq!(settings.recent_projects.len(), 9);
    }

    #[test]
    fn persists_rpc_client_grants_and_review_edit_overrides() {
        let _env = ConfigEnvGuard::new();
        let proj = EditorSettings::config_dir().join("demo_proj");
        fs::create_dir_all(&proj).unwrap();

        let mut saved = EditorSettings {
            rpc_review_edits: false,
            ..Default::default()
        };
        saved.set_rpc_client_grant(&proj, "claude-code", RpcClientScope::Full, Some(true));
        saved.set_rpc_client_grant(&proj, "cursor", RpcClientScope::AssetsAndScripts, None);
        saved.set_rpc_client_grant(Path::new(""), "global-bot", RpcClientScope::ReadOnly, None);

        assert!(saved.should_review_agent_edits(&proj, "claude-code"));
        assert!(!saved.should_review_agent_edits(&proj, "cursor"));
        assert!(saved.save());

        let mut loaded = EditorSettings::default();
        loaded.load();
        let grants = loaded.list_rpc_client_grants_for_project(&proj);
        assert_eq!(grants.len(), 2);
        assert_eq!(
            loaded
                .find_rpc_client_grant(&proj, "claude-code")
                .unwrap()
                .scope,
            RpcClientScope::Full
        );
        assert!(loaded.should_review_agent_edits(&proj, "claude-code"));
        assert_eq!(
            loaded
                .find_rpc_client_grant(Path::new(""), "global-bot")
                .unwrap()
                .project_root,
            "*"
        );

        loaded.remove_rpc_client_grant(&proj, "cursor");
        assert_eq!(loaded.list_rpc_client_grants_for_project(&proj).len(), 1);
    }

    #[test]
    fn merges_trust_decisions_across_editor_instances() {
        let _env = ConfigEnvGuard::new();
        let proj_a = EditorSettings::config_dir().join("trust_a");
        let proj_b = EditorSettings::config_dir().join("trust_b");
        fs::create_dir_all(&proj_a).unwrap();
        fs::create_dir_all(&proj_b).unwrap();

        let mut inst1 = EditorSettings::default();
        inst1.load();
        let mut inst2 = EditorSettings::default();
        inst2.load();

        inst1.set_project_trusted(&proj_a, true);
        assert!(inst1.save());

        // Give the filesystem timestamp a moment to advance before inst2 saves.
        thread::sleep(Duration::from_millis(20));
        inst2.set_project_trusted(&proj_b, false);
        assert!(inst2.save());

        // inst2's save merged inst1's trust decision for proj_a with its own for proj_b.
        assert!(inst2.is_project_trusted(&proj_a));
        assert!(inst2.has_project_trust_decision(&proj_b));
        assert!(!inst2.is_project_trusted(&proj_b));
    }

    #[test]
    fn preferences_json_roundtrip_and_clamping() {
        let mut settings = EditorSettings::default();
        settings
            .apply_preferences_json(&json!({
                "console_text_scale": 999,
                "rpc_port": 80,
                "theme": "nord",
                "telemetry_crash_reports": true,
                "accept_privacy_policy": true
            }))
            .unwrap();

        assert_eq!(settings.console_text_scale, MAX_CONSOLE_TEXT_SCALE);
        assert_eq!(settings.rpc_port, 1024);
        assert_eq!(settings.theme, "nord");
        assert_eq!(
            settings.privacy_policy_version,
            CURRENT_PRIVACY_POLICY_VERSION
        );
        assert!(settings.effective_telemetry_preferences().crash_reports);

        let updater = UpdaterState::default();
        let payload = settings.to_preferences_json(&PreferencesSnapshotContext {
            rpc_running: true,
            rpc_url: "http://127.0.0.1:49152",
            rpc_error: "",
            updater: &updater,
            has_project: true,
            game_crash_reporting: true,
            game_sentry_dsn: "",
        });
        assert_eq!(payload["theme"], "nord");
        assert_eq!(
            payload["current_privacy_policy_version"],
            CURRENT_PRIVACY_POLICY_VERSION
        );
        assert_eq!(payload["rpc_running"], true);
    }
}
