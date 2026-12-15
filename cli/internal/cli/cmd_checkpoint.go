// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"errors"
	"fmt"

	"github.com/spf13/cobra"
)

func newCheckpointCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "checkpoint",
		Short: "Create, list, or restore Git safety checkpoints for the open project",
	}

	var label string
	createCmd := &cobra.Command{
		Use:   "create",
		Short: "Snapshot the open Git project under refs/mercury/checkpoints/<n> without touching the working tree",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{"action": "create"}
			if label != "" {
				req["label"] = label
			}
			var res struct {
				Backend    string `json:"backend"`
				Checkpoint struct {
					Name    string `json:"name"`
					Ref     string `json:"ref"`
					Commit  string `json:"commit"`
					Date    string `json:"date"`
					Message string `json:"message"`
				} `json:"checkpoint"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_checkpoints", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			shortCommit := res.Checkpoint.Commit
			if len(shortCommit) > 8 {
				shortCommit = shortCommit[:8]
			}
			fmt.Fprintf(app.Stdout, "Created checkpoint #%s (%s) %s\n",
				res.Checkpoint.Name, shortCommit, res.Checkpoint.Ref)
			return nil
		},
	}
	createCmd.Flags().StringVarP(&label, "label", "m", "", "Optional checkpoint message/label")

	listCmd := &cobra.Command{
		Use:     "list",
		Aliases: []string{"ls"},
		Short:   "List existing Git checkpoints for the open project",
		Args:    cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				Backend     string `json:"backend"`
				Supported   bool   `json:"supported"`
				Checkpoints []struct {
					Name    string `json:"name"`
					Ref     string `json:"ref"`
					Commit  string `json:"commit"`
					Date    string `json:"date"`
					Message string `json:"message"`
				} `json:"checkpoints"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_checkpoints", map[string]any{"action": "list"}, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(res.Checkpoints) == 0 {
				fmt.Fprintln(app.Stdout, "No checkpoints.")
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "ID\tCOMMIT\tDATE\tMESSAGE")
			for _, cp := range res.Checkpoints {
				shortCommit := cp.Commit
				if len(shortCommit) > 8 {
					shortCommit = shortCommit[:8]
				}
				fmt.Fprintf(tw, "%s\t%s\t%s\t%s\n", cp.Name, shortCommit, cp.Date, cp.Message)
			}
			return tw.Flush()
		},
	}

	var yes bool
	restoreCmd := &cobra.Command{
		Use:   "restore <id-or-ref>",
		Short: "Restore project files from a Git checkpoint (requires confirmation or --yes)",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			ref := args[0]
			if !yes {
				if !app.canPrompt() {
					return errors.New("pass --yes to confirm restoring a checkpoint non-interactively")
				}
				confirmed, err := app.prompter().Confirm(
					fmt.Sprintf("Restore checkpoint %q? This overwrites modified project files.", ref),
					false,
				)
				if err != nil {
					return err
				}
				if !confirmed {
					fmt.Fprintln(app.Stdout, "Restore cancelled.")
					return nil
				}
			}
			var res struct {
				Restored    bool   `json:"restored"`
				Ref         string `json:"ref"`
				ReloadedMap bool   `json:"reloaded_map"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_checkpoints", map[string]any{
				"action":  "restore",
				"ref":     ref,
				"confirm": true,
			}, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Restored checkpoint %s\n", res.Ref)
			return nil
		},
	}
	restoreCmd.Flags().BoolVarP(&yes, "yes", "y", false, "Confirm overwriting working project files without prompting")

	cmd.AddCommand(createCmd, listCmd, restoreCmd)
	return cmd
}
