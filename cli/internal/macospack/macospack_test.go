// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package macospack

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestSlugify(t *testing.T) {
	if got := Slugify("Hello, Mercury! 2"); got != "hello-mercury-2" {
		t.Fatalf("got %q", got)
	}
	if got := Slugify("___"); got != "game" {
		t.Fatalf("got %q", got)
	}
	if got := BundleExecutableName("editor", "Mercury"); got != "mercury_editor" {
		t.Fatalf("editor BundleExecutableName got %q", got)
	}
	if got := BundleExecutableName("player", "Mercury"); got != "mercury" {
		t.Fatalf("player BundleExecutableName got %q", got)
	}
}

func TestSanitizeBundleName(t *testing.T) {
	if got := SanitizeBundleName("../My:Game/Title"); got != "My-Game-Title" {
		t.Fatalf("got %q", got)
	}
	if got := SanitizeBundleName(".../\\:"); got != "Game" {
		t.Fatalf("got %q", got)
	}
}

func TestValidateOptions(t *testing.T) {
	if _, err := ValidateOptions(Options{Target: "linux", PacksDir: "/tmp"}); err == nil {
		t.Fatal("expected invalid target error")
	}
	if _, err := ValidateOptions(Options{Target: "player", Name: "bad/name", PacksDir: "/tmp"}); err == nil {
		t.Fatal("expected invalid name error")
	}
	if _, err := ValidateOptions(Options{Target: "player", Name: "..", PacksDir: "/tmp"}); err == nil {
		t.Fatal("expected dot-only name error")
	}
	if _, err := ValidateOptions(Options{Target: "player", Version: "../1.0", PacksDir: "/tmp"}); err == nil {
		t.Fatal("expected invalid version error")
	}
	if _, err := ValidateOptions(Options{Target: "player"}); err == nil {
		t.Fatal("expected missing PacksDir error for player")
	}
	opts, err := ValidateOptions(Options{Target: "editor"})
	if err != nil {
		t.Fatalf("unexpected error for editor defaults: %v", err)
	}
	if opts.Version != "1.0.0" || opts.MinMacOS != "26.0" || opts.Identity != "-" {
		t.Fatalf("unexpected normalized defaults: %+v", opts)
	}
}

func TestProjectNameFromFile(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "demo.mproj")
	err := os.WriteFile(p, []byte("[project]\nname = \"Neon Pong\"\nmain_map = \"res://maps/main.mmap\"\n"), 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if got := ProjectNameFromFile(p); got != "Neon Pong" {
		t.Fatalf("got %q", got)
	}
}

func TestRenderInfoPlistEscaping(t *testing.T) {
	plist := RenderInfoPlist("player", "neon-pong", "com.acme.pong", `Neon <Pong> & "Pro"`, "1.2.3", "26.0", "Acme & Co", "AppIcon")
	for _, want := range []string{
		"<string>neon-pong</string>",
		"<string>com.acme.pong</string>",
		"<string>Neon &lt;Pong&gt; &amp; &quot;Pro&quot;</string>",
		"<string>Acme &amp; Co</string>",
		"<key>CFBundleIconFile</key>",
		"<string>public.app-category.games</string>",
	} {
		if !strings.Contains(plist, want) {
			t.Fatalf("plist missing %q:\n%s", want, plist)
		}
	}
}

func TestRewriteMoltenVKManifest(t *testing.T) {
	raw := []byte(`{"file_format_version":"1.0.0","ICD":{"library_path":"../../../lib/libMoltenVK.dylib","api_version":"1.2.0"}}`)
	orig, out, err := RewriteMoltenVKManifest(raw, "../../../Frameworks/libMoltenVK.dylib")
	if err != nil {
		t.Fatal(err)
	}
	if orig != "../../../lib/libMoltenVK.dylib" {
		t.Fatalf("unexpected orig: %q", orig)
	}
	var decoded struct {
		ICD map[string]string `json:"ICD"`
	}
	if err := json.Unmarshal(out, &decoded); err != nil {
		t.Fatal(err)
	}
	if decoded.ICD["library_path"] != "../../../Frameworks/libMoltenVK.dylib" {
		t.Fatalf("unexpected rewritten path: %v", decoded)
	}
}

func TestOtoolParsingAndVersionCmp(t *testing.T) {
	otoolL := `/tmp/app:
	@rpath/libvulkan.1.dylib (compatibility version 1.0.0, current version 1.3.280)
	/System/Library/Frameworks/Cocoa.framework/Versions/A/Cocoa (compatibility version 1.0.0, current version 24.0.0)
	/opt/homebrew/lib/libfoo.dylib (compatibility version 0.0.0, current version 0.0.0)
`
	deps := ParseOtoolDependencies(otoolL)
	if len(deps) != 3 || deps[0] != "@rpath/libvulkan.1.dylib" || !IsSystemLibrary(deps[1]) || IsSystemLibrary(deps[0]) {
		t.Fatalf("unexpected deps: %v", deps)
	}

	otoolR := `Load command 20
          cmd LC_RPATH
      cmdsize 48
         path @executable_path/../Frameworks (offset 12)
`
	rpaths := ParseOtoolRpaths(otoolR)
	if len(rpaths) != 1 || rpaths[0] != "@executable_path/../Frameworks" {
		t.Fatalf("unexpected rpaths: %v", rpaths)
	}

	if VersionCmp("26.0", "15.4") <= 0 || VersionCmp("26.0", "26.0.0") != 0 || VersionCmp("14.0", "26.0") >= 0 {
		t.Fatal("VersionCmp failed")
	}
}

func TestMatchBundledRuntimeDylib(t *testing.T) {
	bundled := map[string]string{
		"libMoltenVK.dylib":       "/fw/libMoltenVK.dylib",
		"libvulkan.1.4.363.dylib": "/fw/libvulkan.1.4.363.dylib",
	}
	if got := matchBundledRuntimeDylib("@rpath/libMoltenVK.dylib", bundled); got != "libMoltenVK.dylib" {
		t.Fatalf("exact match got %q", got)
	}
	if got := matchBundledRuntimeDylib("/opt/homebrew/opt/vulkan-loader/lib/libvulkan.1.dylib", bundled); got != "libvulkan.1.4.363.dylib" {
		t.Fatalf("versioned match got %q", got)
	}
	if got := matchBundledRuntimeDylib("/opt/homebrew/lib/libfoo.1.dylib", bundled); got != "" {
		t.Fatalf("expected empty non-match, got %q", got)
	}
}
