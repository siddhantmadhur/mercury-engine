// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package gametest

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

func TestEvaluateAssertionMatchesSharedGoldenFixture(t *testing.T) {
	fixturePath := filepath.Join("..", "..", "..", "tests", "fixtures", "gametest_eval_golden.json")
	raw, err := os.ReadFile(fixturePath)
	if err != nil {
		t.Fatalf("read golden fixture %s: %v", fixturePath, err)
	}
	var fixture struct {
		Dumps map[string]map[string]any `json:"dumps"`
		Cases []struct {
			Name       string        `json:"name"`
			Spec       AssertionSpec `json:"spec"`
			WantPassed bool          `json:"want_passed"`
		} `json:"cases"`
	}
	if err := json.Unmarshal(raw, &fixture); err != nil {
		t.Fatalf("unmarshal golden fixture: %v", err)
	}
	dumps := make(map[uint32]map[string]any, len(fixture.Dumps))
	for k, v := range fixture.Dumps {
		f, err := strconv.ParseUint(k, 10, 32)
		if err != nil {
			t.Fatalf("parse frame key %q: %v", k, err)
		}
		dumps[uint32(f)] = v
	}

	for _, tc := range fixture.Cases {
		got := EvaluateAssertion(tc.Spec, dumps)
		if got.Passed != tc.WantPassed {
			t.Errorf("case %s: passed=%v, want %v (result=%+v)", tc.Name, got.Passed, tc.WantPassed, got)
		}
	}
}

func TestParseMTestDiscoverAndWriteJUnit(t *testing.T) {
	dir := t.TempDir()
	testsDir := filepath.Join(dir, "Tests")
	if err := os.MkdirAll(testsDir, 0o755); err != nil {
		t.Fatal(err)
	}
	mtestBody := `[mtest]
format = 2
name = "pong_smoke"
map = "res://Content/Maps/main.mmap"
frames = 180
input_script = """
20 press w
60 release w
"""

[[assertion]]
at_frame = 120
node = "Ball"
component = "Transform"
field = "position.x"
op = "ne"
value = 0.0
`
	mtestPath := filepath.Join(testsDir, "play.mtest")
	if err := os.WriteFile(mtestPath, []byte(mtestBody), 0o644); err != nil {
		t.Fatal(err)
	}

	found, err := DiscoverTests(dir, "")
	if err != nil || len(found) != 1 {
		t.Fatalf("DiscoverTests: found=%v err=%v", found, err)
	}
	filtered, err := DiscoverTests(dir, "nope")
	if err != nil || len(filtered) != 0 {
		t.Fatalf("DiscoverTests(nope): found=%v err=%v", filtered, err)
	}

	spec, err := LoadMTest(found[0])
	if err != nil {
		t.Fatal(err)
	}
	if spec.Name != "pong_smoke" || spec.Frames != 180 || len(spec.Assertions) != 1 {
		t.Fatalf("unexpected parsed spec: %+v", spec)
	}
	if spec.Assertions[0].AtFrame != 120 || spec.Assertions[0].Op != "ne" {
		t.Fatalf("unexpected assertion: %+v", spec.Assertions[0])
	}

	junitPath := filepath.Join(dir, "out", "junit.xml")
	report := RunReport{
		Project:      "Pong",
		Passed:       false,
		Total:        2,
		PassedCount:  1,
		Failed:       1,
		DurationSecs: 1.25,
		Tests: []TestCaseResult{
			{Name: "pass_case", Passed: true, DurationSecs: 0.5},
			{
				Name:         "fail_case",
				Passed:       false,
				DurationSecs: 0.75,
				Assertions: []AssertionResult{
					{AtFrame: 60, Node: "Ball", Component: "Transform", Field: "position.x", Op: "gt", Expected: 10, Actual: 1, Passed: false},
				},
			},
		},
	}
	if err := WriteJUnit(junitPath, report); err != nil {
		t.Fatalf("WriteJUnit: %v", err)
	}
	xmlBytes, err := os.ReadFile(junitPath)
	if err != nil {
		t.Fatal(err)
	}
	xmlStr := string(xmlBytes)
	if !strings.Contains(xmlStr, `<testsuite name="Pong" tests="2" failures="1"`) || !strings.Contains(xmlStr, `<failure message=`) {
		t.Fatalf("unexpected JUnit XML:\n%s", xmlStr)
	}
}
