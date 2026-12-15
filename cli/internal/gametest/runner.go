// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package gametest

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"time"

	"git.smadhur.dev/mercury/cli/internal/projectbuild"
)

// RunOptions controls headless execution of `.mtest` suites via `mercury test`.
type RunOptions struct {
	ProjectPath string
	Filter      string
	Config      string // "debug" or "release"
	Executable  string // Optional pre-built game executable override (skips build)
	SDKDir      string
	Jobs        int
	Timeout     time.Duration
	JUnitPath   string
	Stdout      io.Writer
	Stderr      io.Writer
}

// TestCaseResult holds the result of running a single `.mtest` file.
type TestCaseResult struct {
	Name             string            `json:"name"`
	File             string            `json:"file"`
	Map              string            `json:"map"`
	Frames           uint32            `json:"frames"`
	Passed           bool              `json:"passed"`
	ExitCode         int               `json:"exit_code"`
	DurationSecs     float64           `json:"duration_secs"`
	TotalAssertions  int               `json:"total_assertions"`
	FailedAssertions int               `json:"failed_assertions"`
	Assertions       []AssertionResult `json:"assertions"`
	Error            string            `json:"error,omitempty"`
	Logs             []string          `json:"logs,omitempty"`
}

// RunReport aggregates all `.mtest` results for a project.
type RunReport struct {
	Project      string           `json:"project"`
	ProjectRoot  string           `json:"project_root"`
	Executable   string           `json:"executable"`
	Passed       bool             `json:"passed"`
	Total        int              `json:"total"`
	PassedCount  int              `json:"passed_count"`
	Failed       int              `json:"failed"`
	DurationSecs float64          `json:"duration_secs"`
	Tests        []TestCaseResult `json:"tests"`
}

// Run discovers, builds (if needed), executes, and evaluates all matching `.mtest`
// files for a Mercury project without requiring the editor.
func Run(ctx context.Context, opts RunOptions) (RunReport, error) {
	started := time.Now()
	if opts.Config == "" {
		opts.Config = "debug"
	}
	if opts.Timeout <= 0 {
		opts.Timeout = 180 * time.Second
	}

	mprojPath, err := projectbuild.ResolveProjectFile(opts.ProjectPath)
	if err != nil {
		return RunReport{}, err
	}
	cfg, err := projectbuild.ParseProjectFile(mprojPath)
	if err != nil {
		return RunReport{}, err
	}

	testFiles, err := DiscoverTests(cfg.Root, opts.Filter)
	if err != nil {
		return RunReport{}, err
	}
	if len(testFiles) == 0 {
		return RunReport{}, fmt.Errorf("no .mtest files found under %s/Tests (or tests/)", cfg.Root)
	}

	exePath := strings.TrimSpace(opts.Executable)
	if exePath != "" {
		if absExe, absErr := filepath.Abs(exePath); absErr == nil {
			exePath = absExe
		}
	}
	if exePath == "" {
		if cfg.Target != "" {
			buildRes, err := projectbuild.Build(ctx, projectbuild.Options{
				ProjectPath: mprojPath,
				Config:      opts.Config,
				SDKDir:      opts.SDKDir,
				Jobs:        opts.Jobs,
				Stdout:      opts.Stderr,
				Stderr:      opts.Stderr,
			})
			if err != nil {
				return RunReport{}, fmt.Errorf("build project: %w", err)
			}
			exePath = buildRes.OutputPath
		} else {
			exePath, err = findMercuryPlayer()
			if err != nil {
				return RunReport{}, err
			}
		}
	}
	if exePath == "" {
		return RunReport{}, fmt.Errorf("could not resolve game executable for %s", cfg.Name)
	}

	mainMap := readMainMap(mprojPath)
	report := RunReport{
		Project:     cfg.Name,
		ProjectRoot: cfg.Root,
		Executable:  exePath,
		Passed:      true,
		Total:       len(testFiles),
	}

	for _, file := range testFiles {
		tc := runSingleTest(ctx, cfg.Root, mprojPath, exePath, mainMap, file, opts.Timeout)
		report.Tests = append(report.Tests, tc)
		if tc.Passed {
			report.PassedCount++
		} else {
			report.Failed++
			report.Passed = false
		}
	}
	report.DurationSecs = time.Since(started).Seconds()

	if opts.JUnitPath != "" {
		if err := WriteJUnit(opts.JUnitPath, report); err != nil {
			return report, fmt.Errorf("write JUnit report: %w", err)
		}
	}
	return report, nil
}

func runSingleTest(
	ctx context.Context,
	projectRoot, mprojPath, exePath, defaultMap, testFile string,
	timeout time.Duration,
) TestCaseResult {
	started := time.Now()
	rel, err := filepath.Rel(projectRoot, testFile)
	if err != nil {
		rel = testFile
	}
	spec, err := LoadMTest(testFile)
	if err != nil {
		return TestCaseResult{
			Name:         strings.TrimSuffix(filepath.Base(testFile), filepath.Ext(testFile)),
			File:         filepath.ToSlash(rel),
			Passed:       false,
			ExitCode:     -1,
			DurationSecs: time.Since(started).Seconds(),
			Error:        err.Error(),
		}
	}
	mapPath := spec.Map
	if mapPath == "" {
		mapPath = defaultMap
	}
	if mapPath == "" {
		return TestCaseResult{
			Name:         spec.Name,
			File:         filepath.ToSlash(rel),
			Passed:       false,
			ExitCode:     -1,
			DurationSecs: time.Since(started).Seconds(),
			Error:        "test has no map and project has no main_map",
		}
	}

	// Runtime dump paths must stay inside the project root (Project::Resolve
	// rejects paths outside the project), so stage dumps under .mercury/tmp/.
	tmpParent := filepath.Join(projectRoot, ".mercury", "tmp")
	if err := os.MkdirAll(tmpParent, 0o755); err != nil {
		return TestCaseResult{
			Name:         spec.Name,
			File:         filepath.ToSlash(rel),
			Map:          mapPath,
			Frames:       spec.Frames,
			Passed:       false,
			ExitCode:     -1,
			DurationSecs: time.Since(started).Seconds(),
			Error:        err.Error(),
		}
	}
	tmpDir, err := os.MkdirTemp(tmpParent, "mtest-*")
	if err != nil {
		return TestCaseResult{
			Name:         spec.Name,
			File:         filepath.ToSlash(rel),
			Map:          mapPath,
			Frames:       spec.Frames,
			Passed:       false,
			ExitCode:     -1,
			DurationSecs: time.Since(started).Seconds(),
			Error:        err.Error(),
		}
	}
	defer os.RemoveAll(tmpDir)

	// Collect all distinct dump frames needed by assertions + final frame.
	frameSet := map[uint32]bool{spec.Frames: true}
	for _, a := range spec.Assertions {
		frameSet[a.AtFrame] = true
	}
	var dumpFrames []uint32
	for f := range frameSet {
		dumpFrames = append(dumpFrames, f)
	}
	sort.Slice(dumpFrames, func(i, j int) bool { return dumpFrames[i] < dumpFrames[j] })

	var script strings.Builder
	if strings.TrimSpace(spec.InputScript) != "" {
		script.WriteString(strings.TrimRight(spec.InputScript, "\r\n"))
		script.WriteByte('\n')
	}
	for _, ev := range spec.Inputs {
		if ev.Command == "" {
			continue
		}
		f := ev.Frame
		if f == 0 {
			f = 1
		}
		if f > spec.Frames {
			f = spec.Frames
		}
		fmt.Fprintf(&script, "%d %s", f, ev.Command)
		for _, a := range ev.Args {
			fmt.Fprintf(&script, " %v", a)
		}
		script.WriteByte('\n')
	}
	dumpPaths := make(map[uint32]string, len(dumpFrames))
	for _, f := range dumpFrames {
		absPath := filepath.Join(tmpDir, fmt.Sprintf("dump_%d.json", f))
		relDump, relErr := filepath.Rel(projectRoot, absPath)
		if relErr != nil {
			relDump = absPath
		}
		dumpPaths[f] = absPath
		fmt.Fprintf(&script, "%d dump %s\n", f, filepath.ToSlash(relDump))
	}
	fmt.Fprintf(&script, "%d quit\n", spec.Frames)

	scriptPath := filepath.Join(tmpDir, "script.input")
	if err := os.WriteFile(scriptPath, []byte(script.String()), 0o644); err != nil {
		return TestCaseResult{
			Name:         spec.Name,
			File:         filepath.ToSlash(rel),
			Map:          mapPath,
			Frames:       spec.Frames,
			Passed:       false,
			ExitCode:     -1,
			DurationSecs: time.Since(started).Seconds(),
			Error:        err.Error(),
		}
	}

	runCtx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()

	cmd := exec.CommandContext(
		runCtx,
		exePath,
		mprojPath,
		"--map", mapPath,
		"--headless",
		"--frames", fmt.Sprintf("%d", spec.Frames+5),
	)
	cmd.Dir = projectRoot
	cmd.Env = append(os.Environ(), "MERCURY_INPUT_SCRIPT="+scriptPath)
	var combined bytes.Buffer
	cmd.Stdout = &combined
	cmd.Stderr = &combined

	runErr := cmd.Run()
	exitCode := 0
	if runErr != nil {
		if ee, ok := runErr.(*exec.ExitError); ok {
			exitCode = ee.ExitCode()
		} else {
			exitCode = -1
		}
	}

	dumps := make(map[uint32]map[string]any, len(dumpPaths))
	var loadErrors []string
	for _, f := range dumpFrames {
		raw, err := os.ReadFile(dumpPaths[f])
		if err != nil {
			loadErrors = append(loadErrors, fmt.Sprintf("missing dump for frame %d", f))
			continue
		}
		var parsed map[string]any
		if err := json.Unmarshal(raw, &parsed); err != nil {
			loadErrors = append(loadErrors, fmt.Sprintf("invalid dump JSON for frame %d: %v", f, err))
			continue
		}
		dumps[f] = parsed
	}

	results := make([]AssertionResult, 0, len(spec.Assertions))
	failedAssertions := 0
	for _, a := range spec.Assertions {
		ar := EvaluateAssertion(a, dumps)
		if !ar.Passed {
			failedAssertions++
		}
		results = append(results, ar)
	}

	allPassed := exitCode == 0 && failedAssertions == 0 && len(loadErrors) == 0
	var errText string
	if runErr != nil && exitCode != 0 {
		errText = fmt.Sprintf("game exited with code %d: %v", exitCode, runErr)
	} else if len(loadErrors) > 0 {
		errText = strings.Join(loadErrors, "; ")
	}

	return TestCaseResult{
		Name:             spec.Name,
		File:             filepath.ToSlash(rel),
		Map:              mapPath,
		Frames:           spec.Frames,
		Passed:           allPassed,
		ExitCode:         exitCode,
		DurationSecs:     time.Since(started).Seconds(),
		TotalAssertions:  len(results),
		FailedAssertions: failedAssertions,
		Assertions:       results,
		Error:            errText,
		Logs:             tailLines(combined.String(), 40),
	}
}

func readMainMap(mprojPath string) string {
	data, err := os.ReadFile(mprojPath)
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(string(data), "\n") {
		trim := strings.TrimSpace(line)
		if strings.HasPrefix(trim, "main_map") {
			parts := strings.SplitN(trim, "=", 2)
			if len(parts) == 2 {
				val := strings.TrimSpace(parts[1])
				val = strings.Trim(val, `"'`)
				if val != "" {
					return val
				}
			}
		}
	}
	return ""
}

func findMercuryPlayer() (string, error) {
	name := "mercury_player"
	if runtime.GOOS == "windows" {
		name = "mercury_player.exe"
	}
	if p, err := exec.LookPath(name); err == nil {
		return p, nil
	}
	if self, err := os.Executable(); err == nil {
		cand := filepath.Join(filepath.Dir(self), name)
		if info, err := os.Stat(cand); err == nil && !info.IsDir() {
			return cand, nil
		}
	}
	return "", fmt.Errorf("mercury_player executable not found on PATH or next to mercury CLI")
}

func tailLines(s string, max int) []string {
	raw := strings.Split(strings.ReplaceAll(s, "\r\n", "\n"), "\n")
	if len(raw) > 0 && raw[len(raw)-1] == "" {
		raw = raw[:len(raw)-1]
	}
	if len(raw) > max {
		raw = raw[len(raw)-max:]
	}
	return raw
}
