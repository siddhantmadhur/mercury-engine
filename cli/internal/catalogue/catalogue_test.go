// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package catalogue

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestCatalogueCompletenessAndSchemas(t *testing.T) {
	tools := All()
	if len(tools) != 34 {
		t.Fatalf("expected 34 tools, got %d", len(tools))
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
		"ping", "get_server_info", "get_editor_state", "get_component_schema",
		"find_nodes", "get_node", "read_console", "select_node",
		"query_scene_spatial", "capture_viewport", "list_project_assets",
		"inspect_asset", "validate_project", "play_status", "play_logs",
		"get_agent_guides", "search_api",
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
		"apply_scene_operations", "save_map", "undo", "redo", "build_scripts",
		"package_project", "scaffold_script", "create_or_update_asset", "manage_input_actions",
		"manage_maps_and_settings", "play_start", "play_stop", "play_input",
		"play_dump", "play_capture", "play_record", "inspect_runtime_entity",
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
		"capture_viewport":       60,
		"play_record":            120,
		"build_scripts":          300,
		"scaffold_script":        300,
		"package_project":        600,
		"inspect_runtime_entity": 600,
	}
	for name, want := range checks {
		spec, _ := Find(name)
		if spec.TimeoutSecs != want {
			t.Fatalf("%s timeout = %d, want %d", name, spec.TimeoutSecs, want)
		}
	}
}
