// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package sdk manages installed Mercury Engine SDK directories (headers,
// static archives, CMake package configs, and player binaries).
package sdk

import (
	"archive/tar"
	"archive/zip"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"time"

	"git.smadhur.dev/mercury/cli/internal/version"
)

// Manifest records metadata about an installed SDK directory.
type Manifest struct {
	Version     string `json:"version"`
	InstalledAt string `json:"installed_at"`
	Source      string `json:"source"`
	SourcePath  string `json:"source_path,omitempty"`
}

// InstalledSDK describes one SDK entry in the store.
type InstalledSDK struct {
	Version string   `json:"version"`
	Path    string   `json:"path"`
	Active  bool     `json:"active"`
	Meta    Manifest `json:"meta"`
}

// StoreDir returns the default Mercury SDK store directory.
func StoreDir() (string, error) {
	if env := os.Getenv("MERCURY_SDK_HOME"); env != "" {
		return filepath.Clean(env), nil
	}
	if runtime.GOOS == "windows" {
		if local := os.Getenv("LOCALAPPDATA"); local != "" {
			return filepath.Join(local, "Mercury", "sdk"), nil
		}
	} else {
		if xdg := os.Getenv("XDG_DATA_HOME"); xdg != "" {
			return filepath.Join(xdg, "mercury", "sdk"), nil
		}
		if home := os.Getenv("HOME"); home != "" {
			return filepath.Join(home, ".local", "share", "mercury", "sdk"), nil
		}
	}
	cwd, err := os.Getwd()
	if err != nil {
		return "", err
	}
	return filepath.Join(cwd, ".mercury-sdk"), nil
}

// CurrentPath returns the active SDK directory path (from MERCURY_SDK or the
// store's `current` symlink).
func CurrentPath(store string) (string, error) {
	if env := os.Getenv("MERCURY_SDK"); env != "" {
		if info, err := os.Stat(env); err == nil && info.IsDir() {
			return env, nil
		}
	}
	if store == "" {
		var err error
		store, err = StoreDir()
		if err != nil {
			return "", err
		}
	}
	cur := filepath.Join(store, "current")
	resolved, err := filepath.EvalSymlinks(cur)
	if err != nil {
		return "", fmt.Errorf("no active SDK installed (checked %s): %w", cur, err)
	}
	return resolved, nil
}

// List returns all installed SDK versions in store.
func List(store string) ([]InstalledSDK, error) {
	if store == "" {
		var err error
		store, err = StoreDir()
		if err != nil {
			return nil, err
		}
	}
	entries, err := os.ReadDir(store)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, nil
		}
		return nil, err
	}

	activeTarget := ""
	if resolved, err := filepath.EvalSymlinks(filepath.Join(store, "current")); err == nil {
		activeTarget = filepath.Clean(resolved)
	}

	var out []InstalledSDK
	for _, entry := range entries {
		if entry.Name() == "current" || strings.HasPrefix(entry.Name(), ".") {
			continue
		}
		fullPath := filepath.Join(store, entry.Name())
		info, err := os.Stat(fullPath)
		if err != nil || !info.IsDir() {
			continue
		}
		meta := Manifest{Version: entry.Name()}
		if raw, err := os.ReadFile(filepath.Join(fullPath, "sdk-manifest.json")); err == nil {
			_ = json.Unmarshal(raw, &meta)
		}
		if meta.Version == "" {
			meta.Version = entry.Name()
		}
		canon, _ := filepath.EvalSymlinks(fullPath)
		if canon == "" {
			canon = filepath.Clean(fullPath)
		}
		out = append(out, InstalledSDK{
			Version: entry.Name(),
			Path:    fullPath,
			Active:  activeTarget != "" && filepath.Clean(canon) == activeTarget,
			Meta:    meta,
		})
	}

	sort.Slice(out, func(i, j int) bool {
		return out[i].Version < out[j].Version
	})
	return out, nil
}

// Use points <store>/current at the named installed version.
func Use(store, version string) (string, error) {
	if store == "" {
		var err error
		store, err = StoreDir()
		if err != nil {
			return "", err
		}
	}
	if err := validateVersionName(version); err != nil {
		return "", err
	}
	target := filepath.Join(store, version)
	info, err := os.Stat(target)
	if err != nil || !info.IsDir() {
		return "", fmt.Errorf("SDK version %q is not installed in %s", version, store)
	}
	if err := setCurrentSymlink(store, version); err != nil {
		return "", err
	}
	return target, nil
}

// Uninstall removes the named SDK version from store.
func Uninstall(store, version string) error {
	if store == "" {
		var err error
		store, err = StoreDir()
		if err != nil {
			return err
		}
	}
	if err := validateVersionName(version); err != nil {
		return err
	}
	target := filepath.Join(store, version)
	if _, err := os.Lstat(target); err != nil {
		return fmt.Errorf("SDK version %q is not installed", version)
	}
	curPath := filepath.Join(store, "current")
	if resolved, err := filepath.EvalSymlinks(curPath); err == nil {
		canonTarget, _ := filepath.EvalSymlinks(target)
		if filepath.Clean(resolved) == filepath.Clean(canonTarget) || filepath.Clean(resolved) == filepath.Clean(target) {
			_ = os.Remove(curPath)
		}
	}
	return os.RemoveAll(target)
}

// InstallFromBuild runs `cmake --install <buildDir> --component sdk` and
// installs the resulting SDK (plus mercury_player if built) into prefix or
// <store>/<version>.
func InstallFromBuild(store, buildDir, versionName, prefix string, strip bool) (InstalledSDK, error) {
	if buildDir == "" {
		return InstalledSDK{}, errors.New("--from-build directory is required")
	}
	absBuild, err := filepath.Abs(buildDir)
	if err != nil {
		return InstalledSDK{}, err
	}
	if _, err := os.Stat(filepath.Join(absBuild, "CMakeCache.txt")); err != nil {
		return InstalledSDK{}, fmt.Errorf("%s is not a configured CMake build directory (missing CMakeCache.txt)", absBuild)
	}
	cmakeBin, err := exec.LookPath("cmake")
	if err != nil {
		return InstalledSDK{}, errors.New("cmake not found on PATH")
	}

	if versionName == "" {
		versionName = detectVersionFromBuild(absBuild)
	}
	if versionName == "" {
		versionName = "local"
	}

	stage, err := os.MkdirTemp("", "mercury-sdk-stage-*")
	if err != nil {
		return InstalledSDK{}, err
	}
	defer os.RemoveAll(stage)

	cmd := exec.Command(cmakeBin, "--install", absBuild, "--prefix", stage, "--component", "sdk")
	if out, err := cmd.CombinedOutput(); err != nil {
		return InstalledSDK{}, fmt.Errorf("cmake --install failed: %w\n%s", err, string(out))
	}

	stagedSDK := filepath.Join(stage, "sdk")
	if _, err := os.Stat(stagedSDK); err != nil {
		return InstalledSDK{}, fmt.Errorf("staged SDK directory missing at %s", stagedSDK)
	}

	playerName := "mercury_player"
	if runtime.GOOS == "windows" {
		playerName = "mercury_player.exe"
	}
	playerSrc := filepath.Join(absBuild, "bin", playerName)
	if info, err := os.Stat(playerSrc); err == nil && !info.IsDir() {
		binDir := filepath.Join(stagedSDK, "bin")
		if err := os.MkdirAll(binDir, 0o755); err != nil {
			return InstalledSDK{}, err
		}
		if err := copyFile(playerSrc, filepath.Join(binDir, playerName), 0o755); err != nil {
			return InstalledSDK{}, err
		}
	}

	if strip {
		if err := stripArchives(filepath.Join(stagedSDK, "lib")); err != nil {
			return InstalledSDK{}, err
		}
	}

	return finalizeInstall(store, stagedSDK, versionName, prefix, Manifest{
		Version:     versionName,
		InstalledAt: time.Now().UTC().Format(time.RFC3339),
		Source:      "build",
		SourcePath:  absBuild,
	})
}

// InstallFromArchive installs an SDK from a local .tar.gz/.zip file or http(s)
// URL, verifying SHA-256 when sha256Hex is provided.
func InstallFromArchive(store, archivePathOrURL, versionName, sha256Hex, prefix string) (InstalledSDK, error) {
	return InstallFromArchiveWithSource(store, archivePathOrURL, versionName, sha256Hex, prefix, "archive")
}

// InstallFromArchiveWithSource installs an SDK from a local .tar.gz/.zip file
// or http(s) URL (including packaged editor archives that bundle an SDK),
// recording sourceLabel in sdk-manifest.json.
func InstallFromArchiveWithSource(store, archivePathOrURL, versionName, sha256Hex, prefix, sourceLabel string) (InstalledSDK, error) {
	if archivePathOrURL == "" {
		return InstalledSDK{}, errors.New("archive path or URL is required")
	}
	if sourceLabel == "" {
		sourceLabel = "archive"
	}

	archiveFile := archivePathOrURL
	if strings.HasPrefix(archivePathOrURL, "http://") || strings.HasPrefix(archivePathOrURL, "https://") {
		tmp, err := os.CreateTemp("", "mercury-sdk-dl-*"+archiveExt(archivePathOrURL))
		if err != nil {
			return InstalledSDK{}, err
		}
		tmpName := tmp.Name()
		_ = tmp.Close()
		defer os.Remove(tmpName)

		if err := DownloadFile(archivePathOrURL, tmpName); err != nil {
			return InstalledSDK{}, err
		}
		archiveFile = tmpName
	}

	if sha256Hex != "" {
		if err := VerifySHA256(archiveFile, sha256Hex); err != nil {
			return InstalledSDK{}, err
		}
	}

	stage, err := os.MkdirTemp("", "mercury-sdk-extract-*")
	if err != nil {
		return InstalledSDK{}, err
	}
	defer os.RemoveAll(stage)

	if err := ExtractArchive(archivePathOrURL, archiveFile, stage); err != nil {
		return InstalledSDK{}, err
	}

	sdkRoot, err := locateSDKRoot(stage)
	if err != nil {
		return InstalledSDK{}, err
	}

	// If the archive was a full editor bundle, also carry over mercury_player
	// into sdk/bin/ when not already present inside sdkRoot.
	copyPlayerIfPresent(stage, sdkRoot)

	if versionName == "" {
		versionName = strings.TrimSuffix(filepath.Base(archivePathOrURL), archiveExt(archivePathOrURL))
		versionName = strings.TrimPrefix(versionName, "mercury-sdk-")
		versionName = strings.TrimPrefix(versionName, "mercury-editor-")
		if versionName == "" {
			versionName = "archive"
		}
	}

	return finalizeInstall(store, sdkRoot, versionName, prefix, Manifest{
		Version:     versionName,
		InstalledAt: time.Now().UTC().Format(time.RFC3339),
		Source:      sourceLabel,
		SourcePath:  archivePathOrURL,
	})
}

// LinkEditor registers the SDK bundled inside a packaged Mercury Editor app.
func LinkEditor(store, appPath, versionName string) (InstalledSDK, error) {
	if store == "" {
		var err error
		store, err = StoreDir()
		if err != nil {
			return InstalledSDK{}, err
		}
	}
	if appPath == "" {
		var candidates []string
		switch runtime.GOOS {
		case "darwin":
			candidates = append(candidates,
				"/Applications/Mercury.app",
				"/Applications/Mercury Editor.app",
			)
			if home, err := os.UserHomeDir(); err == nil && home != "" {
				candidates = append(candidates,
					filepath.Join(home, "Applications", "Mercury.app"),
					filepath.Join(home, "Applications", "Mercury Editor.app"),
				)
			}
		case "windows":
			if local := os.Getenv("LOCALAPPDATA"); local != "" {
				candidates = append(candidates, filepath.Join(local, "Mercury", "Editor"))
			}
		default:
			if home, err := os.UserHomeDir(); err == nil && home != "" {
				candidates = append(candidates, filepath.Join(home, ".local", "share", "mercury", "editor"))
			}
		}
		for _, c := range candidates {
			if _, err := os.Stat(c); err == nil {
				appPath = c
				break
			}
		}
	}
	if appPath == "" {
		return InstalledSDK{}, errors.New("could not find installed Mercury Editor; pass --app <path>")
	}
	absApp, err := filepath.Abs(appPath)
	if err != nil {
		return InstalledSDK{}, err
	}

	sdkDir := absApp
	for _, sub := range []string{
		filepath.Join("Contents", "Resources", "sdk"),
		"sdk",
		filepath.Join("sdk", "sdk"),
	} {
		candidate := filepath.Join(absApp, sub)
		if validateSDKDir(candidate) == nil {
			sdkDir = candidate
			break
		}
	}
	if err := validateSDKDir(sdkDir); err != nil {
		return InstalledSDK{}, fmt.Errorf("invalid editor SDK at %s: %w", sdkDir, err)
	}

	if versionName == "" {
		versionName = "editor"
	}
	if err := validateVersionName(versionName); err != nil {
		return InstalledSDK{}, err
	}
	if err := os.MkdirAll(store, 0o755); err != nil {
		return InstalledSDK{}, err
	}
	linkPath := filepath.Join(store, versionName)
	_ = os.RemoveAll(linkPath)
	if err := os.Symlink(sdkDir, linkPath); err != nil {
		return InstalledSDK{}, err
	}
	if err := setCurrentSymlink(store, versionName); err != nil {
		return InstalledSDK{}, err
	}
	return InstalledSDK{
		Version: versionName,
		Path:    linkPath,
		Active:  true,
		Meta: Manifest{
			Version:     versionName,
			InstalledAt: time.Now().UTC().Format(time.RFC3339),
			Source:      "editor",
			SourcePath:  sdkDir,
		},
	}, nil
}

func finalizeInstall(store, srcDir, versionName, prefix string, meta Manifest) (InstalledSDK, error) {
	if err := validateSDKDir(srcDir); err != nil {
		return InstalledSDK{}, err
	}
	if err := validateVersionName(versionName); err != nil {
		return InstalledSDK{}, err
	}

	var dest string
	usingStore := prefix == ""
	if usingStore {
		if store == "" {
			var err error
			store, err = StoreDir()
			if err != nil {
				return InstalledSDK{}, err
			}
		}
		dest = filepath.Join(store, versionName)
	} else {
		var err error
		dest, err = filepath.Abs(prefix)
		if err != nil {
			return InstalledSDK{}, err
		}
	}

	if err := os.MkdirAll(filepath.Dir(dest), 0o755); err != nil {
		return InstalledSDK{}, err
	}
	backup := dest + ".bak"
	_ = os.RemoveAll(backup)
	hadOld := false
	if _, err := os.Lstat(dest); err == nil {
		if err := os.Rename(dest, backup); err != nil {
			return InstalledSDK{}, err
		}
		hadOld = true
	}

	if err := copyDir(srcDir, dest); err != nil {
		_ = os.RemoveAll(dest)
		if hadOld {
			_ = os.Rename(backup, dest)
		}
		return InstalledSDK{}, err
	}
	_ = os.RemoveAll(backup)

	rawMeta, _ := json.MarshalIndent(meta, "", "  ")
	_ = os.WriteFile(filepath.Join(dest, "sdk-manifest.json"), append(rawMeta, '\n'), 0o644)

	active := false
	if usingStore {
		if err := setCurrentSymlink(store, versionName); err != nil {
			return InstalledSDK{}, err
		}
		active = true
	}

	return InstalledSDK{
		Version: versionName,
		Path:    dest,
		Active:  active,
		Meta:    meta,
	}, nil
}

func validateSDKDir(dir string) error {
	required := []string{
		filepath.Join(dir, "include", "mercury", "scripting", "behaviour.h"),
		filepath.Join(dir, "cmake", "MercuryConfig.cmake"),
	}
	for _, p := range required {
		if _, err := os.Stat(p); err != nil {
			return fmt.Errorf("missing expected SDK file %s", p)
		}
	}
	return nil
}

func validateVersionName(name string) error {
	if name == "" || name == "." || name == ".." || name == "current" {
		return fmt.Errorf("invalid SDK version name %q", name)
	}
	if strings.ContainsAny(name, `/\`) {
		return fmt.Errorf("invalid SDK version name %q", name)
	}
	return nil
}

func setCurrentSymlink(store, version string) error {
	cur := filepath.Join(store, "current")
	tmp := filepath.Join(store, ".current.tmp")
	_ = os.Remove(tmp)
	if err := os.Symlink(version, tmp); err != nil {
		return err
	}
	return os.Rename(tmp, cur)
}

func detectVersionFromBuild(buildDir string) string {
	data, err := os.ReadFile(filepath.Join(buildDir, "generated", "mercury", "version.h"))
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(string(data), "\n") {
		if strings.Contains(line, "MERCURY_VERSION_STRING") {
			if idx := strings.Index(line, `"`); idx >= 0 {
				rest := line[idx+1:]
				if end := strings.Index(rest, `"`); end >= 0 {
					return rest[:end]
				}
			}
		}
	}
	return ""
}

func stripArchives(libDir string) error {
	stripBin, err := exec.LookPath("strip")
	if err != nil {
		return errors.New("strip not found on PATH")
	}
	entries, err := os.ReadDir(libDir)
	if err != nil {
		return err
	}
	for _, entry := range entries {
		if filepath.Ext(entry.Name()) != ".a" {
			continue
		}
		p := filepath.Join(libDir, entry.Name())
		if out, err := exec.Command(stripBin, "-S", p).CombinedOutput(); err != nil {
			return fmt.Errorf("strip %s: %w\n%s", p, err, string(out))
		}
	}
	return nil
}

// VerifySHA256 checks that file's SHA-256 hex digest matches expectedHex.
func VerifySHA256(filePath, expectedHex string) error {
	f, err := os.Open(filePath)
	if err != nil {
		return err
	}
	defer f.Close()

	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return err
	}
	actual := hex.EncodeToString(h.Sum(nil))
	expected := strings.ToLower(strings.TrimSpace(expectedHex))
	if actual != expected {
		return fmt.Errorf("SHA-256 mismatch for %s: expected %s, got %s", filepath.Base(filePath), expected, actual)
	}
	return nil
}

// ValidateDownloadURL requires HTTPS for non-loopback URLs so downloads
// cannot be silently downgraded to cleartext HTTP.
func ValidateDownloadURL(rawURL string) error {
	u, err := url.Parse(rawURL)
	if err != nil {
		return fmt.Errorf("invalid download URL %q: %w", rawURL, err)
	}
	switch strings.ToLower(u.Scheme) {
	case "https":
		return nil
	case "http":
		host := strings.ToLower(u.Hostname())
		if host == "localhost" || host == "127.0.0.1" || host == "::1" {
			return nil
		}
		return fmt.Errorf("refusing insecure http:// download URL %q (HTTPS is required)", rawURL)
	default:
		return fmt.Errorf("unsupported URL scheme %q in %q", u.Scheme, rawURL)
	}
}

// UserAgent returns the HTTP User-Agent sent by the Mercury CLI.
func UserAgent() string {
	ver := version.Version
	if ver == "" {
		ver = "dev"
	}
	return fmt.Sprintf("MercuryCLI/%s (%s; %s)", ver, runtime.GOOS, runtime.GOARCH)
}

// DownloadFile downloads url to destPath using an HTTP GET request.
func DownloadFile(rawURL, destPath string) error {
	if err := ValidateDownloadURL(rawURL); err != nil {
		return err
	}
	client := &http.Client{Timeout: 10 * time.Minute}
	req, err := http.NewRequest(http.MethodGet, rawURL, nil)
	if err != nil {
		return err
	}
	req.Header.Set("User-Agent", UserAgent())
	resp, err := client.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()

	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return fmt.Errorf("GET %s returned HTTP %d", rawURL, resp.StatusCode)
	}

	out, err := os.OpenFile(destPath, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	defer out.Close()

	if _, err := io.Copy(out, resp.Body); err != nil {
		return err
	}
	return out.Close()
}

// ExtractArchive safely extracts a .tar.gz/.tgz or .zip archive into destDir,
// rejecting path traversal ("..") and escaping symlinks.
func ExtractArchive(nameHint, archivePath, destDir string) error {
	lower := strings.ToLower(nameHint)
	switch {
	case strings.HasSuffix(lower, ".zip"):
		return extractZip(archivePath, destDir)
	case strings.HasSuffix(lower, ".tar.gz") || strings.HasSuffix(lower, ".tgz"):
		return extractTarGz(archivePath, destDir)
	default:
		// Sniff magic bytes: zip ("PK"), gzip (0x1f 0x8b).
		f, err := os.Open(archivePath)
		if err != nil {
			return err
		}
		var magic [2]byte
		_, _ = io.ReadFull(f, magic[:])
		_ = f.Close()
		if magic[0] == 'P' && magic[1] == 'K' {
			return extractZip(archivePath, destDir)
		}
		if magic[0] == 0x1f && magic[1] == 0x8b {
			return extractTarGz(archivePath, destDir)
		}
		return fmt.Errorf("unsupported archive format for %s", nameHint)
	}
}

func safeDestPath(destDir, entryName string) (string, error) {
	cleaned := filepath.Clean(entryName)
	if cleaned == "." {
		return destDir, nil
	}
	if filepath.IsAbs(cleaned) || strings.HasPrefix(cleaned, "..") {
		return "", fmt.Errorf("unsafe archive entry path %q", entryName)
	}
	full := filepath.Join(destDir, cleaned)
	rel, err := filepath.Rel(destDir, full)
	if err != nil || rel == ".." || strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
		return "", fmt.Errorf("archive entry escapes destination: %q", entryName)
	}
	return full, nil
}

func extractTarGz(archivePath, destDir string) error {
	f, err := os.Open(archivePath)
	if err != nil {
		return err
	}
	defer f.Close()

	gz, err := gzip.NewReader(f)
	if err != nil {
		return err
	}
	defer gz.Close()

	tr := tar.NewReader(gz)
	for {
		hdr, err := tr.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return err
		}
		target, err := safeDestPath(destDir, hdr.Name)
		if err != nil {
			return err
		}
		switch hdr.Typeflag {
		case tar.TypeDir:
			if err := os.MkdirAll(target, 0o755); err != nil {
				return err
			}
		case tar.TypeReg, tar.TypeRegA:
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			mode := os.FileMode(hdr.Mode) & 0o777
			if mode == 0 {
				mode = 0o644
			}
			out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
			if err != nil {
				return err
			}
			if _, err := io.Copy(out, tr); err != nil {
				_ = out.Close()
				return err
			}
			if err := out.Close(); err != nil {
				return err
			}
		case tar.TypeSymlink:
			linkTarget := hdr.Linkname
			if filepath.IsAbs(linkTarget) {
				return fmt.Errorf("unsafe absolute symlink in archive: %s -> %s", hdr.Name, linkTarget)
			}
			resolved := filepath.Clean(filepath.Join(filepath.Dir(target), linkTarget))
			rel, err := filepath.Rel(destDir, resolved)
			if err != nil || rel == ".." || strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
				return fmt.Errorf("symlink escapes destination: %s -> %s", hdr.Name, linkTarget)
			}
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			_ = os.Remove(target)
			if err := os.Symlink(linkTarget, target); err != nil {
				return err
			}
		}
	}
	return nil
}

func extractZip(archivePath, destDir string) error {
	r, err := zip.OpenReader(archivePath)
	if err != nil {
		return err
	}
	defer r.Close()

	for _, f := range r.File {
		target, err := safeDestPath(destDir, f.Name)
		if err != nil {
			return err
		}
		if f.FileInfo().IsDir() {
			if err := os.MkdirAll(target, 0o755); err != nil {
				return err
			}
			continue
		}
		if f.Mode()&os.ModeSymlink != 0 {
			rc, err := f.Open()
			if err != nil {
				return err
			}
			linkBytes, err := io.ReadAll(rc)
			_ = rc.Close()
			if err != nil {
				return err
			}
			linkTarget := string(linkBytes)
			if filepath.IsAbs(linkTarget) {
				return fmt.Errorf("unsafe absolute symlink in zip: %s -> %s", f.Name, linkTarget)
			}
			resolved := filepath.Clean(filepath.Join(filepath.Dir(target), linkTarget))
			rel, err := filepath.Rel(destDir, resolved)
			if err != nil || rel == ".." || strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
				return fmt.Errorf("zip symlink escapes destination: %s -> %s", f.Name, linkTarget)
			}
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			_ = os.Remove(target)
			if err := os.Symlink(linkTarget, target); err != nil {
				return err
			}
			continue
		}
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		rc, err := f.Open()
		if err != nil {
			return err
		}
		mode := f.Mode() & 0o777
		if mode == 0 {
			mode = 0o644
		}
		out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
		if err != nil {
			_ = rc.Close()
			return err
		}
		_, copyErr := io.Copy(out, rc)
		closeErr := out.Close()
		_ = rc.Close()
		if copyErr != nil {
			return copyErr
		}
		if closeErr != nil {
			return closeErr
		}
	}
	return nil
}

func locateSDKRoot(stage string) (string, error) {
	if validateSDKDir(stage) == nil {
		return stage, nil
	}
	if sub := filepath.Join(stage, "sdk"); validateSDKDir(sub) == nil {
		return sub, nil
	}
	entries, err := os.ReadDir(stage)
	if err != nil {
		return "", err
	}
	for _, entry := range entries {
		if !entry.IsDir() {
			continue
		}
		sub := filepath.Join(stage, entry.Name())
		if validateSDKDir(sub) == nil {
			return sub, nil
		}
		for _, nestedRel := range []string{
			"sdk",
			filepath.Join("sdk", "sdk"),
			filepath.Join("Contents", "Resources", "sdk"),
		} {
			if nested := filepath.Join(sub, nestedRel); validateSDKDir(nested) == nil {
				return nested, nil
			}
		}
	}

	// Fallback: walk extracted tree to locate a nested SDK root (e.g. deeper
	// editor bundle layouts).
	var found string
	_ = filepath.Walk(stage, func(path string, info os.FileInfo, walkErr error) error {
		if walkErr != nil || found != "" || !info.IsDir() {
			return nil
		}
		if validateSDKDir(path) == nil {
			found = path
			return filepath.SkipAll
		}
		return nil
	})
	if found != "" {
		return found, nil
	}
	return "", errors.New("archive does not contain a valid Mercury SDK layout")
}

func copyPlayerIfPresent(stage, sdkRoot string) {
	playerName := "mercury_player"
	if runtime.GOOS == "windows" {
		playerName = "mercury_player.exe"
	}
	destPlayer := filepath.Join(sdkRoot, "bin", playerName)
	if _, err := os.Stat(destPlayer); err == nil {
		return
	}
	var srcPlayer string
	_ = filepath.Walk(stage, func(path string, info os.FileInfo, err error) error {
		if err != nil || srcPlayer != "" || info.IsDir() {
			return nil
		}
		if info.Name() == playerName {
			srcPlayer = path
			return filepath.SkipAll
		}
		return nil
	})
	if srcPlayer == "" {
		return
	}
	if err := os.MkdirAll(filepath.Dir(destPlayer), 0o755); err != nil {
		return
	}
	_ = copyFile(srcPlayer, destPlayer, 0o755)
}

func archiveExt(p string) string {
	lower := strings.ToLower(p)
	if strings.HasSuffix(lower, ".tar.gz") {
		return ".tar.gz"
	}
	return filepath.Ext(p)
}

func copyFile(src, dst string, mode os.FileMode) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
	if err != nil {
		return err
	}
	defer out.Close()
	if _, err := io.Copy(out, in); err != nil {
		return err
	}
	return out.Close()
}

func copyDir(src, dst string) error {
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
		return copyFile(path, target, info.Mode()&0o777)
	})
}
