// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package macospack

import (
	"bytes"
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

	devPlist := RenderInfoPlist("editor", "mercury_editor", "dev.smadhur.mercury", "Mercury", "1.0.1-dev.6136307", "26.0", "", "")
	for _, want := range []string{
		"<key>CFBundleShortVersionString</key>\n    <string>1.0.1-dev.6136307</string>",
		"<key>CFBundleVersion</key>\n    <string>1.0.1</string>",
	} {
		if !strings.Contains(devPlist, want) {
			t.Fatalf("dev plist missing %q:\n%s", want, devPlist)
		}
	}
}

func TestOtoolParsingAndVersionCmp(t *testing.T) {
	otoolL := `/tmp/app:
	@rpath/libembree4.4.dylib (compatibility version 1.0.0, current version 1.3.280)
	/System/Library/Frameworks/Cocoa.framework/Versions/A/Cocoa (compatibility version 1.0.0, current version 24.0.0)
	/opt/homebrew/lib/libfoo.dylib (compatibility version 0.0.0, current version 0.0.0)
`
	deps := ParseOtoolDependencies(otoolL)
	if len(deps) != 3 || deps[0] != "@rpath/libembree4.4.dylib" || !IsSystemLibrary(deps[1]) || IsSystemLibrary(deps[0]) {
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
		"libtbb.dylib":           "/fw/libtbb.dylib",
		"libembree4.4.1.0.dylib": "/fw/libembree4.4.1.0.dylib",
	}
	if got := matchBundledRuntimeDylib("@rpath/libtbb.dylib", bundled); got != "libtbb.dylib" {
		t.Fatalf("exact match got %q", got)
	}
	if got := matchBundledRuntimeDylib("/opt/homebrew/opt/embree/lib/libembree4.4.dylib", bundled); got != "libembree4.4.1.0.dylib" {
		t.Fatalf("versioned match got %q", got)
	}
	if got := matchBundledRuntimeDylib("/opt/homebrew/lib/libfoo.1.dylib", bundled); got != "" {
		t.Fatalf("expected empty non-match, got %q", got)
	}
}

func TestBundleExecutableNameNeverCollidesWithMercuryCLI(t *testing.T) {
	for _, name := range []string{"Mercury", "mercury", "Mercury Editor", ""} {
		if got := BundleExecutableName("editor", name); got != "mercury_editor" {
			t.Fatalf("BundleExecutableName(editor, %q) = %q, want mercury_editor", name, got)
		}
	}
	plist := RenderInfoPlist("editor", "mercury_editor", "dev.smadhur.mercury", "Mercury", "1.0.0", "26.0", "", "")
	if !strings.Contains(plist, "<key>CFBundleExecutable</key>\n    <string>mercury_editor</string>") {
		t.Fatalf("editor Info.plist must specify mercury_editor executable:\n%s", plist)
	}
}

func TestCopyWebSDKOmitsIncludeAndExamples(t *testing.T) {
	tmp := t.TempDir()
	stage := filepath.Join(tmp, "sdk")
	for _, rel := range []string{
		"lib/libmercury.a",
		"cmake/MercuryConfig.cmake",
		"include/mercury/scripting/behaviour.h",
		"examples/pong/pong.mproj",
	} {
		dst := filepath.Join(stage, rel)
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(dst, []byte("x"), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	dest := filepath.Join(tmp, "sdk-web")
	p := &packager{}
	n, err := p.copyWebSDK(stage, dest)
	if err != nil {
		t.Fatalf("copyWebSDK failed: %v", err)
	}
	if n != 2 {
		t.Fatalf("copied %d files, want 2 (lib + cmake only)", n)
	}
	for _, want := range []string{"lib/libmercury.a", "cmake/MercuryConfig.cmake"} {
		if _, err := os.Stat(filepath.Join(dest, want)); err != nil {
			t.Fatalf("missing expected %s: %v", want, err)
		}
	}
	for _, unwanted := range []string{"include", "examples"} {
		if _, err := os.Stat(filepath.Join(dest, unwanted)); !os.IsNotExist(err) {
			t.Fatalf("%s must not be copied into sdk-web (err=%v)", unwanted, err)
		}
	}
}

func compileTestC(t *testing.T, srcContent, outPath string, extraArgs ...string) {
	t.Helper()
	srcPath := outPath + ".c"
	if err := os.WriteFile(srcPath, []byte(srcContent), 0o644); err != nil {
		t.Fatal(err)
	}
	args := append([]string{"-mmacosx-version-min=15.0", "-Wl,-headerpad_max_install_names", srcPath, "-o", outPath}, extraArgs...)
	cmd := exec.Command("cc", args...)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("cc %v failed: %v\n%s", args, err, out)
	}
}

func TestPackageEditorBundleExcludesMercuryCLI(t *testing.T) {
	if runtime.GOOS != "darwin" {
		t.Skip("macOS Mach-O / plutil / otool test")
	}
	tmp := t.TempDir()
	repoRoot := filepath.Join(tmp, "repo")
	buildDir := filepath.Join(tmp, "build")
	outDir := filepath.Join(tmp, "out")
	binDir := filepath.Join(buildDir, "bin")
	matsDir := filepath.Join(buildDir, "materials")
	uiDir := filepath.Join(repoRoot, "mercury", "ui", "resources")
	for _, d := range []string{binDir, matsDir, uiDir, outDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}

	compileTestC(t, "int main(void) { return 0; }\n", filepath.Join(binDir, "mercury_editor"))
	compileTestC(t, "int main(void) { return 0; }\n", filepath.Join(binDir, "mercury_player"))
	compileTestC(t, "int main(void) { return 0; }\n", filepath.Join(binDir, "mercury_runtime_host"))
	compileTestC(t, "int main(void) { return 0; }\n", filepath.Join(binDir, "mercury_model_cook"))
	compileTestC(t, "int main(void) { return 0; }\n", filepath.Join(binDir, "mercury-cook"))
	if err := os.WriteFile(filepath.Join(binDir, "mercury"), []byte("cli-must-not-be-bundled"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(uiDir, "theme.mss"), []byte("{}"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(matsDir, "pbr.shbin"), []byte("mat"), 0o644); err != nil {
		t.Fatal(err)
	}

	// Serve a mock GitLab project API + PNG avatar to verify default icon fetching.
	var pngBuf bytes.Buffer
	img := image.NewRGBA(image.Rect(0, 0, 16, 16))
	for y := 0; y < 16; y++ {
		for x := 0; x < 16; x++ {
			img.Set(x, y, color.RGBA{R: 0x33, G: 0x66, B: 0xcc, A: 0xff})
		}
	}
	if err := png.Encode(&pngBuf, img); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(repoRoot, "assets"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(repoRoot, "assets", "icon.png"), pngBuf.Bytes(), 0o644); err != nil {
		t.Fatal(err)
	}

	res, err := Package(Options{
		Target:       "editor",
		RepoRoot:     repoRoot,
		BuildDir:     buildDir,
		OutputDir:    outDir,
		SkipBuild:    true,
		NoEngineLibs: true,
		NoSign:       true,
	})
	if err != nil {
		t.Fatalf("Package(editor) failed: %v", err)
	}

	if res.BundleName != "Mercury" || filepath.Base(res.AppDir) != "Mercury.app" {
		t.Fatalf("expected default editor bundle Mercury.app, got name=%q dir=%q", res.BundleName, res.AppDir)
	}
	if res.BundleID != "dev.smadhur.mercury" {
		t.Fatalf("expected default editor bundle ID dev.smadhur.mercury, got %q", res.BundleID)
	}
	iconPath := filepath.Join(res.AppDir, "Contents", "Resources", "AppIcon.icns")
	if st, err := os.Stat(iconPath); err != nil || st.Size() == 0 {
		t.Fatalf("expected non-empty AppIcon.icns built from local assets/icon.png, err=%v", err)
	}
	macosDir := filepath.Join(res.AppDir, "Contents", "MacOS")
	if _, err := os.Stat(filepath.Join(macosDir, "mercury_editor")); err != nil {
		t.Fatalf("missing mercury_editor: %v", err)
	}
	if _, err := os.Stat(filepath.Join(macosDir, "mercury_player")); err != nil {
		t.Fatalf("missing mercury_player: %v", err)
	}
	for _, helper := range []string{"mercury_runtime_host", "mercury_model_cook", "mercury-cook"} {
		if _, err := os.Stat(filepath.Join(macosDir, helper)); err != nil {
			t.Fatalf("missing %s: %v", helper, err)
		}
	}
	if _, err := os.Stat(filepath.Join(macosDir, "mercury")); !os.IsNotExist(err) {
		t.Fatalf("mercury CLI binary must NOT be bundled into editor .app (err=%v)", err)
	}
	plistBytes, err := os.ReadFile(filepath.Join(res.AppDir, "Contents", "Info.plist"))
	if err != nil {
		t.Fatal(err)
	}
	plistStr := string(plistBytes)
	for _, want := range []string{
		"<key>CFBundleExecutable</key>\n    <string>mercury_editor</string>",
		"<key>CFBundleName</key>\n    <string>Mercury</string>",
		"<key>CFBundleDisplayName</key>\n    <string>Mercury</string>",
		"<key>CFBundleIdentifier</key>\n    <string>dev.smadhur.mercury</string>",
		"<key>NSHumanReadableCopyright</key>\n    <string>Copyright © 2026 Siddhant Madhur</string>",
		"<key>CFBundleIconFile</key>\n    <string>AppIcon</string>",
	} {
		if !strings.Contains(plistStr, want) {
			t.Fatalf("Info.plist missing %q:\n%s", want, plistStr)
		}
	}
}

func TestPackagePlayerWithBundledRuntimeRewritesDylibs(t *testing.T) {
	if runtime.GOOS != "darwin" {
		t.Skip("macOS dylib rewriting / dyld test")
	}
	tmp := t.TempDir()
	extLibDir := filepath.Join(tmp, "external-homebrew")
	fwDir := filepath.Join(tmp, "editor-frameworks")
	packsDir := filepath.Join(tmp, "packs")
	outDir := filepath.Join(tmp, "out")
	for _, d := range []string{extLibDir, fwDir, packsDir, outDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}

	// Build a library with an external install_name and a versioned symlink,
	// mirroring Homebrew's libembree4.4.dylib -> libembree4.4.1.0.dylib layout.
	extReal := filepath.Join(extLibDir, "libfakerun.1.4.0.dylib")
	extSymlink := filepath.Join(extLibDir, "libfakerun.1.dylib")
	extInstallName := extSymlink
	compileTestC(t, "int fake_run_init(void) { return 7; }\n", extReal, "-shared", "-install_name", extInstallName)
	if err := os.Symlink(extReal, extSymlink); err != nil {
		t.Fatal(err)
	}

	// Copy only the real versioned library into the editor's Frameworks dir,
	// matching how macospack bundles runtime libraries.
	fwLib := filepath.Join(fwDir, "libfakerun.1.4.0.dylib")
	fwBytes, err := os.ReadFile(extReal)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(fwLib, fwBytes, 0o755); err != nil {
		t.Fatal(err)
	}
	if out, err := exec.Command("install_name_tool", "-id", "@rpath/libfakerun.1.4.0.dylib", fwLib).CombinedOutput(); err != nil {
		t.Fatalf("install_name_tool -id failed: %v\n%s", err, out)
	}

	// Compile a game executable directly against extSymlink so its load
	// command contains extLibDir/libfakerun.1.dylib (not @rpath).
	gameExe := filepath.Join(tmp, "game_exe")
	// The absolute LC_RPATH mimics a game built against Homebrew or an SDK's
	// lib folder; it must not survive packaging.
	compileTestC(t, "int fake_run_init(void);\nint main(void) { return fake_run_init() == 7 ? 0 : 1; }\n",
		gameExe, "-L"+extLibDir, "-lfakerun.1", "-Wl,-rpath,"+extLibDir)

	listFile := filepath.Join(tmp, "player-libs.txt")
	if err := os.WriteFile(listFile, []byte("libfakerun.1.4.0.dylib\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, f := range []string{"game.mpk", "game.mindex", "engine.mpk", "engine.mindex"} {
		if err := os.WriteFile(filepath.Join(packsDir, f), []byte("pack"), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	res, err := Package(Options{
		Target:     "player",
		Name:       "DemoGame",
		BundleID:   "com.mercury.demogame.test",
		Executable: gameExe,
		PacksDir:   packsDir,
		OutputDir:  outDir,
		SkipBuild:  true,
		NoSign:     true,
		Runtime: &RuntimeOptions{
			LibraryList:   listFile,
			FrameworksDir: fwDir,
		},
	})
	if err != nil {
		t.Fatalf("Package(player with runtime) failed: %v", err)
	}

	// Delete the external Homebrew directory so dyld can only load the bundled Frameworks copy.
	if err := os.RemoveAll(extLibDir); err != nil {
		t.Fatal(err)
	}

	bundledExe := filepath.Join(res.AppDir, "Contents", "MacOS", res.Slug)
	otoolOut, err := exec.Command("otool", "-L", bundledExe).CombinedOutput()
	if err != nil {
		t.Fatalf("otool -L failed: %v\n%s", err, otoolOut)
	}
	if !strings.Contains(string(otoolOut), "@rpath/libfakerun.1.4.0.dylib") {
		t.Fatalf("bundled executable missing rewritten @rpath/libfakerun.1.4.0.dylib:\n%s", string(otoolOut))
	}
	if strings.Contains(string(otoolOut), extLibDir) {
		t.Fatalf("bundled executable still leaks external library path:\n%s", string(otoolOut))
	}
	loadOut, err := exec.Command("otool", "-l", bundledExe).CombinedOutput()
	if err != nil {
		t.Fatalf("otool -l failed: %v\n%s", err, loadOut)
	}
	if rpaths := ParseOtoolRpaths(string(loadOut)); len(rpaths) != 1 || rpaths[0] != "@executable_path/../Frameworks" {
		t.Fatalf("bundled executable rpaths = %v, want only @executable_path/../Frameworks", rpaths)
	}

	if runOut, err := exec.Command(bundledExe).CombinedOutput(); err != nil {
		t.Fatalf("bundled game executable failed to launch after external dylib removal: %v\n%s", err, runOut)
	}
}

func TestCopyDependencyPreservesSymlinkAliasAndArm64AdHocSign(t *testing.T) {
	if runtime.GOOS != "darwin" {
		t.Skip("macOS Mach-O / codesign / otool test")
	}
	tmp := t.TempDir()
	extLibDir := filepath.Join(tmp, "homebrew")
	packsDir := filepath.Join(tmp, "packs")
	outDir := filepath.Join(tmp, "out")
	for _, d := range []string{extLibDir, packsDir, outDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}

	// Build libfakerun.1.4.0.dylib with symlink libfakerun.1.dylib -> libfakerun.1.4.0.dylib.
	extReal := filepath.Join(extLibDir, "libfakerun.1.4.0.dylib")
	extSymlink := filepath.Join(extLibDir, "libfakerun.1.dylib")
	compileTestC(t, "int fake_run_init(void) { return 7; }\n", extReal, "-shared", "-install_name", extSymlink)
	if err := os.Symlink(extReal, extSymlink); err != nil {
		t.Fatal(err)
	}

	gameExe := filepath.Join(tmp, "game_exe")
	compileTestC(t, "int fake_run_init(void);\nint main(void) { return fake_run_init() == 7 ? 0 : 1; }\n",
		gameExe, "-L"+extLibDir, "-lfakerun.1")

	for _, f := range []string{"game.mpk", "game.mindex", "engine.mpk", "engine.mindex"} {
		if err := os.WriteFile(filepath.Join(packsDir, f), []byte("pack"), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	res, err := Package(Options{
		Target:     "player",
		Name:       "AliasGame",
		BundleID:   "com.mercury.aliasgame.test",
		Executable: gameExe,
		PacksDir:   packsDir,
		OutputDir:  outDir,
		SkipBuild:  true,
		NoSign:     true, // on arm64, must still apply ad-hoc signature
	})
	if err != nil {
		t.Fatalf("Package failed: %v", err)
	}

	// Verify symlink alias libfakerun.1.dylib -> libfakerun.1.4.0.dylib was preserved in Frameworks.
	aliasPath := filepath.Join(res.AppDir, "Contents", "Frameworks", "libfakerun.1.dylib")
	lst, err := os.Lstat(aliasPath)
	if err != nil || lst.Mode()&os.ModeSymlink == 0 {
		t.Fatalf("expected symlink alias %s in Frameworks, err=%v", aliasPath, err)
	}
	target, err := os.Readlink(aliasPath)
	if err != nil || target != "libfakerun.1.4.0.dylib" {
		t.Fatalf("unexpected symlink target %q (err=%v)", target, err)
	}

	// On Apple Silicon, bundle must pass codesign verification even with NoSign=true.
	if runtime.GOARCH == "arm64" {
		if out, err := exec.Command("codesign", "--verify", "--deep", "--strict", res.AppDir).CombinedOutput(); err != nil {
			t.Fatalf("expected arm64 --no-sign bundle to carry valid ad-hoc signature: %v\n%s", err, out)
		}
	}
}

func TestBundleSDKReusesPrebuiltDir(t *testing.T) {
	tmp := t.TempDir()
	prebuilt := filepath.Join(tmp, "prebuilt-sdk")
	for rel, body := range map[string]string{
		"include/mercury/scripting/behaviour.h": "// h\n",
		"lib/libmercury.a":                      "archive",
		"sdk-manifest.json":                     "{}",
	} {
		full := filepath.Join(prebuilt, rel)
		if err := os.MkdirAll(filepath.Dir(full), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(full, []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	resDir := filepath.Join(tmp, "Resources")
	if err := os.MkdirAll(resDir, 0o755); err != nil {
		t.Fatal(err)
	}
	p := &packager{
		opts:   Options{PrebuiltSDKDir: prebuilt},
		resDir: resDir,
	}
	if err := p.bundleSDK(); err != nil {
		t.Fatalf("bundleSDK with PrebuiltSDKDir failed: %v", err)
	}
	if _, err := os.Stat(filepath.Join(resDir, "sdk", "lib", "libmercury.a")); err != nil {
		t.Fatalf("expected copied archive: %v", err)
	}
	if _, err := os.Stat(filepath.Join(resDir, "sdk", "sdk-manifest.json")); !os.IsNotExist(err) {
		t.Fatal("sdk-manifest.json must be removed from bundled SDK")
	}
}

func TestStreamLogWriterRoutesLinesToLogFn(t *testing.T) {
	var lines []string
	w := &streamLogWriter{logFn: func(line string) {
		lines = append(lines, line)
	}}
	_, _ = w.Write([]byte("line one\r\nline "))
	_, _ = w.Write([]byte("two\npartial"))
	w.Flush()

	if len(lines) != 3 || lines[0] != "line one" || lines[1] != "line two" || lines[2] != "partial" {
		t.Fatalf("unexpected routed log lines: %+v", lines)
	}
}
