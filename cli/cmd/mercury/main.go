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
		DID:               consent.DID,
	})
	defer telemetry.Flush(telemetry.DefaultFlushTimeout)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	txCtx := ctx
	var finishTx func(error)

	defer func() {
		if r := recover(); r != nil {
			telemetry.RecordSessionOutcome(txCtx, "panic")
			telemetry.Recover(r)
			panic(r)
		}
	}()

	var app *cli.App
	app = &cli.App{
		OnCommandStartContext: func(cmdCtx context.Context, commandPath string) context.Context {
			telemetry.SetCommand(commandPath)
			// Do not wrap the long-lived `mercury mcp` server process in a
			// cli.command latency transaction; mcpserver emits per-tool traces.
			if commandPath != "mercury mcp" {
				txCtx, finishTx = telemetry.StartCommandTransaction(cmdCtx, commandPath)
			} else {
				txCtx = cmdCtx
			}
			telemetry.RecordCommandUsage(txCtx, commandPath, app.JSON, app.Interactive)
			return txCtx
		},
	}
	cmd := cli.NewRootCmd(app)
	executedCmd, err := cmd.ExecuteContextC(txCtx)
	if err != nil {
		tags := map[string]string{
			"error_kind": "cli_error",
		}
		cmdPath := ""
		if executedCmd != nil {
			cmdPath = executedCmd.CommandPath()
			tags["command"] = cmdPath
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
			if !telemetry.ShouldIgnoreError(err) && isCMakeOrBuildFailure(cmdPath, err) {
				telemetry.LogError(txCtx, "cmake", fmt.Sprintf("%s failed: %v", cmdPath, err), map[string]string{
					"command": cmdPath,
				})
			}
			telemetry.RecordSessionOutcome(txCtx, "error")
			telemetry.CaptureErrorContext(txCtx, err, tags)
		} else {
			telemetry.RecordSessionOutcome(txCtx, "ok")
		}
		if finishTx != nil {
			finishTx(err)
		}
		return 1
	}
	telemetry.RecordSessionOutcome(txCtx, "ok")
	if finishTx != nil {
		finishTx(nil)
	}
	return 0
}

func isCMakeOrBuildFailure(commandPath string, err error) bool {
	if err == nil {
		return false
	}
	if commandPath == "mercury build" || commandPath == "mercury editor build" {
		return true
	}
	lower := strings.ToLower(err.Error())
	return strings.Contains(lower, "cmake")
}
