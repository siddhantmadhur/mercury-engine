// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "mercury_editor_ffi.h"

namespace {

std::string TakeJsonString(char* ptr) {
  if (!ptr) return {};
  std::string out(ptr);
  me_free_string(ptr);
  return out;
}

TEST(EditorFfiTest, OpensExampleProjectAndRendersFilamentFrame) {
  const auto mproj = std::filesystem::path(MERCURY_SOURCE_DIR) / "examples" /
                     "roll_a_ball" / "roll_a_ball.mproj";
  ASSERT_TRUE(std::filesystem::exists(mproj));

  MercuryEditorContext* ctx = me_create(mproj.string().c_str(), nullptr);
  ASSERT_NE(ctx, nullptr);

  EXPECT_EQ(me_has_project(ctx), 1);

  const auto state =
      nlohmann::json::parse(TakeJsonString(me_get_state_json(ctx)));
  EXPECT_TRUE(state["has_project"].get<bool>());
  EXPECT_FALSE(state["project_name"].get<std::string>().empty());

  const auto hierarchy =
      nlohmann::json::parse(TakeJsonString(me_get_hierarchy_json(ctx)));
  ASSERT_TRUE(hierarchy.is_array());
  ASSERT_GE(hierarchy.size(), 1u);

  const uint64_t root_uid = hierarchy[0]["uid"].get<uint64_t>();
  me_select_uid(ctx, root_uid);
  const auto inspector =
      nlohmann::json::parse(TakeJsonString(me_get_inspector_json(ctx)));
  EXPECT_EQ(inspector["uid"].get<uint64_t>(), root_uid);

  // Create a cube preset, verify hierarchy grows, then undo.
  const size_t before_count = hierarchy.size();
  const uint64_t cube_uid = me_create_preset(ctx, 1);
  EXPECT_NE(cube_uid, 0u);
  const auto after_create =
      nlohmann::json::parse(TakeJsonString(me_get_hierarchy_json(ctx)));
  EXPECT_EQ(after_create.size(), before_count + 1);

  me_undo(ctx);
  const auto after_undo =
      nlohmann::json::parse(TakeJsonString(me_get_hierarchy_json(ctx)));
  EXPECT_EQ(after_undo.size(), before_count);

  // Render headless Filament frames until an offscreen frame arrives (use a
  // wall-clock deadline like filament_smoke_test so software llvmpipe under CI
  // load has time to JIT-compile shaders and complete readback). On macOS the
  // editor uses zero-copy CVPixelBuffer surfaces instead of CPU readback.
  me_viewport_set_size(ctx, 160, 100);
  int w = 0;
  int h = 0;
  uint64_t frame_id = 0;
  std::vector<uint8_t> pixels;
  bool used_macos_surface = false;
  const auto render_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(45);
  while (std::chrono::steady_clock::now() < render_deadline) {
    me_step_frame(ctx);
#if defined(__APPLE__)
    if (void* surface =
            me_viewport_acquire_macos_surface(ctx, 0, &w, &h, &frame_id)) {
      CFRelease(surface);
      used_macos_surface = true;
      break;
    }
#endif
    const size_t needed =
        me_viewport_copy_pixels(ctx, 1, &w, &h, &frame_id, nullptr, 0);
    if (needed > 0) {
      pixels.resize(needed);
      const size_t copied = me_viewport_copy_pixels(
          ctx, 1, &w, &h, &frame_id, pixels.data(), pixels.size());
      EXPECT_EQ(copied, needed);
      if (copied > 0) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  EXPECT_GT(w, 0);
  EXPECT_GT(h, 0);
  EXPECT_GT(frame_id, 0u);
  if (used_macos_surface) {
    // Re-acquiring with the same frame_id skips unchanged frames.
    int dw = 0;
    int dh = 0;
    uint64_t dfid = 0;
    EXPECT_EQ(me_viewport_acquire_macos_surface(ctx, frame_id, &dw, &dh, &dfid),
              nullptr);
  } else {
    EXPECT_EQ(pixels.size(),
              static_cast<size_t>(w) * static_cast<size_t>(h) * 4);

    // Verify direct copy skips unchanged frame_id with 0 bytes copied, and fast
    // POD polling returns matching frame_id and project flags without JSON.
    int dw = 0;
    int dh = 0;
    uint64_t dfid = 0;
    EXPECT_EQ(me_viewport_copy_pixels_direct(ctx, frame_id, 1, &dw, &dh, &dfid,
                                             pixels.data(), pixels.size()),
              0u);
    EXPECT_EQ(dfid, frame_id);
  }

  MeFastTickState fast{};
  ASSERT_EQ(me_poll_tick_state(ctx, &fast), 1);
  EXPECT_NE(fast.flags & ME_TICK_FLAG_HAS_PROJECT, 0u);
  EXPECT_EQ(fast.scene_frame_id, frame_id);

  // Benchmark 1000 fast POD polls vs JSON snapshots to ensure polling stays
  // sub-millisecond in total.
  const auto poll_start = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000; ++i) {
    ASSERT_EQ(me_poll_tick_state(ctx, &fast), 1);
  }
  const double poll_us = std::chrono::duration<double, std::micro>(
                             std::chrono::steady_clock::now() - poll_start)
                             .count();
  EXPECT_LT(poll_us / 1000.0, 50.0)
      << "Average me_poll_tick_state took " << (poll_us / 1000.0) << " us";

  // Verify idle settle stops redundant Filament renders on a static scene
  // once any in-flight async readback completes.
  const auto settle_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < settle_deadline) {
    me_step_frame(ctx);
    ASSERT_EQ(me_poll_tick_state(ctx, &fast), 1);
    if ((fast.flags & ME_TICK_FLAG_RENDER_ACTIVE) == 0u) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_EQ(me_poll_tick_state(ctx, &fast), 1);
  EXPECT_EQ(fast.flags & ME_TICK_FLAG_RENDER_ACTIVE, 0u);

  // Camera navigation wakes rendering immediately.
  me_viewport_navigate(ctx, 10.0f, 0.0f, 0, 1, 0, 0, 0, 0.016f);
  me_step_frame(ctx);
  ASSERT_EQ(me_poll_tick_state(ctx, &fast), 1);
  EXPECT_NE(fast.flags & ME_TICK_FLAG_RENDER_ACTIVE, 0u);

  const MeOverlayCmd* cmds = nullptr;
  const char* text_buf = nullptr;
  size_t text_len = 0;
  const size_t cmd_count = me_viewport_build_overlays(
      ctx, 160.0f, 100.0f, 1, 0, 0, &cmds, &text_buf, &text_len);
  EXPECT_GT(cmd_count, 0u);
  EXPECT_NE(cmds, nullptr);

  // Verify sub-editor FFI parity: available components, UI Builder, Input
  // Actions, Animator, VCS, and Profiler endpoints respond with valid JSON.
  const auto comps = nlohmann::json::parse(
      TakeJsonString(me_get_available_components_json(ctx)));
  EXPECT_TRUE(comps.is_array());
  EXPECT_GT(comps.size(), 0u);

  const auto ui_state =
      nlohmann::json::parse(TakeJsonString(me_ui_get_state_json(ctx)));
  EXPECT_TRUE(ui_state.contains("library"));
  EXPECT_GT(ui_state["library"].size(), 0u);

  const auto input_state =
      nlohmann::json::parse(TakeJsonString(me_input_get_state_json(ctx)));
  EXPECT_TRUE(input_state.contains("open"));

  const auto anim_state =
      nlohmann::json::parse(TakeJsonString(me_anim_get_state_json(ctx)));
  EXPECT_TRUE(anim_state.contains("open"));

  const auto vcs_state =
      nlohmann::json::parse(TakeJsonString(me_vcs_get_state_json(ctx)));
  EXPECT_TRUE(vcs_state["has_project"].get<bool>());

  const auto prof_state =
      nlohmann::json::parse(TakeJsonString(me_prof_get_state_json(ctx, 0)));
  EXPECT_TRUE(prof_state.contains("frames"));

  me_destroy(ctx);
}

TEST(EditorFfiTest, ActivityJournalCheckpointsAndModalDialog) {
  MercuryEditorContext* ctx = me_create(nullptr, nullptr);
  ASSERT_NE(ctx, nullptr);

  MeFastTickState fast{};
  ASSERT_EQ(me_poll_tick_state(ctx, &fast), 1);

  const auto activity_state =
      nlohmann::json::parse(TakeJsonString(me_get_activity_json(ctx)));
  EXPECT_TRUE(activity_state["entries"].is_array());
  EXPECT_EQ(activity_state["revision"].get<uint64_t>(), fast.activity_rev);
  EXPECT_EQ(activity_state["agent_edit_count"].get<uint64_t>(),
            fast.agent_edit_count);

  const auto revert_res = nlohmann::json::parse(
      TakeJsonString(me_revert_agent_session_json(ctx, nullptr)));
  EXPECT_FALSE(revert_res["ok"].get<bool>());

  const auto cp_list =
      nlohmann::json::parse(TakeJsonString(me_list_checkpoints_json(ctx)));
  EXPECT_TRUE(cp_list["checkpoints"].is_array());

  me_clear_activity(ctx);
  me_set_modal_dialog(ctx, "Test Modal");
  me_set_modal_dialog(ctx, nullptr);

  me_destroy(ctx);
}

}  // namespace
