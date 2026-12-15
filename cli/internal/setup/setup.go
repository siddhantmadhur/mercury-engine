// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package setup replaces scripts/setup_project.pl and provides `mercury setup`
// and `mercury doctor` to install and verify Mercury Engine build tools,
// graphics SDKs, DXC, and WebAssembly support.
package setup

import (
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/sdk"
)

const (
	DXCVersion         = "v1.9.2609"
	DXCArchive         = "linux_dxc_2026_09_28.x86_x64.tar.gz"
	DXCSHA256          = "96faadc7f5c282d2ffda49804beb4c3ee38127bc252b723234e3c5cdf7aa39a1"
	VulkanSDKVersion   = "1.4.363.0"
	VulkanSDKMacSHA256 = "163431e0203c8215286a17cf393643ce6b951f77d1b4f74ab30821a1f0beb09b"
)

// Options configures `mercury setup`.
type Options struct {
	Web                bool
	DryRun             bool
	SkipSystemPackages bool
	RepoRoot           string
	Stdout             io.Writer
	OS                 string // optional override for tests
	Arch               string // optional override for tests
}

// StepResult records one setup action executed or planned.
type StepResult struct {
	Name    string   `json:"name"`
	Command []string `json:"command,omitempty"`
	Status  string   `json:"status"` // "ran", "planned", "skipped", "present"
	Detail  string   `json:"detail,omitempty"`
}

// SetupReport summarizes a `mercury setup` invocation.
type SetupReport struct {
	OS       string       `json:"os"`
	Arch     string       `json:"arch"`
	RepoRoot string       `json:"repo_root,omitempty"`
	DryRun   bool         `json:"dry_run"`
	Steps    []StepResult `json:"steps"`
}

// DoctorCheck represents one diagnostic item in `mercury doctor`.
type DoctorCheck struct {
	Name   string `json:"name"`
	Status string `json:"status"` // "ok", "warn", "fail"
	Detail string `json:"detail"`
	Fix    string `json:"fix,omitempty"`
}

// DoctorReport summarizes `mercury doctor`.
type DoctorReport struct {
	OS      string        `json:"os"`
	Arch    string        `json:"arch"`
	Healthy bool          `json:"healthy"`
	Checks  []DoctorCheck `json:"checks"`
}

// Run executes (or plans, with DryRun=true) Mercury Engine environment setup.
func Run(opts Options) (SetupReport, error) {
	goos := opts.OS
	if goos == "" {
		goos = runtime.GOOS
	}
	goarch := opts.Arch
	if goarch == "" {
		goarch = runtime.GOARCH
	}
	if goos != "linux" && goos != "darwin" {
		return SetupReport{}, errors.New("OS not supported")
	}

	repoRoot := opts.RepoRoot
	if repoRoot == "" {
		repoRoot = FindRepoRoot("")
	} else if abs, err := filepath.Abs(repoRoot); err == nil {
		repoRoot = abs
	}

	r := &runner{
		opts:     opts,
		goos:     goos,
		goarch:   goarch,
		repoRoot: repoRoot,
		out:      opts.Stdout,
	}
	if r.out == nil {
		r.out = io.Discard
	}

	if goos == "linux" {
		if err := r.setupLinux(); err != nil {
			return r.report(), err
		}
	} else {
		if err := r.setupMacOS(); err != nil {
			return r.report(), err
		}
	}

	return r.report(), nil
}

// Doctor inspects the local development environment and running Mercury editors.
func Doctor(repoRoot string) DoctorReport {
	if repoRoot == "" {
		repoRoot = FindRepoRoot("")
	}
	rep := DoctorReport{
		OS:      runtime.GOOS,
		Arch:    runtime.GOARCH,
		Healthy: true,
	}

	add := func(name, status, detail, fix string) {
		if status == "fail" {
			rep.Healthy = false
		}
		rep.Checks = append(rep.Checks, DoctorCheck{
			Name:   name,
			Status: status,
			Detail: detail,
			Fix:    fix,
		})
	}

	checkCmd := func(name, fix string, args ...string) {
		path, err := exec.LookPath(name)
		if err != nil {
			add(name, "fail", "not found on PATH", fix)
			return
		}
		detail := path
		if len(args) > 0 {
			if out, err := exec.Command(path, args...).CombinedOutput(); err == nil {
				firstLine := strings.TrimSpace(strings.SplitN(string(out), "\n", 2)[0])
				if firstLine != "" {
					detail = fmt.Sprintf("%s (%s)", path, firstLine)
				}
			}
		}
		add(name, "ok", detail, "")
	}

	checkOptionalCmd := func(name, fix string, args ...string) {
		path, err := exec.LookPath(name)
		if err != nil {
			add(name, "warn", "not found on PATH (optional; only required when building Mercury Engine from source)", fix)
			return
		}
		detail := path
		if len(args) > 0 {
			if out, err := exec.Command(path, args...).CombinedOutput(); err == nil {
				firstLine := strings.TrimSpace(strings.SplitN(string(out), "\n", 2)[0])
				if firstLine != "" {
					detail = fmt.Sprintf("%s (%s)", path, firstLine)
				}
			}
		}
		add(name, "ok", detail, "")
	}

	checkCmd("cmake", "Run `mercury setup` to install CMake.", "--version")
	checkCmd("ninja", "Run `mercury setup` to install Ninja.", "--version")
	checkOptionalCmd("go", "Install Go from https://go.dev/dl/ if building Mercury Engine from source.", "version")

	if path, err := exec.LookPath("ccache"); err != nil {
		add("ccache", "warn", "not found (optional, speeds up rebuilds)", "Run `mercury setup` to install ccache.")
	} else {
		add("ccache", "ok", path, "")
	}

	if dxc := findDXC(repoRoot); dxc == "" {
		add("dxc", "warn", "not found on PATH, VULKAN_SDK, or bin/ (optional; only required when building Mercury Engine from source)", "Run `mercury setup` to download and verify DXC if building Mercury Engine from source.")
	} else {
		add("dxc", "ok", dxc, "")
	}

	if runtime.GOOS == "darwin" {
		if _, err := exec.LookPath("brew"); err != nil {
			add("homebrew", "warn", "brew not found on PATH", "Install Homebrew from https://brew.sh.")
		} else {
			add("homebrew", "ok", "installed", "")
		}
	}

	if runtime.GOOS == "linux" {
		checkLinuxLibcurl(add)
	}

	if sdkPath, err := sdk.CurrentPath(""); err != nil {
		add("mercury-sdk", "warn", "no active installed SDK", "Run `mercury sdk install`, `mercury sdk install --from-build build/release`, or `mercury sdk link-editor`.")
	} else {
		add("mercury-sdk", "ok", sdkPath, "")
		if runtime.GOOS == "darwin" {
			if status, detail, fix := CheckSDKEmbree(sdkPath, HomebrewPrefixes); status != "" {
				add("embree", status, detail, fix)
			}
		}
	}

	live, err := discovery.ListLive()
	if err != nil {
		add("editors", "warn", fmt.Sprintf("could not inspect running editors: %v", err), "")
	} else if len(live) == 0 {
		add("editors", "ok", "no Mercury Editor currently running", "")
	} else {
		add("editors", "ok", fmt.Sprintf("%d running Mercury Editor instance(s)", len(live)), "")
	}

	return rep
}

// sdkUsesEmbree matches an SDK config built with Embree: the explicit marker
// newer SDKs write, or the unconditional find_dependency of SDKs up to 1.0.3.
var sdkUsesEmbree = regexp.MustCompile(`set\(Mercury_USES_EMBREE ON\)|if \(ON\)\s+find_dependency\(embree`)

// HomebrewPrefixes are where CheckSDKEmbree looks for an installed embree.
var HomebrewPrefixes = []string{"/opt/homebrew", "/usr/local"}

// CheckSDKEmbree reports whether a game can link the Embree library the SDK at
// sdkPath needs. It returns an empty status when the SDK does not use Embree.
// An SDK built with Embree needs either its own copy (sdk/lib, or
// Contents/Frameworks when the SDK lives inside Mercury.app) or an installed
// embree 4 CMake package; without either, `mercury build` fails at configure.
func CheckSDKEmbree(sdkPath string, brewPrefixes []string) (status, detail, fix string) {
	// `mercury sdk link-editor` and MERCURY_SDK can name a symlink to
	// Mercury.app/Contents/Resources/sdk; ../../Frameworks must be taken from
	// the real location.
	if real, err := filepath.EvalSymlinks(sdkPath); err == nil {
		sdkPath = real
	}
	config, err := os.ReadFile(filepath.Join(sdkPath, "cmake", "MercuryConfig.cmake"))
	if err != nil || !sdkUsesEmbree.Match(config) {
		return "", "", ""
	}
	for _, dir := range []string{
		filepath.Join(sdkPath, "lib"),
		filepath.Join(sdkPath, "..", "..", "Frameworks"),
	} {
		if matches, _ := filepath.Glob(filepath.Join(dir, "libembree4.*.dylib")); len(matches) > 0 {
			return "ok", "bundled with the SDK: " + filepath.Clean(matches[0]), ""
		}
	}
	for _, prefix := range brewPrefixes {
		if matches, _ := filepath.Glob(filepath.Join(prefix, "lib", "cmake", "embree-4*", "embree-config.cmake")); len(matches) > 0 {
			return "ok", "installed: " + filepath.Dir(matches[0]), ""
		}
	}
	return "fail", "the active SDK needs Embree 4 to build games, but it ships no copy and none is installed",
		"Run `brew install embree` (or `mercury setup`), or update the SDK with `mercury update --component sdk`."
}

// FindRepoRoot walks upward from start (or cwd) to locate a Mercury checkout.
func FindRepoRoot(start string) string {
	if start == "" {
		var err error
		start, err = os.Getwd()
		if err != nil {
			return ""
		}
	}
	cur, err := filepath.Abs(start)
	if err != nil {
		return ""
	}
	for {
		if fileExists(filepath.Join(cur, "CMakeLists.txt")) &&
			dirExists(filepath.Join(cur, "mercury")) &&
			dirExists(filepath.Join(cur, "editor")) {
			return cur
		}
		parent := filepath.Dir(cur)
		if parent == cur {
			return ""
		}
		cur = parent
	}
}

type runner struct {
	opts     Options
	goos     string
	goarch   string
	repoRoot string
	out      io.Writer
	steps    []StepResult
}

func (r *runner) report() SetupReport {
	return SetupReport{
		OS:       r.goos,
		Arch:     r.goarch,
		RepoRoot: r.repoRoot,
		DryRun:   r.opts.DryRun,
		Steps:    r.steps,
	}
}

func (r *runner) logf(format string, args ...any) {
	_, _ = fmt.Fprintf(r.out, format+"\n", args...)
}

func (r *runner) recordStep(step StepResult) {
	r.steps = append(r.steps, step)
	if !r.opts.DryRun {
		return
	}
	switch {
	case len(step.Command) > 0:
		r.logf("[dry-run] %s: %s", step.Name, strings.Join(step.Command, " "))
	case step.Detail != "":
		r.logf("[dry-run] %s: %s (%s)", step.Name, step.Status, step.Detail)
	default:
		r.logf("[dry-run] %s: %s", step.Name, step.Status)
	}
}

func (r *runner) execStep(name string, cmd ...string) error {
	if r.opts.DryRun {
		r.recordStep(StepResult{
			Name:    name,
			Command: cmd,
			Status:  "planned",
		})
		return nil
	}
	r.logf("==> %s...", name)
	c := exec.Command(cmd[0], cmd[1:]...)
	c.Stdout = r.out
	c.Stderr = r.out
	c.Stdin = os.Stdin
	if err := c.Run(); err != nil {
		return fmt.Errorf("%s failed: %w", name, err)
	}
	r.steps = append(r.steps, StepResult{
		Name:    name,
		Command: cmd,
		Status:  "ran",
	})
	return nil
}

func (r *runner) setupLinux() error {
	if !r.opts.SkipSystemPackages {
		if _, err := exec.LookPath("dnf"); err == nil {
			if err := r.installDnf(); err != nil {
				return err
			}
		} else {
			r.recordStep(StepResult{
				Name:   "system-packages",
				Status: "skipped",
				Detail: "Fedora (dnf) is the only supported Linux distribution; install dependencies manually",
			})
		}
	}

	if err := r.installDXCLinux(); err != nil {
		return err
	}
	if r.opts.Web {
		if err := r.setupWeb(); err != nil {
			return err
		}
	}
	return nil
}

func (r *runner) setupMacOS() error {
	if _, err := exec.LookPath("brew"); err != nil && !r.opts.DryRun {
		return errors.New("Homebrew not found. Please install Homebrew from https://brew.sh first")
	}
	if !r.opts.SkipSystemPackages {
		if err := r.execStep("homebrew-packages",
			"brew", "install", "cmake", "ninja", "ccache", "pkg-config",
			"embree", "molten-vk", "vulkan-loader", "vulkan-headers", "rust", "go",
		); err != nil {
			return err
		}
	}
	if r.repoRoot != "" && dirExists(filepath.Join(r.repoRoot, ".git")) {
		if err := r.execStep("git-submodules",
			"git", "-C", r.repoRoot, "submodule", "update", "--init", "--recursive",
		); err != nil {
			return err
		}
	}
	if err := r.installDXCMacOS(); err != nil {
		return err
	}
	if r.opts.Web {
		if err := r.setupWeb(); err != nil {
			return err
		}
	}
	return nil
}

func (r *runner) installDnf() error {
	return r.execStep("dnf-install",
		"sudo", "dnf", "install", "-y",
		"clang", "clang-tools-extra", "lld", "llvm", "compiler-rt", "gcc-c++",
		"cmake", "ninja-build", "ccache", "git", "curl", "pkgconf-pkg-config",
		"python3", "golang", "perl",
		"vulkan-loader-devel", "vulkan-headers", "vulkan-validation-layers",
		"vulkan-tools", "spirv-tools", "mesa-vulkan-drivers",
		"libX11-devel", "libXrandr-devel", "libXinerama-devel", "libXcursor-devel", "libXi-devel",
		"libxcb-devel", "wayland-devel", "libxkbcommon-devel", "libxkbcommon-x11-devel",
		"wayland-protocols-devel", "freetype-devel", "fontconfig-devel",
		"rust", "cargo", "libcurl-devel",
	)
}

func (r *runner) installDXCLinux() error {
	if dxc := findDXC(r.repoRoot); dxc != "" {
		r.recordStep(StepResult{Name: "dxc", Status: "present", Detail: dxc})
		return nil
	}
	if r.goarch != "amd64" {
		if r.opts.DryRun {
			r.recordStep(StepResult{
				Name:   "dxc",
				Status: "skipped",
				Detail: fmt.Sprintf("no prebuilt dxc for %s; install LunarG Vulkan SDK and set VULKAN_SDK", r.goarch),
			})
			return nil
		}
		return fmt.Errorf("no prebuilt dxc for %s; install the LunarG Vulkan SDK and set VULKAN_SDK", r.goarch)
	}
	if r.repoRoot == "" {
		r.recordStep(StepResult{Name: "dxc", Status: "skipped", Detail: "not inside Mercury checkout"})
		return nil
	}
	url := fmt.Sprintf("https://github.com/microsoft/DirectXShaderCompiler/releases/download/%s/%s", DXCVersion, DXCArchive)
	dest := filepath.Join(r.repoRoot, "bin", "dxc")
	if r.opts.DryRun {
		r.recordStep(StepResult{
			Name:    "dxc-linux",
			Command: []string{"download+sha256+extract", url, dest},
			Status:  "planned",
		})
		return nil
	}

	tmpDir, err := os.MkdirTemp("", "mercury-dxc-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(tmpDir)

	archive := filepath.Join(tmpDir, DXCArchive)
	r.logf("Downloading dxc %s into %s ...", DXCVersion, dest)
	if err := sdk.DownloadFile(url, archive); err != nil {
		return err
	}
	if err := sdk.VerifySHA256(archive, DXCSHA256); err != nil {
		return err
	}
	if err := os.MkdirAll(dest, 0o755); err != nil {
		return err
	}
	if err := sdk.ExtractArchive(DXCArchive, archive, dest); err != nil {
		return err
	}
	r.steps = append(r.steps, StepResult{Name: "dxc-linux", Status: "ran", Detail: dest})
	return nil
}

func (r *runner) installDXCMacOS() error {
	if dxc := findDXC(r.repoRoot); dxc != "" {
		r.recordStep(StepResult{Name: "dxc", Status: "present", Detail: dxc})
		return nil
	}
	if r.repoRoot == "" {
		r.recordStep(StepResult{Name: "dxc", Status: "skipped", Detail: "not inside Mercury checkout"})
		return nil
	}
	url := fmt.Sprintf("https://sdk.lunarg.com/sdk/download/%s/mac/vulkansdk-macos-%s.zip", VulkanSDKVersion, VulkanSDKVersion)
	dest := filepath.Join(r.repoRoot, "bin", "vulkansdk")
	if r.opts.DryRun {
		r.recordStep(StepResult{
			Name:    "dxc-macos",
			Command: []string{"download+sha256+install", url, dest},
			Status:  "planned",
		})
		return nil
	}

	tmpDir, err := os.MkdirTemp("", "mercury-vulkansdk-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(tmpDir)

	zipPath := filepath.Join(tmpDir, "vulkansdk.zip")
	r.logf("==> Fetching DXC from LunarG Vulkan SDK %s for macOS...", VulkanSDKVersion)
	if err := sdk.DownloadFile(url, zipPath); err != nil {
		return err
	}
	if err := sdk.VerifySHA256(zipPath, VulkanSDKMacSHA256); err != nil {
		return err
	}
	extracted := filepath.Join(tmpDir, "extracted")
	if err := os.MkdirAll(extracted, 0o755); err != nil {
		return err
	}
	if err := sdk.ExtractArchive(zipPath, zipPath, extracted); err != nil {
		return err
	}
	installer := findVulkanInstaller(extracted)
	if installer == "" {
		return errors.New("could not locate Vulkan SDK installer executable in archive")
	}
	if err := r.execStep("vulkansdk-install",
		installer, "install",
		"--root", dest,
		"--accept-licenses", "--default-answer", "--confirm-command",
	); err != nil {
		return err
	}
	return nil
}

func (r *runner) setupWeb() error {
	emcc, err1 := exec.LookPath("emcc")
	_, err2 := exec.LookPath("emcmake")
	if err1 != nil || err2 != nil {
		if r.goos == "darwin" {
			if err := r.execStep("install-emscripten", "brew", "install", "emscripten"); err != nil {
				return err
			}
		} else if !r.opts.DryRun {
			return errors.New("Emscripten (emcc/emcmake) not found; activate emsdk first")
		}
	} else {
		r.recordStep(StepResult{Name: "emscripten", Status: "present", Detail: emcc})
	}
	if embuilder, err := exec.LookPath("embuilder"); err == nil {
		if err := r.execStep("embuilder-glfw3", embuilder, "build", "contrib.glfw3"); err != nil {
			return err
		}
	} else if r.opts.DryRun {
		if err := r.execStep("embuilder-glfw3", "embuilder", "build", "contrib.glfw3"); err != nil {
			return err
		}
	}
	return nil
}

func checkLinuxLibcurl(add func(name, status, detail, fix string)) {
	candidates := []string{
		"/usr/include/curl/curl.h",
		"/usr/local/include/curl/curl.h",
		"/usr/include/x86_64-linux-gnu/curl/curl.h",
		"/usr/include/aarch64-linux-gnu/curl/curl.h",
	}
	if globbed, err := filepath.Glob("/usr/include/*/curl/curl.h"); err == nil {
		candidates = append(candidates, globbed...)
	}
	checkLibcurlWith(
		exec.LookPath,
		func(bin string, args ...string) ([]byte, error) {
			return exec.Command(bin, args...).CombinedOutput()
		},
		candidates,
		add,
	)
}

func checkLibcurlWith(
	lookPath func(string) (string, error),
	runCmd func(string, ...string) ([]byte, error),
	headerCandidates []string,
	add func(name, status, detail, fix string),
) {
	if pkgCfg, err := lookPath("pkg-config"); err == nil {
		if _, err := runCmd(pkgCfg, "--exists", "libcurl"); err == nil {
			detail := "found via pkg-config"
			if verOut, verr := runCmd(pkgCfg, "--modversion", "libcurl"); verr == nil {
				if v := strings.TrimSpace(string(verOut)); v != "" {
					detail = fmt.Sprintf("libcurl %s (via pkg-config)", v)
				}
			}
			add("libcurl-dev", "ok", detail, "")
			return
		}
	}
	for _, cand := range headerCandidates {
		if fileExists(cand) {
			add("libcurl-dev", "ok", cand, "")
			return
		}
	}
	add(
		"libcurl-dev",
		"fail",
		"libcurl development headers/pkg-config not found (required by MercuryConfig.cmake)",
		"Run `mercury setup` or install libcurl-devel on Fedora (`sudo dnf install -y libcurl-devel`).",
	)
}

func findDXC(repoRoot string) string {
	if p, err := exec.LookPath("dxc"); err == nil {
		return p
	}
	if vsdk := os.Getenv("VULKAN_SDK"); vsdk != "" {
		p := filepath.Join(vsdk, "bin", "dxc")
		if isExecutable(p) {
			return p
		}
	}
	if repoRoot != "" {
		for _, cand := range []string{
			filepath.Join(repoRoot, "bin", "dxc", "bin", "dxc"),
			filepath.Join(repoRoot, "bin", "vulkansdk", "macOS", "bin", "dxc"),
		} {
			if isExecutable(cand) {
				return cand
			}
		}
	}
	return ""
}

func findVulkanInstaller(root string) string {
	var found string
	_ = filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil || found != "" || info.IsDir() {
			return nil
		}
		if strings.HasPrefix(info.Name(), "vulkansdk-macOS-") && info.Mode()&0o111 != 0 {
			found = path
			return filepath.SkipAll
		}
		return nil
	})
	return found
}

func fileExists(p string) bool {
	info, err := os.Stat(p)
	return err == nil && !info.IsDir()
}

func dirExists(p string) bool {
	info, err := os.Stat(p)
	return err == nil && info.IsDir()
}

func isExecutable(p string) bool {
	info, err := os.Stat(p)
	return err == nil && !info.IsDir() && info.Mode()&0o111 != 0
}
