// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"io"
	"os"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/sdk"
	"git.smadhur.dev/mercury/cli/internal/setup"
	"git.smadhur.dev/mercury/cli/internal/update"
	"git.smadhur.dev/mercury/cli/internal/version"
	"github.com/spf13/cobra"
)

func newSetupCmd(app *App) *cobra.Command {
	var web, dryRun, skipSys bool
	var repoRoot string
	cmd := &cobra.Command{
		Use:   "setup",
		Short: "Install and configure Mercury Engine build tools, Vulkan/DXC, and Rust/cxxbridge",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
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
	cmd.Flags().BoolVar(&skipSys, "skip-system-packages", false, "Skip OS package manager (Homebrew/apt/pacman) installation")
	cmd.Flags().StringVar(&repoRoot, "repo-root", "", "Path to Mercury Engine checkout (auto-detected from CWD)")
	return cmd
}

func newDoctorCmd(app *App) *cobra.Command {
	var repoRoot string
	cmd := &cobra.Command{
		Use:   "doctor",
		Short: "Check local build tools, SDKs, DXC, and running editors",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			rep := setup.Doctor(repoRoot)
			if app.JSON {
				return app.writeJSON(rep)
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
			return nil
		},
	}
	cmd.Flags().StringVar(&repoRoot, "repo-root", "", "Path to Mercury Engine checkout (auto-detected from CWD)")
	return cmd
}

func newSDKCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "sdk",
		Short: "Install and manage Mercury Engine SDK library files and headers",
	}

	var fromBuild, fromArchive, ver, sha256Hex, prefix, source string
	var strip bool
	installCmd := &cobra.Command{
		Use:   "install",
		Short: "Install Mercury SDK files from a CMake build, archive, or release tag",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var installed sdk.InstalledSDK
			var err error
			switch {
			case fromBuild != "":
				installed, err = sdk.InstallFromBuild("", fromBuild, ver, prefix, strip)
			case fromArchive != "":
				installed, err = sdk.InstallFromArchive("", fromArchive, ver, sha256Hex, prefix)
			case ver != "":
				res, uErr := update.Run(update.Options{
					Source:    source,
					Version:   ver,
					Component: "sdk",
				})
				if uErr != nil {
					return uErr
				}
				if app.JSON {
					return app.writeJSON(res)
				}
				for _, c := range res.Components {
					fmt.Fprintf(app.Stdout, "Installed SDK %s -> %s\n", c.LatestVersion, c.TargetPath)
				}
				return nil
			default:
				return fmt.Errorf("specify --from-build <dir>, --from-archive <path-or-url>, or --version <tag>")
			}
			if err != nil {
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
	installCmd.Flags().StringVar(&ver, "version", "", "SDK version label (or release tag to download)")
	installCmd.Flags().StringVar(&sha256Hex, "sha256", "", "Expected SHA-256 hex digest for --from-archive")
	installCmd.Flags().StringVar(&prefix, "prefix", "", "Custom destination directory instead of the SDK store")
	installCmd.Flags().BoolVar(&strip, "strip", false, "Strip debug symbols from static archives (--from-build)")
	installCmd.Flags().StringVar(&source, "source", "gitlab", "Release source for --version: gitlab, github, or manifest URL")
	cmd.AddCommand(installCmd)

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
				fmt.Fprintln(app.Stdout, "No installed SDK versions found.")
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
		Use:   "use <version>",
		Short: "Switch the active Mercury SDK version",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			p, err := sdk.Use("", args[0])
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]string{"version": args[0], "path": p})
			}
			fmt.Fprintf(app.Stdout, "Active Mercury SDK -> %s (%s)\n", args[0], p)
			return nil
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "uninstall <version>",
		Short: "Remove an installed Mercury SDK version",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			if err := sdk.Uninstall("", args[0]); err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]string{"uninstalled": args[0]})
			}
			fmt.Fprintf(app.Stdout, "Uninstalled Mercury SDK %s\n", args[0])
			return nil
		},
	})

	var appPath, linkVer string
	linkCmd := &cobra.Command{
		Use:   "link-editor",
		Short: "Register the SDK bundled inside a packaged Mercury Editor.app",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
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
	linkCmd.Flags().StringVar(&appPath, "app", "", "Path to Mercury Editor.app")
	linkCmd.Flags().StringVar(&linkVer, "version", "editor", "Version label in SDK store")
	cmd.AddCommand(linkCmd)

	return cmd
}

func newUpdateCmd(app *App) *cobra.Command {
	var checkOnly, allowUnverified bool
	var ver, component, source, appDir string
	cmd := &cobra.Command{
		Use:   "update",
		Short: "Check for and install Mercury CLI, SDK, and Editor updates",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			res, err := update.Run(update.Options{
				Source:          source,
				Version:         ver,
				Component:       component,
				CheckOnly:       checkOnly,
				AllowUnverified: allowUnverified,
				AppDir:          appDir,
			})
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(res)
			}
			fmt.Fprintf(app.Stdout, "Release %s (from %s)\n", res.Tag, res.Source)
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
					status = "available"
					detail = c.AssetName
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
	cmd.Flags().StringVar(&ver, "version", "", "Specific release tag to install")
	cmd.Flags().StringVar(&component, "component", "all", "Component to update: all, cli, editor, or sdk")
	cmd.Flags().StringVar(&source, "source", "gitlab", "Release source: gitlab (default), github, or custom manifest URL")
	cmd.Flags().StringVar(&appDir, "app-dir", "", "Target installation directory for Mercury Editor")
	cmd.Flags().BoolVar(&allowUnverified, "allow-unverified", false, "Allow updates without SHA-256 verification")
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
			_ = os.Stdout // keeps os import intentional if unused elsewhere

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
