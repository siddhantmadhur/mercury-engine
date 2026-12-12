// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package bench

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestParseMacOSSampleAndSVG(t *testing.T) {
	dir := t.TempDir()
	sampleTxt := `Sampling process 1234 for 2 seconds
Call graph:
    100 Thread_1001 DispatchQueue_1: com.apple.main-thread
      100 main  (in app) + 16 [0x1000]
        80 Mercury::FilamentApplication::Render()  (in app) + 40 [0x1020]
          50 filament::RenderPass::generateCommands()  (in app) + 12 [0x1040]
          30 __psynch_cvwait  (in libsystem_kernel.dylib) + 8 [0x7ff0]
        20 VmaBlockMetadata_TLSF::CreateAllocationRequest()  (in app) + 4 [0x1060]
Total number in stack (recursive counted multiple, when >=5):
`
	p := filepath.Join(dir, "test.sample.txt")
	if err := os.WriteFile(p, []byte(sampleTxt), 0o644); err != nil {
		t.Fatal(err)
	}
	folded, err := ParseMacOSSample(p, false)
	if err != nil {
		t.Fatalf("ParseMacOSSample failed: %v", err)
	}
	if len(folded) != 2 {
		t.Fatalf("expected 2 non-idle stacks, got %d: %+v", len(folded), folded)
	}
	total := 0
	for k, v := range folded {
		if strings.Contains(k, "__psynch_cvwait") {
			t.Errorf("idle stack should have been filtered: %s", k)
		}
		total += v
	}
	if total != 70 {
		t.Errorf("expected 70 active samples (50+20), got %d", total)
	}

	svg := RenderSVGFromFolded(folded, "Test CPU", 800)
	if !strings.Contains(svg, "<svg") || !strings.Contains(svg, "VmaBlockMetadata_TLSF") {
		t.Errorf("unexpected SVG output: %s", svg)
	}
}

func TestRenderBenchFlamegraphAndReport(t *testing.T) {
	dir := t.TempDir()
	baseDir := t.TempDir()

	makeBench := func(fps, avgMs, gpuMs float64, draws float64) BenchJSON {
		return BenchJSON{
			LoadMs: 42,
			Frames: 120,
			AvgMs:  avgMs,
			FPS:    fps,
			P50Ms:  avgMs,
			P95Ms:  avgMs * 1.1,
			MaxMs:  avgMs * 1.2,
			CPUScopes: map[string]ScopeTiming{
				"render_scene":   {AvgMs: 0.4, MaxMs: 0.8},
				"backend_thread": {AvgMs: 2.0, MaxMs: 3.0},
			},
			GPUScopes: map[string]ScopeTiming{
				"gpu_frame": {AvgMs: gpuMs, MaxMs: gpuMs * 1.1},
			},
			Counters: map[string]float64{"draw_calls": draws},
			SlowestFrame: FrameRecord{
				FrameIndex: 77,
				TotalMs:    avgMs,
				Spans: []Span{
					{Name: "render", Category: "render", StartUs: 100, DurationUs: 4000, Depth: 0, Parent: -1},
					{Name: "render_scene", Category: "render", StartUs: 200, DurationUs: 400, Depth: 1, Parent: 0},
				},
			},
		}
	}

	cur := makeBench(120.0, 8.33, 5.0, 200)
	base := makeBench(60.0, 16.67, 10.0, 2000)

	curBytes, _ := json.Marshal(cur)
	baseBytes, _ := json.Marshal(base)
	_ = os.WriteFile(filepath.Join(dir, "sponza.json"), curBytes, 0o644)
	_ = os.WriteFile(filepath.Join(baseDir, "sponza.json"), baseBytes, 0o644)

	reportPath := filepath.Join(dir, "report.html")
	if err := BuildDirectoryReport(dir, reportPath, baseDir, false); err != nil {
		t.Fatalf("BuildDirectoryReport failed: %v", err)
	}
	reportBytes, err := os.ReadFile(reportPath)
	if err != nil {
		t.Fatal(err)
	}
	report := string(reportBytes)
	if !strings.Contains(report, "2.00x FPS") || !strings.Contains(report, "2.00x GPU") {
		t.Errorf("expected comparison badges in report.html")
	}
	if _, err := os.Stat(filepath.Join(dir, "sponza_flamegraph.svg")); err != nil {
		t.Errorf("expected sponza_flamegraph.svg to be generated")
	}
	if _, err := os.Stat(filepath.Join(dir, "sponza_flamegraph.html")); err != nil {
		t.Errorf("expected sponza_flamegraph.html to be generated")
	}
}
