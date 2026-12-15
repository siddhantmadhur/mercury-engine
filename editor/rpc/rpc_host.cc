// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc/rpc_host.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <mutex>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "console.h"
#include "debugger/sentry_reporting.h"
#include "editor_scene.h"
#include "editor_settings.h"
#include "mercury/rpc/libmercury_rpc.h"
#include "project/project.h"
#include "rpc/json_util.h"
#include "rpc/tool_registry.h"
#include "rpc/tools/scene_json.h"
#include "version.h"

namespace Mercury {

namespace rpc {

std::mutex& DispatcherMutex() {
  static std::mutex mutex;
  return mutex;
}

RpcHost::Dispatcher& DispatcherSlot() {
  static RpcHost::Dispatcher dispatcher;
  return dispatcher;
}

RpcHost::Dispatcher& DefaultDispatcherSlot() {
  static RpcHost::Dispatcher dispatcher;
  return dispatcher;
}

RpcHost::Dispatcher GetDispatcher() {
  std::lock_guard<std::mutex> lock(DispatcherMutex());
  if (DispatcherSlot()) return DispatcherSlot();
  return DefaultDispatcherSlot();
}

void SetDispatcher(RpcHost::Dispatcher dispatcher) {
  std::lock_guard<std::mutex> lock(DispatcherMutex());
  DispatcherSlot() = std::move(dispatcher);
}

void SetDefaultDispatcher(RpcHost::Dispatcher dispatcher) {
  std::lock_guard<std::mutex> lock(DispatcherMutex());
  DefaultDispatcherSlot() = std::move(dispatcher);
}

std::uint32_t CurrentPid() {
#if defined(_WIN32)
  return static_cast<std::uint32_t>(_getpid());
#else
  return static_cast<std::uint32_t>(::getpid());
#endif
}

std::string IsoNowUtc() {
  const auto now = std::chrono::system_clock::now();
  const auto secs = std::chrono::floor<std::chrono::seconds>(now);
  return std::format("{:%Y-%m-%dT%H:%M:%SZ}", secs);
}

void CompleteReplyRaw(std::uint64_t reply_id, bool ok,
                      const std::string& result_json,
                      const std::vector<Png>& images) {
  std::vector<MercuryRpcImage> c_images;
  c_images.reserve(images.size());
  for (const auto& img : images) {
    c_images.push_back(MercuryRpcImage{
        img.data.empty() ? nullptr : img.data.data(),
        img.data.size(),
        img.label.c_str(),
    });
  }
  MercuryRpcCompleteReply(
      reply_id, ok ? 1 : 0,
      result_json.empty() ? nullptr : const_cast<char*>(result_json.data()),
      result_json.size(), c_images.empty() ? nullptr : c_images.data(),
      c_images.size());
}

std::string SafeDumpJson(const nlohmann::json& value) {
  return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

nlohmann::json BuildSceneReviewDiff(EditorScene& scene,
                                    const nlohmann::json& args) {
  nlohmann::json changes = nlohmann::json::array();
  const auto& ops = args.contains("operations") && args["operations"].is_array()
                        ? args["operations"]
                        : nlohmann::json::array();
  for (const auto& op : ops) {
    if (!op.is_object()) continue;
    const std::string kind = op.value("op", std::string());
    nlohmann::json item{{"op", kind}};
    auto lookup_node = [&](const char* key) -> const MapNode* {
      if (!op.contains(key) || !op[key].is_object()) return nullptr;
      const auto& sel = op[key];
      if (sel.contains("uid")) {
        uint64_t uid = 0;
        if (sel["uid"].is_number_unsigned()) {
          uid = sel["uid"].get<uint64_t>();
        } else if (sel["uid"].is_string()) {
          try {
            uid = std::stoull(sel["uid"].get<std::string>());
          } catch (...) {
          }
        }
        if (uid != 0) return scene.GetMap().FindByUid(uid);
      }
      if (sel.contains("path") && sel["path"].is_string()) {
        std::string p = sel["path"].get<std::string>();
        if (const MapNode* root = scene.GetMap().GetRoot()) {
          const std::string prefix = root->name + "/";
          if (p == root->name)
            p = ".";
          else if (p.starts_with(prefix))
            p = p.substr(prefix.size());
        }
        return scene.GetMap().FindNode(p);
      }
      return nullptr;
    };

    if (kind == "create") {
      item["target"] = op.value("name", std::string());
      item["after"] = op;
    } else if (kind == "instantiate_prefab") {
      item["target"] = op.value("prefab", std::string());
      item["after"] = op;
    } else if (const MapNode* target = lookup_node("node")) {
      item["target"] =
          target->name + " (uid=" + std::to_string(target->uid) + ")";
      if (kind == "set_property") {
        const std::string comp_name = op.value("component", std::string());
        const std::string field_name = op.value("field", std::string());
        item["field"] = comp_name + "." + field_name;
        const nlohmann::json node_json =
            NodeToJson(scene, *target, /*include_components=*/true);
        nlohmann::json before = nullptr;
        if (node_json.contains("components") &&
            node_json["components"].is_array()) {
          for (const auto& c : node_json["components"]) {
            if (c.value("type", std::string()) == comp_name &&
                c.contains("props") && c["props"].contains(field_name)) {
              before = c["props"][field_name];
              break;
            }
          }
        }
        item["before"] = before;
        item["after"] = op.contains("value") ? op["value"] : nlohmann::json();
      } else if (kind == "set_transform") {
        const nlohmann::json node_json =
            NodeToJson(scene, *target, /*include_components=*/false);
        if (node_json.contains("transform")) {
          item["before"] = node_json["transform"];
        }
        nlohmann::json after = nlohmann::json::object();
        for (const char* k :
             {"position", "rotation_euler_degrees", "rotation_quat", "scale"}) {
          if (op.contains(k)) after[k] = op[k];
        }
        item["after"] = std::move(after);
      } else if (kind == "delete") {
        item["before"] =
            NodeToJson(scene, *target, /*include_components=*/false);
        item["after"] = nullptr;
      } else {
        item["after"] = op;
      }
    } else {
      item["after"] = op;
    }
    changes.push_back(std::move(item));
  }
  return nlohmann::json{
      {"kind", "scene"},
      {"operations", ops},
      {"changes", std::move(changes)},
  };
}

void CompleteError(std::uint64_t reply_id, std::string_view message) {
  nlohmann::json error{{"error", message}};
  CompleteReplyRaw(reply_id, false, SafeDumpJson(error), {});
}

// ---------------------------------------------------------------------------
// The C++ tool host the Go gRPC server calls into.
//
// InvokeCallback runs on a Go goroutine. It copies all arguments out, then
// queues the work onto the UI thread via DispatcherSlot() or
// wxTheApp->CallAfter, guarded by the alive and session_alive tokens.
// ---------------------------------------------------------------------------

struct ModalDialogState {
  mutable std::mutex mutex;
  std::string title;

  void Set(std::string next) {
    std::lock_guard<std::mutex> lock(mutex);
    title = std::move(next);
  }

  std::string Get() const {
    std::lock_guard<std::mutex> lock(mutex);
    return title;
  }
};

class ToolHostState : public std::enable_shared_from_this<ToolHostState> {
 public:
  ToolHostState(EditorScene& scene, std::shared_ptr<std::atomic<bool>> alive,
                std::shared_ptr<std::atomic<bool>> session_alive,
                std::shared_ptr<CallTracker> tracker,
                std::shared_ptr<ModalDialogState> modal_state)
      : scene_(scene),
        alive_(std::move(alive)),
        session_alive_(std::move(session_alive)),
        tracker_(std::move(tracker)),
        modal_state_(std::move(modal_state)) {}

  void HandleInvoke(std::uint64_t reply_id, std::string client,
                    std::string name, std::string args) const {
    if (client.empty()) client = "unknown";
    auto completed = std::make_shared<std::atomic<bool>>(false);
    auto finish_raw = [completed, reply_id](bool ok,
                                            const std::string& result_json,
                                            const std::vector<Png>& images) {
      if (!completed->exchange(true)) {
        CompleteReplyRaw(reply_id, ok, result_json, images);
      }
    };
    auto finish_error = [finish_raw](std::string_view message) {
      nlohmann::json error{{"error", message}};
      finish_raw(false, SafeDumpJson(error), {});
    };

    try {
      if (modal_state_) {
        if (const std::string title = modal_state_->Get(); !title.empty()) {
          finish_error("editor is showing a modal dialog: " + title);
          return;
        }
      }
      auto self = shared_from_this();
      const auto run = [self, finish_raw, finish_error,
                        client = std::move(client), name = std::move(name),
                        args = std::move(args)]() {
        try {
          if (!self->alive_->load()) {
            finish_error("editor shutting down");
            return;
          }
          if (!self->session_alive_->load()) {
            finish_error("the RPC server stopped");
            return;
          }
          nlohmann::json parsed;
          if (!ParseJson(args, parsed) ||
              (!parsed.is_null() && !parsed.is_object())) {
            finish_error("the tool arguments are not a JSON object");
            return;
          }
          auto rpc_tx = std::make_shared<Sentry::ScopedTransaction>(
              "rpc." + name, "rpc.tool");
          rpc_tx->SetTag("tool", name);

          const bool should_journal =
              !name.starts_with("__") && name != "ping" &&
              name != "read_console" && name != "play_logs";
          const ToolEntry* tool_entry = ToolRegistry::Instance().Find(name);
          const bool tool_mutates =
              tool_entry && tool_entry->mode != ToolMode::kRead;
          const size_t undo_before = self->scene_.UndoDepth();
          const std::string args_summary =
              should_journal ? ActivityJournal::SummarizeArgs(name, args)
                             : std::string();

          ToolDone done = self->tracker_->Track([self, finish_raw, finish_error,
                                                 rpc_tx, tool_name = name,
                                                 client_name = client,
                                                 should_journal, tool_mutates,
                                                 undo_before, args_summary](
                                                    ToolResult result) {
            if (rpc_tx) {
              rpc_tx->SetStatus(result.ok ? Sentry::SpanStatus::kOk
                                          : Sentry::SpanStatus::kError);
              rpc_tx->Finish();
            }
            Sentry::RecordUsageCount(
                "mercury.editor.rpc.tool", 1,
                {{"tool", tool_name}, {"ok", result.ok ? "true" : "false"}});
            try {
              if (!self->alive_->load()) {
                finish_error("editor shutting down");
                return;
              }
              if (should_journal) {
                const size_t undo_after = self->scene_.UndoDepth();
                ActivityEntry entry;
                entry.client = client_name;
                entry.tool = tool_name;
                entry.args_summary = args_summary;
                entry.ok = result.ok;
                entry.mutating = tool_mutates || (undo_after != undo_before);
                entry.undo_depth_before = undo_before;
                entry.undo_depth_after = undo_after;
                self->scene_.Activity().Record(std::move(entry));
              }
              finish_raw(result.ok, SafeDumpJson(result.result), result.images);
            } catch (...) {
              finish_error("internal error serializing tool result");
            }
          });
          auto dispatch_with_scope = [self, name, parsed, client, done,
                                      args_summary](
                                         std::optional<RpcClientScope> scope) {
            if (!self->alive_->load()) {
              done(ToolResult{false,
                              nlohmann::json{{"error", "editor shutting down"}},
                              {}});
              return;
            }
            const ToolEntry* entry = ToolRegistry::Instance().Find(name);
            if (auto rejected = ToolRegistry::Instance().Reject(
                    self->scene_, entry, name, scope, client)) {
              done(std::move(*rejected));
              return;
            }

            const std::filesystem::path proj_root =
                self->scene_.GetProject() ? self->scene_.GetProject()->GetRoot()
                                          : std::filesystem::path{};
            const bool review_tool = (name == "apply_scene_operations" ||
                                      name == "create_or_update_asset") &&
                                     !parsed.value("dry_run", false);
            if (review_tool && self->scene_.Settings().ShouldReviewAgentEdits(
                                   proj_root, client)) {
              nlohmann::json dry_args = parsed;
              dry_args["dry_run"] = true;
              ToolResult dry_res =
                  ToolRegistry::Instance().Invoke(self->scene_, name, dry_args);
              if (!dry_res.ok) {
                done(std::move(dry_res));
                return;
              }

              nlohmann::json diff;
              if (name == "apply_scene_operations") {
                diff = BuildSceneReviewDiff(self->scene_, parsed);
              } else {
                diff = dry_res.result;
                diff["kind"] = "asset";
              }
              const std::string summary =
                  name + (args_summary.empty() ? std::string()
                                               : (": " + args_summary));
              const int review_timeout =
                  self->scene_.Settings().rpc_review_timeout_secs;
              self->scene_.Consent().RequestReview(
                  client, name, summary, SafeDumpJson(diff), review_timeout,
                  /*on_accept=*/
                  [self, name, parsed, client, scope, done]() {
                    if (!self->alive_->load()) {
                      done(ToolResult{
                          false,
                          nlohmann::json{{"error", "editor shutting down"}},
                          {}});
                      return;
                    }
                    EditorScene::ScopedEditSource edit_source(self->scene_,
                                                              client);
                    ToolRegistry::Instance().InvokeAsync(
                        self->scene_, name, parsed, done, scope, client);
                  },
                  /*on_reject=*/
                  [done](std::string note) {
                    nlohmann::json payload{{"rejected", true}};
                    if (!note.empty()) payload["note"] = std::move(note);
                    done(ToolResult{true, std::move(payload), {}});
                  },
                  /*on_timeout=*/
                  [done](std::string msg) {
                    done(ToolResult{
                        false, nlohmann::json{{"error", std::move(msg)}}, {}});
                  });
              return;
            }

            EditorScene::ScopedEditSource edit_source(self->scene_, client);
            ToolRegistry::Instance().InvokeAsync(self->scene_, name, parsed,
                                                 done, scope, client);
          };

          const bool bypass_approval = name == "ping" || name.starts_with("__");
          if (!bypass_approval &&
              self->scene_.Settings().rpc_require_client_approval) {
            const std::filesystem::path proj_root =
                self->scene_.GetProject() ? self->scene_.GetProject()->GetRoot()
                                          : std::filesystem::path{};
            if (auto grant = self->scene_.Settings().FindRpcClientGrant(
                    proj_root, client)) {
              dispatch_with_scope(grant->scope);
            } else {
              const std::string proj_key =
                  proj_root.empty()
                      ? std::string("*")
                      : EditorSettings::CanonicalProjectPath(proj_root);
              const int timeout_secs =
                  self->scene_.Settings().rpc_approval_timeout_secs;
              self->scene_.Consent().RequestApproval(
                  client, name, proj_key, timeout_secs,
                  [dispatch_with_scope](RpcClientScope granted_scope) {
                    dispatch_with_scope(granted_scope);
                  },
                  [done](std::string msg) {
                    done(ToolResult{
                        false, nlohmann::json{{"error", std::move(msg)}}, {}});
                  });
            }
          } else {
            dispatch_with_scope(std::nullopt);
          }
        } catch (const std::exception& e) {
          finish_error(std::string("internal tool error: ") + e.what());
        } catch (...) {
          finish_error("internal tool error");
        }
      };

      if (RpcHost::Dispatcher dispatcher = GetDispatcher()) {
        dispatcher(run);
        return;
      }
      finish_error("the editor is not available");
    } catch (...) {
      try {
        finish_error("internal RPC dispatch error");
      } catch (...) {
      }
    }
  }

 private:
  EditorScene& scene_;
  std::shared_ptr<std::atomic<bool>> alive_;
  std::shared_ptr<std::atomic<bool>> session_alive_;
  std::shared_ptr<CallTracker> tracker_;
  std::shared_ptr<ModalDialogState> modal_state_;
};

extern "C" void InvokeCallback(void* user_data, std::uint64_t reply_id,
                               const char* client, size_t client_len,
                               const char* tool, size_t tool_len,
                               const char* args_json, size_t args_len) {
  try {
    auto* state_ptr = static_cast<std::shared_ptr<ToolHostState>*>(user_data);
    if (!state_ptr || !*state_ptr) {
      CompleteError(reply_id, "the editor is not available");
      return;
    }
    std::string client_name(client ? client : "", client_len);
    std::string name(tool ? tool : "", tool_len);
    std::string args(args_json ? args_json : "", args_len);
    (*state_ptr)
        ->HandleInvoke(reply_id, std::move(client_name), std::move(name),
                       std::move(args));
  } catch (...) {
    try {
      CompleteError(reply_id, "internal RPC dispatch error");
    } catch (...) {
    }
  }
}

}  // namespace rpc

// ----------------------------------------------------------------- Impl ----

struct RpcHost::Impl {
  EditorScene& scene;
  Console& console;
  std::shared_ptr<std::atomic<bool>> alive =
      std::make_shared<std::atomic<bool>>(true);
  std::shared_ptr<std::atomic<bool>> session_alive;
  std::shared_ptr<rpc::CallTracker> tracker =
      std::make_shared<rpc::CallTracker>();
  std::shared_ptr<rpc::ModalDialogState> modal_state =
      std::make_shared<rpc::ModalDialogState>();
  std::unique_ptr<std::shared_ptr<rpc::ToolHostState>> host_holder;

  std::uint64_t handle = 0;
  bool running = false;
  std::string url;
  std::string last_error;
  std::uint16_t port = 0;
  bool ephemeral = true;
  bool allow_edits = true;
  std::string token;
  std::filesystem::path instance_file;

  std::string NewToken() const {
    std::array<std::uint8_t, 32> bytes{};
    std::random_device device;
    for (auto& byte : bytes) {
      byte = static_cast<std::uint8_t>(device() & 0xff);
    }
    std::string out;
    out.reserve(64);
    for (const std::uint8_t byte : bytes) {
      out += std::format("{:02x}", byte);
    }
    return out;
  }

  std::pair<std::string, std::string> ProjectMetadata() const {
    if (auto project = scene.GetProject()) {
      return {project->GetName(), project->GetRoot().string()};
    }
    return {{}, {}};
  }

  void ApplySettings() {
    if (const char* disabled = std::getenv("MERCURY_RPC_DISABLE");
        disabled && std::string_view(disabled) == "1") {
      Stop();
      return;
    }

    EditorSettings& settings = scene.Settings();
    if (!settings.rpc_enabled) {
      Stop();
      return;
    }

    const bool restart =
        !running || ephemeral != settings.rpc_ephemeral ||
        allow_edits != settings.rpc_allow_edits ||
        (!settings.rpc_ephemeral &&
         port != static_cast<std::uint16_t>(settings.rpc_port));
    if (!restart) {
      RefreshMetadata();
      return;
    }
    Stop();
    Start(settings);
  }

  void RefreshMetadata() {
    if (!running || handle == 0) return;
    const auto [proj_name, proj_root] = ProjectMetadata();
    const bool read_only = !scene.Settings().rpc_allow_edits;
    MercuryRpcUpdateMetadata(handle, const_cast<char*>(proj_name.c_str()),
                             const_cast<char*>(proj_root.c_str()),
                             read_only ? 1 : 0);
    WriteInstanceFile();
  }

  bool Start(const EditorSettings& settings) {
    token = NewToken();
    const std::uint16_t requested_port =
        settings.rpc_ephemeral ? 0
                               : static_cast<std::uint16_t>(settings.rpc_port);
    const bool read_only = !settings.rpc_allow_edits;
    const auto [proj_name, proj_root] = ProjectMetadata();
    const std::uint32_t pid = rpc::CurrentPid();

    session_alive = std::make_shared<std::atomic<bool>>(true);
    host_holder = std::make_unique<std::shared_ptr<rpc::ToolHostState>>(
        std::make_shared<rpc::ToolHostState>(scene, alive, session_alive,
                                             tracker, modal_state));

    char* err_msg = nullptr;
    handle = MercuryRpcStartServer(
        requested_port, read_only ? 1 : 0, const_cast<char*>(token.c_str()),
        const_cast<char*>(MERCURY_VERSION_STRING), pid,
        const_cast<char*>(proj_name.c_str()),
        const_cast<char*>(proj_root.c_str()), host_holder.get(),
        &rpc::InvokeCallback, &err_msg);

    if (handle == 0 && requested_port != 0) {
      const std::string first_err = err_msg ? err_msg : "unknown error";
      if (err_msg) {
        MercuryRpcFreeString(err_msg);
        err_msg = nullptr;
      }
      console.Warn(std::format(
          "CLI / gRPC: port {} is busy ({}); using an ephemeral port instead",
          requested_port, first_err));
      handle = MercuryRpcStartServer(
          0, read_only ? 1 : 0, const_cast<char*>(token.c_str()),
          const_cast<char*>(MERCURY_VERSION_STRING), pid,
          const_cast<char*>(proj_name.c_str()),
          const_cast<char*>(proj_root.c_str()), host_holder.get(),
          &rpc::InvokeCallback, &err_msg);
    }

    if (handle == 0) {
      last_error = err_msg ? err_msg : "could not start gRPC server";
      if (err_msg) MercuryRpcFreeString(err_msg);
      host_holder.reset();
      running = false;
      url.clear();
      token.clear();
      console.Error("CLI / gRPC: could not start the server: " + last_error);
      return false;
    }

    char* raw_url = MercuryRpcServerUrl(handle);
    if (raw_url) {
      url = raw_url;
      MercuryRpcFreeString(raw_url);
    }

    running = true;
    port = requested_port;
    ephemeral = settings.rpc_ephemeral;
    allow_edits = settings.rpc_allow_edits;
    last_error.clear();
    console.Info("CLI / gRPC server listening at " + url);
    WriteInstanceFile();
    return true;
  }

  void Stop() {
    if (session_alive) session_alive->store(false);
    if (tracker->FailAll(alive->load() ? "the RPC server stopped"
                                       : "editor shutting down") > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (handle != 0) {
      MercuryRpcStopServer(handle);
      handle = 0;
    }
    host_holder.reset();
    running = false;
    url.clear();
    token.clear();
    RemoveInstanceFile();
  }

  void WriteInstanceFile() {
    if (!running || url.empty() || token.empty()) return;
    const std::uint32_t pid = rpc::CurrentPid();
    const std::filesystem::path dir = EditorSettings::ConfigDir() / "instances";
    const std::filesystem::path target = dir / (std::to_string(pid) + ".json");
    const auto [proj_name, proj_root] = ProjectMetadata();

    nlohmann::json doc{
        {"pid", pid},
        {"endpoint", url},
        {"token", token},
        {"project_name", proj_name},
        {"project_root", proj_root},
        {"editor_version", MERCURY_VERSION_STRING},
        {"read_only", !scene.Settings().rpc_allow_edits},
        {"started_at", rpc::IsoNowUtc()},
    };

    std::string error;
    if (rpc::WritePrivateJsonFile(target, doc, &error)) {
      instance_file = target;
    } else {
      console.Error("CLI / gRPC: could not write instance file: " + error);
    }
  }

  void RemoveInstanceFile() {
    if (instance_file.empty()) return;
    std::error_code ec;
    std::filesystem::remove(instance_file, ec);
    instance_file.clear();
  }
};

RpcHost::RpcHost(EditorScene& scene, Console& console)
    : impl_(std::make_unique<Impl>(Impl{scene, console})) {}

RpcHost::~RpcHost() {
  impl_->alive->store(false);
  Stop();
}

std::string RpcHost::Url() const { return impl_->url; }

bool RpcHost::Running() const { return impl_->running; }

std::string RpcHost::LastError() const { return impl_->last_error; }

std::filesystem::path RpcHost::InstanceFilePath() const {
  return impl_->instance_file;
}

void RpcHost::SetDefaultDispatcher(Dispatcher dispatcher) {
  rpc::SetDefaultDispatcher(std::move(dispatcher));
}

void RpcHost::SetDispatcherForTest(Dispatcher dispatcher) {
  rpc::SetDispatcher(std::move(dispatcher));
}

void RpcHost::ApplySettings() { impl_->ApplySettings(); }

void RpcHost::RefreshMetadata() { impl_->RefreshMetadata(); }

void RpcHost::Stop() { impl_->Stop(); }

void RpcHost::SetModalDialog(std::string title) {
  impl_->modal_state->Set(std::move(title));
}

std::string RpcHost::ModalDialog() const { return impl_->modal_state->Get(); }

}  // namespace Mercury
