// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"errors"
	"fmt"
	"io"
	"os"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/prompt"
	"git.smadhur.dev/mercury/cli/internal/sdk"
	"git.smadhur.dev/mercury/cli/internal/setup"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"git.smadhur.dev/mercury/cli/internal/update"
	"git.smadhur.dev/mercury/cli/internal/version"
	"github.com/spf13/cobra"
)

func newSetupCmd(app *App) *cobra.Command {
	var web, dryRun, skipSys bool
	var repoRoot string
	cmd := &cobra.Command{
		Use:   "setup",
		Short: "Install and configure Mercury Engine build tools and WebAssembly support",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Mercury Engine Environment Setup")
				var err error
				if !cmd.Flags().Changed("web") {
					web, err = p.Confirm("Include WebAssembly (Emscripten) build support?", web)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("skip-system-packages") {
					installSys, err := p.Confirm("Install OS system packages (Homebrew/dnf)?", !skipSys)
					if err != nil {
						return err
					}
					skipSys = !installSys
				}
				if !cmd.Flags().Changed("dry-run") {
					dryRun, err = p.Confirm("Dry-run only (preview commands without modifying the system)?", dryRun)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("repo-root") {
					detected := setup.FindRepoRoot("")
					repoRoot, err = p.Input("Mercury Engine checkout path (leave blank if outside repo)", detected, nil)
					if err != nil {
						return err
					}
				}
				ok, err := p.Confirm("Proceed with setup?", true)
				if err != nil {
					return err
				}
				if !ok {
					return prompt.ErrCancelled
				}
			}

			setupOut := app.Stdout
			if app.JSON {
				setupOut = io.Discard
			}
			rep, err := setup.Run(setup.Options{
				Web:                web,
				DryRun:             dryRun,
				SkipSystemPackages: skipSys,
				RepoRoot:           repoRoot,
				Stdout:             setupOut,
			})
			if app.JSON {
				if jErr := app.writeJSON(rep); jErr != nil {
					return jErr
				}
				return err
			}
			if err != nil {
				return err
			}
			if !dryRun {
				fmt.Fprintln(app.Stdout, "\nSetup complete. Next:")
				fmt.Fprintln(app.Stdout, "  cmake --preset release")
				fmt.Fprintln(app.Stdout, "  cmake --build --preset release")
				fmt.Fprintln(app.Stdout, "  cmake --build --preset check")
			}
			return nil
		},
	}
	cmd.Flags().BoolVar(&web, "web", false, "Also set up WebAssembly (Emscripten) support")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Print planned setup steps without modifying the system")
	cmd.Flags().BoolVar(&skipSys, "skip-system-packages", false, "Skip OS package manager (Homebrew/dnf) installation")
	cmd.Flags().StringVar(&repoRoot, "repo-root", "", "Path to Mercury Engine checkout (auto-detected from CWD)")
	return cmd
}

func newDoctorCmd(app *App) *cobra.Command {
	var repoRoot string
	cmd := &cobra.Command{
		Use:   "doctor",
		Short: "Check local build tools, SDKs, and running editors",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			rep := setup.Doctor(repoRoot)
			if app.JSON {
				if err := app.writeJSON(rep); err != nil {
					return err
				}
				if !rep.Healthy {
					return &ToolError{Message: "mercury doctor found missing required dependencies", AlreadyJSON: true}
				}
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "CHECK\tSTATUS\tDETAIL")
			for _, c := range rep.Checks {
				fmt.Fprintf(tw, "%s\t%s\t%s\n", c.Name, strings.ToUpper(c.Status), c.Detail)
				if c.Fix != "" {
					fmt.Fprintf(tw, "\t\tfix: %s\n", c.Fix)
				}
			}
			_ = tw.Flush()
			if !rep.Healthy {
				return errors.New("mercury doctor found missing required dependencies")
			}
			return nil
		},
	}
	cmd.Flags().StringVar(&repoRoot, "repo-root", "", "Path to Mercury Engine checkout (auto-detected from CWD)")
	return cmd
}

func installedSDKSet() (map[string]bool, string) {
	list, err := sdk.List("")
	if err != nil {
		return map[string]bool{}, ""
	}
	installed := make(map[string]bool, len(list))
	activeVer := ""
	for _, item := range list {
		installed[item.Version] = true
		if item.Meta.Version != "" {
			installed[item.Meta.Version] = true
		}
		if item.Active {
			activeVer = item.Version
		}
	}
	return installed, activeVer
}

func newSDKCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "sdk",
		Short: "Install and manage Mercury Engine SDK library files and headers",
	}

	var fromBuild, fromArchive, ver, sha256Hex, prefix, source, channel string
	var strip, allowUnverified bool
	installCmd := &cobra.Command{
		Use:   "install [version]",
		Short: "Install Mercury SDK from GitHub releases, a local CMake build, or an archive",
		Long: `Install a Mercury Engine SDK into the local SDK store (or --prefix).

With no flags in an interactive terminal, lets you pick an installation source
and select any available version from GitHub Releases.

Examples:
  mercury sdk install                             # interactive wizard (pick version from GitHub Releases)
  mercury sdk install 1.0.6                       # install a specific version from GitHub
  mercury sdk install --version latest            # install the latest release from GitHub
  mercury sdk install --from-build build/release  # install from a local CMake build
  mercury sdk install --from-archive sdk.tar.gz   # install from a local archive or URL`,
		Args: cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			if len(args) == 1 && ver == "" {
				ver = args[0]
			}

			// Interactive wizard when no install source/version was specified
			// (or -i/--interactive was explicitly passed).
			noSourceChosen := fromBuild == "" && fromArchive == "" && ver == "" && !cmd.Flags().Changed("channel")
			if (noSourceChosen && app.canPrompt()) || (app.Interactive && app.canPrompt()) {
				p := app.prompter()
				p.Header("Install Mercury SDK")

				mode := ""
				switch {
				case fromBuild != "":
					mode = "build"
				case fromArchive != "":
					mode = "archive"
				case ver != "" || cmd.Flags().Changed("channel"):
					mode = "release"
				default:
					opt, err := p.Select("Installation source", []prompt.Option{
						{Value: "release", Label: "GitHub Releases", Description: "Browse versions from GitHub Releases and download"},
						{Value: "build", Label: "Local CMake build", Description: "Install from a local build directory (e.g. build/release)"},
						{Value: "archive", Label: "Archive file or URL", Description: "Install from a .tar.gz / .zip file or HTTPS URL"},
						{Value: "link-editor", Label: "Link installed Editor", Description: "Symlink the SDK bundled inside Mercury Editor"},
					}, 0)
					if err != nil {
						return err
					}
					mode = opt.Value
				}

				switch mode {
				case "release":
					if ver == "" {
						installed, activeVer := installedSDKSet()
						feedChannel := channel
						if feedChannel == "" {
							feedChannel = update.ChannelAll
						}
						picked, err := app.pickReleaseVersion(p, source, feedChannel, false, installed, activeVer)
						if err != nil {
							return err
						}
						ver = picked
					}
					if !cmd.Flags().Changed("prefix") {
						customPrefix, err := p.Input("Custom install directory (leave blank for default SDK store)", prefix, nil)
						if err != nil {
							return err
						}
						prefix = customPrefix
					}
				case "build":
					if fromBuild == "" {
						var err error
						fromBuild, err = p.Input("CMake build directory", "build/release", prompt.NonEmpty("build directory"))
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("version") {
						var err error
						ver, err = p.Input("SDK version label (leave blank to auto-detect)", ver, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("strip") {
						var err error
						strip, err = p.Confirm("Strip debug symbols from static archives?", strip)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("prefix") {
						var err error
						prefix, err = p.Input("Custom install directory (leave blank for default SDK store)", prefix, nil)
						if err != nil {
							return err
						}
					}
				case "archive":
					if fromArchive == "" {
						var err error
						fromArchive, err = p.Input("Archive file path or HTTPS URL", "", prompt.NonEmpty("archive path or URL"))
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("version") {
						var err error
						ver, err = p.Input("SDK version label (leave blank to derive from filename)", ver, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("sha256") {
						var err error
						sha256Hex, err = p.Input("Expected SHA-256 hex digest (optional)", sha256Hex, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("prefix") {
						var err error
						prefix, err = p.Input("Custom install directory (leave blank for default SDK store)", prefix, nil)
						if err != nil {
							return err
						}
					}
				case "link-editor":
					appPath, err := p.Input("Path to Mercury Editor (leave blank to auto-detect)", "", nil)
					if err != nil {
						return err
					}
					linkVer, err := p.Input("Version label in SDK store", "editor", prompt.NonEmpty("version label"))
					if err != nil {
						return err
					}
					installed, err := sdk.LinkEditor("", appPath, linkVer)
					if err != nil {
						return err
					}
					if app.JSON {
						return app.writeJSON(installed)
					}
					fmt.Fprintf(app.Stdout, "Linked editor SDK %s -> %s\n", installed.Version, installed.Path)
					return nil
				}
			}

			var installed sdk.InstalledSDK
			var err error
			switch {
			case fromBuild != "":
				installed, err = sdk.InstallFromBuild("", fromBuild, ver, prefix, strip)
			case fromArchive != "":
				installed, err = sdk.InstallFromArchive("", fromArchive, ver, sha256Hex, prefix)
			case ver != "" || cmd.Flags().Changed("channel"):
				var statusFn func(string)
				if !app.JSON {
					statusFn = func(msg string) {
						fmt.Fprintln(app.Stderr, msg)
					}
				}
				res, uErr := update.InstallSDK(update.SDKInstallOptions{
					Source:          source,
					Version:         ver,
					Channel:         channel,
					Prefix:          prefix,
					AllowUnverified: allowUnverified,
					StatusFn:        statusFn,
				})
				if uErr != nil {
					if !telemetry.ShouldIgnoreError(uErr) {
						telemetry.LogError(cmd.Context(), "update", fmt.Sprintf("sdk install failed: %v", uErr), map[string]string{
							"component": "sdk",
						})
					}
					return uErr
				}
				if app.JSON {
					return app.writeJSON(res)
				}
				extra := ""
				if res.ExtractedFromEditor {
					extra = fmt.Sprintf(" (extracted from %s)", res.AssetName)
				}
				fmt.Fprintf(app.Stdout, "Installed Mercury SDK %s at %s%s\n", res.Version, res.Path, extra)
				return nil
			default:
				return fmt.Errorf("specify a version (e.g. `mercury sdk install 1.0-rc.3`), --from-build <dir>, or --from-archive <path-or-url> (or run in a terminal for interactive selection)")
			}
			if err != nil {
				if !telemetry.ShouldIgnoreError(err) {
					telemetry.LogError(cmd.Context(), "update", fmt.Sprintf("sdk install failed: %v", err), map[string]string{
						"component": "sdk",
					})
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(installed)
			}
			fmt.Fprintf(app.Stdout, "Installed Mercury SDK %s at %s\n", installed.Version, installed.Path)
			return nil
		},
	}
	installCmd.Flags().StringVar(&fromBuild, "from-build", "", "Install SDK from a configured CMake build directory")
	installCmd.Flags().StringVar(&fromArchive, "from-archive", "", "Install SDK from a local archive or http(s) URL")
	installCmd.Flags().StringVar(&ver, "version", "", "SDK version label or GitHub release tag to download (use 'latest' for newest)")
	installCmd.Flags().StringVar(&channel, "channel", "", "Release channel when selecting latest: stable, rc, or nightly")
	installCmd.Flags().StringVar(&sha256Hex, "sha256", "", "Expected SHA-256 hex digest for --from-archive")
	installCmd.Flags().StringVar(&prefix, "prefix", "", "Custom destination directory instead of the SDK store")
	installCmd.Flags().BoolVar(&strip, "strip", false, "Strip debug symbols from static archives (--from-build)")
	installCmd.Flags().StringVar(&source, "source", "github", "Release source: github (default), gitlab (alias), or manifest URL")
	installCmd.Flags().BoolVar(&allowUnverified, "allow-unverified", false, "Allow installing a release asset without SHA-256 verification")
	cmd.AddCommand(installCmd)

	var listRemoteChannel, listRemoteSource string
	versionsCmd := &cobra.Command{
		Use:     "versions",
		Aliases: []string{"available", "releases"},
		Short:   "List available Mercury SDK versions from the GitLab releases RSS feed",
		Args:    cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			releases, feedURL, err := update.ListVersions(listRemoteSource, listRemoteChannel)
			if err != nil {
				return err
			}
			installed, activeVer := installedSDKSet()
			if app.JSON {
				return app.writeJSON(map[string]any{
					"source":          feedURL,
					"channel":         listRemoteChannel,
					"active_sdk":      activeVer,
					"installed_sdks":  installed,
					"available_count": len(releases),
					"releases":        releases,
				})
			}
			if len(releases) == 0 {
				fmt.Fprintf(app.Stdout, "No releases found at %s.\n", feedURL)
				return nil
			}
			return writeReleasesTable(app.Stdout, releases, installed, activeVer)
		},
	}
	versionsCmd.Flags().StringVar(&listRemoteChannel, "channel", update.ChannelAll, "Filter by channel: all (default), stable, rc, or nightly")
	versionsCmd.Flags().StringVar(&listRemoteSource, "source", "github", "Release feed source: github (default), gitlab (alias), or custom RSS/manifest URL")
	cmd.AddCommand(versionsCmd)

	cmd.AddCommand(&cobra.Command{
		Use:   "list",
		Short: "List installed Mercury SDK versions",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			list, err := sdk.List("")
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(list)
			}
			if len(list) == 0 {
				fmt.Fprintln(app.Stdout, "No installed SDK versions found. Run `mercury sdk install` to download one from GitLab.")
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "ACTIVE\tVERSION\tSOURCE\tPATH")
			for _, item := range list {
				mark := ""
				if item.Active {
					mark = "*"
				}
				fmt.Fprintf(tw, "%s\t%s\t%s\t%s\n", mark, item.Version, item.Meta.Source, item.Path)
			}
			return tw.Flush()
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "path",
		Short: "Print the active Mercury SDK directory path",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			p, err := sdk.CurrentPath("")
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]string{"path": p})
			}
			fmt.Fprintln(app.Stdout, p)
			return nil
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "env",
		Short: "Print shell export command for MERCURY_SDK",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			p, err := sdk.CurrentPath("")
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]string{"MERCURY_SDK": p})
			}
			fmt.Fprintf(app.Stdout, "export MERCURY_SDK=%q\n", p)
			return nil
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "use [version]",
		Short: "Switch the active Mercury SDK version",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			targetVer := ""
			if len(args) == 1 {
				targetVer = args[0]
			} else if app.canPrompt() {
				list, err := sdk.List("")
				if err != nil {
					return err
				}
				if len(list) == 0 {
					return errors.New("no installed SDK versions found; run `mercury sdk install` first")
				}
				opts := make([]prompt.Option, 0, len(list))
				defaultIdx := 0
				for i, item := range list {
					desc := item.Meta.Source
					if item.Active {
						desc += " (currently active)"
						defaultIdx = i
					}
					opts = append(opts, prompt.Option{
						Value:       item.Version,
						Label:       item.Version,
						Description: desc,
					})
				}
				choice, err := app.prompter().Select("Select active SDK version", opts, defaultIdx)
				if err != nil {
					return err
				}
				targetVer = choice.Value
			} else {
				return errors.New("SDK version argument is required (e.g. `mercury sdk use <version>`)")
			}

			p, err := sdk.Use("", targetVer)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]string{"version": targetVer, "path": p})
			}
			fmt.Fprintf(app.Stdout, "Active Mercury SDK -> %s (%s)\n", targetVer, p)
			return nil
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "uninstall [version]",
		Short: "Remove an installed Mercury SDK version",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			targetVer := ""
			if len(args) == 1 {
				targetVer = args[0]
			} else if app.canPrompt() {
				list, err := sdk.List("")
				if err != nil {
					return err
				}
				if len(list) == 0 {
					return errors.New("no installed SDK versions to uninstall")
				}
				opts := make([]prompt.Option, 0, len(list))
				for _, item := range list {
					desc := item.Path
					if item.Active {
						desc = "[active] " + desc
					}
					opts = append(opts, prompt.Option{
						Value:       item.Version,
						Label:       item.Version,
						Description: desc,
					})
				}
				p := app.prompter()
				choice, err := p.Select("Select SDK version to uninstall", opts, 0)
				if err != nil {
					return err
				}
				confirm, err := p.Confirm(fmt.Sprintf("Remove Mercury SDK %s?", choice.Value), false)
				if err != nil {
					return err
				}
				if !confirm {
					return prompt.ErrCancelled
				}
				targetVer = choice.Value
			} else {
				return errors.New("SDK version argument is required (e.g. `mercury sdk uninstall <version>`)")
			}

			if err := sdk.Uninstall("", targetVer); err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]string{"uninstalled": targetVer})
			}
			fmt.Fprintf(app.Stdout, "Uninstalled Mercury SDK %s\n", targetVer)
			return nil
		},
	})

	var appPath, linkVer string
	linkCmd := &cobra.Command{
		Use:   "link-editor",
		Short: "Register the SDK bundled inside an installed Mercury Editor",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if app.Interactive && app.canPrompt() {
				p := app.prompter()
				var err error
				if !cmd.Flags().Changed("app") {
					appPath, err = p.Input("Path to Mercury Editor (leave blank to auto-detect)", appPath, nil)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("version") {
					linkVer, err = p.Input("Version label in SDK store", linkVer, prompt.NonEmpty("version label"))
					if err != nil {
						return err
					}
				}
			}
			installed, err := sdk.LinkEditor("", appPath, linkVer)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(installed)
			}
			fmt.Fprintf(app.Stdout, "Linked editor SDK %s -> %s\n", installed.Version, installed.Path)
			return nil
		},
	}
	linkCmd.Flags().StringVar(&appPath, "app", "", "Path to Mercury.app or Linux/Windows editor install directory")
	linkCmd.Flags().StringVar(&linkVer, "version", "editor", "Version label in SDK store")
	cmd.AddCommand(linkCmd)

	return cmd
}

func newUpdateCmd(app *App) *cobra.Command {
	var checkOnly, allowUnverified, quiet, force bool
	var localMode, skipBuild, stripSDK, noSign, noDefaultIcon, verbose bool
	var waitPID int
	var ver, component, source, appDir, channel, relaunch, relaunchProject string
	var repoRoot, preset, buildDir, identity, iconPath, minMacOS string
	cmd := &cobra.Command{
		Use:   "update",
		Short: "Check for and install Mercury CLI, SDK, and Editor updates",
		Long: `Check for and install Mercury CLI, SDK, and Editor updates.

By default downloads verified releases from GitLab. Pass --local inside a
Mercury Engine git checkout (including untagged dev branches) to build,
package, and install Mercury directly from local sources.`,
		Args: cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			localOnlyFlags := []string{
				"repo-root", "preset", "build-dir", "skip-build", "strip-sdk",
				"no-sign", "identity", "icon", "no-default-icon", "min-macos",
			}
			remoteOnlyFlags := []string{"source", "channel", "allow-unverified"}

			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Mercury Update")
				if !cmd.Flags().Changed("local") {
					if detectedRepo := update.FindRepoRoot(""); detectedRepo != "" {
						opt, err := p.Select("Update source", []prompt.Option{
							{Value: "remote", Label: "GitLab Releases", Description: "Download and install a published release"},
							{Value: "local", Label: "Local checkout", Description: "Build, package, and install from " + detectedRepo},
						}, 0)
						if err != nil {
							return err
						}
						if opt.Value == "local" {
							localMode = true
							repoRoot = detectedRepo
						}
					}
				}
				if !cmd.Flags().Changed("component") {
					opt, err := p.Select("Component to update", []prompt.Option{
						{Value: "all", Label: "all", Description: "CLI, SDK, and Mercury Editor"},
						{Value: "cli", Label: "cli", Description: "mercury CLI binary only"},
						{Value: "sdk", Label: "sdk", Description: "Mercury C++ SDK only"},
						{Value: "editor", Label: "editor", Description: "Mercury Editor application only"},
					}, 0)
					if err != nil {
						return err
					}
					component = opt.Value
				}
				if localMode {
					if !cmd.Flags().Changed("preset") && !cmd.Flags().Changed("build-dir") {
						opt, err := p.Select("CMake build preset", []prompt.Option{
							{Value: "release", Label: "release", Description: "Optimized Release build (recommended)"},
							{Value: "relwithdebinfo", Label: "relwithdebinfo", Description: "Optimized build with debug info"},
							{Value: "debug", Label: "debug", Description: "Unoptimized Debug build"},
						}, 0)
						if err != nil {
							return err
						}
						preset = opt.Value
					}
					if !cmd.Flags().Changed("skip-build") {
						var err error
						skipBuild, err = p.Confirm("Reuse existing compiled binaries (--skip-build)?", skipBuild)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("version") {
						var err error
						ver, err = p.Input("Version label override (leave blank to auto-derive from git)", ver, nil)
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("check") {
						applyNow, err := p.Confirm("Build, package, and install now? (choose No to preview only)", true)
						if err != nil {
							return err
						}
						checkOnly = !applyNow
					}
					if !checkOnly && (component == "all" || component == "editor") && !cmd.Flags().Changed("app-dir") {
						var err error
						appDir, err = p.Input("Mercury Editor install directory or .app path (leave blank for default)", appDir, nil)
						if err != nil {
							return err
						}
					}
				} else {
					if !cmd.Flags().Changed("version") {
						feedChannel := channel
						if feedChannel == "" {
							feedChannel = update.ChannelAll
						}
						picked, err := app.pickReleaseVersion(p, source, feedChannel, true, nil, "")
						if err != nil {
							return err
						}
						ver = picked
					}
					if !cmd.Flags().Changed("check") {
						applyNow, err := p.Confirm("Download and install update now? (choose No to check only)", true)
						if err != nil {
							return err
						}
						checkOnly = !applyNow
					}
					if !checkOnly && (component == "all" || component == "editor") && !cmd.Flags().Changed("app-dir") {
						var err error
						appDir, err = p.Input("Mercury Editor install directory (leave blank for default)", appDir, nil)
						if err != nil {
							return err
						}
					}
				}
			}

			if localMode {
				for _, name := range remoteOnlyFlags {
					if cmd.Flags().Changed(name) {
						return &UsageError{Err: fmt.Errorf("--%s cannot be used with --local", name)}
					}
				}
			} else {
				for _, name := range localOnlyFlags {
					if cmd.Flags().Changed(name) {
						return &UsageError{Err: fmt.Errorf("--%s requires --local", name)}
					}
				}
			}

			var relaunchArgs []string
			if relaunchProject != "" {
				relaunchArgs = append(relaunchArgs, relaunchProject)
			}

			var res update.Result
			var err error
			if localMode {
				localOpts := update.LocalOptions{
					RepoRoot:      repoRoot,
					BuildDir:      buildDir,
					Preset:        preset,
					Version:       ver,
					Component:     component,
					CheckOnly:     checkOnly,
					SkipBuild:     skipBuild,
					StripSDK:      stripSDK,
					NoSign:        noSign,
					Identity:      identity,
					IconPath:      iconPath,
					NoDefaultIcon: noDefaultIcon,
					MinMacOS:      minMacOS,
					Force:         force,
					AppDir:        appDir,
					WaitPID:       waitPID,
					RelaunchPath:  relaunch,
					RelaunchArgs:  relaunchArgs,
					Verbose:       verbose,
				}
				if !app.JSON && !quiet {
					localOpts.LogFn = func(line string) {
						fmt.Fprintln(app.Stderr, line)
					}
					localOpts.BuildStdout = app.Stderr
					localOpts.BuildStderr = app.Stderr
				}
				res, err = update.RunLocal(localOpts)
			} else {
				res, err = update.Run(update.Options{
					Source:          source,
					Version:         ver,
					Channel:         channel,
					Component:       component,
					CheckOnly:       checkOnly,
					AllowUnverified: allowUnverified,
					Force:           force,
					AppDir:          appDir,
					WaitPID:         waitPID,
					RelaunchPath:    relaunch,
					RelaunchArgs:    relaunchArgs,
				})
			}
			if err != nil {
				if !telemetry.ShouldIgnoreError(err) {
					mode := "remote"
					if localMode {
						mode = "local"
					}
					telemetry.LogError(cmd.Context(), "update", fmt.Sprintf("mercury update (%s) failed: %v", mode, err), map[string]string{
						"component": component,
						"mode":      mode,
					})
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(res)
			}
			if quiet {
				return nil
			}
			cachedNote := ""
			if res.NotModified {
				cachedNote = " [cached]"
			}
			tagLabel := res.Tag
			if tagLabel == "" {
				tagLabel = "(none)"
			}
			fmt.Fprintf(app.Stdout, "Release %s (channel %s, from %s)%s\n", tagLabel, res.Channel, res.Source, cachedNote)
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "COMPONENT\tCURRENT\tLATEST\tSTATUS\tDETAIL")
			for _, c := range res.Components {
				status := "up-to-date"
				detail := ""
				switch {
				case c.SkippedReason != "":
					status = "skipped"
					detail = c.SkippedReason
				case c.Updated:
					status = "updated"
					detail = c.TargetPath
				case c.UpdateNeeded && res.CheckOnly:
					if res.Channel == "local" {
						status = "planned"
						detail = c.TargetPath
						if detail == "" {
							detail = c.AssetName
						}
					} else {
						status = "available"
						detail = c.AssetName
					}
				}
				cur := c.CurrentVersion
				if cur == "" {
					cur = "-"
				}
				fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\n", c.Component, cur, c.LatestVersion, status, detail)
			}
			return tw.Flush()
		},
	}
	cmd.Flags().BoolVar(&checkOnly, "check", false, "Check for updates without downloading or installing")
	cmd.Flags().StringVar(&ver, "version", "", "Specific release tag or local dev version label to install")
	cmd.Flags().StringVar(&channel, "channel", "", "Release channel: stable (default), rc, or nightly")
	cmd.Flags().StringVar(&component, "component", "all", "Component to update: all, cli, editor, or sdk")
	cmd.Flags().StringVar(&source, "source", "github", "Release source: github (default), gitlab (alias), or custom manifest URL")
	cmd.Flags().StringVar(&appDir, "app-dir", "", "Target installation directory (or .app path on macOS) for Mercury Editor")
	cmd.Flags().IntVar(&waitPID, "wait-pid", 0, "Wait for the given editor PID to exit before applying an editor update")
	cmd.Flags().StringVar(&relaunch, "relaunch", "", "Path to Mercury Editor app/binary to relaunch after applying an update")
	cmd.Flags().StringVar(&relaunchProject, "relaunch-project", "", "Optional .mproj path to pass when relaunching Mercury Editor")
	cmd.Flags().BoolVar(&force, "force", false, "Apply editor updates even if a running Mercury Editor instance is detected")
	cmd.Flags().BoolVar(&quiet, "quiet", false, "Suppress non-error output (still updates cached updater state)")
	cmd.Flags().BoolVar(&allowUnverified, "allow-unverified", false, "Allow updates without SHA-256 verification")
	cmd.Flags().BoolVar(&localMode, "local", false, "Build, package, and install directly from a local Mercury Engine checkout (no tag required)")
	cmd.Flags().StringVar(&repoRoot, "repo-root", "", "Path to local Mercury Engine checkout for --local (auto-detected from CWD)")
	cmd.Flags().StringVar(&preset, "preset", "release", "CMake configure preset for --local (release, relwithdebinfo, debug)")
	cmd.Flags().StringVar(&buildDir, "build-dir", "", "CMake build directory for --local (default: <repo>/build/<preset>)")
	cmd.Flags().BoolVar(&skipBuild, "skip-build", false, "Reuse binaries already compiled in --build-dir (--local)")
	cmd.Flags().BoolVar(&stripSDK, "strip-sdk", true, "Strip debug symbols from bundled/installed SDK archives (--local)")
	cmd.Flags().BoolVar(&noSign, "no-sign", false, "Do not codesign macOS .app bundle (--local)")
	cmd.Flags().StringVar(&identity, "identity", "-", "macOS codesign identity for --local (\"-\" signs ad-hoc)")
	cmd.Flags().StringVar(&iconPath, "icon", "", "Custom icon path for editor bundle/desktop entry (--local: .icns/.png on macOS, .png/.svg on Linux)")
	cmd.Flags().BoolVar(&noDefaultIcon, "no-default-icon", false, "Skip embedding the default Mercury icon for macOS bundle (--local)")
	cmd.Flags().StringVar(&minMacOS, "min-macos", "", "Minimum macOS version for --local builds/bundles (default: 26.0)")
	cmd.Flags().BoolVarP(&verbose, "verbose", "v", false, "Show verbose build and packaging output (--local)")

	cmd.AddCommand(&cobra.Command{
		Use:   "status",
		Short: "Show cached update check status without contacting the network",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			st, err := update.LoadState("")
			if err != nil {
				if os.IsNotExist(err) {
					if app.JSON {
						return app.writeJSON(map[string]any{"checked": false})
					}
					fmt.Fprintln(app.Stdout, "No update check recorded yet. Run `mercury update --check`.")
					return nil
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(st)
			}
			fmt.Fprintf(app.Stdout, "Last checked: %s\n", st.LastCheckedAt)
			fmt.Fprintf(app.Stdout, "Channel:      %s\n", st.Channel)
			fmt.Fprintf(app.Stdout, "Latest:       %s (%s)\n", st.LatestVersion, st.LatestTag)
			if st.CurrentEditorVersion != "" {
				fmt.Fprintf(app.Stdout, "Editor:       %s (update available: %t)\n", st.CurrentEditorVersion, st.EditorUpdateAvail)
			}
			if st.LastError != "" {
				fmt.Fprintf(app.Stdout, "Last error:   %s\n", st.LastError)
			}
			return nil
		},
	})

	cmd.AddCommand(newVersionsSubcmd(app, "versions", []string{"releases"}))
	return cmd
}

func newVersionsCmd(app *App) *cobra.Command {
	return newVersionsSubcmd(app, "versions", []string{"releases"})
}

func newVersionsSubcmd(app *App, use string, aliases []string) *cobra.Command {
	var channel, source string
	var showNotes bool
	cmd := &cobra.Command{
		Use:     use,
		Aliases: aliases,
		Short:   "List all published Mercury versions via the GitLab releases RSS feed",
		Args:    cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			releases, feedURL, err := update.ListVersions(source, channel)
			if err != nil {
				return err
			}
			installedSDKs, activeSDK := installedSDKSet()
			if app.JSON {
				return app.writeJSON(map[string]any{
					"source":      feedURL,
					"channel":     channel,
					"cli_version": version.Version,
					"active_sdk":  activeSDK,
					"releases":    releases,
				})
			}
			if len(releases) == 0 {
				fmt.Fprintf(app.Stdout, "No releases found at %s.\n", feedURL)
				return nil
			}
			if err := writeReleasesTable(app.Stdout, releases, installedSDKs, activeSDK); err != nil {
				return err
			}
			if showNotes {
				for _, r := range releases {
					if r.ReleaseNotes == "" {
						continue
					}
					fmt.Fprintf(app.Stdout, "\n=== %s (%s) ===\n%s\n", r.Tag, shortDate(r.PublishedAt), r.ReleaseNotes)
				}
			}
			return nil
		},
	}
	cmd.Flags().StringVar(&channel, "channel", update.ChannelAll, "Filter by channel: all (default), stable, rc, or nightly")
	cmd.Flags().StringVar(&source, "source", "github", "Release feed source: github (default), gitlab (alias), or custom RSS/manifest URL")
	cmd.Flags().BoolVar(&showNotes, "notes", false, "Print full release notes for each version")
	return cmd
}

func newVersionCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "version",
		Short: "Print mercury CLI, SDK, and connected editor versions",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			info := version.Current()
			sdkPath, _ := sdk.CurrentPath("")

			var editorVer string
			if client, inst, cleanup, err := app.connect(); err == nil {
				defer cleanup()
				ctx, cancel := app.authContext(cmd.Context(), inst, 2*time.Second)
				if resp, err := client.GetServerInfo(ctx, &rpcv1.GetServerInfoRequest{}); err == nil {
					editorVer = resp.GetVersion()
				}
				cancel()
			}

			if app.JSON {
				return app.writeJSON(map[string]any{
					"cli":            info,
					"sdk_path":       sdkPath,
					"editor_version": editorVer,
				})
			}
			commit := ""
			if info.Commit != "" {
				commit = " (" + info.Commit + ")"
			}
			fmt.Fprintf(app.Stdout, "mercury %s%s [%s, %s]\n", info.Version, commit, info.GoVersion, info.Platform)
			if sdkPath != "" {
				fmt.Fprintf(app.Stdout, "SDK:    %s\n", sdkPath)
			}
			if editorVer != "" {
				fmt.Fprintf(app.Stdout, "Editor: %s\n", editorVer)
			}
			return nil
		},
	}
}

func parseTelemetryBool(raw string) (bool, bool) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "on", "enable", "enabled", "true", "1", "yes":
		return true, true
	case "off", "disable", "disabled", "false", "0", "no":
		return false, true
	default:
		return false, false
	}
}

func newTelemetryCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:       "telemetry [on|off|status|set <crashes|sessions|traces|usage> <on|off>]",
		Short:     "Manage granular opt-in Sentry telemetry and Privacy Policy agreement",
		ValidArgs: []string{"on", "off", "status", "set"},
		Args:      cobra.MaximumNArgs(3),
		RunE: func(_ *cobra.Command, args []string) error {
			action := "status"
			if len(args) >= 1 {
				action = strings.ToLower(strings.TrimSpace(args[0]))
			}
			switch action {
			case "on", "enable":
				if len(args) > 1 {
					return &UsageError{Err: fmt.Errorf("unexpected extra arguments for `telemetry %s`", action)}
				}
				prev, _ := telemetry.LoadConsentFresh("")
				st := telemetry.ConsentState{
					Prompted:      true,
					PolicyVersion: telemetry.CurrentPrivacyPolicyVersion,
					AgentFeedback: prev.AgentFeedback,
					DID:           prev.DID,
				}
				st.SetPreferences(telemetry.AllEnabled())
				if err := telemetry.SaveConsent("", st); err != nil {
					return err
				}
				if app.JSON {
					return app.writeJSON(map[string]any{
						"enabled":        true,
						"prompted":       true,
						"policy_version": st.PolicyVersion,
						"categories":     st.Preferences(),
						"agent_feedback": st.AgentFeedback,
					})
				}
				fmt.Fprintf(app.Stdout, "Mercury CLI telemetry enabled for all categories (Privacy Policy v%d).\n", st.PolicyVersion)
				return nil
			case "off", "disable":
				if len(args) > 1 {
					return &UsageError{Err: fmt.Errorf("unexpected extra arguments for `telemetry %s`", action)}
				}
				st := telemetry.ConsentState{
					Prompted:      true,
					PolicyVersion: telemetry.CurrentPrivacyPolicyVersion,
					AgentFeedback: false,
				}
				st.SetPreferences(telemetry.Preferences{})
				if err := telemetry.SaveConsent("", st); err != nil {
					return err
				}
				if app.JSON {
					return app.writeJSON(map[string]any{
						"enabled":        false,
						"prompted":       true,
						"policy_version": st.PolicyVersion,
						"categories":     st.Preferences(),
						"agent_feedback": false,
					})
				}
				fmt.Fprintf(app.Stdout, "Mercury CLI telemetry disabled for all categories (Privacy Policy v%d).\n", st.PolicyVersion)
				return nil
			case "set":
				if len(args) != 3 {
					return &UsageError{Err: fmt.Errorf("usage: mercury telemetry set <crashes|sessions|traces|usage> <on|off>")}
				}
				cat := strings.ToLower(strings.TrimSpace(args[1]))
				val, ok := parseTelemetryBool(args[2])
				if !ok {
					return &UsageError{Err: fmt.Errorf("invalid value %q (expected on or off)", args[2])}
				}
				st, err := telemetry.LoadConsentFresh("")
				if err != nil {
					return err
				}
				prefs := st.Preferences()
				var canonical string
				switch cat {
				case "crashes", "crash", "crash_reports", "errors":
					prefs.CrashReports = val
					canonical = "crash_reports"
				case "sessions", "session", "session_health", "health":
					prefs.SessionHealth = val
					canonical = "session_health"
				case "traces", "trace", "performance", "performance_traces":
					prefs.PerformanceTraces = val
					canonical = "performance_traces"
				case "usage", "product_usage", "analytics":
					prefs.ProductUsage = val
					canonical = "product_usage"
				default:
					return &UsageError{Err: fmt.Errorf("unknown telemetry category %q (expected crashes, sessions, traces, or usage)", cat)}
				}
				st.Prompted = true
				st.PolicyVersion = telemetry.CurrentPrivacyPolicyVersion
				st.SetPreferences(prefs)
				if err := telemetry.SaveConsent("", st); err != nil {
					return err
				}
				if app.JSON {
					return app.writeJSON(map[string]any{
						"enabled":        st.Enabled,
						"prompted":       st.Prompted,
						"policy_version": st.PolicyVersion,
						"updated":        canonical,
						"value":          val,
						"categories":     prefs,
					})
				}
				stateWord := "disabled"
				if val {
					stateWord = "enabled"
				}
				fmt.Fprintf(app.Stdout, "Mercury CLI telemetry category %q %s (Privacy Policy v%d).\n", canonical, stateWord, st.PolicyVersion)
				return nil
			case "status":
				if len(args) > 1 {
					return &UsageError{Err: fmt.Errorf("unexpected extra arguments for `telemetry status`")}
				}
				st, err := telemetry.LoadConsentFresh("")
				if err != nil {
					return err
				}
				disabledByEnv := telemetry.IsDisabledByEnv()
				enabledByEnv := telemetry.IsEnabledByEnv()
				agentFeedbackAllowed := telemetry.AgentFeedbackAllowed("")
				var effectivePrefs telemetry.Preferences
				switch {
				case disabledByEnv:
					effectivePrefs = telemetry.Preferences{}
				case enabledByEnv:
					effectivePrefs = telemetry.AllEnabled()
				default:
					effectivePrefs = st.EffectivePreferences()
				}
				effective := effectivePrefs.AnyEnabled()
				if app.JSON {
					return app.writeJSON(map[string]any{
						"enabled":                effective,
						"opted_in":               st.Preferences().AnyEnabled(),
						"prompted":               st.Prompted,
						"policy_version":         st.PolicyVersion,
						"current_policy_version": telemetry.CurrentPrivacyPolicyVersion,
						"needs_policy_agreement": st.NeedsPolicyAgreement(),
						"categories":             effectivePrefs,
						"saved_categories":       st.Preferences(),
						"agent_feedback":         agentFeedbackAllowed,
						"saved_agent_feedback":   st.AgentFeedback,
						"disabled_by_env":        disabledByEnv,
						"enabled_by_env":         enabledByEnv,
					})
				}
				if disabledByEnv {
					fmt.Fprintln(app.Stdout, "Telemetry: disabled (overridden by environment variable)")
				} else if enabledByEnv && !st.EffectivePreferences().AnyEnabled() {
					fmt.Fprintln(app.Stdout, "Telemetry: enabled (overridden by environment variable)")
				} else if st.NeedsPolicyAgreement() {
					fmt.Fprintf(app.Stdout, "Telemetry: paused (Privacy Policy updated to v%d; run `mercury telemetry on|off|set ...` to confirm)\n", telemetry.CurrentPrivacyPolicyVersion)
				} else if effective {
					fmt.Fprintf(app.Stdout, "Telemetry: enabled (Privacy Policy v%d)\n", st.PolicyVersion)
				} else {
					fmt.Fprintf(app.Stdout, "Telemetry: disabled (Privacy Policy v%d; run `mercury telemetry on` or `mercury telemetry set <category> on` to enable)\n", telemetry.CurrentPrivacyPolicyVersion)
				}
				fmt.Fprintf(app.Stdout, "  crash_reports:      %v\n", effectivePrefs.CrashReports)
				fmt.Fprintf(app.Stdout, "  session_health:     %v\n", effectivePrefs.SessionHealth)
				fmt.Fprintf(app.Stdout, "  performance_traces: %v\n", effectivePrefs.PerformanceTraces)
				fmt.Fprintf(app.Stdout, "  product_usage:      %v\n", effectivePrefs.ProductUsage)
				fmt.Fprintf(app.Stdout, "  agent_feedback:     %v (manage with `mercury feedback on|off`)\n", agentFeedbackAllowed)
				return nil
			default:
				return &UsageError{Err: fmt.Errorf("unknown telemetry action %q (expected on, off, status, or set)", action)}
			}
		},
	}
}
