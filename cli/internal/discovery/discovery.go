// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package discovery locates running Mercury Editor instances via their
// per-process descriptor files and resolves which editor a CLI invocation
// should target.
package discovery

import (
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/url"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Instance describes one running Mercury Editor gRPC endpoint written to
// <ConfigDir>/instances/<pid>.json.
type Instance struct {
	PID           int    `json:"pid"`
	Endpoint      string `json:"endpoint"`
	Token         string `json:"token"`
	ProjectName   string `json:"project_name"`
	ProjectRoot   string `json:"project_root"`
	EditorVersion string `json:"editor_version"`
	ReadOnly      bool   `json:"read_only"`
	StartedAt     string `json:"started_at"`
}

// TargetOptions holds explicit CLI or environment targeting overrides.
type TargetOptions struct {
	Endpoint string
	Token    string
	PID      int
	Project  string
}

// ConfigDir returns the Mercury configuration directory, matching
// EditorSettings::ConfigDir() in C++.
func ConfigDir() (string, error) {
	if runtime.GOOS == "windows" {
		if appData := os.Getenv("APPDATA"); appData != "" {
			return filepath.Join(appData, "Mercury"), nil
		}
	} else {
		if xdg := os.Getenv("XDG_CONFIG_HOME"); xdg != "" {
			return filepath.Join(xdg, "mercury"), nil
		}
		if home := os.Getenv("HOME"); home != "" {
			return filepath.Join(home, ".config", "mercury"), nil
		}
	}
	cwd, err := os.Getwd()
	if err != nil {
		return "", err
	}
	return filepath.Join(cwd, ".mercury-editor"), nil
}

// InstancesDir returns the directory storing per-editor instance descriptors.
func InstancesDir() (string, error) {
	cfg, err := ConfigDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(cfg, "instances"), nil
}

// IsProcessAlive reports whether a process with the given PID exists.
func IsProcessAlive(pid int) bool {
	return isProcessAlive(pid)
}

// ListLive reads all instance descriptors from InstancesDir, prunes stale
// descriptors whose PIDs are no longer alive, and returns the remaining ones
// sorted by PID.
func ListLive() ([]Instance, error) {
	dir, err := InstancesDir()
	if err != nil {
		return nil, err
	}
	return ListLiveInDir(dir)
}

// endpointReachable reports whether an instance's gRPC endpoint is reachable.
// Overridable in unit tests that register synthetic endpoints.
var endpointReachable = isLoopbackEndpointReachable

func isLoopbackEndpointReachable(endpoint string) bool {
	if endpoint == "" {
		return false
	}
	hostPort := endpoint
	if strings.Contains(endpoint, "://") {
		u, err := url.Parse(endpoint)
		if err != nil || u.Host == "" {
			return false
		}
		hostPort = u.Host
	}
	host, _, err := net.SplitHostPort(hostPort)
	if err != nil {
		return false
	}
	// Only probe local loopback endpoints; treat non-loopback endpoints as
	// reachable so discovery never stalls on remote networks.
	if host != "127.0.0.1" && host != "::1" && !strings.EqualFold(host, "localhost") {
		return true
	}
	conn, err := net.DialTimeout("tcp", hostPort, 150*time.Millisecond)
	if err != nil {
		return false
	}
	_ = conn.Close()
	return true
}

// ListLiveInDir is like ListLive but scans an explicit instances directory.
func ListLiveInDir(dir string) ([]Instance, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, nil
		}
		return nil, err
	}

	var live []Instance
	for _, entry := range entries {
		if entry.IsDir() || filepath.Ext(entry.Name()) != ".json" {
			continue
		}
		fullPath := filepath.Join(dir, entry.Name())
		data, err := os.ReadFile(fullPath)
		if err != nil {
			continue
		}
		var inst Instance
		if err := json.Unmarshal(data, &inst); err != nil || inst.PID <= 0 || inst.Endpoint == "" {
			continue
		}
		if !isProcessAlive(inst.PID) || !endpointReachable(inst.Endpoint) {
			_ = os.Remove(fullPath)
			continue
		}
		live = append(live, inst)
	}

	sort.Slice(live, func(i, j int) bool {
		return live[i].PID < live[j].PID
	})
	return live, nil
}

// Resolve picks the target running editor instance according to explicit flags,
// environment variables, working directory match, or sole-running fallback.
func Resolve(opts TargetOptions, cwd string) (Instance, error) {
	dir, err := InstancesDir()
	if err != nil {
		return Instance{}, err
	}
	return ResolveInDir(dir, opts, cwd)
}

// ResolveInDir is like Resolve against an explicit instances directory.
func ResolveInDir(dir string, opts TargetOptions, cwd string) (Instance, error) {
	if opts.Endpoint != "" {
		token := opts.Token
		if token == "" {
			token = os.Getenv("MERCURY_TOKEN")
		}
		return Instance{
			Endpoint: opts.Endpoint,
			Token:    token,
		}, nil
	}

	if opts.PID == 0 {
		if raw := os.Getenv("MERCURY_EDITOR_PID"); raw != "" {
			pid, err := strconv.Atoi(raw)
			if err != nil || pid <= 0 {
				return Instance{}, fmt.Errorf("invalid MERCURY_EDITOR_PID %q", raw)
			}
			opts.PID = pid
		}
	}
	if opts.Project == "" {
		opts.Project = os.Getenv("MERCURY_PROJECT")
	}

	live, err := ListLiveInDir(dir)
	if err != nil {
		return Instance{}, err
	}

	if opts.PID > 0 {
		for _, inst := range live {
			if inst.PID == opts.PID {
				return inst, nil
			}
		}
		return Instance{}, fmt.Errorf("no running Mercury Editor found with PID %d", opts.PID)
	}

	if opts.Project != "" {
		return resolveByProject(live, opts.Project)
	}

	if len(live) == 0 {
		return Instance{}, errors.New("no running Mercury Editor found (start Mercury Editor or pass --endpoint)")
	}

	if cwd != "" {
		if matched, ok := matchByCWD(live, cwd); ok {
			return matched, nil
		}
	}

	if len(live) == 1 {
		return live[0], nil
	}

	return Instance{}, formatAmbiguousError(live)
}

func resolveByProject(live []Instance, selector string) (Instance, error) {
	var matches []Instance
	canonSelector := canonicalPath(selector)
	for _, inst := range live {
		if inst.ProjectRoot != "" && canonicalPath(inst.ProjectRoot) == canonSelector {
			matches = append(matches, inst)
			continue
		}
		if inst.ProjectName != "" && strings.EqualFold(inst.ProjectName, selector) {
			matches = append(matches, inst)
		}
	}
	if len(matches) == 1 {
		return matches[0], nil
	}
	if len(matches) > 1 {
		if sameProjectRoot(matches) {
			return pickMostRecent(matches), nil
		}
		return Instance{}, fmt.Errorf("multiple running editors match project %q:\n%s\nSpecify --pid <pid> to choose one.",
			selector, formatInstancesList(matches))
	}
	return Instance{}, fmt.Errorf("no running Mercury Editor matches project %q", selector)
}

func matchByCWD(live []Instance, cwd string) (Instance, bool) {
	canonCWD := canonicalPath(cwd)
	bestLen := -1
	var best []Instance
	for _, inst := range live {
		if inst.ProjectRoot == "" {
			continue
		}
		root := canonicalPath(inst.ProjectRoot)
		if isSameOrSubdir(canonCWD, root) {
			if len(root) > bestLen {
				bestLen = len(root)
				best = []Instance{inst}
			} else if len(root) == bestLen {
				best = append(best, inst)
			}
		}
	}
	if len(best) == 1 {
		return best[0], true
	}
	if len(best) > 1 && sameProjectRoot(best) {
		return pickMostRecent(best), true
	}
	return Instance{}, false
}

func sameProjectRoot(list []Instance) bool {
	if len(list) == 0 || list[0].ProjectRoot == "" {
		return false
	}
	first := canonicalPath(list[0].ProjectRoot)
	for _, inst := range list[1:] {
		if inst.ProjectRoot == "" || canonicalPath(inst.ProjectRoot) != first {
			return false
		}
	}
	return true
}

func pickMostRecent(list []Instance) Instance {
	best := list[0]
	bestTime, bestHasTime := parseStartedAt(best.StartedAt)
	for _, inst := range list[1:] {
		curTime, curHasTime := parseStartedAt(inst.StartedAt)
		switch {
		case curHasTime && !bestHasTime:
			best, bestTime, bestHasTime = inst, curTime, true
		case curHasTime && bestHasTime && curTime.After(bestTime):
			best, bestTime, bestHasTime = inst, curTime, true
		case curHasTime == bestHasTime && (!curHasTime || curTime.Equal(bestTime)):
			if inst.PID > best.PID {
				best, bestTime, bestHasTime = inst, curTime, curHasTime
			}
		}
	}
	return best
}

func parseStartedAt(raw string) (time.Time, bool) {
	if raw == "" {
		return time.Time{}, false
	}
	if ts, err := time.Parse(time.RFC3339Nano, raw); err == nil {
		return ts, true
	}
	if ts, err := time.Parse(time.RFC3339, raw); err == nil {
		return ts, true
	}
	return time.Time{}, false
}

func isSameOrSubdir(path, root string) bool {
	if path == root {
		return true
	}
	rel, err := filepath.Rel(root, path)
	if err != nil {
		return false
	}
	return rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator))
}

func canonicalPath(p string) string {
	abs, err := filepath.Abs(p)
	if err == nil {
		p = abs
	}
	if resolved, err := filepath.EvalSymlinks(p); err == nil {
		p = resolved
	}
	return filepath.Clean(p)
}

func formatAmbiguousError(live []Instance) error {
	return fmt.Errorf("multiple Mercury Editors are running and none matches the current directory:\n%s\nPass --project <name|path> or --pid <pid> (or run `mercury editor list`).",
		formatInstancesList(live))
}

func formatInstancesList(list []Instance) string {
	var b strings.Builder
	for _, inst := range list {
		proj := inst.ProjectName
		if proj == "" {
			proj = "(launcher / no project)"
		}
		root := inst.ProjectRoot
		if root == "" {
			root = "-"
		}
		fmt.Fprintf(&b, "  PID %-7d  %-20s  %s  (%s)\n", inst.PID, proj, root, inst.Endpoint)
	}
	return strings.TrimRight(b.String(), "\n")
}
