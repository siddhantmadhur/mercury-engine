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
	res, err := Run(Options{
		Source:    srvURL + "/manifest.json",
		Component: "all",
		CheckOnly: true,
		ExePath:   exePath,
		SDKStore:  sdkStore,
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
	}); err == nil {
		t.Fatal("expected checksum mismatch error")
	}
	badChecksums = false

	// 3. Valid CLI + SDK update succeeds.
	res, err = Run(Options{
		Source:    srvURL + "/manifest.json",
		Component: "cli",
		ExePath:   exePath,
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
	})
	if err != nil || !resSDK.Components[0].Updated {
		t.Fatalf("SDK update failed: %+v, err=%v", resSDK, err)
	}
	cur, err := sdk.CurrentPath(sdkStore)
	if err != nil || !strings.HasSuffix(cur, "9.9.9") {
		t.Fatalf("expected active SDK 9.9.9, got %q (err=%v)", cur, err)
	}
}
