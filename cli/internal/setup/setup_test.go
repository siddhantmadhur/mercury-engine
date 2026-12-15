// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package setup

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestSetupUnsupportedOS(t *testing.T) {
	_, err := Run(Options{
		OS:     "plan9",
		DryRun: true,
	})
	if err == nil || err.Error() != "OS not supported" {
		t.Fatalf("expected OS not supported, got %v", err)
	}
}

func TestSetupDryRunMacOSAndLinux(t *testing.T) {
	root := FindRepoRoot("")
	var buf bytes.Buffer
	rep, err := Run(Options{
		OS:       "darwin",
		Arch:     "arm64",
		DryRun:   true,
		Web:      true,
		RepoRoot: root,
		Stdout:   &buf,
	})
	if err != nil {
		t.Fatalf("macOS dry-run failed: %v", err)
	}
	if !rep.DryRun || len(rep.Steps) == 0 {
		t.Fatalf("expected planned steps in dry-run, got %+v", rep)
	}
	if !strings.Contains(buf.String(), "[dry-run]") {
		t.Fatalf("expected [dry-run] output for macOS dry-run, got %q", buf.String())
	}

	buf.Reset()
	repLinux, err := Run(Options{
		OS:                 "linux",
		Arch:               "amd64",
		DryRun:             true,
		SkipSystemPackages: true,
		RepoRoot:           root,
		Stdout:             &buf,
	})
	if err != nil {
		t.Fatalf("Linux dry-run failed: %v", err)
	}
	if len(repLinux.Steps) == 0 {
		t.Fatalf("expected steps for Linux dry-run, got %+v", repLinux)
	}
	if !strings.Contains(buf.String(), "[dry-run]") {
		t.Fatalf("expected [dry-run] output for Linux dry-run with SkipSystemPackages=true, got %q", buf.String())
	}

	buf.Reset()
	if _, err := Run(Options{
		OS:                 "linux",
		Arch:               "arm64",
		DryRun:             true,
		SkipSystemPackages: true,
		RepoRoot:           t.TempDir(),
		Stdout:             &buf,
	}); err != nil {
		t.Fatalf("Linux arm64 dry-run failed: %v", err)
	}
	if !strings.Contains(buf.String(), "[dry-run]") {
		t.Fatalf("expected [dry-run] output for Linux arm64 dry-run, got %q", buf.String())
	}
}

func TestDoctorRuns(t *testing.T) {
	rep := Doctor("")
	if len(rep.Checks) == 0 {
		t.Fatal("expected doctor checks")
	}
}

func TestCheckLibcurlWith(t *testing.T) {
	// 1. Found via pkg-config.
	var got DoctorCheck
	checkLibcurlWith(
		func(name string) (string, error) { return "/usr/bin/pkg-config", nil },
		func(bin string, args ...string) ([]byte, error) {
			if len(args) >= 2 && args[0] == "--modversion" {
				return []byte("8.5.0\n"), nil
			}
			return nil, nil
		},
		nil,
		func(name, status, detail, fix string) {
			got = DoctorCheck{Name: name, Status: status, Detail: detail, Fix: fix}
		},
	)
	if got.Name != "libcurl-dev" || got.Status != "ok" || got.Detail != "libcurl 8.5.0 (via pkg-config)" {
		t.Fatalf("unexpected pkg-config libcurl check: %+v", got)
	}

	// 2. Fallback to curl/curl.h when pkg-config fails.
	hdr := filepath.Join(t.TempDir(), "curl.h")
	if err := os.WriteFile(hdr, []byte("// curl\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	checkLibcurlWith(
		func(name string) (string, error) { return "", errors.New("not found") },
		nil,
		[]string{hdr},
		func(name, status, detail, fix string) {
			got = DoctorCheck{Name: name, Status: status, Detail: detail, Fix: fix}
		},
	)
	if got.Status != "ok" || got.Detail != hdr {
		t.Fatalf("unexpected header fallback libcurl check: %+v", got)
	}

	// 3. Missing both -> fail.
	checkLibcurlWith(
		func(name string) (string, error) { return "", errors.New("not found") },
		nil,
		[]string{filepath.Join(t.TempDir(), "missing.h")},
		func(name, status, detail, fix string) {
			got = DoctorCheck{Name: name, Status: status, Detail: detail, Fix: fix}
		},
	)
	if got.Status != "fail" || !strings.Contains(got.Fix, "libcurl-devel") {
		t.Fatalf("expected fail status with Fedora libcurl-devel hint when libcurl missing, got %+v", got)
	}
}

func TestSetupDryRunFedoraDnf(t *testing.T) {
	binDir := t.TempDir()
	dnfPath := filepath.Join(binDir, "dnf")
	if err := os.WriteFile(dnfPath, []byte("#!/bin/sh\nexit 0\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PATH", binDir)
	t.Setenv("VULKAN_SDK", "")

	var buf bytes.Buffer
	rep, err := Run(Options{
		OS:       "linux",
		Arch:     "amd64",
		DryRun:   true,
		RepoRoot: t.TempDir(),
		Stdout:   &buf,
	})
	if err != nil {
		t.Fatalf("Fedora dry-run failed: %v", err)
	}
	foundDnf := false
	for _, s := range rep.Steps {
		if s.Name == "dnf-install" && s.Status == "planned" {
			foundDnf = true
			joined := strings.Join(s.Command, " ")
			for _, pkg := range []string{"clang", "cargo", "libcurl-devel", "mesa-vulkan-drivers"} {
				if !strings.Contains(joined, pkg) {
					t.Fatalf("expected Fedora package %q in dnf-install command %q", pkg, joined)
				}
			}
		}
	}
	if !foundDnf {
		t.Fatalf("expected planned dnf-install step, got %+v", rep.Steps)
	}
}

func TestDoctorHealthyWithOnlyGameBuildTools(t *testing.T) {
	binDir := t.TempDir()
	for _, tool := range []string{"cmake", "ninja"} {
		p := filepath.Join(binDir, tool)
		if err := os.WriteFile(p, []byte("#!/bin/sh\necho "+tool+" 1.0\n"), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv("PATH", binDir)
	t.Setenv("HOME", t.TempDir())
	t.Setenv("VULKAN_SDK", "")

	rep := Doctor(t.TempDir())
	if !rep.Healthy {
		t.Fatalf("expected Doctor to be healthy with cmake and ninja only, got checks=%+v", rep.Checks)
	}
	seen := map[string]string{}
	for _, c := range rep.Checks {
		seen[c.Name] = c.Status
	}
	for _, opt := range []string{"go", "dxc"} {
		if seen[opt] != "warn" {
			t.Fatalf("expected %s status to be warn when missing, got %q (checks=%+v)", opt, seen[opt], rep.Checks)
		}
	}
	for _, removed := range []string{"cargo", "cxxbridge"} {
		if _, ok := seen[removed]; ok {
			t.Fatalf("did not expect removed check %q in doctor output (checks=%+v)", removed, rep.Checks)
		}
	}
}

func TestFindRepoRootWithoutCargoToml(t *testing.T) {
	root := t.TempDir()
	if err := os.WriteFile(filepath.Join(root, "CMakeLists.txt"), []byte("project(MercuryEngine)\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(root, "mercury"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(root, "editor"), 0o755); err != nil {
		t.Fatal(err)
	}
	sub := filepath.Join(root, "cli", "internal")
	if err := os.MkdirAll(sub, 0o755); err != nil {
		t.Fatal(err)
	}
	if got := FindRepoRoot(sub); got != root {
		t.Fatalf("FindRepoRoot(%q) = %q, want %q", sub, got, root)
	}
}

func TestCheckSDKEmbree(t *testing.T) {
	writeConfig := func(t *testing.T, sdkDir, body string) {
		t.Helper()
		if err := os.MkdirAll(filepath.Join(sdkDir, "cmake"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(sdkDir, "cmake", "MercuryConfig.cmake"), []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	touch := func(t *testing.T, path string) {
		t.Helper()
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, nil, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	const usesEmbree = "set(Mercury_USES_EMBREE ON)\nif (NOT EMSCRIPTEN AND Mercury_USES_EMBREE AND NOT TARGET embree)\n"
	const legacyEmbree = "    if (ON)\n        find_dependency(embree 4)\n    endif ()\n"
	const noEmbree = "set(Mercury_USES_EMBREE OFF)\nif (NOT EMSCRIPTEN AND Mercury_USES_EMBREE AND NOT TARGET embree)\n"
	noBrew := []string{t.TempDir()}

	t.Run("sdk without embree", func(t *testing.T) {
		sdkDir := t.TempDir()
		writeConfig(t, sdkDir, noEmbree)
		if status, _, _ := CheckSDKEmbree(sdkDir, noBrew); status != "" {
			t.Fatalf("expected no check, got %q", status)
		}
	})
	t.Run("legacy sdk with nothing installed fails", func(t *testing.T) {
		sdkDir := t.TempDir()
		writeConfig(t, sdkDir, legacyEmbree)
		status, _, fix := CheckSDKEmbree(sdkDir, noBrew)
		if status != "fail" || !strings.Contains(fix, "brew install embree") {
			t.Fatalf("expected fail with brew fix, got %q %q", status, fix)
		}
	})
	t.Run("bundled in sdk/lib", func(t *testing.T) {
		sdkDir := t.TempDir()
		writeConfig(t, sdkDir, usesEmbree)
		touch(t, filepath.Join(sdkDir, "lib", "libembree4.4.dylib"))
		if status, _, _ := CheckSDKEmbree(sdkDir, noBrew); status != "ok" {
			t.Fatalf("expected ok, got %q", status)
		}
	})
	t.Run("bundled in app Frameworks", func(t *testing.T) {
		contents := t.TempDir()
		sdkDir := filepath.Join(contents, "Resources", "sdk")
		writeConfig(t, sdkDir, usesEmbree)
		touch(t, filepath.Join(contents, "Frameworks", "libembree4.4.dylib"))
		if status, _, _ := CheckSDKEmbree(sdkDir, noBrew); status != "ok" {
			t.Fatalf("expected ok, got %q", status)
		}
	})
	t.Run("bundled in app Frameworks through a symlink", func(t *testing.T) {
		contents := t.TempDir()
		sdkDir := filepath.Join(contents, "Resources", "sdk")
		writeConfig(t, sdkDir, usesEmbree)
		touch(t, filepath.Join(contents, "Frameworks", "libembree4.4.dylib"))
		link := filepath.Join(t.TempDir(), "editor")
		if err := os.Symlink(sdkDir, link); err != nil {
			t.Fatal(err)
		}
		if status, _, _ := CheckSDKEmbree(link, noBrew); status != "ok" {
			t.Fatalf("expected ok, got %q", status)
		}
	})
	t.Run("installed with homebrew", func(t *testing.T) {
		sdkDir := t.TempDir()
		writeConfig(t, sdkDir, usesEmbree)
		brew := t.TempDir()
		touch(t, filepath.Join(brew, "lib", "cmake", "embree-4.5.0", "embree-config.cmake"))
		if status, _, _ := CheckSDKEmbree(sdkDir, []string{brew}); status != "ok" {
			t.Fatalf("expected ok, got %q", status)
		}
	})
}
