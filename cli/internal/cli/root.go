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
		Short:         "Mercury Engine CLI: control running editors via gRPC, manage SDKs, setup, and updates",
		SilenceUsage:  true,
		SilenceErrors: true,
	}
	root.SetOut(app.Stdout)
	root.SetErr(app.Stderr)
	root.SetIn(app.Stdin)

	pf := root.PersistentFlags()
	pf.BoolVar(&app.JSON, "json", false, "Output raw JSON instead of human-readable text")
	pf.StringVar(&app.Project, "project", "", "Target running editor by project name or root path")
	pf.IntVar(&app.PID, "pid", 0, "Target running editor by process ID")
	pf.StringVar(&app.Endpoint, "endpoint", "", "Connect directly to an editor gRPC endpoint (e.g. http://127.0.0.1:54321)")
	pf.StringVar(&app.Token, "token", "", "Bearer token when using --endpoint (or set MERCURY_TOKEN)")
	pf.DurationVar(&app.Timeout, "timeout", 0, "Override the per-tool gRPC call deadline (e.g. 60s)")

	root.AddCommand(
		newEditorsCmd(app),
		newPingCmd(app),
		newInfoCmd(app),
		newToolsCmd(app),
		newCallCmd(app),
		newStateCmd(app),
		newSchemaCmd(app),
		newConsoleCmd(app),
		newSceneCmd(app),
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
		newGuidesCmd(app),
		newAPICmd(app),
		newResourcesCmd(app),
		newProjectCmd(app),
		newExamplesCmd(app),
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
