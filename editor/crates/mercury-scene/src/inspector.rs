// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Schema-driven node & `.masset` inspector builder, property coercion/validation,
//! and addable-component catalog driven purely by [`mercury_schema::SchemaRegistry`].
//!
//! Mirrors C++:
//! - `editor/ffi/mercury_editor_ffi.cc` (`me_get_inspector_json`,
//!   `me_get_asset_inspector_json`, `me_get_available_components_json`,
//!   `me_set_asset_prop`, `SerializeVariant`, `SerializePropertyList`, `ClassifyEntry`)
//! - `editor/rpc/tools/scene_json.cc` (`JsonToPropertyValue`)
//! - `mercury/scripting/reflection.cc` (`EmptyValueFor`)

use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::path::Path;
use std::time::UNIX_EPOCH;

use glam::{Quat, Vec2, Vec3, Vec4};
use mercury_mtext::{Color, PropertyList, Value, parse_value, write_value};
use mercury_schema::{
    ComponentSchema, FieldSchema, FieldType, SchemaRegistry, json_to_mtext_value,
    mtext_value_to_json, suggest,
};
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};
use thiserror::Error;

use crate::input_actions::resolve_res_path;
use crate::map::{ComponentData, DataAsset, EditorScene, MapNode};

fn is_false(v: &bool) -> bool {
    !*v
}

fn default_true() -> bool {
    true
}

/// Optional numeric range metadata for inspector sliders/scrubbers.
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub struct PropertyRange {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub min: Option<f64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub max: Option<f64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub step: Option<f64>,
}

/// One reflected or raw property row in the Inspector UI.
///
/// Field names and value encodings match `editor_gpui/crates/mercury-editor/src/ffi.rs::PropertyInfo`
/// and C++ `SerializeVariant`, extended with optional `prefab_overridden`, `group`, and `range`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct PropertyInfo {
    pub name: String,
    pub kind: String,
    pub value: JsonValue,
    #[serde(default)]
    pub enum_values: Vec<String>,
    #[serde(default)]
    pub asset_type: String,
    #[serde(default)]
    pub tooltip: String,
    #[serde(default)]
    pub overridden: bool,
    #[serde(default, skip_serializing_if = "is_false")]
    pub prefab_overridden: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub group: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub range: Option<PropertyRange>,
}

/// Named group of property names within a component section.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PropertyGroup {
    pub name: String,
    pub properties: Vec<String>,
}

/// One component section in [`InspectorNode`].
///
/// Matches `editor_gpui/crates/mercury-editor/src/ffi.rs::ComponentInfo` and
/// `me_get_inspector_json`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct ComponentInfo {
    pub index: usize,
    #[serde(rename = "type")]
    pub comp_type: String,
    #[serde(default)]
    pub category: String,
    #[serde(default = "default_true")]
    pub removable: bool,
    #[serde(default, skip_serializing_if = "is_false")]
    pub prefab_added: bool,
    pub properties: Vec<PropertyInfo>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub groups: Vec<PropertyGroup>,
}

/// Entry in the searchable "+ Add Component" list.
///
/// Matches `editor_gpui/crates/mercury-editor/src/ffi.rs::AvailableComponent`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct AvailableComponent {
    pub name: String,
    pub category: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub is_script: bool,
}

/// Complete Inspector snapshot for one selected scene node.
///
/// Matches `editor_gpui/crates/mercury-editor/src/ffi.rs::InspectorNode` and
/// `me_get_inspector_json`, plus prefab diff metadata and addable components.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct InspectorNode {
    pub uid: u64,
    pub name: String,
    pub path: String,
    pub tag: String,
    pub layer: i32,
    pub active: bool,
    pub is_root: bool,
    pub has_transform: bool,
    pub position: [f32; 3],
    pub rotation: [f32; 3],
    pub scale: [f32; 3],
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub prefab: String,
    #[serde(default, skip_serializing_if = "is_false")]
    pub from_prefab: bool,
    #[serde(default, skip_serializing_if = "is_false")]
    pub tag_overridden: bool,
    #[serde(default, skip_serializing_if = "is_false")]
    pub layer_overridden: bool,
    #[serde(default, skip_serializing_if = "is_false")]
    pub active_overridden: bool,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub removed_prefab_components: Vec<String>,
    pub components: Vec<ComponentInfo>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub available_components: Vec<AvailableComponent>,
}

/// Complete Inspector snapshot for a selected project file, folder, or `.masset`.
///
/// Matches `editor_gpui/crates/mercury-editor/src/ffi.rs::AssetInspector` and
/// `me_get_asset_inspector_json`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct AssetInspector {
    pub path: String,
    #[serde(default)]
    pub rel_path: String,
    #[serde(default)]
    pub abs_path: String,
    pub name: String,
    #[serde(default)]
    pub ext: String,
    #[serde(default)]
    pub kind: String,
    #[serde(rename = "type")]
    pub asset_type: String,
    #[serde(default)]
    pub is_dir: bool,
    #[serde(default)]
    pub error: String,
    #[serde(default)]
    pub is_audio: bool,
    #[serde(default)]
    pub audio_length: f32,
    #[serde(default)]
    pub size_bytes: u64,
    #[serde(default)]
    pub modified: String,
    #[serde(default)]
    pub modified_unix: i64,
    #[serde(default)]
    pub has_preview: bool,
    #[serde(default)]
    pub preview_is_3d: bool,
    #[serde(default)]
    pub preview_loading: bool,
    #[serde(default)]
    pub preview_progress: f32,
    #[serde(default)]
    pub dir_item_count: i32,
    #[serde(default)]
    pub dir_file_count: i32,
    #[serde(default)]
    pub dir_folder_count: i32,
    #[serde(default)]
    pub image_width: i32,
    #[serde(default)]
    pub image_height: i32,
    #[serde(default)]
    pub image_channels: i32,
    #[serde(default)]
    pub image_format: String,
    #[serde(default)]
    pub image_is_hdr: bool,
    #[serde(default)]
    pub image_has_alpha: bool,
    #[serde(default)]
    pub model_meshes: i32,
    #[serde(default)]
    pub model_vertices: u64,
    #[serde(default)]
    pub model_triangles: u64,
    #[serde(default)]
    pub model_preview_triangles: u64,
    #[serde(default)]
    pub model_simplified: bool,
    #[serde(default)]
    pub model_materials: i32,
    #[serde(default)]
    pub model_nodes: i32,
    #[serde(default)]
    pub model_animations: i32,
    #[serde(default)]
    pub model_skinned: bool,
    #[serde(default)]
    pub model_bounds_min: [f32; 3],
    #[serde(default)]
    pub model_bounds_max: [f32; 3],
    #[serde(default)]
    pub model_dimensions: [f32; 3],
    #[serde(default)]
    pub model_material_names: Vec<String>,
    #[serde(default)]
    pub model_animation_names: Vec<String>,
    #[serde(default)]
    pub line_count: i32,
    #[serde(default)]
    pub properties: Vec<PropertyInfo>,
}

/// Errors returned during schema-driven property coercion and mutation.
#[derive(Debug, Clone, PartialEq, Eq, Error)]
pub enum PropertyError {
    #[error("node {0} not found")]
    NodeNotFound(u64),
    #[error("component index {index} out of bounds (node has {count} components)")]
    ComponentIndexOutOfBounds { index: usize, count: usize },
    #[error("unknown field \"{field}\" on {owner}{}", format_suggestion(suggestion.as_deref()))]
    UnknownField {
        owner: String,
        field: String,
        suggestion: Option<String>,
    },
    #[error("field \"{field}\": {message}{}", format_suggestion(suggestion.as_deref()))]
    InvalidValue {
        field: String,
        message: String,
        suggestion: Option<String>,
    },
    #[error("invalid mtext value for \"{field}\": {message}")]
    InvalidRawValue { field: String, message: String },
}

impl PropertyError {
    pub fn suggestion(&self) -> Option<&str> {
        match self {
            Self::UnknownField { suggestion, .. } | Self::InvalidValue { suggestion, .. } => {
                suggestion.as_deref()
            }
            _ => None,
        }
    }
}

fn format_suggestion(s: Option<&str>) -> String {
    match s {
        Some(best) if !best.is_empty() => format!(" (did you mean \"{best}\"?)"),
        _ => String::new(),
    }
}

/// Post-state returned after coercing and setting a component or asset property.
///
/// Reusable directly by both the GPUI Inspector and RPC `apply_scene_operations`.
#[derive(Debug, Clone, PartialEq)]
pub struct CoercedProperty {
    pub name: String,
    /// Canonical `mercury_mtext::Value` stored on the component or asset.
    pub value: Value,
    /// RPC JSON encoding (`Mercury::introspection::VariantToJson`).
    pub rpc_json: JsonValue,
    /// Inspector UI row snapshot (`PropertyInfo`).
    pub inspector_info: PropertyInfo,
}

/// Default empty `mercury_mtext::Value` for a reflected [`FieldType`].
///
/// Mirrors `Mercury::EmptyValueFor`.
pub fn empty_value_for(field_type: &FieldType) -> Value {
    match field_type {
        FieldType::Bool => Value::Bool(false),
        FieldType::Int => Value::Int(0),
        FieldType::Float => Value::Float(0.0),
        FieldType::String | FieldType::Enum => Value::String(String::new()),
        FieldType::Vector2 => Value::Vec2(Vec2::ZERO),
        FieldType::Vector3 => Value::Vec3(Vec3::ZERO),
        FieldType::Vector4 => Value::Vec4(Vec4::ZERO),
        FieldType::Quat => Value::Quat(Quat::IDENTITY),
        FieldType::Color => Value::Color(Color::WHITE),
        FieldType::NodePath => Value::NodePath(String::new()),
        FieldType::Resource => Value::ResourceRef(String::new()),
        FieldType::List | FieldType::Event => Value::Array(Vec::new()),
        FieldType::Unknown(_) => Value::Nil,
    }
}

fn infer_property_range(comp_type: Option<&str>, field: &FieldSchema) -> Option<PropertyRange> {
    if !matches!(field.field_type, FieldType::Float | FieldType::Int) {
        return None;
    }
    let name = field.name.as_str();
    match name {
        "metallic" | "smoothness" | "roughness" | "opacity" | "alpha" | "volume"
        | "restitution" | "friction" | "ambient_occlusion" | "occlusion" => Some(PropertyRange {
            min: Some(0.0),
            max: Some(1.0),
            step: Some(0.01),
        }),
        "fov" | "field_of_view" => Some(PropertyRange {
            min: Some(1.0),
            max: Some(179.0),
            step: Some(1.0),
        }),
        "intensity" | "range" | "radius" | "mass" | "near" | "far" | "fit_height"
        | "orthographic_size" => Some(PropertyRange {
            min: Some(0.0),
            max: None,
            step: Some(0.1),
        }),
        "layer" => Some(PropertyRange {
            min: Some(0.0),
            max: Some(31.0),
            step: Some(1.0),
        }),
        _ if comp_type == Some("AudioSource") && name == "pitch" => Some(PropertyRange {
            min: Some(0.1),
            max: Some(4.0),
            step: Some(0.05),
        }),
        _ => None,
    }
}

fn infer_property_group(comp_type: Option<&str>, prop_name: &str) -> String {
    if comp_type == Some("Transform") {
        return "Transform".to_owned();
    }
    if prop_name.starts_with("shadow") {
        return "Shadows".to_owned();
    }
    if matches!(
        prop_name,
        "near" | "far" | "fov" | "field_of_view" | "orthographic" | "fit_height" | "projection"
    ) {
        return "Projection".to_owned();
    }
    if matches!(
        prop_name,
        "color"
            | "albedo"
            | "texture"
            | "texture_filter"
            | "normal_map"
            | "metallic"
            | "smoothness"
            | "roughness"
            | "emissive"
            | "material"
    ) {
        return "Appearance".to_owned();
    }
    if matches!(
        prop_name,
        "mass"
            | "gravity_factor"
            | "linear_damping"
            | "angular_damping"
            | "motion_type"
            | "motion_quality"
            | "allowed_dofs"
            | "allow_sleeping"
            | "is_trigger"
    ) {
        return "Physics".to_owned();
    }
    "General".to_owned()
}

/// Converts a single `mercury_mtext::Value` + optional [`FieldSchema`] into a
/// UI [`PropertyInfo`] row, matching C++ `SerializeVariant`.
pub fn serialize_property_info(
    key: &str,
    value: &Value,
    field: Option<&FieldSchema>,
    comp_type: Option<&str>,
    overridden: bool,
    prefab_overridden: bool,
) -> PropertyInfo {
    let (mut kind, json_val) = match value {
        Value::Bool(b) => ("bool".to_owned(), JsonValue::Bool(*b)),
        Value::Int(i) => ("int".to_owned(), json!(*i)),
        Value::Float(f) => ("float".to_owned(), json!(*f)),
        Value::String(s) => ("string".to_owned(), JsonValue::String(s.clone())),
        Value::Vec2(v) => ("vec2".to_owned(), json!([v.x, v.y])),
        Value::Vec3(v) => ("vec3".to_owned(), json!([v.x, v.y, v.z])),
        Value::Color(c) => ("color".to_owned(), json!([c.r, c.g, c.b, c.a])),
        Value::ResourceRef(p) => ("resource".to_owned(), JsonValue::String(p.clone())),
        Value::NodePath(p) => ("node_path".to_owned(), JsonValue::String(p.clone())),
        other => ("raw".to_owned(), JsonValue::String(write_value(other))),
    };

    let mut enum_values = Vec::new();
    let mut asset_type = String::new();
    let mut tooltip = String::new();
    let mut range = None;

    if let Some(f) = field {
        if f.field_type == FieldType::Enum && !f.enum_values.is_empty() {
            kind = "enum".to_owned();
            enum_values = f.enum_values.clone();
        }
        if !f.asset_type.is_empty() {
            asset_type = f.asset_type.clone();
        }
        if !f.tooltip.is_empty() {
            tooltip = f.tooltip.clone();
        }
        range = infer_property_range(comp_type, f);
    }

    PropertyInfo {
        name: key.to_owned(),
        kind,
        value: json_val,
        enum_values,
        asset_type,
        tooltip,
        overridden,
        prefab_overridden,
        group: Some(infer_property_group(comp_type, key)),
        range,
    }
}

/// Serializes a component or asset [`PropertyList`] against optional schema fields,
/// computing `overridden`, `prefab_overridden`, `range`, and `group`.
///
/// Mirrors C++ `SerializePropertyList`.
pub fn serialize_property_list(
    props: &PropertyList,
    fields: Option<&[FieldSchema]>,
    comp_type: Option<&str>,
    prefab_base: Option<&ComponentData>,
    node_has_prefab_base: bool,
) -> Vec<PropertyInfo> {
    let mut out = Vec::new();

    if let Some(fields) = fields {
        for field in fields {
            let cur = props.get(&field.name);
            let fallback = {
                let def = field.default_as_mtext();
                if def.is_nil() {
                    empty_value_for(&field.field_type)
                } else {
                    def
                }
            };
            let effective = cur.unwrap_or(&fallback);
            let prefab_overridden = if node_has_prefab_base {
                match prefab_base {
                    None => cur.is_some(),
                    Some(base) => {
                        let base_cur = base.properties.get(&field.name);
                        let base_eff = base_cur.unwrap_or(&fallback);
                        effective != base_eff
                    }
                }
            } else {
                false
            };

            out.push(serialize_property_info(
                &field.name,
                effective,
                Some(field),
                comp_type,
                cur.is_some(),
                prefab_overridden,
            ));
        }
    }

    for prop in props {
        let covered = fields.is_some_and(|fs| fs.iter().any(|f| f.name == prop.key));
        if !covered {
            let prefab_overridden = if node_has_prefab_base {
                match prefab_base {
                    None => true,
                    Some(base) => base.properties.get(&prop.key) != Some(&prop.value),
                }
            } else {
                false
            };
            out.push(serialize_property_info(
                &prop.key,
                &prop.value,
                None,
                comp_type,
                true,
                prefab_overridden,
            ));
        }
    }

    out
}

fn build_property_groups(properties: &[PropertyInfo]) -> Vec<PropertyGroup> {
    let mut order: Vec<String> = Vec::new();
    let mut by_group: HashMap<String, Vec<String>> = HashMap::new();
    for prop in properties {
        let g = prop
            .group
            .clone()
            .unwrap_or_else(|| "General".to_owned());
        if !by_group.contains_key(&g) {
            order.push(g.clone());
        }
        by_group.entry(g).or_default().push(prop.name.clone());
    }
    order
        .into_iter()
        .map(|name| PropertyGroup {
            properties: by_group.remove(&name).unwrap_or_default(),
            name,
        })
        .collect()
}

/// Builds the list of components that can still be added to `node` (excluding
/// components already present on `node`), sorted built-ins first by category then name,
/// then scripts by name.
///
/// Mirrors `me_get_available_components_json`.
pub fn build_available_components(
    node: Option<&MapNode>,
    schema: &SchemaRegistry,
) -> Vec<AvailableComponent> {
    schema
        .components()
        .into_iter()
        .filter(|info| node.is_none_or(|n| n.find_component(&info.name).is_none()))
        .map(|info| AvailableComponent {
            name: info.name.clone(),
            category: info.category.clone(),
            description: info.description.clone(),
            is_script: info.is_script,
        })
        .collect()
}

/// Serializes [`build_available_components`] for the currently selected node in `scene`.
pub fn build_available_components_json(
    scene: &EditorScene,
    schema: &SchemaRegistry,
) -> JsonValue {
    let list = build_available_components(scene.selected_node(), schema);
    serde_json::to_value(list).unwrap_or_else(|_| json!([]))
}

/// Builds a full [`InspectorNode`] snapshot for `uid` in `scene` using `schema`.
///
/// Mirrors `me_get_inspector_json` and adds prefab diff markers, property groups,
/// range metadata, and addable components.
pub fn build_node_inspector(
    scene: &EditorScene,
    uid: u64,
    schema: &SchemaRegistry,
) -> Option<InspectorNode> {
    let node = scene.map().find_by_uid(uid)?;
    let is_root = uid == scene.map().root().uid;
    let path = scene.map().path_of(uid).unwrap_or_else(|| ".".to_owned());
    let has_prefab_base = node.has_prefab_base();

    let mut seen_counts: BTreeMap<String, usize> = BTreeMap::new();
    let mut components = Vec::with_capacity(node.components.len());
    for (idx, comp) in node.components.iter().enumerate() {
        let count = seen_counts.entry(comp.type_name.clone()).or_insert(0);
        let type_idx = *count;
        *count += 1;

        let comp_schema: Option<&ComponentSchema> = schema.find_component(&comp.type_name);
        let base_comp = if has_prefab_base {
            node.find_prefab_base_component(&comp.type_name, type_idx)
        } else {
            None
        };
        let prefab_added = has_prefab_base && base_comp.is_none();

        let properties = serialize_property_list(
            &comp.properties,
            comp_schema.map(|s| s.fields.as_slice()),
            Some(&comp.type_name),
            base_comp,
            has_prefab_base,
        );
        let groups = build_property_groups(&properties);

        components.push(ComponentInfo {
            index: idx,
            comp_type: comp.type_name.clone(),
            category: comp_schema.map(|s| s.category.clone()).unwrap_or_default(),
            removable: comp_schema
                .map(|s| s.removable)
                .unwrap_or(comp.type_name != "Transform"),
            prefab_added,
            properties,
            groups,
        });
    }

    let mut removed_prefab_components = Vec::new();
    if has_prefab_base {
        let mut base_seen: BTreeMap<String, usize> = BTreeMap::new();
        for base in &node.prefab_base {
            let count = base_seen.entry(base.type_name.clone()).or_insert(0);
            let idx = *count;
            *count += 1;
            let cur_count = seen_counts.get(&base.type_name).copied().unwrap_or(0);
            if idx >= cur_count {
                removed_prefab_components.push(base.type_name.clone());
            }
        }
    }

    let has_transform = node.find_component("Transform").is_some();
    let (pos, rot, scale) = node.transform();

    Some(InspectorNode {
        uid: node.uid,
        name: node.name.clone(),
        path,
        tag: node.tag.clone(),
        layer: node.layer,
        active: node.active,
        is_root,
        has_transform,
        position: [pos.x, pos.y, pos.z],
        rotation: [rot.x, rot.y, rot.z],
        scale: [scale.x, scale.y, scale.z],
        prefab: node.prefab.clone(),
        from_prefab: node.from_prefab,
        tag_overridden: has_prefab_base && node.tag != node.prefab_base_tag,
        layer_overridden: has_prefab_base && node.layer != node.prefab_base_layer,
        active_overridden: has_prefab_base && node.active != node.prefab_base_active,
        removed_prefab_components,
        components,
        available_components: build_available_components(Some(node), schema),
    })
}

/// Builds the [`InspectorNode`] for the currently selected node in `scene`.
pub fn build_selected_node_inspector(
    scene: &EditorScene,
    schema: &SchemaRegistry,
) -> Option<InspectorNode> {
    let uid = scene.selected_uid();
    if uid == 0 {
        return None;
    }
    build_node_inspector(scene, uid, schema)
}

/// Serializes the selected node's inspector snapshot to JSON (`null` when nothing is selected).
///
/// Matches `me_get_inspector_json`.
pub fn build_inspector_json(scene: &EditorScene, schema: &SchemaRegistry) -> JsonValue {
    match build_selected_node_inspector(scene, schema) {
        Some(node) => serde_json::to_value(node).unwrap_or(JsonValue::Null),
        None => JsonValue::Null,
    }
}

// ------------------------------------------------------------------ Asset Inspector ---

fn is_image_preview_ext(ext: &str) -> bool {
    matches!(
        ext,
        ".png"
            | ".jpg"
            | ".jpeg"
            | ".tga"
            | ".bmp"
            | ".gif"
            | ".psd"
            | ".hdr"
            | ".svg"
            | ".pic"
            | ".pnm"
            | ".ppm"
            | ".pgm"
    )
}

fn is_image_ext(ext: &str) -> bool {
    is_image_preview_ext(ext)
        || matches!(
            ext,
            ".ktx" | ".ktx2" | ".webp" | ".dds" | ".exr" | ".tif" | ".tiff"
        )
}

fn is_model_ext(ext: &str) -> bool {
    matches!(ext, ".glb" | ".gltf" | ".obj" | ".fbx" | ".dae")
}

fn is_audio_ext(ext: &str) -> bool {
    matches!(ext, ".wav" | ".mp3" | ".ogg" | ".flac")
}

fn is_script_ext(ext: &str) -> bool {
    matches!(
        ext,
        ".cc"
            | ".cpp"
            | ".cxx"
            | ".c"
            | ".h"
            | ".hpp"
            | ".hh"
            | ".lua"
            | ".as"
            | ".js"
            | ".ts"
            | ".py"
            | ".rs"
            | ".glsl"
            | ".sc"
            | ".sh"
    )
}

fn is_text_ext(ext: &str) -> bool {
    is_script_ext(ext)
        || matches!(
            ext,
            ".txt"
                | ".md"
                | ".json"
                | ".toml"
                | ".yaml"
                | ".yml"
                | ".xml"
                | ".csv"
                | ".ini"
                | ".cfg"
                | ".uxml"
                | ".uss"
                | ".mmap"
                | ".mprefab"
                | ".minput"
                | ".manim"
                | ".masset"
                | ".mproj"
                | ".mimport"
                | ".cmake"
                | ".mtl"
        )
}

fn image_format_label(ext: &str) -> String {
    match ext {
        ".png" => "PNG".to_owned(),
        ".jpg" | ".jpeg" => "JPEG".to_owned(),
        ".tga" => "TGA".to_owned(),
        ".bmp" => "BMP".to_owned(),
        ".gif" => "GIF".to_owned(),
        ".psd" => "PSD".to_owned(),
        ".hdr" => "HDR".to_owned(),
        ".svg" => "SVG".to_owned(),
        ".ktx" | ".ktx2" => "KTX".to_owned(),
        ".webp" => "WebP".to_owned(),
        ".dds" => "DDS".to_owned(),
        ".exr" => "EXR".to_owned(),
        ".tif" | ".tiff" => "TIFF".to_owned(),
        _ if ext.len() > 1 => ext[1..].to_ascii_uppercase(),
        _ => "Image".to_owned(),
    }
}

fn classify_entry(is_dir: bool, ext: &str) -> (&'static str, String) {
    if is_dir {
        return ("folder", "Folder".to_owned());
    }
    if is_image_ext(ext) {
        return ("image", format!("{} Image", image_format_label(ext)));
    }
    if is_model_ext(ext) {
        let label = match ext {
            ".glb" => "glTF Binary",
            ".gltf" => "glTF Model",
            ".obj" => "OBJ Model",
            ".fbx" => "FBX Model",
            ".dae" => "COLLADA Model",
            ".stl" => "STL Mesh",
            ".ply" => "PLY Mesh",
            _ => "3D Model",
        };
        return ("model", label.to_owned());
    }
    if is_audio_ext(ext) {
        return ("audio", "AudioClip".to_owned());
    }
    match ext {
        ".mmap" => ("map", "Map".to_owned()),
        ".mprefab" => ("prefab", "Prefab".to_owned()),
        ".uxml" => ("ui", "UI Document".to_owned()),
        ".uss" => ("ui", "Style Sheet".to_owned()),
        ".minput" => ("input", "Input Actions".to_owned()),
        ".manim" => ("animator", "Animator".to_owned()),
        ".mproj" => ("text", "Project".to_owned()),
        ".mimport" => ("text", "Import Settings".to_owned()),
        ".cc" | ".cpp" | ".cxx" | ".c" => ("script", "C++ Source".to_owned()),
        ".h" | ".hpp" | ".hh" => ("script", "C++ Header".to_owned()),
        ".glsl" | ".sc" => ("script", "Shader".to_owned()),
        _ if is_script_ext(ext) => ("script", "Script".to_owned()),
        ".json" => ("text", "JSON".to_owned()),
        ".toml" => ("text", "TOML".to_owned()),
        ".md" => ("text", "Markdown".to_owned()),
        _ if is_text_ext(ext) => ("text", "Text File".to_owned()),
        _ => ("file", "File".to_owned()),
    }
}

/// Builds an [`AssetInspector`] purely in memory for a loaded [`DataAsset`] (`.masset`).
pub fn build_data_asset_inspector(asset: &DataAsset, schema: &SchemaRegistry) -> AssetInspector {
    let schema_info = schema.find_asset_type(&asset.asset_type);
    let is_material = asset.asset_type == "Material";
    let name = Path::new(asset.path.strip_prefix("res://").unwrap_or(&asset.path))
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("")
        .to_owned();
    let rel_path = asset
        .path
        .strip_prefix("res://")
        .unwrap_or(&asset.path)
        .to_owned();

    let properties = serialize_property_list(
        &asset.properties,
        schema_info.map(|s| s.fields.as_slice()),
        Some(&asset.asset_type),
        None,
        false,
    );

    AssetInspector {
        path: asset.path.clone(),
        rel_path,
        name,
        ext: ".masset".to_owned(),
        kind: if is_material {
            "material".to_owned()
        } else {
            "asset".to_owned()
        },
        asset_type: asset.asset_type.clone(),
        has_preview: is_material,
        preview_is_3d: is_material,
        properties,
        ..AssetInspector::default()
    }
}

/// Builds an [`AssetInspector`] for a file or folder inside `project_root` addressed by `res_path`.
///
/// Rejects path traversal / symlinks outside `project_root`. For `.masset` files,
/// loads and reflects all properties against `schema`.
pub fn build_asset_inspector(
    project_root: &Path,
    res_path: &str,
    schema: &SchemaRegistry,
) -> Option<AssetInspector> {
    if res_path.is_empty() {
        return None;
    }
    let abs = resolve_res_path(project_root, res_path)?;
    let meta = fs::metadata(&abs).ok()?;
    let is_dir = meta.is_dir();

    let ext = if is_dir {
        String::new()
    } else {
        abs.extension()
            .and_then(|e| e.to_str())
            .map(|e| format!(".{}", e.to_ascii_lowercase()))
            .unwrap_or_default()
    };

    let rel_path = abs
        .strip_prefix(project_root)
        .map(|p| p.to_string_lossy().replace('\\', "/"))
        .unwrap_or_else(|_| res_path.strip_prefix("res://").unwrap_or(res_path).to_owned());

    let name = abs
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("")
        .to_owned();

    let modified_unix = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);

    let (kind_str, mut type_label) = classify_entry(is_dir, &ext);
    let mut kind = kind_str.to_owned();

    let mut size_bytes = 0u64;
    let mut dir_item_count = 0i32;
    let mut dir_file_count = 0i32;
    let mut dir_folder_count = 0i32;

    if is_dir {
        if let Ok(entries) = fs::read_dir(&abs) {
            for entry in entries.flatten() {
                let ename = entry.file_name();
                if ename.to_string_lossy().starts_with('.') {
                    continue;
                }
                dir_item_count += 1;
                if let Ok(em) = entry.metadata() {
                    if em.is_dir() {
                        dir_folder_count += 1;
                    } else {
                        dir_file_count += 1;
                        size_bytes += em.len();
                    }
                }
            }
        }
    } else {
        size_bytes = meta.len();
    }

    let is_audio = !is_dir && is_audio_ext(&ext);
    let mut has_preview = false;
    let mut preview_is_3d = false;
    let mut image_format = String::new();
    let mut error = String::new();
    let mut properties = Vec::new();

    if !is_dir && kind == "image" {
        image_format = image_format_label(&ext);
        has_preview = is_image_preview_ext(&ext);
    } else if !is_dir && (kind == "model" || kind == "prefab") {
        has_preview = true;
        preview_is_3d = true;
    }

    let line_count = if !is_dir && is_text_ext(&ext) && size_bytes <= 4 * 1024 * 1024 {
        fs::read_to_string(&abs)
            .map(|s| s.lines().count() as i32)
            .unwrap_or(0)
    } else {
        0
    };

    if !is_dir && ext == ".masset" {
        match DataAsset::load_from_file(&abs, res_path) {
            Ok(asset) => {
                let schema_info = schema.find_asset_type(&asset.asset_type);
                type_label = asset.asset_type.clone();
                if asset.asset_type == "Material" {
                    kind = "material".to_owned();
                    has_preview = true;
                    preview_is_3d = true;
                } else {
                    kind = "asset".to_owned();
                }
                properties = serialize_property_list(
                    &asset.properties,
                    schema_info.map(|s| s.fields.as_slice()),
                    Some(&asset.asset_type),
                    None,
                    false,
                );
            }
            Err(err) => {
                kind = "asset".to_owned();
                type_label = "Error".to_owned();
                error = err.to_string();
            }
        }
    }

    Some(AssetInspector {
        path: res_path.to_owned(),
        rel_path,
        abs_path: abs.to_string_lossy().into_owned(),
        name,
        ext,
        kind,
        asset_type: type_label,
        is_dir,
        error,
        is_audio,
        size_bytes,
        modified_unix,
        has_preview,
        preview_is_3d,
        dir_item_count,
        dir_file_count,
        dir_folder_count,
        image_format,
        line_count,
        properties,
        ..AssetInspector::default()
    })
}

/// Serializes [`build_asset_inspector`] to JSON (`null` if missing or outside project).
pub fn build_asset_inspector_json(
    project_root: &Path,
    res_path: &str,
    schema: &SchemaRegistry,
) -> JsonValue {
    match build_asset_inspector(project_root, res_path, schema) {
        Some(a) => serde_json::to_value(a).unwrap_or(JsonValue::Null),
        None => JsonValue::Null,
    }
}

// ------------------------------------------------------------------ Property Coercion ---

fn parse_finite_f64(json: &JsonValue) -> Option<f64> {
    let v = json.as_f64()?;
    if v.is_finite() { Some(v) } else { None }
}

fn parse_numbers(json: &JsonValue, tag: &str, count: usize) -> Option<Vec<f32>> {
    let arr = if let Some(obj) = json.as_object() {
        if obj.len() != 1 {
            return None;
        }
        obj.get(tag)?.as_array()?
    } else {
        json.as_array()?
    };
    if arr.len() != count {
        return None;
    }
    let mut out = Vec::with_capacity(count);
    for item in arr {
        let v = parse_finite_f64(item)?;
        out.push(v as f32);
    }
    Some(out)
}

fn parse_reference(json: &JsonValue, tag: &str) -> Option<String> {
    if json.is_null() {
        return Some(String::new());
    }
    if let Some(s) = json.as_str() {
        return Some(s.to_owned());
    }
    if let Some(obj) = json.as_object()
        && obj.len() == 1
        && let Some(s) = obj.get(tag).and_then(JsonValue::as_str)
    {
        return Some(s.to_owned());
    }
    None
}

fn parse_scalar(json: &JsonValue) -> Option<Value> {
    if let Some(b) = json.as_bool() {
        Some(Value::Bool(b))
    } else if let Some(i) = json.as_i64() {
        Some(Value::Int(i))
    } else if let Some(u) = json.as_u64() {
        i64::try_from(u).ok().map(Value::Int)
    } else if let Some(f) = parse_finite_f64(json) {
        Some(Value::Float(f))
    } else {
        json.as_str().map(|s| Value::String(s.to_owned()))
    }
}

fn parse_event_call(json: &JsonValue) -> Option<Value> {
    let arr = json.as_array()?;
    if arr.len() < 3 || arr.len() > 4 {
        return None;
    }
    let target = parse_reference(&arr[0], "path")?;
    let comp = arr[1].as_str()?.to_owned();
    let method = arr[2].as_str()?.to_owned();
    let mut call = vec![
        Value::NodePath(target),
        Value::String(comp),
        Value::String(method),
    ];
    if arr.len() == 4 {
        call.push(parse_scalar(&arr[3])?);
    }
    Some(Value::Array(call))
}

/// Validates and coerces a JSON value against a reflected [`FieldSchema`].
///
/// Mirrors C++ `Mercury::rpc::JsonToPropertyValue` (`editor/rpc/tools/scene_json.cc`):
/// - Rejects wrong JSON types, wrong vector/color array lengths, non-finite numbers,
///   fractional integers, unknown enum variants (with `did you mean` suggestion),
///   and non-`res://` or missing resource files (when `project_root` is `Some`).
/// - Accepts tagged forms (`{"vec2": [..]}`, `{"vec3": [..]}`, `{"color": [..]}`),
///   bare strings or `null` for `NodePath`/`Resource`, and integer-to-float promotion.
pub fn coerce_field_value(
    field: &FieldSchema,
    json: &JsonValue,
    project_root: Option<&Path>,
) -> Result<Value, PropertyError> {
    let fail = |msg: String| PropertyError::InvalidValue {
        field: field.name.clone(),
        message: msg,
        suggestion: None,
    };

    match &field.field_type {
        FieldType::Bool => json
            .as_bool()
            .map(Value::Bool)
            .ok_or_else(|| fail("expected true or false".to_owned())),
        FieldType::Int => {
            if let Some(i) = json.as_i64() {
                return Ok(Value::Int(i));
            }
            if let Some(u) = json.as_u64() {
                return i64::try_from(u)
                    .map(Value::Int)
                    .map_err(|_| fail("integer is out of range".to_owned()));
            }
            if let Some(f) = parse_finite_f64(json)
                && f == f.floor()
                && f.abs() < 9.0e18
            {
                return Ok(Value::Int(f as i64));
            }
            Err(fail("expected an integer".to_owned()))
        }
        FieldType::Float => parse_finite_f64(json)
            .map(Value::Float)
            .ok_or_else(|| fail("expected a finite number".to_owned())),
        FieldType::String => json
            .as_str()
            .map(|s| Value::String(s.to_owned()))
            .ok_or_else(|| fail("expected a string".to_owned())),
        FieldType::Enum => {
            let Some(text) = json.as_str() else {
                return Err(fail("expected one of the enum's strings".to_owned()));
            };
            if !field.enum_values.is_empty() && !field.enum_values.iter().any(|v| v == text) {
                let allowed = field
                    .enum_values
                    .iter()
                    .map(|v| format!("\"{v}\""))
                    .collect::<Vec<_>>()
                    .join(", ");
                let best = suggest(text, &field.enum_values, 1).into_iter().next();
                return Err(PropertyError::InvalidValue {
                    field: field.name.clone(),
                    message: format!("\"{text}\" is not one of {allowed}"),
                    suggestion: best,
                });
            }
            Ok(Value::String(text.to_owned()))
        }
        FieldType::Vector2 => parse_numbers(json, "vec2", 2)
            .map(|v| Value::Vec2(Vec2::new(v[0], v[1])))
            .ok_or_else(|| fail("expected [x, y] with finite numbers".to_owned())),
        FieldType::Vector3 => parse_numbers(json, "vec3", 3)
            .map(|v| Value::Vec3(Vec3::new(v[0], v[1], v[2])))
            .ok_or_else(|| fail("expected [x, y, z] with finite numbers".to_owned())),
        FieldType::Vector4 => parse_numbers(json, "vec4", 4)
            .map(|v| Value::Vec4(Vec4::new(v[0], v[1], v[2], v[3])))
            .ok_or_else(|| fail("expected [x, y, z, w] with finite numbers".to_owned())),
        FieldType::Quat => parse_numbers(json, "quat", 4)
            .map(|v| Value::Quat(Quat::from_xyzw(v[0], v[1], v[2], v[3])))
            .ok_or_else(|| fail("expected [x, y, z, w] with finite numbers".to_owned())),
        FieldType::Color => parse_numbers(json, "color", 4)
            .map(|v| Value::Color(Color::new(v[0], v[1], v[2], v[3])))
            .ok_or_else(|| fail("expected [r, g, b, a] with finite numbers".to_owned())),
        FieldType::NodePath => parse_reference(json, "path")
            .map(Value::NodePath)
            .ok_or_else(|| fail("expected {\"path\": \"Child/Grandchild\"} (or a string)".to_owned())),
        FieldType::Resource => {
            let path = parse_reference(json, "res").ok_or_else(|| {
                fail("expected {\"res\": \"res://path\"} (or a string)".to_owned())
            })?;
            if !path.is_empty() {
                if !path.starts_with("res://") {
                    return Err(fail(format!("\"{path}\" is not a res:// path")));
                }
                if let Some(root) = project_root {
                    let exists = resolve_res_path(root, &path).is_some_and(|p| p.exists());
                    if !exists {
                        return Err(fail(format!("referenced file {path} does not exist")));
                    }
                }
            }
            Ok(Value::ResourceRef(path))
        }
        FieldType::List => {
            let Some(arr) = json.as_array() else {
                return Err(fail("expected an array".to_owned()));
            };
            let elem_type = field.element_type().unwrap_or(FieldType::String);
            if matches!(elem_type, FieldType::List | FieldType::Event) {
                return Err(fail("lists of lists or events are not supported".to_owned()));
            }
            let mut elem_field = field.clone();
            elem_field.field_type = elem_type;
            let mut items = Vec::with_capacity(arr.len());
            for (i, item) in arr.iter().enumerate() {
                match coerce_field_value(&elem_field, item, project_root) {
                    Ok(v) => items.push(v),
                    Err(PropertyError::InvalidValue {
                        message,
                        suggestion,
                        ..
                    }) => {
                        return Err(PropertyError::InvalidValue {
                            field: format!("{}[{i}]", field.name),
                            message,
                            suggestion,
                        });
                    }
                    Err(other) => return Err(other),
                }
            }
            Ok(Value::Array(items))
        }
        FieldType::Event => {
            let Some(arr) = json.as_array() else {
                return Err(fail("expected an array of calls".to_owned()));
            };
            let mut calls = Vec::with_capacity(arr.len());
            for (i, item) in arr.iter().enumerate() {
                let Some(call) = parse_event_call(item) else {
                    return Err(fail(format!(
                        "call {i} must be [{{\"path\": ..}}, \"Component\", \"method\" [, argument]]"
                    )));
                };
                calls.push(call);
            }
            Ok(Value::Array(calls))
        }
        FieldType::Unknown(_) => Ok(json_to_mtext_value(json, &field.field_type)),
    }
}

/// Coerces a JSON value using an Inspector UI `kind` string (`"bool"`, `"int"`, `"float"`,
/// `"string"`, `"enum"`, `"vec2"`, `"vec3"`, `"color"`, `"resource"`, `"node_path"`).
pub fn coerce_value_by_kind(
    prop_name: &str,
    kind: &str,
    json: &JsonValue,
    project_root: Option<&Path>,
) -> Result<Value, PropertyError> {
    let field_type = match kind {
        "bool" => FieldType::Bool,
        "int" => FieldType::Int,
        "float" => FieldType::Float,
        "string" => FieldType::String,
        "enum" => FieldType::Enum,
        "vec2" => FieldType::Vector2,
        "vec3" => FieldType::Vector3,
        "vec4" => FieldType::Vector4,
        "quat" => FieldType::Quat,
        "color" => FieldType::Color,
        "resource" => FieldType::Resource,
        "node_path" => FieldType::NodePath,
        "list" => FieldType::List,
        "event" => FieldType::Event,
        other => FieldType::Unknown(other.to_owned()),
    };
    let synthetic = FieldSchema {
        name: prop_name.to_owned(),
        field_type,
        default: JsonValue::Null,
        enum_values: Vec::new(),
        asset_type: String::new(),
        tooltip: String::new(),
        element: String::new(),
        runtime_writable: false,
        script_field_writable: false,
    };
    coerce_field_value(&synthetic, json, project_root)
}

/// Validation context shared across property coercion and mutation calls.
#[derive(Debug, Clone, Copy)]
pub struct PropertyContext<'a> {
    pub schema: &'a SchemaRegistry,
    pub project_root: Option<&'a Path>,
}

impl<'a> PropertyContext<'a> {
    pub fn new(schema: &'a SchemaRegistry) -> Self {
        Self {
            schema,
            project_root: None,
        }
    }

    pub fn with_project_root(schema: &'a SchemaRegistry, project_root: &'a Path) -> Self {
        Self {
            schema,
            project_root: Some(project_root),
        }
    }
}

/// Validates, coerces, and sets one property on `node.components[comp_index]`,
/// recording an undo step and returning the coerced post-state.
pub fn set_component_property_coerced(
    scene: &mut EditorScene,
    uid: u64,
    comp_index: usize,
    prop_name: &str,
    json_val: &JsonValue,
    ctx: PropertyContext<'_>,
    coalesced: bool,
) -> Result<CoercedProperty, PropertyError> {
    let schema = ctx.schema;
    let project_root = ctx.project_root;
    let (comp_type, existing_val, node_has_prefab_base, base_prop_val) = {
        let Some(node) = scene.map().find_by_uid(uid) else {
            return Err(PropertyError::NodeNotFound(uid));
        };
        if comp_index >= node.components.len() {
            return Err(PropertyError::ComponentIndexOutOfBounds {
                index: comp_index,
                count: node.components.len(),
            });
        }
        let comp = &node.components[comp_index];
        let type_idx = node.components[..comp_index]
            .iter()
            .filter(|c| c.type_name == comp.type_name)
            .count();
        let base_val = if node.has_prefab_base() {
            node.find_prefab_base_component(&comp.type_name, type_idx)
                .and_then(|b| b.properties.get(prop_name).cloned())
        } else {
            None
        };
        (
            comp.type_name.clone(),
            comp.properties.get(prop_name).cloned(),
            node.has_prefab_base(),
            base_val,
        )
    };

    let comp_schema = schema.find_component(&comp_type);
    let field_schema = if let Some(cs) = comp_schema {
        match cs.find_field(prop_name) {
            Some(f) => Some(f),
            None => {
                let candidates: Vec<String> = cs.fields.iter().map(|f| f.name.clone()).collect();
                let best = suggest(prop_name, &candidates, 1).into_iter().next();
                return Err(PropertyError::UnknownField {
                    owner: comp_type,
                    field: prop_name.to_owned(),
                    suggestion: best,
                });
            }
        }
    } else {
        None
    };

    let coerced = match field_schema {
        Some(f) => coerce_field_value(f, json_val, project_root)?,
        None => {
            let inferred = existing_val
                .as_ref()
                .map(FieldType::from_mtext_value)
                .unwrap_or(FieldType::Unknown("dynamic".to_owned()));
            json_to_mtext_value(json_val, &inferred)
        }
    };

    scene.set_component_property(uid, comp_index, prop_name, coerced.clone(), coalesced);

    let prefab_overridden = if node_has_prefab_base {
        base_prop_val.as_ref() != Some(&coerced)
    } else {
        false
    };
    let inspector_info = serialize_property_info(
        prop_name,
        &coerced,
        field_schema,
        Some(&comp_type),
        true,
        prefab_overridden,
    );
    let rpc_json = mtext_value_to_json(&coerced);

    Ok(CoercedProperty {
        name: prop_name.to_owned(),
        value: coerced,
        rpc_json,
        inspector_info,
    })
}

/// Validates and coerces a batch of properties for `node.components[comp_index]`
/// atomically (nothing is mutated if any property fails validation), recording a
/// single undo step and returning the coerced post-states in order.
pub fn set_component_properties_coerced(
    scene: &mut EditorScene,
    uid: u64,
    comp_index: usize,
    props: &[(String, JsonValue)],
    ctx: PropertyContext<'_>,
    coalesced: bool,
) -> Result<Vec<CoercedProperty>, PropertyError> {
    let schema = ctx.schema;
    let project_root = ctx.project_root;
    let (comp_type, existing_props, node_has_prefab_base, base_comp) = {
        let Some(node) = scene.map().find_by_uid(uid) else {
            return Err(PropertyError::NodeNotFound(uid));
        };
        if comp_index >= node.components.len() {
            return Err(PropertyError::ComponentIndexOutOfBounds {
                index: comp_index,
                count: node.components.len(),
            });
        }
        let comp = &node.components[comp_index];
        let type_idx = node.components[..comp_index]
            .iter()
            .filter(|c| c.type_name == comp.type_name)
            .count();
        let base_c = if node.has_prefab_base() {
            node.find_prefab_base_component(&comp.type_name, type_idx)
                .cloned()
        } else {
            None
        };
        (
            comp.type_name.clone(),
            comp.properties.clone(),
            node.has_prefab_base(),
            base_c,
        )
    };

    let comp_schema = schema.find_component(&comp_type);
    let mut validated: Vec<(String, Value, Option<&FieldSchema>)> = Vec::with_capacity(props.len());

    for (prop_name, json_val) in props {
        let field_schema = if let Some(cs) = comp_schema {
            match cs.find_field(prop_name) {
                Some(f) => Some(f),
                None => {
                    let candidates: Vec<String> =
                        cs.fields.iter().map(|f| f.name.clone()).collect();
                    let best = suggest(prop_name, &candidates, 1).into_iter().next();
                    return Err(PropertyError::UnknownField {
                        owner: comp_type,
                        field: prop_name.clone(),
                        suggestion: best,
                    });
                }
            }
        } else {
            None
        };

        let coerced = match field_schema {
            Some(f) => coerce_field_value(f, json_val, project_root)?,
            None => {
                let inferred = existing_props
                    .get(prop_name)
                    .map(FieldType::from_mtext_value)
                    .unwrap_or(FieldType::Unknown("dynamic".to_owned()));
                json_to_mtext_value(json_val, &inferred)
            }
        };
        validated.push((prop_name.clone(), coerced, field_schema));
    }

    if let Some(node) = scene.map_mut().find_by_uid_mut(uid)
        && let Some(comp) = node.components.get_mut(comp_index)
    {
        for (k, v, _) in &validated {
            comp.properties.set(k.clone(), v.clone());
        }
    }
    scene.mark_changed(format!("Edit {comp_type} properties"), coalesced);

    let results = validated
        .into_iter()
        .map(|(name, value, field_schema)| {
            let prefab_overridden = if node_has_prefab_base {
                base_comp
                    .as_ref()
                    .and_then(|b| b.properties.get(&name))
                    != Some(&value)
            } else {
                false
            };
            let inspector_info = serialize_property_info(
                &name,
                &value,
                field_schema,
                Some(&comp_type),
                true,
                prefab_overridden,
            );
            let rpc_json = mtext_value_to_json(&value);
            CoercedProperty {
                name,
                value,
                rpc_json,
                inspector_info,
            }
        })
        .collect();

    Ok(results)
}

/// Parses raw `mtext` value syntax and sets it on `node.components[comp_index]`.
///
/// Mirrors `me_set_component_raw_value`.
pub fn set_component_raw_value(
    scene: &mut EditorScene,
    uid: u64,
    comp_index: usize,
    prop_name: &str,
    raw_text: &str,
    schema: &SchemaRegistry,
    coalesced: bool,
) -> Result<CoercedProperty, PropertyError> {
    let parsed = parse_value(raw_text).map_err(|e| PropertyError::InvalidRawValue {
        field: prop_name.to_owned(),
        message: e.to_string(),
    })?;

    let comp_type = {
        let Some(node) = scene.map().find_by_uid(uid) else {
            return Err(PropertyError::NodeNotFound(uid));
        };
        if comp_index >= node.components.len() {
            return Err(PropertyError::ComponentIndexOutOfBounds {
                index: comp_index,
                count: node.components.len(),
            });
        }
        node.components[comp_index].type_name.clone()
    };

    scene.set_component_property(uid, comp_index, prop_name, parsed.clone(), coalesced);

    let field_schema = schema
        .find_component(&comp_type)
        .and_then(|cs| cs.find_field(prop_name));
    let inspector_info =
        serialize_property_info(prop_name, &parsed, field_schema, Some(&comp_type), true, false);
    let rpc_json = mtext_value_to_json(&parsed);

    Ok(CoercedProperty {
        name: prop_name.to_owned(),
        value: parsed,
        rpc_json,
        inspector_info,
    })
}

/// Validates, coerces, and sets one property on a [`DataAsset`] (`.masset`).
///
/// Mirrors `me_set_asset_prop` with schema validation when the asset type is registered.
pub fn set_asset_property_coerced(
    asset: &mut DataAsset,
    prop_name: &str,
    kind_hint: Option<&str>,
    json_val: &JsonValue,
    schema: &SchemaRegistry,
    project_root: Option<&Path>,
) -> Result<CoercedProperty, PropertyError> {
    let asset_schema = schema.find_asset_type(&asset.asset_type);
    let field_schema = if let Some(as_schema) = asset_schema {
        match as_schema.find_field(prop_name) {
            Some(f) => Some(f),
            None => {
                let candidates: Vec<String> =
                    as_schema.fields.iter().map(|f| f.name.clone()).collect();
                let best = suggest(prop_name, &candidates, 1).into_iter().next();
                return Err(PropertyError::UnknownField {
                    owner: asset.asset_type.clone(),
                    field: prop_name.to_owned(),
                    suggestion: best,
                });
            }
        }
    } else {
        None
    };

    let coerced = match field_schema {
        Some(f) => coerce_field_value(f, json_val, project_root)?,
        None => match kind_hint {
            Some(k) => coerce_value_by_kind(prop_name, k, json_val, project_root)?,
            None => {
                let inferred = asset
                    .properties
                    .get(prop_name)
                    .map(FieldType::from_mtext_value)
                    .unwrap_or(FieldType::Unknown("dynamic".to_owned()));
                json_to_mtext_value(json_val, &inferred)
            }
        },
    };

    asset.properties.set(prop_name, coerced.clone());

    let inspector_info = serialize_property_info(
        prop_name,
        &coerced,
        field_schema,
        Some(&asset.asset_type),
        true,
        false,
    );
    let rpc_json = mtext_value_to_json(&coerced);

    Ok(CoercedProperty {
        name: prop_name.to_owned(),
        value: coerced,
        rpc_json,
        inspector_info,
    })
}
