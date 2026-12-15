// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// M6 simulation, profiling, light-probe baking, panel capture, and live
// editor flamegraph RPC tools (#539, #520):
//   - test_gameplay
//   - profile_simulation_frame
//   - bake_light_probes
//   - capture_editor_panel
//   - get_editor_flamegraph

#include "rpc/tools/simulation_m6.h"

#include <stb/stb_image_write.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "cmake_build.h"
#include "debugger/crash_reporter.h"
#include "debugger/profiler.h"
#include "editor_scene.h"
#include "input/input_script.h"
#include "introspection/introspection.h"
#include "os/filesystem.h"
#include "os/process.h"
#include "play_session.h"
#include "project/project.h"
#include "rpc/json_util.h"
#include "rpc/tool_registry.h"
#include "scene/scene.h"

namespace Mercury::rpc {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr int kPollIntervalMs = 100;
constexpr auto kBuildDeadline = std::chrono::seconds(540);
constexpr auto kRunDeadline = std::chrono::seconds(180);

ToolResult Error(std::string message) {
  return ToolResult{false, {{"error", std::move(message)}}, {}};
}

bool EncodePng(const std::vector<uint8_t>& rgba, int width, int height,
               std::vector<uint8_t>* out) {
  out->clear();
  auto cb = [](void* ctx, void* data, int size) {
    auto* vec = static_cast<std::vector<uint8_t>*>(ctx);
    const auto* b = static_cast<const uint8_t*>(data);
    vec->insert(vec->end(), b, b + size);
  };
  return stbi_write_png_to_func(cb, out, width, height, 4, rgba.data(),
                                width * 4) != 0 &&
         !out->empty();
}

std::string UniqueStamp() {
  static std::atomic<uint64_t> counter{0};
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::format("{}_{}", now, ++counter);
}

std::vector<std::string> TailLines(const std::string& text, size_t max_lines) {
  std::vector<std::string> lines;
  std::istringstream iss(text);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(std::move(line));
  }
  if (lines.size() > max_lines) {
    lines.erase(lines.begin(),
                lines.end() - static_cast<std::ptrdiff_t>(max_lines));
  }
  return lines;
}

bool ResolveExecutableForProject(const Project& project, fs::path* out_exe,
                                 bool* needs_build, std::string* error) {
  if (!project.GetBuildTarget().empty()) {
    *needs_build = true;
    const fs::path build_dir =
        project.GetRoot() / ".mercury" / "build" / "debug";
    *out_exe =
        cmake_build::ProjectExecutable(build_dir, project.GetBuildTarget());
    return true;
  }
  *needs_build = false;
  *out_exe = PlaySession::PlayerPath();
  std::error_code ec;
  if (out_exe->empty() || !fs::exists(*out_exe, ec) || ec) {
    *error = "mercury_player executable not found";
    return false;
  }
  return true;
}

// ====================================================== Async Job Manager ===

enum class SimJobKind { kTestGameplay, kProfileSim };

struct AssertionSpec {
  uint32_t at_frame = 0;
  std::string node;
  std::string component;
  std::string field;
  std::string op;
  json expected;
  double tolerance = 1e-3;
};

struct SimJob {
  SimJobKind kind = SimJobKind::kTestGameplay;
  EditorScene* scene = nullptr;
  std::weak_ptr<const void> token;
  ToolDone done;

  fs::path project_file;
  fs::path project_root;
  fs::path executable;
  std::string map;
  uint32_t frames = 60;
  uint32_t warmup_frames = 15;
  bool fixed_dt = true;

  bool waiting_for_build = false;
  std::chrono::steady_clock::time_point started_at;
  std::chrono::steady_clock::time_point run_started_at;
  std::unique_ptr<os::Process> process;
  std::string output;

  // test_gameplay fields
  fs::path script_path;
  std::map<uint32_t, fs::path> dump_paths;
  std::map<uint32_t, fs::path> capture_paths;
  std::vector<AssertionSpec> assertions;
  json validation_diagnostics = json::array();
  std::string saved_as;

  // profile_simulation_frame fields
  fs::path bench_json_path;
};

std::unique_ptr<SimJob>& ActiveSimJob() {
  static std::unique_ptr<SimJob> job;
  return job;
}

void StartPollTimer() {}
void StopPollTimerDeferred() {}

void CleanupSimFiles(const SimJob& job) {
  std::error_code ec;
  if (!job.script_path.empty()) fs::remove(job.script_path, ec);
  for (const auto& [f, p] : job.dump_paths) fs::remove(p, ec);
  for (const auto& [f, p] : job.capture_paths) fs::remove(p, ec);
  if (!job.bench_json_path.empty()) fs::remove(job.bench_json_path, ec);
}

bool LaunchSimProcess(SimJob& job, std::string* error) {
  auto proc = std::make_unique<os::Process>();
  std::vector<std::string> argv = {
      job.executable.string(),
      job.project_file.string(),
      "--map",
      job.map,
      "--headless",
      "--frames",
      std::to_string(job.kind == SimJobKind::kProfileSim
                         ? (job.warmup_frames + job.frames + 30)
                         : (job.frames + 5)),
  };
  std::vector<std::string> env;
  if (job.kind == SimJobKind::kTestGameplay) {
    env.push_back("MERCURY_INPUT_SCRIPT=" + job.script_path.string());
  } else {
    env.push_back("MERCURY_BENCH_WARMUP=" + std::to_string(job.warmup_frames));
    env.push_back("MERCURY_BENCH_FRAMES=" + std::to_string(job.frames));
    env.push_back("MERCURY_BENCH_JSON_OUT=" + job.bench_json_path.string());
    if (job.fixed_dt) env.push_back("MERCURY_FIXED_DT=1");
  }
  if (!proc->Start(argv, job.project_root, error, env)) return false;
  job.process = std::move(proc);
  job.run_started_at = std::chrono::steady_clock::now();
  return true;
}

// Resolve dotted/indexed paths such as "position.x", "position[1]", or "score".
const json* ResolveJsonPath(const json& root, std::string_view path) {
  const json* cur = &root;
  size_t pos = 0;
  while (pos < path.size()) {
    size_t dot = path.find('.', pos);
    std::string_view seg = (dot == std::string_view::npos)
                               ? path.substr(pos)
                               : path.substr(pos, dot - pos);
    pos = (dot == std::string_view::npos) ? path.size() : dot + 1;
    if (seg.empty()) continue;

    // Handle optional [idx] suffix, e.g. "position[0]".
    std::string_view key = seg;
    std::optional<size_t> index;
    if (size_t lb = seg.find('[');
        lb != std::string_view::npos && seg.back() == ']') {
      key = seg.substr(0, lb);
      std::string idx_str(seg.substr(lb + 1, seg.size() - lb - 2));
      try {
        index = static_cast<size_t>(std::stoul(idx_str));
      } catch (...) {
        return nullptr;
      }
    }

    if (!key.empty()) {
      if (cur->is_array()) {
        // Allow .x/.y/.z/.w shorthands on JSON arrays (vec2/vec3/vec4).
        size_t axis = std::string::npos;
        if (key == "x" || key == "r")
          axis = 0;
        else if (key == "y" || key == "g")
          axis = 1;
        else if (key == "z" || key == "b")
          axis = 2;
        else if (key == "w" || key == "a")
          axis = 3;
        if (axis == std::string::npos || axis >= cur->size()) return nullptr;
        cur = &((*cur)[axis]);
      } else if (cur->is_object()) {
        auto it = cur->find(std::string(key));
        if (it == cur->end()) return nullptr;
        cur = &(*it);
      } else {
        return nullptr;
      }
    }
    if (index.has_value()) {
      if (!cur->is_array() || *index >= cur->size()) return nullptr;
      cur = &((*cur)[*index]);
    }
  }
  return cur;
}

const json* FindDumpedNode(const json& dump, const std::string& node_query) {
  if (!dump.is_object() || !dump.contains("nodes") ||
      !dump["nodes"].is_array()) {
    return nullptr;
  }
  for (const auto& n : dump["nodes"]) {
    if (!n.is_object()) continue;
    const std::string p = n.value("path", "");
    const std::string name = n.value("name", "");
    if (p == node_query || name == node_query ||
        (p.size() > node_query.size() && p.ends_with("/" + node_query))) {
      return &n;
    }
  }
  return nullptr;
}

json EvaluateAssertion(const AssertionSpec& spec,
                       const std::map<uint32_t, json>& dumps) {
  json res = {
      {"at_frame", spec.at_frame},
      {"node", spec.node},
      {"component", spec.component},
      {"field", spec.field},
      {"op", spec.op},
      {"expected", spec.expected},
      {"passed", false},
  };
  auto it = dumps.find(spec.at_frame);
  if (it == dumps.end()) {
    res["reason"] =
        std::format("no runtime dump recorded at frame {}", spec.at_frame);
    return res;
  }
  const json* node_j = FindDumpedNode(it->second, spec.node);
  if (spec.op == "exists" && spec.component.empty() && spec.field.empty()) {
    res["passed"] = (node_j != nullptr);
    res["actual"] = (node_j != nullptr);
    return res;
  }
  if (spec.op == "not_exists" && spec.component.empty() && spec.field.empty()) {
    res["passed"] = (node_j == nullptr);
    res["actual"] = (node_j != nullptr);
    return res;
  }
  if (!node_j) {
    res["reason"] = std::format("node '{}' not found in dump at frame {}",
                                spec.node, spec.at_frame);
    return res;
  }

  const json* target_val = node_j;
  if (!spec.component.empty()) {
    const json* comp_j = nullptr;
    if ((spec.component == "Transform" || spec.component == "transform") &&
        node_j->contains("transform")) {
      comp_j = &(*node_j)["transform"];
    } else if (node_j->contains("components")) {
      const auto& comps = (*node_j)["components"];
      if (comps.is_object() && comps.contains(spec.component)) {
        comp_j = &comps[spec.component];
      } else if (comps.is_array()) {
        for (const auto& c : comps) {
          if (c.is_object() && c.value("type", "") == spec.component) {
            comp_j = c.contains("fields")
                         ? &c["fields"]
                         : (c.contains("props") ? &c["props"] : &c);
            break;
          }
        }
      }
    }
    if (spec.op == "exists" && spec.field.empty()) {
      res["passed"] = (comp_j != nullptr);
      res["actual"] = (comp_j != nullptr);
      return res;
    }
    if (spec.op == "not_exists" && spec.field.empty()) {
      res["passed"] = (comp_j == nullptr);
      res["actual"] = (comp_j != nullptr);
      return res;
    }
    if (!comp_j) {
      res["reason"] = std::format("component '{}' not found on node '{}'",
                                  spec.component, spec.node);
      return res;
    }
    target_val = comp_j;
  }

  if (!spec.field.empty()) {
    target_val = ResolveJsonPath(*target_val, spec.field);
    if (spec.op == "exists") {
      res["passed"] = (target_val != nullptr);
      res["actual"] = (target_val != nullptr);
      return res;
    }
    if (spec.op == "not_exists") {
      res["passed"] = (target_val == nullptr);
      res["actual"] = (target_val != nullptr);
      return res;
    }
    if (!target_val) {
      res["reason"] = std::format("field '{}' not found", spec.field);
      return res;
    }
  }

  res["actual"] = *target_val;
  if (spec.op == "eq") {
    res["passed"] = (*target_val == spec.expected);
  } else if (spec.op == "ne") {
    res["passed"] = (*target_val != spec.expected);
  } else if (spec.op == "gt" || spec.op == "gte" || spec.op == "lt" ||
             spec.op == "lte" || spec.op == "approx") {
    if (!target_val->is_number() || !spec.expected.is_number()) {
      res["reason"] = "numeric comparison requires numeric actual and expected";
      return res;
    }
    const double a = target_val->get<double>();
    const double e = spec.expected.get<double>();
    if (spec.op == "gt")
      res["passed"] = (a > e);
    else if (spec.op == "gte")
      res["passed"] = (a >= e);
    else if (spec.op == "lt")
      res["passed"] = (a < e);
    else if (spec.op == "lte")
      res["passed"] = (a <= e);
    else if (spec.op == "approx")
      res["passed"] = (std::fabs(a - e) <= spec.tolerance);
  } else if (spec.op == "contains") {
    if (target_val->is_string() && spec.expected.is_string()) {
      res["passed"] =
          (target_val->get<std::string>().find(
               spec.expected.get<std::string>()) != std::string::npos);
    } else if (target_val->is_array()) {
      bool found = false;
      for (const auto& item : *target_val) {
        if (item == spec.expected) found = true;
      }
      res["passed"] = found;
    } else {
      res["reason"] = "contains requires string or array actual value";
    }
  }
  return res;
}

void FinishSimJob(SimJob job, int exit_code,
                  const std::string& failure_reason) {
  ToolDone done = std::move(job.done);
  if (!failure_reason.empty()) {
    CleanupSimFiles(job);
    done(ToolResult{false,
                    {{"error", failure_reason},
                     {"exit_code", exit_code},
                     {"logs", TailLines(job.output, 50)}},
                    {}});
    return;
  }

  if (job.kind == SimJobKind::kTestGameplay) {
    std::map<uint32_t, json> dumps;
    json dumps_json = json::object();
    std::vector<std::string> load_errors;
    for (const auto& [frame, path] : job.dump_paths) {
      std::error_code ec;
      if (!fs::exists(path, ec) || ec) {
        load_errors.push_back(std::format("missing dump for frame {}", frame));
        continue;
      }
      json dj;
      std::string jerr;
      if (ReadJsonFile(path, dj, &jerr)) {
        dumps[frame] = dj;
        dumps_json[std::to_string(frame)] = std::move(dj);
      } else {
        load_errors.push_back(
            std::format("invalid dump JSON for frame {}: {}", frame, jerr));
      }
    }

    std::vector<Png> images;
    json captures_json = json::array();
    for (const auto& [frame, path] : job.capture_paths) {
      std::error_code ec;
      if (!fs::exists(path, ec) || ec) {
        load_errors.push_back(
            std::format("missing capture for frame {}", frame));
        continue;
      }
      std::ifstream f(path, std::ios::binary);
      std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                 std::istreambuf_iterator<char>());
      if (!bytes.empty()) {
        const std::string label = std::format("frame_{}.png", frame);
        captures_json.push_back(
            {{"frame", frame}, {"label", label}, {"bytes", bytes.size()}});
        images.push_back(Png{std::move(bytes), label});
      }
    }

    json assertion_results = json::array();
    size_t failed_count = 0;
    for (const auto& spec : job.assertions) {
      json r = EvaluateAssertion(spec, dumps);
      if (!r.value("passed", false)) failed_count++;
      assertion_results.push_back(std::move(r));
    }

    const bool all_passed =
        (exit_code == 0) && failed_count == 0 && load_errors.empty();
    CleanupSimFiles(job);

    json out = {
        {"passed", all_passed},
        {"exit_code", exit_code},
        {"map", job.map},
        {"frames", job.frames},
        {"total_assertions", job.assertions.size()},
        {"failed_assertions", failed_count},
        {"assertions", std::move(assertion_results)},
        {"validation_diagnostics", std::move(job.validation_diagnostics)},
        {"captures", std::move(captures_json)},
        {"dumps", std::move(dumps_json)},
        {"errors", std::move(load_errors)},
        {"logs", TailLines(job.output, 50)}};
    if (!job.saved_as.empty()) out["saved_as"] = job.saved_as;
    done(ToolResult{true, std::move(out), std::move(images)});
    return;
  }

  // kProfileSim
  json profile_json;
  std::string jerr;
  std::error_code ec;
  if (!fs::exists(job.bench_json_path, ec) || ec ||
      !ReadJsonFile(job.bench_json_path, profile_json, &jerr)) {
    CleanupSimFiles(job);
    done(ToolResult{
        false,
        {{"error",
          std::format("profiler did not produce JSON output (exit_code={}): {}",
                      exit_code, jerr)},
         {"logs", TailLines(job.output, 50)}},
        {}});
    return;
  }
  CleanupSimFiles(job);
  profile_json["map"] = job.map;
  profile_json["warmup_frames"] = job.warmup_frames;
  profile_json["fixed_dt"] = job.fixed_dt;
  profile_json["exit_code"] = exit_code;
  done(ToolResult{true, std::move(profile_json), {}});
}

std::string EscapeTomlString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (char c : s) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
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
        out.push_back(c);
        break;
    }
  }
  out.push_back('"');
  return out;
}

std::string JsonToTomlValue(const json& v) {
  if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
  if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
  if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
  if (v.is_number_float()) return v.dump();
  if (v.is_string()) return EscapeTomlString(v.get<std::string>());
  if (v.is_array()) {
    std::string out = "[";
    for (size_t i = 0; i < v.size(); ++i) {
      if (i > 0) out += ", ";
      out += JsonToTomlValue(v[i]);
    }
    out += "]";
    return out;
  }
  return EscapeTomlString(v.dump());
}

bool WriteMTestFile(const fs::path& dest, const std::string& name,
                    const std::string& map, uint32_t frames,
                    const std::string& user_script,
                    const std::set<uint32_t>& capture_frames,
                    const std::vector<AssertionSpec>& assertions,
                    std::string* error) {
  std::error_code ec;
  fs::create_directories(dest.parent_path(), ec);
  if (ec) {
    *error = std::format("failed to create directory {}: {}",
                         dest.parent_path().string(), ec.message());
    return false;
  }
  std::ostringstream toml;
  toml << "[mtest]\n";
  toml << "format = 2\n";
  toml << "name = " << EscapeTomlString(name) << "\n";
  toml << "map = " << EscapeTomlString(map) << "\n";
  toml << "frames = " << frames << "\n";
  if (!user_script.empty()) {
    toml << "input_script = " << EscapeTomlString(user_script) << "\n";
  }
  if (!capture_frames.empty()) {
    toml << "capture_at = [";
    bool first = true;
    for (uint32_t cf : capture_frames) {
      if (!first) toml << ", ";
      first = false;
      toml << cf;
    }
    toml << "]\n";
  }
  for (const AssertionSpec& a : assertions) {
    toml << "\n[[assertion]]\n";
    toml << "at_frame = " << a.at_frame << "\n";
    toml << "node = " << EscapeTomlString(a.node) << "\n";
    if (!a.component.empty()) {
      toml << "component = " << EscapeTomlString(a.component) << "\n";
    }
    if (!a.field.empty()) {
      toml << "field = " << EscapeTomlString(a.field) << "\n";
    }
    toml << "op = " << EscapeTomlString(a.op) << "\n";
    if (!a.expected.is_null()) {
      toml << "value = " << JsonToTomlValue(a.expected) << "\n";
    }
    if (std::fabs(a.tolerance - 1e-3) > 1e-9) {
      toml << "tolerance = " << a.tolerance << "\n";
    }
  }

  std::ofstream out(dest, std::ios::binary | std::ios::trunc);
  if (!out) {
    *error = std::format("failed to write {}", dest.string());
    return false;
  }
  out << toml.str();
  if (!out.good()) {
    *error = std::format("failed to flush {}", dest.string());
    return false;
  }
  return true;
}

// ====================================================== test_gameplay =======

void TestGameplayTool(EditorScene& scene, const json& args, ToolDone done) {
  auto project = scene.GetProject();
  if (!project) {
    done(Error("no project is open"));
    return;
  }
  if (ActiveSimJob()) {
    done(Error("another simulation/profiling job is already running"));
    return;
  }
  if (scene.PlayRef().IsBusy()) {
    done(Error("a Play or Build session is already active; stop it first"));
    return;
  }

  const bool save = args.value("save", false);
  if (scene.IsDirty()) {
    if (!save) {
      done(
          Error("the open map has unsaved changes (save first or pass "
                "save: true)"));
      return;
    }
    if (!scene.SaveMap()) {
      done(Error("failed to save the open map"));
      return;
    }
  }

  std::string map = args.value("map", std::string());
  if (map.empty()) map = scene.GetMapPath();
  if (map.empty()) map = project->GetMainMap();
  if (map.empty()) {
    done(Error("no map specified and project has no main map"));
    return;
  }

  const uint32_t frames =
      static_cast<uint32_t>(std::clamp(args.value("frames", 120), 1, 3600));

  // Optional static validation first.
  json validation_diags = json::array();
  if (args.value("validate", true)) {
    auto report = introspection::ValidateProject(*project);
    for (const auto& d : report.diagnostics) {
      if (d.severity == "error") {
        validation_diags.push_back({{"severity", "error"},
                                    {"file", d.file},
                                    {"line", d.line},
                                    {"message", d.message}});
      }
    }
    if (!validation_diags.empty()) {
      done(ToolResult{true,
                      {{"passed", false},
                       {"stage", "validate"},
                       {"validation_diagnostics", std::move(validation_diags)},
                       {"assertions", json::array()}},
                      {}});
      return;
    }
  }

  // Parse assertions.
  std::vector<AssertionSpec> assertions;
  std::set<uint32_t> dump_frames;
  if (args.contains("assertions") && args["assertions"].is_array()) {
    static const std::set<std::string> kOps = {
        "exists", "not_exists", "eq",  "ne",     "gt",
        "gte",    "lt",         "lte", "approx", "contains"};
    for (size_t i = 0; i < args["assertions"].size(); ++i) {
      const auto& a = args["assertions"][i];
      if (!a.is_object() || !a.contains("node") || !a["node"].is_string() ||
          !a.contains("op") || !a["op"].is_string()) {
        done(Error(
            std::format("assertions[{}] requires string 'node' and 'op'", i)));
        return;
      }
      AssertionSpec spec;
      spec.at_frame = static_cast<uint32_t>(
          std::clamp(a.value("at_frame", static_cast<int>(frames)), 1,
                     static_cast<int>(frames)));
      spec.node = a["node"].get<std::string>();
      spec.component = a.value("component", std::string());
      spec.field = a.value("field", std::string());
      spec.op = a["op"].get<std::string>();
      if (!kOps.contains(spec.op)) {
        done(Error(
            std::format("assertions[{}]: unsupported op '{}'", i, spec.op)));
        return;
      }
      if (a.contains("value")) spec.expected = a["value"];
      if (a.contains("tolerance") && a["tolerance"].is_number())
        spec.tolerance = a["tolerance"].get<double>();
      dump_frames.insert(spec.at_frame);
      assertions.push_back(std::move(spec));
    }
  }
  dump_frames.insert(frames);

  std::set<uint32_t> capture_frames;
  if (args.contains("capture_at") && args["capture_at"].is_array()) {
    for (const auto& cf : args["capture_at"]) {
      if (cf.is_number_integer()) {
        capture_frames.insert(static_cast<uint32_t>(
            std::clamp(cf.get<int>(), 1, static_cast<int>(frames))));
      }
    }
  }

  // Build input script text.
  std::ostringstream script;
  if (args.contains("input_script") && args["input_script"].is_string()) {
    script << args["input_script"].get<std::string>() << "\n";
  }
  if (args.contains("inputs") && args["inputs"].is_array()) {
    for (const auto& item : args["inputs"]) {
      if (!item.is_object()) continue;
      const uint32_t f = static_cast<uint32_t>(
          std::clamp(item.value("frame", 1), 1, static_cast<int>(frames)));
      const std::string cmd = item.value("command", std::string());
      if (cmd.empty()) continue;
      script << f << ' ' << cmd;
      if (item.contains("args") && item["args"].is_array()) {
        for (const auto& a : item["args"]) {
          if (a.is_string())
            script << ' ' << a.get<std::string>();
          else if (a.is_number())
            script << ' ' << a.dump();
        }
      }
      script << '\n';
    }
  }
  const std::string user_input_script = script.str();

  // Optional save_as: write a reusable .mtest file in the project.
  std::string saved_as;
  if (args.contains("save_as") && !args["save_as"].is_null()) {
    if (!args["save_as"].is_string() ||
        args["save_as"].get<std::string>().empty()) {
      done(Error("\"save_as\" must be a non-empty res://...mtest path"));
      return;
    }
    saved_as = args["save_as"].get<std::string>();
    if (!saved_as.starts_with("res://") || !saved_as.ends_with(".mtest")) {
      done(Error(
          "\"save_as\" must start with \"res://\" and end with \".mtest\""));
      return;
    }
    const std::string rel_str = saved_as.substr(6);
    if (rel_str.empty() || rel_str.find("..") != std::string::npos ||
        rel_str[0] == '/' || rel_str[0] == '\\') {
      done(Error("\"save_as\" must stay inside the project root"));
      return;
    }
    const fs::path dest = project->GetRoot() / fs::path(rel_str);
    std::string write_err;
    if (!WriteMTestFile(dest, dest.stem().string(), map, frames,
                        user_input_script, capture_frames, assertions,
                        &write_err)) {
      done(Error(write_err));
      return;
    }
  }

  // Check trust for C++ projects.
  fs::path exe;
  bool needs_build = false;
  std::string exe_err;
  if (!ResolveExecutableForProject(*project, &exe, &needs_build, &exe_err)) {
    done(Error(exe_err));
    return;
  }
  if (needs_build && !scene.Settings().IsProjectTrusted(project->GetRoot())) {
    done(
        Error("C++ project is not trusted; trust it in Project > Trust "
              "Editor Systems first"));
    return;
  }

  std::string cache_error;
  const fs::path cache_dir = project->EnsureCacheDir(&cache_error);
  const fs::path tmp_dir =
      cache_dir.empty()
          ? fs::path()
          : os::EnsureProjectCacheSubdir(cache_dir, "tmp", &cache_error);
  if (tmp_dir.empty()) {
    done(Error("Project cache: " + cache_error));
    return;
  }
  const std::string stamp = UniqueStamp();

  auto job = std::make_unique<SimJob>();
  job->kind = SimJobKind::kTestGameplay;
  job->scene = &scene;
  job->token = scene.LifetimeToken();
  job->done = std::move(done);
  job->project_file = project->GetFile();
  job->project_root = project->GetRoot();
  job->executable = exe;
  job->map = map;
  job->frames = frames;
  job->assertions = std::move(assertions);
  job->validation_diagnostics = std::move(validation_diags);
  job->saved_as = std::move(saved_as);
  job->started_at = std::chrono::steady_clock::now();

  for (uint32_t f : dump_frames) {
    const std::string rel =
        std::format(".mercury/tmp/tg_dump_{}_{}.json", stamp, f);
    job->dump_paths[f] = project->GetRoot() / rel;
    script << f << " dump " << rel << '\n';
  }
  for (uint32_t f : capture_frames) {
    const std::string rel =
        std::format(".mercury/tmp/tg_cap_{}_{}.png", stamp, f);
    job->capture_paths[f] = project->GetRoot() / rel;
    script << f << " capture " << rel << '\n';
  }
  script << frames << " quit\n";

  const std::string script_text = script.str();
  InputScript validator;
  std::string parse_err;
  if (!validator.LoadFromString(script_text, &parse_err)) {
    done = std::move(job->done);
    done(Error(std::format("invalid input script: {}", parse_err)));
    return;
  }

  job->script_path = tmp_dir / std::format("tg_script_{}.txt", stamp);
  if (!os::WriteFileAtomic(job->script_path, script_text)) {
    done = std::move(job->done);
    done(Error("failed to write temporary input script"));
    return;
  }

  if (needs_build) {
    scene.CancelScriptReconfigure();
    job->waiting_for_build = true;
    scene.PlayRef().Build(*project);
  } else {
    std::string lerr;
    if (!LaunchSimProcess(*job, &lerr)) {
      CleanupSimFiles(*job);
      done = std::move(job->done);
      done(Error(std::format("failed to launch headless runner: {}", lerr)));
      return;
    }
  }

  ActiveSimJob() = std::move(job);
  StartPollTimer();
}

// ============================================== profile_simulation_frame ===

void ProfileSimulationFrameTool(EditorScene& scene, const json& args,
                                ToolDone done) {
  auto project = scene.GetProject();
  if (!project) {
    done(Error("no project is open"));
    return;
  }
  if (ActiveSimJob()) {
    done(Error("another simulation/profiling job is already running"));
    return;
  }
  if (scene.PlayRef().IsBusy()) {
    done(Error("a Play or Build session is already active; stop it first"));
    return;
  }

  const bool save = args.value("save", false);
  if (scene.IsDirty()) {
    if (!save) {
      done(
          Error("the open map has unsaved changes (save first or pass "
                "save: true)"));
      return;
    }
    if (!scene.SaveMap()) {
      done(Error("failed to save the open map"));
      return;
    }
  }

  std::string map = args.value("map", std::string());
  if (map.empty()) map = scene.GetMapPath();
  if (map.empty()) map = project->GetMainMap();
  if (map.empty()) {
    done(Error("no map specified and project has no main map"));
    return;
  }

  fs::path exe;
  bool needs_build = false;
  std::string exe_err;
  if (!ResolveExecutableForProject(*project, &exe, &needs_build, &exe_err)) {
    done(Error(exe_err));
    return;
  }
  if (needs_build && !scene.Settings().IsProjectTrusted(project->GetRoot())) {
    done(
        Error("C++ project is not trusted; trust it in Project > Trust "
              "Editor Systems first"));
    return;
  }

  std::string cache_error;
  const fs::path cache_dir = project->EnsureCacheDir(&cache_error);
  const fs::path tmp_dir =
      cache_dir.empty()
          ? fs::path()
          : os::EnsureProjectCacheSubdir(cache_dir, "tmp", &cache_error);
  if (tmp_dir.empty()) {
    done(Error("Project cache: " + cache_error));
    return;
  }

  auto job = std::make_unique<SimJob>();
  job->kind = SimJobKind::kProfileSim;
  job->scene = &scene;
  job->token = scene.LifetimeToken();
  job->done = std::move(done);
  job->project_file = project->GetFile();
  job->project_root = project->GetRoot();
  job->executable = exe;
  job->map = map;
  job->warmup_frames = static_cast<uint32_t>(
      std::clamp(args.value("warmup_frames", 15), 0, 600));
  job->frames =
      static_cast<uint32_t>(std::clamp(args.value("frames", 60), 1, 1200));
  job->fixed_dt = args.value("fixed_dt", true);
  job->bench_json_path =
      tmp_dir / std::format("prof_sim_{}.json", UniqueStamp());
  job->started_at = std::chrono::steady_clock::now();

  if (needs_build) {
    scene.CancelScriptReconfigure();
    job->waiting_for_build = true;
    scene.PlayRef().Build(*project);
  } else {
    std::string lerr;
    if (!LaunchSimProcess(*job, &lerr)) {
      CleanupSimFiles(*job);
      done = std::move(job->done);
      done(Error(std::format("failed to launch profiler runner: {}", lerr)));
      return;
    }
  }

  ActiveSimJob() = std::move(job);
  StartPollTimer();
}

// ====================================================== bake_light_probes ===

ToolResult BakeLightProbesTool(EditorScene& scene, const json& args) {
  RenderHost* host = scene.GetRenderHost();
  if (!host) return Error("no RenderHost attached");

  int bounces = 0;
  int capture_size = 0;
  if (args.contains("bounces") && args["bounces"].is_number_integer()) {
    bounces = std::clamp(args["bounces"].get<int>(), 1, 4);
  }
  if (args.contains("capture_size") &&
      args["capture_size"].is_number_integer()) {
    capture_size = std::clamp(args["capture_size"].get<int>(), 64, 1024);
  }
  const bool capture_ba = args.value("capture_before_after", false);

  std::vector<Png> images;
  bool before_ok = false;
  if (capture_ba) {
    std::vector<uint8_t> rgba;
    int w = 640, h = 360;
    std::string why;
    if (host->RenderScenePixelsNow(&rgba, &w, &h, &why)) {
      std::vector<uint8_t> png;
      if (EncodePng(rgba, w, h, &png)) {
        images.push_back(Png{std::move(png), "before_bake.png"});
        before_ok = true;
      }
    }
  }

  RenderHost::LightProbeBakeResult bake;
  std::string why;
  if (!host->BakeLightProbesNow(bounces, capture_size, &bake, &why)) {
    return Error(why.empty() ? "light probe bake failed" : why);
  }

  bool after_ok = false;
  if (capture_ba) {
    std::vector<uint8_t> rgba;
    int w = 640, h = 360;
    std::string cap_why;
    if (host->RenderScenePixelsNow(&rgba, &w, &h, &cap_why)) {
      std::vector<uint8_t> png;
      if (EncodePng(rgba, w, h, &png)) {
        images.push_back(Png{std::move(png), "after_bake.png"});
        after_ok = true;
      }
    }
  }

  return ToolResult{true,
                    {{"baked", bake.baked},
                     {"capture_count", bake.capture_count},
                     {"bounces", bake.bounces},
                     {"capture_size", bake.capture_size},
                     {"center", {bake.center.x, bake.center.y, bake.center.z}},
                     {"elapsed_ms", bake.elapsed_ms},
                     {"before_captured", before_ok},
                     {"after_captured", after_ok}},
                    std::move(images)};
}

// =================================================== capture_editor_panel ===

ToolResult CaptureEditorPanelTool(EditorScene& scene, const json& args) {
  const std::string panel = args.value("panel", std::string("editor"));
  auto panels = scene.ListEditorPanels();
  json panel_list = json::array();
  for (const auto& p : panels) {
    panel_list.push_back({{"id", p.id},
                          {"caption", p.caption},
                          {"visible", p.visible},
                          {"width", p.width},
                          {"height", p.height}});
  }

  if (panel == "list") {
    return ToolResult{true,
                      {{"panels", std::move(panel_list)},
                       {"ui_attached", scene.HasPanelCaptureHooks()}},
                      {}};
  }

  auto cap = scene.CaptureEditorPanel(panel);
  if (!cap.ok) {
    return ToolResult{
        false,
        {{"error", cap.error}, {"available_panels", std::move(panel_list)}},
        {}};
  }
  std::vector<Png> images;
  if (!cap.png_bytes.empty()) {
    images.push_back(
        Png{std::move(cap.png_bytes), std::format("panel_{}.png", panel)});
  }
  return ToolResult{true,
                    {{"panel", panel},
                     {"width", cap.width},
                     {"height", cap.height},
                     {"png_bytes", images.empty() ? 0u : images[0].data.size()},
                     {"available_panels", std::move(panel_list)}},
                    std::move(images)};
}

// ================================================== get_editor_flamegraph ===

double Percentile(std::vector<double> v, double p) {
  if (v.empty()) return 0.0;
  std::sort(v.begin(), v.end());
  const size_t i =
      std::min(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5));
  return v[i];
}

json BuildFlameTree(const Profiler::FrameRecord& fr, double min_dur_us) {
  const size_t n = fr.spans.size();
  std::vector<double> child_sum(n, 0.0);
  std::vector<std::vector<size_t>> children(n);
  std::vector<size_t> roots;
  for (size_t i = 0; i < n; ++i) {
    const int p = fr.spans[i].parent;
    if (p >= 0 && static_cast<size_t>(p) < n) {
      children[static_cast<size_t>(p)].push_back(i);
      child_sum[static_cast<size_t>(p)] += fr.spans[i].duration_us;
    } else {
      roots.push_back(i);
    }
  }
  const double frame_us = std::max(fr.total_ms * 1000.0, 1.0);
  std::function<json(size_t)> build = [&](size_t idx) -> json {
    const auto& sp = fr.spans[idx];
    const double self_us = std::max(0.0, sp.duration_us - child_sum[idx]);
    json j = {
        {"name", sp.name},
        {"category", sp.category},
        {"start_us", sp.start_us},
        {"duration_us", sp.duration_us},
        {"self_us", self_us},
        {"pct_of_frame", (sp.duration_us / frame_us) * 100.0},
        {"depth", sp.depth},
    };
    json ch = json::array();
    for (size_t c : children[idx]) {
      if (fr.spans[c].duration_us >= min_dur_us) ch.push_back(build(c));
    }
    if (!ch.empty()) j["children"] = std::move(ch);
    return j;
  };
  json tree = json::array();
  for (size_t r : roots) {
    if (fr.spans[r].duration_us >= min_dur_us) tree.push_back(build(r));
  }
  return tree;
}

ToolResult GetEditorFlamegraphTool(EditorScene& scene, const json& args) {
  const std::string action = args.value("action", std::string("summary"));
  if (action == "reset") {
    Profiler::ClearHistory();
    return ToolResult{
        true,
        {{"action", "reset"}, {"recording", Profiler::IsRecording()}},
        {}};
  }
  if (action == "pause") {
    Profiler::SetRecording(false);
    return ToolResult{true, {{"action", "pause"}, {"recording", false}}, {}};
  }
  if (action == "resume") {
    Profiler::SetRecording(true);
    return ToolResult{true, {{"action", "resume"}, {"recording", true}}, {}};
  }

  const auto history = Profiler::GetHistory();
  const int top_n = std::clamp(args.value("top_n", 15), 1, 100);
  const double min_dur_us = std::max(0.0, args.value("min_duration_us", 0.0));

  std::vector<double> frame_ms;
  frame_ms.reserve(history.size());
  double sum_ms = 0.0;
  uint64_t slowest_idx = 0;
  double slowest_ms = -1.0;

  struct HotAgg {
    std::string category;
    double total_us = 0.0;
    double self_us = 0.0;
    double max_us = 0.0;
    uint64_t calls = 0;
  };
  std::map<std::string, HotAgg> hot_map;

  for (const auto& fr : history) {
    frame_ms.push_back(fr.total_ms);
    sum_ms += fr.total_ms;
    if (fr.total_ms > slowest_ms) {
      slowest_ms = fr.total_ms;
      slowest_idx = fr.frame_index;
    }
    const size_t n = fr.spans.size();
    std::vector<double> child_sum(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
      const int p = fr.spans[i].parent;
      if (p >= 0 && static_cast<size_t>(p) < n) {
        child_sum[static_cast<size_t>(p)] += fr.spans[i].duration_us;
      }
    }
    for (size_t i = 0; i < n; ++i) {
      const auto& sp = fr.spans[i];
      auto& agg = hot_map[sp.name];
      if (agg.category.empty()) agg.category = sp.category;
      agg.total_us += sp.duration_us;
      agg.self_us += std::max(0.0, sp.duration_us - child_sum[i]);
      agg.max_us = std::max(agg.max_us, sp.duration_us);
      agg.calls++;
    }
  }

  std::vector<std::pair<std::string, HotAgg>> hot_vec(hot_map.begin(),
                                                      hot_map.end());
  std::sort(hot_vec.begin(), hot_vec.end(), [](const auto& a, const auto& b) {
    return a.second.self_us > b.second.self_us;
  });
  const double total_recorded_us = std::max(sum_ms * 1000.0, 1.0);
  const double frame_count_d = std::max<double>(history.size(), 1.0);
  json hotspots = json::array();
  for (size_t i = 0; i < hot_vec.size() && static_cast<int>(i) < top_n; ++i) {
    const auto& [name, a] = hot_vec[i];
    hotspots.push_back({
        {"name", name},
        {"category", a.category},
        {"avg_total_ms", (a.total_us / frame_count_d) / 1000.0},
        {"avg_self_ms", (a.self_us / frame_count_d) / 1000.0},
        {"max_ms", a.max_us / 1000.0},
        {"pct_self_of_total", (a.self_us / total_recorded_us) * 100.0},
        {"calls", a.calls},
    });
  }

  // Pick requested frame (latest, slowest, or specific frame_index).
  const Profiler::FrameRecord* selected = nullptr;
  if (!history.empty()) {
    if (args.contains("frame") && args["frame"].is_number_integer()) {
      const uint64_t want = args["frame"].get<uint64_t>();
      for (const auto& fr : history) {
        if (fr.frame_index == want) {
          selected = &fr;
          break;
        }
      }
    } else if (args.contains("frame") && args["frame"].is_string() &&
               args["frame"].get<std::string>() == "slowest") {
      for (const auto& fr : history) {
        if (!selected || fr.total_ms > selected->total_ms) selected = &fr;
      }
    } else {
      selected = &history.back();
    }
  }

  const double avg_ms = history.empty() ? 0.0 : (sum_ms / frame_count_d);
  json out = {
      {"recording", Profiler::IsRecording()},
      {"frame_count", history.size()},
      {"avg_ms", avg_ms},
      {"fps", avg_ms > 1e-6 ? (1000.0 / avg_ms) : 0.0},
      {"p50_ms", Percentile(frame_ms, 0.5)},
      {"p95_ms", Percentile(frame_ms, 0.95)},
      {"p99_ms", Percentile(frame_ms, 0.99)},
      {"max_ms", history.empty() ? 0.0 : slowest_ms},
      {"slowest_frame_index", slowest_idx},
      {"hotspots", std::move(hotspots)},
  };

  if (RenderHost* host = scene.GetRenderHost()) {
    const auto rs = host->GetRenderStats();
    out["render_stats"] = {
        {"draw_calls", rs.draw_calls},
        {"proxies", rs.proxies},
        {"meshes", rs.meshes},
        {"textures", rs.textures},
        {"ui_renderables", rs.ui_renderables},
        {"probe_captures", rs.probe_captures},
        {"has_probe", rs.has_probe},
    };
  }

  if (selected) {
    out["selected_frame"] = {
        {"frame_index", selected->frame_index},
        {"total_ms", selected->total_ms},
        {"span_count", selected->spans.size()},
        {"counters", selected->counters},
        {"flamegraph", BuildFlameTree(*selected, min_dur_us)},
    };
  }

  return ToolResult{true, std::move(out), {}};
}

// ==================================================== get_crash_reports =====

ToolResult GetCrashReportsTool(EditorScene& /*scene*/, const json& args) {
  const std::string action = args.value("action", std::string("list"));
  if (action == "mark_read") {
    CrashReporter::MarkAllRead();
    return ToolResult{true, {{"action", "mark_read"}, {"ok", true}}, {}};
  }
  if (action == "clear") {
    CrashReporter::ClearReports();
    return ToolResult{true, {{"action", "clear"}, {"ok", true}}, {}};
  }
  const int limit = std::clamp(args.value("limit", 10), 1, 50);
  const bool include_text = args.value("include_text", true);
  auto reports = CrashReporter::ListReports(static_cast<size_t>(limit));
  json arr = json::array();
  for (const auto& r : reports) {
    json item = {
        {"filename", r.filename},   {"path", r.path.string()},
        {"timestamp", r.timestamp}, {"reason", r.reason},
        {"unread", r.unread},
    };
    if (include_text) item["report"] = r.full_text;
    arr.push_back(std::move(item));
  }
  return ToolResult{true,
                    {{"crash_dir", CrashReporter::CrashDirectory().string()},
                     {"count", arr.size()},
                     {"has_unread", CrashReporter::HasUnreadReports()},
                     {"reports", std::move(arr)}},
                    {}};
}

}  // namespace

void TickSimulationJobs() {
  auto& slot = ActiveSimJob();
  if (!slot) {
    StopPollTimerDeferred();
    return;
  }
  if (slot->token.expired()) {
    if (slot->process && slot->process->IsRunning()) slot->process->Kill();
    auto job = std::move(slot);
    StopPollTimerDeferred();
    FinishSimJob(std::move(*job), -1, "editor shut down while job was running");
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  if (slot->waiting_for_build) {
    slot->scene->PlayRef().Update();
    const auto play_state = slot->scene->PlayRef().GetState();
    if (play_state == PlaySession::State::kBuilding ||
        play_state == PlaySession::State::kDumpingSchema) {
      if (now - slot->started_at > kBuildDeadline) {
        slot->scene->PlayRef().Stop();
        auto job = std::move(slot);
        StopPollTimerDeferred();
        FinishSimJob(std::move(*job), -1, "script build timed out");
      }
      return;
    }
    if (!slot->scene->PlayRef().LastBuildSucceeded()) {
      auto job = std::move(slot);
      StopPollTimerDeferred();
      FinishSimJob(std::move(*job), 1, "script build failed");
      return;
    }
    slot->waiting_for_build = false;
    std::string lerr;
    if (!LaunchSimProcess(*slot, &lerr)) {
      auto job = std::move(slot);
      StopPollTimerDeferred();
      FinishSimJob(std::move(*job), -1,
                   std::format("failed to launch built game: {}", lerr));
      return;
    }
    return;
  }

  if (slot->process) {
    for (const auto& line : slot->process->TakeOutput()) {
      slot->output += line;
      slot->output.push_back('\n');
    }
    if (slot->process->IsRunning()) {
      if (now - slot->run_started_at > kRunDeadline) {
        slot->process->Kill();
        auto job = std::move(slot);
        StopPollTimerDeferred();
        FinishSimJob(std::move(*job), -1, "headless runner timed out");
      }
      return;
    }
    const int exit_code = slot->process->GetExitCode().value_or(-1);
    for (const auto& line : slot->process->TakeOutput()) {
      slot->output += line;
      slot->output.push_back('\n');
    }
    auto job = std::move(slot);
    StopPollTimerDeferred();
    FinishSimJob(std::move(*job), exit_code, {});
  }
}

std::string EvaluateGameplayAssertionJsonForTest(
    const std::string& spec_json, const std::string& dumps_json) {
  const json sj = json::parse(spec_json);
  const json dj = json::parse(dumps_json);
  AssertionSpec spec;
  spec.at_frame = sj.value("at_frame", 0u);
  spec.node = sj.value("node", std::string());
  spec.component = sj.value("component", std::string());
  spec.field = sj.value("field", std::string());
  spec.op = sj.value("op", std::string());
  if (sj.contains("value")) spec.expected = sj["value"];
  if (sj.contains("tolerance") && sj["tolerance"].is_number()) {
    spec.tolerance = sj["tolerance"].get<double>();
  }
  std::map<uint32_t, json> dumps;
  if (dj.is_object()) {
    for (const auto& [k, v] : dj.items()) {
      dumps[static_cast<uint32_t>(std::stoul(k))] = v;
    }
  }
  return EvaluateAssertion(spec, dumps).dump();
}

MERCURY_RPC_TOOL_ASYNC("test_gameplay", kExec, &TestGameplayTool);
MERCURY_RPC_TOOL_ASYNC("profile_simulation_frame", kExec,
                       &ProfileSimulationFrameTool);
MERCURY_RPC_TOOL("bake_light_probes", kWrite, &BakeLightProbesTool);
MERCURY_RPC_TOOL("capture_editor_panel", kRead, &CaptureEditorPanelTool);
MERCURY_RPC_TOOL("get_editor_flamegraph", kRead, &GetEditorFlamegraphTool);
MERCURY_RPC_TOOL("get_crash_reports", kRead, &GetCrashReportsTool);

}  // namespace Mercury::rpc
