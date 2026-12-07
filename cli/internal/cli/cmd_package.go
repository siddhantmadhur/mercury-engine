// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"errors"
	"fmt"
	"runtime"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/macospack"
	"github.com/spf13/cobra"
)

func defaultPackageTarget() string {
	if runtime.GOOS == "darwin" {
		return "macos"
	}
	return "linux"
}

func newPackageCmd(app *App) *cobra.Command {
	var (
		target       string
		name         string
		displayName  string
		publisher    string
		bundleID     string
		version      string
		description  string
		minMacOS     string
		outputDir    string
		iconPath     string
		executable   string
		identity     string
		noSign       bool
		packsDir     string
		packSizeMB   int
		compression  string
		packAllFiles bool
		skipBuild    bool
		buildDir     string
		noEngineLibs bool
		stripSDK     bool
		zipOut       bool
		verbose      bool
	)

	cmd := &cobra.Command{
		Use:   "package",
		Short: "Package a game or the Mercury Editor for distribution",
		Long: `Package a game or the Mercury Editor for distribution.

When packaging a project for release (--target macos, linux, or web), mercury
invokes package_project over gRPC so the running editor packs .mpack/.mindex
archives and builds/bundles via C++ ReleaseBuild and the shared macOS packager.

When packaging the editor itself (--target editor) or wrapping prebuilt packs
(--packs DIR on macOS), mercury editor package assembles the .app directly.`,
		Args: cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			t := strings.ToLower(strings.TrimSpace(target))
			if t == "" {
				t = defaultPackageTarget()
			}
			switch t {
			case "editor", "player", "macos", "linux", "web":
			default:
				return fmt.Errorf("--target must be one of macos, player, linux, web, editor (got %q)", target)
			}

			// Editor self-packaging or pre-packed standalone macOS .app wrapping
			// uses macospack directly without a running editor.
			if t == "editor" || (packsDir != "" && (t == "player" || t == "macos")) {
				if (t == "player" || t == "macos") && strings.TrimSpace(app.Project) == "" {
					return errors.New("--project PATH/TO/game.mproj is required when packaging a player bundle with --packs")
				}
				opts := macospack.Options{
					Target:       t,
					ProjectPath:  app.Project,
					Name:         name,
					DisplayName:  displayName,
					Publisher:    publisher,
					BundleID:     bundleID,
					Version:      version,
					MinMacOS:     minMacOS,
					OutputDir:    outputDir,
					IconPath:     iconPath,
					Executable:   executable,
					Identity:     identity,
					NoSign:       noSign,
					PacksDir:     packsDir,
					SkipBuild:    skipBuild,
					BuildDir:     buildDir,
					NoEngineLibs: noEngineLibs,
					StripSDK:     stripSDK,
					Zip:          zipOut,
					Verbose:      verbose,
				}
				if !app.JSON {
					opts.LogFn = func(line string) {
						fmt.Fprintln(app.Stdout, line)
					}
				}
				res, err := macospack.Package(opts)
				if err != nil {
					return err
				}
				if app.JSON {
					return app.writeJSON(res)
				}
				fmt.Fprintf(app.Stdout, "Run it with: open %q\n", res.AppDir)
				return nil
			}

			// Project release packaging delegates to the running editor over gRPC so
			// .mpack writing and CMake Release builds remain in one place.
			args := map[string]any{
				"target": t,
			}
			setStr := func(k, v string) {
				if v != "" {
					args[k] = v
				}
			}
			setStr("output", outputDir)
			setStr("name", name)
			setStr("display_name", displayName)
			setStr("publisher", publisher)
			setStr("bundle_id", bundleID)
			setStr("version", version)
			setStr("description", description)
			setStr("icon", iconPath)
			setStr("min_macos", minMacOS)
			if cmd.Flags().Changed("identity") {
				setStr("identity", identity)
			}
			if cmd.Flags().Changed("no-sign") {
				args["no_sign"] = noSign
			}
			if cmd.Flags().Changed("pack-size-mb") {
				if packSizeMB < 0 {
					return errors.New("--pack-size-mb must be >= 0")
				}
				args["pack_size_mb"] = packSizeMB
			}
			if cmd.Flags().Changed("compression") {
				c := strings.ToLower(strings.TrimSpace(compression))
				switch c {
				case "none", "fast", "balanced", "max":
				default:
					return fmt.Errorf("--compression must be none, fast, balanced, or max (got %q)", compression)
				}
				args["compression"] = c
			}
			if cmd.Flags().Changed("pack-all-files") {
				args["pack_all_files"] = packAllFiles
			}
			if zipOut {
				args["zip"] = true
			}
			if verbose {
				args["verbose"] = true
			}

			var out struct {
				OK      bool     `json:"ok"`
				Target  string   `json:"target"`
				Output  string   `json:"output"`
				Message string   `json:"message"`
				Error   string   `json:"error,omitempty"`
				LogTail []string `json:"log_tail,omitempty"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "package_project", args, &out)
			if err != nil {
				if strings.Contains(err.Error(), "no running Mercury Editor") {
					return fmt.Errorf("%w; open the project in Mercury Editor to package via gRPC (or pass --packs DIR on macOS)", err)
				}
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(out.LogTail) > 0 && verbose {
				for _, line := range out.LogTail {
					fmt.Fprintln(app.Stdout, line)
				}
			}
			if out.Message != "" {
				fmt.Fprintln(app.Stdout, out.Message)
			} else if out.Output != "" {
				fmt.Fprintf(app.Stdout, "Packaged %s build at %s\n", out.Target, out.Output)
			}
			if !out.OK {
				if out.Error != "" {
					return errors.New(out.Error)
				}
				return errors.New("package_project failed")
			}
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVar(&target, "target", defaultPackageTarget(), "Release target: macos, player, linux, web, or editor")
	f.StringVar(&name, "name", "", "Bundle and executable name (default: project name)")
	f.StringVar(&displayName, "display-name", "", "Display name shown in Finder / desktop entry")
	f.StringVar(&publisher, "publisher", "", "Publisher / copyright holder")
	f.StringVar(&bundleID, "bundle-id", "", "CFBundleIdentifier / application ID")
	f.StringVar(&version, "version", "1.0.0", "Package version string (default: 1.0.0)")
	f.StringVar(&description, "description", "", "Package description (Web/Linux metadata)")
	f.StringVar(&minMacOS, "min-macos", "26.0", "LSMinimumSystemVersion for macOS bundles")
	f.StringVar(&outputDir, "output", "", "Output directory (default: project Builds/ or repo Builds/ for editor)")
	f.StringVar(&iconPath, "icon", "", "Path or res:// path to .icns or .png icon")
	f.StringVar(&executable, "executable", "", "Custom player/editor executable (with --packs or --target editor --skip-build)")
	f.StringVar(&identity, "identity", "-", "macOS codesign identity; \"-\" signs ad-hoc")
	f.BoolVar(&noSign, "no-sign", false, "Do not codesign macOS .app bundles")
	f.StringVar(&packsDir, "packs", "", "macOS only: reuse an existing Build Game folder of .mpack/.mindex files")
	f.IntVar(&packSizeMB, "pack-size-mb", 256, "Split game.mpack past N MiB; 0 keeps one archive")
	f.StringVar(&compression, "compression", "balanced", ".mpack compression preset: none, fast, balanced, or max")
	f.BoolVar(&packAllFiles, "pack-all-files", false, "Pack every non-source file in the project instead of only referenced assets")
	f.BoolVar(&skipBuild, "skip-build", false, "Reuse binaries already in --build-dir (--target editor or --packs)")
	f.StringVar(&buildDir, "build-dir", "", "CMake build directory for --target editor or --packs (default: build/release)")
	f.BoolVar(&noEngineLibs, "no-engine-libs", false, "Editor only: omit static SDK libraries from the .app bundle")
	f.BoolVar(&stripSDK, "strip-sdk", false, "Editor only: strip debug symbols from bundled SDK archives")
	f.BoolVar(&zipOut, "zip", false, "Also write a distribution archive (.zip / .tar.gz)")
	f.BoolVarP(&verbose, "verbose", "v", false, "Show verbose packaging output")

	return cmd
}
