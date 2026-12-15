// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * tool_registry.h
 *
 * The editor's RPC tool registry. Tools self-register at static
 * initialization with MERCURY_RPC_TOOL and are looked up by name when a call
 * arrives. The registry owns the names, the Read/Write/Exec mode of each tool,
 * and the defence-in-depth check of that mode against the editor settings.
 */
#ifndef MERCURY_EDITOR_RPC_TOOL_REGISTRY_H
#define MERCURY_EDITOR_RPC_TOOL_REGISTRY_H

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "editor_settings.h"

namespace Mercury {

class EditorScene;

}  // namespace Mercury

namespace Mercury::rpc {

// What a tool does to the editor. Read tools only look; Write and Exec tools
// change the project, the map, or the editor and are rejected unless the
// settings allow edits.
enum class ToolMode { kRead, kWrite, kExec };

// Minimum per-client scope required to run a tool (mirrors Go catalogue Scope).
enum class ToolScope { kRead, kAssets, kFull };

ToolScope ToolScopeFor(const std::string& name, ToolMode mode);

// A PNG image a tool captured for its result; the label names it in the client.
struct Png {
  std::vector<std::uint8_t> data;
  std::string label;
};

struct ToolResult {
  bool ok = true;
  // The JSON value returned to the CLI client. `ok == false` usually carries
  // {"error": "..."}.
  nlohmann::json result;
  std::vector<Png> images;
};

// Runs on the editor's UI thread with the RPC call arguments already parsed.
using ToolHandler =
    std::function<ToolResult(EditorScene& scene, const nlohmann::json& args)>;

// Completes an asynchronous tool call. See AsyncToolHandler.
using ToolDone = std::function<void(ToolResult)>;

// A tool that cannot answer within one UI-thread callback (it needs a
// rendered frame, a child process to finish, ...).
using AsyncToolHandler = std::function<void(
    EditorScene& scene, const nlohmann::json& args, ToolDone done)>;

struct ToolEntry {
  std::string name;
  ToolMode mode = ToolMode::kRead;
  ToolScope scope = ToolScope::kRead;
  // Exactly one of the two is set.
  ToolHandler handler;
  AsyncToolHandler async_handler;

  bool IsAsync() const { return static_cast<bool>(async_handler); }
};

class ToolRegistry {
 public:
  static ToolRegistry& Instance();

  void Register(std::string name, ToolMode mode, ToolHandler handler);
  void RegisterAsync(std::string name, ToolMode mode, AsyncToolHandler handler);

  const ToolEntry* Find(const std::string& name) const;
  std::vector<const ToolEntry*> Entries() const;

  ToolResult Invoke(EditorScene& scene, const std::string& name,
                    const nlohmann::json& args) const;

  void InvokeAsync(EditorScene& scene, const std::string& name,
                   const nlohmann::json& args, ToolDone done,
                   std::optional<RpcClientScope> client_scope = std::nullopt,
                   const std::string& client_name = {}) const;

  std::optional<ToolResult> Reject(
      const EditorScene& scene, const ToolEntry* entry, const std::string& name,
      std::optional<RpcClientScope> client_scope = std::nullopt,
      const std::string& client_name = {}) const;

 private:
  ToolRegistry() = default;

  std::map<std::string, ToolEntry> tools_;
};

class CallTracker {
 public:
  ToolDone Track(std::function<void(ToolResult)> finish);
  size_t FailAll(const std::string& message);
  size_t Pending() const;

  static void SetAssertOnDoubleDone(bool enable);

 private:
  struct Call {
    std::mutex mutex;
    std::function<void(ToolResult)> finish;
    bool completed = false;
    bool failed_by_shutdown = false;
  };

  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<Call>> calls_;
};

#define MERCURY_RPC_TOOL(name, mode, handler)                              \
  namespace {                                                              \
  const bool MERCURY_RPC_TOOL_CAT(k_rpc_tool_registered_, __LINE__) = [] { \
    ::Mercury::rpc::ToolRegistry::Instance().Register(                     \
        name, ::Mercury::rpc::ToolMode::mode, handler);                    \
    return true;                                                           \
  }();                                                                     \
  }

#define MERCURY_RPC_TOOL_ASYNC(name, mode, handler)                        \
  namespace {                                                              \
  const bool MERCURY_RPC_TOOL_CAT(k_rpc_tool_registered_, __LINE__) = [] { \
    ::Mercury::rpc::ToolRegistry::Instance().RegisterAsync(                \
        name, ::Mercury::rpc::ToolMode::mode, handler);                    \
    return true;                                                           \
  }();                                                                     \
  }

#define MERCURY_RPC_TOOL_CAT(a, b) MERCURY_RPC_TOOL_CAT_INNER(a, b)
#define MERCURY_RPC_TOOL_CAT_INNER(a, b) a##b

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOL_REGISTRY_H
