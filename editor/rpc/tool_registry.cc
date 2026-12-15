// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc/tool_registry.h"

#include <atomic>
#include <cassert>
#include <utility>

#include "editor_scene.h"
#include "editor_settings.h"

namespace Mercury::rpc {

ToolRegistry& ToolRegistry::Instance() {
  static ToolRegistry registry;
  return registry;
}

namespace {

std::atomic<bool>& AssertOnDoubleDone() {
  static std::atomic<bool> enabled{true};
  return enabled;
}

ToolResult ErrorResult(const std::string& message) {
  return ToolResult{false, nlohmann::json{{"error", message}}, {}};
}

}  // namespace

ToolScope ToolScopeFor(const std::string& name, ToolMode mode) {
  if (mode == ToolMode::kRead) return ToolScope::kRead;
  if (name == "create_or_update_asset" || name == "scaffold_script" ||
      name == "build_scripts" || name == "manage_input_actions" ||
      name == "manage_maps_and_settings") {
    return ToolScope::kAssets;
  }
  return ToolScope::kFull;
}

void ToolRegistry::Register(std::string name, ToolMode mode,
                            ToolHandler handler) {
  const ToolScope scope = ToolScopeFor(name, mode);
  ToolEntry entry{std::move(name), mode, scope, std::move(handler), {}};
  tools_.insert_or_assign(entry.name, std::move(entry));
}

void ToolRegistry::RegisterAsync(std::string name, ToolMode mode,
                                 AsyncToolHandler handler) {
  const ToolScope scope = ToolScopeFor(name, mode);
  ToolEntry entry{std::move(name), mode, scope, {}, std::move(handler)};
  tools_.insert_or_assign(entry.name, std::move(entry));
}

const ToolEntry* ToolRegistry::Find(const std::string& name) const {
  const auto it = tools_.find(name);
  return it == tools_.end() ? nullptr : &it->second;
}

std::vector<const ToolEntry*> ToolRegistry::Entries() const {
  std::vector<const ToolEntry*> entries;
  entries.reserve(tools_.size());
  for (const auto& [name, entry] : tools_) entries.push_back(&entry);
  return entries;
}

std::optional<ToolResult> ToolRegistry::Reject(
    const EditorScene& scene, const ToolEntry* entry, const std::string& name,
    std::optional<RpcClientScope> client_scope,
    const std::string& client_name) const {
  if (entry == nullptr) return ErrorResult("unknown tool " + name);
  if (entry->mode != ToolMode::kRead && !scene.Settings().rpc_allow_edits) {
    return ErrorResult("tool '" + name +
                       "' changes the editor and edits are not allowed");
  }
  if (client_scope.has_value()) {
    const std::string who =
        client_name.empty() ? std::string("client") : client_name;
    switch (*client_scope) {
      case RpcClientScope::kDeny:
        return ErrorResult("client '" + who +
                           "' is denied access in Mercury Editor");
      case RpcClientScope::kReadOnly:
        if (entry->scope != ToolScope::kRead) {
          return ErrorResult("client '" + who +
                             "' only has Read-only scope; tool '" + name +
                             "' is not allowed");
        }
        break;
      case RpcClientScope::kAssetsAndScripts:
        if (entry->scope == ToolScope::kFull) {
          return ErrorResult("client '" + who +
                             "' only has Assets & scripts scope; tool '" +
                             name + "' requires Full scope");
        }
        break;
      case RpcClientScope::kFull:
        break;
    }
  }
  return std::nullopt;
}

ToolResult ToolRegistry::Invoke(EditorScene& scene, const std::string& name,
                                const nlohmann::json& args) const {
  const ToolEntry* entry = Find(name);
  if (auto rejected = Reject(scene, entry, name)) return *rejected;
  if (entry->IsAsync()) {
    return ErrorResult("tool '" + name +
                       "' is asynchronous; call it through InvokeAsync");
  }
  return entry->handler(scene, args);
}

void ToolRegistry::InvokeAsync(EditorScene& scene, const std::string& name,
                               const nlohmann::json& args, ToolDone done,
                               std::optional<RpcClientScope> client_scope,
                               const std::string& client_name) const {
  const ToolEntry* entry = Find(name);
  if (auto rejected = Reject(scene, entry, name, client_scope, client_name)) {
    done(std::move(*rejected));
    return;
  }
  if (entry->IsAsync()) {
    entry->async_handler(scene, args, std::move(done));
    return;
  }
  done(entry->handler(scene, args));
}

// ------------------------------------------------------------ CallTracker ---

void CallTracker::SetAssertOnDoubleDone(bool enable) {
  AssertOnDoubleDone() = enable;
}

ToolDone CallTracker::Track(std::function<void(ToolResult)> finish) {
  auto call = std::make_shared<Call>();
  call->finish = std::move(finish);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(calls_, [](const std::shared_ptr<Call>& tracked) {
      std::lock_guard<std::mutex> call_lock(tracked->mutex);
      return tracked->completed;
    });
    calls_.push_back(call);
  }
  return [call](ToolResult result) {
    std::function<void(ToolResult)> finish;
    {
      std::lock_guard<std::mutex> lock(call->mutex);
      if (call->completed) {
        assert((call->failed_by_shutdown || !AssertOnDoubleDone()) &&
               "an async RPC tool called done() twice");
        return;
      }
      call->completed = true;
      finish = std::move(call->finish);
    }
    finish(std::move(result));
  };
}

size_t CallTracker::FailAll(const std::string& message) {
  std::vector<std::shared_ptr<Call>> calls;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    calls.swap(calls_);
  }
  size_t failed = 0;
  for (const std::shared_ptr<Call>& call : calls) {
    std::function<void(ToolResult)> finish;
    {
      std::lock_guard<std::mutex> lock(call->mutex);
      if (call->completed) continue;
      call->completed = true;
      call->failed_by_shutdown = true;
      finish = std::move(call->finish);
    }
    finish(ErrorResult(message));
    failed++;
  }
  return failed;
}

size_t CallTracker::Pending() const {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t pending = 0;
  for (const std::shared_ptr<Call>& call : calls_) {
    std::lock_guard<std::mutex> call_lock(call->mutex);
    if (!call->completed) ++pending;
  }
  return pending;
}

}  // namespace Mercury::rpc
