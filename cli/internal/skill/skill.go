// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package skill embeds the Mercury Engine Agent Skill (SKILL.md + references/)
// and installs, inspects, or removes it globally for coding agents.
package skill

import (
	"bytes"
	"embed"
	"fmt"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"
)

//go:embed all:assets
var embeddedFS embed.FS

// SkillName is the directory name installed under each agent's skills root.
const SkillName = "mercury"

// AgentSpec describes a coding agent's global skill directory under $HOME.
type AgentSpec struct {
	ID          string `json:"id"`
	DisplayName string `json:"display_name"`
	// HomeSubdir is the agent's root directory relative to $HOME (e.g. ".claude").
	// Used to detect whether the agent is present on the machine.
	HomeSubdir string `json:"home_subdir"`
	// SkillsSubdir is the skills directory relative to $HOME (e.g. ".claude/skills").
	SkillsSubdir string `json:"skills_subdir"`
	// AlwaysInstall marks universal hubs (such as ~/.agents/skills) that should
	// always be populated during auto-detection.
	AlwaysInstall bool `json:"always_install,omitempty"`
}

// KnownAgents lists the supported global agent skill locations in display order.
var KnownAgents = []AgentSpec{
	{
		ID:            "agents",
		DisplayName:   "Agent Skills (universal)",
		HomeSubdir:    ".agents",
		SkillsSubdir:  filepath.Join(".agents", "skills"),
		AlwaysInstall: true,
	},
	{
		ID:           "claude",
		DisplayName:  "Claude Code",
		HomeSubdir:   ".claude",
		SkillsSubdir: filepath.Join(".claude", "skills"),
	},
	{
		ID:           "codex",
		DisplayName:  "OpenAI Codex",
		HomeSubdir:   ".codex",
		SkillsSubdir: filepath.Join(".codex", "skills"),
	},
	{
		ID:           "gemini",
		DisplayName:  "Gemini CLI / Antigravity",
		HomeSubdir:   ".gemini",
		SkillsSubdir: filepath.Join(".gemini", "skills"),
	},
	{
		ID:           "cursor",
		DisplayName:  "Cursor",
		HomeSubdir:   ".cursor",
		SkillsSubdir: filepath.Join(".cursor", "skills"),
	},
}

// TargetResult records the outcome of installing or removing one target directory.
type TargetResult struct {
	Agent  string   `json:"agent"`
	Path   string   `json:"path"`
	Status string   `json:"status"` // "installed", "planned", "removed", "not_found"
	Files  []string `json:"files,omitempty"`
}

// Report summarizes an Install or Uninstall invocation.
type Report struct {
	Skill   string         `json:"skill"`
	DryRun  bool           `json:"dry_run,omitempty"`
	Targets []TargetResult `json:"targets"`
}

// TargetStatus describes whether the Mercury skill is installed at one global target.
type TargetStatus struct {
	Agent     string `json:"agent"`
	Name      string `json:"display_name"`
	Path      string `json:"path"`
	Detected  bool   `json:"agent_detected"`
	Installed bool   `json:"installed"`
	UpToDate  bool   `json:"up_to_date"`
}

// Options configures Install and Uninstall.
type Options struct {
	HomeDir string   // defaults to os.UserHomeDir()
	Agents  []string // empty or ["auto"] auto-detects; ["all"] targets all known agents
	Dir     string   // custom target directory (overrides Agents)
	DryRun  bool
}

// ListFiles returns all embedded skill file paths relative to the skill root
// (using forward slashes, sorted lexicographically).
func ListFiles() ([]string, error) {
	var files []string
	err := fs.WalkDir(embeddedFS, "assets", func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if d.IsDir() {
			return nil
		}
		rel := strings.TrimPrefix(p, "assets/")
		files = append(files, rel)
		return nil
	})
	if err != nil {
		return nil, err
	}
	sort.Strings(files)
	return files, nil
}

// ReadFile returns the bytes of an embedded skill file.
// Accepts exact relative paths ("SKILL.md", "references/cpp.md") as well as
// convenient shorthands ("", "skill", "cpp", "cli", "formats").
func ReadFile(name string) (string, []byte, error) {
	canonical := resolveDocName(name)
	data, err := embeddedFS.ReadFile(path.Join("assets", canonical))
	if err != nil {
		avail, _ := ListFiles()
		return "", nil, fmt.Errorf("unknown skill document %q (available: %s)", name, strings.Join(avail, ", "))
	}
	return canonical, data, nil
}

func resolveDocName(name string) string {
	trimmed := strings.TrimSpace(name)
	switch strings.ToLower(trimmed) {
	case "", "skill", "skill.md":
		return "SKILL.md"
	case "cpp", "cpp.md":
		return "references/cpp.md"
	case "cli", "cli.md":
		return "references/cli.md"
	case "formats", "formats.md":
		return "references/formats.md"
	default:
		return strings.TrimPrefix(filepath.ToSlash(trimmed), "/")
	}
}

func resolveHome(homeDir string) (string, error) {
	if homeDir != "" {
		return homeDir, nil
	}
	h, err := os.UserHomeDir()
	if err != nil {
		return "", fmt.Errorf("cannot determine home directory: %w", err)
	}
	return h, nil
}

func findAgent(id string) (AgentSpec, bool) {
	lower := strings.ToLower(strings.TrimSpace(id))
	for _, a := range KnownAgents {
		if a.ID == lower {
			return a, true
		}
	}
	return AgentSpec{}, false
}

func knownAgentIDs() string {
	ids := make([]string, len(KnownAgents))
	for i, a := range KnownAgents {
		ids[i] = a.ID
	}
	return strings.Join(ids, ", ")
}

type resolvedTarget struct {
	agent string
	path  string
}

func resolveTargets(opts Options, forUninstall bool) ([]resolvedTarget, error) {
	if opts.Dir != "" {
		abs, err := filepath.Abs(opts.Dir)
		if err != nil {
			return nil, err
		}
		return []resolvedTarget{{agent: "custom", path: abs}}, nil
	}

	home, err := resolveHome(opts.HomeDir)
	if err != nil {
		return nil, err
	}

	// Flatten comma-separated agent flags.
	var requested []string
	for _, raw := range opts.Agents {
		for _, part := range strings.Split(raw, ",") {
			if s := strings.TrimSpace(strings.ToLower(part)); s != "" {
				requested = append(requested, s)
			}
		}
	}

	if len(requested) == 0 || (len(requested) == 1 && requested[0] == "auto") {
		var out []resolvedTarget
		for _, a := range KnownAgents {
			targetPath := filepath.Join(home, a.SkillsSubdir, SkillName)
			if forUninstall {
				if dirExists(targetPath) {
					out = append(out, resolvedTarget{agent: a.ID, path: targetPath})
				}
				continue
			}
			if a.AlwaysInstall || dirExists(filepath.Join(home, a.HomeSubdir)) {
				out = append(out, resolvedTarget{agent: a.ID, path: targetPath})
			}
		}
		return out, nil
	}

	for _, r := range requested {
		if r == "all" {
			out := make([]resolvedTarget, 0, len(KnownAgents))
			for _, a := range KnownAgents {
				out = append(out, resolvedTarget{
					agent: a.ID,
					path:  filepath.Join(home, a.SkillsSubdir, SkillName),
				})
			}
			return out, nil
		}
	}

	seen := map[string]bool{}
	var out []resolvedTarget
	for _, r := range requested {
		a, ok := findAgent(r)
		if !ok {
			return nil, fmt.Errorf("unknown agent %q (expected auto, all, or one of: %s)", r, knownAgentIDs())
		}
		if seen[a.ID] {
			continue
		}
		seen[a.ID] = true
		out = append(out, resolvedTarget{
			agent: a.ID,
			path:  filepath.Join(home, a.SkillsSubdir, SkillName),
		})
	}
	return out, nil
}

// Install writes the embedded Mercury Agent Skill into each resolved target directory.
func Install(opts Options) (Report, error) {
	targets, err := resolveTargets(opts, false)
	if err != nil {
		return Report{}, err
	}
	files, err := ListFiles()
	if err != nil {
		return Report{}, err
	}

	rep := Report{
		Skill:  SkillName,
		DryRun: opts.DryRun,
	}

	for _, t := range targets {
		tr := TargetResult{
			Agent: t.agent,
			Path:  t.path,
			Files: append([]string(nil), files...),
		}
		if opts.DryRun {
			tr.Status = "planned"
			rep.Targets = append(rep.Targets, tr)
			continue
		}

		if err := installIntoDir(t.path, files); err != nil {
			return rep, fmt.Errorf("install skill into %s: %w", t.path, err)
		}
		tr.Status = "installed"
		rep.Targets = append(rep.Targets, tr)
	}

	return rep, nil
}

func installIntoDir(destDir string, files []string) error {
	// Clean stale files in references/ so renamed or removed docs don't linger.
	refsDir := filepath.Join(destDir, "references")
	if err := os.RemoveAll(refsDir); err != nil {
		return err
	}
	if err := os.MkdirAll(destDir, 0o755); err != nil {
		return err
	}

	for _, rel := range files {
		data, err := embeddedFS.ReadFile(path.Join("assets", rel))
		if err != nil {
			return err
		}
		outPath := filepath.Join(destDir, filepath.FromSlash(rel))
		if err := os.MkdirAll(filepath.Dir(outPath), 0o755); err != nil {
			return err
		}
		if err := os.WriteFile(outPath, data, 0o644); err != nil {
			return err
		}
	}
	return nil
}

// Uninstall removes the Mercury skill directory from each resolved target.
func Uninstall(opts Options) (Report, error) {
	targets, err := resolveTargets(opts, true)
	if err != nil {
		return Report{}, err
	}

	rep := Report{
		Skill:  SkillName,
		DryRun: opts.DryRun,
	}
	for _, t := range targets {
		tr := TargetResult{
			Agent: t.agent,
			Path:  t.path,
		}
		if !dirExists(t.path) {
			tr.Status = "not_found"
			rep.Targets = append(rep.Targets, tr)
			continue
		}
		if opts.DryRun {
			tr.Status = "planned"
			rep.Targets = append(rep.Targets, tr)
			continue
		}
		if err := os.RemoveAll(t.path); err != nil {
			return rep, fmt.Errorf("remove skill at %s: %w", t.path, err)
		}
		tr.Status = "removed"
		rep.Targets = append(rep.Targets, tr)
	}
	return rep, nil
}

// Status reports detection and install state for every known global agent location.
func Status(homeDir string) ([]TargetStatus, error) {
	home, err := resolveHome(homeDir)
	if err != nil {
		return nil, err
	}
	files, err := ListFiles()
	if err != nil {
		return nil, err
	}

	out := make([]TargetStatus, 0, len(KnownAgents))
	for _, a := range KnownAgents {
		targetPath := filepath.Join(home, a.SkillsSubdir, SkillName)
		installed := fileExists(filepath.Join(targetPath, "SKILL.md"))
		upToDate := false
		if installed {
			upToDate = matchesEmbedded(targetPath, files)
		}
		out = append(out, TargetStatus{
			Agent:     a.ID,
			Name:      a.DisplayName,
			Path:      targetPath,
			Detected:  a.AlwaysInstall || dirExists(filepath.Join(home, a.HomeSubdir)),
			Installed: installed,
			UpToDate:  upToDate,
		})
	}
	return out, nil
}

func matchesEmbedded(destDir string, files []string) bool {
	for _, rel := range files {
		want, err := embeddedFS.ReadFile(path.Join("assets", rel))
		if err != nil {
			return false
		}
		got, err := os.ReadFile(filepath.Join(destDir, filepath.FromSlash(rel)))
		if err != nil || !bytes.Equal(got, want) {
			return false
		}
	}
	return true
}

func dirExists(p string) bool {
	info, err := os.Stat(p)
	return err == nil && info.IsDir()
}

func fileExists(p string) bool {
	info, err := os.Stat(p)
	return err == nil && !info.IsDir()
}
