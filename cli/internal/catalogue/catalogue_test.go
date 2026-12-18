// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package catalogue

import (
	"encoding/json"
	"sort"
	"strings"
	"testing"
)

func TestCatalogueCompletenessAndSchemas(t *testing.T) {
	tools := All()
	if len(tools) != 61 {
		t.Fatalf("expected 61 tools, got %d", len(tools))
	}

	validGroups := make(map[Group]bool)
	for _, g := range AllGroups {
		validGroups[g] = true
	}

	seen := make(map[string]bool)
	for _, spec := range tools {
		if spec.Name == "" {
			t.Fatal("empty tool name")
		}
		if seen[spec.Name] {
			t.Fatalf("duplicate tool name %q", spec.Name)
		}
		seen[spec.Name] = true
		if spec.Description == "" {
			t.Fatalf("tool %s has empty description", spec.Name)
		}
		if strings.Contains(strings.ToLower(spec.Description), "mcp") {
			t.Fatalf("tool %s description still mentions mcp: %s", spec.Name, spec.Description)
		}
		if !validGroups[spec.Group] {
			t.Fatalf("tool %s has invalid group %q", spec.Name, spec.Group)
		}
		if spec.TimeoutSecs == 0 {
			t.Fatalf("tool %s has zero timeout", spec.Name)
		}
		var schema map[string]any
		if err := json.Unmarshal([]byte(spec.InputSchemaJSON), &schema); err != nil {
			t.Fatalf("tool %s schema invalid JSON: %v", spec.Name, err)
		}
		if schema["type"] != "object" {
			t.Fatalf("tool %s schema type = %v, want object", spec.Name, schema["type"])
		}
	}
}

func TestModesAndTimeouts(t *testing.T) {
	readOnly := []string{
		"ping", "get_server_info", "list_jobs", "get_job", "wait_job",
		"get_editor_state", "get_component_schema",
		"find_nodes", "get_node", "read_console", "select_node",
		"query_scene_spatial", "capture_viewport", "list_project_assets",
		"inspect_asset", "validate_project", "play_status", "play_logs",
		"get_agent_guides", "search_api", "search_examples", "preview_ui_document",
		"render_asset_preview", "capture_editor_panel", "get_editor_flamegraph",
		"get_crash_reports",
	}
	for _, name := range readOnly {
		spec, ok := Find(name)
		if !ok {
			t.Fatalf("missing tool %s", name)
		}
		if !spec.IsReadOnly() {
			t.Fatalf("tool %s should be read-only, got %s", name, spec.Mode)
		}
	}

	writeOrExec := []string{
		"apply_scene_operations", "batch", "save_map", "undo", "redo", "build_scripts",
		"package_project", "scaffold_script", "create_or_update_asset", "manage_input_actions",
		"manage_maps_and_settings", "manage_checkpoints", "wire_event_callback", "create_prefab_from_node",
		"inspect_or_edit_animator", "play_start", "play_stop", "play_input",
		"play_pause", "play_resume", "play_step",
		"play_dump", "play_capture", "play_record", "inspect_runtime_entity",
		"hot_reload_asset", "hot_reload_script", "live_get_property",
		"live_set_property", "live_set_material", "live_overrides",
		"test_gameplay", "profile_simulation_frame", "bake_light_probes",
	}
	for _, name := range writeOrExec {
		spec, ok := Find(name)
		if !ok {
			t.Fatalf("missing tool %s", name)
		}
		if spec.IsReadOnly() {
			t.Fatalf("tool %s should not be read-only", name)
		}
	}

	checks := map[string]uint32{
		"capture_viewport":         60,
		"preview_ui_document":      60,
		"render_asset_preview":     60,
		"play_step":                60,
		"play_record":              120,
		"bake_light_probes":        120,
		"hot_reload_script":        180,
		"build_scripts":            300,
		"scaffold_script":          300,
		"profile_simulation_frame": 300,
		"package_project":          600,
		"inspect_runtime_entity":   600,
		"test_gameplay":            600,
		"wait_job":                 600,
	}
	for name, want := range checks {
		spec, _ := Find(name)
		if spec.TimeoutSecs != want {
			t.Fatalf("%s timeout = %d, want %d", name, spec.TimeoutSecs, want)
		}
	}

	wantLong := map[string]bool{
		"build_scripts":            true,
		"hot_reload_script":        true,
		"package_project":          true,
		"test_gameplay":            true,
		"inspect_runtime_entity":   true,
		"profile_simulation_frame": true,
		"bake_light_probes":        true,
		"play_record":              true,
		"scaffold_script":          true,
	}
	for _, spec := range All() {
		if spec.LongRunning != wantLong[spec.Name] {
			t.Fatalf("%s LongRunning = %v, want %v", spec.Name, spec.LongRunning, wantLong[spec.Name])
		}
		if spec.IsReadOnly() && spec.Scope != ScopeRead {
			t.Fatalf("%s is read-only but Scope = %q", spec.Name, spec.Scope)
		}
		if !spec.IsReadOnly() && spec.Scope == ScopeRead {
			t.Fatalf("%s is %s but Scope = read", spec.Name, spec.Mode)
		}
	}
	for _, name := range []string{"create_or_update_asset", "scaffold_script", "build_scripts", "manage_input_actions", "manage_maps_and_settings"} {
		sp, ok := Find(name)
		if !ok || sp.Scope != ScopeAssets {
			t.Fatalf("%s scope = %q, want assets", name, sp.Scope)
		}
	}
	if sp, _ := Find("apply_scene_operations"); sp.Scope != ScopeFull {
		t.Fatalf("apply_scene_operations scope = %q, want full", sp.Scope)
	}
}

// Each apply_scene_operations op branch must list exactly the keys
// AllowedKeys() in editor/rpc/tools/scene_write.cc accepts (plus "op"), and
// require what ParseOperation requires.
func TestApplySceneOperationsOpBranches(t *testing.T) {
	spec, ok := Find("apply_scene_operations")
	if !ok {
		t.Fatal("missing apply_scene_operations")
	}
	var schema struct {
		Defs map[string]struct {
			OneOf []struct {
				AdditionalProperties *bool                     `json:"additionalProperties"`
				Required             []string                  `json:"required"`
				Properties           map[string]map[string]any `json:"properties"`
			} `json:"oneOf"`
		} `json:"$defs"`
	}
	if err := json.Unmarshal([]byte(spec.InputSchemaJSON), &schema); err != nil {
		t.Fatal(err)
	}
	for _, def := range []string{"OpNodeSelector", "ComponentArgs", "TransformArgs"} {
		if _, ok := schema.Defs[def]; !ok {
			t.Fatalf("$defs.%s missing", def)
		}
	}

	want := map[string]struct{ props, required []string }{
		"create":             {[]string{"name", "parent", "transform", "components", "id"}, []string{"name"}},
		"instantiate_prefab": {[]string{"prefab", "parent", "name", "transform", "id"}, []string{"prefab"}},
		"delete":             {[]string{"node"}, []string{"node"}},
		"reparent":           {[]string{"node", "new_parent", "keep_world_transform"}, []string{"node", "new_parent"}},
		"set_transform":      {[]string{"node", "position", "rotation_euler_degrees", "rotation_quat", "scale"}, []string{"node"}},
		"set_property":       {[]string{"node", "component", "field", "value"}, []string{"node", "component", "field", "value"}},
		"add_component":      {[]string{"node", "type", "props"}, []string{"node", "type"}},
		"remove_component":   {[]string{"node", "type"}, []string{"node", "type"}},
		"place":              {[]string{"node", "on", "offset", "face", "align_to_surface", "avoid_overlap"}, []string{"node"}},
	}

	branches := schema.Defs["Operation"].OneOf
	if len(branches) != len(want) {
		t.Fatalf("Operation has %d oneOf branches, want %d", len(branches), len(want))
	}
	seen := map[string]bool{}
	for i, b := range branches {
		op, _ := b.Properties["op"]["const"].(string)
		w, ok := want[op]
		if !ok {
			t.Fatalf("branch %d: unexpected op const %q", i, op)
		}
		if seen[op] {
			t.Fatalf("op %q has two branches", op)
		}
		seen[op] = true
		if b.AdditionalProperties == nil || *b.AdditionalProperties {
			t.Errorf("%s: additionalProperties must be false", op)
		}
		var got []string
		for k := range b.Properties {
			if k != "op" {
				got = append(got, k)
			}
		}
		if !sameSet(got, w.props) {
			t.Errorf("%s: properties = %v, want %v", op, sorted(got), sorted(w.props))
		}
		if !sameSet(b.Required, append([]string{"op"}, w.required...)) {
			t.Errorf("%s: required = %v, want op + %v", op, sorted(b.Required), sorted(w.required))
		}
		for k, prop := range b.Properties {
			switch k {
			case "node", "parent", "new_parent":
				if prop["$ref"] != "#/$defs/OpNodeSelector" {
					t.Errorf("%s.%s: $ref = %v, want #/$defs/OpNodeSelector", op, k, prop["$ref"])
				}
			case "transform":
				if prop["$ref"] != "#/$defs/TransformArgs" {
					t.Errorf("%s.transform: $ref = %v, want #/$defs/TransformArgs", op, prop["$ref"])
				}
			case "components":
				items, _ := prop["items"].(map[string]any)
				if items["$ref"] != "#/$defs/ComponentArgs" {
					t.Errorf("%s.components: items = %v, want $ref #/$defs/ComponentArgs", op, prop["items"])
				}
			case "id":
				desc, _ := prop["description"].(string)
				if !strings.Contains(desc, "SAME batch") || !strings.Contains(desc, `{"alias": id}`) {
					t.Errorf("%s.id: description %q must explain same-batch aliases", op, desc)
				}
			}
		}
	}
}

func sameSet(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	m := map[string]int{}
	for _, s := range a {
		m[s]++
	}
	for _, s := range b {
		if m[s] == 0 {
			return false
		}
		m[s]--
	}
	return true
}

func sorted(in []string) []string {
	out := append([]string(nil), in...)
	sort.Strings(out)
	return out
}
