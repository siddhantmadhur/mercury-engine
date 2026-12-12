// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package skill

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestEmbeddedSkillFrontmatterAndFiles(t *testing.T) {
	files, err := ListFiles()
	if err != nil {
		t.Fatalf("ListFiles: %v", err)
	}
	if len(files) < 4 {
		t.Fatalf("expected SKILL.md plus references, got %v", files)
	}

	name, data, err := ReadFile("SKILL.md")
	if err != nil {
		t.Fatalf("ReadFile(SKILL.md): %v", err)
	}
	if name != "SKILL.md" {
		t.Fatalf("expected SKILL.md, got %q", name)
	}
	text := string(data)
	if !strings.HasPrefix(text, "---\nname: mercury\ndescription: ") {
		t.Fatalf("SKILL.md missing expected YAML frontmatter header")
	}

	for _, alias := range []string{"", "skill", "cpp", "cli", "formats"} {
		if _, content, err := ReadFile(alias); err != nil || len(content) == 0 {
			t.Fatalf("ReadFile(%q) failed: err=%v len=%d", alias, err, len(content))
		}
	}
	if _, _, err := ReadFile("does-not-exist"); err == nil {
		t.Fatalf("expected error for unknown skill document")
	}
}

func TestInstallAutoDetectsAgentsAndAlwaysInstallsUniversalHub(t *testing.T) {
	home := t.TempDir()
	if err := os.MkdirAll(filepath.Join(home, ".claude"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(home, ".gemini"), 0o755); err != nil {
		t.Fatal(err)
	}

	rep, err := Install(Options{HomeDir: home})
	if err != nil {
		t.Fatalf("Install: %v", err)
	}
	if len(rep.Targets) != 3 {
		t.Fatalf("expected 3 targets (agents, claude, gemini), got %+v", rep.Targets)
	}

	for _, target := range rep.Targets {
		if target.Status != "installed" {
			t.Fatalf("expected status installed, got %+v", target)
		}
		if !fileExists(filepath.Join(target.Path, "SKILL.md")) {
			t.Fatalf("missing SKILL.md in %s", target.Path)
		}
		if !fileExists(filepath.Join(target.Path, "references", "cpp.md")) {
			t.Fatalf("missing references/cpp.md in %s", target.Path)
		}
	}

	// Cursor and Codex directories did not exist, so they should not be created.
	if dirExists(filepath.Join(home, ".cursor")) {
		t.Fatalf("should not create .cursor when undetected")
	}
	if dirExists(filepath.Join(home, ".codex")) {
		t.Fatalf("should not create .codex when undetected")
	}

	statuses, err := Status(home)
	if err != nil {
		t.Fatalf("Status: %v", err)
	}
	byID := map[string]TargetStatus{}
	for _, s := range statuses {
		byID[s.Agent] = s
	}
	if !byID["agents"].Installed || !byID["agents"].UpToDate {
		t.Fatalf("expected agents target installed & up to date: %+v", byID["agents"])
	}
	if !byID["claude"].Installed || !byID["claude"].UpToDate {
		t.Fatalf("expected claude target installed & up to date: %+v", byID["claude"])
	}
	if byID["cursor"].Installed {
		t.Fatalf("expected cursor target not installed: %+v", byID["cursor"])
	}

	// Modifying SKILL.md should mark target as out-of-date.
	if err := os.WriteFile(filepath.Join(home, ".claude", "skills", "mercury", "SKILL.md"), []byte("stale"), 0o644); err != nil {
		t.Fatal(err)
	}
	statuses, err = Status(home)
	if err != nil {
		t.Fatalf("Status after edit: %v", err)
	}
	for _, s := range statuses {
		if s.Agent == "claude" && (!s.Installed || s.UpToDate) {
			t.Fatalf("expected claude installed=true up_to_date=false, got %+v", s)
		}
	}
}

func TestInstallAllAgentsDryRunCustomDirAndUninstall(t *testing.T) {
	home := t.TempDir()

	// Dry-run should not write anything.
	dryRep, err := Install(Options{HomeDir: home, Agents: []string{"all"}, DryRun: true})
	if err != nil {
		t.Fatalf("Install dry-run: %v", err)
	}
	if len(dryRep.Targets) != len(KnownAgents) {
		t.Fatalf("expected %d targets, got %d", len(KnownAgents), len(dryRep.Targets))
	}
	for _, tr := range dryRep.Targets {
		if tr.Status != "planned" {
			t.Fatalf("expected planned, got %+v", tr)
		}
		if dirExists(tr.Path) {
			t.Fatalf("dry-run should not create %s", tr.Path)
		}
	}

	// Explicit comma-separated agents.
	rep, err := Install(Options{HomeDir: home, Agents: []string{"claude,codex"}})
	if err != nil {
		t.Fatalf("Install explicit: %v", err)
	}
	if len(rep.Targets) != 2 {
		t.Fatalf("expected 2 targets, got %+v", rep.Targets)
	}

	// Sibling skill in ~/.claude/skills/other must survive Uninstall.
	sibling := filepath.Join(home, ".claude", "skills", "other")
	if err := os.MkdirAll(sibling, 0o755); err != nil {
		t.Fatal(err)
	}

	unRep, err := Uninstall(Options{HomeDir: home})
	if err != nil {
		t.Fatalf("Uninstall: %v", err)
	}
	if len(unRep.Targets) != 2 {
		t.Fatalf("expected 2 removed targets, got %+v", unRep.Targets)
	}
	if !dirExists(sibling) {
		t.Fatalf("sibling skill directory should not be touched")
	}

	// Custom --dir install.
	customDir := filepath.Join(t.TempDir(), "custom-mercury")
	customRep, err := Install(Options{Dir: customDir})
	if err != nil {
		t.Fatalf("Install custom dir: %v", err)
	}
	if len(customRep.Targets) != 1 || customRep.Targets[0].Agent != "custom" {
		t.Fatalf("unexpected custom report: %+v", customRep)
	}
	if !fileExists(filepath.Join(customDir, "SKILL.md")) {
		t.Fatalf("missing SKILL.md in custom dir")
	}

	// Unknown agent should return error.
	if _, err := Install(Options{HomeDir: home, Agents: []string{"unknown"}}); err == nil {
		t.Fatalf("expected error for unknown agent")
	}
}

func TestEmbeddedSkillMatchesRepoSkillsDir(t *testing.T) {
	// Walk up to find repo root skills/mercury if running inside a source checkout.
	repoSkillDir := filepath.Join("..", "..", "..", "skills", "mercury")
	if !dirExists(repoSkillDir) {
		t.Skip("repo skills/mercury directory not present")
	}
	files, err := ListFiles()
	if err != nil {
		t.Fatalf("ListFiles: %v", err)
	}
	for _, rel := range files {
		_, embedded, err := ReadFile(rel)
		if err != nil {
			t.Fatalf("ReadFile(%q): %v", rel, err)
		}
		onDisk, err := os.ReadFile(filepath.Join(repoSkillDir, filepath.FromSlash(rel)))
		if err != nil {
			t.Fatalf("missing %s in skills/mercury/: %v", rel, err)
		}
		if !bytes.Equal(embedded, onDisk) {
			t.Fatalf("cli/internal/skill/assets/%s differs from skills/mercury/%s", rel, rel)
		}
	}
}
