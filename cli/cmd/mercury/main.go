// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package main

import (
	"context"
	"errors"
	"fmt"
	"os"
	"os/signal"
	"strings"
	"syscall"

	"git.smadhur.dev/mercury/cli/internal/cli"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
)

func main() {
	os.Exit(run())
}

func isTruthyFlagArg(arg, name string) bool {
	if arg == name {
		return true
	}
	prefix := name + "="
	if !strings.HasPrefix(arg, prefix) {
		return false
	}
	switch strings.ToLower(strings.TrimSpace(arg[len(prefix):])) {
	case "1", "t", "true", "yes", "on":
		return true
	default:
		return false
	}
}

func shouldPromptTelemetry(args []string) bool {
	if len(args) == 0 {
		return false
	}
	for _, a := range args {
		switch a {
		case "-h", "--help", "help", "telemetry", "feedback", "mcp", "completion", "__complete", "__completeNoDesc", "version":
			return false
		}
		if isTruthyFlagArg(a, "--json") ||
			isTruthyFlagArg(a, "--non-interactive") ||
			isTruthyFlagArg(a, "--quiet") ||
			isTruthyFlagArg(a, "-q") {
			return false
		}
	}
	return true
}

func run() int {
	consent := telemetry.EnsureConsentInteractive("", os.Stdin, os.Stdout, os.Stderr, shouldPromptTelemetry(os.Args[1:]))
	_, _ = telemetry.Init(telemetry.Options{
		Preferences:       consent.EffectivePreferences(),
		PreferencesLoaded: true,
		ConsentLoaded:     true,
	})
	defer telemetry.Flush(telemetry.DefaultFlushTimeout)

	defer func() {
		if r := recover(); r != nil {
			telemetry.RecordSessionOutcome("panic")
			telemetry.Recover(r)
			panic(r)
		}
	}()

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	var finishTx func(error)
	var app *cli.App
	app = &cli.App{
		OnCommandStart: func(commandPath string) {
			telemetry.SetCommand(commandPath)
			_, finishTx = telemetry.StartCommandTransaction(ctx, commandPath)
			telemetry.RecordCommandUsage(commandPath, app.JSON, app.Interactive)
		},
	}
	cmd := cli.NewRootCmd(app)
	executedCmd, err := cmd.ExecuteContextC(ctx)
	if finishTx != nil {
		finishTx(err)
	}
	if err != nil {
		tags := map[string]string{
			"error_kind": "cli_error",
		}
		if executedCmd != nil {
			tags["command"] = executedCmd.CommandPath()
		}

		var toolErr *cli.ToolError
		if errors.As(err, &toolErr) {
			tags["error_kind"] = "tool_error"
			if !toolErr.AlreadyJSON {
				fmt.Fprintln(os.Stderr, "error:", toolErr.Error())
			}
		} else {
			fmt.Fprintln(os.Stderr, "error:", err)
		}

		if !cli.IsUsageError(err) {
			telemetry.RecordSessionOutcome("error")
			telemetry.CaptureError(err, tags)
		} else {
			telemetry.RecordSessionOutcome("ok")
		}
		return 1
	}
	telemetry.RecordSessionOutcome("ok")
	return 0
}
