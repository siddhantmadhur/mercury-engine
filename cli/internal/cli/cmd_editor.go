// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"

	"github.com/spf13/cobra"
)

type editorLaunchOpts struct {
	mapPath   string
	detach    bool
	editorBin string
}

func bindEditorLaunchFlags(cmd *cobra.Command, opts *editorLaunchOpts) {
	f := cmd.Flags()
	f.StringVar(&opts.mapPath, "map", "", "Map resource path to open on launch (e.g. res://Content/Maps/main.mmap)")
	f.BoolVarP(&opts.detach, "detach", "d", false, "Launch the editor in the background and return immediately")
	f.StringVar(&opts.editorBin, "editor-bin", "", "Path to the mercury_editor binary (or set MERCURY_EDITOR_BIN)")
}

func pathExists(p string) bool {
	if p == "" {
		return false
	}
	_, err := os.Stat(p)
	return err == nil
}

func regularExecutableExists(p string) bool {
	if p == "" {
		return false
	}
	st, err := os.Stat(p)
	return err == nil && !st.IsDir()
}

func repoRootFromDir(start string) string {
	if start == "" {
		return ""
	}
	dir := start
	for {
		if st, err := os.Stat(filepath.Join(dir, "CMakeLists.txt")); err == nil && !st.IsDir() {
			if _, err := os.Stat(filepath.Join(dir, "editor")); err == nil {
				return dir
			}
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return ""
		}
		dir = parent
	}
}

func findEditorBinary(explicitPath string) (string, error) {
	if explicitPath == "" {
		explicitPath = os.Getenv("MERCURY_EDITOR_BIN")
	}
	if explicitPath != "" {
		if regularExecutableExists(explicitPath) {
			return explicitPath, nil
		}
		return "", fmt.Errorf("mercury_editor binary not found at %q", explicitPath)
	}

	var candidates []string
	exeName := "mercury_editor"
	if runtime.GOOS == "windows" {
		exeName = "mercury_editor.exe"
	}

	if self, err := os.Executable(); err == nil {
		exeDir := filepath.Dir(self)
		candidates = append(candidates,
			filepath.Join(exeDir, exeName),
			filepath.Join(exeDir, "mercury-editor"),
		)
		if root := repoRootFromDir(exeDir); root != "" {
			candidates = append(candidates,
				filepath.Join(root, "build", "release", "bin", exeName),
				filepath.Join(root, "build", "debug", "bin", exeName),
			)
		}
	}

	if cwd, err := os.Getwd(); err == nil {
		if root := repoRootFromDir(cwd); root != "" {
			candidates = append(candidates,
				filepath.Join(root, "build", "release", "bin", exeName),
				filepath.Join(root, "build", "debug", "bin", exeName),
			)
		}
	}

	switch runtime.GOOS {
	case "darwin":
		candidates = append(candidates,
			"/Applications/Mercury.app/Contents/MacOS/mercury_editor",
			"/Applications/Mercury Editor.app/Contents/MacOS/mercury_editor",
			"/Applications/Mercury Editor.app/Contents/MacOS/mercury-editor",
		)
		if home, err := os.UserHomeDir(); err == nil && home != "" {
			candidates = append(candidates,
				filepath.Join(home, "Applications", "Mercury.app", "Contents", "MacOS", "mercury_editor"),
				filepath.Join(home, "Applications", "Mercury Editor.app", "Contents", "MacOS", "mercury_editor"),
				filepath.Join(home, "Applications", "Mercury Editor.app", "Contents", "MacOS", "mercury-editor"),
			)
		}
	case "windows":
		if local := os.Getenv("LOCALAPPDATA"); local != "" {
			candidates = append(candidates,
				filepath.Join(local, "Mercury", "Editor", exeName),
			)
		}
	default:
		if home, err := os.UserHomeDir(); err == nil && home != "" {
			candidates = append(candidates,
				filepath.Join(home, ".local", "share", "mercury", "editor", exeName),
			)
		}
	}

	for _, c := range candidates {
		if regularExecutableExists(c) {
			return c, nil
		}
	}
	if p, err := exec.LookPath(exeName); err == nil {
		return p, nil
	}
	if p, err := exec.LookPath("mercury-editor"); err == nil {
		return p, nil
	}
	return "", fmt.Errorf("could not locate %s (build the editor or pass --editor-bin / set MERCURY_EDITOR_BIN)", exeName)
}

func launchEditorProcess(app *App, projectArg string, opts editorLaunchOpts) error {
	bin, err := findEditorBinary(opts.editorBin)
	if err != nil {
		return err
	}
	var launchArgs []string
	if projectArg != "" {
		launchArgs = append(launchArgs, projectArg)
	}
	if opts.mapPath != "" {
		launchArgs = append(launchArgs, "--map", opts.mapPath)
	}

	c := exec.Command(bin, launchArgs...)
	if opts.detach {
		devNull, _ := os.OpenFile(os.DevNull, os.O_RDWR, 0)
		if devNull != nil {
			defer devNull.Close()
			c.Stdin = devNull
			c.Stdout = devNull
			c.Stderr = devNull
		}
		if err := c.Start(); err != nil {
			return fmt.Errorf("launch %s: %w", bin, err)
		}
		pid := c.Process.Pid
		_ = c.Process.Release()
		if app.JSON {
			return app.writeJSON(map[string]any{
				"pid":     pid,
				"binary":  bin,
				"project": projectArg,
				"map":     opts.mapPath,
			})
		}
		fmt.Fprintf(app.Stdout, "Launched Mercury Editor (PID %d)\n", pid)
		return nil
	}

	c.Stdin = app.Stdin
	c.Stdout = app.Stdout
	c.Stderr = app.Stderr
	if err := c.Run(); err != nil {
		return fmt.Errorf("editor exited with error: %w", err)
	}
	return nil
}

func newEditorCmd(app *App) *cobra.Command {
	var rootLaunchOpts editorLaunchOpts
	var openLaunchOpts editorLaunchOpts

	cmd := &cobra.Command{
		Use:   "editor [project.mproj]",
		Short: "Launch Mercury Editor or control a running editor instance via gRPC",
		Long: `Launch Mercury Editor or control a running editor instance over gRPC.

With no subcommand, launches Mercury Editor (optionally opening a .mproj and
--map). Subcommands inspect and edit a running editor instance.`,
		Args: cobra.MaximumNArgs(1),
		RunE: func(c *cobra.Command, args []string) error {
			projectArg := ""
			if len(args) == 1 {
				arg := args[0]
				if !strings.HasSuffix(arg, ".mproj") && !pathExists(arg) {
					return fmt.Errorf("unknown command %q for %q\nRun '%s --help' for usage.", arg, c.CommandPath(), c.CommandPath())
				}
				projectArg = arg
			}
			return launchEditorProcess(app, projectArg, rootLaunchOpts)
		},
	}

	pf := cmd.PersistentFlags()
	pf.StringVar(&app.Project, "project", "", "Target running editor by project name or root path")
	pf.IntVar(&app.PID, "pid", 0, "Target running editor by process ID")
	pf.StringVar(&app.Endpoint, "endpoint", "", "Connect directly to an editor gRPC endpoint (e.g. http://127.0.0.1:54321)")
	pf.StringVar(&app.Token, "token", "", "Bearer token when using --endpoint (or set MERCURY_TOKEN)")
	pf.StringVar(&app.Client, "client", "", "Client identity label reported to the editor (or set MERCURY_CLIENT)")
	pf.DurationVar(&app.Timeout, "timeout", 0, "Override the per-tool gRPC call deadline (e.g. 60s)")
	pf.BoolVar(&app.Background, "background", false, "Run long-running calls as a background job and return its job ID immediately")

	bindEditorLaunchFlags(cmd, &rootLaunchOpts)

	openCmd := &cobra.Command{
		Use:     "open [project.mproj]",
		Aliases: []string{"launch"},
		Short:   "Launch the Mercury Editor application (optionally opening a project)",
		Args:    cobra.MaximumNArgs(1),
		RunE: func(_ *cobra.Command, args []string) error {
			projectArg := ""
			if len(args) == 1 {
				projectArg = args[0]
			}
			return launchEditorProcess(app, projectArg, openLaunchOpts)
		},
	}
	bindEditorLaunchFlags(openCmd, &openLaunchOpts)

	cmd.AddCommand(
		openCmd,
		newEditorsCmd(app),
		newPingCmd(app),
		newInfoCmd(app),
		newToolsCmd(app),
		newCallCmd(app),
		newBatchCmd(app),
		newJobsCmd(app),
		newCheckpointCmd(app),
		newStateCmd(app),
		newSchemaCmd(app),
		newConsoleCmd(app),
		newSceneCmd(app),
		newPrefabCmd(app),
		newUICmd(app),
		newAnimatorCmd(app),
		newSpatialCmd(app),
		newCaptureCmd(app),
		newAssetsCmd(app),
		newValidateCmd(app),
		newBuildCmd(app),
		newScriptCmd(app),
		newInputCmd(app),
		newMapCmd(app),
		newSettingsCmd(app),
		newPlayCmd(app),
		newLightProbesCmd(app),
		newPanelCmd(app),
		newProfileCmd(app),
		newCrashesCmd(app),
		newPackageCmd(app),
		newGuidesCmd(app),
		newAPICmd(app),
		newResourcesCmd(app),
		newProjectCmd(app),
	)

	return cmd
}
