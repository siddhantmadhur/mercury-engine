// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package bench runs Mercury Engine map benchmarks with profiling enabled and
// generates standalone SVG and interactive HTML flamegraphs and reports.
package bench

import (
	"context"
	"encoding/json"
	"fmt"
	"html"
	"io"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Span matches Mercury::Profiler::Span in MERCURY_BENCH_JSON_OUT.
type Span struct {
	Name       string  `json:"name"`
	Category   string  `json:"category"`
	StartUs    float64 `json:"start_us"`
	DurationUs float64 `json:"duration_us"`
	Depth      int     `json:"depth"`
	Parent     int     `json:"parent"`
}

// FrameRecord matches Mercury::Profiler::FrameRecord in MERCURY_BENCH_JSON_OUT.
type FrameRecord struct {
	FrameIndex uint64  `json:"frame_index"`
	TotalMs    float64 `json:"total_ms"`
	Spans      []Span  `json:"spans"`
}

// ScopeTiming holds avg/max timing for a CPU or GPU scope.
type ScopeTiming struct {
	AvgMs float64 `json:"avg_ms"`
	MaxMs float64 `json:"max_ms"`
}

// BenchJSON matches the JSON emitted by MERCURY_BENCH_JSON_OUT.
type BenchJSON struct {
	LoadMs       float64                `json:"load_ms"`
	Frames       int                    `json:"frames"`
	AvgMs        float64                `json:"avg_ms"`
	FPS          float64                `json:"fps"`
	P50Ms        float64                `json:"p50_ms"`
	P95Ms        float64                `json:"p95_ms"`
	P99Ms        float64                `json:"p99_ms"`
	MaxMs        float64                `json:"max_ms"`
	CPUScopes    map[string]ScopeTiming `json:"cpu_scopes"`
	GPUScopes    map[string]ScopeTiming `json:"gpu_scopes"`
	Counters     map[string]float64     `json:"counters"`
	SlowestFrame FrameRecord            `json:"slowest_frame"`
	LatestFrame  FrameRecord            `json:"latest_frame"`
}

// MapTarget pairs a human-friendly map stem with its res:// path.
type MapTarget struct {
	Name    string `json:"name"`
	ResPath string `json:"res_path"`
}

// MapResult captures the output of benchmarking one map.
type MapResult struct {
	Name           string    `json:"name"`
	ResPath        string    `json:"res_path"`
	Data           BenchJSON `json:"data"`
	JSONPath       string    `json:"json_path"`
	CapturePath    string    `json:"capture_path,omitempty"`
	SamplePath     string    `json:"sample_path,omitempty"`
	FlamegraphHTML string    `json:"flamegraph_html,omitempty"`
	FlamegraphSVG  string    `json:"flamegraph_svg,omitempty"`
}

// RunOptions configures a benchmark suite run.
type RunOptions struct {
	ProjectPath   string
	Executable    string
	Maps          []string
	Warmup        int
	Frames        int
	OutputDir     string
	CompareDir    string
	Capture       bool
	Headless      bool
	Sample        bool
	SampleSeconds int
	Stdout        io.Writer
}

// RunResult summarizes a completed benchmark run.
type RunResult struct {
	ProjectRoot string      `json:"project_root"`
	ProjectFile string      `json:"project_file"`
	Executable  string      `json:"executable"`
	OutputDir   string      `json:"output_dir"`
	ReportHTML  string      `json:"report_html"`
	Maps        []MapResult `json:"maps"`
}

// ResolveProject resolves a project directory or .mproj file into (root, mprojPath).
func ResolveProject(projectArg string) (string, string, error) {
	if projectArg == "" {
		projectArg = "."
	}
	abs, err := filepath.Abs(projectArg)
	if err != nil {
		return "", "", err
	}
	info, err := os.Stat(abs)
	if err != nil {
		return "", "", fmt.Errorf("project not found: %w", err)
	}
	if !info.IsDir() {
		if !strings.HasSuffix(strings.ToLower(abs), ".mproj") {
			return "", "", fmt.Errorf("%s is not a .mproj file", abs)
		}
		return filepath.Dir(abs), abs, nil
	}
	matches, err := filepath.Glob(filepath.Join(abs, "*.mproj"))
	if err != nil || len(matches) == 0 {
		return "", "", fmt.Errorf("no .mproj file found in %s", abs)
	}
	sort.Strings(matches)
	return abs, matches[0], nil
}

// ResolveExecutable finds the best executable for benchmarking a project.
func ResolveExecutable(projectRoot, explicit string) (string, error) {
	if explicit != "" {
		abs, err := filepath.Abs(explicit)
		if err != nil {
			return "", err
		}
		if st, err := os.Stat(abs); err != nil || st.IsDir() {
			return "", fmt.Errorf("executable not found: %s", abs)
		}
		return abs, nil
	}
	for _, cfg := range []string{"release", "relwithdebinfo", "debug"} {
		binDir := filepath.Join(projectRoot, ".mercury", "build", cfg, "bin")
		entries, err := os.ReadDir(binDir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			if e.IsDir() || strings.HasSuffix(e.Name(), ".dSYM") {
				continue
			}
			full := filepath.Join(binDir, e.Name())
			if info, err := e.Info(); err == nil && info.Mode()&0111 != 0 {
				return full, nil
			}
		}
	}
	// Check mercury_player next to the mercury CLI executable.
	if self, err := os.Executable(); err == nil {
		player := filepath.Join(filepath.Dir(self), "mercury_player")
		if runtime.GOOS == "windows" {
			player += ".exe"
		}
		if st, err := os.Stat(player); err == nil && !st.IsDir() {
			return player, nil
		}
	}
	return "", fmt.Errorf("could not find built game binary in %s/.mercury/build/*/bin or mercury_player; build first or pass --exe", projectRoot)
}

// DiscoverMaps lists available maps in a project (filtering by requested names if given).
func DiscoverMaps(projectRoot string, requested []string) ([]MapTarget, error) {
	found := map[string]string{}
	dirs := []struct {
		dir    string
		prefix string
	}{
		{filepath.Join(projectRoot, "Content", "Maps"), "res://Content/Maps"},
		{filepath.Join(projectRoot, "maps"), "res://maps"},
	}
	for _, d := range dirs {
		entries, err := os.ReadDir(d.dir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			if e.IsDir() || !strings.HasSuffix(strings.ToLower(e.Name()), ".mmap") {
				continue
			}
			stem := strings.TrimSuffix(e.Name(), filepath.Ext(e.Name()))
			if _, exists := found[stem]; !exists {
				found[stem] = d.prefix + "/" + e.Name()
			}
		}
	}

	if len(requested) == 0 {
		names := make([]string, 0, len(found))
		hasMain := false
		for n := range found {
			if n == "main" {
				hasMain = true
				continue
			}
			names = append(names, n)
		}
		sort.Strings(names)
		if hasMain {
			names = append(names, "main")
		}
		out := make([]MapTarget, 0, len(names))
		for _, n := range names {
			out = append(out, MapTarget{Name: n, ResPath: found[n]})
		}
		if len(out) == 0 {
			return nil, fmt.Errorf("no .mmap files found in %s", projectRoot)
		}
		return out, nil
	}

	out := make([]MapTarget, 0, len(requested))
	for _, item := range requested {
		item = strings.TrimSpace(item)
		if item == "" {
			continue
		}
		if strings.HasPrefix(item, "res://") {
			base := filepath.Base(strings.TrimPrefix(item, "res://"))
			stem := strings.TrimSuffix(base, filepath.Ext(base))
			out = append(out, MapTarget{Name: stem, ResPath: item})
			continue
		}
		stem := strings.TrimSuffix(item, ".mmap")
		if resPath, ok := found[stem]; ok {
			out = append(out, MapTarget{Name: stem, ResPath: resPath})
			continue
		}
		avail := make([]string, 0, len(found))
		for k := range found {
			avail = append(avail, k)
		}
		sort.Strings(avail)
		return nil, fmt.Errorf("map %q not found (available: %s)", item, strings.Join(avail, ", "))
	}
	return out, nil
}

// Run executes the benchmark suite and writes JSON, captures, SVG/HTML flamegraphs, and report.html.
func Run(ctx context.Context, opts RunOptions) (*RunResult, error) {
	if opts.Warmup <= 0 {
		opts.Warmup = 60
	}
	if opts.Frames <= 0 {
		opts.Frames = 240
	}
	if opts.SampleSeconds <= 0 {
		opts.SampleSeconds = 3
	}
	outW := opts.Stdout
	if outW == nil {
		outW = io.Discard
	}

	projectRoot, mproj, err := ResolveProject(opts.ProjectPath)
	if err != nil {
		return nil, err
	}
	exe, err := ResolveExecutable(projectRoot, opts.Executable)
	if err != nil {
		return nil, err
	}
	maps, err := DiscoverMaps(projectRoot, opts.Maps)
	if err != nil {
		return nil, err
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}

	stamp := time.Now().Format("20060102-150405")
	stageDir, internalDir, err := resolveOutputDirs(projectRoot, opts.OutputDir, stamp)
	if err != nil {
		return nil, err
	}
	if err := os.MkdirAll(internalDir, 0o755); err != nil {
		return nil, fmt.Errorf("create benchmark output dir: %w", err)
	}
	if stageDir != internalDir {
		if err := os.MkdirAll(stageDir, 0o755); err != nil {
			return nil, fmt.Errorf("create benchmark staging dir: %w", err)
		}
		defer func() { _ = os.RemoveAll(stageDir) }()
	}

	relDir, err := filepath.Rel(projectRoot, stageDir)
	if err != nil {
		return nil, err
	}

	fmt.Fprintf(outW, "Project:    %s\nExecutable: %s\nOutput:     %s\n\n", mproj, exe, internalDir)

	res := &RunResult{
		ProjectRoot: projectRoot,
		ProjectFile: mproj,
		Executable:  exe,
		OutputDir:   internalDir,
	}

	for _, m := range maps {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		fmt.Fprintf(outW, "==> %s (%s) ...\n", m.Name, m.ResPath)
		txtRel := filepath.Join(relDir, m.Name+".txt")
		jsonRel := filepath.Join(relDir, m.Name+".json")
		pngRel := filepath.Join(relDir, m.Name+".png")
		logPath := filepath.Join(internalDir, m.Name+".log")

		args := []string{mproj, "--map", m.ResPath, "--no-crash-reporting"}
		if opts.Headless {
			args = append(args, "--headless")
		}
		cmd := exec.CommandContext(ctx, exe, args...)
		env := append(os.Environ(),
			"MERCURY_FIXED_DT=1",
			"MERCURY_VSYNC=0",
			fmt.Sprintf("MERCURY_BENCH_WARMUP=%d", opts.Warmup),
			fmt.Sprintf("MERCURY_BENCH_FRAMES=%d", opts.Frames),
			"MERCURY_BENCH_OUT="+txtRel,
			"MERCURY_BENCH_JSON_OUT="+jsonRel,
		)
		if opts.Capture {
			env = append(env, "MERCURY_BENCH_CAPTURE="+pngRel)
		}
		cmd.Env = env

		logFile, err := os.Create(logPath)
		if err != nil {
			return nil, err
		}
		cmd.Stdout = logFile
		cmd.Stderr = logFile

		if err := cmd.Start(); err != nil {
			_ = logFile.Close()
			return nil, fmt.Errorf("start %s: %w", m.Name, err)
		}

		var sampleCmd *exec.Cmd
		samplePath := ""
		if opts.Sample && runtime.GOOS == "darwin" {
			if sampler, err := exec.LookPath("sample"); err == nil {
				time.Sleep(1 * time.Second)
				if cmd.Process != nil {
					samplePath = filepath.Join(internalDir, m.Name+".sample.txt")
					sampleCmd = exec.CommandContext(ctx, sampler, strconv.Itoa(cmd.Process.Pid), strconv.Itoa(opts.SampleSeconds), "-f", samplePath)
					_ = sampleCmd.Start()
				}
			}
		}

		runErr := cmd.Wait()
		if sampleCmd != nil {
			_ = sampleCmd.Wait()
		}
		_ = logFile.Close()

		if stageDir != internalDir {
			for _, ext := range []string{".txt", ".json", ".png"} {
				src := filepath.Join(stageDir, m.Name+ext)
				if _, err := os.Stat(src); err == nil {
					if err := moveFile(src, filepath.Join(internalDir, m.Name+ext)); err != nil {
						return nil, err
					}
				}
			}
		}

		jsonAbs := filepath.Join(internalDir, m.Name+".json")
		raw, readErr := os.ReadFile(jsonAbs)
		if runErr != nil || readErr != nil {
			if err := ctx.Err(); err != nil {
				return nil, err
			}
			fmt.Fprintf(outW, "    [FAILED] see %s\n", logPath)
			continue
		}
		var data BenchJSON
		if err := json.Unmarshal(raw, &data); err != nil {
			return nil, fmt.Errorf("parse %s: %w", jsonAbs, err)
		}

		var folded map[string]int
		if samplePath != "" {
			if f, err := ParseMacOSSample(samplePath, false); err == nil && len(f) > 0 {
				folded = f
				if err := os.WriteFile(filepath.Join(internalDir, m.Name+"_cpu_flamegraph.svg"), []byte(RenderSVGFromFolded(folded, m.Name+" CPU Call-Stack Flamegraph", 1280)), 0o644); err != nil {
					return nil, fmt.Errorf("write CPU flamegraph SVG: %w", err)
				}
			}
		}

		fgHTML := filepath.Join(internalDir, m.Name+"_flamegraph.html")
		fgSVG := filepath.Join(internalDir, m.Name+"_flamegraph.svg")
		if err := os.WriteFile(fgSVG, []byte(RenderSVGFromBench(&data, m.Name, "slowest_frame", 1280)), 0o644); err != nil {
			return nil, fmt.Errorf("write flamegraph SVG: %w", err)
		}
		if err := os.WriteFile(fgHTML, []byte(RenderInteractiveHTML(m.Name, &data, folded)), 0o644); err != nil {
			return nil, fmt.Errorf("write flamegraph HTML: %w", err)
		}

		mr := MapResult{
			Name:           m.Name,
			ResPath:        m.ResPath,
			Data:           data,
			JSONPath:       jsonAbs,
			FlamegraphHTML: fgHTML,
			FlamegraphSVG:  fgSVG,
		}
		if opts.Capture {
			if _, err := os.Stat(filepath.Join(internalDir, m.Name+".png")); err == nil {
				mr.CapturePath = filepath.Join(internalDir, m.Name+".png")
			}
		}
		if samplePath != "" {
			mr.SamplePath = samplePath
		}
		res.Maps = append(res.Maps, mr)

		gpuMs := data.GPUScopes["gpu_frame"].AvgMs
		fmt.Fprintf(outW, "    %.1f fps | avg %.2f ms | gpu %.2f ms | draws %.0f\n",
			data.FPS, data.AvgMs, gpuMs, data.Counters["draw_calls"])
	}

	if len(res.Maps) == 0 {
		return nil, fmt.Errorf("no maps produced benchmark output")
	}

	reportPath := filepath.Join(internalDir, "report.html")
	if err := BuildDirectoryReport(internalDir, reportPath, opts.CompareDir, false); err != nil {
		return nil, err
	}
	res.ReportHTML = reportPath
	return res, nil
}

// ---------------------------------------------------------------------------
// Flamegraph parsing & rendering (Engine JSON, macOS sample, folded stacks)
// ---------------------------------------------------------------------------

var idlePatterns = []string{
	"__psynch_cvwait",
	"semaphore_wait_trap",
	"semaphore_timedwait_trap",
	"semaphore_wait_signal_trap",
	"__workq_kernreturn",
	"mach_msg2_trap",
	"mach_msg_trap",
	"__semwait_signal",
	"kevent",
	"kevent_id",
	"kevent64",
	"std::this_thread::sleep_for",
	"nanosleep",
	"__ulock_wait",
}

var categoryColors = map[string]string{
	"render":  "#4f8ef7",
	"gpu":     "#e85d75",
	"sync":    "#e5a93c",
	"physics": "#50c878",
	"script":  "#a77bfa",
	"ui":      "#36c2cf",
	"input":   "#f08c42",
	"cpu":     "#7a8da8",
}

func colorForName(name, cat string) string {
	if c, ok := categoryColors[cat]; ok {
		return c
	}
	low := strings.ToLower(name)
	switch {
	case strings.Contains(low, "moltenvk") || strings.Contains(low, "mvk") || strings.Contains(low, "vk"):
		return "#e06c75"
	case strings.Contains(low, "agx") || strings.Contains(low, "metal") || strings.Contains(low, "iogpu"):
		return "#d19a66"
	case strings.Contains(low, "filament"):
		return "#61afef"
	case strings.Contains(low, "mercury"):
		return "#98c379"
	case strings.Contains(low, "vma") || strings.Contains(low, "malloc") || strings.Contains(low, "alloc"):
		return "#c678dd"
	}
	var h uint32
	for i := 0; i < len(name); i++ {
		h = h*31 + uint32(name[i])
	}
	return fmt.Sprintf("hsl(%d, 58%%, 54%%)", h%360)
}

var (
	reThreadLine = regexp.MustCompile(`^\s*(\d+)\s+Thread_(\S+)(.*)$`)
	reStackLine  = regexp.MustCompile(`^([\s|+!:]*?)(\d+)\s+(.*)$`)
	reAddrSuffix = regexp.MustCompile(`\s+(?:\+\s+\d+\s+)?\[0x[0-9a-fA-F,]+\].*$`)
)

// ParseMacOSSample parses a macOS `sample` call-graph text file into folded stacks.
func ParseMacOSSample(path string, includeIdle bool) (map[string]int, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	lines := strings.Split(string(raw), "\n")
	type entry struct {
		indent   int
		label    string
		total    int
		childSum int
	}
	var stack []entry
	folded := map[string]int{}
	inGraph := false

	isIdle := func(lbl string) bool {
		for _, p := range idlePatterns {
			if strings.Contains(lbl, p) {
				return true
			}
		}
		return false
	}

	flush := func(targetIndent int) {
		for len(stack) > 0 && stack[len(stack)-1].indent >= targetIndent {
			top := stack[len(stack)-1]
			stack = stack[:len(stack)-1]
			self := top.total - top.childSum
			if self > 0 && (includeIdle || !isIdle(top.label)) {
				parts := make([]string, 0, len(stack)+1)
				for _, s := range stack {
					parts = append(parts, s.label)
				}
				parts = append(parts, top.label)
				key := strings.Join(parts, ";")
				folded[key] += self
			}
		}
	}

	for _, line := range lines {
		if strings.HasPrefix(line, "Call graph:") {
			inGraph = true
			continue
		}
		if !inGraph {
			continue
		}
		if strings.HasPrefix(line, "Total number in stack") || strings.HasPrefix(line, "Sort by top of stack") {
			flush(-1)
			break
		}
		if strings.TrimSpace(line) == "" {
			continue
		}
		if tm := reThreadLine.FindStringSubmatch(line); tm != nil {
			flush(-1)
			cnt, _ := strconv.Atoi(tm[1])
			lbl := "Thread_" + tm[2] + strings.TrimSpace(tm[3])
			if len(lbl) > 80 {
				lbl = lbl[:77] + "..."
			}
			stack = append(stack, entry{indent: 0, label: lbl, total: cnt})
			continue
		}
		if m := reStackLine.FindStringSubmatch(line); m != nil {
			indent := len(m[1])
			cnt, _ := strconv.Atoi(m[2])
			lbl := strings.TrimSpace(reAddrSuffix.ReplaceAllString(m[3], ""))
			lbl = strings.ReplaceAll(lbl, ";", ",")
			if len(lbl) > 140 {
				lbl = lbl[:137] + "..."
			}
			flush(indent)
			if len(stack) > 0 {
				stack[len(stack)-1].childSum += cnt
			}
			stack = append(stack, entry{indent: indent, label: lbl, total: cnt})
		}
	}
	flush(-1)
	return folded, nil
}

// ParseFolded reads a Brendan Gregg folded stack file (`frame1;frame2 123`).
func ParseFolded(path string) (map[string]int, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	folded := map[string]int{}
	for _, line := range strings.Split(string(raw), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		idx := strings.LastIndexByte(line, ' ')
		if idx <= 0 {
			continue
		}
		cnt, err := strconv.Atoi(strings.TrimSpace(line[idx+1:]))
		if err == nil && cnt > 0 {
			folded[line[:idx]] += cnt
		}
	}
	return folded, nil
}

// FormatFolded formats folded stacks sorted by descending count.
func FormatFolded(folded map[string]int) string {
	type kv struct {
		k string
		v int
	}
	list := make([]kv, 0, len(folded))
	for k, v := range folded {
		list = append(list, kv{k, v})
	}
	sort.Slice(list, func(i, j int) bool {
		if list[i].v != list[j].v {
			return list[i].v > list[j].v
		}
		return list[i].k < list[j].k
	})
	var sb strings.Builder
	for _, item := range list {
		fmt.Fprintf(&sb, "%s %d\n", item.k, item.v)
	}
	return sb.String()
}

// RenderSVGFromFolded builds a standalone SVG flamegraph from folded call stacks.
func RenderSVGFromFolded(folded map[string]int, title string, width int) string {
	type node struct {
		name     string
		value    int
		children map[string]*node
	}
	root := &node{name: "all", children: map[string]*node{}}
	for st, cnt := range folded {
		if cnt <= 0 {
			continue
		}
		cur := root
		cur.value += cnt
		for _, frame := range strings.Split(st, ";") {
			frame = strings.TrimSpace(frame)
			if frame == "" {
				frame = "?"
			}
			nxt := cur.children[frame]
			if nxt == nil {
				nxt = &node{name: frame, children: map[string]*node{}}
				cur.children[frame] = nxt
			}
			nxt.value += cnt
			cur = nxt
		}
	}
	if root.value == 0 {
		return fmt.Sprintf(`<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="120"><rect width="100%%" height="100%%" fill="#0f1420"/><text x="20" y="60" fill="#e6edf7" font-family="monospace" font-size="15">%s (no active samples)</text></svg>`, width, html.EscapeString(title))
	}
	type rect struct {
		depth int
		x0    int
		x1    int
		name  string
		val   int
	}
	var rects []rect
	maxDepth := 0
	var walk func(n *node, depth, x int)
	walk = func(n *node, depth, x int) {
		if depth > maxDepth {
			maxDepth = depth
		}
		rects = append(rects, rect{depth, x, x + n.value, n.name, n.value})
		kids := make([]*node, 0, len(n.children))
		for _, k := range n.children {
			kids = append(kids, k)
		}
		sort.Slice(kids, func(i, j int) bool {
			if kids[i].value != kids[j].value {
				return kids[i].value > kids[j].value
			}
			return kids[i].name < kids[j].name
		})
		cx := x
		for _, k := range kids {
			walk(k, depth+1, cx)
			cx += k.value
		}
	}
	walk(root, 0, 0)

	rowH := 20
	padTop, padBot := 44, 24
	height := padTop + (maxDepth+1)*rowH + padBot
	innerW := float64(width - 24)
	total := float64(root.value)
	var sb strings.Builder
	fmt.Fprintf(&sb, `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" width="%d" height="%d">`, width, height, width, height)
	sb.WriteString(`<style>text{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:11px;pointer-events:none} rect.f:hover{stroke:#fff;stroke-width:1.2}</style>`)
	fmt.Fprintf(&sb, `<rect width="%d" height="%d" fill="#0f1420"/>`, width, height)
	fmt.Fprintf(&sb, `<text x="14" y="26" fill="#e6edf7" font-size="15" font-weight="bold">%s — %d samples</text>`, html.EscapeString(title), root.value)
	for _, r := range rects {
		rx := 12.0 + (float64(r.x0)/total)*innerW
		rw := (float64(r.x1-r.x0) / total) * innerW
		if rw < 0.7 {
			continue
		}
		ry := float64(height - padBot - (r.depth+1)*rowH)
		pct := 100.0 * float64(r.val) / total
		col := colorForName(r.name, "")
		tip := fmt.Sprintf("%s (%d samples, %.2f%%)", r.name, r.val, pct)
		fmt.Fprintf(&sb, `<g><title>%s</title><rect class="f" x="%.2f" y="%.1f" width="%.2f" height="%d" rx="2" fill="%s"/>`,
			html.EscapeString(tip), rx, ry, math.Max(rw-0.5, 0.5), rowH-2, col)
		if rw > 42 {
			maxChars := int((rw - 8) / 6.7)
			if maxChars < 3 {
				maxChars = 3
			}
			lbl := r.name
			if len(lbl) > maxChars {
				lbl = lbl[:maxChars-1] + "…"
			}
			fmt.Fprintf(&sb, `<text x="%.2f" y="%.1f" fill="#0b0f18">%s</text>`, rx+4, ry+13, html.EscapeString(lbl))
		}
		sb.WriteString(`</g>`)
	}
	sb.WriteString(`</svg>`)
	return sb.String()
}

// RenderSVGFromBench builds a standalone SVG flamegraph from a Mercury benchmark JSON file.
func RenderSVGFromBench(data *BenchJSON, title, which string, width int) string {
	fr := data.SlowestFrame
	if which == "latest_frame" || len(fr.Spans) == 0 {
		fr = data.LatestFrame
		which = "latest_frame"
	}
	totalUs := math.Max(fr.TotalMs*1000.0, 1.0)
	maxDepth := 0
	for _, sp := range fr.Spans {
		if end := sp.StartUs + sp.DurationUs; end > totalUs {
			totalUs = end
		}
		if sp.Depth > maxDepth {
			maxDepth = sp.Depth
		}
	}
	rowH := 24
	padTop, padBot := 48, 24
	height := padTop + (maxDepth+2)*rowH + padBot
	innerW := float64(width - 24)
	var sb strings.Builder
	fmt.Fprintf(&sb, `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" width="%d" height="%d">`, width, height, width, height)
	sb.WriteString(`<style>text{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:11px;pointer-events:none} rect.f:hover{stroke:#fff;stroke-width:1.2}</style>`)
	fmt.Fprintf(&sb, `<rect width="%d" height="%d" fill="#0f1420"/>`, width, height)
	fmt.Fprintf(&sb, `<text x="14" y="28" fill="#e6edf7" font-size="15" font-weight="bold">%s (%s: frame #%d, %.3f ms, avg %.1f fps)</text>`,
		html.EscapeString(title), html.EscapeString(which), fr.FrameIndex, fr.TotalMs, data.FPS)
	fmt.Fprintf(&sb, `<g><title>Frame total: %.3f ms</title><rect class="f" x="12" y="%d" width="%.1f" height="%d" rx="3" fill="#2b354f"/><text x="18" y="%d" fill="#e6edf7">Frame #%d (%.3f ms)</text></g>`,
		totalUs/1000.0, padTop, innerW, rowH-2, padTop+15, fr.FrameIndex, totalUs/1000.0)
	for _, sp := range fr.Spans {
		rx := 12.0 + (sp.StartUs/totalUs)*innerW
		rw := (sp.DurationUs / totalUs) * innerW
		if rw < 0.8 {
			continue
		}
		ry := float64(padTop + (sp.Depth+1)*rowH)
		col := colorForName(sp.Name, sp.Category)
		pct := 100.0 * sp.DurationUs / totalUs
		tip := fmt.Sprintf("%s [%s] — %.3f ms (%.1f%%)", sp.Name, sp.Category, sp.DurationUs/1000.0, pct)
		fmt.Fprintf(&sb, `<g><title>%s</title><rect class="f" x="%.2f" y="%.1f" width="%.2f" height="%d" rx="2" fill="%s"/>`,
			html.EscapeString(tip), rx, ry, math.Max(rw-0.6, 0.8), rowH-2, col)
		if rw > 44 {
			maxChars := int((rw - 8) / 6.7)
			if maxChars < 3 {
				maxChars = 3
			}
			lbl := fmt.Sprintf("%s (%.2fms)", sp.Name, sp.DurationUs/1000.0)
			if len(lbl) > maxChars {
				lbl = sp.Name
				if len(lbl) > maxChars {
					lbl = lbl[:maxChars-1] + "…"
				}
			}
			fmt.Fprintf(&sb, `<text x="%.2f" y="%.1f" fill="#0b0f18">%s</text>`, rx+4, ry+15, html.EscapeString(lbl))
		}
		sb.WriteString(`</g>`)
	}
	sb.WriteString(`</svg>`)
	return sb.String()
}

// RenderInteractiveHTML generates a self-contained zoomable/searchable HTML flamegraph.
func RenderInteractiveHTML(title string, data *BenchJSON, folded map[string]int) string {
	type payload struct {
		Title  string         `json:"title"`
		Bench  *BenchJSON     `json:"bench"`
		Folded map[string]int `json:"folded"`
	}
	pBytes, _ := json.Marshal(payload{Title: title, Bench: data, Folded: folded})
	pJSON := strings.ReplaceAll(string(pBytes), "</", `<\/`)
	catBytes, _ := json.Marshal(categoryColors)
	return fmt.Sprintf(`<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"/>
<title>%s — Mercury Flamegraph</title>
<style>
  * { box-sizing: border-box; }
  body { margin: 0; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; background: #0c101a; color: #e2e8f0; }
  header { padding: 16px 24px; background: #131929; border-bottom: 1px solid #232d45; display: flex; flex-wrap: wrap; gap: 12px; align-items: center; justify-content: space-between; }
  h1 { margin: 0; font-size: 18px; }
  .controls { display: flex; gap: 8px; }
  input, button { background: #1b2438; color: #e2e8f0; border: 1px solid #303d5c; border-radius: 6px; padding: 6px 10px; font-size: 13px; }
  button { cursor: pointer; } button:hover { background: #26334f; }
  main { padding: 18px 24px; max-width: 1600px; margin: 0 auto; }
  .cards { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 10px; margin-bottom: 18px; }
  .card { background: #131929; border: 1px solid #232d45; border-radius: 8px; padding: 10px 14px; }
  .card .label { font-size: 11px; color: #8c9bb8; text-transform: uppercase; letter-spacing: 0.05em; }
  .card .val { font-size: 20px; font-weight: 700; margin-top: 2px; font-variant-numeric: tabular-nums; }
  .panel { background: #131929; border: 1px solid #232d45; border-radius: 10px; padding: 14px; margin-bottom: 18px; }
  .panel h2 { margin: 0 0 10px 0; font-size: 14px; color: #9db2d4; text-transform: uppercase; letter-spacing: 0.05em; }
  #tooltip { position: fixed; pointer-events: none; background: rgba(10,14,24,0.95); border: 1px solid #4f8ef7; border-radius: 6px; padding: 6px 10px; font-size: 12px; font-family: ui-monospace, monospace; display: none; z-index: 999; max-width: 560px; word-break: break-word; }
  canvas { width: 100%%; display: block; border-radius: 6px; cursor: pointer; }
  table { width: 100%%; border-collapse: collapse; font-size: 13px; font-variant-numeric: tabular-nums; }
  th, td { padding: 6px 10px; border-bottom: 1px solid #1e2840; text-align: left; }
  th { color: #8c9bb8; font-weight: 600; }
  td.num, th.num { text-align: right; }
</style></head><body>
<header><h1>%s</h1><div class="controls"><input id="search" type="text" placeholder="Search scope / symbol..."/><button id="resetZoom">Reset Zoom</button></div></header>
<main id="app"></main><div id="tooltip"></div>
<script>
const DATA = %s;
const CAT_COLORS = %s;
const tip = document.getElementById('tooltip');
let searchQuery = '';
function hashColor(name, cat) {
  if (cat && CAT_COLORS[cat]) return CAT_COLORS[cat];
  const l = name.toLowerCase();
  if (l.includes('moltenvk') || l.includes('mvk') || l.includes('vk')) return '#e06c75';
  if (l.includes('agx') || l.includes('metal') || l.includes('iogpu')) return '#d19a66';
  if (l.includes('filament')) return '#61afef';
  if (l.includes('mercury')) return '#98c379';
  if (l.includes('vma') || l.includes('malloc')) return '#c678dd';
  let h = 0; for (let i=0;i<name.length;i++) h = (h*31 + name.charCodeAt(i))|0;
  return 'hsl(' + (Math.abs(h)%%360) + ',58%%,54%%)';
}
function drawFlameCanvas(canvas, items, total, unitLabel, bottomUp) {
  const dpr = window.devicePixelRatio || 1;
  const maxDepth = items.reduce((m, r) => Math.max(m, r.depth), 0);
  const rowH = 22, cssH = Math.max(120, (maxDepth + 2) * rowH + 16);
  const cssW = canvas.parentElement.clientWidth - 28;
  canvas.style.width = cssW + 'px'; canvas.style.height = cssH + 'px';
  canvas.width = Math.floor(cssW * dpr); canvas.height = Math.floor(cssH * dpr);
  const ctx = canvas.getContext('2d'); ctx.scale(dpr, dpr);
  let viewStart = 0, viewEnd = total, renderedRects = [];
  function render() {
    ctx.fillStyle = '#0f1420'; ctx.fillRect(0, 0, cssW, cssH);
    const span = Math.max(viewEnd - viewStart, 1e-9);
    renderedRects = [];
    ctx.font = '11px ui-monospace, SFMono-Regular, Menlo, monospace';
    for (const r of items) {
      if (r.x1 <= viewStart || r.x0 >= viewEnd) continue;
      const x = Math.max(0, (r.x0 - viewStart) / span * cssW);
      const x2 = Math.min(cssW, (r.x1 - viewStart) / span * cssW);
      const w = x2 - x; if (w < 0.7) continue;
      const y = bottomUp ? (cssH - 8 - (r.depth + 1) * rowH) : (8 + r.depth * rowH);
      const matched = searchQuery && r.name.toLowerCase().includes(searchQuery);
      ctx.fillStyle = matched ? '#ff38b8' : (searchQuery ? '#2d374e' : hashColor(r.name, r.cat));
      ctx.fillRect(x, y, Math.max(w - 0.8, 0.8), rowH - 2);
      if (w > 42) {
        ctx.fillStyle = matched ? '#fff' : (searchQuery ? '#8a99b8' : '#0a0f1a');
        const maxChars = Math.floor((w - 8) / 6.7);
        let label = r.name; if (label.length > maxChars) label = label.slice(0, Math.max(1, maxChars - 1)) + '…';
        ctx.fillText(label, x + 4, y + 14);
      }
      renderedRects.push({ x, y, w, h: rowH - 2, r });
    }
  }
  canvas.addEventListener('mousemove', e => {
    const rect = canvas.getBoundingClientRect();
    const mx = e.clientX - rect.left, my = e.clientY - rect.top;
    const hit = renderedRects.find(b => mx >= b.x && mx <= b.x + b.w && my >= b.y && my <= b.y + b.h);
    if (!hit) { tip.style.display = 'none'; return; }
    const val = hit.r.x1 - hit.r.x0;
    tip.textContent = hit.r.name + (hit.r.cat ? ' ['+hit.r.cat+']' : '') + ' — ' + unitLabel(val) + ' (' + (100*val/total).toFixed(2) + '%%)';
    tip.style.display = 'block'; tip.style.left = Math.min(window.innerWidth - 360, e.clientX + 14) + 'px'; tip.style.top = (e.clientY + 14) + 'px';
  });
  canvas.addEventListener('mouseleave', () => tip.style.display = 'none');
  canvas.addEventListener('click', e => {
    const rect = canvas.getBoundingClientRect();
    const mx = e.clientX - rect.left, my = e.clientY - rect.top;
    const hit = renderedRects.find(b => mx >= b.x && mx <= b.x + b.w && my >= b.y && my <= b.y + b.h);
    if (hit) { viewStart = hit.r.x0; viewEnd = hit.r.x1; render(); }
  });
  document.getElementById('resetZoom').addEventListener('click', () => { viewStart = 0; viewEnd = total; render(); });
  document.getElementById('search').addEventListener('input', e => { searchQuery = e.target.value.trim().toLowerCase(); render(); });
  render();
}
const app = document.getElementById('app');
if (DATA.bench) {
  const b = DATA.bench;
  const gpu = (b.gpu_scopes && b.gpu_scopes.gpu_frame) ? b.gpu_scopes.gpu_frame.avg_ms : 0;
  const bknd = (b.cpu_scopes && b.cpu_scopes.backend_thread) ? b.cpu_scopes.backend_thread.avg_ms : 0;
  const cards = [
    ['FPS', (b.fps||0).toFixed(1)], ['Avg Frame', (b.avg_ms||0).toFixed(2)+' ms'],
    ['P95 / Max', (b.p95_ms||0).toFixed(2)+' / '+(b.max_ms||0).toFixed(2)+' ms'],
    ['GPU Frame', gpu.toFixed(2)+' ms'], ['Backend Thread', bknd.toFixed(2)+' ms'],
    ['Draw Calls', Math.round((b.counters||{}).draw_calls||0)], ['Load Time', Math.round(b.load_ms||0)+' ms'],
  ];
  const ce = document.createElement('div'); ce.className = 'cards';
  ce.innerHTML = cards.map(([l,v]) => '<div class="card"><div class="label">'+l+'</div><div class="val">'+v+'</div></div>').join('');
  app.appendChild(ce);
  for (const key of ['slowest_frame', 'latest_frame']) {
    const fr = b[key]; if (!fr || !fr.spans || !fr.spans.length) continue;
    const p = document.createElement('div'); p.className = 'panel';
    p.innerHTML = '<h2>Engine Span Flamegraph — '+key.replace('_',' ')+' (Frame #'+fr.frame_index+', '+fr.total_ms.toFixed(3)+' ms) — click to zoom</h2><canvas></canvas>';
    app.appendChild(p);
    let total = Math.max(fr.total_ms*1000, 1);
    for (const s of fr.spans) total = Math.max(total, s.start_us + s.duration_us);
    const items = [{ depth: 0, x0: 0, x1: total, name: 'Frame #'+fr.frame_index, cat: 'cpu' }];
    for (const s of fr.spans) items.push({ depth: s.depth+1, x0: s.start_us, x1: s.start_us+s.duration_us, name: s.name, cat: s.category });
    drawFlameCanvas(p.querySelector('canvas'), items, total, v => (v/1000).toFixed(3)+' ms', false);
  }
}
if (DATA.folded && Object.keys(DATA.folded).length > 0) {
  const root = { name: 'all', value: 0, children: new Map() };
  for (const [st, cnt] of Object.entries(DATA.folded)) {
    root.value += cnt; let cur = root;
    for (const f of st.split(';')) {
      let ch = cur.children.get(f); if (!ch) { ch = { name: f, value: 0, children: new Map() }; cur.children.set(f, ch); }
      ch.value += cnt; cur = ch;
    }
  }
  const items = [];
  function walk(n, d, x) {
    items.push({ depth: d, x0: x, x1: x+n.value, name: n.name, cat: '' });
    let cx = x;
    for (const k of [...n.children.values()].sort((a,b) => b.value - a.value)) { walk(k, d+1, cx); cx += k.value; }
  }
  walk(root, 0, 0);
  const p = document.createElement('div'); p.className = 'panel';
  p.innerHTML = '<h2>CPU Call-Stack Sampling Flamegraph ('+root.value.toLocaleString()+' active samples) — click to zoom</h2><canvas></canvas>';
  app.appendChild(p);
  drawFlameCanvas(p.querySelector('canvas'), items, root.value, v => Math.round(v).toLocaleString()+' samples', true);
}
</script></body></html>`, html.EscapeString(title), html.EscapeString(title), pJSON, string(catBytes))
}

// BuildDirectoryReport builds a combined HTML benchmark dashboard + per-map SVG/HTML flamegraphs.
func BuildDirectoryReport(benchDir, outHTML, compareDir string, includeIdle bool) error {
	matches, err := filepath.Glob(filepath.Join(benchDir, "*.json"))
	if err != nil || len(matches) == 0 {
		return fmt.Errorf("no benchmark .json files found in %s", benchDir)
	}
	sort.Strings(matches)

	var rows, shots strings.Builder
	for _, jf := range matches {
		name := strings.TrimSuffix(filepath.Base(jf), ".json")
		raw, err := os.ReadFile(jf)
		if err != nil {
			continue
		}
		var data BenchJSON
		if err := json.Unmarshal(raw, &data); err != nil {
			continue
		}

		var folded map[string]int
		sampleFile := filepath.Join(benchDir, name+".sample.txt")
		if _, err := os.Stat(sampleFile); err == nil {
			if f, err := ParseMacOSSample(sampleFile, includeIdle); err == nil && len(f) > 0 {
				folded = f
				if err := os.WriteFile(filepath.Join(benchDir, name+"_cpu_flamegraph.svg"), []byte(RenderSVGFromFolded(folded, name+" CPU Call-Stack Flamegraph", 1280)), 0o644); err != nil {
					return fmt.Errorf("write CPU flamegraph SVG: %w", err)
				}
			}
		}

		fgHTMLName := name + "_flamegraph.html"
		fgSVGName := name + "_flamegraph.svg"
		if err := os.WriteFile(filepath.Join(benchDir, fgHTMLName), []byte(RenderInteractiveHTML(name, &data, folded)), 0o644); err != nil {
			return fmt.Errorf("write flamegraph HTML: %w", err)
		}
		if err := os.WriteFile(filepath.Join(benchDir, fgSVGName), []byte(RenderSVGFromBench(&data, name, "slowest_frame", 1280)), 0o644); err != nil {
			return fmt.Errorf("write flamegraph SVG: %w", err)
		}

		gpuMs := data.GPUScopes["gpu_frame"].AvgMs
		bkndMs := data.CPUScopes["backend_thread"].AvgMs
		rendMs := data.CPUScopes["render_scene"].AvgMs
		draws := int(data.Counters["draw_calls"])

		deltaHTML := ""
		if compareDir != "" {
			if braw, err := os.ReadFile(filepath.Join(compareDir, name+".json")); err == nil {
				var base BenchJSON
				if json.Unmarshal(braw, &base) == nil {
					if base.FPS > 0 {
						ratio := data.FPS / base.FPS
						cls := "neutral"
						if ratio >= 1.05 {
							cls = "good"
						} else if ratio <= 0.95 {
							cls = "bad"
						}
						deltaHTML += fmt.Sprintf(`<span class="badge %s">%.2fx FPS</span>`, cls, ratio)
					}
					if bgpu := base.GPUScopes["gpu_frame"].AvgMs; bgpu > 0 && gpuMs > 0 {
						gratio := bgpu / gpuMs
						cls := "neutral"
						if gratio >= 1.05 {
							cls = "good"
						} else if gratio <= 0.95 {
							cls = "bad"
						}
						deltaHTML += fmt.Sprintf(` <span class="badge %s">%.2fx GPU</span>`, cls, gratio)
					}
				}
			}
		}

		cpuLink := ""
		if len(folded) > 0 {
			cpuLink = fmt.Sprintf(` · <a href="%s_cpu_flamegraph.svg">CPU SVG</a>`, html.EscapeString(name))
		}
		fmt.Fprintf(&rows, `<tr><td><b>%s</b> %s</td><td class="num">%.1f</td><td class="num">%.2f</td><td class="num">%.2f</td><td class="num">%.2f</td><td class="num">%.2f</td><td class="num">%.2f</td><td class="num">%d</td><td class="num">%.0f</td><td><a href="%s">Interactive</a> · <a href="%s">SVG</a>%s</td></tr>`,
			html.EscapeString(name), deltaHTML, data.FPS, data.AvgMs, data.P95Ms, gpuMs, bkndMs, rendMs, draws, data.LoadMs,
			html.EscapeString(fgHTMLName), html.EscapeString(fgSVGName), cpuLink)

		if _, err := os.Stat(filepath.Join(benchDir, name+".png")); err == nil {
			fmt.Fprintf(&shots, `<div class="shot"><a href="%s"><img src="%s.png" alt="%s"/></a><div class="meta"><b>%s</b> · %.1f FPS · GPU %.2f ms · %d draws</div></div>`,
				html.EscapeString(fgHTMLName), html.EscapeString(name), html.EscapeString(name), html.EscapeString(name), data.FPS, gpuMs, draws)
		}
	}

	report := fmt.Sprintf(`<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"/>
<title>Mercury Benchmark Report — %s</title>
<style>
  body { margin:0; font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif; background:#0c101a; color:#e2e8f0; }
  header { padding:18px 28px; background:#131929; border-bottom:1px solid #232d45; }
  h1 { margin:0; font-size:20px; }
  main { padding:20px 28px; max-width:1500px; margin:0 auto; }
  table { width:100%%; border-collapse:collapse; background:#131929; border-radius:10px; overflow:hidden; font-size:13px; font-variant-numeric:tabular-nums; margin-bottom:24px; }
  th, td { padding:9px 12px; border-bottom:1px solid #1f2942; text-align:left; }
  th { background:#182138; color:#9db2d4; }
  td.num, th.num { text-align:right; }
  a { color:#6aa6ff; text-decoration:none; } a:hover { text-decoration:underline; }
  .badge { font-size:11px; padding:2px 6px; border-radius:4px; margin-left:4px; font-weight:600; }
  .badge.good { background:#143d2b; color:#5ef0a5; }
  .badge.bad { background:#421822; color:#ff7b8a; }
  .badge.neutral { background:#222c45; color:#a8b5d1; }
  .grid { display:grid; grid-template-columns:repeat(auto-fill, minmax(360px, 1fr)); gap:16px; }
  .shot { background:#131929; border:1px solid #232d45; border-radius:10px; overflow:hidden; }
  .shot img { width:100%%; display:block; }
  .shot .meta { padding:10px 12px; font-size:13px; color:#c8d3ea; }
</style></head><body>
<header><h1>Mercury Benchmark &amp; Flamegraph Report — %s</h1></header>
<main>
<table>
  <thead><tr><th>Map</th><th class="num">FPS</th><th class="num">Avg ms</th><th class="num">P95 ms</th><th class="num">GPU ms</th><th class="num">Backend ms</th><th class="num">Render CPU ms</th><th class="num">Draws</th><th class="num">Load ms</th><th>Flamegraphs</th></tr></thead>
  <tbody>%s</tbody>
</table>
<div class="grid">%s</div>
</main></body></html>`, html.EscapeString(filepath.Base(benchDir)), html.EscapeString(filepath.Base(benchDir)), rows.String(), shots.String())

	return os.WriteFile(outHTML, []byte(report), 0o644)
}

func resolveOutputDirs(projectRoot, outputDir, stamp string) (stageDir, finalDir string, err error) {
	defaultDir := filepath.Join(projectRoot, ".mercury", "bench", stamp)
	if strings.TrimSpace(outputDir) == "" {
		return defaultDir, defaultDir, nil
	}
	absOut, err := filepath.Abs(outputDir)
	if err != nil {
		return "", "", fmt.Errorf("resolve output directory %q: %w", outputDir, err)
	}
	rel, err := filepath.Rel(projectRoot, absOut)
	if err == nil && rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
		return absOut, absOut, nil
	}
	// The C++ profiler rejects MERCURY_BENCH_OUT paths outside projectRoot, so
	// stage player outputs under .mercury/bench/<stamp> and move them to absOut.
	return defaultDir, absOut, nil
}

func moveFile(src, dst string) error {
	if src == dst {
		return nil
	}
	if err := os.Rename(src, dst); err == nil {
		return nil
	}
	data, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	if err := os.WriteFile(dst, data, 0o644); err != nil {
		return err
	}
	return os.Remove(src)
}
