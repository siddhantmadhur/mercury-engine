// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package gametest parses Mercury `.mtest` gameplay test specifications,
// executes headless game binaries with MERCURY_INPUT_SCRIPT, evaluates
// declarative assertions with parity to editor/rpc/tools/simulation_m6.cc,
// and emits JUnit XML reports for CI.
package gametest

import (
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"github.com/BurntSushi/toml"
)

const SupportedFormat = 2

// InputEvent represents a structured scripted input line in a .mtest file.
type InputEvent struct {
	Frame   uint32 `toml:"frame" json:"frame"`
	Command string `toml:"command" json:"command"`
	Args    []any  `toml:"args" json:"args,omitempty"`
}

// AssertionSpec matches AssertionSpec in editor/rpc/tools/simulation_m6.cc.
type AssertionSpec struct {
	AtFrame   uint32  `toml:"at_frame" json:"at_frame"`
	Node      string  `toml:"node" json:"node"`
	Component string  `toml:"component" json:"component,omitempty"`
	Field     string  `toml:"field" json:"field,omitempty"`
	Op        string  `toml:"op" json:"op"`
	Value     any     `toml:"value" json:"value,omitempty"`
	Tolerance float64 `toml:"tolerance" json:"tolerance,omitempty"`
}

// TestSpec is one parsed `.mtest` gameplay test specification.
type TestSpec struct {
	Path        string          `json:"path"`
	Name        string          `json:"name"`
	Map         string          `json:"map"`
	Frames      uint32          `json:"frames"`
	InputScript string          `json:"input_script,omitempty"`
	Inputs      []InputEvent    `json:"inputs,omitempty"`
	CaptureAt   []uint32        `json:"capture_at,omitempty"`
	Assertions  []AssertionSpec `json:"assertions"`
}

type rawMTestFile struct {
	Header struct {
		Format      int      `toml:"format"`
		Name        string   `toml:"name"`
		Map         string   `toml:"map"`
		Frames      uint32   `toml:"frames"`
		InputScript string   `toml:"input_script"`
		CaptureAt   []uint32 `toml:"capture_at"`
	} `toml:"mtest"`
	Inputs     []InputEvent    `toml:"input"`
	Assertions []AssertionSpec `toml:"assertion"`
}

var validOps = map[string]bool{
	"exists":     true,
	"not_exists": true,
	"eq":         true,
	"ne":         true,
	"gt":         true,
	"gte":        true,
	"lt":         true,
	"lte":        true,
	"approx":     true,
	"contains":   true,
}

// LoadMTest reads and validates a `.mtest` TOML file from disk.
func LoadMTest(path string) (TestSpec, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return TestSpec{}, fmt.Errorf("read %s: %w", path, err)
	}
	spec, err := ParseMTest(data, path)
	if err != nil {
		return TestSpec{}, fmt.Errorf("%s: %w", path, err)
	}
	return spec, nil
}

// ParseMTest parses TOML format-2 `.mtest` content.
func ParseMTest(data []byte, path string) (TestSpec, error) {
	var raw rawMTestFile
	if _, err := toml.Decode(string(data), &raw); err != nil {
		return TestSpec{}, fmt.Errorf("parse TOML: %w", err)
	}
	if raw.Header.Format != SupportedFormat {
		return TestSpec{}, fmt.Errorf("unsupported [mtest] format %d (expected %d)", raw.Header.Format, SupportedFormat)
	}
	frames := raw.Header.Frames
	if frames == 0 {
		frames = 120
	}
	if frames > 3600 {
		frames = 3600
	}
	name := strings.TrimSpace(raw.Header.Name)
	if name == "" && path != "" {
		base := filepath.Base(path)
		name = strings.TrimSuffix(base, filepath.Ext(base))
	}
	if name == "" {
		name = "unnamed"
	}

	assertions := make([]AssertionSpec, len(raw.Assertions))
	for i, a := range raw.Assertions {
		if strings.TrimSpace(a.Node) == "" || strings.TrimSpace(a.Op) == "" {
			return TestSpec{}, fmt.Errorf("assertion[%d] requires non-empty node and op", i)
		}
		if !validOps[a.Op] {
			return TestSpec{}, fmt.Errorf("assertion[%d]: unsupported op %q", i, a.Op)
		}
		if a.AtFrame == 0 {
			a.AtFrame = frames
		}
		if a.AtFrame > frames {
			a.AtFrame = frames
		}
		if a.Tolerance == 0 {
			a.Tolerance = 1e-3
		}
		assertions[i] = a
	}

	return TestSpec{
		Path:        path,
		Name:        name,
		Map:         strings.TrimSpace(raw.Header.Map),
		Frames:      frames,
		InputScript: raw.Header.InputScript,
		Inputs:      raw.Inputs,
		CaptureAt:   raw.Header.CaptureAt,
		Assertions:  assertions,
	}, nil
}

// DiscoverTests scans `Tests/` and `tests/` under projectRoot for `*.mtest`
// files, returning them in deterministic sorted order. If filter is non-empty,
// only tests whose relative path or stem matches filter (substring or glob)
// are returned.
func DiscoverTests(projectRoot, filter string) ([]string, error) {
	var seenInfos []os.FileInfo
	var found []string
	for _, sub := range []string{"Tests", "tests"} {
		dir := filepath.Join(projectRoot, sub)
		info, err := os.Stat(dir)
		if err != nil || !info.IsDir() {
			continue
		}
		dupDir := false
		for _, prev := range seenInfos {
			if os.SameFile(prev, info) {
				dupDir = true
				break
			}
		}
		if dupDir {
			continue
		}
		seenInfos = append(seenInfos, info)
		err = filepath.WalkDir(dir, func(p string, d fs.DirEntry, walkErr error) error {
			if walkErr != nil {
				return walkErr
			}
			if d.IsDir() || !strings.HasSuffix(strings.ToLower(d.Name()), ".mtest") {
				return nil
			}
			if filter != "" && !matchesFilter(projectRoot, p, filter) {
				return nil
			}
			found = append(found, p)
			return nil
		})
		if err != nil {
			return nil, err
		}
	}
	sort.Strings(found)
	return found, nil
}

func matchesFilter(projectRoot, testPath, filter string) bool {
	rel, err := filepath.Rel(projectRoot, testPath)
	if err != nil {
		rel = testPath
	}
	relSlash := filepath.ToSlash(rel)
	base := filepath.Base(testPath)
	stem := strings.TrimSuffix(base, filepath.Ext(base))
	fLower := strings.ToLower(strings.TrimSpace(filter))
	if fLower == "" {
		return true
	}
	if strings.Contains(strings.ToLower(relSlash), fLower) || strings.Contains(strings.ToLower(stem), fLower) {
		return true
	}
	if ok, _ := filepath.Match(filter, base); ok {
		return true
	}
	if ok, _ := filepath.Match(filter, stem); ok {
		return true
	}
	return false
}
