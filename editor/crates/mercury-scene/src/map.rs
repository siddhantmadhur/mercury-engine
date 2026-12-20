// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Authoritative Rust scene model (`Map`, `MapNode`, `ComponentData`, `DataAsset`,
//! and `EditorScene`), canonical `.mmap` / `.mprefab` / `.masset` serialization
//! via `mercury-mtext`, prefab expansion and override-only saving, in-memory
//! FlatBuffers `CookedMap` (`"MMAP"`) cooking, hierarchy snapshots, and node
//! query helpers.
//!
//! Mirrors C++:
//! - `mercury/project/map.{h,cc}`
//! - `mercury/project/asset_database.{h,cc}`
//! - `mercury/project/cooked_asset.{h,cc}`
//! - `editor/editor_scene.{h,cc}`
//! - `editor/ffi/mercury_editor_ffi.cc` (`me_get_hierarchy_json`, presets)
//! - `editor/rpc/tools/scene_json.{h,cc}` & `scene_read.cc` (`find_nodes`, `get_node`)

use std::cell::Cell;
use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

use flatbuffers::{FlatBufferBuilder, WIPOffset};
use glam::{Quat, Vec2, Vec3, Vec4};
use mercury_fbs as fbs;
use mercury_mtext::{
    Color, DEFAULT_EDITOR_VERSION, Document, KeySpec, MtextError, PropertyList, Value,
    accept_misplaced_keys, parse, save_file, write,
};
use mercury_schema::{SchemaRegistry, mtext_value_to_json, suggest};
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};
use thiserror::Error;

use crate::input_actions::resolve_res_path;
use crate::undo::{RevertResult, UndoHistoryEntry, UndoStack};

/// Current `.mmap` / `.mprefab` format version (matches `Mercury::kMapFormatVersion`).
pub const MAP_FORMAT_VERSION: i64 = 2;

/// File extension for Mercury scene maps.
pub const MAP_EXTENSION: &str = ".mmap";
/// File extension for Mercury prefabs.
pub const PREFAB_EXTENSION: &str = ".mprefab";
/// File extension for Mercury data assets.
pub const ASSET_EXTENSION: &str = ".masset";

const MAX_VALUE_DEPTH: usize = 128;
const MAX_EXPANDED_NODES: usize = 100_000;
const MAX_PREFAB_NESTING: usize = 32;
const MAX_NODE_DEPTH: usize = 128;
const DEFAULT_QUERY_LIMIT: usize = 100;
const MAX_QUERY_LIMIT: usize = 1000;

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

static NEXT_UID: AtomicU64 = AtomicU64::new(1);

thread_local! {
    static PREFAB_NESTING: Cell<usize> = const { Cell::new(0) };
}

struct PrefabNestingGuard;

impl PrefabNestingGuard {
    fn enter() -> Option<Self> {
        PREFAB_NESTING.with(|depth| {
            let cur = depth.get();
            if cur >= MAX_PREFAB_NESTING {
                return None;
            }
            depth.set(cur + 1);
            Some(Self)
        })
    }
}

impl Drop for PrefabNestingGuard {
    fn drop(&mut self) {
        PREFAB_NESTING.with(|depth| {
            depth.set(depth.get().saturating_sub(1));
        });
    }
}

/// Allocates a process-unique non-zero node UID (matches `Mercury::NextUid`).
pub fn next_uid() -> u64 {
    NEXT_UID.fetch_add(1, Ordering::Relaxed)
}

/// Callback returning the `[ext_resource]` type for a `res://` path.
pub type ResourceTypeFn<'a> = &'a dyn Fn(&str) -> Option<String>;

/// Callback loading a `.mprefab` [`Map`] for a `res://` prefab path during expansion.
pub type PrefabLoaderFn<'a> = &'a mut dyn FnMut(&str) -> Option<Map>;

/// Errors produced while loading, saving, cooking, or querying maps and assets.
#[derive(Debug, Error)]
pub enum MapError {
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("mtext error: {0}")]
    Mtext(#[from] MtextError),
    #[error("parse error: {0}")]
    Parse(String),
    #[error("invalid map: {0}")]
    InvalidMap(String),
    #[error("invalid cooked FlatBuffers payload: {0}")]
    Cooked(String),
    #[error("invalid res:// path: {0}")]
    InvalidResPath(String),
    #[error("node not found: {0}")]
    NodeNotFound(String),
}

/// Strips characters that cannot appear in a node name (`'/'`, `'"'`, `'\\'`, `'\n'`, `'\r'`).
///
/// Mirrors `Mercury::SanitizeNodeName`.
pub fn sanitize_node_name(name: &str) -> String {
    let mut out = String::with_capacity(name.len());
    for ch in name.chars() {
        if matches!(ch, '/' | '"' | '\\' | '\n' | '\r') {
            continue;
        }
        out.push(ch);
    }
    if out.is_empty() || out == "." || out == ".." {
        "Node".to_owned()
    } else {
        out
    }
}

/// Infers the `[ext_resource]` type string from a file extension.
///
/// Mirrors `Mercury::AssetImporterRegistry::RegisterBuiltins()` + `"Resource"` fallback.
pub fn guess_resource_type(path: &str) -> &'static str {
    let ext = Path::new(path)
        .extension()
        .and_then(|e| e.to_str())
        .map(|e| e.to_ascii_lowercase());
    match ext.as_deref() {
        Some("mmap") => "Map",
        Some("uxml") => "UXML",
        Some("uss") => "StyleSheet",
        Some("ttf" | "otf") => "Font",
        Some("mprefab") => "Prefab",
        Some("manim") => "AnimatorController",
        Some("minput") => "InputActions",
        Some("wav" | "ogg" | "mp3" | "flac") => "AudioClip",
        Some("fbx" | "obj" | "gltf" | "glb" | "dae") => "Model",
        Some("png" | "jpg" | "jpeg" | "bmp" | "tga" | "svg") => "Texture",
        _ => "Resource",
    }
}

/// Converts Euler angles in degrees `(pitch_x, yaw_y, roll_z)` to a quaternion,
/// matching `glm::quat(glm::radians(degrees))` (`Mercury::Transform::EulerToQuat`).
pub fn euler_degrees_to_quat(degrees: Vec3) -> Quat {
    let half = degrees * (std::f32::consts::PI / 360.0);
    let (sx, cx) = half.x.sin_cos();
    let (sy, cy) = half.y.sin_cos();
    let (sz, cz) = half.z.sin_cos();
    Quat::from_xyzw(
        sx * cy * cz - cx * sy * sz,
        cx * sy * cz + sx * cy * sz,
        cx * cy * sz - sx * sy * cz,
        cx * cy * cz + sx * sy * sz,
    )
}

fn for_each_value_mut(props: &mut PropertyList, f: &mut impl FnMut(&mut Value)) {
    fn visit(value: &mut Value, depth: usize, f: &mut impl FnMut(&mut Value)) {
        if let Value::Array(items) = value
            && depth < MAX_VALUE_DEPTH
        {
            for item in items {
                visit(item, depth + 1, f);
            }
        } else {
            f(value);
        }
    }
    for prop in props.iter_mut() {
        visit(&mut prop.value, 0, f);
    }
}

fn for_each_value(props: &PropertyList, f: &mut impl FnMut(&Value)) {
    fn visit(value: &Value, depth: usize, f: &mut impl FnMut(&Value)) {
        if let Value::Array(items) = value
            && depth < MAX_VALUE_DEPTH
        {
            for item in items {
                visit(item, depth + 1, f);
            }
        } else {
            f(value);
        }
    }
    for prop in props.iter() {
        visit(&prop.value, 0, f);
    }
}

fn finite_f32(v: f32) -> f32 {
    if v.is_finite() { v } else { 0.0 }
}

fn finite_f64(v: f64) -> f64 {
    if v.is_finite() { v } else { 0.0 }
}

/// One external resource entry in a `.mmap` / `.mprefab` file.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ExtResource {
    pub id: String,
    pub path: String,
    pub resource_type: String,
}

/// One component attached to a [`MapNode`], mirroring `Mercury::ComponentData`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct ComponentData {
    #[serde(rename = "type")]
    pub type_name: String,
    pub properties: PropertyList,
}

impl ComponentData {
    pub fn new(type_name: impl Into<String>) -> Self {
        Self {
            type_name: type_name.into(),
            properties: PropertyList::new(),
        }
    }

    pub fn with_properties(type_name: impl Into<String>, properties: PropertyList) -> Self {
        Self {
            type_name: type_name.into(),
            properties,
        }
    }
}

/// One hierarchical node in a [`Map`], mirroring `Mercury::MapNode`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct MapNode {
    /// Process-unique node identifier (preserved across snapshots/clones, not saved to `.mmap`).
    pub uid: u64,
    pub name: String,
    pub tag: String,
    pub layer: i32,
    pub active: bool,
    pub components: Vec<ComponentData>,
    pub children: Vec<MapNode>,

    /// Non-empty on prefab instance root nodes (`"res://...mprefab"`).
    pub prefab: String,
    /// True on descendant nodes instantiated from a prefab.
    pub from_prefab: bool,
    /// Original prefab components remembered on load/instantiation for override-only saving.
    pub prefab_base: Vec<ComponentData>,
    pub prefab_base_tag: String,
    pub prefab_base_layer: i32,
    pub prefab_base_active: bool,
}

impl Default for MapNode {
    fn default() -> Self {
        Self::new("Node")
    }
}

impl MapNode {
    /// Creates a new active node with a fresh process-unique UID.
    pub fn new(name: impl Into<String>) -> Self {
        Self {
            uid: next_uid(),
            name: name.into(),
            tag: String::new(),
            layer: 0,
            active: true,
            components: Vec::new(),
            children: Vec::new(),
            prefab: String::new(),
            from_prefab: false,
            prefab_base: Vec::new(),
            prefab_base_tag: String::new(),
            prefab_base_layer: 0,
            prefab_base_active: true,
        }
    }

    /// True if this node is a prefab instance root or was instantiated from a prefab.
    pub fn has_prefab_base(&self) -> bool {
        self.from_prefab || !self.prefab.is_empty()
    }

    /// True if this node is the root of a prefab instance.
    pub fn is_prefab_instance_root(&self) -> bool {
        !self.prefab.is_empty()
    }

    /// Finds the first component matching `type_name`.
    pub fn find_component(&self, type_name: &str) -> Option<&ComponentData> {
        self.find_component_nth(type_name, 0)
    }

    /// Finds the `index`-th component matching `type_name`.
    pub fn find_component_nth(&self, type_name: &str, mut index: usize) -> Option<&ComponentData> {
        for comp in &self.components {
            if comp.type_name == type_name {
                if index == 0 {
                    return Some(comp);
                }
                index -= 1;
            }
        }
        None
    }

    /// Finds the first component matching `type_name` mutably.
    pub fn find_component_mut(&mut self, type_name: &str) -> Option<&mut ComponentData> {
        self.find_component_nth_mut(type_name, 0)
    }

    /// Finds the `index`-th component matching `type_name` mutably.
    pub fn find_component_nth_mut(
        &mut self,
        type_name: &str,
        mut index: usize,
    ) -> Option<&mut ComponentData> {
        for comp in &mut self.components {
            if comp.type_name == type_name {
                if index == 0 {
                    return Some(comp);
                }
                index -= 1;
            }
        }
        None
    }

    /// Finds the `index`-th component of `type_name` in `prefab_base`.
    pub fn find_prefab_base_component(
        &self,
        type_name: &str,
        mut index: usize,
    ) -> Option<&ComponentData> {
        for comp in &self.prefab_base {
            if comp.type_name == type_name {
                if index == 0 {
                    return Some(comp);
                }
                index -= 1;
            }
        }
        None
    }

    /// Finds a direct child by name.
    pub fn find_child(&self, name: &str) -> Option<&MapNode> {
        self.children.iter().find(|c| c.name == name)
    }

    /// Finds a direct child by name mutably.
    pub fn find_child_mut(&mut self, name: &str) -> Option<&mut MapNode> {
        self.children.iter_mut().find(|c| c.name == name)
    }

    /// Finds a node in this subtree by UID.
    pub fn find_by_uid(&self, uid: u64) -> Option<&MapNode> {
        if self.uid == uid {
            return Some(self);
        }
        for child in &self.children {
            if let Some(found) = child.find_by_uid(uid) {
                return Some(found);
            }
        }
        None
    }

    /// Finds a node in this subtree by UID mutably.
    pub fn find_by_uid_mut(&mut self, uid: u64) -> Option<&mut MapNode> {
        if self.uid == uid {
            return Some(self);
        }
        for child in &mut self.children {
            if let Some(found) = child.find_by_uid_mut(uid) {
                return Some(found);
            }
        }
        None
    }

    /// Total number of nodes in this subtree (including `self`).
    pub fn node_count(&self) -> usize {
        1 + self.children.iter().map(Self::node_count).sum::<usize>()
    }

    /// Reads `(position, rotation_euler_degrees, scale)` from the node's `Transform`
    /// component, returning defaults `((0,0,0), (0,0,0), (1,1,1))` if absent.
    pub fn transform(&self) -> (Vec3, Vec3, Vec3) {
        let mut pos = Vec3::ZERO;
        let mut rot = Vec3::ZERO;
        let mut scale = Vec3::ONE;
        if let Some(tf) = self.find_component("Transform") {
            if let Some(Value::Vec3(v)) = tf.properties.get("position") {
                pos = *v;
            }
            if let Some(Value::Vec3(v)) = tf.properties.get("rotation") {
                rot = *v;
            }
            if let Some(Value::Vec3(v)) = tf.properties.get("scale") {
                scale = *v;
            }
        }
        (pos, rot, scale)
    }

    /// Pre-order traversal over this subtree.
    pub fn visit(&self, f: &mut impl FnMut(&MapNode)) {
        f(self);
        for child in &self.children {
            child.visit(f);
        }
    }

    /// Mutable pre-order traversal over this subtree.
    pub fn visit_mut(&mut self, f: &mut impl FnMut(&mut MapNode)) {
        f(self);
        for child in &mut self.children {
            child.visit_mut(f);
        }
    }

    fn assign_fresh_uids(&mut self) {
        self.uid = next_uid();
        for child in &mut self.children {
            child.assign_fresh_uids();
        }
    }

    fn mark_from_prefab(&mut self) {
        self.from_prefab = true;
        for child in &mut self.children {
            child.mark_from_prefab();
        }
    }

    fn remember_prefab_base(&mut self) {
        self.prefab_base = self.components.clone();
        self.prefab_base_tag = self.tag.clone();
        self.prefab_base_layer = self.layer;
        self.prefab_base_active = self.active;
        for child in &mut self.children {
            if child.from_prefab {
                child.remember_prefab_base();
            }
        }
    }

    fn read_attributes(&mut self, attrs: &PropertyList) {
        if attrs.has("tag") {
            self.tag = attrs.get_string("tag", "");
        }
        if attrs.has("layer") {
            self.layer = attrs.get_int("layer", 0) as i32;
        }
        if attrs.has("active") {
            self.active = attrs.get_bool("active", true);
        }
    }
}

/// In-memory model of a `.mmap` or `.mprefab` scene tree, mirroring `Mercury::Map`.
#[derive(Debug, Clone, PartialEq)]
pub struct Map {
    root: MapNode,
    /// Asset types seen while loading, reused when saving so canonical round-trips preserve types.
    resource_types: BTreeMap<String, String>,
}

impl Default for Map {
    fn default() -> Self {
        Self::new()
    }
}

impl Map {
    /// Creates an empty map with a single root node named `"Root"`.
    pub fn new() -> Self {
        Self {
            root: MapNode::new("Root"),
            resource_types: BTreeMap::new(),
        }
    }

    /// Creates a map with a custom root node.
    pub fn from_root(root: MapNode) -> Self {
        Self {
            root,
            resource_types: BTreeMap::new(),
        }
    }

    pub fn root(&self) -> &MapNode {
        &self.root
    }

    pub fn root_mut(&mut self) -> &mut MapNode {
        &mut self.root
    }

    /// Asset types recorded during load (or registered manually) for `[ext_resource]` emission.
    pub fn resource_types(&self) -> &BTreeMap<String, String> {
        &self.resource_types
    }

    /// Registers an explicit `[ext_resource]` type for a `res://` path.
    pub fn set_resource_type(&mut self, res_path: impl Into<String>, asset_type: impl Into<String>) {
        self.resource_types.insert(res_path.into(), asset_type.into());
    }

    /// Computes the canonical external resource table in first-appearance order.
    pub fn ext_resources(&self) -> Vec<ExtResource> {
        self.ext_resources_with_resolver(None)
    }

    /// Computes the canonical external resource table using an optional type resolver.
    pub fn ext_resources_with_resolver(
        &self,
        resource_type: Option<ResourceTypeFn<'_>>,
    ) -> Vec<ExtResource> {
        let pending = self.build_pending_sections();
        let (order, ids) = collect_resource_ids(&pending);
        order
            .into_iter()
            .map(|path| {
                let rtype = resource_type
                    .and_then(|f| f(&path))
                    .filter(|t| !t.is_empty())
                    .or_else(|| self.resource_types.get(&path).cloned())
                    .unwrap_or_else(|| guess_resource_type(&path).to_owned());
                ExtResource {
                    id: ids[&path].clone(),
                    path,
                    resource_type: rtype,
                }
            })
            .collect()
    }

    /// Parses a `.mmap` or `.mprefab` string without expanding prefab instances.
    ///
    /// Nodes with `instance = ...` preserve their `prefab` link so saving back
    /// reproduces the file unchanged.
    pub fn load_from_str(source: &str) -> Result<Self, MapError> {
        Self::load_from_str_with_prefabs(source, None)
    }

    /// Parses a `.mmap` or `.mprefab` string, optionally expanding prefab instances via `prefabs`.
    ///
    /// When `prefabs` is `Some`, returning `None` for a prefab path produces a
    /// [`MapError::InvalidMap`] error matching C++ `Map::LoadFromString`.
    pub fn load_from_str_with_prefabs(
        source: &str,
        mut prefabs: Option<PrefabLoaderFn<'_>>,
    ) -> Result<Self, MapError> {
        let mut document = parse(source).map_err(|e| MapError::Parse(e.to_string()))?;

        let Some(first) = document.sections.first() else {
            return Err(MapError::InvalidMap(
                "1: a map must start with an [mmap] format header".to_owned(),
            ));
        };
        if first.tag != "mmap" && first.tag != "mprefab" {
            return Err(MapError::InvalidMap(
                "1: a map must start with an [mmap] format header".to_owned(),
            ));
        }
        let format = first.attributes.get_int("format", MAP_FORMAT_VERSION);
        if format > MAP_FORMAT_VERSION {
            return Err(MapError::InvalidMap(format!(
                "1: map format {format} is newer than this engine ({MAP_FORMAT_VERSION})"
            )));
        }

        for section in &mut document.sections {
            let spec = match section.tag.as_str() {
                "mmap" => Some(&MMAP_KEYS),
                "mprefab" => Some(&MPREFAB_KEYS),
                "node" => Some(&NODE_KEYS),
                "component" => Some(&COMPONENT_KEYS),
                "ext_resource" => Some(&EXT_RESOURCE_KEYS),
                _ => None,
            };
            if let Some(spec) = spec {
                accept_misplaced_keys(section, spec);
            }
        }

        let mut ext_paths: BTreeMap<String, String> = BTreeMap::new();
        let mut resource_types: BTreeMap<String, String> = BTreeMap::new();

        // Pass 1: [[ext_resource]]
        for section in &document.sections {
            if section.tag != "ext_resource" {
                continue;
            }
            let id = section.attributes.get_string("id", "");
            let path = section.attributes.get_string("path", "");
            if id.is_empty() {
                return Err(MapError::InvalidMap(format!(
                    "{}: ext_resource needs an id",
                    section.line
                )));
            }
            ext_paths.insert(id, path.clone());
            resource_types.insert(path, section.attributes.get_string("type", "Resource"));
        }

        let mut root: Option<MapNode> = None;
        let mut expanded_nodes: usize = 0;

        // Pass 2: [[node]]
        for section in &document.sections {
            if section.tag != "node" {
                continue;
            }
            let name = section.attributes.get_string("name", "");
            if name.is_empty() {
                return Err(MapError::InvalidMap(format!(
                    "{}: node needs a name",
                    section.line
                )));
            }
            let mut instance = String::new();
            if let Some(value) = section.attributes.get("instance") {
                match value {
                    Value::ExtResource(id) => {
                        let Some(path) = ext_paths.get(id) else {
                            return Err(MapError::InvalidMap(format!(
                                "{}: ExtResource(\"{id}\") is not declared",
                                section.line
                            )));
                        };
                        instance = path.clone();
                    }
                    Value::ResourceRef(path) | Value::String(path) => {
                        instance = path.clone();
                    }
                    _ => {}
                }
            }

            if !section.attributes.has("parent") {
                if root.is_some() {
                    return Err(MapError::InvalidMap(format!(
                        "{}: only one node may omit parent",
                        section.line
                    )));
                }
                if expanded_nodes >= MAX_EXPANDED_NODES {
                    return Err(MapError::InvalidMap(format!(
                        "{}: map has too many nodes",
                        section.line
                    )));
                }
                expanded_nodes += 1;
                let mut node = MapNode::new(name);
                if !instance.empty_str() {
                    expand_prefab_into(
                        &mut node,
                        ".",
                        &instance,
                        section.line,
                        &mut prefabs,
                        &mut expanded_nodes,
                    )?;
                }
                node.read_attributes(&section.attributes);
                root = Some(node);
                continue;
            }

            let parent_path = section.attributes.get_string("parent", "");
            let Some(root_ref) = root.as_mut() else {
                if parent_path.is_empty() || parent_path == "." {
                    return Err(MapError::InvalidMap(format!(
                        "{}: the root node must not have a parent (omit parent on the first [[node]])",
                        section.line
                    )));
                }
                return Err(MapError::InvalidMap(format!(
                    "{}: the root node must come first",
                    section.line
                )));
            };

            let Some((parent_node, parent_depth)) =
                find_from_mut_with_depth(root_ref, &parent_path)
            else {
                return Err(MapError::InvalidMap(format!(
                    "{}: parent \"{parent_path}\" of node \"{name}\" not found (parents must come before children)",
                    section.line
                )));
            };
            if parent_depth + 1 >= MAX_NODE_DEPTH {
                return Err(MapError::InvalidMap(format!(
                    "{}: node hierarchy is too deep",
                    section.line
                )));
            }

            if let Some(existing) = parent_node.find_child_mut(&name) {
                if existing.from_prefab && instance.is_empty() {
                    existing.read_attributes(&section.attributes);
                    continue;
                }
                return Err(MapError::InvalidMap(format!(
                    "{}: duplicate node name \"{name}\"",
                    section.line
                )));
            }

            if expanded_nodes >= MAX_EXPANDED_NODES {
                return Err(MapError::InvalidMap(format!(
                    "{}: map has too many nodes",
                    section.line
                )));
            }
            expanded_nodes += 1;

            let child_path = if parent_path.is_empty() || parent_path == "." {
                name.clone()
            } else {
                format!("{parent_path}/{name}")
            };

            let mut node = MapNode::new(name);
            if !instance.is_empty() {
                expand_prefab_into(
                    &mut node,
                    &child_path,
                    &instance,
                    section.line,
                    &mut prefabs,
                    &mut expanded_nodes,
                )?;
            }
            node.read_attributes(&section.attributes);
            parent_node.children.push(node);
        }

        // Pass 3: [[component]]
        for section in &document.sections {
            if section.tag != "component" {
                continue;
            }
            let Some(root_ref) = root.as_mut() else {
                return Err(MapError::InvalidMap(format!(
                    "{}: component before any node",
                    section.line
                )));
            };
            let type_name = section.attributes.get_string("type", "");
            if type_name.is_empty() {
                return Err(MapError::InvalidMap(format!(
                    "{}: component needs a type",
                    section.line
                )));
            }
            let node_path = section.attributes.get_string("node", ".");
            let Some(node) = find_from_mut(root_ref, &node_path) else {
                return Err(MapError::InvalidMap(format!(
                    "{}: component {type_name} refers to missing node \"{node_path}\"",
                    section.line
                )));
            };

            let mut props = section.properties.clone();
            let mut missing_ext: Option<String> = None;
            for_each_value_mut(&mut props, &mut |value| {
                if missing_ext.is_some() {
                    return;
                }
                if let Value::ExtResource(id) = value {
                    if let Some(resolved) = ext_paths.get(id) {
                        *value = Value::ResourceRef(resolved.clone());
                    } else {
                        missing_ext = Some(id.clone());
                    }
                }
            });
            if let Some(missing) = missing_ext {
                return Err(MapError::InvalidMap(format!(
                    "{}: ExtResource(\"{missing}\") is not declared",
                    section.line
                )));
            }

            if node.has_prefab_base() {
                let index = section.attributes.get_int("index", 0).max(0) as usize;
                let removed = section.attributes.get_bool("removed", false);
                if let Some(pos) = find_component_position(&node.components, &type_name, index) {
                    if removed {
                        node.components.remove(pos);
                        continue;
                    }
                    let target = &mut node.components[pos];
                    for prop in props {
                        target.properties.set(prop.key, prop.value);
                    }
                    continue;
                }
                if removed {
                    continue;
                }
            }

            node.components.push(ComponentData {
                type_name,
                properties: props,
            });
        }

        let mut root = root.ok_or_else(|| MapError::InvalidMap("1: map has no root node".into()))?;
        root.assign_fresh_uids();
        Ok(Self {
            root,
            resource_types,
        })
    }

    /// Loads a `.mmap` or `.mprefab` file from disk.
    ///
    /// If `project_root` is `Some`, prefab instances (`instance = ...`) are
    /// resolved and expanded recursively from disk (cached per call).
    pub fn load_from_file(
        path: impl AsRef<Path>,
        project_root: Option<&Path>,
    ) -> Result<Self, MapError> {
        let path = path.as_ref();
        let text = fs::read_to_string(path).map_err(|source| MapError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        match project_root {
            None => Self::load_from_str(&text),
            Some(root_dir) => {
                let mut cache: HashMap<String, Option<Map>> = HashMap::new();
                Self::load_from_str_with_cached_prefabs(&text, root_dir, &mut cache)
            }
        }
    }

    fn load_from_str_with_cached_prefabs(
        source: &str,
        project_root: &Path,
        cache: &mut HashMap<String, Option<Map>>,
    ) -> Result<Self, MapError> {
        let mut loader = |res_path: &str| -> Option<Map> {
            if let Some(cached) = cache.get(res_path) {
                return cached.clone();
            }
            let file_path = resolve_res_path(project_root, res_path)?;
            let text = fs::read_to_string(&file_path).ok()?;
            let loaded = Self::load_from_str_with_cached_prefabs(&text, project_root, cache).ok();
            cache.insert(res_path.to_owned(), loaded.clone());
            loaded
        };
        Self::load_from_str_with_prefabs(source, Some(&mut loader))
    }

    /// Loads a map from a cooked FlatBuffers `Mercury.Fbs.CookedMap` (`"MMAP"`) buffer.
    ///
    /// Mirrors `Mercury::Map::LoadCooked`.
    pub fn load_cooked(data: &[u8]) -> Result<Self, MapError> {
        if data.len() < 8 || !fbs::cooked_map_buffer_has_identifier(data) {
            return Err(MapError::Cooked(
                "invalid cooked map buffer identifier".to_owned(),
            ));
        }
        let cooked = fbs::root_as_cooked_map(data)
            .map_err(|e| MapError::Cooked(format!("corrupted cooked map payload: {e}")))?;

        if i64::from(cooked.format_version()) > MAP_FORMAT_VERSION {
            return Err(MapError::Cooked(format!(
                "cooked map format {} is newer than this engine ({MAP_FORMAT_VERSION})",
                cooked.format_version()
            )));
        }

        let Some(fbs_nodes) = cooked.nodes() else {
            return Err(MapError::Cooked("cooked map has no nodes".to_owned()));
        };
        if fbs_nodes.is_empty() {
            return Err(MapError::Cooked("cooked map has no nodes".to_owned()));
        }
        if fbs_nodes.len() > MAX_EXPANDED_NODES {
            return Err(MapError::Cooked(
                "cooked map exceeds maximum node count".to_owned(),
            ));
        }

        let mut ext_paths: BTreeMap<String, String> = BTreeMap::new();
        let mut resource_types: BTreeMap<String, String> = BTreeMap::new();
        if let Some(exts) = cooked.ext_resources() {
            for i in 0..exts.len() {
                let ext = exts.get(i);
                let id = ext.id().unwrap_or("");
                let res_path = ext
                    .resource()
                    .and_then(|r| r.debug_path())
                    .unwrap_or("");
                let type_name = ext.type_name().unwrap_or("");
                if !id.is_empty() && !res_path.is_empty() {
                    ext_paths.insert(id.to_owned(), res_path.to_owned());
                }
                if !res_path.is_empty() && !type_name.is_empty() {
                    resource_types.insert(res_path.to_owned(), type_name.to_owned());
                }
            }
        }

        let n = fbs_nodes.len();
        let mut parent_indices: Vec<i32> = Vec::with_capacity(n);
        let mut depths: Vec<usize> = vec![0; n];
        let mut nodes: Vec<Option<MapNode>> = Vec::with_capacity(n);

        for i in 0..n {
            let cn = fbs_nodes.get(i);
            let parent_idx = cn.parent_idx();
            if i == 0 {
                if parent_idx != -1 {
                    return Err(MapError::Cooked(
                        "cooked map root node must have parent_idx == -1".to_owned(),
                    ));
                }
            } else {
                if parent_idx < 0 || (parent_idx as usize) >= i {
                    return Err(MapError::Cooked(
                        "cooked map node has invalid pre-order parent_idx".to_owned(),
                    ));
                }
                depths[i] = depths[parent_idx as usize] + 1;
                if depths[i] > MAX_NODE_DEPTH {
                    return Err(MapError::Cooked(
                        "cooked map node hierarchy exceeds maximum depth".to_owned(),
                    ));
                }
            }
            parent_indices.push(parent_idx);

            let uid = if cn.uid() != 0 { cn.uid() } else { next_uid() };
            let mut components = Vec::new();
            if let Some(fbs_comps) = cn.components() {
                components.reserve(fbs_comps.len());
                for ci in 0..fbs_comps.len() {
                    let cc = fbs_comps.get(ci);
                    let mut props = fbs_to_property_list(cc.properties());
                    if !ext_paths.is_empty() {
                        for_each_value_mut(&mut props, &mut |v| {
                            if let Value::ExtResource(id) = v
                                && let Some(res) = ext_paths.get(id)
                            {
                                *v = Value::ResourceRef(res.clone());
                            }
                        });
                    }
                    components.push(ComponentData {
                        type_name: cc.type_name().unwrap_or("").to_owned(),
                        properties: props,
                    });
                }
            }

            nodes.push(Some(MapNode {
                uid,
                name: cn.name().unwrap_or("Node").to_owned(),
                tag: cn.tag().unwrap_or("").to_owned(),
                layer: cn.layer(),
                active: cn.active(),
                components,
                children: Vec::new(),
                prefab: cn
                    .prefab()
                    .and_then(|r| r.debug_path())
                    .unwrap_or("")
                    .to_owned(),
                from_prefab: cn.from_prefab(),
                prefab_base: Vec::new(),
                prefab_base_tag: String::new(),
                prefab_base_layer: 0,
                prefab_base_active: true,
            }));
        }

        // Reconstruct tree bottom-up in reverse pre-order, preserving child order.
        let mut child_buckets: Vec<Vec<MapNode>> = (0..n).map(|_| Vec::new()).collect();
        for i in (1..n).rev() {
            let mut node = nodes[i].take().expect("node must exist");
            let mut children = std::mem::take(&mut child_buckets[i]);
            children.reverse();
            node.children = children;
            let p = parent_indices[i] as usize;
            child_buckets[p].push(node);
        }
        let mut root = nodes[0].take().expect("root node must exist");
        let mut root_children = std::mem::take(&mut child_buckets[0]);
        root_children.reverse();
        root.children = root_children;

        Ok(Self {
            root,
            resource_types,
        })
    }

    /// Serializes this map canonically as `.mmap` (TOML format 2).
    ///
    /// Prefab instances emit only attribute/component overrides relative to `prefab_base`.
    pub fn save_to_string(&self) -> String {
        self.save_document("mmap", None)
    }

    /// Serializes this map canonically as `.mmap`, using `resource_type` to classify `[ext_resource]` paths.
    pub fn save_to_string_with_resource_types(
        &self,
        resource_type: Option<ResourceTypeFn<'_>>,
    ) -> String {
        self.save_document("mmap", resource_type)
    }

    /// Serializes this map canonically as `.mprefab` (TOML format 2 with `[mprefab]` header).
    pub fn save_prefab_to_string(&self) -> String {
        self.save_document("mprefab", None)
    }

    /// Serializes this map canonically as `.mprefab` with an optional resource type callback.
    pub fn save_prefab_to_string_with_resource_types(
        &self,
        resource_type: Option<ResourceTypeFn<'_>>,
    ) -> String {
        self.save_document("mprefab", resource_type)
    }

    /// Atomically writes this map as a `.mmap` file.
    pub fn save(&self, path: impl AsRef<Path>) -> Result<(), MapError> {
        let doc = self.to_document("mmap", None);
        save_file(path, &doc)?;
        Ok(())
    }

    /// Atomically writes this map as a `.mprefab` file.
    pub fn save_prefab(&self, path: impl AsRef<Path>) -> Result<(), MapError> {
        let doc = self.to_document("mprefab", None);
        save_file(path, &doc)?;
        Ok(())
    }

    fn build_pending_sections(&self) -> Vec<PendingSection> {
        let mut pending = Vec::new();
        fn walk(node: &MapNode, parent_path: Option<&str>, path: &str, out: &mut Vec<PendingSection>) {
            let write_node_attrs = |node: &MapNode, attrs: &mut PropertyList| {
                let has_base = node.has_prefab_base();
                let base_tag = if has_base { node.prefab_base_tag.as_str() } else { "" };
                let base_layer = if has_base { node.prefab_base_layer } else { 0 };
                let base_active = if has_base { node.prefab_base_active } else { true };
                if node.tag != base_tag {
                    attrs.set("tag", node.tag.clone());
                }
                if node.layer != base_layer {
                    attrs.set("layer", i64::from(node.layer));
                }
                if node.active != base_active {
                    attrs.set("active", node.active);
                }
            };

            if !node.from_prefab {
                let mut section = PendingSection::new("node");
                section.attributes.set("name", node.name.clone());
                if let Some(pp) = parent_path {
                    section.attributes.set("parent", pp.to_owned());
                }
                if !node.prefab.is_empty() {
                    section
                        .attributes
                        .set("instance", Value::ResourceRef(node.prefab.clone()));
                }
                write_node_attrs(node, &mut section.attributes);
                out.push(section);
            } else if let Some(pp) = parent_path {
                // Created by a prefab: only attribute overrides need a [[node]] section.
                let mut section = PendingSection::new("node");
                section.attributes.set("name", node.name.clone());
                section.attributes.set("parent", pp.to_owned());
                write_node_attrs(node, &mut section.attributes);
                if section.attributes.len() > 2 {
                    out.push(section);
                }
            }

            if !node.has_prefab_base() {
                for comp in &node.components {
                    let mut section = PendingSection::new("component");
                    section.attributes.set("type", comp.type_name.clone());
                    section.attributes.set("node", path.to_owned());
                    section.properties = comp.properties.clone();
                    out.push(section);
                }
            } else {
                // Overrides of a prefab's components: changed keys only.
                let mut seen: BTreeMap<String, usize> = BTreeMap::new();
                for comp in &node.components {
                    let count = seen.entry(comp.type_name.clone()).or_insert(0);
                    let index = *count;
                    *count += 1;

                    let base = node.find_prefab_base_component(&comp.type_name, index);
                    let mut section = PendingSection::new("component");
                    section.attributes.set("type", comp.type_name.clone());
                    section.attributes.set("node", path.to_owned());
                    if index > 0 {
                        section.attributes.set("index", index as i64);
                    }
                    let Some(base) = base else {
                        section.properties = comp.properties.clone();
                        out.push(section);
                        continue;
                    };
                    for prop in &comp.properties {
                        let old = base.properties.get(&prop.key);
                        if old != Some(&prop.value) {
                            section.properties.set(prop.key.clone(), prop.value.clone());
                        }
                    }
                    if !section.properties.is_empty() {
                        out.push(section);
                    }
                }

                // Prefab components that were removed.
                let mut base_seen: BTreeMap<String, usize> = BTreeMap::new();
                for base in &node.prefab_base {
                    let count = base_seen.entry(base.type_name.clone()).or_insert(0);
                    let index = *count;
                    *count += 1;
                    let current_count = seen.get(&base.type_name).copied().unwrap_or(0);
                    if index < current_count {
                        continue;
                    }
                    let mut section = PendingSection::new("component");
                    section.attributes.set("type", base.type_name.clone());
                    section.attributes.set("node", path.to_owned());
                    if index > 0 {
                        section.attributes.set("index", index as i64);
                    }
                    section.attributes.set("removed", true);
                    out.push(section);
                }
            }

            for child in &node.children {
                let child_path = if path == "." {
                    child.name.clone()
                } else {
                    format!("{path}/{}", child.name)
                };
                walk(child, Some(path), &child_path, out);
            }
        }

        walk(&self.root, None, ".", &mut pending);
        pending
    }

    fn to_document(
        &self,
        root_tag: &str,
        resource_type: Option<ResourceTypeFn<'_>>,
    ) -> Document {
        let mut pending = self.build_pending_sections();
        let (resource_order, resource_ids) = collect_resource_ids(&pending);

        let mut doc = Document::new();
        doc.add(root_tag)
            .attributes
            .set("format", MAP_FORMAT_VERSION);

        for path in &resource_order {
            let rtype = resource_type
                .and_then(|f| f(path))
                .filter(|t| !t.is_empty())
                .or_else(|| self.resource_types.get(path).cloned())
                .unwrap_or_else(|| guess_resource_type(path).to_owned());
            let section = doc.add("ext_resource");
            section.attributes.set("type", rtype);
            section.attributes.set("path", path.clone());
            section.attributes.set("id", resource_ids[path].clone());
        }

        for item in &mut pending {
            let section = doc.add(item.tag.clone());
            section.attributes = std::mem::take(&mut item.attributes);
            if let Some(instance) = section.attributes.get_mut("instance")
                && let Value::ResourceRef(p) = instance
                && let Some(id) = resource_ids.get(p)
            {
                *instance = Value::ExtResource(id.clone());
            }
            section.properties = std::mem::take(&mut item.properties);
            for_each_value_mut(&mut section.properties, &mut |val| {
                if let Value::ResourceRef(p) = val
                    && let Some(id) = resource_ids.get(p)
                {
                    *val = Value::ExtResource(id.clone());
                }
            });
        }

        doc
    }

    fn save_document(
        &self,
        root_tag: &str,
        resource_type: Option<ResourceTypeFn<'_>>,
    ) -> String {
        let doc = self.to_document(root_tag, resource_type);
        write(&doc)
    }

    /// Cooks this map directly in memory to a FlatBuffers `Mercury.Fbs.CookedMap`
    /// (`"MMAP"`) payload with **zero disk I/O**, ready to send over
    /// `mercury-runtime-ipc` (`LoadCookedMap` / `ApplySceneDelta`).
    pub fn cook_to_fbs(&self, project_root: Option<&Path>) -> Vec<u8> {
        self.cook_to_fbs_with_options(false, project_root)
    }

    /// Same as [`Self::cook_to_fbs`], allowing `is_prefab` to be set on the cooked table.
    pub fn cook_to_fbs_with_options(&self, is_prefab: bool, _project_root: Option<&Path>) -> Vec<u8> {
        let mut flat_nodes: Vec<(i32, &MapNode)> = Vec::new();
        fn collect<'a>(node: &'a MapNode, parent_idx: i32, out: &mut Vec<(i32, &'a MapNode)>) {
            let idx = out.len() as i32;
            out.push((parent_idx, node));
            for child in &node.children {
                collect(child, idx, out);
            }
        }
        collect(&self.root, -1, &mut flat_nodes);

        // Collect all referenced resources in deterministic pre-order.
        let mut res_order: Vec<String> = Vec::new();
        let mut res_ids: BTreeMap<String, String> = BTreeMap::new();
        let mut note_res = |path: &str| {
            if path.is_empty() || res_ids.contains_key(path) {
                return;
            }
            let id = (res_order.len() + 1).to_string();
            res_ids.insert(path.to_owned(), id);
            res_order.push(path.to_owned());
        };
        for &(_, node) in &flat_nodes {
            if !node.prefab.is_empty() {
                note_res(&node.prefab);
            }
            for comp in &node.components {
                for_each_value(&comp.properties, &mut |v| {
                    if let Value::ResourceRef(p) = v {
                        note_res(p);
                    }
                });
            }
        }

        let mut fbb = FlatBufferBuilder::with_capacity(4096);

        let mut fbs_nodes = Vec::with_capacity(flat_nodes.len());
        for &(parent_idx, node) in &flat_nodes {
            let mut fbs_comps = Vec::with_capacity(node.components.len());
            for comp in &node.components {
                let type_name = fbb.create_string(&comp.type_name);
                let type_hash = fbs::fnv1a_64(comp.type_name.as_bytes());
                let props = property_list_to_fbs(&mut fbb, &comp.properties);
                fbs_comps.push(fbs::CookedComponent::create(
                    &mut fbb,
                    &fbs::CookedComponentArgs {
                        type_name: Some(type_name),
                        type_hash,
                        properties: Some(props),
                    },
                ));
            }
            let comps_vec = fbb.create_vector(&fbs_comps);
            let name = fbb.create_string(&node.name);
            let tag = if node.tag.is_empty() {
                None
            } else {
                Some(fbb.create_string(&node.tag))
            };
            let prefab = if node.prefab.is_empty() {
                None
            } else {
                Some(make_resource_ref(&mut fbb, &node.prefab))
            };
            fbs_nodes.push(fbs::CookedNode::create(
                &mut fbb,
                &fbs::CookedNodeArgs {
                    parent_idx,
                    uid: node.uid,
                    name: Some(name),
                    tag,
                    layer: node.layer,
                    active: node.active,
                    components: Some(comps_vec),
                    prefab,
                    from_prefab: node.from_prefab,
                },
            ));
        }
        let nodes_vec = fbb.create_vector(&fbs_nodes);

        let mut fbs_exts = Vec::with_capacity(res_order.len());
        for path in &res_order {
            let id_off = fbb.create_string(&res_ids[path]);
            let rtype = self
                .resource_types
                .get(path)
                .map(String::as_str)
                .unwrap_or_else(|| guess_resource_type(path));
            let type_off = fbb.create_string(rtype);
            let res_ref = make_resource_ref(&mut fbb, path);
            fbs_exts.push(fbs::CookedExtResource::create(
                &mut fbb,
                &fbs::CookedExtResourceArgs {
                    id: Some(id_off),
                    type_name: Some(type_off),
                    resource: Some(res_ref),
                },
            ));
        }
        let exts_vec = fbb.create_vector(&fbs_exts);
        let editor_ver = fbb.create_string(DEFAULT_EDITOR_VERSION);

        let cooked_map = fbs::CookedMap::create(
            &mut fbb,
            &fbs::CookedMapArgs {
                format_version: MAP_FORMAT_VERSION as u32,
                editor_version: Some(editor_ver),
                is_prefab,
                nodes: Some(nodes_vec),
                ext_resources: Some(exts_vec),
            },
        );
        fbs::finish_cooked_map_buffer(&mut fbb, cooked_map);
        fbb.finished_data().to_vec()
    }

    /// Extracts the node with `uid` and its descendants into a standalone prefab [`Map`].
    ///
    /// Mirrors `Mercury::Map::ExtractSubtreeAsPrefab`:
    /// - Strips prefab-instance diff tracking on the extracted root and descendants
    ///   that belonged to an enclosing prefab, while preserving nested prefab instances.
    /// - Un-rebases `NodePath` values pointing inside the extracted subtree so they
    ///   are relative to `"."`.
    /// - Assigns fresh UIDs to the extracted prefab.
    pub fn extract_subtree_as_prefab(&self, uid: u64) -> Option<Map> {
        let source_path = self.path_of(uid)?;
        let node = self.find_by_uid(uid)?;
        Some(Self::extract_node_as_prefab(node, &source_path, &self.resource_types))
    }

    /// Extracts a borrowed [`MapNode`] (at `source_path` in its map) as a standalone prefab [`Map`].
    pub fn extract_node_as_prefab(
        source: &MapNode,
        source_path: &str,
        resource_types: &BTreeMap<String, String>,
    ) -> Map {
        let mut cloned = source.clone();

        fn clean(n: &mut MapNode, is_root: bool, source_path: &str) {
            if is_root {
                n.from_prefab = false;
                n.prefab.clear();
                n.prefab_base.clear();
                n.prefab_base_tag.clear();
                n.prefab_base_layer = 0;
                n.prefab_base_active = true;
            } else if n.from_prefab && n.prefab.is_empty() {
                n.from_prefab = false;
                n.prefab_base.clear();
                n.prefab_base_tag.clear();
                n.prefab_base_layer = 0;
                n.prefab_base_active = true;
            }
            if source_path != "." {
                let prefix = format!("{source_path}/");
                let mut unrebase = |value: &mut Value| {
                    if let Value::NodePath(p) = value
                        && !p.is_empty()
                    {
                        if p == source_path {
                            *p = ".".to_owned();
                        } else if let Some(rest) = p.strip_prefix(&prefix) {
                            *p = rest.to_owned();
                        }
                    }
                };
                for comp in &mut n.components {
                    for_each_value_mut(&mut comp.properties, &mut unrebase);
                }
                for comp in &mut n.prefab_base {
                    for_each_value_mut(&mut comp.properties, &mut unrebase);
                }
            }
            for child in &mut n.children {
                if !child.prefab.is_empty() {
                    continue;
                }
                clean(child, false, source_path);
            }
        }

        clean(&mut cloned, true, source_path);
        cloned.assign_fresh_uids();
        Map {
            root: cloned,
            resource_types: resource_types.clone(),
        }
    }

    /// Rewrites prefab-relative `NodePath` values (`"."` and `"A/B"`) in `node`'s
    /// subtree so they start at `instance_path`.
    ///
    /// Mirrors `Mercury::Map::RebaseNodePaths`.
    pub fn rebase_node_paths(node: &mut MapNode, instance_path: &str) {
        let mut rebase = |value: &mut Value| {
            if let Value::NodePath(p) = value
                && !p.is_empty()
            {
                if p == "." {
                    *p = instance_path.to_owned();
                } else if instance_path != "." {
                    *p = format!("{instance_path}/{p}");
                }
            }
        };
        node.visit_mut(&mut |n| {
            for comp in &mut n.components {
                for_each_value_mut(&mut comp.properties, &mut rebase);
            }
        });
    }

    /// Finds a node by map-relative path (`"."` or `""` for root, `"Child/Grandchild"`).
    pub fn find_node(&self, path: &str) -> Option<&MapNode> {
        find_from(&self.root, path)
    }

    /// Finds a node by map-relative path mutably.
    pub fn find_node_mut(&mut self, path: &str) -> Option<&mut MapNode> {
        find_from_mut(&mut self.root, path)
    }

    /// Finds a node anywhere in the map by UID.
    pub fn find_by_uid(&self, uid: u64) -> Option<&MapNode> {
        self.root.find_by_uid(uid)
    }

    /// Finds a node anywhere in the map by UID mutably.
    pub fn find_by_uid_mut(&mut self, uid: u64) -> Option<&mut MapNode> {
        self.root.find_by_uid_mut(uid)
    }

    /// Returns the map-relative path of `uid` (`"."` for root, `"Child/Grandchild"` otherwise).
    pub fn path_of(&self, uid: u64) -> Option<String> {
        fn walk(node: &MapNode, uid: u64, current: &str) -> Option<String> {
            if node.uid == uid {
                return Some(current.to_owned());
            }
            for child in &node.children {
                let next = if current == "." {
                    child.name.clone()
                } else {
                    format!("{current}/{}", child.name)
                };
                if let Some(found) = walk(child, uid, &next) {
                    return Some(found);
                }
            }
            None
        }
        walk(&self.root, uid, ".")
    }

    /// Returns the full path including root name (`"Root"` or `"Root/Child/Grandchild"`).
    pub fn full_path_of(&self, uid: u64) -> Option<String> {
        fn walk(node: &MapNode, uid: u64, current: &str) -> Option<String> {
            if node.uid == uid {
                return Some(current.to_owned());
            }
            for child in &node.children {
                let next = format!("{current}/{}", child.name);
                if let Some(found) = walk(child, uid, &next) {
                    return Some(found);
                }
            }
            None
        }
        walk(&self.root, uid, &self.root.name)
    }

    /// Returns the UID of the parent of `uid`, or `None` if `uid` is the root or missing.
    pub fn parent_uid_of(&self, uid: u64) -> Option<u64> {
        fn walk(node: &MapNode, uid: u64) -> Option<u64> {
            for child in &node.children {
                if child.uid == uid {
                    return Some(node.uid);
                }
                if let Some(found) = walk(child, uid) {
                    return Some(found);
                }
            }
            None
        }
        walk(&self.root, uid)
    }

    /// Returns the UID of the nearest ancestor (or `uid` itself) that is a prefab instance root.
    ///
    /// Mirrors `MapNode::GetPrefabInstanceRoot`.
    pub fn prefab_instance_root_uid(&self, uid: u64) -> Option<u64> {
        fn walk(node: &MapNode, uid: u64, active_prefab_root: Option<u64>) -> Option<Option<u64>> {
            let next_root = if !node.prefab.is_empty() {
                Some(node.uid)
            } else if node.from_prefab {
                active_prefab_root
            } else {
                None
            };
            if node.uid == uid {
                return Some(next_root);
            }
            for child in &node.children {
                if let Some(res) = walk(child, uid, next_root) {
                    return Some(res);
                }
            }
            None
        }
        walk(&self.root, uid, None).flatten()
    }

    /// True if `ancestor_uid` is a strict ancestor of `descendant_uid`.
    pub fn is_ancestor_of(&self, ancestor_uid: u64, descendant_uid: u64) -> bool {
        if ancestor_uid == descendant_uid {
            return false;
        }
        let Some(ancestor) = self.find_by_uid(ancestor_uid) else {
            return false;
        };
        ancestor.find_by_uid(descendant_uid).is_some()
    }

    /// Computes a unique sanitized child name under `parent_uid` (ignoring `ignore_uid` if set).
    ///
    /// Mirrors `Mercury::Map::UniqueChildName` (strips trailing digits so `"Wall2"` -> `"Wall3"`).
    pub fn unique_child_name(
        &self,
        parent_uid: u64,
        base: &str,
        ignore_uid: Option<u64>,
    ) -> String {
        let clean = sanitize_node_name(base);
        let Some(parent) = self.find_by_uid(parent_uid) else {
            return clean;
        };
        unique_child_name_in(parent, &clean, ignore_uid)
    }

    /// Adds a new child node under `parent_uid` (or root when `None`), returning its UID.
    pub fn add_node(
        &mut self,
        parent_uid: Option<u64>,
        name: &str,
        index: Option<usize>,
    ) -> Option<u64> {
        let p_uid = parent_uid.unwrap_or(self.root.uid);
        let parent = self.find_by_uid_mut(p_uid)?;
        let unique = unique_child_name_in(parent, &sanitize_node_name(name), None);
        let node = MapNode::new(unique);
        let uid = node.uid;
        match index {
            Some(idx) if idx < parent.children.len() => parent.children.insert(idx, node),
            _ => parent.children.push(node),
        }
        Some(uid)
    }

    /// Removes `uid` and its descendants. Cannot remove the root node.
    pub fn remove_node(&mut self, uid: u64) -> bool {
        if uid == self.root.uid {
            return false;
        }
        fn remove_from(parent: &mut MapNode, uid: u64) -> bool {
            if let Some(pos) = parent.children.iter().position(|c| c.uid == uid) {
                parent.children.remove(pos);
                return true;
            }
            for child in &mut parent.children {
                if remove_from(child, uid) {
                    return true;
                }
            }
            false
        }
        remove_from(&mut self.root, uid)
    }

    /// Duplicates `uid` (and its subtree) immediately after the original, assigning
    /// fresh UIDs and rewriting internal `NodePath` references to point inside the copy.
    ///
    /// Mirrors `Mercury::Map::DuplicateNode`.
    pub fn duplicate_node(&mut self, uid: u64) -> Option<u64> {
        if uid == self.root.uid {
            return None;
        }
        let old_path = self.path_of(uid)?;
        let parent_uid = self.parent_uid_of(uid)?;
        let parent_path = self.path_of(parent_uid)?;

        let parent = self.find_by_uid_mut(parent_uid)?;
        let idx = parent.children.iter().position(|c| c.uid == uid)?;
        let mut copy = parent.children[idx].clone();
        copy.assign_fresh_uids();
        copy.name = unique_child_name_in(parent, &sanitize_node_name(&copy.name), None);

        let new_uid = copy.uid;
        let new_path = if parent_path == "." {
            copy.name.clone()
        } else {
            format!("{parent_path}/{}", copy.name)
        };

        if !old_path.is_empty() && old_path != "." && old_path != new_path {
            let old_prefix = format!("{old_path}/");
            let mut rewrite = |value: &mut Value| {
                if let Value::NodePath(p) = value {
                    if p == &old_path {
                        *p = new_path.clone();
                    } else if let Some(rest) = p.strip_prefix(&old_prefix) {
                        *p = format!("{new_path}/{rest}");
                    }
                }
            };
            copy.visit_mut(&mut |n| {
                for comp in &mut n.components {
                    for_each_value_mut(&mut comp.properties, &mut rewrite);
                }
                for comp in &mut n.prefab_base {
                    for_each_value_mut(&mut comp.properties, &mut rewrite);
                }
            });
        }

        parent.children.insert(idx + 1, copy);
        Some(new_uid)
    }

    /// Moves `uid` under `new_parent_uid` at optional `index`, rewriting `NodePath`
    /// properties across the map. Fails if moving the root or creating a cycle.
    ///
    /// Mirrors `Mercury::Map::ReparentNode`.
    pub fn reparent_node(
        &mut self,
        uid: u64,
        new_parent_uid: u64,
        index: Option<usize>,
    ) -> bool {
        if uid == self.root.uid || uid == new_parent_uid {
            return false;
        }
        if self.is_ancestor_of(uid, new_parent_uid) {
            return false;
        }
        if self.find_by_uid(new_parent_uid).is_none() {
            return false;
        }
        let Some(old_path) = self.path_of(uid) else {
            return false;
        };
        let Some(old_parent_uid) = self.parent_uid_of(uid) else {
            return false;
        };

        let same_parent = old_parent_uid == new_parent_uid;
        let (mut owned, old_index) = {
            let Some(old_parent) = self.find_by_uid_mut(old_parent_uid) else {
                return false;
            };
            let Some(pos) = old_parent.children.iter().position(|c| c.uid == uid) else {
                return false;
            };
            (old_parent.children.remove(pos), pos)
        };

        let target_index = match index {
            Some(mut idx) => {
                if same_parent && idx > old_index {
                    idx -= 1;
                }
                Some(idx)
            }
            None => None,
        };

        let Some(new_parent) = self.find_by_uid_mut(new_parent_uid) else {
            return false;
        };
        owned.name = unique_child_name_in(new_parent, &sanitize_node_name(&owned.name), None);
        match target_index {
            Some(idx) if idx < new_parent.children.len() => new_parent.children.insert(idx, owned),
            _ => new_parent.children.push(owned),
        }

        if let Some(new_path) = self.path_of(uid) {
            self.rewrite_node_paths(&old_path, &new_path);
        }
        true
    }

    /// Renames `uid` while keeping sibling names unique and updating `NodePath`
    /// references across the map. Returns the actual name used.
    ///
    /// Mirrors `Mercury::Map::RenameNode`.
    pub fn rename_node(&mut self, uid: u64, new_name: &str) -> Option<String> {
        let old_path = self.path_of(uid)?;
        let parent_uid = self.parent_uid_of(uid);
        let final_name = match parent_uid {
            Some(p_uid) => self.unique_child_name(p_uid, new_name, Some(uid)),
            None => sanitize_node_name(new_name),
        };
        let node = self.find_by_uid_mut(uid)?;
        node.name = final_name.clone();
        if parent_uid.is_some()
            && let Some(new_path) = self.path_of(uid)
        {
            self.rewrite_node_paths(&old_path, &new_path);
        }
        Some(final_name)
    }

    /// Rewrites `NodePath` values starting with `old_prefix` to start with `new_prefix`.
    pub fn rewrite_node_paths(&mut self, old_prefix: &str, new_prefix: &str) {
        if old_prefix == new_prefix || old_prefix == "." || old_prefix.is_empty() {
            return;
        }
        let slash_prefix = format!("{old_prefix}/");
        let mut rewrite = |value: &mut Value| {
            if let Value::NodePath(p) = value {
                if p == old_prefix {
                    *p = new_prefix.to_owned();
                } else if let Some(rest) = p.strip_prefix(&slash_prefix) {
                    *p = format!("{new_prefix}/{rest}");
                }
            }
        };
        self.visit_mut(|node| {
            for comp in &mut node.components {
                for_each_value_mut(&mut comp.properties, &mut rewrite);
            }
            for comp in &mut node.prefab_base {
                for_each_value_mut(&mut comp.properties, &mut rewrite);
            }
        });
    }

    /// Instantiates `prefab` under `parent_uid` (or root when `None`), rebasing
    /// `NodePath` values and recording `prefab_base` for override-only saving.
    ///
    /// Mirrors `Mercury::Map::AddPrefabInstance`.
    pub fn add_prefab_instance(
        &mut self,
        parent_uid: Option<u64>,
        name: &str,
        prefab_path: &str,
        prefab: &Map,
    ) -> Option<u64> {
        let uid = self.add_node(parent_uid, name, None)?;
        let instance_path = self.path_of(uid)?;
        let source_root = prefab.root();
        let node = self.find_by_uid_mut(uid)?;
        node.prefab = prefab_path.to_owned();
        node.components = source_root.components.clone();
        node.tag = source_root.tag.clone();
        node.layer = source_root.layer;
        node.active = source_root.active;
        for child in &source_root.children {
            let mut copy = child.clone();
            copy.assign_fresh_uids();
            copy.mark_from_prefab();
            node.children.push(copy);
        }
        Self::rebase_node_paths(node, &instance_path);
        node.remember_prefab_base();
        for (k, v) in &prefab.resource_types {
            self.resource_types.entry(k.clone()).or_insert_with(|| v.clone());
        }
        Some(uid)
    }

    /// Pre-order traversal over every node in the map.
    pub fn visit(&self, mut f: impl FnMut(&MapNode)) {
        self.root.visit(&mut f);
    }

    /// Mutable pre-order traversal over every node in the map.
    pub fn visit_mut(&mut self, mut f: impl FnMut(&mut MapNode)) {
        self.root.visit_mut(&mut f);
    }

    /// Total number of nodes in the map (including root).
    pub fn node_count(&self) -> usize {
        self.root.node_count()
    }
}

trait StrExt {
    fn empty_str(&self) -> bool;
}
impl StrExt for str {
    fn empty_str(&self) -> bool {
        self.is_empty()
    }
}

fn expand_prefab_into(
    node: &mut MapNode,
    instance_path: &str,
    prefab_path: &str,
    line: usize,
    prefabs: &mut Option<PrefabLoaderFn<'_>>,
    expanded_nodes: &mut usize,
) -> Result<(), MapError> {
    node.prefab = prefab_path.to_owned();
    let Some(_guard) = PrefabNestingGuard::enter() else {
        return Err(MapError::InvalidMap(format!(
            "{line}: prefabs are nested too deeply"
        )));
    };
    let Some(loader) = prefabs.as_deref_mut() else {
        // Without a loader, keep the prefab link intact so saving reproduces the file.
        return Ok(());
    };
    let Some(prefab) = loader(prefab_path) else {
        return Err(MapError::InvalidMap(format!(
            "{line}: could not load prefab {prefab_path}"
        )));
    };
    let prefab_nodes = prefab.node_count() + 1;
    if prefab_nodes > MAX_EXPANDED_NODES || *expanded_nodes > MAX_EXPANDED_NODES - prefab_nodes {
        return Err(MapError::InvalidMap(format!(
            "{line}: prefab expansion is too large"
        )));
    }
    *expanded_nodes += prefab_nodes;
    let source_root = prefab.root();
    node.components = source_root.components.clone();
    node.tag = source_root.tag.clone();
    node.layer = source_root.layer;
    node.active = source_root.active;
    for child in &source_root.children {
        let mut copy = child.clone();
        copy.mark_from_prefab();
        node.children.push(copy);
    }
    Map::rebase_node_paths(node, instance_path);
    node.remember_prefab_base();
    Ok(())
}

fn find_from<'a>(root: &'a MapNode, path: &str) -> Option<&'a MapNode> {
    if path.is_empty() || path == "." {
        return Some(root);
    }
    let mut node = root;
    for part in path.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        node = node.find_child(part)?;
    }
    Some(node)
}

fn find_from_mut<'a>(root: &'a mut MapNode, path: &str) -> Option<&'a mut MapNode> {
    if path.is_empty() || path == "." {
        return Some(root);
    }
    let mut node = root;
    for part in path.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        node = node.find_child_mut(part)?;
    }
    Some(node)
}

fn find_from_mut_with_depth<'a>(
    root: &'a mut MapNode,
    path: &str,
) -> Option<(&'a mut MapNode, usize)> {
    if path.is_empty() || path == "." {
        return Some((root, 0));
    }
    let mut node = root;
    let mut depth = 0usize;
    for part in path.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        node = node.find_child_mut(part)?;
        depth += 1;
    }
    Some((node, depth))
}

fn find_component_position(
    components: &[ComponentData],
    type_name: &str,
    mut index: usize,
) -> Option<usize> {
    for (pos, comp) in components.iter().enumerate() {
        if comp.type_name == type_name {
            if index == 0 {
                return Some(pos);
            }
            index -= 1;
        }
    }
    None
}

fn unique_child_name_in(parent: &MapNode, clean: &str, ignore_uid: Option<u64>) -> String {
    let taken = |candidate: &str| {
        parent
            .children
            .iter()
            .any(|c| Some(c.uid) != ignore_uid && c.name == candidate)
    };
    if !taken(clean) {
        return clean.to_owned();
    }
    let mut stem = clean.to_owned();
    while stem.chars().last().is_some_and(|c| c.is_ascii_digit()) {
        stem.pop();
    }
    if stem.is_empty() {
        stem = clean.to_owned();
    }
    for i in 2.. {
        let candidate = format!("{stem}{i}");
        if !taken(&candidate) {
            return candidate;
        }
    }
    unreachable!()
}

struct PendingSection {
    tag: String,
    attributes: PropertyList,
    properties: PropertyList,
}

impl PendingSection {
    fn new(tag: &str) -> Self {
        Self {
            tag: tag.to_owned(),
            attributes: PropertyList::new(),
            properties: PropertyList::new(),
        }
    }
}

fn collect_resource_ids(pending: &[PendingSection]) -> (Vec<String>, BTreeMap<String, String>) {
    let mut order = Vec::new();
    let mut ids = BTreeMap::new();
    let mut note = |value: &Value| {
        if let Value::ResourceRef(path) = value
            && !path.is_empty()
            && !ids.contains_key(path)
        {
            ids.insert(path.clone(), (order.len() + 1).to_string());
            order.push(path.clone());
        }
    };
    for section in pending {
        if let Some(instance) = section.attributes.get("instance") {
            note(instance);
        }
        for_each_value(&section.properties, &mut note);
    }
    (order, ids)
}

// ------------------------------------------------------------------ FlatBuffers ---

fn make_resource_ref<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    path: &str,
) -> WIPOffset<fbs::ResourceRef<'a>> {
    let debug_path = fbb.create_string(path);
    fbs::ResourceRef::create(
        fbb,
        &fbs::ResourceRefArgs {
            path_hash: fbs::fnv1a_64(path.as_bytes()),
            debug_path: Some(debug_path),
        },
    )
}

fn value_to_fbs<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    value: &Value,
    depth: usize,
) -> (fbs::VariantValue, Option<WIPOffset<flatbuffers::UnionWIPOffset>>) {
    if depth >= MAX_VALUE_DEPTH {
        return (fbs::VariantValue::NONE, None);
    }
    match value {
        Value::Nil | Value::Table(_) => (fbs::VariantValue::NONE, None),
        Value::Bool(v) => {
            let off = fbs::BoolValue::create(fbb, &fbs::BoolValueArgs { v: *v });
            (fbs::VariantValue::BoolValue, Some(off.as_union_value()))
        }
        Value::Int(v) => {
            let off = fbs::IntValue::create(fbb, &fbs::IntValueArgs { v: *v });
            (fbs::VariantValue::IntValue, Some(off.as_union_value()))
        }
        Value::Float(v) => {
            let off = fbs::FloatValue::create(
                fbb,
                &fbs::FloatValueArgs {
                    v: finite_f64(*v),
                },
            );
            (fbs::VariantValue::FloatValue, Some(off.as_union_value()))
        }
        Value::String(s) => {
            let s_off = fbb.create_string(s);
            let off = fbs::StringValue::create(fbb, &fbs::StringValueArgs { v: Some(s_off) });
            (fbs::VariantValue::StringValue, Some(off.as_union_value()))
        }
        Value::Vec2(v) => {
            let fv = fbs::Vec2::new(finite_f32(v.x), finite_f32(v.y));
            let off = fbs::Vec2Value::create(fbb, &fbs::Vec2ValueArgs { v: Some(&fv) });
            (fbs::VariantValue::Vec2Value, Some(off.as_union_value()))
        }
        Value::Vec3(v) => {
            let fv = fbs::Vec3::new(finite_f32(v.x), finite_f32(v.y), finite_f32(v.z));
            let off = fbs::Vec3Value::create(fbb, &fbs::Vec3ValueArgs { v: Some(&fv) });
            (fbs::VariantValue::Vec3Value, Some(off.as_union_value()))
        }
        Value::Vec4(v) => {
            let fv = fbs::Vec4::new(
                finite_f32(v.x),
                finite_f32(v.y),
                finite_f32(v.z),
                finite_f32(v.w),
            );
            let off = fbs::Vec4Value::create(fbb, &fbs::Vec4ValueArgs { v: Some(&fv) });
            (fbs::VariantValue::Vec4Value, Some(off.as_union_value()))
        }
        Value::Quat(q) => {
            let fq = fbs::Quat::new(
                finite_f32(q.x),
                finite_f32(q.y),
                finite_f32(q.z),
                finite_f32(q.w),
            );
            let off = fbs::QuatValue::create(fbb, &fbs::QuatValueArgs { v: Some(&fq) });
            (fbs::VariantValue::QuatValue, Some(off.as_union_value()))
        }
        Value::Color(c) => {
            let fc = fbs::Color::new(
                finite_f32(c.r),
                finite_f32(c.g),
                finite_f32(c.b),
                finite_f32(c.a),
            );
            let off = fbs::ColorValue::create(fbb, &fbs::ColorValueArgs { v: Some(&fc) });
            (fbs::VariantValue::ColorValue, Some(off.as_union_value()))
        }
        Value::NodePath(p) => {
            let p_off = fbb.create_string(p);
            let off =
                fbs::NodePathValue::create(fbb, &fbs::NodePathValueArgs { path: Some(p_off) });
            (fbs::VariantValue::NodePathValue, Some(off.as_union_value()))
        }
        Value::ExtResource(id) => {
            let id_off = fbb.create_string(id);
            let off =
                fbs::ExtResourceValue::create(fbb, &fbs::ExtResourceValueArgs { id: Some(id_off) });
            (
                fbs::VariantValue::ExtResourceValue,
                Some(off.as_union_value()),
            )
        }
        Value::ResourceRef(path) => {
            let off = make_resource_ref(fbb, path);
            (fbs::VariantValue::ResourceRef, Some(off.as_union_value()))
        }
        Value::Array(items) => {
            let mut boxes = Vec::with_capacity(items.len());
            for item in items {
                let (vt, vo) = value_to_fbs(fbb, item, depth + 1);
                boxes.push(fbs::VariantBox::create(
                    fbb,
                    &fbs::VariantBoxArgs {
                        value_type: vt,
                        value: vo,
                    },
                ));
            }
            let items_vec = fbb.create_vector(&boxes);
            let off = fbs::ArrayValue::create(
                fbb,
                &fbs::ArrayValueArgs {
                    items: Some(items_vec),
                },
            );
            (fbs::VariantValue::ArrayValue, Some(off.as_union_value()))
        }
    }
}

fn property_list_to_fbs<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    props: &PropertyList,
) -> WIPOffset<flatbuffers::Vector<'a, flatbuffers::ForwardsUOffset<fbs::PropertyEntry<'a>>>> {
    let mut entries = Vec::with_capacity(props.len());
    for prop in props {
        let key = fbb.create_string(&prop.key);
        let (value_type, value) = value_to_fbs(fbb, &prop.value, 0);
        entries.push(fbs::PropertyEntry::create(
            fbb,
            &fbs::PropertyEntryArgs {
                key: Some(key),
                value_type,
                value,
            },
        ));
    }
    fbb.create_vector(&entries)
}

fn fbs_variant_box_to_value(b: fbs::VariantBox<'_>, depth: usize) -> Value {
    if depth >= MAX_VALUE_DEPTH {
        return Value::Nil;
    }
    match b.value_type() {
        fbs::VariantValue::BoolValue => Value::Bool(
            b.value_as_bool_value().map(|v| v.v()).unwrap_or(false),
        ),
        fbs::VariantValue::IntValue => {
            Value::Int(b.value_as_int_value().map(|v| v.v()).unwrap_or(0))
        }
        fbs::VariantValue::FloatValue => Value::Float(finite_f64(
            b.value_as_float_value().map(|v| v.v()).unwrap_or(0.0),
        )),
        fbs::VariantValue::StringValue => Value::String(
            b.value_as_string_value()
                .and_then(|v| v.v())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::Vec2Value => {
            let v = b
                .value_as_vec_2_value()
                .and_then(|w| w.v())
                .map(|v| Vec2::new(finite_f32(v.x()), finite_f32(v.y())))
                .unwrap_or(Vec2::ZERO);
            Value::Vec2(v)
        }
        fbs::VariantValue::Vec3Value => {
            let v = b
                .value_as_vec_3_value()
                .and_then(|w| w.v())
                .map(|v| Vec3::new(finite_f32(v.x()), finite_f32(v.y()), finite_f32(v.z())))
                .unwrap_or(Vec3::ZERO);
            Value::Vec3(v)
        }
        fbs::VariantValue::Vec4Value => {
            let v = b
                .value_as_vec_4_value()
                .and_then(|w| w.v())
                .map(|v| {
                    Vec4::new(
                        finite_f32(v.x()),
                        finite_f32(v.y()),
                        finite_f32(v.z()),
                        finite_f32(v.w()),
                    )
                })
                .unwrap_or(Vec4::ZERO);
            Value::Vec4(v)
        }
        fbs::VariantValue::QuatValue => {
            let q = b
                .value_as_quat_value()
                .and_then(|w| w.v())
                .map(|v| {
                    Quat::from_xyzw(
                        finite_f32(v.x()),
                        finite_f32(v.y()),
                        finite_f32(v.z()),
                        finite_f32(v.w()),
                    )
                })
                .unwrap_or(Quat::IDENTITY);
            Value::Quat(q)
        }
        fbs::VariantValue::ColorValue => {
            let c = b
                .value_as_color_value()
                .and_then(|w| w.v())
                .map(|c| {
                    Color::new(
                        finite_f32(c.r()),
                        finite_f32(c.g()),
                        finite_f32(c.b()),
                        finite_f32(c.a()),
                    )
                })
                .unwrap_or(Color::WHITE);
            Value::Color(c)
        }
        fbs::VariantValue::NodePathValue => Value::NodePath(
            b.value_as_node_path_value()
                .and_then(|v| v.path())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::ExtResourceValue => Value::ExtResource(
            b.value_as_ext_resource_value()
                .and_then(|v| v.id())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::ResourceRef => Value::ResourceRef(
            b.value_as_resource_ref()
                .and_then(|r| r.debug_path())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::ArrayValue => {
            let mut out = Vec::new();
            if let Some(items) = b.value_as_array_value().and_then(|a| a.items()) {
                out.reserve(items.len());
                for i in 0..items.len() {
                    out.push(fbs_variant_box_to_value(items.get(i), depth + 1));
                }
            }
            Value::Array(out)
        }
        fbs::VariantValue::BytesValue => {
            let bytes = b
                .value_as_bytes_value()
                .and_then(|bv| bv.data())
                .map(|d| String::from_utf8_lossy(d.bytes()).into_owned())
                .unwrap_or_default();
            Value::String(bytes)
        }
        _ => Value::Nil,
    }
}

fn fbs_property_entry_to_value(e: fbs::PropertyEntry<'_>) -> Value {
    match e.value_type() {
        fbs::VariantValue::BoolValue => Value::Bool(
            e.value_as_bool_value().map(|v| v.v()).unwrap_or(false),
        ),
        fbs::VariantValue::IntValue => {
            Value::Int(e.value_as_int_value().map(|v| v.v()).unwrap_or(0))
        }
        fbs::VariantValue::FloatValue => Value::Float(finite_f64(
            e.value_as_float_value().map(|v| v.v()).unwrap_or(0.0),
        )),
        fbs::VariantValue::StringValue => Value::String(
            e.value_as_string_value()
                .and_then(|v| v.v())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::Vec2Value => {
            let v = e
                .value_as_vec_2_value()
                .and_then(|w| w.v())
                .map(|v| Vec2::new(finite_f32(v.x()), finite_f32(v.y())))
                .unwrap_or(Vec2::ZERO);
            Value::Vec2(v)
        }
        fbs::VariantValue::Vec3Value => {
            let v = e
                .value_as_vec_3_value()
                .and_then(|w| w.v())
                .map(|v| Vec3::new(finite_f32(v.x()), finite_f32(v.y()), finite_f32(v.z())))
                .unwrap_or(Vec3::ZERO);
            Value::Vec3(v)
        }
        fbs::VariantValue::Vec4Value => {
            let v = e
                .value_as_vec_4_value()
                .and_then(|w| w.v())
                .map(|v| {
                    Vec4::new(
                        finite_f32(v.x()),
                        finite_f32(v.y()),
                        finite_f32(v.z()),
                        finite_f32(v.w()),
                    )
                })
                .unwrap_or(Vec4::ZERO);
            Value::Vec4(v)
        }
        fbs::VariantValue::QuatValue => {
            let q = e
                .value_as_quat_value()
                .and_then(|w| w.v())
                .map(|v| {
                    Quat::from_xyzw(
                        finite_f32(v.x()),
                        finite_f32(v.y()),
                        finite_f32(v.z()),
                        finite_f32(v.w()),
                    )
                })
                .unwrap_or(Quat::IDENTITY);
            Value::Quat(q)
        }
        fbs::VariantValue::ColorValue => {
            let c = e
                .value_as_color_value()
                .and_then(|w| w.v())
                .map(|c| {
                    Color::new(
                        finite_f32(c.r()),
                        finite_f32(c.g()),
                        finite_f32(c.b()),
                        finite_f32(c.a()),
                    )
                })
                .unwrap_or(Color::WHITE);
            Value::Color(c)
        }
        fbs::VariantValue::NodePathValue => Value::NodePath(
            e.value_as_node_path_value()
                .and_then(|v| v.path())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::ExtResourceValue => Value::ExtResource(
            e.value_as_ext_resource_value()
                .and_then(|v| v.id())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::ResourceRef => Value::ResourceRef(
            e.value_as_resource_ref()
                .and_then(|r| r.debug_path())
                .unwrap_or("")
                .to_owned(),
        ),
        fbs::VariantValue::ArrayValue => {
            let mut out = Vec::new();
            if let Some(items) = e.value_as_array_value().and_then(|a| a.items()) {
                out.reserve(items.len());
                for i in 0..items.len() {
                    out.push(fbs_variant_box_to_value(items.get(i), 1));
                }
            }
            Value::Array(out)
        }
        fbs::VariantValue::BytesValue => {
            let bytes = e
                .value_as_bytes_value()
                .and_then(|bv| bv.data())
                .map(|d| String::from_utf8_lossy(d.bytes()).into_owned())
                .unwrap_or_default();
            Value::String(bytes)
        }
        _ => Value::Nil,
    }
}

fn fbs_to_property_list(
    entries: Option<flatbuffers::Vector<'_, flatbuffers::ForwardsUOffset<fbs::PropertyEntry<'_>>>>,
) -> PropertyList {
    let mut out = PropertyList::new();
    let Some(entries) = entries else {
        return out;
    };
    for i in 0..entries.len() {
        let entry = entries.get(i);
        let Some(key) = entry.key() else {
            continue;
        };
        out.set(key, fbs_property_entry_to_value(entry));
    }
    out
}

// ------------------------------------------------------------------ DataAsset (.masset) ---

/// In-memory model of a `.masset` file, mirroring `Mercury::Asset`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct DataAsset {
    #[serde(rename = "type")]
    pub asset_type: String,
    pub path: String,
    pub properties: PropertyList,
}

impl DataAsset {
    pub fn new(asset_type: impl Into<String>, path: impl Into<String>) -> Self {
        Self {
            asset_type: asset_type.into(),
            path: path.into(),
            properties: PropertyList::new(),
        }
    }

    /// Parses a `.masset` TOML format 2 document from text.
    pub fn load_from_str(source: &str, res_path: impl Into<String>) -> Result<Self, MapError> {
        let mut document = parse(source).map_err(|e| MapError::Parse(e.to_string()))?;
        let Some(header) = document.find_mut("masset") else {
            return Err(MapError::InvalidMap(
                "missing [masset] header with format = 2".to_owned(),
            ));
        };
        accept_misplaced_keys(header, &MASSET_KEYS);
        let asset_type = header.attributes.get_string("type", "");
        let properties = header.properties.clone();
        Ok(Self {
            asset_type,
            path: res_path.into(),
            properties,
        })
    }

    /// Loads a `.masset` file from disk.
    pub fn load_from_file(
        path: impl AsRef<Path>,
        res_path: impl Into<String>,
    ) -> Result<Self, MapError> {
        let path = path.as_ref();
        let text = fs::read_to_string(path).map_err(|source| MapError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        Self::load_from_str(&text, res_path)
    }

    /// Builds the canonical `mtext::Document` for this `.masset`.
    pub fn to_document(&self) -> Document {
        let mut doc = Document::new();
        let header = doc.add("masset");
        header.attributes.set("type", self.asset_type.clone());
        header.attributes.set("format", MAP_FORMAT_VERSION);
        header.properties = self.properties.clone();
        doc
    }

    /// Serializes this `.masset` canonically to TOML format 2.
    pub fn save_to_string(&self) -> String {
        write(&self.to_document())
    }

    /// Atomically writes this `.masset` to disk.
    pub fn save(&self, path: impl AsRef<Path>) -> Result<(), MapError> {
        save_file(path, &self.to_document())?;
        Ok(())
    }

    /// Cooks this `.masset` directly in memory to a FlatBuffers `CookedAsset` (`"MAST"`).
    pub fn cook_to_fbs(&self) -> Vec<u8> {
        let mut fbb = FlatBufferBuilder::with_capacity(512);
        let ty = fbb.create_string(&self.asset_type);
        let res = if self.path.is_empty() {
            None
        } else {
            Some(make_resource_ref(&mut fbb, &self.path))
        };
        let mut dep_paths: Vec<String> = Vec::new();
        for_each_value(&self.properties, &mut |v| {
            if let Value::ResourceRef(p) = v
                && !p.is_empty()
                && !dep_paths.contains(p)
            {
                dep_paths.push(p.clone());
            }
        });
        let dep_refs: Vec<_> = dep_paths
            .iter()
            .map(|p| make_resource_ref(&mut fbb, p))
            .collect();
        let deps = if dep_refs.is_empty() {
            None
        } else {
            Some(fbb.create_vector(&dep_refs))
        };
        let props = property_list_to_fbs(&mut fbb, &self.properties);
        let cooked = fbs::CookedAsset::create(
            &mut fbb,
            &fbs::CookedAssetArgs {
                format_version: MAP_FORMAT_VERSION as u32,
                type_name: Some(ty),
                type_hash: fbs::fnv1a_64(self.asset_type.as_bytes()),
                resource: res,
                properties: Some(props),
                dependencies: deps,
            },
        );
        fbs::finish_cooked_asset_buffer(&mut fbb, cooked);
        fbb.finished_data().to_vec()
    }

    /// Loads a `.masset` from a cooked FlatBuffers `CookedAsset` (`"MAST"`) buffer.
    pub fn load_cooked(data: &[u8]) -> Result<Self, MapError> {
        if data.len() < 8 || !fbs::cooked_asset_buffer_has_identifier(data) {
            return Err(MapError::Cooked(
                "invalid cooked asset buffer identifier".to_owned(),
            ));
        }
        let cooked = fbs::root_as_cooked_asset(data)
            .map_err(|e| MapError::Cooked(format!("corrupted cooked asset payload: {e}")))?;
        Ok(Self {
            asset_type: cooked.type_name().unwrap_or("").to_owned(),
            path: cooked
                .resource()
                .and_then(|r| r.debug_path())
                .unwrap_or("")
                .to_owned(),
            properties: fbs_to_property_list(cooked.properties()),
        })
    }
}

// ------------------------------------------------------------------ Hierarchy & Queries ---

/// One row in the flat pre-order Hierarchy panel snapshot.
///
/// Matches `editor_gpui/crates/mercury-editor/src/ffi.rs::HierarchyNode` and
/// `me_get_hierarchy_json`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct HierarchyNode {
    pub uid: u64,
    pub parent_uid: u64,
    pub depth: usize,
    pub name: String,
    pub path: String,
    pub active: bool,
    pub has_children: bool,
    pub component_count: usize,
}

/// Built-in node creation presets, matching `EditorScene::Preset` IDs `0..=12`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum NodePreset {
    Empty = 0,
    Cube = 1,
    Sphere = 2,
    Capsule = 3,
    Cylinder = 4,
    Plane = 5,
    Quad = 6,
    Sprite = 7,
    DirectionalLight = 8,
    Camera = 9,
    PointLight = 10,
    AreaLight = 11,
    LightProbeVolume = 12,
}

impl NodePreset {
    pub const fn from_id(id: i32) -> Self {
        match id {
            1 => Self::Cube,
            2 => Self::Sphere,
            3 => Self::Capsule,
            4 => Self::Cylinder,
            5 => Self::Plane,
            6 => Self::Quad,
            7 => Self::Sprite,
            8 => Self::DirectionalLight,
            9 => Self::Camera,
            10 => Self::PointLight,
            11 => Self::AreaLight,
            12 => Self::LightProbeVolume,
            _ => Self::Empty,
        }
    }

    pub const fn default_name(self) -> &'static str {
        match self {
            Self::Empty => "Node",
            Self::Cube => "Cube",
            Self::Sphere => "Sphere",
            Self::Capsule => "Capsule",
            Self::Cylinder => "Cylinder",
            Self::Plane => "Plane",
            Self::Quad => "Quad",
            Self::Sprite => "Sprite",
            Self::DirectionalLight => "DirectionalLight",
            Self::Camera => "Camera",
            Self::PointLight => "PointLight",
            Self::AreaLight => "AreaLight",
            Self::LightProbeVolume => "LightProbeVolume",
        }
    }
}

/// Selector referencing one node by UID or path (matching `Mercury::rpc::NodeSelector`).
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum NodeSelector {
    Uid(u64),
    Path(String),
}

impl NodeSelector {
    /// Parses `{"uid": <number or decimal string>}` or `{"path": "Root/Child"}`.
    pub fn from_json(value: &JsonValue) -> Result<Self, String> {
        const FORMS: &str =
            "a node ref is {\"uid\": <number or string>} or {\"path\": \"Root/Child/Grandchild\"}";
        let Some(obj) = value.as_object() else {
            return Err(format!("invalid node ref {value}: {FORMS}"));
        };
        let has_uid = obj.contains_key("uid");
        let has_path = obj.contains_key("path");
        if has_uid == has_path {
            return Err(format!(
                "invalid node ref {value}: give exactly one of \"uid\" and \"path\"; {FORMS}"
            ));
        }
        if has_uid {
            let raw = &obj["uid"];
            let uid = if let Some(u) = raw.as_u64() {
                u
            } else if let Some(s) = raw.as_str() {
                if s.is_empty() {
                    return Err(format!(
                        "invalid node ref {value}: \"uid\" must be a non-negative integer or a decimal string"
                    ));
                }
                s.parse::<u64>().map_err(|_| {
                    format!(
                        "invalid node ref {value}: \"uid\" must be a non-negative integer or a decimal string"
                    )
                })?
            } else {
                return Err(format!(
                    "invalid node ref {value}: \"uid\" must be a non-negative integer or a decimal string"
                ));
            };
            Ok(Self::Uid(uid))
        } else {
            let Some(path) = obj["path"].as_str() else {
                return Err(format!(
                    "invalid node ref {value}: \"path\" must be a non-empty string like \"Root/Child\""
                ));
            };
            if path.is_empty() {
                return Err(format!(
                    "invalid node ref {value}: \"path\" must be a non-empty string like \"Root/Child\""
                ));
            }
            Ok(Self::Path(path.to_owned()))
        }
    }
}

/// Error returned when resolving a [`NodeSelector`] fails, with an optional did-you-mean suggestion.
#[derive(Debug, Clone, PartialEq, Eq, Error)]
#[error("{message}")]
pub struct NodeResolveError {
    pub message: String,
    pub suggestion: Option<String>,
}

/// Multi-criteria query for [`EditorScene::find_nodes`].
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct NodeQuery {
    #[serde(default)]
    pub name_glob: Option<String>,
    #[serde(default)]
    pub component: Option<String>,
    #[serde(default)]
    pub tag: Option<String>,
    #[serde(default)]
    pub path_prefix: Option<String>,
    #[serde(default)]
    pub limit: Option<usize>,
}

/// Result of [`EditorScene::find_nodes`].
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct FindNodesResult {
    pub nodes: Vec<JsonValue>,
    pub truncated: bool,
}

/// ASCII case-insensitive glob match (`*` = any run, `?` = single char),
/// matching `GlobMatch` in `editor/rpc/tools/scene_read.cc`.
pub fn glob_match(pattern: &str, text: &str) -> bool {
    let p: Vec<u8> = pattern.bytes().collect();
    let t: Vec<u8> = text.bytes().collect();
    let (mut pi, mut ti) = (0usize, 0usize);
    let mut star: Option<usize> = None;
    let mut star_ti = 0usize;
    while ti < t.len() {
        if pi < p.len() && (p[pi] == b'?' || p[pi].eq_ignore_ascii_case(&t[ti])) {
            pi += 1;
            ti += 1;
        } else if pi < p.len() && p[pi] == b'*' {
            star = Some(pi);
            pi += 1;
            star_ti = ti;
        } else if let Some(s) = star {
            pi = s + 1;
            star_ti += 1;
            ti = star_ti;
        } else {
            return false;
        }
    }
    while pi < p.len() && p[pi] == b'*' {
        pi += 1;
    }
    pi == p.len()
}

// ------------------------------------------------------------------ EditorScene ---

/// Authoritative Rust scene editing controller wrapping a [`Map`], per-client
/// tagged [`UndoStack`], selection state, dirty flag, and monotonic revision counters.
#[derive(Debug, Clone)]
pub struct EditorScene {
    map: Map,
    map_path: String,
    project_root: Option<PathBuf>,
    undo: UndoStack<Map>,
    dirty: bool,
    selected_uid: u64,
    selected_asset: String,
    map_revision: u64,
    selection_revision: u64,
    hierarchy_revision: u64,
    view_revision: u64,
    schema_revision: u64,
}

impl Default for EditorScene {
    fn default() -> Self {
        Self::new()
    }
}

impl EditorScene {
    /// Creates a new scene with an empty default [`Map`].
    pub fn new() -> Self {
        Self::with_map(Map::new(), "")
    }

    /// Creates a new scene seeded with `map` and `map_path`.
    pub fn with_map(map: Map, map_path: impl Into<String>) -> Self {
        let undo = UndoStack::new(map.clone());
        Self {
            map,
            map_path: map_path.into(),
            project_root: None,
            undo,
            dirty: false,
            selected_uid: 0,
            selected_asset: String::new(),
            map_revision: 1,
            selection_revision: 1,
            hierarchy_revision: 1,
            view_revision: 1,
            schema_revision: 1,
        }
    }

    pub fn map(&self) -> &Map {
        &self.map
    }

    pub fn map_mut(&mut self) -> &mut Map {
        &mut self.map
    }

    pub fn map_path(&self) -> &str {
        &self.map_path
    }

    pub fn project_root(&self) -> Option<&Path> {
        self.project_root.as_deref()
    }

    pub fn set_project_root(&mut self, root: Option<PathBuf>) {
        self.project_root = root;
    }

    pub fn is_dirty(&self) -> bool {
        self.dirty
    }

    pub fn set_dirty(&mut self, dirty: bool) {
        self.dirty = dirty;
    }

    pub fn map_revision(&self) -> u64 {
        self.map_revision
    }

    pub fn selection_revision(&self) -> u64 {
        self.selection_revision
    }

    pub fn hierarchy_revision(&self) -> u64 {
        self.hierarchy_revision
    }

    pub fn view_revision(&self) -> u64 {
        self.view_revision
    }

    pub fn schema_revision(&self) -> u64 {
        self.schema_revision
    }

    pub fn bump_schema_revision(&mut self) {
        self.schema_revision += 1;
    }

    pub fn bump_selection_revision(&mut self) {
        self.selection_revision += 1;
    }

    pub fn notify_hierarchy_changed(&mut self) {
        self.hierarchy_revision += 1;
    }

    pub fn request_view_redraw(&mut self) {
        self.view_revision += 1;
    }

    // -- File I/O --

    /// Loads a map from `project_root` at `res_path` (`"res://..."`), resetting undo history.
    pub fn open_map(&mut self, project_root: &Path, res_path: &str) -> Result<(), MapError> {
        let abs = resolve_res_path(project_root, res_path)
            .ok_or_else(|| MapError::InvalidResPath(res_path.to_owned()))?;
        let loaded = Map::load_from_file(&abs, Some(project_root))?;
        self.project_root = Some(project_root.to_path_buf());
        self.install_loaded_map(loaded, res_path);
        Ok(())
    }

    /// Loads a map from TOML text, resetting undo history and selection.
    pub fn load_map_str(
        &mut self,
        source: &str,
        map_path: impl Into<String>,
    ) -> Result<(), MapError> {
        let loaded = Map::load_from_str(source)?;
        self.install_loaded_map(loaded, &map_path.into());
        Ok(())
    }

    fn install_loaded_map(&mut self, loaded: Map, res_path: &str) {
        self.map = loaded;
        self.map_path = res_path.to_owned();
        self.undo.reset(self.map.clone());
        self.dirty = false;
        self.selected_uid = 0;
        self.selected_asset.clear();
        self.selection_revision += 1;
        self.map_revision += 1;
        self.hierarchy_revision += 1;
        self.view_revision += 1;
    }

    /// Commits any open edit and saves the current map to `project_root` at `self.map_path`.
    pub fn save_map(&mut self, project_root: &Path) -> Result<(), MapError> {
        self.commit_edit();
        if self.map_path.is_empty() {
            return Err(MapError::InvalidResPath("map has no path".to_owned()));
        }
        let abs = resolve_res_path(project_root, &self.map_path)
            .ok_or_else(|| MapError::InvalidResPath(self.map_path.clone()))?;
        self.map.save(&abs)?;
        self.dirty = false;
        self.map_revision += 1;
        Ok(())
    }

    /// Saves the current map to a new `res://` path and updates `self.map_path`.
    pub fn save_map_as(&mut self, project_root: &Path, res_path: &str) -> Result<(), MapError> {
        self.commit_edit();
        let abs = resolve_res_path(project_root, res_path)
            .ok_or_else(|| MapError::InvalidResPath(res_path.to_owned()))?;
        self.map.save(&abs)?;
        self.map_path = res_path.to_owned();
        self.dirty = false;
        self.map_revision += 1;
        Ok(())
    }

    /// Extracts `uid` as a standalone prefab and writes it to `res_path` under `project_root`.
    pub fn save_subtree_as_prefab(
        &self,
        project_root: &Path,
        uid: u64,
        res_path: &str,
    ) -> Result<Map, MapError> {
        let abs = resolve_res_path(project_root, res_path)
            .ok_or_else(|| MapError::InvalidResPath(res_path.to_owned()))?;
        let prefab = self
            .map
            .extract_subtree_as_prefab(uid)
            .ok_or_else(|| MapError::NodeNotFound(format!("uid {uid}")))?;
        prefab.save_prefab(&abs)?;
        Ok(prefab)
    }

    /// Cooks the current map in memory to a FlatBuffers `CookedMap` (`"MMAP"`).
    pub fn cook_to_fbs(&self, project_root: Option<&Path>) -> Vec<u8> {
        self.map
            .cook_to_fbs(project_root.or(self.project_root.as_deref()))
    }

    // -- Selection --

    pub fn selected_uid(&self) -> u64 {
        self.selected_uid
    }

    pub fn selected_asset(&self) -> &str {
        &self.selected_asset
    }

    pub fn selected_node(&self) -> Option<&MapNode> {
        if self.selected_uid == 0 {
            None
        } else {
            self.map.find_by_uid(self.selected_uid)
        }
    }

    pub fn selected_node_mut(&mut self) -> Option<&mut MapNode> {
        let uid = self.selected_uid;
        if uid == 0 {
            None
        } else {
            self.map.find_by_uid_mut(uid)
        }
    }

    /// Selects a node by UID (`None` or `Some(0)` clears node selection).
    pub fn select(&mut self, uid: Option<u64>) {
        let next = uid
            .filter(|&id| id != 0 && self.map.find_by_uid(id).is_some())
            .unwrap_or(0);
        if next == self.selected_uid && self.selected_asset.is_empty() {
            return;
        }
        self.selected_uid = next;
        if next != 0 {
            self.selected_asset.clear();
        }
        self.selection_revision += 1;
        self.view_revision += 1;
    }

    /// Selects a project asset (`res://...`), clearing node selection.
    pub fn select_asset(&mut self, res_path: impl Into<String>) {
        let res_path = res_path.into();
        if self.selected_asset == res_path && self.selected_uid == 0 {
            return;
        }
        self.selected_asset = res_path;
        self.selected_uid = 0;
        self.selection_revision += 1;
        self.view_revision += 1;
    }

    // -- Undo / Redo & Source Tagging --

    pub fn undo_stack(&self) -> &UndoStack<Map> {
        &self.undo
    }

    pub fn active_edit_source(&self) -> &str {
        self.undo.active_source()
    }

    pub fn set_edit_source(&mut self, source: impl Into<String>) -> String {
        self.undo.set_active_source(source)
    }

    /// Executes `f` with `source` temporarily active on the undo stack.
    pub fn with_edit_source<R>(
        &mut self,
        source: impl Into<String>,
        f: impl FnOnce(&mut Self) -> R,
    ) -> R {
        let prev = self.undo.set_active_source(source);
        let result = f(self);
        self.undo.set_active_source(prev);
        result
    }

    pub fn begin_edit(&mut self, key: Option<&str>) {
        self.undo.begin_edit(key);
    }

    pub fn commit_edit(&mut self) {
        self.undo.commit_edit(&self.map);
    }

    /// Records a scene mutation on the undo stack and bumps `map_revision` & `view_revision`.
    pub fn mark_changed(&mut self, description: impl Into<String>, coalesced: bool) {
        self.undo.record_change(&self.map, description, coalesced);
        self.dirty = true;
        self.map_revision += 1;
        self.view_revision += 1;
    }

    /// Records a scene mutation with an explicit coalescing key.
    pub fn mark_changed_with_key(&mut self, description: impl Into<String>, key: Option<&str>) {
        self.undo
            .record_change_with_key(&self.map, description, key);
        self.dirty = true;
        self.map_revision += 1;
        self.view_revision += 1;
    }

    pub fn can_undo(&self) -> bool {
        self.undo.can_undo()
    }

    pub fn can_redo(&self) -> bool {
        self.undo.can_redo()
    }

    pub fn undo(&mut self) -> Option<UndoHistoryEntry> {
        let meta = self.undo.undo(&mut self.map)?;
        self.dirty = true;
        self.selection_revision += 1;
        self.map_revision += 1;
        self.hierarchy_revision += 1;
        self.view_revision += 1;
        Some(meta)
    }

    pub fn redo(&mut self) -> Option<UndoHistoryEntry> {
        let meta = self.undo.redo(&mut self.map)?;
        self.dirty = true;
        self.selection_revision += 1;
        self.map_revision += 1;
        self.hierarchy_revision += 1;
        self.view_revision += 1;
        Some(meta)
    }

    /// Reverts the contiguous trailing undo steps made by an agent client.
    pub fn revert_client_session(&mut self, client: Option<&str>) -> RevertResult {
        let res = self.undo.revert_client_session(&mut self.map, client);
        if res.ok && res.steps_reverted > 0 {
            self.dirty = true;
            self.selection_revision += 1;
            self.map_revision += 1;
            self.hierarchy_revision += 1;
            self.view_revision += 1;
        }
        res
    }

    // -- Scene Editing Mutations --

    /// Creates a node with a `Transform` component, selects it, and records an undo step.
    pub fn create_node(&mut self, parent_uid: Option<u64>, name: &str) -> Option<u64> {
        let uid = self.map.add_node(parent_uid, name, None)?;
        if let Some(node) = self.map.find_by_uid_mut(uid) {
            node.components.push(ComponentData::new("Transform"));
        }
        self.select(Some(uid));
        self.mark_changed(format!("Create node {name}"), false);
        self.hierarchy_revision += 1;
        Some(uid)
    }

    /// Creates a preset GameObject (Cube, Sphere, Camera, Lights, etc.) matching `EditorScene::CreatePreset`.
    pub fn create_preset(&mut self, parent_uid: Option<u64>, preset: NodePreset) -> Option<u64> {
        let has_existing_camera = if preset == NodePreset::Camera {
            let mut found = false;
            self.map.visit(|n| {
                if n.find_component("Camera").is_some() {
                    found = true;
                }
            });
            found
        } else {
            false
        };

        let uid = self.map.add_node(parent_uid, preset.default_name(), None)?;
        let node = self.map.find_by_uid_mut(uid)?;

        let mut rotation = Vec3::ZERO;
        let mut scale = Vec3::ONE;

        let make_mesh = |shape: Option<&str>| {
            let mut comp = ComponentData::new("MeshRenderer");
            if let Some(s) = shape {
                comp.properties.set("mesh", s.to_owned());
            }
            comp
        };

        match preset {
            NodePreset::Empty => {}
            NodePreset::Cube => {
                node.components.push(make_mesh(None));
                node.components.push(ComponentData::new("BoxCollider"));
            }
            NodePreset::Sphere => {
                node.components.push(make_mesh(Some("sphere")));
                node.components.push(ComponentData::new("SphereCollider"));
            }
            NodePreset::Capsule => {
                node.components.push(make_mesh(Some("capsule")));
                node.components.push(ComponentData::new("CapsuleCollider"));
            }
            NodePreset::Cylinder => {
                node.components.push(make_mesh(Some("cylinder")));
                node.components.push(ComponentData::new("CylinderCollider"));
            }
            NodePreset::Plane => {
                node.components.push(make_mesh(Some("plane")));
                let mut col = ComponentData::new("BoxCollider");
                col.properties.set("size", Vec3::new(1.0, 0.01, 1.0));
                node.components.push(col);
                scale = Vec3::new(10.0, 1.0, 10.0);
            }
            NodePreset::Quad => {
                node.components.push(make_mesh(Some("quad")));
            }
            NodePreset::Sprite => {
                node.components.push(ComponentData::new("SpriteRenderer"));
            }
            NodePreset::DirectionalLight => {
                rotation = Vec3::new(-50.0, -30.0, 0.0);
                node.components.push(ComponentData::new("DirectionalLight"));
            }
            NodePreset::PointLight => {
                node.components.push(ComponentData::new("PointLight"));
            }
            NodePreset::AreaLight => {
                rotation = Vec3::new(-90.0, 0.0, 0.0);
                node.components.push(ComponentData::new("AreaLight"));
            }
            NodePreset::LightProbeVolume => {
                node.components.push(ComponentData::new("LightProbeVolume"));
            }
            NodePreset::Camera => {
                let mut cam = ComponentData::new("Camera");
                if has_existing_camera {
                    cam.properties.set("current", false);
                }
                node.components.push(cam);
            }
        }

        let mut tf = ComponentData::new("Transform");
        if rotation != Vec3::ZERO {
            tf.properties.set("rotation", rotation);
        }
        if scale != Vec3::ONE {
            tf.properties.set("scale", scale);
        }
        node.components.insert(0, tf);

        self.select(Some(uid));
        self.mark_changed(format!("Create {}", preset.default_name()), false);
        self.hierarchy_revision += 1;
        Some(uid)
    }

    pub fn rename_node(&mut self, uid: u64, new_name: &str) -> Option<String> {
        if new_name.is_empty() {
            return None;
        }
        if self.map.find_by_uid(uid).is_some_and(|n| n.name == new_name) {
            return None;
        }
        let actual = self.map.rename_node(uid, new_name)?;
        self.mark_changed(format!("Rename node to {actual}"), false);
        self.hierarchy_revision += 1;
        Some(actual)
    }

    pub fn reparent_node(
        &mut self,
        uid: u64,
        new_parent_uid: u64,
        index: Option<usize>,
    ) -> bool {
        let target_parent = if new_parent_uid == 0 {
            self.map.root().uid
        } else {
            new_parent_uid
        };
        if !self.map.reparent_node(uid, target_parent, index) {
            return false;
        }
        self.mark_changed("Reparent node", false);
        self.hierarchy_revision += 1;
        true
    }

    pub fn delete_node(&mut self, uid: u64) -> bool {
        if uid == self.map.root().uid {
            return false;
        }
        let parent_uid = self.map.parent_uid_of(uid);
        if !self.map.remove_node(uid) {
            return false;
        }
        if self.selected_uid == uid {
            self.select(parent_uid);
        }
        self.mark_changed("Delete node", false);
        self.hierarchy_revision += 1;
        true
    }

    pub fn delete_selected(&mut self) -> bool {
        if self.selected_uid == 0 {
            return false;
        }
        self.delete_node(self.selected_uid)
    }

    pub fn duplicate_node(&mut self, uid: u64) -> Option<u64> {
        let copy_uid = self.map.duplicate_node(uid)?;
        self.select(Some(copy_uid));
        self.mark_changed("Duplicate node", false);
        self.hierarchy_revision += 1;
        Some(copy_uid)
    }

    pub fn duplicate_selected(&mut self) -> Option<u64> {
        if self.selected_uid == 0 {
            return None;
        }
        self.duplicate_node(self.selected_uid)
    }

    pub fn set_node_tag(&mut self, uid: u64, tag: impl Into<String>) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        node.tag = tag.into();
        self.mark_changed("Set node tag", false);
        true
    }

    pub fn set_node_layer(&mut self, uid: u64, layer: i32) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        node.layer = layer;
        self.mark_changed("Set node layer", false);
        true
    }

    pub fn set_node_active(&mut self, uid: u64, active: bool) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        node.active = active;
        self.mark_changed("Set node active", false);
        self.hierarchy_revision += 1;
        true
    }

    pub fn set_node_transform(
        &mut self,
        uid: u64,
        pos: Vec3,
        rot: Vec3,
        scale: Vec3,
        coalesced: bool,
    ) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        let Some(tf) = node.find_component_mut("Transform") else {
            return false;
        };
        tf.properties.set("position", pos);
        tf.properties.set("rotation", rot);
        tf.properties.set("scale", scale);
        self.mark_changed("Edit Transform", coalesced);
        true
    }

    pub fn add_component(&mut self, uid: u64, comp_type: impl Into<String>) -> bool {
        let comp_type = comp_type.into();
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        if node.find_component(&comp_type).is_some() {
            return false;
        }
        node.components.push(ComponentData::new(comp_type.clone()));
        self.mark_changed(format!("Add component {comp_type}"), false);
        self.hierarchy_revision += 1;
        true
    }

    pub fn remove_component(&mut self, uid: u64, comp_index: usize) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        if comp_index >= node.components.len() {
            return false;
        }
        let removed_type = node.components.remove(comp_index).type_name;
        self.mark_changed(format!("Remove component {removed_type}"), false);
        self.hierarchy_revision += 1;
        true
    }

    pub fn move_component(&mut self, uid: u64, from: usize, to: usize) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        if from >= node.components.len() || to >= node.components.len() || from == to {
            return false;
        }
        node.components.swap(from, to);
        self.mark_changed("Reorder components", false);
        true
    }

    pub fn reset_component_to_defaults(&mut self, uid: u64, comp_index: usize) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        if comp_index >= node.components.len() {
            return false;
        }
        node.components[comp_index].properties.clear();
        self.mark_changed("Reset component to defaults", false);
        true
    }

    pub fn reset_component_property(
        &mut self,
        uid: u64,
        comp_index: usize,
        prop_name: &str,
    ) -> bool {
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        if comp_index >= node.components.len() {
            return false;
        }
        node.components[comp_index].properties.remove(prop_name);
        self.mark_changed(format!("Reset property {prop_name}"), false);
        true
    }

    pub fn set_component_property(
        &mut self,
        uid: u64,
        comp_index: usize,
        prop_name: impl Into<String>,
        value: Value,
        coalesced: bool,
    ) -> bool {
        let prop_name = prop_name.into();
        let Some(node) = self.map.find_by_uid_mut(uid) else {
            return false;
        };
        if comp_index >= node.components.len() {
            return false;
        }
        node.components[comp_index]
            .properties
            .set(prop_name.clone(), value);
        self.mark_changed(format!("Edit property {prop_name}"), coalesced);
        true
    }

    // -- Hierarchy & RPC Snapshots / Queries --

    /// Builds the flat pre-order Hierarchy list matching `me_get_hierarchy_json`.
    pub fn to_hierarchy(&self) -> Vec<HierarchyNode> {
        let mut out = Vec::with_capacity(self.map.node_count());
        fn walk(
            node: &MapNode,
            parent_uid: u64,
            depth: usize,
            path: &str,
            out: &mut Vec<HierarchyNode>,
        ) {
            out.push(HierarchyNode {
                uid: node.uid,
                parent_uid,
                depth,
                name: node.name.clone(),
                path: path.to_owned(),
                active: node.active,
                has_children: !node.children.is_empty(),
                component_count: node.components.len(),
            });
            for child in &node.children {
                let child_path = if path == "." {
                    child.name.clone()
                } else {
                    format!("{path}/{}", child.name)
                };
                walk(child, node.uid, depth + 1, &child_path, out);
            }
        }
        walk(self.map.root(), 0, 0, ".", &mut out);
        out
    }

    /// Serializes [`Self::to_hierarchy`] as a JSON array matching `me_get_hierarchy_json`.
    pub fn to_hierarchy_json(&self) -> JsonValue {
        serde_json::to_value(self.to_hierarchy()).unwrap_or_else(|_| json!([]))
    }

    /// Resolves a [`NodeSelector`] against this scene's map, returning a
    /// did-you-mean suggestion on failure (mirrors `Mercury::rpc::ResolveNode`).
    pub fn resolve_node(&self, selector: &NodeSelector) -> Result<&MapNode, NodeResolveError> {
        match selector {
            NodeSelector::Uid(uid) => {
                if let Some(node) = self.map.find_by_uid(*uid) {
                    return Ok(node);
                }
                let mut uids = Vec::new();
                self.map.visit(|n| uids.push(n.uid.to_string()));
                let best = suggest(&uid.to_string(), &uids, 1).into_iter().next();
                let hint = best
                    .as_deref()
                    .map(|b| format!(" (did you mean uid {b}?)"))
                    .unwrap_or_default();
                Err(NodeResolveError {
                    message: format!(
                        "node ref {{\"uid\":{uid}}} not found: no node has uid {uid}{hint}"
                    ),
                    suggestion: best,
                })
            }
            NodeSelector::Path(path) => {
                let root = self.map.root();
                if path == &root.name {
                    return Ok(root);
                }
                let root_prefix = format!("{}/", root.name);
                if let Some(rel) = path.strip_prefix(&root_prefix)
                    && let Some(node) = self.map.find_node(rel)
                {
                    return Ok(node);
                }
                if let Some(node) = self.map.find_node(path) {
                    return Ok(node);
                }

                let mut all_paths = Vec::new();
                self.map.visit(|n| {
                    if let Some(fp) = self.map.full_path_of(n.uid) {
                        all_paths.push(fp);
                    }
                });
                let best = suggest(path, &all_paths, 1).into_iter().next();
                let hint = best
                    .as_deref()
                    .map(|b| format!(" (did you mean \"{b}\"?)"))
                    .unwrap_or_default();
                Err(NodeResolveError {
                    message: format!(
                        "node ref {{\"path\":\"{path}\"}} not found: no node at path \"{path}\"{hint}"
                    ),
                    suggestion: best,
                })
            }
        }
    }

    /// Formats a single [`MapNode`] into the RPC JSON representation (`Mercury::rpc::NodeToJson`).
    pub fn node_to_json(&self, node: &MapNode, include_components: bool) -> JsonValue {
        let full_path = self
            .map
            .full_path_of(node.uid)
            .unwrap_or_else(|| node.name.clone());
        let node_path = self
            .map
            .path_of(node.uid)
            .unwrap_or_else(|| ".".to_owned());
        let parent_uid = self.map.parent_uid_of(node.uid);
        let (pos, euler, scale) = node.transform();
        let quat = euler_degrees_to_quat(euler);

        let mut out = json!({
            "name": node.name,
            "uid": node.uid,
            "path": full_path,
            "node_path": node_path,
            "parent_uid": parent_uid,
            "child_count": node.children.len(),
            "transform": {
                "position": [pos.x, pos.y, pos.z],
                "rotation": [quat.x, quat.y, quat.z, quat.w],
                "euler_degrees": [euler.x, euler.y, euler.z],
                "scale": [scale.x, scale.y, scale.z],
            },
        });

        if include_components {
            let comps: Vec<JsonValue> = node
                .components
                .iter()
                .map(|comp| {
                    let mut props = serde_json::Map::new();
                    for prop in &comp.properties {
                        props.insert(prop.key.clone(), mtext_value_to_json(&prop.value));
                    }
                    json!({
                        "type": comp.type_name,
                        "props": props,
                    })
                })
                .collect();
            out["components"] = JsonValue::Array(comps);
        }
        out
    }

    /// Multi-node query mirroring `Mercury` RPC `find_nodes`.
    ///
    /// If `schema` is provided and no node matches a `component` filter that isn't
    /// registered in `schema`, returns an error with a did-you-mean suggestion.
    pub fn find_nodes(
        &self,
        query: &NodeQuery,
        schema: Option<&SchemaRegistry>,
    ) -> Result<FindNodesResult, NodeResolveError> {
        let limit = query
            .limit
            .unwrap_or(DEFAULT_QUERY_LIMIT)
            .clamp(1, MAX_QUERY_LIMIT);

        let mut nodes = Vec::new();
        let mut truncated = false;
        let mut matches = 0usize;

        self.map.visit(|node| {
            if truncated {
                return;
            }
            if let Some(ref glob) = query.name_glob
                && !glob_match(glob, &node.name)
            {
                return;
            }
            if let Some(ref tag) = query.tag
                && &node.tag != tag
            {
                return;
            }
            if let Some(ref comp) = query.component
                && node.find_component(comp).is_none()
            {
                return;
            }
            if let Some(ref prefix) = query.path_prefix {
                let full = self
                    .map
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
            nodes.push(self.node_to_json(node, false));
        });

        if matches == 0
            && let (Some(comp), Some(reg)) = (query.component.as_deref(), schema)
            && reg.find_component(comp).is_none()
        {
            let names: Vec<String> = reg
                .components()
                .into_iter()
                .map(|c| c.name.clone())
                .collect();
            let best = suggest(comp, &names, 1).into_iter().next();
            let hint = best
                .as_deref()
                .map(|b| format!(" (did you mean \"{b}\"?)"))
                .unwrap_or_default();
            return Err(NodeResolveError {
                message: format!("unknown component type \"{comp}\"{hint}"),
                suggestion: best,
            });
        }

        Ok(FindNodesResult { nodes, truncated })
    }

    /// Resolves a node and serializes it to JSON, mirroring RPC `get_node`.
    pub fn get_node(
        &self,
        selector: &NodeSelector,
        include_components: bool,
        include_children: bool,
    ) -> Result<JsonValue, NodeResolveError> {
        let node = self.resolve_node(selector)?;
        let mut out = self.node_to_json(node, include_components);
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
}
