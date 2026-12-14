// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package update

import (
	"image"
	"image/color"
	"image/png"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

func TestEscapeDesktopExecArg(t *testing.T) {
	cases := []struct {
		in   string
		want string
	}{
		{"/home/user/.local/share/mercury/editor/mercury_editor", "/home/user/.local/share/mercury/editor/mercury_editor"},
		{"/opt/Mercury Editor/mercury_editor", `"/opt/Mercury Editor/mercury_editor"`},
		{`/tmp/100% $app/mercury_editor`, `"/tmp/100%% \$app/mercury_editor"`},
	}
	for _, tc := range cases {
		if got := escapeDesktopExecArg(tc.in); got != tc.want {
			t.Errorf("escapeDesktopExecArg(%q) = %q, want %q", tc.in, got, tc.want)
		}
	}
}

func TestInstallLinuxDesktopEntrySVGAndPNG(t *testing.T) {
	t.Run("svg from XDG_DATA_HOME env", func(t *testing.T) {
		xdg := t.TempDir()
		t.Setenv("XDG_DATA_HOME", xdg)

		editorDir := filepath.Join(t.TempDir(), "Mercury Editor")
		if err := os.MkdirAll(editorDir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(editorDir, "mercury_editor"), []byte("#!/bin/sh\n"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(editorDir, "icon.svg"), []byte(`<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32"></svg>`), 0o644); err != nil {
			t.Fatal(err)
		}

		desktopPath, err := installLinuxDesktopEntry(editorDir, "", "", "")
		if err != nil {
			t.Fatalf("installLinuxDesktopEntry failed: %v", err)
		}
		wantPath := filepath.Join(xdg, "applications", LinuxDesktopFileName)
		if desktopPath != wantPath {
			t.Fatalf("desktopPath = %q, want %q", desktopPath, wantPath)
		}

		raw, err := os.ReadFile(desktopPath)
		if err != nil {
			t.Fatal(err)
		}
		text := string(raw)
		wantExec := `Exec="` + filepath.Join(editorDir, "mercury_editor") + `" %f`
		for _, snippet := range []string{
			"[Desktop Entry]",
			"Type=Application",
			"Name=Mercury Editor",
			wantExec,
			"TryExec=" + filepath.Join(editorDir, "mercury_editor"),
			"Icon=" + LinuxDesktopAppID,
			"StartupWMClass=" + LinuxDesktopAppID,
			"Terminal=false",
		} {
			if !strings.Contains(text, snippet) {
				t.Errorf("desktop entry missing %q:\n%s", snippet, text)
			}
		}

		svgDest := filepath.Join(xdg, "icons", "hicolor", "scalable", "apps", LinuxDesktopAppID+".svg")
		if _, err := os.Stat(svgDest); err != nil {
			t.Fatalf("expected scalable SVG icon at %s: %v", svgDest, err)
		}

		if runtime.GOOS == "linux" {
			if validator, err := exec.LookPath("desktop-file-validate"); err == nil {
				if out, err := exec.Command(validator, desktopPath).CombinedOutput(); err != nil {
					t.Fatalf("desktop-file-validate rejected %s: %v\n%s", desktopPath, err, string(out))
				}
			}
		}
	})

	t.Run("png explicit icon dimension detection", func(t *testing.T) {
		xdg := t.TempDir()
		editorDir := filepath.Join(t.TempDir(), "editor")
		if err := os.MkdirAll(editorDir, 0o755); err != nil {
			t.Fatal(err)
		}

		pngPath := filepath.Join(t.TempDir(), "custom-icon.png")
		img := image.NewRGBA(image.Rect(0, 0, 64, 64))
		img.Set(0, 0, color.RGBA{R: 255, G: 128, B: 0, A: 255})
		f, err := os.Create(pngPath)
		if err != nil {
			t.Fatal(err)
		}
		if err := png.Encode(f, img); err != nil {
			_ = f.Close()
			t.Fatal(err)
		}
		if err := f.Close(); err != nil {
			t.Fatal(err)
		}

		desktopPath, err := installLinuxDesktopEntry(editorDir, "", pngPath, xdg)
		if err != nil {
			t.Fatalf("installLinuxDesktopEntry with PNG failed: %v", err)
		}
		if _, err := os.Stat(desktopPath); err != nil {
			t.Fatalf("missing desktop file %s: %v", desktopPath, err)
		}
		pngDest := filepath.Join(xdg, "icons", "hicolor", "64x64", "apps", LinuxDesktopAppID+".png")
		if _, err := os.Stat(pngDest); err != nil {
			t.Fatalf("expected 64x64 PNG icon at %s: %v", pngDest, err)
		}
	})
}
