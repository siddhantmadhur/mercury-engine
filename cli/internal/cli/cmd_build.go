// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"

	"git.smadhur.dev/mercury/cli/internal/projectbuild"
	"github.com/spf13/cobra"
)

func newProjectBuildCmd(app *App) *cobra.Command {
	var (
		config        string
		target        string
		systems       bool
		sdkDir        string
		configureOnly bool
		clean         bool
		jobs          int
		noPreBuild    bool
	)

	cmd := &cobra.Command{
		Use:   "build [project-dir-or-mproj]",
		Short: "Build a Mercury C++ game project from the command line",
		Long: `Generate the engine-managed CMakeLists.txt inside <project>/.mercury/cmake/
and build a Mercury C++ game project against the installed Mercury SDK.

Game projects do not require a CMakeLists.txt or CMakePresets.json in their
root folder; all build settings come from <name>.mproj and the active SDK.

Examples:
  mercury build
  mercury build ./examples/pong --config release
  mercury build ./my_game --systems
  mercury build ./my_game --configure-only`,
		Args: cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			projectPath := "."
			if len(args) == 1 {
				projectPath = args[0]
			}
			outStream := app.Stdout
			if app.JSON {
				// Keep stdout clean for structured JSON output.
				outStream = app.Stderr
			}
			res, err := projectbuild.Build(cmd.Context(), projectbuild.Options{
				ProjectPath:   projectPath,
				Config:        config,
				Target:        target,
				Systems:       systems,
				SDKDir:        sdkDir,
				ConfigureOnly: configureOnly,
				Clean:         clean,
				Jobs:          jobs,
				SkipPreBuild:  noPreBuild,
				Stdout:        outStream,
				Stderr:        app.Stderr,
			})
			if err != nil {
				if app.JSON {
					_ = app.writeJSON(struct {
						projectbuild.Result
						OK    bool   `json:"ok"`
						Error string `json:"error"`
					}{
						Result: res,
						OK:     false,
						Error:  err.Error(),
					})
					return &ToolError{Message: err.Error(), AlreadyJSON: true, Err: err}
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(res)
			}
			if res.Skipped && res.Message != "" {
				fmt.Fprintln(app.Stdout, res.Message)
			} else if res.Built && res.OutputPath != "" {
				fmt.Fprintf(app.Stdout, "Built %s (%s): %s\n", res.Target, res.Config, res.OutputPath)
			} else if res.Configured {
				fmt.Fprintf(app.Stdout, "Configured %s (%s) in %s\n", res.Target, res.Config, res.BuildDir)
			}
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVarP(&config, "config", "c", "debug", "Build configuration: debug or release")
	f.StringVarP(&target, "target", "t", "", "Override the CMake target to build (defaults to [build] target in .mproj)")
	f.BoolVar(&systems, "systems", false, "Build the project's editor systems module instead of the game executable")
	f.StringVar(&sdkDir, "sdk", "", "Path to Mercury SDK directory (or cmake/ directory containing MercuryConfig.cmake)")
	f.BoolVar(&configureOnly, "configure-only", false, "Generate .mercury/cmake/CMakeLists.txt and configure without compiling")
	f.BoolVar(&clean, "clean", false, "Remove .mercury/build/<config> before configuring")
	f.IntVarP(&jobs, "jobs", "j", 0, "Number of parallel build jobs (0 uses Ninja's default)")
	f.BoolVar(&noPreBuild, "no-pre-build", false, "Skip [build.props] pre_build_commands before building")
	return cmd
}
