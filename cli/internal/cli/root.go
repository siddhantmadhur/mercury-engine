// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package cli implements the Cobra command tree for the `mercury` CLI tool.
package cli

import (
	"fmt"
	"io"
	"os"
	"time"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"github.com/spf13/cobra"
)

// App holds global flags and I/O streams for a CLI invocation.
type App struct {
	JSON     bool
	Project  string
	PID      int
	Endpoint string
	Token    string
	Timeout  time.Duration

	Stdout io.Writer
	Stderr io.Writer
	Stdin  io.Reader

	// Test hook to override instance discovery directory.
	InstancesDir string
}

// ToolError is returned when an editor RPC tool returns ok=false, allowing
// callers to avoid double-printing when JSON was already emitted.
type ToolError struct {
	Message     string
	Suggestion  string
	AlreadyJSON bool
}

func (e *ToolError) Error() string {
	if e.Suggestion != "" {
		return fmt.Sprintf("%s (did you mean %q?)", e.Message, e.Suggestion)
	}
	return e.Message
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
	}
	root.SetOut(app.Stdout)
	root.SetErr(app.Stderr)
	root.SetIn(app.Stdin)

	pf := root.PersistentFlags()
	pf.BoolVar(&app.JSON, "json", false, "Output raw JSON instead of human-readable text")

	root.AddCommand(
		newEditorCmd(app),
		newSetupCmd(app),
		newDoctorCmd(app),
		newSDKCmd(app),
		newUpdateCmd(app),
		newVersionCmd(app),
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
