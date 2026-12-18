// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// RPC tools for live hot-reload & Play-mode fine-tuning (for both humans and
// LLMs):
//   - hot_reload_status   (kRead)  reads live hot-reload telemetry from status
//   - hot_reload_asset    (kExec)  reloads one res:// asset (or "*" for all)
//   - hot_reload_script   (kExec)  reloads/rebuilds C++ gameplay .dylib
//   - live_get_property   (kExec)  reads a live entity component/script field
//   - live_set_property   (kExec)  edits a live entity component/script field
//   - live_set_material   (kExec)  edits a .masset material live across scene
//   - live_overrides      (kExec)  lists, reverts, or commits Play overrides

#include "rpc/tools/hot_reload.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <memory>
#include <string>

#include "editor_scene.h"
#include "editor_settings.h"
#include "os/filesystem.h"
#include "play_session.h"
#include "project/project.h"
#include "rpc/tool_registry.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

using nlohmann::json;
using rpc::ToolDone;
using rpc::ToolResult;

ToolResult Ok(json result) { return ToolResult{true, std::move(result), {}}; }

ToolResult Fail(const std::string& error) {
  return ToolResult{false, json{{"error", error}}, {}};
}

std::string MakeStamp() {
  static uint64_t counter = 0;
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  return std::format("{}_{}", ms, ++counter);
}

struct HotReloadJob {
  EditorScene* scene = nullptr;
  std::weak_ptr<const void> lifetime;
  fs::path req_file;
  fs::path res_file;
  ToolDone done;
  std::chrono::steady_clock::time_point deadline;
};

std::unique_ptr<HotReloadJob>& ActiveJob() {
  static std::unique_ptr<HotReloadJob> job;
  return job;
}

void CleanupFile(const fs::path& p) {
  if (p.empty()) return;
  std::error_code ec;
  fs::remove(p, ec);
}

void FinishJob(std::unique_ptr<HotReloadJob> job, const std::string& error) {
  if (!job) return;
  ToolDone done = std::move(job->done);
  const fs::path req = job->req_file;
  const fs::path res = job->res_file;
  if (!error.empty()) {
    CleanupFile(req);
    CleanupFile(res);
    done(Fail(error));
    return;
  }
  const auto text = os::ReadText(res);
  CleanupFile(req);
  CleanupFile(res);
  if (!text) {
    done(Fail("could not read hot-reload response from game process"));
    return;
  }
  const json doc = json::parse(*text, nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    done(Fail("game process returned malformed hot-reload response JSON"));
    return;
  }
  const bool ok = doc.value("ok", false);
  done(ToolResult{ok, doc, {}});
}

void DispatchToGame(EditorScene& scene, json payload, ToolDone done,
                    std::chrono::seconds timeout = std::chrono::seconds(20)) {
  if (!scene.PlayRef().IsRunning()) {
    done(Fail("no Play session is running; call play_start first"));
    return;
  }
  if (ActiveJob()) {
    done(Fail("another hot-reload request is already in flight"));
    return;
  }
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }

  std::string cache_err;
  const fs::path cache = project->EnsureCacheDir(&cache_err);
  const fs::path tmp =
      cache.empty() ? fs::path()
                    : os::EnsureProjectCacheSubdir(cache, "tmp", &cache_err);
  if (tmp.empty()) {
    done(Fail("project cache tmp: " + cache_err));
    return;
  }

  const std::string stamp = MakeStamp();
  const std::string req_rel = ".mercury/tmp/hot_reload_" + stamp + "_req.json";
  const std::string res_rel = ".mercury/tmp/hot_reload_" + stamp + "_res.json";
  const fs::path req_abs = project->Resolve(req_rel);
  const fs::path res_abs = project->Resolve(res_rel);
  if (req_abs.empty() || res_abs.empty()) {
    done(Fail("could not resolve hot-reload IPC paths"));
    return;
  }

  payload["response_path"] = res_rel;
  if (!os::WriteFileAtomic(req_abs, payload.dump() + "\n")) {
    done(Fail("could not write hot-reload request file"));
    return;
  }
  if (!scene.PlayRef().WriteInput("hot_reload_req " + req_rel)) {
    CleanupFile(req_abs);
    done(Fail("could not write to the game process; is it still running?"));
    return;
  }

  auto job = std::make_unique<HotReloadJob>();
  job->scene = &scene;
  job->lifetime = scene.LifetimeToken();
  job->req_file = req_abs;
  job->res_file = res_abs;
  job->done = std::move(done);
  job->deadline = std::chrono::steady_clock::now() + timeout;
  ActiveJob() = std::move(job);
}

ToolResult HotReloadStatus(EditorScene& scene, const json& /*args*/) {
  PlaySession& play = scene.PlayRef();
  const bool running = play.IsRunning();
  json result = {
      {"running", running},
      {"hot_reload", json::object()},
  };
  if (running && !play.StatusPath().empty()) {
    if (const auto text = os::ReadText(play.StatusPath())) {
      const json status = json::parse(*text, nullptr, false);
      if (!status.is_discarded() && status.is_object()) {
        if (status.contains("hot_reload")) {
          result["hot_reload"] = status.at("hot_reload");
        }
        result["frames"] = status.value("frames", uint64_t{0});
        result["paused"] = status.value("paused", false);
      }
    }
  }
  return Ok(result);
}

void HotReloadAssetTool(EditorScene& scene, const json& args, ToolDone done) {
  std::string path = "*";
  if (args.contains("path") && !args.at("path").is_null()) {
    if (!args.at("path").is_string()) {
      done(Fail("\"path\" must be a string (res:// path or \"*\")"));
      return;
    }
    path = args.at("path").get<std::string>();
    if (path.empty()) path = "*";
  }
  DispatchToGame(scene, json{{"action", "reload_asset"}, {"path", path}},
                 std::move(done), std::chrono::seconds(30));
}

void HotReloadScriptTool(EditorScene& scene, const json& args, ToolDone done) {
  auto project = scene.GetProject();
  if (!project) {
    done(Fail("no project is open"));
    return;
  }
  // Building or dlopen()-ing native gameplay code runs project code in the
  // process; enforce the same trust gate as play_start and build_scripts.
  if (!scene.Settings().IsProjectTrusted(project->GetRoot())) {
    done(Fail(
        "this project is not trusted, so its C++ script module was not built "
        "or loaded. Use Project > Trust Project… in the editor, then retry."));
    return;
  }
  json req = {{"action", "reload_script"}};
  if (args.contains("dylib") && !args.at("dylib").is_null()) {
    if (!args.at("dylib").is_string()) {
      done(Fail("\"dylib\" must be a string path"));
      return;
    }
    req["dylib"] = args.at("dylib").get<std::string>();
  }
  if (args.contains("build_command") && !args.at("build_command").is_null()) {
    if (!args.at("build_command").is_array()) {
      done(Fail("\"build_command\" must be an array of strings"));
      return;
    }
    req["build_command"] = args.at("build_command");
  }
  if (args.contains("working_dir") && !args.at("working_dir").is_null()) {
    if (!args.at("working_dir").is_string()) {
      done(Fail("\"working_dir\" must be a string"));
      return;
    }
    req["working_dir"] = args.at("working_dir").get<std::string>();
  }
  const auto timeout = req.contains("build_command") ? std::chrono::seconds(180)
                                                     : std::chrono::seconds(30);
  DispatchToGame(scene, std::move(req), std::move(done), timeout);
}

void LiveGetPropertyTool(EditorScene& scene, const json& args, ToolDone done) {
  if (!args.contains("node") || !args.at("node").is_string() ||
      !args.contains("component") || !args.at("component").is_string() ||
      !args.contains("field") || !args.at("field").is_string()) {
    done(Fail("\"node\", \"component\", and \"field\" must be strings"));
    return;
  }
  DispatchToGame(scene,
                 json{{"action", "get_property"},
                      {"node", args.at("node")},
                      {"component", args.at("component")},
                      {"field", args.at("field")}},
                 std::move(done));
}

void LiveSetPropertyTool(EditorScene& scene, const json& args, ToolDone done) {
  if (!args.contains("node") || !args.at("node").is_string() ||
      !args.contains("component") || !args.at("component").is_string() ||
      !args.contains("field") || !args.at("field").is_string()) {
    done(Fail("\"node\", \"component\", and \"field\" must be strings"));
    return;
  }
  if (!args.contains("value")) {
    done(Fail("missing required \"value\" argument"));
    return;
  }
  DispatchToGame(scene,
                 json{{"action", "set_property"},
                      {"node", args.at("node")},
                      {"component", args.at("component")},
                      {"field", args.at("field")},
                      {"value", args.at("value")}},
                 std::move(done));
}

void LiveSetMaterialTool(EditorScene& scene, const json& args, ToolDone done) {
  if (!args.contains("path") || !args.at("path").is_string() ||
      !args.contains("field") || !args.at("field").is_string()) {
    done(Fail("\"path\" and \"field\" must be strings"));
    return;
  }
  if (!args.contains("value")) {
    done(Fail("missing required \"value\" argument"));
    return;
  }
  const bool persist = args.value("persist", false);
  DispatchToGame(scene,
                 json{{"action", "set_material_property"},
                      {"path", args.at("path")},
                      {"field", args.at("field")},
                      {"value", args.at("value")},
                      {"persist", persist}},
                 std::move(done));
}

void LiveOverridesTool(EditorScene& scene, const json& args, ToolDone done) {
  const std::string op = args.value("action", std::string("list"));
  json req;
  if (op == "list") {
    req = {{"action", "list_overrides"}};
  } else if (op == "revert") {
    const bool is_mat = args.value("is_material", false);
    if (is_mat) {
      if (!args.contains("path") || !args.at("path").is_string() ||
          !args.contains("field") || !args.at("field").is_string()) {
        done(Fail("revert material requires \"path\" and \"field\" strings"));
        return;
      }
      req = {{"action", "revert_override"},
             {"is_material", true},
             {"path", args.at("path")},
             {"field", args.at("field")}};
    } else {
      if (!args.contains("node") || !args.at("node").is_string() ||
          !args.contains("component") || !args.at("component").is_string() ||
          !args.contains("field") || !args.at("field").is_string()) {
        done(Fail(
            "revert requires \"node\", \"component\", and \"field\" strings"));
        return;
      }
      req = {{"action", "revert_override"},
             {"is_material", false},
             {"node", args.at("node")},
             {"component", args.at("component")},
             {"field", args.at("field")}};
    }
  } else if (op == "revert_all") {
    req = {{"action", "revert_all"}};
  } else if (op == "commit") {
    req = {{"action", "commit_overrides"},
           {"persist_materials", args.value("persist_materials", true)}};
  } else {
    done(Fail(std::format(
        "unknown action \"{}\"; expected list, revert, revert_all, or commit",
        op)));
    return;
  }
  DispatchToGame(scene, std::move(req), std::move(done));
}

}  // namespace

namespace rpc {

void TickHotReload() {
  std::unique_ptr<HotReloadJob>& slot = ActiveJob();
  if (!slot) return;
  if (slot->lifetime.expired()) {
    std::unique_ptr<HotReloadJob> job = std::move(slot);
    FinishJob(std::move(job), "editor shutting down");
    return;
  }
  std::error_code ec;
  const bool exists = fs::exists(slot->res_file, ec) && !ec;
  const uintmax_t size = exists ? fs::file_size(slot->res_file, ec) : 0;
  if (exists && !ec && size > 0) {
    std::unique_ptr<HotReloadJob> job = std::move(slot);
    FinishJob(std::move(job), "");
    return;
  }
  if (slot->scene && !slot->scene->PlayRef().IsRunning()) {
    std::unique_ptr<HotReloadJob> job = std::move(slot);
    FinishJob(std::move(job),
              "the game exited before answering the hot-reload request");
    return;
  }
  if (std::chrono::steady_clock::now() >= slot->deadline) {
    std::unique_ptr<HotReloadJob> job = std::move(slot);
    FinishJob(std::move(job),
              "timed out waiting for the game to answer the hot-reload "
              "request");
  }
}

}  // namespace rpc

MERCURY_RPC_TOOL("hot_reload_status", kRead, &HotReloadStatus);
MERCURY_RPC_TOOL_ASYNC("hot_reload_asset", kExec, &HotReloadAssetTool);
MERCURY_RPC_TOOL_ASYNC("hot_reload_script", kExec, &HotReloadScriptTool);
MERCURY_RPC_TOOL_ASYNC("live_get_property", kExec, &LiveGetPropertyTool);
MERCURY_RPC_TOOL_ASYNC("live_set_property", kExec, &LiveSetPropertyTool);
MERCURY_RPC_TOOL_ASYNC("live_set_material", kExec, &LiveSetMaterialTool);
MERCURY_RPC_TOOL_ASYNC("live_overrides", kExec, &LiveOverridesTool);

}  // namespace Mercury
