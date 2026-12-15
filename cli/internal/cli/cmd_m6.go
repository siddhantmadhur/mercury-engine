// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/base64"
	"encoding/json"
	"fmt"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/spf13/cobra"
)

func newPlayTestCmd(app *App) *cobra.Command {
	var mapPath, inputScript, inputsJSON, assertionsInline, assertionsFile, outDir string
	var frames int
	var captureAt []int
	var validate, save bool

	cmd := &cobra.Command{
		Use:   "test",
		Short: "Run a headless gameplay verification test with scripted inputs and entity assertions",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Gameplay Verification Test")
				var err error
				if !cmd.Flags().Changed("map") {
					mapPath, err = p.Input("Map res:// path (leave blank for open/main map)", mapPath, nil)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("frames") {
					frames, err = p.Int("Frames to simulate", frames, 1, 3600)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("input-script") && !cmd.Flags().Changed("inputs-json") {
					inputScript, err = p.Input("Inline input script (optional)", inputScript, nil)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("validate") {
					validate, err = p.Confirm("Validate project files before simulating?", validate)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("save") {
					save, err = p.Confirm("Save dirty open map before running?", save)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("output-dir") {
					outDir, err = p.Input("Directory to save captured keyframe PNGs (optional)", outDir, nil)
					if err != nil {
						return err
					}
				}
			}

			req := map[string]any{
				"frames":   frames,
				"validate": validate,
				"save":     save,
			}
			if mapPath != "" {
				req["map"] = mapPath
			}
			if inputScript != "" {
				req["input_script"] = inputScript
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
			}
			if len(captureAt) > 0 {
				req["capture_at"] = captureAt
			}
			if assertionsInline != "" || assertionsFile != "" {
				rawA, err := readJSONInput(assertionsInline, assertionsFile, app.Stdin)
				if err != nil {
					return err
				}
				var arr []any
				if err := json.Unmarshal([]byte(rawA), &arr); err != nil {
					return fmt.Errorf("invalid assertions JSON array: %w", err)
				}
				req["assertions"] = arr
			}
			resp, err := app.invokeTool(cmd.Context(), "test_gameplay", req)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			var saved []string
			for idx, img := range resp.GetImages() {
				outPath := ""
				if outDir != "" {
					outPath = filepath.Join(outDir, safePNGName(img.GetLabel(), fmt.Sprintf("capture_%d.png", idx)))
				}
				p, err := saveReturnedPNG(img.GetData(), outPath, "mercury-gameplay-test")
				if err != nil {
					return err
				}
				if p != "" {
					saved = append(saved, p)
				}
			}
			var res struct {
				Passed           bool `json:"passed"`
				TotalAssertions  int  `json:"total_assertions"`
				FailedAssertions int  `json:"failed_assertions"`
				Frames           int  `json:"frames"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &res)
			if app.JSON {
				var meta map[string]any
				_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
				if meta == nil {
					meta = map[string]any{}
				}
				if len(saved) > 0 {
					meta["saved_captures"] = saved
				}
				if err := app.writeJSON(meta); err != nil {
					return err
				}
				if !res.Passed {
					return &ToolError{
						Message:     fmt.Sprintf("gameplay test failed (%d failed assertions)", res.FailedAssertions),
						AlreadyJSON: true,
					}
				}
				return nil
			}
			status := "PASSED"
			if !res.Passed {
				status = "FAILED"
			}
			fmt.Fprintf(app.Stdout, "Gameplay test %s (%d frames, %d/%d assertions passed)\n",
				status, res.Frames, res.TotalAssertions-res.FailedAssertions, res.TotalAssertions)
			for _, p := range saved {
				fmt.Fprintf(app.Stdout, "Saved capture: %s\n", p)
			}
			if !res.Passed {
				return fmt.Errorf("gameplay test failed (%d failed assertions)", res.FailedAssertions)
			}
			return nil
		},
	}

	cmd.Flags().StringVar(&mapPath, "map", "", "res:// path to .mmap")
	cmd.Flags().IntVar(&frames, "frames", 120, "Frames to simulate")
	cmd.Flags().StringVar(&inputScript, "input-script", "", "Inline MERCURY_INPUT_SCRIPT text (dump/capture/record paths must stay inside the project root)")
	cmd.Flags().StringVar(&inputsJSON, "inputs-json", "", "JSON array of structured inputs [{frame,command,args}], @file, or -")
	cmd.Flags().IntSliceVar(&captureAt, "capture-at", nil, "Frame number(s) to capture screenshots")
	cmd.Flags().StringVar(&assertionsInline, "assertions", "", "Inline JSON array of entity assertions")
	cmd.Flags().StringVar(&assertionsFile, "assertions-file", "", "File (or '-') containing JSON array of entity assertions")
	cmd.Flags().StringVar(&outDir, "output-dir", "", "Directory to save captured keyframe PNGs")
	cmd.Flags().BoolVar(&validate, "validate", true, "Validate project files before simulating")
	cmd.Flags().BoolVar(&save, "save", false, "Save dirty open map before running")
	return cmd
}

func newPlayProfileCmd(app *App) *cobra.Command {
	var mapPath string
	var warmup, frames int
	var fixedDT, save bool

	cmd := &cobra.Command{
		Use:   "profile",
		Short: "Run a headless simulation profiling burst and report per-phase timings and counters",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Simulation Profiler")
				var err error
				if !cmd.Flags().Changed("map") {
					mapPath, err = p.Input("Map res:// path (leave blank for open/main map)", mapPath, nil)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("warmup") {
					warmup, err = p.Int("Warmup frames before measuring", warmup, 0, 600)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("frames") {
					frames, err = p.Int("Measured frames", frames, 1, 1200)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("fixed-dt") {
					fixedDT, err = p.Confirm("Use fixed 60 Hz delta time?", fixedDT)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("save") {
					save, err = p.Confirm("Save dirty open map before running?", save)
					if err != nil {
						return err
					}
				}
			}

			req := map[string]any{
				"warmup_frames": warmup,
				"frames":        frames,
				"fixed_dt":      fixedDT,
				"save":          save,
			}
			if mapPath != "" {
				req["map"] = mapPath
			}
			resp, err := app.invokeTool(cmd.Context(), "profile_simulation_frame", req)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			raw := resp.GetResultJson()
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			var res struct {
				Frames   int                `json:"frames"`
				AvgMs    float64            `json:"avg_ms"`
				FPS      float64            `json:"fps"`
				P50Ms    float64            `json:"p50_ms"`
				P95Ms    float64            `json:"p95_ms"`
				MaxMs    float64            `json:"max_ms"`
				Counters map[string]float64 `json:"counters"`
			}
			_ = json.Unmarshal([]byte(raw), &res)
			fmt.Fprintf(app.Stdout, "Profiled %d frames: avg=%.3f ms (%.1f fps), p50=%.3f ms, p95=%.3f ms, max=%.3f ms\n",
				res.Frames, res.AvgMs, res.FPS, res.P50Ms, res.P95Ms, res.MaxMs)
			if len(res.Counters) > 0 {
				var parts []string
				for k, v := range res.Counters {
					parts = append(parts, fmt.Sprintf("%s=%.0f", k, v))
				}
				fmt.Fprintf(app.Stdout, "Counters: %s\n", strings.Join(parts, ", "))
			}
			return nil
		},
	}

	cmd.Flags().StringVar(&mapPath, "map", "", "res:// path to .mmap")
	cmd.Flags().IntVar(&warmup, "warmup", 15, "Warmup frames before measuring")
	cmd.Flags().IntVar(&frames, "frames", 60, "Measured frames")
	cmd.Flags().BoolVar(&fixedDT, "fixed-dt", true, "Use fixed 60 Hz delta time")
	cmd.Flags().BoolVar(&save, "save", false, "Save dirty open map before running")
	return cmd
}

func newLightProbesCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "light-probes",
		Short: "Bake and inspect scene LightProbeVolume indirect lighting",
	}

	var bounces, captureSize int
	var beforeAfter bool
	var outDir string

	bakeCmd := &cobra.Command{
		Use:   "bake",
		Short: "Trigger an immediate multi-bounce cubemap capture on the active scene's LightProbeVolume",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Bake Light Probes")
				var err error
				if !cmd.Flags().Changed("bounces") {
					bounces, err = p.Int("Bounce count (0 = volume default, 1..4)", bounces, 0, 4)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("size") {
					captureSize, err = p.Int("Cubemap face size in px (0 = volume default, 64..1024)", captureSize, 0, 1024)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("before-after") {
					beforeAfter, err = p.Confirm("Capture before/after viewport PNGs?", beforeAfter)
					if err != nil {
						return err
					}
				}
				if beforeAfter && !cmd.Flags().Changed("output-dir") {
					outDir, err = p.Input("Directory to save before/after PNGs (optional)", outDir, nil)
					if err != nil {
						return err
					}
				}
			}

			req := map[string]any{
				"capture_before_after": beforeAfter,
			}
			if bounces > 0 {
				req["bounces"] = bounces
			}
			if captureSize > 0 {
				req["capture_size"] = captureSize
			}
			resp, err := app.invokeTool(cmd.Context(), "bake_light_probes", req)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			var saved []string
			for idx, img := range resp.GetImages() {
				outPath := ""
				if outDir != "" {
					outPath = filepath.Join(outDir, safePNGName(img.GetLabel(), fmt.Sprintf("probe_%d.png", idx)))
				}
				p, err := saveReturnedPNG(img.GetData(), outPath, "mercury-probe-bake")
				if err != nil {
					return err
				}
				if p != "" {
					saved = append(saved, p)
				}
			}
			if app.JSON {
				var meta map[string]any
				_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
				if meta == nil {
					meta = map[string]any{}
				}
				if len(saved) > 0 {
					meta["saved_images"] = saved
				}
				return app.writeJSON(meta)
			}
			var res struct {
				CaptureCount uint32  `json:"capture_count"`
				Bounces      int     `json:"bounces"`
				CaptureSize  int     `json:"capture_size"`
				ElapsedMs    float64 `json:"elapsed_ms"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &res)
			fmt.Fprintf(app.Stdout, "Baked light probe (#%d, %d bounces, %dpx) in %.2f ms\n",
				res.CaptureCount, res.Bounces, res.CaptureSize, res.ElapsedMs)
			for _, p := range saved {
				fmt.Fprintf(app.Stdout, "Saved PNG: %s\n", p)
			}
			return nil
		},
	}
	bakeCmd.Flags().IntVar(&bounces, "bounces", 0, "Override bounce count (1..4)")
	bakeCmd.Flags().IntVar(&captureSize, "size", 0, "Override cubemap face size (64..1024)")
	bakeCmd.Flags().BoolVar(&beforeAfter, "before-after", false, "Capture before and after viewport PNGs")
	bakeCmd.Flags().StringVar(&outDir, "output-dir", "", "Directory to save before/after PNGs")

	cmd.AddCommand(bakeCmd)
	return cmd
}

func newPanelCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "panel",
		Short: "List and capture Mercury Editor UI panels to PNG",
	}

	listCmd := &cobra.Command{
		Use:   "list",
		Short: "List available Mercury Editor panels and their visibility/sizes",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "capture_editor_panel", map[string]any{
				"panel": "list",
			}, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			var res struct {
				Panels []struct {
					ID      string `json:"id"`
					Caption string `json:"caption"`
					Visible bool   `json:"visible"`
					Width   int    `json:"width"`
					Height  int    `json:"height"`
				} `json:"panels"`
			}
			_ = json.Unmarshal([]byte(raw), &res)
			for _, p := range res.Panels {
				fmt.Fprintf(app.Stdout, "%-20s %-24s visible=%-5v %dx%d\n",
					p.ID, p.Caption, p.Visible, p.Width, p.Height)
			}
			return nil
		},
	}

	var outputPath string
	var includeBase64 bool
	captureCmd := &cobra.Command{
		Use:   "capture [panel_id]",
		Short: "Capture an editor panel (or 'editor' for the full window) to PNG",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			panel := "editor"
			if len(args) == 1 {
				panel = args[0]
			}
			resp, err := app.invokeTool(cmd.Context(), "capture_editor_panel", map[string]any{
				"panel": panel,
			})
			if err != nil {
				return err
			}
			var savedPath string
			if len(resp.GetImages()) > 0 {
				savedPath, err = saveReturnedPNG(resp.GetImages()[0].GetData(), outputPath, "mercury-panel")
				if err != nil {
					return err
				}
			}
			if app.JSON {
				var meta map[string]any
				_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
				if meta == nil {
					meta = map[string]any{}
				}
				if savedPath != "" {
					meta["output_path"] = savedPath
				}
				if includeBase64 && len(resp.GetImages()) > 0 {
					meta["png_base64"] = base64.StdEncoding.EncodeToString(resp.GetImages()[0].GetData())
				}
				return app.writeJSON(meta)
			}
			var meta struct {
				Panel  string `json:"panel"`
				Width  int    `json:"width"`
				Height int    `json:"height"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
			fmt.Fprintf(app.Stdout, "Captured panel %q (%dx%d)\n", meta.Panel, meta.Width, meta.Height)
			if savedPath != "" {
				fmt.Fprintf(app.Stdout, "Saved PNG: %s\n", savedPath)
			}
			return nil
		},
	}
	captureCmd.Flags().StringVarP(&outputPath, "output", "o", "", "Output PNG file path")
	captureCmd.Flags().BoolVar(&includeBase64, "base64", false, "Include base64 PNG in --json output")

	cmd.AddCommand(listCmd, captureCmd)
	return cmd
}

func newProfileCmd(app *App) *cobra.Command {
	var frameSel string
	var topN int
	var minUs float64
	var reset, pause, resume, showTree bool

	cmd := &cobra.Command{
		Use:   "profile",
		Short: "Inspect the live Mercury Editor flamegraph, hotspots, and frame-time percentiles",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			action := "summary"
			switch {
			case reset:
				action = "reset"
			case pause:
				action = "pause"
			case resume:
				action = "resume"
			case showTree:
				action = "frame"
			}
			req := map[string]any{
				"action":          action,
				"top_n":           topN,
				"min_duration_us": minUs,
			}
			if frameSel != "" {
				if n, err := strconv.ParseInt(frameSel, 10, 64); err == nil {
					req["frame"] = n
				} else {
					req["frame"] = frameSel
				}
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "get_editor_flamegraph", req, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if action == "reset" || action == "pause" || action == "resume" {
				fmt.Fprintf(app.Stdout, "Editor profiler: %s\n", action)
				return nil
			}
			type flameNode struct {
				Name       string      `json:"name"`
				Category   string      `json:"category"`
				DurationUs float64     `json:"duration_us"`
				SelfUs     float64     `json:"self_us"`
				PctOfFrame float64     `json:"pct_of_frame"`
				Depth      int         `json:"depth"`
				Children   []flameNode `json:"children"`
			}
			var res struct {
				Recording         bool    `json:"recording"`
				FrameCount        int     `json:"frame_count"`
				AvgMs             float64 `json:"avg_ms"`
				FPS               float64 `json:"fps"`
				P50Ms             float64 `json:"p50_ms"`
				P95Ms             float64 `json:"p95_ms"`
				MaxMs             float64 `json:"max_ms"`
				SlowestFrameIndex uint64  `json:"slowest_frame_index"`
				Hotspots          []struct {
					Name           string  `json:"name"`
					Category       string  `json:"category"`
					AvgSelfMs      float64 `json:"avg_self_ms"`
					AvgTotalMs     float64 `json:"avg_total_ms"`
					MaxMs          float64 `json:"max_ms"`
					PctSelfOfTotal float64 `json:"pct_self_of_total"`
					Calls          uint64  `json:"calls"`
				} `json:"hotspots"`
				SelectedFrame *struct {
					FrameIndex uint64      `json:"frame_index"`
					TotalMs    float64     `json:"total_ms"`
					Flamegraph []flameNode `json:"flamegraph"`
				} `json:"selected_frame"`
			}
			_ = json.Unmarshal([]byte(raw), &res)
			fmt.Fprintf(app.Stdout, "Editor Flamegraph (recording=%v, frames=%d): avg=%.3f ms (%.1f fps), p50=%.3f, p95=%.3f, max=%.3f ms (frame #%d)\n",
				res.Recording, res.FrameCount, res.AvgMs, res.FPS, res.P50Ms, res.P95Ms, res.MaxMs, res.SlowestFrameIndex)
			if len(res.Hotspots) > 0 {
				fmt.Fprintf(app.Stdout, "\nTop Hotspots (by self time):\n")
				fmt.Fprintf(app.Stdout, "  %-28s %-10s %9s %9s %9s %7s\n",
					"SCOPE", "CATEGORY", "SELF ms", "TOTAL ms", "MAX ms", "SELF %")
				for _, h := range res.Hotspots {
					fmt.Fprintf(app.Stdout, "  %-28s %-10s %9.3f %9.3f %9.3f %6.1f%%\n",
						h.Name, h.Category, h.AvgSelfMs, h.AvgTotalMs, h.MaxMs, h.PctSelfOfTotal)
				}
			}
			if showTree && res.SelectedFrame != nil {
				fmt.Fprintf(app.Stdout, "\nFrame #%d (%.3f ms):\n",
					res.SelectedFrame.FrameIndex, res.SelectedFrame.TotalMs)
				var printTree func(nodes []flameNode)
				printTree = func(nodes []flameNode) {
					for _, n := range nodes {
						indent := strings.Repeat("  ", n.Depth+1)
						fmt.Fprintf(app.Stdout, "%s%s [%s] total=%.3f ms self=%.3f ms (%.1f%%)\n",
							indent, n.Name, n.Category, n.DurationUs/1000.0, n.SelfUs/1000.0, n.PctOfFrame)
						printTree(n.Children)
					}
				}
				printTree(res.SelectedFrame.Flamegraph)
			}
			return nil
		},
	}

	cmd.Flags().StringVar(&frameSel, "frame", "latest", "Frame to inspect: latest, slowest, or frame index")
	cmd.Flags().IntVar(&topN, "top", 15, "Number of top hotspots to show")
	cmd.Flags().Float64Var(&minUs, "min-us", 0, "Filter out flamegraph spans shorter than this many microseconds")
	cmd.Flags().BoolVar(&showTree, "tree", false, "Print full hierarchical flamegraph tree for the selected frame")
	cmd.Flags().BoolVar(&reset, "reset", false, "Clear recorded flamegraph history")
	cmd.Flags().BoolVar(&pause, "pause", false, "Pause flamegraph recording")
	cmd.Flags().BoolVar(&resume, "resume", false, "Resume flamegraph recording")
	return cmd
}

func newCrashesCmd(app *App) *cobra.Command {
	var limit int
	var full, markRead, clear bool

	cmd := &cobra.Command{
		Use:   "crashes",
		Short: "Inspect recorded Mercury Editor and Player crash reports",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			action := "list"
			if clear {
				action = "clear"
			} else if markRead {
				action = "mark_read"
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "get_crash_reports", map[string]any{
				"action":       action,
				"limit":        limit,
				"include_text": full || app.JSON,
			}, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if action != "list" {
				fmt.Fprintf(app.Stdout, "Crash reports: %s complete\n", action)
				return nil
			}
			var res struct {
				CrashDir string `json:"crash_dir"`
				Count    int    `json:"count"`
				Reports  []struct {
					Filename  string `json:"filename"`
					Timestamp string `json:"timestamp"`
					Reason    string `json:"reason"`
					Unread    bool   `json:"unread"`
					Report    string `json:"report"`
				} `json:"reports"`
			}
			_ = json.Unmarshal([]byte(raw), &res)
			if res.Count == 0 {
				fmt.Fprintf(app.Stdout, "No crash reports found in %s\n", res.CrashDir)
				return nil
			}
			for i, r := range res.Reports {
				mark := " "
				if r.Unread {
					mark = "*"
				}
				fmt.Fprintf(app.Stdout, "%s %s  [%s]  %s\n", mark, r.Filename, r.Timestamp, r.Reason)
				if full && i == 0 && r.Report != "" {
					fmt.Fprintf(app.Stdout, "\n%s\n", r.Report)
				}
			}
			return nil
		},
	}

	cmd.Flags().IntVar(&limit, "limit", 10, "Maximum number of crash reports to return")
	cmd.Flags().BoolVar(&full, "full", false, "Print full stack trace and breadcrumbs for the latest report")
	cmd.Flags().BoolVar(&markRead, "mark-read", false, "Mark all crash reports as read")
	cmd.Flags().BoolVar(&clear, "clear", false, "Delete all stored crash reports")
	return cmd
}
