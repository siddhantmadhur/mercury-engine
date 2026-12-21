// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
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
		newPlayPauseCmd(app),
		newPlayResumeCmd(app),
		newPlayStepCmd(app),
		newPlayControlCmd(app),
		newPlayDumpCmd(app),
		newPlayCaptureCmd(app),
		newPlayRecordCmd(app),
		newPlayInspectCmd(app),
		newPlayTestCmd(app),
		newPlayProfileCmd(app),
		newPlayReloadCmd(app),
		newPlayTuneCmd(app),
	)
	return cmd
}

func newPlayStartCmd(app *App) *cobra.Command {
	var mapPath string
	var save bool
	var paused bool
	var ignoreUserInput bool
	var envVars []string
	var waitFlag bool
	var noWaitFlag bool
	var waitTimeout uint64
	var noPreBuild bool
	cmd := &cobra.Command{
		Use:   "start",
		Short: "Start a Play session in the editor",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if waitFlag && noWaitFlag {
				return errors.New("--wait and --no-wait cannot be used together")
			}
			if cmd.Flags().Changed("wait-timeout") && (waitTimeout == 0 || waitTimeout > 600) {
				return errors.New("--wait-timeout must be between 1 and 600 seconds")
			}
			req := map[string]any{"save": save}
			if mapPath != "" {
				req["map"] = mapPath
			}
			if paused {
				req["paused"] = true
			}
			if cmd.Flags().Changed("ignore-user-input") {
				req["ignore_user_input"] = ignoreUserInput
			}
			if len(envVars) > 0 {
				req["env"] = envVars
			}
			if cmd.Flags().Changed("wait") && waitFlag {
				req["wait"] = true
			} else if cmd.Flags().Changed("no-wait") && noWaitFlag {
				req["wait"] = false
			}
			if cmd.Flags().Changed("wait-timeout") {
				req["timeout_s"] = waitTimeout
			}
			if noPreBuild {
				req["skip_pre_build"] = true
			}
			willWait := waitFlag || (paused && !noWaitFlag)
			if willWait && app.Timeout == 0 {
				effTimeout := waitTimeout
				if effTimeout == 0 {
					effTimeout = 120
				}
				prevTimeout := app.Timeout
				app.Timeout = time.Duration(effTimeout+15) * time.Second
				defer func() { app.Timeout = prevTimeout }()
			}
			var res struct {
				State            string `json:"state"`
				Map              string `json:"map"`
				Paused           bool   `json:"paused"`
				UserInputIgnored bool   `json:"user_input_ignored"`
				ConsoleCursor    uint64 `json:"console_cursor"`
				Target           string `json:"target"`
				Executable       string `json:"executable"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_start", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Play started: state=%s map=%s paused=%v user_input_ignored=%v console_cursor=%d\n",
				res.State, res.Map, res.Paused, res.UserInputIgnored, res.ConsoleCursor)
			return nil
		},
	}
	cmd.Flags().StringVar(&mapPath, "map", "", "res:// path to .mmap to play")
	cmd.Flags().BoolVar(&save, "save", false, "Save dirty open map before playing")
	cmd.Flags().BoolVar(&paused, "paused", false, "Pause simulation after first frame for live step-by-step control (also ignores user input and waits for running by default)")
	cmd.Flags().BoolVar(&ignoreUserInput, "ignore-user-input", false, "Ignore physical user keyboard, mouse, and gamepad input")
	cmd.Flags().StringArrayVar(&envVars, "env", nil, "Extra KEY=VALUE environment variable for the game process (repeatable)")
	cmd.Flags().BoolVar(&waitFlag, "wait", false, "Wait until Play reaches running state (or fails) before returning (default: true when --paused is set)")
	cmd.Flags().BoolVar(&noWaitFlag, "no-wait", false, "Return immediately without waiting for build/launch (overrides --paused default wait)")
	cmd.Flags().Uint64Var(&waitTimeout, "wait-timeout", 120, "Maximum seconds to wait for Play to reach running state (1..600, default 120)")
	cmd.Flags().BoolVar(&noPreBuild, "no-pre-build", false, "Skip [build.props] pre_build_commands before cooking/building")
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
				SimFrames          *uint64  `json:"sim_frames"`
				SimTime            *float64 `json:"sim_time"`
				FPS                *float64 `json:"fps"`
				Paused             *bool    `json:"paused"`
				UserInputIgnored   *bool    `json:"user_input_ignored"`
				MapLoading         *bool    `json:"map_loading"`
			}
			_ = json.Unmarshal([]byte(raw), &st)
			fmt.Fprintf(app.Stdout, "State: %s  Map: %s", st.State, st.Map)
			if st.Paused != nil && *st.Paused {
				fmt.Fprint(app.Stdout, "  [PAUSED]")
			}
			if st.UserInputIgnored != nil && *st.UserInputIgnored {
				fmt.Fprint(app.Stdout, "  [LLM Control]")
			}
			if st.SimFrames != nil {
				fmt.Fprintf(app.Stdout, "  SimFrames: %d", *st.SimFrames)
			} else if st.Frames != nil {
				fmt.Fprintf(app.Stdout, "  Frames: %d", *st.Frames)
			}
			if st.SimTime != nil {
				fmt.Fprintf(app.Stdout, "  SimTime: %.2fs", *st.SimTime)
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
	var allowUserInput bool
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
			req := map[string]any{
				"lines":             lines,
				"ignore_user_input": !allowUserInput,
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_input", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringVar(&filePath, "file", "", "Read input command lines from file (or - for stdin)")
	cmd.Flags().BoolVar(&allowUserInput, "allow-user-input", false, "Keep physical user keyboard/mouse/gamepad active instead of ignoring it")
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

func copyFileToOutput(srcPath, dstPath string) error {
	data, err := os.ReadFile(srcPath)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(dstPath), 0o755); err != nil {
		return err
	}
	return os.WriteFile(dstPath, data, 0o644)
}

func newPlayPauseCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "pause",
		Short: "Freeze simulation in the running Play session",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "play_pause", nil, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintln(app.Stdout, "Play session paused.")
			return nil
		},
	}
}

func newPlayResumeCmd(app *App) *cobra.Command {
	var restoreUserInput bool
	cmd := &cobra.Command{
		Use:   "resume",
		Short: "Resume real-time simulation in a paused Play session",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var req any
			if restoreUserInput {
				req = map[string]any{"restore_user_input": true}
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_resume", req, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if restoreUserInput {
				fmt.Fprintln(app.Stdout, "Play session resumed (user input restored).")
			} else {
				fmt.Fprintln(app.Stdout, "Play session resumed.")
			}
			return nil
		},
	}
	cmd.Flags().BoolVar(&restoreUserInput, "restore-user-input", false, "Re-enable physical user keyboard, mouse, and gamepad input")
	return cmd
}

func newPlayStepCmd(app *App) *cobra.Command {
	var inputs []string
	var frames uint32
	var duration float64
	var fixedFPS uint32
	var noSpreadLook bool
	var noWaitMap bool
	var leaveRunning bool
	var allowUserInput bool
	var noCapture bool
	var width uint32
	var height uint32
	var nodes []string
	var outputPath string

	cmd := &cobra.Command{
		Use:   "step",
		Short: "Apply live inputs, advance deterministically, auto-pause, and capture screenshot + state",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{
				"fixed_fps":         fixedFPS,
				"spread_look":       !noSpreadLook,
				"wait_map":          !noWaitMap,
				"pause_after":       !leaveRunning,
				"ignore_user_input": !allowUserInput,
				"capture":           !noCapture,
			}
			if len(inputs) > 0 {
				req["inputs"] = inputs
			}
			if cmd.Flags().Changed("frames") {
				req["frames"] = frames
			} else if cmd.Flags().Changed("duration") {
				req["duration"] = duration
			} else {
				req["frames"] = uint32(1)
			}
			if cmd.Flags().Changed("width") || cmd.Flags().Changed("height") {
				req["width"] = width
				req["height"] = height
			}
			if len(nodes) > 0 {
				req["nodes"] = nodes
			}

			var res struct {
				Path          string   `json:"path"`
				AbsolutePath  string   `json:"absolute_path"`
				SimFrames     uint64   `json:"sim_frames"`
				SimTime       float64  `json:"sim_time"`
				FramesStepped uint32   `json:"frames_stepped"`
				Paused        bool     `json:"paused"`
				HeldKeys      []string `json:"held_keys"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_step", req, &res)
			if err != nil {
				return err
			}
			srcPath := res.AbsolutePath
			if srcPath == "" {
				srcPath = res.Path
			}
			finalPath := srcPath
			if outputPath != "" && srcPath != "" {
				if err := copyFileToOutput(srcPath, outputPath); err != nil {
					return err
				}
				finalPath = outputPath
			}
			if app.JSON {
				if outputPath != "" && srcPath != "" {
					var merged map[string]any
					if json.Unmarshal([]byte(raw), &merged) == nil {
						merged["path"] = finalPath
						merged["source_path"] = srcPath
						return app.writeJSON(merged)
					}
				}
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Stepped %d frame(s) -> sim_frames=%d (%.2fs) paused=%v",
				res.FramesStepped, res.SimFrames, res.SimTime, res.Paused)
			if finalPath != "" {
				fmt.Fprintf(app.Stdout, " capture=%s", finalPath)
			}
			fmt.Fprintln(app.Stdout)
			return nil
		},
	}
	cmd.Flags().StringArrayVar(&inputs, "input", nil, "Live input command (repeatable, e.g. \"press w\", \"tap e\", \"look 20 0\", \"click left 0.5n 0.5n\")")
	cmd.Flags().Uint32Var(&frames, "frames", 1, "Exact simulation frames to advance (0..1800; 0 observes without advancing)")
	cmd.Flags().Float64Var(&duration, "duration", 0, "Simulation seconds to advance at --fixed-fps (0..30; ignored if --frames is set)")
	cmd.Flags().Uint32Var(&fixedFPS, "fixed-fps", 60, "Deterministic simulation frame rate during step (10..240)")
	cmd.Flags().BoolVar(&noSpreadLook, "no-spread-look", false, "Apply look dx dy all on the first frame instead of spreading smoothly across the step")
	cmd.Flags().BoolVar(&noWaitMap, "no-wait-map", false, "Do not pause step countdown while a map loads")
	cmd.Flags().BoolVar(&leaveRunning, "leave-running", false, "Keep real-time simulation running after the step instead of auto-pausing")
	cmd.Flags().BoolVar(&allowUserInput, "allow-user-input", false, "Keep physical user keyboard/mouse/gamepad active instead of ignoring it")
	cmd.Flags().BoolVar(&noCapture, "no-capture", false, "Skip capturing a screenshot PNG at the end of the step")
	cmd.Flags().Uint32Var(&width, "width", 640, "Capture width in pixels (0 for native window size)")
	cmd.Flags().Uint32Var(&height, "height", 360, "Capture height in pixels (0 for native window size)")
	cmd.Flags().StringArrayVar(&nodes, "node", nil, "Node path(s) (or \"*\") to dump atomically at the end of the step")
	cmd.Flags().StringVarP(&outputPath, "output", "o", "", "Copy captured PNG to this output path")
	return cmd
}

func newPlayControlCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "control",
		Short: "Persistent JSON-lines live control loop over stdin/stdout (single gRPC connection)",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			client, inst, cleanup, err := app.connect()
			if err != nil {
				return err
			}
			defer cleanup()

			writeLine := func(obj map[string]any) {
				b, _ := json.Marshal(obj)
				fmt.Fprintln(app.Stdout, string(b))
			}

			scanner := bufio.NewScanner(app.Stdin)
			scanner.Buffer(make([]byte, 64*1024), 4*1024*1024)
			for scanner.Scan() {
				line := strings.TrimSpace(scanner.Text())
				if line == "" {
					continue
				}
				var req map[string]any
				if err := json.Unmarshal([]byte(line), &req); err != nil {
					writeLine(map[string]any{"ok": false, "error": "invalid JSON: " + err.Error()})
					continue
				}
				idVal, hasID := req["id"]
				outputPath, _ := req["output"].(string)

				op, _ := req["cmd"].(string)
				if op == "" {
					op, _ = req["action"].(string)
				}
				op = strings.ToLower(strings.TrimSpace(op))
				if op == "quit" || op == "exit" {
					out := map[string]any{"ok": true, "closed": true}
					if hasID {
						out["id"] = idVal
					}
					writeLine(out)
					return nil
				}

				toolMap := map[string]string{
					"start":   "play_start",
					"stop":    "play_stop",
					"status":  "play_status",
					"logs":    "play_logs",
					"input":   "play_input",
					"pause":   "play_pause",
					"resume":  "play_resume",
					"step":    "play_step",
					"capture": "play_capture",
					"dump":    "play_dump",
					"record":  "play_record",
				}
				tool, ok := toolMap[op]
				if !ok {
					out := map[string]any{
						"ok":    false,
						"error": fmt.Sprintf("unknown cmd %q (use start, stop, status, logs, input, pause, resume, step, capture, dump, record, quit)", op),
					}
					if hasID {
						out["id"] = idVal
					}
					writeLine(out)
					continue
				}

				args := make(map[string]any, len(req))
				for k, v := range req {
					if k == "cmd" || k == "action" || k == "id" || k == "output" {
						continue
					}
					if op == "step" && k == "input" {
						args["inputs"] = v
						continue
					}
					args[k] = v
				}
				argsBytes, _ := json.Marshal(args)
				ctx, cancel := app.authContext(cmd.Context(), inst, toolTimeout(tool))
				resp, callErr := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
					Tool:     tool,
					ArgsJson: string(argsBytes),
				})
				cancel()
				if callErr != nil {
					out := map[string]any{"ok": false, "error": callErr.Error()}
					if hasID {
						out["id"] = idVal
					}
					writeLine(out)
					continue
				}

				var result map[string]any
				if err := json.Unmarshal([]byte(resp.GetResultJson()), &result); err != nil {
					result = map[string]any{"ok": resp.GetOk(), "raw": resp.GetResultJson()}
				}
				if hasID {
					result["id"] = idVal
				}
				if resp.GetOk() && outputPath != "" {
					src, _ := result["absolute_path"].(string)
					if src == "" {
						src, _ = result["path"].(string)
					}
					if src != "" {
						if err := copyFileToOutput(src, outputPath); err != nil {
							result["copy_error"] = err.Error()
						} else {
							result["source_path"] = src
							result["path"] = outputPath
						}
					}
				}
				writeLine(result)
			}
			return scanner.Err()
		},
	}
}

func newPlayCaptureCmd(app *App) *cobra.Command {
	var outputPath string
	var width uint32
	var height uint32
	cmd := &cobra.Command{
		Use:   "capture",
		Short: "Capture the running Play session's next frame to PNG",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var req any
			if cmd.Flags().Changed("width") || cmd.Flags().Changed("height") {
				req = map[string]any{"width": width, "height": height}
			}
			var res struct {
				Path         string `json:"path"`
				AbsolutePath string `json:"absolute_path"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "play_capture", req, &res)
			if err != nil {
				return err
			}
			finalPath := res.Path
			srcPath := res.AbsolutePath
			if srcPath == "" {
				srcPath = res.Path
			}
			if outputPath != "" && srcPath != "" {
				if err := copyFileToOutput(srcPath, outputPath); err != nil {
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
	cmd.Flags().Uint32Var(&width, "width", 0, "Optional capture width in pixels (64..3840; 0 for native)")
	cmd.Flags().Uint32Var(&height, "height", 0, "Optional capture height in pixels (64..2160; 0 for native)")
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
			resp, err := app.invokeTool(cmd.Context(), "play_record", req)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			raw := resp.GetResultJson()
			if err := json.Unmarshal([]byte(raw), &res); err != nil {
				return fmt.Errorf("parse play_record response: %w", err)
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
			resp, err := app.invokeTool(cmd.Context(), "inspect_runtime_entity", req)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			return app.writeRawJSON(resp.GetResultJson())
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
