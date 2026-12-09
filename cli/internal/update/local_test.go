// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package update

import (
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

func initFakeMercuryRepo(t *testing.T, withGit bool) string {
	t.Helper()
	repo := t.TempDir()
	mustWrite := func(rel, content string, mode os.FileMode) {
		t.Helper()
		full := filepath.Join(repo, rel)
		if err := os.MkdirAll(filepath.Dir(full), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(full, []byte(content), mode); err != nil {
			t.Fatal(err)
		}
	}
	mustWrite("CMakeLists.txt", "cmake_minimum_required(VERSION 3.25)\nproject(MercuryEngine VERSION 1.0.0 LANGUAGES C CXX)\n", 0o644)
	mustWrite("mercury/ui/resources/default.uss", "/* ui */\n", 0o644)
	mustWrite("mercury/web/index.html", "<!doctype html>\n", 0o644)
	mustWrite("editor/main.cc", "int main() { return 0; }\n", 0o644)

	if withGit {
		runGit := func(args ...string) {
			t.Helper()
			cmd := exec.Command("git", append([]string{"-C", repo}, args...)...)
			if out, err := cmd.CombinedOutput(); err != nil {
				t.Fatalf("git %v failed: %v\n%s", args, err, string(out))
			}
		}
		runGit("init", "-b", "main")
		runGit("config", "user.email", "test@example.com")
		runGit("config", "user.name", "Mercury Test")
		runGit("add", ".")
		runGit("commit", "-m", "initial")
	}
	return repo
}

func TestResolveLocalVersion(t *testing.T) {
	if _, err := exec.LookPath("git"); err != nil {
		t.Skip("git not available")
	}
	repo := initFakeMercuryRepo(t, true)
	runGit := func(args ...string) {
		t.Helper()
		cmd := exec.Command("git", append([]string{"-C", repo}, args...)...)
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("git %v failed: %v\n%s", args, err, string(out))
		}
	}

	// 1. Untagged commit on main -> 1.0.0-dev.<7-hex>
	info, err := ResolveLocalVersion(repo, "")
	if err != nil {
		t.Fatalf("ResolveLocalVersion on main: %v", err)
	}
	if !regexp.MustCompile(`^1\.0\.0-dev\.[0-9a-f]{7}$`).MatchString(info.Version) {
		t.Fatalf("unexpected main version %q (info=%+v)", info.Version, info)
	}

	// 2. Untagged release/1.0.1 branch -> 1.0.1-dev.<7-hex>
	runGit("checkout", "-b", "release/1.0.1")
	info, err = ResolveLocalVersion(repo, "")
	if err != nil {
		t.Fatalf("ResolveLocalVersion on release/1.0.1: %v", err)
	}
	if !regexp.MustCompile(`^1\.0\.1-dev\.[0-9a-f]{7}$`).MatchString(info.Version) {
		t.Fatalf("unexpected release branch version %q", info.Version)
	}
	if compareSemver(info.Version, "1.0.1") >= 0 {
		t.Fatalf("expected dev version %q to sort before official 1.0.1", info.Version)
	}

	// 3. Feature branch -> 1.0.0-dev.<slug>.<7-hex>
	runGit("checkout", "-b", "feat/My_Cool/Branch")
	info, err = ResolveLocalVersion(repo, "")
	if err != nil {
		t.Fatalf("ResolveLocalVersion on feature branch: %v", err)
	}
	if !regexp.MustCompile(`^1\.0\.0-dev\.feat-my-cool-branch\.[0-9a-f]{7}$`).MatchString(info.Version) {
		t.Fatalf("unexpected feature branch version %q", info.Version)
	}

	// 4. Clean exact git tag -> normalized tag
	runGit("tag", "v1.0.1")
	info, err = ResolveLocalVersion(repo, "")
	if err != nil {
		t.Fatalf("ResolveLocalVersion on tagged commit: %v", err)
	}
	if info.Version != "1.0.1" || info.Tag != "v1.0.1" {
		t.Fatalf("expected 1.0.1 from tag v1.0.1, got %+v", info)
	}

	// 5. Dirty working tree -> appends .dirty even if HEAD is tagged
	if err := os.WriteFile(filepath.Join(repo, "dirty.txt"), []byte("wip"), 0o644); err != nil {
		t.Fatal(err)
	}
	info, err = ResolveLocalVersion(repo, "")
	if err != nil {
		t.Fatalf("ResolveLocalVersion on dirty tree: %v", err)
	}
	if !info.Dirty || !strings.HasSuffix(info.Version, ".dirty") {
		t.Fatalf("expected dirty suffix, got %+v", info)
	}

	// 6. Explicit version override and validation
	info, err = ResolveLocalVersion(repo, "1.0.1-exp1")
	if err != nil || info.Version != "1.0.1-exp1" {
		t.Fatalf("explicit version failed: info=%+v err=%v", info, err)
	}
	for _, bad := range []string{"../escape", "foo/bar", "current", "bad version"} {
		if _, err := ResolveLocalVersion(repo, bad); err == nil {
			t.Fatalf("expected error for invalid version %q", bad)
		}
	}
}

func TestRunLocalCheckOnly(t *testing.T) {
	repo := initFakeMercuryRepo(t, false)
	appDir := filepath.Join(t.TempDir(), "editor-out")
	sdkStore := t.TempDir()
	exePath := filepath.Join(t.TempDir(), "mercury")

	res, err := RunLocal(LocalOptions{
		RepoRoot:  repo,
		Version:   "1.0.1-dev.abc1234",
		Component: "all",
		CheckOnly: true,
		AppDir:    appDir,
		SDKStore:  sdkStore,
		ExePath:   exePath,
		OS:        "linux",
		Arch:      "amd64",
	})
	if err != nil {
		t.Fatalf("RunLocal check-only failed: %v", err)
	}
	if res.Channel != "local" || !res.CheckOnly || res.Tag != "1.0.1-dev.abc1234" {
		t.Fatalf("unexpected result metadata: %+v", res)
	}
	if len(res.Components) != 3 {
		t.Fatalf("expected 3 component reports, got %d", len(res.Components))
	}
	for _, c := range res.Components {
		if c.Updated {
			t.Fatalf("check-only should not mark %s updated", c.Component)
		}
		if c.LatestVersion != "1.0.1-dev.abc1234" {
			t.Fatalf("unexpected latest version for %s: %q", c.Component, c.LatestVersion)
		}
	}
	if _, err := os.Stat(appDir); !os.IsNotExist(err) {
		t.Fatalf("check-only should not create %s", appDir)
	}
}

func TestRunLocalCLISkipSelfAndReplace(t *testing.T) {
	repo := initFakeMercuryRepo(t, false)
	buildDir := filepath.Join(repo, "build", "release")
	builtCLI := filepath.Join(buildDir, "bin", "mercury")
	if err := os.MkdirAll(filepath.Dir(builtCLI), 0o755); err != nil {
		t.Fatal(err)
	}
	script := "#!/bin/sh\necho mercury 1.0.1-dev.abc1234\n"
	if err := os.WriteFile(builtCLI, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}

	// 1. Running directly from buildDir/bin/mercury should skip cleanly.
	res, err := RunLocal(LocalOptions{
		RepoRoot:  repo,
		BuildDir:  buildDir,
		Version:   "1.0.1-dev.abc1234",
		Component: "cli",
		SkipBuild: true,
		ExePath:   builtCLI,
		OS:        "linux",
	})
	if err != nil {
		t.Fatalf("RunLocal CLI self-skip failed: %v", err)
	}
	if len(res.Components) != 1 || res.Components[0].Updated || res.Components[0].SkippedReason == "" {
		t.Fatalf("expected skipped CLI report, got %+v", res.Components)
	}

	// 2. Installed CLI at another path gets atomically replaced.
	installedCLI := filepath.Join(t.TempDir(), "mercury")
	if err := os.WriteFile(installedCLI, []byte("#!/bin/sh\necho old\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	res, err = RunLocal(LocalOptions{
		RepoRoot:  repo,
		BuildDir:  buildDir,
		Version:   "1.0.1-dev.abc1234",
		Component: "cli",
		SkipBuild: true,
		ExePath:   installedCLI,
		OS:        "linux",
	})
	if err != nil {
		t.Fatalf("RunLocal CLI replace failed: %v", err)
	}
	if len(res.Components) != 1 || !res.Components[0].Updated || res.Components[0].TargetPath != installedCLI {
		t.Fatalf("expected updated CLI report, got %+v", res.Components)
	}
	got, err := os.ReadFile(installedCLI)
	if err != nil || string(got) != script {
		t.Fatalf("CLI content mismatch: got %q err=%v", string(got), err)
	}
}

func TestRunLocalEditorStagingAndStatePreservation(t *testing.T) {
	repo := initFakeMercuryRepo(t, false)
	buildDir := filepath.Join(repo, "build", "release")
	mustWrite := func(path, content string, mode os.FileMode) {
		t.Helper()
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(content), mode); err != nil {
			t.Fatal(err)
		}
	}
	mustWrite(filepath.Join(buildDir, "bin", "mercury_editor"), "#!/bin/sh\n", 0o755)
	mustWrite(filepath.Join(buildDir, "bin", "mercury_player"), "#!/bin/sh\n", 0o755)
	mustWrite(filepath.Join(buildDir, "materials", "pbr.filamat"), "mat", 0o644)
	mustWrite(filepath.Join(buildDir, "materials_web", "pbr.filamat"), "webmat", 0o644)

	statePath := filepath.Join(t.TempDir(), "state.json")
	seedState := State{
		LastCheckedAt:        "2026-12-08T00:00:00Z",
		Source:               DefaultGitLabAPI,
		Channel:              ChannelStable,
		ETag:                 `"etag-keep-me"`,
		LatestTag:            "v1.0.1",
		LatestVersion:        "1.0.1",
		CurrentEditorVersion: "1.0.0",
		EditorUpdateAvail:    true,
	}
	if err := SaveState(statePath, seedState); err != nil {
		t.Fatal(err)
	}

	appDir := filepath.Join(t.TempDir(), "installed-editor")
	instancesDir := t.TempDir()

	// Seed a live editor instance matching our own PID to verify the running-editor guard.
	liveInst := map[string]any{
		"pid":      os.Getpid(),
		"endpoint": "http://127.0.0.1:12345",
	}
	rawInst, _ := json.Marshal(liveInst)
	if err := os.WriteFile(filepath.Join(instancesDir, "editor-self.json"), rawInst, 0o644); err != nil {
		t.Fatal(err)
	}

	if _, err := RunLocal(LocalOptions{
		RepoRoot:     repo,
		BuildDir:     buildDir,
		Version:      "1.0.1-dev.abc1234",
		Component:    "editor",
		SkipBuild:    true,
		AppDir:       appDir,
		StatePath:    statePath,
		InstancesDir: instancesDir,
		OS:           "linux",
	}); err == nil || !strings.Contains(err.Error(), "currently running") {
		t.Fatalf("expected running-editor guard error, got: %v", err)
	}

	// Retry with Force: true -> succeeds and stages full layout.
	res, err := RunLocal(LocalOptions{
		RepoRoot:     repo,
		BuildDir:     buildDir,
		Version:      "1.0.1-dev.abc1234",
		Component:    "editor",
		SkipBuild:    true,
		Force:        true,
		AppDir:       appDir,
		StatePath:    statePath,
		InstancesDir: instancesDir,
		OS:           "linux",
	})
	if err != nil {
		t.Fatalf("RunLocal editor failed: %v", err)
	}
	if len(res.Components) != 1 || !res.Components[0].Updated || res.Components[0].TargetPath != appDir {
		t.Fatalf("unexpected editor component report: %+v", res.Components)
	}

	for _, rel := range []string{
		"mercury_editor",
		"mercury_player",
		"materials/pbr.filamat",
		"materials_web/pbr.filamat",
		"ui/default.uss",
		"web/index.html",
		"version.json",
	} {
		if _, err := os.Stat(filepath.Join(appDir, rel)); err != nil {
			t.Fatalf("expected staged file %s: %v", rel, err)
		}
	}

	detectedVer, detectedPath := DetectInstalledEditorVersion("linux", appDir)
	if detectedVer != "1.0.1-dev.abc1234" || detectedPath != appDir {
		t.Fatalf("DetectInstalledEditorVersion got (%q, %q)", detectedVer, detectedPath)
	}

	// Verify state.json preserved remote metadata while refreshing editor version.
	after, err := LoadState(statePath)
	if err != nil {
		t.Fatalf("LoadState failed: %v", err)
	}
	if after.Source != seedState.Source || after.ETag != seedState.ETag || after.LatestTag != seedState.LatestTag {
		t.Fatalf("remote state metadata was clobbered: %+v", after)
	}
	if after.CurrentEditorVersion != "1.0.1-dev.abc1234" {
		t.Fatalf("expected CurrentEditorVersion=1.0.1-dev.abc1234, got %q", after.CurrentEditorVersion)
	}
	if !after.EditorUpdateAvail {
		t.Fatalf("expected EditorUpdateAvail=true since 1.0.1-dev.abc1234 < 1.0.1")
	}
}
