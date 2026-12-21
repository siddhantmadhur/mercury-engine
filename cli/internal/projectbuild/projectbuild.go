// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package projectbuild generates the engine-managed .mercury/cmake/CMakeLists.txt
// for a Mercury game project and drives CMake configure/build from the CLI.
package projectbuild

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"unicode"

	"git.smadhur.dev/mercury/cli/internal/sdk"
)

const (
	editorBuildMarker   = ".mercury-build"
	LatestLayoutVersion = 2
)

// AssetCopySpec holds one [build.props] extra_asset_copies entry.
type AssetCopySpec struct {
	Src string
	Dst string
}

// ProjectConfig holds the build-relevant fields parsed from a .mproj file.
type ProjectConfig struct {
	Root                    string
	File                    string
	Name                    string
	LayoutVersion           int
	Target                  string
	SystemsTarget           string
	Defines                 []string
	IncludeDirs             []string
	Libraries               []string
	PreBuildCommands        [][]string
	PreBuildCommandsMacOS   [][]string
	HasPreBuildMacOS        bool
	PreBuildCommandsLinux   [][]string
	HasPreBuildLinux        bool
	PreBuildCommandsWindows [][]string
	HasPreBuildWindows      bool
	ExtraAssetCopies        []AssetCopySpec
}

// EffectivePreBuildCommandsForOS returns OS-specific pre_build_commands if set,
// otherwise the platform-agnostic pre_build_commands.
func (c ProjectConfig) EffectivePreBuildCommandsForOS(goos string) [][]string {
	switch goos {
	case "darwin", "macos":
		if c.HasPreBuildMacOS {
			return c.PreBuildCommandsMacOS
		}
	case "linux":
		if c.HasPreBuildLinux {
			return c.PreBuildCommandsLinux
		}
	case "windows":
		if c.HasPreBuildWindows {
			return c.PreBuildCommandsWindows
		}
	}
	return c.PreBuildCommands
}

// EffectivePreBuildCommands returns the effective pre-build commands for runtime.GOOS.
func (c ProjectConfig) EffectivePreBuildCommands() [][]string {
	return c.EffectivePreBuildCommandsForOS(runtime.GOOS)
}

// SourceDir returns the project's C++ gameplay source folder for its layout version.
func (c ProjectConfig) SourceDir() string {
	if c.LayoutVersion >= 2 {
		return "Source"
	}
	return "src"
}

// ExtensionsDir returns the project's C++ editor extensions folder for its layout version.
func (c ProjectConfig) ExtensionsDir() string {
	if c.LayoutVersion >= 2 {
		return "Extensions"
	}
	return "system"
}

// Options controls a `mercury build` invocation.
type Options struct {
	ProjectPath    string
	Config         string // "debug" or "release"
	Target         string // optional explicit target override
	Systems        bool   // build editor systems module instead of game executable
	SDKDir         string // optional explicit SDK root or cmake dir
	ConfigureOnly  bool
	Clean          bool
	Jobs           int
	SkipPreBuild   bool   // skip [build.props] pre_build_commands
	TrustConfigDir string // optional override for editor.cfg config dir (used in tests)
	Stdout         io.Writer
	Stderr         io.Writer
}

// Result summarizes what Build executed.
type Result struct {
	Project      string `json:"project"`
	ProjectRoot  string `json:"project_root"`
	Config       string `json:"config"`
	Target       string `json:"target"`
	CmakeDir     string `json:"cmake_dir"`
	BuildDir     string `json:"build_dir"`
	SDKCmakeDir  string `json:"sdk_cmake_dir"`
	Configured   bool   `json:"configured"`
	Built        bool   `json:"built"`
	Skipped      bool   `json:"skipped,omitempty"`
	Message      string `json:"message,omitempty"`
	OutputPath   string `json:"output_path,omitempty"`
	LegacyWarned bool   `json:"legacy_cmake_ignored,omitempty"`
}

// weaklyCanonical resolves symlinks like C++ std::filesystem::weakly_canonical:
// if p exists it returns filepath.EvalSymlinks(abs), otherwise it resolves the
// deepest existing ancestor and appends the remaining path segments.
func weaklyCanonical(p string) (string, error) {
	abs, err := filepath.Abs(p)
	if err != nil {
		return "", err
	}
	if resolved, err := filepath.EvalSymlinks(abs); err == nil {
		return resolved, nil
	}
	var tail []string
	cur := abs
	for {
		parent := filepath.Dir(cur)
		if parent == cur {
			return abs, nil
		}
		tail = append(tail, filepath.Base(cur))
		cur = parent
		if resolved, err := filepath.EvalSymlinks(cur); err == nil {
			for i := len(tail) - 1; i >= 0; i-- {
				resolved = filepath.Join(resolved, tail[i])
			}
			return resolved, nil
		}
	}
}

// ResolveProjectFile resolves either a directory containing one .mproj or an
// explicit .mproj path.
func ResolveProjectFile(input string) (string, error) {
	if strings.TrimSpace(input) == "" {
		input = "."
	}
	abs, err := weaklyCanonical(input)
	if err != nil {
		return "", err
	}
	info, err := os.Stat(abs)
	if err != nil {
		return "", fmt.Errorf("project path %q: %w", input, err)
	}
	if !info.IsDir() {
		if filepath.Ext(abs) != ".mproj" {
			return "", fmt.Errorf("%q is not a .mproj file", abs)
		}
		return abs, nil
	}
	entries, err := os.ReadDir(abs)
	if err != nil {
		return "", err
	}
	var matches []string
	for _, e := range entries {
		if !e.IsDir() && filepath.Ext(e.Name()) == ".mproj" {
			matches = append(matches, filepath.Join(abs, e.Name()))
		}
	}
	if len(matches) == 0 {
		return "", fmt.Errorf("no .mproj file found in %s", abs)
	}
	if len(matches) > 1 {
		return "", fmt.Errorf("multiple .mproj files found in %s; pass the specific .mproj path", abs)
	}
	return matches[0], nil
}

// ToTargetName matches Mercury::Templates::ToTargetName in C++.
func ToTargetName(name string) string {
	var b strings.Builder
	prevUnderscore := false
	for _, r := range name {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') {
			b.WriteRune(unicode.ToLower(r))
			prevUnderscore = false
		} else if b.Len() > 0 && !prevUnderscore {
			b.WriteByte('_')
			prevUnderscore = true
		}
	}
	out := strings.TrimRight(b.String(), "_")
	if out == "" || (out[0] >= '0' && out[0] <= '9') {
		out = "game_" + out
	}
	return out
}

// IsValidTargetName matches Project::IsValidTargetName.
func IsValidTargetName(name string) bool {
	if len(name) == 0 || len(name) > 128 || name == "." || name == ".." || name[0] == '-' {
		return false
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		ok := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') || c == '_' || c == '.' || c == '+' || c == '-'
		if !ok {
			return false
		}
	}
	return true
}

// IsValidBuildDefine matches Project::IsValidBuildDefine.
func IsValidBuildDefine(def string) bool {
	if len(def) == 0 || len(def) > 256 {
		return false
	}
	eq := strings.IndexByte(def, '=')
	name := def
	if eq >= 0 {
		name = def[:eq]
	}
	if len(name) == 0 {
		return false
	}
	isIdentStart := func(c byte) bool {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'
	}
	if !isIdentStart(name[0]) {
		return false
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		if !isIdentStart(c) && !(c >= '0' && c <= '9') {
			return false
		}
	}
	if eq < 0 {
		return true
	}
	val := def[eq+1:]
	if len(val) == 0 {
		return false
	}
	for i := 0; i < len(val); i++ {
		c := val[i]
		ok := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') || c == '_' || c == '.' || c == '+' || c == '-' || c == '/'
		if !ok {
			return false
		}
	}
	return true
}

// IsValidBuildIncludeDir matches Project::IsValidBuildIncludeDir.
func IsValidBuildIncludeDir(dir string) bool {
	if len(dir) == 0 || len(dir) > 256 {
		return false
	}
	if dir[0] == '/' || dir[0] == '\\' || dir[0] == '-' {
		return false
	}
	for i := 0; i < len(dir); i++ {
		c := dir[i]
		ok := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' || c == '/' || c == '+'
		if !ok {
			return false
		}
	}
	for _, part := range strings.Split(dir, "/") {
		if part == ".." {
			return false
		}
	}
	return true
}

// IsValidBuildLibrary matches Project::IsValidBuildLibrary.
func IsValidBuildLibrary(lib string) bool {
	if len(lib) == 0 || len(lib) > 256 || lib == "." || lib == ".." {
		return false
	}
	if lib[0] == '-' || lib[0] == ':' || lib[0] == '/' || lib[0] == '\\' {
		return false
	}
	// Reject Windows drive-prefixed paths (e.g. "C:/outside/foo.lib" or "C:foo.lib").
	if len(lib) >= 2 && ((lib[0] >= 'a' && lib[0] <= 'z') || (lib[0] >= 'A' && lib[0] <= 'Z')) && lib[1] == ':' {
		return false
	}
	if strings.Contains(lib, "..") {
		return false
	}
	hasColon := false
	hasSlash := false
	for i := 0; i < len(lib); i++ {
		c := lib[i]
		ok := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') || c == '_' || c == '.' || c == '+' || c == '-' || c == ':' || c == '/'
		if !ok {
			return false
		}
		if c == '/' {
			hasSlash = true
		}
		if c == ':' {
			hasColon = true
			// Colons are only permitted in CMake imported target syntax (Foo::Bar).
			if i+1 >= len(lib) || lib[i+1] != ':' {
				return false
			}
			i++
			if i+1 < len(lib) && lib[i+1] == ':' {
				return false
			}
		}
	}
	if hasColon && hasSlash {
		return false
	}
	return true
}

func isProjectRelativeLibrary(lib string) bool {
	if strings.ContainsAny(lib, `/\`) {
		return true
	}
	lower := strings.ToLower(lib)
	for _, ext := range []string{".a", ".lib", ".so", ".dylib"} {
		if strings.HasSuffix(lower, ext) {
			return true
		}
	}
	return false
}

// ParseProjectFile parses build settings from a format-1 or format-2 .mproj file.
func ParseProjectFile(mprojPath string) (ProjectConfig, error) {
	data, err := os.ReadFile(mprojPath)
	if err != nil {
		return ProjectConfig{}, err
	}
	absFile, err := weaklyCanonical(mprojPath)
	if err != nil {
		return ProjectConfig{}, err
	}
	cfg := ProjectConfig{
		Root:          filepath.Dir(absFile),
		File:          absFile,
		Name:          "Untitled",
		LayoutVersion: 1,
	}

	section := ""
	lines := strings.Split(string(data), "\n")
	for i := 0; i < len(lines); i++ {
		line := stripTOMLComment(lines[i])
		line = strings.TrimSpace(line)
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
		eq := strings.IndexByte(line, '=')
		if eq < 0 {
			continue
		}
		key := strings.TrimSpace(line[:eq])
		rawVal := strings.TrimSpace(line[eq+1:])
		// Collect multi-line array literals.
		if strings.HasPrefix(rawVal, "[") && !hasBalancedBrackets(rawVal) {
			for i+1 < len(lines) && !hasBalancedBrackets(rawVal) {
				i++
				rawVal += " " + strings.TrimSpace(stripTOMLComment(lines[i]))
			}
		}

		switch section {
		case "project", "project.props":
			switch key {
			case "name":
				if s, ok := parseTOMLString(rawVal); ok {
					cfg.Name = s
				}
			case "layout_version":
				trimmed := strings.TrimSpace(rawVal)
				n, err := strconv.Atoi(trimmed)
				if err != nil || n < 1 {
					return ProjectConfig{}, fmt.Errorf("%s: invalid layout_version %q (expected integer between 1 and %d)", absFile, trimmed, LatestLayoutVersion)
				}
				if n > LatestLayoutVersion {
					return ProjectConfig{}, fmt.Errorf("%s: project layout_version %d is newer than this version of Mercury supports (max: %d); please upgrade Mercury", absFile, n, LatestLayoutVersion)
				}
				cfg.LayoutVersion = n
			}
		case "build", "build.props":
			switch key {
			case "target":
				if s, ok := parseTOMLString(rawVal); ok {
					if !IsValidTargetName(s) {
						return ProjectConfig{}, fmt.Errorf("%s: invalid [build] target %q", absFile, s)
					}
					cfg.Target = s
				}
			case "systems_target":
				if s, ok := parseTOMLString(rawVal); ok {
					if !IsValidTargetName(s) {
						return ProjectConfig{}, fmt.Errorf("%s: invalid [build] systems_target %q", absFile, s)
					}
					cfg.SystemsTarget = s
				}
			case "defines":
				items, err := parseTOMLStringArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] defines: %w", absFile, err)
				}
				for _, item := range items {
					if !IsValidBuildDefine(item) {
						return ProjectConfig{}, fmt.Errorf("%s: invalid [build] defines entry %q", absFile, item)
					}
				}
				cfg.Defines = items
			case "include_dirs":
				items, err := parseTOMLStringArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] include_dirs: %w", absFile, err)
				}
				for _, item := range items {
					if !IsValidBuildIncludeDir(item) {
						return ProjectConfig{}, fmt.Errorf("%s: invalid [build] include_dirs entry %q", absFile, item)
					}
				}
				cfg.IncludeDirs = items
			case "libraries":
				items, err := parseTOMLStringArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] libraries: %w", absFile, err)
				}
				for _, item := range items {
					if !IsValidBuildLibrary(item) {
						return ProjectConfig{}, fmt.Errorf("%s: invalid [build] libraries entry %q", absFile, item)
					}
				}
				cfg.Libraries = items
			case "pre_build_commands":
				cmds, err := parseTOMLArgvArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] pre_build_commands: %w", absFile, err)
				}
				cfg.PreBuildCommands = cmds
			case "pre_build_commands_macos":
				cmds, err := parseTOMLArgvArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] pre_build_commands_macos: %w", absFile, err)
				}
				cfg.PreBuildCommandsMacOS = cmds
				cfg.HasPreBuildMacOS = true
			case "pre_build_commands_linux":
				cmds, err := parseTOMLArgvArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] pre_build_commands_linux: %w", absFile, err)
				}
				cfg.PreBuildCommandsLinux = cmds
				cfg.HasPreBuildLinux = true
			case "pre_build_commands_windows":
				cmds, err := parseTOMLArgvArray(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] pre_build_commands_windows: %w", absFile, err)
				}
				cfg.PreBuildCommandsWindows = cmds
				cfg.HasPreBuildWindows = true
			case "extra_asset_copies":
				copies, err := parseTOMLExtraAssetCopies(rawVal)
				if err != nil {
					return ProjectConfig{}, fmt.Errorf("%s: [build] extra_asset_copies: %w", absFile, err)
				}
				cfg.ExtraAssetCopies = copies
			}
		}
	}

	return cfg, nil
}

func stripTOMLComment(line string) string {
	var quote byte
	escaped := false
	for i := 0; i < len(line); i++ {
		c := line[i]
		if escaped {
			escaped = false
			continue
		}
		if c == '\\' && quote == '"' {
			escaped = true
			continue
		}
		if quote != 0 {
			if c == quote {
				quote = 0
			}
			continue
		}
		if c == '"' || c == '\'' {
			quote = c
			continue
		}
		if c == '#' {
			return line[:i]
		}
	}
	return line
}

func hasBalancedBrackets(s string) bool {
	depth := 0
	var quote byte
	escaped := false
	for i := 0; i < len(s); i++ {
		c := s[i]
		if escaped {
			escaped = false
			continue
		}
		if c == '\\' && quote == '"' {
			escaped = true
			continue
		}
		if quote != 0 {
			if c == quote {
				quote = 0
			}
			continue
		}
		if c == '"' || c == '\'' {
			quote = c
			continue
		}
		if c == '[' {
			depth++
		} else if c == ']' {
			depth--
		}
	}
	return depth <= 0
}

func parseTOMLString(raw string) (string, bool) {
	raw = strings.TrimSpace(raw)
	if len(raw) < 2 {
		return "", false
	}
	if raw[0] == '"' {
		s, err := strconv.Unquote(raw)
		if err != nil {
			return "", false
		}
		return s, true
	}
	if raw[0] == '\'' && raw[len(raw)-1] == '\'' {
		inner := raw[1 : len(raw)-1]
		if strings.ContainsRune(inner, '\'') {
			return "", false
		}
		return inner, true
	}
	return "", false
}

func parseTOMLStringArray(raw string) ([]string, error) {
	raw = strings.TrimSpace(raw)
	if len(raw) < 2 || raw[0] != '[' || raw[len(raw)-1] != ']' {
		return nil, errors.New("expected a TOML array of strings")
	}
	body := strings.TrimSpace(raw[1 : len(raw)-1])
	if body == "" {
		return nil, nil
	}
	var out []string
	var cur strings.Builder
	var quote byte
	escaped := false
	flush := func() error {
		token := strings.TrimSpace(cur.String())
		cur.Reset()
		if token == "" {
			return nil
		}
		s, ok := parseTOMLString(token)
		if !ok {
			return fmt.Errorf("expected quoted string, got %q", token)
		}
		out = append(out, s)
		return nil
	}
	for i := 0; i < len(body); i++ {
		c := body[i]
		if escaped {
			cur.WriteByte(c)
			escaped = false
			continue
		}
		if c == '\\' && quote == '"' {
			cur.WriteByte(c)
			escaped = true
			continue
		}
		if quote != 0 {
			if c == quote {
				quote = 0
			}
			cur.WriteByte(c)
			continue
		}
		if c == '"' || c == '\'' {
			quote = c
			cur.WriteByte(c)
			continue
		}
		if c == ',' {
			if err := flush(); err != nil {
				return nil, err
			}
			continue
		}
		cur.WriteByte(c)
	}
	if err := flush(); err != nil {
		return nil, err
	}
	return out, nil
}

// IsValidAssetCopyRelPath checks that p is a non-empty relative path contained inside a project root.
func IsValidAssetCopyRelPath(p string) bool {
	if len(p) == 0 || len(p) > 512 || strings.ContainsAny(p, "\x00\r\n") {
		return false
	}
	if p[0] == '/' || p[0] == '\\' {
		return false
	}
	if len(p) >= 2 && ((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z')) && p[1] == ':' {
		return false
	}
	hasNormal := false
	for _, part := range strings.FieldsFunc(p, func(r rune) bool { return r == '/' || r == '\\' }) {
		if part == ".." {
			return false
		}
		if part != "" && part != "." {
			hasNormal = true
		}
	}
	return hasNormal
}

func splitTopLevelTOMLItems(body string) ([]string, error) {
	var items []string
	var cur strings.Builder
	bracketDepth := 0
	braceDepth := 0
	var quote byte
	escaped := false
	flush := func() {
		tok := strings.TrimSpace(cur.String())
		cur.Reset()
		if tok != "" {
			items = append(items, tok)
		}
	}
	for i := 0; i < len(body); i++ {
		c := body[i]
		if escaped {
			cur.WriteByte(c)
			escaped = false
			continue
		}
		if c == '\\' && quote == '"' {
			cur.WriteByte(c)
			escaped = true
			continue
		}
		if quote != 0 {
			if c == quote {
				quote = 0
			}
			cur.WriteByte(c)
			continue
		}
		if c == '"' || c == '\'' {
			quote = c
			cur.WriteByte(c)
			continue
		}
		switch c {
		case '[':
			bracketDepth++
		case ']':
			bracketDepth--
		case '{':
			braceDepth++
		case '}':
			braceDepth--
		case ',':
			if bracketDepth == 0 && braceDepth == 0 {
				flush()
				continue
			}
		}
		cur.WriteByte(c)
	}
	if bracketDepth != 0 || braceDepth != 0 || quote != 0 {
		return nil, errors.New("unterminated array/table/string literal")
	}
	flush()
	return items, nil
}

func parseTOMLArgvArray(raw string) ([][]string, error) {
	raw = strings.TrimSpace(raw)
	if len(raw) < 2 || raw[0] != '[' || raw[len(raw)-1] != ']' {
		return nil, errors.New("expected a TOML array of argv string arrays")
	}
	body := strings.TrimSpace(raw[1 : len(raw)-1])
	if body == "" {
		return [][]string{}, nil
	}
	items, err := splitTopLevelTOMLItems(body)
	if err != nil {
		return nil, err
	}
	out := make([][]string, 0, len(items))
	for idx, item := range items {
		argv, err := parseTOMLStringArray(item)
		if err != nil {
			return nil, fmt.Errorf("entry %d: %w", idx, err)
		}
		if len(argv) == 0 || argv[0] == "" || strings.ContainsAny(argv[0], "\x00\r\n") {
			return nil, fmt.Errorf("entry %d must be a non-empty argv array with a valid executable name", idx)
		}
		for _, a := range argv {
			if strings.ContainsRune(a, '\x00') {
				return nil, fmt.Errorf("entry %d contains NUL byte", idx)
			}
		}
		out = append(out, argv)
	}
	return out, nil
}

func parseTOMLExtraAssetCopies(raw string) ([]AssetCopySpec, error) {
	raw = strings.TrimSpace(raw)
	if len(raw) < 2 || raw[0] != '[' || raw[len(raw)-1] != ']' {
		return nil, errors.New("expected a TOML array of { src, dst } tables or \"src:dst\" strings")
	}
	body := strings.TrimSpace(raw[1 : len(raw)-1])
	if body == "" {
		return nil, nil
	}
	items, err := splitTopLevelTOMLItems(body)
	if err != nil {
		return nil, err
	}
	out := make([]AssetCopySpec, 0, len(items))
	for idx, item := range items {
		var src, dst string
		if strings.HasPrefix(item, "{") && strings.HasSuffix(item, "}") {
			inner := strings.TrimSpace(item[1 : len(item)-1])
			pairs, err := splitTopLevelTOMLItems(inner)
			if err != nil {
				return nil, fmt.Errorf("entry %d: %w", idx, err)
			}
			var hasSrc, hasDst bool
			for _, p := range pairs {
				eq := strings.IndexByte(p, '=')
				if eq < 0 {
					return nil, fmt.Errorf("entry %d: invalid table field %q", idx, p)
				}
				k := strings.TrimSpace(p[:eq])
				v, ok := parseTOMLString(strings.TrimSpace(p[eq+1:]))
				if !ok {
					return nil, fmt.Errorf("entry %d: %s must be a quoted string", idx, k)
				}
				switch k {
				case "src":
					src = v
					hasSrc = true
				case "dst":
					dst = v
					hasDst = true
				default:
					return nil, fmt.Errorf("entry %d: unknown key %q (expected only src and dst)", idx, k)
				}
			}
			if !hasSrc || !hasDst {
				return nil, fmt.Errorf("entry %d: both src and dst are required", idx)
			}
		} else if s, ok := parseTOMLString(item); ok {
			var found bool
			src, dst, found = strings.Cut(s, ":")
			if !found || strings.ContainsRune(dst, ':') {
				return nil, fmt.Errorf("entry %d: invalid copy spec %q (expected \"src:dst\")", idx, s)
			}
		} else {
			return nil, fmt.Errorf("entry %d: expected { src = \"...\", dst = \"...\" } or \"src:dst\"", idx)
		}
		if !IsValidAssetCopyRelPath(src) {
			return nil, fmt.Errorf("entry %d: invalid src path %q", idx, src)
		}
		if !IsValidAssetCopyRelPath(dst) {
			return nil, fmt.Errorf("entry %d: invalid dst path %q", idx, dst)
		}
		out = append(out, AssetCopySpec{Src: src, Dst: dst})
	}
	return out, nil
}

func editorConfigDir(override string) string {
	if override != "" {
		return override
	}
	if runtime.GOOS == "windows" {
		if appdata := os.Getenv("APPDATA"); appdata != "" {
			return filepath.Join(appdata, "Mercury")
		}
	} else {
		if xdg := os.Getenv("XDG_CONFIG_HOME"); xdg != "" {
			return filepath.Join(xdg, "mercury")
		}
		if home, err := os.UserHomeDir(); err == nil && home != "" {
			return filepath.Join(home, ".config", "mercury")
		}
	}
	cwd, _ := os.Getwd()
	return filepath.Join(cwd, ".mercury-editor")
}

// IsProjectTrusted checks whether projectRoot is explicitly listed under [trust] trusted in editor.cfg.
func IsProjectTrusted(projectRoot, configDirOverride string) bool {
	cfgPath := filepath.Join(editorConfigDir(configDirOverride), "editor.cfg")
	data, err := os.ReadFile(cfgPath)
	if err != nil {
		return false
	}
	canonRoot, err := weaklyCanonical(projectRoot)
	if err != nil {
		canonRoot = filepath.Clean(projectRoot)
	}
	section := ""
	lines := strings.Split(string(data), "\n")
	for i := 0; i < len(lines); i++ {
		line := strings.TrimSpace(stripTOMLComment(lines[i]))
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
		if section != "trust" && section != "trust.props" {
			continue
		}
		eq := strings.IndexByte(line, '=')
		if eq < 0 {
			continue
		}
		key := strings.TrimSpace(line[:eq])
		if key != "trusted" {
			continue
		}
		rawVal := strings.TrimSpace(line[eq+1:])
		if strings.HasPrefix(rawVal, "[") && !hasBalancedBrackets(rawVal) {
			for i+1 < len(lines) && !hasBalancedBrackets(rawVal) {
				i++
				rawVal += " " + strings.TrimSpace(stripTOMLComment(lines[i]))
			}
		}
		items, err := parseTOMLStringArray(rawVal)
		if err != nil {
			continue
		}
		for _, item := range items {
			if filepath.Clean(item) == filepath.Clean(canonRoot) {
				return true
			}
			if c, err := weaklyCanonical(item); err == nil && filepath.Clean(c) == filepath.Clean(canonRoot) {
				return true
			}
		}
	}
	return false
}

// RunPreBuildCommands executes argv arrays directly (NO shell) in projectRoot,
// strictly gated on editor.cfg project trust unless skipPreBuild is true.
func RunPreBuildCommands(ctx context.Context, projectRoot string, cmds [][]string, skipPreBuild bool, trustConfigDir string, stdout, stderr io.Writer) error {
	if skipPreBuild || len(cmds) == 0 {
		return nil
	}
	if !IsProjectTrusted(projectRoot, trustConfigDir) {
		return errors.New("this project is not trusted, so its [build.props] pre_build_commands were not run; trust the project in Mercury Editor (Project > Trust Project…) first, or pass --no-pre-build to skip")
	}
	for idx, argv := range cmds {
		if len(argv) == 0 || argv[0] == "" {
			return fmt.Errorf("invalid pre_build_commands[%d]: empty argv", idx)
		}
		cmd := exec.CommandContext(ctx, argv[0], argv[1:]...)
		cmd.Dir = projectRoot
		cmd.Stdout = stdout
		cmd.Stderr = stderr
		if err := cmd.Run(); err != nil {
			return fmt.Errorf("pre-build command %q failed: %w", strings.Join(argv, " "), err)
		}
	}
	return nil
}

func isContainedWithoutSymlinks(projectRoot, rel string) (string, error) {
	if !IsValidAssetCopyRelPath(rel) {
		return "", fmt.Errorf("path %q escapes project root", rel)
	}
	realRoot, err := weaklyCanonical(projectRoot)
	if err != nil {
		return "", err
	}
	cur := realRoot
	for _, part := range strings.FieldsFunc(rel, func(r rune) bool { return r == '/' || r == '\\' }) {
		if part == "" || part == "." {
			continue
		}
		cur = filepath.Join(cur, part)
		if st, err := os.Lstat(cur); err == nil {
			if st.Mode()&os.ModeSymlink != 0 {
				return "", fmt.Errorf("path %q traverses a symlink", rel)
			}
		} else if !errors.Is(err, os.ErrNotExist) {
			return "", err
		}
	}
	realCand, err := weaklyCanonical(cur)
	if err != nil {
		return "", err
	}
	relCheck, err := filepath.Rel(realRoot, realCand)
	if err != nil || relCheck == "." || relCheck == ".." || strings.HasPrefix(relCheck, ".."+string(filepath.Separator)) {
		return "", fmt.Errorf("path %q resolves outside project root", rel)
	}
	return cur, nil
}

// RunExtraAssetCopies copies files/directories listed in [build.props] extra_asset_copies,
// rejecting absolute paths, .. traversal, and symlink escapes.
func RunExtraAssetCopies(projectRoot string, copies []AssetCopySpec) error {
	for idx, spec := range copies {
		srcAbs, err := isContainedWithoutSymlinks(projectRoot, spec.Src)
		if err != nil {
			return fmt.Errorf("extra_asset_copies[%d].src: %w", idx, err)
		}
		dstAbs, err := isContainedWithoutSymlinks(projectRoot, spec.Dst)
		if err != nil {
			return fmt.Errorf("extra_asset_copies[%d].dst: %w", idx, err)
		}
		st, err := os.Lstat(srcAbs)
		if err != nil {
			return fmt.Errorf("extra_asset_copies[%d].src %q: %w", idx, spec.Src, err)
		}
		if st.Mode()&os.ModeSymlink != 0 {
			return fmt.Errorf("extra_asset_copies[%d].src %q must not be a symlink", idx, spec.Src)
		}
		if st.IsDir() {
			if dstAbs == srcAbs || strings.HasPrefix(dstAbs, srcAbs+string(filepath.Separator)) {
				return fmt.Errorf("extra_asset_copies[%d]: dst %q cannot be inside src %q", idx, spec.Dst, spec.Src)
			}
			err := filepath.WalkDir(srcAbs, func(path string, d fs.DirEntry, werr error) error {
				if werr != nil {
					return werr
				}
				if d.Type()&os.ModeSymlink != 0 {
					return fmt.Errorf("symlink %q inside extra_asset_copies source is not allowed", path)
				}
				relSub, err := filepath.Rel(srcAbs, path)
				if err != nil {
					return err
				}
				target := dstAbs
				if relSub != "." {
					target = filepath.Join(dstAbs, relSub)
				}
				if d.IsDir() {
					return os.MkdirAll(target, 0o755)
				}
				return copyRegularFile(path, target)
			})
			if err != nil {
				return fmt.Errorf("extra_asset_copies[%d]: %w", idx, err)
			}
		} else {
			if err := copyRegularFile(srcAbs, dstAbs); err != nil {
				return fmt.Errorf("extra_asset_copies[%d]: %w", idx, err)
			}
		}
	}
	return nil
}

func copyRegularFile(src, dst string) error {
	if st, err := os.Lstat(dst); err == nil && st.Mode()&os.ModeSymlink != 0 {
		return fmt.Errorf("destination %q must not be a symlink", dst)
	}
	data, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	return os.WriteFile(dst, data, 0o644)
}

func (c ProjectConfig) EffectiveGameTarget() string {
	if c.Target != "" {
		return c.Target
	}
	return ToTargetName(c.Name)
}

func (c ProjectConfig) EffectiveSystemsTarget() string {
	if c.SystemsTarget != "" {
		return c.SystemsTarget
	}
	return c.EffectiveGameTarget() + "_systems"
}

func cmakeEscape(s string) string {
	var b strings.Builder
	b.Grow(len(s))
	for i := 0; i < len(s); i++ {
		c := s[i]
		if c == '\\' || c == '"' || c == '$' || c == ';' {
			b.WriteByte('\\')
		}
		b.WriteByte(c)
	}
	return b.String()
}

// RenderCMakeLists produces the managed .mercury/cmake/CMakeLists.txt matching
// the Mercury Editor's project_scaffold.cc output.
func RenderCMakeLists(cfg ProjectConfig) (string, error) {
	projectName := ToTargetName(cfg.Name)
	gameTarget := cfg.EffectiveGameTarget()
	systemsTarget := cfg.EffectiveSystemsTarget()
	if !IsValidTargetName(projectName) || !IsValidTargetName(gameTarget) || !IsValidTargetName(systemsTarget) {
		return "", errors.New("invalid project or build target name")
	}
	absRoot, err := weaklyCanonical(cfg.Root)
	if err != nil {
		return "", err
	}
	escapedRoot := cmakeEscape(filepath.ToSlash(absRoot))

	var b strings.Builder
	fmt.Fprintf(&b, `# Generated by the Mercury Editor. Do not edit; this file is managed by
# the editor inside .mercury/cmake/ and regenerated automatically when the
# editor or project [build] settings change.
cmake_minimum_required(VERSION 3.25)
project(%s CXX)

find_package(Mercury CONFIG REQUIRED)

set(MERCURY_PROJECT_DIR "%s")

# Game code in %s/ is linked into the game executable.
mercury_add_game(%s PROJECT "${MERCURY_PROJECT_DIR}")
`, projectName, escapedRoot, cfg.SourceDir(), gameTarget)

	if len(cfg.Defines) > 0 {
		fmt.Fprintf(&b, "\ntarget_compile_definitions(%s PRIVATE", gameTarget)
		for _, def := range cfg.Defines {
			fmt.Fprintf(&b, "\n    \"%s\"", cmakeEscape(def))
		}
		b.WriteString("\n)\n")
	}

	if len(cfg.IncludeDirs) > 0 {
		fmt.Fprintf(&b, "\ntarget_include_directories(%s PRIVATE", gameTarget)
		for _, dir := range cfg.IncludeDirs {
			fmt.Fprintf(&b, "\n    \"${MERCURY_PROJECT_DIR}/%s\"", cmakeEscape(dir))
		}
		b.WriteString("\n)\n")
	}

	if len(cfg.Libraries) > 0 {
		fmt.Fprintf(&b, "\ntarget_link_libraries(%s PRIVATE", gameTarget)
		for _, lib := range cfg.Libraries {
			if isProjectRelativeLibrary(lib) {
				fmt.Fprintf(&b, "\n    \"${MERCURY_PROJECT_DIR}/%s\"", cmakeEscape(lib))
			} else {
				fmt.Fprintf(&b, "\n    \"%s\"", cmakeEscape(lib))
			}
		}
		b.WriteString("\n)\n")
	}

	return b.String(), nil
}

// ResolveSDKCmakeDir locates a directory containing MercuryConfig.cmake.
func ResolveSDKCmakeDir(explicit string) (string, error) {
	check := func(candidate string) string {
		if candidate == "" {
			return ""
		}
		if st, err := os.Stat(filepath.Join(candidate, "MercuryConfig.cmake")); err == nil && !st.IsDir() {
			if canon, err := weaklyCanonical(candidate); err == nil && canon != "" {
				return canon
			}
			return candidate
		}
		sub := filepath.Join(candidate, "cmake")
		if st, err := os.Stat(filepath.Join(sub, "MercuryConfig.cmake")); err == nil && !st.IsDir() {
			if canon, err := weaklyCanonical(sub); err == nil && canon != "" {
				return canon
			}
			return sub
		}
		return ""
	}

	if explicit != "" {
		if found := check(explicit); found != "" {
			return found, nil
		}
		return "", fmt.Errorf("MercuryConfig.cmake not found under --sdk %q", explicit)
	}

	if cur, err := sdk.CurrentPath(""); err == nil {
		if found := check(cur); found != "" {
			return found, nil
		}
	}

	var candidates []string
	addRepoCandidates := func(start string) {
		dir := start
		for dir != "" {
			if st, err := os.Stat(filepath.Join(dir, "CMakeLists.txt")); err == nil && !st.IsDir() {
				if _, err := os.Stat(filepath.Join(dir, "mercury")); err == nil {
					candidates = append(candidates,
						filepath.Join(dir, "build", "release", "dev-sdk"),
						filepath.Join(dir, "build", "debug", "dev-sdk"),
						filepath.Join(dir, "build", "release", "sdk", "cmake"),
						filepath.Join(dir, "build", "debug", "sdk", "cmake"),
					)
					return
				}
			}
			parent := filepath.Dir(dir)
			if parent == dir {
				return
			}
			dir = parent
		}
	}
	if self, err := os.Executable(); err == nil {
		if resolved, err := filepath.EvalSymlinks(self); err == nil {
			self = resolved
		}
		exeDir := filepath.Dir(self)
		candidates = append(candidates,
			filepath.Join(exeDir, "..", "Resources", "sdk", "cmake"),
			filepath.Join(exeDir, "sdk", "cmake"),
		)
		addRepoCandidates(exeDir)
	}
	if cwd, err := os.Getwd(); err == nil {
		addRepoCandidates(cwd)
	}
	switch runtime.GOOS {
	case "darwin":
		candidates = append(candidates,
			"/Applications/Mercury.app/Contents/Resources/sdk/cmake",
			"/Applications/Mercury Editor.app/Contents/Resources/sdk/cmake",
		)
		if home, err := os.UserHomeDir(); err == nil && home != "" {
			candidates = append(candidates,
				filepath.Join(home, "Applications", "Mercury.app", "Contents", "Resources", "sdk", "cmake"),
				filepath.Join(home, "Applications", "Mercury Editor.app", "Contents", "Resources", "sdk", "cmake"),
			)
		}
	case "linux":
		if xdg := os.Getenv("XDG_DATA_HOME"); xdg != "" {
			candidates = append(candidates, filepath.Join(xdg, "mercury", "editor", "sdk", "cmake"))
		}
		if home, err := os.UserHomeDir(); err == nil && home != "" {
			candidates = append(candidates, filepath.Join(home, ".local", "share", "mercury", "editor", "sdk", "cmake"))
		}
		candidates = append(candidates,
			"/opt/mercury/sdk/cmake",
			"/usr/local/share/mercury/editor/sdk/cmake",
		)
	case "windows":
		if local := os.Getenv("LOCALAPPDATA"); local != "" {
			candidates = append(candidates, filepath.Join(local, "Mercury", "Editor", "sdk", "cmake"))
		}
		if pf := os.Getenv("ProgramFiles"); pf != "" {
			candidates = append(candidates, filepath.Join(pf, "Mercury", "sdk", "cmake"))
		}
	}

	for _, c := range candidates {
		if found := check(c); found != "" {
			return found, nil
		}
	}
	return "", errors.New("could not locate a Mercury SDK (install one with `mercury sdk install`, set MERCURY_SDK, or pass --sdk)")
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
	return os.MkdirAll(dir, 0o755)
}

func ensureProjectCmakeDir(projectRoot string) (string, error) {
	cache := filepath.Join(projectRoot, ".mercury")
	if err := ensureRealDir(cache); err != nil {
		return "", err
	}
	cmakeDir := filepath.Join(cache, "cmake")
	if err := ensureRealDir(cmakeDir); err != nil {
		return "", err
	}
	return cmakeDir, nil
}

func ensureProjectBuildDir(projectRoot, config string) (string, error) {
	cache := filepath.Join(projectRoot, ".mercury")
	if err := ensureRealDir(cache); err != nil {
		return "", err
	}
	buildRoot := filepath.Join(cache, "build")
	if err := ensureRealDir(buildRoot); err != nil {
		return "", err
	}
	dir := filepath.Join(buildRoot, config)
	st, err := os.Lstat(dir)
	if err == nil {
		if st.Mode()&os.ModeSymlink != 0 || !st.IsDir() {
			return "", fmt.Errorf("%s is a symlink or not a directory", dir)
		}
		markerSt, merr := os.Lstat(filepath.Join(dir, editorBuildMarker))
		if merr != nil || !markerSt.Mode().IsRegular() {
			return "", fmt.Errorf("%s contains build output not created by Mercury; remove it or pass --clean", dir)
		}
		return dir, nil
	}
	if !errors.Is(err, os.ErrNotExist) {
		return "", err
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", err
	}
	marker := filepath.Join(dir, editorBuildMarker)
	if err := os.WriteFile(marker, []byte("Generated by the Mercury Editor. This folder may be deleted.\n"), 0o644); err != nil {
		return "", err
	}
	return dir, nil
}

func writeIfChanged(path, content string) error {
	if st, err := os.Lstat(path); err == nil {
		if st.Mode()&os.ModeSymlink != 0 {
			return fmt.Errorf("%s is a symlink", path)
		}
		if existing, err := os.ReadFile(path); err == nil && bytes.Equal(existing, []byte(content)) {
			return nil
		}
	}
	return os.WriteFile(path, []byte(content), 0o644)
}

func readCMakeCacheValue(cacheFile, key string) string {
	data, err := os.ReadFile(cacheFile)
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(string(data), "\n") {
		line = strings.TrimRight(line, "\r")
		if line == "" || line[0] == '#' || line[0] == '/' {
			continue
		}
		colon := strings.IndexByte(line, ':')
		eq := strings.IndexByte(line, '=')
		if colon < 0 || eq < colon {
			continue
		}
		if line[:colon] == key {
			return line[eq+1:]
		}
	}
	return ""
}

func samePath(a, b string) bool {
	ra, errA := filepath.EvalSymlinks(a)
	rb, errB := filepath.EvalSymlinks(b)
	if errA == nil && errB == nil {
		return filepath.Clean(ra) == filepath.Clean(rb)
	}
	return filepath.Clean(a) == filepath.Clean(b)
}

func cacheSourceOrSDKChanged(sourceDir, buildDir, sdkCmakeDir string) bool {
	cache := filepath.Join(buildDir, "CMakeCache.txt")
	if home := readCMakeCacheValue(cache, "CMAKE_HOME_DIRECTORY"); home != "" && !samePath(home, sourceDir) {
		return true
	}
	if sdkCmakeDir != "" {
		if cachedSDK := readCMakeCacheValue(cache, "Mercury_DIR"); cachedSDK != "" && !samePath(cachedSDK, sdkCmakeDir) {
			return true
		}
	}
	return false
}

func normalizeCMakeBool(val string) string {
	switch strings.ToUpper(strings.TrimSpace(val)) {
	case "1", "ON", "YES", "TRUE", "Y":
		return "ON"
	case "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND":
		return "OFF"
	default:
		return strings.ToUpper(strings.TrimSpace(val))
	}
}

func needsConfigure(sourceDir, buildDir, sdkCmakeDir, desiredSystemsOpt string) bool {
	cache := filepath.Join(buildDir, "CMakeCache.txt")
	ninja := filepath.Join(buildDir, "build.ninja")
	if _, err := os.Stat(cache); err != nil {
		return true
	}
	ninjaInfo, err := os.Stat(ninja)
	if err != nil {
		return true
	}
	if cacheSourceOrSDKChanged(sourceDir, buildDir, sdkCmakeDir) {
		return true
	}
	if desiredSystemsOpt != "" {
		if cachedSys := readCMakeCacheValue(cache, "MERCURY_BUILD_EDITOR_SYSTEMS"); cachedSys != "" {
			if normalizeCMakeBool(cachedSys) != normalizeCMakeBool(desiredSystemsOpt) {
				return true
			}
		}
	}
	// Compare against build.ninja rather than CMakeCache.txt: CMake writes
	// CMakeCache.txt with copy-if-different, so an in-place reconfigure updates
	// build.ninja without advancing CMakeCache.txt's mtime.
	stampTime := ninjaInfo.ModTime()
	checkFiles := []string{
		filepath.Join(sourceDir, "CMakeLists.txt"),
	}
	if sdkCmakeDir != "" {
		checkFiles = append(checkFiles,
			filepath.Join(sdkCmakeDir, "MercuryConfig.cmake"),
			filepath.Join(sdkCmakeDir, "MercuryGame.cmake"),
		)
	}
	for _, f := range checkFiles {
		if info, err := os.Stat(f); err == nil && info.ModTime().After(stampTime) {
			return true
		}
	}
	return false
}

func cleanStaleConfigure(sourceDir, buildDir, sdkCmakeDir string) {
	if _, err := os.Stat(filepath.Join(buildDir, "build.ninja")); err != nil {
		_ = os.Remove(filepath.Join(buildDir, "CMakeCache.txt"))
		_ = os.RemoveAll(filepath.Join(buildDir, "CMakeFiles"))
		return
	}
	if cacheSourceOrSDKChanged(sourceDir, buildDir, sdkCmakeDir) {
		_ = os.Remove(filepath.Join(buildDir, "CMakeCache.txt"))
		_ = os.Remove(filepath.Join(buildDir, "build.ninja"))
		_ = os.RemoveAll(filepath.Join(buildDir, "CMakeFiles"))
	}
}

func isJSONCompilationDatabase(data []byte) bool {
	trimmed := bytes.TrimSpace(data)
	if len(trimmed) < 2 || trimmed[0] != '[' || trimmed[len(trimmed)-1] != ']' {
		return false
	}
	var entries []map[string]any
	if err := json.Unmarshal(trimmed, &entries); err != nil {
		return false
	}
	for _, e := range entries {
		if _, hasFile := e["file"]; !hasFile {
			return false
		}
		if _, hasDir := e["directory"]; !hasDir {
			return false
		}
	}
	return true
}

func refreshCompileCommandsLink(projectRoot, buildDir string) {
	refreshCompileCommandsLinkForOS(runtime.GOOS, projectRoot, buildDir)
}

func refreshCompileCommandsLinkForOS(goos, projectRoot, buildDir string) {
	db := filepath.Join(buildDir, "compile_commands.json")
	st, err := os.Lstat(db)
	if err != nil || !st.Mode().IsRegular() {
		return
	}
	link := filepath.Join(projectRoot, "compile_commands.json")
	if lst, err := os.Lstat(link); err == nil {
		if lst.IsDir() {
			return
		}
		if lst.Mode()&os.ModeSymlink != 0 {
			_ = os.Remove(link)
		} else if goos == "windows" {
			// On Windows, Mercury writes a regular file copy instead of a symlink.
			// Allow updating it on subsequent builds when it is a valid JSON
			// compilation database, while refusing to clobber unrelated user files.
			existing, rerr := os.ReadFile(link)
			if rerr != nil || !isJSONCompilationDatabase(existing) {
				return
			}
			data, derr := os.ReadFile(db)
			if derr != nil || bytes.Equal(existing, data) {
				return
			}
			_ = os.WriteFile(link, data, 0o644)
			return
		} else {
			return // never overwrite a user-owned regular file on POSIX
		}
	}
	if goos == "windows" {
		if data, err := os.ReadFile(db); err == nil {
			_ = os.WriteFile(link, data, 0o644)
		}
		return
	}
	rel, err := filepath.Rel(projectRoot, db)
	if err != nil {
		rel = db
	}
	_ = os.Symlink(rel, link)
}

// HasSystemSources reports whether projectRoot/extensionsDir contains at least
// one .cc or .cpp editor extension source file.
func HasSystemSources(projectRoot, extensionsDir string) bool {
	root := filepath.Join(projectRoot, extensionsDir)
	info, err := os.Stat(root)
	if err != nil || !info.IsDir() {
		return false
	}
	found := false
	_ = filepath.WalkDir(root, func(_ string, d fs.DirEntry, err error) error {
		if err != nil || found {
			return nil
		}
		if d.IsDir() {
			return nil
		}
		if d.Type().IsRegular() {
			ext := strings.ToLower(filepath.Ext(d.Name()))
			if ext == ".cc" || ext == ".cpp" {
				found = true
				return filepath.SkipAll
			}
		}
		return nil
	})
	return found
}

// Build generates .mercury/cmake/CMakeLists.txt, configures CMake if needed,
// and compiles the project's game or editor-systems target.
func Build(ctx context.Context, opts Options) (Result, error) {
	if opts.Stdout == nil {
		opts.Stdout = os.Stdout
	}
	if opts.Stderr == nil {
		opts.Stderr = os.Stderr
	}
	config := strings.ToLower(strings.TrimSpace(opts.Config))
	if config == "" {
		config = "debug"
	}
	var cmakeBuildType string
	switch config {
	case "debug":
		cmakeBuildType = "Debug"
	case "release":
		cmakeBuildType = "Release"
	default:
		return Result{}, fmt.Errorf("invalid --config %q (expected debug or release)", opts.Config)
	}

	mproj, err := ResolveProjectFile(opts.ProjectPath)
	if err != nil {
		return Result{}, err
	}
	cfg, err := ParseProjectFile(mproj)
	if err != nil {
		return Result{}, err
	}
	if cfg.Target == "" && opts.Target == "" {
		return Result{}, fmt.Errorf("%s has no [build] target (data-only project)", mproj)
	}

	if err := RunPreBuildCommands(ctx, cfg.Root, cfg.EffectivePreBuildCommands(), opts.SkipPreBuild, opts.TrustConfigDir, opts.Stdout, opts.Stderr); err != nil {
		return Result{
			Project:     cfg.File,
			ProjectRoot: cfg.Root,
			Config:      config,
		}, err
	}
	if err := RunExtraAssetCopies(cfg.Root, cfg.ExtraAssetCopies); err != nil {
		return Result{
			Project:     cfg.File,
			ProjectRoot: cfg.Root,
			Config:      config,
		}, err
	}

	systemsTarget := cfg.EffectiveSystemsTarget()
	target := opts.Target
	if target == "" {
		if opts.Systems {
			target = systemsTarget
		} else {
			target = cfg.EffectiveGameTarget()
		}
	}
	if !IsValidTargetName(target) {
		return Result{}, fmt.Errorf("invalid target name %q", target)
	}

	wantSystems := opts.Systems || target == systemsTarget
	if wantSystems && !HasSystemSources(cfg.Root, cfg.ExtensionsDir()) {
		return Result{
			Project:     cfg.File,
			ProjectRoot: cfg.Root,
			Config:      config,
			Target:      target,
			Skipped:     true,
			Message:     fmt.Sprintf("no editor system sources found in %s/; nothing to build", cfg.ExtensionsDir()),
		}, nil
	}

	sdkCmakeDir, err := ResolveSDKCmakeDir(opts.SDKDir)
	if err != nil {
		return Result{}, err
	}

	legacyWarned := false
	if _, err := os.Lstat(filepath.Join(cfg.Root, "CMakeLists.txt")); err == nil {
		legacyWarned = true
		fmt.Fprintf(opts.Stderr, "warning: ignoring legacy CMakeLists.txt in %s; Mercury manages CMake in .mercury/cmake/\n", cfg.Root)
	}

	cmakeDir, err := ensureProjectCmakeDir(cfg.Root)
	if err != nil {
		return Result{}, err
	}
	cmakeText, err := RenderCMakeLists(cfg)
	if err != nil {
		return Result{}, err
	}
	if err := writeIfChanged(filepath.Join(cmakeDir, "CMakeLists.txt"), cmakeText); err != nil {
		return Result{}, err
	}

	if opts.Clean {
		// Verify parent directories are real (not symlinks) before removing staleDir.
		// Do not require editorBuildMarker here because ensureProjectBuildDir
		// explicitly instructs users to pass --clean to replace unmarked build dirs.
		cacheDir := filepath.Join(cfg.Root, ".mercury")
		buildRoot := filepath.Join(cacheDir, "build")
		for _, parent := range []string{cacheDir, buildRoot} {
			if pst, err := os.Lstat(parent); err == nil {
				if pst.Mode()&os.ModeSymlink != 0 || !pst.IsDir() {
					return Result{}, fmt.Errorf("%s is a symlink or not a directory", parent)
				}
			}
		}
		staleDir := filepath.Join(buildRoot, config)
		if st, err := os.Lstat(staleDir); err == nil && st.Mode()&os.ModeSymlink == 0 && st.IsDir() {
			if err := os.RemoveAll(staleDir); err != nil {
				return Result{}, err
			}
		}
	}

	buildDir, err := ensureProjectBuildDir(cfg.Root, config)
	if err != nil {
		return Result{}, err
	}

	res := Result{
		Project:      cfg.File,
		ProjectRoot:  cfg.Root,
		Config:       config,
		Target:       target,
		CmakeDir:     cmakeDir,
		BuildDir:     buildDir,
		SDKCmakeDir:  sdkCmakeDir,
		LegacyWarned: legacyWarned,
	}

	desiredSystemsOpt := "ON"
	if config == "release" && !wantSystems {
		desiredSystemsOpt = "OFF"
	}

	if needsConfigure(cmakeDir, buildDir, sdkCmakeDir, desiredSystemsOpt) {
		cleanStaleConfigure(cmakeDir, buildDir, sdkCmakeDir)
		cfgArgs := []string{
			"-S", cmakeDir,
			"-B", buildDir,
			"-G", "Ninja",
			"-DCMAKE_BUILD_TYPE=" + cmakeBuildType,
			"-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
			"-DMercury_DIR=" + sdkCmakeDir,
			"-DMERCURY_BUILD_EDITOR_SYSTEMS=" + desiredSystemsOpt,
		}
		if runtime.GOOS == "darwin" {
			cfgArgs = append(cfgArgs, "-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0")
		}
		if launcher := os.Getenv("CMAKE_C_COMPILER_LAUNCHER"); launcher != "" {
			cfgArgs = append(cfgArgs, "-DCMAKE_C_COMPILER_LAUNCHER="+launcher)
		}
		if launcher := os.Getenv("CMAKE_CXX_COMPILER_LAUNCHER"); launcher != "" {
			cfgArgs = append(cfgArgs, "-DCMAKE_CXX_COMPILER_LAUNCHER="+launcher)
		}
		cmd := exec.CommandContext(ctx, "cmake", cfgArgs...)
		cmd.Dir = cfg.Root
		cmd.Stdout = opts.Stdout
		cmd.Stderr = opts.Stderr
		if err := cmd.Run(); err != nil {
			return res, fmt.Errorf("cmake configure failed: %w", err)
		}
		res.Configured = true
		if config == "debug" {
			refreshCompileCommandsLink(cfg.Root, buildDir)
		}
	}

	if !opts.ConfigureOnly {
		buildArgs := []string{"--build", buildDir, "--target", target}
		if opts.Jobs > 0 {
			buildArgs = append(buildArgs, "--parallel", strconv.Itoa(opts.Jobs))
		}
		cmd := exec.CommandContext(ctx, "cmake", buildArgs...)
		cmd.Dir = cfg.Root
		cmd.Stdout = opts.Stdout
		cmd.Stderr = opts.Stderr
		if err := cmd.Run(); err != nil {
			return res, fmt.Errorf("cmake build failed: %w", err)
		}
		res.Built = true
		if config == "debug" {
			refreshCompileCommandsLink(cfg.Root, buildDir)
		}
		if wantSystems {
			res.OutputPath = filepath.Join(cfg.Root, ".mercury", "systems")
		} else {
			exe := filepath.Join(buildDir, "bin", target)
			if runtime.GOOS == "windows" {
				exe += ".exe"
			}
			res.OutputPath = exe
			refreshScriptSchema(ctx, cfg.File, cfg.Root, exe, opts.Stderr)
		}
	}

	return res, nil
}

func refreshScriptSchema(ctx context.Context, mprojFile, projectRoot, exe string, stderr io.Writer) {
	info, err := os.Stat(exe)
	if err != nil || info.IsDir() {
		return
	}
	cacheDir := filepath.Join(projectRoot, ".mercury")
	if err := ensureRealDir(cacheDir); err != nil {
		return
	}
	schemaPath := filepath.Join(cacheDir, "scripts.mschema")
	if lst, err := os.Lstat(schemaPath); err == nil && lst.Mode()&os.ModeSymlink != 0 {
		_ = os.Remove(schemaPath)
	}
	cmd := exec.CommandContext(ctx, exe, mprojFile, "--dump-schema", schemaPath)
	cmd.Dir = projectRoot
	if out, err := cmd.CombinedOutput(); err != nil && stderr != nil {
		msg := strings.TrimSpace(string(out))
		if msg != "" {
			fmt.Fprintf(stderr, "warning: could not refresh .mercury/scripts.mschema: %v (%s)\n", err, msg)
		} else {
			fmt.Fprintf(stderr, "warning: could not refresh .mercury/scripts.mschema: %v\n", err)
		}
	}
}
