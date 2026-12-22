// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"github.com/spf13/cobra"
)

func newEditorsCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:     "list",
		Aliases: []string{"ls", "editors"},
		Short:   "List all currently running Mercury Editor instances",
		Args:    cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			live, err := app.listInstances()
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(live)
			}
			if len(live) == 0 {
				fmt.Fprintln(app.Stdout, "No running Mercury Editor instances found.")
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "PID\tPROJECT\tMODE\tENDPOINT\tROOT")
			for _, inst := range live {
				proj := inst.ProjectName
				if proj == "" {
					proj = "(none)"
				}
				root := inst.ProjectRoot
				if root == "" {
					root = "-"
				}
				mode := "read-write"
				if inst.ReadOnly {
					mode = "read-only"
				}
				fmt.Fprintf(tw, "%d\t%s\t%s\t%s\t%s\n", inst.PID, proj, mode, inst.Endpoint, root)
			}
			return tw.Flush()
		},
	}
}

func newPingCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "ping",
		Short: "Check that the target Mercury Editor is reachable and responsive",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			client, inst, cleanup, err := app.connect()
			if err != nil {
				return err
			}
			defer cleanup()

			ctx, cancel := app.authContext(cmd.Context(), inst, toolTimeout("ping"))
			defer cancel()

			resp, err := client.Ping(ctx, &rpcv1.PingRequest{})
			if err != nil {
				if !telemetry.ShouldIgnoreError(err) {
					telemetry.LogError(cmd.Context(), "rpc", fmt.Sprintf("RPC Ping failed: %v", err), map[string]string{
						"method": "Ping",
					})
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]any{
					"pong":           resp.GetPong(),
					"editor_version": resp.GetEditorVersion(),
				})
			}
			fmt.Fprintf(app.Stdout, "pong (Mercury Editor %s)\n", resp.GetEditorVersion())
			return nil
		},
	}
}

func newInfoCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "info",
		Short: "Show RPC server info (version, endpoint, mode, PID, project, tool count)",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			client, inst, cleanup, err := app.connect()
			if err != nil {
				return err
			}
			defer cleanup()

			ctx, cancel := app.authContext(cmd.Context(), inst, 10*time.Second)
			defer cancel()

			resp, err := client.GetServerInfo(ctx, &rpcv1.GetServerInfoRequest{})
			if err != nil {
				if !telemetry.ShouldIgnoreError(err) {
					telemetry.LogError(cmd.Context(), "rpc", fmt.Sprintf("RPC GetServerInfo failed: %v", err), map[string]string{
						"method": "GetServerInfo",
					})
				}
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]any{
					"version":      resp.GetVersion(),
					"endpoint":     resp.GetEndpoint(),
					"read_only":    resp.GetReadOnly(),
					"tool_count":   resp.GetToolCount(),
					"pid":          resp.GetPid(),
					"project_name": resp.GetProjectName(),
					"project_root": resp.GetProjectRoot(),
				})
			}
			fmt.Fprintf(app.Stdout, "Version:      %s\n", resp.GetVersion())
			fmt.Fprintf(app.Stdout, "Endpoint:     %s\n", resp.GetEndpoint())
			fmt.Fprintf(app.Stdout, "PID:          %d\n", resp.GetPid())
			fmt.Fprintf(app.Stdout, "Read-Only:    %v\n", resp.GetReadOnly())
			fmt.Fprintf(app.Stdout, "Tool Count:   %d\n", resp.GetToolCount())
			if resp.GetProjectName() != "" {
				fmt.Fprintf(app.Stdout, "Project:      %s (%s)\n", resp.GetProjectName(), resp.GetProjectRoot())
			}
			return nil
		},
	}
}

func newToolsCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "tools [name]",
		Short: "List available editor RPC tools or inspect one tool's schema",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			client, inst, cleanup, err := app.connect()
			if err != nil {
				return err
			}
			defer cleanup()

			ctx, cancel := app.authContext(cmd.Context(), inst, 10*time.Second)
			defer cancel()

			resp, err := client.ListTools(ctx, &rpcv1.ListToolsRequest{})
			if err != nil {
				if !telemetry.ShouldIgnoreError(err) {
					telemetry.LogError(cmd.Context(), "rpc", fmt.Sprintf("RPC ListTools failed: %v", err), map[string]string{
						"method": "ListTools",
					})
				}
				return err
			}

			if len(args) == 1 {
				wanted := args[0]
				for _, t := range resp.GetTools() {
					if t.GetName() == wanted {
						if app.JSON {
							var schema any
							_ = json.Unmarshal([]byte(t.GetInputSchemaJson()), &schema)
							return app.writeJSON(map[string]any{
								"name":         t.GetName(),
								"mode":         t.GetMode(),
								"timeout_secs": t.GetTimeoutSecs(),
								"description":  t.GetDescription(),
								"input_schema": schema,
							})
						}
						fmt.Fprintf(app.Stdout, "Tool:        %s\n", t.GetName())
						fmt.Fprintf(app.Stdout, "Mode:        %s\n", t.GetMode())
						fmt.Fprintf(app.Stdout, "Timeout:     %ds\n", t.GetTimeoutSecs())
						fmt.Fprintf(app.Stdout, "Description: %s\n", t.GetDescription())
						fmt.Fprintf(app.Stdout, "Schema:\n%s\n", prettyJSONString(t.GetInputSchemaJson()))
						return nil
					}
				}
				return fmt.Errorf("unknown tool %q", wanted)
			}

			if app.JSON {
				type toolJSON struct {
					Name        string `json:"name"`
					Mode        string `json:"mode"`
					TimeoutSecs uint32 `json:"timeout_secs"`
					Description string `json:"description"`
					InputSchema any    `json:"input_schema"`
				}
				list := make([]toolJSON, 0, len(resp.GetTools()))
				for _, t := range resp.GetTools() {
					var s any
					_ = json.Unmarshal([]byte(t.GetInputSchemaJson()), &s)
					list = append(list, toolJSON{
						Name:        t.GetName(),
						Mode:        t.GetMode(),
						TimeoutSecs: t.GetTimeoutSecs(),
						Description: t.GetDescription(),
						InputSchema: s,
					})
				}
				return app.writeJSON(map[string]any{"tools": list})
			}

			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "NAME\tMODE\tTIMEOUT\tDESCRIPTION")
			for _, t := range resp.GetTools() {
				desc := truncateRunes(t.GetDescription(), 72)
				fmt.Fprintf(tw, "%s\t%s\t%ds\t%s\n", t.GetName(), t.GetMode(), t.GetTimeoutSecs(), desc)
			}
			return tw.Flush()
		},
	}
}

func newCallCmd(app *App) *cobra.Command {
	var outDir string
	cmd := &cobra.Command{
		Use:   "call <tool> [json | @file | -]",
		Short: "Invoke any editor RPC tool directly with raw JSON arguments",
		Args:  cobra.RangeArgs(1, 2),
		RunE: func(cmd *cobra.Command, args []string) error {
			tool := args[0]
			rawArgs := "{}"
			if len(args) == 2 {
				var err error
				rawArgs, err = readJSONInput(args[1], "", app.Stdin)
				if err != nil {
					return err
				}
			}
			resp, err := app.invokeToolWithBackground(cmd.Context(), tool, rawArgs, app.Background)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" && tool != "get_job" && tool != "wait_job" {
				return app.printBackgroundJob(resp)
			}
			for i, img := range resp.GetImages() {
				if outDir != "" {
					if err := os.MkdirAll(outDir, 0o755); err != nil {
						return err
					}
					p := filepath.Join(outDir, safePNGName(img.GetLabel(), fmt.Sprintf("image_%d", i)))
					if err := os.WriteFile(p, img.GetData(), 0o644); err != nil {
						return err
					}
					if !app.JSON {
						fmt.Fprintf(app.Stderr, "Saved image: %s (%d bytes)\n", p, len(img.GetData()))
					}
				}
			}
			return app.writeRawJSON(resp.GetResultJson())
		},
	}
	cmd.Flags().StringVar(&outDir, "output-dir", "", "Directory to write any captured PNG images into")
	return cmd
}

func safePNGName(rawLabel, fallback string) string {
	label := filepath.Base(strings.TrimSpace(rawLabel))
	if label == "" || label == "." || label == ".." || label == string(filepath.Separator) {
		label = fallback
	}
	if !strings.HasSuffix(strings.ToLower(label), ".png") {
		label += ".png"
	}
	return label
}

func truncateRunes(s string, maxRunes int) string {
	if maxRunes <= 0 {
		return ""
	}
	runes := []rune(s)
	if len(runes) <= maxRunes {
		return s
	}
	if maxRunes <= 3 {
		return string(runes[:maxRunes])
	}
	return string(runes[:maxRunes-3]) + "..."
}

func newStateCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "state",
		Short: "Show a snapshot of the editor state (project, open map, selection, camera, console)",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var state struct {
				Project *struct {
					Name    string `json:"name"`
					Root    string `json:"root"`
					MainMap string `json:"main_map"`
				} `json:"project"`
				OpenMap struct {
					Path  string `json:"path"`
					Dirty bool   `json:"dirty"`
				} `json:"open_map"`
				Selection struct {
					Node *struct {
						Name string `json:"name"`
						UID  uint64 `json:"uid"`
						Path string `json:"path"`
					} `json:"node"`
					Asset *string `json:"asset"`
				} `json:"selection"`
				Camera struct {
					Target   []float64 `json:"target"`
					Position []float64 `json:"position"`
					Yaw      float64   `json:"yaw"`
					Pitch    float64   `json:"pitch"`
					Distance float64   `json:"distance"`
					View2D   bool      `json:"view_2d"`
				} `json:"camera"`
				PlaySessionRunning bool `json:"play_session_running"`
				RPC                struct {
					ReadOnly bool `json:"read_only"`
				} `json:"rpc"`
				Console struct {
					Errors       uint64 `json:"errors"`
					Warnings     uint64 `json:"warnings"`
					LatestCursor uint64 `json:"latest_cursor"`
				} `json:"console"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "get_editor_state", nil, &state)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if state.Project != nil {
				fmt.Fprintf(app.Stdout, "Project:   %s (%s)\n", state.Project.Name, state.Project.Root)
				fmt.Fprintf(app.Stdout, "Main map:  %s\n", state.Project.MainMap)
			} else {
				fmt.Fprintln(app.Stdout, "Project:   (none)")
			}
			mapPath := state.OpenMap.Path
			if mapPath == "" {
				mapPath = "(unsaved)"
			}
			dirty := ""
			if state.OpenMap.Dirty {
				dirty = " [modified]"
			}
			fmt.Fprintf(app.Stdout, "Open map:  %s%s\n", mapPath, dirty)
			if state.Selection.Node != nil {
				fmt.Fprintf(app.Stdout, "Selection: node %s (uid=%d)\n", state.Selection.Node.Path, state.Selection.Node.UID)
			} else if state.Selection.Asset != nil && *state.Selection.Asset != "" {
				fmt.Fprintf(app.Stdout, "Selection: asset %s\n", *state.Selection.Asset)
			} else {
				fmt.Fprintln(app.Stdout, "Selection: (none)")
			}
			mode := "3D"
			if state.Camera.View2D {
				mode = "2D"
			}
			fmt.Fprintf(app.Stdout, "Camera:    %s pos=%s target=%s dist=%.2f\n",
				mode, formatVec(state.Camera.Position), formatVec(state.Camera.Target), state.Camera.Distance)
			fmt.Fprintf(app.Stdout, "Play:      running=%v\n", state.PlaySessionRunning)
			fmt.Fprintf(app.Stdout, "Access:    read_only=%v\n", state.RPC.ReadOnly)
			fmt.Fprintf(app.Stdout, "Console:   %d errors, %d warnings (cursor=%d)\n",
				state.Console.Errors, state.Console.Warnings, state.Console.LatestCursor)
			return nil
		},
	}
}

func newSchemaCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "schema [type]",
		Short: "List all component and asset types, or inspect one type's fields",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			req := map[string]any{}
			if len(args) == 1 {
				req["type"] = args[0]
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "get_component_schema", req, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(args) == 0 {
				var list struct {
					Components []struct {
						Name     string `json:"name"`
						Category string `json:"category"`
						IsScript bool   `json:"is_script"`
					} `json:"components"`
					AssetTypes []struct {
						Name        string `json:"name"`
						Description string `json:"description"`
					} `json:"asset_types"`
				}
				if err := json.Unmarshal([]byte(raw), &list); err != nil {
					return app.writeRawJSON(raw)
				}
				fmt.Fprintln(app.Stdout, "Components:")
				tw := newTabWriter(app.Stdout)
				for _, c := range list.Components {
					kind := "built-in"
					if c.IsScript {
						kind = "script"
					}
					fmt.Fprintf(tw, "  %s\t%s\t%s\n", c.Name, c.Category, kind)
				}
				_ = tw.Flush()
				fmt.Fprintln(app.Stdout, "\nAsset types:")
				tw2 := newTabWriter(app.Stdout)
				for _, at := range list.AssetTypes {
					fmt.Fprintf(tw2, "  %s\t%s\n", at.Name, at.Description)
				}
				return tw2.Flush()
			}

			var detail struct {
				Kind        string `json:"kind"`
				Name        string `json:"name"`
				Category    string `json:"category"`
				Description string `json:"description"`
				Fields      []struct {
					Name       string   `json:"name"`
					Type       string   `json:"type"`
					Default    any      `json:"default"`
					EnumValues []string `json:"enum_values"`
				} `json:"fields"`
			}
			if err := json.Unmarshal([]byte(raw), &detail); err != nil {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "%s (%s)\n", detail.Name, detail.Kind)
			if detail.Description != "" {
				fmt.Fprintf(app.Stdout, "%s\n", detail.Description)
			}
			if len(detail.Fields) > 0 {
				fmt.Fprintln(app.Stdout, "\nFields:")
				tw := newTabWriter(app.Stdout)
				for _, f := range detail.Fields {
					extra := ""
					if len(f.EnumValues) > 0 {
						extra = "enum[" + strings.Join(f.EnumValues, "|") + "]"
					}
					fmt.Fprintf(tw, "  %s\t%s\tdefault=%v\t%s\n", f.Name, f.Type, f.Default, extra)
				}
				return tw.Flush()
			}
			return nil
		},
	}
}

func newConsoleCmd(app *App) *cobra.Command {
	var cursor uint64
	var hasCursor bool
	var minLevel string
	var limit uint32
	var follow bool

	cmd := &cobra.Command{
		Use:   "console",
		Short: "Read or stream the editor Console log",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			hasCursor = cmd.Flags().Changed("cursor")
			if follow {
				client, inst, cleanup, err := app.connect()
				if err != nil {
					return err
				}
				defer cleanup()

				ctx, cancel := app.authContext(cmd.Context(), inst, 0)
				defer cancel()

				req := &rpcv1.StreamConsoleRequest{
					MinLevel: minLevel,
				}
				if hasCursor {
					req.Cursor = &cursor
				}
				stream, err := client.StreamConsole(ctx, req)
				if err != nil {
					return err
				}
				for {
					entry, err := stream.Recv()
					if errors.Is(err, io.EOF) {
						return nil
					}
					if err != nil {
						return err
					}
					if app.JSON {
						b, _ := json.Marshal(map[string]any{
							"seq":    entry.GetSeq(),
							"level":  entry.GetLevel(),
							"source": entry.GetSource(),
							"text":   entry.GetText(),
						})
						fmt.Fprintln(app.Stdout, string(b))
					} else {
						fmt.Fprintf(app.Stdout, "[%d] %-7s (%s) %s\n",
							entry.GetSeq(), strings.ToUpper(entry.GetLevel()), entry.GetSource(), entry.GetText())
					}
				}
			}

			args := map[string]any{
				"limit": limit,
			}
			if hasCursor {
				args["cursor"] = cursor
			}
			if minLevel != "" {
				args["min_level"] = minLevel
			}
			var page struct {
				Entries []struct {
					Seq    uint64 `json:"seq"`
					Level  string `json:"level"`
					Source string `json:"source"`
					Text   string `json:"text"`
				} `json:"entries"`
				NextCursor uint64              `json:"next_cursor"`
				Truncated  bool                `json:"truncated"`
				Dropped    consoleDroppedCount `json:"dropped"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "read_console", args, &page)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			for _, e := range page.Entries {
				fmt.Fprintf(app.Stdout, "[%d] %-7s (%s) %s\n",
					e.Seq, strings.ToUpper(e.Level), e.Source, e.Text)
			}
			fmt.Fprintf(app.Stdout, "--- next_cursor=%d truncated=%v dropped=%d ---\n",
				page.NextCursor, page.Truncated, uint64(page.Dropped))
			return nil
		},
	}

	cmd.Flags().Uint64Var(&cursor, "cursor", 0, "Read entries starting from this sequence cursor")
	cmd.Flags().StringVar(&minLevel, "min-level", "", "Minimum severity: info, warning, or error")
	cmd.Flags().Uint32Var(&limit, "limit", 200, "Maximum entries to return (1..1000)")
	cmd.Flags().BoolVarP(&follow, "follow", "f", false, "Stream live console entries over gRPC")
	return cmd
}

// consoleDroppedCount decodes the read_console "dropped" field, accepting the
// integer count emitted by the Rust editor RPC as well as legacy boolean values.
type consoleDroppedCount uint64

func (d *consoleDroppedCount) UnmarshalJSON(data []byte) error {
	var count uint64
	if err := json.Unmarshal(data, &count); err == nil {
		*d = consoleDroppedCount(count)
		return nil
	}
	var flag bool
	if err := json.Unmarshal(data, &flag); err == nil {
		if flag {
			*d = 1
		} else {
			*d = 0
		}
		return nil
	}
	return fmt.Errorf("cannot unmarshal %s into dropped count or bool", string(data))
}
