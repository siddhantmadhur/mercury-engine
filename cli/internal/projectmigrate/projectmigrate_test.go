// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package projectmigrate

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func writeFile(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
}

func exactNames(t *testing.T, dir string) map[string]bool {
	t.Helper()
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	out := make(map[string]bool, len(entries))
	for _, e := range entries {
		out[e.Name()] = true
	}
	return out
}

func TestPlanAndApplyV1ToV2(t *testing.T) {
	root := t.TempDir()
	mproj := filepath.Join(root, "demo.mproj")
	writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "Demo"
main_map = "res://maps/main.mmap"

[[build]]
[build.props]
target = "demo"
include_dirs = ["src/extra"]

[[input]]
[input.props]
actions = "res://input/actions.minput"
`)
	writeFile(t, filepath.Join(root, "src", "player.h"), "#include \"generated/game_input.h\"\n")
	writeFile(t, filepath.Join(root, "src", "player.cc"), "void f() { LoadMap(\"res://maps/level2.mmap\"); }\n")
	writeFile(t, filepath.Join(root, "src", "generated", "game_input.h"), "struct GameInput {};\n")
	writeFile(t, filepath.Join(root, "system", "ext.cc"), "// ext\n")
	writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\npath = \"res://assets/mat.masset\"\n")
	writeFile(t, filepath.Join(root, "assets", "mat.masset"), "[masset]\nformat = 2\n")
	writeFile(t, filepath.Join(root, "ui", "hud.uxml"), "<ui:Style src=\"res://ui/hud.uss\" />\n")
	writeFile(t, filepath.Join(root, "input", "actions.minput"), "header = \"res://src/generated/game_input.h\"\n")
	writeFile(t, filepath.Join(root, "tests", "play.input"), "0 tap Space\n")

	opts := Options{
		TargetVersion:     LatestLayoutVersion,
		RewriteCppSources: true,
		CreateBackup:      true,
	}
	plan, err := PlanProject(root, opts)
	if err != nil {
		t.Fatalf("PlanProject: %v", err)
	}
	if !plan.CanApply() {
		t.Fatalf("expected CanApply=true, conflicts=%v", plan.Conflicts)
	}
	if plan.FromVersion != 1 || plan.ToVersion != 2 {
		t.Fatalf("unexpected versions: %d -> %d", plan.FromVersion, plan.ToVersion)
	}

	res, err := ApplyProject(root, opts)
	if err != nil {
		t.Fatalf("ApplyProject: %v", err)
	}
	if !res.OK || res.BackupPath == "" {
		t.Fatalf("unexpected result: %+v", res)
	}

	names := exactNames(t, root)
	for _, want := range []string{"Source", "Extensions", "Content", "Tests"} {
		if !names[want] {
			t.Errorf("expected %q in root, got %v", want, names)
		}
	}
	if !exactNames(t, filepath.Join(root, "Source"))["Generated"] {
		t.Errorf("expected Source/Generated with exact case")
	}

	ver, err := ParseLayoutVersion(mproj)
	if err != nil || ver != 2 {
		t.Fatalf("ParseLayoutVersion = (%d, %v), want (2, nil)", ver, err)
	}
	gotMproj, _ := os.ReadFile(mproj)
	if !strings.Contains(string(gotMproj), "res://Content/Maps/main.mmap") ||
		!strings.Contains(string(gotMproj), "Source/extra") {
		t.Errorf("mproj not rewritten properly:\n%s", string(gotMproj))
	}
	gotH, _ := os.ReadFile(filepath.Join(root, "Source", "player.h"))
	if !strings.Contains(string(gotH), `#include "Generated/game_input.h"`) {
		t.Errorf("player.h include not rewritten: %s", string(gotH))
	}
	gotCC, _ := os.ReadFile(filepath.Join(root, "Source", "player.cc"))
	if !strings.Contains(string(gotCC), `"res://Content/Maps/level2.mmap"`) {
		t.Errorf("player.cc res:// literal not rewritten: %s", string(gotCC))
	}
}
