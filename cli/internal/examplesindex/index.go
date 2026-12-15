// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package examplesindex builds, loads, and searches the offline example
// snippet index shipped in sdk/share/examples-index.json.
package examplesindex

import (
	"encoding/json"
	"fmt"
	"io/fs"
	"math"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"unicode"

	"git.smadhur.dev/mercury/cli/internal/sdk"
)

const IndexVersion = 1

// Index is the serialized examples-index.json payload.
type Index struct {
	Version  int       `json:"version"`
	Snippets []Snippet `json:"snippets"`
}

// Snippet is one searchable class, method, or file section extracted from
// Mercury's example projects.
type Snippet struct {
	ID        string   `json:"id"`
	Example   string   `json:"example"`
	File      string   `json:"file"`
	Kind      string   `json:"kind"` // "cpp_class", "cpp_function", "cpp_file", "map", "asset", "input", "project"
	Title     string   `json:"title"`
	Tags      []string `json:"tags"`
	StartLine int      `json:"start_line"`
	EndLine   int      `json:"end_line"`
	Content   string   `json:"content"`
}

// SearchHit pairs a matched Snippet with its relevance score.
type SearchHit struct {
	Snippet Snippet `json:"snippet"`
	Score   int     `json:"score"`
}

var (
	reCppClass  = regexp.MustCompile(`^\s*(?:class|struct)\s+([A-Za-z_][A-Za-z0-9_]*)\b`)
	reCppMethod = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_:<>&*\s]*\b([A-Za-z_][A-Za-z0-9_]*::[A-Za-z_~][A-Za-z0-9_]*)\s*\([^;]*\)\s*(?:const\s*)?(?:override\s*)?(?:noexcept\s*)?\{`)
	reCppFunc   = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_:<>&*\s]*\b([A-Za-z_][A-Za-z0-9_]*)\s*\([^;]*\)\s*(?:const\s*)?\{`)
	reTomlHead  = regexp.MustCompile(`^\s*\[\[?([A-Za-z0-9_.-]+)\]?\]\s*$`)
)

// Generate scans examplesDir and builds a deterministic snippet index.
func Generate(examplesDir string) (*Index, error) {
	entries, err := os.ReadDir(examplesDir)
	if err != nil {
		return nil, fmt.Errorf("read examples dir %s: %w", examplesDir, err)
	}

	var snippets []Snippet
	for _, entry := range entries {
		if !entry.IsDir() {
			continue
		}
		exName := entry.Name()
		exRoot := filepath.Join(examplesDir, exName)
		if _, err := os.Stat(filepath.Join(exRoot, exName+".mproj")); err != nil {
			// Skip non-project folders like examples/assets.
			continue
		}

		err := filepath.WalkDir(exRoot, func(p string, d fs.DirEntry, walkErr error) error {
			if walkErr != nil {
				return walkErr
			}
			if d.IsDir() {
				base := d.Name()
				if base == ".mercury" || base == "build" || base == "Builds" || base == "Generated" {
					return filepath.SkipDir
				}
				return nil
			}
			rel, err := filepath.Rel(exRoot, p)
			if err != nil {
				return nil
			}
			relSlash := filepath.ToSlash(rel)
			ext := strings.ToLower(filepath.Ext(d.Name()))

			switch ext {
			case ".h", ".hpp", ".cc", ".cpp":
				data, err := os.ReadFile(p)
				if err != nil {
					return err
				}
				snippets = append(snippets, chunkCpp(exName, relSlash, string(data))...)
			case ".mproj", ".minput", ".masset", ".mprefab", ".mmap", ".mtest":
				data, err := os.ReadFile(p)
				if err != nil {
					return err
				}
				snippets = append(snippets, chunkToml(exName, relSlash, ext, string(data))...)
			}
			return nil
		})
		if err != nil {
			return nil, err
		}
	}

	// Ensure deterministic order & unique IDs.
	sort.Slice(snippets, func(i, j int) bool {
		if snippets[i].Example != snippets[j].Example {
			return snippets[i].Example < snippets[j].Example
		}
		if snippets[i].File != snippets[j].File {
			return snippets[i].File < snippets[j].File
		}
		return snippets[i].StartLine < snippets[j].StartLine
	})
	seenID := make(map[string]int, len(snippets))
	for i := range snippets {
		base := snippets[i].ID
		if n := seenID[base]; n > 0 {
			snippets[i].ID = fmt.Sprintf("%s_%d", base, n+1)
		}
		seenID[base]++
	}

	return &Index{
		Version:  IndexVersion,
		Snippets: snippets,
	}, nil
}

// Save writes the index as formatted JSON.
func (idx *Index) Save(path string) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(idx, "", "  ")
	if err != nil {
		return err
	}
	raw = append(raw, '\n')
	return os.WriteFile(path, raw, 0o644)
}

// Load reads a serialized examples-index.json file.
func Load(path string) (*Index, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var idx Index
	if err := json.Unmarshal(raw, &idx); err != nil {
		return nil, fmt.Errorf("parse %s: %w", path, err)
	}
	return &idx, nil
}

// ResolveAndLoad locates examples-index.json offline (explicit path,
// MERCURY_EXAMPLES_INDEX env, installed SDK share/, next to CLI binary,
// or repo build/source fallback).
func ResolveAndLoad(explicitPath string) (*Index, string, error) {
	candidates := []string{}
	if p := strings.TrimSpace(explicitPath); p != "" {
		candidates = append(candidates, p)
	}
	if p := strings.TrimSpace(os.Getenv("MERCURY_EXAMPLES_INDEX")); p != "" {
		candidates = append(candidates, p)
	}
	if store, err := sdk.StoreDir(); err == nil {
		if cur, err := sdk.CurrentPath(store); err == nil && cur != "" {
			candidates = append(candidates,
				filepath.Join(cur, "share", "examples-index.json"),
				filepath.Join(cur, "sdk", "share", "examples-index.json"),
			)
		}
	}
	if exe, err := os.Executable(); err == nil {
		dir := filepath.Dir(exe)
		candidates = append(candidates,
			filepath.Join(dir, "..", "share", "examples-index.json"),
			filepath.Join(dir, "share", "examples-index.json"),
			filepath.Join(dir, "..", "sdk", "share", "examples-index.json"),
		)
	}
	if cwd, err := os.Getwd(); err == nil {
		for cur := cwd; ; cur = filepath.Dir(cur) {
			candidates = append(candidates,
				filepath.Join(cur, "build", "debug", "share", "examples-index.json"),
				filepath.Join(cur, "build", "release", "share", "examples-index.json"),
			)
			parent := filepath.Dir(cur)
			if parent == cur {
				break
			}
		}
	}

	for _, c := range candidates {
		if info, err := os.Stat(c); err == nil && !info.IsDir() {
			idx, err := Load(c)
			if err == nil {
				return idx, c, nil
			}
		}
	}

	// Dev fallback: if running inside the engine source tree before building
	// the index, generate in memory directly from examples/.
	if cwd, err := os.Getwd(); err == nil {
		for cur := cwd; ; cur = filepath.Dir(cur) {
			exDir := filepath.Join(cur, "examples")
			if _, err := os.Stat(filepath.Join(exDir, "pong", "pong.mproj")); err == nil {
				idx, genErr := Generate(exDir)
				if genErr == nil {
					return idx, exDir, nil
				}
			}
			parent := filepath.Dir(cur)
			if parent == cur {
				break
			}
		}
	}

	return nil, "", fmt.Errorf("examples-index.json not found (set MERCURY_EXAMPLES_INDEX or install the Mercury SDK)")
}

// FindByID returns a snippet by exact ID (case-insensitive fallback).
func (idx *Index) FindByID(id string) (Snippet, bool) {
	want := strings.TrimSpace(id)
	for _, s := range idx.Snippets {
		if s.ID == want {
			return s, true
		}
	}
	wantLower := strings.ToLower(want)
	for _, s := range idx.Snippets {
		if strings.ToLower(s.ID) == wantLower {
			return s, true
		}
	}
	return Snippet{}, false
}

// Search ranks snippets against query using camelCase/snake_case token scoring
// with inverse-document-frequency (IDF) weighting so specific terms (like
// "jump") outrank generic structural words.
func (idx *Index) Search(query string, limit int) []SearchHit {
	if limit <= 0 {
		limit = 10
	}
	qTokens := Tokenize(query)
	if len(qTokens) == 0 {
		return nil
	}
	qLower := strings.ToLower(strings.TrimSpace(query))

	// Compute document frequency per query token for IDF weighting.
	docFreq := make(map[string]int, len(qTokens))
	for _, s := range idx.Snippets {
		blob := strings.ToLower(s.Title + " " + s.File + " " + s.Example + " " + strings.Join(s.Tags, " ") + " " + s.Content)
		for _, tok := range qTokens {
			if strings.Contains(blob, tok) {
				docFreq[tok]++
			}
		}
	}
	nDocs := float64(len(idx.Snippets) + 1)
	idf := make(map[string]float64, len(qTokens))
	for _, tok := range qTokens {
		idf[tok] = 1.0 + math.Log(nDocs/float64(docFreq[tok]+1))
	}

	var hits []SearchHit
	for _, s := range idx.Snippets {
		score := scoreSnippet(s, qLower, qTokens, idf)
		if score > 0 {
			hits = append(hits, SearchHit{Snippet: s, Score: score})
		}
	}
	sort.Slice(hits, func(i, j int) bool {
		if hits[i].Score != hits[j].Score {
			return hits[i].Score > hits[j].Score
		}
		return hits[i].Snippet.ID < hits[j].Snippet.ID
	})
	if len(hits) > limit {
		hits = hits[:limit]
	}
	return hits
}

func scoreSnippet(s Snippet, qLower string, qTokens []string, idf map[string]float64) int {
	titleLower := strings.ToLower(s.Title)
	idLower := strings.ToLower(s.ID)
	exLower := strings.ToLower(s.Example)
	fileLower := strings.ToLower(s.File)
	bodyLower := strings.ToLower(s.Content)

	tagSet := make(map[string]bool, len(s.Tags)*2)
	for _, tg := range s.Tags {
		tagSet[strings.ToLower(tg)] = true
		for _, sub := range Tokenize(tg) {
			tagSet[sub] = true
		}
	}
	titleTokens := make(map[string]bool)
	for _, tok := range Tokenize(s.Title + " " + s.Example + " " + s.File) {
		titleTokens[tok] = true
	}

	score := 0.0
	if qLower != "" {
		if titleLower == qLower || idLower == qLower {
			score += 120
		} else if strings.Contains(titleLower, qLower) {
			score += 50
		}
		if strings.Contains(bodyLower, qLower) {
			score += 20
		}
	}

	matchedTokens := 0
	for _, tok := range qTokens {
		tokScore := 0.0
		if titleTokens[tok] {
			tokScore += 30
		} else if strings.Contains(titleLower, tok) || strings.Contains(idLower, tok) {
			tokScore += 18
		}
		if tagSet[tok] {
			tokScore += 25
		}
		if strings.Contains(exLower, tok) || strings.Contains(fileLower, tok) {
			tokScore += 12
		}
		if count := strings.Count(bodyLower, tok); count > 0 {
			if count > 5 {
				count = 5
			}
			tokScore += float64(10 + count*3)
		}
		if tokScore > 0 {
			matchedTokens++
			w := idf[tok]
			if w <= 0 {
				w = 1.0
			}
			score += tokScore * w
		}
	}

	if matchedTokens == 0 {
		return 0
	}
	if matchedTokens > 1 {
		score += float64(matchedTokens * 30)
	}
	if strings.HasPrefix(s.Kind, "cpp_") {
		score += 5
	}
	return int(math.Round(score))
}

// Tokenize splits a string on non-alphanumerics, underscores, and camelCase
// boundaries into deduplicated lowercase tokens.
func Tokenize(s string) []string {
	var out []string
	seen := make(map[string]bool)
	add := func(w string) {
		w = strings.ToLower(strings.TrimSpace(w))
		if len(w) < 2 || seen[w] {
			return
		}
		seen[w] = true
		out = append(out, w)
	}

	runes := []rune(s)
	start := -1
	for i := 0; i <= len(runes); i++ {
		var r rune
		isAlnum := false
		if i < len(runes) {
			r = runes[i]
			isAlnum = unicode.IsLetter(r) || unicode.IsDigit(r)
		}
		if !isAlnum {
			if start >= 0 {
				word := string(runes[start:i])
				splitCamel(word, add)
				start = -1
			}
			continue
		}
		if start < 0 {
			start = i
		}
	}
	return out
}

func splitCamel(word string, add func(string)) {
	runes := []rune(word)
	segStart := 0
	for i := 1; i < len(runes); i++ {
		prev := runes[i-1]
		cur := runes[i]
		var next rune
		if i+1 < len(runes) {
			next = runes[i+1]
		}
		boundary := (unicode.IsLower(prev) && unicode.IsUpper(cur)) ||
			(unicode.IsUpper(prev) && unicode.IsUpper(cur) && unicode.IsLower(next))
		if boundary {
			add(string(runes[segStart:i]))
			segStart = i
		}
	}
	add(string(runes[segStart:]))
}

func chunkCpp(example, relFile, text string) []Snippet {
	lines := strings.Split(strings.ReplaceAll(text, "\r\n", "\n"), "\n")
	var out []Snippet
	baseStem := strings.TrimSuffix(filepath.Base(relFile), filepath.Ext(relFile))

	i := 0
	for i < len(lines) {
		line := lines[i]
		trimmed := strings.TrimSpace(line)

		if m := reCppClass.FindStringSubmatch(line); m != nil && !strings.HasSuffix(trimmed, ";") {
			name := m[1]
			start := leadingCommentStart(lines, i)
			end := findBlockEnd(lines, i)
			content := strings.Join(lines[start:end+1], "\n")
			out = append(out, Snippet{
				ID:        fmt.Sprintf("%s/%s/%s", example, baseStem, name),
				Example:   example,
				File:      relFile,
				Kind:      "cpp_class",
				Title:     name,
				Tags:      extractTags(example, relFile, name, content),
				StartLine: start + 1,
				EndLine:   end + 1,
				Content:   content,
			})
			i = end + 1
			continue
		}

		if m := reCppMethod.FindStringSubmatch(line); m != nil && !strings.HasPrefix(trimmed, "//") {
			name := m[1]
			start := leadingCommentStart(lines, i)
			end := findBlockEnd(lines, i)
			content := strings.Join(lines[start:end+1], "\n")
			slug := strings.ReplaceAll(name, "::", ".")
			out = append(out, Snippet{
				ID:        fmt.Sprintf("%s/%s/%s", example, baseStem, slug),
				Example:   example,
				File:      relFile,
				Kind:      "cpp_function",
				Title:     name,
				Tags:      extractTags(example, relFile, name, content),
				StartLine: start + 1,
				EndLine:   end + 1,
				Content:   content,
			})
			i = end + 1
			continue
		}

		if m := reCppFunc.FindStringSubmatch(line); m != nil &&
			!strings.HasPrefix(trimmed, "//") &&
			!strings.HasPrefix(trimmed, "if") &&
			!strings.HasPrefix(trimmed, "for") &&
			!strings.HasPrefix(trimmed, "while") &&
			!strings.HasPrefix(trimmed, "switch") &&
			!strings.HasPrefix(trimmed, "namespace") &&
			!strings.HasPrefix(line, " ") && !strings.HasPrefix(line, "\t") {
			name := m[1]
			start := leadingCommentStart(lines, i)
			end := findBlockEnd(lines, i)
			content := strings.Join(lines[start:end+1], "\n")
			out = append(out, Snippet{
				ID:        fmt.Sprintf("%s/%s/%s", example, baseStem, name),
				Example:   example,
				File:      relFile,
				Kind:      "cpp_function",
				Title:     name,
				Tags:      extractTags(example, relFile, name, content),
				StartLine: start + 1,
				EndLine:   end + 1,
				Content:   content,
			})
			i = end + 1
			continue
		}

		i++
	}

	if len(out) == 0 && strings.TrimSpace(text) != "" {
		out = append(out, Snippet{
			ID:        fmt.Sprintf("%s/%s", example, baseStem),
			Example:   example,
			File:      relFile,
			Kind:      "cpp_file",
			Title:     filepath.Base(relFile),
			Tags:      extractTags(example, relFile, baseStem, text),
			StartLine: 1,
			EndLine:   len(lines),
			Content:   truncateLines(lines, 120),
		})
	}
	return out
}

func chunkToml(example, relFile, ext, text string) []Snippet {
	lines := strings.Split(strings.ReplaceAll(text, "\r\n", "\n"), "\n")
	kind := "asset"
	switch ext {
	case ".mproj":
		kind = "project"
	case ".minput":
		kind = "input"
	case ".mmap", ".mprefab":
		kind = "map"
	case ".mtest":
		kind = "test"
	}
	baseStem := strings.TrimSuffix(filepath.Base(relFile), ext)

	// Keep small config/asset/input/test files as one clean snippet; for large
	// .mmap files, emit a concise header + first 80 lines summary so the index
	// stays fast and compact.
	maxLines := 100
	if kind == "map" {
		maxLines = 80
	}
	content := truncateLines(lines, maxLines)
	endLine := len(lines)
	if endLine > maxLines {
		endLine = maxLines
	}

	// Collect section names as tags.
	var sectionTags []string
	for _, l := range lines {
		if m := reTomlHead.FindStringSubmatch(l); m != nil {
			sectionTags = append(sectionTags, m[1])
		}
	}
	tags := extractTags(example, relFile, baseStem+" "+strings.Join(sectionTags, " "), content)
	tags = appendUnique(tags, kind)

	return []Snippet{{
		ID:        fmt.Sprintf("%s/%s_%s", example, kind, baseStem),
		Example:   example,
		File:      relFile,
		Kind:      kind,
		Title:     fmt.Sprintf("%s (%s)", filepath.Base(relFile), example),
		Tags:      tags,
		StartLine: 1,
		EndLine:   endLine,
		Content:   content,
	}}
}

func leadingCommentStart(lines []string, idx int) int {
	start := idx
	for start > 0 {
		prev := strings.TrimSpace(lines[start-1])
		if strings.HasPrefix(prev, "//") || strings.HasPrefix(prev, "*") || strings.HasPrefix(prev, "/*") {
			start--
		} else {
			break
		}
	}
	// Never pull the MPL license header at the top of the file into a snippet.
	if start == 0 && len(lines) > 0 && strings.Contains(lines[0], "Mozilla Public") {
		return idx
	}
	return start
}

func findBlockEnd(lines []string, start int) int {
	depth := 0
	seenOpen := false
	for i := start; i < len(lines); i++ {
		for _, ch := range lines[i] {
			if ch == '{' {
				depth++
				seenOpen = true
			} else if ch == '}' {
				depth--
				if seenOpen && depth <= 0 {
					return i
				}
			}
		}
	}
	return len(lines) - 1
}

func truncateLines(lines []string, max int) string {
	if len(lines) <= max {
		return strings.Join(lines, "\n")
	}
	return strings.Join(lines[:max], "\n") + "\n# ... (truncated)"
}

func extractTags(example, relFile, title, content string) []string {
	var tags []string
	for _, tok := range Tokenize(example + " " + relFile + " " + title) {
		tags = appendUnique(tags, tok)
	}
	// Highlight key Mercury SDK concepts present in the snippet body.
	keywords := []string{
		"Behaviour", "System", "EditorExtension", "CharacterController",
		"Rigidbody", "Physics", "AddForce", "AddImpulse", "SetVelocity",
		"OnStart", "OnFrame", "OnTick", "OnTriggerEnter", "OnCollisionEnter",
		"Input", "GetInputActions", "IsKeyPressed", "IsKeyJustPressed",
		"Camera", "Transform", "UI", "Audio", "Jump", "Move", "Spawn", "Instantiate",
		"MERCURY_SCRIPT", "MERCURY_PROPERTY", "MERCURY_SYSTEM",
	}
	contentLower := strings.ToLower(content)
	for _, kw := range keywords {
		kwLower := strings.ToLower(kw)
		if strings.Contains(contentLower, kwLower) {
			tags = appendUnique(tags, kwLower)
		}
	}
	hasInput := strings.Contains(contentLower, "iskeypressed") ||
		strings.Contains(contentLower, "iskeyjustpressed") ||
		strings.Contains(contentLower, "getinputactions")
	hasMove := strings.Contains(contentLower, "addforce") ||
		strings.Contains(contentLower, "addimpulse") ||
		strings.Contains(contentLower, "setvelocity")
	if hasInput && hasMove {
		tags = appendUnique(tags, "controller")
		tags = appendUnique(tags, "movement")
	}
	sort.Strings(tags)
	return tags
}

func appendUnique(slice []string, item string) []string {
	for _, s := range slice {
		if s == item {
			return slice
		}
	}
	return append(slice, item)
}
