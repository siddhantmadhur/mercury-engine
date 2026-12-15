// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/examplesindex"
	"github.com/spf13/cobra"
)

func newExamplesCmd(app *App) *cobra.Command {
	var indexPath string
	cmd := &cobra.Command{
		Use:   "examples",
		Short: "Search and view Mercury example code & asset snippets offline",
		Long: `Search indexed C++ scripts, input maps, assets, and project configs from
Mercury's official example projects completely offline (no running editor needed).`,
	}
	cmd.PersistentFlags().StringVar(&indexPath, "index", "", "Explicit path to examples-index.json")

	cmd.AddCommand(
		newExamplesSearchCmd(app, &indexPath),
		newExamplesShowCmd(app, &indexPath),
	)
	return cmd
}

func newExamplesSearchCmd(app *App, indexPath *string) *cobra.Command {
	var limit int
	cmd := &cobra.Command{
		Use:   "search <query>",
		Short: "Search example snippets by keyword, class, or API",
		Args:  cobra.MinimumNArgs(1),
		RunE: func(_ *cobra.Command, args []string) error {
			query := strings.Join(args, " ")
			idx, src, err := examplesindex.ResolveAndLoad(*indexPath)
			if err != nil {
				return err
			}
			hits := idx.Search(query, limit)
			if app.JSON {
				type hitOut struct {
					ID        string   `json:"id"`
					Example   string   `json:"example"`
					File      string   `json:"file"`
					Kind      string   `json:"kind"`
					Title     string   `json:"title"`
					Tags      []string `json:"tags"`
					StartLine int      `json:"start_line"`
					EndLine   int      `json:"end_line"`
					Score     int      `json:"score"`
					URI       string   `json:"uri"`
				}
				items := make([]hitOut, 0, len(hits))
				for _, h := range hits {
					items = append(items, hitOut{
						ID:        h.Snippet.ID,
						Example:   h.Snippet.Example,
						File:      h.Snippet.File,
						Kind:      h.Snippet.Kind,
						Title:     h.Snippet.Title,
						Tags:      h.Snippet.Tags,
						StartLine: h.Snippet.StartLine,
						EndLine:   h.Snippet.EndLine,
						Score:     h.Score,
						URI:       "mercury://examples/" + h.Snippet.ID,
					})
				}
				return app.writeJSON(map[string]any{
					"query":  query,
					"source": src,
					"count":  len(items),
					"hits":   items,
				})
			}
			if len(hits) == 0 {
				fmt.Fprintf(app.Stdout, "No example snippets matched %q.\n", query)
				return nil
			}
			for _, h := range hits {
				fmt.Fprintf(app.Stdout, "%s  [%s | %s:%d-%d] (score %d)\n",
					h.Snippet.ID, h.Snippet.Title, h.Snippet.File,
					h.Snippet.StartLine, h.Snippet.EndLine, h.Score)
			}
			fmt.Fprintf(app.Stdout, "\nRun 'mercury examples show <id>' to print a snippet.\n")
			return nil
		},
	}
	cmd.Flags().IntVar(&limit, "limit", 10, "Maximum number of matches to return")
	return cmd
}

func newExamplesShowCmd(app *App, indexPath *string) *cobra.Command {
	return &cobra.Command{
		Use:   "show <id>",
		Short: "Print an example snippet by ID",
		Args:  cobra.ExactArgs(1),
		RunE: func(_ *cobra.Command, args []string) error {
			idx, _, err := examplesindex.ResolveAndLoad(*indexPath)
			if err != nil {
				return err
			}
			sn, ok := idx.FindByID(args[0])
			if !ok {
				return fmt.Errorf("example snippet %q not found", args[0])
			}
			if app.JSON {
				return app.writeJSON(sn)
			}
			fmt.Fprintf(app.Stdout, "// %s (%s:%d-%d)\n%s\n",
				sn.ID, sn.File, sn.StartLine, sn.EndLine, sn.Content)
			return nil
		},
	}
}
