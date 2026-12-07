// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package main

import (
	"errors"
	"fmt"
	"os"

	"git.smadhur.dev/mercury/cli/internal/cli"
)

func main() {
	app := &cli.App{}
	cmd := cli.NewRootCmd(app)
	if err := cmd.Execute(); err != nil {
		var toolErr *cli.ToolError
		if errors.As(err, &toolErr) {
			if !toolErr.AlreadyJSON {
				fmt.Fprintln(os.Stderr, "error:", toolErr.Error())
			}
		} else {
			fmt.Fprintln(os.Stderr, "error:", err)
		}
		os.Exit(1)
	}
}
