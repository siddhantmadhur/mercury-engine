// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"
	"unicode/utf8"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/feedback"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"git.smadhur.dev/mercury/cli/internal/update"
	"github.com/getsentry/sentry-go"
	"google.golang.org/grpc/metadata"
)

type mockCLIServer struct {
	lastTool string
	lastArgs string
}

func (m *mockCLIServer) Invoke(tool string, argsJSON string, replyCh chan<- rpcserver.Reply) {
	m.lastTool = tool
	m.lastArgs = argsJSON
	switch tool {
	case "ping":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"pong":true,"editor_version":"1.0.0-test"}`}
	case "get_editor_state":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"project":{"name":"TestProj","root":"/tmp/tp","main_map":"res://maps/main.mmap"},"open_map":{"path":"res://maps/main.mmap","dirty":false},"selection":{"node":null,"asset":null},"camera":{"target":[0,0,0],"position":[0,2,5],"yaw":0,"pitch":0,"distance":5,"view_2d":false},"play_session_running":false,"rpc":{"read_only":false},"console":{"errors":0,"warnings":1,"latest_cursor":4}}`}
	case "capture_viewport":
		replyCh <- rpcserver.Reply{
			OK:         true,
			ResultJSON: `{"width":672,"height":378,"detail":"low","source":"offscreen","visual_tokens":336}`,
			Images:     []rpcserver.ImagePng{{Data: []byte{0x89, 'P', 'N', 'G'}, Label: "viewport"}},
		}
	case "apply_scene_operations":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"applied":1,"created":[{"op":0,"uid":42,"path":"Root/Crate"}],"warnings":[]}`}
	case "read_console":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"entries":[{"seq":1,"level":"info","source":"editor","text":"hello"}],"next_cursor":2,"truncated":false,"dropped":false}`}
	case "package_project":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"ok":true,"target":"web","output":"/tmp/tp/Builds/web","message":"Packaged web build to /tmp/tp/Builds/web"}`}
	case "manage_maps_and_settings":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"ok":true}`}
	case "__resources/list":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"resources":[{"uri":"mercury://project/structure","name":"project-structure","mimeType":"application/json","description":"files"}],"templates":[]}`}
	case "__resources/read":
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"contents":[{"uri":"mercury://project/structure","mimeType":"application/json","text":"{\"total\":3}"}]}`}
	default:
		replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"unknown tool","suggestion":"ping"}`}
	}
}

func runCLI(t *testing.T, instDir string, args ...string) (string, string, error) {
	t.Helper()
	return runCLIWithInput(t, instDir, "", false, args...)
}

func runCLIWithInput(t *testing.T, instDir, stdin string, interactive bool, args ...string) (string, string, error) {
	t.Helper()
	var stdout, stderr bytes.Buffer
	app := &App{
		Stdout:       &stdout,
		Stderr:       &stderr,
		Stdin:        strings.NewReader(stdin),
		Interactive:  interactive,
		InstancesDir: instDir,
	}
	cmd := NewRootCmd(app)
	cmd.SetArgs(args)
	err := cmd.Execute()
	return stdout.String(), stderr.String(), err
}

func TestCLISetupDoctorAndVersion(t *testing.T) {
	out, _, err := runCLI(t, t.TempDir(), "version")
	if err != nil || !strings.Contains(out, "mercury") {
		t.Fatalf("version failed: out=%q err=%v", out, err)
	}

	out, _, err = runCLI(t, t.TempDir(), "doctor", "--json")
	var doc map[string]any
	if jErr := json.Unmarshal([]byte(out), &doc); jErr != nil || doc["checks"] == nil {
		t.Fatalf("invalid doctor JSON: %q (%v)", out, jErr)
	}
	healthy, _ := doc["healthy"].(bool)
	if healthy && err != nil {
		t.Fatalf("doctor --json returned error despite healthy=true: %v", err)
	}
	if !healthy && err == nil {
		t.Fatalf("doctor --json exited 0 despite healthy=false: %s", out)
	}

	out, _, err = runCLI(t, t.TempDir(), "setup", "--dry-run", "--json")
	if err != nil {
		t.Fatalf("setup --dry-run failed: %v", err)
	}
	var setupRep map[string]any
	if err := json.Unmarshal([]byte(out), &setupRep); err != nil || setupRep["dry_run"] != true {
		t.Fatalf("invalid setup JSON: %q (%v)", out, err)
	}
}

func TestCLIEditorControlRoundTrip(t *testing.T) {
	host := &mockCLIServer{}
	srv, err := rpcserver.Start(rpcserver.Config{
		Token:         "cli-test-token",
		EditorVersion: "1.0.0-test",
		PID:           uint32(os.Getpid()),
		ProjectName:   "TestProj",
		ProjectRoot:   t.TempDir(),
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:           os.Getpid(),
		Endpoint:      srv.Endpoint(),
		Token:         "cli-test-token",
		ProjectName:   "TestProj",
		EditorVersion: "1.0.0-test",
	})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	// Editors listing.
	out, _, err := runCLI(t, instDir, "editor", "list")
	if err != nil || !strings.Contains(out, "TestProj") {
		t.Fatalf("editor list: out=%q err=%v", out, err)
	}

	// Ping (human + json).
	out, _, err = runCLI(t, instDir, "editor", "ping")
	if err != nil || !strings.Contains(out, "1.0.0-test") {
		t.Fatalf("editor ping: out=%q err=%v", out, err)
	}
	out, _, err = runCLI(t, instDir, "editor", "ping", "--json")
	if err != nil || !strings.Contains(out, `"pong": true`) {
		t.Fatalf("editor ping --json: out=%q err=%v", out, err)
	}

	// State (human).
	out, _, err = runCLI(t, instDir, "editor", "state")
	if err != nil || !strings.Contains(out, "TestProj") {
		t.Fatalf("editor state: out=%q err=%v", out, err)
	}

	// Capture saves PNG bytes directly.
	pngOut := filepath.Join(t.TempDir(), "shot.png")
	out, _, err = runCLI(t, instDir, "editor", "capture", "--output", pngOut, "--offscreen")
	if err != nil || !strings.Contains(out, pngOut) {
		t.Fatalf("editor capture: out=%q err=%v", out, err)
	}
	data, err := os.ReadFile(pngOut)
	if err != nil || len(data) != 4 {
		t.Fatalf("captured PNG mismatch: len=%d err=%v", len(data), err)
	}

	// Scene create builds apply_scene_operations payload.
	out, _, err = runCLI(t, instDir, "editor", "scene", "create", "Crate", "--pos", "1,2,3")
	if err != nil || !strings.Contains(out, "Root/Crate") {
		t.Fatalf("editor scene create: out=%q err=%v", out, err)
	}
	if host.lastTool != "apply_scene_operations" || !strings.Contains(host.lastArgs, `"Crate"`) {
		t.Fatalf("unexpected apply call: tool=%s args=%s", host.lastTool, host.lastArgs)
	}

	// Resources list & read.
	out, _, err = runCLI(t, instDir, "editor", "resources", "list")
	if err != nil || !strings.Contains(out, "mercury://project/structure") {
		t.Fatalf("editor resources list: out=%q err=%v", out, err)
	}
	out, _, err = runCLI(t, instDir, "editor", "project", "structure")
	if err != nil || !strings.Contains(out, `"total": 3`) {
		t.Fatalf("editor project structure: out=%q err=%v", out, err)
	}

	// Package invokes package_project via gRPC and supports --json.
	out, _, err = runCLI(t, instDir, "editor", "package", "--target", "web", "--output", "Builds/web", "--compression", "fast", "--pack-all-files", "--zip")
	if err != nil || !strings.Contains(out, "Packaged web build") {
		t.Fatalf("editor package web: out=%q err=%v", out, err)
	}
	if host.lastTool != "package_project" || !strings.Contains(host.lastArgs, `"target":"web"`) || !strings.Contains(host.lastArgs, `"compression":"fast"`) || !strings.Contains(host.lastArgs, `"pack_all_files":true`) || !strings.Contains(host.lastArgs, `"zip":true`) {
		t.Fatalf("unexpected package_project call: tool=%s args=%s", host.lastTool, host.lastArgs)
	}
	out, _, err = runCLI(t, instDir, "editor", "package", "--target", "web", "--json")
	if err != nil || !strings.Contains(out, `"output": "/tmp/tp/Builds/web"`) {
		t.Fatalf("editor package web --json: out=%q err=%v", out, err)
	}
}

func TestCLIEditorLaunchAndTypos(t *testing.T) {
	dir := t.TempDir()
	mockBin := filepath.Join(dir, "mock_editor.sh")
	script := "#!/bin/sh\necho \"MOCK_ARGS:$*\"\n"
	if err := os.WriteFile(mockBin, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	proj := filepath.Join(dir, "game.mproj")
	if err := os.WriteFile(proj, []byte("[project]\nname = \"Game\"\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	out, _, err := runCLI(t, dir, "editor", proj, "--map", "res://maps/main.mmap", "--editor-bin", mockBin)
	if err != nil {
		t.Fatalf("editor launch failed: %v", err)
	}
	if !strings.Contains(out, "MOCK_ARGS:"+proj+" --map res://maps/main.mmap") {
		t.Fatalf("unexpected launch output: %q", out)
	}

	out, _, err = runCLI(t, dir, "editor", "open", "--editor-bin", mockBin)
	if err != nil || !strings.Contains(out, "MOCK_ARGS:") {
		t.Fatalf("editor open failed: out=%q err=%v", out, err)
	}

	if _, _, err := runCLI(t, dir, "editor", "examples"); err == nil {
		t.Fatal("expected error for removed `mercury editor examples` command")
	}

	if _, _, err := runCLI(t, dir, "editor", "nosuchcmd"); err == nil {
		t.Fatal("expected unknown command error for non-project arg")
	}
}

func TestCLIVersionsFromRSSFeed(t *testing.T) {
	atomXML := `<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom">
<title>mercury releases</title>
<entry>
  <id>https://git.smadhur.dev/mercury/mercury/-/releases/1.0-rc.3</id>
  <link href="https://git.smadhur.dev/mercury/mercury/-/releases/1.0-rc.3"/>
  <title>1.0-rc.3</title>
  <content type="html">&lt;p&gt;Mercury 1.0 RC 3&lt;/p&gt;</content>
  <published>2026-12-08T04:04:11Z</published>
</entry>
<entry>
  <id>https://git.smadhur.dev/mercury/mercury/-/releases/1.0.0</id>
  <link href="https://git.smadhur.dev/mercury/mercury/-/releases/1.0.0"/>
  <title>1.0.0</title>
  <summary>Stable release</summary>
  <published>2026-12-09T00:00:00Z</published>
</entry>
</feed>`

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write([]byte(atomXML))
	}))
	defer srv.Close()

	out, _, err := runCLI(t, t.TempDir(), "versions", "--source", srv.URL+"/releases.atom")
	if err != nil {
		t.Fatalf("mercury versions failed: %v", err)
	}
	if !strings.Contains(out, "1.0-rc.3") || !strings.Contains(out, "1.0.0") {
		t.Fatalf("expected both RSS versions in output: %q", out)
	}

	out, _, err = runCLI(t, t.TempDir(), "sdk", "versions", "--source", srv.URL+"/releases.atom", "--channel", "stable", "--json")
	if err != nil {
		t.Fatalf("mercury sdk versions --json failed: %v", err)
	}
	var payload map[string]any
	if err := json.Unmarshal([]byte(out), &payload); err != nil {
		t.Fatalf("invalid JSON: %q (%v)", out, err)
	}
	if payload["available_count"] != float64(1) {
		t.Fatalf("expected 1 stable release, got %+v", payload)
	}
}

func TestCLIInteractivePackageWizardAndSettingsJSON(t *testing.T) {
	host := &mockCLIServer{}
	srv, err := rpcserver.Start(rpcserver.Config{
		Token:         "cli-test-token",
		EditorVersion: "1.0.0-test",
		PID:           uint32(os.Getpid()),
		ProjectName:   "TestProj",
		ProjectRoot:   t.TempDir(),
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:           os.Getpid(),
		Endpoint:      srv.Endpoint(),
		Token:         "cli-test-token",
		ProjectName:   "TestProj",
		EditorVersion: "1.0.0-test",
	})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	// Interactive `mercury package` (no flags) choosing web target step by step:
	// 1. target = 3 (web)
	// 2. output = Builds/web-out
	// 3. name = MyGame
	// 4. display name = My Awesome Game
	// 5. publisher = Studio
	// 6. bundle id = dev.studio.mygame
	// 7. version = 2.1.0
	// 8. description = Web build
	// 9. icon = (blank)
	// 10. compression = fast
	// 11. pack size mb = 128
	// 12. pack all files = y
	// 13. zip = y
	// 14. verbose = n
	// 15. confirm = y
	answers := strings.Join([]string{
		"3",
		"Builds/web-out",
		"MyGame",
		"My Awesome Game",
		"Studio",
		"dev.studio.mygame",
		"2.1.0",
		"Web build",
		"",
		"fast",
		"128",
		"y",
		"y",
		"n",
		"y",
	}, "\n") + "\n"

	out, stderr, err := runCLIWithInput(t, instDir, answers, true, "package")
	if err != nil {
		t.Fatalf("interactive package failed: out=%q stderr=%q err=%v", out, stderr, err)
	}
	if host.lastTool != "package_project" {
		t.Fatalf("expected package_project call, got %q", host.lastTool)
	}
	for _, want := range []string{
		`"target":"web"`,
		`"output":"Builds/web-out"`,
		`"name":"MyGame"`,
		`"display_name":"My Awesome Game"`,
		`"version":"2.1.0"`,
		`"compression":"fast"`,
		`"pack_size_mb":128`,
		`"pack_all_files":true`,
		`"zip":true`,
	} {
		if !strings.Contains(host.lastArgs, want) {
			t.Fatalf("expected %s in package_project args, got %s", want, host.lastArgs)
		}
	}

	// Verify `settings update --set k=v --json` works (no flag collision with root --json).
	out, _, err = runCLI(t, instDir, "editor", "settings", "update", "--set", "build.target=web", "--json")
	if err != nil || !strings.Contains(out, `"ok": true`) {
		t.Fatalf("settings update --json failed: out=%q err=%v", out, err)
	}

	// Interactive setup dry-run wizard.
	setupAnswers := strings.Join([]string{
		"n", // web
		"n", // skip system packages -> installSys=n
		"y", // dry-run
		"",  // repo root
		"y", // proceed
	}, "\n") + "\n"
	out, _, err = runCLIWithInput(t, instDir, setupAnswers, true, "setup")
	if err != nil || !strings.Contains(out, "[dry-run]") {
		t.Fatalf("interactive setup dry-run failed: out=%q err=%v", out, err)
	}
}

func TestCLIInteractiveSDKInstallUseUninstall(t *testing.T) {
	sdkStore := t.TempDir()
	t.Setenv("MERCURY_SDK_HOME", sdkStore)

	// Build a minimal tar.gz archive containing a valid Mercury SDK layout.
	var buf bytes.Buffer
	gz := gzip.NewWriter(&buf)
	tw := tar.NewWriter(gz)
	files := map[string]string{
		"sdk/include/mercury/scripting/behaviour.h": "// h",
		"sdk/cmake/MercuryConfig.cmake":             "# cfg",
	}
	for name, body := range files {
		hdr := &tar.Header{Name: name, Mode: 0o644, Size: int64(len(body))}
		if err := tw.WriteHeader(hdr); err != nil {
			t.Fatal(err)
		}
		if _, err := tw.Write([]byte(body)); err != nil {
			t.Fatal(err)
		}
	}
	_ = tw.Close()
	_ = gz.Close()
	archiveBytes := buf.Bytes()
	sum := sha256.Sum256(archiveBytes)
	archiveSHA := hex.EncodeToString(sum[:])

	assetName := fmt.Sprintf("mercury-sdk-1.0-rc.3-%s-%s.tar.gz", runtime.GOOS, runtime.GOARCH)
	var srvURL string
	mux := http.NewServeMux()
	mux.HandleFunc("/releases.json", func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode([]update.Release{
			{
				Tag:        "1.0-rc.3",
				Name:       "1.0-rc.3",
				Prerelease: true,
				Assets: []update.Asset{
					{Name: assetName, URL: srvURL + "/" + assetName},
					{Name: "SHA256SUMS", URL: srvURL + "/SHA256SUMS"},
				},
			},
			{
				Tag:        "1.0-rc.2",
				Name:       "1.0-rc.2",
				Prerelease: true,
				Assets: []update.Asset{
					{Name: assetName, URL: srvURL + "/" + assetName},
					{Name: "SHA256SUMS", URL: srvURL + "/SHA256SUMS"},
				},
			},
		})
	})
	mux.HandleFunc("/"+assetName, func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write(archiveBytes)
	})
	mux.HandleFunc("/SHA256SUMS", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprintf(w, "%s  %s\n", archiveSHA, assetName)
	})
	srv := httptest.NewServer(mux)
	defer srv.Close()
	srvURL = srv.URL

	// Interactive `mercury sdk install`:
	// 1) source = 1 (GitLab Releases)
	// 2) version = 2 (1.0-rc.2)
	// 3) custom prefix = blank (default store)
	installAnswers := "1\n2\n\n"
	out, stderr, err := runCLIWithInput(t, t.TempDir(), installAnswers, true, "sdk", "install", "--source", srvURL+"/releases.json")
	if err != nil {
		t.Fatalf("interactive sdk install failed: out=%q stderr=%q err=%v", out, stderr, err)
	}
	if !strings.Contains(out, "Installed Mercury SDK 1.0-rc.2") {
		t.Fatalf("unexpected sdk install output: %q", out)
	}

	// Non-interactive positional install of 1.0-rc.3
	out, _, err = runCLI(t, t.TempDir(), "sdk", "install", "1.0-rc.3", "--source", srvURL+"/releases.json")
	if err != nil || !strings.Contains(out, "Installed Mercury SDK 1.0-rc.3") {
		t.Fatalf("positional sdk install failed: out=%q err=%v", out, err)
	}

	// Interactive `mercury sdk use` picking option 1 (1.0-rc.2)
	out, _, err = runCLIWithInput(t, t.TempDir(), "1\n", true, "sdk", "use")
	if err != nil || !strings.Contains(out, "Active Mercury SDK -> 1.0-rc.2") {
		t.Fatalf("interactive sdk use failed: out=%q err=%v", out, err)
	}

	// Interactive `mercury sdk uninstall` picking option 2 (1.0-rc.3) and confirming "y"
	out, _, err = runCLIWithInput(t, t.TempDir(), "2\ny\n", true, "sdk", "uninstall")
	if err != nil || !strings.Contains(out, "Uninstalled Mercury SDK 1.0-rc.3") {
		t.Fatalf("interactive sdk uninstall failed: out=%q err=%v", out, err)
	}
}

func TestUpdateLocalFlagValidationAndCheck(t *testing.T) {
	// Local-only flag without --local must fail clearly.
	_, _, err := runCLI(t, t.TempDir(), "update", "--skip-build")
	if err == nil || !strings.Contains(err.Error(), "requires --local") {
		t.Fatalf("expected --skip-build without --local error, got: %v", err)
	}

	// Remote-only flag combined with --local must fail clearly.
	_, _, err = runCLI(t, t.TempDir(), "update", "--local", "--channel", "rc")
	if err == nil || !strings.Contains(err.Error(), "cannot be used with --local") {
		t.Fatalf("expected --channel with --local error, got: %v", err)
	}

	// Valid --local --check --json inside a fake checkout.
	repo := t.TempDir()
	for _, rel := range []string{"CMakeLists.txt", "mercury/placeholder", "editor/placeholder"} {
		full := filepath.Join(repo, rel)
		if err := os.MkdirAll(filepath.Dir(full), 0o755); err != nil {
			t.Fatal(err)
		}
		content := "project(MercuryEngine VERSION 1.0.0 LANGUAGES C CXX)\n"
		if err := os.WriteFile(full, []byte(content), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	out, _, err := runCLI(t, t.TempDir(), "update", "--local", "--check", "--repo-root", repo, "--component", "editor", "--version", "1.0.1-dev.test", "--json")
	if err != nil {
		t.Fatalf("mercury update --local --check --json failed: %v\nout=%s", err, out)
	}
	var res update.Result
	if err := json.Unmarshal([]byte(out), &res); err != nil {
		t.Fatalf("invalid JSON output: %v\n%s", err, out)
	}
	if res.Channel != "local" || !res.CheckOnly || res.Tag != "1.0.1-dev.test" || len(res.Components) != 1 || res.Components[0].Component != "editor" {
		t.Fatalf("unexpected local check result: %+v", res)
	}
}

func TestOnCommandStartHook(t *testing.T) {
	var stdout, stderr bytes.Buffer
	var started string
	app := &App{
		Stdout:       &stdout,
		Stderr:       &stderr,
		InstancesDir: t.TempDir(),
		OnCommandStart: func(commandPath string) {
			started = commandPath
		},
	}
	cmd := NewRootCmd(app)
	cmd.SetArgs([]string{"version"})
	if err := cmd.Execute(); err != nil {
		t.Fatalf("version failed: %v", err)
	}
	if started != "mercury version" {
		t.Fatalf("expected OnCommandStart=%q, got %q", "mercury version", started)
	}
}

func TestCLITelemetryCommand(t *testing.T) {
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")

	out, _, err := runCLI(t, t.TempDir(), "telemetry", "status", "--json")
	if err != nil {
		t.Fatalf("telemetry status failed: %v", err)
	}
	var st map[string]any
	if err := json.Unmarshal([]byte(out), &st); err != nil || st["enabled"] != false || st["prompted"] != false || st["needs_policy_agreement"] != true {
		t.Fatalf("expected opt-in disabled and policy agreement needed by default, got: %s (%v)", out, err)
	}

	out, _, err = runCLI(t, t.TempDir(), "telemetry", "on", "--json")
	if err != nil {
		t.Fatalf("telemetry on failed: %v", err)
	}
	if err := json.Unmarshal([]byte(out), &st); err != nil || st["enabled"] != true || st["prompted"] != true || st["policy_version"] != float64(telemetry.CurrentPrivacyPolicyVersion) {
		t.Fatalf("expected enabled=true and current policy_version after telemetry on, got: %s (%v)", out, err)
	}

	out, _, err = runCLI(t, t.TempDir(), "telemetry", "set", "usage", "off", "--json")
	if err != nil {
		t.Fatalf("telemetry set usage off failed: %v", err)
	}
	if err := json.Unmarshal([]byte(out), &st); err != nil || st["updated"] != "product_usage" || st["value"] != false {
		t.Fatalf("unexpected telemetry set usage off response: %s (%v)", out, err)
	}
	cats, _ := st["categories"].(map[string]any)
	if cats["crash_reports"] != true || cats["performance_traces"] != true || cats["product_usage"] != false {
		t.Fatalf("unexpected categories after set usage off: %+v", cats)
	}

	out, _, err = runCLI(t, t.TempDir(), "telemetry", "off", "--json")
	if err != nil {
		t.Fatalf("telemetry off failed: %v", err)
	}
	if err := json.Unmarshal([]byte(out), &st); err != nil || st["enabled"] != false || st["prompted"] != true || st["policy_version"] != float64(telemetry.CurrentPrivacyPolicyVersion) {
		t.Fatalf("expected enabled=false and current policy_version after telemetry off, got: %s (%v)", out, err)
	}

	out, _, err = runCLI(t, t.TempDir(), "telemetry", "set", "traces", "on", "--json")
	if err != nil {
		t.Fatalf("telemetry set traces on failed: %v", err)
	}
	if err := json.Unmarshal([]byte(out), &st); err != nil || st["enabled"] != true || st["updated"] != "performance_traces" {
		t.Fatalf("expected enabled=true after set traces on, got: %s (%v)", out, err)
	}

	// Reset off before testing MERCURY_ENABLE_SENTRY=1 env override.
	_, _, err = runCLI(t, t.TempDir(), "telemetry", "off", "--json")
	if err != nil {
		t.Fatalf("telemetry off reset failed: %v", err)
	}

	// MERCURY_ENABLE_SENTRY=1 must be reflected accurately by `mercury telemetry status`.
	t.Setenv("MERCURY_ENABLE_SENTRY", "1")
	out, _, err = runCLI(t, t.TempDir(), "telemetry", "status", "--json")
	if err != nil {
		t.Fatalf("telemetry status with MERCURY_ENABLE_SENTRY failed: %v", err)
	}
	if err := json.Unmarshal([]byte(out), &st); err != nil || st["enabled"] != true || st["enabled_by_env"] != true {
		t.Fatalf("expected enabled=true, enabled_by_env=true with MERCURY_ENABLE_SENTRY=1, got: %s (%v)", out, err)
	}
	out, _, err = runCLI(t, t.TempDir(), "telemetry", "status")
	if err != nil || !strings.Contains(out, "enabled (overridden by environment variable)") {
		t.Fatalf("expected env override message in telemetry status, got out=%q err=%v", out, err)
	}
}

func TestCLIUsageErrorClassification(t *testing.T) {
	_, _, err := runCLI(t, t.TempDir(), "--definitely-not-a-flag")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected unknown flag to be classified as UsageError, got: %v", err)
	}

	_, _, err = runCLI(t, t.TempDir(), "not-a-real-command")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected unknown command to be classified as UsageError, got: %v", err)
	}

	_, _, err = runCLI(t, t.TempDir(), "version", "extra-arg")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected extra arg error to be classified as UsageError, got: %v", err)
	}

	// Subcommand validation error (`mercury telemetry foo`) must be UsageError.
	_, _, err = runCLI(t, t.TempDir(), "telemetry", "foo")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected unknown telemetry action to be classified as UsageError, got: %v", err)
	}
	_, _, err = runCLI(t, t.TempDir(), "telemetry", "set", "bogus", "on")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected unknown telemetry category to be classified as UsageError, got: %v", err)
	}
	_, _, err = runCLI(t, t.TempDir(), "telemetry", "set", "traces", "maybe")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected invalid telemetry toggle value to be classified as UsageError, got: %v", err)
	}

	// Cobra flag parse error (`invalid argument ...`) is wrapped via FlagErrorFunc.
	_, _, err = runCLI(t, t.TempDir(), "editor", "ping", "--pid", "not-an-int")
	if err == nil || !IsUsageError(err) {
		t.Fatalf("expected invalid flag value to be classified as UsageError, got: %v", err)
	}

	// Cobra required flag(s) error must be classified as UsageError.
	if !IsUsageError(errors.New(`required flag(s) "name" not set`)) {
		t.Fatal("expected required flag(s) error to be classified as UsageError")
	}

	// Runtime errors starting with "expected " or "invalid argument " must NOT be swallowed as usage errors.
	if IsUsageError(errors.New("expected 42 bytes from RPC server, got 0")) {
		t.Fatal("runtime error starting with 'expected ' must not be classified as UsageError")
	}
	if IsUsageError(errors.New("invalid argument returned from syscall")) {
		t.Fatal("runtime error starting with 'invalid argument ' must not be classified as UsageError")
	}
}

func TestCLIDoctorNonZeroExitWhenUnhealthy(t *testing.T) {
	t.Setenv("PATH", t.TempDir())

	out, _, err := runCLI(t, t.TempDir(), "doctor", "--json")
	if err == nil {
		t.Fatalf("expected doctor --json to return non-nil error when unhealthy, got out=%q", out)
	}
	var doc map[string]any
	if jErr := json.Unmarshal([]byte(out), &doc); jErr != nil || doc["healthy"] != false {
		t.Fatalf("expected healthy=false JSON output, got out=%q err=%v", out, jErr)
	}
}

func TestCLIBuildJSONErrorAndEmptySystems(t *testing.T) {
	// Error case with --json must emit structured JSON error.
	missingDir := filepath.Join(t.TempDir(), "does-not-exist")
	out, _, err := runCLI(t, t.TempDir(), "build", missingDir, "--json")
	if err == nil {
		t.Fatal("expected build on missing path to fail")
	}
	var payload map[string]any
	if jErr := json.Unmarshal([]byte(out), &payload); jErr != nil {
		t.Fatalf("expected structured JSON error from build --json, got %q (%v)", out, jErr)
	}
	if payload["ok"] != false || payload["error"] == nil || payload["error"] == "" {
		t.Fatalf("unexpected build --json error payload: %+v", payload)
	}

	// --systems on project with empty Extensions/ returns clean skipped JSON.
	projDir := t.TempDir()
	mproj := filepath.Join(projDir, "demo.mproj")
	if err := os.WriteFile(mproj, []byte("[project]\nformat = 2\n[project.props]\nname = \"Demo\"\nlayout_version = 2\n[build.props]\ntarget = \"demo\"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	out, _, err = runCLI(t, t.TempDir(), "build", projDir, "--systems", "--json")
	if err != nil {
		t.Fatalf("expected build --systems with empty Extensions to succeed as no-op, got err=%v out=%q", err, out)
	}
	if jErr := json.Unmarshal([]byte(out), &payload); jErr != nil || payload["skipped"] != true {
		t.Fatalf("expected skipped=true JSON from build --systems, got %q (%v)", out, jErr)
	}
}

func TestCLINewProjectAndNonTTYUpdate(t *testing.T) {
	parent := t.TempDir()
	out, _, err := runCLI(t, t.TempDir(), "new", "AtelierTest", "--dir", parent, "--json")
	if err != nil {
		t.Fatalf("mercury new --json failed: out=%q err=%v", out, err)
	}
	var newRes map[string]any
	if jErr := json.Unmarshal([]byte(out), &newRes); jErr != nil {
		t.Fatalf("invalid new JSON: %q (%v)", out, jErr)
	}
	if newRes["target"] != "ateliertest" || newRes["mode"] != "3d" {
		t.Fatalf("unexpected new result: %+v", newRes)
	}
	if _, err := os.Stat(filepath.Join(parent, "AtelierTest", "ateliertest.mproj")); err != nil {
		t.Fatalf("missing .mproj: %v", err)
	}

	// Mutual exclusion of --2d and --3d.
	if _, _, err := runCLI(t, t.TempDir(), "new", "BadFlags", "--dir", parent, "--2d", "--3d"); err == nil {
		t.Fatal("expected --2d and --3d together to fail")
	}

	// Non-TTY /dev/null stdin on `mercury update` (no flags) must proceed non-interactively
	// instead of halting at a prompt with ErrCancelled.
	mux := http.NewServeMux()
	mux.HandleFunc("/releases.json", func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode([]update.Release{
			{
				Tag:    "1.0.2",
				Name:   "1.0.2",
				Assets: []update.Asset{},
			},
		})
	})
	srv := httptest.NewServer(mux)
	defer srv.Close()

	devNull, err := os.Open(os.DevNull)
	if err != nil {
		t.Fatal(err)
	}
	defer devNull.Close()

	var stdout, stderr bytes.Buffer
	app := &App{
		Stdout:       &stdout,
		Stderr:       &stderr,
		Stdin:        devNull,
		InstancesDir: t.TempDir(),
	}
	t.Setenv("MERCURY_SDK_HOME", t.TempDir())
	t.Setenv("XDG_STATE_HOME", t.TempDir())
	t.Setenv("XDG_DATA_HOME", t.TempDir())
	cmd := NewRootCmd(app)
	updateCmd, _, findErr := cmd.Find([]string{"update"})
	if findErr != nil {
		t.Fatal(findErr)
	}
	if app.canPrompt() {
		t.Fatal("expected app.canPrompt() to be false with /dev/null stdin")
	}
	if app.shouldPromptAll(updateCmd) {
		t.Fatal("expected app.shouldPromptAll(updateCmd) to be false with /dev/null stdin and no flags")
	}
	cmd.SetArgs([]string{"update", "--check", "--source", srv.URL + "/releases.json"})
	if err := cmd.Execute(); err != nil {
		t.Fatalf("expected non-TTY update --check with /dev/null stdin to succeed, got err=%v stderr=%q", err, stderr.String())
	}
	if strings.Contains(stderr.String(), "Component to update") {
		t.Fatalf("expected no interactive prompt on /dev/null stdin, got stderr=%q", stderr.String())
	}
}

func TestInteractiveUpdateSkipsReleaseChannelAndInfersFromVersion(t *testing.T) {
	t.Chdir(t.TempDir())
	mux := http.NewServeMux()
	mux.HandleFunc("/releases.json", func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode([]update.Release{
			{
				Tag:        "1.0.3-rc.1",
				Name:       "1.0.3-rc.1",
				Prerelease: true,
				Assets:     []update.Asset{},
			},
			{
				Tag:        "1.0.2",
				Name:       "1.0.2",
				Prerelease: false,
				Assets:     []update.Asset{},
			},
		})
	})
	srv := httptest.NewServer(mux)
	defer srv.Close()

	runInteractive := func(t *testing.T, input string) (string, string) {
		t.Helper()
		var stdout, stderr bytes.Buffer
		app := &App{
			Stdout:       &stdout,
			Stderr:       &stderr,
			Stdin:        strings.NewReader(input),
			Interactive:  true,
			InstancesDir: t.TempDir(),
		}
		t.Setenv("MERCURY_SDK_HOME", t.TempDir())
		t.Setenv("XDG_STATE_HOME", t.TempDir())
		t.Setenv("XDG_DATA_HOME", t.TempDir())
		cmd := NewRootCmd(app)
		cmd.SetArgs([]string{"update", "-i", "--source", srv.URL + "/releases.json"})
		if err := cmd.Execute(); err != nil {
			t.Fatalf("interactive update failed: err=%v stderr=%q stdout=%q", err, stderr.String(), stdout.String())
		}
		return stdout.String(), stderr.String()
	}

	// Component 2 ("cli"), Version Enter (option 1: latest -> 1.0.3-rc.1), Apply "n" (check only).
	stdout, stderr := runInteractive(t, "2\n\nn\n")
	if strings.Contains(stderr, "Release channel") {
		t.Fatalf("expected no Release channel prompt, got stderr=%q", stderr)
	}
	if !strings.Contains(stdout, "Release 1.0.3-rc.1 (channel rc,") {
		t.Fatalf("expected Release 1.0.3-rc.1 with inferred rc channel, got stdout=%q", stdout)
	}

	// Component 2 ("cli"), Version 3 ("1.0.2"), Apply "n" (check only).
	stdout, stderr = runInteractive(t, "2\n3\nn\n")
	if strings.Contains(stderr, "Release channel") {
		t.Fatalf("expected no Release channel prompt, got stderr=%q", stderr)
	}
	if !strings.Contains(stdout, "Release 1.0.2 (channel stable,") {
		t.Fatalf("expected Release 1.0.2 with inferred stable channel, got stdout=%q", stdout)
	}
}

func TestSkillCLIAndGuidesNoWriteFlag(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	if err := os.MkdirAll(filepath.Join(home, ".claude"), 0o755); err != nil {
		t.Fatal(err)
	}

	// mercury skill install --json installs to ~/.agents/skills/mercury and ~/.claude/skills/mercury.
	var stdout, stderr bytes.Buffer
	app := &App{Stdout: &stdout, Stderr: &stderr, InstancesDir: t.TempDir()}
	cmd := NewRootCmd(app)
	cmd.SetArgs([]string{"skill", "install", "--json"})
	if err := cmd.Execute(); err != nil {
		t.Fatalf("mercury skill install failed: %v stderr=%q", err, stderr.String())
	}
	if !strings.Contains(stdout.String(), `"status": "installed"`) {
		t.Fatalf("expected installed status in JSON output, got %s", stdout.String())
	}
	if _, err := os.Stat(filepath.Join(home, ".agents", "skills", "mercury", "SKILL.md")); err != nil {
		t.Fatalf("expected SKILL.md in ~/.agents/skills/mercury: %v", err)
	}
	if _, err := os.Stat(filepath.Join(home, ".claude", "skills", "mercury", "SKILL.md")); err != nil {
		t.Fatalf("expected SKILL.md in ~/.claude/skills/mercury: %v", err)
	}

	// mercury skill list shows installed targets.
	stdout.Reset()
	stderr.Reset()
	cmd = NewRootCmd(&App{Stdout: &stdout, Stderr: &stderr, InstancesDir: t.TempDir()})
	cmd.SetArgs([]string{"skill", "list"})
	if err := cmd.Execute(); err != nil {
		t.Fatalf("mercury skill list failed: %v", err)
	}
	if !strings.Contains(stdout.String(), "installed") {
		t.Fatalf("expected installed in skill list output, got %q", stdout.String())
	}

	// mercury skill show cpp prints C++ reference offline.
	stdout.Reset()
	cmd = NewRootCmd(&App{Stdout: &stdout, Stderr: &stderr, InstancesDir: t.TempDir()})
	cmd.SetArgs([]string{"skill", "show", "cpp"})
	if err := cmd.Execute(); err != nil {
		t.Fatalf("mercury skill show cpp failed: %v", err)
	}
	if !strings.Contains(stdout.String(), "MERCURY_SCRIPT") {
		t.Fatalf("expected C++ reference content, got %q", stdout.String())
	}

	// mercury skill uninstall removes installed directories.
	stdout.Reset()
	cmd = NewRootCmd(&App{Stdout: &stdout, Stderr: &stderr, InstancesDir: t.TempDir()})
	cmd.SetArgs([]string{"skill", "uninstall"})
	if err := cmd.Execute(); err != nil {
		t.Fatalf("mercury skill uninstall failed: %v", err)
	}
	if _, err := os.Stat(filepath.Join(home, ".claude", "skills", "mercury")); !os.IsNotExist(err) {
		t.Fatalf("expected ~/.claude/skills/mercury to be removed")
	}

	// mercury editor guides --write . must no longer exist.
	stdout.Reset()
	stderr.Reset()
	cmd = NewRootCmd(&App{Stdout: &stdout, Stderr: &stderr, InstancesDir: t.TempDir()})
	cmd.SetArgs([]string{"editor", "guides", "--write", t.TempDir()})
	err := cmd.Execute()
	if err == nil || !strings.Contains(err.Error(), "unknown flag: --write") {
		t.Fatalf("expected unknown flag error for `guides --write`, got %v", err)
	}
}

func TestSafePNGNameAndTruncateRunes(t *testing.T) {
	cases := []struct {
		label    string
		fallback string
		want     string
	}{
		{"", "image_0", "image_0.png"},
		{".", "image_0", "image_0.png"},
		{"..", "image_0", "image_0.png"},
		{string(filepath.Separator), "image_0", "image_0.png"},
		{"../../etc/passwd", "image_0", "passwd.png"},
		{"../evil.png", "image_0", "evil.png"},
		{"viewport.PNG", "image_0", "viewport.PNG"},
		{"  sub/frame  ", "capture_1.png", "frame.png"},
		{"..", "capture_1.png", "capture_1.png"},
	}
	for _, tc := range cases {
		if got := safePNGName(tc.label, tc.fallback); got != tc.want {
			t.Errorf("safePNGName(%q, %q) = %q, want %q", tc.label, tc.fallback, got, tc.want)
		}
	}

	utf8Input := "日本語テスト文字列αβγδεζηθικ"
	trunc := truncateRunes(utf8Input, 8)
	if !utf8.ValidString(trunc) {
		t.Fatalf("truncateRunes produced invalid UTF-8: %q", trunc)
	}
	if len([]rune(trunc)) != 8 || !strings.HasSuffix(trunc, "...") {
		t.Fatalf("unexpected truncated output: %q", trunc)
	}
	if got := truncateRunes("short", 10); got != "short" {
		t.Fatalf("truncateRunes modified short string: %q", got)
	}
}

type failingPlayAndBuildHost struct{}

func (failingPlayAndBuildHost) Invoke(tool string, _ string, replyCh chan<- rpcserver.Reply) {
	switch tool {
	case "test_gameplay":
		replyCh <- rpcserver.Reply{
			OK:         true,
			ResultJSON: `{"passed":false,"total_assertions":2,"failed_assertions":1,"frames":10}`,
		}
	case "build_scripts":
		replyCh <- rpcserver.Reply{
			OK:         true,
			ResultJSON: `{"ok":false,"message":"compile failed"}`,
		}
	default:
		replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"unexpected"}`}
	}
}

func TestPlayTestAndBuildScriptsJSONFailureReturnsToolError(t *testing.T) {
	srv, err := rpcserver.Start(rpcserver.Config{
		Token:       "tok",
		PID:         uint32(os.Getpid()),
		ProjectName: "Test",
		ProjectRoot: t.TempDir(),
	}, failingPlayAndBuildHost{})
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:      os.Getpid(),
		Endpoint: srv.Endpoint(),
		Token:    "tok",
	})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	for _, args := range [][]string{
		{"editor", "play", "test", "--json"},
		{"editor", "build", "--json"},
	} {
		out, _, err := runCLI(t, instDir, args...)
		var toolErr *ToolError
		if !errors.As(err, &toolErr) || !toolErr.AlreadyJSON {
			t.Fatalf("%v: expected *ToolError with AlreadyJSON=true, got err=%v out=%q", args, err, out)
		}
		var decoded map[string]any
		if jerr := json.Unmarshal([]byte(out), &decoded); jerr != nil {
			t.Fatalf("%v: expected valid JSON on stdout, got %q (%v)", args, out, jerr)
		}
	}
}

type backgroundTestHost struct {
	release chan struct{}
}

func (h *backgroundTestHost) Invoke(tool string, _ string, replyCh chan<- rpcserver.Reply) {
	switch tool {
	case "build_scripts":
		go func() {
			<-h.release
			replyCh <- rpcserver.Reply{
				OK:         true,
				ResultJSON: `{"ok":true,"message":"Build succeeded"}`,
			}
		}()
	case "find_nodes":
		replyCh <- rpcserver.Reply{
			OK:         true,
			ResultJSON: `{"nodes":[],"truncated":false}`,
		}
	default:
		replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"ok":true}`}
	}
}

func TestBackgroundFlagAndJobsCommands(t *testing.T) {
	host := &backgroundTestHost{release: make(chan struct{})}
	srv, err := rpcserver.Start(rpcserver.Config{
		Token:       "tok",
		PID:         uint32(os.Getpid()),
		ProjectName: "Test",
		ProjectRoot: t.TempDir(),
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:      os.Getpid(),
		Endpoint: srv.Endpoint(),
		Token:    "tok",
	})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	// Start a long-running build in background mode.
	out, _, err := runCLI(t, instDir, "editor", "build", "--background", "--json")
	if err != nil {
		t.Fatalf("editor build --background: %v (out=%s)", err, out)
	}
	var started struct {
		JobID  string `json:"job_id"`
		Tool   string `json:"tool"`
		Status string `json:"status"`
	}
	if err := json.Unmarshal([]byte(out), &started); err != nil || started.JobID == "" || started.Tool != "build_scripts" {
		t.Fatalf("unexpected background build output: %q (err=%v)", out, err)
	}

	// jobs list shows it running.
	listOut, _, err := runCLI(t, instDir, "editor", "jobs", "list")
	if err != nil || !strings.Contains(listOut, started.JobID) || !strings.Contains(listOut, "running") {
		t.Fatalf("jobs list: out=%q err=%v", listOut, err)
	}

	// Release and collect with jobs wait.
	close(host.release)
	waitOut, _, err := runCLI(t, instDir, "editor", "jobs", "wait", started.JobID, "--max-secs", "5", "--json")
	if err != nil {
		t.Fatalf("jobs wait: %v (out=%s)", err, waitOut)
	}
	if !strings.Contains(waitOut, `"status": "done"`) || !strings.Contains(waitOut, `"Build succeeded"`) {
		t.Fatalf("unexpected jobs wait output: %s", waitOut)
	}

	// jobs get also returns it.
	getOut, _, err := runCLI(t, instDir, "editor", "jobs", "get", started.JobID)
	if err != nil || !strings.Contains(getOut, "done") {
		t.Fatalf("jobs get: out=%q err=%v", getOut, err)
	}

	// call --background works on non-long-running tools too.
	callOut, _, err := runCLI(t, instDir, "editor", "call", "--background", "find_nodes", "{}")
	if err != nil || !strings.Contains(callOut, "Started background job") {
		t.Fatalf("call --background: out=%q err=%v", callOut, err)
	}
}

func TestCheckpointCLICommands(t *testing.T) {
	var lastArgs string
	host := &mockFuncHost{
		fn: func(tool, args string, replyCh chan<- rpcserver.Reply) {
			lastArgs = args
			switch {
			case tool == "manage_checkpoints" && strings.Contains(args, `"create"`):
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"backend":"git","checkpoint":{"name":"1","ref":"refs/mercury/checkpoints/1","commit":"abcdef123456","date":"2026-12-14T18:00:00Z","message":"snap"}}`,
				}
			case tool == "manage_checkpoints" && strings.Contains(args, `"list"`):
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"backend":"git","supported":true,"checkpoints":[{"name":"1","ref":"refs/mercury/checkpoints/1","commit":"abcdef123456","date":"2026-12-14T18:00:00Z","message":"snap"}]}`,
				}
			case tool == "manage_checkpoints" && strings.Contains(args, `"restore"`):
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"backend":"git","restored":true,"ref":"1","reloaded_map":true}`,
				}
			default:
				replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"unexpected"}`}
			}
		},
	}
	srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{PID: os.Getpid(), Endpoint: srv.Endpoint(), Token: "tok"})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	out, _, err := runCLI(t, instDir, "editor", "checkpoint", "create", "--label", "snap")
	if err != nil || !strings.Contains(out, "Created checkpoint #1") {
		t.Fatalf("checkpoint create: out=%q err=%v", out, err)
	}

	listOut, _, err := runCLI(t, instDir, "editor", "checkpoint", "list")
	if err != nil || !strings.Contains(listOut, "abcdef12") {
		t.Fatalf("checkpoint list: out=%q err=%v", listOut, err)
	}

	// Non-interactive restore without --yes fails.
	if _, _, err := runCLI(t, instDir, "--non-interactive", "editor", "checkpoint", "restore", "1"); err == nil {
		t.Fatal("expected restore without --yes in non-interactive mode to fail")
	}

	restOut, _, err := runCLI(t, instDir, "--non-interactive", "editor", "checkpoint", "restore", "1", "--yes")
	if err != nil || !strings.Contains(restOut, "Restored checkpoint 1") || !strings.Contains(lastArgs, `"confirm":true`) {
		t.Fatalf("checkpoint restore --yes: out=%q args=%q err=%v", restOut, lastArgs, err)
	}
}

func TestCLIBatchCommand(t *testing.T) {
	pngBytes := []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a}
	host := &mockFuncHost{
		fn: func(tool, args string, replyCh chan<- rpcserver.Reply) {
			switch tool {
			case "apply_scene_operations":
				replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"nodes":[{"uid":99,"name":"Box"}]}`}
			case "capture_viewport":
				if !strings.Contains(args, `"uid":99`) {
					replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"missing uid 99"}`}
					return
				}
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"width":320,"height":180}`,
					Images:     []rpcserver.ImagePng{{Data: pngBytes, Label: "vp"}},
				}
			default:
				replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"ok":true}`}
			}
		},
	}
	srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{PID: os.Getpid(), Endpoint: srv.Endpoint(), Token: "tok"})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	batchFile := filepath.Join(t.TempDir(), "pipeline.json")
	spec := `{"steps":[{"id":"a","tool":"apply_scene_operations","args":{"operations":[{"op":"create","name":"Box"}]}},{"id":"b","tool":"capture_viewport","args":{"highlight":[{"uid":{"$from":"a.result.nodes.0.uid"}}]}}],"return_images":true}`
	if err := os.WriteFile(batchFile, []byte(spec), 0o644); err != nil {
		t.Fatal(err)
	}

	imgDir := filepath.Join(t.TempDir(), "imgs")
	out, _, err := runCLI(t, instDir, "editor", "batch", "@"+batchFile, "--output-dir", imgDir)
	if err != nil {
		t.Fatalf("editor batch failed: out=%q err=%v", out, err)
	}
	if !strings.Contains(out, "Batch succeeded (2 steps, 1 images)") {
		t.Fatalf("unexpected batch output: %q", out)
	}
	saved, err := os.ReadFile(filepath.Join(imgDir, "b_vp.png"))
	if err != nil || !bytes.Equal(saved, pngBytes) {
		t.Fatalf("expected saved PNG b_vp.png, err=%v len=%d", err, len(saved))
	}
}

func TestCLIMCPConfigureCommand(t *testing.T) {
	cfgPath := filepath.Join(t.TempDir(), "claude.json")
	out, _, err := runCLI(t, "", "mcp", "configure", "claude-code", "--config", cfgPath, "--tools=search", "--dry-run")
	if err != nil {
		t.Fatalf("mcp configure dry-run failed: out=%q err=%v", out, err)
	}
	if !strings.Contains(out, "[dry-run]") || !strings.Contains(out, `"--tools=search"`) {
		t.Fatalf("unexpected dry-run output: %q", out)
	}
	if _, err := os.Stat(cfgPath); err == nil {
		t.Fatal("dry-run should not create file")
	}

	out, _, err = runCLI(t, "", "mcp", "configure", "claude-code", "--config", cfgPath, "--tools=search")
	if err != nil || !strings.Contains(out, "Configured claude-code") {
		t.Fatalf("mcp configure write failed: out=%q err=%v", out, err)
	}
	if _, _, err := runCLI(t, "", "mcp", "configure", "claude-code", "--config", cfgPath); err == nil {
		t.Fatal("expected overwrite refusal without --force")
	}
}

func TestCLIExamplesSearchAndShow(t *testing.T) {
	out, _, err := runCLI(t, "", "examples", "search", "CharacterController jump", "--json")
	if err != nil {
		t.Fatalf("examples search failed: out=%q err=%v", out, err)
	}
	var payload struct {
		Count int `json:"count"`
		Hits  []struct {
			ID      string `json:"id"`
			Example string `json:"example"`
		} `json:"hits"`
	}
	if err := json.Unmarshal([]byte(out), &payload); err != nil {
		t.Fatalf("unmarshal examples search output: %v\n%s", err, out)
	}
	if payload.Count == 0 || len(payload.Hits) == 0 {
		t.Fatalf("expected hits, got %+v", payload)
	}
	showOut, _, err := runCLI(t, "", "examples", "show", payload.Hits[0].ID)
	if err != nil || !strings.Contains(showOut, payload.Hits[0].ID) {
		t.Fatalf("examples show failed: out=%q err=%v", showOut, err)
	}
}

func TestCLIFeedbackLifecycleAndTelemetryInteraction(t *testing.T) {
	feedback.ResetRateLimitState()
	cfgHome := t.TempDir()
	t.Setenv("XDG_CONFIG_HOME", cfgHome)
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	telemetry.ResetConsentCache()
	defer telemetry.ResetConsentCache()

	var hits int
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		hits++
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()
	dsn := strings.Replace(srv.URL, "http://", "http://pub@", 1) + "/77"
	t.Setenv("MERCURY_SENTRY_DSN", dsn)

	// 1. `telemetry on` leaves agent feedback OFF.
	if _, _, err := runCLI(t, "", "telemetry", "on"); err != nil {
		t.Fatalf("telemetry on: %v", err)
	}
	if telemetry.AgentFeedbackAllowed("") {
		t.Fatal("telemetry on must leave agent feedback off")
	}

	// 2. `feedback send` when off exits 0 with {"sent": false, "reason": "agent_feedback_off"}.
	offOut, _, err := runCLI(t, "", "feedback", "send", "--category", "bug", "--summary", "test off", "--json")
	if err != nil {
		t.Fatalf("feedback send when off should exit 0, got err=%v", err)
	}
	if !strings.Contains(offOut, `"sent": false`) || !strings.Contains(offOut, `"agent_feedback_off"`) {
		t.Fatalf("unexpected off response: %s", offOut)
	}
	if hits != 0 {
		t.Fatalf("expected 0 server hits when off, got %d", hits)
	}

	// 3. `feedback send --dry-run` works when off and does not upload.
	dryOut, _, err := runCLI(t, "", "feedback", "send", "--category", "idea", "--summary", "dry run check", "--dry-run", "--json")
	if err != nil || !strings.Contains(dryOut, `"dry_run": true`) || hits != 0 {
		t.Fatalf("dry-run failed: out=%q hits=%d err=%v", dryOut, hits, err)
	}

	// 4. `mercury mcp configure` hints about `mercury feedback on` when off.
	mcpCfg := filepath.Join(t.TempDir(), "claude.json")
	mcpOut, _, err := runCLI(t, "", "mcp", "configure", "claude-code", "--config", mcpCfg)
	if err != nil || !strings.Contains(mcpOut, "mercury feedback on") {
		t.Fatalf("expected feedback hint from mcp configure, got out=%q err=%v", mcpOut, err)
	}

	// 5. `feedback on` refuses without an interactive terminal.
	if _, _, err := runCLI(t, "", "feedback", "on"); err == nil {
		t.Fatal("expected feedback on without terminal to fail")
	}
	if _, _, err := runCLI(t, "", "--non-interactive", "feedback", "on"); err == nil {
		t.Fatal("expected feedback on with --non-interactive to fail")
	}

	// 6. `feedback on` succeeds in interactive mode and preserves existing telemetry prefs.
	onOut, _, err := runCLIWithInput(t, "", "", true, "feedback", "on")
	if err != nil || !strings.Contains(onOut, "Agent feedback enabled") {
		t.Fatalf("interactive feedback on failed: out=%q err=%v", onOut, err)
	}
	if !telemetry.AgentFeedbackAllowed("") {
		t.Fatal("expected AgentFeedbackAllowed=true after feedback on")
	}

	// `telemetry on` and `telemetry set` must preserve AgentFeedback=true.
	if _, _, err := runCLI(t, "", "telemetry", "set", "crashes", "off"); err != nil {
		t.Fatalf("telemetry set: %v", err)
	}
	if !telemetry.AgentFeedbackAllowed("") {
		t.Fatal("telemetry set must preserve AgentFeedback=true")
	}
	if _, _, err := runCLI(t, "", "telemetry", "on"); err != nil {
		t.Fatalf("telemetry on: %v", err)
	}
	if !telemetry.AgentFeedbackAllowed("") {
		t.Fatal("telemetry on must preserve AgentFeedback=true")
	}

	// 7. Send a real report via CLI and verify `feedback list` shows it.
	sendOut, _, err := runCLI(t, "", "feedback", "send", "--category", "missing_capability", "--summary", "Need terrain brush tool", "--tool", "mcp__mercury__apply_scene_operations", "--outcome", "blocked", "--json")
	if err != nil || !strings.Contains(sendOut, `"sent": true`) || hits != 1 {
		t.Fatalf("feedback send failed: out=%q hits=%d err=%v", sendOut, hits, err)
	}
	listOut, _, err := runCLI(t, "", "feedback", "list")
	if err != nil || !strings.Contains(listOut, "Need terrain brush tool") || !strings.Contains(listOut, "tool=apply_scene_operations") {
		t.Fatalf("feedback list failed: out=%q err=%v", listOut, err)
	}
	statusText, _, err := runCLI(t, "", "feedback", "status")
	if err != nil || !strings.Contains(statusText, "Recent reports:") || !strings.Contains(statusText, "Need terrain brush tool") {
		t.Fatalf("feedback status text missing recent summary: out=%q err=%v", statusText, err)
	}
	statusJSON, _, err := runCLI(t, "", "feedback", "status", "--json")
	if err != nil || !strings.Contains(statusJSON, `"recent_reports"`) || !strings.Contains(statusJSON, "Need terrain brush tool") {
		t.Fatalf("feedback status --json missing recent_reports: out=%q err=%v", statusJSON, err)
	}

	// 8. `telemetry off` turns agent feedback off too.
	if _, _, err := runCLI(t, "", "telemetry", "off"); err != nil {
		t.Fatalf("telemetry off: %v", err)
	}
	if telemetry.AgentFeedbackAllowed("") {
		t.Fatal("telemetry off must turn agent feedback off")
	}
}

type cliTestSentryTransport struct {
	mu     sync.Mutex
	events []*sentry.Event
}

func (t *cliTestSentryTransport) Configure(sentry.ClientOptions)        {}
func (t *cliTestSentryTransport) Flush(time.Duration) bool              { return true }
func (t *cliTestSentryTransport) FlushWithContext(context.Context) bool { return true }
func (t *cliTestSentryTransport) Close()                                {}
func (t *cliTestSentryTransport) SendEvent(ev *sentry.Event) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.events = append(t.events, ev)
}

type traceCapturingHost struct {
	mu          sync.Mutex
	sentryTrace string
	baggage     string
}

func (h *traceCapturingHost) Invoke(tool, args string, replyCh chan<- rpcserver.Reply) {
	h.InvokeContext(context.Background(), tool, args, replyCh)
}

func (h *traceCapturingHost) InvokeContext(ctx context.Context, _ string, _ string, replyCh chan<- rpcserver.Reply) {
	if md, ok := metadata.FromIncomingContext(ctx); ok {
		h.mu.Lock()
		if vals := md.Get("sentry-trace"); len(vals) > 0 {
			h.sentryTrace = vals[0]
		}
		if vals := md.Get("baggage"); len(vals) > 0 {
			h.baggage = vals[0]
		}
		h.mu.Unlock()
	}
	replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"pong":true,"editor_version":"1.0.5"}`}
}

func TestOnCommandStartContextPropagatesGRPCTraceHeaders(t *testing.T) {
	defer telemetry.Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", telemetry.DefaultSentryDSN)

	tr := &cliTestSentryTransport{}
	ok, err := telemetry.Init(telemetry.Options{
		DSN:               telemetry.DefaultSentryDSN,
		Preferences:       telemetry.AllEnabled(),
		PreferencesLoaded: true,
		ConsentLoaded:     true,
		TracesSampleRate:  1.0,
		Transport:         tr,
	})
	if err != nil || !ok {
		t.Fatalf("telemetry.Init failed: ok=%v err=%v", ok, err)
	}

	host := &traceCapturingHost{}
	srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:      os.Getpid(),
		Endpoint: srv.Endpoint(),
		Token:    "tok",
	})
	if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	var stdout, stderr bytes.Buffer
	var finishTx func(error)
	app := &App{
		Stdout:       &stdout,
		Stderr:       &stderr,
		InstancesDir: instDir,
		OnCommandStartContext: func(ctx context.Context, commandPath string) context.Context {
			var txCtx context.Context
			txCtx, finishTx = telemetry.StartCommandTransaction(ctx, commandPath)
			return txCtx
		},
	}
	cmd := NewRootCmd(app)
	cmd.SetArgs([]string{"editor", "ping"})
	if _, err := cmd.ExecuteContextC(context.Background()); err != nil {
		t.Fatalf("editor ping failed: %v", err)
	}
	if finishTx != nil {
		finishTx(nil)
	}
	telemetry.Flush(time.Second)

	host.mu.Lock()
	st, bg := host.sentryTrace, host.baggage
	host.mu.Unlock()
	if st == "" || bg == "" {
		t.Fatalf("expected CLI -> Editor gRPC metadata to include sentry-trace and baggage, got sentry-trace=%q baggage=%q", st, bg)
	}
}

type mockFuncHost struct {
	fn func(tool, args string, replyCh chan<- rpcserver.Reply)
}

func (m *mockFuncHost) Invoke(tool, args string, replyCh chan<- rpcserver.Reply) {
	m.fn(tool, args, replyCh)
}

func TestEditorConsoleAcceptsNumericAndBoolDropped(t *testing.T) {
	cases := []struct {
		name        string
		resultJSON  string
		wantSummary string
		wantDropped any
	}{
		{
			name:        "numeric zero",
			resultJSON:  `{"entries":[{"seq":1,"level":"info","source":"editor","text":"ready"}],"next_cursor":2,"truncated":false,"dropped":0}`,
			wantSummary: "next_cursor=2 truncated=false dropped=0",
			wantDropped: float64(0),
		},
		{
			name:        "numeric positive",
			resultJSON:  `{"entries":[{"seq":10,"level":"warning","source":"game","text":"evicted"}],"next_cursor":11,"truncated":true,"dropped":7}`,
			wantSummary: "next_cursor=11 truncated=true dropped=7",
			wantDropped: float64(7),
		},
		{
			name:        "legacy bool false",
			resultJSON:  `{"entries":[],"next_cursor":1,"truncated":false,"dropped":false}`,
			wantSummary: "next_cursor=1 truncated=false dropped=0",
			wantDropped: false,
		},
		{
			name:        "legacy bool true",
			resultJSON:  `{"entries":[],"next_cursor":5,"truncated":false,"dropped":true}`,
			wantSummary: "next_cursor=5 truncated=false dropped=1",
			wantDropped: true,
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			host := &mockFuncHost{
				fn: func(tool, _ string, replyCh chan<- rpcserver.Reply) {
					if tool == "read_console" {
						replyCh <- rpcserver.Reply{OK: true, ResultJSON: tc.resultJSON}
						return
					}
					replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"unexpected tool"}`}
				},
			}
			srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
			if err != nil {
				t.Fatal(err)
			}
			defer srv.Stop()

			instDir := t.TempDir()
			instBytes, _ := json.Marshal(discovery.Instance{
				PID:      os.Getpid(),
				Endpoint: srv.Endpoint(),
				Token:    "tok",
			})
			if err := os.WriteFile(filepath.Join(instDir, "editor.json"), instBytes, 0o600); err != nil {
				t.Fatal(err)
			}

			textOut, _, err := runCLI(t, instDir, "editor", "console")
			if err != nil {
				t.Fatalf("editor console (text) failed: %v", err)
			}
			if !strings.Contains(textOut, tc.wantSummary) {
				t.Fatalf("expected summary %q in %q", tc.wantSummary, textOut)
			}

			jsonOut, _, err := runCLI(t, instDir, "editor", "console", "--json")
			if err != nil {
				t.Fatalf("editor console --json failed: %v", err)
			}
			var decoded map[string]any
			if err := json.Unmarshal([]byte(jsonOut), &decoded); err != nil {
				t.Fatalf("invalid JSON output %q: %v", jsonOut, err)
			}
			if decoded["dropped"] != tc.wantDropped {
				t.Fatalf("expected JSON dropped=%v (%T), got %v (%T)", tc.wantDropped, tc.wantDropped, decoded["dropped"], decoded["dropped"])
			}
		})
	}
}
