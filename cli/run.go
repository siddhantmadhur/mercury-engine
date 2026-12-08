// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"errors"
	"fmt"
	"os"

	icli "mercury.smadhur.dev/mercury/cli/internal/cli"
)

// Main runs the Mercury CLI command tree and exits non-zero on error.
func Main() {
	app := &icli.App{}
	cmd := icli.NewRootCmd(app)
	if err := cmd.Execute(); err != nil {
		var toolErr *icli.ToolError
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
