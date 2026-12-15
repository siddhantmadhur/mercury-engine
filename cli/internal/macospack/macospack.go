// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package macospack assembles, signs, verifies, and archives self-contained
// macOS .app bundles for Mercury games and the Mercury app.
package macospack

import (
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"git.smadhur.dev/mercury/cli/internal/sdk"
)

const (
	// DefaultEditorName is the default macOS .app bundle and display name.
	DefaultEditorName = "Mercury"
	// DefaultEditorCopyright is written to NSHumanReadableCopyright for editor bundles.
	DefaultEditorCopyright = "Copyright © 2026 Siddhant Madhur"
	// DefaultGitLabProjectAPI is queried for the project's avatar_url when
	// packaging the editor without an explicit --icon path.
	DefaultGitLabProjectAPI = "https://git.smadhur.dev/api/v4/projects/mercury%2Fmercury"
)

// RuntimeOptions supplies pre-bundled dylibs and Vulkan ICD manifest from an
// already-packaged Mercury.app so packaging a game needs no engine
// checkout or Homebrew scan.
type RuntimeOptions struct {
	LibraryList   string `json:"library_list,omitempty"`
	FrameworksDir string `json:"frameworks_dir,omitempty"`
	ICDManifest   string `json:"icd_manifest,omitempty"`
}

// Options configures macOS .app bundle creation.
type Options struct {
	Target           string          `json:"target,omitempty"` // "player" (default) or "editor"
	ProjectPath      string          `json:"project_path,omitempty"`
	RepoRoot         string          `json:"repo_root,omitempty"`
	Name             string          `json:"name,omitempty"`
	DisplayName      string          `json:"display_name,omitempty"`
	Publisher        string          `json:"publisher,omitempty"`
	BundleID         string          `json:"bundle_id,omitempty"`
	Version          string          `json:"version,omitempty"`
	MinMacOS         string          `json:"min_macos,omitempty"`
	OutputDir        string          `json:"output_dir,omitempty"`
	IconPath         string          `json:"icon_path,omitempty"`
	Executable       string          `json:"executable,omitempty"`
	Identity         string          `json:"identity,omitempty"`
	NoSign           bool            `json:"no_sign,omitempty"`
	PacksDir         string          `json:"packs_dir,omitempty"`
	SkipBuild        bool            `json:"skip_build,omitempty"`
	BuildDir         string          `json:"build_dir,omitempty"`
	NoEngineLibs     bool            `json:"no_engine_libs,omitempty"`
	PrebuiltSDKDir   string          `json:"prebuilt_sdk_dir,omitempty"`
	StripSDK         bool            `json:"strip_sdk,omitempty"`
	Zip              bool            `json:"zip,omitempty"`
	Verbose          bool            `json:"verbose,omitempty"`
	NoDefaultIcon    bool            `json:"no_default_icon,omitempty"`
	GitLabProjectAPI string          `json:"gitlab_project_api,omitempty"`
	Runtime          *RuntimeOptions `json:"runtime,omitempty"`

	// LogFn receives human-readable progress lines when non-nil.
	LogFn func(line string) `json:"-"`
}

// Result reports the generated bundle artifacts and log lines.
type Result struct {
	AppDir     string   `json:"app_dir"`
	ZipPath    string   `json:"zip_path,omitempty"`
	BundleName string   `json:"bundle_name"`
	Slug       string   `json:"slug"`
	BundleID   string   `json:"bundle_id"`
	Version    string   `json:"version"`
	Target     string   `json:"target"`
	Log        []string `json:"log,omitempty"`
}

var (
	versionRe  = regexp.MustCompile(`^[0-9A-Za-z][0-9A-Za-z.+_-]*$`)
	bundleVRe  = regexp.MustCompile(`^(\d+(?:\.\d+)*)(?:$|[+-])`)
	dotsOnlyRe = regexp.MustCompile(`^\.+$`)
	slugRe     = regexp.MustCompile(`[^a-z0-9]+`)
	rpathRe    = regexp.MustCompile(`(?s)cmd LC_RPATH.*?\n\s*cmdsize \d+\n\s*path (.+?) \(offset`)
)

// Slugify mirrors ReleaseBuild::Slugify: lowercase ASCII alphanumerics separated
// by single dashes, falling back to "game".
func Slugify(text string) string {
	lower := strings.ToLower(text)
	clean := slugRe.ReplaceAllString(lower, "-")
	clean = strings.Trim(clean, "-")
	if clean == "" {
		return "game"
	}
	return clean
}

// BundleExecutableName returns the CFBundleExecutable binary name inside
// Contents/MacOS. Editor bundles always use "mercury_editor" so they never
// collide with the bundled "mercury" CLI or "mercury_player".
func BundleExecutableName(target, name string) string {
	if target == "editor" {
		return "mercury_editor"
	}
	return Slugify(name)
}

// SanitizeBundleName strips path separators, colons, control chars, and leading
// dots/dashes/whitespace so an untrusted project name cannot escape outputDir.
func SanitizeBundleName(raw string) string {
	var b strings.Builder
	b.Grow(len(raw))
	for i := 0; i < len(raw); i++ {
		c := raw[i]
		if c < 0x20 || c == '/' || c == '\\' || c == ':' {
			b.WriteByte('-')
		} else {
			b.WriteByte(c)
		}
	}
	clean := strings.TrimSpace(b.String())
	clean = strings.TrimLeft(clean, ".- \t\r\n")
	clean = strings.TrimRight(clean, " \t\r\n")
	if clean == "" {
		return "Game"
	}
	return clean
}

// ValidateOptions normalizes defaults and checks bundle naming/version/target.
func ValidateOptions(opts Options) (Options, error) {
	if opts.Target == "" {
		opts.Target = "player"
	}
	if opts.Target == "macos" {
		opts.Target = "player"
	}
	if opts.Target != "player" && opts.Target != "editor" {
		return opts, fmt.Errorf("--target must be player or editor (got %q)", opts.Target)
	}
	if opts.Name != "" {
		for i := 0; i < len(opts.Name); i++ {
			c := opts.Name[i]
			if c < 0x20 || c == '/' || c == '\\' || c == ':' {
				return opts, errors.New("--name may not contain '/', '\\', ':' or control characters")
			}
		}
		if dotsOnlyRe.MatchString(opts.Name) {
			return opts, errors.New("--name may not be '.' or '..'")
		}
	}
	if opts.Version == "" {
		opts.Version = "1.0.0"
	}
	if !versionRe.MatchString(opts.Version) {
		return opts, errors.New("--version may only contain letters, digits and . + _ -")
	}
	if opts.MinMacOS == "" {
		opts.MinMacOS = "26.0"
	}
	if opts.Identity == "" {
		opts.Identity = "-"
	}
	if opts.Target == "player" && strings.TrimSpace(opts.PacksDir) == "" {
		return opts, errors.New("player packaging requires PacksDir containing .mpack and .mindex archives")
	}
	return opts, nil
}

// ProjectNameFromFile reads [project] name = "..." from a .mproj file.
func ProjectNameFromFile(path string) string {
	f, err := os.Open(path)
	if err != nil {
		return ""
	}
	defer f.Close()

	section := ""
	scanner := bufio.NewScanner(f)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if strings.HasPrefix(line, "[") && strings.HasSuffix(line, "]") {
			section = strings.TrimSpace(line[1 : len(line)-1])
			continue
		}
		if section == "project" && strings.HasPrefix(line, "name") {
			rest := strings.TrimSpace(strings.TrimPrefix(line, "name"))
			if !strings.HasPrefix(rest, "=") {
				continue
			}
			val := strings.TrimSpace(strings.TrimPrefix(rest, "="))
			if len(val) >= 2 && val[0] == '"' {
				if end := strings.IndexByte(val[1:], '"'); end >= 0 {
					return val[1 : 1+end]
				}
			}
		}
	}
	return ""
}

// XMLAttrEscape escapes text for XML plist <string> bodies.
func xmlEscape(text string) string {
	r := strings.NewReplacer(
		"&", "&amp;",
		"<", "&lt;",
		">", "&gt;",
		`"`, "&quot;",
	)
	return r.Replace(text)
}

// RenderInfoPlist generates Contents/Info.plist XML for the bundle.
func RenderInfoPlist(target, slug, bundleID, displayName, version, minMacOS, publisher, iconFile string) string {
	bundleVersion := "1"
	if m := bundleVRe.FindStringSubmatch(version); len(m) == 2 {
		bundleVersion = m[1]
	}
	category := "public.app-category.games"
	if target == "editor" {
		category = "public.app-category.developer-tools"
	}
	var iconEntry, copyrightEntry string
	if iconFile != "" {
		iconEntry = fmt.Sprintf("    <key>CFBundleIconFile</key>\n    <string>%s</string>\n", xmlEscape(iconFile))
	}
	if publisher != "" {
		copyrightEntry = fmt.Sprintf("    <key>NSHumanReadableCopyright</key>\n    <string>%s</string>\n", xmlEscape(publisher))
	}
	return fmt.Sprintf(`<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleExecutable</key>
    <string>%s</string>
    <key>CFBundleIdentifier</key>
    <string>%s</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>%s</string>
    <key>CFBundleDisplayName</key>
    <string>%s</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>%s</string>
    <key>CFBundleVersion</key>
    <string>%s</string>
    <key>LSMinimumSystemVersion</key>
    <string>%s</string>
    <key>LSApplicationCategoryType</key>
    <string>%s</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSSupportsAutomaticGraphicsSwitching</key>
    <true/>
%s%s</dict>
</plist>
`,
		xmlEscape(slug),
		xmlEscape(bundleID),
		xmlEscape(displayName),
		xmlEscape(displayName),
		xmlEscape(version),
		xmlEscape(bundleVersion),
		xmlEscape(minMacOS),
		category,
		copyrightEntry,
		iconEntry,
	)
}

// RewriteMoltenVKManifest parses an ICD JSON manifest, returns its
// ICD.library_path, and rewrites ICD.library_path to newLibPath in formatted JSON.
func RewriteMoltenVKManifest(raw []byte, newLibPath string) (origLibPath string, rewritten []byte, err error) {
	var manifest map[string]any
	if err := json.Unmarshal(raw, &manifest); err != nil {
		return "", nil, err
	}
	icd, _ := manifest["ICD"].(map[string]any)
	if icd == nil {
		return "", nil, errors.New("manifest missing ICD object")
	}
	orig, _ := icd["library_path"].(string)
	if orig == "" {
		return "", nil, errors.New("manifest missing ICD.library_path")
	}
	icd["library_path"] = newLibPath
	out, err := json.MarshalIndent(manifest, "", "   ")
	if err != nil {
		return "", nil, err
	}
	out = append(out, '\n')
	return orig, out, nil
}

// IsSystemLibrary reports whether a Mach-O install name points to macOS system
// frameworks or libraries shipped with the OS.
func IsSystemLibrary(path string) bool {
	return strings.HasPrefix(path, "/System/") || strings.HasPrefix(path, "/usr/lib/")
}

// ParseOtoolDependencies extracts library paths from `otool -L` output.
func ParseOtoolDependencies(output string) []string {
	var deps []string
	scanner := bufio.NewScanner(strings.NewReader(output))
	for scanner.Scan() {
		line := scanner.Text()
		if !strings.HasPrefix(line, "\t") && !strings.HasPrefix(line, " ") {
			continue
		}
		trimmed := strings.TrimSpace(line)
		idx := strings.Index(trimmed, " (compatibility")
		if idx <= 0 {
			continue
		}
		deps = append(deps, trimmed[:idx])
	}
	return deps
}

// ParseOtoolRpaths extracts LC_RPATH entries from `otool -l` output.
func ParseOtoolRpaths(output string) []string {
	matches := rpathRe.FindAllStringSubmatch(output, -1)
	var rpaths []string
	for _, m := range matches {
		if len(m) == 2 {
			rpaths = append(rpaths, strings.TrimSpace(m[1]))
		}
	}
	return rpaths
}

// VersionCmp compares dotted version strings numerically (-1, 0, or 1).
func VersionCmp(a, b string) int {
	left := strings.Split(a, ".")
	right := strings.Split(b, ".")
	n := len(left)
	if len(right) > n {
		n = len(right)
	}
	for i := 0; i < n; i++ {
		var x, y int
		if i < len(left) {
			x, _ = strconv.Atoi(left[i])
		}
		if i < len(right) {
			y, _ = strconv.Atoi(right[i])
		}
		if x < y {
			return -1
		}
		if x > y {
			return 1
		}
	}
	return 0
}

type packager struct {
	opts Options
	res  Result

	repoRoot     string
	buildDir     string
	buildBin     string
	materialsDir string
	outputDir    string
	appDir       string
	contentsDir  string
	macosDir     string
	resDir       string
	fwDir        string

	name        string
	displayName string
	publisher   string
	slug        string
	bundleID    string
	projectRoot string
	projectName string

	exePath    string
	playerPath string
	iconFile   string

	moltenvkName    string
	bundledBySource map[string]string
	bundledByName   map[string]string
	toProcess       []string
}

func (p *packager) log(format string, args ...any) {
	line := fmt.Sprintf(format, args...)
	p.res.Log = append(p.res.Log, line)
	if p.opts.LogFn != nil {
		p.opts.LogFn(line)
	}
}

func (p *packager) detail(format string, args ...any) {
	if !p.opts.Verbose {
		return
	}
	line := "    " + fmt.Sprintf(format, args...)
	p.res.Log = append(p.res.Log, line)
	if p.opts.LogFn != nil {
		p.opts.LogFn(line)
	}
}

func (p *packager) runCmd(name string, args ...string) error {
	p.detail("%s", formatCmd(name, args...))
	cmd := exec.Command(name, args...)
	var out bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &out
	if err := cmd.Run(); err != nil {
		msg := strings.TrimSpace(out.String())
		if msg != "" {
			return fmt.Errorf("command failed: %s %s: %w (%s)", name, strings.Join(args, " "), err, msg)
		}
		return fmt.Errorf("command failed: %s %s: %w", name, strings.Join(args, " "), err)
	}
	return nil
}

type streamLogWriter struct {
	mu    sync.Mutex
	logFn func(string)
	buf   strings.Builder
	all   bytes.Buffer
}

func (w *streamLogWriter) Write(p []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	w.all.Write(p)
	if w.logFn != nil {
		w.buf.Write(p)
		for {
			s := w.buf.String()
			idx := strings.IndexByte(s, '\n')
			if idx < 0 {
				break
			}
			w.logFn(strings.TrimRight(s[:idx], "\r"))
			w.buf.Reset()
			w.buf.WriteString(s[idx+1:])
		}
	}
	return len(p), nil
}

func (w *streamLogWriter) Flush() {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.logFn != nil && w.buf.Len() > 0 {
		line := strings.TrimRight(w.buf.String(), "\r")
		if line != "" {
			w.logFn(line)
		}
		w.buf.Reset()
	}
}

func (p *packager) runCmdStream(name string, args ...string) error {
	p.detail("%s", formatCmd(name, args...))
	cmd := exec.Command(name, args...)
	w := &streamLogWriter{logFn: p.opts.LogFn}
	cmd.Stdout = w
	cmd.Stderr = w
	err := cmd.Run()
	w.Flush()
	if err != nil {
		msg := strings.TrimSpace(w.all.String())
		if msg != "" {
			return fmt.Errorf("command failed: %s %s: %w (%s)", name, strings.Join(args, " "), err, msg)
		}
		return fmt.Errorf("command failed: %s %s: %w", name, strings.Join(args, " "), err)
	}
	return nil
}

func (p *packager) captureCmd(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("%s %s: %w", name, strings.Join(args, " "), err)
	}
	return string(out), nil
}

func formatCmd(name string, args ...string) string {
	parts := make([]string, 0, 1+len(args))
	parts = append(parts, name)
	for _, a := range args {
		if strings.ContainsAny(a, " \t") {
			parts = append(parts, "'"+a+"'")
		} else {
			parts = append(parts, a)
		}
	}
	return strings.Join(parts, " ")
}

// Package builds or collects executables, assembles a self-contained .app bundle,
// bundles dylib dependencies, signs and verifies the bundle, and optionally zips it.
func Package(opts Options) (Result, error) {
	if runtime.GOOS != "darwin" {
		return Result{}, errors.New("macOS packaging is only supported on macOS")
	}

	opts, err := ValidateOptions(opts)
	if err != nil {
		return Result{}, err
	}

	p := &packager{
		opts:            opts,
		bundledBySource: make(map[string]string),
		bundledByName:   make(map[string]string),
	}

	if err := p.resolvePaths(); err != nil {
		return Result{}, err
	}

	p.log("Packaging %s.app", p.name)
	if opts.Target == "player" && p.projectRoot != "" {
		p.log("  project : %s", p.projectRoot)
	}
	p.log("  output  : %s", p.appDir)
	if p.buildDir != "" {
		p.log("  build   : %s", p.buildDir)
	}

	if !opts.SkipBuild && opts.Executable == "" {
		if err := p.buildTargets(); err != nil {
			return Result{}, err
		}
	}

	realExe, realPlayer, err := p.locateExecutables()
	if err != nil {
		return Result{}, err
	}

	if err := p.createSkeleton(realExe, realPlayer); err != nil {
		return Result{}, err
	}

	if opts.IconPath != "" {
		iconFile, err := p.installIcon(opts.IconPath)
		if err != nil {
			return Result{}, err
		}
		p.iconFile = iconFile
	} else if opts.Target == "editor" && !opts.NoDefaultIcon {
		if localIcon := findLocalRepoIcon(p.repoRoot); localIcon != "" {
			p.log("  icon    : %s", localIcon)
			iconFile, ierr := p.installIcon(localIcon)
			if ierr != nil {
				return Result{}, ierr
			}
			p.iconFile = iconFile
		} else {
			apiURL := opts.GitLabProjectAPI
			if apiURL == "" {
				apiURL = DefaultGitLabProjectAPI
			}
			tmpIconDir, err := os.MkdirTemp("", "mercury-gitlab-icon-*")
			if err == nil {
				defer os.RemoveAll(tmpIconDir)
				if fetched, ferr := FetchGitLabProjectIcon(apiURL, tmpIconDir); ferr == nil {
					p.log("  icon    : fetched from GitLab (%s)", filepath.Base(fetched))
					iconFile, ierr := p.installIcon(fetched)
					if ierr != nil {
						return Result{}, ierr
					}
					p.iconFile = iconFile
				} else {
					p.log("Warning: could not fetch editor icon from GitLab (%v); continuing without icon", ferr)
				}
			}
		}
	}

	if err := p.writeInfoPlistAndPkgInfo(); err != nil {
		return Result{}, err
	}

	if opts.Target == "player" {
		if err := p.copyPacks(opts.PacksDir); err != nil {
			return Result{}, err
		}
	} else {
		if err := p.bundleEngineResources(); err != nil {
			return Result{}, err
		}
	}

	if opts.Runtime != nil && opts.Runtime.LibraryList != "" {
		if err := p.copyBundledRuntime(); err != nil {
			return Result{}, err
		}
	} else {
		if p.usesVulkan() {
			if err := p.writeVulkanICD(); err != nil {
				return Result{}, err
			}
		}
		if err := p.bundleDependencies(); err != nil {
			return Result{}, err
		}
		if opts.Target == "editor" {
			if err := p.writePlayerManifest(); err != nil {
				return Result{}, err
			}
			if err := p.dedupeSDKRuntime(); err != nil {
				return Result{}, err
			}
		}
	}

	if !opts.NoSign {
		if err := p.signBundle(p.opts.Identity); err != nil {
			return Result{}, err
		}
	} else if runtime.GOARCH == "arm64" {
		// On Apple Silicon, install_name_tool invalidates linker ad-hoc signatures
		// and macOS immediately kills unsigned arm64 Mach-O binaries with SIGKILL.
		p.log("Applying ad-hoc signature for Apple Silicon (--no-sign still requires ad-hoc signing on arm64)")
		if err := p.signBundle("-"); err != nil {
			return Result{}, err
		}
	}

	if err := p.verifyBundle(); err != nil {
		return Result{}, err
	}

	if opts.Zip {
		zipPath := filepath.Join(p.outputDir, fmt.Sprintf("%s-%s-macos.zip", p.name, opts.Version))
		_ = os.Remove(zipPath)
		p.log("Writing %s", zipPath)
		if err := p.runCmd("ditto", "-c", "-k", "--sequesterRsrc", "--keepParent", p.appDir, zipPath); err != nil {
			return Result{}, err
		}
		p.res.ZipPath = zipPath
	}

	if duOut, err := p.captureCmd("du", "-sh", p.appDir); err == nil {
		fields := strings.Fields(duOut)
		if len(fields) > 0 {
			p.log("")
			p.log("Built %s (%s)", p.appDir, fields[0])
		}
	}

	p.res.AppDir = p.appDir
	p.res.BundleName = p.name
	p.res.Slug = p.slug
	p.res.BundleID = p.bundleID
	p.res.Version = opts.Version
	p.res.Target = opts.Target
	return p.res, nil
}

func findRepoRoot(start string) string {
	dir := start
	for {
		if st, err := os.Stat(filepath.Join(dir, "CMakeLists.txt")); err == nil && !st.IsDir() {
			if _, err := os.Stat(filepath.Join(dir, "mercury")); err == nil {
				return dir
			}
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return ""
		}
		dir = parent
	}
}

func (p *packager) resolvePaths() error {
	if p.opts.RepoRoot != "" {
		abs, err := filepath.Abs(p.opts.RepoRoot)
		if err != nil {
			return err
		}
		if resolved, err := filepath.EvalSymlinks(abs); err == nil {
			abs = resolved
		}
		p.repoRoot = abs
	} else {
		cwd, _ := os.Getwd()
		p.repoRoot = findRepoRoot(cwd)
	}

	if p.opts.Target == "player" {
		if p.opts.ProjectPath != "" {
			absProj, err := filepath.Abs(p.opts.ProjectPath)
			if err != nil {
				return err
			}
			if resolved, err := filepath.EvalSymlinks(absProj); err == nil {
				absProj = resolved
			}
			st, err := os.Stat(absProj)
			if err != nil || st.IsDir() {
				return fmt.Errorf("no such project: %s", p.opts.ProjectPath)
			}
			p.projectRoot = filepath.Dir(absProj)
			p.projectName = ProjectNameFromFile(absProj)
			if p.projectName == "" {
				p.projectName = filepath.Base(p.projectRoot)
			}
		} else if p.opts.DisplayName != "" {
			p.projectName = p.opts.DisplayName
		} else {
			p.projectName = "Game"
		}
	} else {
		if p.opts.DisplayName != "" {
			p.projectName = p.opts.DisplayName
		} else {
			p.projectName = DefaultEditorName
		}
	}

	if p.opts.Name != "" {
		p.name = p.opts.Name
	} else if p.opts.Target == "editor" {
		p.name = DefaultEditorName
	} else {
		p.name = SanitizeBundleName(p.projectName)
	}
	p.displayName = p.opts.DisplayName
	if p.displayName == "" {
		p.displayName = p.name
	}
	p.publisher = p.opts.Publisher
	if p.publisher == "" && p.opts.Target == "editor" {
		p.publisher = DefaultEditorCopyright
	}
	p.slug = BundleExecutableName(p.opts.Target, p.name)
	p.bundleID = p.opts.BundleID
	if p.bundleID == "" {
		p.bundleID = "dev.smadhur." + Slugify(p.name)
	}

	outDir := p.opts.OutputDir
	if outDir == "" {
		if p.repoRoot != "" {
			outDir = filepath.Join(p.repoRoot, "Builds")
		} else {
			cwd, _ := os.Getwd()
			outDir = filepath.Join(cwd, "Builds")
		}
	}
	absOut, err := filepath.Abs(outDir)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(absOut, 0o755); err != nil {
		return err
	}
	if resolved, err := filepath.EvalSymlinks(absOut); err == nil {
		absOut = resolved
	}
	p.outputDir = absOut
	p.appDir = filepath.Join(p.outputDir, p.name+".app")
	if filepath.Dir(p.appDir) != p.outputDir {
		return fmt.Errorf("refusing to write outside the output folder: %s", p.appDir)
	}

	buildDir := p.opts.BuildDir
	if buildDir == "" && p.repoRoot != "" {
		buildDir = filepath.Join(p.repoRoot, "build", "release")
	}
	if buildDir != "" {
		absBuild, err := filepath.Abs(buildDir)
		if err != nil {
			return err
		}
		p.buildDir = absBuild
		p.buildBin = filepath.Join(absBuild, "bin")
		p.materialsDir = filepath.Join(absBuild, "materials")
	}
	return nil
}

func (p *packager) buildTargets() error {
	if p.repoRoot == "" {
		return errors.New("cannot resolve the Mercury Engine repository root; pass --repo-root or --skip-build")
	}
	cmake, err := exec.LookPath("cmake")
	if err != nil {
		return errors.New("CMake was not found; install it with `mercury setup`")
	}
	targets := []string{"mercury_player"}
	if p.opts.Target == "editor" {
		targets = []string{"mercury_editor", "mercury_player"}
	}
	p.log("Building %s (Release)", strings.Join(targets, " "))
	if err := p.runCmdStream(cmake, "-S", p.repoRoot, "-B", p.buildDir, "-G", "Ninja",
		"-DCMAKE_BUILD_TYPE=Release",
		"-DCMAKE_OSX_DEPLOYMENT_TARGET="+p.opts.MinMacOS); err != nil {
		return err
	}
	args := []string{"--build", p.buildDir, "--target"}
	args = append(args, targets...)
	args = append(args, "--parallel")
	return p.runCmdStream(cmake, args...)
}

func resolveRegularFile(path string) (string, bool) {
	if path == "" {
		return "", false
	}
	realPath, err := filepath.EvalSymlinks(path)
	if err != nil {
		return "", false
	}
	absPath, err := filepath.Abs(realPath)
	if err != nil {
		return "", false
	}
	st, err := os.Stat(absPath)
	if err != nil || st.IsDir() {
		return "", false
	}
	return absPath, true
}

func (p *packager) locateExecutables() (realExe, realPlayer string, err error) {
	sourceExe := p.opts.Executable
	if sourceExe == "" {
		if p.opts.Target == "editor" {
			sourceExe = filepath.Join(p.buildBin, "mercury_editor")
		} else {
			sourceExe = filepath.Join(p.buildBin, "mercury_player")
		}
	}
	var ok bool
	realExe, ok = resolveRegularFile(sourceExe)
	if !ok {
		return "", "", fmt.Errorf("the build did not produce %s", sourceExe)
	}
	if p.opts.Target == "editor" {
		sourcePlayer := filepath.Join(p.buildBin, "mercury_player")
		realPlayer, ok = resolveRegularFile(sourcePlayer)
		if !ok {
			return "", "", fmt.Errorf("the build did not produce %s", sourcePlayer)
		}
	}
	return realExe, realPlayer, nil
}

func copyFile(src, dst string, mode os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, mode)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		_ = out.Close()
		return err
	}
	if err := out.Close(); err != nil {
		return err
	}
	return os.Chmod(dst, mode)
}

func (p *packager) createSkeleton(realExe, realPlayer string) error {
	if _, err := os.Lstat(p.appDir); err == nil {
		if err := os.RemoveAll(p.appDir); err != nil {
			return err
		}
	}
	p.contentsDir = filepath.Join(p.appDir, "Contents")
	p.macosDir = filepath.Join(p.contentsDir, "MacOS")
	p.resDir = filepath.Join(p.contentsDir, "Resources")
	p.fwDir = filepath.Join(p.contentsDir, "Frameworks")
	for _, d := range []string{p.macosDir, p.resDir, p.fwDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			return err
		}
	}

	p.exePath = filepath.Join(p.macosDir, p.slug)
	if err := copyFile(realExe, p.exePath, 0o755); err != nil {
		return fmt.Errorf("cannot copy %s: %w", realExe, err)
	}
	if p.opts.Target == "player" {
		if stripPath, err := exec.LookPath("strip"); err == nil {
			if err := p.runCmd(stripPath, p.exePath); err != nil {
				p.log("Warning: could not strip executable (%v)", err)
			}
		}
	}
	if p.opts.Target == "editor" {
		p.playerPath = filepath.Join(p.macosDir, "mercury_player")
		if p.exePath == p.playerPath {
			return fmt.Errorf("editor bundle executable %q collides with bundled helper binary", p.exePath)
		}
		if err := copyFile(realPlayer, p.playerPath, 0o755); err != nil {
			return fmt.Errorf("cannot copy %s: %w", realPlayer, err)
		}
	}
	return nil
}

// FetchGitLabProjectIcon queries the GitLab project API (defaulting to
// DefaultGitLabProjectAPI) for avatar_url, downloads the project logo into
// destDir, and returns the saved file path (.png or .icns).
func FetchGitLabProjectIcon(apiURL, destDir string) (string, error) {
	if strings.TrimSpace(apiURL) == "" {
		apiURL = DefaultGitLabProjectAPI
	}
	if err := sdk.ValidateDownloadURL(apiURL); err != nil {
		return "", err
	}
	client := &http.Client{Timeout: 15 * time.Second}
	req, err := http.NewRequest(http.MethodGet, apiURL, nil)
	if err != nil {
		return "", err
	}
	req.Header.Set("User-Agent", "mercury-cli")
	req.Header.Set("Accept", "application/json")

	resp, err := client.Do(req)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("GitLab project API returned HTTP %d", resp.StatusCode)
	}
	var proj struct {
		AvatarURL string `json:"avatar_url"`
	}
	if err := json.NewDecoder(io.LimitReader(resp.Body, 1<<20)).Decode(&proj); err != nil {
		return "", fmt.Errorf("decode GitLab project JSON: %w", err)
	}
	avatarRaw := strings.TrimSpace(proj.AvatarURL)
	if avatarRaw == "" {
		return "", errors.New("GitLab project has no avatar_url configured")
	}

	avatarURL := avatarRaw
	if base, err := url.Parse(apiURL); err == nil {
		if rel, err := url.Parse(avatarRaw); err == nil {
			avatarURL = base.ResolveReference(rel).String()
		}
	}
	if err := sdk.ValidateDownloadURL(avatarURL); err != nil {
		return "", err
	}

	imgReq, err := http.NewRequest(http.MethodGet, avatarURL, nil)
	if err != nil {
		return "", err
	}
	imgReq.Header.Set("User-Agent", "mercury-cli")
	imgResp, err := client.Do(imgReq)
	if err != nil {
		return "", err
	}
	defer imgResp.Body.Close()
	if imgResp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("download avatar %s returned HTTP %d", avatarURL, imgResp.StatusCode)
	}
	data, err := io.ReadAll(io.LimitReader(imgResp.Body, 16<<20))
	if err != nil {
		return "", err
	}
	if len(data) < 8 {
		return "", errors.New("downloaded avatar is unexpectedly small")
	}

	ext := ""
	switch {
	case bytes.HasPrefix(data, []byte{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'}):
		ext = ".png"
	case bytes.HasPrefix(data, []byte("icns")):
		ext = ".icns"
	default:
		return "", errors.New("GitLab project avatar must be a PNG or ICNS image")
	}

	outPath := filepath.Join(destDir, "AppIcon"+ext)
	if err := os.WriteFile(outPath, data, 0o644); err != nil {
		return "", err
	}
	return outPath, nil
}

func (p *packager) installIcon(icon string) (string, error) {
	realIcon, ok := resolveRegularFile(icon)
	if !ok {
		return "", fmt.Errorf("no such icon: %s", icon)
	}
	dest := filepath.Join(p.resDir, "AppIcon.icns")
	if strings.EqualFold(filepath.Ext(realIcon), ".icns") {
		if err := copyFile(realIcon, dest, 0o644); err != nil {
			return "", fmt.Errorf("cannot copy %s: %w", realIcon, err)
		}
		return "AppIcon", nil
	}
	if !strings.EqualFold(filepath.Ext(realIcon), ".png") {
		return "", errors.New("the icon must be a .icns or a .png")
	}
	sips, err := exec.LookPath("sips")
	if err != nil {
		return "", errors.New("sips and iconutil are required to convert a PNG icon")
	}
	iconutil, err := exec.LookPath("iconutil")
	if err != nil {
		return "", errors.New("sips and iconutil are required to convert a PNG icon")
	}
	tmpDir, err := os.MkdirTemp("", "mercury-icon-*")
	if err != nil {
		return "", err
	}
	defer os.RemoveAll(tmpDir)

	iconset := filepath.Join(tmpDir, "AppIcon.iconset")
	if err := os.MkdirAll(iconset, 0o755); err != nil {
		return "", err
	}
	for _, base := range []int{16, 32, 128, 256, 512} {
		for _, scale := range []int{1, 2} {
			sz := strconv.Itoa(base * scale)
			suffix := ""
			if scale == 2 {
				suffix = "@2x"
			}
			out := filepath.Join(iconset, fmt.Sprintf("icon_%dx%d%s.png", base, base, suffix))
			if err := p.runCmd(sips, "-s", "format", "png", "-z", sz, sz, realIcon, "--out", out); err != nil {
				return "", fmt.Errorf("sips could not convert %s: %w", realIcon, err)
			}
		}
	}
	if err := p.runCmd(iconutil, "-c", "icns", iconset, "-o", dest); err != nil {
		return "", err
	}
	return "AppIcon", nil
}

func (p *packager) writeInfoPlistAndPkgInfo() error {
	plist := RenderInfoPlist(
		p.opts.Target,
		p.slug,
		p.bundleID,
		p.displayName,
		p.opts.Version,
		p.opts.MinMacOS,
		p.publisher,
		p.iconFile,
	)
	plistPath := filepath.Join(p.contentsDir, "Info.plist")
	if err := os.WriteFile(plistPath, []byte(plist), 0o644); err != nil {
		return fmt.Errorf("cannot write %s: %w", plistPath, err)
	}
	if err := p.runCmd("plutil", "-lint", "-s", plistPath); err != nil {
		return err
	}
	pkgInfoPath := filepath.Join(p.contentsDir, "PkgInfo")
	if err := os.WriteFile(pkgInfoPath, []byte("APPL????\n"), 0o644); err != nil {
		return fmt.Errorf("cannot write %s: %w", pkgInfoPath, err)
	}
	return nil
}

func (p *packager) copyPacks(packsDir string) error {
	absPacks, err := filepath.Abs(packsDir)
	if err != nil {
		return err
	}
	st, err := os.Stat(absPacks)
	if err != nil || !st.IsDir() {
		return fmt.Errorf("no such pack folder: %s", packsDir)
	}
	mpacks, _ := filepath.Glob(filepath.Join(absPacks, "*.mpack"))
	mindexes, _ := filepath.Glob(filepath.Join(absPacks, "*.mindex"))
	packs := append(mpacks, mindexes...)
	sort.Strings(packs)
	if len(packs) == 0 {
		return fmt.Errorf("no .mpack or .mindex files in %s", packsDir)
	}
	for _, pack := range packs {
		if err := copyFile(pack, filepath.Join(p.resDir, filepath.Base(pack)), 0o644); err != nil {
			return fmt.Errorf("cannot copy %s: %w", pack, err)
		}
	}
	p.log("Copied %d pack files from %s", len(packs), absPacks)
	return nil
}

func (p *packager) copyTree(src, dst string) (int, error) {
	entries, err := os.ReadDir(src)
	if err != nil {
		return 0, fmt.Errorf("cannot read %s: %w", src, err)
	}
	if err := os.MkdirAll(dst, 0o755); err != nil {
		return 0, err
	}
	count := 0
	for _, entry := range entries {
		from := filepath.Join(src, entry.Name())
		to := filepath.Join(dst, entry.Name())
		info, err := os.Lstat(from)
		if err != nil {
			return count, err
		}
		if info.Mode()&os.ModeSymlink != 0 {
			p.log("WARNING: skipping symlink %s", from)
			continue
		}
		if info.IsDir() {
			n, err := p.copyTree(from, to)
			count += n
			if err != nil {
				return count, err
			}
		} else if info.Mode().IsRegular() {
			if err := copyFile(from, to, 0o644); err != nil {
				return count, fmt.Errorf("cannot copy %s: %w", from, err)
			}
			count++
		}
	}
	return count, nil
}

func (p *packager) copyWebSDK(stageSDKDir, destDir string) (int, error) {
	// Omit include/: sdk-web shares ../sdk/include inside the .app bundle.
	copied := 0
	for _, sub := range []string{"lib", "cmake"} {
		srcSub := filepath.Join(stageSDKDir, sub)
		st, err := os.Stat(srcSub)
		if err != nil {
			return 0, err
		}
		if !st.IsDir() {
			return 0, fmt.Errorf("expected directory %s", srcSub)
		}
		n, err := p.copyTree(srcSub, filepath.Join(destDir, sub))
		if err != nil {
			return 0, err
		}
		copied += n
	}
	return copied, nil
}

func (p *packager) bundleEngineResources() error {
	if p.repoRoot == "" {
		return errors.New("cannot locate repository root for engine UI resources")
	}
	uiDir := filepath.Join(p.repoRoot, "mercury", "ui", "resources")
	if st, err := os.Stat(uiDir); err != nil || !st.IsDir() {
		return fmt.Errorf("the engine's UI resources are missing (%s)", uiDir)
	}
	uiFiles, err := p.copyTree(uiDir, filepath.Join(p.resDir, "ui"))
	if err != nil {
		return err
	}

	matEntries, err := os.ReadDir(p.materialsDir)
	if err != nil {
		return fmt.Errorf("no compiled materials in %s", p.materialsDir)
	}
	var filamats []string
	for _, entry := range matEntries {
		if !entry.IsDir() && strings.HasSuffix(entry.Name(), ".filamat") {
			filamats = append(filamats, entry.Name())
		}
	}
	sort.Strings(filamats)
	if len(filamats) == 0 {
		return fmt.Errorf("no compiled materials in %s", p.materialsDir)
	}
	matDest := filepath.Join(p.resDir, "materials")
	if err := os.MkdirAll(matDest, 0o755); err != nil {
		return err
	}
	for _, f := range filamats {
		if err := copyFile(filepath.Join(p.materialsDir, f), filepath.Join(matDest, f), 0o644); err != nil {
			return fmt.Errorf("cannot copy material %s: %w", f, err)
		}
	}
	p.log("Bundled the engine's UI resources (%d files) and %d materials", uiFiles, len(filamats))

	webMats := filepath.Join(p.buildDir, "materials_web")
	if st, err := os.Stat(webMats); err == nil && st.IsDir() {
		if n, err := p.copyTree(webMats, filepath.Join(p.resDir, "materials_web")); err == nil {
			p.log("Bundled %d WebGL2 materials", n)
		}
	}
	webTemplates := filepath.Join(p.repoRoot, "mercury", "web")
	if st, err := os.Stat(webTemplates); err == nil && st.IsDir() {
		if _, err := p.copyTree(webTemplates, filepath.Join(p.resDir, "web")); err != nil {
			return err
		}
	}
	webBuild := filepath.Join(p.repoRoot, "build", "web-release")
	wasmPath := filepath.Join(webBuild, "bin", "mercury_player.wasm")
	jsPath := filepath.Join(webBuild, "bin", "mercury_player.js")
	if st, err := os.Stat(wasmPath); err == nil && !st.IsDir() {
		wp := filepath.Join(p.resDir, "web-player")
		if err := os.MkdirAll(wp, 0o755); err != nil {
			return err
		}
		if err := copyFile(jsPath, filepath.Join(wp, "mercury_player.js"), 0o644); err != nil {
			return err
		}
		if err := copyFile(wasmPath, filepath.Join(wp, "mercury_player.wasm"), 0o644); err != nil {
			return err
		}
		p.log("Bundled prebuilt WebAssembly player")
	}
	if !p.opts.NoEngineLibs {
		if _, err := os.Stat(filepath.Join(webBuild, "CMakeCache.txt")); err == nil {
			if cmake, err := exec.LookPath("cmake"); err == nil {
				wstage := filepath.Join(webBuild, "sdk-install")
				_ = os.RemoveAll(wstage)
				if p.runCmd(cmake, "--install", webBuild, "--prefix", wstage, "--component", "sdk") == nil {
					if n, err := p.copyWebSDK(filepath.Join(wstage, "sdk"), filepath.Join(p.resDir, "sdk-web")); err == nil {
						p.log("Bundled the WebAssembly SDK (%d files)", n)
					}
				}
				_ = os.RemoveAll(wstage)
			}
		}
		return p.bundleSDK()
	}
	return nil
}

func findLocalRepoIcon(repoRoot string) string {
	if repoRoot == "" {
		return ""
	}
	candidates := []string{
		filepath.Join(repoRoot, "editor", "resources", "AppIcon.icns"),
		filepath.Join(repoRoot, "editor", "resources", "icon.icns"),
		filepath.Join(repoRoot, "editor", "resources", "icon.png"),
		filepath.Join(repoRoot, "assets", "AppIcon.icns"),
		filepath.Join(repoRoot, "assets", "icon.icns"),
		filepath.Join(repoRoot, "assets", "icon.png"),
		filepath.Join(repoRoot, "assets", "logo.png"),
		filepath.Join(repoRoot, "docs", "logo.png"),
	}
	for _, c := range candidates {
		if _, ok := resolveRegularFile(c); ok {
			return c
		}
	}
	return ""
}

func (p *packager) stripArchivesParallel(archives []string) error {
	if len(archives) == 0 {
		return nil
	}
	workers := runtime.NumCPU()
	if workers < 1 {
		workers = 1
	}
	if workers > len(archives) {
		workers = len(archives)
	}
	jobs := make(chan string, len(archives))
	for _, a := range archives {
		jobs <- a
	}
	close(jobs)

	var (
		wg       sync.WaitGroup
		errMu    sync.Mutex
		firstErr error
	)
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for a := range jobs {
				errMu.Lock()
				failed := firstErr != nil
				errMu.Unlock()
				if failed {
					return
				}
				if err := p.runCmd("strip", "-S", a); err != nil {
					errMu.Lock()
					if firstErr == nil {
						firstErr = err
					}
					errMu.Unlock()
					return
				}
			}
		}()
	}
	wg.Wait()
	return firstErr
}

func (p *packager) bundleSDK() error {
	dest := filepath.Join(p.resDir, "sdk")
	if p.opts.PrebuiltSDKDir != "" {
		if st, err := os.Stat(p.opts.PrebuiltSDKDir); err != nil || !st.IsDir() {
			return fmt.Errorf("prebuilt SDK directory missing at %s", p.opts.PrebuiltSDKDir)
		}
		count, err := p.copyTree(p.opts.PrebuiltSDKDir, dest)
		if err != nil {
			return err
		}
		_ = os.Remove(filepath.Join(dest, "sdk-manifest.json"))
		behaviour := filepath.Join(dest, "include", "mercury", "scripting", "behaviour.h")
		if _, err := os.Stat(behaviour); err != nil {
			return fmt.Errorf("the SDK is missing %s", behaviour)
		}
		p.log("Reused prebuilt editor SDK (%d files)", count)
		return nil
	}

	cmake, err := exec.LookPath("cmake")
	if err != nil {
		return errors.New("CMake was not found; install it with `mercury setup`")
	}
	if data, err := os.ReadFile(filepath.Join(p.buildDir, "CMakeCache.txt")); err == nil {
		for _, line := range strings.Split(string(data), "\n") {
			if strings.HasPrefix(line, "CMAKE_BUILD_TYPE:") {
				if idx := strings.IndexByte(line, '='); idx >= 0 {
					if strings.TrimSpace(line[idx+1:]) == "Debug" && !p.opts.StripSDK {
						p.log("WARNING: packaging the editor SDK from a Debug build (~1.7 GB). Use a Release build, or --strip-sdk to strip the archives.")
					}
				}
				break
			}
		}
	}

	_ = os.RemoveAll(dest)
	if err := p.runCmd(cmake, "--install", p.buildDir, "--prefix", p.resDir, "--component", "sdk"); err != nil {
		return err
	}
	if st, err := os.Stat(dest); err != nil || !st.IsDir() {
		return fmt.Errorf("the SDK was not installed at %s", dest)
	}
	behaviour := filepath.Join(dest, "include", "mercury", "scripting", "behaviour.h")
	if _, err := os.Stat(behaviour); err != nil {
		return fmt.Errorf("the SDK is missing %s", behaviour)
	}
	if p.opts.StripSDK {
		archives, _ := filepath.Glob(filepath.Join(dest, "lib", "*.a"))
		sort.Strings(archives)
		if err := p.stripArchivesParallel(archives); err != nil {
			return err
		}
		p.log("Stripped debug symbols from %d SDK archives", len(archives))
	}
	count := 0
	_ = filepath.Walk(dest, func(_ string, info os.FileInfo, werr error) error {
		if werr == nil && !info.IsDir() {
			count++
		}
		return nil
	})
	p.log("Bundled the editor SDK (%d files)", count)
	return nil
}

func matchBundledRuntimeDylib(dep string, bundledByName map[string]string) string {
	base := filepath.Base(dep)
	if _, ok := bundledByName[base]; ok {
		return base
	}
	if strings.HasSuffix(base, ".dylib") {
		prefix := strings.TrimSuffix(base, ".dylib") + "."
		var matches []string
		for name := range bundledByName {
			if strings.HasPrefix(name, prefix) && strings.HasSuffix(name, ".dylib") {
				matches = append(matches, name)
			}
		}
		if len(matches) > 0 {
			sort.Strings(matches)
			return matches[0]
		}
	}
	return ""
}

func (p *packager) copyBundledRuntime() error {
	rt := p.opts.Runtime
	listBytes, err := os.ReadFile(rt.LibraryList)
	if err != nil {
		return fmt.Errorf("could not read runtime library list %s: %w", rt.LibraryList, err)
	}
	copied := 0
	scanner := bufio.NewScanner(bytes.NewReader(listBytes))
	for scanner.Scan() {
		name := strings.TrimSpace(scanner.Text())
		if name == "" || strings.HasPrefix(name, "#") {
			continue
		}
		src := filepath.Join(rt.FrameworksDir, name)
		dest := filepath.Join(p.fwDir, name)
		if lst, lerr := os.Lstat(src); lerr == nil && lst.Mode()&os.ModeSymlink != 0 {
			if target, rerr := os.Readlink(src); rerr == nil && !filepath.IsAbs(target) && filepath.Base(target) == target {
				_ = os.Remove(dest)
				if err := os.Symlink(target, dest); err != nil {
					return fmt.Errorf("cannot create symlink %s -> %s: %w", dest, target, err)
				}
				p.bundledByName[name] = filepath.Join(p.fwDir, target)
				copied++
				continue
			}
		}
		realSrc, ok := resolveRegularFile(src)
		if !ok {
			return fmt.Errorf("the editor is missing its bundled runtime library %s (%s)", name, src)
		}
		if err := copyFile(realSrc, dest, 0o644); err != nil {
			return fmt.Errorf("cannot copy %s: %w", realSrc, err)
		}
		p.bundledBySource[realSrc] = dest
		p.bundledByName[name] = dest
		copied++
	}
	if copied > 0 {
		p.log("Copied %d runtime libraries into Contents/Frameworks", copied)
	}

	if rt.ICDManifest != "" {
		if raw, err := os.ReadFile(rt.ICDManifest); err == nil {
			orig, _, rErr := RewriteMoltenVKManifest(raw, "../../../Frameworks/libMoltenVK.dylib")
			if rErr == nil {
				targetLib := filepath.Base(orig)
				destICD := filepath.Join(p.resDir, "vulkan", "icd.d", "MoltenVK_icd.json")
				var rewritten []byte
				if strings.HasPrefix(orig, "../../") {
					_, rewritten, rErr = RewriteMoltenVKManifest(raw, strings.Replace(orig, "../../", "../../../Frameworks/", 1))
				} else {
					_, rewritten, rErr = RewriteMoltenVKManifest(raw, "../../../Frameworks/"+targetLib)
				}
				if rErr == nil {
					if err := os.MkdirAll(filepath.Dir(destICD), 0o755); err != nil {
						return err
					}
					if err := os.WriteFile(destICD, rewritten, 0o644); err != nil {
						return err
					}
					p.log("Bundled MoltenVK driver manifest")
				}
			}
		}
	}

	// Newly compiled native C++ games may link system/Homebrew paths (e.g.
	// /opt/homebrew/opt/vulkan-loader/lib/libvulkan.1.dylib) instead of @rpath;
	// rewrite matching dependencies to the bundled Frameworks copy and bundle
	// any additional non-system dylibs.
	deps, err := p.otoolDependencies(p.exePath)
	if err != nil {
		return err
	}
	for _, dep := range deps {
		if IsSystemLibrary(dep) || strings.HasPrefix(dep, "@executable_path") {
			continue
		}
		if strings.HasPrefix(dep, "@rpath/") {
			name := strings.TrimPrefix(dep, "@rpath/")
			if _, ok := p.bundledByName[name]; ok {
				continue
			}
		}
		targetName := matchBundledRuntimeDylib(dep, p.bundledByName)
		var resolved string
		if targetName == "" {
			resolved = p.resolveDependency(dep, p.exePath)
			if resolved != "" {
				targetName = matchBundledRuntimeDylib(resolved, p.bundledByName)
			}
		}
		if targetName != "" {
			if dep != "@rpath/"+targetName {
				if err := p.runCmd("install_name_tool", "-change", dep, "@rpath/"+targetName, p.exePath); err != nil {
					return err
				}
			}
			continue
		}
		if resolved == "" {
			return fmt.Errorf("cannot find %s needed by %s; install it (see `mercury setup`)", dep, filepath.Base(p.exePath))
		}
		dest, err := p.copyDependency(resolved)
		if err != nil {
			return err
		}
		base := filepath.Base(dest)
		if dep != "@rpath/"+base {
			if err := p.runCmd("install_name_tool", "-change", dep, "@rpath/"+base, p.exePath); err != nil {
				return err
			}
		}
	}
	if err := p.addRpath(p.exePath, "@executable_path/../Frameworks"); err != nil {
		return err
	}
	// Drop the build machine's run paths (e.g. /opt/homebrew/lib or an SDK's
	// lib folder). dyld searches LC_RPATHs in order, so a leftover absolute one
	// would load Homebrew's embree/tbb instead of the bundled copies.
	if err := p.deleteAbsoluteRpaths(p.exePath); err != nil {
		return err
	}
	return p.processPendingDependencies()
}

// dedupeSDKRuntime removes the shared libraries an editor bundle's SDK ships in
// Contents/Resources/sdk/lib (embree, tbb) when Contents/Frameworks already has
// them: MercuryConfig.cmake falls back to ../../Frameworks, so one copy is
// enough.
func (p *packager) dedupeSDKRuntime() error {
	dylibs, _ := filepath.Glob(filepath.Join(p.resDir, "sdk", "lib", "*.dylib"))
	removed := 0
	for _, dylib := range dylibs {
		if _, ok := resolveRegularFile(filepath.Join(p.fwDir, filepath.Base(dylib))); !ok {
			continue
		}
		if err := os.Remove(dylib); err != nil {
			return err
		}
		removed++
	}
	if removed > 0 {
		p.log("Removed %d SDK libraries already in Contents/Frameworks", removed)
	}
	return nil
}

func (p *packager) usesVulkan() bool {
	binaries := []string{p.exePath}
	if p.playerPath != "" {
		binaries = append(binaries, p.playerPath)
	}
	for _, bin := range binaries {
		if bin == "" {
			continue
		}
		deps, err := p.otoolDependencies(bin)
		if err != nil {
			continue
		}
		for _, dep := range deps {
			lower := strings.ToLower(dep)
			if strings.Contains(lower, "libvulkan") || strings.Contains(lower, "moltenvk") {
				return true
			}
		}
	}
	return false
}

func findMoltenVKICD() string {
	var candidates []string
	if v := os.Getenv("VULKAN_SDK"); v != "" {
		candidates = append(candidates, filepath.Join(v, "etc", "vulkan", "icd.d", "MoltenVK_icd.json"))
	}
	candidates = append(candidates,
		"/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json",
		"/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json",
	)
	cellar, _ := filepath.Glob("/opt/homebrew/Cellar/molten-vk/*/etc/vulkan/icd.d/MoltenVK_icd.json")
	sort.Strings(cellar)
	candidates = append(candidates, cellar...)
	for _, c := range candidates {
		if _, ok := resolveRegularFile(c); ok {
			return c
		}
	}
	return ""
}

func (p *packager) writeVulkanICD() error {
	icdJSON := findMoltenVKICD()
	if icdJSON == "" {
		return errors.New("MoltenVK's ICD manifest was not found; install it with 'brew install molten-vk' or set VULKAN_SDK")
	}
	raw, err := os.ReadFile(icdJSON)
	if err != nil {
		return fmt.Errorf("cannot read %s: %w", icdJSON, err)
	}
	var probe map[string]any
	if err := json.Unmarshal(raw, &probe); err != nil {
		return fmt.Errorf("invalid %s: %w", icdJSON, err)
	}
	icdObj, _ := probe["ICD"].(map[string]any)
	lib, _ := icdObj["library_path"].(string)
	if lib == "" {
		return fmt.Errorf("%s has no ICD.library_path", icdJSON)
	}
	moltenvkPath := lib
	if !filepath.IsAbs(lib) {
		moltenvkPath = filepath.Join(filepath.Dir(icdJSON), lib)
	}
	realMVK, ok := resolveRegularFile(moltenvkPath)
	if !ok {
		return fmt.Errorf("MoltenVK was not found next to %s", icdJSON)
	}
	bundled, err := p.copyDependency(realMVK)
	if err != nil {
		return err
	}
	p.moltenvkName = filepath.Base(bundled)
	_, rewritten, err := RewriteMoltenVKManifest(raw, "../../../Frameworks/"+p.moltenvkName)
	if err != nil {
		return err
	}
	icdDir := filepath.Join(p.resDir, "vulkan", "icd.d")
	if err := os.MkdirAll(icdDir, 0o755); err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(icdDir, "MoltenVK_icd.json"), rewritten, 0o644); err != nil {
		return err
	}
	p.log("Bundled MoltenVK and its ICD manifest")

	if p.opts.Target == "editor" {
		_, gameRewritten, err := RewriteMoltenVKManifest(raw, "../../"+p.moltenvkName)
		if err != nil {
			return err
		}
		gameDir := filepath.Join(p.resDir, "engine", "icd.d")
		if err := os.MkdirAll(gameDir, 0o755); err != nil {
			return err
		}
		if err := os.WriteFile(filepath.Join(gameDir, "MoltenVK_icd.json"), gameRewritten, 0o644); err != nil {
			return err
		}
	}
	return nil
}

func (p *packager) otoolDependencies(file string) ([]string, error) {
	out, err := p.captureCmd("otool", "-L", file)
	if err != nil {
		return nil, err
	}
	return ParseOtoolDependencies(out), nil
}

func (p *packager) otoolRpaths(file string) ([]string, error) {
	out, err := p.captureCmd("otool", "-l", file)
	if err != nil {
		return nil, err
	}
	return ParseOtoolRpaths(out), nil
}

func (p *packager) addRpath(file, rpath string) error {
	rpaths, err := p.otoolRpaths(file)
	if err != nil {
		return err
	}
	for _, existing := range rpaths {
		if existing == rpath {
			return nil
		}
	}
	return p.runCmd("install_name_tool", "-add_rpath", rpath, file)
}

func splitNameExt(base string) (stem, ext string) {
	for _, suffix := range []string{".dylib", ".so"} {
		if strings.HasSuffix(base, suffix) {
			return strings.TrimSuffix(base, suffix), suffix
		}
	}
	return base, ""
}

func (p *packager) ensureFrameworkAlias(origBase, dest string) {
	destBase := filepath.Base(dest)
	if origBase == "" || origBase == destBase {
		return
	}
	aliasPath := filepath.Join(p.fwDir, origBase)
	if _, err := os.Lstat(aliasPath); err == nil {
		return
	}
	if err := os.Symlink(destBase, aliasPath); err == nil {
		if _, exists := p.bundledByName[origBase]; !exists {
			p.bundledByName[origBase] = dest
		}
		p.detail("aliased %s -> %s", origBase, destBase)
	}
}

func (p *packager) copyDependency(source string) (string, error) {
	realSrc, ok := resolveRegularFile(source)
	if !ok {
		return "", fmt.Errorf("cannot resolve dependency %s", source)
	}
	origBase := filepath.Base(source)
	if existing, found := p.bundledBySource[realSrc]; found {
		p.ensureFrameworkAlias(origBase, existing)
		return existing, nil
	}
	base := filepath.Base(realSrc)
	if _, clash := p.bundledByName[base]; clash {
		stem, ext := splitNameExt(base)
		n := 1
		for {
			cand := fmt.Sprintf("%s-%d%s", stem, n, ext)
			if _, used := p.bundledByName[cand]; !used {
				base = cand
				break
			}
			n++
		}
	}
	dest := filepath.Join(p.fwDir, base)
	if err := copyFile(realSrc, dest, 0o644); err != nil {
		return "", fmt.Errorf("cannot copy %s: %w", realSrc, err)
	}
	p.bundledBySource[realSrc] = dest
	p.bundledByName[base] = dest
	p.ensureFrameworkAlias(origBase, dest)
	if err := p.runCmd("install_name_tool", "-id", "@rpath/"+base, dest); err != nil {
		return "", err
	}
	if err := p.addRpath(dest, "@loader_path"); err != nil {
		return "", err
	}
	p.toProcess = append(p.toProcess, dest)
	p.detail("bundled %s", base)
	return dest, nil
}

func (p *packager) deleteAbsoluteRpaths(file string) error {
	rpaths, err := p.otoolRpaths(file)
	if err != nil {
		return err
	}
	for _, rp := range rpaths {
		if strings.HasPrefix(rp, "@") {
			continue
		}
		if err := p.runCmd("install_name_tool", "-delete_rpath", rp, file); err != nil {
			return err
		}
	}
	return nil
}

func (p *packager) resolveDependency(dep, parent string) string {
	if strings.HasPrefix(dep, "@rpath/") {
		name := strings.TrimPrefix(dep, "@rpath/")
		if bundled, ok := p.bundledByName[name]; ok {
			return bundled
		}
		parentDir := filepath.Dir(parent)
		dirs := []string{parentDir}
		if p.buildDir != "" {
			dirs = append(dirs, filepath.Join(p.buildDir, "lib"))
		}
		dirs = append(dirs, "/opt/homebrew/lib", "/usr/local/lib")
		rpaths, _ := p.otoolRpaths(parent)
		for _, rp := range rpaths {
			expanded := rp
			if strings.HasPrefix(expanded, "@loader_path") {
				expanded = parentDir + strings.TrimPrefix(expanded, "@loader_path")
			} else if strings.HasPrefix(expanded, "@executable_path") {
				expanded = p.macosDir + strings.TrimPrefix(expanded, "@executable_path")
			}
			dirs = append(dirs, expanded)
		}
		for _, d := range dirs {
			if d == "" {
				continue
			}
			cand := filepath.Join(d, name)
			if _, ok := resolveRegularFile(cand); ok {
				return cand
			}
		}
		return ""
	}
	if strings.HasPrefix(dep, "@") || IsSystemLibrary(dep) {
		return ""
	}
	if _, ok := resolveRegularFile(dep); ok {
		return dep
	}
	return ""
}

func (p *packager) bundleDependencies() error {
	p.log("Bundling dynamic libraries")
	binaries := []string{p.exePath}
	if p.playerPath != "" {
		binaries = append(binaries, p.playerPath)
	}
	found := 0
	for _, binary := range binaries {
		deps, err := p.otoolDependencies(binary)
		if err != nil {
			return err
		}
		for _, dep := range deps {
			if IsSystemLibrary(dep) || strings.HasPrefix(dep, "@executable_path") {
				continue
			}
			resolved := p.resolveDependency(dep, binary)
			if resolved == "" {
				return fmt.Errorf("cannot find %s needed by %s; install it (see `mercury setup`)", dep, filepath.Base(binary))
			}
			dest, err := p.copyDependency(resolved)
			if err != nil {
				return err
			}
			base := filepath.Base(dest)
			if dep != "@rpath/"+base {
				if err := p.runCmd("install_name_tool", "-change", dep, "@rpath/"+base, binary); err != nil {
					return err
				}
			}
			found++
		}
		if err := p.addRpath(binary, "@executable_path/../Frameworks"); err != nil {
			return err
		}
		if err := p.deleteAbsoluteRpaths(binary); err != nil {
			return err
		}
		if p.playerPath != "" && binary == p.playerPath {
			if err := p.addRpath(binary, "@executable_path"); err != nil {
				return err
			}
		}
	}

	if err := p.processPendingDependencies(); err != nil {
		return err
	}
	p.log("  %d direct dependencies, %d libraries in Contents/Frameworks", found, len(p.bundledByName))
	return nil
}

func (p *packager) processPendingDependencies() error {
	for len(p.toProcess) > 0 {
		file := p.toProcess[0]
		p.toProcess = p.toProcess[1:]
		deps, err := p.otoolDependencies(file)
		if err != nil {
			return err
		}
		for _, dep := range deps {
			if IsSystemLibrary(dep) || strings.HasPrefix(dep, "@executable_path") || strings.HasPrefix(dep, "@loader_path") {
				continue
			}
			if strings.HasPrefix(dep, "@rpath/") {
				name := strings.TrimPrefix(dep, "@rpath/")
				if _, already := p.bundledByName[name]; already {
					continue
				}
			}
			resolved := p.resolveDependency(dep, file)
			if resolved == "" {
				resolved = dep
			}
			if _, ok := resolveRegularFile(resolved); !ok {
				return fmt.Errorf("cannot find %s needed by %s", dep, filepath.Base(file))
			}
			if resolved == file || filepath.Dir(resolved) == p.fwDir {
				continue
			}
			dest, err := p.copyDependency(resolved)
			if err != nil {
				return err
			}
			base := filepath.Base(dest)
			if dep != "@rpath/"+base {
				if err := p.runCmd("install_name_tool", "-change", dep, "@rpath/"+base, file); err != nil {
					return err
				}
			}
		}
	}
	return nil
}

func (p *packager) dependencyClosure(root string) ([]string, error) {
	seen := make(map[string]bool)
	queue := []string{root}
	for len(queue) > 0 {
		cur := queue[0]
		queue = queue[1:]
		deps, err := p.otoolDependencies(cur)
		if err != nil {
			return nil, err
		}
		for _, dep := range deps {
			if !strings.HasPrefix(dep, "@rpath/") {
				continue
			}
			name := strings.TrimPrefix(dep, "@rpath/")
			if seen[name] {
				continue
			}
			seen[name] = true
			fwFile := filepath.Join(p.fwDir, name)
			if _, ok := resolveRegularFile(fwFile); ok {
				queue = append(queue, fwFile)
			}
		}
	}
	names := make([]string, 0, len(seen))
	for k := range seen {
		names = append(names, k)
	}
	sort.Strings(names)
	return names, nil
}

func (p *packager) writePlayerManifest() error {
	if p.playerPath == "" {
		return nil
	}
	closure, err := p.dependencyClosure(p.playerPath)
	if err != nil {
		return err
	}
	nameSet := make(map[string]bool, len(closure)+1)
	for _, n := range closure {
		nameSet[n] = true
	}
	if p.moltenvkName != "" {
		nameSet[p.moltenvkName] = true
	}
	// Preserve symlink aliases (e.g. libvulkan.1.dylib -> libvulkan.1.4.x.dylib)
	// whose target is in the player's dependency closure so dlopen finds them.
	if fwEntries, rerr := os.ReadDir(p.fwDir); rerr == nil {
		for _, entry := range fwEntries {
			if entry.Type()&os.ModeSymlink == 0 {
				continue
			}
			if target, lerr := os.Readlink(filepath.Join(p.fwDir, entry.Name())); lerr == nil {
				if nameSet[filepath.Base(target)] {
					nameSet[entry.Name()] = true
				}
			}
		}
	}
	names := make([]string, 0, len(nameSet))
	for n := range nameSet {
		names = append(names, n)
	}
	sort.Strings(names)

	dir := filepath.Join(p.resDir, "engine")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	var b strings.Builder
	b.WriteString("# Libraries copied next to a game made by Build Game.\n")
	for _, n := range names {
		b.WriteString(n)
		b.WriteByte('\n')
	}
	if err := os.WriteFile(filepath.Join(dir, "player-libs.txt"), []byte(b.String()), 0o644); err != nil {
		return err
	}
	p.log("Bundled %d runtime libraries for the player", len(names))
	return nil
}

func (p *packager) signFile(path, identity string) error {
	args := []string{"--force", "--sign", identity}
	if identity == "-" {
		args = append(args, "--timestamp=none")
	} else {
		args = append(args, "--timestamp", "--options", "runtime")
	}
	args = append(args, path)
	return p.runCmd("codesign", args...)
}

func (p *packager) signBundle(identity string) error {
	if identity == "-" {
		p.log("Signing with an ad-hoc identity")
	} else {
		p.log("Signing with %s", identity)
	}
	if err := p.runCmd("xattr", "-cr", p.appDir); err != nil {
		return err
	}
	fwEntries, err := os.ReadDir(p.fwDir)
	if err != nil {
		return fmt.Errorf("cannot read %s: %w", p.fwDir, err)
	}
	for _, entry := range fwEntries {
		if entry.Type()&os.ModeSymlink != 0 {
			continue
		}
		path := filepath.Join(p.fwDir, entry.Name())
		if info, err := os.Lstat(path); err == nil && info.Mode().IsRegular() {
			if err := p.signFile(path, identity); err != nil {
				return err
			}
		}
	}
	if p.playerPath != "" {
		if err := p.signFile(p.playerPath, identity); err != nil {
			return err
		}
	}
	if err := p.signFile(p.exePath, identity); err != nil {
		return err
	}
	return p.signFile(p.appDir, identity)
}

func (p *packager) minimumOS(file string) string {
	vtool, err := exec.LookPath("vtool")
	if err != nil {
		return ""
	}
	out, err := p.captureCmd(vtool, "-show-build", file)
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(out, "\n") {
		fields := strings.Fields(line)
		if len(fields) >= 2 && (fields[0] == "minos" || fields[0] == "version") {
			return fields[1]
		}
	}
	return ""
}

func (p *packager) verifyBundle() error {
	p.log("Verifying the bundle")
	if err := p.runCmd("plutil", "-lint", "-s", filepath.Join(p.contentsDir, "Info.plist")); err != nil {
		return err
	}
	if !p.opts.NoSign || runtime.GOARCH == "arm64" {
		if err := p.runCmd("codesign", "--verify", "--deep", "--strict", p.appDir); err != nil {
			return err
		}
	}

	binaries := []string{p.exePath}
	if p.playerPath != "" {
		binaries = append(binaries, p.playerPath)
	}
	for _, bin := range binaries {
		if minOS := p.minimumOS(bin); minOS != "" && VersionCmp(minOS, p.opts.MinMacOS) > 0 {
			return fmt.Errorf("%s was built for macOS %s but the bundle advertises %s; raise --min-macos to %s or rebuild with -DCMAKE_OSX_DEPLOYMENT_TARGET=%s",
				bin, minOS, p.opts.MinMacOS, minOS, p.opts.MinMacOS)
		}
	}

	fwFiles, _ := filepath.Glob(filepath.Join(p.fwDir, "*"))
	sort.Strings(fwFiles)
	var newer []string
	for _, f := range fwFiles {
		if info, err := os.Lstat(f); err != nil || !info.Mode().IsRegular() {
			continue
		}
		if minOS := p.minimumOS(f); minOS != "" && VersionCmp(minOS, p.opts.MinMacOS) > 0 {
			newer = append(newer, fmt.Sprintf("%s (macOS %s)", filepath.Base(f), minOS))
		}
	}
	if len(newer) > 0 {
		p.log("  warning: these bundled libraries need a newer macOS than %s:", p.opts.MinMacOS)
		for _, item := range newer {
			p.log("    %s", item)
		}
	}

	var leaks []string
	checkFiles := append([]string{}, binaries...)
	checkFiles = append(checkFiles, fwFiles...)
	for _, f := range checkFiles {
		if info, err := os.Lstat(f); err != nil || !info.Mode().IsRegular() {
			continue
		}
		deps, err := p.otoolDependencies(f)
		if err != nil {
			return err
		}
		for _, dep := range deps {
			if IsSystemLibrary(dep) || strings.HasPrefix(dep, "@") {
				continue
			}
			leaks = append(leaks, fmt.Sprintf("%s -> %s", filepath.Base(f), dep))
		}
	}
	for _, bin := range binaries {
		rpaths, err := p.otoolRpaths(bin)
		if err != nil {
			return err
		}
		for _, rp := range rpaths {
			if !strings.HasPrefix(rp, "@") {
				leaks = append(leaks, fmt.Sprintf("%s -> LC_RPATH %s", filepath.Base(bin), rp))
			}
		}
	}
	if len(leaks) > 0 {
		return fmt.Errorf("the bundle still points outside itself:\n  %s", strings.Join(leaks, "\n  "))
	}

	if p.opts.Target == "player" {
		for _, req := range []string{"game.mpack", "game.mindex", "engine.mpack", "engine.mindex"} {
			if _, ok := resolveRegularFile(filepath.Join(p.resDir, req)); !ok {
				return fmt.Errorf("missing Contents/Resources/%s", req)
			}
		}
	} else {
		if _, ok := resolveRegularFile(p.playerPath); !ok {
			return errors.New("missing Contents/MacOS/mercury_player")
		}
		for _, req := range []string{"ui", "materials"} {
			st, err := os.Stat(filepath.Join(p.resDir, req))
			if err != nil || !st.IsDir() {
				return fmt.Errorf("missing Contents/Resources/%s", req)
			}
		}
		filamats, _ := filepath.Glob(filepath.Join(p.resDir, "materials", "*.filamat"))
		if len(filamats) == 0 {
			return errors.New("Contents/Resources/materials has no .filamat files")
		}
		if _, ok := resolveRegularFile(filepath.Join(p.resDir, "engine", "player-libs.txt")); !ok {
			return errors.New("missing Contents/Resources/engine/player-libs.txt")
		}
	}

	icd := filepath.Join(p.resDir, "vulkan", "icd.d", "MoltenVK_icd.json")
	if raw, err := os.ReadFile(icd); err == nil {
		orig, _, rErr := RewriteMoltenVKManifest(raw, "check")
		if rErr != nil {
			return fmt.Errorf("%s: %w", icd, rErr)
		}
		target := orig
		if !filepath.IsAbs(target) {
			target = filepath.Join(filepath.Dir(icd), target)
		}
		if _, ok := resolveRegularFile(target); !ok {
			return fmt.Errorf("the ICD manifest points at a missing %s", orig)
		}
	}
	return nil
}
