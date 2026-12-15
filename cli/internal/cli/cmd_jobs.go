// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"github.com/spf13/cobra"
)

func newJobsCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "jobs",
		Short: "Inspect and wait for background editor RPC jobs",
	}

	listCmd := &cobra.Command{
		Use:     "list",
		Aliases: []string{"ls"},
		Short:   "List running and recently finished background jobs",
		Args:    cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				Jobs []struct {
					JobID     string `json:"job_id"`
					Tool      string `json:"tool"`
					Status    string `json:"status"`
					ElapsedMs int64  `json:"elapsed_ms"`
					OK        *bool  `json:"ok,omitempty"`
				} `json:"jobs"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "list_jobs", nil, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(res.Jobs) == 0 {
				fmt.Fprintln(app.Stdout, "No background jobs.")
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "JOB ID\tTOOL\tSTATUS\tELAPSED")
			for _, j := range res.Jobs {
				fmt.Fprintf(tw, "%s\t%s\t%s\t%dms\n", j.JobID, j.Tool, j.Status, j.ElapsedMs)
			}
			return tw.Flush()
		},
	}

	var getOutDir string
	getCmd := &cobra.Command{
		Use:   "get <job_id>",
		Short: "Show the current status and result of a background job without waiting",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			resp, err := app.invokeToolWithBackground(cmd.Context(), "get_job", map[string]any{"job_id": args[0]}, false)
			if err != nil {
				return err
			}
			return app.renderJobResult(resp, getOutDir, false)
		},
	}
	getCmd.Flags().StringVar(&getOutDir, "output-dir", "", "Directory to write any captured PNG images into")

	var waitMaxSecs float64
	var waitOutDir string
	waitCmd := &cobra.Command{
		Use:   "wait <job_id>",
		Short: "Wait for a background job to finish and print its result",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			req := map[string]any{
				"job_id":   args[0],
				"max_secs": waitMaxSecs,
			}
			resp, err := app.invokeToolWithBackground(cmd.Context(), "wait_job", req, false)
			if err != nil {
				return err
			}
			return app.renderJobResult(resp, waitOutDir, true)
		},
	}
	waitCmd.Flags().Float64Var(&waitMaxSecs, "max-secs", 50, "Maximum seconds to wait (0..600)")
	waitCmd.Flags().StringVar(&waitOutDir, "output-dir", "", "Directory to write any captured PNG images into")

	cmd.AddCommand(listCmd, getCmd, waitCmd)
	return cmd
}

func (a *App) renderJobResult(resp *rpcv1.InvokeToolResponse, outDir string, failOnJobError bool) error {
	for i, img := range resp.GetImages() {
		if outDir != "" {
			if err := os.MkdirAll(outDir, 0o755); err != nil {
				return err
			}
			p := filepath.Join(outDir, safePNGName(img.GetLabel(), fmt.Sprintf("image_%d", i)))
			if err := os.WriteFile(p, img.GetData(), 0o644); err != nil {
				return err
			}
			if !a.JSON {
				fmt.Fprintf(a.Stderr, "Saved image: %s (%d bytes)\n", p, len(img.GetData()))
			}
		}
	}

	var detail struct {
		JobID     string          `json:"job_id"`
		Tool      string          `json:"tool"`
		Status    string          `json:"status"`
		ElapsedMs int64           `json:"elapsed_ms"`
		OK        *bool           `json:"ok,omitempty"`
		Error     string          `json:"error,omitempty"`
		Result    json.RawMessage `json:"result,omitempty"`
	}
	_ = json.Unmarshal([]byte(resp.GetResultJson()), &detail)

	if a.JSON {
		if err := a.writeRawJSON(resp.GetResultJson()); err != nil {
			return err
		}
		if failOnJobError && detail.Status == "error" {
			msg := detail.Error
			if msg == "" {
				msg = fmt.Sprintf("job %s (%s) failed", detail.JobID, detail.Tool)
			}
			return &ToolError{Message: msg, AlreadyJSON: true}
		}
		return nil
	}

	fmt.Fprintf(a.Stdout, "Job %s (%s): %s (%dms)\n", detail.JobID, detail.Tool, detail.Status, detail.ElapsedMs)
	if len(detail.Result) > 0 {
		fmt.Fprintln(a.Stdout, prettyJSONString(string(detail.Result)))
	}
	if detail.Error != "" {
		fmt.Fprintf(a.Stderr, "Error: %s\n", detail.Error)
	}
	if failOnJobError && detail.Status == "error" {
		msg := detail.Error
		if msg == "" {
			msg = fmt.Sprintf("job %s (%s) failed", detail.JobID, detail.Tool)
		}
		return &ToolError{Message: msg}
	}
	return nil
}
