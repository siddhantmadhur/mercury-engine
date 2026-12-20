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
	"unicode/utf8"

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
	// macOS Info.plist (current Mercury.app name)
	macDir := t.TempDir()
	plistDir := filepath.Join(macDir, "Mercury.app", "Contents")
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
	if ver != "1.2.3" || !strings.HasSuffix(bundlePath, "Mercury.app") {
		t.Fatalf("macOS version detection got ver=%q path=%q", ver, bundlePath)
	}

	// macOS legacy Mercury Editor.app fallback
	legacyMacDir := t.TempDir()
	legacyPlistDir := filepath.Join(legacyMacDir, "Mercury Editor.app", "Contents")
	if err := os.MkdirAll(legacyPlistDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(legacyPlistDir, "Info.plist"), []byte(plist), 0o644); err != nil {
		t.Fatal(err)
	}
	ver, bundlePath = DetectInstalledEditorVersion("darwin", legacyMacDir)
	if ver != "1.2.3" || !strings.HasSuffix(bundlePath, "Mercury Editor.app") {
		t.Fatalf("macOS legacy version detection got ver=%q path=%q", ver, bundlePath)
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
	xdgDataHome := t.TempDir()
	instJSON := fmt.Sprintf(`{"pid":%d,"endpoint":%q}`, os.Getpid(), startTestEditorListener(t))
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
		XDGDataHome:  xdgDataHome,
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
		XDGDataHome:  xdgDataHome,
		Force:        true,
		OS:           "linux",
		Arch:         "amd64",
	})
	if err != nil || !resApply.Components[0].Updated {
		t.Fatalf("forced editor update failed: %+v err=%v", resApply, err)
	}
	desktopPath := filepath.Join(xdgDataHome, "applications", LinuxDesktopFileName)
	desktopRaw, err := os.ReadFile(desktopPath)
	if err != nil {
		t.Fatalf("expected Linux desktop entry at %s: %v", desktopPath, err)
	}
	if !strings.Contains(string(desktopRaw), "Exec="+filepath.Join(appDir, "mercury_editor")+" %f") {
		t.Fatalf("desktop entry missing expected Exec line:\n%s", string(desktopRaw))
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

func TestParseGitLabAtomAndRSSFeeds(t *testing.T) {
	atomXML := `<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom">
<title>mercury releases</title>
<entry>
  <id>https://git.smadhur.dev/mercury/mercury/-/releases/1.0-rc.3</id>
  <link href="https://git.smadhur.dev/mercury/mercury/-/releases/1.0-rc.3"/>
  <title>1.0-rc.3</title>
  <content type="html">&lt;p&gt;Mercury 1.0 RC 3&lt;/p&gt;&lt;ul&gt;&lt;li&gt;Added CLI updater&lt;/li&gt;&lt;/ul&gt;</content>
  <published>2026-12-08T04:04:11Z</published>
</entry>
<entry>
  <id>https://git.smadhur.dev/mercury/mercury/-/releases/1.0.0</id>
  <link href="https://git.smadhur.dev/mercury/mercury/-/releases/1.0.0"/>
  <title>Mercury 1.0.0</title>
  <summary>First stable release</summary>
  <published>2026-12-09T12:00:00Z</published>
</entry>
</feed>`

	rels, err := ParseRSSFeed([]byte(atomXML))
	if err != nil {
		t.Fatalf("ParseRSSFeed Atom failed: %v", err)
	}
	if len(rels) != 2 {
		t.Fatalf("expected 2 Atom entries, got %d", len(rels))
	}
	if rels[0].Tag != "1.0-rc.3" || !rels[0].Prerelease {
		t.Fatalf("unexpected first release: %+v", rels[0])
	}
	if !strings.Contains(rels[0].ReleaseNotes, "Mercury 1.0 RC 3") || strings.Contains(rels[0].ReleaseNotes, "<p>") {
		t.Fatalf("expected stripped plain-text notes, got %q", rels[0].ReleaseNotes)
	}
	if rels[1].Tag != "1.0.0" || rels[1].Prerelease {
		t.Fatalf("unexpected second release: %+v", rels[1])
	}

	rssXML := `<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0"><channel><title>Mercury</title>
<item>
  <title>v1.1.0</title>
  <link>https://git.smadhur.dev/mercury/mercury/-/releases/v1.1.0</link>
  <description>Bug fixes</description>
  <pubDate>Tue, 08 Dec 2026 10:00:00 GMT</pubDate>
</item>
</channel></rss>`
	rssRels, err := ParseRSSFeed([]byte(rssXML))
	if err != nil || len(rssRels) != 1 || rssRels[0].Tag != "v1.1.0" {
		t.Fatalf("ParseRSSFeed RSS 2.0 failed: %+v err=%v", rssRels, err)
	}
}

func TestListVersionsFromRSSAndChannelFilter(t *testing.T) {
	atomXML := `<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom">
<entry>
  <id>https://git.smadhur.dev/mercury/mercury/-/releases/2.0-rc.1</id>
  <link href="https://git.smadhur.dev/mercury/mercury/-/releases/2.0-rc.1"/>
  <title>2.0-rc.1</title>
  <published>2026-12-08T04:04:11Z</published>
</entry>
<entry>
  <id>https://git.smadhur.dev/mercury/mercury/-/releases/1.0.0</id>
  <link href="https://git.smadhur.dev/mercury/mercury/-/releases/1.0.0"/>
  <title>1.0.0</title>
  <published>2026-12-01T00:00:00Z</published>
</entry>
</feed>`

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/atom+xml")
		_, _ = w.Write([]byte(atomXML))
	}))
	defer srv.Close()

	all, _, err := ListVersions(srv.URL+"/releases.atom", ChannelAll)
	if err != nil || len(all) != 2 {
		t.Fatalf("ListVersions all: %+v err=%v", all, err)
	}
	stable, _, err := ListVersions(srv.URL+"/releases.atom", ChannelStable)
	if err != nil || len(stable) != 1 || stable[0].Tag != "1.0.0" {
		t.Fatalf("ListVersions stable: %+v err=%v", stable, err)
	}
}

func TestInstallSDKFromEditorBundleFallback(t *testing.T) {
	editorAsset := "mercury-editor-1.0-rc.3-linux-amd64.tar.gz"
	editorBytes, editorSHA := buildTarGz(t, map[string]struct {
		content []byte
		mode    int64
	}{
		"mercury-editor/mercury_player":                            {content: []byte("#!/bin/sh\n"), mode: 0o755},
		"mercury-editor/sdk/include/mercury/scripting/behaviour.h": {content: []byte("// h"), mode: 0o644},
		"mercury-editor/sdk/cmake/MercuryConfig.cmake":             {content: []byte("# cfg"), mode: 0o644},
	})

	var srvURL string
	mux := http.NewServeMux()
	mux.HandleFunc("/releases.json", func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode([]Release{
			{
				Tag:        "1.0-rc.3",
				Name:       "1.0-rc.3",
				Prerelease: true,
				Assets: []Asset{
					{Name: editorAsset, URL: srvURL + "/" + editorAsset},
					{Name: "SHA256SUMS", URL: srvURL + "/SHA256SUMS"},
				},
			},
		})
	})
	mux.HandleFunc("/"+editorAsset, func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write(editorBytes)
	})
	mux.HandleFunc("/SHA256SUMS", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprintf(w, "%s  %s\n", editorSHA, editorAsset)
	})

	srv := httptest.NewServer(mux)
	defer srv.Close()
	srvURL = srv.URL

	store := t.TempDir()
	res, err := InstallSDK(SDKInstallOptions{
		Source:   srvURL + "/releases.json",
		Version:  "1.0-rc.3",
		SDKStore: store,
		OS:       "linux",
		Arch:     "amd64",
	})
	if err != nil {
		t.Fatalf("InstallSDK fallback failed: %v", err)
	}
	if !res.ExtractedFromEditor || res.Version != "1.0-rc.3" || !res.Active {
		t.Fatalf("unexpected SDKInstallResult: %+v", res)
	}
	if _, err := os.Stat(filepath.Join(res.Path, "bin", "mercury_player")); err != nil {
		t.Fatalf("expected mercury_player copied into installed SDK: %v", err)
	}
}

func TestMatchAssetArchPriority(t *testing.T) {
	assets := []Asset{
		{Name: "mercury-editor-1.0.0-macos-amd64.zip", URL: "https://example/amd64"},
		{Name: "mercury-editor-1.0.0-macos-arm64.zip", URL: "https://example/arm64"},
	}
	got, ok := matchEditorAsset(assets, "darwin", "arm64")
	if !ok || got.Name != "mercury-editor-1.0.0-macos-arm64.zip" {
		t.Fatalf("expected arm64 asset, got %+v ok=%v", got, ok)
	}
	// Do not select amd64 asset when arm64 is requested and only amd64 exists.
	_, ok = matchEditorAsset(assets[:1], "darwin", "arm64")
	if ok {
		t.Fatal("should not match amd64 archive on darwin/arm64")
	}
}

func TestFirstSummaryLineRuneTruncation(t *testing.T) {
	notes := "\n  日本語のリリースノートと絵文字🚀✨を含む長い説明文です  \nsecond line"
	got := FirstSummaryLine(notes, 10)
	if !utf8.ValidString(got) {
		t.Fatalf("FirstSummaryLine produced invalid UTF-8: %q", got)
	}
	if len([]rune(got)) != 10 || !strings.HasSuffix(got, "...") {
		t.Fatalf("unexpected truncated summary: %q (runes=%d)", got, len([]rune(got)))
	}
	if exact := FirstSummaryLine("short", 10); exact != "short" {
		t.Fatalf("unexpected non-truncated summary: %q", exact)
	}
}

func TestNightlyChannelSelectionAndExclusion(t *testing.T) {
	if got := NormalizeChannel("nightly"); got != ChannelNightly {
		t.Fatalf("NormalizeChannel(nightly) = %q, want %q", got, ChannelNightly)
	}
	if !IsNightlyTag("1.0.6-nightly.20261215") || !isPrereleaseTag("1.0.6-nightly.20261215") {
		t.Fatal("expected 1.0.6-nightly.20261215 to be detected as both nightly and prerelease")
	}

	// Nightly sorts above previous stable, from night to night, and below newer stable patch.
	if !needsUpdate("1.0.5", "1.0.6-nightly.20261214") {
		t.Fatal("expected 1.0.5 -> 1.0.6-nightly.20261214 to need update")
	}
	if !needsUpdate("1.0.6-nightly.20261214", "1.0.6-nightly.20261215") {
		t.Fatal("expected 1.0.6-nightly.20261214 -> 1.0.6-nightly.20261215 to need update")
	}
	if !needsUpdate("1.0.6-nightly.20261215", "1.0.6") {
		t.Fatal("expected 1.0.6-nightly.20261215 -> 1.0.6 stable patch to need update")
	}
	if needsUpdate("1.0.6", "1.0.6-nightly.20261215") {
		t.Fatal("expected 1.0.6 stable NOT to downgrade to 1.0.6-nightly.20261215")
	}

	// Serve a manifest containing stable, rc, and nightly releases (newest nightly first).
	var releases []Release
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode(releases)
	}))
	defer srv.Close()

	// Case 1: 1.0.5 stable, 1.0.6-rc.1 rc, 1.0.6-nightly.20261215 & 1.0.7-nightly.20261216.
	releases = []Release{
		{Tag: "1.0.7-nightly.20261216", Prerelease: true},
		{Tag: "1.0.6-nightly.20261215", Prerelease: true},
		{Tag: "1.0.6-rc.1", Prerelease: true},
		{Tag: "1.0.5", Prerelease: false},
	}

	gotStable, _, err := FetchReleaseForChannel(srv.URL, "", ChannelStable)
	if err != nil || gotStable.Tag != "1.0.5" {
		t.Fatalf("stable channel got %+v err=%v, want 1.0.5", gotStable, err)
	}
	gotRC, _, err := FetchReleaseForChannel(srv.URL, "", ChannelRC)
	if err != nil || gotRC.Tag != "1.0.6-rc.1" {
		t.Fatalf("rc channel got %+v err=%v, want 1.0.6-rc.1 (must exclude nightlies)", gotRC, err)
	}
	gotNightly, _, err := FetchReleaseForChannel(srv.URL, "", ChannelNightly)
	if err != nil || gotNightly.Tag != "1.0.7-nightly.20261216" {
		t.Fatalf("nightly channel got %+v err=%v, want 1.0.7-nightly.20261216", gotNightly, err)
	}

	// ListVersions excludes nightlies from both stable and rc channels.
	rcList, _, err := ListVersions(srv.URL, ChannelRC)
	if err != nil || len(rcList) != 2 {
		t.Fatalf("ListVersions rc got %+v err=%v, want 2 non-nightly entries", rcList, err)
	}
	for _, r := range rcList {
		if IsNightlyTag(r.Tag) {
			t.Fatalf("ListVersions rc leaked nightly tag %q", r.Tag)
		}
	}
	stableList, _, err := ListVersions(srv.URL, ChannelStable)
	if err != nil || len(stableList) != 1 || stableList[0].Tag != "1.0.5" {
		t.Fatalf("ListVersions stable got %+v err=%v, want [1.0.5]", stableList, err)
	}

	// Case 2: Newer stable patch 1.0.6 published alongside 1.0.6-nightly.20261215 ->
	// nightly users get the newer stable patch 1.0.6.
	releases = []Release{
		{Tag: "1.0.6-nightly.20261215", Prerelease: true},
		{Tag: "1.0.6", Prerelease: false},
		{Tag: "1.0.5", Prerelease: false},
	}
	gotNightly, _, err = FetchReleaseForChannel(srv.URL, "", ChannelNightly)
	if err != nil || gotNightly.Tag != "1.0.6" {
		t.Fatalf("nightly channel with newer stable got %+v err=%v, want 1.0.6", gotNightly, err)
	}
}

func TestDefaultSourceIsGitHubAndGitLabAliasAccepted(t *testing.T) {
	for _, src := range []string{"", "github", "gitlab", "gitlab-rss", "rss"} {
		u, kind, err := resolveSource(src)
		if err != nil || u != DefaultGitHubAPI || kind != "github" {
			t.Fatalf("resolveSource(%q) = (%q, %q, %v), want (%q, github, nil)", src, u, kind, err, DefaultGitHubAPI)
		}
		fu, fkind, err := resolveVersionFeedSource(src)
		if err != nil || fu != DefaultGitHubAPI || fkind != "github" {
			t.Fatalf("resolveVersionFeedSource(%q) = (%q, %q, %v), want (%q, github, nil)", src, fu, fkind, err, DefaultGitHubAPI)
		}
	}

	rel, err := parseSingleGitHubRelease([]byte(`{"tag_name":"1.0.6","name":"1.0.6","draft":false,"prerelease":false,"assets":[{"name":"SHA256SUMS","browser_download_url":"https://github.com/example/SHA256SUMS"}]}`))
	if err != nil || rel.Tag != "1.0.6" || len(rel.Assets) != 1 {
		t.Fatalf("parseSingleGitHubRelease: %+v err=%v", rel, err)
	}
	draft, err := parseSingleGitHubRelease([]byte(`{"tag_name":"1.0.7","draft":true}`))
	if err != nil || draft.Tag != "" {
		t.Fatalf("expected draft release to be ignored, got %+v err=%v", draft, err)
	}
}
