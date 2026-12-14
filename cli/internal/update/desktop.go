// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package update

import (
	"fmt"
	"image/png"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
)

const (
	// LinuxDesktopAppID is the freedesktop.org reverse-DNS application ID
	// matching GPUI's Wayland app_id and X11 WM_CLASS.
	LinuxDesktopAppID = "dev.smadhur.mercury"

	// LinuxDesktopFileName is the installed .desktop filename under
	// $XDG_DATA_HOME/applications/.
	LinuxDesktopFileName = LinuxDesktopAppID + ".desktop"
)

func xdgDataHome(override string) (string, error) {
	if trimmed := strings.TrimSpace(override); trimmed != "" {
		return filepath.Clean(trimmed), nil
	}
	if env := strings.TrimSpace(os.Getenv("XDG_DATA_HOME")); env != "" {
		return filepath.Clean(env), nil
	}
	home, err := os.UserHomeDir()
	if err != nil || home == "" {
		return "", fmt.Errorf("could not determine user home directory for XDG_DATA_HOME: %w", err)
	}
	return filepath.Join(home, ".local", "share"), nil
}

// escapeDesktopExecArg quotes and escapes a single Exec argument according to
// the freedesktop.org Desktop Entry Specification.
func escapeDesktopExecArg(arg string) string {
	escapedPct := strings.ReplaceAll(arg, "%", "%%")
	needsQuote := escapedPct == "" || strings.ContainsAny(escapedPct, " \t\n\"'\\><~|&;$*?()`#")
	if !needsQuote {
		return escapedPct
	}
	var b strings.Builder
	b.Grow(len(escapedPct) + 4)
	b.WriteByte('"')
	for i := 0; i < len(escapedPct); i++ {
		ch := escapedPct[i]
		switch ch {
		case '"', '`', '$', '\\':
			b.WriteByte('\\')
		}
		b.WriteByte(ch)
	}
	b.WriteByte('"')
	return b.String()
}

// escapeDesktopString escapes a Desktop Entry string value (used for TryExec).
func escapeDesktopString(s string) string {
	s = strings.ReplaceAll(s, `\`, `\\`)
	s = strings.ReplaceAll(s, "\n", `\n`)
	s = strings.ReplaceAll(s, "\r", `\r`)
	s = strings.ReplaceAll(s, "\t", `\t`)
	return s
}

// RenderLinuxDesktopEntry returns the contents of dev.smadhur.mercury.desktop
// pointing at execPath (e.g. ~/.local/share/mercury/editor/mercury_editor).
func RenderLinuxDesktopEntry(execPath, iconName string) string {
	var b strings.Builder
	b.WriteString("[Desktop Entry]\n")
	b.WriteString("Type=Application\n")
	b.WriteString("Version=1.0\n")
	b.WriteString("Name=Mercury Editor\n")
	b.WriteString("GenericName=Game Engine\n")
	b.WriteString("Comment=3D/2D game engine editor for Mercury Engine\n")
	fmt.Fprintf(&b, "Exec=%s %%f\n", escapeDesktopExecArg(execPath))
	fmt.Fprintf(&b, "TryExec=%s\n", escapeDesktopString(execPath))
	if strings.TrimSpace(iconName) != "" {
		fmt.Fprintf(&b, "Icon=%s\n", strings.TrimSpace(iconName))
	}
	b.WriteString("Terminal=false\n")
	b.WriteString("Categories=Development;IDE;3DGraphics;\n")
	b.WriteString("Keywords=mercury;game;engine;editor;3d;2d;vulkan;gamedev;\n")
	b.WriteString("StartupNotify=true\n")
	fmt.Fprintf(&b, "StartupWMClass=%s\n", LinuxDesktopAppID)
	return b.String()
}

func isLinuxIconFile(p string) bool {
	ext := strings.ToLower(filepath.Ext(p))
	return ext == ".png" || ext == ".svg"
}

func findLinuxEditorIcon(editorDir, repoRoot, explicitIcon string) string {
	if explicitIcon != "" && isLinuxIconFile(explicitIcon) && fileExists(explicitIcon) {
		return explicitIcon
	}
	var candidates []string
	if editorDir != "" {
		candidates = append(candidates,
			filepath.Join(editorDir, "icon.png"),
			filepath.Join(editorDir, "icon.svg"),
			filepath.Join(editorDir, "mercury.png"),
			filepath.Join(editorDir, "mercury.svg"),
		)
	}
	if repoRoot != "" {
		candidates = append(candidates,
			filepath.Join(repoRoot, "editor", "resources", "icon.png"),
			filepath.Join(repoRoot, "editor", "resources", "icon.svg"),
			filepath.Join(repoRoot, "assets", "icon.png"),
			filepath.Join(repoRoot, "assets", "icon.svg"),
			filepath.Join(repoRoot, "assets", "logo.png"),
			filepath.Join(repoRoot, "assets", "logo.svg"),
			filepath.Join(repoRoot, "docs", "logo.png"),
			filepath.Join(repoRoot, "docs", "logo.svg"),
			filepath.Join(repoRoot, "docs", "favicon.svg"),
		)
	}
	for _, c := range candidates {
		if fileExists(c) {
			return c
		}
	}
	return ""
}

func detectPNGIconSubdir(pngPath string) string {
	f, err := os.Open(pngPath)
	if err != nil {
		return "256x256"
	}
	defer f.Close()
	cfg, err := png.DecodeConfig(f)
	if err != nil || cfg.Width <= 0 || cfg.Height <= 0 || cfg.Width != cfg.Height {
		return "256x256"
	}
	return fmt.Sprintf("%dx%d", cfg.Width, cfg.Height)
}

func installLinuxIcon(dataHome, iconSrc string) (string, error) {
	ext := strings.ToLower(filepath.Ext(iconSrc))
	var dest string
	switch ext {
	case ".svg":
		dest = filepath.Join(dataHome, "icons", "hicolor", "scalable", "apps", LinuxDesktopAppID+".svg")
	case ".png":
		subdir := detectPNGIconSubdir(iconSrc)
		dest = filepath.Join(dataHome, "icons", "hicolor", subdir, "apps", LinuxDesktopAppID+".png")
	default:
		return "", nil
	}
	if err := writeFileAtomicallyFromCopy(iconSrc, dest, 0o644); err != nil {
		return "", err
	}
	return LinuxDesktopAppID, nil
}

func writeFileAtomically(dest string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(dest)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, "."+filepath.Base(dest)+".tmp-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
		return err
	}
	if err := tmp.Chmod(mode); err != nil {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
		return err
	}
	if err := tmp.Close(); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	if err := os.Rename(tmpName, dest); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	return nil
}

func writeFileAtomicallyFromCopy(src, dest string, mode os.FileMode) error {
	data, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	return writeFileAtomically(dest, data, mode)
}

// installLinuxDesktopEntry writes $XDG_DATA_HOME/applications/dev.smadhur.mercury.desktop
// (defaulting to ~/.local/share/applications/dev.smadhur.mercury.desktop),
// installs an icon into the hicolor icon theme when available, and refreshes
// desktop/icon caches on a best-effort basis.
func installLinuxDesktopEntry(editorDir, repoRoot, explicitIcon, xdgDataHomeOverride string) (string, error) {
	dataHome, err := xdgDataHome(xdgDataHomeOverride)
	if err != nil {
		return "", err
	}
	absEditorDir, err := filepath.Abs(editorDir)
	if err != nil {
		return "", err
	}
	execPath := filepath.Join(absEditorDir, "mercury_editor")

	iconName := ""
	iconInstalled := false
	if iconSrc := findLinuxEditorIcon(absEditorDir, repoRoot, explicitIcon); iconSrc != "" {
		if installed, err := installLinuxIcon(dataHome, iconSrc); err == nil && installed != "" {
			iconName = installed
			iconInstalled = true
		}
	}

	appsDir := filepath.Join(dataHome, "applications")
	desktopPath := filepath.Join(appsDir, LinuxDesktopFileName)
	content := RenderLinuxDesktopEntry(execPath, iconName)
	if err := writeFileAtomically(desktopPath, []byte(content), 0o644); err != nil {
		return "", fmt.Errorf("writing desktop entry %s: %w", desktopPath, err)
	}

	// Best-effort refresh of desktop & icon caches when installing on a real
	// Linux host without a test override.
	if runtime.GOOS == "linux" && xdgDataHomeOverride == "" {
		if tool, err := exec.LookPath("update-desktop-database"); err == nil {
			_ = exec.Command(tool, "-q", appsDir).Run()
		}
		if iconInstalled {
			if tool, err := exec.LookPath("gtk-update-icon-cache"); err == nil {
				_ = exec.Command(tool, "-q", "-t", "-f", filepath.Join(dataHome, "icons", "hicolor")).Run()
			}
		}
	}

	return desktopPath, nil
}
