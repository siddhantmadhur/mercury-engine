// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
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
	var stdout, stderr bytes.Buffer
	app := &App{
		Stdout:       &stdout,
		Stderr:       &stderr,
		Stdin:        strings.NewReader(""),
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
	if err != nil {
		t.Fatalf("doctor --json failed: %v", err)
	}
	var doc map[string]any
	if err := json.Unmarshal([]byte(out), &doc); err != nil || doc["checks"] == nil {
		t.Fatalf("invalid doctor JSON: %q (%v)", out, err)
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
	out, _, err := runCLI(t, instDir, "editors")
	if err != nil || !strings.Contains(out, "TestProj") {
		t.Fatalf("editors: out=%q err=%v", out, err)
	}

	// Ping (human + json).
	out, _, err = runCLI(t, instDir, "ping")
	if err != nil || !strings.Contains(out, "1.0.0-test") {
		t.Fatalf("ping: out=%q err=%v", out, err)
	}
	out, _, err = runCLI(t, instDir, "ping", "--json")
	if err != nil || !strings.Contains(out, `"pong": true`) {
		t.Fatalf("ping --json: out=%q err=%v", out, err)
	}

	// State (human).
	out, _, err = runCLI(t, instDir, "state")
	if err != nil || !strings.Contains(out, "TestProj") {
		t.Fatalf("state: out=%q err=%v", out, err)
	}

	// Capture saves PNG bytes directly.
	pngOut := filepath.Join(t.TempDir(), "shot.png")
	out, _, err = runCLI(t, instDir, "capture", "--output", pngOut, "--offscreen")
	if err != nil || !strings.Contains(out, pngOut) {
		t.Fatalf("capture: out=%q err=%v", out, err)
	}
	data, err := os.ReadFile(pngOut)
	if err != nil || len(data) != 4 {
		t.Fatalf("captured PNG mismatch: len=%d err=%v", len(data), err)
	}

	// Scene create builds apply_scene_operations payload.
	out, _, err = runCLI(t, instDir, "scene", "create", "Crate", "--pos", "1,2,3")
	if err != nil || !strings.Contains(out, "Root/Crate") {
		t.Fatalf("scene create: out=%q err=%v", out, err)
	}
	if host.lastTool != "apply_scene_operations" || !strings.Contains(host.lastArgs, `"Crate"`) {
		t.Fatalf("unexpected apply call: tool=%s args=%s", host.lastTool, host.lastArgs)
	}

	// Resources list & read.
	out, _, err = runCLI(t, instDir, "resources", "list")
	if err != nil || !strings.Contains(out, "mercury://project/structure") {
		t.Fatalf("resources list: out=%q err=%v", out, err)
	}
	out, _, err = runCLI(t, instDir, "project", "structure")
	if err != nil || !strings.Contains(out, `"total": 3`) {
		t.Fatalf("project structure: out=%q err=%v", out, err)
	}
}
