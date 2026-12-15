// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// The play-in-editor tool group: play_start, play_stop, play_status,
// play_logs and inspect_runtime_entity. play_* drive the same PlaySession as
// the editor's Play button (editor_frame.cc), so an RPC session and a button
// session share the player, trust gate, build lock and Console. The typical
// sequence is play_start, then play_status / play_logs with the returned
// console_cursor to follow the build and the game, then play_stop.
// inspect_runtime_entity instead runs a short headless player with a scripted
// input file and reads back the dumps it wrote. The Go catalogue specs (names,
// descriptions, argument schemas) are in cli/internal/catalogue/catalogue.go
// (for play.rs.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "cmake_build.h"
#include "console.h"
#include "editor_scene.h"
#include "editor_settings.h"
#include "rpc/tool_registry.h"
#include "input/input_script.h"
#include "rpc/tools/console_json.h"
#include "rpc/tools/play.h"
#include "os/filesystem.h"
#include "os/process.h"
#include "play_session.h"
#include "project/project.h"

namespace Mercury {

namespace fs = std::filesystem;
namespace {

using nlohmann::json;
using rpc::ToolResult;

constexpr int kDefaultLogLimit = 200;
constexpr int kMaxLogLimit = 1000;

ToolResult Ok(json result) { return ToolResult{true, std::move(result), {}}; }

ToolResult Fail(const std::string& error) {
  return ToolResult{false, json{{"error", error}}, {}};
}

bool OptionalString(const json& args, const char* key,
                    std::optional<std::string>* out, std::string* error) {
  out->reset();
  if (!args.contains(key) || args.at(key).is_null()) return true;
  if (!args.at(key).is_string()) {
    *error = std::format("\"{}\" must be a string", key);
    return false;
  }
  *out = args.at(key).get<std::string>();
  return true;
}

bool OptionalBool(const json& args, const char* key, bool fallback, bool* out,
                  std::string* error) {
  *out = fallback;
  if (!args.contains(key) || args.at(key).is_null()) return true;
  if (!args.at(key).is_boolean()) {
    *error = std::format("\"{}\" must be true or false", key);
    return false;
  }
  *out = args.at(key).get<bool>();
  return true;
}

const char* StateName(PlaySession::State state) {
  switch (state) {
    case PlaySession::State::kIdle:
      return "idle";
    case PlaySession::State::kBuilding:
    case PlaySession::State::kDumpingSchema:
      return "building";
    case PlaySession::State::kRunning:
      return "running";
  }
  return "idle";
}

// PlaySession keeps the map it was started with private. Remember it here for
// play_status, tied to the scene's lifetime token so a new EditorScene in the
// same process cannot inherit a stale map from a previous session.
struct LastStart {
  std::weak_ptr<const void> lifetime;
  const EditorScene* scene = nullptr;
  std::string map;
};

LastStart& LastStarted() {
  static LastStart last;
  return last;
}

void RememberMap(EditorScene& scene, const std::string& map) {
  LastStart& last = LastStarted();
  last.lifetime = scene.LifetimeToken();
  last.scene = &scene;
  last.map = map;
}

std::optional<std::string> KnownMap(const EditorScene& scene) {
  const LastStart& last = LastStarted();
  if (last.scene == &scene && !last.lifetime.expired() && !last.map.empty()) {
    return last.map;
  }
  return std::nullopt;
}

// The map play_start would use when the caller does not give one: the open
// map, or the project's main map when no map is open.
std::string DefaultMap(EditorScene& scene, const Project& project) {
  if (!scene.GetMapPath().empty()) return scene.GetMapPath();
  return project.GetMainMap();
}

bool MapExists(const Project& project, const std::string& map) {
  if (!IsResPath(map)) return false;
  std::error_code ec;
  const fs::path file = project.Resolve(map);
  return !file.empty() && fs::exists(file, ec) && fs::is_regular_file(file, ec);
}

// ---------------------------------------------------------------- play_start

ToolResult PlayStart(EditorScene& scene, const json& args) {
  auto project = scene.GetProject();
  if (!project) return Fail("no project is open");

  PlaySession& play = scene.PlayRef();
  if (play.IsBusy()) {
    return Fail("already building/running; call play_stop first");
  }

  std::string error;
  std::optional<std::string> map_arg;
  bool save = false;
  bool start_paused = false;
  bool ignore_user_input = false;
  if (!OptionalString(args, "map", &map_arg, &error) ||
      !OptionalBool(args, "save", false, &save, &error) ||
      !OptionalBool(args, "paused", false, &start_paused, &error) ||
      !OptionalBool(args, "ignore_user_input", start_paused, &ignore_user_input,
                    &error)) {
    return Fail(error);
  }
  std::vector<std::string> extra_env;
  if (auto it = args.find("env"); it != args.end() && !it->is_null()) {
    if (!it->is_array()) {
      return Fail("env must be an array of KEY=VALUE strings");
    }
    for (const auto& item : *it) {
      if (!item.is_string()) {
        return Fail("env entries must be KEY=VALUE strings");
      }
      const std::string kv = item.get<std::string>();
      const size_t eq = kv.find('=');
      if (eq == std::string::npos || eq == 0) {
        return Fail("env entries must have KEY=VALUE format");
      }
      extra_env.push_back(kv);
    }
  }

  const std::string map = map_arg ? *map_arg : DefaultMap(scene, *project);
  if (map.empty()) {
    return Fail("no map is open and the project has no main map; pass \"map\"");
  }
  if (!MapExists(*project, map)) {
    return Fail(std::format(
        "map not found: {} (give a res:// path to an existing map)", map));
  }

  // The editor's Play button saves the open map first (editor_frame.cc). An
  // agent has to ask for that explicitly: unlike the button, it cannot be
  // surprised by a write to its map.
  if (scene.IsDirty()) {
    if (!save) {
      return Fail(
          "the open map has unsaved changes; call save_map or pass "
          "save: true");
    }
    if (!scene.SaveMap()) return Fail("could not save the open map");
  }

  // There is no UI to confirm the prompt here, and PlaySession::Begin fails
  // closed for an untrusted C++ project. Report the reason as a tool error
  // rather than returning a "running" state that never starts.
  const std::string target = project->GetBuildTarget();
  if (!target.empty() &&
      !scene.Settings().IsProjectTrusted(project->GetRoot())) {
    ToolResult result = Fail(
        "project is not trusted to run native code; open the editor "
        "and confirm the trust prompt");
    result.result["suggestion"] =
        "use Project > Trust Editor Systems in the editor, then retry";
    return result;
  }

  fs::path executable;
  if (target.empty()) {
    executable = PlaySession::PlayerPath();
  } else {
    const fs::path build_dir =
        project->GetRoot() / ".mercury" / "build" / "debug";
    executable = cmake_build::ProjectExecutable(build_dir, target);
  }

  const uint64_t console_cursor = scene.ConsoleRef().LatestCursor();
  play.Play(*project, map, start_paused, ignore_user_input,
            std::move(extra_env));
  if (!play.IsBusy()) {
    ToolResult result =
        Fail("play could not start; see the console for the reason");
    result.result["console_cursor"] = console_cursor;
    return result;
  }
  RememberMap(scene, map);
  return Ok({{"state", StateName(play.GetState())},
             {"map", map},
             {"paused", start_paused},
             {"user_input_ignored", ignore_user_input},
             {"target", target},
             {"executable", executable.string()},
             {"console_cursor", console_cursor}});
}

// ----------------------------------------------------------------- play_stop

ToolResult PlayStop(EditorScene& scene, const json&) {
  scene.PlayRef().Stop();
  return Ok({{"state", StateName(scene.PlayRef().GetState())}});
}

// ---------------------------------------------------------------- play_status

ToolResult PlayStatus(EditorScene& scene, const json&) {
  const PlaySession& play = scene.PlayRef();
  json result = {{"state", StateName(play.GetState())},
                 {"last_build_succeeded", play.LastBuildSucceeded()}};
  if (auto map = KnownMap(scene)) result["map"] = *map;
  if (auto project = scene.GetProject()) {
    const std::string target = project->GetBuildTarget();
    result["target"] = target;
    if (!target.empty()) {
      const fs::path build_dir =
          project->GetRoot() / ".mercury" / "build" / "debug";
      result["executable"] =
          cmake_build::ProjectExecutable(build_dir, target).string();
    } else {
      result["executable"] = PlaySession::PlayerPath().string();
    }
  }
  // The game writes this snapshot every few frames; a missing or stale file
  // while running is itself information (a hung process).
  if (play.IsRunning()) {
    const fs::path& status_path = play.StatusPath();
    std::error_code ec;
    if (!status_path.empty() && fs::exists(status_path, ec) && !ec) {
      if (const auto text = os::ReadText(status_path)) {
        const json status = json::parse(*text, nullptr, false);
        if (!status.is_discarded()) {
          for (const char* key :
               {"frames", "sim_frames", "sim_time", "fps", "map_loading",
                "paused", "user_input_ignored", "script_frame", "headless",
                "window_width", "window_height", "held_keys", "held_mouse",
                "cursor"}) {
            if (status.contains(key)) result[key] = status[key];
          }
        }
      }
    }
  }
  return Ok(std::move(result));
}

// ----------------------------------------------------------------- play_logs

bool ParseLevels(const json& args,
                 std::optional<std::vector<Console::Level>>* out,
                 std::string* error) {
  out->reset();
  if (!args.contains("levels") || args.at("levels").is_null()) return true;
  const json& levels = args.at("levels");
  if (!levels.is_array()) {
    *error =
        "\"levels\" must be an array of \"info\", \"warning\" and/or "
        "\"error\"";
    return false;
  }
  std::vector<Console::Level> parsed;
  for (const json& value : levels) {
    if (!value.is_string()) {
      *error =
          "\"levels\" must contain only \"info\", \"warning\" and/or "
          "\"error\"";
      return false;
    }
    const std::string name = value.get<std::string>();
    if (name == "info") {
      parsed.push_back(Console::Level::kInfo);
    } else if (name == "warning") {
      parsed.push_back(Console::Level::kWarning);
    } else if (name == "error") {
      parsed.push_back(Console::Level::kError);
    } else {
      *error = std::format(
          "\"levels\" contains an unknown level \"{}\"; use \"info\", "
          "\"warning\" or \"error\"",
          name);
      return false;
    }
  }
  *out = std::move(parsed);
  return true;
}

bool Wanted(const Console::Entry& entry,
            const std::optional<std::vector<Console::Level>>& levels) {
  if (entry.line.source != Console::Source::kBuild &&
      entry.line.source != Console::Source::kGame) {
    return false;
  }
  return !levels || std::find(levels->begin(), levels->end(),
                              entry.line.level) != levels->end();
}

ToolResult PlayLogs(EditorScene& scene, const json& args) {
  std::string error;
  size_t limit = 0;
  std::optional<uint64_t> cursor;
  std::optional<std::vector<Console::Level>> levels;
  if (!rpc::ParseConsoleLimit(args, kDefaultLogLimit, kMaxLogLimit, &limit,
                              &error) ||
      !rpc::ParseConsoleCursor(args, scene.ConsoleRef(), &cursor, &error) ||
      !ParseLevels(args, &levels, &error)) {
    return Fail(error);
  }

  // Read every level the console holds and filter here: the source filter is
  // RPC-side, and limit/truncated/next_cursor must count only the lines this
  // tool returns, like read_console does with its level filter.
  Console& console = scene.ConsoleRef();
  const Console::Page raw = console.ReadFrom(
      cursor, Console::Level::kInfo, std::numeric_limits<size_t>::max());
  std::vector<Console::Entry> matches;
  for (const Console::Entry& entry : raw.entries) {
    if (Wanted(entry, levels)) matches.push_back(entry);
  }

  Console::Page page;
  page.dropped = raw.dropped;
  page.next_cursor = raw.next_cursor;
  if (cursor) {
    if (matches.size() > limit) {
      matches.resize(limit);
      page.truncated = true;
    }
    if (!matches.empty()) page.next_cursor = matches.back().seq + 1;
    page.entries = std::move(matches);
  } else {
    const size_t first = matches.size() > limit ? matches.size() - limit : 0;
    page.truncated = first > 0;
    page.entries.assign(matches.begin() + first, matches.end());
  }

  json result = rpc::ConsolePageToJson(page);
  result["state"] = StateName(scene.PlayRef().GetState());
  return Ok(std::move(result));
}

// ------------------------------------------------------ inspect_runtime_entity
//
// Unlike play_*, which drives PlaySession, this starts its own short-lived
// mercury_player with MERCURY_INPUT_SCRIPT. The script writes runtime dumps
// (see mercury/introspection/runtime_dump.h) and quits. os::Process is the
// same child-process helper PlaySession and build_scripts use; the timer and
// scene lifetime token follow the build_scripts job so an editor shutdown or
// a stuck child cannot strand the RPC call.

constexpr auto kInspectPollInterval = std::chrono::milliseconds(100);
constexpr auto kInspectDeadline = std::chrono::seconds(120);
// A C++ project's first configure and build can take minutes; this covers
// that step only, before the run's own deadline starts.
constexpr auto kInspectBuildDeadline = std::chrono::seconds(540);
constexpr size_t kInspectLogTail = 50;

struct InputLine {
  uint32_t frame = 0;
  std::string command;
  std::vector<std::string> args;
};

struct InspectJob {
  EditorScene* scene = nullptr;
  std::weak_ptr<const void> lifetime;
  rpc::ToolDone done;
  fs::path script_path;
  std::vector<uint32_t> dump_frames;
  std::vector<fs::path> dump_paths;
  int frames_run = 0;
  std::unique_ptr<os::Process> process;
  std::vector<std::string> output;
  std::chrono::steady_clock::time_point deadline;
  // Native (C++) projects: build the game target first, then run that
  // executable instead of the stock mercury_player.
  fs::path executable;
  fs::path project_file;
  std::string map;
  uint32_t frames = 0;
  bool waiting_for_build = false;
};

std::unique_ptr<InspectJob>& ActiveInspect() {
  static std::unique_ptr<InspectJob> job;
  return job;
}

void StopInspectPolling(InspectJob&) {}

void RemoveInspectFiles(InspectJob& job) {
  std::error_code ec;
  for (const fs::path& path : job.dump_paths) fs::remove(path, ec);
  if (!job.script_path.empty()) {
    fs::remove(job.script_path, ec);
    fs::remove(job.script_path.parent_path(), ec);  // .mercury/tmp if empty
  }
}

bool LaunchInspectProcess(InspectJob& job, std::string* error) {
  auto process = std::make_unique<os::Process>();
  const std::vector<std::string> player_args = {job.executable.string(),
                                                job.project_file.string(),
                                                "--map",
                                                job.map,
                                                "--headless",
                                                "--frames",
                                                std::to_string(job.frames + 5)};
  if (!process->Start(player_args, job.scene->GetProject()->GetRoot(), error,
                      {"MERCURY_INPUT_SCRIPT=" + job.script_path.string()})) {
    return false;
  }
  job.process = std::move(process);
  return true;
}

bool ParseUint(const json& value, uint32_t* out) {
  uint64_t number = 0;
  if (value.is_number_unsigned()) {
    number = value.get<uint64_t>();
  } else if (value.is_number_integer()) {
    // nlohmann stores a literal C++ int as a signed number, while the JSON
    // parser reading a non-negative integer makes it unsigned; accept both.
    const int64_t signed_number = value.get<int64_t>();
    if (signed_number < 0) return false;
    number = static_cast<uint64_t>(signed_number);
  } else {
    return false;
  }
  if (number > std::numeric_limits<uint32_t>::max()) return false;
  *out = static_cast<uint32_t>(number);
  return true;
}

bool ParseInputLines(const json& args, uint32_t frames,
                     std::vector<InputLine>* out, std::string* error) {
  out->clear();
  if (!args.contains("inputs") || args.at("inputs").is_null()) return true;
  const json& inputs = args.at("inputs");
  if (!inputs.is_array()) {
    *error = "\"inputs\" must be an array of input steps";
    return false;
  }
  static const char* kAllowed[] = {"press", "release", "tap", "mouse", "look"};
  for (const json& value : inputs) {
    if (!value.is_object()) {
      *error = "\"inputs\" must contain only objects";
      return false;
    }
    InputLine line;
    if (!value.contains("frame") ||
        !ParseUint(value.at("frame"), &line.frame) || line.frame < 1 ||
        line.frame > frames) {
      *error = "each input \"frame\" must be an integer from 1 to " +
               std::to_string(frames);
      return false;
    }
    if (!value.contains("command") || !value.at("command").is_string()) {
      *error = "each input needs a string \"command\"";
      return false;
    }
    line.command = value.at("command").get<std::string>();
    if (std::find(std::begin(kAllowed), std::end(kAllowed), line.command) ==
        std::end(kAllowed)) {
      *error = "input command \"" + line.command +
               "\" is not allowed; use press, release, tap, mouse or look";
      return false;
    }
    if (!value.contains("args")) {
      // No arguments is valid for this schema, but the player would reject
      // the line; report it here instead.
      *error = "input \"" + line.command + "\" needs an \"args\" array";
      return false;
    }
    const json& step_args = value.at("args");
    if (!step_args.is_array()) {
      *error = "input \"args\" must be an array of strings";
      return false;
    }
    for (const json& argument : step_args) {
      if (!argument.is_string()) {
        *error = "input \"args\" must contain only strings";
        return false;
      }
      const std::string arg_str = argument.get<std::string>();
      if (arg_str.empty()) {
        *error = "input \"args\" entries must not be empty";
        return false;
      }
      for (unsigned char ch : arg_str) {
        if (std::iscntrl(ch) || std::isspace(ch)) {
          *error =
              "input \"args\" entries must not contain whitespace or control "
              "characters";
          return false;
        }
      }
      line.args.push_back(arg_str);
    }
    const size_t expected = line.command == "press" ||
                                    line.command == "release" ||
                                    line.command == "tap"
                                ? 1u
                                : 2u;
    if (line.args.size() != expected) {
      *error = "input \"" + line.command + "\" needs " +
               std::to_string(expected) + " argument(s)";
      return false;
    }
    std::string probe_line = "0 " + line.command;
    for (const std::string& arg_str : line.args) probe_line += " " + arg_str;
    probe_line += "\n";
    InputScript probe;
    std::string script_error;
    if (!probe.LoadFromString(probe_line, &script_error)) {
      *error = script_error.empty() ? "invalid input step" : script_error;
      return false;
    }
    out->push_back(std::move(line));
  }
  return true;
}

// Builds the answer once the child has exited. The dump files are read here
// (not by TickRuntimeInspect) so the whole output is available, then removed.
void FinishInspectJob(std::unique_ptr<InspectJob> job,
                      const std::string& forced_error) {
  const bool alive = !job->lifetime.expired();
  json errors = json::array();
  json dumps = json::array();
  if (!alive) {
    errors.push_back("editor shutting down");
  } else {
    for (size_t i = 0; i < job->dump_paths.size(); i++) {
      const auto text = os::ReadText(job->dump_paths[i]);
      if (!text) {
        errors.push_back("could not read dump at frame " +
                         std::to_string(job->dump_frames[i]));
        continue;
      }
      try {
        const json document = json::parse(*text);
        dumps.push_back({{"frame", job->dump_frames[i]},
                         {"nodes", document.value("nodes", json::array())}});
        for (const json& problem : document.value("errors", json::array())) {
          errors.push_back(problem.get<std::string>());
        }
      } catch (const json::exception&) {
        errors.push_back("invalid dump at frame " +
                         std::to_string(job->dump_frames[i]));
      }
    }
  }
  const int exit_code = job->process && job->process->GetExitCode()
                            ? *job->process->GetExitCode()
                            : 1;
  for (const std::string& line : job->output) {
    std::string lower = line;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) {
      return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    if (lower.find("error") != std::string::npos) errors.push_back(line);
  }
  json log_tail = json::array();
  const size_t first = job->output.size() > kInspectLogTail
                           ? job->output.size() - kInspectLogTail
                           : 0;
  for (size_t i = first; i < job->output.size(); i++)
    log_tail.push_back(job->output[i]);

  // A run is only a success if it exited normally AND every requested
  // dump_at frame produced a readable dump. Missing or invalid dumps are
  // still listed in "errors".
  const bool all_dumps_read = dumps.size() == job->dump_frames.size();
  const bool ok =
      alive && forced_error.empty() && exit_code == 0 && all_dumps_read;
  json result = {{"ok", ok},
                 {"frames_run", ok ? job->frames_run : 0},
                 {"dumps", std::move(dumps)},
                 {"errors", std::move(errors)},
                 {"log_tail", std::move(log_tail)},
                 {"executable", job->executable.string()},
                 {"target", alive && job->scene && job->scene->GetProject()
                                ? job->scene->GetProject()->GetBuildTarget()
                                : ""}};
  if (!ok) {
    if (!forced_error.empty()) {
      result["error"] = forced_error;
    } else if (!all_dumps_read) {
      result["error"] =
          "the run finished but not every requested dump could be read; see "
          "errors";
    } else {
      result["error"] = "the headless player did not finish successfully";
    }
  }
  StopInspectPolling(*job);
  RemoveInspectFiles(*job);
  rpc::ToolDone done = std::move(job->done);
  done(ToolResult{ok, std::move(result), {}});
}

void InspectRuntimeEntityTool(EditorScene& scene, const json& args,
                              rpc::ToolDone done) {
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }
  if (ActiveInspect() || scene.PlayRef().IsBusy()) {
    done(
        Fail("a Play session or runtime inspection is already running; call "
             "play_stop first or wait for it to finish"));
    return;
  }

  std::string error;
  std::optional<std::string> map_arg;
  bool save = false;
  if (!OptionalString(args, "map", &map_arg, &error) ||
      !OptionalBool(args, "save", false, &save, &error)) {
    done(Fail(error));
    return;
  }
  uint32_t frames = 60;
  if (args.contains("frames") && !args.at("frames").is_null() &&
      !ParseUint(args.at("frames"), &frames)) {
    done(Fail("\"frames\" must be an integer from 1 to 3600"));
    return;
  }
  if (frames < 1 || frames > 3600) {
    done(Fail("\"frames\" must be between 1 and 3600"));
    return;
  }
  std::vector<uint32_t> dump_frames;
  if (args.contains("dump_at") && !args.at("dump_at").is_null()) {
    if (!args.at("dump_at").is_array()) {
      done(Fail("\"dump_at\" must be an array of frame numbers"));
      return;
    }
    for (const json& value : args.at("dump_at")) {
      uint32_t frame = 0;
      if (!ParseUint(value, &frame) || frame < 1 || frame > frames) {
        done(Fail("\"dump_at\" frames must be between 1 and " +
                  std::to_string(frames)));
        return;
      }
      dump_frames.push_back(frame);
    }
  } else {
    dump_frames.push_back(frames);
  }
  std::sort(dump_frames.begin(), dump_frames.end());
  dump_frames.erase(std::unique(dump_frames.begin(), dump_frames.end()),
                    dump_frames.end());

  std::vector<InputLine> input_lines;
  if (!ParseInputLines(args, frames, &input_lines, &error)) {
    done(Fail(error));
    return;
  }
  std::stable_sort(
      input_lines.begin(), input_lines.end(),
      [](const InputLine& a, const InputLine& b) { return a.frame < b.frame; });

  std::vector<std::string> nodes;
  if (args.contains("nodes") && !args.at("nodes").is_null()) {
    if (!args.at("nodes").is_array()) {
      done(Fail("\"nodes\" must be an array of node paths"));
      return;
    }
    for (const json& value : args.at("nodes")) {
      if (!value.is_string()) {
        done(Fail("\"nodes\" must contain only node paths"));
        return;
      }
      const std::string path = value.get<std::string>();
      // The input script separates paths with ';' and keeps their spaces.
      if (path.find(';') != std::string::npos ||
          path.find('\n') != std::string::npos) {
        done(Fail(
            "a \"nodes\" entry must not contain ';' or a newline: the input "
            "script joins paths with ';'"));
        return;
      }
      if (path == "*") {
        nodes.clear();  // wildcard: dump every node
        break;
      }
      nodes.push_back(path);
    }
  }

  const std::string map = map_arg ? *map_arg : DefaultMap(scene, *project);
  if (map.empty()) {
    done(Fail("no map is open and the project has no main map; pass \"map\""));
    return;
  }
  if (!MapExists(*project, map)) {
    done(Fail(std::format(
        "map not found: {} (give a res:// path to an existing map)", map)));
    return;
  }
  // The same explicit-save policy as play_start: an agent must not write its
  // open map unless it asked for it.
  if (scene.IsDirty()) {
    if (!save) {
      done(
          Fail("the open map has unsaved changes; call save_map or pass save: "
               "true"));
      return;
    }
    if (!scene.SaveMap()) {
      done(Fail("could not save the open map"));
      return;
    }
  }

  const std::string build_target = project->GetBuildTarget();
  fs::path executable;
  if (build_target.empty()) {
    executable = PlaySession::PlayerPath();
    if (executable.empty()) {
      done(
          Fail("mercury_player was not found next to the editor; build the "
               "mercury_player target to use inspect_runtime_entity"));
      return;
    }
  } else if (!scene.Settings().IsProjectTrusted(project->GetRoot())) {
    ToolResult result = Fail(
        "project is not trusted to run native code; open the editor and "
        "confirm the trust prompt");
    result.result["suggestion"] =
        "use Project > Trust Editor Systems in the editor, then retry";
    done(std::move(result));
    return;
  }
  std::string cache_error;
  const fs::path cache = project->EnsureCacheDir(&cache_error);
  if (cache.empty()) {
    done(Fail("Project cache: " + cache_error));
    return;
  }
  const fs::path temp_dir =
      os::EnsureProjectCacheSubdir(cache, "tmp", &cache_error);
  if (temp_dir.empty()) {
    done(Fail("Project cache tmp: " + cache_error));
    return;
  }

  // The job reads the dumps back by absolute path. The script gets a relative
  // path instead: its file argument is the first whitespace token, so an
  // absolute path under a directory with spaces would be split into nodes.
  // Application::WritePendingDump resolves it against the project root.
  std::vector<fs::path> dump_paths;
  std::error_code ec;
  for (uint32_t frame : dump_frames) {
    const fs::path dump_path =
        temp_dir / ("dump_" + std::to_string(frame) + ".json");
    const fs::file_status st = fs::symlink_status(dump_path, ec);
    if (st.type() != fs::file_type::not_found &&
        (fs::is_symlink(st) || fs::is_regular_file(st))) {
      fs::remove(dump_path, ec);
    }
    dump_paths.push_back(dump_path);
  }

  const std::string stamp = std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const fs::path script_path = temp_dir / ("inspect_" + stamp + ".txt");
  std::string script;
  const auto append_line = [&script](const std::string& line) {
    script += line + "\n";
  };
  for (const InputLine& line : input_lines) {
    std::string text = std::format("{} {}", line.frame, line.command);
    for (const std::string& argument : line.args) text += " " + argument;
    append_line(text);
  }
  for (size_t i = 0; i < dump_frames.size(); i++) {
    std::string text = std::format("{} dump .mercury/tmp/dump_{}.json",
                                   dump_frames[i], dump_frames[i]);
    for (size_t n = 0; n < nodes.size(); n++) {
      text += (n == 0 ? " " : ";");
      text += nodes[n];
    }
    append_line(text);
  }
  append_line(std::format("{} quit", frames));
  if (!os::WriteFileAtomic(script_path, script)) {
    done(Fail("could not write the input script to the project cache"));
    return;
  }

  auto job = std::make_unique<InspectJob>();
  job->scene = &scene;
  job->lifetime = scene.LifetimeToken();
  job->done = std::move(done);
  job->script_path = script_path;
  job->frames_run = static_cast<int>(frames);
  job->deadline = std::chrono::steady_clock::now() + kInspectDeadline;
  job->dump_paths = std::move(dump_paths);
  job->dump_frames = std::move(dump_frames);
  job->project_file = project->GetFile();
  job->map = map;
  job->frames = frames;

  if (!build_target.empty()) {
    // The game's C++ is only in its own executable. Build it through the
    // same PlaySession path (same trust gate, SDK and lock) as Play, then
    // launch that executable below once the build finishes.
    std::string build_error;
    const fs::path build_dir =
        os::EnsureProjectBuildDir(project->GetRoot(), "debug", &build_error);
    if (build_dir.empty()) {
      RemoveInspectFiles(*job);
      job->done(Fail("Project build: " + build_error));
      return;
    }
    job->executable = cmake_build::ProjectExecutable(build_dir, build_target);
    scene.CancelScriptReconfigure();
    scene.PlayRef().Build(*project);
    if (scene.PlayRef().IsBusy()) {
      job->waiting_for_build = true;
      // A cold configure+build can take minutes; the run's 120 s deadline
      // applies once the build is done.
      job->deadline = std::chrono::steady_clock::now() + kInspectBuildDeadline;
    } else if (!scene.PlayRef().LastBuildSucceeded()) {
      RemoveInspectFiles(*job);
      job->done(Fail("the C++ build could not start; see the editor Console"));
      return;
    }
  } else {
    job->executable = executable;
  }

  if (!job->waiting_for_build) {
    std::string start_error;
    if (!LaunchInspectProcess(*job, &start_error)) {
      job->done(Fail("could not start " + job->executable.string() + ": " +
                     start_error));
      fs::remove(script_path, ec);
      fs::remove(temp_dir, ec);
      return;
    }
  }
  ActiveInspect() = std::move(job);
}

// ------------------------------------------------------- play_input/artifact

bool ValidateLiveInputLine(const std::string& line, std::string* error) {
  return InputScript::ValidateLiveCommand(line, /*allow_control=*/false, error);
}

ToolResult PlayPause(EditorScene& scene, const json&) {
  auto project = scene.GetProject();
  if (!project) return Fail("no project is open");
  if (!scene.PlayRef().IsRunning()) {
    return Fail("no Play session is running; call play_start first");
  }
  if (!scene.PlayRef().WriteInput("pause")) {
    return Fail("could not write to the game process; is it still running?");
  }
  return Ok({{"paused", true}});
}

ToolResult PlayResume(EditorScene& scene, const json& args) {
  auto project = scene.GetProject();
  if (!project) return Fail("no project is open");
  if (!scene.PlayRef().IsRunning()) {
    return Fail("no Play session is running; call play_start first");
  }
  bool restore_user_input = false;
  std::string err;
  if (!OptionalBool(args, "restore_user_input", false, &restore_user_input,
                    &err)) {
    return Fail(err);
  }
  if (restore_user_input) {
    if (!scene.PlayRef().WriteInput("user_input on")) {
      return Fail("could not write to the game process; is it still running?");
    }
  }
  if (!scene.PlayRef().WriteInput("resume")) {
    return Fail("could not write to the game process; is it still running?");
  }
  json res = {{"paused", false}};
  if (restore_user_input) res["user_input_ignored"] = false;
  return Ok(std::move(res));
}

ToolResult PlayInput(EditorScene& scene, const json& args) {
  auto project = scene.GetProject();
  if (!project) return Fail("no project is open");
  if (!scene.PlayRef().IsRunning()) {
    return Fail("no Play session is running; call play_start first");
  }
  if (!args.contains("lines") || !args.at("lines").is_array()) {
    return Fail("\"lines\" must be an array of input command strings");
  }
  bool ignore_user_input = true;
  std::string err;
  if (!OptionalBool(args, "ignore_user_input", true, &ignore_user_input,
                    &err)) {
    return Fail(err);
  }
  std::vector<std::string> lines;
  for (const json& value : args.at("lines")) {
    if (!value.is_string()) {
      return Fail("\"lines\" must contain only strings");
    }
    std::string error;
    const std::string line = value.get<std::string>();
    if (!ValidateLiveInputLine(line, &error)) return Fail(error);
    lines.push_back(line);
  }
  if (!scene.PlayRef().WriteInput(ignore_user_input ? "user_input off"
                                                    : "user_input on")) {
    return Fail("could not write to the game process; is it still running?");
  }
  for (const std::string& line : lines) {
    if (!scene.PlayRef().WriteInput(line)) {
      return Fail("could not write to the game process; is it still running?");
    }
  }
  return Ok(
      {{"sent", lines.size()}, {"user_input_ignored", ignore_user_input}});
}

enum class ArtifactKind { kDump, kCapture, kRecord, kStep };

struct PlayArtifactJob {
  EditorScene* scene = nullptr;
  std::weak_ptr<const void> lifetime;
  rpc::ToolDone done;
  ArtifactKind kind = ArtifactKind::kDump;
  fs::path file;
  fs::path cleanup_file;
  std::string relative;
  std::chrono::steady_clock::time_point deadline;
  uint32_t record_frames = 0;
  uint32_t record_fps = 0;
  uint32_t record_width = 0;
  uint32_t record_height = 0;
};

std::unique_ptr<PlayArtifactJob>& ActiveArtifact() {
  static std::unique_ptr<PlayArtifactJob> job;
  return job;
}

void StopArtifactTimer(PlayArtifactJob&) {}

void FinishPlayArtifact(std::unique_ptr<PlayArtifactJob> job,
                        const std::string& forced_error) {
  StopArtifactTimer(*job);
  const bool alive = !job->lifetime.expired();
  json result = {{"ok", false}, {"path", job->relative}};
  if (alive) result["absolute_path"] = job->file.string();
  std::string error = forced_error;
  if (!alive) error = "editor shutting down";
  if (error.empty() && job->kind == ArtifactKind::kStep) {
    const auto text = os::ReadText(job->file);
    if (!text) {
      error = "could not read the step response";
    } else {
      const json document = json::parse(*text, nullptr, false);
      if (document.is_discarded() || !document.is_object()) {
        error = "the step response is not valid JSON";
      } else {
        result = document;
        if (result.contains("capture") && result.at("capture").is_object()) {
          const auto& cap = result.at("capture");
          if (cap.contains("path")) result["path"] = cap.at("path");
          if (cap.contains("absolute_path")) {
            result["absolute_path"] = cap.at("absolute_path");
          }
          if (cap.contains("bytes")) result["bytes"] = cap.at("bytes");
          if (cap.contains("width")) result["width"] = cap.at("width");
          if (cap.contains("height")) result["height"] = cap.at("height");
        }
      }
    }
    std::error_code ec;
    if (!job->file.empty()) fs::remove(job->file, ec);
    if (!job->cleanup_file.empty()) fs::remove(job->cleanup_file, ec);
  } else if (error.empty() && job->kind == ArtifactKind::kDump) {
    const auto text = os::ReadText(job->file);
    if (!text) {
      error = "could not read the dump";
    } else {
      try {
        const json document = json::parse(*text);
        result["nodes"] = document.value("nodes", json::array());
        result["errors"] = document.value("errors", json::array());
      } catch (const json::exception&) {
        error = "the dump is not valid JSON";
      }
    }
  } else if (error.empty()) {
    std::error_code ec;
    const uintmax_t size = fs::file_size(job->file, ec);
    if (ec || size == 0) {
      error = job->kind == ArtifactKind::kRecord
                  ? "could not read the recorded clip"
                  : "could not read the capture";
    } else {
      result["bytes"] = size;
      if (job->kind == ArtifactKind::kRecord) {
        result["frames"] = job->record_frames;
        result["fps"] = job->record_fps;
        result["width"] = job->record_width;
        result["height"] = job->record_height;
      }
    }
  }
  if (job->kind == ArtifactKind::kStep) {
    std::error_code ec;
    if (!job->file.empty()) fs::remove(job->file, ec);
    if (!job->cleanup_file.empty()) fs::remove(job->cleanup_file, ec);
  }
  const bool ok = error.empty();
  result["ok"] = ok;
  if (!ok) result["error"] = error;
  rpc::ToolDone done = std::move(job->done);
  done(ToolResult{ok, std::move(result), {}});
}

bool StartPlayArtifact(
    EditorScene& scene, ArtifactKind kind, const std::string& relative,
    rpc::ToolDone& done,
    std::chrono::seconds timeout = std::chrono::seconds(10)) {
  if (ActiveArtifact()) return false;
  auto project = scene.GetProject();
  if (!project) return false;
  auto job = std::make_unique<PlayArtifactJob>();
  job->scene = &scene;
  job->lifetime = scene.LifetimeToken();
  job->done = std::move(done);
  job->kind = kind;
  job->relative = relative;
  job->file = project->GetRoot() / relative;
  job->deadline = std::chrono::steady_clock::now() + timeout;
  ActiveArtifact() = std::move(job);
  return true;
}

std::string ArtifactStamp() {
  return std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count());
}

void PlayDumpTool(EditorScene& scene, const json& args, rpc::ToolDone done) {
  if (!scene.PlayRef().IsRunning()) {
    done(Fail("no Play session is running; call play_start first"));
    return;
  }
  if (ActiveArtifact()) {
    done(Fail("a play_dump or play_capture is already waiting"));
    return;
  }
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }
  std::vector<std::string> nodes;
  if (args.contains("nodes") && !args.at("nodes").is_null()) {
    if (!args.at("nodes").is_array()) {
      done(Fail("\"nodes\" must be an array of node paths"));
      return;
    }
    for (const json& value : args.at("nodes")) {
      if (!value.is_string()) {
        done(Fail("\"nodes\" must contain only node paths"));
        return;
      }
      const std::string path = value.get<std::string>();
      if (path.find(';') != std::string::npos ||
          path.find('\n') != std::string::npos) {
        done(Fail("a \"nodes\" entry must not contain ';' or a newline"));
        return;
      }
      if (path == "*") {
        nodes.clear();
        break;
      }
      nodes.push_back(path);
    }
  }
  std::string cache_error;
  const fs::path cache = project->EnsureCacheDir(&cache_error);
  if (cache.empty()) {
    done(Fail("Project cache: " + cache_error));
    return;
  }
  const fs::path tmp = os::EnsureProjectCacheSubdir(cache, "tmp", &cache_error);
  if (tmp.empty()) {
    done(Fail("Project cache tmp: " + cache_error));
    return;
  }
  const std::string relative =
      ".mercury/tmp/play_dump_" + ArtifactStamp() + ".json";
  std::string command = "dump " + relative;
  for (size_t i = 0; i < nodes.size(); i++) {
    command += (i == 0 ? " " : ";") + nodes[i];
  }
  if (!scene.PlayRef().WriteInput(command)) {
    done(Fail("could not write to the game process; is it still running?"));
    return;
  }
  if (!StartPlayArtifact(scene, ArtifactKind::kDump, relative, done)) {
    done(Fail("could not start the dump"));
  }
}

void PlayCaptureTool(EditorScene& scene, const json& args, rpc::ToolDone done) {
  if (!scene.PlayRef().IsRunning()) {
    done(Fail("no Play session is running; call play_start first"));
    return;
  }
  if (ActiveArtifact()) {
    done(
        Fail("a play_dump, play_capture, play_record or play_step is already "
             "waiting"));
    return;
  }
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }
  uint32_t width = 0;
  uint32_t height = 0;
  if (args.contains("width") && !args.at("width").is_null()) {
    if (!ParseUint(args.at("width"), &width) ||
        (width != 0 && (width < 64 || width > 3840))) {
      done(Fail("\"width\" must be 0 or an integer between 64 and 3840"));
      return;
    }
  }
  if (args.contains("height") && !args.at("height").is_null()) {
    if (!ParseUint(args.at("height"), &height) ||
        (height != 0 && (height < 64 || height > 2160))) {
      done(Fail("\"height\" must be 0 or an integer between 64 and 2160"));
      return;
    }
  }
  if ((width == 0) != (height == 0)) {
    done(
        Fail("provide both \"width\" and \"height\", or omit both for native "
             "resolution"));
    return;
  }
  std::string cache_error;
  const fs::path cache = project->EnsureCacheDir(&cache_error);
  if (cache.empty()) {
    done(Fail("Project cache: " + cache_error));
    return;
  }
  const fs::path tmp = os::EnsureProjectCacheSubdir(cache, "tmp", &cache_error);
  if (tmp.empty()) {
    done(Fail("Project cache tmp: " + cache_error));
    return;
  }
  const std::string relative =
      ".mercury/tmp/play_capture_" + ArtifactStamp() + ".png";
  std::string command = "capture " + relative;
  if (width > 0 && height > 0) {
    command += " " + std::to_string(width) + " " + std::to_string(height);
  }
  if (!scene.PlayRef().WriteInput(command)) {
    done(Fail("could not write to the game process; is it still running?"));
    return;
  }
  if (!StartPlayArtifact(scene, ArtifactKind::kCapture, relative, done)) {
    done(Fail("could not start the capture"));
  }
}

void PlayStepTool(EditorScene& scene, const json& args, rpc::ToolDone done) {
  if (!scene.PlayRef().IsRunning()) {
    done(Fail("no Play session is running; call play_start first"));
    return;
  }
  if (ActiveArtifact()) {
    done(
        Fail("a play_dump, play_capture, play_record or play_step is already "
             "waiting"));
    return;
  }
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }

  std::vector<std::string> inputs;
  if (args.contains("inputs") && !args.at("inputs").is_null()) {
    if (!args.at("inputs").is_array()) {
      done(Fail("\"inputs\" must be an array of live input command strings"));
      return;
    }
    for (const json& value : args.at("inputs")) {
      if (!value.is_string()) {
        done(Fail("\"inputs\" must contain only strings"));
        return;
      }
      const std::string line = value.get<std::string>();
      std::string err;
      if (!ValidateLiveInputLine(line, &err)) {
        done(Fail(err));
        return;
      }
      inputs.push_back(line);
    }
  }

  uint32_t fixed_fps = 60;
  if (args.contains("fixed_fps") && !args.at("fixed_fps").is_null()) {
    if (!ParseUint(args.at("fixed_fps"), &fixed_fps) || fixed_fps < 10 ||
        fixed_fps > 240) {
      done(Fail("\"fixed_fps\" must be an integer between 10 and 240"));
      return;
    }
  }

  uint32_t frames = 1;
  if (args.contains("frames") && !args.at("frames").is_null()) {
    if (!ParseUint(args.at("frames"), &frames) || frames > 1800) {
      done(Fail("\"frames\" must be an integer between 0 and 1800"));
      return;
    }
  } else if (args.contains("duration") && !args.at("duration").is_null()) {
    if (!args.at("duration").is_number()) {
      done(Fail("\"duration\" must be a number in seconds (0 to 30)"));
      return;
    }
    const double duration = args.at("duration").get<double>();
    if (!std::isfinite(duration) || duration < 0.0 || duration > 30.0) {
      done(Fail("\"duration\" must be between 0 and 30 seconds"));
      return;
    }
    frames = duration == 0.0
                 ? 0u
                 : static_cast<uint32_t>(std::clamp<long>(
                       std::lround(duration * static_cast<double>(fixed_fps)),
                       1, 1800));
  }

  std::string err;
  bool spread_look = true;
  bool wait_map = true;
  bool pause_after = true;
  bool ignore_user_input = true;
  bool capture = true;
  if (!OptionalBool(args, "spread_look", true, &spread_look, &err) ||
      !OptionalBool(args, "wait_map", true, &wait_map, &err) ||
      !OptionalBool(args, "pause_after", true, &pause_after, &err) ||
      !OptionalBool(args, "ignore_user_input", true, &ignore_user_input,
                    &err) ||
      !OptionalBool(args, "capture", true, &capture, &err)) {
    done(Fail(err));
    return;
  }

  uint32_t width = 0;
  uint32_t height = 0;
  const bool has_w = args.contains("width") && !args.at("width").is_null();
  const bool has_h = args.contains("height") && !args.at("height").is_null();
  if (has_w) {
    if (!ParseUint(args.at("width"), &width) ||
        (width != 0 && (width < 64 || width > 3840))) {
      done(Fail("\"width\" must be 0 or an integer between 64 and 3840"));
      return;
    }
  }
  if (has_h) {
    if (!ParseUint(args.at("height"), &height) ||
        (height != 0 && (height < 64 || height > 2160))) {
      done(Fail("\"height\" must be 0 or an integer between 64 and 2160"));
      return;
    }
  }
  if (has_w != has_h) {
    done(Fail("provide both \"width\" and \"height\", or omit both"));
    return;
  }
  if (capture && !has_w && !has_h) {
    // Default to a compact 640x360 capture for fast VLM inspection; pass
    // width: 0, height: 0 to capture at full native window resolution.
    width = 640;
    height = 360;
  }

  bool want_dump = false;
  std::vector<std::string> dump_nodes;
  if (args.contains("nodes") && !args.at("nodes").is_null()) {
    if (!args.at("nodes").is_array()) {
      done(Fail("\"nodes\" must be an array of node paths"));
      return;
    }
    want_dump = true;
    for (const json& value : args.at("nodes")) {
      if (!value.is_string()) {
        done(Fail("\"nodes\" must contain only node paths"));
        return;
      }
      const std::string path = value.get<std::string>();
      if (path == "*") {
        dump_nodes.clear();
        break;
      }
      dump_nodes.push_back(path);
    }
  }

  std::string cache_error;
  const fs::path cache = project->EnsureCacheDir(&cache_error);
  if (cache.empty()) {
    done(Fail("Project cache: " + cache_error));
    return;
  }
  const fs::path tmp = os::EnsureProjectCacheSubdir(cache, "tmp", &cache_error);
  if (tmp.empty()) {
    done(Fail("Project cache tmp: " + cache_error));
    return;
  }

  const std::string stamp = ArtifactStamp();
  const std::string req_rel = ".mercury/tmp/play_step_" + stamp + "_req.json";
  const std::string res_rel = ".mercury/tmp/play_step_" + stamp + "_res.json";
  const std::string cap_rel =
      capture ? (".mercury/tmp/play_step_" + stamp + ".png") : std::string{};

  json req_doc = {
      {"inputs", inputs},
      {"frames", frames},
      {"fixed_fps", fixed_fps},
      {"spread_look", spread_look},
      {"wait_map", wait_map},
      {"pause_after", pause_after},
      {"ignore_user_input", ignore_user_input},
      {"capture_path", cap_rel},
      {"capture_width", width},
      {"capture_height", height},
      {"want_dump", want_dump},
      {"dump_nodes", dump_nodes},
      {"response_path", res_rel},
  };
  const fs::path req_abs = project->GetRoot() / req_rel;
  if (!os::WriteFileAtomic(req_abs, req_doc.dump() + "\n")) {
    done(Fail("could not write play_step request file"));
    return;
  }

  if (!scene.PlayRef().WriteInput("step_req " + req_rel)) {
    std::error_code ec;
    fs::remove(req_abs, ec);
    done(Fail("could not write to the game process; is it still running?"));
    return;
  }

  const int64_t step_secs = static_cast<int64_t>(
      std::ceil(static_cast<double>(frames) / static_cast<double>(fixed_fps)));
  const auto timeout =
      std::chrono::seconds(std::max<int64_t>(20, step_secs * 3 + 15));
  if (!StartPlayArtifact(scene, ArtifactKind::kStep, res_rel, done, timeout)) {
    std::error_code ec;
    fs::remove(req_abs, ec);
    done(Fail("could not start play_step"));
    return;
  }
  ActiveArtifact()->cleanup_file = req_abs;
}

void PlayRecordTool(EditorScene& scene, const json& args, rpc::ToolDone done) {
  if (!scene.PlayRef().IsRunning()) {
    done(Fail("no Play session is running; call play_start first"));
    return;
  }
  if (ActiveArtifact()) {
    done(Fail("a play_dump, play_capture or play_record is already waiting"));
    return;
  }
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }
  if (!os::IsOnPath("ffmpeg")) {
    done(
        Fail("ffmpeg was not found on PATH; install ffmpeg to record gameplay "
             "clips"));
    return;
  }

  uint32_t fps = 30;
  if (args.contains("fps") && !args.at("fps").is_null()) {
    if (!ParseUint(args.at("fps"), &fps) || fps < 1 || fps > 60) {
      done(Fail("\"fps\" must be an integer between 1 and 60"));
      return;
    }
  }
  uint32_t width = 640;
  if (args.contains("width") && !args.at("width").is_null()) {
    if (!ParseUint(args.at("width"), &width) || width < 64 || width > 1920) {
      done(Fail("\"width\" must be an integer between 64 and 1920"));
      return;
    }
  }
  uint32_t height = 360;
  if (args.contains("height") && !args.at("height").is_null()) {
    if (!ParseUint(args.at("height"), &height) || height < 64 ||
        height > 1080) {
      done(Fail("\"height\" must be an integer between 64 and 1080"));
      return;
    }
  }
  width &= ~1u;
  height &= ~1u;

  uint32_t frames = 0;
  if (args.contains("frames") && !args.at("frames").is_null()) {
    if (!ParseUint(args.at("frames"), &frames) || frames < 1 || frames > 1800) {
      done(Fail("\"frames\" must be an integer between 1 and 1800"));
      return;
    }
  } else {
    double duration = 3.0;
    if (args.contains("duration") && !args.at("duration").is_null()) {
      if (!args.at("duration").is_number()) {
        done(Fail("\"duration\" must be a number in seconds (0.1 to 30)"));
        return;
      }
      duration = args.at("duration").get<double>();
      if (duration < 0.1 || duration > 30.0) {
        done(Fail("\"duration\" must be between 0.1 and 30 seconds"));
        return;
      }
    }
    frames = static_cast<uint32_t>(std::clamp<long>(
        std::lround(duration * static_cast<double>(fps)), 1, 1800));
  }

  std::string cache_error;
  const fs::path cache = project->EnsureCacheDir(&cache_error);
  if (cache.empty()) {
    done(Fail("Project cache: " + cache_error));
    return;
  }
  const fs::path tmp = os::EnsureProjectCacheSubdir(cache, "tmp", &cache_error);
  if (tmp.empty()) {
    done(Fail("Project cache tmp: " + cache_error));
    return;
  }
  const std::string relative =
      ".mercury/tmp/play_record_" + ArtifactStamp() + ".mp4";
  const std::string command =
      "record clip " + relative + " " + std::to_string(frames) + " " +
      std::to_string(width) + " " + std::to_string(height) + " " +
      std::to_string(fps);
  if (!scene.PlayRef().WriteInput(command)) {
    done(Fail("could not write to the game process; is it still running?"));
    return;
  }
  const int64_t clip_seconds =
      static_cast<int64_t>(std::ceil(static_cast<double>(frames) / fps));
  const auto timeout =
      std::chrono::seconds(std::max<int64_t>(20, clip_seconds * 3 + 15));
  if (!StartPlayArtifact(scene, ArtifactKind::kRecord, relative, done,
                         timeout)) {
    done(Fail("could not start recording"));
    return;
  }
  ActiveArtifact()->record_frames = frames;
  ActiveArtifact()->record_fps = fps;
  ActiveArtifact()->record_width = width;
  ActiveArtifact()->record_height = height;
}

}  // namespace

namespace rpc {

void TickRuntimeInspect() {
  std::unique_ptr<InspectJob>& slot = ActiveInspect();
  if (!slot) return;
  // The token expires at the start of EditorScene::OnDestroy, before its
  // subsystems stop. Never touch the scene through the stale pointer then.
  if (slot->lifetime.expired()) {
    std::unique_ptr<InspectJob> job = std::move(slot);
    FinishInspectJob(std::move(job), "editor shutting down");
    return;
  }
  if (slot->waiting_for_build) {
    PlaySession& play = slot->scene->PlayRef();
    if (play.IsBusy()) {
      play.Update();
      if (play.IsBusy()) {
        if (std::chrono::steady_clock::now() < slot->deadline) return;
        play.Stop();
        std::unique_ptr<InspectJob> job = std::move(slot);
        FinishInspectJob(std::move(job),
                         "the C++ build did not finish in time and was "
                         "cancelled; see the editor Console");
        return;
      }
    }
    if (!play.LastBuildSucceeded()) {
      std::unique_ptr<InspectJob> job = std::move(slot);
      FinishInspectJob(std::move(job),
                       "the C++ build failed; see the editor Console or "
                       "play_logs for diagnostics");
      return;
    }
    std::error_code ec;
    if (!fs::exists(slot->executable, ec) || ec) {
      std::unique_ptr<InspectJob> job = std::move(slot);
      FinishInspectJob(std::move(job), "the C++ build succeeded but " +
                                           slot->executable.string() +
                                           " was not produced");
      return;
    }
    slot->waiting_for_build = false;
    slot->deadline = std::chrono::steady_clock::now() + kInspectDeadline;
    std::string error;
    if (!LaunchInspectProcess(*slot, &error)) {
      const std::string exe = slot->executable.string();
      std::unique_ptr<InspectJob> job = std::move(slot);
      FinishInspectJob(std::move(job), "could not start " + exe + ": " + error);
      return;
    }
  }
  const auto collect_output = [&] {
    std::vector<std::string> lines = slot->process->TakeOutput();
    slot->output.insert(slot->output.end(),
                        std::make_move_iterator(lines.begin()),
                        std::make_move_iterator(lines.end()));
  };
  collect_output();
  if (slot->process->IsRunning()) {
    if (std::chrono::steady_clock::now() < slot->deadline) return;
    slot->process->Kill();
    std::unique_ptr<InspectJob> job = std::move(slot);
    FinishInspectJob(std::move(job),
                     "The headless player did not finish within 120 seconds "
                     "and was cancelled");
    return;
  }
  // The reader thread can still have the child's last lines buffered when
  // IsRunning() first observes the exit.
  collect_output();
  std::unique_ptr<InspectJob> job = std::move(slot);
  FinishInspectJob(std::move(job), {});
}

void TickPlayArtifacts() {
  std::unique_ptr<PlayArtifactJob>& slot = ActiveArtifact();
  if (!slot) return;
  if (slot->lifetime.expired()) {
    std::unique_ptr<PlayArtifactJob> job = std::move(slot);
    FinishPlayArtifact(std::move(job), "editor shutting down");
    return;
  }
  std::error_code ec;
  const bool exists = fs::exists(slot->file, ec) && !ec;
  const uintmax_t size = exists ? fs::file_size(slot->file, ec) : 0;
  if (exists && !ec && size > 0) {
    // Dumps, captures, and recorded clips are written atomically via temp file
    // + rename, so a non-empty file is already complete.
    std::unique_ptr<PlayArtifactJob> job = std::move(slot);
    FinishPlayArtifact(std::move(job), "");
    return;
  }
  if (slot->scene && !slot->scene->PlayRef().IsRunning()) {
    const ArtifactKind kind = slot->kind;
    std::unique_ptr<PlayArtifactJob> job = std::move(slot);
    FinishPlayArtifact(
        std::move(job),
        kind == ArtifactKind::kDump
            ? "the game exited before writing the dump"
            : (kind == ArtifactKind::kRecord
                   ? "the game exited before finishing the recording"
                   : (kind == ArtifactKind::kStep
                          ? "the game exited before finishing the step"
                          : "the game exited before capturing a frame")));
    return;
  }
  if (std::chrono::steady_clock::now() >= slot->deadline) {
    const ArtifactKind kind = slot->kind;
    std::unique_ptr<PlayArtifactJob> job = std::move(slot);
    FinishPlayArtifact(
        std::move(job),
        kind == ArtifactKind::kDump
            ? "timed out waiting for the game to write the dump"
            : (kind == ArtifactKind::kRecord
                   ? "timed out waiting for the game to finish recording"
                   : (kind == ArtifactKind::kStep
                          ? "timed out waiting for the game to finish the step"
                          : "timed out waiting for the game to capture a "
                            "frame")));
  }
}

}  // namespace rpc

MERCURY_RPC_TOOL("play_start", kExec, &PlayStart);
MERCURY_RPC_TOOL("play_stop", kExec, &PlayStop);
MERCURY_RPC_TOOL("play_status", kRead, &PlayStatus);
MERCURY_RPC_TOOL("play_logs", kRead, &PlayLogs);
MERCURY_RPC_TOOL("play_input", kExec, &PlayInput);
MERCURY_RPC_TOOL("play_pause", kExec, &PlayPause);
MERCURY_RPC_TOOL("play_resume", kExec, &PlayResume);
MERCURY_RPC_TOOL_ASYNC("play_step", kExec, &PlayStepTool);
MERCURY_RPC_TOOL_ASYNC("play_dump", kExec, &PlayDumpTool);
MERCURY_RPC_TOOL_ASYNC("play_capture", kExec, &PlayCaptureTool);
MERCURY_RPC_TOOL_ASYNC("play_record", kExec, &PlayRecordTool);
MERCURY_RPC_TOOL_ASYNC("inspect_runtime_entity", kExec,
                       &InspectRuntimeEntityTool);

}  // namespace Mercury
