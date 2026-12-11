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

func TestFormat2MprojWithoutProjectPropsAndSectionComments(t *testing.T) {
	// Case 1: Format-2 .mproj without [project.props] must keep format = 2
	// under [project] and insert [project.props] + layout_version = 2 AFTER
	// [project] attributes (not above format = 2).
	t.Run("missing project.props", func(t *testing.T) {
		root := t.TempDir()
		mproj := filepath.Join(root, "minimal.mproj")
		writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"

[[build]]
[build.props]
target = "minimal"
include_dirs = [
  "src/extra", # inline comment
  "src/generated",
]
libraries = [
  "src/vendor/libfoo.a",
  "SDL2",
]
`)
		writeFile(t, filepath.Join(root, "src", "main.cc"), "// main\n")

		res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion, RewriteCppSources: true})
		if err != nil || !res.OK {
			t.Fatalf("ApplyProject failed: res=%+v err=%v", res, err)
		}
		gotBytes, err := os.ReadFile(mproj)
		if err != nil {
			t.Fatal(err)
		}
		got := string(gotBytes)

		projIdx := strings.Index(got, "[project]\n")
		fmtIdx := strings.Index(got, "format = 2")
		propsIdx := strings.Index(got, "[project.props]")
		lvIdx := strings.Index(got, "layout_version = 2")
		buildIdx := strings.Index(got, "[[build]]")
		if projIdx < 0 || fmtIdx < 0 || propsIdx < 0 || lvIdx < 0 || buildIdx < 0 {
			t.Fatalf("missing expected sections/keys in:\n%s", got)
		}
		if !(projIdx < fmtIdx && fmtIdx < propsIdx && propsIdx < lvIdx && lvIdx < buildIdx) {
			t.Fatalf("format = 2 was moved out of [project] or [project.props] misplaced:\n%s", got)
		}
		if !strings.Contains(got, `"Source/extra"`) || !strings.Contains(got, `"Source/Generated"`) {
			t.Errorf("multi-line include_dirs not rewritten:\n%s", got)
		}
		if !strings.Contains(got, `"Source/vendor/libfoo.a"`) || !strings.Contains(got, `"SDL2"`) {
			t.Errorf("multi-line libraries not rewritten properly:\n%s", got)
		}
		if !strings.Contains(got, "# inline comment") {
			t.Errorf("inline comment inside multi-line array was lost:\n%s", got)
		}
	})

	// Case 2: [project.props] # comment must be recognized without inserting a
	// duplicate [project.props] table.
	t.Run("section header with comment", func(t *testing.T) {
		root := t.TempDir()
		mproj := filepath.Join(root, "commented.mproj")
		writeFile(t, mproj, `[project] # header comment
format = 2
editor_version = "1.0.0"
[project.props] # props comment
name = "Commented"
main_map = "res://maps/main.mmap"
`)
		writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")

		res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion})
		if err != nil || !res.OK {
			t.Fatalf("ApplyProject failed: res=%+v err=%v", res, err)
		}
		gotBytes, _ := os.ReadFile(mproj)
		got := string(gotBytes)
		if strings.Count(got, "[project.props]") != 1 {
			t.Fatalf("expected exactly one [project.props], got:\n%s", got)
		}
		if !strings.Contains(got, "layout_version = 2") {
			t.Fatalf("expected layout_version = 2 in:\n%s", got)
		}
		ver, err := ParseLayoutVersion(mproj)
		if err != nil || ver != 2 {
			t.Fatalf("ParseLayoutVersion = (%d, %v), want (2, nil)", ver, err)
		}
	})
}

func TestBackupDirInsideProjectDoesNotRecurseAndRejectsSymlinks(t *testing.T) {
	t.Run("backup_dir inside project root", func(t *testing.T) {
		root := t.TempDir()
		mproj := filepath.Join(root, "demo.mproj")
		writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "Demo"
main_map = "res://maps/main.mmap"
`)
		writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")

		backupDir := filepath.Join(root, "backup_v1")
		// Note: CreateBackup intentionally left false; setting BackupDir implies backup.
		res, err := ApplyProject(root, Options{
			TargetVersion: LatestLayoutVersion,
			BackupDir:     backupDir,
		})
		if err != nil || !res.OK {
			t.Fatalf("ApplyProject failed: res=%+v err=%v", res, err)
		}
		if res.BackupPath != backupDir {
			t.Fatalf("BackupPath = %q, want %q", res.BackupPath, backupDir)
		}
		if _, err := os.Stat(filepath.Join(backupDir, "maps", "main.mmap")); err != nil {
			t.Fatalf("expected backed-up map file: %v", err)
		}
		if _, err := os.Lstat(filepath.Join(backupDir, "backup_v1")); !os.IsNotExist(err) {
			t.Fatalf("backup recursively copied itself into %s", filepath.Join(backupDir, "backup_v1"))
		}
	})

	t.Run("rejects symlink .mercury/backups", func(t *testing.T) {
		root := t.TempDir()
		outside := t.TempDir()
		mproj := filepath.Join(root, "demo.mproj")
		writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "Demo"
`)
		writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")
		if err := os.MkdirAll(filepath.Join(root, ".mercury"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Symlink(outside, filepath.Join(root, ".mercury", "backups")); err != nil {
			t.Skipf("symlinks unavailable: %v", err)
		}

		res, err := ApplyProject(root, Options{
			TargetVersion: LatestLayoutVersion,
			CreateBackup:  true,
		})
		if err == nil || res.OK {
			t.Fatalf("expected backup through symlink .mercury/backups to fail, got res=%+v", res)
		}
		// Ensure nothing leaked into outside dir.
		entries, _ := os.ReadDir(outside)
		if len(entries) != 0 {
			t.Fatalf("symlink target should remain empty, got %d entries", len(entries))
		}
	})
}

func TestReadOnlyLockableAssetPreservesMode(t *testing.T) {
	root := t.TempDir()
	mproj := filepath.Join(root, "demo.mproj")
	writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "LfsTest"
main_map = "res://maps/main.mmap"
`)
	mapPath := filepath.Join(root, "maps", "main.mmap")
	writeFile(t, mapPath, "[mmap]\nformat = 2\npath = \"res://assets/mat.masset\"\n")
	writeFile(t, filepath.Join(root, "assets", "mat.masset"), "[masset]\nformat = 2\n")

	if err := os.Chmod(mapPath, 0o444); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		_ = os.Chmod(filepath.Join(root, "Content", "Maps", "main.mmap"), 0o644)
		_ = os.Chmod(mapPath, 0o644)
	})

	res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion})
	if err != nil || !res.OK {
		t.Fatalf("ApplyProject failed on read-only 0444 asset: res=%+v err=%v", res, err)
	}

	migratedMap := filepath.Join(root, "Content", "Maps", "main.mmap")
	got, err := os.ReadFile(migratedMap)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(got), "res://Content/Assets/mat.masset") {
		t.Fatalf("read-only map was not rewritten:\n%s", string(got))
	}
	st, err := os.Lstat(migratedMap)
	if err != nil {
		t.Fatal(err)
	}
	if st.Mode().Perm() != 0o444 {
		t.Fatalf("expected read-only mode 0444 preserved, got %04o", st.Mode().Perm())
	}
}

func TestCaseInsensitiveContentDirAndSymlinkEscape(t *testing.T) {
	t.Run("lowercase content dir normalized or isolated", func(t *testing.T) {
		root := t.TempDir()
		mproj := filepath.Join(root, "demo.mproj")
		writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "CaseTest"
main_map = "res://maps/main.mmap"
`)
		writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")
		if err := os.MkdirAll(filepath.Join(root, "content"), 0o755); err != nil {
			t.Fatal(err)
		}

		res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion})
		if err != nil || !res.OK {
			t.Fatalf("ApplyProject failed with lowercase content/: res=%+v err=%v", res, err)
		}
		names := exactNames(t, root)
		if !names["Content"] {
			t.Fatalf("expected exact-case Content directory in root, got %v", names)
		}
		contentNames := exactNames(t, filepath.Join(root, "Content"))
		if !contentNames["Maps"] {
			t.Fatalf("expected Content/Maps, got %v", contentNames)
		}
	})

	t.Run("rejects symlink Content destination parent", func(t *testing.T) {
		root := t.TempDir()
		outside := t.TempDir()
		mproj := filepath.Join(root, "demo.mproj")
		writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "SymEscape"
main_map = "res://maps/main.mmap"
`)
		writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")
		if err := os.Symlink(outside, filepath.Join(root, "Content")); err != nil {
			t.Skipf("symlinks unavailable: %v", err)
		}

		plan, err := PlanProject(root, Options{TargetVersion: LatestLayoutVersion})
		if err != nil {
			t.Fatalf("PlanProject error: %v", err)
		}
		if plan.CanApply() || len(plan.Conflicts) == 0 {
			t.Fatalf("expected conflict for symlink Content/, got plan=%+v", plan)
		}
		if res, aerr := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion}); aerr == nil || res.OK {
			t.Fatalf("expected ApplyProject to fail for symlink Content/")
		}
		if _, err := os.Stat(filepath.Join(outside, "Maps")); !os.IsNotExist(err) {
			t.Fatalf("maps escaped project_root through symlink Content/")
		}
	})
}

func TestRejectsFutureInvalidAndDowngradeLayoutVersions(t *testing.T) {
	for _, tc := range []struct {
		name string
		raw  string
	}{
		{"future version 99", "99"},
		{"zero version", "0"},
		{"non-integer version", `"abc"`},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			mproj := filepath.Join(root, "bad.mproj")
			writeFile(t, mproj, "[project]\nformat = 2\neditor_version = \"1.0.0\"\n[project.props]\nname = \"Bad\"\nlayout_version = "+tc.raw+"\n")

			if _, err := ParseLayoutVersion(mproj); err == nil {
				t.Errorf("ParseLayoutVersion(%s): expected error, got nil", tc.raw)
			}
			if _, err := PlanProject(root, Options{TargetVersion: LatestLayoutVersion}); err == nil {
				t.Errorf("PlanProject(%s): expected error, got nil", tc.raw)
			}
			if res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion}); err == nil || res.OK {
				t.Errorf("ApplyProject(%s): expected error, got res=%+v", tc.raw, res)
			}
		})
	}

	t.Run("rejects downgrade v2 to v1", func(t *testing.T) {
		root := t.TempDir()
		mproj := filepath.Join(root, "v2.mproj")
		writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "V2"
layout_version = 2
`)
		plan, err := PlanProject(root, Options{TargetVersion: 1})
		if err != nil {
			t.Fatalf("PlanProject error: %v", err)
		}
		if plan.AlreadyUpToDate() {
			t.Fatalf("downgrade v2 -> v1 must not report AlreadyUpToDate")
		}
		if plan.CanApply() || len(plan.Conflicts) == 0 {
			t.Fatalf("downgrade v2 -> v1 must report a conflict, got %+v", plan)
		}
		res, err := ApplyProject(root, Options{TargetVersion: 1})
		if err == nil || res.OK {
			t.Fatalf("ApplyProject downgrade must fail, got res=%+v", res)
		}
	})
}

func TestUtf8AndRelativeIncludesAndUiPaths(t *testing.T) {
	root := t.TempDir()
	mproj := filepath.Join(root, "utf8.mproj")
	writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "Utf8"
main_map = "res://maps/main.mmap"
`)
	// U+0105 ('ą', UTF-8 0xC4 0x85) and U+0120 ('Ġ', UTF-8 0xC4 0xA0) contain
	// continuation bytes 0x85 and 0xA0 that unicode.IsSpace(rune(byte)) used
	// to misclassify as whitespace and split mid-rune.
	writeFile(t, filepath.Join(root, "ui", "hud.uxml"), `<ui:UXML>
  <ui:Image src="res://assets/ą_Ġ_hero.png" />
  <ui:Image src="../assets/albedo.png" />
</ui:UXML>
`)
	writeFile(t, filepath.Join(root, "ui", "hud.uss"), `.a { background-image: url("../assets/bg.png"); }
.b { background-image: url(../assets/icon.png); }
`)
	writeFile(t, filepath.Join(root, "system", "ext.cc"), `#include "../generated/game_input.h"
#include "../src/player.h"
#include "../src/generated/other.h"
`)
	writeFile(t, filepath.Join(root, "src", "sub", "helper.cc"), `#include "../generated/game_input.h"
#include "src/player.h"
`)
	writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")

	res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion, RewriteCppSources: true})
	if err != nil || !res.OK {
		t.Fatalf("ApplyProject failed: res=%+v err=%v", res, err)
	}

	gotUxml, _ := os.ReadFile(filepath.Join(root, "Content", "Interface", "hud.uxml"))
	if !strings.Contains(string(gotUxml), `src="res://Content/Assets/ą_Ġ_hero.png"`) {
		t.Errorf("UTF-8 res:// path corrupted or not rewritten:\n%s", string(gotUxml))
	}
	if !strings.Contains(string(gotUxml), `src="../Assets/albedo.png"`) {
		t.Errorf("relative ../assets path in .uxml not rewritten:\n%s", string(gotUxml))
	}

	gotUss, _ := os.ReadFile(filepath.Join(root, "Content", "Interface", "hud.uss"))
	if !strings.Contains(string(gotUss), `url("../Assets/bg.png")`) || !strings.Contains(string(gotUss), `url(../Assets/icon.png)`) {
		t.Errorf("relative ../assets paths in .uss not rewritten:\n%s", string(gotUss))
	}

	gotExt, _ := os.ReadFile(filepath.Join(root, "Extensions", "ext.cc"))
	for _, want := range []string{
		`#include "../Source/Generated/game_input.h"`,
		`#include "../Source/player.h"`,
		`#include "../Source/Generated/other.h"`,
	} {
		if !strings.Contains(string(gotExt), want) {
			t.Errorf("Extensions/ext.cc missing %s:\n%s", want, string(gotExt))
		}
	}

	gotSub, _ := os.ReadFile(filepath.Join(root, "Source", "sub", "helper.cc"))
	for _, want := range []string{
		`#include "../Generated/game_input.h"`,
		`#include "Source/player.h"`,
	} {
		if !strings.Contains(string(gotSub), want) {
			t.Errorf("Source/sub/helper.cc missing %s:\n%s", want, string(gotSub))
		}
	}
}

func TestBackupSkipsLargeUntouchedBinary(t *testing.T) {
	root := t.TempDir()
	mproj := filepath.Join(root, "big.mproj")
	writeFile(t, mproj, `[project]
format = 2
editor_version = "1.0.0"
[project.props]
name = "Big"
main_map = "res://maps/main.mmap"
`)
	writeFile(t, filepath.Join(root, "maps", "main.mmap"), "[mmap]\nformat = 2\n")
	bigAsset := filepath.Join(root, "assets", "big.bin")
	if err := os.MkdirAll(filepath.Dir(bigAsset), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(bigAsset, make([]byte, maxUntouchedBackupFileBytes+16), 0o644); err != nil {
		t.Fatal(err)
	}

	res, err := ApplyProject(root, Options{TargetVersion: LatestLayoutVersion, CreateBackup: true})
	if err != nil || !res.OK {
		t.Fatalf("ApplyProject failed: res=%+v err=%v", res, err)
	}
	if _, err := os.Stat(filepath.Join(res.BackupPath, "maps", "main.mmap")); err != nil {
		t.Errorf("expected maps/main.mmap in backup: %v", err)
	}
	if _, err := os.Stat(filepath.Join(res.BackupPath, "assets", "big.bin")); !os.IsNotExist(err) {
		t.Errorf("expected large untouched binary to be skipped in backup")
	}
	if _, err := os.Stat(filepath.Join(root, "Content", "Assets", "big.bin")); err != nil {
		t.Errorf("expected big.bin moved to Content/Assets/big.bin: %v", err)
	}
}
