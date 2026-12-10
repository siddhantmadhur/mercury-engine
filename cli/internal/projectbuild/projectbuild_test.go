// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package projectbuild

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestParseProjectFileAndRenderCMakeLists(t *testing.T) {
	dir := t.TempDir()
	mproj := filepath.Join(dir, "demo.mproj")
	content := `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "My Demo"
main_map = "res://maps/main.mmap"

[[build]]
[build.props]
target = "my_demo"
defines = ["ENABLE_HUD=1", "DEMO_MODE"]
include_dirs = [
  "third_party/enet/include",
  "inc",
]
libraries = ["enet", "Foo::Bar"]
`
	if err := os.WriteFile(mproj, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}

	cfg, err := ParseProjectFile(mproj)
	if err != nil {
		t.Fatalf("ParseProjectFile failed: %v", err)
	}
	if cfg.Name != "My Demo" {
		t.Errorf("Name = %q, want My Demo", cfg.Name)
	}
	if cfg.Target != "my_demo" {
		t.Errorf("Target = %q, want my_demo", cfg.Target)
	}
	if cfg.EffectiveSystemsTarget() != "my_demo_systems" {
		t.Errorf("SystemsTarget = %q, want my_demo_systems", cfg.EffectiveSystemsTarget())
	}
	if len(cfg.Defines) != 2 || cfg.Defines[0] != "ENABLE_HUD=1" || cfg.Defines[1] != "DEMO_MODE" {
		t.Errorf("Defines = %v", cfg.Defines)
	}
	if len(cfg.IncludeDirs) != 2 || cfg.IncludeDirs[0] != "third_party/enet/include" {
		t.Errorf("IncludeDirs = %v", cfg.IncludeDirs)
	}
	if len(cfg.Libraries) != 2 || cfg.Libraries[1] != "Foo::Bar" {
		t.Errorf("Libraries = %v", cfg.Libraries)
	}

	cmakeText, err := RenderCMakeLists(cfg)
	if err != nil {
		t.Fatalf("RenderCMakeLists failed: %v", err)
	}
	for _, want := range []string{
		`project(my_demo CXX)`,
		`mercury_add_game(my_demo PROJECT "${MERCURY_PROJECT_DIR}")`,
		`mercury_add_editor_system(my_demo_systems PROJECT "${MERCURY_PROJECT_DIR}")`,
		`"ENABLE_HUD=1"`,
		`"${MERCURY_PROJECT_DIR}/third_party/enet/include"`,
		`"Foo::Bar"`,
	} {
		if !strings.Contains(cmakeText, want) {
			t.Errorf("generated CMakeLists.txt missing %q:\n%s", want, cmakeText)
		}
	}
}

func TestParseProjectFileRejectsInjection(t *testing.T) {
	dir := t.TempDir()
	cases := []string{
		`target = "bad name"`,
		`defines = ["BAD=1;evil"]`,
		`include_dirs = ["../escape"]`,
		`libraries = ["-Wl,--evil"]`,
	}
	for _, snippet := range cases {
		mproj := filepath.Join(dir, "bad.mproj")
		raw := "[project]\nname = \"Bad\"\n[build]\n" + snippet + "\n"
		if err := os.WriteFile(mproj, []byte(raw), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := ParseProjectFile(mproj); err == nil {
			t.Errorf("expected ParseProjectFile to reject %q", snippet)
		}
	}
}

func TestNeedsConfigureAndCleanStaleConfigure(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "project", ".mercury", "cmake")
	legacySrc := filepath.Join(dir, "project")
	build := filepath.Join(dir, "project", ".mercury", "build", "debug")
	sdkV1 := filepath.Join(dir, "sdk_v1", "cmake")
	sdkV2 := filepath.Join(dir, "sdk_v2", "cmake")
	for _, d := range []string{src, filepath.Join(build, "CMakeFiles"), sdkV1, sdkV2} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}

	write := func(p, s string) {
		if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	write(filepath.Join(src, "CMakeLists.txt"), "cmake_minimum_required(VERSION 3.25)\n")
	write(filepath.Join(sdkV1, "MercuryConfig.cmake"), "# v1\n")
	write(filepath.Join(sdkV1, "MercuryGame.cmake"), "# v1\n")
	write(filepath.Join(sdkV2, "MercuryConfig.cmake"), "# v2\n")
	write(filepath.Join(sdkV2, "MercuryGame.cmake"), "# v2\n")

	cachePath := filepath.Join(build, "CMakeCache.txt")
	ninjaPath := filepath.Join(build, "build.ninja")
	write(cachePath, "CMAKE_HOME_DIRECTORY:INTERNAL="+src+"\nMercury_DIR:PATH="+sdkV1+"\n")
	write(ninjaPath, "# ninja\n")

	now := time.Now()
	_ = os.Chtimes(filepath.Join(src, "CMakeLists.txt"), now.Add(-10*time.Second), now.Add(-10*time.Second))
	_ = os.Chtimes(filepath.Join(sdkV1, "MercuryConfig.cmake"), now.Add(-10*time.Second), now.Add(-10*time.Second))
	_ = os.Chtimes(filepath.Join(sdkV1, "MercuryGame.cmake"), now.Add(-10*time.Second), now.Add(-10*time.Second))
	_ = os.Chtimes(cachePath, now, now)

	if needsConfigure(src, build, sdkV1) {
		t.Fatal("expected up-to-date cache to skip configure")
	}

	// SDK path upgrade triggers reconfigure and wipes stale cache.
	if !needsConfigure(src, build, sdkV2) {
		t.Fatal("expected SDK path change to trigger configure")
	}
	cleanStaleConfigure(src, build, sdkV2)
	if _, err := os.Stat(cachePath); !os.IsNotExist(err) {
		t.Fatal("expected cleanStaleConfigure to remove CMakeCache.txt on SDK change")
	}

	// Legacy source dir triggers reconfigure and wipes stale cache.
	_ = os.MkdirAll(filepath.Join(build, "CMakeFiles"), 0o755)
	write(cachePath, "CMAKE_HOME_DIRECTORY:INTERNAL="+legacySrc+"\nMercury_DIR:PATH="+sdkV1+"\n")
	write(ninjaPath, "# ninja\n")
	if !needsConfigure(src, build, sdkV1) {
		t.Fatal("expected legacy CMAKE_HOME_DIRECTORY to trigger configure")
	}
	cleanStaleConfigure(src, build, sdkV1)
	if _, err := os.Stat(cachePath); !os.IsNotExist(err) {
		t.Fatal("expected cleanStaleConfigure to remove CMakeCache.txt on source move")
	}
}
