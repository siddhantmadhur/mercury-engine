// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust Mercury project validator matching `Mercury::introspection::ValidateProject`.

use std::borrow::Cow;
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::fs;
use std::path::{Component, Path, PathBuf};

use mercury_mtext::{
    Document, KeySpec, PropertyList, Section, Value, check_keys, find_key, get_string_key,
};
use serde::{Deserialize, Serialize};
use walkdir::WalkDir;

use crate::registry::{FieldSchema, FieldType, SchemaRegistry};
use crate::suggest::{suggest, suggest_res_path};

const RES_PREFIX: &str = "res://";
const MAX_VALUE_DEPTH: usize = 128;
const MAX_PREFAB_DEPTH: usize = 32;
const LEGACY_LAYOUT_VERSION: i64 = 1;
const LATEST_LAYOUT_VERSION: i64 = 2;

/// Severity of a validation diagnostic.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Severity {
    Error,
    Warning,
}

impl Severity {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Error => "error",
            Self::Warning => "warning",
        }
    }
}

/// One problem found during project validation.
///
/// Mirrors `Mercury::introspection::Diagnostic`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct Diagnostic {
    /// `res://` path (e.g. `"res://Content/Maps/main.mmap"`), or `""` for project-level notes.
    pub file: String,
    /// 1-based line number when known, `0` otherwise.
    pub line: usize,
    pub severity: Severity,
    pub message: String,
    /// Did-you-mean suggestion, or empty string when none (matches C++ JSON schema).
    pub suggestion: String,
}

/// Everything [`validate_project`] found across a project.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ValidationReport {
    pub diagnostics: Vec<Diagnostic>,
}

impl ValidationReport {
    pub fn has_errors(&self) -> bool {
        self.diagnostics
            .iter()
            .any(|d| d.severity == Severity::Error)
    }

    /// Formats the report as JSON matching C++ `ValidationReport::ToJson()`.
    pub fn to_json(&self) -> String {
        #[derive(Serialize)]
        struct JsonReport<'a> {
            has_errors: bool,
            diagnostics: &'a [Diagnostic],
        }
        serde_json::to_string_pretty(&JsonReport {
            has_errors: self.has_errors(),
            diagnostics: &self.diagnostics,
        })
        .unwrap_or_else(|_| "{\"has_errors\":false,\"diagnostics\":[]}".to_owned())
    }

    /// Formats the report as human-readable text matching C++ `ValidationReport::ToText()`.
    pub fn to_text(&self) -> String {
        let mut out = String::new();
        for d in &self.diagnostics {
            let mut prefix = d.file.clone();
            if d.line > 0 {
                let _ = write!(prefix, ":{}", d.line);
            }
            if !prefix.is_empty() {
                prefix.push_str(": ");
            }
            let _ = writeln!(out, "{}{}: {}", prefix, d.severity.as_str(), d.message);
            if !d.suggestion.is_empty() {
                let _ = writeln!(out, "  Did you mean \"{}\"?", d.suggestion);
            }
        }
        out
    }

    fn push(
        &mut self,
        severity: Severity,
        file: impl Into<String>,
        line: usize,
        message: impl Into<String>,
        suggestion: Option<String>,
    ) {
        self.diagnostics.push(Diagnostic {
            file: file.into(),
            line,
            severity,
            message: message.into(),
            suggestion: suggestion.unwrap_or_default(),
        });
    }
}

// ----------------------------------------------------------------- KeySpecs --

const MMAP_KEYS: KeySpec<'static> = KeySpec {
    tag: "mmap",
    attributes: &["format", "editor_version"],
    properties: &[],
    open_properties: false,
};
const MPREFAB_KEYS: KeySpec<'static> = KeySpec {
    tag: "mprefab",
    attributes: &["format", "editor_version"],
    properties: &[],
    open_properties: false,
};
const NODE_KEYS: KeySpec<'static> = KeySpec {
    tag: "node",
    attributes: &["name", "parent", "tag", "layer", "active", "instance"],
    properties: &[],
    open_properties: false,
};
const COMPONENT_KEYS: KeySpec<'static> = KeySpec {
    tag: "component",
    attributes: &["type", "node", "index", "removed"],
    properties: &[],
    open_properties: true,
};
const EXT_RESOURCE_KEYS: KeySpec<'static> = KeySpec {
    tag: "ext_resource",
    attributes: &["id", "path", "type"],
    properties: &[],
    open_properties: false,
};

const MASSET_KEYS: KeySpec<'static> = KeySpec {
    tag: "masset",
    attributes: &["format", "editor_version", "type"],
    properties: &[],
    open_properties: true,
};

const MINPUT_KEYS: KeySpec<'static> = KeySpec {
    tag: "minput",
    attributes: &["format", "editor_version", "header", "class"],
    properties: &[],
    open_properties: false,
};
const INPUT_MAP_KEYS: KeySpec<'static> = KeySpec {
    tag: "map",
    attributes: &["name"],
    properties: &[],
    open_properties: false,
};
const INPUT_ACTION_KEYS: KeySpec<'static> = KeySpec {
    tag: "action",
    attributes: &["name", "type", "control"],
    properties: &["bindings", "composites"],
    open_properties: false,
};

const MANIM_MODEL_KEYS: KeySpec<'static> = KeySpec {
    tag: "model",
    attributes: &[],
    properties: &["model", "loop_clips", "root_motion_node"],
    open_properties: false,
};
const MANIM_PARAMETER_KEYS: KeySpec<'static> = KeySpec {
    tag: "parameter",
    attributes: &["name", "type", "default"],
    properties: &[],
    open_properties: false,
};
const MANIM_LAYER_KEYS: KeySpec<'static> = KeySpec {
    tag: "layer",
    attributes: &["name"],
    properties: &["weight", "blending", "entry_pos", "any_state_pos"],
    open_properties: false,
};
const MANIM_STATE_KEYS: KeySpec<'static> = KeySpec {
    tag: "state",
    attributes: &["layer", "name", "speed", "default"],
    properties: &[
        "clip",
        "blend",
        "parameter",
        "parameter_y",
        "motions",
        "speed_parameter",
        "editor_pos",
    ],
    open_properties: false,
};
const MANIM_TRANSITION_KEYS: KeySpec<'static> = KeySpec {
    tag: "transition",
    attributes: &["layer", "from", "to"],
    properties: &[
        "duration",
        "fixed_duration",
        "offset",
        "has_exit_time",
        "exit_time",
        "conditions",
    ],
    open_properties: false,
};

const MIMPORT_KEYS: KeySpec<'static> = KeySpec {
    tag: "mimport",
    attributes: &["format", "editor_version"],
    properties: &["convention", "scale", "use_file_scale", "max_texture_size"],
    open_properties: false,
};
const MIMPORT_MATERIAL_KEYS: KeySpec<'static> = KeySpec {
    tag: "material",
    attributes: &["name"],
    properties: &[
        "color",
        "emission",
        "metallic",
        "smoothness",
        "transmission",
        "ior",
        "transmission_color",
        "thickness",
        "double_sided",
    ],
    open_properties: false,
};

// Project .mproj section specs (mirrors Project::SectionKeySpec in mercury/project/project.cc)
const PROJECT_KEYS: KeySpec<'static> = KeySpec {
    tag: "project",
    attributes: &["format", "editor_version"],
    properties: &[
        "name",
        "version",
        "main_map",
        "engine_version",
        "layout_version",
    ],
    open_properties: false,
};
const WINDOW_KEYS: KeySpec<'static> = KeySpec {
    tag: "window",
    attributes: &[],
    properties: &["title", "width", "height"],
    open_properties: false,
};
const BUILD_KEYS: KeySpec<'static> = KeySpec {
    tag: "build",
    attributes: &[],
    properties: &[
        "output",
        "target",
        "systems_target",
        "defines",
        "include_dirs",
        "libraries",
        "pre_build_commands",
        "pre_build_commands_macos",
        "pre_build_commands_linux",
        "pre_build_commands_windows",
        "extra_asset_copies",
    ],
    open_properties: false,
};
const PACKAGE_KEYS: KeySpec<'static> = KeySpec {
    tag: "package",
    attributes: &[],
    properties: &[
        "title",
        "publisher",
        "version",
        "bundle_id",
        "description",
        "icon",
    ],
    open_properties: false,
};
const RENDER_KEYS: KeySpec<'static> = KeySpec {
    tag: "render",
    attributes: &[],
    properties: &[
        "renderer",
        "anti_aliasing",
        "fxaa",
        "fsr",
        "fsr_quality",
        "render_scale",
        "fsr_sharpness",
        "post_processing",
        "ssao_intensity",
        "ssao_radius",
        "ssao_samples",
        "ao_bent_normals",
        "contact_shadows",
        "ssct_enabled",
        "ssct_intensity",
        "high_quality_ao",
        "gi_enabled",
        "gi_auto_bake",
        "gi_follow_lights",
        "gi_intensity",
        "gi_sky_occlusion",
        "procedural_sky",
        "skybox_rotation",
        "fog_enabled",
        "volumetric_fog",
        "fog_distance",
        "fog_density",
        "fog_height",
        "fog_height_falloff",
        "fog_color",
        "fog_color_from_ibl",
        "fog_in_scattering_start",
        "fog_in_scattering_size",
        "screen_space_reflections",
        "reflection_distance",
        "reflection_thickness",
        "gpu_occlusion_culling",
        "soft_shadows",
        "outline_layers",
        "outline_width",
        "outline_color",
        "profile",
    ],
    open_properties: false,
};
const PHYSICS_KEYS: KeySpec<'static> = KeySpec {
    tag: "physics",
    attributes: &[],
    properties: &["gravity", "tick_rate", "queries_hit_triggers"],
    open_properties: false,
};
const LAYERS_KEYS: KeySpec<'static> = KeySpec {
    tag: "layers",
    attributes: &[],
    properties: &["names"],
    open_properties: false,
};
const TAGS_KEYS: KeySpec<'static> = KeySpec {
    tag: "tags",
    attributes: &[],
    properties: &["names"],
    open_properties: false,
};
const INPUT_KEYS: KeySpec<'static> = KeySpec {
    tag: "input",
    attributes: &[],
    properties: &["actions"],
    open_properties: false,
};
const IMPORT_KEYS: KeySpec<'static> = KeySpec {
    tag: "import",
    attributes: &[],
    properties: &["model_convention"],
    open_properties: false,
};
const CRASH_REPORTING_KEYS: KeySpec<'static> = KeySpec {
    tag: "crash_reporting",
    attributes: &[],
    properties: &["enabled", "sentry_dsn"],
    open_properties: false,
};

fn project_section_key_spec(tag: &str) -> Option<&'static KeySpec<'static>> {
    match tag {
        "project" => Some(&PROJECT_KEYS),
        "window" => Some(&WINDOW_KEYS),
        "build" => Some(&BUILD_KEYS),
        "package" => Some(&PACKAGE_KEYS),
        "render" => Some(&RENDER_KEYS),
        "physics" => Some(&PHYSICS_KEYS),
        "layers" => Some(&LAYERS_KEYS),
        "tags" => Some(&TAGS_KEYS),
        "input" => Some(&INPUT_KEYS),
        "import" => Some(&IMPORT_KEYS),
        "crash_reporting" => Some(&CRASH_REPORTING_KEYS),
        _ => None,
    }
}

// ------------------------------------------------------------------ Helpers --

fn is_res_path(path: &str) -> bool {
    path.starts_with(RES_PREFIX)
}

/// Resolves a `res://` path under `project_root`, returning `None` if it escapes the project root.
fn resolve_res_path(project_root: &Path, res_path: &str) -> Option<PathBuf> {
    let rel = res_path.strip_prefix(RES_PREFIX)?;
    if rel.is_empty() {
        return None;
    }
    let mut resolved = project_root.to_path_buf();
    for component in Path::new(rel).components() {
        match component {
            Component::Normal(seg) => resolved.push(seg),
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => return None,
        }
    }
    Some(resolved)
}

fn to_res_path(project_root: &Path, file: &Path) -> String {
    let rel = file.strip_prefix(project_root).unwrap_or(file);
    let generic = rel
        .components()
        .filter_map(|c| match c {
            Component::Normal(s) => Some(s.to_string_lossy().into_owned()),
            _ => None,
        })
        .collect::<Vec<_>>()
        .join("/");
    format!("{RES_PREFIX}{generic}")
}

fn check_res_ref(
    report: &mut ValidationReport,
    project_root: &Path,
    file: &str,
    line: usize,
    path: &str,
    all_files: &[String],
) {
    if !is_res_path(path) {
        return;
    }
    let exists = resolve_res_path(project_root, path).is_some_and(|p| p.exists());
    if exists {
        return;
    }
    report.push(
        Severity::Error,
        file,
        line,
        format!("referenced file {path} does not exist"),
        suggest_res_path(path, all_files),
    );
}

fn check_resource_values(
    report: &mut ValidationReport,
    project_root: &Path,
    file: &str,
    line: usize,
    properties: &PropertyList,
    all_files: &[String],
) {
    fn visit(
        value: &Value,
        depth: usize,
        report: &mut ValidationReport,
        project_root: &Path,
        file: &str,
        line: usize,
        all_files: &[String],
    ) {
        if depth >= MAX_VALUE_DEPTH {
            return;
        }
        match value {
            Value::Array(items) => {
                for item in items {
                    visit(item, depth + 1, report, project_root, file, line, all_files);
                }
            }
            Value::ResourceRef(path) => {
                check_res_ref(report, project_root, file, line, path, all_files);
            }
            _ => {}
        }
    }
    for prop in properties {
        visit(&prop.value, 0, report, project_root, file, line, all_files);
    }
}

fn check_section_keys(
    report: &mut ValidationReport,
    res_path: &str,
    section: &Section,
    spec: &KeySpec<'_>,
) {
    let known = spec.all_known_keys();
    for issue in check_keys(section, spec) {
        let suggestion = suggest(&issue.key, &known, 1).into_iter().next();
        report.push(
            Severity::Error,
            res_path,
            issue.line,
            issue.message(),
            suggestion,
        );
    }
}

/// Checks whether `value` matches the expected [`FieldType`] (using Mercury's reflection
/// compatibility rules from `mercury/scripting/reflection.cc`).
fn value_matches_field_type(value: &Value, expected: &FieldType) -> bool {
    if value.is_nil() {
        // `{ nil = true }` represents an explicitly unset optional field.
        return true;
    }
    match expected {
        FieldType::Bool => matches!(value, Value::Bool(_) | Value::Int(_)),
        FieldType::Int => matches!(value, Value::Int(_)),
        FieldType::Float => matches!(value, Value::Float(_) | Value::Int(_)),
        FieldType::String => matches!(value, Value::String(_)),
        FieldType::Vector2 => matches!(value, Value::Vec2(_)),
        FieldType::Vector3 => matches!(value, Value::Vec3(_) | Value::Vec2(_)),
        FieldType::Vector4 => matches!(value, Value::Vec4(_) | Value::Color(_)),
        FieldType::Quat => matches!(value, Value::Quat(_) | Value::Vec4(_)),
        FieldType::Color => matches!(value, Value::Color(_) | Value::Vec4(_)),
        FieldType::NodePath => matches!(value, Value::NodePath(_) | Value::String(_)),
        FieldType::Resource => {
            matches!(
                value,
                Value::ResourceRef(_) | Value::ExtResource(_) | Value::String(_)
            )
        }
        FieldType::Enum => matches!(value, Value::String(_) | Value::Int(_)),
        FieldType::List => matches!(value, Value::Array(_)),
        FieldType::Event => matches!(value, Value::Array(_)),
        FieldType::Unknown(_) => true,
    }
}

fn check_field_value(
    field: &FieldSchema,
    value: &Value,
    report: &mut ValidationReport,
    file: &str,
    line: usize,
) {
    if !value_matches_field_type(value, &field.field_type) {
        report.push(
            Severity::Error,
            file,
            line,
            format!(
                "field \"{}\" expects type {}, got {}",
                field.name,
                field.field_type.as_str(),
                value.type_name()
            ),
            None,
        );
        return;
    }

    if field.field_type == FieldType::Enum {
        if let Some(text) = value.as_str() {
            if !field.enum_values.iter().any(|v| v == text) {
                let allowed = field.enum_values.join(", ");
                let suggestion = suggest(text, &field.enum_values, 1).into_iter().next();
                report.push(
                    Severity::Error,
                    file,
                    line,
                    format!(
                        "value \"{text}\" is not one of the {} enum's values ({allowed})",
                        field.name
                    ),
                    suggestion,
                );
            }
        } else if let Some(idx) = value.as_int()
            && (idx < 0 || idx as usize >= field.enum_values.len())
        {
            report.push(
                Severity::Error,
                file,
                line,
                format!(
                    "enum index {idx} is out of range for {} (0..{})",
                    field.name,
                    field.enum_values.len()
                ),
                None,
            );
        }
    } else if field.field_type == FieldType::List
        && let (Some(elem_ty), Some(items)) = (field.element_type(), value.as_array())
    {
        for (idx, item) in items.iter().enumerate() {
            if !value_matches_field_type(item, &elem_ty) {
                report.push(
                    Severity::Error,
                    file,
                    line,
                    format!(
                        "field \"{}\"[{}] expects type {}, got {}",
                        field.name,
                        idx,
                        elem_ty.as_str(),
                        item.type_name()
                    ),
                    None,
                );
                break;
            }
        }
    }
}

fn collect_ext_refs(properties: &PropertyList) -> Vec<String> {
    fn visit(value: &Value, depth: usize, out: &mut Vec<String>) {
        if depth >= MAX_VALUE_DEPTH {
            return;
        }
        match value {
            Value::Array(items) => {
                for item in items {
                    visit(item, depth + 1, out);
                }
            }
            Value::ExtResource(id) => out.push(id.clone()),
            _ => {}
        }
    }
    let mut out = Vec::new();
    for prop in properties {
        visit(&prop.value, 0, &mut out);
    }
    out
}

/// Collects relative node paths provided by a prefab file (e.g., `""`, `"Child"`, `"Child/Sub"`).
fn load_prefab_node_paths(
    project_root: &Path,
    prefab_res: &str,
    depth: usize,
) -> Option<BTreeSet<String>> {
    if depth >= MAX_PREFAB_DEPTH {
        return None;
    }
    let file = resolve_res_path(project_root, prefab_res)?;
    let text = fs::read_to_string(&file).ok()?;
    let doc = mercury_mtext::parse(&text).ok()?;

    let mut ext_paths: BTreeMap<String, String> = BTreeMap::new();
    for s in &doc.sections {
        if s.tag == "ext_resource" {
            let id = s.attributes.get_string("id", "");
            let path = s.attributes.get_string("path", "");
            if !id.is_empty() {
                ext_paths.insert(id, path);
            }
        }
    }

    let mut paths: BTreeSet<String> = BTreeSet::new();
    let mut has_root = false;
    for s in &doc.sections {
        if s.tag != "node" {
            continue;
        }
        let name = s.attributes.get_string("name", "");
        if name.is_empty() {
            continue;
        }
        let node_path = if !s.attributes.has("parent") {
            if has_root {
                continue;
            }
            has_root = true;
            ".".to_owned()
        } else {
            let parent = s.attributes.get_string("parent", "");
            if !paths.contains(&parent) {
                continue;
            }
            if parent == "." {
                name
            } else {
                format!("{parent}/{name}")
            }
        };
        paths.insert(node_path.clone());

        if let Some(inst_val) = s.attributes.get("instance") {
            let inst_path = match inst_val {
                Value::ExtResource(id) => ext_paths.get(id).cloned(),
                Value::ResourceRef(p) | Value::String(p) => Some(p.clone()),
                _ => None,
            };
            if let Some(inst_path) = inst_path
                && let Some(sub_paths) = load_prefab_node_paths(project_root, &inst_path, depth + 1)
            {
                for sub in sub_paths {
                    if sub == "." {
                        continue;
                    }
                    let joined = if node_path == "." {
                        sub
                    } else {
                        format!("{node_path}/{sub}")
                    };
                    paths.insert(joined);
                }
            }
        }
    }
    Some(paths)
}

// --------------------------------------------------------- Per-format checks --

fn validate_map_file(
    report: &mut ValidationReport,
    project_root: &Path,
    res_path: &str,
    document: &Document,
    registry: &SchemaRegistry,
    component_names: &[String],
    all_files: &[String],
) {
    // 1. Key placement and unknown section keys.
    for section in &document.sections {
        match section.tag.as_str() {
            "mmap" => check_section_keys(report, res_path, section, &MMAP_KEYS),
            "mprefab" => check_section_keys(report, res_path, section, &MPREFAB_KEYS),
            "node" => check_section_keys(report, res_path, section, &NODE_KEYS),
            "component" => check_section_keys(report, res_path, section, &COMPONENT_KEYS),
            "ext_resource" => check_section_keys(report, res_path, section, &EXT_RESOURCE_KEYS),
            _ => {}
        }
    }

    // Check header tag.
    if let Some(header) = document.header()
        && header.tag != "mmap"
        && header.tag != "mprefab"
    {
        report.push(
            Severity::Error,
            res_path,
            header.line,
            format!("expected [mmap] or [mprefab] header, found [{}]", header.tag),
            None,
        );
    }

    // 2. External resources: declared ids & res:// target existence.
    let mut ext_paths: BTreeMap<String, String> = BTreeMap::new();
    for section in &document.sections {
        if section.tag != "ext_resource" {
            continue;
        }
        let id = section.attributes.get_string("id", "");
        let path = section.attributes.get_string("path", "");
        if id.is_empty() {
            report.push(
                Severity::Error,
                res_path,
                section.line,
                "ext_resource needs an id",
                None,
            );
        } else {
            ext_paths.insert(id, path.clone());
        }
        if !path.is_empty() {
            check_res_ref(report, project_root, res_path, section.line, &path, all_files);
        }
    }

    // 3. Node hierarchy structural validation (root first, parents before children, duplicates, prefab instances).
    let mut declared_nodes: BTreeSet<String> = BTreeSet::new();
    let mut prefab_nodes: BTreeSet<String> = BTreeSet::new();
    let mut has_root = false;

    for section in &document.sections {
        if section.tag != "node" {
            continue;
        }
        let name = section.attributes.get_string("name", "");
        if name.is_empty() {
            report.push(
                Severity::Error,
                res_path,
                section.line,
                "node needs a name",
                None,
            );
            continue;
        }

        let mut instance_path = String::new();
        if let Some(val) = section.attributes.get("instance") {
            match val {
                Value::ExtResource(id) => match ext_paths.get(id) {
                    Some(p) => instance_path = p.clone(),
                    None => {
                        report.push(
                            Severity::Error,
                            res_path,
                            section.line,
                            format!("ExtResource(\"{id}\") is not declared"),
                            None,
                        );
                    }
                },
                Value::ResourceRef(p) | Value::String(p) => {
                    instance_path = p.clone();
                    if is_res_path(p) {
                        check_res_ref(report, project_root, res_path, section.line, p, all_files);
                    }
                }
                _ => {}
            }
        }

        let node_path = if !section.attributes.has("parent") {
            if has_root {
                report.push(
                    Severity::Error,
                    res_path,
                    section.line,
                    "only one node may omit parent",
                    None,
                );
                continue;
            }
            has_root = true;
            ".".to_owned()
        } else {
            let parent_path = section.attributes.get_string("parent", "");
            if !has_root {
                if parent_path.is_empty() || parent_path == "." {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        "the root node must not have a parent (omit parent on the first [[node]])",
                        None,
                    );
                } else {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        "the root node must come first",
                        None,
                    );
                }
                continue;
            }
            if !declared_nodes.contains(&parent_path) && !prefab_nodes.contains(&parent_path) {
                report.push(
                    Severity::Error,
                    res_path,
                    section.line,
                    format!(
                        "parent \"{parent_path}\" of node \"{name}\" not found (parents must come before children)"
                    ),
                    None,
                );
                continue;
            }
            let full = if parent_path == "." {
                name.clone()
            } else {
                format!("{parent_path}/{name}")
            };
            if declared_nodes.contains(&full) {
                report.push(
                    Severity::Error,
                    res_path,
                    section.line,
                    format!("duplicate node name \"{name}\""),
                    None,
                );
                continue;
            }
            full
        };

        declared_nodes.insert(node_path.clone());

        if !instance_path.is_empty()
            && let Some(sub_paths) = load_prefab_node_paths(project_root, &instance_path, 0)
        {
            for sub in sub_paths {
                if sub == "." {
                    continue;
                }
                let joined = if node_path == "." {
                    sub
                } else {
                    format!("{node_path}/{sub}")
                };
                prefab_nodes.insert(joined);
            }
        }
    }

    if !has_root {
        report.push(Severity::Error, res_path, 1, "map has no root node", None);
    }

    // 4. Component validation: type existence, fields, enum values, types, node target, ext refs.
    let mut reported_types: BTreeSet<String> = BTreeSet::new();
    let mut reported_fields: BTreeSet<String> = BTreeSet::new();

    for section in &document.sections {
        if section.tag != "component" {
            continue;
        }
        let comp_type = section.attributes.get_string("type", "");
        if comp_type.is_empty() {
            report.push(
                Severity::Error,
                res_path,
                section.line,
                "component needs a type",
                None,
            );
            continue;
        }

        let node_path = section.attributes.get_string("node", ".");
        if has_root && !declared_nodes.contains(&node_path) && !prefab_nodes.contains(&node_path) {
            report.push(
                Severity::Error,
                res_path,
                section.line,
                format!("component {comp_type} refers to missing node \"{node_path}\""),
                None,
            );
        }

        for ext_id in collect_ext_refs(&section.properties) {
            if !ext_paths.contains_key(&ext_id) {
                report.push(
                    Severity::Error,
                    res_path,
                    section.line,
                    format!("ExtResource(\"{ext_id}\") is not declared"),
                    None,
                );
            }
        }

        let Some(info) = registry.find_component(&comp_type) else {
            if reported_types.insert(comp_type.clone()) {
                let suggestion = suggest(&comp_type, component_names, 1).into_iter().next();
                report.push(
                    Severity::Warning,
                    res_path,
                    section.line,
                    format!(
                        "component type \"{comp_type}\" is not registered (is its script's schema loaded?)"
                    ),
                    suggestion,
                );
            }
            continue;
        };

        let field_names: Vec<String> = info.fields.iter().map(|f| f.name.clone()).collect();
        for prop in &section.properties {
            if let Some(field) = info.find_field(&prop.key) {
                check_field_value(field, &prop.value, report, res_path, section.line);
                continue;
            }
            if !reported_fields.insert(format!("{comp_type}/{}", prop.key)) {
                continue;
            }
            let suggestion = suggest(&prop.key, &field_names, 1).into_iter().next();
            report.push(
                Severity::Error,
                res_path,
                section.line,
                format!(
                    "unknown property field \"{}\" of component {comp_type}",
                    prop.key
                ),
                suggestion,
            );
        }
    }

    // 5. Direct res:// resource references anywhere else.
    for section in &document.sections {
        if section.tag == "ext_resource" {
            continue;
        }
        check_resource_values(
            report,
            project_root,
            res_path,
            section.line,
            &section.attributes,
            all_files,
        );
        check_resource_values(
            report,
            project_root,
            res_path,
            section.line,
            &section.properties,
            all_files,
        );
    }
}

fn validate_asset_file(
    report: &mut ValidationReport,
    project_root: &Path,
    res_path: &str,
    document: &Document,
    registry: &SchemaRegistry,
    asset_type_names: &[String],
    all_files: &[String],
) {
    for section in &document.sections {
        if section.tag == "masset" {
            check_section_keys(report, res_path, section, &MASSET_KEYS);
        }
    }
    let Some(header) = document.find("masset") else {
        report.push(
            Severity::Error,
            res_path,
            1,
            "missing [masset] header with format = 2",
            None,
        );
        return;
    };
    let asset_type = get_string_key(header, "type", "");
    if asset_type.is_empty() {
        report.push(
            Severity::Error,
            res_path,
            1,
            "the [masset] header has no type",
            None,
        );
        return;
    }

    let Some(info) = registry.find_asset_type(&asset_type) else {
        let suggestion = suggest(&asset_type, asset_type_names, 1).into_iter().next();
        report.push(
            Severity::Warning,
            res_path,
            1,
            format!("asset type \"{asset_type}\" is not registered"),
            suggestion,
        );
        check_resource_values(report, project_root, res_path, 0, &header.properties, all_files);
        return;
    };

    let field_names: Vec<String> = info.fields.iter().map(|f| f.name.clone()).collect();
    for prop in &header.properties {
        if let Some(field) = info.find_field(&prop.key) {
            check_field_value(field, &prop.value, report, res_path, 1);
            continue;
        }
        let suggestion = suggest(&prop.key, &field_names, 1).into_iter().next();
        report.push(
            Severity::Error,
            res_path,
            1,
            format!("unknown field \"{}\" of asset {asset_type}", prop.key),
            suggestion,
        );
    }
    check_resource_values(report, project_root, res_path, 0, &header.properties, all_files);
}

fn validate_animator_file(
    report: &mut ValidationReport,
    project_root: &Path,
    res_path: &str,
    document: &Document,
    all_files: &[String],
) {
    for section in &document.sections {
        let spec = match section.tag.as_str() {
            "model" => Some(&MANIM_MODEL_KEYS),
            "parameter" => Some(&MANIM_PARAMETER_KEYS),
            "layer" => Some(&MANIM_LAYER_KEYS),
            "state" => Some(&MANIM_STATE_KEYS),
            "transition" => Some(&MANIM_TRANSITION_KEYS),
            _ => None,
        };
        if let Some(spec) = spec {
            check_section_keys(report, res_path, section, spec);
        }
    }

    let parameters: Vec<String> = document
        .sections
        .iter()
        .filter(|s| s.tag == "parameter")
        .map(|s| get_string_key(s, "name", ""))
        .collect();

    let check_parameter = |report: &mut ValidationReport, name: &str, line: usize| {
        if name.is_empty() || parameters.iter().any(|p| p == name) {
            return;
        }
        let suggestion = suggest(name, &parameters, 1).into_iter().next();
        report.push(
            Severity::Warning,
            res_path,
            line,
            format!("animator parameter \"{name}\" is not declared"),
            suggestion,
        );
    };

    // Track states per layer so transitions can verify `from` and `to`.
    let mut layer_states: BTreeMap<String, BTreeSet<String>> = BTreeMap::new();
    for section in &document.sections {
        if section.tag == "layer" {
            let name = get_string_key(section, "name", "");
            layer_states.entry(name).or_default();
        }
    }
    for section in &document.sections {
        if section.tag == "state" {
            let layer = get_string_key(section, "layer", "");
            let state_name = get_string_key(section, "name", "");
            layer_states.entry(layer).or_default().insert(state_name);
        }
    }

    const VALID_MODES: &[&str] = &["if", "ifnot", "greater", "less", "equals", "notequal"];
    const THRESHOLD_MODES: &[&str] = &["greater", "less", "equals", "notequal"];

    for section in &document.sections {
        match section.tag.as_str() {
            "model" => {
                if let Some(val) = find_key(section, "model") {
                    let model_res = match val {
                        Value::ResourceRef(p) | Value::String(p) => p.as_str(),
                        _ => "",
                    };
                    if !model_res.is_empty() {
                        check_res_ref(
                            report,
                            project_root,
                            res_path,
                            section.line,
                            model_res,
                            all_files,
                        );
                    }
                }
            }
            "state" => {
                for key in ["speed_parameter", "parameter", "parameter_y"] {
                    let name = get_string_key(section, key, "");
                    check_parameter(report, &name, section.line);
                }
                if get_string_key(section, "clip", "").is_empty()
                    && find_key(section, "motions").is_none()
                {
                    let state_name = get_string_key(section, "name", "");
                    report.push(
                        Severity::Warning,
                        res_path,
                        section.line,
                        format!("state \"{state_name}\" has no clip or motions"),
                        None,
                    );
                }
            }
            "transition" => {
                let layer = get_string_key(section, "layer", "");
                let from = get_string_key(section, "from", "");
                let to = get_string_key(section, "to", "");
                let states = layer_states.get(&layer);
                let from_ok = from == "Any State"
                    || states.is_some_and(|s| s.contains(&from));
                let to_ok = states.is_some_and(|s| s.contains(&to));
                if !from_ok || !to_ok {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        format!("transition {from} -> {to} names a missing state"),
                        None,
                    );
                }

                if let Some(Value::Array(conds)) = find_key(section, "conditions") {
                    for item in conds {
                        let Some(parts) = item.as_array() else {
                            report.push(
                                Severity::Warning,
                                res_path,
                                section.line,
                                "transition condition must be a non-empty array ([parameter, mode] or [parameter, mode, threshold])",
                                None,
                            );
                            continue;
                        };
                        if parts.is_empty() {
                            report.push(
                                Severity::Warning,
                                res_path,
                                section.line,
                                "transition condition must be a non-empty array ([parameter, mode] or [parameter, mode, threshold])",
                                None,
                            );
                            continue;
                        }
                        let param_name = parts[0].as_str().unwrap_or("");
                        check_parameter(report, param_name, section.line);
                        if parts.len() < 2 {
                            report.push(
                                Severity::Warning,
                                res_path,
                                section.line,
                                format!(
                                    "transition condition for \"{param_name}\" has fewer than 2 elements (expected [parameter, mode] or [parameter, mode, threshold])"
                                ),
                                None,
                            );
                        } else {
                            let mode = parts[1].as_str().unwrap_or("");
                            if !VALID_MODES.contains(&mode) {
                                let suggestion =
                                    suggest(mode, VALID_MODES, 1).into_iter().next();
                                report.push(
                                    Severity::Warning,
                                    res_path,
                                    section.line,
                                    format!(
                                        "transition condition for \"{param_name}\" has unknown operator \"{mode}\" (valid: if, ifnot, greater, less, equals, notequal)"
                                    ),
                                    suggestion,
                                );
                            } else if THRESHOLD_MODES.contains(&mode) && parts.len() < 3 {
                                report.push(
                                    Severity::Warning,
                                    res_path,
                                    section.line,
                                    format!(
                                        "transition condition for \"{param_name}\" with operator \"{mode}\" is missing a threshold value"
                                    ),
                                    None,
                                );
                            }
                            if parts.len() > 3 {
                                report.push(
                                    Severity::Warning,
                                    res_path,
                                    section.line,
                                    format!(
                                        "transition condition for \"{param_name}\" has {} elements (expected 2 or 3)",
                                        parts.len()
                                    ),
                                    None,
                                );
                            }
                        }
                    }
                }
            }
            _ => {}
        }
    }
}

fn validate_input_actions_file(
    report: &mut ValidationReport,
    project_root: &Path,
    res_path: &str,
    document: &Document,
    all_files: &[String],
) {
    for section in &document.sections {
        match section.tag.as_str() {
            "minput" => {
                check_section_keys(report, res_path, section, &MINPUT_KEYS);
                let header = get_string_key(section, "header", "");
                if !header.is_empty() {
                    check_res_ref(
                        report,
                        project_root,
                        res_path,
                        section.line,
                        &header,
                        all_files,
                    );
                }
            }
            "map" => check_section_keys(report, res_path, section, &INPUT_MAP_KEYS),
            "action" => check_section_keys(report, res_path, section, &INPUT_ACTION_KEYS),
            _ => {}
        }
    }

    let mut names: BTreeSet<String> = BTreeSet::new();
    for section in &document.sections {
        if section.tag != "action" {
            continue;
        }
        let name = get_string_key(section, "name", "");
        if name.is_empty() {
            report.push(
                Severity::Warning,
                res_path,
                section.line,
                "action has no name",
                None,
            );
            continue;
        }
        if !names.insert(name.clone()) {
            report.push(
                Severity::Warning,
                res_path,
                section.line,
                format!("duplicate action \"{name}\""),
                None,
            );
        }
    }
}

fn validate_project_file(
    report: &mut ValidationReport,
    project_root: &Path,
    res_path: &str,
    document: &Document,
    all_files: &[String],
) {
    if document.find("project").is_none() {
        report.push(
            Severity::Error,
            res_path,
            1,
            "missing [project] section",
            None,
        );
    }

    for section in &document.sections {
        if let Some(spec) = project_section_key_spec(&section.tag) {
            check_section_keys(report, res_path, section, spec);
        }
        match section.tag.as_str() {
            "project" => {
                if let Some(lv) = find_key(section, "layout_version") {
                    match lv.as_int() {
                        Some(v) if (LEGACY_LAYOUT_VERSION..=LATEST_LAYOUT_VERSION).contains(&v) => {}
                        Some(v) if v > LATEST_LAYOUT_VERSION => {
                            report.push(
                                Severity::Error,
                                res_path,
                                section.line,
                                format!(
                                    "project layout_version {v} is newer than this engine supports ({LATEST_LAYOUT_VERSION}); please upgrade Mercury Editor"
                                ),
                                None,
                            );
                        }
                        _ => {
                            report.push(
                                Severity::Error,
                                res_path,
                                section.line,
                                "invalid [project] layout_version",
                                None,
                            );
                        }
                    }
                }
                let main_map = get_string_key(section, "main_map", "");
                check_res_ref(
                    report,
                    project_root,
                    res_path,
                    section.line,
                    &main_map,
                    all_files,
                );
            }
            "input" => {
                let actions = get_string_key(section, "actions", "");
                check_res_ref(
                    report,
                    project_root,
                    res_path,
                    section.line,
                    &actions,
                    all_files,
                );
            }
            "package" => {
                let icon = get_string_key(section, "icon", "");
                check_res_ref(
                    report,
                    project_root,
                    res_path,
                    section.line,
                    &icon,
                    all_files,
                );
            }
            "build" => {
                validate_build_section(report, project_root, res_path, section);
            }
            _ => {}
        }
    }
}

fn is_valid_project_rel_copy_path(path: &str) -> bool {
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

fn path_traverses_symlink_under_root(project_root: &Path, rel: &str) -> bool {
    let mut cur = project_root.to_path_buf();
    for part in rel.split(['/', '\\']) {
        if part.is_empty() || part == "." {
            continue;
        }
        cur.push(part);
        if let Ok(meta) = fs::symlink_metadata(&cur)
            && meta.file_type().is_symlink()
        {
            return true;
        }
    }
    false
}

fn validate_build_section(
    report: &mut ValidationReport,
    project_root: &Path,
    res_path: &str,
    section: &Section,
) {
    for key in [
        "pre_build_commands",
        "pre_build_commands_macos",
        "pre_build_commands_linux",
        "pre_build_commands_windows",
    ] {
        let Some(val) = find_key(section, key) else {
            continue;
        };
        let Some(arr) = val.as_array() else {
            report.push(
                Severity::Error,
                res_path,
                section.line,
                format!("[build.props] {key} must be an array of non-empty argv string arrays"),
                None,
            );
            continue;
        };
        for (idx, item) in arr.iter().enumerate() {
            let Some(argv) = item.as_array() else {
                report.push(
                    Severity::Error,
                    res_path,
                    section.line,
                    format!("[build.props] {key}[{idx}] must be a non-empty array of strings"),
                    None,
                );
                continue;
            };
            if argv.is_empty() {
                report.push(
                    Severity::Error,
                    res_path,
                    section.line,
                    format!("[build.props] {key}[{idx}] must not be empty"),
                    None,
                );
                continue;
            }
            for (arg_idx, arg) in argv.iter().enumerate() {
                let Some(s) = arg.as_str() else {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        format!("[build.props] {key}[{idx}][{arg_idx}] must be a string"),
                        None,
                    );
                    continue;
                };
                if arg_idx == 0 && (s.is_empty() || s.contains(['\0', '\r', '\n'])) {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        format!(
                            "[build.props] {key}[{idx}][0] must be a non-empty executable name without NUL or newlines"
                        ),
                        None,
                    );
                } else if s.contains('\0') {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        format!("[build.props] {key}[{idx}][{arg_idx}] must not contain NUL"),
                        None,
                    );
                }
            }
        }
    }

    if let Some(val) = find_key(section, "extra_asset_copies") {
        let Some(arr) = val.as_array() else {
            report.push(
                Severity::Error,
                res_path,
                section.line,
                "[build.props] extra_asset_copies must be an array of { src, dst } tables or \"src:dst\" strings",
                None,
            );
            return;
        };
        for (idx, item) in arr.iter().enumerate() {
            let parsed: Result<(&str, &str), String> = match item {
                Value::Table(map) => {
                    let unknown = map.keys().find(|k| k.as_str() != "src" && k.as_str() != "dst");
                    if let Some(k) = unknown {
                        Err(format!("unknown key \"{k}\" (expected only src and dst)"))
                    } else {
                        match (
                            map.get("src").and_then(Value::as_str),
                            map.get("dst").and_then(Value::as_str),
                        ) {
                            (Some(src), Some(dst)) => Ok((src, dst)),
                            (None, _) => Err("src must be a string".to_string()),
                            (_, None) => Err("dst must be a string".to_string()),
                        }
                    }
                }
                Value::String(s) => match s.split_once(':') {
                    Some((src, dst)) if !dst.contains(':') => Ok((src, dst)),
                    _ => Err(format!(
                        "invalid copy spec \"{s}\" (expected \"src:dst\" or {{ src = \"...\", dst = \"...\" }})"
                    )),
                },
                _ => Err("expected { src = \"...\", dst = \"...\" } table or \"src:dst\" string".to_string()),
            };
            match parsed {
                Err(msg) => {
                    report.push(
                        Severity::Error,
                        res_path,
                        section.line,
                        format!("[build.props] extra_asset_copies[{idx}]: {msg}"),
                        None,
                    );
                }
                Ok((src, dst)) => {
                    if !is_valid_project_rel_copy_path(src) {
                        report.push(
                            Severity::Error,
                            res_path,
                            section.line,
                            format!(
                                "[build.props] extra_asset_copies[{idx}].src \"{src}\" must be a relative path contained inside the project root"
                            ),
                            None,
                        );
                    } else if path_traverses_symlink_under_root(project_root, src) {
                        report.push(
                            Severity::Error,
                            res_path,
                            section.line,
                            format!(
                                "[build.props] extra_asset_copies[{idx}].src \"{src}\" traverses a symlink and is rejected"
                            ),
                            None,
                        );
                    }
                    if !is_valid_project_rel_copy_path(dst) {
                        report.push(
                            Severity::Error,
                            res_path,
                            section.line,
                            format!(
                                "[build.props] extra_asset_copies[{idx}].dst \"{dst}\" must be a relative path contained inside the project root"
                            ),
                            None,
                        );
                    } else if path_traverses_symlink_under_root(project_root, dst) {
                        report.push(
                            Severity::Error,
                            res_path,
                            section.line,
                            format!(
                                "[build.props] extra_asset_copies[{idx}].dst \"{dst}\" traverses a symlink and is rejected"
                            ),
                            None,
                        );
                    }
                }
            }
        }
    }
}

fn validate_mimport_file(report: &mut ValidationReport, res_path: &str, document: &Document) {
    for section in &document.sections {
        match section.tag.as_str() {
            "mimport" => check_section_keys(report, res_path, section, &MIMPORT_KEYS),
            "material" => check_section_keys(report, res_path, section, &MIMPORT_MATERIAL_KEYS),
            _ => {}
        }
    }
}

fn collect_project_files(root: &Path) -> (Vec<PathBuf>, Vec<String>) {
    let mut project_files = Vec::new();
    let mut all_files = Vec::new();

    let walker = WalkDir::new(root)
        .follow_links(false)
        .into_iter()
        .filter_entry(|entry| {
            if entry.depth() == 0 {
                return true;
            }
            let name = entry.file_name().to_string_lossy();
            if entry.file_type().is_dir() && (name.is_empty() || name.starts_with('.')) {
                return false;
            }
            true
        });

    for entry in walker.flatten() {
        if entry.depth() == 0 {
            continue;
        }
        let ft = entry.file_type();
        if !ft.is_file() || ft.is_symlink() {
            continue;
        }
        let path = entry.into_path();
        all_files.push(to_res_path(root, &path));
        if let Some(ext) = path.extension().and_then(|e| e.to_str())
            && matches!(
                ext,
                "mproj" | "mmap" | "mprefab" | "masset" | "manim" | "minput" | "mimport"
            )
        {
            project_files.push(path);
        }
    }

    project_files.sort();
    all_files.sort();
    (project_files, all_files)
}

fn check_unbuilt_cpp_sources(
    report: &mut ValidationReport,
    project_root: &Path,
    primary_mproj: Option<&Document>,
) {
    let Some(doc) = primary_mproj else {
        return;
    };
    let has_build_target = doc
        .find("build")
        .is_some_and(|s| !get_string_key(s, "target", "").is_empty());
    if has_build_target {
        return;
    }

    let layout_version = doc
        .find("project")
        .and_then(|s| find_key(s, "layout_version"))
        .and_then(Value::as_int)
        .unwrap_or(LEGACY_LAYOUT_VERSION);
    let source_dir_name = if layout_version >= 2 { "Source" } else { "src" };
    let source_dir = project_root.join(source_dir_name);
    let Ok(entries) = fs::read_dir(&source_dir) else {
        return;
    };
    let has_cpp = entries.flatten().any(|entry| {
        entry
            .path()
            .extension()
            .and_then(|e| e.to_str())
            .is_some_and(|ext| matches!(ext, "cc" | "cpp" | "cxx"))
    });
    if has_cpp {
        report.push(
            Severity::Warning,
            format!("{RES_PREFIX}{source_dir_name}"),
            0,
            format!(
                "{source_dir_name}/ has C++ sources but the project file has no [build] target, so Play and inspect_runtime_entity run mercury_player and never run this code"
            ),
            Some("set build.target (manage_maps_and_settings update_settings)".to_owned()),
        );
    }
}

/// Validates every Mercury file (`.mproj`, `.mmap`, `.mprefab`, `.masset`, `.manim`, `.minput`,
/// `.mimport`) under `project_dir` against `registry` in pure Rust.
///
/// If `registry` does not yet contain project script types, a scoped clone automatically merges
/// `<project_dir>/.mercury/scripts.mschema` if present, without mutating `registry`.
pub fn validate_project(
    project_dir: impl AsRef<Path>,
    registry: &SchemaRegistry,
) -> ValidationReport {
    let project_root = project_dir.as_ref();
    let mut report = ValidationReport::default();

    // Scoped schema merge (mirrors ValidateProject isolation in introspection.cc).
    let effective_registry: Cow<'_, SchemaRegistry> = if !registry.knows_scripts() {
        let mut cloned = registry.clone();
        if let Err(err) = cloned.merge_project_schema(project_root) {
            let schema_res = format!("{RES_PREFIX}.mercury/scripts.mschema");
            report.push(
                Severity::Warning,
                schema_res,
                0,
                format!("could not load the project's script schema: {err}"),
                None,
            );
        }
        Cow::Owned(cloned)
    } else {
        Cow::Borrowed(registry)
    };

    let component_names: Vec<String> = effective_registry
        .components()
        .into_iter()
        .map(|c| c.name.clone())
        .collect();
    let asset_type_names: Vec<String> = effective_registry
        .asset_types()
        .into_iter()
        .map(|a| a.name.clone())
        .collect();

    let (project_files, all_files) = collect_project_files(project_root);

    let mut primary_mproj: Option<Document> = None;

    for file in &project_files {
        let res_path = to_res_path(project_root, file);
        let ext = file.extension().and_then(|e| e.to_str()).unwrap_or("");

        let text = match fs::read_to_string(file) {
            Ok(t) => t,
            Err(_) => {
                report.push(
                    Severity::Error,
                    &res_path,
                    0,
                    format!("could not read {res_path}"),
                    None,
                );
                continue;
            }
        };

        let document = match mercury_mtext::parse(&text) {
            Ok(d) => d,
            Err(err) => {
                report.push(Severity::Error, &res_path, err.line, err.message, None);
                continue;
            }
        };

        match ext {
            "mmap" | "mprefab" => {
                validate_map_file(
                    &mut report,
                    project_root,
                    &res_path,
                    &document,
                    &effective_registry,
                    &component_names,
                    &all_files,
                );
            }
            "masset" => {
                validate_asset_file(
                    &mut report,
                    project_root,
                    &res_path,
                    &document,
                    &effective_registry,
                    &asset_type_names,
                    &all_files,
                );
            }
            "manim" => {
                validate_animator_file(&mut report, project_root, &res_path, &document, &all_files);
            }
            "minput" => {
                validate_input_actions_file(
                    &mut report,
                    project_root,
                    &res_path,
                    &document,
                    &all_files,
                );
            }
            "mproj" => {
                validate_project_file(&mut report, project_root, &res_path, &document, &all_files);
                if primary_mproj.is_none() && file.parent() == Some(project_root) {
                    primary_mproj = Some(document);
                }
            }
            "mimport" => {
                validate_mimport_file(&mut report, &res_path, &document);
            }
            _ => {}
        }
    }

    check_unbuilt_cpp_sources(&mut report, project_root, primary_mproj.as_ref());

    report
}
