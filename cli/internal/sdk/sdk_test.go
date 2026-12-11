// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package sdk

import (
	"archive/tar"
	"archive/zip"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func createTestSDKArchive(t *testing.T, archivePath string, files map[string]string) string {
	t.Helper()
	f, err := os.Create(archivePath)
	if err != nil {
		t.Fatal(err)
	}
	gz := gzip.NewWriter(f)
	tw := tar.NewWriter(gz)
	for name, content := range files {
		hdr := &tar.Header{
			Name: name,
			Mode: 0o644,
			Size: int64(len(content)),
		}
		if err := tw.WriteHeader(hdr); err != nil {
			t.Fatal(err)
		}
		if _, err := tw.Write([]byte(content)); err != nil {
			t.Fatal(err)
		}
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := gz.Close(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(archivePath)
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(raw)
	return hex.EncodeToString(sum[:])
}

func TestInstallArchiveListUseUninstall(t *testing.T) {
	store := t.TempDir()
	archPath := filepath.Join(t.TempDir(), "mercury-sdk-1.0.0.tar.gz")
	digest := createTestSDKArchive(t, archPath, map[string]string{
		"sdk/include/mercury/scripting/behaviour.h": "// behaviour",
		"sdk/cmake/MercuryConfig.cmake":             "# config",
		"sdk/lib/libmercury.a":                      "archive",
	})

	// Bad checksum must fail.
	if _, err := InstallFromArchive(store, archPath, "1.0.0", strings.Repeat("0", 64), ""); err == nil {
		t.Fatal("expected SHA-256 mismatch error")
	}

	// Valid install.
	installed, err := InstallFromArchive(store, archPath, "1.0.0", digest, "")
	if err != nil {
		t.Fatalf("InstallFromArchive: %v", err)
	}
	if !installed.Active || installed.Version != "1.0.0" {
		t.Fatalf("unexpected installed SDK: %+v", installed)
	}

	cur, err := CurrentPath(store)
	if err != nil || !strings.HasSuffix(cur, "1.0.0") {
		t.Fatalf("CurrentPath = %q, err=%v", cur, err)
	}

	// Install second version.
	if _, err := InstallFromArchive(store, archPath, "1.1.0", digest, ""); err != nil {
		t.Fatal(err)
	}
	list, err := List(store)
	if err != nil || len(list) != 2 {
		t.Fatalf("List len = %d, err=%v", len(list), err)
	}

	// Switch back to 1.0.0.
	if _, err := Use(store, "1.0.0"); err != nil {
		t.Fatal(err)
	}
	cur, err = CurrentPath(store)
	if err != nil || !strings.HasSuffix(cur, "1.0.0") {
		t.Fatalf("expected current=1.0.0, got %q (err=%v)", cur, err)
	}

	// Uninstall 1.0.0 clears current.
	if err := Uninstall(store, "1.0.0"); err != nil {
		t.Fatal(err)
	}
	if _, err := CurrentPath(store); err == nil {
		t.Fatal("expected error after uninstalling active SDK")
	}
}

func TestExtractArchiveRejectsPathTraversal(t *testing.T) {
	archPath := filepath.Join(t.TempDir(), "evil.tar.gz")
	createTestSDKArchive(t, archPath, map[string]string{
		"../escape.txt": "bad",
	})
	dest := t.TempDir()
	if err := ExtractArchive(archPath, archPath, dest); err == nil {
		t.Fatal("expected path traversal rejection")
	}
}

func createTestZipArchive(t *testing.T, zipPath string, files map[string]string) string {
	t.Helper()
	f, err := os.Create(zipPath)
	if err != nil {
		t.Fatal(err)
	}
	zw := zip.NewWriter(f)
	for name, content := range files {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(content)); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(zipPath)
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(raw)
	return hex.EncodeToString(sum[:])
}

func TestInstallSDKFromEditorBundleLayouts(t *testing.T) {
	// 1. macOS Mercury Editor.app zip layout (Contents/Resources/sdk + Contents/MacOS/mercury_player)
	store := t.TempDir()
	macZip := filepath.Join(t.TempDir(), "mercury-editor-1.0-rc.3-macos-arm64.zip")
	macSHA := createTestZipArchive(t, macZip, map[string]string{
		"Mercury Editor.app/Contents/MacOS/mercury_player":                                "#!/bin/sh\n",
		"Mercury Editor.app/Contents/Resources/sdk/include/mercury/scripting/behaviour.h": "// h",
		"Mercury Editor.app/Contents/Resources/sdk/cmake/MercuryConfig.cmake":             "# cfg",
		"Mercury Editor.app/Contents/Resources/sdk/lib/libmercury.a":                      "lib",
	})
	installed, err := InstallFromArchiveWithSource(store, macZip, "1.0-rc.3", macSHA, "", "gitlab")
	if err != nil {
		t.Fatalf("macOS editor bundle SDK install failed: %v", err)
	}
	if installed.Meta.Source != "gitlab" || installed.Version != "1.0-rc.3" {
		t.Fatalf("unexpected metadata: %+v", installed)
	}
	if _, err := os.Stat(filepath.Join(installed.Path, "bin", "mercury_player")); err != nil {
		t.Fatalf("expected mercury_player copied into sdk/bin: %v", err)
	}

	// 2. Linux editor tarball with legacy double-nested sdk/sdk layout
	linuxTar := filepath.Join(t.TempDir(), "mercury-editor-1.0-rc.2-linux-amd64.tar.gz")
	linuxSHA := createTestSDKArchive(t, linuxTar, map[string]string{
		"mercury-editor/mercury_player":                                "#!/bin/sh\n",
		"mercury-editor/sdk/sdk/include/mercury/scripting/behaviour.h": "// h",
		"mercury-editor/sdk/sdk/cmake/MercuryConfig.cmake":             "# cfg",
	})
	customPrefix := filepath.Join(t.TempDir(), "custom-sdk")
	installedLinux, err := InstallFromArchiveWithSource(store, linuxTar, "1.0-rc.2", linuxSHA, customPrefix, "gitlab")
	if err != nil {
		t.Fatalf("Linux nested editor bundle SDK install failed: %v", err)
	}
	if installedLinux.Path != customPrefix || installedLinux.Active {
		t.Fatalf("expected custom prefix non-store install, got %+v", installedLinux)
	}
}
