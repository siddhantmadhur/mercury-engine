// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mcp/mcp_host.h"

#include <wx/app.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <random>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "console.h"
#include "editor_scene.h"
#include "editor_settings.h"
#include "mcp/json_util.h"
#include "mcp/tool_host.h"
#include "mcp/tool_registry.h"
#include "mercury/mcp/bridge.rs.h"
#include "os/process.h"
#include "version.h"

namespace Mercury {

namespace mcp {

// The queue-onto-UI-thread step, replaceable by tests. Production never sets
// it: the editor dispatches with wxTheApp->CallAfter.
McpHost::Dispatcher& DispatcherSlot() {
  static McpHost::Dispatcher dispatcher;
  return dispatcher;
}

std::string SafeDumpJson(const nlohmann::json& value) {
  return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// Completes a reply with {"error": message}. Every queued call completes
// exactly once, on every path, or the MCP client would wait forever.
void CompleteError(rust::Box<PendingReply> reply, std::string_view message) {
  nlohmann::json error{{"error", message}};
  CompleteReply(std::move(reply), false, SafeDumpJson(error), {});
}

// Converts a tool result into the Rust image list.
rust::Vec<ImagePng> ToRustImages(const std::vector<Png>& images) {
  rust::Vec<ImagePng> out;
  for (const auto& image : images) {
    ImagePng converted;
    for (std::uint8_t byte : image.data) converted.data.push_back(byte);
    converted.label = image.label;
    out.push_back(std::move(converted));
  }
  return out;
}

// ---------------------------------------------------------------------------
// The C++ tool host the Rust transport calls into
//
// Invoke runs on the transport's tokio worker threads. It must be thread-safe
// and must not touch the editor: it copies the arguments out, then queues the
// work for the UI thread through the dispatcher, guarded by the alive token
// the host clears when it dies. The tool work itself always runs on the UI
// thread.
// ---------------------------------------------------------------------------

class ToolHostImpl final : public ToolHost,
                           public std::enable_shared_from_this<ToolHostImpl> {
 public:
  ToolHostImpl(EditorScene& scene, std::shared_ptr<std::atomic<bool>> alive,
               std::shared_ptr<std::atomic<bool>> session_alive,
               std::shared_ptr<CallTracker> tracker)
      : scene_(scene),
        alive_(std::move(alive)),
        session_alive_(std::move(session_alive)),
        tracker_(std::move(tracker)) {}

  void Invoke(rust::Str tool, rust::Str args_json,
              rust::Box<PendingReply> reply) const override {
    auto pending = std::make_shared<std::optional<rust::Box<PendingReply>>>(
        std::move(reply));
    auto finish_error = [pending](std::string_view message) {
      if (*pending) {
        auto box = std::move(**pending);
        pending->reset();
        CompleteError(std::move(box), message);
      }
    };
    try {
      // Worker thread: copy everything out of the Rust side first. `pending`
      // sits in a shared_ptr because the queued work must stay copyable for
      // wxWidgets' CallAfter while the reply itself is move-only.
      auto self = shared_from_this();
      const std::string name(tool);
      const std::string args(args_json);

      const auto run = [self, pending, finish_error, name, args]() {
        try {
          if (!self->alive_->load()) {
            // The editor is gone; the reply still completes exactly once.
            finish_error("editor shutting down");
            return;
          }
          if (!self->session_alive_->load()) {
            finish_error("the MCP server stopped");
            return;
          }
          nlohmann::json parsed;
          if (!ParseJson(args, parsed) ||
              (!parsed.is_null() && !parsed.is_object())) {
            finish_error("the tool arguments are not a JSON object");
            return;
          }
          ToolDone done = self->tracker_->Track(
              [self, pending, finish_error](ToolResult result) {
                try {
                  if (!self->alive_->load()) {
                    finish_error("editor shutting down");
                    return;
                  }
                  if (*pending) {
                    auto box = std::move(**pending);
                    pending->reset();
                    CompleteReply(std::move(box), result.ok,
                                  SafeDumpJson(result.result),
                                  ToRustImages(result.images));
                  }
                } catch (...) {
                  finish_error("internal error serializing tool result");
                }
              });
          ToolRegistry::Instance().InvokeAsync(self->scene_, name, parsed,
                                               std::move(done));
        } catch (const std::exception& e) {
          finish_error(std::string("internal tool error: ") + e.what());
        } catch (...) {
          finish_error("internal tool error");
        }
      };

      if (McpHost::Dispatcher dispatcher = DispatcherSlot()) {
        dispatcher(run);
        return;
      }
      if (wxTheApp) {
        wxTheApp->CallAfter([run]() { run(); });
        return;
      }
      // No UI thread to hand the work to (a hostless build): fail closed
      // instead of running editor code on a background thread.
      finish_error("the editor is not available");
    } catch (...) {
      try {
        finish_error("internal MCP dispatch error");
      } catch (...) {
      }
    }
  }

 private:
  EditorScene& scene_;
  std::shared_ptr<std::atomic<bool>> alive_;
  std::shared_ptr<std::atomic<bool>> session_alive_;
  std::shared_ptr<CallTracker> tracker_;
};

}  // namespace mcp

// ----------------------------------------------------------------- Impl ----

// Everything that touches the Rust side or the tool host: the installed
// mcp_host.h stays plain C++ (editor extensions include editor_scene.h).
struct McpHost::Impl {
  EditorScene& scene;
  Console& console;
  // Held by pending UI-thread callbacks; cleared before the scene dies, so a
  // queued call answers "editor shutting down" instead of touching it.
  std::shared_ptr<std::atomic<bool>> alive =
      std::make_shared<std::atomic<bool>>(true);
  std::shared_ptr<std::atomic<bool>> session_alive;
  std::shared_ptr<mcp::ToolHost> host_impl;
  // Asynchronous tool calls still waiting for their `done`; failed when the
  // server stops, so no client waits for a reply that can no longer come.
  std::shared_ptr<mcp::CallTracker> tracker =
      std::make_shared<mcp::CallTracker>();
  std::optional<rust::Box<mcp::Server>> server;

  bool running = false;
  std::string url;
  std::string last_error;
  // Snapshot of the settings the running server was started with.
  std::uint16_t port = 0;
  bool ephemeral = false;
  bool allow_edits = false;
  std::string token;
  // True while we own the .mcp.json entry we wrote, with the root it went to:
  // removal always resolves that recorded path, never the currently open
  // project (which may already be the next one).
  bool wrote_config = false;
  std::filesystem::path written_root;
  std::string warned_root;

  // 32 random bytes as hex: a bearer token only the local editor knows.
  std::string NewToken() const {
    std::array<std::uint8_t, 32> bytes{};
    std::random_device device;
    for (auto& byte : bytes) {
      byte = static_cast<std::uint8_t>(device() & 0xff);
    }
    std::string out;
    for (const std::uint8_t byte : bytes) {
      out += std::format("{:02x}", byte);
    }
    return out;
  }

  void ApplySettings() {
    EditorSettings& settings = scene.Settings();
    if (!settings.mcp_enabled) {
      Stop();
      return;
    }
    // First enable: a token no other process has seen, persisted so the
    // editor keeps it across runs and .mcp.json stays valid.
    if (settings.mcp_token.empty()) {
      settings.mcp_token = NewToken();
      settings.Save();
    }
    const bool restart =
        !running || ephemeral != settings.mcp_ephemeral ||
        allow_edits != settings.mcp_allow_edits ||
        token != settings.mcp_token ||
        (!settings.mcp_ephemeral &&
         port != static_cast<std::uint16_t>(settings.mcp_port));
    if (!restart) {
      WriteMcpJson();
      return;
    }
    Stop();
    Start(settings);
  }

  void RegenerateToken() {
    EditorSettings& settings = scene.Settings();
    settings.mcp_token = NewToken();
    settings.Save();
    // Restarts when running, so clients must re-authenticate and .mcp.json
    // points at the new token.
    ApplySettings();
  }

  bool Start(EditorSettings& settings) {
    mcp::ServerConfig config;
    config.port = settings.mcp_ephemeral
                      ? 0
                      : static_cast<std::uint16_t>(settings.mcp_port);
    config.read_only = !settings.mcp_allow_edits;
    config.token = settings.mcp_token;
    config.editor_version = MERCURY_VERSION_STRING;

    session_alive = std::make_shared<std::atomic<bool>>(true);
    host_impl = std::make_shared<mcp::ToolHostImpl>(scene, alive, session_alive,
                                                    tracker);
    try {
      server.emplace(mcp::StartServer(config, host_impl));
    } catch (const std::exception& error) {
      // A second editor on the same fixed port is normal (one editor per
      // project, but the port is a shared default). Fall back to an
      // OS-assigned port instead of leaving this editor without MCP.
      if (config.port != 0) {
        console.Warn(std::format(
            "MCP: port {} is busy ({}); using an ephemeral port instead",
            config.port, error.what()));
        config.port = 0;
        try {
          server.emplace(mcp::StartServer(config, host_impl));
        } catch (const std::exception& fallback_error) {
          host_impl.reset();
          running = false;
          url.clear();
          last_error = fallback_error.what();
          console.Error("MCP: could not start the server: " + last_error);
          return false;
        }
      } else {
        host_impl.reset();
        running = false;
        url.clear();
        last_error = error.what();
        console.Error("MCP: could not start the server: " + last_error);
        return false;
      }
    }

    running = true;
    url = std::string((*server)->url());
    // Remember the *requested* fixed port for the settings-restart check,
    // not the ephemeral one this instance may have fallen back to.
    port = settings.mcp_ephemeral
               ? 0
               : static_cast<std::uint16_t>(settings.mcp_port);
    ephemeral = settings.mcp_ephemeral;
    allow_edits = settings.mcp_allow_edits;
    token = settings.mcp_token;
    last_error.clear();
    console.Info("MCP server listening at " + url);
    WriteMcpJson();
    return true;
  }

  void Stop() {
    if (session_alive) session_alive->store(false);
    // Dropping the Rust server shuts the transport down and joins its
    // threads. In-flight calls hold the tool host alive and answer through
    // the dead alive token. This runs in the McpHost destructor too, so it
    // never touches the scene: the .mcp.json removal uses the recorded root.
    //
    // Calls an async tool has not completed yet are answered first, so the
    // clients still connected get the error rather than a dropped connection.
    if (tracker->FailAll(alive->load() ? "the MCP server stopped"
                                       : "editor shutting down") > 0) {
      // The transport drops its tasks the moment the server is dropped, so
      // give the answers a moment to reach their connections. Bounded, and
      // only when a call was still open.
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    server.reset();
    host_impl.reset();
    running = false;
    url.clear();
    RemoveMcpJson();
  }

  void WriteMcpJson() {
    if (!scene.Settings().mcp_write_config) {
      // The user turned the config writing off while the server runs: our
      // entry must go, too.
      RemoveMcpJson();
      return;
    }
    auto project = scene.GetProject();
    if (!project || !running) return;
    std::string error;
    if (McpHost::WriteProjectMcpJson(project->GetRoot(), url, token, &error)) {
      wrote_config = true;
      written_root = project->GetRoot();
      WarnIfNotGitIgnored(project->GetRoot());
    } else {
      console.Error("MCP: could not update .mcp.json: " + error);
    }
  }

  void RemoveMcpJson() {
    if (!wrote_config) return;
    // Remove from the root we wrote to, never from the currently open
    // project.
    const std::filesystem::path root = written_root;
    wrote_config = false;
    written_root.clear();
    std::string error;
    if (!McpHost::RemoveProjectMcpJson(root, &error)) {
      console.Error("MCP: could not remove the .mcp.json entry: " + error);
    }
  }

  // Logs one warning when .mcp.json would be committed to git. Never edits
  // .gitignore; runs at most once per project.
  void WarnIfNotGitIgnored(const std::filesystem::path& root) {
    // One warning per project per session, whatever git says: the check
    // spawns a process and should not repeat on every settings change.
    if (warned_root == root.string()) return;
    warned_root = root.string();

    os::Process git;
    std::string error;
    if (!git.Start(
            {"git", "-C", root.string(), "check-ignore", "-q", ".mcp.json"},
            root, &error)) {
      return;  // no git to ask; stay quiet
    }
    // check-ignore -q prints nothing and exits in milliseconds; wait briefly
    // and give up rather than block the UI thread on a stuck child.
    for (int waited = 0; git.IsRunning() && waited < 100; ++waited) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (git.IsRunning()) {
      git.Kill();
      return;
    }
    // 0: ignored, 1: tracked/untracked but not ignored, 128: not a repo.
    if (git.GetExitCode() == 1) {
      console.Warn(
          ".mcp.json contains this editor's MCP bearer token; add it to "
          ".gitignore so the token is not committed.");
    }
  }
};

McpHost::McpHost(EditorScene& scene, Console& console)
    : impl_(std::make_unique<Impl>(Impl{scene, console})) {}

McpHost::~McpHost() {
  // First thing, so a queued call answers with an error instead of running
  // against the dying scene.
  impl_->alive->store(false);
  Stop();
}

std::string McpHost::Url() const { return impl_->url; }

bool McpHost::Running() const { return impl_->running; }

std::string McpHost::LastError() const { return impl_->last_error; }

void McpHost::SetDispatcherForTest(Dispatcher dispatcher) {
  mcp::DispatcherSlot() = std::move(dispatcher);
}

void McpHost::ApplySettings() { impl_->ApplySettings(); }

void McpHost::RegenerateToken() { impl_->RegenerateToken(); }

void McpHost::Stop() { impl_->Stop(); }

// ------------------------------------------------------------- .mcp.json ---

namespace {

std::filesystem::path McpJsonPath(const std::filesystem::path& root) {
  return root / ".mcp.json";
}

// Adds .mcp.json to an existing project's .gitignore when it is a git
// checkout. The file carries the MCP bearer token, so a scaffolded project
// must never commit it. A user's explicit negation ("!.mcp.json") is left
// alone: this only appends when no line mentions the file at all.
void EnsureMcpJsonGitignored(const std::filesystem::path& root) {
  std::error_code ec;
  if (!std::filesystem::exists(root / ".git", ec)) return;
  const std::filesystem::path gitignore = root / ".gitignore";
  const std::filesystem::file_status st =
      std::filesystem::symlink_status(gitignore, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) return;
  if (st.type() != std::filesystem::file_type::not_found) {
    if (std::filesystem::is_symlink(st) ||
        !std::filesystem::is_regular_file(st)) {
      return;
    }
    std::ifstream in(gitignore);
    std::string line;
    while (std::getline(in, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.pop_back();
      if (line == ".mcp.json" || line == "/.mcp.json" || line == "!.mcp.json") {
        return;
      }
    }
  }
  std::ofstream out(gitignore, std::ios::app);
  if (!out) return;
  out << "\n# MCP bearer token written by the Mercury Editor\n.mcp.json\n";
}

nlohmann::json MercuryServerEntry(const std::string& url,
                                  const std::string& token) {
  return nlohmann::json{
      {"type", "http"},
      {"url", url},
      {"headers", nlohmann::json{{"Authorization", "Bearer " + token}}},
  };
}

}  // namespace

bool McpHost::WriteProjectMcpJson(const std::filesystem::path& root,
                                  const std::string& url,
                                  const std::string& token,
                                  std::string* error) {
  nlohmann::json document;
  std::string read_error;
  if (!mcp::ReadJsonFile(McpJsonPath(root), document, &read_error)) {
    // Unreadable existing content must not be silently overwritten.
    if (error) *error = read_error;
    return false;
  }
  if (!document.is_object()) {
    if (error) *error = McpJsonPath(root).string() + " is not a JSON object";
    return false;
  }
  if (!document.contains("mcpServers") || !document["mcpServers"].is_object()) {
    document["mcpServers"] = nlohmann::json::object();
  }
  document["mcpServers"]["mercury"] = MercuryServerEntry(url, token);
  if (!mcp::WriteJsonFile(McpJsonPath(root), document, error)) return false;
  EnsureMcpJsonGitignored(root);
  return true;
}

bool McpHost::RemoveProjectMcpJson(const std::filesystem::path& root,
                                   std::string* error) {
  const std::filesystem::path path = McpJsonPath(root);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return true;

  nlohmann::json document;
  std::string read_error;
  if (!mcp::ReadJsonFile(path, document, &read_error)) {
    // Not ours to fix; leave it alone.
    if (error) *error = read_error;
    return false;
  }
  if (!document.is_object()) {
    if (error) *error = path.string() + " is not a JSON object";
    return false;
  }
  auto servers = document.find("mcpServers");
  if (servers == document.end() || !servers->is_object()) return true;
  if (servers->find("mercury") == servers->end()) return true;

  servers->erase("mercury");
  if (servers->empty()) document.erase("mcpServers");
  if (document.empty()) {
    std::filesystem::remove(path, ec);
    if (ec) {
      if (error) *error = ec.message();
      return false;
    }
    return true;
  }
  return mcp::WriteJsonFile(path, document, error);
}

}  // namespace Mercury
