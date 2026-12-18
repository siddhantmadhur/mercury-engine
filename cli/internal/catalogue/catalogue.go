// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package catalogue holds the canonical list of Mercury editor RPC tools,
// their Read/Write/Exec modes, reply timeouts, descriptions, and JSON schemas.
package catalogue

import (
	"encoding/json"
	"fmt"
)

// DefaultTimeoutSecs is the default RPC timeout for tools that do not ask for
// a longer one. Tool calls queue onto the editor's UI thread.
const DefaultTimeoutSecs uint32 = 30

// Mode describes what a tool may do to the editor or project.
type Mode string

const (
	ModeRead  Mode = "read"
	ModeWrite Mode = "write"
	ModeExec  Mode = "exec"
)

// Scope describes the minimum client grant scope required to invoke a tool.
type Scope string

const (
	ScopeRead   Scope = "read"
	ScopeAssets Scope = "assets"
	ScopeFull   Scope = "full"
)

// Group categorizes tools for MCP search/discovery and group filtering.
type Group string

const (
	GroupScene   Group = "scene"
	GroupAssets  Group = "assets"
	GroupScripts Group = "scripts"
	GroupPlay    Group = "play"
	GroupTest    Group = "test"
	GroupDebug   Group = "debug"
	GroupDocs    Group = "docs"
	GroupPackage Group = "package"
)

// AllGroups lists every valid tool group in display order.
var AllGroups = []Group{
	GroupScene,
	GroupAssets,
	GroupScripts,
	GroupPlay,
	GroupTest,
	GroupDebug,
	GroupDocs,
	GroupPackage,
}

// ToolSpec describes one editor RPC tool.
type ToolSpec struct {
	Name            string
	Description     string
	Mode            Mode
	Scope           Scope
	Group           Group
	TimeoutSecs     uint32
	LongRunning     bool
	InputSchemaJSON string
}

// IsReadOnly reports whether this tool is allowed when the server is in
// read-only mode.
func (s ToolSpec) IsReadOnly() bool {
	return s.Mode == ModeRead
}

func scopeForTool(name string, mode Mode) Scope {
	if mode == ModeRead {
		return ScopeRead
	}
	switch name {
	case "create_or_update_asset", "scaffold_script", "build_scripts",
		"manage_input_actions", "manage_maps_and_settings":
		return ScopeAssets
	default:
		return ScopeFull
	}
}

func groupForTool(name string) Group {
	switch name {
	case "get_editor_state", "find_nodes", "get_node", "apply_scene_operations",
		"select_node", "save_map", "undo", "redo", "query_scene_spatial",
		"capture_viewport", "wire_event_callback", "create_prefab_from_node",
		"manage_maps_and_settings", "manage_checkpoints", "bake_light_probes",
		"batch":
		return GroupScene
	case "list_project_assets", "inspect_asset", "validate_project",
		"create_or_update_asset", "preview_ui_document",
		"inspect_or_edit_animator", "render_asset_preview",
		"manage_input_actions":
		return GroupAssets
	case "get_component_schema", "scaffold_script", "build_scripts":
		return GroupScripts
	case "play_start", "play_stop", "play_status", "play_logs", "play_input",
		"play_pause", "play_resume", "play_step", "play_dump", "play_capture",
		"play_record", "hot_reload_status", "hot_reload_asset",
		"hot_reload_script", "live_get_property", "live_set_property",
		"live_set_material", "live_overrides":
		return GroupPlay
	case "inspect_runtime_entity", "test_gameplay", "profile_simulation_frame":
		return GroupTest
	case "get_agent_guides", "search_api", "search_examples":
		return GroupDocs
	case "package_project":
		return GroupPackage
	default:
		return GroupDebug
	}
}

func spec(name, description string, mode Mode, timeoutSecs uint32, schema map[string]any) ToolSpec {
	if timeoutSecs == 0 {
		timeoutSecs = DefaultTimeoutSecs
	}
	raw, err := json.Marshal(schema)
	if err != nil {
		panic(fmt.Sprintf("invalid schema for %s: %v", name, err))
	}
	return ToolSpec{
		Name:            name,
		Description:     description,
		Mode:            mode,
		Scope:           scopeForTool(name, mode),
		Group:           groupForTool(name),
		TimeoutSecs:     timeoutSecs,
		LongRunning:     timeoutSecs > 60,
		InputSchemaJSON: string(raw),
	}
}

func emptyObjSchema() map[string]any {
	return map[string]any{
		"type":       "object",
		"properties": map[string]any{},
	}
}

func objSchema(props map[string]any, required []string, defs map[string]any) map[string]any {
	out := map[string]any{
		"type":       "object",
		"properties": props,
	}
	if len(required) > 0 {
		out["required"] = required
	}
	if len(defs) > 0 {
		out["$defs"] = defs
	}
	return out
}

func nodeSelectorDef() map[string]any {
	return map[string]any{
		"type":        "object",
		"description": "A reference to one node of the open map: give exactly one of uid and path.",
		"properties": map[string]any{
			"uid": map[string]any{
				"description": "The node's uid, from any tool result (uid). Stable while the editor is running and the node exists; not saved in the map file. A number or a decimal string.",
				"anyOf": []any{
					map[string]any{"type": "integer", "minimum": 0},
					map[string]any{"type": "string"},
				},
			},
			"path": map[string]any{
				"type":        "string",
				"description": "The node's full path starting at the root's name, such as \"Root/Player/Camera\". The engine's own form without the root (\"Player/Camera\", and \".\" for the root) is accepted too.",
			},
		},
	}
}

func opNodeSelectorDef() map[string]any {
	def := nodeSelectorDef()
	props := def["properties"].(map[string]any)
	props["alias"] = map[string]any{
		"type":        "string",
		"description": "The id an earlier create or instantiate_prefab operation of the SAME batch gave its node. Only valid inside apply_scene_operations.",
	}
	return def
}

func transformArgsDef() map[string]any {
	vec3 := map[string]any{"type": "array", "items": map[string]any{"type": "number"}, "minItems": 3, "maxItems": 3}
	vec4 := map[string]any{"type": "array", "items": map[string]any{"type": "number"}, "minItems": 4, "maxItems": 4}
	pos := cloneMap(vec3)
	pos["description"] = "Local position [x, y, z] in world units (meters to the physics), relative to the parent."
	rot := cloneMap(vec3)
	rot["description"] = "Local rotation as Euler angles [x, y, z] in DEGREES, applied X, then Y, then Z. Give this or rotation_quat, not both."
	quat := cloneMap(vec4)
	quat["description"] = "Local rotation as a quaternion [x, y, z, w] (normalized for you; it must not be all zeros). Give this or rotation_euler_degrees, not both."
	scale := cloneMap(vec3)
	scale["description"] = "Local scale [x, y, z]; 1 is the original size."
	return map[string]any{
		"type":                 "object",
		"additionalProperties": false,
		"properties": map[string]any{
			"position":               pos,
			"rotation_euler_degrees": rot,
			"rotation_quat":          quat,
			"scale":                  scale,
		},
	}
}

func componentArgsDef() map[string]any {
	return map[string]any{
		"type":                 "object",
		"additionalProperties": false,
		"required":             []string{"type"},
		"properties": map[string]any{
			"type": map[string]any{"type": "string", "description": "Component type name."},
			"props": map[string]any{
				"type":        "object",
				"description": "Initial property values by field name.",
			},
		},
	}
}

// sceneOperationDef is one apply_scene_operations operation: a oneOf with a
// branch per op. Each branch's properties must match AllowedKeys() in
// editor/rpc/tools/scene_write.cc, and its required list what ParseOperation
// there requires.
func sceneOperationDef() map[string]any {
	opRef := func(description string) map[string]any {
		return map[string]any{"$ref": "#/$defs/OpNodeSelector", "description": description}
	}
	aliasID := map[string]any{
		"type":        "string",
		"description": "Names this node so later operations in the SAME batch can refer to it with {\"alias\": id}.",
	}
	transform := map[string]any{
		"$ref":        "#/$defs/TransformArgs",
		"description": "The new node's local transform.",
	}
	transformProps := transformArgsDef()["properties"].(map[string]any)
	componentProps := componentArgsDef()["properties"].(map[string]any)

	branch := func(op, description string, props map[string]any, required []string, extra map[string]any) map[string]any {
		props["op"] = map[string]any{"const": op}
		out := map[string]any{
			"type":                 "object",
			"description":          description,
			"additionalProperties": false,
			"required":             append([]string{"op"}, required...),
			"properties":           props,
		}
		for k, v := range extra {
			out[k] = v
		}
		return out
	}

	setTransformAny := []any{}
	for _, key := range []string{"position", "rotation_euler_degrees", "rotation_quat", "scale"} {
		setTransformAny = append(setTransformAny, map[string]any{"required": []string{key}})
	}

	return map[string]any{
		"type":        "object",
		"description": "One scene operation selected by `op` (create, instantiate_prefab, delete, reparent, set_transform, set_property, add_component, remove_component).",
		"oneOf": []any{
			branch("create", "Creates a node with a Transform and optional components.", map[string]any{
				"name":      map[string]any{"type": "string", "minLength": 1, "description": "The new node's name."},
				"parent":    opRef("The parent node. Omit for the map root."),
				"transform": transform,
				"components": map[string]any{
					"type":        "array",
					"description": "Components to add besides Transform, at most one of each type.",
					"items":       map[string]any{"$ref": "#/$defs/ComponentArgs"},
				},
				"id": aliasID,
			}, []string{"name"}, nil),
			branch("instantiate_prefab", "Instantiates a .mprefab under a parent.", map[string]any{
				"prefab":    map[string]any{"type": "string", "minLength": 1, "description": "res:// path of the .mprefab, such as \"res://prefabs/crate.mprefab\"."},
				"parent":    opRef("The parent node. Omit for the map root."),
				"name":      map[string]any{"type": "string", "minLength": 1, "description": "The instance's name. Defaults to the prefab file's stem."},
				"transform": transform,
				"id":        aliasID,
			}, []string{"prefab"}, nil),
			branch("delete", "Deletes a node and its children.", map[string]any{
				"node": opRef("The node to delete."),
			}, []string{"node"}, nil),
			branch("reparent", "Moves a node under a new parent.", map[string]any{
				"node":       opRef("The node to move."),
				"new_parent": opRef("The node's new parent."),
				"keep_world_transform": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Keep the node where it is in the world (true) or keep its local transform (false). Defaults to true.",
				},
			}, []string{"node", "new_parent"}, nil),
			branch("set_transform", "Sets parts of a node's local transform; give at least one of position, rotation_euler_degrees, rotation_quat, scale.", map[string]any{
				"node":                   opRef("The node to change."),
				"position":               transformProps["position"],
				"rotation_euler_degrees": transformProps["rotation_euler_degrees"],
				"rotation_quat":          transformProps["rotation_quat"],
				"scale":                  transformProps["scale"],
			}, []string{"node"}, map[string]any{"anyOf": setTransformAny}),
			branch("set_property", "Sets one field of a component on a node.", map[string]any{
				"node":      opRef("The node that holds the component."),
				"component": map[string]any{"type": "string", "minLength": 1, "description": "Component type name."},
				"field":     map[string]any{"type": "string", "minLength": 1, "description": "Field name, as get_component_schema lists it."},
				"value":     map[string]any{"description": "The new value, in the field's JSON form."},
			}, []string{"node", "component", "field", "value"}, nil),
			branch("add_component", "Adds a component to a node.", map[string]any{
				"node":  opRef("The node to add the component to."),
				"type":  componentProps["type"],
				"props": componentProps["props"],
			}, []string{"node", "type"}, nil),
			branch("remove_component", "Removes a component from a node.", map[string]any{
				"node": opRef("The node that holds the component."),
				"type": map[string]any{"type": "string", "minLength": 1, "description": "Component type name."},
			}, []string{"node", "type"}, nil),
			branch("place", "Places a node relative to the ground or another node, with optional offset, facing, surface alignment, and overlap avoidance.", map[string]any{
				"node": opRef("The node to place."),
				"on": map[string]any{
					"oneOf": []any{
						map[string]any{"const": "ground", "description": "Snap downward onto the nearest collider/mesh surface beneath the node."},
						map[string]any{"$ref": "#/$defs/OpNodeSelector"},
					},
					"description": "Support surface: \"ground\" or a node reference to place on top of.",
				},
				"offset": vec3Schema("Optional world-space [x, y, z] offset applied after surface placement."),
				"face": map[string]any{
					"oneOf": []any{
						vec3Schema("World-space [x, y, z] point to face (-Z forward)."),
						map[string]any{"$ref": "#/$defs/OpNodeSelector"},
					},
					"description": "Optional target node or [x, y, z] world point to orient toward (-Z forward).",
				},
				"align_to_surface": map[string]any{"type": "boolean", "default": false, "description": "Align the node's +Y axis to the hit surface normal."},
				"avoid_overlap":    map[string]any{"type": "boolean", "default": false, "description": "Nudge horizontally on XZ if the placed bounds overlap another node."},
			}, []string{"node"}, nil),
		},
	}
}

func vec3Schema(desc string) map[string]any {
	return map[string]any{
		"type":        "array",
		"items":       map[string]any{"type": "number"},
		"minItems":    3,
		"maxItems":    3,
		"description": desc,
	}
}

func cloneMap(in map[string]any) map[string]any {
	out := make(map[string]any, len(in))
	for k, v := range in {
		out[k] = v
	}
	return out
}

var allTools = buildAll()

// All returns a copy of the complete tool catalogue.
func All() []ToolSpec {
	out := make([]ToolSpec, len(allTools))
	copy(out, allTools)
	return out
}

// Find returns the ToolSpec for the given name, if it exists.
func Find(name string) (ToolSpec, bool) {
	for _, t := range allTools {
		if t.Name == name {
			return t, true
		}
	}
	return ToolSpec{}, false
}

func buildAll() []ToolSpec {
	var tools []ToolSpec

	// Core
	tools = append(tools,
		spec(
			"ping",
			"Checks that the Mercury editor is reachable. Returns {\"pong\":true,\"editor_version\":\"<version>\"}.",
			ModeRead,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"get_server_info",
			"Returns the editor RPC server's version, endpoint, read-only flag, PID, project info, and tool count.",
			ModeRead,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"list_jobs",
			"Lists active and recently finished background RPC jobs (retained for 10 minutes after completion).",
			ModeRead,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"get_job",
			"Returns the current status and (once finished) result and any images of one background RPC job without waiting.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"job_id": map[string]any{
					"type":        "string",
					"description": "The job_id returned when a tool was invoked with background=true.",
				},
			}, []string{"job_id"}, nil),
		),
	)
	waitJobSpec := spec(
		"wait_job",
		"Waits up to max_secs (default 50, max 600) for a background RPC job to finish and returns its result and any images once complete, or status \"running\" if still in progress.",
		ModeRead,
		600,
		objSchema(map[string]any{
			"job_id": map[string]any{
				"type":        "string",
				"description": "The job_id returned when a tool was invoked with background=true.",
			},
			"max_secs": map[string]any{
				"type":        "number",
				"minimum":     0,
				"maximum":     600,
				"default":     50,
				"description": "Maximum seconds to wait before returning current status (default 50, max 600).",
			},
		}, []string{"job_id"}, nil),
	)
	waitJobSpec.LongRunning = false
	tools = append(tools, waitJobSpec)
	tools = append(tools,
		spec(
			"batch",
			"Runs an ordered pipeline of editor RPC tool calls in one request, substituting {\"$from\":\"<id>.result.<path>\"} references from earlier steps. Enforces mode, scope, and review checks per step, stops on the first error, and returns per-step results and captured images.",
			ModeWrite,
			60,
			objSchema(map[string]any{
				"steps": map[string]any{
					"type":        "array",
					"minItems":    1,
					"maxItems":    100,
					"description": "Ordered tool steps to execute.",
					"items": map[string]any{
						"type":     "object",
						"required": []string{"tool"},
						"properties": map[string]any{
							"id": map[string]any{
								"type":        "string",
								"description": "Optional identifier so later steps can reference outputs via {\"$from\":\"<id>.result.<path>\"}.",
							},
							"tool": map[string]any{
								"type":        "string",
								"description": "RPC tool name to invoke.",
							},
							"args": map[string]any{
								"type":        "object",
								"description": "Arguments for the tool (may contain {\"$from\": \"...\"} references).",
							},
						},
					},
				},
			}, []string{"steps"}, nil),
		),
	)

	// Scene Read
	tools = append(tools,
		spec(
			"get_editor_state",
			"Returns a snapshot of the editor: start here to learn what is open. Result includes project ({name, root, main_map} or null), open_map ({path, dirty}), selection ({node, asset}), camera ({target, position, yaw, pitch, distance, view_2d}), play_session_running, rpc ({read_only}), and console ({errors, warnings, latest_cursor}). Engine conventions: +Y is up, right-handed, local transforms relative to parent.",
			ModeRead,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"get_component_schema",
			"Describes the components and asset types the engine knows, including the open project's scripts. Without `type`, returns {components: [{name, category, is_script}], asset_types: [{name, description}]}. With `type`, returns full field metadata.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"type": map[string]any{
					"type":        "string",
					"description": "The exact name of one component or asset type, such as \"Rigidbody\" or \"Material\". Omit to list all types.",
				},
			}, nil, nil),
		),
		spec(
			"find_nodes",
			"Finds nodes of the open map by name, component, tag or path prefix; all given filters must match. Returns {nodes: [...], truncated} in map order.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"name_glob": map[string]any{
					"type":        "string",
					"description": "Case-insensitive glob matched against node name (* and ?).",
				},
				"component": map[string]any{
					"type":        "string",
					"description": "Only nodes that have a component of this exact type.",
				},
				"tag": map[string]any{
					"type":        "string",
					"description": "Only nodes whose tag equals this string exactly.",
				},
				"path_prefix": map[string]any{
					"type":        "string",
					"description": "Only nodes whose full path starts with this prefix (e.g. \"Root/Enemies/\").",
				},
				"limit": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     1000,
					"default":     100,
					"description": "The most nodes to return, 1 to 1000. Defaults to 100.",
				},
			}, nil, nil),
		),
		spec(
			"get_node",
			"Describes one node of the open map, including its local transform, components with stored properties, and optionally direct children.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"node": map[string]any{
					"$ref": "#/$defs/NodeSelector",
				},
				"include_components": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Include the node's components with their stored properties. Defaults to true.",
				},
				"include_children": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Include the node's direct children as [{name, uid}]. Defaults to false.",
				},
			}, []string{"node"}, map[string]any{
				"NodeSelector": nodeSelectorDef(),
			}),
		),
		spec(
			"read_console",
			"Reads the editor's Console: editor messages, engine logs, build and game output. Returns {entries, next_cursor, truncated, dropped}.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"cursor": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"description": "Sequence cursor from previous read_console next_cursor or get_editor_state console.latest_cursor.",
				},
				"min_level": map[string]any{
					"type":        "string",
					"enum":        []string{"info", "warning", "error"},
					"description": "Only entries at this level or worse: \"info\", \"warning\", or \"error\".",
				},
				"limit": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     1000,
					"default":     200,
					"description": "The most entries to return, 1 to 1000. Defaults to 200.",
				},
			}, nil, nil),
		),
	)

	// Scene Write
	tools = append(tools,
		spec(
			"apply_scene_operations",
			"Edits the open map with an atomic, all-or-nothing batch of operations (create, instantiate_prefab, delete, reparent, set_transform, set_property, add_component, remove_component) as one undo step. Supports dry_run validation and intra-batch aliases. Returns the touched nodes' resulting state.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"operations": map[string]any{
					"type":        "array",
					"description": "The operations, applied in order (1 to 1000). Later operations can refer to earlier created nodes with {\"alias\": \"<id>\"}.",
					"items":       map[string]any{"$ref": "#/$defs/Operation"},
				},
				"select": map[string]any{
					"$ref":        "#/$defs/OpNodeSelector",
					"description": "A node to select in the editor once the batch succeeds (uid, path, or alias).",
				},
				"dry_run": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Validate the whole batch without changing the map, selection, or undo history.",
				},
				"return_state": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Return the post-batch state of every touched node (\"nodes\", as get_node with components) and the uids of deleted nodes (\"deleted\"). Read it to confirm what was stored (clamped values, renamed nodes) instead of calling get_node. Pass false on very large batches.",
				},
			}, []string{"operations"}, map[string]any{
				"NodeSelector":   nodeSelectorDef(),
				"OpNodeSelector": opNodeSelectorDef(),
				"TransformArgs":  transformArgsDef(),
				"ComponentArgs":  componentArgsDef(),
				"Operation":      sceneOperationDef(),
			}),
		),
		spec(
			"select_node",
			"Selects a node in the editor's hierarchy and inspector. Allowed in read-only mode.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"node": map[string]any{"$ref": "#/$defs/NodeSelector"},
			}, []string{"node"}, map[string]any{
				"NodeSelector": nodeSelectorDef(),
			}),
		),
		spec(
			"save_map",
			"Saves the open map to its .mmap file in the project. Returns {\"path\": \"res://...\"}.",
			ModeWrite,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"undo",
			"Undoes the editor's last change to the map. Returns {\"undone\": bool, \"can_undo\": bool, \"can_redo\": bool}.",
			ModeWrite,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"redo",
			"Redoes the change `undo` reverted. Returns {\"redone\": bool, \"can_undo\": bool, \"can_redo\": bool}.",
			ModeWrite,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
	)

	// Spatial & Capture
	vec3Prop := func(desc string) map[string]any {
		return map[string]any{
			"type":        "array",
			"items":       map[string]any{"type": "number"},
			"minItems":    3,
			"maxItems":    3,
			"description": desc,
		}
	}
	tools = append(tools,
		spec(
			"query_scene_spatial",
			"Queries oriented bounds and rays in the edit-mode scene (bounds, nodes_in_box, raycast, raycast_ground).",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"mode": map[string]any{
					"type":        "string",
					"enum":        []string{"bounds", "nodes_in_box", "raycast", "raycast_ground"},
					"description": "The spatial query to run.",
				},
				"node": map[string]any{
					"$ref":        "#/$defs/NodeSelector",
					"description": "The node to describe, for bounds.",
				},
				"box": map[string]any{
					"type":        "object",
					"description": "The world-space AABB {min: [x,y,z], max: [x,y,z]} for nodes_in_box.",
					"required":    []string{"min", "max"},
					"properties": map[string]any{
						"min": vec3Prop("Minimum corner [x, y, z]."),
						"max": vec3Prop("Maximum corner [x, y, z]."),
					},
				},
				"origin":    vec3Prop("Ray origin [x, y, z], for raycast / raycast_ground."),
				"direction": vec3Prop("Ray direction [x, y, z]. Defaults to straight down [0, -1, 0]."),
				"max_distance": map[string]any{
					"type":        "number",
					"description": "How far to follow the ray. Defaults to 10000.",
				},
				"layer_mask": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"description": "Bit N set tests nodes on layer N. Defaults to all layers.",
				},
			}, []string{"mode"}, map[string]any{
				"NodeSelector": nodeSelectorDef(),
			}),
		),
		spec(
			"capture_viewport",
			"Captures the 3D scene viewport as a PNG image. Returns PNG bytes and metadata (width, height, detail, visual_tokens, camera, source). Restores the editor camera afterwards.",
			ModeRead,
			60,
			objSchema(map[string]any{
				"preset": map[string]any{
					"type":        "string",
					"enum":        []string{"current", "top", "top_down", "isometric", "front", "player_pov"},
					"default":     "current",
					"description": "Where to look. \"top\" is an orthographic top-down plan view. Default current.",
				},
				"frame": map[string]any{
					"$ref":        "#/$defs/NodeSelector",
					"description": "Frame this node instead of using the preset's framing.",
				},
				"width": map[string]any{
					"type":        "integer",
					"minimum":     64,
					"maximum":     2576,
					"description": "Explicit PNG width in pixels (64 to 2576).",
				},
				"height": map[string]any{
					"type":        "integer",
					"minimum":     64,
					"maximum":     2576,
					"description": "Explicit PNG height in pixels (64 to 2576).",
				},
				"detail": map[string]any{
					"type":        "string",
					"enum":        []string{"low", "medium", "high", "max"},
					"default":     "low",
					"description": "Output resolution preset: low (672px), medium (1008px), high (1568px), max (2576px).",
				},
				"colliders": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Overlay a box around every collider node.",
				},
				"highlight": map[string]any{
					"type":        "array",
					"items":       map[string]any{"$ref": "#/$defs/NodeSelector"},
					"description": "Overlay a box around each of these nodes.",
				},
				"annotations": map[string]any{
					"type": "object",
					"properties": map[string]any{
						"labels": map[string]any{"type": "boolean", "default": false, "description": "Draw projected node name badges."},
						"bounds": map[string]any{"type": "boolean", "default": false, "description": "Draw wireframe bounding boxes around bounded nodes."},
						"grid":   map[string]any{"type": "boolean", "default": false, "description": "Draw an XZ reference grid on y=0."},
						"axes":   map[string]any{"type": "boolean", "default": false, "description": "Draw world X/Y/Z axis vectors at the origin."},
					},
					"additionalProperties": false,
					"description":          "Optional 2D/3D spatial overlay annotations drawn onto the captured PNG.",
				},
				"offscreen": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Render offscreen immediately instead of waiting for a presented frame.",
				},
			}, nil, map[string]any{
				"NodeSelector": nodeSelectorDef(),
			}),
		),
	)

	// Assets & Build
	tools = append(tools,
		spec(
			"list_project_assets",
			"Lists the open project's asset files sorted by res:// path, optionally filtered by type and path_glob.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"type": map[string]any{
					"type":        "string",
					"description": "Filter by engine asset type (Map, Prefab, Model, Texture, AudioClip, Font, UXML, StyleSheet, AnimatorController, InputActions, Script, Material, etc.).",
				},
				"path_glob": map[string]any{
					"type":        "string",
					"description": "Glob matched against res:// path (e.g. \"assets/**/*.png\").",
				},
				"include_details": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Include inspect_asset details for each asset.",
				},
				"limit": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"description": "Maximum assets to return (default 100, max 1000).",
				},
			}, nil, nil),
		),
		spec(
			"inspect_asset",
			"Describes what is inside one project asset file (model bounds/clips, texture dimensions/format, audio duration, .masset fields).",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"res_path": map[string]any{
					"type":        "string",
					"description": "Project path, e.g. \"res://assets/player.masset\" or \"res://models/ship.glb\".",
				},
			}, []string{"res_path"}, nil),
		),
		spec(
			"validate_project",
			"Checks every project file (.mproj, .mmap, .mprefab, .masset, .manim, .minput) with the engine's own loaders against the live type registry.",
			ModeRead,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"build_scripts",
			"Builds the project's scripts exactly like the editor's Build button and Play do, then refreshes the script schema.",
			ModeExec,
			300,
			emptyObjSchema(),
		),
	)

	// Authoring Assets
	tools = append(tools,
		spec(
			"scaffold_script",
			"Creates a new C++ script from the editor's template (cpp_behaviour, cpp_system, or cpp_editor_system) without overwriting existing files; optionally builds the project.",
			ModeWrite,
			300,
			objSchema(map[string]any{
				"name": map[string]any{
					"type":        "string",
					"description": "Valid C++ class name, e.g. \"PlayerController\".",
				},
				"kind": map[string]any{
					"type":        "string",
					"enum":        []string{"cpp_behaviour", "cpp_system", "cpp_editor_system"},
					"description": "Template kind: \"cpp_behaviour\", \"cpp_system\", or \"cpp_editor_system\".",
				},
				"build": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "When true, build the project after creating the files.",
				},
			}, []string{"name", "kind"}, nil),
		),
		spec(
			"create_or_update_asset",
			"Creates or updates a .masset data asset in the open project, validating type and fields against the live type registry.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"path": map[string]any{
					"type":        "string",
					"description": "Asset res:// path ending in .masset.",
				},
				"type": map[string]any{
					"type":        "string",
					"description": "Registered data asset type (required when creating, e.g. \"Material\").",
				},
				"fields": map[string]any{
					"type":        "object",
					"description": "Field name to JSON value.",
				},
				"create_only": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Refuse to overwrite an asset that already exists.",
				},
			}, []string{"path", "fields"}, nil),
		),
		spec(
			"wire_event_callback",
			"Wires, removes, replaces, or clears a reflected Event callback on a node's component in the open map, validating target component, method, and argument type.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"source_node":      map[string]any{"$ref": "#/$defs/NodeSelector"},
				"source_component": map[string]any{"type": "string", "description": "Component type owning the Event field."},
				"event_field":      map[string]any{"type": "string", "description": "Event field name on source_component."},
				"action":           map[string]any{"type": "string", "enum": []string{"add", "remove", "replace", "clear"}, "default": "add"},
				"target_node":      map[string]any{"$ref": "#/$defs/NodeSelector"},
				"target_component": map[string]any{"type": "string", "description": "Target component type or \"GameObject\"."},
				"method":           map[string]any{"type": "string", "description": "Reflected callable method name (or \"SetActive\" for GameObject)."},
				"argument":         map[string]any{"description": "Optional scalar argument matching the method signature."},
			}, []string{"source_node", "source_component", "event_field"}, map[string]any{
				"NodeSelector": nodeSelectorDef(),
			}),
		),
		spec(
			"create_prefab_from_node",
			"Extracts an existing map node subtree into a reusable .mprefab file (optionally replacing the node with a prefab instance) or builds a .mprefab directly from a declarative node spec.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"path":                  map[string]any{"type": "string", "description": "Destination res:// path ending in .mprefab."},
				"node":                  map[string]any{"$ref": "#/$defs/NodeSelector", "description": "Existing node subtree to extract (mutually exclusive with spec)."},
				"spec":                  map[string]any{"type": "object", "description": "Declarative prefab tree {name?, tag?, layer?, active?, components?, children?} (mutually exclusive with node)."},
				"replace_with_instance": map[string]any{"type": "boolean", "default": true, "description": "When extracting from node, replace it in the open map with an instance of the new prefab."},
				"overwrite":             map[string]any{"type": "boolean", "default": false, "description": "Allow overwriting an existing .mprefab file."},
			}, []string{"path"}, map[string]any{
				"NodeSelector": nodeSelectorDef(),
			}),
		),
		spec(
			"preview_ui_document",
			"Loads a .uxml document (with optional .uss stylesheets), computes Yoga flexbox layout bounding boxes for all elements, and renders a PNG preview offscreen when a renderer is available.",
			ModeRead,
			60,
			objSchema(map[string]any{
				"path":        map[string]any{"type": "string", "description": "res:// path to a .uxml file."},
				"stylesheets": map[string]any{"type": "array", "items": map[string]any{"type": "string"}, "description": "Optional extra res:// .uss stylesheets."},
				"width":       map[string]any{"type": "integer", "minimum": 64, "maximum": 4096, "default": 1280},
				"height":      map[string]any{"type": "integer", "minimum": 64, "maximum": 4096, "default": 720},
				"scale":       map[string]any{"type": "number", "minimum": 0.25, "maximum": 4.0, "default": 1.0},
				"named_only":  map[string]any{"type": "boolean", "default": false},
				"background":  map[string]any{"type": "array", "items": map[string]any{"type": "number"}, "minItems": 4, "maxItems": 4},
			}, []string{"path"}, nil),
		),
		spec(
			"inspect_or_edit_animator",
			"Reads or atomically edits/creates a .manim animator controller (model, loop_clips, parameters, layers, states, blend trees, transitions, and conditions).",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"path":   map[string]any{"type": "string", "description": "res:// path ending in .manim."},
				"create": map[string]any{"type": "boolean", "default": false, "description": "Create the .manim file if it does not exist."},
				"ops": map[string]any{
					"type":        "array",
					"description": "Operations to apply in order (set_model, set_parameter, remove_parameter, set_layer, remove_layer, set_state, remove_state, add_transition, set_transition, remove_transition). Omit to inspect.",
					"items":       map[string]any{"type": "object", "required": []string{"op"}},
				},
			}, []string{"path"}, nil),
		),
		spec(
			"render_asset_preview",
			"Renders a standalone .glb/.gltf/.fbx/.obj model, .mprefab prefab, or .masset Material in an isolated offscreen preview scene and returns a PNG plus computed world bounds.",
			ModeRead,
			60,
			objSchema(map[string]any{
				"res_path": map[string]any{"type": "string", "description": "res:// path to a model, .mprefab, or .masset Material."},
				"width":    map[string]any{"type": "integer", "minimum": 64, "maximum": 2048, "default": 512},
				"height":   map[string]any{"type": "integer", "minimum": 64, "maximum": 2048, "default": 512},
				"yaw":      map[string]any{"type": "number", "default": 35.0},
				"pitch":    map[string]any{"type": "number", "default": 22.0},
				"shape":    map[string]any{"type": "string", "enum": []string{"sphere", "cube", "capsule", "cylinder", "plane"}, "default": "sphere"},
			}, []string{"res_path"}, nil),
		),
	)

	// Authoring Project
	tools = append(tools,
		spec(
			"manage_input_actions",
			"Reads or atomically edits the open project's .minput input actions file and regenerates its C++ header.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"ops": map[string]any{
					"type":        "array",
					"description": "Operations to apply in order (create_file, add_map, remove_map, add_action, remove_action, add_binding, remove_binding, add_composite, set_header). Omit for a read-only summary.",
					"items": map[string]any{
						"type":     "object",
						"required": []string{"op"},
						"properties": map[string]any{
							"op": map[string]any{
								"type": "string",
								"enum": []string{
									"create_file", "add_map", "remove_map",
									"add_action", "remove_action", "add_binding",
									"remove_binding", "add_composite", "set_header",
								},
							},
						},
					},
				},
			}, nil, nil),
		),
		spec(
			"manage_maps_and_settings",
			"Manages the open project's maps and settings: create_map, open_map, set_main_map, or update_settings.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"action": map[string]any{
					"type":        "string",
					"enum":        []string{"create_map", "open_map", "set_main_map", "update_settings"},
					"description": "Action to perform.",
				},
				"path": map[string]any{
					"type":        "string",
					"description": "res:// path to the .mmap (for create_map, open_map, set_main_map).",
				},
				"template": map[string]any{
					"type":        "string",
					"enum":        []string{"2d", "3d"},
					"description": "Map template for create_map: \"2d\" or \"3d\".",
				},
				"open": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "create_map only: open the new map after writing it.",
				},
				"discard": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "open_map/create_map: allow discarding unsaved map changes.",
				},
				"settings": map[string]any{
					"type":        "object",
					"description": "update_settings only: dotted or nested project settings.",
				},
			}, []string{"action"}, nil),
		),
		spec(
			"manage_checkpoints",
			"Creates, lists, or restores Git safety checkpoints under refs/mercury/checkpoints/<n> without modifying the working tree on create. Lore repositories return a not-supported error.",
			ModeWrite,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"action": map[string]any{
					"type":        "string",
					"enum":        []string{"create", "list", "restore"},
					"description": "Checkpoint operation to perform.",
				},
				"label": map[string]any{
					"type":        "string",
					"description": "Optional label/message for action=\"create\".",
				},
				"ref": map[string]any{
					"type":        "string",
					"description": "Checkpoint number or full ref (refs/mercury/checkpoints/<n>) for action=\"restore\".",
				},
				"confirm": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Must be true for action=\"restore\", which overwrites working tree files.",
				},
			}, []string{"action"}, nil),
		),
	)

	// Play & Runtime
	tools = append(tools,
		spec(
			"play_start",
			"Starts a Play session in the editor (same build-and-run path as the editor's Play button). Pass paused: true to freeze on the first rendered frame for live step-by-step control. Returns {state, map, paused, console_cursor, target, executable}.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"map": map[string]any{
					"type":        "string",
					"description": "res:// path to a .mmap to play. Defaults to the open map or project main map.",
				},
				"save": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Save the open map before playing if it has unsaved changes.",
				},
				"paused": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Start the simulation paused after the first rendered frame so an agent can drive it deterministically via play_step (also ignores local user input by default).",
				},
				"ignore_user_input": map[string]any{
					"type":        "boolean",
					"description": "Ignore physical keyboard, mouse, and gamepad input from the human user while running (defaults to true when paused is true).",
				},
				"env": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Optional KEY=VALUE environment variables passed to the launched game process (e.g. MM3DS_START_SCENE=z2_miturin).",
				},
			}, nil, nil),
		),
		spec(
			"play_stop",
			"Stops the current Play session (build or game child process) and returns {state: \"idle\"}.",
			ModeExec,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"play_status",
			"Reports the Play session's state without changing it: {state, last_build_succeeded, map, target, executable, frames, sim_frames, sim_time, fps, map_loading, paused, user_input_ignored, window_width, window_height, held_keys, held_mouse, cursor}.",
			ModeRead,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"play_logs",
			"Reads build and game output from the editor's Console (sources \"build\" and \"game\").",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"cursor": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"description": "Where to continue reading (console_cursor or next_cursor).",
				},
				"limit": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     1000,
					"default":     200,
					"description": "Maximum entries to return (1 to 1000, default 200).",
				},
				"levels": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string", "enum": []string{"info", "warning", "error"}},
					"description": "Exact severities to keep.",
				},
			}, nil, nil),
		),
		spec(
			"play_input",
			"Sends live input commands (press, release, tap, hold, mouse, move, click, look, scroll, type, pad, release_all, wait) to the running Play session. Ignores physical user input by default so human mouse/keyboard activity does not conflict.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"lines": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Input commands without frame numbers (e.g. \"press w\", \"move 0.5n 0.5n\", \"click left\", \"pad axis lx 1.0\", \"release_all\").",
				},
				"ignore_user_input": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Ignore physical keyboard, mouse, and gamepad input while the agent controls the game (default true).",
				},
			}, []string{"lines"}, nil),
		),
		spec(
			"play_pause",
			"Freezes the running Play session's simulation clock while keeping rendering, captures, and live input inspection responsive.",
			ModeExec,
			DefaultTimeoutSecs,
			emptyObjSchema(),
		),
		spec(
			"play_resume",
			"Unfreezes a paused Play session so real-time simulation continues. Pass restore_user_input: true to hand keyboard/mouse/gamepad control back to the human user.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"restore_user_input": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Re-enable physical user keyboard, mouse, and gamepad input when resuming.",
				},
			}, nil, nil),
		),
		spec(
			"play_step",
			"Atomic live agent control turn: applies optional inputs (keyboard, mouse, normalized clicks, smooth camera look, virtual gamepad), advances the simulation deterministically by N frames or duration seconds at fixed_fps, optionally auto-pauses, and atomically returns a live PNG screenshot plus held-input telemetry and optional scene node state.",
			ModeExec,
			60,
			objSchema(map[string]any{
				"inputs": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Live input commands to apply at the start of this step (press, release, tap, hold, mouse, move, click, look, scroll, type, pad, release_all, wait map).",
				},
				"frames": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"maximum":     1800,
					"description": "Exact deterministic simulation frames to advance (0 to 1800; 0 observes without advancing). Overrides duration.",
				},
				"duration": map[string]any{
					"type":        "number",
					"minimum":     0,
					"maximum":     30,
					"description": "Simulation time in seconds to advance at fixed_fps (0 to 30). Ignored when frames is set.",
				},
				"fixed_fps": map[string]any{
					"type":        "integer",
					"minimum":     10,
					"maximum":     240,
					"default":     60,
					"description": "Deterministic simulation frame rate used during the step (default 60 Hz).",
				},
				"spread_look": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "When true and frames > 1, divides `look dx dy` evenly across all stepped frames for smooth camera rotation.",
				},
				"wait_map": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Wait for any background map load to finish before counting step frames.",
				},
				"pause_after": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Freeze simulation automatically at the end of the step so the game does not drift while inspecting the screenshot.",
				},
				"ignore_user_input": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Ignore physical keyboard, mouse, and gamepad input while the agent controls the game (default true).",
				},
				"capture": map[string]any{
					"type":        "boolean",
					"default":     true,
					"description": "Capture the final stepped frame as a PNG and include its path in the response.",
				},
				"width": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"maximum":     3840,
					"description": "Capture width in pixels (default 640 when capture is true; 0 for native window size).",
				},
				"height": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"maximum":     2160,
					"description": "Capture height in pixels (default 360 when capture is true; 0 for native window size).",
				},
				"nodes": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Optional node paths (or \"*\") to dump atomically at the end of the step alongside the screenshot.",
				},
			}, nil, nil),
		),
		spec(
			"play_dump",
			"Writes a runtime dump of the running Play session and returns {path, nodes, errors}.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"nodes": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Node paths to dump (default every node).",
				},
			}, nil, nil),
		),
		spec(
			"play_capture",
			"Captures the running Play session's next frame to a PNG in .mercury/tmp (optionally downscaled on GPU via width/height) and returns {path, bytes}.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"width": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"maximum":     3840,
					"description": "Optional capture width in pixels (64..3840, or 0 for native window size).",
				},
				"height": map[string]any{
					"type":        "integer",
					"minimum":     0,
					"maximum":     2160,
					"description": "Optional capture height in pixels (64..2160, or 0 for native window size).",
				},
			}, nil, nil),
		),
		spec(
			"play_record",
			"Records a low-res 30 fps MP4 gameplay clip via ffmpeg from the running Play session into .mercury/tmp for visual debugging and returns {path, bytes, frames, fps, width, height}.",
			ModeExec,
			120,
			objSchema(map[string]any{
				"duration": map[string]any{
					"type":        "number",
					"minimum":     0.1,
					"maximum":     30,
					"default":     3,
					"description": "Clip length in seconds (0.1 to 30, default 3). Ignored when frames is set.",
				},
				"frames": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     1800,
					"description": "Exact number of video frames to record (1 to 1800); overrides duration.",
				},
				"fps": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     60,
					"default":     30,
					"description": "Output frame rate (1 to 60, default 30).",
				},
				"width": map[string]any{
					"type":        "integer",
					"minimum":     64,
					"maximum":     1920,
					"default":     640,
					"description": "Output width in pixels (64 to 1920, default 640, rounded to even).",
				},
				"height": map[string]any{
					"type":        "integer",
					"minimum":     64,
					"maximum":     1080,
					"default":     360,
					"description": "Output height in pixels (64 to 1080, default 360, rounded to even).",
				},
			}, nil, nil),
		),
		spec(
			"hot_reload_status",
			"Reports the running Play session's hot-reload watcher status, reload/failure counts, script generation, and active live-tuning override count.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{}, nil, nil),
		),
		spec(
			"hot_reload_asset",
			"Reloads a single res:// asset (or \"*\" for all cached assets + pending watcher changes) inside the running Play session without restarting.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"path": map[string]any{
					"type":        "string",
					"description": "res:// path to reload (material .masset, texture, model, .uxml, .uss, .minput, .mprefab, .manim, .maudio), or \"*\" for all.",
				},
			}, nil, nil),
		),
		spec(
			"hot_reload_script",
			"Hot-reloads a C++ gameplay module (.dylib/.so/.dll) inside the running Play session, preserving reflected Behaviour state. Optionally runs build_command first and keeps the previous module live on compile/ABI failure.",
			ModeExec,
			180,
			objSchema(map[string]any{
				"dylib": map[string]any{
					"type":        "string",
					"description": "Path to the reloadable script shared library (defaults to previously loaded module).",
				},
				"build_command": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Optional argv array to rebuild the module before reloading.",
				},
				"working_dir": map[string]any{
					"type":        "string",
					"description": "Optional working directory for build_command.",
				},
			}, nil, nil),
		),
		spec(
			"live_get_property",
			"Reads a reflected component or Behaviour field directly from a running Play session entity.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"node":      map[string]any{"type": "string", "description": "Node path in the live scene (e.g. \"Root/Player\")."},
				"component": map[string]any{"type": "string", "description": "Component or script type name (e.g. \"Transform\", \"MeshRenderer\", \"Ball\")."},
				"field":     map[string]any{"type": "string", "description": "Reflected field name."},
			}, []string{"node", "component", "field"}, nil),
		),
		spec(
			"live_set_property",
			"Live-edits a reflected component or Behaviour field on a running Play session entity and records the original value for revert/commit.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"node":      map[string]any{"type": "string", "description": "Node path in the live scene."},
				"component": map[string]any{"type": "string", "description": "Component or script type name."},
				"field":     map[string]any{"type": "string", "description": "Reflected field name."},
				"value":     map[string]any{"description": "New JSON value (number, bool, string, [x,y], [x,y,z], [r,g,b,a], or tagged mtext object)."},
			}, []string{"node", "component", "field", "value"}, nil),
		),
		spec(
			"live_set_material",
			"Live-edits a .masset material property across all running entities using it (with optional persist=true to save to disk).",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"path":    map[string]any{"type": "string", "description": "res:// path to the .masset material."},
				"field":   map[string]any{"type": "string", "description": "Material property name (e.g. \"color\", \"metallic\", \"roughness\")."},
				"value":   map[string]any{"description": "New JSON value."},
				"persist": map[string]any{"type": "boolean", "default": false, "description": "When true, also atomically writes the .masset file to disk."},
			}, []string{"path", "field", "value"}, nil),
		),
		spec(
			"live_overrides",
			"Lists, reverts, or commits (keeps) Play-mode live property overrides back to the current .mmap and .masset files.",
			ModeExec,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"action":            map[string]any{"type": "string", "enum": []string{"list", "revert", "revert_all", "commit"}, "default": "list"},
				"is_material":       map[string]any{"type": "boolean", "default": false},
				"node":              map[string]any{"type": "string"},
				"component":         map[string]any{"type": "string"},
				"path":              map[string]any{"type": "string"},
				"field":             map[string]any{"type": "string"},
				"persist_materials": map[string]any{"type": "boolean", "default": true},
			}, nil, nil),
		),
		spec(
			"inspect_runtime_entity",
			"Runs the map headlessly with scripted input for N frames and reports runtime node dumps.",
			ModeExec,
			600,
			objSchema(map[string]any{
				"map": map[string]any{
					"type":        "string",
					"description": "res:// path to a .mmap to run. Defaults to open map or main map.",
				},
				"frames": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     3600,
					"default":     60,
					"description": "Frames to simulate (1 to 3600, default 60).",
				},
				"inputs": map[string]any{
					"type":        "array",
					"description": "Scripted inputs {frame, command, args}.",
					"items": map[string]any{
						"type":     "object",
						"required": []string{"frame", "command"},
						"properties": map[string]any{
							"frame":   map[string]any{"type": "integer", "minimum": 1, "maximum": 3600},
							"command": map[string]any{"type": "string", "enum": []string{"press", "release", "tap", "mouse", "look"}},
							"args":    map[string]any{"type": "array", "items": map[string]any{"type": "string"}},
						},
					},
				},
				"dump_at": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "integer", "minimum": 1, "maximum": 3600},
					"description": "Frames at which to write a runtime dump. Defaults to [frames].",
				},
				"nodes": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Node paths to dump at each frame.",
				},
				"save": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Save the open map before running if it has unsaved changes.",
				},
			}, nil, nil),
		),
		spec(
			"test_gameplay",
			"Validates the project, builds scripts if needed, runs the map headlessly with an input script, evaluates declarative entity assertions, and returns pass/fail diagnostics and keyframe PNG captures.",
			ModeExec,
			600,
			objSchema(map[string]any{
				"map":          map[string]any{"type": "string", "description": "res:// path to a .mmap (defaults to open map or main map)."},
				"frames":       map[string]any{"type": "integer", "minimum": 1, "maximum": 3600, "default": 120},
				"input_script": map[string]any{"type": "string", "description": "Optional raw MERCURY_INPUT_SCRIPT lines."},
				"inputs":       map[string]any{"type": "array", "description": "Optional structured inputs [{frame, command, args}]."},
				"capture_at":   map[string]any{"type": "array", "items": map[string]any{"type": "integer", "minimum": 1, "maximum": 3600}},
				"assertions":   map[string]any{"type": "array", "description": "Assertions [{at_frame?, node, component?, field?, op, value?, tolerance?}]."},
				"validate":     map[string]any{"type": "boolean", "default": true},
				"save":         map[string]any{"type": "boolean", "default": false},
				"save_as":      map[string]any{"type": "string", "description": "Optional res://tests/<name>.mtest path to save this test as a reusable format-2 .mtest file runnable via 'mercury test'."},
			}, nil, nil),
		),
		spec(
			"profile_simulation_frame",
			"Runs a headless simulation burst and returns frame avg/p50/p95/p99/max timings, per-phase CPU/GPU scopes (update, on_tick, physics_step, render, sync_scene, ui_prepare), counters (draw_calls, entities, physics_bodies), and slowest/latest flamegraph spans.",
			ModeExec,
			300,
			objSchema(map[string]any{
				"map":           map[string]any{"type": "string", "description": "res:// path to a .mmap (defaults to open map or main map)."},
				"warmup_frames": map[string]any{"type": "integer", "minimum": 0, "maximum": 600, "default": 15},
				"frames":        map[string]any{"type": "integer", "minimum": 1, "maximum": 1200, "default": 60},
				"fixed_dt":      map[string]any{"type": "boolean", "default": true},
				"save":          map[string]any{"type": "boolean", "default": false},
			}, nil, nil),
		),
		spec(
			"bake_light_probes",
			"Triggers an immediate multi-bounce cubemap capture and IBL prefilter on the active scene's LightProbeVolume, optionally returning before/after viewport PNG captures.",
			ModeWrite,
			120,
			objSchema(map[string]any{
				"bounces":              map[string]any{"type": "integer", "minimum": 1, "maximum": 4},
				"capture_size":         map[string]any{"type": "integer", "minimum": 64, "maximum": 1024},
				"capture_before_after": map[string]any{"type": "boolean", "default": false},
			}, nil, nil),
		),
		spec(
			"capture_editor_panel",
			"Captures a specific editor panel (or \"editor\" for the full window, or \"list\" to list panels) to PNG.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"panel": map[string]any{"type": "string", "default": "editor", "description": "Panel ID (editor, scene, hierarchy, inspector, project, console, lore, ui_builder, input_actions, flamegraph, toolbar, camera_preview, or \"list\")."},
			}, nil, nil),
		),
		spec(
			"get_editor_flamegraph",
			"Returns live editor flamegraph profiling data: frame time percentiles, top CPU hotspots by self/total time, renderer counters, and the full hierarchical span tree of the latest, slowest, or specified frame. Also supports pause/resume/reset.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"action":          map[string]any{"type": "string", "enum": []string{"summary", "frame", "reset", "pause", "resume"}, "default": "summary"},
				"frame":           map[string]any{"description": "Frame selector: \"latest\", \"slowest\", or an integer frame_index."},
				"top_n":           map[string]any{"type": "integer", "minimum": 1, "maximum": 100, "default": 15},
				"min_duration_us": map[string]any{"type": "number", "minimum": 0, "default": 0},
			}, nil, nil),
		),
		spec(
			"get_crash_reports",
			"Lists and reads recorded Mercury Editor/Player crash reports (stack traces, profiler scope breadcrumbs, open project/map, recent logs), or marks/clears them.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"action":       map[string]any{"type": "string", "enum": []string{"list", "mark_read", "clear"}, "default": "list"},
				"limit":        map[string]any{"type": "integer", "minimum": 1, "maximum": 50, "default": 10},
				"include_text": map[string]any{"type": "boolean", "default": true},
			}, nil, nil),
		),
	)

	// Guides & API
	tools = append(tools,
		spec(
			"get_agent_guides",
			"Returns Mercury project guides (AGENTS.md, CLAUDE.md, GEMINI.md, cpp) generated from the live project.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"files": map[string]any{
					"type":        "array",
					"items":       map[string]any{"type": "string"},
					"description": "Which guides to return: any of AGENTS.md, CLAUDE.md, GEMINI.md, cpp. Omit for all.",
				},
			}, nil, nil),
		),
		spec(
			"search_api",
			"Searches the SDK's public C++ headers for a symbol and returns its signature, doc comment, and header path.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"query": map[string]any{
					"type":        "string",
					"description": "A C++ symbol name or substring, e.g. \"CharacterController\".",
				},
				"limit": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     100,
					"default":     10,
					"description": "Maximum results (1 to 100, default 10).",
				},
			}, []string{"query"}, nil),
		),
		spec(
			"search_examples",
			"Searches indexed C++ scripts, input maps, assets, and project configs from Mercury's official example projects. Read full snippets via mercury://examples/{id} or pass include_content: true.",
			ModeRead,
			DefaultTimeoutSecs,
			objSchema(map[string]any{
				"query": map[string]any{
					"type":        "string",
					"description": "Keywords, class name, or Mercury API to search for, e.g. \"CharacterController jump\".",
				},
				"limit": map[string]any{
					"type":        "integer",
					"minimum":     1,
					"maximum":     30,
					"default":     10,
					"description": "Maximum snippets to return (1 to 30, default 10).",
				},
				"include_content": map[string]any{
					"type":        "boolean",
					"default":     false,
					"description": "Include snippet source text directly in the search response.",
				},
			}, []string{"query"}, nil),
		),
		spec(
			"package_project",
			"Builds and packages the open project for macOS (.app bundle), Linux, or WebAssembly using the editor's ReleaseBuild pipeline.",
			ModeExec,
			600,
			objSchema(map[string]any{
				"target":         map[string]any{"type": "string", "enum": []string{"macos", "player", "linux", "web"}, "description": "Release target (default: host OS)."},
				"output":         map[string]any{"type": "string", "description": "Output folder inside the project root (default: Builds/<project>-<target>)."},
				"name":           map[string]any{"type": "string", "description": "Bundle / executable name override."},
				"display_name":   map[string]any{"type": "string", "description": "Finder / window title display name override."},
				"publisher":      map[string]any{"type": "string", "description": "Publisher / copyright string override."},
				"bundle_id":      map[string]any{"type": "string", "description": "Bundle identifier override."},
				"version":        map[string]any{"type": "string", "description": "Version string override."},
				"description":    map[string]any{"type": "string", "description": "Package description override."},
				"icon":           map[string]any{"type": "string", "description": "Path or res:// path to .icns or .png icon."},
				"pack_size_mb":   map[string]any{"type": "integer", "minimum": 0, "description": "Split .mpack archives past N MiB (0 keeps one file)."},
				"compression":    map[string]any{"type": "string", "enum": []string{"none", "fast", "balanced", "max"}, "description": ".mpack zstd compression preset: none (fastest), fast (level 1), balanced (level 3), max (level 19)."},
				"pack_all_files": map[string]any{"type": "boolean", "description": "Pack every non-source file in the project instead of only reachable referenced assets."},
				"min_macos":      map[string]any{"type": "string", "description": "LSMinimumSystemVersion for macOS (default: 26.0)."},
				"identity":       map[string]any{"type": "string", "description": "macOS codesign identity (default: '-')."},
				"no_sign":        map[string]any{"type": "boolean", "description": "Skip macOS codesigning."},
				"zip":            map[string]any{"type": "boolean", "description": "Also create a .zip / .tar.gz archive."},
				"create_archive": map[string]any{"type": "boolean", "description": "Alias for zip."},
				"verbose":        map[string]any{"type": "boolean", "description": "Include verbose packaging logs."},
			}, nil, nil),
		),
	)

	return tools
}
