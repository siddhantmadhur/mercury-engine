// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "debugger/crash_reporter.h"
#include "debugger/profiler.h"
#include "play_session.h"
#include "rpc/tool_registry.h"
#include "rpc/tools/simulation_m6.h"
#include "rpc_tools_fixture.h"
#include "scene/scene.h"

namespace Mercury::rpc::testing {
namespace {

using nlohmann::json;

class FakeM6RenderHost : public RenderHost {
 public:
  bool RenderScenePixelsNow(std::vector<uint8_t>* rgba, int* width, int* height,
                            std::string* /*why*/) override {
    *width = 16;
    *height = 16;
    rgba->assign(16 * 16 * 4, 128);
    scene_captures++;
    return true;
  }

  bool BakeLightProbesNow(int override_bounces, int override_capture_size,
                          LightProbeBakeResult* out,
                          std::string* /*why*/) override {
    bake_calls++;
    if (out) {
      out->baked = true;
      out->capture_count = static_cast<uint32_t>(bake_calls);
      out->bounces = override_bounces > 0 ? override_bounces : 2;
      out->capture_size =
          override_capture_size > 0 ? override_capture_size : 256;
      out->center = glm::vec3(1.0f, 2.0f, 3.0f);
      out->elapsed_ms = 4.5;
    }
    return true;
  }

  RenderStats GetRenderStats() const override {
    RenderStats s;
    s.draw_calls = 42;
    s.proxies = 12;
    s.meshes = 8;
    s.textures = 6;
    s.ui_renderables = 3;
    s.probe_captures = static_cast<uint32_t>(bake_calls);
    s.has_probe = bake_calls > 0;
    return s;
  }

  int bake_calls = 0;
  int scene_captures = 0;
};

TEST(RpcToolsM6Test, BakeLightProbesWithBeforeAfterCaptures) {
  RpcToolFixture fx;
  FakeM6RenderHost host;
  fx.Scene().SetRenderHost(&host);

  auto res = fx.CallTool(
      "bake_light_probes",
      {{"bounces", 3}, {"capture_size", 128}, {"capture_before_after", true}});
  ASSERT_TRUE(res.ok) << res.result.dump();
  EXPECT_TRUE(res.result["baked"].get<bool>());
  EXPECT_EQ(res.result["bounces"], 3);
  EXPECT_EQ(res.result["capture_size"], 128);
  EXPECT_EQ(res.result["capture_count"], 1);
  EXPECT_TRUE(res.result["before_captured"].get<bool>());
  EXPECT_TRUE(res.result["after_captured"].get<bool>());
  EXPECT_EQ(host.bake_calls, 1);
  EXPECT_EQ(host.scene_captures, 2);
  ASSERT_EQ(res.images.size(), 2u);
  EXPECT_EQ(res.images[0].label, "before_bake.png");
  EXPECT_EQ(res.images[1].label, "after_bake.png");
}

TEST(RpcToolsM6Test, CaptureEditorPanelListAndCaptureViaHooks) {
  RpcToolFixture fx;
  fx.Scene().SetPanelCaptureHooks(
      []() {
        return std::vector<EditorScene::PanelInfo>{
            {"editor", "Mercury Editor", true, 1280, 720},
            {"flamegraph", "Flamegraph", true, 640, 240},
        };
      },
      [](std::string_view id) -> EditorScene::PanelCaptureResult {
        if (id == "flamegraph") {
          return {true,
                  640,
                  240,
                  {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A},
                  ""};
        }
        return {false, 0, 0, {}, "unknown panel"};
      });

  auto listed = fx.CallTool("capture_editor_panel", {{"panel", "list"}});
  ASSERT_TRUE(listed.ok) << listed.result.dump();
  EXPECT_TRUE(listed.result["ui_attached"].get<bool>());
  ASSERT_EQ(listed.result["panels"].size(), 2u);

  auto cap = fx.CallTool("capture_editor_panel", {{"panel", "flamegraph"}});
  ASSERT_TRUE(cap.ok) << cap.result.dump();
  EXPECT_EQ(cap.result["width"], 640);
  EXPECT_EQ(cap.result["height"], 240);
  ASSERT_EQ(cap.images.size(), 1u);
  EXPECT_EQ(cap.images[0].label, "panel_flamegraph.png");

  auto missing = fx.CallTool("capture_editor_panel", {{"panel", "nope"}});
  EXPECT_FALSE(missing.ok);
}

TEST(RpcToolsM6Test, EditorFlamegraphRecordsNestedSpansAndHotspots) {
  RpcToolFixture fx;
  FakeM6RenderHost host;
  fx.Scene().SetRenderHost(&host);

  Profiler::ClearHistory();
  Profiler::SetRecording(true);

  for (int i = 0; i < 3; ++i) {
    Profiler::BeginFrame();
    {
      MERCURY_PROFILE_SCOPE_CAT("EditorTick", "editor");
      {
        MERCURY_PROFILE_SCOPE_CAT("SlowPhase", "render");
        std::this_thread::sleep_for(std::chrono::milliseconds(i == 1 ? 3 : 1));
      }
      {
        MERCURY_PROFILE_SCOPE_CAT("FastPhase", "ui");
      }
    }
    Profiler::EndFrame();
  }

  auto res = fx.CallTool("get_editor_flamegraph",
                         {{"action", "frame"}, {"frame", "slowest"}});
  ASSERT_TRUE(res.ok) << res.result.dump();
  EXPECT_GE(res.result["frame_count"].get<int>(), 3);
  EXPECT_TRUE(res.result["recording"].get<bool>());
  EXPECT_EQ(res.result["render_stats"]["draw_calls"], 42);
  ASSERT_TRUE(res.result.contains("selected_frame"));
  ASSERT_FALSE(res.result["selected_frame"]["flamegraph"].empty());
  const auto& root = res.result["selected_frame"]["flamegraph"][0];
  EXPECT_EQ(root["name"], "EditorTick");
  ASSERT_EQ(root["children"].size(), 2u);
  EXPECT_EQ(root["children"][0]["name"], "SlowPhase");
  EXPECT_EQ(root["children"][1]["name"], "FastPhase");

  // Pause & resume work cleanly.
  auto paused = fx.CallTool("get_editor_flamegraph", {{"action", "pause"}});
  ASSERT_TRUE(paused.ok);
  EXPECT_FALSE(paused.result["recording"].get<bool>());
  auto resumed = fx.CallTool("get_editor_flamegraph", {{"action", "resume"}});
  ASSERT_TRUE(resumed.ok);
  EXPECT_TRUE(resumed.result["recording"].get<bool>());
}

TEST(RpcToolsM6Test, TestGameplayAndProfileSimulationEndToEnd) {
  const auto player = PlaySession::PlayerPath();
  if (player.empty() || !std::filesystem::exists(player)) {
    GTEST_SKIP() << "mercury_player not built";
  }

  RpcToolFixture fx("pong");
  fx.SetPump([] { Mercury::rpc::TickSimulationJobs(); });

  // C++ project without explicit trust must be refused.
  auto untrusted = fx.CallTool("test_gameplay", {{"frames", 5}});
  EXPECT_FALSE(untrusted.ok);

  // Switch the temp copy to pure-player mode (no build.target) so we test
  // headless mercury_player execution, assertions, and profiling directly.
  auto clear_target = fx.CallTool(
      "manage_maps_and_settings",
      {{"action", "update_settings"}, {"settings", {{"build.target", ""}}}});
  ASSERT_TRUE(clear_target.ok) << clear_target.result.dump();

  auto tg =
      fx.CallTool("test_gameplay", {{"frames", 15},
                                    {"validate", true},
                                    {"assertions",
                                     {{{"node", "Ball"}, {"op", "exists"}},
                                      {{"node", "Ball"},
                                       {"component", "Transform"},
                                       {"field", "position"},
                                       {"op", "exists"}}}}});
  ASSERT_TRUE(tg.ok) << tg.result.dump();
  EXPECT_TRUE(tg.result["passed"].get<bool>()) << tg.result.dump();
  EXPECT_EQ(tg.result["total_assertions"], 2);
  EXPECT_EQ(tg.result["failed_assertions"], 0);

  auto prof =
      fx.CallTool("profile_simulation_frame",
                  {{"warmup_frames", 2}, {"frames", 8}, {"fixed_dt", true}});
  ASSERT_TRUE(prof.ok) << prof.result.dump();
  EXPECT_EQ(prof.result["frames"], 8);
  EXPECT_GT(prof.result["avg_ms"].get<double>(), 0.0);
  EXPECT_TRUE(prof.result["cpu_scopes"].contains("update"));
  EXPECT_TRUE(prof.result["cpu_scopes"].contains("render"));
  EXPECT_TRUE(prof.result["counters"].contains("entities"));
}

TEST(RpcToolsM6Test, CrashReporterWritesListsMarksReadAndClearsViaRpc) {
  RpcToolFixture fx;
  CrashReporter::ClearReports();
  CrashReporter::SetContext("CrashTestProj", "res://maps/main.mmap");
  CrashReporter::RecordBreadcrumb("Opened test scene");

  fs::path report_path;
  {
    Profiler::BeginFrame();
    MERCURY_PROFILE_SCOPE_CAT("TestCrashScope", "editor");
    report_path =
        CrashReporter::WriteReport("test_signal", "synthetic crash detail");
    Profiler::EndFrame();
  }
  ASSERT_TRUE(std::filesystem::exists(report_path));
  EXPECT_TRUE(CrashReporter::HasUnreadReports());

  auto listed = fx.CallTool("get_crash_reports", {{"action", "list"}});
  ASSERT_TRUE(listed.ok) << listed.result.dump();
  ASSERT_GE(listed.result["count"].get<int>(), 1);
  EXPECT_TRUE(listed.result["has_unread"].get<bool>());
  const std::string body =
      listed.result["reports"][0]["report"].get<std::string>();
  EXPECT_NE(body.find("CrashTestProj"), std::string::npos);
  EXPECT_NE(body.find("TestCrashScope"), std::string::npos);
  EXPECT_NE(body.find("Opened test scene"), std::string::npos);

  auto marked = fx.CallTool("get_crash_reports", {{"action", "mark_read"}});
  ASSERT_TRUE(marked.ok);
  EXPECT_FALSE(CrashReporter::HasUnreadReports());

  auto cleared = fx.CallTool("get_crash_reports", {{"action", "clear"}});
  ASSERT_TRUE(cleared.ok);
  EXPECT_TRUE(CrashReporter::ListReports().empty());
}

TEST(RpcToolsM6Test,
     BuildIdeEnvironmentIncludesSdkHeadersAndFlamegraphSetting) {
  RpcToolFixture fx;
  const auto env = fx.Scene().BuildIdeEnvironment();
  bool has_include = false;
  bool has_sdk = false;
  for (const auto& entry : env) {
    if (entry.starts_with("INCLUDE=")) has_include = true;
    if (entry.starts_with("MERCURY_SDK=")) has_sdk = true;
  }
  EXPECT_TRUE(has_sdk);
  EXPECT_TRUE(has_include);

  // show_flamegraph persists cleanly in EditorSettings.
  fx.Scene().Settings().show_flamegraph = true;
  fx.Scene().Settings().Save();
  EditorSettings reloaded;
  reloaded.Load();
  EXPECT_TRUE(reloaded.show_flamegraph);
}

TEST(RpcToolsM6Test, AssertionEvaluatorMatchesSharedGoldenFixture) {
  const fs::path fixture_path = fs::path(MERCURY_SOURCE_DIR) / "tests" /
                                "fixtures" / "gametest_eval_golden.json";
  std::ifstream in(fixture_path);
  ASSERT_TRUE(in.good()) << "missing " << fixture_path;
  const nlohmann::json fixture = nlohmann::json::parse(in);
  const std::string dumps_str = fixture["dumps"].dump();
  for (const auto& tc : fixture["cases"]) {
    const std::string raw = Mercury::rpc::EvaluateGameplayAssertionJsonForTest(
        tc["spec"].dump(), dumps_str);
    const nlohmann::json got = nlohmann::json::parse(raw);
    EXPECT_EQ(got["passed"].get<bool>(), tc["want_passed"].get<bool>())
        << "case " << tc["name"].get<std::string>() << ": " << got.dump();
  }
}

}  // namespace
}  // namespace Mercury::rpc::testing
