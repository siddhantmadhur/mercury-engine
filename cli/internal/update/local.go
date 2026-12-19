// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package update

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"sync"
	"time"

	"git.smadhur.dev/mercury/cli/internal/macospack"
	"git.smadhur.dev/mercury/cli/internal/sdk"
	"git.smadhur.dev/mercury/cli/internal/version"
)

// LocalOptions configures building, packaging, and installing Mercury
// components directly from a local source checkout (no release tag required).
type LocalOptions struct {
	RepoRoot      string        // Mercury Engine checkout root (empty = auto-detect)
	BuildDir      string        // CMake build directory (empty = <RepoRoot>/build/<Preset>)
	Preset        string        // CMake configure preset (default "release")
	Version       string        // explicit version override (empty = auto-derive from git/CMake)
	Component     string        // "all" (default), "cli", "editor", "sdk"
	CheckOnly     bool          // dry-run: report resolved version and targets without building
	SkipBuild     bool          // reuse already-built binaries in BuildDir
	StripSDK      bool          // strip debug symbols from bundled/installed SDK archives
	NoSign        bool          // macOS: skip codesigning the .app bundle
	Identity      string        // macOS: codesign identity ("-" for ad-hoc)
	IconPath      string        // macOS/Linux: custom icon path (.icns/.png on macOS, .png/.svg on Linux)
	NoDefaultIcon bool          // macOS: skip bundling the default Mercury icon
	MinMacOS      string        // macOS: LSMinimumSystemVersion / deployment target
	Force         bool          // bypass running-editor guard
	AppDir        string        // target installation directory (or .app path on macOS)
	SDKStore      string        // override SDK store dir
	StatePath     string        // override updater state.json path
	InstancesDir  string        // override editor instances dir (for tests)
	XDGDataHome   string        // override XDG_DATA_HOME for Linux .desktop/icon install (for tests)
	WaitPID       int           // wait for this PID to exit before replacing editor
	WaitTimeout   time.Duration // timeout for WaitPID (default 30s)
	RelaunchPath  string        // app bundle or executable to launch after updating
	RelaunchArgs  []string      // optional args passed when relaunching
	ExePath       string        // override current CLI binary path (for tests)
	OS            string        // override runtime.GOOS (for tests)
	Arch          string        // override runtime.GOARCH (for tests)
	Verbose       bool          // stream verbose build & packaging logs
	LogFn         func(string)  // optional progress callback
	BuildStdout   io.Writer     // optional stdout for cmake configure/build
	BuildStderr   io.Writer     // optional stderr for cmake configure/build
}

// LocalVersionInfo describes the resolved version metadata of a local checkout.
type LocalVersionInfo struct {
	Version string `json:"version"`
	Tag     string `json:"tag,omitempty"`
	Branch  string `json:"branch,omitempty"`
	Commit  string `json:"commit,omitempty"`
	Dirty   bool   `json:"dirty,omitempty"`
}

var (
	localVersionRe = regexp.MustCompile(`^[0-9A-Za-z][0-9A-Za-z.+_-]*$`)
	semverBaseRe   = regexp.MustCompile(`^\d+\.\d+(?:\.\d+)?$`)
	cmakeProjectRe = regexp.MustCompile(`(?i)project\s*\([^)]*?\bVERSION\s+([0-9]+(?:\.[0-9]+)*)`)
	branchSlugRe   = regexp.MustCompile(`[^a-z0-9]+`)
)

// FindRepoRoot walks upward from start (or CWD, falling back to the current
// executable directory) looking for a Mercury Engine checkout containing
// CMakeLists.txt, mercury/, and editor/.
func FindRepoRoot(start string) string {
	walkUp := func(dir string) string {
		if dir == "" {
			return ""
		}
		abs, err := filepath.Abs(dir)
		if err != nil {
			return ""
		}
		cur := abs
		for {
			if st, err := os.Stat(filepath.Join(cur, "CMakeLists.txt")); err == nil && !st.IsDir() {
				if mSt, err := os.Stat(filepath.Join(cur, "mercury")); err == nil && mSt.IsDir() {
					if eSt, err := os.Stat(filepath.Join(cur, "editor")); err == nil && eSt.IsDir() {
						if resolved, err := filepath.EvalSymlinks(cur); err == nil {
							return resolved
						}
						return cur
					}
				}
			}
			parent := filepath.Dir(cur)
			if parent == cur {
				return ""
			}
			cur = parent
		}
	}

	if start != "" {
		return walkUp(start)
	}
	if cwd, err := os.Getwd(); err == nil {
		if root := walkUp(cwd); root != "" {
			return root
		}
	}
	if exe, err := os.Executable(); err == nil {
		if resolved, err := filepath.EvalSymlinks(exe); err == nil {
			exe = resolved
		}
		if root := walkUp(filepath.Dir(exe)); root != "" {
			return root
		}
	}
	return ""
}

func validateLocalVersion(v string) error {
	if v == "" || v == "." || v == ".." || v == "current" {
		return fmt.Errorf("invalid local version %q", v)
	}
	if strings.ContainsAny(v, `/\`) {
		return fmt.Errorf("invalid local version %q: must not contain path separators", v)
	}
	if !localVersionRe.MatchString(v) {
		return fmt.Errorf("invalid local version %q: may only contain letters, digits, and . + _ -", v)
	}
	return nil
}

func sanitizeBranchSlug(branch string) string {
	s := strings.ToLower(strings.TrimSpace(branch))
	s = branchSlugRe.ReplaceAllString(s, "-")
	s = strings.Trim(s, "-")
	if len(s) > 24 {
		s = strings.TrimRight(s[:24], "-")
	}
	return s
}

func parseCMakeProjectVersion(repoRoot string) string {
	data, err := os.ReadFile(filepath.Join(repoRoot, "CMakeLists.txt"))
	if err != nil {
		return ""
	}
	if m := cmakeProjectRe.FindSubmatch(data); len(m) == 2 {
		return string(m[1])
	}
	return ""
}

func gitOutput(repoRoot string, args ...string) (string, error) {
	full := append([]string{"-C", repoRoot}, args...)
	cmd := exec.Command("git", full...)
	out, err := cmd.Output()
	if err != nil {
		return "", err
	}
	return strings.TrimSpace(string(out)), nil
}

// ResolveLocalVersion determines the version string to stamp into local
// builds, SDK manifests, and editor packages. Works on untagged dev branches
// without requiring a git release tag.
func ResolveLocalVersion(repoRoot, explicitVersion string) (LocalVersionInfo, error) {
	info := LocalVersionInfo{}

	if commit, err := gitOutput(repoRoot, "rev-parse", "--short=7", "HEAD"); err == nil {
		info.Commit = commit
	}
	if branch, err := gitOutput(repoRoot, "rev-parse", "--abbrev-ref", "HEAD"); err == nil {
		info.Branch = branch
	}
	if status, err := gitOutput(repoRoot, "status", "--porcelain"); err == nil && status != "" {
		info.Dirty = true
	}
	if tag, err := gitOutput(repoRoot, "describe", "--tags", "--exact-match", "HEAD"); err == nil && tag != "" {
		info.Tag = tag
	}

	if explicit := strings.TrimSpace(explicitVersion); explicit != "" {
		if err := validateLocalVersion(explicit); err != nil {
			return LocalVersionInfo{}, err
		}
		info.Version = explicit
		return info, nil
	}

	// If HEAD sits directly on a git tag, honor its normalized version even
	// when the working tree is dirty (appending -dev.<sha>.dirty rather than
	// falling back to CMakeLists.txt's base version).
	base := ""
	includeBranchSlug := true
	if info.Tag != "" {
		if norm := normalizeTag(info.Tag); validateLocalVersion(norm) == nil {
			if !info.Dirty {
				info.Version = norm
				return info, nil
			}
			base = norm
			includeBranchSlug = false
		}
	}

	if base == "" && strings.HasPrefix(info.Branch, "release/") {
		cand := strings.TrimPrefix(info.Branch, "release/")
		if semverBaseRe.MatchString(cand) {
			base = cand
			includeBranchSlug = false
		}
	}
	if base == "" {
		base = parseCMakeProjectVersion(repoRoot)
	}
	if base == "" {
		base = "0.0.0"
	}

	if info.Branch == "" || info.Branch == "HEAD" || info.Branch == "main" || info.Branch == "master" {
		includeBranchSlug = false
	}

	var parts []string
	if includeBranchSlug {
		if slug := sanitizeBranchSlug(info.Branch); slug != "" {
			parts = append(parts, slug)
		}
	}
	if info.Commit != "" {
		parts = append(parts, info.Commit)
	} else {
		parts = append(parts, "local")
	}
	if info.Dirty {
		parts = append(parts, "dirty")
	}

	ver := base + "-dev." + strings.Join(parts, ".")
	if err := validateLocalVersion(ver); err != nil {
		return LocalVersionInfo{}, err
	}
	info.Version = ver
	return info, nil
}

// RunLocal builds, packages, and installs Mercury components directly from a
// local source checkout without requiring a published GitLab/GitHub release tag.
func RunLocal(opts LocalOptions) (Result, error) {
	if opts.Component == "" {
		opts.Component = "all"
	}
	if opts.OS == "" {
		opts.OS = runtime.GOOS
	}
	if opts.Arch == "" {
		opts.Arch = runtime.GOARCH
	}
	if opts.Preset == "" {
		opts.Preset = "release"
	}
	if opts.Identity == "" {
		opts.Identity = "-"
	}

	components := expandComponents(opts.Component)
	if len(components) == 0 {
		return Result{}, fmt.Errorf("unknown component %q (expected all, cli, editor, or sdk)", opts.Component)
	}

	repoRoot := FindRepoRoot(opts.RepoRoot)
	if repoRoot == "" {
		if opts.RepoRoot != "" {
			return Result{}, fmt.Errorf("%q is not a Mercury Engine checkout (expected CMakeLists.txt, mercury/, and editor/)", opts.RepoRoot)
		}
		return Result{}, errors.New("could not locate a Mercury Engine checkout; run inside the repository or pass --repo-root <path>")
	}

	verInfo, err := ResolveLocalVersion(repoRoot, opts.Version)
	if err != nil {
		return Result{}, err
	}

	usedPreset := opts.BuildDir == ""
	buildDir := opts.BuildDir
	if buildDir == "" {
		buildDir = filepath.Join(repoRoot, "build", opts.Preset)
	}
	absBuild, err := filepath.Abs(buildDir)
	if err != nil {
		return Result{}, err
	}
	buildDir = absBuild

	logf := func(format string, args ...any) {
		if opts.LogFn != nil {
			opts.LogFn(fmt.Sprintf(format, args...))
		}
	}

	tagLabel := verInfo.Tag
	if tagLabel == "" {
		tagLabel = verInfo.Version
	}
	res := Result{
		Source:    "local:" + repoRoot,
		Channel:   "local",
		Tag:       tagLabel,
		CheckOnly: opts.CheckOnly,
	}

	if opts.CheckOnly {
		for _, comp := range components {
			res.Components = append(res.Components, planLocalComponent(comp, verInfo, buildDir, opts))
		}
		return res, nil
	}

	if !opts.SkipBuild {
		if err := buildLocalTargets(repoRoot, buildDir, opts.Preset, usedPreset, verInfo, components, opts); err != nil {
			return Result{}, err
		}
	} else {
		logf("Skipping CMake build (--skip-build); using %s", buildDir)
	}

	// Check the running-editor guard BEFORE mutating cli or sdk so a running
	// editor never leaves a partially updated / version-skewed installation.
	if hasComponent(components, "editor") {
		guardOpts := Options{
			Force:        opts.Force,
			WaitPID:      opts.WaitPID,
			WaitTimeout:  opts.WaitTimeout,
			InstancesDir: opts.InstancesDir,
		}
		if err := ensureNoRunningEditor(guardOpts); err != nil {
			return Result{}, fmt.Errorf("installing local editor: %w", err)
		}
	}

	anyUpdated := false
	installedSDKPath := ""
	for _, comp := range components {
		var rep ComponentReport
		switch comp {
		case "cli":
			rep, err = installLocalCLI(buildDir, verInfo, opts)
		case "sdk":
			rep, err = installLocalSDK(buildDir, verInfo, opts)
			if err == nil && rep.TargetPath != "" {
				installedSDKPath = rep.TargetPath
			}
		case "editor":
			rep, err = installLocalEditor(repoRoot, buildDir, verInfo, installedSDKPath, opts)
		}
		if err != nil {
			return Result{}, fmt.Errorf("installing local %s: %w", comp, err)
		}
		if rep.Updated {
			anyUpdated = true
		}
		res.Components = append(res.Components, rep)
	}

	refreshStateAfterLocal(opts.StatePath, res.Components)

	if anyUpdated && opts.RelaunchPath != "" {
		if err := relaunchTarget(opts.OS, opts.RelaunchPath, opts.RelaunchArgs); err != nil {
			return res, fmt.Errorf("local install applied, but relaunching %s failed: %w", opts.RelaunchPath, err)
		}
	}

	return res, nil
}

func planLocalComponent(comp string, verInfo LocalVersionInfo, buildDir string, opts LocalOptions) ComponentReport {
	rep := ComponentReport{
		Component:     comp,
		LatestVersion: verInfo.Version,
		AssetName:     buildDir,
	}
	switch comp {
	case "cli":
		rep.CurrentVersion = version.Version
		rep.UpdateNeeded = normalizeTag(rep.CurrentVersion) != verInfo.Version
		if target, err := resolveCurrentCLIPath(opts.ExePath); err == nil {
			rep.TargetPath = target
			built := filepath.Join(buildDir, "bin", cliBinaryName(opts.OS))
			if samePathOrFile(target, built) {
				rep.UpdateNeeded = false
				rep.SkippedReason = "running directly from build directory"
			}
		}
	case "sdk":
		rep.CurrentVersion = detectInstalledSDKVersion(opts.SDKStore)
		rep.UpdateNeeded = rep.CurrentVersion != verInfo.Version
		store := opts.SDKStore
		if store == "" {
			store, _ = sdk.StoreDir()
		}
		if store != "" {
			rep.TargetPath = filepath.Join(store, verInfo.Version)
		}
	case "editor":
		curVer, detectedPath := DetectInstalledEditorVersion(opts.OS, opts.AppDir)
		rep.CurrentVersion = curVer
		rep.UpdateNeeded = curVer != verInfo.Version
		rep.TargetPath = resolveLocalEditorTargetPath(opts.OS, opts.AppDir, detectedPath)
	}
	return rep
}

func resolveLocalEditorTargetPath(goos, appDir, detectedPath string) string {
	if goos == "darwin" {
		if appDir == "" {
			if detectedPath != "" {
				appDir = filepath.Dir(detectedPath)
			} else {
				appDir = "/Applications"
			}
		}
		if strings.HasSuffix(appDir, ".app") {
			return appDir
		}
		return filepath.Join(appDir, macospack.DefaultEditorName+".app")
	}
	if appDir != "" {
		return appDir
	}
	if goos == "windows" {
		if local := os.Getenv("LOCALAPPDATA"); local != "" {
			return filepath.Join(local, "Mercury", "Editor")
		}
		return ""
	}
	if home, err := os.UserHomeDir(); err == nil && home != "" {
		return filepath.Join(home, ".local", "share", "mercury", "editor")
	}
	return ""
}

func hasComponent(components []string, target string) bool {
	for _, c := range components {
		if c == target {
			return true
		}
	}
	return false
}

func cmakeTargetsForComponents(components []string) []string {
	need := map[string]bool{}
	for _, c := range components {
		switch c {
		case "cli":
			need["mercury_cli"] = true
		case "sdk":
			need["mercury_player"] = true
			need["mercury_runtime_host"] = true
			need["mercury_model_cook"] = true
			need["mercury-cook"] = true
		case "editor":
			need["mercury_editor"] = true
			need["mercury_player"] = true
			need["mercury_runtime_host"] = true
			need["mercury_model_cook"] = true
			need["mercury-cook"] = true
			need["mercury_materials_web"] = true
		}
	}
	var targets []string
	for _, t := range []string{
		"mercury_cli",
		"mercury_editor",
		"mercury_player",
		"mercury_runtime_host",
		"mercury_model_cook",
		"mercury-cook",
		"mercury_materials_web",
	} {
		if need[t] {
			targets = append(targets, t)
		}
	}
	return targets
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

const localCommitStampFile = ".mercury-local-commit"

func readLocalCommitStamp(buildDir string) string {
	data, err := os.ReadFile(filepath.Join(buildDir, localCommitStampFile))
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(data))
}

func writeLocalCommitStamp(buildDir, commit string) {
	if commit == "" {
		return
	}
	_ = os.WriteFile(filepath.Join(buildDir, localCommitStampFile), []byte(commit+"\n"), 0o644)
}

func localNeedsReconfigure(buildDir, preset, ver, commit, buildEditorFlag, goos, minMacOS string) bool {
	if _, err := os.Stat(filepath.Join(buildDir, "CMakeCache.txt")); err != nil {
		return true
	}
	if cmakeCacheValue(buildDir, "MERCURY_RELEASE_TAG") != ver {
		return true
	}
	if wantType := cmakeBuildTypeForPreset(preset); cmakeCacheValue(buildDir, "CMAKE_BUILD_TYPE") != wantType {
		return true
	}
	if goos == "darwin" && minMacOS != "" && cmakeCacheValue(buildDir, "CMAKE_OSX_DEPLOYMENT_TARGET") != minMacOS {
		return true
	}
	if cachedEditor := cmakeCacheValue(buildDir, "MERCURY_BUILD_EDITOR"); cachedEditor != "" {
		if normalizeCMakeBool(cachedEditor) != normalizeCMakeBool(buildEditorFlag) {
			return true
		}
	}
	if commit != "" && readLocalCommitStamp(buildDir) != commit {
		return true
	}
	return false
}

func buildLocalConfigureArgs(repoRoot, buildDir, preset string, usedPreset, existingCache bool, ver, buildEditorFlag, goos, minMacOS string) []string {
	common := []string{
		"-DMERCURY_RELEASE_TAG=" + ver,
		"-DMERCURY_BUILD_EDITOR=" + buildEditorFlag,
		"-DMERCURY_BUILD_TESTS=OFF",
		"-DMERCURY_BUILD_EXAMPLES=OFF",
	}
	if goos == "darwin" && minMacOS != "" {
		common = append(common, "-DCMAKE_OSX_DEPLOYMENT_TARGET="+minMacOS)
	}
	if !existingCache && usedPreset && fileExists(filepath.Join(repoRoot, "CMakePresets.json")) {
		return append([]string{"--preset", preset}, common...)
	}
	args := []string{
		"-S", repoRoot,
		"-B", buildDir,
		"-DCMAKE_BUILD_TYPE=" + cmakeBuildTypeForPreset(preset),
	}
	if !existingCache {
		args = append(args, "-G", "Ninja")
	}
	return append(args, common...)
}

func cmakeCacheValue(buildDir, key string) string {
	data, err := os.ReadFile(filepath.Join(buildDir, "CMakeCache.txt"))
	if err != nil {
		return ""
	}
	prefix := key + ":"
	for _, line := range strings.Split(string(data), "\n") {
		if strings.HasPrefix(line, prefix) {
			if idx := strings.IndexByte(line, '='); idx >= 0 {
				return strings.TrimSpace(line[idx+1:])
			}
		}
	}
	return ""
}

func cmakeBuildTypeForPreset(preset string) string {
	switch strings.ToLower(strings.TrimSpace(preset)) {
	case "debug":
		return "Debug"
	case "relwithdebinfo":
		return "RelWithDebInfo"
	default:
		return "Release"
	}
}

func buildLocalTargets(repoRoot, buildDir, preset string, usedPreset bool, verInfo LocalVersionInfo, components []string, opts LocalOptions) error {
	cmakeBin, err := exec.LookPath("cmake")
	if err != nil {
		return errors.New("cmake not found on PATH; install build tools with `mercury setup`")
	}
	targets := cmakeTargetsForComponents(components)
	if len(targets) == 0 {
		return nil
	}

	logf := func(format string, args ...any) {
		if opts.LogFn != nil {
			opts.LogFn(fmt.Sprintf(format, args...))
		}
	}

	runCMake := func(dir string, args ...string) error {
		cmd := exec.Command(cmakeBin, args...)
		if dir != "" {
			cmd.Dir = dir
		}
		if opts.BuildStdout != nil || opts.BuildStderr != nil {
			cmd.Stdout = opts.BuildStdout
			cmd.Stderr = opts.BuildStderr
			if err := cmd.Run(); err != nil {
				return fmt.Errorf("cmake %s: %w", strings.Join(args, " "), err)
			}
			return nil
		}
		var out bytes.Buffer
		cmd.Stdout = &out
		cmd.Stderr = &out
		if err := cmd.Run(); err != nil {
			msg := strings.TrimSpace(out.String())
			if msg != "" {
				return fmt.Errorf("cmake %s: %w\n%s", strings.Join(args, " "), err, msg)
			}
			return fmt.Errorf("cmake %s: %w", strings.Join(args, " "), err)
		}
		return nil
	}

	ver := verInfo.Version
	buildEditorFlag := "OFF"
	if hasComponent(components, "editor") {
		buildEditorFlag = "ON"
	}

	cachePath := filepath.Join(buildDir, "CMakeCache.txt")
	_, cacheErr := os.Stat(cachePath)
	existingCache := cacheErr == nil
	if !existingCache || localNeedsReconfigure(buildDir, preset, ver, verInfo.Commit, buildEditorFlag, opts.OS, opts.MinMacOS) {
		if !existingCache {
			logf("Configuring CMake build at %s (version %s)...", buildDir, ver)
		} else {
			logf("Reconfiguring CMake build at %s (version %s)...", buildDir, ver)
		}
		cfgArgs := buildLocalConfigureArgs(repoRoot, buildDir, preset, usedPreset, existingCache, ver, buildEditorFlag, opts.OS, opts.MinMacOS)
		if err := runCMake(repoRoot, cfgArgs...); err != nil {
			return err
		}
		writeLocalCommitStamp(buildDir, verInfo.Commit)
	}

	logf("Building %s in %s...", strings.Join(targets, ", "), buildDir)
	buildArgs := []string{"--build", buildDir, "--target"}
	buildArgs = append(buildArgs, targets...)
	buildArgs = append(buildArgs, "--parallel")
	return runCMake(repoRoot, buildArgs...)
}

func cliBinaryName(goos string) string {
	if goos == "windows" {
		return "mercury.exe"
	}
	return "mercury"
}

func resolveCurrentCLIPath(override string) (string, error) {
	if override != "" {
		return override, nil
	}
	exePath, err := os.Executable()
	if err != nil {
		return "", err
	}
	if resolved, err := filepath.EvalSymlinks(exePath); err == nil {
		exePath = resolved
	}
	return exePath, nil
}

func samePathOrFile(a, b string) bool {
	if a == "" || b == "" {
		return false
	}
	if fiA, errA := os.Stat(a); errA == nil {
		if fiB, errB := os.Stat(b); errB == nil {
			return os.SameFile(fiA, fiB)
		}
	}
	absA, _ := filepath.Abs(a)
	absB, _ := filepath.Abs(b)
	return absA != "" && absA == absB
}

func installLocalCLI(buildDir string, verInfo LocalVersionInfo, opts LocalOptions) (ComponentReport, error) {
	rep := ComponentReport{
		Component:      "cli",
		CurrentVersion: version.Version,
		LatestVersion:  verInfo.Version,
		UpdateNeeded:   true,
	}

	builtBin := filepath.Join(buildDir, "bin", cliBinaryName(opts.OS))
	if st, err := os.Stat(builtBin); err != nil || st.IsDir() {
		return rep, fmt.Errorf("built CLI binary not found at %s (build mercury_cli or omit --skip-build)", builtBin)
	}
	rep.AssetName = builtBin

	if err := os.Chmod(builtBin, 0o755); err != nil {
		return rep, err
	}
	if out, err := exec.Command(builtBin, "version").CombinedOutput(); err != nil {
		return rep, fmt.Errorf("built CLI binary failed smoke check: %w\n%s", err, string(out))
	}

	exePath, err := resolveCurrentCLIPath(opts.ExePath)
	if err != nil {
		return rep, err
	}
	rep.TargetPath = exePath

	if samePathOrFile(exePath, builtBin) {
		rep.UpdateNeeded = false
		rep.SkippedReason = "running directly from build directory"
		return rep, nil
	}

	if err := replaceBinaryAtomically(exePath, builtBin); err != nil {
		return rep, err
	}

	rep.Updated = true
	return rep, nil
}

func installLocalSDK(buildDir string, verInfo LocalVersionInfo, opts LocalOptions) (ComponentReport, error) {
	curVer := detectInstalledSDKVersion(opts.SDKStore)
	rep := ComponentReport{
		Component:      "sdk",
		CurrentVersion: curVer,
		LatestVersion:  verInfo.Version,
		AssetName:      buildDir,
		UpdateNeeded:   true,
	}

	installed, err := sdk.InstallFromBuild(opts.SDKStore, buildDir, verInfo.Version, "", opts.StripSDK)
	if err != nil {
		return rep, err
	}

	rep.Updated = true
	rep.TargetPath = installed.Path
	return rep, nil
}

func findLocalEditorIcon(repoRoot, existingApp string) string {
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
	if existingApp != "" {
		candidates = append(candidates, filepath.Join(existingApp, "Contents", "Resources", "AppIcon.icns"))
	}
	for _, c := range candidates {
		if fileExists(c) {
			return c
		}
	}
	return ""
}

func makeStagingTempDir(targetPath string) (string, error) {
	if targetPath != "" {
		parent := filepath.Dir(targetPath)
		if err := os.MkdirAll(parent, 0o755); err == nil {
			if dir, err := os.MkdirTemp(parent, ".mercury-local-editor-*"); err == nil {
				return dir, nil
			}
		}
	}
	return os.MkdirTemp("", "mercury-local-editor-*")
}

func installLocalEditor(repoRoot, buildDir string, verInfo LocalVersionInfo, prebuiltSDKDir string, opts LocalOptions) (ComponentReport, error) {
	curVer, detectedPath := DetectInstalledEditorVersion(opts.OS, opts.AppDir)
	rep := ComponentReport{
		Component:      "editor",
		CurrentVersion: curVer,
		LatestVersion:  verInfo.Version,
		AssetName:      buildDir,
		UpdateNeeded:   true,
		TargetPath:     detectedPath,
	}

	guardOpts := Options{
		Force:        opts.Force,
		WaitPID:      opts.WaitPID,
		WaitTimeout:  opts.WaitTimeout,
		InstancesDir: opts.InstancesDir,
	}

	if opts.OS == "darwin" {
		destApp := resolveLocalEditorTargetPath(opts.OS, opts.AppDir, detectedPath)
		tmpDir, err := makeStagingTempDir(destApp)
		if err != nil {
			return rep, err
		}
		defer os.RemoveAll(tmpDir)

		iconPath := opts.IconPath
		if iconPath == "" && !opts.NoDefaultIcon {
			iconPath = findLocalEditorIcon(repoRoot, destApp)
		}

		packRes, err := macospack.Package(macospack.Options{
			Target:         "editor",
			RepoRoot:       repoRoot,
			BuildDir:       buildDir,
			OutputDir:      tmpDir,
			Version:        verInfo.Version,
			MinMacOS:       opts.MinMacOS,
			IconPath:       iconPath,
			NoDefaultIcon:  true, // never block --local on live GitLab API calls
			Identity:       opts.Identity,
			NoSign:         opts.NoSign,
			SkipBuild:      true,
			PrebuiltSDKDir: prebuiltSDKDir,
			StripSDK:       opts.StripSDK,
			Zip:            false,
			Verbose:        opts.Verbose,
			LogFn:          opts.LogFn,
		})
		if err != nil {
			return rep, err
		}

		if err := ensureNoRunningEditor(guardOpts); err != nil {
			return rep, err
		}

		if err := replaceDirAtomically(destApp, packRes.AppDir); err != nil {
			if errors.Is(err, os.ErrPermission) {
				return rep, fmt.Errorf("install %s: %w (try --app-dir ~/Applications)", destApp, err)
			}
			return rep, err
		}
		rep.TargetPath = destApp
		rep.Updated = true
		return rep, nil
	}

	destDir := resolveLocalEditorTargetPath(opts.OS, opts.AppDir, detectedPath)
	if destDir == "" {
		return rep, errors.New("could not determine editor install directory; pass --app-dir <path>")
	}
	tmpDir, err := makeStagingTempDir(destDir)
	if err != nil {
		return rep, err
	}
	defer os.RemoveAll(tmpDir)

	stageDir := filepath.Join(tmpDir, "mercury-editor")
	if err := stageLocalEditorDir(repoRoot, buildDir, stageDir, prebuiltSDKDir, verInfo, opts); err != nil {
		return rep, err
	}

	if err := ensureNoRunningEditor(guardOpts); err != nil {
		return rep, err
	}

	if err := replaceDirAtomically(destDir, stageDir); err != nil {
		return rep, err
	}
	if opts.OS == "linux" {
		desktopPath, err := installLinuxDesktopEntry(destDir, repoRoot, opts.IconPath, opts.XDGDataHome)
		if err != nil {
			return rep, err
		}
		if opts.LogFn != nil {
			opts.LogFn(fmt.Sprintf("Installed desktop entry: %s", desktopPath))
		}
	}
	rep.TargetPath = destDir
	rep.Updated = true
	return rep, nil
}

// stageLocalEditorDir assembles a self-contained non-macOS editor directory
// matching the CI release layout (binaries, materials, ui, web, sdk, version.json).
func stageLocalEditorDir(repoRoot, buildDir, stageDir, prebuiltSDKDir string, verInfo LocalVersionInfo, opts LocalOptions) error {
	if err := os.MkdirAll(stageDir, 0o755); err != nil {
		return err
	}

	ext := ""
	if opts.OS == "windows" {
		ext = ".exe"
	}
	editorName := "mercury_editor" + ext
	playerName := "mercury_player" + ext

	editorSrc := filepath.Join(buildDir, "bin", editorName)
	if !fileExists(editorSrc) {
		return fmt.Errorf("built editor binary not found at %s (omit --skip-build to compile it)", editorSrc)
	}
	playerSrc := filepath.Join(buildDir, "bin", playerName)
	if !fileExists(playerSrc) {
		return fmt.Errorf("built player binary not found at %s (omit --skip-build to compile it)", playerSrc)
	}

	if err := copySingleFile(editorSrc, filepath.Join(stageDir, editorName), 0o755); err != nil {
		return err
	}
	if err := copySingleFile(playerSrc, filepath.Join(stageDir, playerName), 0o755); err != nil {
		return err
	}

	// Copy runtime host and asset cooker binaries alongside mercury_editor.
	for _, helper := range []string{"mercury_runtime_host", "mercury_model_cook", "mercury-cook"} {
		helperName := helper + ext
		helperSrc := filepath.Join(buildDir, "bin", helperName)
		if fileExists(helperSrc) {
			if err := copySingleFile(helperSrc, filepath.Join(stageDir, helperName), 0o755); err != nil {
				return err
			}
		}
	}

	materialsSrc := filepath.Join(buildDir, "materials")
	if !dirExists(materialsSrc) {
		return fmt.Errorf("compiled materials directory missing at %s", materialsSrc)
	}
	if err := copyTree(materialsSrc, filepath.Join(stageDir, "materials")); err != nil {
		return err
	}

	if webMats := filepath.Join(buildDir, "materials_web"); dirExists(webMats) {
		if err := copyTree(webMats, filepath.Join(stageDir, "materials_web")); err != nil {
			return err
		}
	}

	uiSrc := filepath.Join(repoRoot, "mercury", "ui", "resources")
	if !dirExists(uiSrc) {
		return fmt.Errorf("UI resources directory missing at %s", uiSrc)
	}
	if err := copyTree(uiSrc, filepath.Join(stageDir, "ui")); err != nil {
		return err
	}

	if webSrc := filepath.Join(repoRoot, "mercury", "web"); dirExists(webSrc) {
		if err := copyTree(webSrc, filepath.Join(stageDir, "web")); err != nil {
			return err
		}
	}

	if prebuiltSDKDir != "" && dirExists(prebuiltSDKDir) {
		sdkDest := filepath.Join(stageDir, "sdk")
		if err := copyTree(prebuiltSDKDir, sdkDest); err != nil {
			return err
		}
		_ = os.Remove(filepath.Join(sdkDest, "sdk-manifest.json"))
		sdkBinDir := filepath.Join(sdkDest, "bin")
		if !fileExists(filepath.Join(sdkBinDir, playerName)) {
			if err := os.MkdirAll(sdkBinDir, 0o755); err != nil {
				return err
			}
			if err := copySingleFile(playerSrc, filepath.Join(sdkBinDir, playerName), 0o755); err != nil {
				return err
			}
		}
	} else if fileExists(filepath.Join(buildDir, "CMakeCache.txt")) {
		cmakeBin, err := exec.LookPath("cmake")
		if err != nil {
			return errors.New("cmake not found on PATH; cannot install bundled SDK")
		}
		cmd := exec.Command(cmakeBin, "--install", buildDir, "--prefix", stageDir, "--component", "sdk")
		if out, err := cmd.CombinedOutput(); err != nil {
			return fmt.Errorf("cmake --install sdk failed: %w\n%s", err, string(out))
		}
		sdkBinDir := filepath.Join(stageDir, "sdk", "bin")
		if err := os.MkdirAll(sdkBinDir, 0o755); err != nil {
			return err
		}
		if err := copySingleFile(playerSrc, filepath.Join(sdkBinDir, playerName), 0o755); err != nil {
			return err
		}
		if opts.StripSDK {
			if err := stripLocalArchives(filepath.Join(stageDir, "sdk", "lib")); err != nil {
				return err
			}
		}
	}

	if opts.OS == "linux" {
		if iconSrc := findLinuxEditorIcon("", repoRoot, opts.IconPath); iconSrc != "" {
			iconName := "icon" + strings.ToLower(filepath.Ext(iconSrc))
			if err := copySingleFile(iconSrc, filepath.Join(stageDir, iconName), 0o644); err != nil {
				return err
			}
		}
	}

	return writeLocalVersionJSON(stageDir, verInfo)
}

func stripLocalArchives(libDir string) error {
	stripBin, err := exec.LookPath("strip")
	if err != nil {
		return nil
	}
	archives, err := filepath.Glob(filepath.Join(libDir, "*.a"))
	if err != nil {
		return err
	}
	if len(archives) == 0 {
		return nil
	}
	sort.Strings(archives)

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
				if out, err := exec.Command(stripBin, "-S", a).CombinedOutput(); err != nil {
					errMu.Lock()
					if firstErr == nil {
						firstErr = fmt.Errorf("strip %s: %w\n%s", a, err, string(out))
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

func writeLocalVersionJSON(dir string, verInfo LocalVersionInfo) error {
	payload := map[string]any{
		"version": verInfo.Version,
		"tag":     verInfo.Tag,
		"source":  "local",
	}
	if verInfo.Branch != "" {
		payload["branch"] = verInfo.Branch
	}
	if verInfo.Commit != "" {
		payload["commit"] = verInfo.Commit
	}
	if verInfo.Dirty {
		payload["dirty"] = true
	}
	raw, err := json.MarshalIndent(payload, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(dir, "version.json"), append(raw, '\n'), 0o644)
}

// refreshStateAfterLocal updates CurrentEditorVersion and availability flags
// in an existing state.json without clobbering cached remote release metadata.
func refreshStateAfterLocal(statePath string, reports []ComponentReport) {
	prev, err := LoadState(statePath)
	if err != nil || prev.LastCheckedAt == "" {
		return
	}
	for _, r := range reports {
		if !r.Updated {
			continue
		}
		switch r.Component {
		case "editor":
			prev.CurrentEditorVersion = r.LatestVersion
			if prev.LatestVersion != "" {
				prev.EditorUpdateAvail = needsUpdate(r.LatestVersion, prev.LatestVersion)
			}
		case "sdk":
			if prev.LatestVersion != "" {
				prev.SDKUpdateAvail = needsUpdate(r.LatestVersion, prev.LatestVersion)
			}
		case "cli":
			if prev.LatestVersion != "" {
				prev.CLIUpdateAvail = needsUpdate(r.LatestVersion, prev.LatestVersion)
			}
		}
	}
	_ = SaveState(statePath, prev)
}

func fileExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && !st.IsDir()
}

func dirExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.IsDir()
}

func copySingleFile(src, dst string, mode os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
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
