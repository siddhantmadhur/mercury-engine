// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/projectbuild"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
)

type playMockServer struct {
	lastTool string
	lastArgs map[string]any
}

func (m *playMockServer) Invoke(tool string, argsJSON string, replyCh chan<- rpcserver.Reply) {
	m.lastTool = tool
	m.lastArgs = map[string]any{}
	_ = json.Unmarshal([]byte(argsJSON), &m.lastArgs)
	switch tool {
	case "play_start":
		state := "building"
		paused, _ := m.lastArgs["paused"].(bool)
		waitVal, hasWait := m.lastArgs["wait"].(bool)
		if (hasWait && waitVal) || (!hasWait && paused) {
			state = "running"
		}
		res, _ := json.Marshal(map[string]any{
			"state":              state,
			"map":                "res://Content/Maps/main.mmap",
			"paused":             paused,
			"user_input_ignored": paused,
			"console_cursor":     7,
		})
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: string(res)}
	default:
		replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"unexpected tool"}`}
	}
}

func startPlayMockServer(t *testing.T) (string, *playMockServer) {
	t.Helper()
	mock := &playMockServer{}
	srv, err := rpcserver.Start(rpcserver.Config{
		Token:         "play-test-token",
		ProjectName:   "PlayTest",
		ProjectRoot:   t.TempDir(),
		EditorVersion: "1.0.0-test",
		PID:           uint32(os.Getpid()),
	}, mock)
	if err != nil {
		t.Fatalf("start mock rpc server: %v", err)
	}
	t.Cleanup(func() { srv.Stop() })

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:           os.Getpid(),
		Endpoint:      srv.Endpoint(),
		Token:         "play-test-token",
		ProjectName:   "PlayTest",
		EditorVersion: "1.0.0-test",
	})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}
	return instDir, mock
}

func TestPlayStartWaitFlagsAndContract(t *testing.T) {
	instDir, mock := startPlayMockServer(t)

	// 1. --paused omits explicit wait so server defaults wait=paused -> state=running.
	out, _, err := runCLI(t, instDir, "editor", "play", "start", "--paused", "--json")
	if err != nil {
		t.Fatalf("play start --paused failed: %v", err)
	}
	if mock.lastTool != "play_start" {
		t.Fatalf("expected play_start, got %q", mock.lastTool)
	}
	if _, hasWait := mock.lastArgs["wait"]; hasWait {
		t.Fatalf("expected wait to be omitted when neither --wait nor --no-wait is passed, got %v", mock.lastArgs)
	}
	if mock.lastArgs["paused"] != true {
		t.Fatalf("expected paused=true, got %v", mock.lastArgs["paused"])
	}
	if !strings.Contains(out, `"state": "running"`) && !strings.Contains(out, `"state":"running"`) {
		t.Fatalf("expected state=running in output, got: %s", out)
	}

	// 2. --paused --no-wait sends wait=false explicitly -> state=building.
	out, _, err = runCLI(t, instDir, "editor", "play", "start", "--paused", "--no-wait", "--json")
	if err != nil {
		t.Fatalf("play start --paused --no-wait failed: %v", err)
	}
	if mock.lastArgs["wait"] != false {
		t.Fatalf("expected wait=false, got %v", mock.lastArgs["wait"])
	}
	if !strings.Contains(out, `"state": "building"`) && !strings.Contains(out, `"state":"building"`) {
		t.Fatalf("expected state=building in output, got: %s", out)
	}

	// 3. --wait --wait-timeout 45 --no-pre-build forwards wait, timeout_s, skip_pre_build.
	_, _, err = runCLI(t, instDir, "editor", "play", "start", "--wait", "--wait-timeout", "45", "--no-pre-build")
	if err != nil {
		t.Fatalf("play start --wait failed: %v", err)
	}
	if mock.lastArgs["wait"] != true {
		t.Fatalf("expected wait=true, got %v", mock.lastArgs["wait"])
	}
	if mock.lastArgs["timeout_s"] != float64(45) {
		t.Fatalf("expected timeout_s=45, got %v", mock.lastArgs["timeout_s"])
	}
	if mock.lastArgs["skip_pre_build"] != true {
		t.Fatalf("expected skip_pre_build=true, got %v", mock.lastArgs["skip_pre_build"])
	}

	// 4. Mutually exclusive --wait and --no-wait rejected cleanly.
	_, _, err = runCLI(t, instDir, "editor", "play", "start", "--wait", "--no-wait")
	if err == nil || !strings.Contains(err.Error(), "cannot be used together") {
		t.Fatalf("expected mutually exclusive error, got: %v", err)
	}

	// 5. Out-of-range --wait-timeout rejected cleanly.
	_, _, err = runCLI(t, instDir, "editor", "play", "start", "--wait", "--wait-timeout", "0")
	if err == nil || !strings.Contains(err.Error(), "between 1 and 600") {
		t.Fatalf("expected range error for --wait-timeout 0, got: %v", err)
	}
	_, _, err = runCLI(t, instDir, "editor", "play", "start", "--wait", "--wait-timeout", "601")
	if err == nil || !strings.Contains(err.Error(), "between 1 and 600") {
		t.Fatalf("expected range error for --wait-timeout 601, got: %v", err)
	}
}

func TestBuildNoPreBuildFlagAndProjectBuildHooks(t *testing.T) {
	projDir := t.TempDir()
	cfgDir := t.TempDir()

	// Write a minimal .mproj with pre_build_commands and extra_asset_copies.
	mproj := filepath.Join(projDir, "hook_game.mproj")
	mprojText := `[project]
format = 2
[project.props]
name = "HookGame"
layout_version = 2

[build]
[build.props]
target = "hook_game"
pre_build_commands = [["sh", "-c", "echo ok"]]
pre_build_commands_macos = [["/usr/bin/true"]]
extra_asset_copies = [
  { src = "raw/data.txt", dst = "Content/Assets/data.txt" },
  "raw/other.txt:Content/Assets/other.txt"
]
`
	if err := os.WriteFile(mproj, []byte(mprojText), 0o644); err != nil {
		t.Fatalf("write mproj: %v", err)
	}

	cfg, err := projectbuild.ParseProjectFile(mproj)
	if err != nil {
		t.Fatalf("ParseProjectFile failed: %v", err)
	}
	if len(cfg.PreBuildCommands) != 1 || cfg.PreBuildCommands[0][0] != "sh" {
		t.Fatalf("unexpected PreBuildCommands: %+v", cfg.PreBuildCommands)
	}
	if got := cfg.EffectivePreBuildCommandsForOS("darwin"); len(got) != 1 || got[0][0] != "/usr/bin/true" {
		t.Fatalf("expected macOS override, got %+v", got)
	}
	if got := cfg.EffectivePreBuildCommandsForOS("linux"); len(got) != 1 || got[0][0] != "sh" {
		t.Fatalf("expected linux fallback, got %+v", got)
	}
	if len(cfg.ExtraAssetCopies) != 2 {
		t.Fatalf("expected 2 ExtraAssetCopies, got %+v", cfg.ExtraAssetCopies)
	}

	// Untrusted project MUST fail fast before running pre_build_commands!
	err = projectbuild.RunPreBuildCommands(
		context.Background(),
		cfg.Root,
		cfg.EffectivePreBuildCommands(),
		false,
		cfgDir,
		nil,
		nil,
	)
	if err == nil || !strings.Contains(err.Error(), "not trusted") {
		t.Fatalf("expected untrusted error, got: %v", err)
	}

	// SkipPreBuild=true bypasses pre_build_commands cleanly even when untrusted.
	if err := projectbuild.RunPreBuildCommands(
		context.Background(),
		cfg.Root,
		cfg.EffectivePreBuildCommands(),
		true,
		cfgDir,
		nil,
		nil,
	); err != nil {
		t.Fatalf("expected skip_pre_build to succeed, got: %v", err)
	}

	// Verify `mercury build --no-pre-build` parses the flag without unknown-flag error.
	cmd := newProjectBuildCmd(&App{})
	if f := cmd.Flags().Lookup("no-pre-build"); f == nil {
		t.Fatal("expected --no-pre-build flag on mercury build")
	}

	// Trust the project in cfgDir/editor.cfg and execute a real pre-build command (no shell).
	trustCfg := "[trust]\n[trust.props]\ntrusted = [\"" + filepath.ToSlash(cfg.Root) + "\"]\n"
	if err := os.WriteFile(filepath.Join(cfgDir, "editor.cfg"), []byte(trustCfg), 0o644); err != nil {
		t.Fatalf("write editor.cfg: %v", err)
	}
	if !projectbuild.IsProjectTrusted(cfg.Root, cfgDir) {
		t.Fatalf("expected project %s to be trusted", cfg.Root)
	}
	if runtime.GOOS != "windows" {
		if err := projectbuild.RunPreBuildCommands(
			context.Background(),
			cfg.Root,
			[][]string{{"/usr/bin/true"}},
			false,
			cfgDir,
			nil,
			nil,
		); err != nil {
			t.Fatalf("trusted pre_build_commands failed: %v", err)
		}
	}

	// Extra asset copies: happy path + path escape / symlink rejection.
	if err := os.MkdirAll(filepath.Join(projDir, "raw"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(projDir, "raw", "data.txt"), []byte("hello"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(projDir, "raw", "other.txt"), []byte("world"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := projectbuild.RunExtraAssetCopies(cfg.Root, cfg.ExtraAssetCopies); err != nil {
		t.Fatalf("RunExtraAssetCopies failed: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(projDir, "Content", "Assets", "data.txt"))
	if err != nil || string(got) != "hello" {
		t.Fatalf("copied data.txt mismatch: %q err=%v", string(got), err)
	}

	// Reject .. traversal and absolute paths.
	if err := projectbuild.RunExtraAssetCopies(cfg.Root, []projectbuild.AssetCopySpec{{Src: "../escape", Dst: "Content/out.txt"}}); err == nil {
		t.Fatal("expected .. traversal rejection")
	}
	if err := projectbuild.RunExtraAssetCopies(cfg.Root, []projectbuild.AssetCopySpec{{Src: "/etc/hosts", Dst: "Content/out.txt"}}); err == nil {
		t.Fatal("expected absolute path rejection")
	}
	if runtime.GOOS != "windows" {
		outside := filepath.Join(t.TempDir(), "secret.txt")
		_ = os.WriteFile(outside, []byte("secret"), 0o644)
		linkPath := filepath.Join(projDir, "raw", "escape_link.txt")
		if err := os.Symlink(outside, linkPath); err == nil {
			if err := projectbuild.RunExtraAssetCopies(cfg.Root, []projectbuild.AssetCopySpec{{Src: "raw/escape_link.txt", Dst: "Content/out.txt"}}); err == nil {
				t.Fatal("expected symlink escape rejection")
			}
		}
	}
}
