// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "editor_scene.h"
#include "rpc/tool_registry.h"
#include "vcs_backend.h"

namespace Mercury::rpc {

namespace {

using nlohmann::json;

ToolResult Error(std::string message) {
  return ToolResult{false, json{{"error", std::move(message)}}, {}};
}

json CheckpointToJson(const VcsCheckpoint& cp) {
  return json{
      {"name", cp.name}, {"ref", cp.ref},         {"commit", cp.commit},
      {"date", cp.date}, {"message", cp.message},
  };
}

ToolResult ManageCheckpoints(EditorScene& scene, const json& args) {
  if (!scene.GetProject()) {
    return Error("no project is open");
  }
  const std::string action = args.value("action", std::string());
  if (action != "create" && action != "list" && action != "restore") {
    return Error("action must be one of \"create\", \"list\", or \"restore\"");
  }

  VcsBackend* vcs = scene.VcsRef().Active();
  if (!vcs) {
    return Error("no VCS backend is available");
  }

  if (action == "list") {
    std::vector<VcsCheckpoint> checkpoints;
    std::string err;
    if (!vcs->ListCheckpoints(checkpoints, &err)) {
      return Error(err.empty() ? "failed to list checkpoints" : err);
    }
    json arr = json::array();
    for (const auto& cp : checkpoints) {
      arr.push_back(CheckpointToJson(cp));
    }
    return ToolResult{
        true,
        json{
            {"backend", vcs->Id()},
            {"supported", vcs->SupportsCheckpoints()},
            {"checkpoints", std::move(arr)},
        },
        {},
    };
  }

  if (action == "create") {
    const std::string label = args.value("label", std::string());
    const VcsCheckpointResult res = vcs->CreateCheckpoint(label);
    if (!res.ok) {
      return Error(res.error.empty() ? "failed to create checkpoint"
                                     : res.error);
    }
    return ToolResult{
        true,
        json{
            {"backend", vcs->Id()},
            {"checkpoint", CheckpointToJson(res.checkpoint)},
        },
        {},
    };
  }

  // action == "restore"
  const std::string ref = args.value("ref", std::string());
  if (ref.empty()) {
    return Error("ref is required for checkpoint restore");
  }
  if (!args.value("confirm", false)) {
    return Error(
        "checkpoint restore overwrites working files and requires confirm: "
        "true");
  }
  std::string err;
  if (!vcs->RestoreCheckpoint(ref, &err)) {
    return Error(err.empty() ? "failed to restore checkpoint" : err);
  }
  bool reloaded_map = false;
  if (!scene.GetMapPath().empty()) {
    reloaded_map = scene.OpenMap(scene.GetMapPath());
  }
  return ToolResult{
      true,
      json{
          {"backend", vcs->Id()},
          {"restored", true},
          {"ref", ref},
          {"reloaded_map", reloaded_map},
      },
      {},
  };
}

}  // namespace

MERCURY_RPC_TOOL("manage_checkpoints", kWrite, &ManageCheckpoints);

}  // namespace Mercury::rpc
