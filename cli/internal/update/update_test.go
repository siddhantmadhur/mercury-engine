// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package update

import (
	"archive/tar"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"git.smadhur.dev/mercury/cli/internal/sdk"
)

func buildTarGz(t *testing.T, files map[string]struct {
	content []byte
	mode    int64
}) ([]byte, string) {
	t.Helper()
	p := filepath.Join(t.TempDir(), "test.tar.gz")
	f, err := os.Create(p)
	if err != nil {
		t.Fatal(err)
	}
	gz := gzip.NewWriter(f)
	tw := tar.NewWriter(gz)
	for name, entry := range files {
		hdr := &tar.Header{
			Name: name,
			Mode: entry.mode,
			Size: int64(len(entry.content)),
		}
		if err := tw.WriteHeader(hdr); err != nil {
			t.Fatal(err)
		}
		if _, err := tw.Write(entry.content); err != nil {
			t.Fatal(err)
		}
	}
	_ = tw.Close()
	_ = gz.Close()
	_ = f.Close()
	raw, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(raw)
	return raw, hex.EncodeToString(sum[:])
}

func TestParseGitLabReleases(t *testing.T) {
	raw := `[{"tag_name":"v1.2.0","name":"Release 1.2.0","assets":{"links":[{"name":"mercury-linux-amd64.tar.gz","url":"https://example/cli.tar.gz"}]}}]`
	rels, err := parseGitLabReleases([]byte(raw))
	if err != nil || len(rels) != 1 || rels[0].Tag != "v1.2.0" || len(rels[0].Assets) != 1 {
		t.Fatalf("parseGitLabReleases: %+v, err=%v", rels, err)
	}
}

func TestUpdateCheckAndVerifiedInstall(t *testing.T) {
	cliAssetName := fmt.Sprintf("mercury-%s-%s.tar.gz", runtime.GOOS, runtime.GOARCH)
	sdkAssetName := fmt.Sprintf("mercury-sdk-%s-%s.tar.gz", runtime.GOOS, runtime.GOARCH)

	cliBytes, cliSHA := buildTarGz(t, map[string]struct {
		content []byte
		mode    int64
	}{
		"mercury": {content: []byte("#!/bin/sh\necho mercury 9.9.9\n"), mode: 0o755},
	})
	sdkBytes, sdkSHA := buildTarGz(t, map[string]struct {
		content []byte
		mode    int64
	}{
		"sdk/include/mercury/scripting/behaviour.h": {content: []byte("// h"), mode: 0o644},
		"sdk/cmake/MercuryConfig.cmake":             {content: []byte("# cfg"), mode: 0o644},
	})

	var srvURL string
	mux := http.NewServeMux()
	mux.HandleFunc("/manifest.json", func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode(Release{
			Tag:  "v9.9.9",
			Name: "9.9.9",
			Assets: []Asset{
				{Name: cliAssetName, URL: srvURL + "/" + cliAssetName},
				{Name: sdkAssetName, URL: srvURL + "/" + sdkAssetName},
				{Name: "checksums.txt", URL: srvURL + "/checksums.txt"},
			},
		})
	})
	mux.HandleFunc("/"+cliAssetName, func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write(cliBytes)
	})
	mux.HandleFunc("/"+sdkAssetName, func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write(sdkBytes)
	})
	var badChecksums bool
	mux.HandleFunc("/checksums.txt", func(w http.ResponseWriter, r *http.Request) {
		if badChecksums {
			fmt.Fprintf(w, "%s  %s\n", strings.Repeat("a", 64), cliAssetName)
			return
		}
		fmt.Fprintf(w, "%s  %s\n%s  %s\n", cliSHA, cliAssetName, sdkSHA, sdkAssetName)
	})

	srv := httptest.NewServer(mux)
	defer srv.Close()
	srvURL = srv.URL

	exePath := filepath.Join(t.TempDir(), "mercury")
	sdkStore := t.TempDir()

	// 1. Check-only does not modify files.
	statePath := filepath.Join(t.TempDir(), "state.json")
	res, err := Run(Options{
		Source:    srvURL + "/manifest.json",
		Component: "all",
		CheckOnly: true,
		ExePath:   exePath,
		SDKStore:  sdkStore,
		StatePath: statePath,
	})
	if err != nil {
		t.Fatalf("check-only failed: %v", err)
	}
	if res.Tag != "v9.9.9" || len(res.Components) != 3 {
		t.Fatalf("unexpected check result: %+v", res)
	}
	if _, err := os.Stat(exePath); !os.IsNotExist(err) {
		t.Fatal("check-only should not write binary")
	}

	// 2. Bad checksum fails closed.
	badChecksums = true
	if _, err := Run(Options{
		Source:    srvURL + "/manifest.json",
		Component: "cli",
		ExePath:   exePath,
		StatePath: statePath,
	}); err == nil {
		t.Fatal("expected checksum mismatch error")
	}
	badChecksums = false

	// 3. Valid CLI + SDK update succeeds.
	res, err = Run(Options{
		Source:    srvURL + "/manifest.json",
		Component: "cli",
		ExePath:   exePath,
		StatePath: statePath,
	})
	if err != nil || !res.Components[0].Updated {
		t.Fatalf("CLI update failed: %+v, err=%v", res, err)
	}
	if _, err := os.Stat(exePath); err != nil {
		t.Fatalf("expected updated exe at %s: %v", exePath, err)
	}

	resSDK, err := Run(Options{
		Source:    srvURL + "/manifest.json",
		Component: "sdk",
		SDKStore:  sdkStore,
		StatePath: statePath,
	})
	if err != nil || !resSDK.Components[0].Updated {
		t.Fatalf("SDK update failed: %+v, err=%v", resSDK, err)
	}
	cur, err := sdk.CurrentPath(sdkStore)
	if err != nil || !strings.HasSuffix(cur, "9.9.9") {
		t.Fatalf("expected active SDK 9.9.9, got %q (err=%v)", cur, err)
	}
}

func TestDetectInstalledEditorVersion(t *testing.T) {
	// macOS Info.plist
	macDir := t.TempDir()
	plistDir := filepath.Join(macDir, "Mercury Editor.app", "Contents")
	if err := os.MkdirAll(plistDir, 0o755); err != nil {
		t.Fatal(err)
	}
	plist := `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleShortVersionString</key>
<string>1.2.3</string>
</dict></plist>`
	if err := os.WriteFile(filepath.Join(plistDir, "Info.plist"), []byte(plist), 0o644); err != nil {
		t.Fatal(err)
	}
	ver, bundlePath := DetectInstalledEditorVersion("darwin", macDir)
	if ver != "1.2.3" || !strings.HasSuffix(bundlePath, "Mercury Editor.app") {
		t.Fatalf("macOS version detection got ver=%q path=%q", ver, bundlePath)
	}

	// Linux version.json
	linuxDir := t.TempDir()
	if err := os.WriteFile(filepath.Join(linuxDir, "version.json"), []byte(`{"version":"2.4.0"}`), 0o644); err != nil {
		t.Fatal(err)
	}
	ver, dirPath := DetectInstalledEditorVersion("linux", linuxDir)
	if ver != "2.4.0" || dirPath != linuxDir {
		t.Fatalf("linux version detection got ver=%q path=%q", ver, dirPath)
	}
}

func TestChannelFilteringETagAndEditorGuard(t *testing.T) {
	editorAssetName := "mercury-editor-linux-amd64.tar.gz"
	editorBytes, editorSHA := buildTarGz(t, map[string]struct {
		content []byte
		mode    int64
	}{
		"mercury-editor/mercury_editor": {content: []byte("#!/bin/sh\necho ok\n"), mode: 0o755},
	})

	var srvURL string
	var sawUA string
	var conditionalHits int
	mux := http.NewServeMux()
	mux.HandleFunc("/releases.json", func(w http.ResponseWriter, r *http.Request) {
		sawUA = r.Header.Get("User-Agent")
		w.Header().Set("ETag", `"etag-v1"`)
		if r.Header.Get("If-None-Match") == `"etag-v1"` {
			conditionalHits++
			w.WriteHeader(http.StatusNotModified)
			return
		}
		_ = json.NewEncoder(w).Encode([]Release{
			{
				Tag:          "v2.0.0-rc1",
				Name:         "2.0.0 RC1",
				Prerelease:   true,
				ReleaseNotes: "RC notes",
				Assets: []Asset{
					{Name: editorAssetName, URL: srvURL + "/" + editorAssetName},
					{Name: "SHA256SUMS", URL: srvURL + "/SHA256SUMS"},
				},
			},
			{
				Tag:          "v1.5.0",
				Name:         "1.5.0",
				ReleaseNotes: "Stable notes",
				Assets: []Asset{
					{Name: editorAssetName, URL: srvURL + "/" + editorAssetName},
					{Name: "SHA256SUMS", URL: srvURL + "/SHA256SUMS"},
				},
			},
		})
	})
	mux.HandleFunc("/"+editorAssetName, func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write(editorBytes)
	})
	mux.HandleFunc("/SHA256SUMS", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprintf(w, "%s  %s\n", editorSHA, editorAssetName)
	})

	srv := httptest.NewServer(mux)
	defer srv.Close()
	srvURL = srv.URL

	appDir := t.TempDir()
	if err := os.WriteFile(filepath.Join(appDir, "version.json"), []byte(`{"version":"1.5.0"}`), 0o644); err != nil {
		t.Fatal(err)
	}
	statePath := filepath.Join(t.TempDir(), "state.json")

	// Stable channel ignores v2.0.0-rc1 and sees editor 1.5.0 is already up-to-date.
	res, err := Run(Options{
		Source:    srvURL + "/releases.json",
		Channel:   ChannelStable,
		Component: "editor",
		CheckOnly: true,
		AppDir:    appDir,
		StatePath: statePath,
		OS:        "linux",
		Arch:      "amd64",
	})
	if err != nil {
		t.Fatalf("stable check failed: %v", err)
	}
	if !strings.HasPrefix(sawUA, "MercuryCLI/") {
		t.Fatalf("expected MercuryCLI User-Agent, got %q", sawUA)
	}
	if res.Tag != "v1.5.0" || res.Components[0].UpdateNeeded || res.Components[0].CurrentVersion != "1.5.0" {
		t.Fatalf("unexpected stable check result: %+v", res)
	}

	// Second check sends If-None-Match and receives HTTP 304 cached result.
	res2, err := Run(Options{
		Source:    srvURL + "/releases.json",
		Channel:   ChannelStable,
		Component: "editor",
		CheckOnly: true,
		AppDir:    appDir,
		StatePath: statePath,
		OS:        "linux",
		Arch:      "amd64",
	})
	if err != nil || !res2.NotModified || conditionalHits != 1 {
		t.Fatalf("expected 304 cached check, got res=%+v hits=%d err=%v", res2, conditionalHits, err)
	}

	// RC channel picks v2.0.0-rc1 and marks update available.
	resRC, err := Run(Options{
		Source:    srvURL + "/releases.json",
		Channel:   ChannelRC,
		Component: "editor",
		CheckOnly: true,
		AppDir:    appDir,
		StatePath: statePath,
		OS:        "linux",
		Arch:      "amd64",
	})
	if err != nil || resRC.Tag != "v2.0.0-rc1" || !resRC.Components[0].UpdateNeeded {
		t.Fatalf("expected RC update available, got %+v err=%v", resRC, err)
	}
	st, err := LoadState(statePath)
	if err != nil || !st.EditorUpdateAvail || st.LatestTag != "v2.0.0-rc1" || st.ReleaseNotes != "RC notes" {
		t.Fatalf("unexpected persisted state: %+v err=%v", st, err)
	}

	// Running-editor guard blocks overwrite when an alive editor PID is listed.
	instDir := t.TempDir()
	instJSON := fmt.Sprintf(`{"pid":%d,"endpoint":"http://127.0.0.1:12345"}`, os.Getpid())
	if err := os.WriteFile(filepath.Join(instDir, fmt.Sprintf("%d.json", os.Getpid())), []byte(instJSON), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := Run(Options{
		Source:       srvURL + "/releases.json",
		Channel:      ChannelRC,
		Component:    "editor",
		AppDir:       appDir,
		StatePath:    statePath,
		InstancesDir: instDir,
		OS:           "linux",
		Arch:         "amd64",
	}); err == nil || !strings.Contains(err.Error(), "currently running") {
		t.Fatalf("expected running-editor guard error, got %v", err)
	}

	// Force bypasses guard and installs editor + writes version.json.
	resApply, err := Run(Options{
		Source:       srvURL + "/releases.json",
		Channel:      ChannelRC,
		Component:    "editor",
		AppDir:       appDir,
		StatePath:    statePath,
		InstancesDir: instDir,
		Force:        true,
		OS:           "linux",
		Arch:         "amd64",
	})
	if err != nil || !resApply.Components[0].Updated {
		t.Fatalf("forced editor update failed: %+v err=%v", resApply, err)
	}
	newVer, _ := DetectInstalledEditorVersion("linux", appDir)
	if newVer != "2.0.0-rc1" {
		t.Fatalf("expected updated editor version 2.0.0-rc1, got %q", newVer)
	}

	// Non-loopback http:// URLs are rejected.
	if err := sdk.ValidateDownloadURL("http://example.com/mercury.tar.gz"); err == nil {
		t.Fatal("expected insecure remote http:// URL to be rejected")
	}
}
