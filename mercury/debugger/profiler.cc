// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "profiler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "debugger/debugger.h"
#include "os/filesystem.h"

namespace Mercury::Profiler {

namespace {

constexpr size_t kMaxHistoryFrames = 240;
constexpr size_t kMaxSpansPerFrame = 4096;

struct Stat {
  double frame = 0.0;   // this frame so far
  double last = 0.0;    // the last finished frame
  double smooth = 0.0;  // averaged over recent frames, for the overlay
  double bench_sum = 0.0;
  double bench_max = 0.0;
  bool gpu = false;
};

struct Config {
  bool overlay = false;
  double fixed_dt = 0.0;
  uint64_t bench_frames = 0;
  uint64_t bench_warmup = 300;
  std::string bench_out;
  std::string bench_json_out;
};

uint64_t EnvNumber(const char* name, uint64_t fallback) {
  const char* value = std::getenv(name);
  return value ? std::strtoull(value, nullptr, 10) : fallback;
}

const Config& GetConfig() {
  static const Config config = [] {
    Config c;
    c.overlay = EnvNumber("MERCURY_PROFILER", 0) != 0;
    c.fixed_dt = EnvNumber("MERCURY_FIXED_DT", 0) != 0 ? 1000.0 / 60.0 : 0.0;
    c.bench_frames = EnvNumber("MERCURY_BENCH_FRAMES", 0);
    c.bench_warmup = EnvNumber("MERCURY_BENCH_WARMUP", 300);
    if (const char* out = std::getenv("MERCURY_BENCH_OUT")) c.bench_out = out;
    if (const char* jout = std::getenv("MERCURY_BENCH_JSON_OUT"))
      c.bench_json_out = jout;
    return c;
  }();
  return config;
}

struct State {
  std::mutex mutex;
  std::map<std::string, Stat, std::less<>> stats;
  std::map<std::string, double, std::less<>> counters;
  uint64_t frame = 0;
  int frame_depth = 0;
  std::thread::id frame_thread;
  std::chrono::steady_clock::time_point frame_start;
  bool started = false;
  double last_frame_ms = 0.0;
  double smooth_frame_ms = 0.0;
  std::vector<double> bench_frame_ms;
  bool bench_done = false;
  std::filesystem::path project_root;
  // Frames since the last map load finished, and when it started.
  bool loading = true;
  uint64_t ready_frames = 0;
  std::chrono::steady_clock::time_point load_start =
      std::chrono::steady_clock::now();
  double last_load_ms = 0.0;

  // Flamegraph ring buffer & active frame spans.
  std::atomic<bool> recording{true};
  std::vector<Span> active_spans;
  std::deque<FrameRecord> history;
  FrameRecord bench_slowest_frame;
  FrameRecord bench_latest_frame;
};

// Thread-local nesting stack of span indices into State::active_spans, plus a
// small fixed-size breadcrumb buffer for crash reporting.
struct ThreadStack {
  std::vector<int> span_indices;
  std::vector<std::string_view> names;
};

thread_local ThreadStack g_tls;
std::array<char, 512> g_main_breadcrumb{};

void UpdateMainBreadcrumb() {
  size_t pos = 0;
  for (size_t i = 0;
       i < g_tls.names.size() && pos + 4 < g_main_breadcrumb.size(); ++i) {
    if (i > 0) {
      static constexpr char kSep[] = " > ";
      const size_t n =
          std::min(sizeof(kSep) - 1, g_main_breadcrumb.size() - 1 - pos);
      std::memcpy(g_main_breadcrumb.data() + pos, kSep, n);
      pos += n;
    }
    const std::string_view name = g_tls.names[i];
    const size_t n = std::min(name.size(), g_main_breadcrumb.size() - 1 - pos);
    std::memcpy(g_main_breadcrumb.data() + pos, name.data(), n);
    pos += n;
  }
  g_main_breadcrumb[pos] = '\0';
}

bool Measured(const State& s) {
  const Config& config = GetConfig();
  return config.bench_frames > 0 && !s.bench_done &&
         s.ready_frames > config.bench_warmup;
}

State& GetState() {
  static State state;
  return state;
}

void AddLocked(State& s, std::string_view name, double ms, bool gpu) {
  auto it = s.stats.find(name);
  if (it == s.stats.end())
    it = s.stats.emplace(std::string(name), Stat{}).first;
  it->second.frame += ms;
  it->second.gpu = gpu;
}

void Add(std::string_view name, double ms, bool gpu) {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  AddLocked(s, name, ms, gpu);
}

double Percentile(std::vector<double> values, double p) {
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  const size_t i = std::min(values.size() - 1,
                            static_cast<size_t>(p * (values.size() - 1) + 0.5));
  return values[i];
}

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
  return out;
}

void WriteFrameJson(std::ostringstream& os, const FrameRecord& fr) {
  os << "{\"frame_index\":" << fr.frame_index
     << ",\"total_ms\":" << std::format("{:.4f}", fr.total_ms)
     << ",\"spans\":[";
  for (size_t i = 0; i < fr.spans.size(); ++i) {
    if (i > 0) os << ',';
    const auto& sp = fr.spans[i];
    os << "{\"name\":" << EscapeJson(sp.name)
       << ",\"category\":" << EscapeJson(sp.category)
       << ",\"start_us\":" << std::format("{:.2f}", sp.start_us)
       << ",\"duration_us\":" << std::format("{:.2f}", sp.duration_us)
       << ",\"depth\":" << sp.depth << ",\"parent\":" << sp.parent << '}';
  }
  os << "]}";
}

void ReportBench(State& s) {
  const Config& config = GetConfig();
  const auto& frames = s.bench_frame_ms;
  double total = 0.0;
  for (double ms : frames) total += ms;
  const double n = static_cast<double>(frames.size());
  const double average = total / std::max(n, 1.0);
  const double fps = 1000.0 / std::max(average, 1e-6);
  const double p50 = Percentile(frames, 0.5);
  const double p95 = Percentile(frames, 0.95);
  const double p99 = Percentile(frames, 0.99);
  const double mx = Percentile(frames, 1.0);

  std::ostringstream out;
  out << std::format("load {:.0f} ms\n", s.last_load_ms);
  out << std::format(
      "frames {}  avg {:.3f} ms ({:.1f} fps)  p50 {:.3f}  p95 {:.3f}  p99 "
      "{:.3f}  max {:.3f}\n",
      frames.size(), average, fps, p50, p95, p99, mx);
  for (int pass = 0; pass < 2; pass++) {
    for (const auto& [name, stat] : s.stats) {
      if (stat.gpu != (pass == 1)) continue;
      out << std::format("{} {:<28} avg {:8.3f} ms  max {:8.3f} ms\n",
                         stat.gpu ? "gpu" : "cpu", name,
                         stat.bench_sum / std::max(n, 1.0), stat.bench_max);
    }
  }
  for (const auto& [name, value] : s.counters) {
    out << std::format("count {:<26} {:.0f}\n", name, value);
  }
  PDebug::info("Benchmark:\n{}", out.str());
  auto resolve_bench_path = [&](const std::string& raw,
                                const char* var_name) -> std::filesystem::path {
    if (raw.empty() || os::HasMounts()) return {};
    std::filesystem::path p(raw);
    if (!s.project_root.empty()) {
      if (!p.is_absolute()) p = s.project_root / p;
      p = p.lexically_normal();
      if (!os::IsPathContainedIn(p, s.project_root)) {
        PDebug::error("{} skipped: path {} escapes the project root", var_name,
                      raw);
        return {};
      }
    }
    return p;
  };
  if (const auto out_path =
          resolve_bench_path(config.bench_out, "MERCURY_BENCH_OUT");
      !out_path.empty()) {
    os::WriteFileAtomic(out_path, out.str());
  }
  if (const auto jout_path =
          resolve_bench_path(config.bench_json_out, "MERCURY_BENCH_JSON_OUT");
      !jout_path.empty()) {
    std::ostringstream jos;
    jos << '{' << "\"load_ms\":" << std::format("{:.3f}", s.last_load_ms)
        << ",\"frames\":" << frames.size()
        << ",\"avg_ms\":" << std::format("{:.4f}", average)
        << ",\"fps\":" << std::format("{:.2f}", fps)
        << ",\"p50_ms\":" << std::format("{:.4f}", p50)
        << ",\"p95_ms\":" << std::format("{:.4f}", p95)
        << ",\"p99_ms\":" << std::format("{:.4f}", p99)
        << ",\"max_ms\":" << std::format("{:.4f}", mx) << ",\"cpu_scopes\":{";
    bool first = true;
    for (const auto& [name, stat] : s.stats) {
      if (stat.gpu) continue;
      if (!first) jos << ',';
      first = false;
      jos << EscapeJson(name) << ":{\"avg_ms\":"
          << std::format("{:.4f}", stat.bench_sum / std::max(n, 1.0))
          << ",\"max_ms\":" << std::format("{:.4f}", stat.bench_max) << '}';
    }
    jos << "},\"gpu_scopes\":{";
    first = true;
    for (const auto& [name, stat] : s.stats) {
      if (!stat.gpu) continue;
      if (!first) jos << ',';
      first = false;
      jos << EscapeJson(name) << ":{\"avg_ms\":"
          << std::format("{:.4f}", stat.bench_sum / std::max(n, 1.0))
          << ",\"max_ms\":" << std::format("{:.4f}", stat.bench_max) << '}';
    }
    jos << "},\"counters\":{";
    first = true;
    for (const auto& [name, value] : s.counters) {
      if (!first) jos << ',';
      first = false;
      jos << EscapeJson(name) << ':' << std::format("{:.3f}", value);
    }
    jos << "},\"slowest_frame\":";
    WriteFrameJson(jos, s.bench_slowest_frame);
    jos << ",\"latest_frame\":";
    WriteFrameJson(jos, s.bench_latest_frame);
    jos << "}\n";
    os::WriteFileAtomic(jout_path, jos.str());
  }
}

}  // namespace

void BeginFrame() {
  State& s = GetState();
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(s.mutex);
  if (s.frame_depth > 0) {
    s.frame_depth++;
    return;
  }
  s.frame_depth = 1;
  s.frame_thread = std::this_thread::get_id();
  if (s.started) {
    const double delta_ms =
        std::chrono::duration<double, std::milli>(now - s.frame_start).count();
    s.last_frame_ms = delta_ms;
    s.smooth_frame_ms = s.smooth_frame_ms * 0.95 + s.last_frame_ms * 0.05;
    const Config& config = GetConfig();
    if (Measured(s)) {
      s.bench_frame_ms.push_back(s.last_frame_ms);
      if (s.bench_frame_ms.size() >= config.bench_frames) {
        s.bench_done = true;
        ReportBench(s);
      }
    }
  }
  s.started = true;
  s.frame_start = now;
  s.frame++;
  s.active_spans.clear();
  g_tls.span_indices.clear();
  if (!s.loading) s.ready_frames++;
}

void EndFrame() {
  State& s = GetState();
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(s.mutex);
  if (s.frame_depth > 1) {
    s.frame_depth--;
    return;
  }
  s.frame_depth = 0;

  const double elapsed_ms =
      s.started ? std::chrono::duration<double, std::milli>(now - s.frame_start)
                      .count()
                : 0.0;
  const bool measured = Measured(s);
  for (auto& [name, stat] : s.stats) {
    stat.last = stat.frame;
    stat.smooth = stat.smooth * 0.95 + stat.frame * 0.05;
    if (measured) {
      stat.bench_sum += stat.frame;
      stat.bench_max = std::max(stat.bench_max, stat.frame);
    }
    stat.frame = 0.0;
  }

  if (s.recording.load(std::memory_order_relaxed) || measured) {
    FrameRecord rec;
    rec.frame_index = s.frame;
    rec.total_ms = elapsed_ms;
    rec.spans = s.active_spans;
    rec.counters = s.counters;
    if (measured) {
      s.bench_latest_frame = rec;
      if (rec.total_ms >= s.bench_slowest_frame.total_ms) {
        s.bench_slowest_frame = rec;
      }
    }
    if (s.recording.load(std::memory_order_relaxed)) {
      if (s.history.size() >= kMaxHistoryFrames) s.history.pop_front();
      s.history.push_back(std::move(rec));
    }
  }
  s.active_spans.clear();
  g_tls.span_indices.clear();
}

int PushSpan(std::string_view name, std::string_view category) {
  g_tls.names.push_back(name);
  State& s = GetState();
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(s.mutex);
  const bool on_frame_thread = (std::this_thread::get_id() == s.frame_thread);
  if (on_frame_thread) UpdateMainBreadcrumb();
  if (!on_frame_thread || s.frame_depth <= 0 ||
      (!s.recording.load(std::memory_order_relaxed) && !Measured(s)) ||
      s.active_spans.size() >= kMaxSpansPerFrame) {
    return -1;
  }
  const int parent =
      g_tls.span_indices.empty() ? -1 : g_tls.span_indices.back();
  const int depth = static_cast<int>(g_tls.span_indices.size());
  const int idx = static_cast<int>(s.active_spans.size());
  Span sp;
  sp.name = std::string(name);
  sp.category = std::string(category);
  sp.start_us =
      std::chrono::duration<double, std::micro>(now - s.frame_start).count();
  sp.depth = depth;
  sp.parent = parent;
  s.active_spans.push_back(std::move(sp));
  g_tls.span_indices.push_back(idx);
  return idx;
}

void PopSpan(int handle, std::string_view name, double ms) {
  if (!g_tls.names.empty()) g_tls.names.pop_back();
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  if (std::this_thread::get_id() == s.frame_thread) UpdateMainBreadcrumb();
  AddLocked(s, name, ms, false);
  if (handle >= 0 && handle < static_cast<int>(s.active_spans.size())) {
    s.active_spans[handle].duration_us = ms * 1000.0;
    if (!g_tls.span_indices.empty() && g_tls.span_indices.back() == handle) {
      g_tls.span_indices.pop_back();
    }
  }
}

uint64_t Frame() {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  return s.frame;
}

void SetProjectRoot(const std::filesystem::path& root) {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  s.project_root = root;
}

void SetLoading(bool loading) {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  if (loading == s.loading) return;
  const auto now = std::chrono::steady_clock::now();
  s.loading = loading;
  if (loading) {
    s.load_start = now;
  } else {
    s.last_load_ms =
        std::chrono::duration<double, std::milli>(now - s.load_start).count();
    s.ready_frames = 0;
    PDebug::info("Profiler: map loaded in {:.0f} ms", s.last_load_ms);
  }
}

void AddCpu(std::string_view name, double ms) { Add(name, ms, false); }
void AddGpu(std::string_view name, double ms) { Add(name, ms, true); }

void SetCounter(std::string_view name, double value) {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  auto it = s.counters.find(name);
  if (it == s.counters.end())
    it = s.counters.emplace(std::string(name), 0.0).first;
  it->second = value;
}

double FixedDeltaMs() { return GetConfig().fixed_dt; }

bool BenchFinished() {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  return s.bench_done;
}

bool BenchActive() {
  const Config& config = GetConfig();
  if (config.bench_frames == 0) return false;
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  return !s.bench_done;
}

std::string SummaryText() {
  if (!GetConfig().overlay) return {};
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  std::ostringstream out;
  out << std::format("frame {:.2f} ms ({:.0f} fps)\n", s.smooth_frame_ms,
                     1000.0 / std::max(s.smooth_frame_ms, 1e-6));
  for (int pass = 0; pass < 2; pass++) {
    out << (pass == 0 ? "CPU:\n" : "GPU:\n");
    for (const auto& [name, stat] : s.stats) {
      if (stat.gpu != (pass == 1)) continue;
      out << std::format("  {:<26} {:7.3f} ms\n", name, stat.smooth);
    }
  }
  for (const auto& [name, value] : s.counters) {
    out << std::format("  {:<26} {:.0f}\n", name, value);
  }
  return out.str();
}

void SetRecording(bool enabled) {
  GetState().recording.store(enabled, std::memory_order_relaxed);
}

bool IsRecording() {
  return GetState().recording.load(std::memory_order_relaxed);
}

void ClearHistory() {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  s.history.clear();
}

std::vector<FrameRecord> GetHistory() {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  return std::vector<FrameRecord>(s.history.begin(), s.history.end());
}

std::optional<FrameRecord> GetLatestFrame() {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  if (s.history.empty()) return std::nullopt;
  return s.history.back();
}

std::optional<FrameRecord> GetSlowestFrame() {
  State& s = GetState();
  std::lock_guard lock(s.mutex);
  if (s.history.empty()) return std::nullopt;
  const FrameRecord* best = &s.history.front();
  for (const auto& rec : s.history) {
    if (rec.total_ms > best->total_ms) best = &rec;
  }
  return *best;
}

const char* CurrentBreadcrumb() { return g_main_breadcrumb.data(); }

}  // namespace Mercury::Profiler
