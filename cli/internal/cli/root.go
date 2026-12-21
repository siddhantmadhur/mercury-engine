// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package cli implements the Cobra command tree for the `mercury` CLI tool.
package cli

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"strings"
	"time"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"github.com/spf13/cobra"
)

// App holds global flags and I/O streams for a CLI invocation.
type App struct {
	JSON           bool
	Interactive    bool
	NonInteractive bool
	Project        string
	PID            int
	Endpoint       string
	Token          string
	Client         string
	Timeout        time.Duration
	Background     bool

	Stdout io.Writer
	Stderr io.Writer
	Stdin  io.Reader

	// Test hook to override instance discovery directory.
	InstancesDir string

	// OnCommandStart is invoked before a resolved Cobra command runs, with the
	// command path (e.g. "mercury editor ping") for error telemetry context.
	OnCommandStart func(commandPath string)

	// OnCommandStartContext is like OnCommandStart but receives the command's
	// context and may return a derived context (e.g. carrying a Sentry
	// transaction) that is installed on the executing Cobra command.
	OnCommandStartContext func(ctx context.Context, commandPath string) context.Context
}

// ToolError is returned when an editor RPC tool returns ok=false, allowing
// callers to avoid double-printing when JSON was already emitted.
type ToolError struct {
	Message     string
	Suggestion  string
	AlreadyJSON bool
	Err         error
}

func (e *ToolError) Error() string {
	if e.Suggestion != "" {
		return fmt.Sprintf("%s (did you mean %q?)", e.Message, e.Suggestion)
	}
	return e.Message
}

func (e *ToolError) Unwrap() error { return e.Err }

// UsageError wraps CLI flag/argument usage errors so telemetry filters out
// user typos instead of reporting them as bugs.
type UsageError struct {
	Err error
}

func (e *UsageError) Error() string {
	if e.Err == nil {
		return ""
	}
	return e.Err.Error()
}

func (e *UsageError) Unwrap() error { return e.Err }

// IsUsageError reports whether err is a CLI syntax/flag/argument usage error
// (e.g. unknown command, unknown flag, wrong arg count) rather than a runtime bug.
func IsUsageError(err error) bool {
	if err == nil {
		return false
	}
	var usageErr *UsageError
	if errors.As(err, &usageErr) {
		return true
	}
	msg := err.Error()
	for _, prefix := range []string{
		"unknown command ",
		"unknown flag: ",
		"unknown shorthand flag: ",
		"flag needs an argument: ",
		"required flag(s) ",
		"accepts ",
		"requires at least ",
		"requires at most ",
		"if any flags in the group ",
		"at least one of the flags in the group ",
	} {
		if strings.HasPrefix(msg, prefix) {
			return true
		}
	}
	return false
}

// NewRootCmd constructs the root `mercury` Cobra command.
func NewRootCmd(app *App) *cobra.Command {
	if app == nil {
		app = &App{}
	}
	if app.Stdout == nil {
		app.Stdout = os.Stdout
	}
	if app.Stderr == nil {
		app.Stderr = os.Stderr
	}
	if app.Stdin == nil {
		app.Stdin = os.Stdin
	}

	root := &cobra.Command{
		Use:           "mercury",
		Short:         "Mercury Engine CLI: launch and control the editor via gRPC, manage SDKs, setup, and updates",
		SilenceUsage:  true,
		SilenceErrors: true,
		PersistentPreRun: func(cmd *cobra.Command, _ []string) {
			if app.OnCommandStart != nil {
				app.OnCommandStart(cmd.CommandPath())
			}
			if app.OnCommandStartContext != nil {
				if nextCtx := app.OnCommandStartContext(cmd.Context(), cmd.CommandPath()); nextCtx != nil {
					cmd.SetContext(nextCtx)
				}
			}
		},
	}
	root.SetOut(app.Stdout)
	root.SetErr(app.Stderr)
	root.SetIn(app.Stdin)
	root.SetFlagErrorFunc(func(_ *cobra.Command, err error) error {
		return &UsageError{Err: err}
	})

	pf := root.PersistentFlags()
	pf.BoolVar(&app.JSON, "json", app.JSON, "Output raw JSON instead of human-readable text")
	pf.BoolVarP(&app.Interactive, "interactive", "i", app.Interactive, "Prompt interactively for options not supplied via flags")
	pf.BoolVar(&app.NonInteractive, "non-interactive", app.NonInteractive, "Disable interactive prompts (useful in scripts and CI)")

	rootPkgCmd := newPackageCmd(app)
	rootPkgCmd.Flags().StringVar(&app.Project, "project", "", "Target running editor by project name or root path (or .mproj path with --packs)")
	rootPkgCmd.Flags().IntVar(&app.PID, "pid", 0, "Target running editor by process ID")
	rootPkgCmd.Flags().StringVar(&app.Endpoint, "endpoint", "", "Connect directly to an editor gRPC endpoint (e.g. http://127.0.0.1:54321)")
	rootPkgCmd.Flags().StringVar(&app.Token, "token", "", "Bearer token when using --endpoint (or set MERCURY_TOKEN)")
	rootPkgCmd.Flags().StringVar(&app.Client, "client", "", "Client identity label reported to the editor (or set MERCURY_CLIENT)")
	rootPkgCmd.Flags().DurationVar(&app.Timeout, "timeout", 0, "Override the per-tool gRPC call deadline (e.g. 60s)")
	rootPkgCmd.Flags().BoolVar(&app.Background, "background", false, "Run long-running editor calls as a background job and return its job ID")

	root.AddCommand(
		newNewCmd(app),
		newEditorCmd(app),
		newMCPCmd(app),
		newTestCmd(app),
		newExamplesCmd(app),
		newProjectBuildCmd(app),
		newBenchCmd(app),
		newFlamegraphCmd(app),
		newMigrateCmd(app),
		rootPkgCmd,
		newSetupCmd(app),
		newDoctorCmd(app),
		newSDKCmd(app),
		newSkillCmd(app),
		newUpdateCmd(app),
		newVersionsCmd(app),
		newVersionCmd(app),
		newTelemetryCmd(app),
		newFeedbackCmd(app),
	)

	return root
}

func (a *App) targetOpts() discovery.TargetOptions {
	return discovery.TargetOptions{
		Endpoint: a.Endpoint,
		Token:    a.Token,
		PID:      a.PID,
		Project:  a.Project,
	}
}
