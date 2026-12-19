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
		`"ENABLE_HUD=1"`,
		`"${MERCURY_PROJECT_DIR}/third_party/enet/include"`,
		`"Foo::Bar"`,
	} {
		if !strings.Contains(cmakeText, want) {
			t.Errorf("generated CMakeLists.txt missing %q:\n%s", want, cmakeText)
		}
	}
	if strings.Contains(cmakeText, "mercury_add_editor_system(") {
		t.Errorf("generated CMakeLists.txt must not emit retired mercury_add_editor_system:\n%s", cmakeText)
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
	_ = os.Chtimes(ninjaPath, now, now)

	if needsConfigure(src, build, sdkV1, "ON") {
		t.Fatal("expected up-to-date cache to skip configure")
	}

	// Updating MercuryGame.cmake triggers reconfigure; regenerating build.ninja
	// clears needsConfigure even if CMakeCache.txt keeps its older mtime.
	_ = os.Chtimes(filepath.Join(sdkV1, "MercuryGame.cmake"), now.Add(5*time.Second), now.Add(5*time.Second))
	if !needsConfigure(src, build, sdkV1, "ON") {
		t.Fatal("expected updated SDK CMake file to trigger configure")
	}
	_ = os.Chtimes(ninjaPath, now.Add(10*time.Second), now.Add(10*time.Second))
	if needsConfigure(src, build, sdkV1, "ON") {
		t.Fatal("expected regenerated build.ninja to skip configure even when CMakeCache.txt mtime is unchanged")
	}

	// Flipping MERCURY_BUILD_EDITOR_SYSTEMS in cache triggers reconfigure.
	write(cachePath, "CMAKE_HOME_DIRECTORY:INTERNAL="+src+"\nMercury_DIR:PATH="+sdkV1+"\nMERCURY_BUILD_EDITOR_SYSTEMS:BOOL=OFF\n")
	if !needsConfigure(src, build, sdkV1, "ON") {
		t.Fatal("expected MERCURY_BUILD_EDITOR_SYSTEMS=OFF -> ON to trigger configure")
	}
	if needsConfigure(src, build, sdkV1, "OFF") {
		t.Fatal("expected matching MERCURY_BUILD_EDITOR_SYSTEMS=OFF to skip configure")
	}

	// SDK path upgrade triggers reconfigure and wipes stale cache.
	if !needsConfigure(src, build, sdkV2, "ON") {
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
	if !needsConfigure(src, build, sdkV1, "ON") {
		t.Fatal("expected legacy CMAKE_HOME_DIRECTORY to trigger configure")
	}
	cleanStaleConfigure(src, build, sdkV1)
	if _, err := os.Stat(cachePath); !os.IsNotExist(err) {
		t.Fatal("expected cleanStaleConfigure to remove CMakeCache.txt on source move")
	}
}

func TestToTargetNameMatchesCpp(t *testing.T) {
	cases := map[string]string{
		"My Demo": "my_demo",
		"2048":    "game_2048",
		"3D Game": "game_3d_game",
		"!!!":     "game_",
		"":        "game_",
	}
	for in, want := range cases {
		if got := ToTargetName(in); got != want {
			t.Errorf("ToTargetName(%q) = %q, want %q", in, got, want)
		}
	}
}

func TestParseProjectFileLayoutVersionAndSingleQuotes(t *testing.T) {
	dir := t.TempDir()
	// Valid v2 with single-quoted TOML literal strings and project-relative libraries.
	mproj := filepath.Join(dir, "literal.mproj")
	content := `[project]
format = 2
[project.props]
name = 'Game #1'
layout_version = 2

[build.props]
target = 'my_game'
libraries = ['third_party/enet/libenet.a', 'liblocal.a', 'Foo::Bar', 'enet']
`
	if err := os.WriteFile(mproj, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	cfg, err := ParseProjectFile(mproj)
	if err != nil {
		t.Fatalf("ParseProjectFile failed: %v", err)
	}
	if cfg.Name != "Game #1" || cfg.Target != "my_game" || cfg.LayoutVersion != 2 {
		t.Fatalf("unexpected parsed config: %+v", cfg)
	}
	cmakeText, err := RenderCMakeLists(cfg)
	if err != nil {
		t.Fatalf("RenderCMakeLists failed: %v", err)
	}
	for _, want := range []string{
		`"${MERCURY_PROJECT_DIR}/third_party/enet/libenet.a"`,
		`"${MERCURY_PROJECT_DIR}/liblocal.a"`,
		`"Foo::Bar"`,
		`"enet"`,
	} {
		if !strings.Contains(cmakeText, want) {
			t.Errorf("CMakeLists.txt missing %q:\n%s", want, cmakeText)
		}
	}

	// Invalid / future layout versions must be rejected.
	for _, bad := range []string{"layout_version = 99", "layout_version = 0", `layout_version = "abc"`, "layout_version = -1"} {
		badFile := filepath.Join(dir, "bad_layout.mproj")
		raw := "[project]\nname = \"Bad\"\n" + bad + "\n[build]\ntarget = \"bad\"\n"
		if err := os.WriteFile(badFile, []byte(raw), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := ParseProjectFile(badFile); err == nil {
			t.Errorf("expected ParseProjectFile to reject %q", bad)
		}
	}
}

func TestIsValidBuildLibraryRejectsWindowsDrivePaths(t *testing.T) {
	for _, bad := range []string{"C:/outside/foo.lib", `c:\outside\foo.lib`, "C:foo.lib", "a:b", "Foo::Bar/baz", "../lib.a"} {
		if IsValidBuildLibrary(bad) {
			t.Errorf("expected IsValidBuildLibrary(%q) == false", bad)
		}
	}
	for _, good := range []string{"enet", "Foo::Bar", "third_party/enet/libenet.a", "libfoo.a"} {
		if !IsValidBuildLibrary(good) {
			t.Errorf("expected IsValidBuildLibrary(%q) == true", good)
		}
	}
}

func TestRefreshCompileCommandsWindowsUpdate(t *testing.T) {
	root := t.TempDir()
	buildDir := filepath.Join(root, ".mercury", "build", "debug")
	if err := os.MkdirAll(buildDir, 0o755); err != nil {
		t.Fatal(err)
	}
	db := filepath.Join(buildDir, "compile_commands.json")
	link := filepath.Join(root, "compile_commands.json")

	v1 := `[{"directory":"/p","command":"cc","file":"a.cc"}]`
	v2 := `[{"directory":"/p","command":"cc","file":"b.cc"}]`
	if err := os.WriteFile(db, []byte(v1), 0o644); err != nil {
		t.Fatal(err)
	}
	refreshCompileCommandsLinkForOS("windows", root, buildDir)
	got, err := os.ReadFile(link)
	if err != nil || string(got) != v1 {
		t.Fatalf("build #1 compile_commands mismatch: got %q err=%v", string(got), err)
	}

	// Build #2 on Windows must update the existing regular compile_commands.json.
	if err := os.WriteFile(db, []byte(v2), 0o644); err != nil {
		t.Fatal(err)
	}
	refreshCompileCommandsLinkForOS("windows", root, buildDir)
	got, err = os.ReadFile(link)
	if err != nil || string(got) != v2 {
		t.Fatalf("build #2 compile_commands was not updated on Windows: got %q err=%v", string(got), err)
	}

	// Non-compile-db user file must never be overwritten.
	if err := os.WriteFile(link, []byte("custom user notes"), 0o644); err != nil {
		t.Fatal(err)
	}
	refreshCompileCommandsLinkForOS("windows", root, buildDir)
	got, _ = os.ReadFile(link)
	if string(got) != "custom user notes" {
		t.Fatalf("user file was overwritten: %q", string(got))
	}
}

func TestBuildSystemsNoSourcesNoOp(t *testing.T) {
	dir := t.TempDir()
	mproj := filepath.Join(dir, "empty_ext.mproj")
	content := "[project]\nformat = 2\n[project.props]\nname = \"EmptyExt\"\nlayout_version = 2\n[build.props]\ntarget = \"empty_ext\"\n"
	if err := os.WriteFile(mproj, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(dir, "Extensions"), 0o755); err != nil {
		t.Fatal(err)
	}
	if HasSystemSources(dir, "Extensions") {
		t.Fatal("expected HasSystemSources == false for empty Extensions/")
	}

	res, err := Build(t.Context(), Options{
		ProjectPath: dir,
		Systems:     true,
	})
	if err != nil {
		t.Fatalf("Build --systems with empty Extensions should no-op cleanly, got err: %v", err)
	}
	if !res.Skipped || res.Built || !strings.Contains(res.Message, "Extensions/") {
		t.Fatalf("unexpected skipped build result: %+v", res)
	}
}
