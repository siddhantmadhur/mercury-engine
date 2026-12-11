// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package main

import (
	"errors"
	"fmt"
	"os"

	"git.smadhur.dev/mercury/cli/internal/cli"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
)

func main() {
	os.Exit(run())
}

func shouldPromptTelemetry(args []string) bool {
	for _, a := range args {
		switch a {
		case "--json", "--non-interactive", "-h", "--help", "help", "telemetry", "__complete", "__completeNoDesc":
			return false
		}
	}
	return true
}

func run() int {
	consent := telemetry.EnsureConsentInteractive("", os.Stdin, os.Stderr, shouldPromptTelemetry(os.Args[1:]))
	_, _ = telemetry.Init(telemetry.Options{
		ConsentGiven: consent.Enabled,
	})
	defer telemetry.Flush(telemetry.DefaultFlushTimeout)

	defer func() {
		if r := recover(); r != nil {
			telemetry.Recover(r)
			panic(r)
		}
	}()

	app := &cli.App{
		OnCommandStart: telemetry.SetCommand,
	}
	cmd := cli.NewRootCmd(app)
	executedCmd, err := cmd.ExecuteC()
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
			telemetry.CaptureError(err, tags)
		}
		return 1
	}
	return 0
}
