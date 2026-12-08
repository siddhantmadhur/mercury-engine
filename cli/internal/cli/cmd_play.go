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
	"strconv"
	"strings"

	rpcv1 "mercury.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"github.com/spf13/cobra"
)

func newPlayCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "play",
		Short: "Control Play-in-Editor sessions and headless runtime inspection",
	}
	cmd.AddCommand(
		newPlayStartCmd(app),
		newPlayStopCmd(app),
		newPlayStatusCmd(app),
		newPlayLogsCmd(app),
		newPlayInputCmd(app),
		newPlayDumpCmd(app),
		newPlayCaptureCmd(app),
		newPlayRecordCmd(app),
		newPlayInspectCmd(app),
		newPlayTestCmd(app),
		newPlayProfileCmd(app),
	)
	return cmd
}

func newPlayStartCmd(app *App) *cobra.Command {
	var mapPath string
	var save bool
	cmd := &cobra.Command{
		Use:   "start",
		Short: "Start a Play session in the editor",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{"save": save}
			if mapPath != "" {
				req["map"] = mapPath
			}
			var res struct {
				State         string `json:"state"`
				Map           string `json:"map"`
				ConsoleCursor uint64 `json:"console_cursor"`
				Target        string `json:"target"`
				Executable    string `json:"executable"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_start", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Play started: state=%s map=%s console_cursor=%d\n",
				res.State, res.Map, res.ConsoleCursor)
			return nil
		},
	}
	cmd.Flags().StringVar(&mapPath, "map", "", "res:// path to .mmap to play")
	cmd.Flags().BoolVar(&save, "save", false, "Save dirty open map before playing")
	return cmd
}

func newPlayStopCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "stop",
		Short: "Stop the active Play session",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "play_stop", nil, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintln(app.Stdout, "Play session stopped (state=idle).")
			return nil
		},
	}
}

func newPlayStatusCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "status",
		Short: "Show the current Play session state",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "play_status", nil, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			var st struct {
				State              string   `json:"state"`
				LastBuildSucceeded *bool    `json:"last_build_succeeded"`
				Map                string   `json:"map"`
				Frames             *uint64  `json:"frames"`
				FPS                *float64 `json:"fps"`
				MapLoading         *bool    `json:"map_loading"`
			}
			_ = json.Unmarshal([]byte(raw), &st)
			fmt.Fprintf(app.Stdout, "State: %s  Map: %s", st.State, st.Map)
			if st.Frames != nil {
				fmt.Fprintf(app.Stdout, "  Frames: %d", *st.Frames)
			}
			if st.FPS != nil {
				fmt.Fprintf(app.Stdout, "  FPS: %.1f", *st.FPS)
			}
			fmt.Fprintln(app.Stdout)
			return nil
		},
	}
}

func newPlayLogsCmd(app *App) *cobra.Command {
	var cursor uint64
	var limit uint32
	var levels []string
	var follow bool

	cmd := &cobra.Command{
		Use:   "logs",
		Short: "Read or stream build and game logs from the editor Console",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			hasCursor := cmd.Flags().Changed("cursor")
			if follow {
				client, inst, cleanup, err := app.connect()
				if err != nil {
					return err
				}
				defer cleanup()

				ctx, cancel := app.authContext(cmd.Context(), inst, 0)
				defer cancel()

				req := &rpcv1.StreamPlayLogsRequest{Levels: levels}
				if hasCursor {
					req.Cursor = &cursor
				}
				stream, err := client.StreamPlayLogs(ctx, req)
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

			req := map[string]any{"limit": limit}
			if hasCursor {
				req["cursor"] = cursor
			}
			if len(levels) > 0 {
				req["levels"] = levels
			}
			var page struct {
				Entries []struct {
					Seq    uint64 `json:"seq"`
					Level  string `json:"level"`
					Source string `json:"source"`
					Text   string `json:"text"`
				} `json:"entries"`
				NextCursor uint64 `json:"next_cursor"`
				State      string `json:"state"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_logs", req, &page)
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
			fmt.Fprintf(app.Stdout, "--- state=%s next_cursor=%d ---\n", page.State, page.NextCursor)
			return nil
		},
	}
	cmd.Flags().Uint64Var(&cursor, "cursor", 0, "Continue reading from this cursor")
	cmd.Flags().Uint32Var(&limit, "limit", 200, "Maximum entries to return (1..1000)")
	cmd.Flags().StringArrayVar(&levels, "level", nil, "Exact severity filter: info, warning, error")
	cmd.Flags().BoolVarP(&follow, "follow", "f", false, "Stream live build and game logs over gRPC")
	return cmd
}

func newPlayInputCmd(app *App) *cobra.Command {
	var filePath string
	cmd := &cobra.Command{
		Use:   "input [line...]",
		Short: "Send live input commands to a running Play session",
		RunE: func(cmd *cobra.Command, args []string) error {
			lines := make([]string, 0, len(args))
			lines = append(lines, args...)
			if filePath != "" {
				raw, err := readJSONInput("", filePath, app.Stdin)
				if err != nil {
					return err
				}
				for _, line := range strings.Split(raw, "\n") {
					line = strings.TrimSpace(line)
					if line != "" && !strings.HasPrefix(line, "#") {
						lines = append(lines, line)
					}
				}
			}
			if len(lines) == 0 {
				return errors.New("provide one or more input command lines or --file")
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_input", map[string]any{"lines": lines}, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringVar(&filePath, "file", "", "Read input command lines from file (or - for stdin)")
	return cmd
}

func newPlayDumpCmd(app *App) *cobra.Command {
	var nodes []string
	cmd := &cobra.Command{
		Use:   "dump",
		Short: "Write and return a runtime dump of the running Play session",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{}
			if len(nodes) > 0 {
				req["nodes"] = nodes
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_dump", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringArrayVar(&nodes, "node", nil, "Node path(s) to dump (default all)")
	return cmd
}

func newPlayCaptureCmd(app *App) *cobra.Command {
	var outputPath string
	cmd := &cobra.Command{
		Use:   "capture",
		Short: "Capture the running Play session's next frame to PNG",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				Path         string `json:"path"`
				AbsolutePath string `json:"absolute_path"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_capture", nil, &res)
			if err != nil {
				return err
			}
			finalPath := res.Path
			srcPath := res.AbsolutePath
			if srcPath == "" {
				srcPath = res.Path
			}
			if outputPath != "" && srcPath != "" {
				data, err := os.ReadFile(srcPath)
				if err != nil {
					return err
				}
				if err := os.MkdirAll(filepath.Dir(outputPath), 0o755); err != nil {
					return err
				}
				if err := os.WriteFile(outputPath, data, 0o644); err != nil {
					return err
				}
				finalPath = outputPath
			}
			if app.JSON {
				if outputPath != "" {
					return app.writeJSON(map[string]any{"path": finalPath, "source_path": res.Path})
				}
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Captured Play frame: %s\n", finalPath)
			return nil
		},
	}
	cmd.Flags().StringVarP(&outputPath, "output", "o", "", "Copy captured PNG to this output path")
	return cmd
}

func newPlayRecordCmd(app *App) *cobra.Command {
	var duration float64
	var frames uint32
	var fps uint32
	var width uint32
	var height uint32
	var outputPath string
	cmd := &cobra.Command{
		Use:   "record",
		Short: "Record a low-res 30 fps MP4 gameplay clip via ffmpeg from the running Play session",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			useFrames := cmd.Flags().Changed("frames")
			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Record Play Clip")
				var err error
				if !useFrames && !cmd.Flags().Changed("duration") {
					duration, err = p.Float("Clip duration in seconds (0.1..30)", duration, 0.1, 30.0)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("fps") {
					v, err := p.Int("Output frame rate (1..60)", int(fps), 1, 60)
					if err != nil {
						return err
					}
					fps = uint32(v)
				}
				if !cmd.Flags().Changed("width") {
					v, err := p.Int("Output width in pixels (64..1920)", int(width), 64, 1920)
					if err != nil {
						return err
					}
					width = uint32(v)
				}
				if !cmd.Flags().Changed("height") {
					v, err := p.Int("Output height in pixels (64..1080)", int(height), 64, 1080)
					if err != nil {
						return err
					}
					height = uint32(v)
				}
				if !cmd.Flags().Changed("output") {
					outputPath, err = p.Input("Output MP4 file path (optional)", outputPath, nil)
					if err != nil {
						return err
					}
				}
			}

			req := map[string]any{
				"fps":    fps,
				"width":  width,
				"height": height,
			}
			if useFrames {
				req["frames"] = frames
			} else {
				req["duration"] = duration
			}
			var res struct {
				Path         string `json:"path"`
				AbsolutePath string `json:"absolute_path"`
				Bytes        uint64 `json:"bytes"`
				Frames       uint32 `json:"frames"`
				FPS          uint32 `json:"fps"`
				Width        uint32 `json:"width"`
				Height       uint32 `json:"height"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_record", req, &res)
			if err != nil {
				return err
			}
			sourcePath := res.AbsolutePath
			if sourcePath == "" {
				sourcePath = res.Path
			}
			finalPath := sourcePath
			if outputPath != "" && sourcePath != "" {
				data, err := os.ReadFile(sourcePath)
				if err != nil {
					return err
				}
				if err := os.MkdirAll(filepath.Dir(outputPath), 0o755); err != nil {
					return err
				}
				if err := os.WriteFile(outputPath, data, 0o644); err != nil {
					return err
				}
				finalPath = outputPath
			}
			if app.JSON {
				if outputPath != "" {
					return app.writeJSON(map[string]any{
						"path":        finalPath,
						"source_path": sourcePath,
						"bytes":       res.Bytes,
						"frames":      res.Frames,
						"fps":         res.FPS,
						"width":       res.Width,
						"height":      res.Height,
					})
				}
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Recorded Play clip (%dx%d @ %d fps, %d frames): %s\n",
				res.Width, res.Height, res.FPS, res.Frames, finalPath)
			return nil
		},
	}
	cmd.Flags().Float64Var(&duration, "duration", 3.0, "Clip duration in seconds (0.1..30)")
	cmd.Flags().Uint32Var(&frames, "frames", 0, "Exact video frame count (1..1800, overrides --duration)")
	cmd.Flags().Uint32Var(&fps, "fps", 30, "Output frame rate (1..60)")
	cmd.Flags().Uint32Var(&width, "width", 640, "Output width in pixels (64..1920)")
	cmd.Flags().Uint32Var(&height, "height", 360, "Output height in pixels (64..1080)")
	cmd.Flags().StringVarP(&outputPath, "output", "o", "", "Copy recorded MP4 to this output path")
	return cmd
}

func newPlayInspectCmd(app *App) *cobra.Command {
	var mapPath, inputsJSON string
	var frames uint32
	var inputs []string
	var dumpAt []uint
	var nodes []string
	var save bool

	cmd := &cobra.Command{
		Use:   "inspect",
		Short: "Run the map headlessly with scripted input and dump runtime entity state",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{
				"frames": frames,
				"save":   save,
			}
			if mapPath != "" {
				req["map"] = mapPath
			}
			if inputsJSON != "" {
				rawIn, err := readJSONInput(inputsJSON, "", app.Stdin)
				if err != nil {
					return err
				}
				var parsed []any
				if err := json.Unmarshal([]byte(rawIn), &parsed); err != nil {
					return fmt.Errorf("invalid --inputs-json: %w", err)
				}
				req["inputs"] = parsed
			} else if len(inputs) > 0 {
				steps := make([]map[string]any, 0, len(inputs))
				for _, line := range inputs {
					fields := strings.Fields(line)
					if len(fields) < 2 {
						return fmt.Errorf("invalid --input %q (expected \"<frame> <cmd> [args...]\")", line)
					}
					f, err := strconv.ParseUint(fields[0], 10, 32)
					if err != nil {
						return fmt.Errorf("invalid frame in --input %q: %w", line, err)
					}
					steps = append(steps, map[string]any{
						"frame":   f,
						"command": fields[1],
						"args":    fields[2:],
					})
				}
				req["inputs"] = steps
			}
			if len(dumpAt) > 0 {
				req["dump_at"] = dumpAt
			}
			if len(nodes) > 0 {
				req["nodes"] = nodes
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "inspect_runtime_entity", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringVar(&mapPath, "map", "", "res:// path to .mmap")
	cmd.Flags().Uint32Var(&frames, "frames", 60, "Frames to simulate (1..3600)")
	cmd.Flags().StringArrayVar(&inputs, "input", nil, "Scripted input step as \"<frame> <press|release|tap|mouse|look> [args...]\"")
	cmd.Flags().StringVar(&inputsJSON, "inputs-json", "", "JSON array of scripted input steps, @file, or -")
	cmd.Flags().UintSliceVar(&dumpAt, "dump-at", nil, "Frame numbers at which to write runtime dumps")
	cmd.Flags().StringArrayVar(&nodes, "node", nil, "Node path(s) to dump")
	cmd.Flags().BoolVar(&save, "save", false, "Save dirty open map before running")
	return cmd
}
