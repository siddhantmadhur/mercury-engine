// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `.mproj` project model and versioned project folder layout (`v1` / `v2`).
//!
//! Mirrors C++ `mercury/project/project_layout.{h,cc}` and `mercury/project/project.{h,cc}`.

use std::path::{Path, PathBuf};

use mercury_mtext::{Document, Section, Value};

use crate::fs_util::{ensure_project_cache_dir, is_path_contained_in, weakly_canonical};
use crate::version::get_editor_version_info;

pub const RES_PREFIX: &str = "res://";
pub const USER_PREFIX: &str = "user://";
pub const PROJECT_EXTENSION: &str = ".mproj";
pub const PROJECT_CACHE_DIR: &str = ".mercury";
pub const LEGACY_PROJECT_LAYOUT_VERSION: i32 = 1;
pub const LATEST_PROJECT_LAYOUT_VERSION: i32 = 2;

/// Keys under `[build.props]` that store argv-array pre-build commands.
pub const PRE_BUILD_COMMAND_KEYS: &[&str] = &[
    "pre_build_commands",
    "pre_build_commands_macos",
    "pre_build_commands_linux",
    "pre_build_commands_windows",
];

/// One `[build.props] extra_asset_copies` entry (`{ src = "...", dst = "..." }` or `"src:dst"`).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AssetCopySpec {
    pub src: String,
    pub dst: String,
}

pub fn is_res_path(path: &str) -> bool {
    path.starts_with(RES_PREFIX)
}

pub fn is_user_path(path: &str) -> bool {
    path.starts_with(USER_PREFIX)
}

/// Versioned folder layout descriptor for Mercury game projects.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ProjectLayout {
    pub version: i32,
    pub source_dir: &'static str,
    pub generated_dir: &'static str,
    pub extensions_dir: &'static str,
    pub tests_dir: &'static str,
    pub builds_dir: &'static str,
    pub content_dir: &'static str,
    pub maps_dir: &'static str,
    pub assets_dir: &'static str,
    pub materials_dir: &'static str,
    pub prefabs_dir: &'static str,
    pub animations_dir: &'static str,
    pub interface_dir: &'static str,
    pub input_dir: &'static str,
    pub default_main_map: &'static str,
    pub default_material_asset: &'static str,
    pub default_input_actions: &'static str,
    pub default_input_header: &'static str,
    pub default_input_include: &'static str,
}

pub const LAYOUT_V1: ProjectLayout = ProjectLayout {
    version: 1,
    source_dir: "src",
    generated_dir: "src/generated",
    extensions_dir: "system",
    tests_dir: "tests",
    builds_dir: "Builds",
    content_dir: "",
    maps_dir: "maps",
    assets_dir: "assets",
    materials_dir: "assets",
    prefabs_dir: "prefabs",
    animations_dir: "animations",
    interface_dir: "ui",
    input_dir: "input",
    default_main_map: "res://maps/main.mmap",
    default_material_asset: "res://assets/default.masset",
    default_input_actions: "res://input/actions.minput",
    default_input_header: "res://src/generated/game_input.h",
    default_input_include: "generated/game_input.h",
};

pub const LAYOUT_V2: ProjectLayout = ProjectLayout {
    version: 2,
    source_dir: "Source",
    generated_dir: "Source/Generated",
    extensions_dir: "Extensions",
    tests_dir: "Tests",
    builds_dir: "Builds",
    content_dir: "Content",
    maps_dir: "Content/Maps",
    assets_dir: "Content/Assets",
    materials_dir: "Content/Materials",
    prefabs_dir: "Content/Prefabs",
    animations_dir: "Content/Animations",
    interface_dir: "Content/Interface",
    input_dir: "Content/Input",
    default_main_map: "res://Content/Maps/main.mmap",
    default_material_asset: "res://Content/Materials/default.masset",
    default_input_actions: "res://Content/Input/actions.minput",
    default_input_header: "res://Source/Generated/game_input.h",
    default_input_include: "Generated/game_input.h",
};

impl ProjectLayout {
    pub fn for_version(layout_version: i32) -> &'static ProjectLayout {
        if layout_version <= LEGACY_PROJECT_LAYOUT_VERSION {
            &LAYOUT_V1
        } else {
            &LAYOUT_V2
        }
    }

    pub fn res_path(&self, dir: &str, filename: &str) -> String {
        let mut out = String::from(RES_PREFIX);
        out.push_str(dir);
        if !filename.is_empty() {
            if !dir.is_empty() && !dir.ends_with('/') {
                out.push('/');
            }
            out.push_str(filename);
        }
        out
    }

    pub fn is_source_res_path(&self, res_path: &str) -> bool {
        matches_res_dir(res_path, self.source_dir)
    }

    pub fn is_extensions_res_path(&self, res_path: &str) -> bool {
        matches_res_dir(res_path, self.extensions_dir)
    }

    pub fn is_skipped_from_pack_at_root(&self, root_entry_name: &str) -> bool {
        if matches!(
            root_entry_name,
            "CMakeLists.txt"
                | "CMakePresets.json"
                | "CMakeUserPresets.json"
                | "CMakeCache.txt"
                | "CMakeFiles"
                | "Cargo.toml"
                | "Cargo.lock"
                | "build"
                | "target"
                | "compile_commands.json"
                | "imgui.ini"
        ) || root_entry_name.starts_with("cmake-build")
        {
            return true;
        }
        root_entry_name == self.tests_dir
            || root_entry_name == self.extensions_dir
            || root_entry_name == self.builds_dir
            || matches!(
                root_entry_name,
                "tests" | "system" | "Tests" | "Extensions" | "Builds"
            )
    }
}

fn matches_res_dir(res_path: &str, dir: &str) -> bool {
    let Some(rest) = res_path.strip_prefix(RES_PREFIX) else {
        return false;
    };
    if dir.is_empty() || !rest.starts_with(dir) {
        return false;
    }
    rest.len() == dir.len() || rest.as_bytes()[dir.len()] == b'/'
}

pub fn is_supported_project_layout_version(layout_version: i32) -> bool {
    (LEGACY_PROJECT_LAYOUT_VERSION..=LATEST_PROJECT_LAYOUT_VERSION).contains(&layout_version)
}

pub fn project_layout_version_summary(layout_version: i32) -> &'static str {
    match layout_version {
        1 => "v1 (legacy lowercase: src/, system/, assets/, maps/, ui/, input/)",
        2 => "v2 (structured: Source/, Extensions/, Content/{Maps,Materials,Assets,Interface,Input,Animations,Prefabs}, Tests/, Builds/)",
        _ => "unknown layout version",
    }
}

/// In-memory representation of a `.mproj` file.
#[derive(Debug, Clone)]
pub struct ProjectFile {
    file: PathBuf,
    root: PathBuf,
    canonical_root: PathBuf,
    document: Document,
}

impl ProjectFile {
    /// Creates a new in-memory project at `mproj_file` with the requested layout version.
    pub fn create(
        mproj_file: impl AsRef<Path>,
        name: impl Into<String>,
        layout_version: i32,
    ) -> Self {
        let layout_version = if is_supported_project_layout_version(layout_version) {
            layout_version
        } else {
            LATEST_PROJECT_LAYOUT_VERSION
        };
        let layout = ProjectLayout::for_version(layout_version);
        let file = weakly_canonical(mproj_file.as_ref())
            .unwrap_or_else(|_| mproj_file.as_ref().to_path_buf());
        let root = file.parent().map(Path::to_path_buf).unwrap_or_default();
        let canonical_root = weakly_canonical(&root).unwrap_or_else(|_| root.clone());
        let name = name.into();

        let mut document = Document::new();
        {
            let proj = document.add("project");
            proj.properties.set("name", Value::String(name.clone()));
            proj.properties
                .set("main_map", Value::String(layout.default_main_map.to_string()));
            proj.properties.set(
                "engine_version",
                Value::String(get_editor_version_info().version),
            );
            if layout_version > LEGACY_PROJECT_LAYOUT_VERSION {
                proj.properties
                    .set("layout_version", Value::Int(i64::from(layout_version)));
            }
        }
        {
            let win = document.add("window");
            win.properties.set("title", Value::String(name));
            win.properties.set("width", Value::Int(1280));
            win.properties.set("height", Value::Int(720));
        }

        Self {
            file,
            root,
            canonical_root,
            document,
        }
    }

    /// Loads and validates a `.mproj` file from disk.
    pub fn load(mproj_file: impl AsRef<Path>) -> Result<Self, String> {
        let file = weakly_canonical(mproj_file.as_ref())
            .unwrap_or_else(|_| mproj_file.as_ref().to_path_buf());
        let document = mercury_mtext::load_file(&file).map_err(|e| e.to_string())?;
        if document.find("project").is_none() {
            return Err(format!("{}: missing [project] section", file.display()));
        }
        if let Some(section) = document.find("project")
            && let Some(lv) = section.properties.get("layout_version")
        {
            let Some(parsed) = lv.as_int() else {
                return Err(format!(
                    "{}: invalid [project] layout_version",
                    file.display()
                ));
            };
            if parsed < i64::from(LEGACY_PROJECT_LAYOUT_VERSION) {
                return Err(format!(
                    "{}: invalid [project] layout_version",
                    file.display()
                ));
            }
            if parsed > i64::from(LATEST_PROJECT_LAYOUT_VERSION) {
                return Err(format!(
                    "{}: project layout_version {} is newer than this engine supports ({}); please upgrade Mercury Editor",
                    file.display(),
                    parsed,
                    LATEST_PROJECT_LAYOUT_VERSION
                ));
            }
        }

        if let Some(build) = document.find("build") {
            for key in ["target", "systems_target"] {
                let value = build.properties.get_string(key, "");
                if !value.is_empty() && !Self::is_valid_target_name(&value) {
                    return Err(format!(
                        "{}: invalid [build] {key} \"{value}\" (allowed: letters, digits, '_', '.', '+', '-'; cannot start with '-')",
                        file.display()
                    ));
                }
            }
            validate_build_list(
                &file,
                build,
                "defines",
                Self::is_valid_build_define,
                "expected NAME or NAME=VALUE without whitespace or shell/CMake metacharacters",
            )?;
            validate_build_list(
                &file,
                build,
                "include_dirs",
                Self::is_valid_build_include_dir,
                "expected a project-relative path without '..' or CMake metacharacters",
            )?;
            validate_build_list(
                &file,
                build,
                "libraries",
                Self::is_valid_build_library,
                "expected a library or CMake target name without leading '-' or CMake metacharacters",
            )?;
            for key in PRE_BUILD_COMMAND_KEYS {
                validate_pre_build_commands_list(&file, build, key)?;
            }
            validate_extra_asset_copies(&file, build)?;
        }

        let root = file.parent().map(Path::to_path_buf).unwrap_or_default();
        let canonical_root = weakly_canonical(&root).unwrap_or_else(|_| root.clone());
        Ok(Self {
            file,
            root,
            canonical_root,
            document,
        })
    }

    pub fn save(&self) -> Result<(), String> {
        mercury_mtext::save_file(&self.file, &self.document).map_err(|e| e.to_string())
    }

    pub fn file(&self) -> &Path {
        &self.file
    }

    pub fn root(&self) -> &Path {
        &self.root
    }

    pub fn canonical_root(&self) -> &Path {
        &self.canonical_root
    }

    pub fn document(&self) -> &Document {
        &self.document
    }

    pub fn document_mut(&mut self) -> &mut Document {
        &mut self.document
    }

    fn get_or_add_section(&mut self, tag: &str) -> &mut Section {
        if let Some(idx) = self.document.sections.iter().position(|s| s.tag == tag) {
            return &mut self.document.sections[idx];
        }
        self.document.add(tag)
    }

    pub fn ensure_cache_dir(&self) -> Result<PathBuf, String> {
        ensure_project_cache_dir(&self.root)
    }

    /// Resolves a `res://` or project-relative path inside `self.root`, rejecting path traversal
    /// or symlinks that escape the project root.
    pub fn resolve(&self, res_or_rel: &str) -> Option<PathBuf> {
        if res_or_rel.is_empty() {
            return None;
        }
        let rel = res_or_rel.strip_prefix(RES_PREFIX).unwrap_or(res_or_rel);
        if rel.is_empty() {
            return None;
        }
        let candidate = self.root.join(rel);
        if !is_path_contained_in(&candidate, &self.root) {
            return None;
        }
        weakly_canonical(&candidate).ok()
    }

    pub fn layout_version(&self) -> i32 {
        let Some(sec) = self.document.find("project") else {
            return LEGACY_PROJECT_LAYOUT_VERSION;
        };
        let raw = sec
            .properties
            .get_int("layout_version", i64::from(LEGACY_PROJECT_LAYOUT_VERSION));
        raw.clamp(
            i64::from(LEGACY_PROJECT_LAYOUT_VERSION),
            i64::from(LATEST_PROJECT_LAYOUT_VERSION),
        ) as i32
    }

    pub fn set_layout_version(&mut self, version: i32) -> bool {
        if !is_supported_project_layout_version(version) {
            return false;
        }
        self.get_or_add_section("project")
            .properties
            .set("layout_version", Value::Int(i64::from(version)));
        true
    }

    pub fn layout(&self) -> &'static ProjectLayout {
        ProjectLayout::for_version(self.layout_version())
    }

    pub fn needs_layout_migration(&self) -> bool {
        self.layout_version() < LATEST_PROJECT_LAYOUT_VERSION
    }

    pub fn name(&self) -> String {
        self.document
            .find("project")
            .map(|s| s.properties.get_string("name", "Untitled").to_string())
            .unwrap_or_else(|| "Untitled".to_string())
    }

    pub fn set_name(&mut self, name: impl Into<String>) {
        self.get_or_add_section("project")
            .properties
            .set("name", Value::String(name.into()));
    }

    pub fn version(&self) -> String {
        self.document
            .find("project")
            .map(|s| s.properties.get_string("version", "dev").to_string())
            .unwrap_or_else(|| "dev".to_string())
    }

    pub fn main_map(&self) -> String {
        self.document
            .find("project")
            .map(|s| s.properties.get_string("main_map", "").to_string())
            .unwrap_or_default()
    }

    pub fn set_main_map(&mut self, res_path: impl Into<String>) {
        self.get_or_add_section("project")
            .properties
            .set("main_map", Value::String(res_path.into()));
    }

    pub fn input_actions_path(&self) -> String {
        self.document
            .find("input")
            .map(|s| s.properties.get_string("actions", "").to_string())
            .unwrap_or_default()
    }

    pub fn window_title(&self) -> String {
        let fallback = self.name();
        self.document
            .find("window")
            .map(|s| s.properties.get_string("title", &fallback).to_string())
            .unwrap_or(fallback)
    }

    pub fn package_title(&self) -> String {
        if let Some(sec) = self.document.find("package") {
            let t = sec.properties.get_string("title", "");
            if !t.is_empty() {
                return t.to_string();
            }
        }
        self.window_title()
    }

    pub fn set_package_title(&mut self, title: impl Into<String>) {
        self.get_or_add_section("package")
            .properties
            .set("title", Value::String(title.into()));
    }

    pub fn package_publisher(&self) -> String {
        self.document
            .find("package")
            .map(|s| s.properties.get_string("publisher", "").to_string())
            .unwrap_or_default()
    }

    pub fn set_package_publisher(&mut self, publisher: impl Into<String>) {
        self.get_or_add_section("package")
            .properties
            .set("publisher", Value::String(publisher.into()));
    }

    pub fn package_version(&self) -> String {
        if let Some(sec) = self.document.find("package") {
            let v = sec.properties.get_string("version", "");
            if !v.is_empty() {
                return v.to_string();
            }
        }
        let pv = self.version();
        if !pv.is_empty() && pv != "dev" {
            pv
        } else {
            "1.0.0".to_string()
        }
    }

    pub fn set_package_version(&mut self, version: impl Into<String>) {
        self.get_or_add_section("package")
            .properties
            .set("version", Value::String(version.into()));
    }

    pub fn package_bundle_id(&self) -> String {
        if let Some(sec) = self.document.find("package") {
            let id = sec.properties.get_string("bundle_id", "");
            if !id.is_empty() {
                return id.to_string();
            }
        }
        let pub_slug = slugify_identifier_part(&self.package_publisher(), "mercury");
        let app_slug = slugify_identifier_part(&self.package_title(), "game");
        format!("com.{pub_slug}.{app_slug}")
    }

    pub fn set_package_bundle_id(&mut self, bundle_id: impl Into<String>) {
        self.get_or_add_section("package")
            .properties
            .set("bundle_id", Value::String(bundle_id.into()));
    }

    pub fn package_description(&self) -> String {
        self.document
            .find("package")
            .map(|s| s.properties.get_string("description", "").to_string())
            .unwrap_or_default()
    }

    pub fn set_package_description(&mut self, desc: impl Into<String>) {
        self.get_or_add_section("package")
            .properties
            .set("description", Value::String(desc.into()));
    }

    pub fn package_icon(&self) -> String {
        self.document
            .find("package")
            .map(|s| s.properties.get_string("icon", "").to_string())
            .unwrap_or_default()
    }

    pub fn set_package_icon(&mut self, icon: impl Into<String>) {
        self.get_or_add_section("package")
            .properties
            .set("icon", Value::String(icon.into()));
    }

    pub fn build_output(&self) -> String {
        self.document
            .find("build")
            .map(|s| s.properties.get_string("output", "").to_string())
            .unwrap_or_default()
    }

    pub fn set_build_output(&mut self, output: impl Into<String>) {
        self.get_or_add_section("build")
            .properties
            .set("output", Value::String(output.into()));
    }

    pub fn build_target(&self) -> String {
        let Some(sec) = self.document.find("build") else {
            return String::new();
        };
        let target = sec.properties.get_string("target", "");
        if Self::is_valid_target_name(&target) {
            target
        } else {
            String::new()
        }
    }

    pub fn set_build_target(&mut self, target: impl Into<String>) -> bool {
        let target = target.into();
        if !target.is_empty() && !Self::is_valid_target_name(&target) {
            return false;
        }
        self.get_or_add_section("build")
            .properties
            .set("target", Value::String(target));
        true
    }

    pub fn build_systems_target(&self) -> String {
        if let Some(sec) = self.document.find("build") {
            let explicit = sec.properties.get_string("systems_target", "");
            if !explicit.is_empty() {
                return if Self::is_valid_target_name(&explicit) {
                    explicit
                } else {
                    String::new()
                };
            }
        }
        let target = self.build_target();
        if target.is_empty() {
            String::new()
        } else {
            format!("{target}_systems")
        }
    }

    pub fn build_defines(&self) -> Vec<String> {
        read_validated_build_list(&self.document, "defines", Self::is_valid_build_define)
    }

    pub fn set_build_defines(&mut self, defines: &[impl AsRef<str>]) -> bool {
        write_validated_build_list(
            self.get_or_add_section("build"),
            "defines",
            defines,
            Self::is_valid_build_define,
        )
    }

    pub fn build_include_dirs(&self) -> Vec<String> {
        read_validated_build_list(
            &self.document,
            "include_dirs",
            Self::is_valid_build_include_dir,
        )
    }

    pub fn set_build_include_dirs(&mut self, dirs: &[impl AsRef<str>]) -> bool {
        write_validated_build_list(
            self.get_or_add_section("build"),
            "include_dirs",
            dirs,
            Self::is_valid_build_include_dir,
        )
    }

    pub fn build_libraries(&self) -> Vec<String> {
        read_validated_build_list(&self.document, "libraries", Self::is_valid_build_library)
    }

    pub fn set_build_libraries(&mut self, libs: &[impl AsRef<str>]) -> bool {
        write_validated_build_list(
            self.get_or_add_section("build"),
            "libraries",
            libs,
            Self::is_valid_build_library,
        )
    }

    /// Returns `[build.props] pre_build_commands` (the platform-agnostic default list).
    pub fn pre_build_commands(&self) -> Vec<Vec<String>> {
        read_validated_pre_build_commands(&self.document, "pre_build_commands").unwrap_or_default()
    }

    /// Returns an OS-specific override (`pre_build_commands_macos`, `_linux`, `_windows`)
    /// if that key is explicitly set in `[build.props]`.
    pub fn pre_build_commands_for_os(&self, os: &str) -> Option<Vec<Vec<String>>> {
        let key = match os {
            "macos" => "pre_build_commands_macos",
            "linux" => "pre_build_commands_linux",
            "windows" => "pre_build_commands_windows",
            _ => return None,
        };
        read_validated_pre_build_commands(&self.document, key)
    }

    /// Returns the effective pre-build commands for `os` (`"macos"`, `"linux"`, or `"windows"`):
    /// uses `pre_build_commands_<os>` if present, otherwise falls back to `pre_build_commands`.
    pub fn effective_pre_build_commands_for_os(&self, os: &str) -> Vec<Vec<String>> {
        if let Some(os_cmds) = self.pre_build_commands_for_os(os) {
            os_cmds
        } else {
            self.pre_build_commands()
        }
    }

    /// Returns the effective pre-build commands for the current host OS.
    pub fn effective_pre_build_commands(&self) -> Vec<Vec<String>> {
        let os = if cfg!(target_os = "macos") {
            "macos"
        } else if cfg!(target_os = "windows") {
            "windows"
        } else {
            "linux"
        };
        self.effective_pre_build_commands_for_os(os)
    }

    /// Sets `[build.props] pre_build_commands` (validating each argv array).
    pub fn set_pre_build_commands(&mut self, commands: &[Vec<String>]) -> bool {
        for argv in commands {
            if !Self::is_valid_pre_build_argv(argv) {
                return false;
            }
        }
        let sec = self.get_or_add_section("build");
        if commands.is_empty() {
            sec.properties.remove("pre_build_commands");
            return true;
        }
        let arr = commands
            .iter()
            .map(|argv| Value::Array(argv.iter().cloned().map(Value::String).collect()))
            .collect();
        sec.properties.set("pre_build_commands", Value::Array(arr));
        true
    }

    /// Returns validated `[build.props] extra_asset_copies` entries.
    pub fn extra_asset_copies(&self) -> Vec<AssetCopySpec> {
        let mut out = Vec::new();
        let Some(sec) = self.document.find("build") else {
            return out;
        };
        let Some(arr) = sec
            .properties
            .get("extra_asset_copies")
            .and_then(Value::as_array)
        else {
            return out;
        };
        for item in arr {
            if let Ok(spec) = Self::parse_asset_copy_value(item) {
                out.push(spec);
            }
        }
        out
    }

    /// Sets `[build.props] extra_asset_copies` as `{ src = "...", dst = "..." }` tables.
    pub fn set_extra_asset_copies(&mut self, copies: &[AssetCopySpec]) -> bool {
        for spec in copies {
            if !Self::is_valid_asset_copy_rel_path(&spec.src)
                || !Self::is_valid_asset_copy_rel_path(&spec.dst)
            {
                return false;
            }
        }
        let sec = self.get_or_add_section("build");
        if copies.is_empty() {
            sec.properties.remove("extra_asset_copies");
            return true;
        }
        let arr = copies
            .iter()
            .map(|spec| {
                let mut map = std::collections::BTreeMap::new();
                map.insert("src".to_string(), Value::String(spec.src.clone()));
                map.insert("dst".to_string(), Value::String(spec.dst.clone()));
                Value::Table(map)
            })
            .collect();
        sec.properties.set("extra_asset_copies", Value::Array(arr));
        true
    }

    pub fn render_pipeline(&self) -> String {
        let Some(sec) = self.document.find("render") else {
            return "deferred".to_string();
        };
        let pipeline = sec.properties.get_string("renderer", "").to_ascii_lowercase();
        if pipeline == "forward_plus" || pipeline == "forward+" {
            "forward_plus".to_string()
        } else {
            "deferred".to_string()
        }
    }

    pub fn set_render_pipeline(&mut self, pipeline: &str) {
        let lower = pipeline.to_ascii_lowercase();
        let normalized = if lower == "forward_plus" || lower == "forward+" {
            "forward_plus"
        } else {
            "deferred"
        };
        self.get_or_add_section("render")
            .properties
            .set("renderer", Value::String(normalized.to_string()));
    }

    pub fn is_web_export_supported(&self) -> bool {
        self.render_pipeline() == "forward_plus"
    }

    pub fn render_anti_aliasing(&self) -> String {
        let Some(sec) = self.document.find("render") else {
            return "taa".to_string();
        };
        if sec.properties.get("anti_aliasing").is_some() {
            let mode = sec
                .properties
                .get_string("anti_aliasing", "taa")
                .to_ascii_lowercase();
            return match mode.as_str() {
                "none" | "fxaa" | "taa" => mode,
                _ => "taa".to_string(),
            };
        }
        if sec.properties.get("fxaa").is_some() {
            return if sec.properties.get_bool("fxaa", true) {
                "fxaa".to_string()
            } else {
                "none".to_string()
            };
        }
        "taa".to_string()
    }

    pub fn render_fsr(&self) -> bool {
        self.document
            .find("render")
            .is_some_and(|s| s.properties.get_bool("fsr", false))
    }

    pub fn render_fsr_quality(&self) -> String {
        let Some(sec) = self.document.find("render") else {
            return "ultra".to_string();
        };
        if sec
            .properties
            .get_string("fsr_quality", "ultra")
            .eq_ignore_ascii_case("high")
        {
            "high".to_string()
        } else {
            "ultra".to_string()
        }
    }

    pub fn render_scale(&self) -> f32 {
        let v = self
            .document
            .find("render")
            .map(|s| s.properties.get_float("render_scale", 0.75))
            .unwrap_or(0.75);
        (v as f32).clamp(0.5, 1.0)
    }

    pub fn render_fsr_sharpness(&self) -> f32 {
        let v = self
            .document
            .find("render")
            .map(|s| s.properties.get_float("fsr_sharpness", 0.9))
            .unwrap_or(0.9);
        (v as f32).clamp(0.0, 1.0)
    }

    pub fn render_gi_enabled(&self) -> bool {
        self.document
            .find("render")
            .is_some_and(|s| s.properties.get_bool("gi_enabled", false))
    }

    pub fn render_procedural_sky(&self) -> bool {
        self.document
            .find("render")
            .map(|s| s.properties.get_bool("procedural_sky", true))
            .unwrap_or(true)
    }

    pub fn render_ao_bent_normals(&self) -> bool {
        self.document
            .find("render")
            .is_some_and(|s| s.properties.get_bool("ao_bent_normals", false))
    }

    pub fn render_contact_shadows(&self) -> bool {
        self.document
            .find("render")
            .is_some_and(|s| s.properties.get_bool("contact_shadows", false))
    }

    pub fn render_ssct(&self) -> bool {
        self.document
            .find("render")
            .is_some_and(|s| s.properties.get_bool("ssct_enabled", false))
    }

    pub fn render_high_quality_ao(&self) -> bool {
        self.document
            .find("render")
            .is_some_and(|s| s.properties.get_bool("high_quality_ao", false))
    }

    pub fn crash_reporting_enabled(&self) -> bool {
        self.document
            .find("crash_reporting")
            .is_some_and(|s| s.properties.get_bool("enabled", false))
    }

    pub fn crash_reporting_sentry_dsn(&self) -> String {
        self.document
            .find("crash_reporting")
            .map(|s| s.properties.get_string("sentry_dsn", "").to_string())
            .unwrap_or_default()
    }

    pub fn is_valid_target_name(name: &str) -> bool {
        if name.is_empty()
            || name.len() > 128
            || name == "."
            || name == ".."
            || name.starts_with('-')
        {
            return false;
        }
        name.bytes().all(|b| {
            b.is_ascii_alphanumeric() || b == b'_' || b == b'.' || b == b'+' || b == b'-'
        })
    }

    pub fn is_valid_build_define(define: &str) -> bool {
        if define.is_empty() || define.len() > 256 {
            return false;
        }
        let (name, value) = match define.split_once('=') {
            Some((n, v)) => (n, Some(v)),
            None => (define, None),
        };
        let mut chars = name.bytes();
        let Some(first) = chars.next() else {
            return false;
        };
        if !(first.is_ascii_alphabetic() || first == b'_') {
            return false;
        }
        if !chars.all(|b| b.is_ascii_alphanumeric() || b == b'_') {
            return false;
        }
        if let Some(val) = value {
            if val.is_empty() {
                return false;
            }
            if !val.bytes().all(|b| {
                b.is_ascii_alphanumeric()
                    || b == b'_'
                    || b == b'.'
                    || b == b'+'
                    || b == b'-'
                    || b == b'/'
            }) {
                return false;
            }
        }
        true
    }

    pub fn is_valid_build_include_dir(dir: &str) -> bool {
        if dir.is_empty()
            || dir.len() > 256
            || dir.starts_with('/')
            || dir.starts_with('\\')
            || dir.starts_with('-')
        {
            return false;
        }
        if !dir.bytes().all(|b| {
            b.is_ascii_alphanumeric()
                || b == b'_'
                || b == b'.'
                || b == b'-'
                || b == b'/'
                || b == b'+'
        }) {
            return false;
        }
        !dir.split('/').any(|part| part == "..")
    }

    pub fn is_valid_build_library(lib: &str) -> bool {
        if lib.is_empty()
            || lib.len() > 256
            || lib == "."
            || lib == ".."
            || lib.starts_with('-')
            || lib.starts_with(':')
            || lib.starts_with('/')
            || lib.starts_with('\\')
            || lib.contains("..")
        {
            return false;
        }
        let bytes = lib.as_bytes();
        let mut has_colon = false;
        let mut has_slash = false;
        let mut i = 0;
        while i < bytes.len() {
            let b = bytes[i];
            let allowed = b.is_ascii_alphanumeric()
                || b == b'_'
                || b == b'.'
                || b == b'+'
                || b == b'-'
                || b == b':'
                || b == b'/';
            if !allowed {
                return false;
            }
            if b == b'/' {
                has_slash = true;
            }
            if b == b':' {
                if i == 0
                    || i + 2 >= bytes.len()
                    || bytes[i + 1] != b':'
                    || bytes[i + 2] == b':'
                {
                    return false;
                }
                has_colon = true;
                i += 2;
                continue;
            }
            i += 1;
        }
        !(has_colon && has_slash)
    }

    /// Validates a single pre-build command argv array (non-empty, non-empty program, no NUL/newline in program).
    pub fn is_valid_pre_build_argv(argv: &[String]) -> bool {
        let Some((program, rest)) = argv.split_first() else {
            return false;
        };
        if program.is_empty() || program.contains(['\0', '\r', '\n']) {
            return false;
        }
        rest.iter().all(|arg| !arg.contains('\0'))
    }

    /// Validates a project-relative path for `extra_asset_copies` (rejects absolute paths,
    /// Windows drive prefixes, `..` traversal, NUL/newlines, and bare `.`).
    pub fn is_valid_asset_copy_rel_path(path: &str) -> bool {
        if path.is_empty() || path.len() > 512 || path.contains(['\0', '\r', '\n']) {
            return false;
        }
        if path.starts_with('/') || path.starts_with('\\') {
            return false;
        }
        let bytes = path.as_bytes();
        if bytes.len() >= 2 && bytes[0].is_ascii_alphabetic() && bytes[1] == b':' {
            return false;
        }
        let mut has_normal = false;
        for part in path.split(['/', '\\']) {
            if part == ".." {
                return false;
            }
            if !part.is_empty() && part != "." {
                has_normal = true;
            }
        }
        has_normal
    }

    /// Parses one `extra_asset_copies` item from `{ src = "...", dst = "..." }` or `"src:dst"`.
    pub fn parse_asset_copy_value(value: &Value) -> Result<AssetCopySpec, String> {
        match value {
            Value::Table(map) => {
                for key in map.keys() {
                    if key != "src" && key != "dst" {
                        return Err(format!("unknown key \"{key}\" (expected only src and dst)"));
                    }
                }
                let Some(src) = map.get("src").and_then(Value::as_str) else {
                    return Err("src must be a string".to_string());
                };
                let Some(dst) = map.get("dst").and_then(Value::as_str) else {
                    return Err("dst must be a string".to_string());
                };
                if !Self::is_valid_asset_copy_rel_path(src) {
                    return Err(format!(
                        "invalid src path \"{src}\" (must be a project-relative path without '..' or absolute prefix)"
                    ));
                }
                if !Self::is_valid_asset_copy_rel_path(dst) {
                    return Err(format!(
                        "invalid dst path \"{dst}\" (must be a project-relative path without '..' or absolute prefix)"
                    ));
                }
                Ok(AssetCopySpec {
                    src: src.to_string(),
                    dst: dst.to_string(),
                })
            }
            Value::String(s) => {
                let Some((src, dst)) = s.split_once(':') else {
                    return Err(format!(
                        "invalid copy spec \"{s}\" (expected \"src:dst\" or {{ src = \"...\", dst = \"...\" }})"
                    ));
                };
                if dst.contains(':') {
                    return Err(format!(
                        "invalid copy spec \"{s}\" (must contain a single ':' separating project-relative src and dst)"
                    ));
                }
                if !Self::is_valid_asset_copy_rel_path(src) {
                    return Err(format!(
                        "invalid src path \"{src}\" (must be a project-relative path without '..' or absolute prefix)"
                    ));
                }
                if !Self::is_valid_asset_copy_rel_path(dst) {
                    return Err(format!(
                        "invalid dst path \"{dst}\" (must be a project-relative path without '..' or absolute prefix)"
                    ));
                }
                Ok(AssetCopySpec {
                    src: src.to_string(),
                    dst: dst.to_string(),
                })
            }
            _ => Err(
                "expected { src = \"...\", dst = \"...\" } table or \"src:dst\" string".to_string(),
            ),
        }
    }
}

fn slugify_identifier_part(text: &str, fallback: &str) -> String {
    let mut out = String::new();
    let mut prev_dash = false;
    for b in text.bytes() {
        if b.is_ascii_alphanumeric() {
            out.push((b as char).to_ascii_lowercase());
            prev_dash = false;
        } else if !out.is_empty() && !prev_dash {
            out.push('-');
            prev_dash = true;
        }
    }
    while out.ends_with('-') {
        out.pop();
    }
    if out.is_empty() {
        fallback.to_string()
    } else {
        out
    }
}

fn validate_build_list(
    file: &Path,
    build: &Section,
    key: &str,
    validator: fn(&str) -> bool,
    hint: &str,
) -> Result<(), String> {
    let Some(value) = build.properties.get(key) else {
        return Ok(());
    };
    let Some(arr) = value.as_array() else {
        return Err(format!(
            "{}: [build] {key} must be an array of strings",
            file.display()
        ));
    };
    for item in arr {
        let Some(s) = item.as_str() else {
            return Err(format!(
                "{}: invalid [build] {key} entry \"\" ({hint})",
                file.display()
            ));
        };
        if !validator(s) {
            return Err(format!(
                "{}: invalid [build] {key} entry \"{s}\" ({hint})",
                file.display()
            ));
        }
    }
    Ok(())
}

fn read_validated_build_list(
    doc: &Document,
    key: &str,
    validator: fn(&str) -> bool,
) -> Vec<String> {
    let mut out = Vec::new();
    let Some(sec) = doc.find("build") else {
        return out;
    };
    let Some(arr) = sec.properties.get(key).and_then(Value::as_array) else {
        return out;
    };
    for item in arr {
        if let Some(s) = item.as_str()
            && validator(s)
        {
            out.push(s.to_string());
        }
    }
    out
}

fn write_validated_build_list(
    section: &mut Section,
    key: &str,
    items: &[impl AsRef<str>],
    validator: fn(&str) -> bool,
) -> bool {
    for item in items {
        if !validator(item.as_ref()) {
            return false;
        }
    }
    if items.is_empty() {
        section.properties.remove(key);
        return true;
    }
    let arr = items
        .iter()
        .map(|s| Value::String(s.as_ref().to_string()))
        .collect();
    section.properties.set(key, Value::Array(arr));
    true
}

fn validate_pre_build_commands_list(file: &Path, build: &Section, key: &str) -> Result<(), String> {
    let Some(value) = build.properties.get(key) else {
        return Ok(());
    };
    let Some(arr) = value.as_array() else {
        return Err(format!(
            "{}: [build] {key} must be an array of non-empty argv string arrays",
            file.display()
        ));
    };
    for (idx, entry) in arr.iter().enumerate() {
        let Some(argv_vals) = entry.as_array() else {
            return Err(format!(
                "{}: [build] {key}[{idx}] must be a non-empty array of strings",
                file.display()
            ));
        };
        if argv_vals.is_empty() {
            return Err(format!(
                "{}: [build] {key}[{idx}] must not be empty",
                file.display()
            ));
        }
        let mut argv = Vec::with_capacity(argv_vals.len());
        for arg in argv_vals {
            let Some(s) = arg.as_str() else {
                return Err(format!(
                    "{}: [build] {key}[{idx}] must contain only strings",
                    file.display()
                ));
            };
            argv.push(s.to_string());
        }
        if !ProjectFile::is_valid_pre_build_argv(&argv) {
            return Err(format!(
                "{}: invalid [build] {key}[{idx}] (program must be non-empty without NUL/newlines)",
                file.display()
            ));
        }
    }
    Ok(())
}

fn read_validated_pre_build_commands(doc: &Document, key: &str) -> Option<Vec<Vec<String>>> {
    let sec = doc.find("build")?;
    let val = sec.properties.get(key)?;
    let arr = val.as_array()?;
    let mut out = Vec::with_capacity(arr.len());
    for entry in arr {
        let Some(argv_vals) = entry.as_array() else {
            continue;
        };
        let argv: Option<Vec<String>> = argv_vals
            .iter()
            .map(|v| v.as_str().map(String::from))
            .collect();
        if let Some(argv) = argv
            && ProjectFile::is_valid_pre_build_argv(&argv)
        {
            out.push(argv);
        }
    }
    Some(out)
}

fn validate_extra_asset_copies(file: &Path, build: &Section) -> Result<(), String> {
    let Some(value) = build.properties.get("extra_asset_copies") else {
        return Ok(());
    };
    let Some(arr) = value.as_array() else {
        return Err(format!(
            "{}: [build] extra_asset_copies must be an array",
            file.display()
        ));
    };
    for (idx, item) in arr.iter().enumerate() {
        if let Err(err) = ProjectFile::parse_asset_copy_value(item) {
            return Err(format!(
                "{}: invalid [build] extra_asset_copies[{idx}]: {err}",
                file.display()
            ));
        }
    }
    Ok(())
}
