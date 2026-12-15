// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the editor's RPC host: tool registry dispatch, mode enforcement,
// EditorSettings rpc_* defaults & persistence, instance descriptor lifecycle
// and permissions, async call completion/shutdown, and end-to-end execution of
// the real `mercury` CLI binary against a live RpcHost gRPC server.

#include "rpc/rpc_host.h"

#include <gtest/gtest.h>

#if !defined(_WIN32)
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "editor_scene.h"
#include "editor_settings.h"
#include "os/process.h"
#include "project/project.h"
#include "rpc/json_util.h"
#include "rpc/tool_registry.h"
#include "templates.h"
#include "test_env.h"

namespace fs = std::filesystem;
using namespace Mercury;
using Mercury::rpc::ToolRegistry;
using Mercury::rpc::ToolResult;

namespace {

#if !defined(_WIN32)
struct TestScene {
  explicit TestScene(const fs::path& config_dir)
      : guard("XDG_CONFIG_HOME", config_dir) {}

  Mercury::test::ScopedEnvVar guard;
  EditorScene scene;
};

class UiQueue {
 public:
  UiQueue() {
    RpcHost::SetDispatcherForTest([this](std::function<void()> fn) {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back(std::move(fn));
    });
  }
  ~UiQueue() { RpcHost::SetDispatcherForTest({}); }

  void PumpOnce() {
    std::vector<std::function<void()>> batch;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      batch.swap(queue_);
    }
    for (auto& fn : batch) fn();
  }

 private:
  std::mutex mutex_;
  std::vector<std::function<void()>> queue_;
};

std::uint16_t FreePort() {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return 0;
  }
  socklen_t length = sizeof(address);
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
  const std::uint16_t port = ntohs(address.sin_port);
  ::close(fd);
  return port;
}

struct CliRunResult {
  int exit_code = -1;
  std::string output;
};

CliRunResult RunCliPumpingUi(const std::vector<std::string>& args,
                             const fs::path& xdg_config_home, UiQueue& ui) {
  os::Process proc;
  std::string error;
  std::vector<std::string> full_args;
  full_args.push_back(MERCURY_CLI_PATH);
  full_args.insert(full_args.end(), args.begin(), args.end());

  const std::vector<std::string> env = {
      "XDG_CONFIG_HOME=" + xdg_config_home.string(),
      "MERCURY_DISABLE_SENTRY=1",
  };
  if (!proc.Start(full_args, {}, &error, env)) {
    ADD_FAILURE() << "failed to start mercury CLI: " << error;
    return {};
  }

  std::string combined;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
    ui.PumpOnce();
    for (const std::string& line : proc.TakeOutput()) {
      combined += line + "\n";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (proc.IsRunning()) {
    proc.Kill();
    ADD_FAILURE() << "mercury CLI timed out";
    return {-1, combined};
  }
  for (const std::string& line : proc.TakeOutput()) {
    combined += line + "\n";
  }
  return {proc.GetExitCode().value_or(-1), combined};
}

class AsyncPingGuard {
 public:
  AsyncPingGuard() {
    ToolRegistry::Instance().RegisterAsync(
        "ping", rpc::ToolMode::kRead,
        [this](EditorScene&, const nlohmann::json&, rpc::ToolDone done) {
          std::lock_guard<std::mutex> lock(mutex_);
          done_ = std::move(done);
          started_ = true;
        });
  }
  ~AsyncPingGuard() {
    ToolRegistry::Instance().Register(
        "ping", rpc::ToolMode::kRead, [](EditorScene&, const nlohmann::json&) {
          return ToolResult{
              true,
              nlohmann::json{{"pong", true}, {"editor_version", "restored"}},
              {}};
        });
  }

  bool Started() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return started_;
  }

  rpc::ToolDone TakeDone() {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::move(done_);
  }

 private:
  mutable std::mutex mutex_;
  bool started_ = false;
  rpc::ToolDone done_;
};
#endif  // !_WIN32

ToolResult WriteTool(EditorScene&, const nlohmann::json&) {
  return ToolResult{true, nlohmann::json{{"did", true}}, {}};
}

ToolResult EchoTool(EditorScene& scene, const nlohmann::json& args) {
  return ToolResult{true,
                    nlohmann::json{{"echo", args.value("text", std::string())},
                                   {"project", scene.GetProject() != nullptr}},
                    {}};
}

}  // namespace

MERCURY_RPC_TOOL("rpc_host_test_write", kWrite, &WriteTool);
MERCURY_RPC_TOOL("rpc_host_test_echo", kRead, &EchoTool);

TEST(RpcHostTest, RegistryDispatchAndModeCheck) {
#if defined(_WIN32)
  GTEST_SKIP() << "uses XDG_CONFIG_HOME";
#endif
  const Mercury::test::ScopedTempDir config("rpc_dispatch");
  TestScene test(config.Path());

  auto echo = ToolRegistry::Instance().Invoke(test.scene, "rpc_host_test_echo",
                                              nlohmann::json{{"text", "hi"}});
  EXPECT_TRUE(echo.ok);
  EXPECT_EQ(echo.result["echo"], "hi");
  EXPECT_EQ(echo.result["project"], false);

  auto unknown = ToolRegistry::Instance().Invoke(
      test.scene, "definitely_not_a_tool", nlohmann::json::object());
  EXPECT_FALSE(unknown.ok);
  EXPECT_EQ(unknown.result["error"], "unknown tool definitely_not_a_tool");

  test.scene.Settings().rpc_allow_edits = false;
  auto denied = ToolRegistry::Instance().Invoke(
      test.scene, "rpc_host_test_write", nlohmann::json::object());
  EXPECT_FALSE(denied.ok);

  test.scene.Settings().rpc_allow_edits = true;
  auto allowed = ToolRegistry::Instance().Invoke(
      test.scene, "rpc_host_test_write", nlohmann::json::object());
  EXPECT_TRUE(allowed.ok);
  EXPECT_EQ(allowed.result["did"], true);
}

TEST(RpcHostTest, BuiltinPingAndResourcesAnswer) {
#if defined(_WIN32)
  GTEST_SKIP() << "uses XDG_CONFIG_HOME";
#endif
  const Mercury::test::ScopedTempDir config("rpc_builtin");
  TestScene test(config.Path());

  auto ping = ToolRegistry::Instance().Invoke(test.scene, "ping",
                                              nlohmann::json::object());
  EXPECT_TRUE(ping.ok);
  EXPECT_EQ(ping.result["pong"], true);

  auto list = ToolRegistry::Instance().Invoke(test.scene, "__resources/list",
                                              nlohmann::json::object());
  EXPECT_TRUE(list.ok);
  EXPECT_TRUE(list.result["resources"].is_array());
  EXPECT_TRUE(list.result["templates"].is_array());

  auto read = ToolRegistry::Instance().Invoke(test.scene, "__resources/read",
                                              nlohmann::json{{"uri", "bad"}});
  EXPECT_FALSE(read.ok);
}

TEST(RpcHostTest, SettingsDefaultsAndPersistence) {
#if defined(_WIN32)
  GTEST_SKIP() << "uses XDG_CONFIG_HOME";
#endif
  const Mercury::test::ScopedTempDir config("rpc_settings");
  Mercury::test::ScopedEnvVar guard("XDG_CONFIG_HOME", config.Path());
  {
    EditorSettings defaults;
    EXPECT_TRUE(defaults.rpc_enabled);
    EXPECT_EQ(defaults.rpc_port, 49152);
    EXPECT_TRUE(defaults.rpc_ephemeral);
    EXPECT_TRUE(defaults.rpc_allow_edits);

    defaults.rpc_enabled = false;
    defaults.rpc_port = 50001;
    defaults.rpc_ephemeral = false;
    defaults.rpc_allow_edits = false;
    ASSERT_TRUE(defaults.Save());
  }
  EditorSettings loaded;
  loaded.Load();
  EXPECT_FALSE(loaded.rpc_enabled);
  EXPECT_EQ(loaded.rpc_port, 50001);
  EXPECT_FALSE(loaded.rpc_ephemeral);
  EXPECT_FALSE(loaded.rpc_allow_edits);
}

#if !defined(_WIN32)
TEST(RpcHostTest, DisabledServerLeavesNoSocketAndNoInstanceFile) {
  const Mercury::test::ScopedTempDir config("rpc_disabled");
  TestScene test(config.Path());
  test.scene.Settings().rpc_enabled = false;
  test.scene.Settings().rpc_port = FreePort();
  test.scene.Rpc().ApplySettings();
  EXPECT_FALSE(test.scene.Rpc().Running());
  EXPECT_TRUE(test.scene.Rpc().Url().empty());
  EXPECT_TRUE(test.scene.Rpc().InstanceFilePath().empty());
}

TEST(RpcHostTest, InstanceDescriptorLifecycleAndPermissions) {
  const Mercury::test::ScopedTempDir config("rpc_instance");
  const Mercury::test::ScopedTempDir proj_dir("rpc_instance_proj");
  auto test = std::make_unique<TestScene>(config.Path());
  test->scene.Settings().rpc_enabled = true;
  test->scene.Settings().rpc_ephemeral = true;
  test->scene.Settings().rpc_allow_edits = true;
  test->scene.Rpc().ApplySettings();

  ASSERT_TRUE(test->scene.Rpc().Running());
  EXPECT_TRUE(test->scene.Rpc().LastError().empty());
  EXPECT_EQ(test->scene.Rpc().Url().find("http://127.0.0.1:"), 0u);

  const fs::path inst_file = test->scene.Rpc().InstanceFilePath();
  ASSERT_FALSE(inst_file.empty());
  ASSERT_TRUE(fs::exists(inst_file));

  struct stat st{};
  ASSERT_EQ(::stat(inst_file.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);

  nlohmann::json inst;
  ASSERT_TRUE(rpc::ReadJsonFile(inst_file, inst));
  EXPECT_EQ(inst["endpoint"], test->scene.Rpc().Url());
  EXPECT_EQ(inst["token"].get<std::string>().size(), 64u);
  EXPECT_EQ(inst["read_only"], false);

  // Opening a project updates the instance descriptor metadata.
  std::string err;
  const fs::path mproj =
      Templates::CreateProject(proj_dir.Path(), "RpcInstanceTest", false, &err);
  ASSERT_FALSE(mproj.empty()) << err;
  ASSERT_TRUE(test->scene.OpenProject(mproj));

  ASSERT_TRUE(rpc::ReadJsonFile(inst_file, inst));
  EXPECT_EQ(inst["project_name"], "RpcInstanceTest");
  EXPECT_FALSE(inst["project_root"].get<std::string>().empty());

  // Destruction removes the instance file cleanly.
  test.reset();
  EXPECT_FALSE(fs::exists(inst_file));
}

TEST(RpcHostTest, E2eMercuryCliAgainstLiveEditor) {
  const Mercury::test::ScopedTempDir config("rpc_cli_e2e");
  const Mercury::test::ScopedTempDir proj_dir("rpc_cli_proj");
  TestScene test(config.Path());
  UiQueue ui;

  std::string err;
  const fs::path mproj =
      Templates::CreateProject(proj_dir.Path(), "CliE2eGame", false, &err);
  ASSERT_FALSE(mproj.empty()) << err;
  ASSERT_TRUE(test.scene.OpenProject(mproj));

  test.scene.Settings().rpc_enabled = true;
  test.scene.Settings().rpc_ephemeral = true;
  test.scene.Settings().rpc_allow_edits = true;
  test.scene.Settings().rpc_require_client_approval = false;
  test.scene.Rpc().ApplySettings();
  ASSERT_TRUE(test.scene.Rpc().Running());

  // 1. Auto-discovery via `mercury editor list --json`.
  auto editors =
      RunCliPumpingUi({"editor", "list", "--json"}, config.Path(), ui);
  ASSERT_EQ(editors.exit_code, 0) << editors.output;
  auto editors_json = nlohmann::json::parse(editors.output);
  ASSERT_EQ(editors_json.size(), 1u);
  EXPECT_EQ(editors_json[0]["project_name"], "CliE2eGame");

  // 2. `mercury editor ping --json`
  auto ping = RunCliPumpingUi({"editor", "ping", "--json"}, config.Path(), ui);
  ASSERT_EQ(ping.exit_code, 0) << ping.output;
  auto ping_json = nlohmann::json::parse(ping.output);
  EXPECT_EQ(ping_json["pong"], true);

  // 3. `mercury editor info --json`
  auto info = RunCliPumpingUi({"editor", "info", "--json"}, config.Path(), ui);
  ASSERT_EQ(info.exit_code, 0) << info.output;
  auto info_json = nlohmann::json::parse(info.output);
  EXPECT_EQ(info_json["tool_count"], 52);
  EXPECT_EQ(info_json["read_only"], false);
  EXPECT_EQ(info_json["project_name"], "CliE2eGame");

  // 4. `mercury editor state --json`
  auto state =
      RunCliPumpingUi({"editor", "state", "--json"}, config.Path(), ui);
  ASSERT_EQ(state.exit_code, 0) << state.output;
  auto state_json = nlohmann::json::parse(state.output);
  EXPECT_EQ(state_json["project"]["name"], "CliE2eGame");
  EXPECT_EQ(state_json["rpc"]["read_only"], false);

  // 5. `mercury editor resources list --json`
  auto res_list = RunCliPumpingUi({"editor", "resources", "list", "--json"},
                                  config.Path(), ui);
  ASSERT_EQ(res_list.exit_code, 0) << res_list.output;
  auto res_json = nlohmann::json::parse(res_list.output);
  EXPECT_TRUE(res_json["resources"].is_array());
  EXPECT_FALSE(res_json["resources"].empty());

  // 6. Read-only mode blocks write tools via gRPC.
  test.scene.Settings().rpc_allow_edits = false;
  test.scene.Rpc().ApplySettings();
  auto denied = RunCliPumpingUi({"editor", "call", "save_map", "{}", "--json"},
                                config.Path(), ui);
  EXPECT_NE(denied.exit_code, 0);
  EXPECT_NE(denied.output.find("read-only"), std::string::npos)
      << denied.output;

  // 7. Wrong bearer token via --endpoint is rejected.
  auto bad_auth =
      RunCliPumpingUi({"editor", "ping", "--endpoint", test.scene.Rpc().Url(),
                       "--token", "wrong-token"},
                      config.Path(), ui);
  EXPECT_NE(bad_auth.exit_code, 0);

  test.scene.Rpc().Stop();
}

TEST(RpcHostTest, E2eAsyncToolCompletesLaterAndHandlesShutdown) {
  const Mercury::test::ScopedTempDir config("rpc_cli_async");
  auto test = std::make_unique<TestScene>(config.Path());
  UiQueue ui;
  AsyncPingGuard async_ping;

  test->scene.Settings().rpc_enabled = true;
  test->scene.Settings().rpc_ephemeral = true;
  test->scene.Rpc().ApplySettings();
  ASSERT_TRUE(test->scene.Rpc().Running());

  // Start CLI ping in background, wait for handler to capture done, complete
  // it.
  os::Process proc;
  std::string err;
  ASSERT_TRUE(proc.Start({MERCURY_CLI_PATH, "editor", "ping", "--json"}, {},
                         &err,
                         {"XDG_CONFIG_HOME=" + config.Path().string(),
                          "MERCURY_DISABLE_SENTRY=1"}))
      << err;

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!async_ping.Started() && std::chrono::steady_clock::now() < deadline) {
    ui.PumpOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(async_ping.Started());

  rpc::ToolDone done = async_ping.TakeDone();
  ASSERT_TRUE(static_cast<bool>(done));
  done(ToolResult{
      true, nlohmann::json{{"pong", true}, {"editor_version", "async"}}, {}});
  rpc::CallTracker::SetAssertOnDoubleDone(false);
  done(ToolResult{false, nlohmann::json{{"error", "double"}}, {}});
  rpc::CallTracker::SetAssertOnDoubleDone(true);

  while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(proc.GetExitCode(), std::optional<int>(0));

  // Now test shutdown while an async call is still open.
  AsyncPingGuard async_ping2;
  os::Process proc2;
  ASSERT_TRUE(proc2.Start({MERCURY_CLI_PATH, "editor", "ping", "--json"}, {},
                          &err,
                          {"XDG_CONFIG_HOME=" + config.Path().string(),
                           "MERCURY_DISABLE_SENTRY=1"}))
      << err;
  const auto deadline2 =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!async_ping2.Started() &&
         std::chrono::steady_clock::now() < deadline2) {
    ui.PumpOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(async_ping2.Started());
  rpc::ToolDone late_done = async_ping2.TakeDone();

  // Destroying the scene must fail open calls quickly without hanging.
  test.reset();
  while (proc2.IsRunning() && std::chrono::steady_clock::now() < deadline2) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_FALSE(proc2.IsRunning());
  EXPECT_NE(proc2.GetExitCode(), std::optional<int>(0));

  // Calling done after host death is a harmless no-op.
  late_done(ToolResult{true, nlohmann::json{{"pong", true}}, {}});
}

TEST(RpcHostTest, ModalDialogFailsFastWithoutStallingOnUiThread) {
  const Mercury::test::ScopedTempDir config("rpc_cli_modal");
  TestScene test(config.Path());
  // Register a dispatcher that intentionally NEVER runs queued UI callbacks,
  // simulating a UI thread blocked inside a native OS modal dialog.
  RpcHost::SetDispatcherForTest([](std::function<void()>) {});
  struct ResetDispatcher {
    ~ResetDispatcher() { RpcHost::SetDispatcherForTest({}); }
  } reset_guard;

  test.scene.Settings().rpc_enabled = true;
  test.scene.Settings().rpc_ephemeral = true;
  test.scene.Rpc().ApplySettings();
  ASSERT_TRUE(test.scene.Rpc().Running());

  test.scene.Rpc().SetModalDialog("Open Map");
  EXPECT_EQ(test.scene.Rpc().ModalDialog(), "Open Map");

  os::Process proc;
  std::string err;
  ASSERT_TRUE(proc.Start(
      {MERCURY_CLI_PATH, "editor", "call", "get_editor_state", "{}", "--json"},
      {}, &err,
      {"XDG_CONFIG_HOME=" + config.Path().string(),
       "MERCURY_DISABLE_SENTRY=1"}))
      << err;

  std::string combined;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
    for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_FALSE(proc.IsRunning()) << "RPC call stalled while modal flag was set";
  for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
  EXPECT_NE(proc.GetExitCode(), std::optional<int>(0));
  EXPECT_NE(combined.find("editor is showing a modal dialog: Open Map"),
            std::string::npos)
      << combined;

  test.scene.Rpc().SetModalDialog({});
  EXPECT_TRUE(test.scene.Rpc().ModalDialog().empty());
  test.scene.Rpc().Stop();
}

TEST(RpcHostTest, ActivityJournalUndoTaggingAndRevertAgentSession) {
  const Mercury::test::ScopedTempDir config("rpc_cli_activity");
  const Mercury::test::ScopedTempDir proj_dir("rpc_cli_activity_proj");
  TestScene test(config.Path());
  UiQueue ui;

  std::string err;
  const fs::path mproj =
      Templates::CreateProject(proj_dir.Path(), "ActivityGame", false, &err);
  ASSERT_FALSE(mproj.empty()) << err;
  ASSERT_TRUE(test.scene.OpenProject(mproj));

  test.scene.Settings().rpc_enabled = true;
  test.scene.Settings().rpc_ephemeral = true;
  test.scene.Settings().rpc_allow_edits = true;
  test.scene.Settings().rpc_require_client_approval = false;
  test.scene.Rpc().ApplySettings();
  ASSERT_TRUE(test.scene.Rpc().Running());

  const size_t initial_children =
      test.scene.GetMap().GetRoot()->children.size();

  // Two agent edits via CLI with --client test-agent.
  const std::string op1 =
      R"({"operations":[{"op":"create","name":"AgentNodeA"}]})";
  const std::string op2 =
      R"({"operations":[{"op":"create","name":"AgentNodeB"}]})";
  auto r1 = RunCliPumpingUi({"editor", "--client", "test-agent", "call",
                             "apply_scene_operations", op1, "--json"},
                            config.Path(), ui);
  ASSERT_EQ(r1.exit_code, 0) << r1.output;
  auto r2 = RunCliPumpingUi({"editor", "--client", "test-agent", "call",
                             "apply_scene_operations", op2, "--json"},
                            config.Path(), ui);
  ASSERT_EQ(r2.exit_code, 0) << r2.output;

  EXPECT_EQ(test.scene.GetMap().GetRoot()->children.size(),
            initial_children + 2);
  EXPECT_EQ(test.scene.UndoDepth(), 2u);
  EXPECT_EQ(test.scene.LastUndoSource(), "test-agent");
  EXPECT_EQ(test.scene.Activity().AgentEditCount(), 2u);

  // One human edit after the two agent edits.
  ASSERT_NE(test.scene.CreateNode(test.scene.GetMap().GetRoot(), "HumanNode"),
            nullptr);
  EXPECT_EQ(test.scene.UndoDepth(), 3u);
  EXPECT_EQ(test.scene.LastUndoSource(), "human");

  // Journal shows all three edits (two agent + one human).
  const auto entries = test.scene.Activity().Entries();
  ASSERT_EQ(entries.size(), 3u);
  EXPECT_EQ(entries[0].client, "test-agent");
  EXPECT_EQ(entries[0].tool, "apply_scene_operations");
  EXPECT_EQ(entries[0].undo_depth_before, 0u);
  EXPECT_EQ(entries[0].undo_depth_after, 1u);
  EXPECT_EQ(entries[1].client, "test-agent");
  EXPECT_EQ(entries[1].undo_depth_before, 1u);
  EXPECT_EQ(entries[1].undo_depth_after, 2u);
  EXPECT_EQ(entries[2].client, "human");
  EXPECT_EQ(entries[2].tool, "scene_edit");
  EXPECT_EQ(entries[2].undo_depth_before, 2u);
  EXPECT_EQ(entries[2].undo_depth_after, 3u);

  // JSONL file was written under .mercury/agent-activity.jsonl.
  const fs::path log_path = test.scene.Activity().LogPath();
  ASSERT_TRUE(fs::exists(log_path));
  {
    std::ifstream in(log_path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty()) lines.push_back(line);
    }
    ASSERT_EQ(lines.size(), 3u);
    auto j0 = nlohmann::json::parse(lines[0]);
    EXPECT_EQ(j0["client"], "test-agent");
    EXPECT_EQ(j0["tool"], "apply_scene_operations");
    EXPECT_EQ(j0["ok"], true);
  }

  // Revert session refuses while the human edit is on top.
  auto refused = test.scene.RevertAgentSession();
  EXPECT_FALSE(refused.ok);
  EXPECT_NE(refused.error.find("human edit"), std::string::npos)
      << refused.error;
  EXPECT_EQ(test.scene.UndoDepth(), 3u);

  // Undoing the human edit leaves the two agent edits, so revert now succeeds.
  test.scene.Undo();
  EXPECT_EQ(test.scene.UndoDepth(), 2u);
  auto reverted = test.scene.RevertAgentSession();
  EXPECT_TRUE(reverted.ok) << reverted.error;
  EXPECT_EQ(reverted.steps_reverted, 2u);
  EXPECT_EQ(reverted.client, "test-agent");
  EXPECT_EQ(test.scene.UndoDepth(), 0u);
  EXPECT_EQ(test.scene.GetMap().GetRoot()->children.size(), initial_children);

  test.scene.Rpc().Stop();
}

TEST(RpcHostTest, ClientApprovalPromptTimeoutAndScopes) {
  const Mercury::test::ScopedTempDir config("rpc_cli_consent");
  const Mercury::test::ScopedTempDir proj_dir("rpc_cli_consent_proj");
  TestScene test(config.Path());
  UiQueue ui;

  std::string err;
  const fs::path mproj =
      Templates::CreateProject(proj_dir.Path(), "ConsentGame", false, &err);
  ASSERT_FALSE(mproj.empty()) << err;
  ASSERT_TRUE(test.scene.OpenProject(mproj));

  test.scene.Settings().rpc_enabled = true;
  test.scene.Settings().rpc_ephemeral = true;
  test.scene.Settings().rpc_allow_edits = true;
  test.scene.Settings().rpc_require_client_approval = true;
  test.scene.Settings().rpc_approval_timeout_secs = 1;
  test.scene.Rpc().ApplySettings();
  ASSERT_TRUE(test.scene.Rpc().Running());

  // 1. Unknown client parks in pending approvals and times out cleanly.
  {
    os::Process proc;
    ASSERT_TRUE(
        proc.Start({MERCURY_CLI_PATH, "editor", "state", "--json"}, {}, &err,
                   {"XDG_CONFIG_HOME=" + config.Path().string(),
                    "MERCURY_CLIENT=test-agent", "MERCURY_DISABLE_SENTRY=1"}))
        << err;
    std::string combined;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
      ui.PumpOnce();
      test.scene.Consent().Tick();
      for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_FALSE(proc.IsRunning());
    for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
    EXPECT_NE(proc.GetExitCode(), std::optional<int>(0));
    EXPECT_NE(combined.find("waiting for the user to approve test-agent"),
              std::string::npos)
        << combined;
    ASSERT_EQ(test.scene.Consent().PendingApprovals().size(), 1u);
    EXPECT_EQ(test.scene.Consent().PendingApprovals()[0].client, "test-agent");
  }

  // 2. Approve test-agent as Read-only while a call is parked.
  test.scene.Settings().rpc_approval_timeout_secs = 30;
  {
    os::Process proc;
    ASSERT_TRUE(
        proc.Start({MERCURY_CLI_PATH, "editor", "state", "--json"}, {}, &err,
                   {"XDG_CONFIG_HOME=" + config.Path().string(),
                    "MERCURY_CLIENT=test-agent", "MERCURY_DISABLE_SENTRY=1"}))
        << err;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool resolved = false;
    std::string combined;
    while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
      ui.PumpOnce();
      if (!resolved && !test.scene.Consent().PendingApprovals().empty() &&
          test.scene.Consent().PendingApprovals()[0].waiting_calls > 0) {
        test.scene.Settings().SetRpcClientGrant(
            test.scene.GetProject()->GetRoot(), "test-agent",
            RpcClientScope::kReadOnly);
        ASSERT_TRUE(test.scene.Settings().Save());
        test.scene.Consent().ResolveApproval("test-agent",
                                             RpcClientScope::kReadOnly);
        resolved = true;
      }
      for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(resolved);
    ASSERT_FALSE(proc.IsRunning());
    EXPECT_EQ(proc.GetExitCode(), std::optional<int>(0)) << combined;
  }

  // Read-only scope blocks apply_scene_operations with a clear error.
  auto blocked_scene = RunCliPumpingUi(
      {"editor", "--client", "test-agent", "call", "apply_scene_operations",
       R"({"operations":[{"op":"create","name":"Blocked"}]})", "--json"},
      config.Path(), ui);
  EXPECT_NE(blocked_scene.exit_code, 0);
  EXPECT_NE(blocked_scene.output.find("Read-only scope"), std::string::npos)
      << blocked_scene.output;

  // Assets & scripts scope allows asset tools but blocks
  // apply_scene_operations.
  test.scene.Settings().SetRpcClientGrant(test.scene.GetProject()->GetRoot(),
                                          "test-agent",
                                          RpcClientScope::kAssetsAndScripts);
  auto blocked_full = RunCliPumpingUi(
      {"editor", "--client", "test-agent", "call", "apply_scene_operations",
       R"({"operations":[{"op":"create","name":"StillBlocked"}]})", "--json"},
      config.Path(), ui);
  EXPECT_NE(blocked_full.exit_code, 0);
  EXPECT_NE(blocked_full.output.find("Assets & scripts scope"),
            std::string::npos)
      << blocked_full.output;

  // Full scope allows apply_scene_operations, and grants persist across reload.
  test.scene.Settings().SetRpcClientGrant(test.scene.GetProject()->GetRoot(),
                                          "test-agent", RpcClientScope::kFull);
  ASSERT_TRUE(test.scene.Settings().Save());
  EditorSettings reloaded;
  reloaded.Load();
  auto persisted = reloaded.FindRpcClientGrant(
      test.scene.GetProject()->GetRoot(), "test-agent");
  ASSERT_TRUE(persisted.has_value());
  EXPECT_EQ(persisted->scope, RpcClientScope::kFull);

  auto ok_scene = RunCliPumpingUi(
      {"editor", "--client", "test-agent", "call", "apply_scene_operations",
       R"({"operations":[{"op":"create","name":"AllowedNode"}]})", "--json"},
      config.Path(), ui);
  EXPECT_EQ(ok_scene.exit_code, 0) << ok_scene.output;

  test.scene.Rpc().Stop();
}

TEST(RpcHostTest, PlanReviewModeRejectAndAcceptSceneAndAssetEdits) {
  const Mercury::test::ScopedTempDir config("rpc_cli_review");
  const Mercury::test::ScopedTempDir proj_dir("rpc_cli_review_proj");
  TestScene test(config.Path());
  UiQueue ui;

  std::string err;
  const fs::path mproj =
      Templates::CreateProject(proj_dir.Path(), "ReviewGame", false, &err);
  ASSERT_FALSE(mproj.empty()) << err;
  ASSERT_TRUE(test.scene.OpenProject(mproj));

  test.scene.Settings().rpc_enabled = true;
  test.scene.Settings().rpc_ephemeral = true;
  test.scene.Settings().rpc_allow_edits = true;
  test.scene.Settings().rpc_require_client_approval = true;
  test.scene.Settings().rpc_review_edits = true;
  test.scene.Settings().SetRpcClientGrant(test.scene.GetProject()->GetRoot(),
                                          "review-agent",
                                          RpcClientScope::kFull);
  test.scene.Rpc().ApplySettings();
  ASSERT_TRUE(test.scene.Rpc().Running());

  const size_t initial_children =
      test.scene.GetMap().GetRoot()->children.size();
  const std::string op =
      R"({"operations":[{"op":"create","name":"ReviewedBox"}]})";

  auto run_and_decide = [&](const std::vector<std::string>& cli_args,
                            bool accept,
                            const std::string& note) -> CliRunResult {
    os::Process proc;
    std::string start_err;
    std::vector<std::string> full = {MERCURY_CLI_PATH};
    full.insert(full.end(), cli_args.begin(), cli_args.end());
    EXPECT_TRUE(proc.Start(full, {}, &start_err,
                           {"XDG_CONFIG_HOME=" + config.Path().string(),
                            "MERCURY_DISABLE_SENTRY=1"}))
        << start_err;
    std::string combined;
    bool decided = false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
      ui.PumpOnce();
      test.scene.Consent().Tick();
      if (!decided) {
        auto pending = test.scene.Consent().PendingReviews();
        if (!pending.empty()) {
          EXPECT_FALSE(pending[0].diff_json.empty());
          test.scene.Consent().ResolveReview(pending[0].id, accept, note);
          decided = true;
        }
      }
      for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(decided);
    for (const std::string& line : proc.TakeOutput()) combined += line + "\n";
    return {proc.GetExitCode().value_or(-1), combined};
  };

  // 1. Reject leaves the map untouched and returns rejected:true + note.
  auto rejected = run_and_decide({"editor", "--client", "review-agent", "call",
                                  "apply_scene_operations", op, "--json"},
                                 /*accept=*/false, "rename to Crate");
  ASSERT_EQ(rejected.exit_code, 0) << rejected.output;
  auto rej_json = nlohmann::json::parse(rejected.output);
  EXPECT_EQ(rej_json["rejected"], true);
  EXPECT_EQ(rej_json["note"], "rename to Crate");
  EXPECT_EQ(test.scene.GetMap().GetRoot()->children.size(), initial_children);

  // 2. Accept applies the edit and returns the A1 post-state (nodes).
  auto accepted = run_and_decide({"editor", "--client", "review-agent", "call",
                                  "apply_scene_operations", op, "--json"},
                                 /*accept=*/true, "");
  ASSERT_EQ(accepted.exit_code, 0) << accepted.output;
  auto acc_json = nlohmann::json::parse(accepted.output);
  ASSERT_TRUE(acc_json.contains("nodes"));
  EXPECT_EQ(acc_json["nodes"].size(), 1u);
  EXPECT_EQ(acc_json["nodes"][0]["name"], "ReviewedBox");
  EXPECT_EQ(test.scene.GetMap().GetRoot()->children.size(),
            initial_children + 1);

  test.scene.Rpc().Stop();
}
#endif  // !_WIN32
