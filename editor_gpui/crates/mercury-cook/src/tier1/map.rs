// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

use flatbuffers::FlatBufferBuilder;
use mercury_fbs::{
    CookedComponent, CookedComponentArgs, CookedExtResource, CookedExtResourceArgs, CookedMap,
    CookedMapArgs, CookedNode, CookedNodeArgs, cooked_map_buffer_has_identifier,
    finish_cooked_map_buffer, fnv1a_64, root_as_cooked_map,
};
use mercury_mtext::{KeySpec, PropertyList, Value, accept_misplaced_keys};

use crate::error::{CookError, Result};
use crate::fbs_util::{build_property_list, make_resource_ref, make_resource_ref_always};
use crate::manifest::strip_res_prefix;

const MAX_EXPANDED_NODES: usize = 100_000;
const MAX_PREFAB_NESTING: usize = 32;
const MAX_NODE_DEPTH: usize = 128;
const MAX_VALUE_DEPTH: usize = 128;

const MMAP_SPEC: KeySpec<'static> = KeySpec {
    tag: "mmap",
    attributes: &["format", "editor_version"],
    properties: &[],
    open_properties: false,
};

const MPREFAB_SPEC: KeySpec<'static> = KeySpec {
    tag: "mprefab",
    attributes: &["format", "editor_version"],
    properties: &[],
    open_properties: false,
};

const NODE_SPEC: KeySpec<'static> = KeySpec {
    tag: "node",
    attributes: &["name", "parent", "tag", "layer", "active", "instance", "prefab"],
    properties: &[],
    open_properties: false,
};

const COMPONENT_SPEC: KeySpec<'static> = KeySpec {
    tag: "component",
    attributes: &["type", "node", "index", "removed"],
    properties: &[],
    open_properties: true,
};

const EXT_RESOURCE_SPEC: KeySpec<'static> = KeySpec {
    tag: "ext_resource",
    attributes: &["id", "path", "type"],
    properties: &[],
    open_properties: false,
};

/// Resolves `res://...` prefab paths to their source text during `.mmap` cooking.
pub trait PrefabResolver {
    /// Returns the source text of the prefab at `res_path` (e.g. `"res://Content/Prefabs/Enemy.mprefab"`).
    fn load_prefab_source(&self, res_path: &str) -> Result<String>;
}

/// Filesystem-backed `PrefabResolver` confined to a project root directory.
pub struct ProjectPrefabResolver {
    project_root: PathBuf,
}

impl ProjectPrefabResolver {
    pub fn new(project_root: impl Into<PathBuf>) -> Self {
        Self {
            project_root: project_root.into(),
        }
    }
}

impl PrefabResolver for ProjectPrefabResolver {
    fn load_prefab_source(&self, res_path: &str) -> Result<String> {
        let rel = strip_res_prefix(res_path);
        if rel.is_empty() || rel.split('/').any(|p| p == "..") {
            return Err(CookError::PrefabError {
                path: self.project_root.join(&rel),
                message: format!("invalid prefab path \"{res_path}\""),
            });
        }
        let full = self.project_root.join(&rel);
        fs::read_to_string(&full).map_err(|source| CookError::Io { path: full, source })
    }
}

/// No-op resolver for standalone maps with no prefab instances.
pub struct NullPrefabResolver;

impl PrefabResolver for NullPrefabResolver {
    fn load_prefab_source(&self, res_path: &str) -> Result<String> {
        Err(CookError::PrefabError {
            path: PathBuf::from(res_path),
            message: format!("prefab \"{res_path}\" cannot be loaded without a PrefabResolver"),
        })
    }
}

#[derive(Debug, Clone)]
struct ComponentData {
    type_name: String,
    properties: PropertyList,
}

#[derive(Debug, Clone)]
struct MapNode {
    name: String,
    tag: String,
    layer: i32,
    active: bool,
    components: Vec<ComponentData>,
    prefab: String,
    from_prefab: bool,
    children: Vec<MapNode>,
}

impl MapNode {
    fn new(name: String) -> Self {
        Self {
            name,
            tag: String::new(),
            layer: 0,
            active: true,
            components: Vec::new(),
            prefab: String::new(),
            from_prefab: false,
            children: Vec::new(),
        }
    }

    fn has_prefab_base(&self) -> bool {
        self.from_prefab || !self.prefab.is_empty()
    }

    fn find_component_index(&self, type_name: &str, mut index: usize) -> Option<usize> {
        for (i, comp) in self.components.iter().enumerate() {
            if comp.type_name == type_name {
                if index == 0 {
                    return Some(i);
                }
                index -= 1;
            }
        }
        None
    }

    fn mark_from_prefab(&mut self) {
        self.from_prefab = true;
        for child in &mut self.children {
            child.mark_from_prefab();
        }
    }

    fn node_count(&self) -> usize {
        1 + self.children.iter().map(Self::node_count).sum::<usize>()
    }
}

fn find_node_mut<'a>(root: &'a mut MapNode, path: &str) -> Option<&'a mut MapNode> {
    if path.is_empty() || path == "." {
        return Some(root);
    }
    let mut cur = root;
    for part in path.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        let next = cur.children.iter_mut().find(|c| c.name == part)?;
        cur = next;
    }
    Some(cur)
}

fn path_depth(path: &str) -> usize {
    if path.is_empty() || path == "." {
        return 1;
    }
    1 + path
        .split('/')
        .filter(|p| !p.is_empty() && *p != ".")
        .count()
}

fn read_node_attributes(attributes: &PropertyList, node: &mut MapNode) {
    if attributes.has("tag") {
        node.tag = attributes.get_string("tag", "");
    }
    if attributes.has("layer") {
        node.layer = attributes.get_int("layer", 0) as i32;
    }
    if attributes.has("active") {
        node.active = attributes.get_bool("active", true);
    }
}

fn visit_value_mut(value: &mut Value, depth: usize, f: &mut impl FnMut(&mut Value)) {
    if depth >= MAX_VALUE_DEPTH {
        return;
    }
    if let Value::Array(arr) = value {
        for item in arr {
            visit_value_mut(item, depth + 1, f);
        }
    } else {
        f(value);
    }
}

fn resolve_ext_in_props(
    props: &mut PropertyList,
    ext_paths: &BTreeMap<String, String>,
) -> std::result::Result<(), String> {
    let mut missing: Option<String> = None;
    for prop in props.iter_mut() {
        visit_value_mut(&mut prop.value, 0, &mut |val| {
            if missing.is_some() {
                return;
            }
            if let Value::ExtResource(id) = val {
                if let Some(res_path) = ext_paths.get(id) {
                    *val = Value::ResourceRef(res_path.clone());
                } else {
                    missing = Some(id.clone());
                }
            }
        });
    }
    match missing {
        Some(id) => Err(id),
        None => Ok(()),
    }
}

fn rebase_node_paths(node: &mut MapNode, instance_path: &str) {
    for comp in &mut node.components {
        for prop in comp.properties.iter_mut() {
            visit_value_mut(&mut prop.value, 0, &mut |val| {
                if let Value::NodePath(p) = val
                    && !p.is_empty()
                {
                    if p == "." {
                        *p = instance_path.to_owned();
                    } else if instance_path != "." {
                        *p = format!("{instance_path}/{p}");
                    }
                }
            });
        }
    }
    for child in &mut node.children {
        rebase_node_paths(child, instance_path);
    }
}

struct ParsedMapTree {
    format_version: u32,
    editor_version: String,
    is_prefab: bool,
    root: MapNode,
    ext_resources: Vec<(String, String, String)>, // (id, type, path)
}

struct ExpandState<'a> {
    resolver: &'a dyn PrefabResolver,
    prefab_stack: Vec<String>,
    prefab_deps: BTreeSet<String>,
    expanded_nodes: usize,
}

fn parse_map_tree(
    source: &str,
    source_path: &Path,
    state: &mut ExpandState<'_>,
) -> Result<ParsedMapTree> {
    let mut doc = mercury_mtext::parse(source).map_err(|e| CookError::MtextParse {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    let Some(header) = doc.sections.first() else {
        return Err(CookError::InvalidAsset {
            kind: "map",
            path: source_path.to_path_buf(),
            message: "empty map document".to_owned(),
        });
    };
    if header.tag != "mmap" && header.tag != "mprefab" {
        return Err(CookError::InvalidAsset {
            kind: "map",
            path: source_path.to_path_buf(),
            message: "a map must start with an [mmap] or [mprefab] format header".to_owned(),
        });
    }

    for section in &mut doc.sections {
        let spec = match section.tag.as_str() {
            "mmap" => Some(&MMAP_SPEC),
            "mprefab" => Some(&MPREFAB_SPEC),
            "node" => Some(&NODE_SPEC),
            "component" => Some(&COMPONENT_SPEC),
            "ext_resource" => Some(&EXT_RESOURCE_SPEC),
            _ => None,
        };
        if let Some(spec) = spec {
            accept_misplaced_keys(section, spec);
        }
    }

    let header = &doc.sections[0];
    let is_prefab = header.tag == "mprefab";
    let format_version = header.attributes.get_int("format", 2).max(1) as u32;
    let editor_version = header.attributes.get_string("editor_version", "");

    // Pass 1: ext_resources
    let mut ext_paths: BTreeMap<String, String> = BTreeMap::new();
    let mut ext_resources: Vec<(String, String, String)> = Vec::new();
    for section in &doc.sections {
        if section.tag != "ext_resource" {
            continue;
        }
        let id = section.attributes.get_string("id", "");
        let path = section.attributes.get_string("path", "");
        let ty = section.attributes.get_string("type", "Resource");
        if id.is_empty() {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: ext_resource needs an id", section.line),
            });
        }
        ext_paths.insert(id.clone(), path.clone());
        ext_resources.push((id, ty, path));
    }

    // Helper to expand a prefab into `node`
    let expand_prefab = |node: &mut MapNode,
                         prefab_res: &str,
                         instance_path: &str,
                         line: usize,
                         state: &mut ExpandState<'_>|
     -> Result<()> {
        node.prefab = prefab_res.to_owned();
        if state.prefab_stack.len() >= MAX_PREFAB_NESTING {
            return Err(CookError::PrefabError {
                path: source_path.to_path_buf(),
                message: format!("line {line}: prefabs are nested too deeply"),
            });
        }
        if state.prefab_stack.iter().any(|p| p == prefab_res) {
            return Err(CookError::PrefabError {
                path: source_path.to_path_buf(),
                message: format!("line {line}: circular prefab reference \"{prefab_res}\""),
            });
        }
        state.prefab_deps.insert(prefab_res.to_owned());

        let prefab_src = state.resolver.load_prefab_source(prefab_res)?;
        state.prefab_stack.push(prefab_res.to_owned());
        let prefab_tree = parse_map_tree(&prefab_src, Path::new(prefab_res), state);
        state.prefab_stack.pop();
        let prefab_tree = prefab_tree?;

        let prefab_nodes = prefab_tree.root.node_count();
        if prefab_nodes > MAX_EXPANDED_NODES
            || state.expanded_nodes > MAX_EXPANDED_NODES - prefab_nodes
        {
            return Err(CookError::PrefabError {
                path: source_path.to_path_buf(),
                message: format!("line {line}: prefab expansion exceeds node limit"),
            });
        }
        state.expanded_nodes += prefab_nodes;

        let src_root = prefab_tree.root;
        node.components = src_root.components;
        node.tag = src_root.tag;
        node.layer = src_root.layer;
        node.active = src_root.active;
        node.children = src_root.children;
        for child in &mut node.children {
            child.mark_from_prefab();
        }
        rebase_node_paths(node, instance_path);
        Ok(())
    };

    // Pass 2: nodes
    let mut root: Option<MapNode> = None;
    for section in &doc.sections {
        if section.tag != "node" {
            continue;
        }
        let name = section.attributes.get_string("name", "");
        if name.is_empty() {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: node needs a name", section.line),
            });
        }

        // Accept `instance` (canonical in C++ map.cc) as well as `prefab` alias.
        let mut instance = String::new();
        let inst_val = section
            .attributes
            .get("instance")
            .or_else(|| section.attributes.get("prefab"));
        if let Some(val) = inst_val {
            match val {
                Value::ExtResource(id) => {
                    let Some(p) = ext_paths.get(id) else {
                        return Err(CookError::InvalidAsset {
                            kind: "map",
                            path: source_path.to_path_buf(),
                            message: format!(
                                "line {}: ExtResource(\"{id}\") is not declared",
                                section.line
                            ),
                        });
                    };
                    instance = p.clone();
                }
                Value::ResourceRef(p) => instance = p.clone(),
                Value::String(s) => instance = s.clone(),
                _ => {}
            }
        }

        if !section.attributes.has("parent") {
            if root.is_some() {
                return Err(CookError::InvalidAsset {
                    kind: "map",
                    path: source_path.to_path_buf(),
                    message: format!("line {}: only one node may omit parent", section.line),
                });
            }
            if state.expanded_nodes >= MAX_EXPANDED_NODES {
                return Err(CookError::InvalidAsset {
                    kind: "map",
                    path: source_path.to_path_buf(),
                    message: format!("line {}: map has too many nodes", section.line),
                });
            }
            state.expanded_nodes += 1;
            let mut node = MapNode::new(name);
            if !instance.is_empty() {
                expand_prefab(&mut node, &instance, ".", section.line, state)?;
            }
            read_node_attributes(&section.attributes, &mut node);
            root = Some(node);
            continue;
        }

        let parent_path = section.attributes.get_string("parent", "");
        let Some(root_ref) = root.as_mut() else {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: root node must come first", section.line),
            });
        };

        let depth = path_depth(&parent_path);
        if depth >= MAX_NODE_DEPTH {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: node hierarchy is too deep", section.line),
            });
        }

        let Some(parent) = find_node_mut(root_ref, &parent_path) else {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!(
                    "line {}: parent \"{parent_path}\" of node \"{name}\" not found",
                    section.line
                ),
            });
        };

        if let Some(existing) = parent.children.iter_mut().find(|c| c.name == name) {
            if existing.from_prefab && instance.is_empty() {
                read_node_attributes(&section.attributes, existing);
                continue;
            }
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: duplicate node name \"{name}\"", section.line),
            });
        }

        if state.expanded_nodes >= MAX_EXPANDED_NODES {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: map has too many nodes", section.line),
            });
        }
        state.expanded_nodes += 1;

        let instance_path = if parent_path.is_empty() || parent_path == "." {
            name.clone()
        } else {
            format!("{parent_path}/{name}")
        };
        let mut node = MapNode::new(name);
        if !instance.is_empty() {
            expand_prefab(&mut node, &instance, &instance_path, section.line, state)?;
        }
        read_node_attributes(&section.attributes, &mut node);
        parent.children.push(node);
    }

    let mut root = root.ok_or_else(|| CookError::InvalidAsset {
        kind: "map",
        path: source_path.to_path_buf(),
        message: "map has no root node".to_owned(),
    })?;

    // Pass 3: components (and prefab overrides/removals)
    for section in &doc.sections {
        if section.tag != "component" {
            continue;
        }
        let type_name = section.attributes.get_string("type", "");
        if type_name.is_empty() {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!("line {}: component needs a type", section.line),
            });
        }
        let node_path = section.attributes.get_string("node", ".");
        let Some(node) = find_node_mut(&mut root, &node_path) else {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!(
                    "line {}: component {type_name} refers to missing node \"{node_path}\"",
                    section.line
                ),
            });
        };

        let mut props = section.properties.clone();
        if let Err(missing_id) = resolve_ext_in_props(&mut props, &ext_paths) {
            return Err(CookError::InvalidAsset {
                kind: "map",
                path: source_path.to_path_buf(),
                message: format!(
                    "line {}: ExtResource(\"{missing_id}\") is not declared",
                    section.line
                ),
            });
        }

        let removed = section.attributes.get_bool("removed", false);
        if node.has_prefab_base() {
            let index = section.attributes.get_int("index", 0).max(0) as usize;
            if let Some(comp_idx) = node.find_component_index(&type_name, index) {
                if removed {
                    node.components.remove(comp_idx);
                    continue;
                }
                for prop in props {
                    node.components[comp_idx]
                        .properties
                        .set(prop.key, prop.value);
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

    Ok(ParsedMapTree {
        format_version,
        editor_version,
        is_prefab,
        root,
        ext_resources,
    })
}

struct FlatNode<'a> {
    parent_idx: i32,
    uid: u64,
    node: &'a MapNode,
}

fn flatten_preorder<'a>(
    node: &'a MapNode,
    parent_idx: i32,
    next_uid: &mut u64,
    out: &mut Vec<FlatNode<'a>>,
) {
    let my_idx = out.len() as i32;
    let uid = *next_uid;
    *next_uid += 1;
    out.push(FlatNode {
        parent_idx,
        uid,
        node,
    });
    for child in &node.children {
        flatten_preorder(child, my_idx, next_uid, out);
    }
}

/// Output of cooking a `.mmap` or `.mprefab`.
#[derive(Debug, Clone)]
pub struct CookedMapOutput {
    pub bytes: Vec<u8>,
    pub is_prefab: bool,
    pub node_count: usize,
    /// Transitive `res://...` prefab dependencies expanded during cooking.
    pub prefab_dependencies: Vec<String>,
}

/// Cooks a `.mmap` or `.mprefab` string into a verified `CookedMap` (`"MMAP"`) FlatBuffers binary.
pub fn cook_map_from_str(
    source: &str,
    source_path: &Path,
    resolver: &dyn PrefabResolver,
) -> Result<CookedMapOutput> {
    let mut state = ExpandState {
        resolver,
        prefab_stack: Vec::new(),
        prefab_deps: BTreeSet::new(),
        expanded_nodes: 0,
    };

    let tree = parse_map_tree(source, source_path, &mut state)?;
    let mut flat = Vec::new();
    let mut next_uid = 1u64;
    flatten_preorder(&tree.root, -1, &mut next_uid, &mut flat);

    let mut fbb = FlatBufferBuilder::with_capacity(4096);
    let mut fbs_nodes = Vec::with_capacity(flat.len());

    for item in &flat {
        let mut fbs_comps = Vec::with_capacity(item.node.components.len());
        for comp in &item.node.components {
            let type_name = fbb.create_string(&comp.type_name);
            let type_hash = fnv1a_64(comp.type_name.as_bytes());
            let props = build_property_list(&mut fbb, &comp.properties);
            let properties = (!props.is_empty()).then(|| fbb.create_vector(&props));
            fbs_comps.push(CookedComponent::create(
                &mut fbb,
                &CookedComponentArgs {
                    type_name: Some(type_name),
                    type_hash,
                    properties,
                },
            ));
        }
        let components = (!fbs_comps.is_empty()).then(|| fbb.create_vector(&fbs_comps));
        let name = fbb.create_string(&item.node.name);
        let tag = (!item.node.tag.is_empty()).then(|| fbb.create_string(&item.node.tag));
        let prefab = make_resource_ref(&mut fbb, &item.node.prefab);

        fbs_nodes.push(CookedNode::create(
            &mut fbb,
            &CookedNodeArgs {
                parent_idx: item.parent_idx,
                uid: item.uid,
                name: Some(name),
                tag,
                layer: item.node.layer,
                active: item.node.active,
                components,
                prefab,
                from_prefab: item.node.from_prefab,
            },
        ));
    }
    let nodes_vec = fbb.create_vector(&fbs_nodes);

    let ext_resources_vec = (!tree.ext_resources.is_empty()).then(|| {
        let mut fbs_exts = Vec::with_capacity(tree.ext_resources.len());
        for (id, ty, path) in &tree.ext_resources {
            let id_off = fbb.create_string(id);
            let ty_off = fbb.create_string(ty);
            let res_off = make_resource_ref_always(&mut fbb, path);
            fbs_exts.push(CookedExtResource::create(
                &mut fbb,
                &CookedExtResourceArgs {
                    id: Some(id_off),
                    type_name: Some(ty_off),
                    resource: Some(res_off),
                },
            ));
        }
        fbb.create_vector(&fbs_exts)
    });

    let editor_version =
        (!tree.editor_version.is_empty()).then(|| fbb.create_string(&tree.editor_version));

    let root = CookedMap::create(
        &mut fbb,
        &CookedMapArgs {
            format_version: tree.format_version,
            editor_version,
            is_prefab: tree.is_prefab,
            nodes: Some(nodes_vec),
            ext_resources: ext_resources_vec,
        },
    );
    finish_cooked_map_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_map_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "map",
            path: source_path.to_path_buf(),
            message: "missing MMAP file identifier".to_owned(),
        });
    }
    root_as_cooked_map(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "map",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(CookedMapOutput {
        bytes,
        is_prefab: tree.is_prefab,
        node_count: flat.len(),
        prefab_dependencies: state.prefab_deps.into_iter().collect(),
    })
}

/// Cooks a `.mmap` or `.mprefab` file from disk, expanding prefabs relative to `project_root`.
pub fn cook_map(source_path: &Path, project_root: &Path) -> Result<CookedMapOutput> {
    let source = fs::read_to_string(source_path).map_err(|source| CookError::Io {
        path: source_path.to_path_buf(),
        source,
    })?;
    let resolver = ProjectPrefabResolver::new(project_root);
    cook_map_from_str(&source, source_path, &resolver)
}
