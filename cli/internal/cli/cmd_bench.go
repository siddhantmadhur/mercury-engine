// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/bench"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"github.com/spf13/cobra"
)

func newBenchCmd(app *App) *cobra.Command {
	var (
		exe           string
		mapsFlag      string
		warmup        int
		frames        int
		outDir        string
		compareDir    string
		sample        bool
		sampleSeconds int
		headless      bool
		noCapture     bool
	)

	cmd := &cobra.Command{
		Use:   "bench [project-dir-or-mproj]",
		Short: "Run map benchmarks with profiling, captures, and flamegraph reports",
		Long: `Benchmark one or more maps in a Mercury project using fixed-timestep
profiling, collecting FPS, frame percentiles, GPU/backend timings, counters,
screenshots, optional OS CPU call-stack samples, and interactive HTML/SVG
flamegraphs.

Examples:
  mercury bench ../MercuryBenchmarks
  mercury bench ../MercuryBenchmarks --maps sponza,exterior,san_miguel_full --sample
  mercury bench ../MercuryBenchmarks --compare ./baseline_dir`,
		Args: cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			projectPath := "."
			if len(args) == 1 {
				projectPath = args[0]
			}
			nativeCpp := detectNativeCppProject(projectPath)
			var mapList []string
			if mapsFlag != "" {
				for _, m := range strings.Split(mapsFlag, ",") {
					if m = strings.TrimSpace(m); m != "" {
						mapList = append(mapList, m)
					}
				}
			}
			outStream := app.Stdout
			if app.JSON {
				outStream = app.Stderr
			}
			res, err := bench.Run(cmd.Context(), bench.RunOptions{
				ProjectPath:   projectPath,
				Executable:    exe,
				Maps:          mapList,
				Warmup:        warmup,
				Frames:        frames,
				OutputDir:     outDir,
				CompareDir:    compareDir,
				Capture:       !noCapture,
				Headless:      headless,
				Sample:        sample,
				SampleSeconds: sampleSeconds,
				Stdout:        outStream,
			})
			if err != nil {
				outcome := "failed"
				if telemetry.ShouldIgnoreError(err) {
					outcome = "cancelled"
				} else {
					telemetry.LogError(cmd.Context(), "bench", fmt.Sprintf("mercury bench failed: %v", err), map[string]string{
						"stage": "bench",
					})
				}
				telemetry.RecordBenchRun(cmd.Context(), outcome, nativeCpp)
				return err
			}
			telemetry.RecordBenchRun(cmd.Context(), "ok", nativeCpp)
			if app.JSON {
				return app.writeJSON(res)
			}

			fmt.Fprintf(app.Stdout, "\n%-18s %7s %8s %8s %8s %8s %8s %6s %8s\n",
				"MAP", "FPS", "AVG ms", "P95 ms", "GPU ms", "BKND ms", "REND ms", "DRAWS", "LOAD ms")
			fmt.Fprintln(app.Stdout, strings.Repeat("-", 92))
			for _, m := range res.Maps {
				d := m.Data
				fmt.Fprintf(app.Stdout, "%-18s %7.1f %8.2f %8.2f %8.2f %8.2f %8.2f %6.0f %8.0f\n",
					m.Name, d.FPS, d.AvgMs, d.P95Ms,
					d.GPUScopes["gpu_frame"].AvgMs,
					d.CPUScopes["backend_thread"].AvgMs,
					d.CPUScopes["render_scene"].AvgMs,
					d.Counters["draw_calls"], d.LoadMs)
			}
			fmt.Fprintf(app.Stdout, "\nReport: %s\n", res.ReportHTML)
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVar(&exe, "exe", "", "Path to game executable or mercury_player (auto-detected if omitted)")
	f.StringVar(&mapsFlag, "maps", "", "Comma-separated list of map names or res:// paths (default: all maps)")
	f.IntVar(&warmup, "warmup", 60, "Warmup frames skipped after map load")
	f.IntVar(&frames, "frames", 240, "Measured frames per map")
	f.StringVarP(&outDir, "out", "o", "", "Output directory inside project (default: <project>/.mercury/bench/<timestamp>)")
	f.StringVar(&compareDir, "compare", "", "Baseline benchmark directory to compare against")
	f.BoolVar(&sample, "sample", false, "Capture OS CPU call-stack samples (macOS `sample`) for CPU flamegraphs")
	f.IntVar(&sampleSeconds, "sample-seconds", 3, "OS CPU sample duration in seconds")
	f.BoolVar(&headless, "headless", false, "Run player in headless mode")
	f.BoolVar(&noCapture, "no-capture", false, "Skip saving per-map screenshot PNGs")
	return cmd
}

func newFlamegraphCmd(app *App) *cobra.Command {
	var (
		output      string
		svgOut      string
		foldedOut   string
		compareDir  string
		title       string
		includeIdle bool
	)

	cmd := &cobra.Command{
		Use:   "flamegraph <bench.json|sample.txt|folded.txt|bench-dir>",
		Short: "Generate interactive HTML and SVG flamegraphs from Mercury profiles or OS samples",
		Long: `Convert Mercury MERCURY_BENCH_JSON_OUT JSON files, macOS 'sample' captures,
Brendan Gregg folded stacks, or an entire benchmark output directory into
zoomable interactive HTML and standalone SVG flamegraphs.

Examples:
  mercury flamegraph .mercury/bench/latest/sponza.json -o sponza.html --svg sponza.svg
  mercury flamegraph /tmp/sample_exterior.txt -o exterior_cpu.html --folded exterior.folded
  mercury flamegraph .mercury/bench/latest/ --compare .mercury/bench/baseline/`,
		Args: cobra.ExactArgs(1),
		RunE: func(_ *cobra.Command, args []string) error {
			inp := args[0]
			st, err := os.Stat(inp)
			if err != nil {
				return err
			}
			if st.IsDir() {
				outHTML := output
				if outHTML == "" {
					outHTML = filepath.Join(inp, "report.html")
				}
				if err := bench.BuildDirectoryReport(inp, outHTML, compareDir, includeIdle); err != nil {
					return err
				}
				fmt.Fprintf(app.Stdout, "Wrote benchmark report: %s\n", outHTML)
				return nil
			}

			stem := strings.TrimSuffix(filepath.Base(inp), filepath.Ext(inp))
			if title == "" {
				title = stem
			}
			var data *bench.BenchJSON
			var folded map[string]int

			if strings.EqualFold(filepath.Ext(inp), ".json") {
				raw, err := os.ReadFile(inp)
				if err != nil {
					return err
				}
				var b bench.BenchJSON
				if err := json.Unmarshal(raw, &b); err != nil {
					return err
				}
				data = &b
				if svgOut != "" {
					if err := os.WriteFile(svgOut, []byte(bench.RenderSVGFromBench(data, title, "slowest_frame", 1280)), 0o644); err != nil {
						return err
					}
					fmt.Fprintf(app.Stdout, "Wrote SVG flamegraph: %s\n", svgOut)
				}
			} else {
				raw, err := os.ReadFile(inp)
				if err != nil {
					return err
				}
				if strings.Contains(string(raw), "Call graph:") {
					folded, err = bench.ParseMacOSSample(inp, includeIdle)
				} else {
					folded, err = bench.ParseFolded(inp)
				}
				if err != nil {
					return err
				}
				if foldedOut != "" {
					if err := os.WriteFile(foldedOut, []byte(bench.FormatFolded(folded)), 0o644); err != nil {
						return err
					}
					fmt.Fprintf(app.Stdout, "Wrote folded stacks: %s\n", foldedOut)
				}
				if svgOut != "" {
					if err := os.WriteFile(svgOut, []byte(bench.RenderSVGFromFolded(folded, title, 1280)), 0o644); err != nil {
						return err
					}
					fmt.Fprintf(app.Stdout, "Wrote SVG flamegraph: %s\n", svgOut)
				}
			}

			outHTML := output
			if outHTML == "" {
				outHTML = filepath.Join(filepath.Dir(inp), stem+"_flamegraph.html")
			}
			if err := os.WriteFile(outHTML, []byte(bench.RenderInteractiveHTML(title, data, folded)), 0o644); err != nil {
				return err
			}
			fmt.Fprintf(app.Stdout, "Wrote interactive flamegraph: %s\n", outHTML)
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVarP(&output, "output", "o", "", "Output HTML file path")
	f.StringVar(&svgOut, "svg", "", "Also write a standalone SVG flamegraph to this path")
	f.StringVar(&foldedOut, "folded", "", "Also write Brendan Gregg folded stacks (for sample inputs)")
	f.StringVar(&compareDir, "compare", "", "Baseline benchmark directory to compare against (directory mode)")
	f.StringVar(&title, "title", "", "Custom title for the flamegraph")
	f.BoolVar(&includeIdle, "include-idle", false, "Include idle/wait syscalls when parsing OS samples")
	return cmd
}
