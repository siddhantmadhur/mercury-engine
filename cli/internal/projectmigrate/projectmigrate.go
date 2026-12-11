// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package projectmigrate implements multi-version folder structure migrations
// for Mercury game projects, matching mercury/project/project_migration.cc.
package projectmigrate

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"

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
			{FromPrefix: "src/generated/", ToPrefix: "Source/Generated/"},
			{FromPrefix: "src/", ToPrefix: "Source/"},
			{FromPrefix: "system/", ToPrefix: "Extensions/"},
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
	return len(p.Conflicts) == 0 && p.FromVersion > 0 && p.FromVersion == p.ToVersion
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

type exactLookup struct {
	existsExact bool
	existsCI    bool
	isSymlink   bool
	isDir       bool
	actualName  string
}

func lookupEntryInParent(parent, name string) exactLookup {
	var res exactLookup
	entries, err := os.ReadDir(parent)
	if err != nil {
		return res
	}
	wantLower := strings.ToLower(name)
	for _, e := range entries {
		ename := e.Name()
		if ename == name {
			res.existsExact = true
			res.existsCI = true
			res.actualName = ename
			if st, serr := os.Lstat(filepath.Join(parent, ename)); serr == nil {
				res.isSymlink = st.Mode()&os.ModeSymlink != 0
				res.isDir = st.IsDir()
			}
			return res
		}
		if !res.existsCI && strings.ToLower(ename) == wantLower {
			res.existsCI = true
			res.actualName = ename
			if st, serr := os.Lstat(filepath.Join(parent, ename)); serr == nil {
				res.isSymlink = st.Mode()&os.ModeSymlink != 0
				res.isDir = st.IsDir()
			}
		}
	}
	return res
}

func exactPathExists(root, rel string) (exists bool, isSymlink bool, isDir bool) {
	cur := root
	parts := strings.Split(filepath.ToSlash(rel), "/")
	for _, part := range parts {
		if part == "" || part == "." {
			continue
		}
		lookup := lookupEntryInParent(cur, part)
		if !lookup.existsExact {
			return false, false, false
		}
		isSymlink = lookup.isSymlink
		isDir = lookup.isDir
		if isSymlink {
			return true, true, isDir
		}
		cur = filepath.Join(cur, part)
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

func stripTOMLComment(line string) string {
	inDouble := false
	inSingle := false
	escaped := false
	for i := 0; i < len(line); i++ {
		c := line[i]
		if inDouble {
			if escaped {
				escaped = false
				continue
			}
			if c == '\\' {
				escaped = true
			} else if c == '"' {
				inDouble = false
			}
			continue
		}
		if inSingle {
			if c == '\'' {
				inSingle = false
			}
			continue
		}
		switch c {
		case '"':
			inDouble = true
		case '\'':
			inSingle = true
		case '#':
			return line[:i]
		}
	}
	return line
}

func parseAndValidateLayoutVersion(mprojPath string) (int, error) {
	data, err := os.ReadFile(mprojPath)
	if err != nil {
		return 0, err
	}
	section := ""
	version := LegacyLayoutVersion
	for _, rawLine := range strings.Split(string(data), "\n") {
		line := strings.TrimSpace(stripTOMLComment(rawLine))
		if line == "" {
			continue
		}
		if strings.HasPrefix(line, "[[") && strings.HasSuffix(line, "]]") {
			section = strings.TrimSpace(line[2 : len(line)-2])
			continue
		}
		if strings.HasPrefix(line, "[") && strings.HasSuffix(line, "]") {
			section = strings.TrimSpace(line[1 : len(line)-1])
			continue
		}
		if section != "project" && section != "project.props" {
			continue
		}
		eq := strings.IndexByte(line, '=')
		if eq < 0 {
			continue
		}
		key := strings.TrimSpace(line[:eq])
		if key != "layout_version" {
			continue
		}
		rawVal := strings.TrimSpace(line[eq+1:])
		n, convErr := strconv.Atoi(rawVal)
		if convErr != nil || n < LegacyLayoutVersion {
			return 0, fmt.Errorf("%s: invalid [project] layout_version %q (expected integer between %d and %d)", mprojPath, rawVal, LegacyLayoutVersion, LatestLayoutVersion)
		}
		if n > LatestLayoutVersion {
			return 0, fmt.Errorf("%s: project layout_version %d is newer than this tool supports (%d)", mprojPath, n, LatestLayoutVersion)
		}
		version = n
	}
	return version, nil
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
			r, size := utf8.DecodeRuneInString(text[end:])
			if r == '"' || r == '\'' || r == '\n' || r == '\r' || r == '\\' || r == '<' || r == '>' || r == '*' || r == '?' {
				break
			}
			if !requireQuotes && (r == ')' || r == '(' || r == ';' || unicode.IsSpace(r)) {
				break
			}
			end += size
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

func splitSlashPath(p string) []string {
	var parts []string
	for _, seg := range strings.Split(p, "/") {
		if seg != "" && seg != "." {
			parts = append(parts, seg)
		}
	}
	return parts
}

func parentDirRel(relFile string) string {
	if idx := strings.LastIndexByte(relFile, '/'); idx >= 0 {
		return relFile[:idx]
	}
	return ""
}

func resolveRelativeToProject(baseDir, rel string) (string, bool) {
	parts := splitSlashPath(baseDir)
	for _, seg := range splitSlashPath(rel) {
		if seg == ".." {
			if len(parts) == 0 {
				return "", false
			}
			parts = parts[:len(parts)-1]
		} else {
			parts = append(parts, seg)
		}
	}
	return strings.Join(parts, "/"), true
}

func relativePathBetweenDirs(fromDir, targetRel string) string {
	fromParts := splitSlashPath(fromDir)
	targetParts := splitSlashPath(targetRel)
	common := 0
	for common < len(fromParts) && common < len(targetParts) && fromParts[common] == targetParts[common] {
		common++
	}
	var out []string
	for i := common; i < len(fromParts); i++ {
		out = append(out, "..")
	}
	out = append(out, targetParts[common:]...)
	return strings.Join(out, "/")
}

func rewriteUiContent(text, relBefore, relAfter string, steps []Step) rewriteOutcome {
	out := rewriteResLiterals(text, false, steps)
	working := out.content

	// Pass 2: Rewrite relative ../... paths in quoted attributes and url(...).
	dirBefore := parentDirRel(relBefore)
	dirAfter := parentDirRel(relAfter)
	var b strings.Builder
	b.Grow(len(working))
	pos := 0
	for pos < len(working) {
		idx := strings.Index(working[pos:], "../")
		if idx < 0 {
			b.WriteString(working[pos:])
			break
		}
		hit := pos + idx
		var quoteChar byte
		eligible := false
		if hit > 0 && (working[hit-1] == '"' || working[hit-1] == '\'') {
			quoteChar = working[hit-1]
			eligible = true
		} else {
			j := hit
			for j > 0 && (working[j-1] == ' ' || working[j-1] == '\t') {
				j--
			}
			if j > 0 && working[j-1] == '(' {
				eligible = true
			}
		}
		end := hit + 3
		for end < len(working) {
			r, size := utf8.DecodeRuneInString(working[end:])
			if r == '"' || r == '\'' || r == ')' || r == '(' || r == '<' || r == '>' || r == ';' || unicode.IsSpace(r) {
				break
			}
			end += size
		}
		if quoteChar != 0 && (end >= len(working) || working[end] != quoteChar) {
			eligible = false
		}
		b.WriteString(working[pos:hit])
		token := working[hit:end]
		if eligible && !strings.Contains(token, "://") {
			if resolvedBefore, ok := resolveRelativeToProject(dirBefore, token); ok {
				resolvedAfter := rewriteRelPath(resolvedBefore, steps)
				if resolvedAfter != resolvedBefore {
					next := relativePathBetweenDirs(dirAfter, resolvedAfter)
					if next != "" && next != token {
						addSample(&out.samples, token, next)
						out.count++
						out.changed = true
						b.WriteString(next)
						pos = end
						continue
					}
				}
			}
		}
		b.WriteString(token)
		pos = end
	}
	if out.changed {
		out.content = b.String()
	}
	return out
}

func rewriteTOMLStringArrayLine(line string, startCol int, depth int, steps []Step, out *rewriteOutcome) (string, int, bool) {
	var b strings.Builder
	b.WriteString(line[:startCol])
	lastFlush := startCol
	inDouble := false
	inSingle := false
	escaped := false
	strStart := 0
	lineChanged := false

	for j := startCol; j < len(line); j++ {
		c := line[j]
		if inDouble {
			if escaped {
				escaped = false
				continue
			}
			if c == '\\' {
				escaped = true
				continue
			}
			if c == '"' {
				inDouble = false
				val := line[strStart:j]
				next := rewriteRelPath(val, steps)
				if next != val {
					addSample(&out.samples, val, next)
					out.count++
					out.changed = true
					lineChanged = true
					b.WriteString(line[lastFlush:strStart])
					b.WriteString(next)
					lastFlush = j
				}
			}
			continue
		}
		if inSingle {
			if c == '\'' {
				inSingle = false
				val := line[strStart:j]
				next := rewriteRelPath(val, steps)
				if next != val {
					addSample(&out.samples, val, next)
					out.count++
					out.changed = true
					lineChanged = true
					b.WriteString(line[lastFlush:strStart])
					b.WriteString(next)
					lastFlush = j
				}
			}
			continue
		}
		switch c {
		case '#':
			// Comment begins: stop scanning array tokens, keep comment intact.
			if lineChanged {
				b.WriteString(line[lastFlush:])
				return b.String(), depth, true
			}
			return line, depth, false
		case '"':
			inDouble = true
			strStart = j + 1
		case '\'':
			inSingle = true
			strStart = j + 1
		case '[':
			depth++
		case ']':
			if depth > 0 {
				depth--
			}
		}
	}
	if lineChanged {
		b.WriteString(line[lastFlush:])
		return b.String(), depth, true
	}
	return line, depth, false
}

func rewriteMprojContent(text string, fromVersion, targetVersion int, steps []Step) rewriteOutcome {
	out := rewriteResLiterals(text, true, steps)
	working := out.content

	// Update [build] include_dirs / libraries strings (single- and multi-line
	// arrays) and [project.props] layout_version.
	lines := strings.Split(working, "\n")
	section := ""
	hasLayoutVersion := false
	projectPropsIdx := -1
	projectHeaderIdx := -1
	projectNextSectionIdx := -1
	inBuildArray := false
	buildArrayDepth := 0

	for i, line := range lines {
		noComment := stripTOMLComment(line)
		trimmed := strings.TrimSpace(noComment)

		if inBuildArray {
			// Guard against malformed unclosed arrays hitting a section header.
			if (strings.HasPrefix(trimmed, "[") && strings.HasSuffix(trimmed, "]")) && !strings.ContainsAny(trimmed, `"'`) {
				inBuildArray = false
				buildArrayDepth = 0
			} else {
				updated, nextDepth, changed := rewriteTOMLStringArrayLine(line, 0, buildArrayDepth, steps, &out)
				if changed {
					lines[i] = updated
				}
				buildArrayDepth = nextDepth
				if buildArrayDepth <= 0 {
					inBuildArray = false
				}
				continue
			}
		}

		if strings.HasPrefix(trimmed, "[[") && strings.HasSuffix(trimmed, "]]") {
			if projectHeaderIdx >= 0 && projectNextSectionIdx < 0 {
				projectNextSectionIdx = i
			}
			section = strings.TrimSpace(trimmed[2 : len(trimmed)-2])
			continue
		}
		if strings.HasPrefix(trimmed, "[") && strings.HasSuffix(trimmed, "]") {
			if projectHeaderIdx >= 0 && projectNextSectionIdx < 0 {
				projectNextSectionIdx = i
			}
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
		if section == "build" || section == "build.props" {
			if eq := strings.IndexByte(noComment, '='); eq > 0 {
				key := strings.TrimSpace(noComment[:eq])
				if key == "include_dirs" || key == "libraries" {
					updated, nextDepth, changed := rewriteTOMLStringArrayLine(line, eq+1, 0, steps, &out)
					if changed {
						lines[i] = updated
					}
					if nextDepth > 0 {
						inBuildArray = true
						buildArrayDepth = nextDepth
					}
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
			// Insert [project.props] AFTER all attributes belonging to [project]
			// (e.g. format = 2, editor_version = "..."), right before the next
			// section header or EOF, preserving trailing blank lines.
			insertAt := projectNextSectionIdx
			if insertAt < 0 {
				insertAt = len(lines)
			}
			for insertAt > projectHeaderIdx+1 && strings.TrimSpace(lines[insertAt-1]) == "" {
				insertAt--
			}
			newLines := make([]string, 0, len(lines)+2)
			newLines = append(newLines, lines[:insertAt]...)
			newLines = append(newLines, "[project.props]", insertLine)
			newLines = append(newLines, lines[insertAt:]...)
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

func rewriteCppInclude(incPath, relBefore string, steps []Step) string {
	ups := 0
	offset := 0
	for strings.HasPrefix(incPath[offset:], "../") {
		ups++
		offset += 3
	}
	upPrefix := incPath[:offset]
	rest := incPath[offset:]

	dirParts := splitSlashPath(parentDirRel(relBefore))
	landsAtProjectRoot := ups > 0 && ups == len(dirParts)

	for _, s := range steps {
		if landsAtProjectRoot && s.FromVersion == 1 && s.ToVersion == 2 && strings.HasPrefix(rest, "generated/") {
			rest = "Source/Generated/" + rest[len("generated/"):]
			continue
		}
		var best *PrefixRule
		for i := range s.CppIncludeRewrites {
			r := &s.CppIncludeRewrites[i]
			if strings.HasPrefix(rest, r.FromPrefix) {
				if best == nil || len(r.FromPrefix) > len(best.FromPrefix) {
					best = r
				}
			}
		}
		if best != nil {
			rest = best.ToPrefix + rest[len(best.FromPrefix):]
		}
	}
	return upPrefix + rest
}

func rewriteCppContent(text, relBefore string, steps []Step) rewriteOutcome {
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
		updated := rewriteCppInclude(incPath, relBefore, steps)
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

type pendingWrite struct {
	relAfter string
	orig     []byte
	next     []byte
	origMode os.FileMode
	count    int
}

func planProjectInternal(projectInput string, opts Options, collectWrites bool) (Plan, []pendingWrite, error) {
	if opts.TargetVersion == 0 {
		opts.TargetVersion = LatestLayoutVersion
	}
	mproj, err := projectbuild.ResolveProjectFile(projectInput)
	if err != nil {
		return Plan{}, nil, err
	}
	cfg, err := projectbuild.ParseProjectFile(mproj)
	if err != nil {
		return Plan{}, nil, err
	}
	layoutVer, err := parseAndValidateLayoutVersion(cfg.File)
	if err != nil {
		return Plan{}, nil, err
	}
	plan := Plan{
		MprojFile:   cfg.File,
		ProjectRoot: cfg.Root,
		FromVersion: layoutVer,
		ToVersion:   opts.TargetVersion,
	}
	if opts.TargetVersion < LegacyLayoutVersion || opts.TargetVersion > LatestLayoutVersion {
		plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("unsupported target layout version %d", opts.TargetVersion))
		return plan, nil, nil
	}
	if plan.FromVersion > opts.TargetVersion {
		plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("cannot downgrade project layout from v%d to v%d (only upgrades are supported)", plan.FromVersion, opts.TargetVersion))
		return plan, nil, nil
	}
	if plan.FromVersion == opts.TargetVersion {
		return plan, nil, nil
	}

	steps := GetSteps(plan.FromVersion, opts.TargetVersion)
	if len(steps) == 0 {
		plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("no migration path from v%d to v%d", plan.FromVersion, opts.TargetVersion))
		return plan, nil, nil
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

			// Check destination parent directories (e.g. Content/ for Content/Maps)
			// for symlinks (preventing rename escape outside project_root),
			// non-directories, and APFS/NTFS case-insensitive collisions (e.g.
			// lowercase content/ colliding with Content/).
			parentBlocked := false
			dstParts := splitSlashPath(rule.ToRel)
			ancestorRel := ""
			for pi := 0; pi+1 < len(dstParts); pi++ {
				parentOfAncestor := ancestorRel
				if ancestorRel != "" {
					ancestorRel += "/"
				}
				ancestorRel += dstParts[pi]

				if mapBackToDisk(ancestorRel, plan.FolderMoves) != ancestorRel {
					continue
				}

				searchDir := root
				if parentOfAncestor != "" {
					searchDir = filepath.Join(root, filepath.FromSlash(mapBackToDisk(parentOfAncestor, plan.FolderMoves)))
				}
				lookup := lookupEntryInParent(searchDir, dstParts[pi])
				if lookup.existsExact {
					if lookup.isSymlink || !lookup.isDir {
						plan.Conflicts = append(plan.Conflicts, "destination parent is not a real directory: "+ancestorRel)
						parentBlocked = true
						break
					}
				} else if lookup.existsCI {
					actualRel := lookup.actualName
					if parentOfAncestor != "" {
						actualRel = parentOfAncestor + "/" + lookup.actualName
					}
					if _, lerr := os.Lstat(filepath.Join(searchDir, dstParts[pi])); lerr == nil {
						// Case-insensitive filesystem collision (APFS/NTFS).
						if lookup.isSymlink || !lookup.isDir {
							plan.Conflicts = append(plan.Conflicts, fmt.Sprintf("destination parent %q collides with existing entry %q", ancestorRel, actualRel))
							parentBlocked = true
							break
						}
						plan.FolderMoves = append(plan.FolderMoves, PlannedFolderMove{
							FromRel:  actualRel,
							ToRel:    ancestorRel,
							CaseOnly: true,
						})
						plan.Warnings = append(plan.Warnings, fmt.Sprintf("normalizing existing directory case %q -> %q", actualRel, ancestorRel))
					} else {
						plan.Warnings = append(plan.Warnings, fmt.Sprintf("directory %q differs only in case from target %q", actualRel, ancestorRel))
					}
				}
			}
			if parentBlocked {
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

	// Scan candidate files once.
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

	var writes []pendingWrite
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
			rw = rewriteUiContent(text, relBefore, relAfter, steps)
		case isCppExt(ext):
			isCpp = true
			rw = rewriteCppContent(text, relBefore, steps)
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
		if collectWrites {
			mode := os.FileMode(0o644)
			if st, serr := os.Lstat(file); serr == nil {
				mode = st.Mode().Perm()
			}
			writes = append(writes, pendingWrite{
				relAfter: relAfter,
				orig:     data,
				next:     []byte(rw.content),
				origMode: mode,
				count:    rw.count,
			})
		}
	}

	return plan, writes, nil
}

// PlanProject inspects a project without modifying disk and returns a migration plan.
func PlanProject(projectInput string, opts Options) (Plan, error) {
	plan, _, err := planProjectInternal(projectInput, opts, false)
	return plan, err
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

func writeFileAtomicPreservingMode(path string, data []byte, origMode os.FileMode) error {
	wasReadOnly := origMode&0o200 == 0
	if wasReadOnly {
		if err := os.Chmod(path, origMode|0o200); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("could not make read-only file writable (%s): %w", path, err)
		}
	}
	dir := filepath.Dir(path)
	tmpFile, err := os.CreateTemp(dir, filepath.Base(path)+".*.tmp")
	if err != nil {
		if wasReadOnly {
			_ = os.Chmod(path, origMode)
		}
		return err
	}
	tmpName := tmpFile.Name()
	cleanupTmp := func() {
		_ = os.Remove(tmpName)
		if wasReadOnly {
			_ = os.Chmod(path, origMode)
		}
	}
	if _, err := tmpFile.Write(data); err != nil {
		_ = tmpFile.Close()
		cleanupTmp()
		return err
	}
	if err := tmpFile.Close(); err != nil {
		cleanupTmp()
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		cleanupTmp()
		return err
	}
	if err := os.Chmod(path, origMode); err != nil {
		return fmt.Errorf("could not restore permissions on %s: %w", path, err)
	}
	return nil
}

func ensureRealDir(dir string) error {
	st, err := os.Lstat(dir)
	if err == nil {
		if st.Mode()&os.ModeSymlink != 0 || !st.IsDir() {
			return fmt.Errorf("%s is a symlink or not a directory", dir)
		}
		return nil
	}
	if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return os.Mkdir(dir, 0o755)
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

const maxUntouchedBackupFileBytes = 1024 * 1024

func createBackup(root, backupDir string, rewrittenRel map[string]bool) (int, error) {
	backupDir = filepath.Clean(backupDir)
	if _, err := os.Lstat(backupDir); err == nil {
		return 0, fmt.Errorf("backup destination already exists: %s", backupDir)
	}

	rootAbs, err := filepath.Abs(root)
	if err != nil {
		return 0, err
	}
	backupAbs, err := filepath.Abs(backupDir)
	if err != nil {
		return 0, err
	}
	rootSt, err := os.Lstat(rootAbs)
	if err != nil {
		return 0, err
	}

	// Detect if backupDir lies inside project_root; refuse any symlink component
	// under project_root (including .mercury / .mercury/backups) and record the
	// highest newly created directory so WalkDir never recurses into it.
	var firstCreatedInRoot string
	{
		var tail []string
		cur := backupAbs
		for {
			parent := filepath.Dir(cur)
			if parent == cur {
				break
			}
			tail = append(tail, filepath.Base(cur))
			if pst, perr := os.Lstat(parent); perr == nil && os.SameFile(pst, rootSt) {
				check := parent
				for i := len(tail) - 1; i >= 0; i-- {
					check = filepath.Join(check, tail[i])
					cst, cerr := os.Lstat(check)
					if cerr == nil {
						if cst.Mode()&os.ModeSymlink != 0 {
							return 0, fmt.Errorf("refusing to write backup through symlink: %s", check)
						}
						if i > 0 && !cst.IsDir() {
							return 0, fmt.Errorf("backup parent is not a directory: %s", check)
						}
					} else if errors.Is(cerr, os.ErrNotExist) {
						if firstCreatedInRoot == "" {
							firstCreatedInRoot = check
						}
					} else {
						return 0, cerr
					}
				}
				break
			}
			cur = parent
		}
	}

	if err := os.MkdirAll(backupDir, 0o755); err != nil {
		return 0, err
	}

	backupSt, _ := os.Lstat(backupDir)
	var firstCreatedSt os.FileInfo
	if firstCreatedInRoot != "" {
		firstCreatedSt, _ = os.Lstat(firstCreatedInRoot)
	}
	backupCanon, _ := filepath.EvalSymlinks(backupDir)
	if backupCanon != "" {
		backupCanon = filepath.ToSlash(filepath.Clean(backupCanon))
	}

	isBackupSubtree := func(path string) bool {
		st, serr := os.Lstat(path)
		if serr == nil {
			if backupSt != nil && os.SameFile(st, backupSt) {
				return true
			}
			if firstCreatedSt != nil && os.SameFile(st, firstCreatedSt) {
				return true
			}
		}
		if backupCanon != "" {
			if candCanon, cerr := filepath.EvalSymlinks(path); cerr == nil {
				candSlash := filepath.ToSlash(filepath.Clean(candCanon))
				if matchesPathPrefix(candSlash, backupCanon) {
					return true
				}
			}
		}
		return false
	}

	skippedLarge := 0
	walkErr := filepath.WalkDir(root, func(path string, d os.DirEntry, err error) error {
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
			if isSkippedDir(d.Name()) || isBackupSubtree(path) {
				return filepath.SkipDir
			}
			return os.MkdirAll(filepath.Join(backupDir, rel), 0o755)
		}
		if d.Name() == "compile_commands.json" || d.Name() == ".clangd" {
			return nil
		}
		relSlash := filepath.ToSlash(rel)
		if !rewrittenRel[relSlash] {
			if info, ierr := d.Info(); ierr == nil && info.Size() > maxUntouchedBackupFileBytes {
				skippedLarge++
				return nil
			}
		}
		return copyFile(path, filepath.Join(backupDir, rel))
	})
	return skippedLarge, walkErr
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
	plan, writes, err := planProjectInternal(projectInput, opts, true)
	if err != nil {
		return Result{Error: err.Error()}, err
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

	root := plan.ProjectRoot

	if opts.CreateBackup || opts.BackupDir != "" {
		backupDir := opts.BackupDir
		if backupDir == "" {
			if err := ensureRealDir(filepath.Join(root, ".mercury")); err != nil {
				res.Error = "backup failed: " + err.Error()
				return res, errors.New(res.Error)
			}
			if err := ensureRealDir(filepath.Join(root, ".mercury", "backups")); err != nil {
				res.Error = "backup failed: " + err.Error()
				return res, errors.New(res.Error)
			}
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
		rewrittenRel := make(map[string]bool, len(plan.FileRewrites))
		for _, item := range plan.FileRewrites {
			rewrittenRel[item.PathBefore] = true
		}
		skippedLarge, err := createBackup(root, backupDir, rewrittenRel)
		if err != nil {
			res.Error = "backup failed: " + err.Error()
			return res, errors.New(res.Error)
		}
		if skippedLarge > 0 {
			res.Warnings = append(res.Warnings, fmt.Sprintf("skipped %d unchanged binary file(s) larger than 1 MB in backup (migration does not modify their contents)", skippedLarge))
		}
		res.BackupPath = backupDir
	}

	var createdDirs []string
	var executedMoves []PlannedFolderMove
	var written []pendingWrite
	rollback := func() {
		allOK := true
		var rbErrs []string
		for i := len(written) - 1; i >= 0; i-- {
			w := written[i]
			target := filepath.Join(root, filepath.FromSlash(w.relAfter))
			curBytes, rerr := os.ReadFile(target)
			curSt, serr := os.Lstat(target)
			if rerr == nil && serr == nil && bytes.Equal(curBytes, w.orig) && curSt.Mode().Perm() == w.origMode {
				continue
			}
			if err := writeFileAtomicPreservingMode(target, w.orig, w.origMode); err != nil {
				allOK = false
				rbErrs = append(rbErrs, fmt.Sprintf("restore %s: %v", w.relAfter, err))
			}
		}
		for i := len(executedMoves) - 1; i >= 0; i-- {
			m := executedMoves[i]
			if err := renameSafe(
				filepath.Join(root, filepath.FromSlash(m.ToRel)),
				filepath.Join(root, filepath.FromSlash(m.FromRel)),
				m.CaseOnly,
			); err != nil {
				allOK = false
				rbErrs = append(rbErrs, fmt.Sprintf("revert move %s -> %s: %v", m.ToRel, m.FromRel, err))
			}
		}
		for i := len(createdDirs) - 1; i >= 0; i-- {
			if err := os.Remove(createdDirs[i]); err != nil && !errors.Is(err, os.ErrNotExist) {
				allOK = false
				rbErrs = append(rbErrs, fmt.Sprintf("remove created dir %s: %v", createdDirs[i], err))
			}
		}
		res.RolledBack = allOK
		if !allOK {
			res.Error = fmt.Sprintf("%s (rollback incomplete: %s)", res.Error, strings.Join(rbErrs, "; "))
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
					return res, errors.New(res.Error)
				}
				createdDirs = append(createdDirs, toMake[i])
			}
		}
		if err := renameSafe(src, dst, m.CaseOnly); err != nil {
			res.Error = err.Error()
			rollback()
			return res, errors.New(res.Error)
		}
		executedMoves = append(executedMoves, m)
	}

	for _, w := range writes {
		target := filepath.Join(root, filepath.FromSlash(w.relAfter))
		written = append(written, w)
		if err := writeFileAtomicPreservingMode(target, w.next, w.origMode); err != nil {
			res.Error = err.Error()
			rollback()
			return res, errors.New(res.Error)
		}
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

// ParseLayoutVersion reads and validates layout_version from an .mproj file (defaults to 1).
func ParseLayoutVersion(mprojPath string) (int, error) {
	return parseAndValidateLayoutVersion(mprojPath)
}
