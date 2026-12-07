// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package update checks for and applies verified updates to the mercury CLI,
// Mercury SDK, and Mercury Editor from GitLab releases (default), GitHub, or
// a custom release manifest URL.
package update

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"time"

	"git.smadhur.dev/mercury/cli/internal/sdk"
	"git.smadhur.dev/mercury/cli/internal/version"
)

const (
	DefaultGitLabAPI = "https://git.smadhur.dev/api/v4/projects/mercury%2Fmercury/releases"
	DefaultGitHubAPI = "https://api.github.com/repos/siddhantmadhur/mercury-engine/releases"
)

// Asset describes a downloadable release file.
type Asset struct {
	Name   string `json:"name"`
	URL    string `json:"url"`
	SHA256 string `json:"sha256,omitempty"`
}

// Release describes one published Mercury release.
type Release struct {
	Tag         string  `json:"tag"`
	Name        string  `json:"name"`
	PublishedAt string  `json:"published_at,omitempty"`
	Assets      []Asset `json:"assets"`
}

// Options controls update checking and installation.
type Options struct {
	Source          string // "gitlab" (default), "github", or a manifest URL
	Version         string // specific tag; empty picks latest
	Component       string // "all", "cli", "editor", "sdk"
	CheckOnly       bool
	AllowUnverified bool
	AppDir          string // target dir for Mercury Editor.app / editor install
	SDKStore        string // override SDK store dir
	ExePath         string // override current CLI path (primarily for tests)
	OS              string // override runtime.GOOS (for tests)
	Arch            string // override runtime.GOARCH (for tests)
}

// ComponentReport describes the check/update status of one component.
type ComponentReport struct {
	Component      string `json:"component"`
	CurrentVersion string `json:"current_version,omitempty"`
	LatestVersion  string `json:"latest_version"`
	AssetName      string `json:"asset_name,omitempty"`
	AssetURL       string `json:"asset_url,omitempty"`
	UpdateNeeded   bool   `json:"update_needed"`
	Updated        bool   `json:"updated"`
	TargetPath     string `json:"target_path,omitempty"`
	SkippedReason  string `json:"skipped_reason,omitempty"`
}

// Result summarizes a check or update run.
type Result struct {
	Source     string            `json:"source"`
	Tag        string            `json:"tag"`
	CheckOnly  bool              `json:"check_only"`
	Components []ComponentReport `json:"components"`
}

// Run checks for and optionally applies updates according to opts.
func Run(opts Options) (Result, error) {
	if opts.Source == "" {
		opts.Source = "gitlab"
	}
	if opts.Component == "" {
		opts.Component = "all"
	}
	if opts.OS == "" {
		opts.OS = runtime.GOOS
	}
	if opts.Arch == "" {
		opts.Arch = runtime.GOARCH
	}

	rel, sourceDesc, err := FetchRelease(opts.Source, opts.Version)
	if err != nil {
		return Result{}, err
	}

	checksums := loadChecksums(rel, opts.AllowUnverified)
	targetVer := normalizeTag(rel.Tag)

	components := expandComponents(opts.Component)
	if len(components) == 0 {
		return Result{}, fmt.Errorf("unknown component %q (expected all, cli, editor, or sdk)", opts.Component)
	}

	res := Result{
		Source:    sourceDesc,
		Tag:       rel.Tag,
		CheckOnly: opts.CheckOnly,
	}

	for _, comp := range components {
		var rep ComponentReport
		switch comp {
		case "cli":
			rep, err = handleCLI(rel, targetVer, checksums, opts)
		case "sdk":
			rep, err = handleSDK(rel, targetVer, checksums, opts)
		case "editor":
			rep, err = handleEditor(rel, targetVer, checksums, opts)
		}
		if err != nil {
			return Result{}, fmt.Errorf("updating %s: %w", comp, err)
		}
		res.Components = append(res.Components, rep)
	}

	return res, nil
}

// FetchRelease queries GitLab, GitHub, or a custom manifest URL for the
// latest release or opts.Version.
func FetchRelease(source, wantedTag string) (Release, string, error) {
	var kind, url string
	switch strings.ToLower(source) {
	case "", "gitlab":
		kind = "gitlab"
		url = DefaultGitLabAPI
	case "github":
		kind = "github"
		url = DefaultGitHubAPI
	default:
		if !strings.HasPrefix(source, "http://") && !strings.HasPrefix(source, "https://") {
			return Release{}, "", fmt.Errorf("unsupported update source %q (use gitlab, github, or an http(s) URL)", source)
		}
		kind = "manifest"
		url = source
	}

	body, err := httpGetBytes(url)
	if err != nil {
		return Release{}, url, err
	}

	var releases []Release
	switch kind {
	case "gitlab":
		releases, err = parseGitLabReleases(body)
	case "github":
		releases, err = parseGitHubReleases(body)
	case "manifest":
		releases, err = parseManifest(body)
	}
	if err != nil {
		return Release{}, url, err
	}
	if len(releases) == 0 {
		return Release{}, url, fmt.Errorf("no releases found at %s", url)
	}

	if wantedTag != "" {
		want := normalizeTag(wantedTag)
		for _, r := range releases {
			if r.Tag == wantedTag || normalizeTag(r.Tag) == want {
				return r, url, nil
			}
		}
		return Release{}, url, fmt.Errorf("release %q not found at %s", wantedTag, url)
	}

	return releases[0], url, nil
}

func parseGitLabReleases(body []byte) ([]Release, error) {
	var raw []struct {
		TagName    string `json:"tag_name"`
		Name       string `json:"name"`
		ReleasedAt string `json:"released_at"`
		Assets     struct {
			Links []struct {
				Name string `json:"name"`
				URL  string `json:"url"`
			} `json:"links"`
		} `json:"assets"`
	}
	if err := json.Unmarshal(body, &raw); err != nil {
		return nil, fmt.Errorf("parse GitLab releases JSON: %w", err)
	}
	out := make([]Release, 0, len(raw))
	for _, r := range raw {
		rel := Release{
			Tag:         r.TagName,
			Name:        r.Name,
			PublishedAt: r.ReleasedAt,
		}
		for _, l := range r.Assets.Links {
			rel.Assets = append(rel.Assets, Asset{Name: l.Name, URL: l.URL})
		}
		out = append(out, rel)
	}
	return out, nil
}

func parseGitHubReleases(body []byte) ([]Release, error) {
	var raw []struct {
		TagName     string `json:"tag_name"`
		Name        string `json:"name"`
		PublishedAt string `json:"published_at"`
		Draft       bool   `json:"draft"`
		Assets      []struct {
			Name               string `json:"name"`
			BrowserDownloadURL string `json:"browser_download_url"`
		} `json:"assets"`
	}
	if err := json.Unmarshal(body, &raw); err != nil {
		return nil, fmt.Errorf("parse GitHub releases JSON: %w", err)
	}
	var out []Release
	for _, r := range raw {
		if r.Draft {
			continue
		}
		rel := Release{
			Tag:         r.TagName,
			Name:        r.Name,
			PublishedAt: r.PublishedAt,
		}
		for _, a := range r.Assets {
			rel.Assets = append(rel.Assets, Asset{Name: a.Name, URL: a.BrowserDownloadURL})
		}
		out = append(out, rel)
	}
	return out, nil
}

func parseManifest(body []byte) ([]Release, error) {
	trimmed := strings.TrimSpace(string(body))
	if strings.HasPrefix(trimmed, "[") {
		var list []Release
		if err := json.Unmarshal(body, &list); err != nil {
			return nil, fmt.Errorf("parse release manifest array: %w", err)
		}
		return list, nil
	}
	// Accept either a single Release object or {"releases": [...]}.
	var wrapper struct {
		Releases []Release `json:"releases"`
	}
	if err := json.Unmarshal(body, &wrapper); err == nil && len(wrapper.Releases) > 0 {
		return wrapper.Releases, nil
	}
	var single Release
	if err := json.Unmarshal(body, &single); err != nil {
		return nil, fmt.Errorf("parse release manifest: %w", err)
	}
	if single.Tag == "" && len(single.Assets) == 0 {
		// Might be GitLab single release array if empty, return empty.
		return nil, nil
	}
	return []Release{single}, nil
}

func loadChecksums(rel Release, allowUnverified bool) map[string]string {
	sums := make(map[string]string)
	for _, a := range rel.Assets {
		if a.SHA256 != "" {
			sums[a.Name] = strings.ToLower(a.SHA256)
		}
	}
	for _, a := range rel.Assets {
		lower := strings.ToLower(a.Name)
		if lower == "checksums.txt" || lower == "sha256sums" || lower == "sha256sums.txt" {
			data, err := httpGetBytes(a.URL)
			if err != nil {
				continue
			}
			sc := bufio.NewScanner(strings.NewReader(string(data)))
			for sc.Scan() {
				fields := strings.Fields(sc.Text())
				if len(fields) >= 2 && len(fields[0]) == 64 {
					name := strings.TrimPrefix(fields[1], "*")
					sums[filepath.Base(name)] = strings.ToLower(fields[0])
				}
			}
		}
	}
	_ = allowUnverified
	return sums
}

func handleCLI(rel Release, targetVer string, checksums map[string]string, opts Options) (ComponentReport, error) {
	curVer := version.Version
	rep := ComponentReport{
		Component:      "cli",
		CurrentVersion: curVer,
		LatestVersion:  targetVer,
		UpdateNeeded:   needsUpdate(curVer, targetVer),
	}

	asset, ok := matchCLIAsset(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		rep.SkippedReason = fmt.Sprintf("no CLI release asset for %s/%s", opts.OS, opts.Arch)
		return rep, nil
	}
	rep.AssetName = asset.Name
	rep.AssetURL = asset.URL

	if opts.CheckOnly || !rep.UpdateNeeded {
		return rep, nil
	}

	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return rep, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	tmpDir, err := os.MkdirTemp("", "mercury-cli-update-*")
	if err != nil {
		return rep, err
	}
	defer os.RemoveAll(tmpDir)

	archivePath := filepath.Join(tmpDir, asset.Name)
	if err := sdk.DownloadFile(asset.URL, archivePath); err != nil {
		return rep, err
	}
	if expectedSHA != "" {
		if err := sdk.VerifySHA256(archivePath, expectedSHA); err != nil {
			return rep, err
		}
	}

	extractDir := filepath.Join(tmpDir, "extract")
	if err := os.MkdirAll(extractDir, 0o755); err != nil {
		return rep, err
	}
	if err := sdk.ExtractArchive(asset.Name, archivePath, extractDir); err != nil {
		return rep, err
	}

	binName := "mercury"
	if opts.OS == "windows" {
		binName = "mercury.exe"
	}
	newBin, err := findFileByName(extractDir, binName)
	if err != nil {
		return rep, fmt.Errorf("archive %s does not contain %s", asset.Name, binName)
	}

	// Smoke-check the downloaded binary before swapping.
	if err := os.Chmod(newBin, 0o755); err != nil {
		return rep, err
	}
	if out, err := exec.Command(newBin, "version").CombinedOutput(); err != nil {
		return rep, fmt.Errorf("new binary failed smoke check: %w\n%s", err, string(out))
	}

	exePath := opts.ExePath
	if exePath == "" {
		exePath, err = os.Executable()
		if err != nil {
			return rep, err
		}
		if resolved, err := filepath.EvalSymlinks(exePath); err == nil {
			exePath = resolved
		}
	}

	if err := replaceBinaryAtomically(exePath, newBin); err != nil {
		return rep, err
	}

	rep.Updated = true
	rep.TargetPath = exePath
	return rep, nil
}

func handleSDK(rel Release, targetVer string, checksums map[string]string, opts Options) (ComponentReport, error) {
	curVer := ""
	if curPath, err := sdk.CurrentPath(opts.SDKStore); err == nil {
		if raw, err := os.ReadFile(filepath.Join(curPath, "sdk-manifest.json")); err == nil {
			var meta sdk.Manifest
			if json.Unmarshal(raw, &meta) == nil {
				curVer = meta.Version
			}
		}
	}

	rep := ComponentReport{
		Component:      "sdk",
		CurrentVersion: curVer,
		LatestVersion:  targetVer,
		UpdateNeeded:   curVer == "" || needsUpdate(curVer, targetVer),
	}

	asset, ok := matchSDKAsset(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		rep.SkippedReason = fmt.Sprintf("no SDK release asset for %s/%s", opts.OS, opts.Arch)
		return rep, nil
	}
	rep.AssetName = asset.Name
	rep.AssetURL = asset.URL

	if opts.CheckOnly || !rep.UpdateNeeded {
		return rep, nil
	}

	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return rep, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	installed, err := sdk.InstallFromArchive(opts.SDKStore, asset.URL, targetVer, expectedSHA, "")
	if err != nil {
		return rep, err
	}
	rep.Updated = true
	rep.TargetPath = installed.Path
	return rep, nil
}

func handleEditor(rel Release, targetVer string, checksums map[string]string, opts Options) (ComponentReport, error) {
	rep := ComponentReport{
		Component:     "editor",
		LatestVersion: targetVer,
		UpdateNeeded:  true,
	}

	asset, ok := matchEditorAsset(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		rep.SkippedReason = fmt.Sprintf("no Editor release asset for %s/%s", opts.OS, opts.Arch)
		return rep, nil
	}
	rep.AssetName = asset.Name
	rep.AssetURL = asset.URL

	if opts.CheckOnly {
		return rep, nil
	}

	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return rep, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	tmpDir, err := os.MkdirTemp("", "mercury-editor-update-*")
	if err != nil {
		return rep, err
	}
	defer os.RemoveAll(tmpDir)

	archivePath := filepath.Join(tmpDir, asset.Name)
	if err := sdk.DownloadFile(asset.URL, archivePath); err != nil {
		return rep, err
	}
	if expectedSHA != "" {
		if err := sdk.VerifySHA256(archivePath, expectedSHA); err != nil {
			return rep, err
		}
	}

	extractDir := filepath.Join(tmpDir, "extract")
	if err := os.MkdirAll(extractDir, 0o755); err != nil {
		return rep, err
	}
	if err := sdk.ExtractArchive(asset.Name, archivePath, extractDir); err != nil {
		return rep, err
	}

	appDir := opts.AppDir
	if opts.OS == "darwin" {
		if appDir == "" {
			appDir = "/Applications"
		}
		srcApp, err := findDirByName(extractDir, "Mercury Editor.app")
		if err != nil {
			return rep, err
		}
		destApp := filepath.Join(appDir, "Mercury Editor.app")
		if err := replaceDirAtomically(destApp, srcApp); err != nil {
			return rep, err
		}
		rep.TargetPath = destApp
	} else {
		if appDir == "" {
			home, _ := os.UserHomeDir()
			appDir = filepath.Join(home, ".local", "share", "mercury", "editor")
		}
		srcRoot := extractDir
		entries, _ := os.ReadDir(extractDir)
		if len(entries) == 1 && entries[0].IsDir() {
			srcRoot = filepath.Join(extractDir, entries[0].Name())
		}
		if err := replaceDirAtomically(appDir, srcRoot); err != nil {
			return rep, err
		}
		rep.TargetPath = appDir
	}

	rep.Updated = true
	return rep, nil
}

func matchCLIAsset(assets []Asset, goos, goarch string) (Asset, bool) {
	return matchAsset(assets, "mercury-", goos, goarch, func(name string) bool {
		return !strings.Contains(name, "sdk") && !strings.Contains(name, "editor")
	})
}

func matchSDKAsset(assets []Asset, goos, goarch string) (Asset, bool) {
	return matchAsset(assets, "mercury-sdk-", goos, goarch, nil)
}

func matchEditorAsset(assets []Asset, goos, goarch string) (Asset, bool) {
	for _, a := range assets {
		low := strings.ToLower(a.Name)
		if goos == "darwin" && strings.Contains(low, "mercury editor") && strings.HasSuffix(low, ".zip") {
			return a, true
		}
	}
	return matchAsset(assets, "mercury-editor-", goos, goarch, nil)
}

func matchAsset(assets []Asset, prefix, goos, goarch string, extra func(string) bool) (Asset, bool) {
	osAliases := []string{goos}
	if goos == "darwin" {
		osAliases = append(osAliases, "macos")
	}
	archAliases := []string{goarch}
	if goarch == "amd64" {
		archAliases = append(archAliases, "x86_64")
	}
	for _, a := range assets {
		low := strings.ToLower(a.Name)
		if !strings.HasPrefix(low, prefix) {
			continue
		}
		if extra != nil && !extra(low) {
			continue
		}
		osMatch := false
		for _, oa := range osAliases {
			if strings.Contains(low, oa) {
				osMatch = true
				break
			}
		}
		if !osMatch {
			continue
		}
		archMatch := false
		for _, aa := range archAliases {
			if strings.Contains(low, aa) {
				archMatch = true
				break
			}
		}
		if archMatch || goos == "darwin" {
			return a, true
		}
	}
	return Asset{}, false
}

func replaceBinaryAtomically(dest, src string) error {
	dir := filepath.Dir(dest)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	staged := dest + ".new"
	backup := dest + ".bak"
	_ = os.Remove(staged)
	_ = os.Remove(backup)

	in, err := os.Open(src)
	if err != nil {
		return err
	}
	out, err := os.OpenFile(staged, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o755)
	if err != nil {
		_ = in.Close()
		return err
	}
	_, copyErr := io.Copy(out, in)
	closeErr := out.Close()
	_ = in.Close()
	if copyErr != nil {
		_ = os.Remove(staged)
		return copyErr
	}
	if closeErr != nil {
		_ = os.Remove(staged)
		return closeErr
	}

	hadOld := false
	if _, err := os.Lstat(dest); err == nil {
		if err := os.Rename(dest, backup); err != nil {
			_ = os.Remove(staged)
			return err
		}
		hadOld = true
	}
	if err := os.Rename(staged, dest); err != nil {
		if hadOld {
			_ = os.Rename(backup, dest)
		}
		_ = os.Remove(staged)
		return err
	}
	_ = os.Remove(backup)
	return nil
}

func replaceDirAtomically(dest, src string) error {
	parent := filepath.Dir(dest)
	if err := os.MkdirAll(parent, 0o755); err != nil {
		return err
	}
	staged := dest + ".new"
	backup := dest + ".bak"
	_ = os.RemoveAll(staged)
	_ = os.RemoveAll(backup)

	if err := copyTree(src, staged); err != nil {
		_ = os.RemoveAll(staged)
		return err
	}

	hadOld := false
	if _, err := os.Lstat(dest); err == nil {
		if err := os.Rename(dest, backup); err != nil {
			_ = os.RemoveAll(staged)
			return err
		}
		hadOld = true
	}
	if err := os.Rename(staged, dest); err != nil {
		if hadOld {
			_ = os.Rename(backup, dest)
		}
		_ = os.RemoveAll(staged)
		return err
	}
	_ = os.RemoveAll(backup)
	return nil
}

func copyTree(src, dst string) error {
	return filepath.Walk(src, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(src, path)
		if err != nil {
			return err
		}
		target := filepath.Join(dst, rel)
		if info.Mode()&os.ModeSymlink != 0 {
			link, err := os.Readlink(path)
			if err != nil {
				return err
			}
			return os.Symlink(link, target)
		}
		if info.IsDir() {
			return os.MkdirAll(target, info.Mode()|0o755)
		}
		in, err := os.Open(path)
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, info.Mode()&0o777)
		if err != nil {
			return err
		}
		if _, err := io.Copy(out, in); err != nil {
			_ = out.Close()
			return err
		}
		return out.Close()
	})
}

func findFileByName(root, target string) (string, error) {
	var found string
	err := filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if !info.IsDir() && info.Name() == target {
			found = path
			return filepath.SkipAll
		}
		return nil
	})
	if err != nil && !errors.Is(err, filepath.SkipAll) {
		return "", err
	}
	if found == "" {
		return "", fmt.Errorf("%s not found under %s", target, root)
	}
	return found, nil
}

func findDirByName(root, target string) (string, error) {
	var found string
	err := filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if info.IsDir() && info.Name() == target {
			found = path
			return filepath.SkipAll
		}
		return nil
	})
	if err != nil && !errors.Is(err, filepath.SkipAll) {
		return "", err
	}
	if found == "" {
		return "", fmt.Errorf("%s not found under %s", target, root)
	}
	return found, nil
}

func expandComponents(spec string) []string {
	switch strings.ToLower(spec) {
	case "all":
		return []string{"cli", "sdk", "editor"}
	case "cli", "sdk", "editor":
		return []string{strings.ToLower(spec)}
	default:
		return nil
	}
}

func normalizeTag(tag string) string {
	t := strings.TrimSpace(tag)
	t = strings.TrimPrefix(t, "release/")
	t = strings.TrimPrefix(t, "v")
	return t
}

func needsUpdate(current, latest string) bool {
	if current == "" || current == "dev" || strings.HasSuffix(current, "-dev") {
		return true
	}
	return compareSemver(normalizeTag(current), normalizeTag(latest)) < 0
}

func compareSemver(a, b string) int {
	pa := parseSemverParts(a)
	pb := parseSemverParts(b)
	for i := 0; i < 3; i++ {
		if pa[i] < pb[i] {
			return -1
		}
		if pa[i] > pb[i] {
			return 1
		}
	}
	if a == b {
		return 0
	}
	if strings.Contains(a, "-") && !strings.Contains(b, "-") {
		return -1
	}
	if !strings.Contains(a, "-") && strings.Contains(b, "-") {
		return 1
	}
	return strings.Compare(a, b)
}

func parseSemverParts(v string) [3]int {
	core := strings.SplitN(v, "-", 2)[0]
	parts := strings.Split(core, ".")
	var out [3]int
	for i := 0; i < 3 && i < len(parts); i++ {
		n, _ := strconv.Atoi(parts[i])
		out[i] = n
	}
	return out
}

func httpGetBytes(url string) ([]byte, error) {
	client := &http.Client{Timeout: 30 * time.Second}
	resp, err := client.Get(url)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return nil, fmt.Errorf("GET %s returned HTTP %d", url, resp.StatusCode)
	}
	return io.ReadAll(resp.Body)
}
