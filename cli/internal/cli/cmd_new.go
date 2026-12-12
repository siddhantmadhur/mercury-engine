// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"

	"git.smadhur.dev/mercury/cli/internal/projectnew"
	"github.com/spf13/cobra"
)

func newNewCmd(app *App) *cobra.Command {
	var (
		dir   string
		use2D bool
		use3D bool
	)

	cmd := &cobra.Command{
		Use:   "new <name>",
		Short: "Create a new Mercury Engine game project",
		Long: `Scaffold a new layout-v2 Mercury Engine project (<dir>/<name>/) with
<target>.mproj, Source/, Extensions/, Content/Maps/main.mmap,
Content/Materials/default.masset, .gitignore, and .mercury/cmake/CMakeLists.txt.

Examples:
  mercury new ArchiveAtelier
  mercury new Platformer --2d --dir ~/Games`,
		Args: cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			if use2D && use3D {
				return &UsageError{Err: fmt.Errorf("cannot pass both --2d and --3d")}
			}
			is3D := true
			if use2D {
				is3D = false
			}
			res, err := projectnew.Create(projectnew.Options{
				Name: args[0],
				Dir:  dir,
				Is3D: is3D,
			})
			if err != nil {
				if app.JSON {
					_ = app.writeJSON(struct {
						OK    bool   `json:"ok"`
						Error string `json:"error"`
					}{
						OK:    false,
						Error: err.Error(),
					})
					return &ToolError{Message: err.Error(), AlreadyJSON: true, Err: err}
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(res)
			}
			fmt.Fprintf(app.Stdout, "Created %s (%s, target %s) at %s\n", res.Name, res.Mode, res.Target, res.Root)
			fmt.Fprintf(app.Stdout, "  Project: %s\n", res.Project)
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVar(&dir, "dir", ".", "Parent directory in which to create the project folder")
	f.BoolVar(&use2D, "2d", false, "Initialize the starting map with the 2D camera template")
	f.BoolVar(&use3D, "3d", false, "Initialize the starting map with the 3D scene template (default)")
	return cmd
}
