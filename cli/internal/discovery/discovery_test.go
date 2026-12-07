// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package discovery

import (
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func writeInstance(t *testing.T, dir string, inst Instance) {
	t.Helper()
	data, err := json.Marshal(inst)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, string(rune('0'+inst.PID%10))+".json")
	if inst.PID > 0 {
		path = filepath.Join(dir, jsonName(inst.PID))
	}
	if err := os.WriteFile(path, data, 0o600); err != nil {
		t.Fatal(err)
	}
}

func jsonName(pid int) string {
	return filepath.Base(filepath.Clean(os.ExpandEnv(""))) + func(n int) string {
		// simple decimal formatter without extra imports
		if n == 0 {
			return "0"
		}
		var digits [20]byte
		i := len(digits)
		for n > 0 {
			i--
			digits[i] = byte('0' + n%10)
			n /= 10
		}
		return string(digits[i:])
	}(pid) + ".json"
}

func spawnAliveHelper(t *testing.T) int {
	t.Helper()
	cmd := exec.Command("sleep", "30")
	if err := cmd.Start(); err != nil {
		t.Fatalf("start helper process: %v", err)
	}
	t.Cleanup(func() {
		_ = cmd.Process.Kill()
		_, _ = cmd.Process.Wait()
	})
	return cmd.Process.Pid
}

func TestListLivePrunesDeadPIDs(t *testing.T) {
	dir := t.TempDir()
	alivePID := os.Getpid()
	deadPID := 9999999

	writeInstance(t, dir, Instance{
		PID:         alivePID,
		Endpoint:    "http://127.0.0.1:50001",
		Token:       "tok-alive",
		ProjectName: "Pong",
	})
	writeInstance(t, dir, Instance{
		PID:         deadPID,
		Endpoint:    "http://127.0.0.1:50002",
		Token:       "tok-dead",
		ProjectName: "Stale",
	})

	live, err := ListLiveInDir(dir)
	if err != nil {
		t.Fatalf("ListLiveInDir: %v", err)
	}
	if len(live) != 1 || live[0].PID != alivePID {
		t.Fatalf("expected only alive PID %d, got %+v", alivePID, live)
	}
	if _, err := os.Stat(filepath.Join(dir, jsonName(deadPID))); !os.IsNotExist(err) {
		t.Fatalf("expected stale descriptor for PID %d to be pruned", deadPID)
	}
}

func TestResolveTargets(t *testing.T) {
	dir := t.TempDir()
	projA := filepath.Join(t.TempDir(), "alpha")
	projB := filepath.Join(t.TempDir(), "beta")
	subA := filepath.Join(projA, "src", "nested")
	if err := os.MkdirAll(subA, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(projB, 0o755); err != nil {
		t.Fatal(err)
	}

	pidA := os.Getpid()
	pidB := spawnAliveHelper(t)

	writeInstance(t, dir, Instance{
		PID:         pidA,
		Endpoint:    "http://127.0.0.1:50011",
		Token:       "tok-a",
		ProjectName: "Alpha",
		ProjectRoot: projA,
	})
	writeInstance(t, dir, Instance{
		PID:         pidB,
		Endpoint:    "http://127.0.0.1:50012",
		Token:       "tok-b",
		ProjectName: "Beta",
		ProjectRoot: projB,
	})

	// Explicit endpoint wins immediately.
	got, err := ResolveInDir(dir, TargetOptions{Endpoint: "http://127.0.0.1:1234", Token: "manual"}, "")
	if err != nil || got.Endpoint != "http://127.0.0.1:1234" || got.Token != "manual" {
		t.Fatalf("explicit endpoint failed: got %+v, err=%v", got, err)
	}

	// CWD inside projA resolves automatically to Alpha.
	got, err = ResolveInDir(dir, TargetOptions{}, subA)
	if err != nil || got.PID != pidA {
		t.Fatalf("CWD resolution failed: got %+v, err=%v", got, err)
	}

	// Explicit --project by name (case-insensitive).
	got, err = ResolveInDir(dir, TargetOptions{Project: "beta"}, subA)
	if err != nil || got.PID != pidB {
		t.Fatalf("project name resolution failed: got %+v, err=%v", got, err)
	}

	// Explicit --project by path.
	got, err = ResolveInDir(dir, TargetOptions{Project: projB}, "")
	if err != nil || got.PID != pidB {
		t.Fatalf("project path resolution failed: got %+v, err=%v", got, err)
	}

	// Explicit --pid.
	got, err = ResolveInDir(dir, TargetOptions{PID: pidB}, "")
	if err != nil || got.PID != pidB {
		t.Fatalf("PID resolution failed: got %+v, err=%v", got, err)
	}

	// Unmatched CWD with 2 live editors returns ambiguous error listing both.
	_, err = ResolveInDir(dir, TargetOptions{}, t.TempDir())
	if err == nil || !strings.Contains(err.Error(), "Alpha") || !strings.Contains(err.Error(), "Beta") {
		t.Fatalf("expected ambiguous error listing Alpha and Beta, got: %v", err)
	}
}

func TestResolveSingleEditorFallbackAndNoEditors(t *testing.T) {
	dir := t.TempDir()
	if _, err := ResolveInDir(dir, TargetOptions{}, t.TempDir()); err == nil {
		t.Fatal("expected error when no editors are running")
	}

	pid := os.Getpid()
	writeInstance(t, dir, Instance{
		PID:         pid,
		Endpoint:    "http://127.0.0.1:50021",
		Token:       "tok-solo",
		ProjectName: "Solo",
		ProjectRoot: t.TempDir(),
	})

	// Unrelated CWD still succeeds when only 1 editor is running.
	got, err := ResolveInDir(dir, TargetOptions{}, t.TempDir())
	if err != nil || got.PID != pid {
		t.Fatalf("single-editor fallback failed: got %+v, err=%v", got, err)
	}
}
