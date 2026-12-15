// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"errors"
	"fmt"
	"runtime"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/macospack"
	"git.smadhur.dev/mercury/cli/internal/prompt"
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

When run without flags in an interactive terminal, prompts one by one for the
target platform, metadata, packing options, signing, and archive settings.

When packaging a project for release (--target macos, linux, or web), mercury
invokes package_project over gRPC so the running editor packs .mpack/.mindex
archives and builds/bundles via C++ ReleaseBuild and the shared macOS packager.

When packaging the editor itself (--target editor) or wrapping prebuilt packs
(--packs DIR on macOS), mercury editor package assembles the .app directly.`,
		Args: cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			// Track values explicitly set by flags OR chosen interactively.
			setIdentity := cmd.Flags().Changed("identity")
			setNoSign := cmd.Flags().Changed("no-sign")
			setPackSize := cmd.Flags().Changed("pack-size-mb")
			setCompression := cmd.Flags().Changed("compression")
			setPackAll := cmd.Flags().Changed("pack-all-files")

			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Mercury Package Wizard")

				if !cmd.Flags().Changed("target") {
					targetOpts := []prompt.Option{
						{Value: "macos", Label: "macOS", Description: "Self-contained .app game bundle"},
						{Value: "linux", Label: "Linux", Description: "Linux release build directory"},
						{Value: "web", Label: "WebAssembly", Description: "Browser / WebGL2 export (Emscripten)"},
						{Value: "editor", Label: "Mercury", Description: "Package Mercury itself (.app on macOS)"},
					}
					defIdx := 0
					if runtime.GOOS != "darwin" {
						defIdx = 1
					}
					opt, err := p.Select("Release target", targetOpts, defIdx)
					if err != nil {
						return err
					}
					target = opt.Value
				}

				t := strings.ToLower(strings.TrimSpace(target))
				if t == "" {
					t = defaultPackageTarget()
				}

				if t == "editor" {
					var err error
					if !cmd.Flags().Changed("name") {
						name, err = p.Input("Bundle name", macospack.DefaultEditorName, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("version") {
						version, err = p.Input("Version string", "1.0.0", nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("output") {
						outputDir, err = p.Input("Output directory (leave blank for Builds/)", outputDir, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("skip-build") {
						skipBuild, err = p.Confirm("Reuse existing compiled binaries (--skip-build)?", skipBuild)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("build-dir") {
						buildDir, err = p.Input("CMake build directory", "build/release", nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("min-macos") {
						minMacOS, err = p.Input("Minimum macOS version", "26.0", nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("no-sign") {
						doSign, err := p.Confirm("Codesign macOS .app bundle?", !noSign)
						if err != nil {
							return err
						}
						noSign = !doSign
						setNoSign = true
					}
					if !noSign && !cmd.Flags().Changed("identity") {
						identity, err = p.Input("Codesign identity ('-' for ad-hoc)", identity, nil)
						if err != nil {
							return err
						}
						setIdentity = true
					}
					if !cmd.Flags().Changed("no-engine-libs") {
						noEngineLibs, err = p.Confirm("Omit static SDK libraries from the .app bundle?", noEngineLibs)
						if err != nil {
							return err
						}
					}
					if !noEngineLibs && !cmd.Flags().Changed("strip-sdk") {
						stripSDK, err = p.Confirm("Strip debug symbols from bundled SDK archives?", stripSDK)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("zip") {
						zipOut, err = p.Confirm("Also create a distribution .zip archive?", zipOut)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("verbose") {
						verbose, err = p.Confirm("Enable verbose packaging output?", verbose)
						if err != nil {
							return err
						}
					}
				} else {
					var err error
					if (t == "macos" || t == "player") && !cmd.Flags().Changed("packs") {
						modeOpt, err := p.Select("Packaging mode", []prompt.Option{
							{Value: "editor", Label: "Open project via running Editor", Description: "Build scripts, pack .mpack archives, and create bundle"},
							{Value: "packs", Label: "Wrap prebuilt .mpack folder", Description: "Standalone macOS .app from an existing --packs directory"},
						}, 0)
						if err != nil {
							return err
						}
						if modeOpt.Value == "packs" {
							packsDir, err = p.Input("Packs directory (.mpack / .mindex folder)", "", prompt.NonEmpty("packs directory"))
							if err != nil {
								return err
							}
							if strings.TrimSpace(app.Project) == "" {
								app.Project, err = p.Input("Path to project .mproj file", "", prompt.NonEmpty("project .mproj path"))
								if err != nil {
									return err
								}
							}
							if !cmd.Flags().Changed("skip-build") {
								skipBuild, err = p.Confirm("Reuse existing compiled binaries (--skip-build)?", skipBuild)
								if err != nil {
									return err
								}
							}
							if !cmd.Flags().Changed("build-dir") {
								buildDir, err = p.Input("CMake build directory (optional)", buildDir, nil)
								if err != nil {
									return err
								}
							}
						}
					}

					if !cmd.Flags().Changed("output") {
						outputDir, err = p.Input("Output directory (leave blank for project default)", outputDir, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("name") {
						name, err = p.Input("Bundle / executable name (leave blank for project name)", name, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("display-name") {
						displayName, err = p.Input("Display name (leave blank for default)", displayName, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("publisher") {
						publisher, err = p.Input("Publisher / copyright (optional)", publisher, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("bundle-id") {
						bundleID, err = p.Input("Bundle ID / Application ID (optional)", bundleID, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("version") {
						version, err = p.Input("Package version (leave blank for project default)", version, nil)
						if err != nil {
							return err
						}
					}
					if (t == "web" || t == "linux") && !cmd.Flags().Changed("description") {
						description, err = p.Input("Package description (optional)", description, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("icon") {
						iconPath, err = p.Input("Icon path (.icns, .png, or res://..., optional)", iconPath, nil)
						if err != nil {
							return err
						}
					}

					if t == "macos" || t == "player" {
						if !cmd.Flags().Changed("min-macos") {
							minMacOS, err = p.Input("Minimum macOS version", "26.0", nil)
							if err != nil {
								return err
							}
						}
						if !cmd.Flags().Changed("no-sign") {
							doSign, err := p.Confirm("Codesign macOS .app bundle?", !noSign)
							if err != nil {
								return err
							}
							noSign = !doSign
							setNoSign = true
						}
						if !noSign && !cmd.Flags().Changed("identity") {
							identity, err = p.Input("Codesign identity ('-' for ad-hoc)", identity, nil)
							if err != nil {
								return err
							}
							setIdentity = true
						}
					}

					// Asset packing options apply when delegating to the running editor.
					if packsDir == "" {
						if !cmd.Flags().Changed("compression") {
							compOpt, err := p.Select("Asset .mpack compression preset", []prompt.Option{
								{Value: "balanced", Label: "balanced", Description: "zstd level 3 (good size & fast load)"},
								{Value: "fast", Label: "fast", Description: "zstd level 1 (fastest packaging)"},
								{Value: "max", Label: "max", Description: "zstd level 19 (smallest download)"},
								{Value: "none", Label: "none", Description: "Uncompressed"},
							}, 0)
							if err != nil {
								return err
							}
							compression = compOpt.Value
							setCompression = true
						}
						if !cmd.Flags().Changed("pack-size-mb") {
							packSizeMB, err = p.Int("Max .mpack split size in MiB (0 = single archive)", packSizeMB, 0, -1)
							if err != nil {
								return err
							}
							setPackSize = true
						}
						if !cmd.Flags().Changed("pack-all-files") {
							packAllFiles, err = p.Confirm("Pack all non-source project files (instead of only referenced assets)?", packAllFiles)
							if err != nil {
								return err
							}
							setPackAll = true
						}
					}

					if !cmd.Flags().Changed("zip") {
						archiveExt := ".zip"
						if t == "linux" {
							archiveExt = ".tar.gz"
						}
						zipOut, err = p.Confirm(fmt.Sprintf("Also create a distribution archive (%s)?", archiveExt), zipOut)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("verbose") {
						verbose, err = p.Confirm("Enable verbose packaging output?", verbose)
						if err != nil {
							return err
						}
					}
				}

				p.Header("Packaging Summary")
				p.Note("  Target:      %s", target)
				if name != "" {
					p.Note("  Name:        %s", name)
				}
				if version != "" {
					p.Note("  Version:     %s", version)
				}
				if outputDir != "" {
					p.Note("  Output:      %s", outputDir)
				}
				if packsDir != "" {
					p.Note("  Packs:       %s", packsDir)
				} else if target != "editor" {
					p.Note("  Compression: %s (split=%d MiB, pack_all=%v)", compression, packSizeMB, packAllFiles)
				}
				p.Note("  Archive:     %v", zipOut)

				ok, err := p.Confirm("Start packaging?", true)
				if err != nil {
					return err
				}
				if !ok {
					return prompt.ErrCancelled
				}
			}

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
			if setIdentity {
				setStr("identity", identity)
			}
			if setNoSign {
				args["no_sign"] = noSign
			}
			if setPackSize {
				if packSizeMB < 0 {
					return errors.New("--pack-size-mb must be >= 0")
				}
				args["pack_size_mb"] = packSizeMB
			}
			if setCompression {
				c := strings.ToLower(strings.TrimSpace(compression))
				switch c {
				case "none", "fast", "balanced", "max":
				default:
					return fmt.Errorf("--compression must be none, fast, balanced, or max (got %q)", compression)
				}
				args["compression"] = c
			}
			if setPackAll {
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
			resp, err := app.invokeTool(cmd.Context(), "package_project", args)
			if err != nil {
				if strings.Contains(err.Error(), "no running Mercury Editor") {
					return fmt.Errorf("%w; open the project in Mercury Editor to package via gRPC (or pass --packs DIR on macOS)", err)
				}
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			raw := resp.GetResultJson()
			if err := json.Unmarshal([]byte(raw), &out); err != nil {
				return fmt.Errorf("parse package_project response: %w", err)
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
	f.StringVar(&version, "version", "", "Package version string (default: project setting or 1.0.0)")
	f.StringVar(&description, "description", "", "Package description (Web/Linux metadata)")
	f.StringVar(&minMacOS, "min-macos", "", "LSMinimumSystemVersion for macOS bundles (default: 26.0)")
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
