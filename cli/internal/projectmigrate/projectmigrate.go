// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package projectmigrate implements multi-version folder structure migrations
// for Mercury game projects, matching mercury/project/project_migration.cc.
package projectmigrate

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
	"unicode"

	"git.smadhur.dev/mercury/cli/internal/projectbuild"
)

const (
	LegacyLayoutVersion = 1
	LatestLayoutVersion = 2
)

// FolderMoveRule renames a project-relative directory.
type FolderMoveRule struct {
	FromRel string
	ToRel   string
}

// PrefixRule rewrites a res:// or relative path prefix.
type PrefixRule struct {
	FromPrefix string
	ToPrefix   string
}

// Step describes one version increment (e.g. v1 -> v2).
type Step struct {
	FromVersion        int
	ToVersion          int
	Title              string
	Description        string
	FolderMoves        []FolderMoveRule
	ResPrefixRewrites  []PrefixRule
	CppIncludeRewrites []PrefixRule
}

var registeredSteps = []Step{
	{
		FromVersion: 1,
		ToVersion:   2,
		Title:       "v1 -> v2: Capitalized Unreal/Source 2 project structure",
		Description: "Moves code into Source/ (with Source/Generated/) and Extensions/, game content into Content/{Maps, Assets, Interface, Input, Animations, Prefabs}, and tests into Tests/.",
		FolderMoves: []FolderMoveRule{
			{FromRel: "src", ToRel: "Source"},
			{FromRel: "Source/generated", ToRel: "Source/Generated"},
			{FromRel: "system", ToRel: "Extensions"},
			{FromRel: "maps", ToRel: "Content/Maps"},
			{FromRel: "assets", ToRel: "Content/Assets"},
			{FromRel: "ui", ToRel: "Content/Interface"},
			{FromRel: "input", ToRel: "Content/Input"},
			{FromRel: "animations", ToRel: "Content/Animations"},
			{FromRel: "prefabs", ToRel: "Content/Prefabs"},
			{FromRel: "tests", ToRel: "Tests"},
		},
		ResPrefixRewrites: []PrefixRule{
			{FromPrefix: "src/generated", ToPrefix: "Source/Generated"},
			{FromPrefix: "src", ToPrefix: "Source"},
			{FromPrefix: "system", ToPrefix: "Extensions"},
			{FromPrefix: "maps", ToPrefix: "Content/Maps"},
			{FromPrefix: "assets", ToPrefix: "Content/Assets"},
			{FromPrefix: "ui", ToPrefix: "Content/Interface"},
			{FromPrefix: "input", ToPrefix: "Content/Input"},
			{FromPrefix: "animations", ToPrefix: "Content/Animations"},
			{FromPrefix: "prefabs", ToPrefix: "Content/Prefabs"},
			{FromPrefix: "tests", ToPrefix: "Tests"},
		},
		CppIncludeRewrites: []PrefixRule{
			{FromPrefix: "generated/", ToPrefix: "Generated/"},
		},
	},
}

// GetSteps returns the ordered migration chain from fromVersion to toVersion.
func GetSteps(fromVersion, toVersion int) []Step {
	if fromVersion < LegacyLayoutVersion || toVersion > LatestLayoutVersion || fromVersion >= toVersion {
		return nil
	}
	var chain []Step
	cur := fromVersion
	for cur < toVersion {
		var best *Step
		for i := range registeredSteps {
			s := &registeredSteps[i]
			if s.FromVersion == cur && s.ToVersion <= toVersion {
				if best == nil || s.ToVersion > best.ToVersion {
					best = s
				}
			}
		}
		if best == nil {
			return nil
		}
		chain = append(chain, *best)
		cur = best.ToVersion
	}
	return chain
}

// Options controls Plan and Apply.
type Options struct {
	TargetVersion     int
	RewriteCppSources bool
	CreateBackup      bool
	BackupDir         string
}

// PlannedFolderMove describes a directory rename in a migration plan.
type PlannedFolderMove struct {
	FromRel  string `json:"from"`
	ToRel    string `json:"to"`
	CaseOnly bool   `json:"case_only,omitempty"`
}

// PlannedFileRewrite describes a file whose references will be updated.
type PlannedFileRewrite struct {
	PathBefore       string   `json:"path_before"`
	PathAfter        string   `json:"path_after"`
	ReplacementCount int      `json:"replacement_count"`
	IsCppSource      bool     `json:"is_cpp_source,omitempty"`
	SampleChanges    []string `json:"sample_changes,omitempty"`
}

// Plan holds a dry-run preview of a project migration.
type Plan struct {
	MprojFile    string               `json:"mproj_file"`
	ProjectRoot  string               `json:"project_root"`
	FromVersion  int                  `json:"from_version"`
	ToVersion    int                  `json:"to_version"`
	Steps        []string             `json:"steps,omitempty"`
	FolderMoves  []PlannedFolderMove  `json:"folder_moves,omitempty"`
	FileRewrites []PlannedFileRewrite `json:"file_rewrites,omitempty"`
	Conflicts    []string             `json:"conflicts,omitempty"`
	Warnings     []string             `json:"warnings,omitempty"`
}

func (p Plan) AlreadyUpToDate() bool {
	return len(p.Conflicts) == 0 && p.FromVersion > 0 && p.FromVersion >= p.ToVersion
}

func (p Plan) CanApply() bool {
	return len(p.Conflicts) == 0 && p.FromVersion > 0 && p.FromVersion < p.ToVersion
}

// Result summarizes an executed migration.
type Result struct {
	OK                bool     `json:"ok"`
	RolledBack        bool     `json:"rolled_back,omitempty"`
	ProjectRoot       string   `json:"project_root"`
	MprojFile         string   `json:"mproj_file"`
	FromVersion       int      `json:"from_version"`
	ToVersion         int      `json:"to_version"`
	FoldersMoved      int      `json:"folders_moved"`
	FilesRewritten    int      `json:"files_rewritten"`
	ReferencesUpdated int      `json:"references_updated"`
	BackupPath        string   `json:"backup_path,omitempty"`
	Warnings          []string `json:"warnings,omitempty"`
	Error             string   `json:"error,omitempty"`
}

func matchesPathPrefix(path, prefix string) bool {
	if prefix == "" || !strings.HasPrefix(path, prefix) {
		return false
	}
	return len(path) == len(prefix) || path[len(prefix)] == '/'
}

func replacePathPrefix(path, from, to string) string {
	if !matchesPathPrefix(path, from) {
		return path
	}
	return to + path[len(from):]
}

func rewriteRelPath(rel string, steps []Step) string {
	cur := rel
	for _, s := range steps {
		var best *PrefixRule
		for i := range s.ResPrefixRewrites {
			r := &s.ResPrefixRewrites[i]
			if matchesPathPrefix(cur, r.FromPrefix) {
				if best == nil || len(r.FromPrefix) > len(best.FromPrefix) {
					best = r
				}
			}
		}
		if best != nil {
			cur = replacePathPrefix(cur, best.FromPrefix, best.ToPrefix)
		}
	}
	return cur
}

func rewriteResPath(res string, steps []Step) string {
	const prefix = "res://"
	if !strings.HasPrefix(res, prefix) {
		return res
	}
	rel := res[len(prefix):]
	next := rewriteRelPath(rel, steps)
	if next == rel {
		return res
	}
	return prefix + next
}

func mapBackToDisk(rel string, moves []PlannedFolderMove) string {
	cur := rel
	for i := len(moves) - 1; i >= 0; i-- {
		if matchesPathPrefix(cur, moves[i].ToRel) {
			cur = replacePathPrefix(cur, moves[i].ToRel, moves[i].FromRel)
		}
	}
	return cur
}

func mapForwardAfterMoves(rel string, moves []PlannedFolderMove) string {
	cur := rel
	for _, m := range moves {
		if matchesPathPrefix(cur, m.FromRel) {
			cur = replacePathPrefix(cur, m.FromRel, m.ToRel)
		}
	}
	return cur
}

func exactPathExists(root, rel string) (exists bool, isSymlink bool, isDir bool) {
	cur := root
	parts := strings.Split(filepath.ToSlash(rel), "/")
	for _, part := range parts {
		if part == "" || part == "." {
			continue
		}
		entries, err := os.ReadDir(cur)
		if err != nil {
			return false, false, false
		}
		found := false
		for _, e := range entries {
			if e.Name() == part {
				found = true
				full := filepath.Join(cur, part)
				st, serr := os.Lstat(full)
				if serr != nil {
					return false, false, false
				}
				isSymlink = st.Mode()&os.ModeSymlink != 0
				isDir = st.IsDir()
				if isSymlink {
					return true, true, isDir
				}
				cur = full
				break
			}
		}
		if !found {
			return false, false, false
		}
	}
	return true, isSymlink, isDir
}

func isMtextExt(ext string) bool {
	switch ext {
	case ".mproj", ".mmap", ".mprefab", ".masset", ".manim", ".minput", ".mimport":
		return true
	}
	return false
}

func isUiExt(ext string) bool {
	return ext == ".uxml" || ext == ".uss"
}

func isCppExt(ext string) bool {
	switch ext {
	case ".cc", ".cpp", ".cxx", ".c", ".h", ".hh", ".hpp":
		return true
	}
	return false
}

func isSkippedDir(name string) bool {
	return strings.HasPrefix(name, ".") || name == "Builds" || name == "build" || name == "target" || strings.HasPrefix(name, "cmake-build")
}

type rewriteOutcome struct {
	changed bool
	count   int
	content string
	samples []string
}

func addSample(samples *[]string, before, after string) {
	if len(*samples) < 5 {
		*samples = append(*samples, before+" -> "+after)
	}
}

func rewriteResLiterals(text string, requireQuotes bool, steps []Step) rewriteOutcome {
	const prefix = "res://"
	var out rewriteOutcome
	var b strings.Builder
	b.Grow(len(text))
	pos := 0
	for pos < len(text) {
		idx := strings.Index(text[pos:], prefix)
		if idx < 0 {
			b.WriteString(text[pos:])
			break
		}
		hit := pos + idx
		end := hit + len(prefix)
		for end < len(text) {
			c := text[end]
			if c == '"' || c == '\'' || c == '\n' || c == '\r' || c == '\\' || c == '<' || c == '>' || c == '*' || c == '?' {
				break
			}
			if !requireQuotes && (c == ')' || c == '(' || c == ';' || unicode.IsSpace(rune(c))) {
				break
			}
			end++
		}
		b.WriteString(text[pos:hit])
		token := text[hit:end]
		eligible := end > hit+len(prefix)
		if requireQuotes {
			eligible = eligible && hit > 0 && text[hit-1] == '"' && end < len(text) && text[end] == '"'
		}
		if eligible {
			next := rewriteResPath(token, steps)
			if next != token {
				addSample(&out.samples, token, next)
				out.count++
				out.changed = true
			}
			b.WriteString(next)
		} else {
			b.WriteString(token)
		}
		pos = end
	}
	if out.changed {
		out.content = b.String()
	} else {
		out.content = text
	}
	return out
}

func rewriteMprojContent(text string, fromVersion, targetVersion int, steps []Step) rewriteOutcome {
	out := rewriteResLiterals(text, true, steps)
	working := out.content

	// Update [build] include_dirs strings and [project.props] layout_version.
	lines := strings.Split(working, "\n")
	section := ""
	hasLayoutVersion := false
	projectPropsIdx := -1
	projectHeaderIdx := -1

	for i, line := range lines {
		trimmed := strings.TrimSpace(line)
		if strings.HasPrefix(trimmed, "[[") && strings.HasSuffix(trimmed, "]]") {
			section = strings.TrimSpace(trimmed[2 : len(trimmed)-2])
			continue
		}
		if strings.HasPrefix(trimmed, "[") && strings.HasSuffix(trimmed, "]") {
			section = strings.TrimSpace(trimmed[1 : len(trimmed)-1])
			if section == "project.props" {
				projectPropsIdx = i
			} else if section == "project" {
				projectHeaderIdx = i
			}
			continue
		}
		if (section == "project" || section == "project.props") && strings.HasPrefix(trimmed, "layout_version") {
			if eq := strings.IndexByte(trimmed, '='); eq > 0 && strings.TrimSpace(trimmed[:eq]) == "layout_version" {
				hasLayoutVersion = true
				newLine := fmt.Sprintf("layout_version = %d", targetVersion)
				if trimmed != newLine {
					addSample(&out.samples, trimmed, newLine)
					lines[i] = newLine
					out.count++
					out.changed = true
				}
			}
		}
		if (section == "build" || section == "build.props") && strings.HasPrefix(trimmed, "include_dirs") {
			if eq := strings.IndexByte(line, '='); eq > 0 && strings.TrimSpace(line[:eq]) == "include_dirs" {
				// Rewrite quoted relative path strings on this line.
				var b strings.Builder
				inQuote := false
				start := 0
				lineChanged := false
				for j := 0; j < len(line); j++ {
					if line[j] == '"' && (j == 0 || line[j-1] != '\\') {
						if !inQuote {
							inQuote = true
							b.WriteString(line[start : j+1])
							start = j + 1
						} else {
							inQuote = false
							val := line[start:j]
							next := rewriteRelPath(val, steps)
							if next != val {
								addSample(&out.samples, val, next)
								out.count++
								out.changed = true
								lineChanged = true
							}
							b.WriteString(next)
							b.WriteByte('"')
							start = j + 1
						}
					}
				}
				if lineChanged {
					b.WriteString(line[start:])
					lines[i] = b.String()
				}
			}
		}
	}

	if !hasLayoutVersion && fromVersion != targetVersion {
		insertLine := fmt.Sprintf("layout_version = %d", targetVersion)
		if projectPropsIdx >= 0 {
			newLines := make([]string, 0, len(lines)+1)
			newLines = append(newLines, lines[:projectPropsIdx+1]...)
			newLines = append(newLines, insertLine)
			newLines = append(newLines, lines[projectPropsIdx+1:]...)
			lines = newLines
		} else if projectHeaderIdx >= 0 {
			newLines := make([]string, 0, len(lines)+2)
			newLines = append(newLines, lines[:projectHeaderIdx+1]...)
			newLines = append(newLines, "[project.props]", insertLine)
			newLines = append(newLines, lines[projectHeaderIdx+1:]...)
			lines = newLines
		}
		addSample(&out.samples, fmt.Sprintf("layout_version = %d", fromVersion), insertLine)
		out.count++
		out.changed = true
	}

	if out.changed {
		out.content = strings.Join(lines, "\n")
	}
	return out
}

func rewriteCppContent(text string, steps []Step) rewriteOutcome {
	out := rewriteResLiterals(text, true, steps)
	lines := strings.Split(out.content, "\n")
	for i, line := range lines {
		trimmed := strings.TrimLeft(line, " \t")
		if !strings.HasPrefix(trimmed, "#") {
			continue
		}
		rest := strings.TrimLeft(trimmed[1:], " \t")
		if !strings.HasPrefix(rest, "include") {
			continue
		}
		afterInc := strings.TrimLeft(rest[len("include"):], " \t")
		if len(afterInc) < 3 || (afterInc[0] != '"' && afterInc[0] != '<') {
			continue
		}
		open := afterInc[0]
		closeCh := byte('"')
		if open == '<' {
			closeCh = '>'
		}
		endIdx := strings.IndexByte(afterInc[1:], closeCh)
		if endIdx < 0 {
			continue
		}
		incPath := afterInc[1 : 1+endIdx]
		updated := incPath
		for _, s := range steps {
			for _, r := range s.CppIncludeRewrites {
				if strings.HasPrefix(updated, r.FromPrefix) {
					updated = r.ToPrefix + updated[len(r.FromPrefix):]
					break
				}
			}
		}
		if updated != incPath {
			oldToken := string(open) + incPath + string(closeCh)
			newToken := string(open) + updated + string(closeCh)
			addSample(&out.samples, "#include "+oldToken, "#include "+newToken)
			lines[i] = strings.Replace(line, oldToken, newToken, 1)
			out.count++
			out.changed = true
		}
	}
	if out.changed {
		out.content = strings.Join(lines, "\n")
	}
	return out
}

// PlanProject inspects a project without modifying disk and returns a migration plan.
func PlanProject(projectInput string, opts Options) (Plan, error) {
	if opts.TargetVersion == 0 {
		opts.TargetVersion = LatestLayoutVersion
	}
	mproj, err := projectbuild.ResolveProjectFile(projectInput)
	if err != nil {
		return Plan{}, err
	}
	cfg, err := projectbuild.ParseProjectFile(mproj)
	if err != nil {
		return Plan{}, err
	}
	plan := Plan{
		MprojFile:   cfg.File,
		ProjectRoot: cfg.Root,
		FromVersion: cfg.LayoutVersion,
		ToVersion:   opts.TargetVersion,
	}
	if opts.TargetVersion < LegacyLayoutVersion || opts.TargetVersion > LatestLayoutVersion {
		plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("unsupported target layout version %d", opts.TargetVersion))
		return plan, nil
	}
	if plan.FromVersion >= opts.TargetVersion {
		return plan, nil
	}

	steps := GetSteps(plan.FromVersion, opts.TargetVersion)
	if len(steps) == 0 {
		plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("no migration path from v%d to v%d", plan.FromVersion, opts.TargetVersion))
		return plan, nil
	}
	for _, s := range steps {
		plan.Steps = append(plan.Steps, s.Title)
	}

	root := plan.ProjectRoot
	for _, s := range steps {
		for _, rule := range s.FolderMoves {
			srcOnDisk := mapBackToDisk(rule.FromRel, plan.FolderMoves)
			exists, isSym, isDir := exactPathExists(root, srcOnDisk)
			if !exists {
				continue
			}
			if isSym {
				plan.Conflicts = append(plan.Conflicts, "refusing to migrate symlink: "+srcOnDisk)
				continue
			}
			if !isDir {
				plan.Conflicts = append(plan.Conflicts, "expected folder but found file: "+srcOnDisk)
				continue
			}

			dstOnDisk := mapBackToDisk(rule.ToRel, plan.FolderMoves)
			srcAbs := filepath.Join(root, filepath.FromSlash(srcOnDisk))
			dstAbs := filepath.Join(root, filepath.FromSlash(dstOnDisk))
			caseOnly := false
			if dstSt, err := os.Lstat(dstAbs); err == nil {
				if dstSt.Mode()&os.ModeSymlink != 0 {
					plan.Conflicts = append(plan.Conflicts, "destination is a symlink: "+rule.ToRel)
					continue
				}
				srcSt, serr := os.Lstat(srcAbs)
				if serr == nil && os.SameFile(srcSt, dstSt) {
					caseOnly = true
				} else {
					plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("destination %q already exists (cannot move %q)", rule.ToRel, rule.FromRel))
					continue
				}
			}

			plan.FolderMoves = append(plan.FolderMoves, PlannedFolderMove{
				FromRel:  rule.FromRel,
				ToRel:    rule.ToRel,
				CaseOnly: caseOnly,
			})
		}
	}

	// Scan candidate files.
	var candidates []string
	_ = filepath.WalkDir(root, func(path string, d os.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		if path == root {
			return nil
		}
		if d.Type()&os.ModeSymlink != 0 {
			if d.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}
		if d.IsDir() {
			if isSkippedDir(d.Name()) {
				return filepath.SkipDir
			}
			return nil
		}
		ext := strings.ToLower(filepath.Ext(d.Name()))
		if isMtextExt(ext) || isUiExt(ext) || isCppExt(ext) {
			candidates = append(candidates, path)
		}
		return nil
	})
	sort.Strings(candidates)

	for _, file := range candidates {
		relBefore, err := filepath.Rel(root, file)
		if err != nil {
			continue
		}
		relBefore = filepath.ToSlash(relBefore)
		relAfter := mapForwardAfterMoves(relBefore, plan.FolderMoves)
		ext := strings.ToLower(filepath.Ext(file))
		data, err := os.ReadFile(file)
		if err != nil {
			continue
		}
		text := string(data)

		var rw rewriteOutcome
		isCpp := false
		switch {
		case file == plan.MprojFile:
			rw = rewriteMprojContent(text, plan.FromVersion, opts.TargetVersion, steps)
		case isMtextExt(ext):
			rw = rewriteResLiterals(text, true, steps)
		case isUiExt(ext):
			rw = rewriteResLiterals(text, false, steps)
		case isCppExt(ext):
			isCpp = true
			rw = rewriteCppContent(text, steps)
		}
		if !rw.changed {
			continue
		}
		if isCpp && !opts.RewriteCppSources {
			sample := "res://..."
			if len(rw.samples) > 0 {
				sample = rw.samples[0]
			}
			plan.Warnings = append(plan.Warnings, fmt.Sprintf("%s has %d reference(s) to update manually (e.g. %s)", relAfter, rw.count, sample))
			continue
		}
		plan.FileRewrites = append(plan.FileRewrites, PlannedFileRewrite{
			PathBefore:       relBefore,
			PathAfter:        relAfter,
			ReplacementCount: rw.count,
			IsCppSource:      isCpp,
			SampleChanges:    rw.samples,
		})
	}

	return plan, nil
}

func renameSafe(src, dst string, caseOnly bool) error {
	if !caseOnly {
		return os.Rename(src, dst)
	}
	tmp := filepath.Join(filepath.Dir(src), filepath.Base(src)+".__mercury_migrate_tmp__")
	for i := 1; ; i++ {
		if _, err := os.Lstat(tmp); errors.Is(err, os.ErrNotExist) {
			break
		}
		tmp = filepath.Join(filepath.Dir(src), fmt.Sprintf("%s.__mercury_migrate_tmp_%d__", filepath.Base(src), i))
	}
	if err := os.Rename(src, tmp); err != nil {
		return err
	}
	if err := os.Rename(tmp, dst); err != nil {
		_ = os.Rename(tmp, src)
		return err
	}
	return nil
}

func copyFile(src, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.Create(dst)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		_ = out.Close()
		return err
	}
	return out.Close()
}

func createBackup(root, backupDir string) error {
	if _, err := os.Lstat(backupDir); err == nil {
		return fmt.Errorf("backup destination already exists: %s", backupDir)
	}
	if err := os.MkdirAll(backupDir, 0o755); err != nil {
		return err
	}
	return filepath.WalkDir(root, func(path string, d os.DirEntry, err error) error {
		if err != nil || path == root {
			return err
		}
		if d.Type()&os.ModeSymlink != 0 {
			if d.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}
		rel, err := filepath.Rel(root, path)
		if err != nil {
			return err
		}
		if d.IsDir() {
			if isSkippedDir(d.Name()) {
				return filepath.SkipDir
			}
			return os.MkdirAll(filepath.Join(backupDir, rel), 0o755)
		}
		if d.Name() == "compile_commands.json" || d.Name() == ".clangd" {
			return nil
		}
		return copyFile(path, filepath.Join(backupDir, rel))
	})
}

func removeIfRealDir(dir string) {
	st, err := os.Lstat(dir)
	if err == nil && st.IsDir() && st.Mode()&os.ModeSymlink == 0 {
		_ = os.RemoveAll(dir)
	}
}

// ApplyProject executes a planned migration with optional backup and rollback on error.
func ApplyProject(projectInput string, opts Options) (Result, error) {
	if opts.TargetVersion == 0 {
		opts.TargetVersion = LatestLayoutVersion
	}
	plan, err := PlanProject(projectInput, opts)
	if err != nil {
		return Result{}, err
	}
	res := Result{
		ProjectRoot: plan.ProjectRoot,
		MprojFile:   plan.MprojFile,
		FromVersion: plan.FromVersion,
		ToVersion:   plan.ToVersion,
		Warnings:    plan.Warnings,
	}
	if plan.AlreadyUpToDate() {
		res.OK = true
		return res, nil
	}
	if !plan.CanApply() {
		res.Error = strings.Join(plan.Conflicts, "; ")
		return res, errors.New(res.Error)
	}

	steps := GetSteps(plan.FromVersion, plan.ToVersion)
	root := plan.ProjectRoot

	if opts.CreateBackup {
		backupDir := opts.BackupDir
		if backupDir == "" {
			ts := time.Now().Format("20060102-150405")
			backupDir = filepath.Join(root, ".mercury", "backups",
				fmt.Sprintf("layout-v%d-to-v%d-%s", plan.FromVersion, plan.ToVersion, ts))
			for i := 1; ; i++ {
				if _, serr := os.Lstat(backupDir); errors.Is(serr, os.ErrNotExist) {
					break
				}
				backupDir = filepath.Join(root, ".mercury", "backups",
					fmt.Sprintf("layout-v%d-to-v%d-%s-%d", plan.FromVersion, plan.ToVersion, ts, i))
			}
		}
		if err := createBackup(root, backupDir); err != nil {
			res.Error = "backup failed: " + err.Error()
			return res, errors.New(res.Error)
		}
		res.BackupPath = backupDir
	}

	type pendingWrite struct {
		relAfter string
		orig     []byte
		next     []byte
		count    int
	}
	var writes []pendingWrite
	for _, rwItem := range plan.FileRewrites {
		beforeAbs := filepath.Join(root, filepath.FromSlash(rwItem.PathBefore))
		orig, err := os.ReadFile(beforeAbs)
		if err != nil {
			res.Error = err.Error()
			return res, err
		}
		ext := strings.ToLower(filepath.Ext(beforeAbs))
		var rw rewriteOutcome
		switch {
		case beforeAbs == plan.MprojFile:
			rw = rewriteMprojContent(string(orig), plan.FromVersion, plan.ToVersion, steps)
		case isMtextExt(ext):
			rw = rewriteResLiterals(string(orig), true, steps)
		case isUiExt(ext):
			rw = rewriteResLiterals(string(orig), false, steps)
		case isCppExt(ext):
			rw = rewriteCppContent(string(orig), steps)
		}
		if rw.changed {
			writes = append(writes, pendingWrite{
				relAfter: rwItem.PathAfter,
				orig:     orig,
				next:     []byte(rw.content),
				count:    rw.count,
			})
		}
	}

	var createdDirs []string
	var executedMoves []PlannedFolderMove
	var written []pendingWrite
	rollback := func() {
		res.RolledBack = true
		for i := len(written) - 1; i >= 0; i-- {
			_ = os.WriteFile(filepath.Join(root, filepath.FromSlash(written[i].relAfter)), written[i].orig, 0o644)
		}
		for i := len(executedMoves) - 1; i >= 0; i-- {
			m := executedMoves[i]
			_ = renameSafe(
				filepath.Join(root, filepath.FromSlash(m.ToRel)),
				filepath.Join(root, filepath.FromSlash(m.FromRel)),
				m.CaseOnly,
			)
		}
		for i := len(createdDirs) - 1; i >= 0; i-- {
			_ = os.Remove(createdDirs[i])
		}
	}

	for _, m := range plan.FolderMoves {
		src := filepath.Join(root, filepath.FromSlash(m.FromRel))
		dst := filepath.Join(root, filepath.FromSlash(m.ToRel))
		dstParent := filepath.Dir(dst)
		if dstParent != root {
			var toMake []string
			for cur := dstParent; cur != root && cur != filepath.Dir(cur); cur = filepath.Dir(cur) {
				if _, err := os.Lstat(cur); errors.Is(err, os.ErrNotExist) {
					toMake = append(toMake, cur)
				} else {
					break
				}
			}
			for i := len(toMake) - 1; i >= 0; i-- {
				if err := os.Mkdir(toMake[i], 0o755); err != nil {
					res.Error = err.Error()
					rollback()
					return res, err
				}
				createdDirs = append(createdDirs, toMake[i])
			}
		}
		if err := renameSafe(src, dst, m.CaseOnly); err != nil {
			res.Error = err.Error()
			rollback()
			return res, err
		}
		executedMoves = append(executedMoves, m)
	}

	for _, w := range writes {
		target := filepath.Join(root, filepath.FromSlash(w.relAfter))
		if err := os.WriteFile(target, w.next, 0o644); err != nil {
			res.Error = err.Error()
			rollback()
			return res, err
		}
		written = append(written, w)
		res.ReferencesUpdated += w.count
	}

	removeIfRealDir(filepath.Join(root, ".mercury", "cmake"))
	removeIfRealDir(filepath.Join(root, ".mercury", "build"))
	removeIfRealDir(filepath.Join(root, ".mercury", "systems"))

	res.OK = true
	res.FoldersMoved = len(executedMoves)
	res.FilesRewritten = len(written)
	return res, nil
}

// ParseLayoutVersion reads layout_version from an .mproj file (defaults to 1).
func ParseLayoutVersion(mprojPath string) (int, error) {
	cfg, err := projectbuild.ParseProjectFile(mprojPath)
	if err != nil {
		return 0, err
	}
	if cfg.LayoutVersion < 1 {
		return LegacyLayoutVersion, nil
	}
	return cfg.LayoutVersion, nil
}
