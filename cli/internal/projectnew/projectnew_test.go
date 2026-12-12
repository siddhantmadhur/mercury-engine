// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package projectnew

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"git.smadhur.dev/mercury/cli/internal/projectbuild"
)

func TestCreate3DProjectLayoutV2(t *testing.T) {
	parent := t.TempDir()
	res, err := Create(Options{
		Name: "My Cool Game",
		Dir:  parent,
		Is3D: true,
	})
	if err != nil {
		t.Fatalf("Create failed: %v", err)
	}
	if res.Target != "my_cool_game" {
		t.Fatalf("expected target my_cool_game, got %q", res.Target)
	}
	if res.Mode != "3d" || res.Layout != 2 {
		t.Fatalf("unexpected mode/layout: %+v", res)
	}

	for _, rel := range []string{
		"Source",
		"Extensions",
		filepath.Join("Content", "Maps", "main.mmap"),
		filepath.Join("Content", "Materials", "default.masset"),
		"my_cool_game.mproj",
		".gitignore",
		filepath.Join(".mercury", "cmake", "CMakeLists.txt"),
	} {
		if _, err := os.Stat(filepath.Join(res.Root, rel)); err != nil {
			t.Fatalf("missing %s: %v", rel, err)
		}
	}

	cfg, err := projectbuild.ParseProjectFile(res.Project)
	if err != nil {
		t.Fatalf("ParseProjectFile failed: %v", err)
	}
	if cfg.Name != "My Cool Game" || cfg.Target != "my_cool_game" || cfg.LayoutVersion != 2 {
		t.Fatalf("unexpected parsed config: %+v", cfg)
	}

	mapBytes, err := os.ReadFile(res.MainMap)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(mapBytes), "DirectionalLight") || !strings.Contains(string(mapBytes), "Cube") {
		t.Fatalf("expected 3D template map, got:\n%s", string(mapBytes))
	}
}

func TestCreate2DProject(t *testing.T) {
	parent := t.TempDir()
	res, err := Create(Options{
		Name: "2048",
		Dir:  parent,
		Is3D: false,
	})
	if err != nil {
		t.Fatalf("Create 2D failed: %v", err)
	}
	if res.Target != "game_2048" {
		t.Fatalf("expected digit-prefixed target game_2048, got %q", res.Target)
	}
	if res.Mode != "2d" {
		t.Fatalf("expected mode 2d, got %q", res.Mode)
	}
	mapBytes, err := os.ReadFile(res.MainMap)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(mapBytes), "fit_height = 90.0") {
		t.Fatalf("expected 2D camera fit_height, got:\n%s", string(mapBytes))
	}
}

func TestCreateRejectsInvalidNameAndNonEmptyDir(t *testing.T) {
	parent := t.TempDir()
	for _, bad := range []string{"", ".", "..", "a/b", `a\b`} {
		if _, err := Create(Options{Name: bad, Dir: parent, Is3D: true}); err == nil {
			t.Fatalf("expected error for invalid name %q", bad)
		}
	}

	nonEmpty := filepath.Join(parent, "Existing")
	if err := os.MkdirAll(nonEmpty, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(nonEmpty, "keep.txt"), []byte("hi"), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := Create(Options{Name: "Existing", Dir: parent, Is3D: true}); err == nil {
		t.Fatal("expected error for non-empty target directory")
	}
}
