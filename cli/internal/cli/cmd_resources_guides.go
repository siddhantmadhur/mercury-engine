// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"github.com/spf13/cobra"
)

func newGuidesCmd(app *App) *cobra.Command {
	var writeDir string
	cmd := &cobra.Command{
		Use:   "guides [AGENTS.md|CLAUDE.md|GEMINI.md|cpp]...",
		Short: "Fetch generated Mercury agent/C++ guides from the running editor",
		RunE: func(cmd *cobra.Command, args []string) error {
			req := map[string]any{}
			if len(args) > 0 {
				req["files"] = args
			}
			var res struct {
				Files []struct {
					Name    string `json:"name"`
					Content string `json:"content"`
				} `json:"files"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "get_agent_guides", req, &res)
			if err != nil {
				return err
			}
			if writeDir != "" {
				if err := os.MkdirAll(writeDir, 0o755); err != nil {
					return err
				}
				for _, f := range res.Files {
					name := f.Name
					if !strings.HasSuffix(name, ".md") {
						name += ".md"
					}
					target := filepath.Join(writeDir, name)
					if err := os.WriteFile(target, []byte(f.Content), 0o644); err != nil {
						return err
					}
					if !app.JSON {
						fmt.Fprintf(app.Stdout, "Wrote %s\n", target)
					}
				}
				if app.JSON {
					return app.writeRawJSON(raw)
				}
				return nil
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			for i, f := range res.Files {
				if i > 0 {
					fmt.Fprintln(app.Stdout, "\n========================================")
				}
				fmt.Fprintf(app.Stdout, "=== %s ===\n%s\n", f.Name, f.Content)
			}
			return nil
		},
	}
	cmd.Flags().StringVar(&writeDir, "write", "", "Write fetched guide markdown files into this directory")
	return cmd
}

func newAPICmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "api",
		Short: "Search the Mercury SDK C++ API headers",
	}
	var limit uint32
	searchCmd := &cobra.Command{
		Use:   "search <query>",
		Short: "Search SDK public C++ headers for a symbol",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			var res struct {
				Query   string `json:"query"`
				Indexed int    `json:"indexed"`
				Results []struct {
					Name      string `json:"name"`
					Signature string `json:"signature"`
					Doc       string `json:"doc"`
					Header    string `json:"header"`
				} `json:"results"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "search_api", map[string]any{
				"query": args[0],
				"limit": limit,
			}, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(res.Results) == 0 {
				fmt.Fprintf(app.Stdout, "No matches for %q (%d indexed symbols).\n", res.Query, res.Indexed)
				return nil
			}
			for _, r := range res.Results {
				fmt.Fprintf(app.Stdout, "%s  (%s)\n  %s\n", r.Name, r.Header, r.Signature)
				if r.Doc != "" {
					fmt.Fprintf(app.Stdout, "  %s\n", r.Doc)
				}
			}
			return nil
		},
	}
	searchCmd.Flags().Uint32Var(&limit, "limit", 10, "Maximum results (1..100)")
	cmd.AddCommand(searchCmd)
	return cmd
}

func newResourcesCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "resources",
		Short: "List and read mercury:// editor resources",
	}

	cmd.AddCommand(&cobra.Command{
		Use:   "list",
		Short: "List available resources and URI templates",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			client, inst, cleanup, err := app.connect()
			if err != nil {
				return err
			}
			defer cleanup()

			ctx, cancel := app.authContext(cmd.Context(), inst, 15*time.Second)
			defer cancel()

			resp, err := client.ListResources(ctx, &rpcv1.ListResourcesRequest{})
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]any{
					"resources": resp.GetResources(),
					"templates": resp.GetTemplates(),
				})
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "URI\tMIME\tDESCRIPTION")
			for _, r := range resp.GetResources() {
				fmt.Fprintf(tw, "%s\t%s\t%s\n", r.GetUri(), r.GetMimeType(), r.GetDescription())
			}
			_ = tw.Flush()
			if len(resp.GetTemplates()) > 0 {
				fmt.Fprintln(app.Stdout, "\nTemplates:")
				tw2 := newTabWriter(app.Stdout)
				for _, t := range resp.GetTemplates() {
					fmt.Fprintf(tw2, "  %s\t%s\t%s\n", t.GetUriTemplate(), t.GetName(), t.GetMimeType())
				}
				_ = tw2.Flush()
			}
			return nil
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "read <uri>",
		Short: "Read a mercury:// resource URI",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			return readAndPrintResource(app, cmd, args[0])
		},
	})

	return cmd
}

func readAndPrintResource(app *App, cmd *cobra.Command, uri string) error {
	client, inst, cleanup, err := app.connect()
	if err != nil {
		return err
	}
	defer cleanup()

	ctx, cancel := app.authContext(cmd.Context(), inst, 15*time.Second)
	defer cancel()

	resp, err := client.ReadResource(ctx, &rpcv1.ReadResourceRequest{Uri: uri})
	if err != nil {
		return err
	}
	if app.JSON {
		return app.writeJSON(map[string]any{"contents": resp.GetContents()})
	}
	for _, c := range resp.GetContents() {
		if c.GetMimeType() == "application/json" {
			fmt.Fprintln(app.Stdout, prettyJSONString(c.GetText()))
		} else {
			fmt.Fprintln(app.Stdout, c.GetText())
		}
	}
	return nil
}

func newProjectCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "project",
		Short: "Inspect project-level resources",
	}
	cmd.AddCommand(&cobra.Command{
		Use:   "structure",
		Short: "Show the open project's files grouped by kind (mercury://project/structure)",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			return readAndPrintResource(app, cmd, "mercury://project/structure")
		},
	})
	return cmd
}

func newExamplesCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "examples [path]",
		Short: "List bundled SDK example projects or read a file inside one",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			uri := "mercury://examples"
			if len(args) == 1 {
				uri = "mercury://examples/" + strings.TrimPrefix(args[0], "/")
			}
			return readAndPrintResource(app, cmd, uri)
		},
	}
}
