// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"os"
	"path/filepath"
	"time"

	"git.smadhur.dev/mercury/cli/internal/gametest"
	"git.smadhur.dev/mercury/cli/internal/projectbuild"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"github.com/spf13/cobra"
)

func detectNativeCppProject(projectPath string) bool {
	mprojPath, err := projectbuild.ResolveProjectFile(projectPath)
	if err != nil {
		return false
	}
	cfg, err := projectbuild.ParseProjectFile(mprojPath)
	if err != nil {
		return false
	}
	if cfg.Target != "" {
		return true
	}
	if st, err := os.Stat(filepath.Join(cfg.Root, "CMakeLists.txt")); err == nil && !st.IsDir() {
		return true
	}
	return false
}

func newTestCmd(app *App) *cobra.Command {
	var (
		filter     string
		junitPath  string
		config     string
		executable string
		sdkDir     string
		jobs       int
		timeout    time.Duration
	)

	cmd := &cobra.Command{
		Use:   "test [project]",
		Short: "Run saved .mtest gameplay tests headlessly without the editor",
		Long: `Discover and run saved *.mtest files under Tests/ (or tests/) in a Mercury
project, building the game executable if needed, executing headlessly with
MERCURY_INPUT_SCRIPT, evaluating assertions, and optionally writing JUnit XML.

Exits non-zero if any test or assertion fails.`,
		Args: cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			projectPath := "."
			if len(args) == 1 {
				projectPath = args[0]
			}
			nativeCpp := detectNativeCppProject(projectPath)
			report, err := gametest.Run(cmd.Context(), gametest.RunOptions{
				ProjectPath: projectPath,
				Filter:      filter,
				Config:      config,
				Executable:  executable,
				SDKDir:      sdkDir,
				Jobs:        jobs,
				Timeout:     timeout,
				JUnitPath:   junitPath,
				Stdout:      app.Stdout,
				Stderr:      app.Stderr,
			})
			if err != nil {
				outcome := "failed"
				if telemetry.ShouldIgnoreError(err) {
					outcome = "cancelled"
				} else {
					telemetry.LogError(cmd.Context(), "cmake", fmt.Sprintf("mercury test failed: %v", err), map[string]string{
						"stage": "test",
					})
				}
				telemetry.RecordTestRun(cmd.Context(), outcome, nativeCpp)
				return err
			}
			if report.Passed {
				telemetry.RecordTestRun(cmd.Context(), "ok", nativeCpp)
			} else {
				telemetry.RecordTestRun(cmd.Context(), "failed", nativeCpp)
			}
			if app.JSON {
				if err := app.writeJSON(report); err != nil {
					return err
				}
				if !report.Passed {
					return &ToolError{
						Message:     fmt.Sprintf("%d of %d gameplay tests failed", report.Failed, report.Total),
						AlreadyJSON: true,
					}
				}
				return nil
			}

			for _, tc := range report.Tests {
				status := "PASS"
				if !tc.Passed {
					status = "FAIL"
				}
				fmt.Fprintf(app.Stdout, "[%s] %s (%s, %d assertions, %.2fs)\n",
					status, tc.Name, tc.File, tc.TotalAssertions, tc.DurationSecs)
				if !tc.Passed {
					if tc.Error != "" {
						fmt.Fprintf(app.Stdout, "  error: %s\n", tc.Error)
					}
					for _, a := range tc.Assertions {
						if !a.Passed {
							fmt.Fprintf(app.Stdout, "  FAIL frame %d %s.%s.%s %s %v (actual=%v) %s\n",
								a.AtFrame, a.Node, a.Component, a.Field, a.Op, a.Expected, a.Actual, a.Reason)
						}
					}
				}
			}
			fmt.Fprintf(app.Stdout, "\n%d/%d passed in %.2fs\n",
				report.PassedCount, report.Total, report.DurationSecs)
			if junitPath != "" {
				fmt.Fprintf(app.Stdout, "Wrote JUnit XML: %s\n", junitPath)
			}
			if !report.Passed {
				return fmt.Errorf("%d of %d gameplay tests failed", report.Failed, report.Total)
			}
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVar(&filter, "filter", "", "Only run .mtest files matching this substring or glob")
	f.StringVar(&junitPath, "junit", "", "Write a JUnit XML test report to this path")
	f.StringVar(&config, "config", "debug", "Build configuration when compiling C++ projects (debug or release)")
	f.StringVar(&executable, "executable", "", "Use a pre-built game executable instead of compiling")
	f.StringVar(&sdkDir, "sdk", "", "Override Mercury SDK directory when building")
	f.IntVarP(&jobs, "jobs", "j", 0, "Parallel build jobs")
	f.DurationVar(&timeout, "timeout", 180*time.Second, "Per-test headless execution timeout")
	return cmd
}
