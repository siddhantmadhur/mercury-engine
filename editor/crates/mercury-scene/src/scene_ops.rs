// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Scene authoring RPC tool handlers (all 12 scene tools) operating directly on
//! [`EditorScene`], [`SchemaRegistry`], a project root [`Path`], an RPC `client_id`,
//! and an optional [`SpatialQueryProvider`].
//!
//! Direct Rust port of:
//! - `editor/rpc/tools/scene_json.{h,cc}` (node refs, `NodeToJson`, `JsonToPropertyValue`)
//! - `editor/rpc/tools/scene_read.cc` (`get_editor_state`, `get_component_schema`, `find_nodes`, `get_node`)
//! - `editor/rpc/tools/scene_write.cc` (`apply_scene_operations`, `select_node`, `save_map`, `undo`, `redo`)
//! - `editor/rpc/tools/authoring_assets.cc` (`create_or_update_asset`)
//! - `editor/rpc/tools/authoring_m5.cc` (`wire_event_callback`, `create_prefab_from_node`)
//!
//! Entrypoint [`dispatch_scene_tool`] routes all 12 tool names with exact JSON-in /
//! JSON-out parity ready to be wired straight into `mercury-rpc`.

use std::borrow::Cow;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};

use glam::{Mat3, Mat4, Quat, Vec2, Vec3};
use mercury_mtext::{Document, PropertyList, Value, parse};
use mercury_schema::{
    AssetTypeSchema, ComponentSchema, FieldSchema, FieldType, SchemaRegistry, mtext_value_to_json,
    suggest,
};
use serde::{Deserialize, Serialize};
use serde_json::{Map as JsonMap, Value as JsonValue, json};
use thiserror::Error;

use crate::input_actions::resolve_res_path;
use crate::inspector::{PropertyError, coerce_field_value, empty_value_for};
use crate::map::{
    ASSET_EXTENSION, ComponentData, DataAsset, EditorScene, Map, MapNode, NodeSelector,
    PREFAB_EXTENSION, euler_degrees_to_quat, glob_match, sanitize_node_name,
};
pub use crate::scene_view::NodeWorldBounds;
use crate::scene_view::{ViewState, quat_to_euler_deg};

// ---------------------------------------------------------------- Constants ---

/// Maximum number of operations accepted in a single `apply_scene_operations` call.
pub const MAX_SCENE_OPERATIONS: usize = 1000;

/// Default maximum results returned by `find_nodes`.
pub const DEFAULT_FIND_LIMIT: usize = 100;

/// Hard upper bound for `find_nodes` `limit` (values above this are clamped).
pub const MAX_FIND_LIMIT: usize = 1000;

/// Names of all 12 scene RPC tools handled by [`dispatch_scene_tool`].
pub const SCENE_TOOL_NAMES: &[&str] = &[
    "get_editor_state",
    "get_component_schema",
    "find_nodes",
    "get_node",
    "apply_scene_operations",
    "select_node",
    "save_map",
    "undo",
    "redo",
    "create_or_update_asset",
    "wire_event_callback",
    "create_prefab_from_node",
];

const ROUND_SCALE: f32 = 1.0e5;
const SAME_EPSILON: f32 = 1.0e-4;
const RES_PREFIX: &str = "res://";

const DEFAULT_LAYER_NAMES: &[&str] = &[
    "Default",
    "TransparentFX",
    "Ignore Raycast",
    "",
    "Water",
    "UI",
];

const DEFAULT_TAG_NAMES: &[&str] = &[
    "Untagged",
    "Respawn",
    "Finish",
    "EditorOnly",
    "MainCamera",
    "Player",
    "GameController",
];

// ------------------------------------------------------------ Spatial Query ---

/// Result of a world-space raycast query returned by [`SpatialQueryProvider`].
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub struct RaycastHit {
    pub point: Vec3,
    pub normal: Vec3,
    pub distance: f32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub hit_uid: Option<u64>,
}

/// World-space bounds for a single node UID returned by [`SpatialQueryProvider::node_bounds`].
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub struct SpatialNodeBounds {
    pub uid: u64,
    pub bounds: NodeWorldBounds,
}

/// Optional spatial query backend for `apply_scene_operations`'s `place` operation.
///
/// Implemented by `mercury-runtime-ipc` in production (backing onto the runtime's
/// mesh/collider bounds & physics raycaster) and by lightweight mock providers in tests.
pub trait SpatialQueryProvider {
    /// Casts a world-space ray from `origin` along `dir` up to `max_dist`,
    /// ignoring any node whose UID appears in `exclude_uids`.
    fn raycast(
        &self,
        origin: Vec3,
        dir: Vec3,
        max_dist: f32,
        exclude_uids: &[u64],
    ) -> Option<RaycastHit>;

    /// Queries world-space bounds for the given node UIDs.
    ///
    /// Implementations may omit UIDs that have no known render/collider bounds.
    fn node_bounds(&self, uids: &[u64]) -> Vec<SpatialNodeBounds>;

    /// Convenience lookup for a single node's bounds.
    fn node_bound(&self, uid: u64) -> Option<NodeWorldBounds> {
        self.node_bounds(&[uid])
            .into_iter()
            .find(|entry| entry.uid == uid)
            .map(|entry| entry.bounds)
    }
}

// ------------------------------------------------------------ Error & State ---

/// Categorizes [`SceneToolError`] for callers (such as `mercury-rpc`) that want
/// to distinguish unknown tools from argument/execution errors.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SceneToolErrorKind {
    UnknownTool,
    InvalidArgument,
    NotFound,
    Failed,
}

/// Structured error returned by all scene RPC tool handlers.
#[derive(Debug, Clone, PartialEq, Error)]
#[error("{message}")]
pub struct SceneToolError {
    pub kind: SceneToolErrorKind,
    pub message: String,
    pub suggestion: Option<String>,
    /// 0-based failing operation index (set on `apply_scene_operations` errors).
    pub operation: Option<usize>,
    /// Applied operation count (set to `Some(0)` on `apply_scene_operations` errors).
    pub applied: Option<usize>,
    /// All collected validation errors (set on `apply_scene_operations` validation errors).
    pub errors: Vec<JsonValue>,
}

impl SceneToolError {
    pub fn new(message: impl Into<String>) -> Self {
        Self {
            kind: SceneToolErrorKind::Failed,
            message: message.into(),
            suggestion: None,
            operation: None,
            applied: None,
            errors: Vec::new(),
        }
    }

    pub fn invalid_arg(message: impl Into<String>) -> Self {
        Self {
            kind: SceneToolErrorKind::InvalidArgument,
            ..Self::new(message)
        }
    }

    pub fn not_found(message: impl Into<String>, suggestion: Option<String>) -> Self {
        Self {
            kind: SceneToolErrorKind::NotFound,
            suggestion: suggestion.filter(|s| !s.is_empty()),
            ..Self::new(message)
        }
    }

    pub fn unknown_tool(name: &str) -> Self {
        let best = closest(name, SCENE_TOOL_NAMES);
        let hint = did_you_mean(best.as_deref());
        Self {
            kind: SceneToolErrorKind::UnknownTool,
            message: format!("unknown scene tool \"{name}\"{hint}"),
            suggestion: best,
            operation: None,
            applied: None,
            errors: Vec::new(),
        }
    }

    pub fn with_suggestion(message: impl Into<String>, suggestion: Option<String>) -> Self {
        Self {
            suggestion: suggestion.filter(|s| !s.is_empty()),
            ..Self::new(message)
        }
    }

    pub fn is_unknown_tool(&self) -> bool {
        self.kind == SceneToolErrorKind::UnknownTool
    }

    /// Serializes this error into the canonical RPC failure JSON object:
    /// `{"error": "...", "suggestion"?: "...", "operation"?: n, "applied"?: 0, "errors"?: [...]}`.
    pub fn to_json(&self) -> JsonValue {
        let mut obj = JsonMap::new();
        obj.insert("error".to_owned(), JsonValue::String(self.message.clone()));
        if let Some(ref s) = self.suggestion
            && !s.is_empty()
        {
            obj.insert("suggestion".to_owned(), JsonValue::String(s.clone()));
        }
        if let Some(op) = self.operation {
            obj.insert("operation".to_owned(), json!(op));
        }
        if let Some(applied) = self.applied {
            obj.insert("applied".to_owned(), json!(applied));
        }
        if !self.errors.is_empty() {
            obj.insert("errors".to_owned(), JsonValue::Array(self.errors.clone()));
        }
        JsonValue::Object(obj)
    }
}

/// Optional editor runtime/UI metadata surfaced by [`get_editor_state`].
#[derive(Debug, Clone, PartialEq)]
pub struct EditorStateMeta {
    pub camera: ViewState,
    pub play_session_running: bool,
    pub read_only: bool,
    pub console_errors: u64,
    pub console_warnings: u64,
    pub console_latest_cursor: u64,
    pub editor_version: String,
    pub player_path: String,
    pub sdk_cmake_dir: String,
    pub trusted: bool,
}

impl Default for EditorStateMeta {
    fn default() -> Self {
        Self {
            camera: ViewState::default(),
            play_session_running: false,
            read_only: false,
            console_errors: 0,
            console_warnings: 0,
            console_latest_cursor: 0,
            editor_version: env!("CARGO_PKG_VERSION").to_owned(),
            player_path: String::new(),
            sdk_cmake_dir: String::new(),
            trusted: false,
        }
    }
}

/// Shared execution context passed into all 12 scene RPC handlers and [`dispatch_scene_tool`].
pub struct SceneToolContext<'a> {
    pub scene: &'a mut EditorScene,
    pub schema: &'a SchemaRegistry,
    pub project_root: Option<&'a Path>,
    pub client_id: &'a str,
    pub spatial: Option<&'a dyn SpatialQueryProvider>,
    pub state: EditorStateMeta,
}

impl<'a> SceneToolContext<'a> {
    /// Creates a context bound to an open project directory.
    pub fn new(
        scene: &'a mut EditorScene,
        schema: &'a SchemaRegistry,
        project_root: &'a Path,
        client_id: &'a str,
    ) -> Self {
        Self {
            scene,
            schema,
            project_root: Some(project_root),
            client_id,
            spatial: None,
            state: EditorStateMeta::default(),
        }
    }

    /// Creates a context with no project open (useful for testing no-project error paths
    /// or `get_editor_state` before a project is loaded).
    pub fn without_project(
        scene: &'a mut EditorScene,
        schema: &'a SchemaRegistry,
        client_id: &'a str,
    ) -> Self {
        Self {
            scene,
            schema,
            project_root: None,
            client_id,
            spatial: None,
            state: EditorStateMeta::default(),
        }
    }

    pub fn with_spatial(mut self, spatial: &'a dyn SpatialQueryProvider) -> Self {
        self.spatial = Some(spatial);
        self
    }

    pub fn with_state(mut self, state: EditorStateMeta) -> Self {
        self.state = state;
        self
    }
}

// --------------------------------------------------------------- Entrypoint ---

/// Returns `true` if `tool_name` is one of the 12 scene RPC tools handled by
/// [`dispatch_scene_tool`].
pub fn is_scene_tool(tool_name: &str) -> bool {
    SCENE_TOOL_NAMES.contains(&tool_name)
}

/// Dispatches any of the 12 scene authoring RPC tools by name.
///
/// Ready to be plugged straight into `mercury-rpc`'s `SceneRuntimeHost` in Wave 5.
pub fn dispatch_scene_tool(
    tool_name: &str,
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    match tool_name {
        "get_editor_state" => get_editor_state(args, ctx),
        "get_component_schema" => get_component_schema(args, ctx),
        "find_nodes" => find_nodes(args, ctx),
        "get_node" => get_node(args, ctx),
        "apply_scene_operations" => apply_scene_operations(args, ctx),
        "select_node" => select_node(args, ctx),
        "save_map" => save_map(args, ctx),
        "undo" => undo(args, ctx),
        "redo" => redo(args, ctx),
        "create_or_update_asset" => create_or_update_asset(args, ctx),
        "wire_event_callback" => wire_event_callback(args, ctx),
        "create_prefab_from_node" => create_prefab_from_node(args, ctx),
        _ => Err(SceneToolError::unknown_tool(tool_name)),
    }
}

// --------------------------------------------------------- Shared Utilities ---

fn closest<S: AsRef<str>>(word: &str, candidates: &[S]) -> Option<String> {
    suggest(word, candidates, 1).into_iter().next()
}

fn did_you_mean(suggestion: Option<&str>) -> String {
    match suggestion {
        Some(s) if !s.is_empty() => format!(" (did you mean \"{s}\"?)"),
        _ => String::new(),
    }
}

fn is_absent(obj: &JsonMap<String, JsonValue>, key: &str) -> bool {
    obj.get(key).is_none_or(JsonValue::is_null)
}

fn optional_string(
    obj: &JsonMap<String, JsonValue>,
    key: &str,
) -> Result<Option<String>, SceneToolError> {
    match obj.get(key) {
        None | Some(JsonValue::Null) => Ok(None),
        Some(JsonValue::String(s)) => Ok(Some(s.clone())),
        Some(_) => Err(SceneToolError::invalid_arg(format!(
            "\"{key}\" must be a string"
        ))),
    }
}

fn optional_bool(
    obj: &JsonMap<String, JsonValue>,
    key: &str,
    fallback: bool,
) -> Result<bool, SceneToolError> {
    match obj.get(key) {
        None | Some(JsonValue::Null) => Ok(fallback),
        Some(JsonValue::Bool(b)) => Ok(*b),
        Some(_) => Err(SceneToolError::invalid_arg(format!(
            "\"{key}\" must be true or false"
        ))),
    }
}

fn read_limit(obj: &JsonMap<String, JsonValue>, fallback: usize) -> Result<usize, SceneToolError> {
    match obj.get("limit") {
        None | Some(JsonValue::Null) => Ok(fallback),
        Some(v) => {
            let Some(n) = v.as_i64() else {
                return Err(SceneToolError::invalid_arg(
                    "\"limit\" must be an integer from 1 to 1000",
                ));
            };
            if n < 1 {
                return Err(SceneToolError::invalid_arg(
                    "\"limit\" must be an integer from 1 to 1000",
                ));
            }
            Ok((n as usize).min(MAX_FIND_LIMIT))
        }
    }
}

fn format_property_error(err: PropertyError) -> (String, Option<String>) {
    match err {
        PropertyError::InvalidValue {
            field,
            message,
            suggestion,
        } => {
            let hint = did_you_mean(suggestion.as_deref());
            // Mirror C++ `field "ids"[1]: ...` when reporting list element errors.
            let formatted_field = if let Some(bracket) = field.find('[') {
                format!("\"{}\"{}", &field[..bracket], &field[bracket..])
            } else {
                format!("\"{field}\"")
            };
            (format!("field {formatted_field}: {message}{hint}"), suggestion)
        }
        other => {
            let sug = other.suggestion().map(ToOwned::to_owned);
            (other.to_string(), sug)
        }
    }
}

/// Converts a client JSON value into an `mtext::Value` validated against `field`.
///
/// Direct Rust equivalent of `Mercury::rpc::JsonToPropertyValue`.
pub fn json_to_property_value(
    field: &FieldSchema,
    json_val: &JsonValue,
    project_root: Option<&Path>,
) -> Result<Value, SceneToolError> {
    coerce_field_value(field, json_val, project_root).map_err(|err| {
        let (msg, sug) = format_property_error(err);
        SceneToolError::with_suggestion(msg, sug)
    })
}

/// Resolves a client JSON node selector (`{"uid": ...}` or `{"path": "..."}`)
/// against `scene`, returning the resolved node UID or a rich error with suggestion.
///
/// Direct Rust equivalent of `Mercury::rpc::ResolveNode`.
pub fn resolve_node_ref(scene: &EditorScene, ref_val: &JsonValue) -> Result<u64, SceneToolError> {
    let selector = NodeSelector::from_json(ref_val).map_err(SceneToolError::invalid_arg)?;
    let map = scene.map();
    match selector {
        NodeSelector::Uid(uid) => {
            if map.find_by_uid(uid).is_some() {
                return Ok(uid);
            }
            let mut uids = Vec::new();
            map.visit(|n| uids.push(n.uid.to_string()));
            let best = closest(&uid.to_string(), &uids);
            let hint = best
                .as_deref()
                .map(|b| format!(" (did you mean uid {b}?)"))
                .unwrap_or_default();
            Err(SceneToolError::not_found(
                format!("node ref {ref_val} not found: no node has uid {uid}{hint}"),
                best,
            ))
        }
        NodeSelector::Path(path) => {
            let root = map.root();
            if path == root.name {
                return Ok(root.uid);
            }
            let root_prefix = format!("{}/", root.name);
            if let Some(rel) = path.strip_prefix(&root_prefix)
                && let Some(node) = map.find_node(rel)
            {
                return Ok(node.uid);
            }
            if let Some(node) = map.find_node(&path) {
                return Ok(node.uid);
            }

            let mut all_paths = Vec::new();
            map.visit(|n| {
                if let Some(fp) = map.full_path_of(n.uid) {
                    all_paths.push(fp);
                }
            });
            let best = closest(&path, &all_paths);
            let hint = did_you_mean(best.as_deref());
            Err(SceneToolError::not_found(
                format!("node ref {ref_val} not found: no node at path \"{path}\"{hint}"),
                best,
            ))
        }
    }
}

/// Formats a [`MapNode`] into the canonical RPC JSON representation (`Mercury::rpc::NodeToJson`).
pub fn node_to_json(scene: &EditorScene, node: &MapNode, include_components: bool) -> JsonValue {
    scene.node_to_json(node, include_components)
}

/// Returns `schema` merged with `<project_root>/.mercury/scripts.mschema` if present on disk.
///
/// Mirrors `EditorScene::RefreshScriptSchemaIfChanged()` without requiring `&mut SchemaRegistry`.
fn effective_schema<'a>(
    schema: &'a SchemaRegistry,
    project_root: Option<&Path>,
) -> Cow<'a, SchemaRegistry> {
    let Some(root) = project_root else {
        return Cow::Borrowed(schema);
    };
    let mschema = root.join(".mercury").join("scripts.mschema");
    let Ok(meta) = fs::symlink_metadata(&mschema) else {
        return Cow::Borrowed(schema);
    };
    if !meta.file_type().is_file() || meta.file_type().is_symlink() {
        return Cow::Borrowed(schema);
    }
    let mut merged = schema.clone();
    if merged.merge_project_schema(root).is_ok() {
        Cow::Owned(merged)
    } else {
        Cow::Borrowed(schema)
    }
}

fn field_default_value(field: &FieldSchema) -> Value {
    if field.default.is_null() {
        empty_value_for(&field.field_type)
    } else {
        field.default_as_mtext()
    }
}

fn store_property(component: &mut ComponentData, name: &str, value: Value, default_value: &Value) {
    if &value == default_value {
        component.properties.remove(name);
    } else {
        component.properties.set(name, value);
    }
}

fn generic_path_string(path: &Path) -> String {
    path.to_string_lossy().replace('\\', "/")
}

fn normalize_res_path(path: &str) -> String {
    let normalized = path.replace('\\', "/");
    if normalized.starts_with(RES_PREFIX) {
        normalized
    } else {
        let trimmed = normalized.trim_start_matches('/');
        format!("{RES_PREFIX}{trimmed}")
    }
}

/// Lists all regular files under `project_root` matching any extension in `extensions`
/// (e.g. `[".mprefab"]`), formatted as `res://...` paths.
fn list_project_files(project_root: &Path, extensions: &[&str]) -> Vec<String> {
    let mut out = Vec::new();
    fn walk(root: &Path, dir: &Path, extensions: &[&str], out: &mut Vec<String>) {
        let Ok(entries) = fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            let name = entry.file_name();
            let name_str = name.to_string_lossy();
            let Ok(ft) = entry.file_type() else {
                continue;
            };
            if ft.is_symlink() {
                continue;
            }
            if ft.is_dir() {
                if name_str.starts_with('.') {
                    continue;
                }
                walk(root, &path, extensions, out);
            } else if ft.is_file() {
                let lower = name_str.to_ascii_lowercase();
                let ext_matches = extensions.is_empty()
                    || extensions.iter().any(|ext| lower.ends_with(ext));
                if ext_matches
                    && let Ok(rel) = path.strip_prefix(root)
                {
                    out.push(format!("{RES_PREFIX}{}", generic_path_string(rel)));
                }
            }
        }
    }
    walk(project_root, project_root, extensions, &mut out);
    out.sort();
    out
}

// ------------------------------------------------------ .mproj Metadata ---

#[derive(Debug, Clone)]
struct ProjectMetadata {
    name: String,
    root: String,
    main_map: String,
    build_target: String,
    build_systems_target: String,
    build_output: String,
    gravity: Vec3,
    tick_rate: i64,
    queries_hit_triggers: bool,
    layer_names: Vec<String>,
    tags: Vec<String>,
    renderer: String,
    web_supported: bool,
    anti_aliasing: String,
    fsr: bool,
    fsr_quality: String,
    render_scale: f64,
    fsr_sharpness: f64,
    input_actions: String,
}

impl ProjectMetadata {
    fn load(project_root: &Path) -> Self {
        let canonical_root = fs::canonicalize(project_root)
            .unwrap_or_else(|_| project_root.to_path_buf());
        let root_str = generic_path_string(&canonical_root);
        let default_name = project_root
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("Project")
            .to_owned();

        let doc = find_mproj_document(project_root);

        let project_sec = doc.as_ref().and_then(|d| d.find("project"));
        let build_sec = doc.as_ref().and_then(|d| d.find("build"));
        let physics_sec = doc.as_ref().and_then(|d| d.find("physics"));
        let layers_sec = doc.as_ref().and_then(|d| d.find("layers"));
        let tags_sec = doc.as_ref().and_then(|d| d.find("tags"));
        let render_sec = doc.as_ref().and_then(|d| d.find("render"));
        let input_sec = doc.as_ref().and_then(|d| d.find("input"));

        let name = project_sec
            .and_then(|s| s.properties.get("name").and_then(Value::as_str))
            .filter(|s| !s.is_empty())
            .map(ToOwned::to_owned)
            .unwrap_or(default_name);
        let main_map = project_sec
            .map(|s| s.properties.get_string("main_map", ""))
            .unwrap_or_default();

        let build_target = build_sec
            .map(|s| s.properties.get_string("target", ""))
            .unwrap_or_default();
        let build_systems_target = build_sec
            .map(|s| s.properties.get_string("systems_target", ""))
            .unwrap_or_default();
        let build_output = build_sec
            .map(|s| s.properties.get_string("output", ""))
            .unwrap_or_default();

        let gravity = physics_sec
            .and_then(|s| s.properties.get("gravity"))
            .and_then(|v| match v {
                Value::Vec3(g) => Some(*g),
                _ => None,
            })
            .unwrap_or(Vec3::new(0.0, -9.81, 0.0));
        let raw_tick = physics_sec
            .map(|s| s.properties.get_int("tick_rate", 60))
            .unwrap_or(60);
        let tick_rate = if (1..=1000).contains(&raw_tick) {
            raw_tick
        } else {
            60
        };
        let queries_hit_triggers = physics_sec
            .map(|s| s.properties.get_bool("queries_hit_triggers", true))
            .unwrap_or(true);

        let mut layer_names = read_string_list(layers_sec, "names");
        if layer_names.is_empty() {
            layer_names = DEFAULT_LAYER_NAMES.iter().map(|s| (*s).to_owned()).collect();
        }
        layer_names.resize(32, String::new());

        let mut tags: Vec<String> = DEFAULT_TAG_NAMES.iter().map(|s| (*s).to_owned()).collect();
        for tag in read_string_list(tags_sec, "names") {
            if !tag.is_empty() && !tags.contains(&tag) {
                tags.push(tag);
            }
        }

        let raw_renderer = render_sec
            .map(|s| s.properties.get_string("renderer", "deferred"))
            .unwrap_or_else(|| "deferred".to_owned())
            .to_ascii_lowercase();
        let renderer = if raw_renderer == "forward_plus" {
            "forward_plus".to_owned()
        } else {
            "deferred".to_owned()
        };
        let web_supported = renderer == "forward_plus";

        let anti_aliasing = render_sec
            .map(|s| {
                if let Some(aa) = s.properties.get("anti_aliasing").and_then(Value::as_str) {
                    aa.to_ascii_lowercase()
                } else if let Some(fxaa) = s.properties.get("fxaa").and_then(Value::as_bool) {
                    if fxaa { "fxaa" } else { "none" }.to_owned()
                } else {
                    "taa".to_owned()
                }
            })
            .unwrap_or_else(|| "taa".to_owned());
        let fsr = render_sec
            .map(|s| s.properties.get_bool("fsr", false))
            .unwrap_or(false);
        let fsr_quality = render_sec
            .map(|s| s.properties.get_string("fsr_quality", "quality"))
            .unwrap_or_else(|| "quality".to_owned());
        let render_scale = render_sec
            .map(|s| s.properties.get_float("scale", 1.0))
            .unwrap_or(1.0);
        let fsr_sharpness = render_sec
            .map(|s| s.properties.get_float("fsr_sharpness", 0.2))
            .unwrap_or(0.2);

        let input_actions = input_sec
            .map(|s| s.properties.get_string("actions", ""))
            .unwrap_or_default();

        Self {
            name,
            root: root_str,
            main_map,
            build_target,
            build_systems_target,
            build_output,
            gravity,
            tick_rate,
            queries_hit_triggers,
            layer_names,
            tags,
            renderer,
            web_supported,
            anti_aliasing,
            fsr,
            fsr_quality,
            render_scale,
            fsr_sharpness,
            input_actions,
        }
    }
}

fn find_mproj_document(project_root: &Path) -> Option<Document> {
    let entries = fs::read_dir(project_root).ok()?;
    let mut mproj_files: Vec<PathBuf> = entries
        .flatten()
        .map(|e| e.path())
        .filter(|p| p.extension().and_then(|e| e.to_str()) == Some("mproj") && p.is_file())
        .collect();
    mproj_files.sort();
    let path = mproj_files.first()?;
    let text = fs::read_to_string(path).ok()?;
    parse(&text).ok()
}

fn read_string_list(section: Option<&mercury_mtext::Section>, key: &str) -> Vec<String> {
    let Some(sec) = section else {
        return Vec::new();
    };
    let Some(Value::Array(items)) = sec.properties.get(key) else {
        return Vec::new();
    };
    items
        .iter()
        .map(|item| item.as_str().unwrap_or("").to_owned())
        .collect()
}

fn project_tags(project_root: Option<&Path>) -> Vec<String> {
    match project_root {
        Some(root) => ProjectMetadata::load(root).tags,
        None => Vec::new(),
    }
}

// ====================================================== 1. get_editor_state ===

/// `get_editor_state`: returns a snapshot of the open project, map, selection,
/// camera, play session status, RPC read-only state, and console counts.
pub fn get_editor_state(
    _args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let mut out = JsonMap::new();

    if let Some(root) = ctx.project_root {
        let meta = ProjectMetadata::load(root);
        out.insert(
            "project".to_owned(),
            json!({
                "name": meta.name,
                "root": meta.root,
                "main_map": meta.main_map,
            }),
        );

        let build_dir = generic_path_string(&root.join(".mercury").join("build").join("debug"));
        let cmake_dir = generic_path_string(&root.join(".mercury").join("cmake"));
        let mut build = json!({
            "target": meta.build_target,
            "cpp_active": !meta.build_target.is_empty(),
            "systems_target": meta.build_systems_target,
            "build_dir": build_dir,
            "sdk_cmake_dir": ctx.state.sdk_cmake_dir,
            "editor_version": ctx.state.editor_version,
            "build_type": "debug",
            "player_path": ctx.state.player_path,
            "trusted": ctx.state.trusted,
        });
        if !meta.build_target.is_empty() {
            let exe_name = if cfg!(windows) {
                format!("{}.exe", meta.build_target)
            } else {
                meta.build_target.clone()
            };
            build["executable"] =
                JsonValue::String(format!("{build_dir}/{exe_name}"));
        }
        if !ctx.state.sdk_cmake_dir.is_empty() {
            let sdk_cmake = &ctx.state.sdk_cmake_dir;
            build["configure_command"] = JsonValue::String(format!(
                "cmake -S {cmake_dir} -B {build_dir} -G Ninja -DCMAKE_BUILD_TYPE=Debug -DMercury_DIR={sdk_cmake}"
            ));
            let target_flag = if meta.build_target.is_empty() {
                String::new()
            } else {
                format!(" --target {}", meta.build_target)
            };
            build["build_command"] =
                JsonValue::String(format!("cmake --build {build_dir}{target_flag}"));
        }
        out.insert("build".to_owned(), build);

        out.insert(
            "settings".to_owned(),
            json!({
                "name": meta.name,
                "main_map": meta.main_map,
                "build": {
                    "target": meta.build_target,
                    "output": meta.build_output,
                },
                "physics": {
                    "gravity": [meta.gravity.x, meta.gravity.y, meta.gravity.z],
                    "tick_rate": meta.tick_rate,
                    "queries_hit_triggers": meta.queries_hit_triggers,
                },
                "layers": {
                    "names": meta.layer_names,
                },
                "tags": {
                    "names": meta.tags,
                },
                "render": {
                    "renderer": meta.renderer,
                    "web_supported": meta.web_supported,
                    "anti_aliasing": meta.anti_aliasing,
                    "fsr": meta.fsr,
                    "fsr_quality": meta.fsr_quality,
                    "scale": meta.render_scale,
                    "fsr_sharpness": meta.fsr_sharpness,
                },
                "input_actions": meta.input_actions,
            }),
        );
    } else {
        out.insert("project".to_owned(), JsonValue::Null);
    }

    out.insert(
        "open_map".to_owned(),
        json!({
            "path": ctx.scene.map_path(),
            "dirty": ctx.scene.is_dirty(),
        }),
    );

    let selected_node = ctx
        .scene
        .selected_node()
        .map(|n| ctx.scene.node_to_json(n, false))
        .unwrap_or(JsonValue::Null);
    let selected_asset = if ctx.scene.selected_asset().is_empty() {
        JsonValue::Null
    } else {
        JsonValue::String(ctx.scene.selected_asset().to_owned())
    };
    out.insert(
        "selection".to_owned(),
        json!({
            "node": selected_node,
            "asset": selected_asset,
        }),
    );

    let cam = ctx.state.camera;
    out.insert(
        "camera".to_owned(),
        json!({
            "target": [cam.target.x, cam.target.y, cam.target.z],
            "position": [cam.position.x, cam.position.y, cam.position.z],
            "yaw": if cam.view_2d { 0.0_f32 } else { cam.yaw },
            "pitch": if cam.view_2d { 0.0_f32 } else { cam.pitch },
            "distance": cam.distance,
            "view_2d": cam.view_2d,
        }),
    );

    out.insert(
        "play_session_running".to_owned(),
        JsonValue::Bool(ctx.state.play_session_running),
    );
    out.insert(
        "rpc".to_owned(),
        json!({ "read_only": ctx.state.read_only }),
    );
    out.insert(
        "console".to_owned(),
        json!({
            "errors": ctx.state.console_errors,
            "warnings": ctx.state.console_warnings,
            "latest_cursor": ctx.state.console_latest_cursor,
        }),
    );

    Ok(JsonValue::Object(out))
}

// =================================================== 2. get_component_schema ===

/// `get_component_schema`: lists all registered component and asset types (summary),
/// or returns the full schema for a single `type` with `kind: "component" | "asset_type"`.
pub fn get_component_schema(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let empty = JsonMap::new();
    let obj = match args {
        JsonValue::Object(m) => m,
        JsonValue::Null => &empty,
        _ => return Err(SceneToolError::invalid_arg("arguments must be an object")),
    };

    let wanted = optional_string(obj, "type")?;
    let schema = effective_schema(ctx.schema, ctx.project_root);

    let Some(type_name) = wanted else {
        let components: Vec<JsonValue> = schema
            .components()
            .into_iter()
            .map(|c| {
                json!({
                    "name": c.name,
                    "category": c.category,
                    "is_script": c.is_script,
                })
            })
            .collect();
        let asset_types: Vec<JsonValue> = schema
            .asset_types()
            .into_iter()
            .map(|a| {
                json!({
                    "name": a.name,
                    "description": a.description,
                })
            })
            .collect();
        return Ok(json!({
            "components": components,
            "asset_types": asset_types,
        }));
    };

    let mut names = Vec::new();
    for comp in schema.components() {
        if comp.name == type_name {
            let mut val = serde_json::to_value(comp)
                .map_err(|e| SceneToolError::new(format!("schema serialization error: {e}")))?;
            val["kind"] = JsonValue::String("component".to_owned());
            return Ok(val);
        }
        names.push(comp.name.clone());
    }
    for asset in schema.asset_types() {
        if asset.name == type_name {
            let mut val = serde_json::to_value(asset)
                .map_err(|e| SceneToolError::new(format!("schema serialization error: {e}")))?;
            val["kind"] = JsonValue::String("asset_type".to_owned());
            return Ok(val);
        }
        names.push(asset.name.clone());
    }

    let best = closest(&type_name, &names);
    let hint = did_you_mean(best.as_deref());
    Err(SceneToolError::not_found(
        format!("unknown component or asset type \"{type_name}\"{hint}"),
        best,
    ))
}

// ============================================================= 3. find_nodes ===

/// `find_nodes`: filters nodes in the open map by `name_glob`, `component`, `tag`,
/// `path_prefix`, and `limit` (clamped to `1..=1000`).
pub fn find_nodes(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let empty = JsonMap::new();
    let obj = match args {
        JsonValue::Object(m) => m,
        JsonValue::Null => &empty,
        _ => return Err(SceneToolError::invalid_arg("arguments must be an object")),
    };

    let name_glob = optional_string(obj, "name_glob")?;
    let component = optional_string(obj, "component")?;
    let tag = optional_string(obj, "tag")?;
    let path_prefix = optional_string(obj, "path_prefix")?;
    let limit = read_limit(obj, DEFAULT_FIND_LIMIT)?;

    let mut nodes = Vec::new();
    let mut truncated = false;
    let mut matches = 0usize;

    let map = ctx.scene.map();
    map.visit(|node| {
        if truncated {
            return;
        }
        if let Some(ref glob) = name_glob
            && !glob_match(glob, &node.name)
        {
            return;
        }
        if let Some(ref t) = tag
            && &node.tag != t
        {
            return;
        }
        if let Some(ref c) = component
            && node.find_component(c).is_none()
        {
            return;
        }
        if let Some(ref prefix) = path_prefix {
            let full = map
                .full_path_of(node.uid)
                .unwrap_or_else(|| node.name.clone());
            if !full.starts_with(prefix) {
                return;
            }
        }
        matches += 1;
        if nodes.len() >= limit {
            truncated = true;
            return;
        }
        nodes.push(ctx.scene.node_to_json(node, false));
    });

    if matches == 0 {
        let schema = effective_schema(ctx.schema, ctx.project_root);
        if let Some(ref comp) = component
            && schema.find_component(comp).is_none()
        {
            let names: Vec<String> = schema
                .components()
                .into_iter()
                .map(|c| c.name.clone())
                .collect();
            let best = closest(comp, &names);
            let hint = did_you_mean(best.as_deref());
            return Err(SceneToolError::not_found(
                format!("unknown component type \"{comp}\"{hint}"),
                best,
            ));
        }
        if let Some(ref wanted_tag) = tag {
            let tags = project_tags(ctx.project_root);
            if !tags.iter().any(|t| t == wanted_tag) {
                let best = closest(wanted_tag, &tags);
                let hint = did_you_mean(best.as_deref());
                return Err(SceneToolError::not_found(
                    format!(
                        "no node has the tag \"{wanted_tag}\", and the project does not define it{hint}"
                    ),
                    best,
                ));
            }
        }
    }

    Ok(json!({
        "nodes": nodes,
        "truncated": truncated,
    }))
}

// =============================================================== 4. get_node ===

/// `get_node`: resolves one node by UID or path and returns its JSON summary,
/// optionally including components (default `true`) and direct children (default `false`).
pub fn get_node(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(obj) = args.as_object() else {
        return Err(SceneToolError::invalid_arg("arguments must be an object"));
    };
    let Some(node_ref) = obj.get("node") else {
        return Err(SceneToolError::invalid_arg(
            "missing \"node\": give {\"uid\": <number or string>} or {\"path\": \"Root/Child\"}",
        ));
    };
    let include_components = optional_bool(obj, "include_components", true)?;
    let include_children = optional_bool(obj, "include_children", false)?;

    let uid = resolve_node_ref(ctx.scene, node_ref)?;
    let node = ctx
        .scene
        .map()
        .find_by_uid(uid)
        .ok_or_else(|| SceneToolError::not_found(format!("node uid {uid} not found"), None))?;

    let mut out = ctx.scene.node_to_json(node, include_components);
    if include_children {
        let children: Vec<JsonValue> = node
            .children
            .iter()
            .map(|c| json!({ "name": c.name, "uid": c.uid }))
            .collect();
        out["children"] = JsonValue::Array(children);
    }
    Ok(out)
}

// =============================================== 5. apply_scene_operations ===

#[derive(Debug, Clone)]
struct Failure {
    message: String,
    suggestion: Option<String>,
}

impl Failure {
    fn new(message: impl Into<String>) -> Self {
        Self {
            message: message.into(),
            suggestion: None,
        }
    }

    fn with_suggestion(message: impl Into<String>, suggestion: Option<String>) -> Self {
        Self {
            message: message.into(),
            suggestion: suggestion.filter(|s| !s.is_empty()),
        }
    }

    fn unknown(what: &str, name: &str, candidates: &[String]) -> Self {
        let best = closest(name, candidates);
        let hint = did_you_mean(best.as_deref());
        Self::with_suggestion(format!("unknown {what} \"{name}\"{hint}"), best)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum OpKind {
    Create,
    InstantiatePrefab,
    Delete,
    DuplicateNode,
    RenameNode,
    Reparent,
    SetTransform,
    SetActive,
    SetTag,
    SetLayer,
    SetProperty,
    SetProperties,
    AddComponent,
    RemoveComponent,
    Place,
}

const OP_KINDS: &[(&str, OpKind)] = &[
    ("create", OpKind::Create),
    ("create_node", OpKind::Create),
    ("instantiate_prefab", OpKind::InstantiatePrefab),
    ("delete", OpKind::Delete),
    ("delete_node", OpKind::Delete),
    ("duplicate_node", OpKind::DuplicateNode),
    ("duplicate", OpKind::DuplicateNode),
    ("rename_node", OpKind::RenameNode),
    ("rename", OpKind::RenameNode),
    ("reparent", OpKind::Reparent),
    ("reparent_node", OpKind::Reparent),
    ("set_transform", OpKind::SetTransform),
    ("set_active", OpKind::SetActive),
    ("set_tag", OpKind::SetTag),
    ("set_layer", OpKind::SetLayer),
    ("set_property", OpKind::SetProperty),
    ("set_properties", OpKind::SetProperties),
    ("add_component", OpKind::AddComponent),
    ("remove_component", OpKind::RemoveComponent),
    ("place", OpKind::Place),
];

fn allowed_keys(kind: OpKind) -> &'static [&'static str] {
    match kind {
        OpKind::Create => &["name", "parent", "transform", "components", "id"],
        OpKind::InstantiatePrefab => &["prefab", "parent", "name", "transform", "id"],
        OpKind::Delete => &["node"],
        OpKind::DuplicateNode => &["node", "name", "parent", "id"],
        OpKind::RenameNode => &["node", "name"],
        OpKind::Reparent => &["node", "new_parent", "keep_world_transform"],
        OpKind::SetTransform => &[
            "node",
            "position",
            "rotation_euler_degrees",
            "rotation_quat",
            "scale",
        ],
        OpKind::SetActive => &["node", "active"],
        OpKind::SetTag => &["node", "tag"],
        OpKind::SetLayer => &["node", "layer"],
        OpKind::SetProperty => &["node", "component", "field", "value"],
        OpKind::SetProperties => &["node", "component", "props", "properties"],
        OpKind::AddComponent => &["node", "type", "props"],
        OpKind::RemoveComponent => &["node", "type"],
        OpKind::Place => &[
            "node",
            "on",
            "offset",
            "face",
            "align_to_surface",
            "avoid_overlap",
        ],
    }
}

#[derive(Debug, Clone, Default)]
struct TransformSpec {
    position: Option<Vec3>,
    euler_degrees: Option<Vec3>,
    scale: Option<Vec3>,
}

impl TransformSpec {
    fn any(&self) -> bool {
        self.position.is_some() || self.euler_degrees.is_some() || self.scale.is_some()
    }
}

#[derive(Debug, Clone)]
struct PropValue {
    field: FieldSchema,
    value: Value,
}

#[derive(Debug, Clone)]
struct ComponentSpec {
    type_name: String,
    props: Vec<PropValue>,
}

#[derive(Debug, Clone)]
struct ParsedOperation {
    index: usize,
    kind: OpKind,
    kind_name: String,
    id: String,
    node: JsonValue,
    parent: JsonValue,
    new_parent: JsonValue,
    name: String,
    prefab: String,
    prefab_map: Option<Map>,
    transform: TransformSpec,
    components: Vec<ComponentSpec>,
    comp_type: String,
    properties: Vec<PropValue>,
    keep_world_transform: bool,
    active: bool,
    tag: String,
    layer: i32,
    place_on_ground: bool,
    place_on_node: JsonValue,
    place_offset: Vec3,
    has_face_point: bool,
    face_point: Vec3,
    face_node: JsonValue,
    align_to_surface: bool,
    avoid_overlap: bool,
}

impl Default for ParsedOperation {
    fn default() -> Self {
        Self {
            index: 0,
            kind: OpKind::Create,
            kind_name: String::new(),
            id: String::new(),
            node: JsonValue::Null,
            parent: JsonValue::Null,
            new_parent: JsonValue::Null,
            name: String::new(),
            prefab: String::new(),
            prefab_map: None,
            transform: TransformSpec::default(),
            components: Vec::new(),
            comp_type: String::new(),
            properties: Vec::new(),
            keep_world_transform: true,
            active: true,
            tag: String::new(),
            layer: 0,
            place_on_ground: false,
            place_on_node: JsonValue::Null,
            place_offset: Vec3::ZERO,
            has_face_point: false,
            face_point: Vec3::ZERO,
            face_node: JsonValue::Null,
            align_to_surface: false,
            avoid_overlap: false,
        }
    }
}

fn check_keys(
    obj: &JsonMap<String, JsonValue>,
    allowed: &[&str],
    what: &str,
) -> Result<(), Failure> {
    let allowed_owned: Vec<String> = allowed.iter().map(|s| (*s).to_owned()).collect();
    for key in obj.keys() {
        if allowed.iter().any(|a| a == key) {
            continue;
        }
        let best = closest(key, &allowed_owned);
        let list = allowed.join(", ");
        return Err(Failure::with_suggestion(
            format!(
                "unknown field \"{key}\" in {what}{}; the fields are: {list}",
                did_you_mean(best.as_deref())
            ),
            best,
        ));
    }
    Ok(())
}

fn get_non_empty_string(
    obj: &JsonMap<String, JsonValue>,
    key: &str,
    required: bool,
) -> Result<String, Failure> {
    if is_absent(obj, key) {
        if required {
            return Err(Failure::new(format!("missing \"{key}\"")));
        }
        return Ok(String::new());
    }
    let Some(s) = obj.get(key).and_then(JsonValue::as_str) else {
        return Err(Failure::new(format!("\"{key}\" must be a non-empty string")));
    };
    if s.is_empty() {
        return Err(Failure::new(format!("\"{key}\" must be a non-empty string")));
    }
    Ok(s.to_owned())
}

fn check_ref(
    ref_val: &JsonValue,
    field: &str,
    aliases: &BTreeSet<String>,
) -> Result<(), Failure> {
    if let Some(obj) = ref_val.as_object()
        && obj.contains_key("alias")
    {
        let alias = obj.get("alias").and_then(JsonValue::as_str).unwrap_or("");
        if obj.len() != 1 || alias.is_empty() {
            return Err(Failure::new(format!(
                "\"{field}\": an alias reference is exactly {{\"alias\": \"<id>\"}}, got {ref_val}"
            )));
        }
        if !aliases.contains(alias) {
            let alias_list: Vec<String> = aliases.iter().cloned().collect();
            let best = closest(alias, &alias_list);
            let hint = did_you_mean(best.as_deref());
            return Err(Failure::with_suggestion(
                format!(
                    "\"{field}\": alias \"{alias}\" is not defined by an earlier operation (give that operation \"id\": \"{alias}\"){hint}"
                ),
                best,
            ));
        }
        return Ok(());
    }
    NodeSelector::from_json(ref_val)
        .map(|_| ())
        .map_err(|e| Failure::new(format!("\"{field}\": {e}")))
}

fn check_ref_exists(scene: &EditorScene, ref_val: &JsonValue, field: &str) -> Result<(), Failure> {
    if ref_val.is_null() {
        return Ok(());
    }
    if ref_val.as_object().is_some_and(|o| o.contains_key("alias")) {
        return Ok(());
    }
    resolve_node_ref(scene, ref_val)
        .map(|_| ())
        .map_err(|e| Failure::with_suggestion(format!("\"{field}\": {}", e.message), e.suggestion))
}

fn parse_vec3(value: &JsonValue, key: &str) -> Result<Vec3, Failure> {
    let field = FieldSchema {
        name: key.to_owned(),
        field_type: FieldType::Vector3,
        default: JsonValue::Null,
        enum_values: Vec::new(),
        asset_type: String::new(),
        tooltip: String::new(),
        element: String::new(),
        runtime_writable: false,
        script_field_writable: false,
    };
    let parsed = json_to_property_value(&field, value, None)
        .map_err(|e| Failure::with_suggestion(e.message, e.suggestion))?;
    match parsed {
        Value::Vec3(v) => Ok(v),
        _ => Err(Failure::new(format!(
            "field \"{key}\": expected [x, y, z] with finite numbers"
        ))),
    }
}

fn dquat_to_euler_deg(x: f64, y: f64, z: f64, w: f64) -> Vec3 {
    let eps = f64::EPSILON;
    let py = 2.0 * (y * z + w * x);
    let px = w * w - x * x - y * y + z * z;
    let pitch = if px.abs() <= eps && py.abs() <= eps {
        2.0 * x.atan2(w)
    } else {
        py.atan2(px)
    };
    let yaw = (-2.0 * (x * z - w * y)).clamp(-1.0, 1.0).asin();
    let ry = 2.0 * (x * y + w * z);
    let rx = w * w + x * x - y * y - z * z;
    let roll = if rx.abs() <= eps && ry.abs() <= eps {
        0.0
    } else {
        ry.atan2(rx)
    };
    let round_deg = |rad: f64| -> f32 {
        let deg = rad.to_degrees() as f32;
        let r = (deg * ROUND_SCALE).round() / ROUND_SCALE;
        if r == 0.0 { 0.0 } else { r }
    };
    Vec3::new(round_deg(pitch), round_deg(yaw), round_deg(roll))
}

fn parse_transform(value: &JsonValue) -> Result<TransformSpec, Failure> {
    let Some(obj) = value.as_object() else {
        return Err(Failure::new(
            "a transform must be an object like {\"position\": [x, y, z], \"rotation_euler_degrees\": [x, y, z], \"scale\": [x, y, z]}",
        ));
    };
    check_keys(
        obj,
        &[
            "position",
            "rotation_euler_degrees",
            "rotation_quat",
            "scale",
        ],
        "a transform",
    )?;

    let mut spec = TransformSpec::default();
    if !is_absent(obj, "position") {
        spec.position = Some(parse_vec3(&obj["position"], "position")?);
    }
    if !is_absent(obj, "scale") {
        spec.scale = Some(parse_vec3(&obj["scale"], "scale")?);
    }

    let has_euler = !is_absent(obj, "rotation_euler_degrees");
    let has_quat = !is_absent(obj, "rotation_quat");
    if has_euler && has_quat {
        return Err(Failure::new(
            "give either \"rotation_euler_degrees\" or \"rotation_quat\", not both",
        ));
    }
    if has_euler {
        spec.euler_degrees = Some(parse_vec3(
            &obj["rotation_euler_degrees"],
            "rotation_euler_degrees",
        )?);
    }
    if has_quat {
        let quat = &obj["rotation_quat"];
        let Some(arr) = quat.as_array() else {
            return Err(Failure::new(
                "\"rotation_quat\" must be [x, y, z, w] with finite numbers",
            ));
        };
        if arr.len() != 4 {
            return Err(Failure::new(
                "\"rotation_quat\" must be [x, y, z, w] with finite numbers",
            ));
        }
        let mut v = [0.0_f64; 4];
        for (i, item) in arr.iter().enumerate() {
            let Some(n) = item.as_f64() else {
                return Err(Failure::new(
                    "\"rotation_quat\" must be [x, y, z, w] with finite numbers",
                ));
            };
            if !n.is_finite() {
                return Err(Failure::new(
                    "\"rotation_quat\" must be [x, y, z, w] with finite numbers",
                ));
            }
            v[i] = n;
        }
        let length = (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]).sqrt();
        if length < 1.0e-9 {
            return Err(Failure::new("\"rotation_quat\" must not be all zeros"));
        }
        spec.euler_degrees = Some(dquat_to_euler_deg(
            v[0] / length,
            v[1] / length,
            v[2] / length,
            v[3] / length,
        ));
    }

    Ok(spec)
}

fn find_component_schema<'a>(
    schema: &'a SchemaRegistry,
    type_name: &str,
) -> Result<&'a ComponentSchema, Failure> {
    if let Some(info) = schema.find_component(type_name) {
        return Ok(info);
    }
    let names: Vec<String> = schema
        .components()
        .into_iter()
        .map(|c| c.name.clone())
        .collect();
    Err(Failure::unknown("component type", type_name, &names))
}

fn find_field_schema<'a>(
    info: &'a ComponentSchema,
    name: &str,
) -> Result<&'a FieldSchema, Failure> {
    if let Some(field) = info.find_field(name) {
        return Ok(field);
    }
    let names: Vec<String> = info.fields.iter().map(|f| f.name.clone()).collect();
    let best = closest(name, &names);
    let hint = did_you_mean(best.as_deref());
    let suffix = if names.is_empty() {
        String::new()
    } else {
        format!("; its fields are: {}", names.join(", "))
    };
    Err(Failure::with_suggestion(
        format!(
            "component \"{}\" has no field \"{name}\"{hint}{suffix}",
            info.name
        ),
        best,
    ))
}

fn parse_props(
    info: &ComponentSchema,
    props_val: &JsonValue,
    project_root: Option<&Path>,
) -> Result<Vec<PropValue>, Failure> {
    let Some(obj) = props_val.as_object() else {
        return Err(Failure::new(format!(
            "\"props\" of {} must be an object of field values",
            info.name
        )));
    };
    let mut out = Vec::with_capacity(obj.len());
    for (key, value) in obj {
        let field = find_field_schema(info, key)?;
        let parsed = json_to_property_value(field, value, project_root).map_err(|e| {
            Failure::with_suggestion(
                format!("component \"{}\": {}", info.name, e.message),
                e.suggestion,
            )
        })?;
        out.push(PropValue {
            field: field.clone(),
            value: parsed,
        });
    }
    Ok(out)
}

fn check_prefab(project_root: Option<&Path>, path: &str) -> Result<Map, Failure> {
    let Some(root) = project_root else {
        return Err(Failure::new("no project is open"));
    };
    if !path.starts_with(RES_PREFIX) || !path.ends_with(PREFAB_EXTENSION) {
        return Err(Failure::new(format!(
            "\"{path}\" is not a prefab path like \"res://prefabs/crate.mprefab\""
        )));
    }
    let abs = resolve_res_path(root, path);
    if !abs.as_ref().is_some_and(|p| p.exists()) {
        let candidates = list_project_files(root, &[PREFAB_EXTENSION]);
        let best = closest(path, &candidates);
        let hint = did_you_mean(best.as_deref());
        return Err(Failure::with_suggestion(
            format!("prefab {path} does not exist{hint}"),
            best,
        ));
    }
    let abs = abs.expect("checked exists");
    Map::load_from_file(&abs, Some(root)).map_err(|_| {
        Failure::new(format!(
            "prefab {path} could not be loaded (see the editor console)"
        ))
    })
}

fn parse_components(
    list_val: &JsonValue,
    schema: &SchemaRegistry,
    project_root: Option<&Path>,
) -> Result<Vec<ComponentSpec>, Failure> {
    let Some(list) = list_val.as_array() else {
        return Err(Failure::new(
            "\"components\" must be an array of {\"type\": ..., \"props\": {...}}",
        ));
    };
    let mut out = Vec::with_capacity(list.len());
    let mut seen = HashSet::new();
    for (i, entry) in list.iter().enumerate() {
        let where_str = format!("components[{i}]");
        let Some(obj) = entry.as_object() else {
            return Err(Failure::new(format!(
                "{where_str} must be an object {{\"type\": ...}}"
            )));
        };
        check_keys(obj, &["type", "props"], &where_str)?;
        let type_name = get_non_empty_string(obj, "type", true).map_err(|mut f| {
            f.message = format!("{where_str}: {}", f.message);
            f
        })?;
        if type_name == "Transform" {
            return Err(Failure::new(format!(
                "{where_str}: a node always has its Transform; set it with \"transform\" instead"
            )));
        }
        if !seen.insert(type_name.clone()) {
            return Err(Failure::new(format!(
                "{where_str}: the node would get two \"{type_name}\" components; a node holds one of each type"
            )));
        }
        let info = find_component_schema(schema, &type_name).map_err(|mut f| {
            f.message = format!("{where_str}: {}", f.message);
            f
        })?;
        let props = if is_absent(obj, "props") {
            Vec::new()
        } else {
            parse_props(info, &obj["props"], project_root).map_err(|mut f| {
                f.message = format!("{where_str}: {}", f.message);
                f
            })?
        };
        out.push(ComponentSpec { type_name, props });
    }
    Ok(out)
}

fn define_alias(
    obj: &JsonMap<String, JsonValue>,
    index: usize,
    aliases: &mut BTreeSet<String>,
    alias_owner: &mut BTreeMap<String, usize>,
) -> Result<String, Failure> {
    let id = get_non_empty_string(obj, "id", false)?;
    if id.is_empty() {
        return Ok(id);
    }
    if let Some(&owner) = alias_owner.get(&id) {
        return Err(Failure::new(format!(
            "\"id\" \"{id}\" is already used by operations[{owner}]; an alias names one node"
        )));
    }
    aliases.insert(id.clone());
    alias_owner.insert(id.clone(), index);
    Ok(id)
}

fn parse_operation(
    json_op: &JsonValue,
    index: usize,
    schema: &SchemaRegistry,
    project_root: Option<&Path>,
    aliases: &mut BTreeSet<String>,
    alias_owner: &mut BTreeMap<String, usize>,
) -> Result<ParsedOperation, (Option<String>, Failure)> {
    let Some(obj) = json_op.as_object() else {
        return Err((
            None,
            Failure::new("an operation must be an object like {\"op\": \"create\", ...}"),
        ));
    };
    let Some(kind_name) = obj.get("op").and_then(JsonValue::as_str) else {
        return Err((
            None,
            Failure::new(
                "missing \"op\" (one of create, instantiate_prefab, delete, reparent, set_transform, set_property, add_component, remove_component)",
            ),
        ));
    };

    let Some(&(_, kind)) = OP_KINDS.iter().find(|(name, _)| *name == kind_name) else {
        let names: Vec<String> = OP_KINDS.iter().map(|(n, _)| (*n).to_owned()).collect();
        return Err((
            Some(kind_name.to_owned()),
            Failure::unknown("operation", kind_name, &names),
        ));
    };

    let mut allowed: Vec<&str> = allowed_keys(kind).to_vec();
    allowed.push("op");
    if let Err(f) = check_keys(obj, &allowed, "this operation") {
        return Err((Some(kind_name.to_owned()), f));
    }

    let mut op = ParsedOperation {
        index,
        kind,
        kind_name: kind_name.to_owned(),
        ..ParsedOperation::default()
    };

    let wrap = |f: Failure| (Some(kind_name.to_owned()), f);

    let require_ref = |key: &str, aliases: &BTreeSet<String>| -> Result<JsonValue, Failure> {
        if is_absent(obj, key) {
            return Err(Failure::new(format!("missing \"{key}\"")));
        }
        check_ref(&obj[key], key, aliases)?;
        Ok(obj[key].clone())
    };
    let optional_ref = |key: &str, aliases: &BTreeSet<String>| -> Result<JsonValue, Failure> {
        if is_absent(obj, key) {
            return Ok(JsonValue::Null);
        }
        check_ref(&obj[key], key, aliases)?;
        Ok(obj[key].clone())
    };

    match kind {
        OpKind::Create => {
            op.name = get_non_empty_string(obj, "name", true).map_err(wrap)?;
            op.parent = optional_ref("parent", aliases).map_err(wrap)?;
            op.id = define_alias(obj, index, aliases, alias_owner).map_err(wrap)?;
            if !is_absent(obj, "transform") {
                op.transform = parse_transform(&obj["transform"]).map_err(|mut f| {
                    f.message = format!("transform: {}", f.message);
                    wrap(f)
                })?;
            }
            if !is_absent(obj, "components") {
                op.components =
                    parse_components(&obj["components"], schema, project_root).map_err(wrap)?;
            }
        }
        OpKind::InstantiatePrefab => {
            op.prefab = get_non_empty_string(obj, "prefab", true).map_err(wrap)?;
            op.name = get_non_empty_string(obj, "name", false).map_err(wrap)?;
            op.parent = optional_ref("parent", aliases).map_err(wrap)?;
            op.id = define_alias(obj, index, aliases, alias_owner).map_err(wrap)?;
            op.prefab_map = Some(check_prefab(project_root, &op.prefab).map_err(wrap)?);
            if op.name.is_empty() {
                op.name = Path::new(&op.prefab)
                    .file_stem()
                    .and_then(|s| s.to_str())
                    .unwrap_or("Prefab")
                    .to_owned();
            }
            if !is_absent(obj, "transform") {
                op.transform = parse_transform(&obj["transform"]).map_err(|mut f| {
                    f.message = format!("transform: {}", f.message);
                    wrap(f)
                })?;
            }
        }
        OpKind::Delete => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
        }
        OpKind::DuplicateNode => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.name = get_non_empty_string(obj, "name", false).map_err(wrap)?;
            op.parent = optional_ref("parent", aliases).map_err(wrap)?;
            op.id = define_alias(obj, index, aliases, alias_owner).map_err(wrap)?;
        }
        OpKind::RenameNode => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.name = get_non_empty_string(obj, "name", true).map_err(wrap)?;
        }
        OpKind::Reparent => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.new_parent = require_ref("new_parent", aliases).map_err(wrap)?;
            if !is_absent(obj, "keep_world_transform") {
                let Some(keep) = obj["keep_world_transform"].as_bool() else {
                    return Err(wrap(Failure::new(
                        "\"keep_world_transform\" must be true or false",
                    )));
                };
                op.keep_world_transform = keep;
            }
        }
        OpKind::SetTransform => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            let mut tr = JsonMap::new();
            for key in [
                "position",
                "rotation_euler_degrees",
                "rotation_quat",
                "scale",
            ] {
                if !is_absent(obj, key) {
                    tr.insert(key.to_owned(), obj[key].clone());
                }
            }
            op.transform = parse_transform(&JsonValue::Object(tr)).map_err(wrap)?;
            if !op.transform.any() {
                return Err(wrap(Failure::new(
                    "nothing to change: give at least one of \"position\", \"rotation_euler_degrees\", \"rotation_quat\", \"scale\"",
                )));
            }
        }
        OpKind::SetActive => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            let Some(active) = obj.get("active").and_then(JsonValue::as_bool) else {
                return Err(wrap(Failure::new("\"active\" must be true or false")));
            };
            op.active = active;
        }
        OpKind::SetTag => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            let Some(tag) = obj.get("tag").and_then(JsonValue::as_str) else {
                return Err(wrap(Failure::new("\"tag\" must be a string")));
            };
            op.tag = tag.to_owned();
        }
        OpKind::SetLayer => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            let Some(layer) = obj.get("layer").and_then(JsonValue::as_i64) else {
                return Err(wrap(Failure::new("\"layer\" must be an integer in 0..31")));
            };
            if !(0..32).contains(&layer) {
                return Err(wrap(Failure::new("\"layer\" must be in 0..31")));
            }
            op.layer = layer as i32;
        }
        OpKind::SetProperty => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.comp_type = get_non_empty_string(obj, "component", true).map_err(wrap)?;
            let field_name = get_non_empty_string(obj, "field", true).map_err(wrap)?;
            let Some(val_json) = obj.get("value") else {
                return Err(wrap(Failure::new("missing \"value\"")));
            };
            let info = find_component_schema(schema, &op.comp_type).map_err(wrap)?;
            let field = find_field_schema(info, &field_name).map_err(wrap)?;
            let parsed = json_to_property_value(field, val_json, project_root).map_err(|e| {
                wrap(Failure::with_suggestion(
                    format!("component \"{}\": {}", info.name, e.message),
                    e.suggestion,
                ))
            })?;
            op.properties.push(PropValue {
                field: field.clone(),
                value: parsed,
            });
        }
        OpKind::SetProperties => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.comp_type = get_non_empty_string(obj, "component", true).map_err(wrap)?;
            let has_props = !is_absent(obj, "props");
            let has_properties = !is_absent(obj, "properties");
            if has_props == has_properties {
                return Err(wrap(Failure::new(
                    "give exactly one of \"props\" or \"properties\" as an object of field values",
                )));
            }
            let props_val = if has_props {
                &obj["props"]
            } else {
                &obj["properties"]
            };
            let info = find_component_schema(schema, &op.comp_type).map_err(wrap)?;
            op.properties = parse_props(info, props_val, project_root).map_err(wrap)?;
            if op.properties.is_empty() {
                return Err(wrap(Failure::new(
                    "nothing to change: \"props\" must contain at least one field",
                )));
            }
        }
        OpKind::AddComponent => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.comp_type = get_non_empty_string(obj, "type", true).map_err(wrap)?;
            let info = find_component_schema(schema, &op.comp_type).map_err(wrap)?;
            let props = if is_absent(obj, "props") {
                Vec::new()
            } else {
                parse_props(info, &obj["props"], project_root).map_err(wrap)?
            };
            op.components.push(ComponentSpec {
                type_name: op.comp_type.clone(),
                props,
            });
        }
        OpKind::RemoveComponent => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            op.comp_type = get_non_empty_string(obj, "type", true).map_err(wrap)?;
        }
        OpKind::Place => {
            op.node = require_ref("node", aliases).map_err(wrap)?;
            if !is_absent(obj, "on") {
                let on_val = &obj["on"];
                if on_val.as_str() == Some("ground") {
                    op.place_on_ground = true;
                } else if on_val.is_object() {
                    check_ref(on_val, "on", aliases).map_err(wrap)?;
                    op.place_on_node = on_val.clone();
                } else {
                    return Err(wrap(Failure::new(
                        "\"on\" must be \"ground\" or a node reference ({\"uid\"}, {\"path\"}, or {\"alias\"})",
                    )));
                }
            }
            if !is_absent(obj, "offset") {
                op.place_offset = parse_vec3(&obj["offset"], "offset").map_err(wrap)?;
            }
            if !is_absent(obj, "face") {
                let face_val = &obj["face"];
                if face_val.is_array() {
                    op.face_point = parse_vec3(face_val, "face").map_err(wrap)?;
                    op.has_face_point = true;
                } else if face_val.is_object() {
                    check_ref(face_val, "face", aliases).map_err(wrap)?;
                    op.face_node = face_val.clone();
                } else {
                    return Err(wrap(Failure::new(
                        "\"face\" must be [x, y, z] or a node reference ({\"uid\"}, {\"path\"}, or {\"alias\"})",
                    )));
                }
            }
            if !is_absent(obj, "align_to_surface") {
                let Some(b) = obj["align_to_surface"].as_bool() else {
                    return Err(wrap(Failure::new(
                        "\"align_to_surface\" must be true or false",
                    )));
                };
                op.align_to_surface = b;
            }
            if !is_absent(obj, "avoid_overlap") {
                let Some(b) = obj["avoid_overlap"].as_bool() else {
                    return Err(wrap(Failure::new(
                        "\"avoid_overlap\" must be true or false",
                    )));
                };
                op.avoid_overlap = b;
            }
        }
    }

    Ok(op)
}

// ------------------------------------------------------ Transform & Spatial ---

#[derive(Debug, Clone, Copy)]
struct Trs {
    position: Vec3,
    rotation: Quat,
    scale: Vec3,
}

impl Default for Trs {
    fn default() -> Self {
        Self {
            position: Vec3::ZERO,
            rotation: Quat::IDENTITY,
            scale: Vec3::ONE,
        }
    }
}

fn local_trs(node: &MapNode) -> Trs {
    let (pos, euler, scale) = node.transform();
    Trs {
        position: pos,
        rotation: euler_degrees_to_quat(euler),
        scale,
    }
}

fn world_trs(map: &Map, uid: u64) -> Trs {
    let Some(node) = map.find_by_uid(uid) else {
        return Trs::default();
    };
    let local = local_trs(node);
    let Some(parent_uid) = map.parent_uid_of(uid) else {
        return local;
    };
    let parent = world_trs(map, parent_uid);
    Trs {
        position: parent.position + parent.rotation * (parent.scale * local.position),
        rotation: parent.rotation * local.rotation,
        scale: parent.scale * local.scale,
    }
}

fn ensure_transform_mut(node: &mut MapNode) -> &mut ComponentData {
    if let Some(pos) = node.components.iter().position(|c| c.type_name == "Transform") {
        return &mut node.components[pos];
    }
    node.components.insert(0, ComponentData::new("Transform"));
    &mut node.components[0]
}

fn store_vec3(transform: &mut ComponentData, name: &str, value: Vec3, default_value: Vec3) {
    store_property(transform, name, Value::Vec3(value), &Value::Vec3(default_value));
}

fn apply_transform(node: &mut MapNode, spec: &TransformSpec) {
    if !spec.any() {
        return;
    }
    let transform = ensure_transform_mut(node);
    if let Some(pos) = spec.position {
        store_vec3(transform, "position", pos, Vec3::ZERO);
    }
    if let Some(euler) = spec.euler_degrees {
        store_vec3(transform, "rotation", euler, Vec3::ZERO);
    }
    if let Some(scale) = spec.scale {
        store_vec3(transform, "scale", scale, Vec3::ONE);
    }
}

fn round_vec3(v: Vec3) -> Vec3 {
    let r = |x: f32| {
        let out = (x * ROUND_SCALE).round() / ROUND_SCALE;
        if out == 0.0 { 0.0 } else { out }
    };
    Vec3::new(r(v.x), r(v.y), r(v.z))
}

fn near_vec3(a: Vec3, b: Vec3) -> bool {
    (a - b).abs().cmplt(Vec3::splat(SAME_EPSILON)).all()
}

fn quat_from_to(from: Vec3, to: Vec3) -> Quat {
    let from = from.normalize_or(Vec3::Y);
    let to = to.normalize_or(Vec3::Y);
    let cos_theta = from.dot(to).clamp(-1.0, 1.0);
    if cos_theta > 1.0 - 1e-6 {
        return Quat::IDENTITY;
    }
    if cos_theta < -1.0 + 1e-6 {
        let mut axis = Vec3::X.cross(from);
        if axis.length_squared() < 1e-6 {
            axis = Vec3::Z.cross(from);
        }
        return Quat::from_axis_angle(axis.normalize(), std::f32::consts::PI);
    }
    let axis = from.cross(to);
    let s = ((1.0 + cos_theta) * 2.0).sqrt();
    Quat::from_xyzw(axis.x / s, axis.y / s, axis.z / s, s * 0.5).normalize()
}

fn look_rotation_neg_z(forward: Vec3, up: Vec3) -> Quat {
    let up = up.normalize_or(Vec3::Y);
    let f = forward - up * forward.dot(up);
    if f.length_squared() < 1e-8 {
        return quat_from_to(Vec3::Y, up);
    }
    let f = f.normalize();
    let z_axis = -f;
    let x_axis = up.cross(z_axis).normalize_or(Vec3::X);
    let y_axis = z_axis.cross(x_axis);
    let basis = Mat3::from_cols(x_axis, y_axis, z_axis);
    Quat::from_mat3(&basis).normalize()
}

/// Slab test in local box space against `[min, max]`, returning `(t, outward_normal)`
/// (mirrors `Mercury::rpc::RayBox` in `editor/rpc/tools/spatial_math.h`).
fn ray_box_with_normal(origin: Vec3, direction: Vec3, min: Vec3, max: Vec3) -> Option<(f32, Vec3)> {
    let mut t_min = -f32::MAX;
    let mut t_max = f32::MAX;
    let mut normal = Vec3::ZERO;
    for i in 0..3 {
        if direction[i].abs() < 1e-9 {
            if origin[i] < min[i] || origin[i] > max[i] {
                return None;
            }
            continue;
        }
        let mut t_near = (min[i] - origin[i]) / direction[i];
        let mut t_far = (max[i] - origin[i]) / direction[i];
        let mut face = -1.0_f32;
        if t_near > t_far {
            std::mem::swap(&mut t_near, &mut t_far);
            face = 1.0;
        }
        if t_near > t_min {
            t_min = t_near;
            normal = Vec3::ZERO;
            normal[i] = face;
        }
        t_max = t_max.min(t_far);
        if t_min > t_max {
            return None;
        }
    }
    Some((t_min.max(0.0), normal))
}

fn read_vec3_prop(props: &PropertyList, key: &str, default: Vec3) -> Vec3 {
    match props.get(key) {
        Some(Value::Vec3(v)) => *v,
        _ => default,
    }
}

fn read_f32_prop(props: &PropertyList, key: &str, default: f32) -> f32 {
    match props.get(key) {
        Some(Value::Float(f)) => *f as f32,
        Some(Value::Int(i)) => *i as f32,
        _ => default,
    }
}

fn compute_live_bounds(
    map: &Map,
    node: &MapNode,
    spatial: Option<&dyn SpatialQueryProvider>,
) -> Option<NodeWorldBounds> {
    let world = world_trs(map, node.uid);
    let abs_scale = world.scale.abs().max(Vec3::splat(1e-4));
    let mut local_min = Vec3::ZERO;
    let mut local_max = Vec3::ZERO;
    let mut with_scale = false;
    let mut found = false;

    if let Some(box_c) = node.find_component("BoxCollider") {
        let size = read_vec3_prop(&box_c.properties, "size", Vec3::ONE);
        let half = (size * abs_scale).abs() * 0.5;
        local_min = -half;
        local_max = half;
        found = true;
    } else if let Some(sph) = node.find_component("SphereCollider") {
        let radius = read_f32_prop(&sph.properties, "radius", 0.5);
        let rad = radius * abs_scale.x.max(abs_scale.y).max(abs_scale.z);
        local_min = Vec3::splat(-rad);
        local_max = Vec3::splat(rad);
        found = true;
    } else if let Some(cap) = node.find_component("CapsuleCollider") {
        let radius = read_f32_prop(&cap.properties, "radius", 0.5);
        let height = read_f32_prop(&cap.properties, "height", 2.0);
        let rad = radius * abs_scale.x.max(abs_scale.z);
        let half_y = (height * abs_scale.y * 0.5).max(rad);
        local_min = Vec3::new(-rad, -half_y, -rad);
        local_max = Vec3::new(rad, half_y, rad);
        found = true;
    } else if let Some(cyl) = node.find_component("CylinderCollider") {
        let radius = read_f32_prop(&cyl.properties, "radius", 0.5);
        let height = read_f32_prop(&cyl.properties, "height", 2.0);
        let rad = radius * abs_scale.x.max(abs_scale.z);
        let half_y = height * abs_scale.y * 0.5;
        local_min = Vec3::new(-rad, -half_y, -rad);
        local_max = Vec3::new(rad, half_y, rad);
        found = true;
    } else if node.find_component("MeshRenderer").is_some()
        || node.find_component("SpriteRenderer").is_some()
    {
        if let Some(existing) = spatial.and_then(|s| s.node_bound(node.uid)) {
            local_min = existing.local_min;
            local_max = existing.local_max;
        } else {
            local_min = Vec3::splat(-0.5);
            local_max = Vec3::splat(0.5);
        }
        with_scale = true;
        found = true;
    } else if let Some(existing) = spatial.and_then(|s| s.node_bound(node.uid)) {
        local_min = existing.local_min;
        local_max = existing.local_max;
        with_scale = true;
        found = true;
    }

    if !found {
        return None;
    }

    let mut model = Mat4::from_translation(world.position) * Mat4::from_quat(world.rotation);
    if with_scale {
        let mut safe_scale = world.scale;
        for i in 0..3 {
            if safe_scale[i].abs() < 1e-4 {
                safe_scale[i] = if safe_scale[i] < 0.0 { -1e-4 } else { 1e-4 };
            }
        }
        model *= Mat4::from_scale(safe_scale);
    }

    Some(NodeWorldBounds::from_model_and_local(
        model, local_min, local_max,
    ))
}

fn collect_subtree_uids(node: &MapNode, out: &mut Vec<u64>) {
    node.visit(&mut |n| out.push(n.uid));
}

struct SurfaceHit {
    point: Vec3,
    normal: Vec3,
    hit_uid: Option<u64>,
    distance: f32,
}

fn raycast_down_excluding(
    map: &Map,
    origin: Vec3,
    exclude_root_uid: u64,
    spatial: Option<&dyn SpatialQueryProvider>,
) -> Option<SurfaceHit> {
    let direction = Vec3::NEG_Y;
    let mut exclude_uids = Vec::new();
    if let Some(node) = map.find_by_uid(exclude_root_uid) {
        collect_subtree_uids(node, &mut exclude_uids);
    }

    let mut best: Option<SurfaceHit> = None;

    // 1. Consult external spatial provider (physics/mesh runtime or test mock).
    if let Some(provider) = spatial
        && let Some(hit) = provider.raycast(origin, direction, 10_000.0, &exclude_uids)
        && hit.distance >= 0.0
        && !hit.hit_uid.is_some_and(|u| exclude_uids.contains(&u))
    {
        let normal = if hit.normal.length() > 1e-6 {
            hit.normal.normalize()
        } else {
            Vec3::Y
        };
        best = Some(SurfaceHit {
            point: hit.point,
            normal,
            hit_uid: hit.hit_uid,
            distance: hit.distance,
        });
    }

    // 2. Also test live map nodes (so newly created/moved nodes in the same batch are seen).
    let root_uid = map.root().uid;
    map.visit(|other| {
        if other.uid == root_uid || exclude_uids.contains(&other.uid) {
            return;
        }
        let Some(bounds) = compute_live_bounds(map, other, spatial) else {
            return;
        };
        let mut min = bounds.local_min;
        let mut max = bounds.local_max;
        for i in 0..3 {
            if max[i] - min[i] < 1e-4 {
                min[i] -= 1e-3;
                max[i] += 1e-3;
            }
        }
        let inv = bounds.model.inverse();
        let local_origin = inv.transform_point3(origin);
        let local_dir = inv.transform_vector3(direction);
        let Some((t, local_normal)) = ray_box_with_normal(local_origin, local_dir, min, max) else {
            return;
        };
        if t < 0.0 {
            return;
        }
        if best.as_ref().is_some_and(|b| t >= b.distance) {
            return;
        }
        let normal_mat = Mat3::from_mat4(bounds.model).inverse().transpose();
        let raw_normal = normal_mat * local_normal;
        let world_normal = if raw_normal.length() > 1e-6 {
            raw_normal.normalize()
        } else {
            Vec3::Y
        };
        best = Some(SurfaceHit {
            point: origin + direction * t,
            normal: world_normal,
            hit_uid: Some(other.uid),
            distance: t,
        });
    });

    best
}

fn component_types_list(node: &MapNode) -> String {
    if node.components.is_empty() {
        "none".to_owned()
    } else {
        node.components
            .iter()
            .map(|c| c.type_name.as_str())
            .collect::<Vec<_>>()
            .join(", ")
    }
}

struct BatchExecutor<'a> {
    scene: &'a mut EditorScene,
    schema: &'a SchemaRegistry,
    spatial: Option<&'a dyn SpatialQueryProvider>,
    aliases: HashMap<String, u64>,
    created: Vec<JsonValue>,
    warnings: Vec<String>,
    touched: Vec<u64>,
    touched_set: HashSet<u64>,
    deleted: Vec<u64>,
}

impl<'a> BatchExecutor<'a> {
    fn new(
        scene: &'a mut EditorScene,
        schema: &'a SchemaRegistry,
        spatial: Option<&'a dyn SpatialQueryProvider>,
    ) -> Self {
        Self {
            scene,
            schema,
            spatial,
            aliases: HashMap::new(),
            created: Vec::new(),
            warnings: Vec::new(),
            touched: Vec::new(),
            touched_set: HashSet::new(),
            deleted: Vec::new(),
        }
    }

    fn touch(&mut self, uid: u64) {
        if self.touched_set.insert(uid) {
            self.touched.push(uid);
        }
    }

    fn warn(&mut self, msg: String) {
        self.warnings.push(msg);
    }

    fn resolve(&self, ref_val: &JsonValue) -> Result<u64, Failure> {
        if let Some(obj) = ref_val.as_object()
            && let Some(alias) = obj.get("alias").and_then(JsonValue::as_str)
        {
            if let Some(&uid) = self.aliases.get(alias)
                && self.scene.map().find_by_uid(uid).is_some()
            {
                return Ok(uid);
            }
            return Err(Failure::new(format!(
                "alias \"{alias}\" names a node that an earlier operation deleted"
            )));
        }
        resolve_node_ref(self.scene, ref_val)
            .map_err(|e| Failure::with_suggestion(e.message, e.suggestion))
    }

    fn resolve_parent(&self, ref_val: &JsonValue) -> Result<u64, Failure> {
        if ref_val.is_null() {
            Ok(self.scene.map().root().uid)
        } else {
            self.resolve(ref_val)
        }
    }

    fn note_created(&mut self, op: &ParsedOperation, uid: u64, requested_name: &str) {
        let full_path = self
            .scene
            .map()
            .full_path_of(uid)
            .unwrap_or_else(|| requested_name.to_owned());
        let actual_name = self
            .scene
            .map()
            .find_by_uid(uid)
            .map(|n| n.name.clone())
            .unwrap_or_default();

        let mut entry = json!({
            "op": op.index,
            "uid": uid,
            "path": full_path,
        });
        if !op.id.is_empty() {
            entry["alias"] = JsonValue::String(op.id.clone());
            self.aliases.insert(op.id.clone(), uid);
        }
        self.created.push(entry);
        self.touch(uid);

        let sanitized = sanitize_node_name(requested_name);
        if actual_name != sanitized {
            self.warn(format!(
                "operations[{}]: the name \"{sanitized}\" was already taken under that parent; the node is \"{actual_name}\"",
                op.index
            ));
        } else if sanitized != requested_name {
            self.warn(format!(
                "operations[{}]: the name \"{requested_name}\" was changed to \"{actual_name}\" (slashes, quotes and backslashes are removed)",
                op.index
            ));
        }
    }

    fn warn_if_from_prefab(&mut self, op: &ParsedOperation, uid: u64, what: &str) {
        let Some(node) = self.scene.map().find_by_uid(uid) else {
            return;
        };
        if !node.from_prefab {
            return;
        }
        let node_path = self
            .scene
            .map()
            .full_path_of(uid)
            .unwrap_or_else(|| node.name.clone());
        let root_path = self
            .scene
            .map()
            .prefab_instance_root_uid(uid)
            .and_then(|r| self.scene.map().full_path_of(r))
            .unwrap_or_else(|| "?".to_owned());
        self.warn(format!(
            "operations[{}]: \"{node_path}\" belongs to the prefab instance \"{root_path}\"; {what} is kept in the open map but a saved map stores a prefab instance's children from the prefab, so this may not survive a save and reload",
            op.index
        ));
    }

    fn apply(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let target = if !matches!(
            op.kind,
            OpKind::Create | OpKind::InstantiatePrefab | OpKind::DuplicateNode
        ) {
            self.resolve(&op.node).ok()
        } else {
            None
        };

        self.apply_kind(op)?;

        if op.kind == OpKind::Delete {
            if let Some(uid) = target {
                self.deleted.push(uid);
            }
        } else if let Some(uid) = target {
            self.touch(uid);
        }
        Ok(())
    }

    fn apply_kind(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        match op.kind {
            OpKind::Create => self.op_create(op),
            OpKind::InstantiatePrefab => self.op_instantiate_prefab(op),
            OpKind::Delete => self.op_delete(op),
            OpKind::DuplicateNode => self.op_duplicate(op),
            OpKind::RenameNode => self.op_rename(op),
            OpKind::Reparent => self.op_reparent(op),
            OpKind::SetTransform => self.op_set_transform(op),
            OpKind::SetActive => self.op_set_active(op),
            OpKind::SetTag => self.op_set_tag(op),
            OpKind::SetLayer => self.op_set_layer(op),
            OpKind::SetProperty | OpKind::SetProperties => self.op_set_properties(op),
            OpKind::AddComponent => self.op_add_component(op),
            OpKind::RemoveComponent => self.op_remove_component(op),
            OpKind::Place => self.op_place(op),
        }
    }

    fn op_create(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let parent_uid = self.resolve_parent(&op.parent)?;
        let uid = self
            .scene
            .map_mut()
            .add_node(Some(parent_uid), &op.name, None)
            .ok_or_else(|| Failure::new("could not create node under parent"))?;
        if let Some(node) = self.scene.map_mut().find_by_uid_mut(uid) {
            node.components.push(ComponentData::new("Transform"));
            apply_transform(node, &op.transform);
            for spec in &op.components {
                let mut comp = ComponentData::new(&spec.type_name);
                for prop in &spec.props {
                    let def = field_default_value(&prop.field);
                    store_property(&mut comp, &prop.field.name, prop.value.clone(), &def);
                }
                node.components.push(comp);
            }
        }
        self.note_created(op, uid, &op.name);
        Ok(())
    }

    fn op_instantiate_prefab(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let parent_uid = self.resolve_parent(&op.parent)?;
        let prefab = op
            .prefab_map
            .as_ref()
            .ok_or_else(|| Failure::new("prefab map was not preloaded"))?;
        let uid = self
            .scene
            .map_mut()
            .add_prefab_instance(Some(parent_uid), &op.name, &op.prefab, prefab)
            .ok_or_else(|| Failure::new("could not instantiate prefab under parent"))?;
        if let Some(node) = self.scene.map_mut().find_by_uid_mut(uid) {
            apply_transform(node, &op.transform);
        }
        self.note_created(op, uid, &op.name);
        Ok(())
    }

    fn op_delete(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        if uid == self.scene.map().root().uid {
            return Err(Failure::new("the root node cannot be deleted"));
        }
        self.warn_if_from_prefab(op, uid, "the deletion");
        self.scene.map_mut().remove_node(uid);
        Ok(())
    }

    fn op_duplicate(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        if uid == self.scene.map().root().uid {
            return Err(Failure::new("the root node cannot be duplicated"));
        }
        let copy_uid = self
            .scene
            .map_mut()
            .duplicate_node(uid)
            .ok_or_else(|| Failure::new("the node could not be duplicated"))?;
        if !op.parent.is_null() {
            let new_parent_uid = self.resolve(&op.parent)?;
            if !self
                .scene
                .map_mut()
                .reparent_node(copy_uid, new_parent_uid, None)
            {
                return Err(Failure::new("could not move duplicated node under parent"));
            }
        }
        let requested_name = if !op.name.is_empty() {
            self.scene.map_mut().rename_node(copy_uid, &op.name);
            op.name.clone()
        } else {
            self.scene
                .map()
                .find_by_uid(copy_uid)
                .map(|n| n.name.clone())
                .unwrap_or_default()
        };
        self.note_created(op, copy_uid, &requested_name);
        Ok(())
    }

    fn op_rename(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let sanitized = sanitize_node_name(&op.name);
        let actual = self
            .scene
            .map_mut()
            .rename_node(uid, &op.name)
            .ok_or_else(|| Failure::new("the node could not be renamed"))?;
        if actual != sanitized {
            self.warn(format!(
                "operations[{}]: the name \"{sanitized}\" was already taken under that parent; the node is \"{actual}\"",
                op.index
            ));
        } else if sanitized != op.name {
            self.warn(format!(
                "operations[{}]: the name \"{}\" was changed to \"{actual}\" (slashes, quotes and backslashes are removed)",
                op.index, op.name
            ));
        }
        Ok(())
    }

    fn op_reparent(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let new_parent_uid = self.resolve(&op.new_parent)?;
        if uid == self.scene.map().root().uid {
            return Err(Failure::new("the root node cannot be moved"));
        }
        let node_path = self.scene.map().full_path_of(uid).unwrap_or_default();
        let parent_path = self
            .scene
            .map()
            .full_path_of(new_parent_uid)
            .unwrap_or_default();
        if uid == new_parent_uid || self.scene.map().is_ancestor_of(uid, new_parent_uid) {
            return Err(Failure::new(format!(
                "cannot move \"{node_path}\" under \"{parent_path}\": a node cannot become its own descendant"
            )));
        }
        if self.scene.map().parent_uid_of(uid) == Some(new_parent_uid) {
            self.warn(format!(
                "operations[{}]: \"{node_path}\" is already a child of \"{parent_path}\"; nothing changed",
                op.index
            ));
            return Ok(());
        }
        self.warn_if_from_prefab(op, uid, "the move");
        let world = world_trs(self.scene.map(), uid);
        let old_name = self
            .scene
            .map()
            .find_by_uid(uid)
            .map(|n| n.name.clone())
            .unwrap_or_default();
        if !self.scene.map_mut().reparent_node(uid, new_parent_uid, None) {
            return Err(Failure::new("the node could not be moved"));
        }
        let new_name = self
            .scene
            .map()
            .find_by_uid(uid)
            .map(|n| n.name.clone())
            .unwrap_or_default();
        if new_name != old_name {
            let new_parent_path = self
                .scene
                .map()
                .full_path_of(new_parent_uid)
                .unwrap_or_default();
            self.warn(format!(
                "operations[{}]: \"{new_parent_path}\" already had a child named \"{old_name}\"; the moved node is now \"{new_name}\"",
                op.index
            ));
        }
        if op.keep_world_transform {
            self.keep_world_transform(uid, world);
        }
        Ok(())
    }

    fn keep_world_transform(&mut self, uid: u64, world: Trs) {
        let Some(parent_uid) = self.scene.map().parent_uid_of(uid) else {
            return;
        };
        let parent = world_trs(self.scene.map(), parent_uid);
        let safe = Vec3::new(
            if parent.scale.x.abs() < 1e-6 {
                1.0
            } else {
                parent.scale.x
            },
            if parent.scale.y.abs() < 1e-6 {
                1.0
            } else {
                parent.scale.y
            },
            if parent.scale.z.abs() < 1e-6 {
                1.0
            } else {
                parent.scale.z
            },
        );
        let inv = parent.rotation.inverse();
        let position = round_vec3((inv * (world.position - parent.position)) / safe);
        let rotation = (inv * world.rotation).normalize();
        let scale = round_vec3(world.scale / safe);

        let Some(node) = self.scene.map_mut().find_by_uid_mut(uid) else {
            return;
        };
        let old_local = local_trs(node);
        let mut spec = TransformSpec::default();
        if !near_vec3(position, old_local.position) {
            spec.position = Some(position);
        }
        if !near_vec3(scale, old_local.scale) {
            spec.scale = Some(scale);
        }
        if rotation.dot(old_local.rotation).abs() < 1.0 - 1.0e-6 {
            spec.euler_degrees = Some(round_vec3(quat_to_euler_deg(rotation)));
        }
        apply_transform(node, &spec);
    }

    fn op_set_transform(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        apply_transform(node, &op.transform);
        Ok(())
    }

    fn op_set_active(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        node.active = op.active;
        Ok(())
    }

    fn op_set_tag(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        node.tag = op.tag.clone();
        Ok(())
    }

    fn op_set_layer(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        node.layer = op.layer;
        Ok(())
    }

    fn find_on_node(&self, uid: u64, comp_type: &str) -> Result<usize, Failure> {
        let node = self
            .scene
            .map()
            .find_by_uid(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        if let Some(pos) = node
            .components
            .iter()
            .position(|c| c.type_name == comp_type)
        {
            return Ok(pos);
        }
        let types: Vec<String> = node
            .components
            .iter()
            .map(|c| c.type_name.clone())
            .collect();
        let best = closest(comp_type, &types);
        let hint = did_you_mean(best.as_deref());
        let node_path = self
            .scene
            .map()
            .full_path_of(uid)
            .unwrap_or_else(|| node.name.clone());
        Err(Failure::with_suggestion(
            format!(
                "node \"{node_path}\" has no \"{comp_type}\" component{hint} (it has: {})",
                component_types_list(node)
            ),
            best,
        ))
    }

    fn op_set_properties(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let comp_idx = self.find_on_node(uid, &op.comp_type).map_err(|mut f| {
            f.message
                .push_str("; add it first with an add_component operation");
            f
        })?;
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        let comp = &mut node.components[comp_idx];
        for prop in &op.properties {
            let def = field_default_value(&prop.field);
            store_property(comp, &prop.field.name, prop.value.clone(), &def);
        }
        Ok(())
    }

    fn op_add_component(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let node_path = self.scene.map().full_path_of(uid).unwrap_or_default();
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        if node.find_component(&op.comp_type).is_some() {
            return Err(Failure::new(format!(
                "node \"{node_path}\" already has a \"{}\" component; change it with set_property",
                op.comp_type
            )));
        }
        let spec = &op.components[0];
        let mut comp = ComponentData::new(&spec.type_name);
        for prop in &spec.props {
            let def = field_default_value(&prop.field);
            store_property(&mut comp, &prop.field.name, prop.value.clone(), &def);
        }
        node.components.push(comp);
        Ok(())
    }

    fn op_remove_component(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let uid = self.resolve(&op.node)?;
        let comp_idx = self.find_on_node(uid, &op.comp_type)?;
        let info = self.schema.find_component(&op.comp_type);
        if op.comp_type == "Transform" || info.is_some_and(|i| !i.removable) {
            return Err(Failure::new(format!(
                "the \"{}\" component cannot be removed",
                op.comp_type
            )));
        }
        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        node.components.remove(comp_idx);
        Ok(())
    }

    fn op_place(&mut self, op: &ParsedOperation) -> Result<(), Failure> {
        let target_uid = self.resolve(&op.node)?;
        if target_uid == self.scene.map().root().uid {
            return Err(Failure::new("cannot place the map root node"));
        }

        let start_world = world_trs(self.scene.map(), target_uid);
        let mut world_pos = start_world.position;
        let mut world_rot = start_world.rotation;
        let mut surface_normal = Vec3::Y;

        let target_bounds = self
            .scene
            .map()
            .find_by_uid(target_uid)
            .and_then(|n| compute_live_bounds(self.scene.map(), n, self.spatial));
        let bottom_offset = target_bounds
            .map(|b| (world_pos.y - b.world_min.y).max(0.0))
            .unwrap_or(0.0);
        let target_half = target_bounds
            .map(|b| ((b.world_max - b.world_min) * 0.5).max(Vec3::splat(0.05)))
            .unwrap_or(Vec3::splat(0.5));
        let bounds_center_offset = target_bounds
            .map(|b| (b.world_min + b.world_max) * 0.5 - world_pos)
            .unwrap_or(Vec3::ZERO);

        let mut support_uid: Option<u64> = None;

        if op.place_on_ground {
            let local_top = target_bounds
                .map(|b| b.world_max.y + 0.05)
                .unwrap_or(world_pos.y + 0.05);
            let mut hit = raycast_down_excluding(
                self.scene.map(),
                Vec3::new(world_pos.x, local_top, world_pos.z),
                target_uid,
                self.spatial,
            );
            if hit.is_none() {
                hit = raycast_down_excluding(
                    self.scene.map(),
                    Vec3::new(world_pos.x, local_top.max(1000.0), world_pos.z),
                    target_uid,
                    self.spatial,
                );
            }
            let Some(hit) = hit else {
                let path = self.scene.map().full_path_of(target_uid).unwrap_or_default();
                return Err(Failure::new(format!(
                    "place on \"ground\": no surface found below node \"{path}\""
                )));
            };
            surface_normal = hit.normal;
            support_uid = hit.hit_uid;
            let lift_dir = if op.align_to_surface {
                surface_normal
            } else {
                Vec3::Y
            };
            world_pos = hit.point + lift_dir * bottom_offset;
        } else if !op.place_on_node.is_null() {
            let sup_uid = self.resolve(&op.place_on_node)?;
            if sup_uid == target_uid || self.scene.map().is_ancestor_of(target_uid, sup_uid) {
                return Err(Failure::new(
                    "cannot place a node on itself or its descendant",
                ));
            }
            support_uid = Some(sup_uid);
            let sup_bounds = self
                .scene
                .map()
                .find_by_uid(sup_uid)
                .and_then(|n| compute_live_bounds(self.scene.map(), n, self.spatial));
            if let Some(sb) = sup_bounds {
                world_pos = Vec3::new(
                    (sb.world_min.x + sb.world_max.x) * 0.5,
                    sb.world_max.y + bottom_offset,
                    (sb.world_min.z + sb.world_max.z) * 0.5,
                );
            } else {
                world_pos = world_trs(self.scene.map(), sup_uid).position
                    + Vec3::new(0.0, bottom_offset, 0.0);
            }
        }

        world_pos += op.place_offset;

        let mut update_rotation = false;
        if op.align_to_surface {
            world_rot = quat_from_to(Vec3::Y, surface_normal);
            update_rotation = true;
        }
        if op.has_face_point || !op.face_node.is_null() {
            let look_target = if !op.face_node.is_null() {
                let face_uid = self.resolve(&op.face_node)?;
                world_trs(self.scene.map(), face_uid).position
            } else {
                op.face_point
            };
            let up = if op.align_to_surface {
                surface_normal
            } else {
                Vec3::Y
            };
            world_rot = look_rotation_neg_z(look_target - world_pos, up);
            update_rotation = true;
        }

        if op.avoid_overlap {
            let root_uid = self.scene.map().root().uid;
            let mut obstacles: Vec<(Vec3, Vec3)> = Vec::new();
            self.scene.map().visit(|other| {
                if other.uid == root_uid
                    || support_uid == Some(other.uid)
                    || other.uid == target_uid
                    || self.scene.map().is_ancestor_of(target_uid, other.uid)
                    || self.scene.map().is_ancestor_of(other.uid, target_uid)
                {
                    return;
                }
                if let Some(ob) = compute_live_bounds(self.scene.map(), other, self.spatial) {
                    obstacles.push((ob.world_min, ob.world_max));
                }
            });

            let overlaps_any = |pos: Vec3| -> bool {
                let c = pos + bounds_center_offset;
                let mn = c - target_half;
                let mx = c + target_half;
                const EPS: f32 = 1e-3;
                obstacles.iter().any(|&(ob_min, ob_max)| {
                    if ob_max.y <= mn.y + EPS {
                        return false;
                    }
                    mn.x < ob_max.x - EPS
                        && mx.x > ob_min.x + EPS
                        && mn.y < ob_max.y - EPS
                        && mx.y > ob_min.y + EPS
                        && mn.z < ob_max.z - EPS
                        && mx.z > ob_min.z + EPS
                })
            };

            if overlaps_any(world_pos) {
                let step = (target_half.x * 2.0).max(target_half.z * 2.0).max(0.5) + 0.05;
                const DIRS: [[f32; 2]; 8] = [
                    [1.0, 0.0],
                    [-1.0, 0.0],
                    [0.0, 1.0],
                    [0.0, -1.0],
                    [1.0, 1.0],
                    [-1.0, 1.0],
                    [1.0, -1.0],
                    [-1.0, -1.0],
                ];
                'outer: for ring in 1..=8 {
                    for d in DIRS {
                        let dir = Vec2::new(d[0], d[1]).normalize();
                        let mut cand = world_pos
                            + Vec3::new(dir.x * step * ring as f32, 0.0, dir.y * step * ring as f32);
                        if op.place_on_ground
                            && let Some(hit) = raycast_down_excluding(
                                self.scene.map(),
                                Vec3::new(cand.x, (cand.y + 10.0).max(1000.0), cand.z),
                                target_uid,
                                self.spatial,
                            )
                        {
                            cand.y = hit.point.y + bottom_offset + op.place_offset.y;
                        }
                        if !overlaps_any(cand) {
                            world_pos = cand;
                            break 'outer;
                        }
                    }
                }
            }
        }

        let parent_world = self
            .scene
            .map()
            .parent_uid_of(target_uid)
            .map(|p| world_trs(self.scene.map(), p))
            .unwrap_or_default();
        let mut safe_parent_scale = parent_world.scale;
        for i in 0..3 {
            if safe_parent_scale[i].abs() < 1e-6 {
                safe_parent_scale[i] = 1.0;
            }
        }
        let inv_parent_rot = parent_world.rotation.inverse();
        let local_pos =
            round_vec3((inv_parent_rot * (world_pos - parent_world.position)) / safe_parent_scale);

        let node = self
            .scene
            .map_mut()
            .find_by_uid_mut(target_uid)
            .ok_or_else(|| Failure::new("node not found"))?;
        let transform = ensure_transform_mut(node);
        store_vec3(transform, "position", local_pos, Vec3::ZERO);
        if update_rotation {
            let local_rot = (inv_parent_rot * world_rot).normalize();
            store_vec3(
                transform,
                "rotation",
                round_vec3(quat_to_euler_deg(local_rot)),
                Vec3::ZERO,
            );
        }
        Ok(())
    }

    fn touched_state(&self) -> Vec<JsonValue> {
        self.touched
            .iter()
            .filter_map(|&uid| self.scene.map().find_by_uid(uid))
            .map(|node| self.scene.node_to_json(node, true))
            .collect()
    }

    fn deleted_uids(&self) -> Vec<u64> {
        self.deleted
            .iter()
            .copied()
            .filter(|&uid| self.scene.map().find_by_uid(uid).is_none())
            .collect()
    }
}

fn operation_error(kind_name: Option<&str>, index: usize, failure: Failure) -> SceneToolError {
    let where_str = match kind_name {
        Some(k) if !k.is_empty() => format!("operations[{index}] ({k})"),
        _ => format!("operations[{index}]"),
    };
    SceneToolError {
        kind: SceneToolErrorKind::Failed,
        message: format!("{where_str}: {}", failure.message),
        suggestion: failure.suggestion,
        operation: Some(index),
        applied: Some(0),
        errors: Vec::new(),
    }
}

/// `apply_scene_operations`: validates and applies an atomic batch of scene edits as
/// one per-client-tagged undo step (with `dry_run` preview, `return_state`, aliases,
/// and rollback on any failure).
pub fn apply_scene_operations(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(obj) = args.as_object() else {
        return Err(SceneToolError::invalid_arg("arguments must be an object"));
    };
    if let Err(f) = check_keys(
        obj,
        &["operations", "select", "dry_run", "return_state"],
        "the arguments",
    ) {
        return Err(SceneToolError::with_suggestion(f.message, f.suggestion));
    }
    if ctx.project_root.is_none() {
        return Err(SceneToolError::new("no project is open"));
    }
    let Some(list) = obj.get("operations").and_then(JsonValue::as_array) else {
        return Err(SceneToolError::invalid_arg(
            "\"operations\" must be an array of operations",
        ));
    };
    if list.is_empty() {
        return Err(SceneToolError::invalid_arg(
            "\"operations\" is empty: nothing to do",
        ));
    }
    if list.len() > MAX_SCENE_OPERATIONS {
        return Err(SceneToolError::invalid_arg(format!(
            "too many operations ({}); send at most {MAX_SCENE_OPERATIONS} per batch",
            list.len()
        )));
    }
    let dry_run = optional_bool(obj, "dry_run", false)?;
    let return_state = optional_bool(obj, "return_state", true)?;

    let schema = effective_schema(ctx.schema, ctx.project_root);

    // 1. Validate every operation up-front without touching the map.
    let mut operations: Vec<Option<ParsedOperation>> = Vec::with_capacity(list.len());
    let mut aliases = BTreeSet::new();
    let mut alias_owner = BTreeMap::new();
    let mut errors: Vec<JsonValue> = Vec::new();
    let mut first_error: Option<SceneToolError> = None;

    for (i, item) in list.iter().enumerate() {
        let mut parsed = parse_operation(
            item,
            i,
            &schema,
            ctx.project_root,
            &mut aliases,
            &mut alias_owner,
        );
        if let Ok(ref op) = parsed
            && dry_run
        {
            let exists_res = check_ref_exists(ctx.scene, &op.node, "node")
                .and_then(|_| check_ref_exists(ctx.scene, &op.parent, "parent"))
                .and_then(|_| check_ref_exists(ctx.scene, &op.new_parent, "new_parent"))
                .and_then(|_| check_ref_exists(ctx.scene, &op.place_on_node, "on"))
                .and_then(|_| check_ref_exists(ctx.scene, &op.face_node, "face"));
            if let Err(f) = exists_res {
                parsed = Err((Some(op.kind_name.clone()), f));
            }
        }
        match parsed {
            Ok(op) => operations.push(Some(op)),
            Err((kind_name, failure)) => {
                // Publish a usable alias even on a broken creation op so later ops
                // don't cascade into "alias not defined".
                if let Some(op_obj) = item.as_object()
                    && let Some(k) = op_obj.get("op").and_then(JsonValue::as_str)
                    && matches!(
                        k,
                        "create" | "create_node" | "instantiate_prefab" | "duplicate_node" | "duplicate"
                    )
                {
                    let _ = define_alias(op_obj, i, &mut aliases, &mut alias_owner);
                }
                let err = operation_error(kind_name.as_deref(), i, failure);
                let mut entry = err.to_json();
                entry["op"] = json!(i);
                entry["index"] = json!(i);
                errors.push(entry);
                if first_error.is_none() {
                    first_error = Some(err);
                }
                operations.push(None);
            }
        }
    }

    let mut select_ref = JsonValue::Null;
    let mut select_failure: Option<Failure> = None;
    if !is_absent(obj, "select") {
        let sel = &obj["select"];
        if let Err(f) = check_ref(sel, "select", &aliases) {
            select_failure = Some(f);
        } else if dry_run {
            if let Err(f) = check_ref_exists(ctx.scene, sel, "select") {
                select_failure = Some(f);
            } else {
                select_ref = sel.clone();
            }
        } else {
            select_ref = sel.clone();
        }
    }
    if let Some(ref f) = select_failure {
        let err = SceneToolError::with_suggestion(format!("select: {}", f.message), f.suggestion.clone());
        let mut entry = err.to_json();
        entry["op"] = json!(-1);
        entry["index"] = json!(-1);
        errors.push(entry);
    }

    if dry_run {
        let mut created = Vec::new();
        for (i, slot) in operations.iter().enumerate() {
            let Some(op) = slot else {
                continue;
            };
            if !matches!(
                op.kind,
                OpKind::Create | OpKind::InstantiatePrefab | OpKind::DuplicateNode
            ) {
                continue;
            }
            let mut entry = json!({
                "op": i,
                "uid": "<pending>",
                "path": "<pending>",
            });
            if !op.id.is_empty() {
                entry["alias"] = JsonValue::String(op.id.clone());
            }
            created.push(entry);
        }
        return Ok(json!({
            "dry_run": true,
            "valid": errors.is_empty(),
            "applied": 0,
            "would_apply": list.len(),
            "created": created,
            "warnings": [],
            "errors": errors,
        }));
    }

    if first_error.is_some() || select_failure.is_some() {
        let mut err = match first_error {
            Some(e) => e,
            None => {
                let f = select_failure.expect("checked some");
                SceneToolError::with_suggestion(format!("select: {}", f.message), f.suggestion)
            }
        };
        err.errors = errors;
        return Err(err);
    }

    // 2. Apply atomically against a snapshot so any runtime failure rolls back completely.
    ctx.scene.commit_edit();
    let snapshot = ctx.scene.map().clone();

    let mut executor = BatchExecutor::new(ctx.scene, &schema, ctx.spatial);
    let mut selected_uid: u64 = 0;
    let mut failed: Option<SceneToolError> = None;

    for slot in &operations {
        let op = slot.as_ref().expect("validated");
        if let Err(failure) = executor.apply(op) {
            failed = Some(operation_error(Some(&op.kind_name), op.index, failure));
            break;
        }
    }
    if failed.is_none() && !select_ref.is_null() {
        match executor.resolve(&select_ref) {
            Ok(uid) => selected_uid = uid,
            Err(f) => {
                let mut err = SceneToolError::with_suggestion(
                    format!("select: {}", f.message),
                    f.suggestion,
                );
                err.applied = Some(0);
                failed = Some(err);
            }
        }
    }

    if let Some(err) = failed {
        *ctx.scene.map_mut() = snapshot;
        ctx.scene.commit_edit();
        return Err(err);
    }

    let touched_state = if return_state {
        Some(executor.touched_state())
    } else {
        None
    };
    let deleted = if return_state {
        Some(executor.deleted_uids())
    } else {
        None
    };
    let created = executor.created;
    let warnings = executor.warnings;

    // 3. Record ONE per-client-tagged undo step for the entire batch.
    ctx.scene.with_edit_source(ctx.client_id, |scene| {
        scene.mark_changed("Apply scene operations", false);
    });
    ctx.scene.notify_hierarchy_changed();

    if selected_uid != 0 {
        ctx.scene.select(Some(selected_uid));
    } else if ctx.scene.selected_uid() != 0 && ctx.scene.selected_node().is_none() {
        ctx.scene.select(None);
    }

    let mut result = json!({
        "applied": list.len(),
        "created": created,
        "warnings": warnings,
    });
    if let (Some(nodes), Some(del)) = (touched_state, deleted) {
        result["nodes"] = JsonValue::Array(nodes);
        result["deleted"] = json!(del);
    }
    if selected_uid != 0 {
        result["selected"] = json!(ctx.scene.selected_uid());
    }
    Ok(result)
}

// ============================================================ 6. select_node ===

/// `select_node`: selects a node in the editor without mutating the map or undo stack.
pub fn select_node(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(obj) = args.as_object() else {
        return Err(SceneToolError::invalid_arg(
            "missing \"node\": {\"uid\": n} or {\"path\": \"Root/Child\"}",
        ));
    };
    if !obj.contains_key("node") {
        return Err(SceneToolError::invalid_arg(
            "missing \"node\": {\"uid\": n} or {\"path\": \"Root/Child\"}",
        ));
    }
    if let Err(f) = check_keys(obj, &["node"], "the arguments") {
        return Err(SceneToolError::with_suggestion(f.message, f.suggestion));
    }

    let uid = resolve_node_ref(ctx.scene, &obj["node"])?;
    ctx.scene.select(Some(uid));
    let node = ctx
        .scene
        .map()
        .find_by_uid(uid)
        .ok_or_else(|| SceneToolError::not_found(format!("node uid {uid} not found"), None))?;
    Ok(json!({
        "selected": ctx.scene.node_to_json(node, false),
    }))
}

// =============================================================== 7. save_map ===

/// `save_map`: saves the open map to disk and verifies byte-for-byte readback.
pub fn save_map(
    _args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(root) = ctx.project_root else {
        return Err(SceneToolError::new("no project is open"));
    };
    if ctx.scene.map_path().is_empty() {
        return Err(SceneToolError::new(
            "the open map has no file yet; it cannot be saved from here",
        ));
    }
    let map_path = ctx.scene.map_path().to_owned();
    ctx.scene
        .save_map(root)
        .map_err(|e| SceneToolError::new(format!("could not save {map_path}: {e}")))?;

    if ctx.scene.is_dirty() {
        return Err(SceneToolError::new(format!(
            "saved {map_path} but the map is still marked unsaved; save again from the editor and check the console"
        )));
    }
    let abs = resolve_res_path(root, &map_path)
        .ok_or_else(|| SceneToolError::new(format!("invalid map path: {map_path}")))?;
    let on_disk = fs::read_to_string(&abs).map_err(|_| {
        SceneToolError::new(format!(
            "saved {map_path} but the file on disk could not be read back"
        ))
    })?;
    let expected = ctx.scene.map().save_to_string();
    if on_disk != expected {
        return Err(SceneToolError::new(format!(
            "saved {map_path} but the file on disk does not match the open map; another program may have changed it"
        )));
    }

    Ok(json!({
        "path": map_path,
        "verified": true,
        "bytes": on_disk.len(),
    }))
}

// =========================================================== 8 & 9. undo/redo ===

/// `undo`: undoes the last edit (default), `steps` edits, or an agent's contiguous
/// session when `revert_session: true` / `scope: "client"` is requested.
pub fn undo(args: &JsonValue, ctx: &mut SceneToolContext<'_>) -> Result<JsonValue, SceneToolError> {
    let empty = JsonMap::new();
    let obj = match args {
        JsonValue::Object(m) => m,
        JsonValue::Null => &empty,
        _ => return Err(SceneToolError::invalid_arg("arguments must be an object")),
    };

    let revert_session = optional_bool(obj, "revert_session", false)?
        || optional_string(obj, "scope")?.as_deref() == Some("client");

    if revert_session {
        let explicit_client = optional_string(obj, "client")?;
        let target = explicit_client
            .as_deref()
            .filter(|s| !s.is_empty())
            .or((!ctx.client_id.is_empty()).then_some(ctx.client_id));
        let res = ctx.scene.revert_client_session(target);
        if !res.ok {
            return Err(SceneToolError::new(
                res.error
                    .unwrap_or_else(|| "could not revert client session".to_owned()),
            ));
        }
        return Ok(json!({
            "undone": res.steps_reverted > 0,
            "steps_reverted": res.steps_reverted,
            "client": res.client,
            "can_undo": ctx.scene.can_undo(),
            "can_redo": ctx.scene.can_redo(),
        }));
    }

    if let Some(steps_val) = obj.get("steps").filter(|v| !v.is_null()) {
        let Some(steps) = steps_val.as_i64() else {
            return Err(SceneToolError::invalid_arg(
                "\"steps\" must be a positive integer",
            ));
        };
        if steps < 1 {
            return Err(SceneToolError::invalid_arg(
                "\"steps\" must be a positive integer",
            ));
        }
        let mut count = 0usize;
        for _ in 0..steps {
            if ctx.scene.undo().is_some() {
                count += 1;
            } else {
                break;
            }
        }
        return Ok(json!({
            "undone": count > 0,
            "steps_undone": count,
            "can_undo": ctx.scene.can_undo(),
            "can_redo": ctx.scene.can_redo(),
        }));
    }

    let undone = ctx.scene.undo().is_some();
    Ok(json!({
        "undone": undone,
        "can_undo": ctx.scene.can_undo(),
        "can_redo": ctx.scene.can_redo(),
    }))
}

/// `redo`: redoes the last undone edit (or up to `steps` edits when `steps` is supplied).
pub fn redo(args: &JsonValue, ctx: &mut SceneToolContext<'_>) -> Result<JsonValue, SceneToolError> {
    let empty = JsonMap::new();
    let obj = match args {
        JsonValue::Object(m) => m,
        JsonValue::Null => &empty,
        _ => return Err(SceneToolError::invalid_arg("arguments must be an object")),
    };

    if let Some(steps_val) = obj.get("steps").filter(|v| !v.is_null()) {
        let Some(steps) = steps_val.as_i64() else {
            return Err(SceneToolError::invalid_arg(
                "\"steps\" must be a positive integer",
            ));
        };
        if steps < 1 {
            return Err(SceneToolError::invalid_arg(
                "\"steps\" must be a positive integer",
            ));
        }
        let mut count = 0usize;
        for _ in 0..steps {
            if ctx.scene.redo().is_some() {
                count += 1;
            } else {
                break;
            }
        }
        return Ok(json!({
            "redone": count > 0,
            "steps_redone": count,
            "can_undo": ctx.scene.can_undo(),
            "can_redo": ctx.scene.can_redo(),
        }));
    }

    let redone = ctx.scene.redo().is_some();
    Ok(json!({
        "redone": redone,
        "can_undo": ctx.scene.can_undo(),
        "can_redo": ctx.scene.can_redo(),
    }))
}

// ================================================ 10. create_or_update_asset ===

fn inspect_data_asset_json(
    asset: &DataAsset,
    res_path: &str,
    schema: &SchemaRegistry,
) -> JsonValue {
    let mut properties = JsonMap::new();
    for prop in &asset.properties {
        properties.insert(prop.key.clone(), mtext_value_to_json(&prop.value));
    }
    let mut out = json!({
        "path": res_path,
        "type": asset.asset_type,
        "properties": properties,
    });
    if let Some(info) = schema.find_asset_type(&asset.asset_type) {
        let fields: Vec<JsonValue> = info
            .fields
            .iter()
            .map(|f| {
                json!({
                    "name": f.name,
                    "type": f.field_type.as_str(),
                    "default": f.default,
                    "tooltip": f.tooltip,
                    "set": asset.properties.has(&f.name),
                })
            })
            .collect();
        out["fields"] = JsonValue::Array(fields);
    } else {
        out["registered"] = JsonValue::Bool(false);
    }
    out
}

/// `create_or_update_asset`: creates or updates a `.masset` file with schema validation,
/// `create_only`, `dry_run` diff preview, atomic save, asset selection, and readback verification.
pub fn create_or_update_asset(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(root) = ctx.project_root else {
        return Err(SceneToolError::new("no project is open"));
    };
    let Some(obj) = args.as_object() else {
        return Err(SceneToolError::invalid_arg("arguments must be an object"));
    };
    let Some(res_path) = obj.get("path").and_then(JsonValue::as_str) else {
        return Err(SceneToolError::invalid_arg(
            "path is required and must be a string",
        ));
    };
    if !res_path.starts_with(RES_PREFIX) {
        return Err(SceneToolError::invalid_arg(format!(
            "path must start with \"res://\": {res_path}"
        )));
    }
    let rel = &res_path[RES_PREFIX.len()..];
    if Path::new(rel).extension().and_then(|e| e.to_str()) != Some("masset") {
        return Err(SceneToolError::invalid_arg(format!(
            "path must end with {ASSET_EXTENSION}: {res_path}"
        )));
    }
    let Some(file) = resolve_res_path(root, res_path) else {
        return Err(SceneToolError::invalid_arg(format!(
            "path escapes the project root: {res_path}"
        )));
    };
    let Some(fields_obj) = obj.get("fields").and_then(JsonValue::as_object) else {
        return Err(SceneToolError::invalid_arg(
            "fields is required and must be an object",
        ));
    };
    let create_only = optional_bool(obj, "create_only", false)?;
    let dry_run = optional_bool(obj, "dry_run", false)?;
    let wanted_type = optional_string(obj, "type")?.unwrap_or_default();

    let schema = effective_schema(ctx.schema, ctx.project_root);
    let known_types: Vec<String> = schema
        .asset_types()
        .into_iter()
        .map(|a| a.name.clone())
        .collect();

    let exists = file.exists();
    let (mut asset, info): (DataAsset, &AssetTypeSchema) = if exists {
        if create_only {
            return Err(SceneToolError::new(format!(
                "asset already exists: {res_path}"
            )));
        }
        let loaded = DataAsset::load_from_file(&file, res_path)
            .map_err(|_| SceneToolError::new(format!("could not load asset: {res_path}")))?;
        if !wanted_type.is_empty() && wanted_type != loaded.asset_type {
            return Err(SceneToolError::new(format!(
                "asset {res_path} has type '{}', not '{wanted_type}'",
                loaded.asset_type
            )));
        }
        let Some(info) = schema.find_asset_type(&loaded.asset_type) else {
            let best = closest(&loaded.asset_type, &known_types);
            let hint = did_you_mean(best.as_deref());
            return Err(SceneToolError::with_suggestion(
                format!("asset type '{}' is not registered{hint}", loaded.asset_type),
                best,
            ));
        };
        (loaded, info)
    } else {
        if wanted_type.is_empty() {
            return Err(SceneToolError::invalid_arg(
                "type is required when creating a new asset",
            ));
        }
        let found = schema.find_asset_type(&wanted_type).or_else(|| {
            let lower = wanted_type.to_ascii_lowercase();
            schema
                .asset_types()
                .into_iter()
                .find(|a| a.name.to_ascii_lowercase() == lower)
        });
        let Some(info) = found else {
            let best = closest(&wanted_type, &known_types);
            let hint = did_you_mean(best.as_deref());
            return Err(SceneToolError::with_suggestion(
                format!("unknown asset type '{wanted_type}'{hint}"),
                best,
            ));
        };
        let mut fresh = DataAsset::new(&info.name, res_path);
        for field in &info.fields {
            fresh
                .properties
                .set(&field.name, field_default_value(field));
        }
        (fresh, info)
    };

    let mut existing_props = JsonMap::new();
    if exists {
        for prop in &asset.properties {
            existing_props.insert(prop.key.clone(), mtext_value_to_json(&prop.value));
        }
    }

    let field_names: Vec<String> = info.fields.iter().map(|f| f.name.clone()).collect();
    let mut before_fields = JsonMap::new();
    let mut after_fields = JsonMap::new();
    let mut diff_changes = Vec::new();
    let mut written = Vec::new();

    for (key, val_json) in fields_obj {
        let Some(field) = info.find_field(key) else {
            let best = closest(key, &field_names);
            let hint = did_you_mean(best.as_deref());
            return Err(SceneToolError::with_suggestion(
                format!("unknown field '{key}' for asset type '{}'{hint}", asset.asset_type),
                best,
            ));
        };
        let prev_val = existing_props
            .get(&field.name)
            .cloned()
            .unwrap_or(JsonValue::Null);
        let coerced = json_to_property_value(field, val_json, ctx.project_root)?;
        before_fields.insert(field.name.clone(), prev_val.clone());
        after_fields.insert(field.name.clone(), val_json.clone());
        diff_changes.push(json!({
            "field": field.name,
            "before": prev_val,
            "after": val_json,
        }));
        asset.properties.set(&field.name, coerced);
        written.push(field.name.clone());
    }

    if dry_run {
        return Ok(json!({
            "dry_run": true,
            "path": res_path,
            "type": asset.asset_type,
            "created": !exists,
            "fields_written": written,
            "before": before_fields,
            "after": after_fields,
            "changes": diff_changes,
        }));
    }

    if let Some(parent) = file.parent() {
        let _ = fs::create_dir_all(parent);
    }
    asset
        .save(&file)
        .map_err(|_| SceneToolError::new(format!("could not save asset: {res_path}")))?;

    ctx.scene.select_asset(res_path);

    let reloaded = DataAsset::load_from_file(&file, res_path).map_err(|e| {
        SceneToolError::new(format!("saved {res_path} but it does not load again: {e}"))
    })?;
    let stored = inspect_data_asset_json(&reloaded, res_path, &schema);

    Ok(json!({
        "path": res_path,
        "type": asset.asset_type,
        "created": !exists,
        "fields_written": written,
        "stored": stored,
    }))
}

// =================================================== 11. wire_event_callback ===

#[derive(Debug, Clone, PartialEq)]
struct EventCall {
    target_path: String,
    component: String,
    method: String,
    argument: Value,
}

impl EventCall {
    fn from_value(val: &Value) -> Vec<Self> {
        let Value::Array(items) = val else {
            return Vec::new();
        };
        let mut out = Vec::new();
        for item in items {
            let Value::Array(parts) = item else {
                continue;
            };
            if parts.len() < 3 || parts.len() > 4 {
                continue;
            }
            let target_path = match &parts[0] {
                Value::NodePath(p) | Value::String(p) => p.clone(),
                _ => continue,
            };
            let Some(component) = parts[1].as_str() else {
                continue;
            };
            let Some(method) = parts[2].as_str() else {
                continue;
            };
            let argument = parts.get(3).cloned().unwrap_or(Value::Nil);
            out.push(Self {
                target_path,
                component: component.to_owned(),
                method: method.to_owned(),
                argument,
            });
        }
        out
    }

    fn to_value(&self) -> Value {
        let mut parts = vec![
            Value::NodePath(self.target_path.clone()),
            Value::String(self.component.clone()),
            Value::String(self.method.clone()),
        ];
        if !self.argument.is_nil() {
            parts.push(self.argument.clone());
        }
        Value::Array(parts)
    }

    fn to_json(&self) -> JsonValue {
        let mut out = json!({
            "target_path": self.target_path,
            "component": self.component,
            "method": self.method,
        });
        if !self.argument.is_nil() {
            out["argument"] = mtext_value_to_json(&self.argument);
        }
        out
    }
}

/// Extracts the single event-callable argument type from a `MethodSchema::signature`
/// (e.g. `"void Open()"` -> `""`, `"void TakeDamage(float)"` -> `"float"`).
fn extract_event_method_arg(signature: &str) -> Option<&'static str> {
    let open = signature.find('(')?;
    let close = signature.rfind(')')?;
    if close < open {
        return None;
    }
    let inner = signature[open + 1..close].trim();
    if inner.is_empty() || inner == "void" {
        return Some("");
    }
    if inner.contains(',') {
        return None;
    }
    let first_token = inner.split_whitespace().next().unwrap_or("");
    match first_token {
        "bool" => Some("bool"),
        "int" | "int32_t" | "int64_t" => Some("int"),
        "float" | "double" => Some("float"),
        "string" | "std::string" | "const" => {
            if inner.contains("string") {
                Some("string")
            } else {
                None
            }
        }
        _ => None,
    }
}

fn convert_event_argument(arg_json: &JsonValue, expected_arg: &str) -> Result<Value, String> {
    if expected_arg.is_empty() {
        if !arg_json.is_null() {
            return Err("method takes no argument, but an argument was provided".to_owned());
        }
        return Ok(Value::Nil);
    }
    if arg_json.is_null() {
        return Err(format!("method requires a '{expected_arg}' argument"));
    }
    match expected_arg {
        "bool" => arg_json
            .as_bool()
            .map(Value::Bool)
            .ok_or_else(|| "argument must be a boolean".to_owned()),
        "int" => arg_json
            .as_i64()
            .map(Value::Int)
            .ok_or_else(|| "argument must be an integer".to_owned()),
        "float" => {
            let Some(v) = arg_json.as_f64() else {
                return Err("argument must be a number".to_owned());
            };
            if !v.is_finite() {
                return Err("argument must be finite".to_owned());
            }
            Ok(Value::Float(v))
        }
        "string" => arg_json
            .as_str()
            .map(|s| Value::String(s.to_owned()))
            .ok_or_else(|| "argument must be a string".to_owned()),
        other => Err(format!("unsupported method argument type '{other}'")),
    }
}

/// `wire_event_callback`: adds, replaces, removes, or clears a validated callback
/// on an `Event` component field, recording a per-client-tagged undo step.
pub fn wire_event_callback(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(obj) = args.as_object() else {
        return Err(SceneToolError::invalid_arg("arguments must be an object"));
    };
    if ctx.project_root.is_none() {
        return Err(SceneToolError::new("no map is open"));
    }
    let Some(source_node_ref) = obj.get("source_node") else {
        return Err(SceneToolError::invalid_arg("source_node is required"));
    };
    let Some(src_comp_name) = obj.get("source_component").and_then(JsonValue::as_str) else {
        return Err(SceneToolError::invalid_arg(
            "source_component is required and must be a string",
        ));
    };
    let Some(event_field) = obj.get("event_field").and_then(JsonValue::as_str) else {
        return Err(SceneToolError::invalid_arg(
            "event_field is required and must be a string",
        ));
    };

    let source_uid = resolve_node_ref(ctx.scene, source_node_ref)?;
    let source_full_path = ctx
        .scene
        .map()
        .full_path_of(source_uid)
        .unwrap_or_default();

    let action = obj
        .get("action")
        .and_then(JsonValue::as_str)
        .unwrap_or("add");
    if !matches!(action, "add" | "remove" | "replace" | "clear") {
        return Err(SceneToolError::invalid_arg(format!(
            "unknown action '{action}'; expected add, remove, replace, or clear"
        )));
    }

    let (src_comp_idx, mut calls) = {
        let source_node = ctx
            .scene
            .map()
            .find_by_uid(source_uid)
            .ok_or_else(|| SceneToolError::not_found("source node not found", None))?;
        let Some(pos) = source_node
            .components
            .iter()
            .position(|c| c.type_name == src_comp_name)
        else {
            let have: Vec<String> = source_node
                .components
                .iter()
                .map(|c| c.type_name.clone())
                .collect();
            let sug = closest(src_comp_name, &have);
            let hint = did_you_mean(sug.as_deref());
            return Err(SceneToolError::not_found(
                format!("source node '{source_full_path}' has no component '{src_comp_name}'{hint}"),
                sug,
            ));
        };
        let existing = source_node.components[pos]
            .properties
            .get(event_field)
            .map(EventCall::from_value)
            .unwrap_or_default();
        (pos, existing)
    };

    let schema = effective_schema(ctx.schema, ctx.project_root);
    let Some(src_info) = schema.find_component(src_comp_name) else {
        return Err(SceneToolError::new(format!(
            "component '{src_comp_name}' is not registered in TypeRegistry"
        )));
    };
    let event_fields: Vec<String> = src_info
        .fields
        .iter()
        .filter(|f| f.field_type == FieldType::Event)
        .map(|f| f.name.clone())
        .collect();
    let Some(field_desc) = src_info.find_field(event_field) else {
        let sug = closest(event_field, &event_fields);
        let hint = did_you_mean(sug.as_deref());
        return Err(SceneToolError::not_found(
            format!("component '{src_comp_name}' has no field '{event_field}'{hint}"),
            sug,
        ));
    };
    if field_desc.field_type != FieldType::Event {
        return Err(SceneToolError::invalid_arg(format!(
            "field '{src_comp_name}.{event_field}' is not an Event field"
        )));
    }

    if action == "clear" {
        ctx.scene.commit_edit();
        if let Some(node) = ctx.scene.map_mut().find_by_uid_mut(source_uid) {
            node.components[src_comp_idx].properties.remove(event_field);
        }
        ctx.scene.with_edit_source(ctx.client_id, |s| {
            s.mark_changed("Clear event callbacks", false);
        });
        return Ok(json!({
            "source_node": source_full_path,
            "source_component": src_comp_name,
            "event_field": event_field,
            "action": "clear",
            "callbacks": [],
        }));
    }

    let Some(target_node_ref) = obj.get("target_node") else {
        return Err(SceneToolError::invalid_arg(format!(
            "target_node is required for action '{action}'"
        )));
    };
    let Some(tgt_comp) = obj.get("target_component").and_then(JsonValue::as_str) else {
        return Err(SceneToolError::invalid_arg(
            "target_component is required and must be a string",
        ));
    };
    let Some(method_name) = obj.get("method").and_then(JsonValue::as_str) else {
        return Err(SceneToolError::invalid_arg(
            "method is required and must be a string",
        ));
    };

    let target_uid = resolve_node_ref(ctx.scene, target_node_ref)?;
    let target_full_path = ctx
        .scene
        .map()
        .full_path_of(target_uid)
        .unwrap_or_default();
    let target_node_path = ctx
        .scene
        .map()
        .path_of(target_uid)
        .unwrap_or_else(|| ".".to_owned());
    let arg_json = obj.get("argument").unwrap_or(&JsonValue::Null);

    let mut candidate_arg_types: Vec<&str> = Vec::new();
    if tgt_comp == "GameObject" {
        if method_name != "SetActive" {
            return Err(SceneToolError::with_suggestion(
                format!(
                    "GameObject only exposes callable method 'SetActive' (got '{method_name}')"
                ),
                Some("SetActive".to_owned()),
            ));
        }
        candidate_arg_types.push("bool");
    } else {
        let target_node = ctx
            .scene
            .map()
            .find_by_uid(target_uid)
            .ok_or_else(|| SceneToolError::not_found("target node not found", None))?;
        if target_node.find_component(tgt_comp).is_none() {
            let mut have = vec!["GameObject".to_owned()];
            have.extend(target_node.components.iter().map(|c| c.type_name.clone()));
            let sug = closest(tgt_comp, &have);
            let hint = did_you_mean(sug.as_deref());
            return Err(SceneToolError::not_found(
                format!("target node '{target_full_path}' has no component '{tgt_comp}'{hint}"),
                sug,
            ));
        }
        let Some(tgt_info) = schema.find_component(tgt_comp) else {
            return Err(SceneToolError::new(format!(
                "target component '{tgt_comp}' is not registered in TypeRegistry"
            )));
        };
        let mut method_names = Vec::new();
        for m in &tgt_info.methods {
            method_names.push(m.name.clone());
            if m.name == method_name
                && let Some(arg_ty) = extract_event_method_arg(&m.signature)
            {
                candidate_arg_types.push(arg_ty);
            }
        }
        if candidate_arg_types.is_empty() {
            let sug = closest(method_name, &method_names);
            let hint = did_you_mean(sug.as_deref());
            return Err(SceneToolError::not_found(
                format!(
                    "component '{tgt_comp}' has no reflected callable method '{method_name}'{hint}"
                ),
                sug,
            ));
        }
    }

    let mut converted_arg = None;
    let mut last_arg_err = String::new();
    for expected in candidate_arg_types {
        match convert_event_argument(arg_json, expected) {
            Ok(v) => {
                converted_arg = Some(v);
                break;
            }
            Err(e) => last_arg_err = e,
        }
    }
    let Some(converted_arg) = converted_arg else {
        return Err(SceneToolError::invalid_arg(format!(
            "incompatible argument for '{tgt_comp}.{method_name}': {last_arg_err}"
        )));
    };

    let new_call = EventCall {
        target_path: target_node_path,
        component: tgt_comp.to_owned(),
        method: method_name.to_owned(),
        argument: converted_arg,
    };

    match action {
        "replace" => {
            calls.clear();
            calls.push(new_call);
        }
        "add" => {
            calls.push(new_call);
        }
        "remove" => {
            let before = calls.len();
            calls.retain(|c| {
                !(c.target_path == new_call.target_path
                    && c.component == new_call.component
                    && c.method == new_call.method
                    && (arg_json.is_null() || c.argument == new_call.argument))
            });
            if calls.len() == before {
                return Err(SceneToolError::not_found(
                    "no matching callback found to remove",
                    None,
                ));
            }
        }
        _ => unreachable!(),
    }

    ctx.scene.commit_edit();
    if let Some(node) = ctx.scene.map_mut().find_by_uid_mut(source_uid) {
        if calls.is_empty() {
            node.components[src_comp_idx].properties.remove(event_field);
        } else {
            let arr = Value::Array(calls.iter().map(EventCall::to_value).collect());
            node.components[src_comp_idx]
                .properties
                .set(event_field, arr);
        }
    }
    ctx.scene.with_edit_source(ctx.client_id, |s| {
        s.mark_changed("Wire event callback", false);
    });

    let cb_list: Vec<JsonValue> = calls.iter().map(EventCall::to_json).collect();
    Ok(json!({
        "source_node": source_full_path,
        "source_component": src_comp_name,
        "event_field": event_field,
        "action": action,
        "callbacks": cb_list,
    }))
}

// ================================================ 12. create_prefab_from_node ===

fn populate_spec_node(
    spec_val: &JsonValue,
    map: &mut Map,
    node_uid: u64,
    schema: &SchemaRegistry,
    project_root: Option<&Path>,
) -> Result<(), SceneToolError> {
    let Some(spec) = spec_val.as_object() else {
        return Err(SceneToolError::invalid_arg("spec node must be an object"));
    };

    if let Some(tag_val) = spec.get("tag") {
        let Some(tag) = tag_val.as_str() else {
            return Err(SceneToolError::invalid_arg("tag must be a string"));
        };
        if let Some(n) = map.find_by_uid_mut(node_uid) {
            n.tag = tag.to_owned();
        }
    }
    if let Some(layer_val) = spec.get("layer") {
        let Some(layer) = layer_val.as_i64() else {
            return Err(SceneToolError::invalid_arg("layer must be an integer"));
        };
        if !(0..32).contains(&layer) {
            return Err(SceneToolError::invalid_arg("layer must be in 0..31"));
        }
        if let Some(n) = map.find_by_uid_mut(node_uid) {
            n.layer = layer as i32;
        }
    }
    if let Some(active_val) = spec.get("active") {
        let Some(active) = active_val.as_bool() else {
            return Err(SceneToolError::invalid_arg("active must be a boolean"));
        };
        if let Some(n) = map.find_by_uid_mut(node_uid) {
            n.active = active;
        }
    }

    if let Some(comps_val) = spec.get("components") {
        let Some(comps) = comps_val.as_array() else {
            return Err(SceneToolError::invalid_arg("components must be an array"));
        };
        let mut built_comps = Vec::with_capacity(comps.len());
        for cjson in comps {
            let Some(cobj) = cjson.as_object() else {
                return Err(SceneToolError::invalid_arg(
                    "each component requires a string 'type'",
                ));
            };
            let Some(type_name) = cobj.get("type").and_then(JsonValue::as_str) else {
                return Err(SceneToolError::invalid_arg(
                    "each component requires a string 'type'",
                ));
            };
            let Some(info) = schema.find_component(type_name) else {
                let names: Vec<String> = schema
                    .components()
                    .into_iter()
                    .map(|c| c.name.clone())
                    .collect();
                let sug = closest(type_name, &names);
                let hint = did_you_mean(sug.as_deref());
                return Err(SceneToolError::with_suggestion(
                    format!("unknown component type '{type_name}'{hint}"),
                    sug,
                ));
            };
            let mut comp = ComponentData::new(type_name);
            if let Some(props_val) = cobj.get("props") {
                let Some(props) = props_val.as_object() else {
                    return Err(SceneToolError::invalid_arg(format!(
                        "props for '{type_name}' must be an object"
                    )));
                };
                let field_names: Vec<String> =
                    info.fields.iter().map(|f| f.name.clone()).collect();
                for (k, v) in props {
                    let Some(fdesc) = info.find_field(k) else {
                        let sug = closest(k, &field_names);
                        let hint = did_you_mean(sug.as_deref());
                        return Err(SceneToolError::with_suggestion(
                            format!("component '{type_name}' has no field '{k}'{hint}"),
                            sug,
                        ));
                    };
                    let val = json_to_property_value(fdesc, v, project_root).map_err(|e| {
                        SceneToolError::with_suggestion(
                            format!("invalid value for '{type_name}.{k}': {}", e.message),
                            e.suggestion,
                        )
                    })?;
                    comp.properties.set(k, val);
                }
            }
            built_comps.push(comp);
        }
        if let Some(n) = map.find_by_uid_mut(node_uid) {
            n.components.extend(built_comps);
        }
    }

    if let Some(n) = map.find_by_uid_mut(node_uid)
        && n.find_component("Transform").is_none()
    {
        n.components.insert(0, ComponentData::new("Transform"));
    }

    if let Some(children_val) = spec.get("children") {
        let Some(children) = children_val.as_array() else {
            return Err(SceneToolError::invalid_arg("children must be an array"));
        };
        for child_spec in children {
            let Some(cobj) = child_spec.as_object() else {
                return Err(SceneToolError::invalid_arg(
                    "each child in spec requires a string 'name'",
                ));
            };
            let Some(raw_name) = cobj.get("name").and_then(JsonValue::as_str) else {
                return Err(SceneToolError::invalid_arg(
                    "each child in spec requires a string 'name'",
                ));
            };
            let cname = sanitize_node_name(raw_name);
            if raw_name.is_empty() || cname.is_empty() {
                return Err(SceneToolError::invalid_arg("child name cannot be empty"));
            }
            let child_uid = map
                .add_node(Some(node_uid), &cname, None)
                .ok_or_else(|| SceneToolError::new("failed to add child node to prefab"))?;
            populate_spec_node(child_spec, map, child_uid, schema, project_root)?;
        }
    }

    Ok(())
}

/// `create_prefab_from_node`: extracts a scene subtree (or builds a prefab from a
/// declarative `spec`), saves `.mprefab` atomically, and optionally replaces the
/// source node in the open map with a prefab instance as a single tagged undo step.
pub fn create_prefab_from_node(
    args: &JsonValue,
    ctx: &mut SceneToolContext<'_>,
) -> Result<JsonValue, SceneToolError> {
    let Some(root) = ctx.project_root else {
        return Err(SceneToolError::new("no project is open"));
    };
    let Some(obj) = args.as_object() else {
        return Err(SceneToolError::invalid_arg("arguments must be an object"));
    };
    let Some(raw_path) = obj.get("path").and_then(JsonValue::as_str) else {
        return Err(SceneToolError::invalid_arg(
            "path is required (e.g. \"res://prefabs/enemy.mprefab\")",
        ));
    };
    let res_path = normalize_res_path(raw_path);
    if !res_path.ends_with(PREFAB_EXTENSION) {
        return Err(SceneToolError::invalid_arg(
            "prefab path must end with .mprefab",
        ));
    }
    let Some(abs_path) = resolve_res_path(root, &res_path) else {
        return Err(SceneToolError::invalid_arg(format!(
            "prefab path '{res_path}' escapes the project root"
        )));
    };
    let overwrite = optional_bool(obj, "overwrite", false)?;
    if !overwrite && abs_path.exists() {
        return Err(SceneToolError::new(format!(
            "prefab '{res_path}' already exists (pass overwrite: true to replace)"
        )));
    }

    let has_node = !is_absent(obj, "node");
    let has_spec = !is_absent(obj, "spec");
    if has_node == has_spec {
        return Err(SceneToolError::invalid_arg(
            "provide exactly one of 'node' (extract from open map) or 'spec' (build prefab from a declarative node tree)",
        ));
    }

    let replace_with_instance = optional_bool(obj, "replace_with_instance", true)?;
    let schema = effective_schema(ctx.schema, ctx.project_root);

    let mut source_uid: Option<u64> = None;
    let prefab = if has_node {
        let uid = resolve_node_ref(ctx.scene, &obj["node"])?;
        if uid == ctx.scene.map().root().uid && replace_with_instance {
            return Err(SceneToolError::invalid_arg(
                "cannot replace the map root with a prefab instance (pass replace_with_instance: false to export the root)",
            ));
        }
        source_uid = Some(uid);
        ctx.scene
            .map()
            .extract_subtree_as_prefab(uid)
            .ok_or_else(|| SceneToolError::not_found("source node not found", None))?
    } else {
        let spec_val = &obj["spec"];
        let Some(spec_obj) = spec_val.as_object() else {
            return Err(SceneToolError::invalid_arg("spec must be an object"));
        };
        let raw_root_name = spec_obj
            .get("name")
            .and_then(JsonValue::as_str)
            .map(ToOwned::to_owned)
            .unwrap_or_else(|| {
                abs_path
                    .file_stem()
                    .and_then(|s| s.to_str())
                    .unwrap_or("Prefab")
                    .to_owned()
            });
        if raw_root_name.is_empty() {
            return Err(SceneToolError::invalid_arg(
                "prefab root name cannot be empty",
            ));
        }
        let root_name = sanitize_node_name(&raw_root_name);
        let mut built = Map::new();
        built.root_mut().name = root_name;
        let root_uid = built.root().uid;
        populate_spec_node(spec_val, &mut built, root_uid, &schema, ctx.project_root)?;
        built
    };

    if let Some(parent) = abs_path.parent() {
        fs::create_dir_all(parent).map_err(|e| {
            SceneToolError::new(format!("failed to create directory for '{res_path}': {e}"))
        })?;
    }
    prefab
        .save_prefab(&abs_path)
        .map_err(|_| SceneToolError::new(format!("failed to write prefab '{res_path}'")))?;

    let mut out = json!({
        "path": res_path,
        "absolute_path": abs_path.to_string_lossy(),
        "node_count": prefab.node_count(),
        "replaced_in_scene": false,
    });

    if let Some(src_uid) = source_uid
        && replace_with_instance
    {
        let parent_uid = ctx
            .scene
            .map()
            .parent_uid_of(src_uid)
            .ok_or_else(|| SceneToolError::new("source node has no parent"))?;
        let (sibling_index, original_name) = {
            let parent = ctx
                .scene
                .map()
                .find_by_uid(parent_uid)
                .ok_or_else(|| SceneToolError::new("parent node not found"))?;
            let idx = parent.children.iter().position(|c| c.uid == src_uid);
            let name = idx
                .map(|i| parent.children[i].name.clone())
                .unwrap_or_default();
            (idx, name)
        };

        ctx.scene.commit_edit();
        ctx.scene.map_mut().remove_node(src_uid);
        let instance_uid = ctx.scene.map_mut().add_prefab_instance(
            Some(parent_uid),
            &original_name,
            &res_path,
            &prefab,
        );
        if let (Some(inst_uid), Some(idx)) = (instance_uid, sibling_index)
            && let Some(parent) = ctx.scene.map_mut().find_by_uid_mut(parent_uid)
            && idx + 1 < parent.children.len()
            && parent.children.last().is_some_and(|c| c.uid == inst_uid)
            && let Some(owned) = parent.children.pop()
        {
            parent.children.insert(idx, owned);
        }

        ctx.scene.with_edit_source(ctx.client_id, |s| {
            s.mark_changed("Create prefab from node", false);
        });
        ctx.scene.notify_hierarchy_changed();

        if let Some(inst_uid) = instance_uid
            && let Some(inst_node) = ctx.scene.map().find_by_uid(inst_uid)
        {
            out["replaced_in_scene"] = JsonValue::Bool(true);
            out["instance_node"] = ctx.scene.node_to_json(inst_node, false);
        }
    }

    Ok(out)
}
