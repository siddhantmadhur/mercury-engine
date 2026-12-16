// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * profiler.h
 *
 * Frame timings and hierarchical flamegraph spans for finding where time goes:
 * CPU scopes on any thread, GPU pass times the renderer reports once the GPU
 * is done with a frame, a rolling frame history for the in-editor flamegraph
 * and CLI inspection, and a benchmark mode for comparing builds.
 *
 *   MERCURY_PROFILE_SCOPE("prepare");                  // default category
 *   MERCURY_PROFILE_SCOPE_CAT("SyncScene", "render");  // named category
 *
 * Environment variables (read once, at the first call):
 *   MERCURY_PROFILER=1          an overlay with the latest timings
 *   MERCURY_FIXED_DT=1          every frame advances 1/60 s
 *   MERCURY_BENCH_FRAMES=N      measure N frames after warmup, print & quit
 *   MERCURY_BENCH_WARMUP=N      frames skipped after map load (default 300)
 *   MERCURY_BENCH_OUT=path      write plain-text benchmark summary there
 *   MERCURY_BENCH_JSON_OUT=path write structured JSON benchmark & flamegraph
 *   MERCURY_TRACE_OUT=path      write Chrome Trace JSON (chrome://tracing / Perfetto)
 *   MERCURY_FLAMEGRAPH_OUT=path write folded stacks for SVG flamegraph generation
 *   MERCURY_BENCH_CAPTURE=path  screenshot after the last measured frame
 */
#ifndef MERCURY_DEBUGGER_PROFILER_H
#define MERCURY_DEBUGGER_PROFILER_H

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Mercury::Profiler {

struct Span {
  std::string name;
  std::string category;
  double start_us = 0.0;     // microseconds from frame start
  double duration_us = 0.0;  // microseconds elapsed
  int depth = 0;             // nesting depth (0 = root)
  int parent = -1;           // index into FrameRecord::spans, or -1
};

struct FrameRecord {
  uint64_t frame_index = 0;
  double total_ms = 0.0;
  std::vector<Span> spans;
  std::map<std::string, double, std::less<>> counters;
};

// Around each frame of the main loop. Re-entrant: an outer host (such as the
// editor's OnTimer) may wrap Application::StepFrame() + UI sync so both appear
// in a single unified flamegraph frame.
void BeginFrame();
void EndFrame();

// Frame number (outer BeginFrame calls so far).
uint64_t Frame();

// Whether a map is loading. The benchmark's warmup counts frames after a
// load, and each load's time is logged.
void SetLoading(bool loading);
// Constrains MERCURY_BENCH_OUT / MERCURY_BENCH_JSON_OUT to the loaded project.
void SetProjectRoot(const std::filesystem::path& root);

void AddCpu(std::string_view name, double ms);
// A GPU pass of an earlier frame, measured with timestamps.
void AddGpu(std::string_view name, double ms);
// A count worth watching (draws, triangles, entities, bodies).
void SetCounter(std::string_view name, double value);

// 0, or the fixed time step in milliseconds (MERCURY_FIXED_DT).
double FixedDeltaMs();
// The benchmark measured its frames: time to quit.
bool BenchFinished();
// True when benchmark mode is configured and still running.
bool BenchActive();

// Latest timings formatted for display, or empty if MERCURY_PROFILER is not
// set.
std::string SummaryText();

// Flamegraph ring-buffer controls (up to 240 recent frames).
void SetRecording(bool enabled);
bool IsRecording();
void ClearHistory();
std::vector<FrameRecord> GetHistory();
std::optional<FrameRecord> GetLatestFrame();
std::optional<FrameRecord> GetSlowestFrame();

// Serializes recorded FrameRecords to Chrome Trace Event Format JSON
// (loadable in chrome://tracing, Perfetto, or Speedscope) or Brendan Gregg
// folded stacks (exclusive microseconds per stack path, suitable for SVG
// flamegraph generation).
std::string ExportChromeTraceJson(const std::vector<FrameRecord>& frames);
std::string ExportFoldedStacks(const std::vector<FrameRecord>& frames);

// Signal-safe snapshot of the current active scope breadcrumb on the main
// thread (e.g. "EditorTick > StepFrame > render > SyncScene").
const char* CurrentBreadcrumb();

// Internal span push/pop called by Scope.
int PushSpan(std::string_view name, std::string_view category);
void PopSpan(int handle, std::string_view name, double ms);

class Scope {
 public:
  explicit Scope(std::string_view name, std::string_view category = "cpu")
      : name_(name),
        start_(std::chrono::steady_clock::now()),
        handle_(PushSpan(name, category)) {}
  ~Scope() {
    const auto end = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration<double, std::milli>(end - start_).count();
    PopSpan(handle_, name_, ms);
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  std::string_view name_;
  std::chrono::steady_clock::time_point start_;
  int handle_ = -1;
};

}  // namespace Mercury::Profiler

#define MERCURY_PROFILE_CONCAT_(a, b) a##b
#define MERCURY_PROFILE_CONCAT(a, b) MERCURY_PROFILE_CONCAT_(a, b)
#define MERCURY_PROFILE_SCOPE(name)                                         \
  ::Mercury::Profiler::Scope MERCURY_PROFILE_CONCAT(mercury_profile_scope_, \
                                                    __LINE__)(name)
#define MERCURY_PROFILE_SCOPE_CAT(name, cat)                                \
  ::Mercury::Profiler::Scope MERCURY_PROFILE_CONCAT(mercury_profile_scope_, \
                                                    __LINE__)(name, cat)

#endif  // MERCURY_DEBUGGER_PROFILER_H
