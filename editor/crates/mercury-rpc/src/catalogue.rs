// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Canonical catalogue of all 61 Mercury editor RPC tools, their Read/Write/Exec
//! modes, minimum client scopes, groups, reply timeouts, descriptions, and JSON
//! schemas (100% parity with `cli/internal/catalogue/catalogue.go`).

use std::sync::OnceLock;

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value, json};

/// Default RPC timeout for tools that do not request a longer one.
pub const DEFAULT_TIMEOUT_SECS: u32 = 30;

/// What a tool may do to the editor or project.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ToolMode {
    Read,
    Write,
    Exec,
}

impl ToolMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Read => "read",
            Self::Write => "write",
            Self::Exec => "exec",
        }
    }
}

/// Minimum client grant scope required to invoke a tool.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ToolScope {
    Read,
    Assets,
    Full,
}

impl ToolScope {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Read => "read",
            Self::Assets => "assets",
            Self::Full => "full",
        }
    }
}

/// Tool category for search/discovery and group filtering.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ToolGroup {
    Scene,
    Assets,
    Scripts,
    Play,
    Test,
    Debug,
    Docs,
    Package,
}

impl ToolGroup {
    pub const ALL: &'static [ToolGroup] = &[
        Self::Scene,
        Self::Assets,
        Self::Scripts,
        Self::Play,
        Self::Test,
        Self::Debug,
        Self::Docs,
        Self::Package,
    ];

    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Scene => "scene",
            Self::Assets => "assets",
            Self::Scripts => "scripts",
            Self::Play => "play",
            Self::Test => "test",
            Self::Debug => "debug",
            Self::Docs => "docs",
            Self::Package => "package",
        }
    }
}

/// Specification for one Mercury editor RPC tool.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ToolSpec {
    pub name: &'static str,
    pub description: &'static str,
    pub mode: ToolMode,
    pub scope: ToolScope,
    pub group: ToolGroup,
    pub timeout_secs: u32,
    pub long_running: bool,
    pub input_schema_json: String,
}

impl ToolSpec {
    /// Whether this tool is allowed when the server is in read-only mode.
    pub const fn is_read_only(&self) -> bool {
        matches!(self.mode, ToolMode::Read)
    }
}

/// Returns the minimum client scope for `(name, mode)`.
pub fn scope_for_tool(name: &str, mode: ToolMode) -> ToolScope {
    if mode == ToolMode::Read {
        return ToolScope::Read;
    }
    match name {
        "create_or_update_asset"
        | "scaffold_script"
        | "build_scripts"
        | "manage_input_actions"
        | "manage_maps_and_settings" => ToolScope::Assets,
        _ => ToolScope::Full,
    }
}

/// Returns the display/discovery group for `name`.
pub fn group_for_tool(name: &str) -> ToolGroup {
    match name {
        "get_editor_state"
        | "find_nodes"
        | "get_node"
        | "apply_scene_operations"
        | "select_node"
        | "save_map"
        | "undo"
        | "redo"
        | "query_scene_spatial"
        | "capture_viewport"
        | "wire_event_callback"
        | "create_prefab_from_node"
        | "manage_maps_and_settings"
        | "manage_checkpoints"
        | "bake_light_probes"
        | "batch" => ToolGroup::Scene,
        "list_project_assets"
        | "inspect_asset"
        | "validate_project"
        | "create_or_update_asset"
        | "preview_ui_document"
        | "inspect_or_edit_animator"
        | "render_asset_preview"
        | "manage_input_actions" => ToolGroup::Assets,
        "get_component_schema" | "scaffold_script" | "build_scripts" => ToolGroup::Scripts,
        "play_start"
        | "play_stop"
        | "play_status"
        | "play_logs"
        | "play_input"
        | "play_pause"
        | "play_resume"
        | "play_step"
        | "play_dump"
        | "play_capture"
        | "play_record"
        | "hot_reload_status"
        | "hot_reload_asset"
        | "hot_reload_script"
        | "live_get_property"
        | "live_set_property"
        | "live_set_material"
        | "live_overrides" => ToolGroup::Play,
        "inspect_runtime_entity" | "test_gameplay" | "profile_simulation_frame" => ToolGroup::Test,
        "get_agent_guides" | "search_api" | "search_examples" => ToolGroup::Docs,
        "package_project" => ToolGroup::Package,
        _ => ToolGroup::Debug,
    }
}

/// Returns the complete static catalogue of all 61 RPC tools.
pub fn all_tools() -> &'static [ToolSpec] {
    static CATALOGUE: OnceLock<Vec<ToolSpec>> = OnceLock::new();
    CATALOGUE.get_or_init(build_all)
}

/// Looks up one tool specification by exact name.
pub fn find_tool(name: &str) -> Option<&'static ToolSpec> {
    all_tools().iter().find(|t| t.name == name)
}

fn spec(
    name: &'static str,
    description: &'static str,
    mode: ToolMode,
    timeout_secs: u32,
    schema: Value,
) -> ToolSpec {
    let timeout = if timeout_secs == 0 {
        DEFAULT_TIMEOUT_SECS
    } else {
        timeout_secs
    };
    ToolSpec {
        name,
        description,
        mode,
        scope: scope_for_tool(name, mode),
        group: group_for_tool(name),
        timeout_secs: timeout,
        long_running: timeout > 60,
        input_schema_json: serde_json::to_string(&schema).expect("valid tool schema JSON"),
    }
}

fn empty_obj_schema() -> Value {
    json!({
        "type": "object",
        "properties": {}
    })
}

fn obj_schema(props: Value, required: &[&str], defs: Option<Value>) -> Value {
    let mut out = Map::new();
    out.insert("type".to_owned(), Value::String("object".to_owned()));
    out.insert("properties".to_owned(), props);
    if !required.is_empty() {
        out.insert("required".to_owned(), json!(required));
    }
    if let Some(d) = defs {
        out.insert("$defs".to_owned(), d);
    }
    Value::Object(out)
}

fn vec3_schema(desc: &str) -> Value {
    json!({
        "type": "array",
        "items": {"type": "number"},
        "minItems": 3,
        "maxItems": 3,
        "description": desc
    })
}

fn node_selector_def() -> Value {
    json!({
        "type": "object",
        "description": "A reference to one node of the open map: give exactly one of uid and path.",
        "properties": {
            "uid": {
                "description": "The node's uid, from any tool result (uid). Stable while the editor is running and the node exists; not saved in the map file. A number or a decimal string.",
                "anyOf": [
                    {"type": "integer", "minimum": 0},
                    {"type": "string"}
                ]
            },
            "path": {
                "type": "string",
                "description": "The node's full path starting at the root's name, such as \"Root/Player/Camera\". The engine's own form without the root (\"Player/Camera\", and \".\" for the root) is accepted too."
            }
        }
    })
}

fn op_node_selector_def() -> Value {
    let mut def = node_selector_def();
    if let Some(props) = def.get_mut("properties").and_then(Value::as_object_mut) {
        props.insert(
            "alias".to_owned(),
            json!({
                "type": "string",
                "description": "The id an earlier create or instantiate_prefab operation of the SAME batch gave its node. Only valid inside apply_scene_operations."
            }),
        );
    }
    def
}

fn transform_args_def() -> Value {
    json!({
        "type": "object",
        "additionalProperties": false,
        "properties": {
            "position": vec3_schema("Local position [x, y, z] in world units (meters to the physics), relative to the parent."),
            "rotation_euler_degrees": vec3_schema("Local rotation as Euler angles [x, y, z] in DEGREES, applied X, then Y, then Z. Give this or rotation_quat, not both."),
            "rotation_quat": {
                "type": "array",
                "items": {"type": "number"},
                "minItems": 4,
                "maxItems": 4,
                "description": "Local rotation as a quaternion [x, y, z, w] (normalized for you; it must not be all zeros). Give this or rotation_euler_degrees, not both."
            },
            "scale": vec3_schema("Local scale [x, y, z]; 1 is the original size.")
        }
    })
}

fn component_args_def() -> Value {
    json!({
        "type": "object",
        "additionalProperties": false,
        "required": ["type"],
        "properties": {
            "type": {"type": "string", "description": "Component type name."},
            "props": {"type": "object", "description": "Initial property values by field name."}
        }
    })
}

fn scene_operation_def() -> Value {
    let op_ref = |desc: &str| {
        json!({
            "$ref": "#/$defs/OpNodeSelector",
            "description": desc
        })
    };
    let alias_id = json!({
        "type": "string",
        "description": "Names this node so later operations in the SAME batch can refer to it with {\"alias\": id}."
    });
    let transform = json!({
        "$ref": "#/$defs/TransformArgs",
        "description": "The new node's local transform."
    });
    let t_def = transform_args_def();
    let t_props = t_def["properties"].as_object().unwrap();
    let c_def = component_args_def();
    let c_props = c_def["properties"].as_object().unwrap();

    let branch = |op: &str, desc: &str, mut props: Map<String, Value>, req: &[&str], extra: Option<(&str, Value)>| {
        props.insert("op".to_owned(), json!({"const": op}));
        let mut required = Vec::with_capacity(req.len() + 1);
        required.push(Value::String("op".to_owned()));
        for r in req {
            required.push(Value::String((*r).to_owned()));
        }
        let mut out = Map::new();
        out.insert("type".to_owned(), json!("object"));
        out.insert("description".to_owned(), json!(desc));
        out.insert("additionalProperties".to_owned(), json!(false));
        out.insert("required".to_owned(), Value::Array(required));
        out.insert("properties".to_owned(), Value::Object(props));
        if let Some((k, v)) = extra {
            out.insert(k.to_owned(), v);
        }
        Value::Object(out)
    };

    let set_transform_any = json!([
        {"required": ["position"]},
        {"required": ["rotation_euler_degrees"]},
        {"required": ["rotation_quat"]},
        {"required": ["scale"]}
    ]);

    json!({
        "type": "object",
        "description": "One scene operation selected by `op` (create, instantiate_prefab, delete, reparent, set_transform, set_property, add_component, remove_component).",
        "oneOf": [
            branch("create", "Creates a node with a Transform and optional components.", json!({
                "name": {"type": "string", "minLength": 1, "description": "The new node's name."},
                "parent": op_ref("The parent node. Omit for the map root."),
                "transform": transform,
                "components": {
                    "type": "array",
                    "description": "Components to add besides Transform, at most one of each type.",
                    "items": {"$ref": "#/$defs/ComponentArgs"}
                },
                "id": alias_id
            }).as_object().unwrap().clone(), &["name"], None),
            branch("instantiate_prefab", "Instantiates a .mprefab under a parent.", json!({
                "prefab": {"type": "string", "minLength": 1, "description": "res:// path of the .mprefab, such as \"res://prefabs/crate.mprefab\"."},
                "parent": op_ref("The parent node. Omit for the map root."),
                "name": {"type": "string", "minLength": 1, "description": "The instance's name. Defaults to the prefab file's stem."},
                "transform": transform,
                "id": alias_id
            }).as_object().unwrap().clone(), &["prefab"], None),
            branch("delete", "Deletes a node and its children.", json!({
                "node": op_ref("The node to delete.")
            }).as_object().unwrap().clone(), &["node"], None),
            branch("reparent", "Moves a node under a new parent.", json!({
                "node": op_ref("The node to move."),
                "new_parent": op_ref("The node's new parent."),
                "keep_world_transform": {
                    "type": "boolean",
                    "default": true,
                    "description": "Keep the node where it is in the world (true) or keep its local transform (false). Defaults to true."
                }
            }).as_object().unwrap().clone(), &["node", "new_parent"], None),
            branch("set_transform", "Sets parts of a node's local transform; give at least one of position, rotation_euler_degrees, rotation_quat, scale.", json!({
                "node": op_ref("The node to change."),
                "position": t_props["position"],
                "rotation_euler_degrees": t_props["rotation_euler_degrees"],
                "rotation_quat": t_props["rotation_quat"],
                "scale": t_props["scale"]
            }).as_object().unwrap().clone(), &["node"], Some(("anyOf", set_transform_any))),
            branch("set_property", "Sets one field of a component on a node.", json!({
                "node": op_ref("The node that holds the component."),
                "component": {"type": "string", "minLength": 1, "description": "Component type name."},
                "field": {"type": "string", "minLength": 1, "description": "Field name, as get_component_schema lists it."},
                "value": {"description": "The new value, in the field's JSON form."}
            }).as_object().unwrap().clone(), &["node", "component", "field", "value"], None),
            branch("add_component", "Adds a component to a node.", json!({
                "node": op_ref("The node to add the component to."),
                "type": c_props["type"],
                "props": c_props["props"]
            }).as_object().unwrap().clone(), &["node", "type"], None),
            branch("remove_component", "Removes a component from a node.", json!({
                "node": op_ref("The node that holds the component."),
                "type": {"type": "string", "minLength": 1, "description": "Component type name."}
            }).as_object().unwrap().clone(), &["node", "type"], None),
            branch("place", "Places a node relative to the ground or another node, with optional offset, facing, surface alignment, and overlap avoidance.", json!({
                "node": op_ref("The node to place."),
                "on": {
                    "oneOf": [
                        {"const": "ground", "description": "Snap downward onto the nearest collider/mesh surface beneath the node."},
                        {"$ref": "#/$defs/OpNodeSelector"}
                    ],
                    "description": "Support surface: \"ground\" or a node reference to place on top of."
                },
                "offset": vec3_schema("Optional world-space [x, y, z] offset applied after surface placement."),
                "face": {
                    "oneOf": [
                        vec3_schema("World-space [x, y, z] point to face (-Z forward)."),
                        {"$ref": "#/$defs/OpNodeSelector"}
                    ],
                    "description": "Optional target node or [x, y, z] world point to orient toward (-Z forward)."
                },
                "align_to_surface": {"type": "boolean", "default": false, "description": "Align the node's +Y axis to the hit surface normal."},
                "avoid_overlap": {"type": "boolean", "default": false, "description": "Nudge horizontally on XZ if the placed bounds overlap another node."}
            }).as_object().unwrap().clone(), &["node"], None)
        ]
    })
}

fn build_all() -> Vec<ToolSpec> {
    let mut tools = Vec::with_capacity(61);

    // Core (6)
    tools.push(spec(
        "ping",
        "Checks that the Mercury editor is reachable. Returns {\"pong\":true,\"editor_version\":\"<version>\"}.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "get_server_info",
        "Returns the editor RPC server's version, endpoint, read-only flag, PID, project info, and tool count.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "list_jobs",
        "Lists active and recently finished background RPC jobs (retained for 10 minutes after completion).",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "get_job",
        "Returns the current status and (once finished) result and any images of one background RPC job without waiting.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "job_id": {
                    "type": "string",
                    "description": "The job_id returned when a tool was invoked with background=true."
                }
            }),
            &["job_id"],
            None,
        ),
    ));
    let mut wait_job_spec = spec(
        "wait_job",
        "Waits up to max_secs (default 50, max 600) for a background RPC job to finish and returns its result and any images once complete, or status \"running\" if still in progress.",
        ToolMode::Read,
        600,
        obj_schema(
            json!({
                "job_id": {
                    "type": "string",
                    "description": "The job_id returned when a tool was invoked with background=true."
                },
                "max_secs": {
                    "type": "number",
                    "minimum": 0,
                    "maximum": 600,
                    "default": 50,
                    "description": "Maximum seconds to wait before returning current status (default 50, max 600)."
                }
            }),
            &["job_id"],
            None,
        ),
    );
    wait_job_spec.long_running = false;
    tools.push(wait_job_spec);
    tools.push(spec(
        "batch",
        "Runs an ordered pipeline of editor RPC tool calls in one request, substituting {\"$from\":\"<id>.result.<path>\"} references from earlier steps. Enforces mode, scope, and review checks per step, stops on the first error, and returns per-step results and captured images.",
        ToolMode::Write,
        60,
        obj_schema(
            json!({
                "steps": {
                    "type": "array",
                    "minItems": 1,
                    "maxItems": 100,
                    "description": "Ordered tool steps to execute.",
                    "items": {
                        "type": "object",
                        "required": ["tool"],
                        "properties": {
                            "id": {
                                "type": "string",
                                "description": "Optional identifier so later steps can reference outputs via {\"$from\":\"<id>.result.<path>\"}."
                            },
                            "tool": {
                                "type": "string",
                                "description": "RPC tool name to invoke."
                            },
                            "args": {
                                "type": "object",
                                "description": "Arguments for the tool (may contain {\"$from\": \"...\"} references)."
                            }
                        }
                    }
                }
            }),
            &["steps"],
            None,
        ),
    ));

    // Scene Read (5)
    tools.push(spec(
        "get_editor_state",
        "Returns a snapshot of the editor: start here to learn what is open. Result includes project ({name, root, main_map} or null), open_map ({path, dirty}), selection ({node, asset}), camera ({target, position, yaw, pitch, distance, view_2d}), play_session_running, rpc ({read_only}), and console ({errors, warnings, latest_cursor}). Engine conventions: +Y is up, right-handed, local transforms relative to parent.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "get_component_schema",
        "Describes the components and asset types the engine knows, including the open project's scripts. Without `type`, returns {components: [{name, category, is_script}], asset_types: [{name, description}]}. With `type`, returns full field metadata.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "type": {
                    "type": "string",
                    "description": "The exact name of one component or asset type, such as \"Rigidbody\" or \"Material\". Omit to list all types."
                }
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "find_nodes",
        "Finds nodes of the open map by name, component, tag or path prefix; all given filters must match. Returns {nodes: [...], truncated} in map order.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "name_glob": {"type": "string", "description": "Case-insensitive glob matched against node name (* and ?)."},
                "component": {"type": "string", "description": "Only nodes that have a component of this exact type."},
                "tag": {"type": "string", "description": "Only nodes whose tag equals this string exactly."},
                "path_prefix": {"type": "string", "description": "Only nodes whose full path starts with this prefix (e.g. \"Root/Enemies/\")."},
                "limit": {"type": "integer", "minimum": 1, "maximum": 1000, "default": 100, "description": "The most nodes to return, 1 to 1000. Defaults to 100."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "get_node",
        "Describes one node of the open map, including its local transform, components with stored properties, and optionally direct children.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "node": {"$ref": "#/$defs/NodeSelector"},
                "include_components": {"type": "boolean", "default": true, "description": "Include the node's components with their stored properties. Defaults to true."},
                "include_children": {"type": "boolean", "default": false, "description": "Include the node's direct children as [{name, uid}]. Defaults to false."}
            }),
            &["node"],
            Some(json!({"NodeSelector": node_selector_def()})),
        ),
    ));
    tools.push(spec(
        "read_console",
        "Reads the editor's Console: editor messages, engine logs, build and game output. Returns {entries, next_cursor, truncated, dropped}.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "cursor": {"type": "integer", "minimum": 0, "description": "Sequence cursor from previous read_console next_cursor or get_editor_state console.latest_cursor."},
                "min_level": {"type": "string", "enum": ["info", "warning", "error"], "description": "Only entries at this level or worse: \"info\", \"warning\", or \"error\"."},
                "limit": {"type": "integer", "minimum": 1, "maximum": 1000, "default": 200, "description": "The most entries to return, 1 to 1000. Defaults to 200."}
            }),
            &[],
            None,
        ),
    ));

    // Scene Write (5)
    tools.push(spec(
        "apply_scene_operations",
        "Edits the open map with an atomic, all-or-nothing batch of operations (create, instantiate_prefab, delete, reparent, set_transform, set_property, add_component, remove_component) as one undo step. Supports dry_run validation and intra-batch aliases. Returns the touched nodes' resulting state.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "operations": {
                    "type": "array",
                    "description": "The operations, applied in order (1 to 1000). Later operations can refer to earlier created nodes with {\"alias\": \"<id>\"}.",
                    "items": {"$ref": "#/$defs/Operation"}
                },
                "select": {"$ref": "#/$defs/OpNodeSelector", "description": "A node to select in the editor once the batch succeeds (uid, path, or alias)."},
                "dry_run": {"type": "boolean", "default": false, "description": "Validate the whole batch without changing the map, selection, or undo history."},
                "return_state": {"type": "boolean", "default": true, "description": "Return the post-batch state of every touched node (\"nodes\", as get_node with components) and the uids of deleted nodes (\"deleted\"). Read it to confirm what was stored (clamped values, renamed nodes) instead of calling get_node. Pass false on very large batches."}
            }),
            &["operations"],
            Some(json!({
                "NodeSelector": node_selector_def(),
                "OpNodeSelector": op_node_selector_def(),
                "TransformArgs": transform_args_def(),
                "ComponentArgs": component_args_def(),
                "Operation": scene_operation_def()
            })),
        ),
    ));
    tools.push(spec(
        "select_node",
        "Selects a node in the editor's hierarchy and inspector. Allowed in read-only mode.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({"node": {"$ref": "#/$defs/NodeSelector"}}),
            &["node"],
            Some(json!({"NodeSelector": node_selector_def()})),
        ),
    ));
    tools.push(spec(
        "save_map",
        "Saves the open map to its .mmap file in the project. Returns {\"path\": \"res://...\"}.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "undo",
        "Undoes the editor's last change to the map. Returns {\"undone\": bool, \"can_undo\": bool, \"can_redo\": bool}.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "redo",
        "Redoes the change `undo` reverted. Returns {\"redone\": bool, \"can_undo\": bool, \"can_redo\": bool}.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));

    // Spatial & Capture (2)
    tools.push(spec(
        "query_scene_spatial",
        "Queries oriented bounds and rays in the edit-mode scene (bounds, nodes_in_box, raycast, raycast_ground).",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "mode": {"type": "string", "enum": ["bounds", "nodes_in_box", "raycast", "raycast_ground"], "description": "The spatial query to run."},
                "node": {"$ref": "#/$defs/NodeSelector", "description": "The node to describe, for bounds."},
                "box": {
                    "type": "object",
                    "description": "The world-space AABB {min: [x,y,z], max: [x,y,z]} for nodes_in_box.",
                    "required": ["min", "max"],
                    "properties": {
                        "min": vec3_schema("Minimum corner [x, y, z]."),
                        "max": vec3_schema("Maximum corner [x, y, z].")
                    }
                },
                "origin": vec3_schema("Ray origin [x, y, z], for raycast / raycast_ground."),
                "direction": vec3_schema("Ray direction [x, y, z]. Defaults to straight down [0, -1, 0]."),
                "max_distance": {"type": "number", "description": "How far to follow the ray. Defaults to 10000."},
                "layer_mask": {"type": "integer", "minimum": 0, "description": "Bit N set tests nodes on layer N. Defaults to all layers."}
            }),
            &["mode"],
            Some(json!({"NodeSelector": node_selector_def()})),
        ),
    ));
    tools.push(spec(
        "capture_viewport",
        "Captures the 3D scene viewport as a PNG image. Returns PNG bytes and metadata (width, height, detail, visual_tokens, camera, source). Restores the editor camera afterwards.",
        ToolMode::Read,
        60,
        obj_schema(
            json!({
                "preset": {"type": "string", "enum": ["current", "top", "top_down", "isometric", "front", "player_pov"], "default": "current", "description": "Where to look. \"top\" is an orthographic top-down plan view. Default current."},
                "frame": {"$ref": "#/$defs/NodeSelector", "description": "Frame this node instead of using the preset's framing."},
                "width": {"type": "integer", "minimum": 64, "maximum": 2576, "description": "Explicit PNG width in pixels (64 to 2576)."},
                "height": {"type": "integer", "minimum": 64, "maximum": 2576, "description": "Explicit PNG height in pixels (64 to 2576)."},
                "detail": {"type": "string", "enum": ["low", "medium", "high", "max"], "default": "low", "description": "Output resolution preset: low (672px), medium (1008px), high (1568px), max (2576px)."},
                "colliders": {"type": "boolean", "default": false, "description": "Overlay a box around every collider node."},
                "highlight": {"type": "array", "items": {"$ref": "#/$defs/NodeSelector"}, "description": "Overlay a box around each of these nodes."},
                "annotations": {
                    "type": "object",
                    "properties": {
                        "labels": {"type": "boolean", "default": false, "description": "Draw projected node name badges."},
                        "bounds": {"type": "boolean", "default": false, "description": "Draw wireframe bounding boxes around bounded nodes."},
                        "grid": {"type": "boolean", "default": false, "description": "Draw an XZ reference grid on y=0."},
                        "axes": {"type": "boolean", "default": false, "description": "Draw world X/Y/Z axis vectors at the origin."}
                    },
                    "additionalProperties": false,
                    "description": "Optional 2D/3D spatial overlay annotations drawn onto the captured PNG."
                },
                "offscreen": {"type": "boolean", "default": false, "description": "Render offscreen immediately instead of waiting for a presented frame."}
            }),
            &[],
            Some(json!({"NodeSelector": node_selector_def()})),
        ),
    ));

    // Assets & Build (4)
    tools.push(spec(
        "list_project_assets",
        "Lists the open project's asset files sorted by res:// path, optionally filtered by type and path_glob.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "type": {"type": "string", "description": "Filter by engine asset type (Map, Prefab, Model, Texture, AudioClip, Font, UXML, StyleSheet, AnimatorController, InputActions, Script, Material, etc.)."},
                "path_glob": {"type": "string", "description": "Glob matched against res:// path (e.g. \"assets/**/*.png\")."},
                "include_details": {"type": "boolean", "default": false, "description": "Include inspect_asset details for each asset."},
                "limit": {"type": "integer", "minimum": 1, "description": "Maximum assets to return (default 100, max 1000)."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "inspect_asset",
        "Describes what is inside one project asset file (model bounds/clips, texture dimensions/format, audio duration, .masset fields).",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "res_path": {"type": "string", "description": "Project path, e.g. \"res://assets/player.masset\" or \"res://models/ship.glb\"."}
            }),
            &["res_path"],
            None,
        ),
    ));
    tools.push(spec(
        "validate_project",
        "Checks every project file (.mproj, .mmap, .mprefab, .masset, .manim, .minput) with the engine's own loaders against the live type registry.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "build_scripts",
        "Builds the project's scripts exactly like the editor's Build button and Play do, then refreshes the script schema.",
        ToolMode::Exec,
        300,
        obj_schema(
            json!({
                "skip_pre_build": {
                    "type": "boolean",
                    "default": false,
                    "description": "Skip [build.props] pre_build_commands before cooking/building."
                }
            }),
            &[],
            None,
        ),
    ));

    // Authoring Assets (7)
    tools.push(spec(
        "scaffold_script",
        "Creates a new C++ script from the editor's template (cpp_behaviour, cpp_system, or cpp_editor_system) without overwriting existing files; optionally builds the project.",
        ToolMode::Write,
        300,
        obj_schema(
            json!({
                "name": {"type": "string", "description": "Valid C++ class name, e.g. \"PlayerController\"."},
                "kind": {"type": "string", "enum": ["cpp_behaviour", "cpp_system", "cpp_editor_system"], "description": "Template kind: \"cpp_behaviour\", \"cpp_system\", or \"cpp_editor_system\"."},
                "build": {"type": "boolean", "default": false, "description": "When true, build the project after creating the files."}
            }),
            &["name", "kind"],
            None,
        ),
    ));
    tools.push(spec(
        "create_or_update_asset",
        "Creates or updates a .masset data asset in the open project, validating type and fields against the live type registry.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "path": {"type": "string", "description": "Asset res:// path ending in .masset."},
                "type": {"type": "string", "description": "Registered data asset type (required when creating, e.g. \"Material\")."},
                "fields": {"type": "object", "description": "Field name to JSON value."},
                "create_only": {"type": "boolean", "default": false, "description": "Refuse to overwrite an asset that already exists."}
            }),
            &["path", "fields"],
            None,
        ),
    ));
    tools.push(spec(
        "wire_event_callback",
        "Wires, removes, replaces, or clears a reflected Event callback on a node's component in the open map, validating target component, method, and argument type.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "source_node": {"$ref": "#/$defs/NodeSelector"},
                "source_component": {"type": "string", "description": "Component type owning the Event field."},
                "event_field": {"type": "string", "description": "Event field name on source_component."},
                "action": {"type": "string", "enum": ["add", "remove", "replace", "clear"], "default": "add"},
                "target_node": {"$ref": "#/$defs/NodeSelector"},
                "target_component": {"type": "string", "description": "Target component type or \"GameObject\"."},
                "method": {"type": "string", "description": "Reflected callable method name (or \"SetActive\" for GameObject)."},
                "argument": {"description": "Optional scalar argument matching the method signature."}
            }),
            &["source_node", "source_component", "event_field"],
            Some(json!({"NodeSelector": node_selector_def()})),
        ),
    ));
    tools.push(spec(
        "create_prefab_from_node",
        "Extracts an existing map node subtree into a reusable .mprefab file (optionally replacing the node with a prefab instance) or builds a .mprefab directly from a declarative node spec.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "path": {"type": "string", "description": "Destination res:// path ending in .mprefab."},
                "node": {"$ref": "#/$defs/NodeSelector", "description": "Existing node subtree to extract (mutually exclusive with spec)."},
                "spec": {"type": "object", "description": "Declarative prefab tree {name?, tag?, layer?, active?, components?, children?} (mutually exclusive with node)."},
                "replace_with_instance": {"type": "boolean", "default": true, "description": "When extracting from node, replace it in the open map with an instance of the new prefab."},
                "overwrite": {"type": "boolean", "default": false, "description": "Allow overwriting an existing .mprefab file."}
            }),
            &["path"],
            Some(json!({"NodeSelector": node_selector_def()})),
        ),
    ));
    tools.push(spec(
        "preview_ui_document",
        "Loads a .uxml document (with optional .uss stylesheets), computes Yoga flexbox layout bounding boxes for all elements, and renders a PNG preview offscreen when a renderer is available.",
        ToolMode::Read,
        60,
        obj_schema(
            json!({
                "path": {"type": "string", "description": "res:// path to a .uxml file."},
                "stylesheets": {"type": "array", "items": {"type": "string"}, "description": "Optional extra res:// .uss stylesheets."},
                "width": {"type": "integer", "minimum": 64, "maximum": 4096, "default": 1280},
                "height": {"type": "integer", "minimum": 64, "maximum": 4096, "default": 720},
                "scale": {"type": "number", "minimum": 0.25, "maximum": 4.0, "default": 1.0},
                "named_only": {"type": "boolean", "default": false},
                "background": {"type": "array", "items": {"type": "number"}, "minItems": 4, "maxItems": 4}
            }),
            &["path"],
            None,
        ),
    ));
    tools.push(spec(
        "inspect_or_edit_animator",
        "Reads or atomically edits/creates a .manim animator controller (model, loop_clips, parameters, layers, states, blend trees, transitions, and conditions).",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "path": {"type": "string", "description": "res:// path ending in .manim."},
                "create": {"type": "boolean", "default": false, "description": "Create the .manim file if it does not exist."},
                "ops": {
                    "type": "array",
                    "description": "Operations to apply in order (set_model, set_parameter, remove_parameter, set_layer, remove_layer, set_state, remove_state, add_transition, set_transition, remove_transition). Omit to inspect.",
                    "items": {"type": "object", "required": ["op"]}
                }
            }),
            &["path"],
            None,
        ),
    ));
    tools.push(spec(
        "render_asset_preview",
        "Renders a standalone .glb/.gltf/.fbx/.obj model, .mprefab prefab, or .masset Material in an isolated offscreen preview scene and returns a PNG plus computed world bounds.",
        ToolMode::Read,
        60,
        obj_schema(
            json!({
                "res_path": {"type": "string", "description": "res:// path to a model, .mprefab, or .masset Material."},
                "width": {"type": "integer", "minimum": 64, "maximum": 2048, "default": 512},
                "height": {"type": "integer", "minimum": 64, "maximum": 2048, "default": 512},
                "yaw": {"type": "number", "default": 35.0},
                "pitch": {"type": "number", "default": 22.0},
                "shape": {"type": "string", "enum": ["sphere", "cube", "capsule", "cylinder", "plane"], "default": "sphere"}
            }),
            &["res_path"],
            None,
        ),
    ));

    // Authoring Project (3)
    tools.push(spec(
        "manage_input_actions",
        "Reads or atomically edits the open project's .minput input actions file and regenerates its C++ header.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "ops": {
                    "type": "array",
                    "description": "Operations to apply in order (create_file, add_map, remove_map, add_action, remove_action, add_binding, remove_binding, add_composite, set_header). Omit for a read-only summary.",
                    "items": {
                        "type": "object",
                        "required": ["op"],
                        "properties": {
                            "op": {
                                "type": "string",
                                "enum": [
                                    "create_file", "add_map", "remove_map",
                                    "add_action", "remove_action", "add_binding",
                                    "remove_binding", "add_composite", "set_header"
                                ]
                            }
                        }
                    }
                }
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "manage_maps_and_settings",
        "Manages the open project's maps and settings: create_map, open_map, set_main_map, or update_settings.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "action": {"type": "string", "enum": ["create_map", "open_map", "set_main_map", "update_settings"], "description": "Action to perform."},
                "path": {"type": "string", "description": "res:// path to the .mmap (for create_map, open_map, set_main_map)."},
                "template": {"type": "string", "enum": ["2d", "3d"], "description": "Map template for create_map: \"2d\" or \"3d\"."},
                "open": {"type": "boolean", "default": false, "description": "create_map only: open the new map after writing it."},
                "discard": {"type": "boolean", "default": false, "description": "open_map/create_map: allow discarding unsaved map changes."},
                "settings": {"type": "object", "description": "update_settings only: dotted or nested project settings."}
            }),
            &["action"],
            None,
        ),
    ));
    tools.push(spec(
        "manage_checkpoints",
        "Creates, lists, or restores Git safety checkpoints under refs/mercury/checkpoints/<n> without modifying the working tree on create. Lore repositories return a not-supported error.",
        ToolMode::Write,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "action": {"type": "string", "enum": ["create", "list", "restore"], "description": "Checkpoint operation to perform."},
                "label": {"type": "string", "description": "Optional label/message for action=\"create\"."},
                "ref": {"type": "string", "description": "Checkpoint number or full ref (refs/mercury/checkpoints/<n>) for action=\"restore\"."},
                "confirm": {"type": "boolean", "default": false, "description": "Must be true for action=\"restore\", which overwrites working tree files."}
            }),
            &["action"],
            None,
        ),
    ));

    // Play & Runtime (25)
    let mut play_start_spec = spec(
        "play_start",
        "Starts a Play session in the editor (same build-and-run path as the editor's Play button). Pass paused: true to freeze on the first rendered frame for live step-by-step control (waits until running by default when paused: true; pass wait: false to return immediately). Returns {state, map, paused, console_cursor, target, executable}.",
        ToolMode::Exec,
        600,
        obj_schema(
            json!({
                "map": {"type": "string", "description": "res:// path to a .mmap to play. Defaults to the open map or project main map."},
                "save": {"type": "boolean", "default": false, "description": "Save the open map before playing if it has unsaved changes."},
                "paused": {"type": "boolean", "default": false, "description": "Start the simulation paused after the first rendered frame so an agent can drive it deterministically via play_step (also ignores local user input and waits for running by default)."},
                "ignore_user_input": {"type": "boolean", "description": "Ignore physical keyboard, mouse, and gamepad input from the human user while running (defaults to true when paused is true)."},
                "env": {"type": "array", "items": {"type": "string"}, "description": "Optional KEY=VALUE environment variables passed to the launched game process (e.g. MM3DS_START_SCENE=z2_miturin)."},
                "wait": {"type": "boolean", "description": "Wait until Play reaches running state (or fails) before returning. When omitted, defaults to paused (true when paused: true, false otherwise)."},
                "timeout_s": {"type": "integer", "minimum": 1, "maximum": 600, "default": 120, "description": "Maximum seconds to wait for Play to reach running state when waiting (default 120)."},
                "skip_pre_build": {"type": "boolean", "default": false, "description": "Skip [build.props] pre_build_commands before cooking/building."}
            }),
            &[],
            None,
        ),
    );
    play_start_spec.long_running = false;
    tools.push(play_start_spec);
    tools.push(spec(
        "play_stop",
        "Stops the current Play session (build or game child process) and returns {state: \"idle\"}.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "play_status",
        "Reports the Play session's state without changing it: {state, last_build_succeeded, map, target, executable, frames, sim_frames, sim_time, fps, map_loading, paused, user_input_ignored, window_width, window_height, held_keys, held_mouse, cursor}.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "play_logs",
        "Reads build and game output from the editor's Console (sources \"build\" and \"game\").",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "cursor": {"type": "integer", "minimum": 0, "description": "Where to continue reading (console_cursor or next_cursor)."},
                "limit": {"type": "integer", "minimum": 1, "maximum": 1000, "default": 200, "description": "Maximum entries to return (1 to 1000, default 200)."},
                "levels": {"type": "array", "items": {"type": "string", "enum": ["info", "warning", "error"]}, "description": "Exact severities to keep."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "play_input",
        "Sends live input commands (press, release, tap, hold, mouse, move, click, look, scroll, type, pad, release_all, wait) to the running Play session. Ignores physical user input by default so human mouse/keyboard activity does not conflict.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "lines": {"type": "array", "items": {"type": "string"}, "description": "Input commands without frame numbers (e.g. \"press w\", \"move 0.5n 0.5n\", \"click left\", \"pad axis lx 1.0\", \"release_all\")."},
                "ignore_user_input": {"type": "boolean", "default": true, "description": "Ignore physical keyboard, mouse, and gamepad input while the agent controls the game (default true)."}
            }),
            &["lines"],
            None,
        ),
    ));
    tools.push(spec(
        "play_pause",
        "Freezes the running Play session's simulation clock while keeping rendering, captures, and live input inspection responsive.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "play_resume",
        "Unfreezes a paused Play session so real-time simulation continues. Pass restore_user_input: true to hand keyboard/mouse/gamepad control back to the human user.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "restore_user_input": {"type": "boolean", "default": false, "description": "Re-enable physical user keyboard, mouse, and gamepad input when resuming."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "play_step",
        "Atomic live agent control turn: applies optional inputs (keyboard, mouse, normalized clicks, smooth camera look, virtual gamepad), advances the simulation deterministically by N frames or duration seconds at fixed_fps, optionally auto-pauses, and atomically returns a live PNG screenshot plus held-input telemetry and optional scene node state.",
        ToolMode::Exec,
        60,
        obj_schema(
            json!({
                "inputs": {"type": "array", "items": {"type": "string"}, "description": "Live input commands to apply at the start of this step (press, release, tap, hold, mouse, move, click, look, scroll, type, pad, release_all, wait map)."},
                "frames": {"type": "integer", "minimum": 0, "maximum": 1800, "description": "Exact deterministic simulation frames to advance (0 to 1800; 0 observes without advancing). Overrides duration."},
                "duration": {"type": "number", "minimum": 0, "maximum": 30, "description": "Simulation time in seconds to advance at fixed_fps (0 to 30). Ignored when frames is set."},
                "fixed_fps": {"type": "integer", "minimum": 10, "maximum": 240, "default": 60, "description": "Deterministic simulation frame rate used during the step (default 60 Hz)."},
                "spread_look": {"type": "boolean", "default": true, "description": "When true and frames > 1, divides `look dx dy` evenly across all stepped frames for smooth camera rotation."},
                "wait_map": {"type": "boolean", "default": true, "description": "Wait for any background map load to finish before counting step frames."},
                "pause_after": {"type": "boolean", "default": true, "description": "Freeze simulation automatically at the end of the step so the game does not drift while inspecting the screenshot."},
                "ignore_user_input": {"type": "boolean", "default": true, "description": "Ignore physical keyboard, mouse, and gamepad input while the agent controls the game (default true)."},
                "capture": {"type": "boolean", "default": true, "description": "Capture the final stepped frame as a PNG and include its path in the response."},
                "width": {"type": "integer", "minimum": 0, "maximum": 3840, "description": "Capture width in pixels (default 640 when capture is true; 0 for native window size)."},
                "height": {"type": "integer", "minimum": 0, "maximum": 2160, "description": "Capture height in pixels (default 360 when capture is true; 0 for native window size)."},
                "nodes": {"type": "array", "items": {"type": "string"}, "description": "Optional node paths (or \"*\") to dump atomically at the end of the step alongside the screenshot."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "play_dump",
        "Writes a runtime dump of the running Play session and returns {path, nodes, errors}.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "nodes": {"type": "array", "items": {"type": "string"}, "description": "Node paths to dump (default every node)."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "play_capture",
        "Captures the running Play session's next frame to a PNG in .mercury/tmp (optionally downscaled on GPU via width/height) and returns {path, bytes}.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "width": {"type": "integer", "minimum": 0, "maximum": 3840, "description": "Optional capture width in pixels (64..3840, or 0 for native window size)."},
                "height": {"type": "integer", "minimum": 0, "maximum": 2160, "description": "Optional capture height in pixels (64..2160, or 0 for native window size)."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "play_record",
        "Records a low-res 30 fps MP4 gameplay clip via ffmpeg from the running Play session into .mercury/tmp for visual debugging and returns {path, bytes, frames, fps, width, height}.",
        ToolMode::Exec,
        120,
        obj_schema(
            json!({
                "duration": {"type": "number", "minimum": 0.1, "maximum": 30, "default": 3, "description": "Clip length in seconds (0.1 to 30, default 3). Ignored when frames is set."},
                "frames": {"type": "integer", "minimum": 1, "maximum": 1800, "description": "Exact number of video frames to record (1 to 1800); overrides duration."},
                "fps": {"type": "integer", "minimum": 1, "maximum": 60, "default": 30, "description": "Output frame rate (1 to 60, default 30)."},
                "width": {"type": "integer", "minimum": 64, "maximum": 1920, "default": 640, "description": "Output width in pixels (64 to 1920, default 640, rounded to even)."},
                "height": {"type": "integer", "minimum": 64, "maximum": 1080, "default": 360, "description": "Output height in pixels (64 to 1080, default 360, rounded to even)."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "hot_reload_status",
        "Reports the running Play session's hot-reload watcher status, reload/failure counts, script generation, and active live-tuning override count.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        empty_obj_schema(),
    ));
    tools.push(spec(
        "hot_reload_asset",
        "Reloads a single res:// asset (or \"*\" for all cached assets + pending watcher changes) inside the running Play session without restarting.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "path": {"type": "string", "description": "res:// path to reload (material .masset, texture, model, .uxml, .uss, .minput, .mprefab, .manim, .maudio), or \"*\" for all."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "hot_reload_script",
        "Hot-reloads a C++ gameplay module (.dylib/.so/.dll) inside the running Play session, preserving reflected Behaviour state. Optionally runs build_command first and keeps the previous module live on compile/ABI failure.",
        ToolMode::Exec,
        180,
        obj_schema(
            json!({
                "dylib": {"type": "string", "description": "Path to the reloadable script shared library (defaults to previously loaded module)."},
                "build_command": {"type": "array", "items": {"type": "string"}, "description": "Optional argv array to rebuild the module before reloading."},
                "working_dir": {"type": "string", "description": "Optional working directory for build_command."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "live_get_property",
        "Reads a reflected component or Behaviour field directly from a running Play session entity.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "node": {"type": "string", "description": "Node path in the live scene (e.g. \"Root/Player\")."},
                "component": {"type": "string", "description": "Component or script type name (e.g. \"Transform\", \"MeshRenderer\", \"Ball\")."},
                "field": {"type": "string", "description": "Reflected field name."}
            }),
            &["node", "component", "field"],
            None,
        ),
    ));
    tools.push(spec(
        "live_set_property",
        "Live-edits a reflected component or Behaviour field on a running Play session entity and records the original value for revert/commit.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "node": {"type": "string", "description": "Node path in the live scene."},
                "component": {"type": "string", "description": "Component or script type name."},
                "field": {"type": "string", "description": "Reflected field name."},
                "value": {"description": "New JSON value (number, bool, string, [x,y], [x,y,z], [r,g,b,a], or tagged mtext object)."}
            }),
            &["node", "component", "field", "value"],
            None,
        ),
    ));
    tools.push(spec(
        "live_set_material",
        "Live-edits a .masset material property across all running entities using it (with optional persist=true to save to disk).",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "path": {"type": "string", "description": "res:// path to the .masset material."},
                "field": {"type": "string", "description": "Material property name (e.g. \"color\", \"metallic\", \"roughness\")."},
                "value": {"description": "New JSON value."},
                "persist": {"type": "boolean", "default": false, "description": "When true, also atomically writes the .masset file to disk."}
            }),
            &["path", "field", "value"],
            None,
        ),
    ));
    tools.push(spec(
        "live_overrides",
        "Lists, reverts, or commits (keeps) Play-mode live property overrides back to the current .mmap and .masset files.",
        ToolMode::Exec,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "action": {"type": "string", "enum": ["list", "revert", "revert_all", "commit"], "default": "list"},
                "is_material": {"type": "boolean", "default": false},
                "node": {"type": "string"},
                "component": {"type": "string"},
                "path": {"type": "string"},
                "field": {"type": "string"},
                "persist_materials": {"type": "boolean", "default": true}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "inspect_runtime_entity",
        "Runs the map headlessly with scripted input for N frames and reports runtime node dumps.",
        ToolMode::Exec,
        600,
        obj_schema(
            json!({
                "map": {"type": "string", "description": "res:// path to a .mmap to run. Defaults to open map or main map."},
                "frames": {"type": "integer", "minimum": 1, "maximum": 3600, "default": 60, "description": "Frames to simulate (1 to 3600, default 60)."},
                "inputs": {
                    "type": "array",
                    "description": "Scripted inputs {frame, command, args}.",
                    "items": {
                        "type": "object",
                        "required": ["frame", "command"],
                        "properties": {
                            "frame": {"type": "integer", "minimum": 1, "maximum": 3600},
                            "command": {"type": "string", "enum": ["press", "release", "tap", "mouse", "look"]},
                            "args": {"type": "array", "items": {"type": "string"}}
                        }
                    }
                },
                "dump_at": {"type": "array", "items": {"type": "integer", "minimum": 1, "maximum": 3600}, "description": "Frames at which to write a runtime dump. Defaults to [frames]."},
                "nodes": {"type": "array", "items": {"type": "string"}, "description": "Node paths to dump at each frame."},
                "save": {"type": "boolean", "default": false, "description": "Save the open map before running if it has unsaved changes."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "test_gameplay",
        "Validates the project, builds scripts if needed, runs the map headlessly with an input script, evaluates declarative entity assertions, and returns pass/fail diagnostics and keyframe PNG captures.",
        ToolMode::Exec,
        600,
        obj_schema(
            json!({
                "map": {"type": "string", "description": "res:// path to a .mmap (defaults to open map or main map)."},
                "frames": {"type": "integer", "minimum": 1, "maximum": 3600, "default": 120},
                "input_script": {"type": "string", "description": "Optional raw MERCURY_INPUT_SCRIPT lines."},
                "inputs": {"type": "array", "description": "Optional structured inputs [{frame, command, args}]."},
                "capture_at": {"type": "array", "items": {"type": "integer", "minimum": 1, "maximum": 3600}},
                "assertions": {"type": "array", "description": "Assertions [{at_frame?, node, component?, field?, op, value?, tolerance?}]."},
                "validate": {"type": "boolean", "default": true},
                "save": {"type": "boolean", "default": false},
                "save_as": {"type": "string", "description": "Optional res://tests/<name>.mtest path to save this test as a reusable format-2 .mtest file runnable via 'mercury test'."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "profile_simulation_frame",
        "Runs a headless simulation burst and returns frame avg/p50/p95/p99/max timings, per-phase CPU/GPU scopes (update, on_tick, physics_step, render, sync_scene, ui_prepare), counters (draw_calls, entities, physics_bodies), and slowest/latest flamegraph spans.",
        ToolMode::Exec,
        300,
        obj_schema(
            json!({
                "map": {"type": "string", "description": "res:// path to a .mmap (defaults to open map or main map)."},
                "warmup_frames": {"type": "integer", "minimum": 0, "maximum": 600, "default": 15},
                "frames": {"type": "integer", "minimum": 1, "maximum": 1200, "default": 60},
                "fixed_dt": {"type": "boolean", "default": true},
                "save": {"type": "boolean", "default": false}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "bake_light_probes",
        "Triggers an immediate multi-bounce cubemap capture and IBL prefilter on the active scene's LightProbeVolume, optionally returning before/after viewport PNG captures.",
        ToolMode::Write,
        120,
        obj_schema(
            json!({
                "bounces": {"type": "integer", "minimum": 1, "maximum": 4},
                "capture_size": {"type": "integer", "minimum": 64, "maximum": 1024},
                "capture_before_after": {"type": "boolean", "default": false}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "capture_editor_panel",
        "Captures a specific editor panel (or \"editor\" for the full window, or \"list\" to list panels) to PNG.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "panel": {"type": "string", "default": "editor", "description": "Panel ID (editor, scene, hierarchy, inspector, project, console, lore, ui_builder, input_actions, flamegraph, toolbar, camera_preview, or \"list\")."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "get_editor_flamegraph",
        "Returns live editor flamegraph profiling data: frame time percentiles, top CPU hotspots by self/total time, renderer counters, and the full hierarchical span tree of the latest, slowest, or specified frame. Also supports pause/resume/reset.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "action": {"type": "string", "enum": ["summary", "frame", "reset", "pause", "resume"], "default": "summary"},
                "frame": {"description": "Frame selector: \"latest\", \"slowest\", or an integer frame_index."},
                "top_n": {"type": "integer", "minimum": 1, "maximum": 100, "default": 15},
                "min_duration_us": {"type": "number", "minimum": 0, "default": 0}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "get_crash_reports",
        "Lists and reads recorded Mercury Editor/Player crash reports (stack traces, profiler scope breadcrumbs, open project/map, recent logs), or marks/clears them.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "action": {"type": "string", "enum": ["list", "mark_read", "clear"], "default": "list"},
                "limit": {"type": "integer", "minimum": 1, "maximum": 50, "default": 10},
                "include_text": {"type": "boolean", "default": true}
            }),
            &[],
            None,
        ),
    ));

    // Guides, API & Packaging (4)
    tools.push(spec(
        "get_agent_guides",
        "Returns Mercury project guides (AGENTS.md, CLAUDE.md, GEMINI.md, cpp) generated from the live project.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "files": {"type": "array", "items": {"type": "string"}, "description": "Which guides to return: any of AGENTS.md, CLAUDE.md, GEMINI.md, cpp. Omit for all."}
            }),
            &[],
            None,
        ),
    ));
    tools.push(spec(
        "search_api",
        "Searches the SDK's public C++ headers for a symbol and returns its signature, doc comment, and header path.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "query": {"type": "string", "description": "A C++ symbol name or substring, e.g. \"CharacterController\"."},
                "limit": {"type": "integer", "minimum": 1, "maximum": 100, "default": 10, "description": "Maximum results (1 to 100, default 10)."}
            }),
            &["query"],
            None,
        ),
    ));
    tools.push(spec(
        "search_examples",
        "Searches indexed C++ scripts, input maps, assets, and project configs from Mercury's official example projects. Read full snippets via mercury://examples/{id} or pass include_content: true.",
        ToolMode::Read,
        DEFAULT_TIMEOUT_SECS,
        obj_schema(
            json!({
                "query": {"type": "string", "description": "Keywords, class name, or Mercury API to search for, e.g. \"CharacterController jump\"."},
                "limit": {"type": "integer", "minimum": 1, "maximum": 30, "default": 10, "description": "Maximum snippets to return (1 to 30, default 10)."},
                "include_content": {"type": "boolean", "default": false, "description": "Include snippet source text directly in the search response."}
            }),
            &["query"],
            None,
        ),
    ));
    tools.push(spec(
        "package_project",
        "Builds and packages the open project for macOS (.app bundle), Linux, or WebAssembly using the editor's ReleaseBuild pipeline.",
        ToolMode::Exec,
        600,
        obj_schema(
            json!({
                "target": {"type": "string", "enum": ["macos", "player", "linux", "web"], "description": "Release target (default: host OS)."},
                "output": {"type": "string", "description": "Output folder inside the project root (default: Builds/<project>-<target>)."},
                "name": {"type": "string", "description": "Bundle / executable name override."},
                "display_name": {"type": "string", "description": "Finder / window title display name override."},
                "publisher": {"type": "string", "description": "Publisher / copyright string override."},
                "bundle_id": {"type": "string", "description": "Bundle identifier override."},
                "version": {"type": "string", "description": "Version string override."},
                "description": {"type": "string", "description": "Package description override."},
                "icon": {"type": "string", "description": "Path or res:// path to .icns or .png icon."},
                "pack_size_mb": {"type": "integer", "minimum": 0, "description": "Split .mpk archives past N MiB (0 keeps one file)."},
                "compression": {"type": "string", "enum": ["none", "fast", "balanced", "max"], "description": ".mpk zstd compression preset: none (fastest), fast (level 1), balanced (level 3), max (level 19)."},
                "pack_all_files": {"type": "boolean", "description": "Pack every non-source file in the project instead of only reachable referenced assets."},
                "min_macos": {"type": "string", "description": "LSMinimumSystemVersion for macOS (default: 26.0)."},
                "identity": {"type": "string", "description": "macOS codesign identity (default: '-')."},
                "no_sign": {"type": "boolean", "description": "Skip macOS codesigning."},
                "zip": {"type": "boolean", "description": "Also create a .zip / .tar.gz archive."},
                "create_archive": {"type": "boolean", "description": "Alias for zip."},
                "verbose": {"type": "boolean", "description": "Include verbose packaging logs."}
            }),
            &[],
            None,
        ),
    ));

    debug_assert_eq!(tools.len(), 61);
    tools
}
