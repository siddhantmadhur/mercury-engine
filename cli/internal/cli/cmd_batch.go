// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"

	"github.com/spf13/cobra"
)

func newBatchCmd(app *App) *cobra.Command {
	var outDir string
	cmd := &cobra.Command{
		Use:   "batch <json | @file | ->",
		Short: "Run a multi-step RPC tool pipeline with $from value substitution",
		Long: `Run an ordered pipeline of editor RPC tools in a single call.

Pass inline JSON, @path/to/batch.json, or - to read from stdin:
  {"steps":[
    {"id":"a","tool":"apply_scene_operations","args":{"operations":[{"op":"create","name":"Crate"}]}},
    {"tool":"capture_viewport","args":{"highlight":[{"uid":{"$from":"a.result.nodes.0.uid"}}]}}
  ]}`,
		Args: cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			rawInput, err := readJSONInput(args[0], "", app.Stdin)
			if err != nil {
				return err
			}
			resp, err := app.invokeToolWithBackground(cmd.Context(), "batch", rawInput, app.Background)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			for i, img := range resp.GetImages() {
				if outDir != "" {
					if err := os.MkdirAll(outDir, 0o755); err != nil {
						return err
					}
					p := filepath.Join(outDir, safePNGName(img.GetLabel(), fmt.Sprintf("batch_image_%d", i)))
					if err := os.WriteFile(p, img.GetData(), 0o644); err != nil {
						return err
					}
					if !app.JSON {
						fmt.Fprintf(app.Stderr, "Saved image: %s (%d bytes)\n", p, len(img.GetData()))
					}
				}
			}
			if app.JSON {
				return app.writeRawJSON(resp.GetResultJson())
			}
			var res struct {
				Steps []struct {
					ID   string `json:"id"`
					Tool string `json:"tool"`
					OK   bool   `json:"ok"`
				} `json:"steps"`
				ImageCount int `json:"image_count"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &res)
			fmt.Fprintf(app.Stdout, "Batch succeeded (%d steps, %d images)\n", len(res.Steps), res.ImageCount)
			for i, st := range res.Steps {
				label := st.Tool
				if st.ID != "" {
					label = st.ID + " (" + st.Tool + ")"
				}
				fmt.Fprintf(app.Stdout, "  [%d] %s: ok=%v\n", i, label, st.OK)
			}
			return nil
		},
	}
	cmd.Flags().StringVar(&outDir, "output-dir", "", "Directory to write any captured PNG images into")
	return cmd
}
