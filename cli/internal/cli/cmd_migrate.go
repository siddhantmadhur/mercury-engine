// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"

	"git.smadhur.dev/mercury/cli/internal/projectmigrate"
	"github.com/spf13/cobra"
)

func newMigrateCmd(app *App) *cobra.Command {
	var (
		dryRun        bool
		backup        bool
		backupDir     string
		noCpp         bool
		targetVersion int
	)

	cmd := &cobra.Command{
		Use:   "migrate [project-dir-or-mproj]",
		Short: "Migrate a Mercury game project to the latest folder layout",
		Long: `Upgrade a Mercury game project's folder structure across layout versions
(e.g. v1 legacy lowercase folders -> v2 Source/, Extensions/, Content/, Tests/).

Updates folder names, res:// paths across project/map/asset/UI files, and
C++ res:// string literals and generated #includes, then bumps layout_version
in <name>.mproj.

Examples:
  mercury migrate ./my_game --dry-run
  mercury migrate ./my_game --backup
  mercury migrate ./my_game --no-cpp`,
		Args: cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			projectPath := "."
			if len(args) == 1 {
				projectPath = args[0]
			}
			opts := projectmigrate.Options{
				TargetVersion:     targetVersion,
				RewriteCppSources: !noCpp,
				CreateBackup:      backup || backupDir != "",
				BackupDir:         backupDir,
			}
			if cmd.Flags().Changed("target-version") && targetVersion <= 0 {
				return fmt.Errorf("unsupported target layout version %d", targetVersion)
			}

			if dryRun {
				plan, err := projectmigrate.PlanProject(projectPath, opts)
				if err != nil {
					return err
				}
				if app.JSON {
					if writeErr := app.writeJSON(plan); writeErr != nil {
						return writeErr
					}
					if len(plan.Conflicts) > 0 {
						return fmt.Errorf("migration blocked by %d conflict(s)", len(plan.Conflicts))
					}
					return nil
				}
				if plan.AlreadyUpToDate() {
					fmt.Fprintf(app.Stdout, "Project is already on layout v%d (%s).\n", plan.FromVersion, plan.MprojFile)
					return nil
				}
				fmt.Fprintf(app.Stdout, "Migration plan for %s (v%d -> v%d):\n", plan.MprojFile, plan.FromVersion, plan.ToVersion)
				for _, step := range plan.Steps {
					fmt.Fprintf(app.Stdout, "  Step: %s\n", step)
				}
				if len(plan.FolderMoves) > 0 {
					fmt.Fprintf(app.Stdout, "\nFolders to move (%d):\n", len(plan.FolderMoves))
					for _, m := range plan.FolderMoves {
						fmt.Fprintf(app.Stdout, "  %s -> %s\n", m.FromRel, m.ToRel)
					}
				}
				if len(plan.FileRewrites) > 0 {
					fmt.Fprintf(app.Stdout, "\nFiles to update (%d):\n", len(plan.FileRewrites))
					for _, f := range plan.FileRewrites {
						fmt.Fprintf(app.Stdout, "  %s (%d change(s))\n", f.PathAfter, f.ReplacementCount)
					}
				}
				if len(plan.Warnings) > 0 {
					fmt.Fprintf(app.Stdout, "\nWarnings (%d):\n", len(plan.Warnings))
					for _, w := range plan.Warnings {
						fmt.Fprintf(app.Stdout, "  ! %s\n", w)
					}
				}
				if len(plan.Conflicts) > 0 {
					fmt.Fprintf(app.Stdout, "\nConflicts (%d):\n", len(plan.Conflicts))
					for _, c := range plan.Conflicts {
						fmt.Fprintf(app.Stdout, "  x %s\n", c)
					}
					return fmt.Errorf("migration blocked by %d conflict(s)", len(plan.Conflicts))
				}
				return nil
			}

			res, err := projectmigrate.ApplyProject(projectPath, opts)
			if app.JSON {
				if writeErr := app.writeJSON(res); writeErr != nil {
					return writeErr
				}
				return err
			}
			if err != nil {
				return err
			}
			if res.FromVersion == res.ToVersion {
				fmt.Fprintf(app.Stdout, "Project is already on layout v%d (%s).\n", res.FromVersion, res.MprojFile)
				return nil
			}
			fmt.Fprintf(app.Stdout, "Migrated %s from layout v%d to v%d (%d folders moved, %d files updated, %d references rewritten).\n",
				res.MprojFile, res.FromVersion, res.ToVersion, res.FoldersMoved, res.FilesRewritten, res.ReferencesUpdated)
			if res.BackupPath != "" {
				fmt.Fprintf(app.Stdout, "Backup saved to: %s\n", res.BackupPath)
			}
			for _, w := range res.Warnings {
				fmt.Fprintf(app.Stdout, "Warning: %s\n", w)
			}
			return nil
		},
	}

	f := cmd.Flags()
	f.BoolVar(&dryRun, "dry-run", false, "Preview folder moves, file rewrites, and conflicts without modifying files")
	f.BoolVar(&backup, "backup", false, "Create a backup under .mercury/backups/ before migrating")
	f.StringVar(&backupDir, "backup-dir", "", "Custom directory path for the pre-migration backup (implies --backup)")
	f.BoolVar(&noCpp, "no-cpp", false, "Do not rewrite C++ source files (report C++ references as warnings instead)")
	f.IntVar(&targetVersion, "target-version", projectmigrate.LatestLayoutVersion, "Target layout version to migrate to")
	return cmd
}
