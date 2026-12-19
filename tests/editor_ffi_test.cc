// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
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

TEST(EditorFfiTest, OpensExampleProjectAndRendersAFrame) {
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

  // Render headless frames until an offscreen frame arrives (use a
  // wall-clock deadline like renderer_smoke_test so software llvmpipe under CI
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

  // Verify idle settle stops redundant renders on a static scene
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

TEST(EditorFfiTest, FileExplorerMetadataAndAssetPreviews) {
  namespace fs = std::filesystem;
  const auto tmp_root =
      fs::temp_directory_path() /
      ("mercury_ffi_preview_test_" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code ec;
  fs::create_directories(tmp_root, ec);
  ASSERT_FALSE(ec);

  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code e;
      fs::remove_all(dir, e);
    }
  } cleanup{tmp_root};

  MercuryEditorContext* ctx = me_create(nullptr, nullptr);
  ASSERT_NE(ctx, nullptr);

  const auto create_res = nlohmann::json::parse(TakeJsonString(
      me_create_project_json(ctx, tmp_root.string().c_str(), "PreviewApp", 1)));
  ASSERT_TRUE(create_res["ok"].get<bool>()) << create_res.dump();
  ASSERT_EQ(me_has_project(ctx), 1);

  const fs::path proj_root = tmp_root / "PreviewApp";
  const fs::path content_dir = proj_root / "Content";
  fs::create_directories(content_dir, ec);

  // Copy a real PNG image from repo assets into the temp project.
  const fs::path src_png = fs::path(MERCURY_SOURCE_DIR) / "assets" / "icon.png";
  ASSERT_TRUE(fs::exists(src_png));
  const fs::path dst_png = content_dir / "test_icon.png";
  fs::copy_file(src_png, dst_png, fs::copy_options::overwrite_existing, ec);
  ASSERT_FALSE(ec);

  // Write a valid 3D OBJ unit cube into the temp project.
  const fs::path dst_obj = content_dir / "cube.obj";
  {
    std::ofstream out(dst_obj);
    ASSERT_TRUE(out.is_open());
    out << "o Cube\n"
        << "v -1.0 -1.0  1.0\n"
        << "v  1.0 -1.0  1.0\n"
        << "v  1.0  1.0  1.0\n"
        << "v -1.0  1.0  1.0\n"
        << "v -1.0 -1.0 -1.0\n"
        << "v  1.0 -1.0 -1.0\n"
        << "v  1.0  1.0 -1.0\n"
        << "v -1.0  1.0 -1.0\n"
        << "f 1 2 3\n"
        << "f 1 3 4\n"
        << "f 2 6 7\n"
        << "f 2 7 3\n"
        << "f 6 5 8\n"
        << "f 6 8 7\n"
        << "f 5 1 4\n"
        << "f 5 4 8\n"
        << "f 4 3 7\n"
        << "f 4 7 8\n"
        << "f 5 6 2\n"
        << "f 5 2 1\n";
  }

  // Write a small text/C++ source file.
  const fs::path dst_cpp = content_dir / "sample.cc";
  {
    std::ofstream out(dst_cpp);
    ASSERT_TRUE(out.is_open());
    out << "// sample\nint answer() {\n  return 42;\n}\n";
  }

  // Create a Material .masset.
  me_create_asset(ctx, "Content", "Material");

  // 1) Folder metadata
  me_select_asset(ctx, "res://Content");
  {
    const auto info =
        nlohmann::json::parse(TakeJsonString(me_get_asset_inspector_json(ctx)));
    ASSERT_TRUE(info.is_object());
    EXPECT_TRUE(info["is_dir"].get<bool>());
    EXPECT_EQ(info["kind"].get<std::string>(), "folder");
    EXPECT_EQ(info["type"].get<std::string>(), "Folder");
    EXPECT_GE(info["dir_file_count"].get<int>(), 3);
    EXPECT_FALSE(info["has_preview"].get<bool>());
    EXPECT_FALSE(info["modified"].get<std::string>().empty());
  }

  auto wait_for_preview_ready = [&]() -> nlohmann::json {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
      auto info = nlohmann::json::parse(
          TakeJsonString(me_get_asset_inspector_json(ctx)));
      if (info.is_object() && !info.value("preview_loading", false)) {
        return info;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return nlohmann::json::parse(
        TakeJsonString(me_get_asset_inspector_json(ctx)));
  };

  // 2) Image metadata + 2D preview pixels
  me_select_asset(ctx, "res://Content/test_icon.png");
  {
    const auto info =
        nlohmann::json::parse(TakeJsonString(me_get_asset_inspector_json(ctx)));
    ASSERT_TRUE(info.is_object());
    EXPECT_EQ(info["kind"].get<std::string>(), "image");
    EXPECT_EQ(info["image_format"].get<std::string>(), "PNG");
    EXPECT_GT(info["image_width"].get<int>(), 0);
    EXPECT_GT(info["image_height"].get<int>(), 0);
    EXPECT_GE(info["image_channels"].get<int>(), 3);
    EXPECT_TRUE(info["has_preview"].get<bool>());
    EXPECT_FALSE(info["preview_is_3d"].get<bool>());

    int pw = 0;
    int ph = 0;
    const size_t needed = me_asset_preview_copy_pixels(
        ctx, "res://Content/test_icon.png", 128, 128, 0.0f, 0.0f, 1.0f, 1, &pw,
        &ph, nullptr, 0);
    ASSERT_GT(needed, 0u);
    EXPECT_GT(pw, 0);
    EXPECT_LE(pw, 128);
    EXPECT_GT(ph, 0);
    EXPECT_LE(ph, 128);
    std::vector<uint8_t> pixels(needed);
    const size_t copied = me_asset_preview_copy_pixels(
        ctx, "res://Content/test_icon.png", 128, 128, 0.0f, 0.0f, 1.0f, 1, &pw,
        &ph, pixels.data(), pixels.size());
    EXPECT_EQ(copied, needed);
    EXPECT_EQ(copied, static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4u);
  }

  // 3) 3D model metadata + fast basic C++ 3D render preview (including orbit &
  // zoom)
  me_select_asset(ctx, "res://Content/cube.obj");
  {
    const auto info = wait_for_preview_ready();
    ASSERT_TRUE(info.is_object());
    EXPECT_FALSE(info.value("preview_loading", true));
    EXPECT_EQ(info["kind"].get<std::string>(), "model");
    EXPECT_EQ(info["type"].get<std::string>(), "OBJ Model");
    EXPECT_GE(info["model_meshes"].get<int>(), 1);
    EXPECT_GE(info["model_vertices"].get<uint64_t>(), 8u);
    EXPECT_EQ(info["model_triangles"].get<uint64_t>(), 12u);
    EXPECT_EQ(info["model_preview_triangles"].get<uint64_t>(), 12u);
    EXPECT_FALSE(info["model_simplified"].get<bool>());
    EXPECT_TRUE(info["has_preview"].get<bool>());
    EXPECT_TRUE(info["preview_is_3d"].get<bool>());

    int pw = 0;
    int ph = 0;
    const size_t needed = me_asset_preview_copy_pixels(
        ctx, "res://Content/cube.obj", 192, 144, 35.0f, 22.0f, 1.0f, 1, &pw,
        &ph, nullptr, 0);
    ASSERT_GT(needed, 0u);
    EXPECT_EQ(pw, 192);
    EXPECT_EQ(ph, 144);
    std::vector<uint8_t> pixels(needed);
    const size_t copied = me_asset_preview_copy_pixels(
        ctx, "res://Content/cube.obj", 192, 144, 35.0f, 22.0f, 1.0f, 1, &pw,
        &ph, pixels.data(), pixels.size());
    EXPECT_EQ(copied, needed);

    // Ensure the 3D render is not a flat solid color (model pixels differ from
    // background corner pixels).
    bool has_variation = false;
    const uint8_t b0 = pixels[0];
    const uint8_t g0 = pixels[1];
    const uint8_t r0 = pixels[2];
    for (size_t i = 0; i < pixels.size(); i += 4) {
      if (std::abs(int(pixels[i + 0]) - int(b0)) > 8 ||
          std::abs(int(pixels[i + 1]) - int(g0)) > 8 ||
          std::abs(int(pixels[i + 2]) - int(r0)) > 8) {
        has_variation = true;
        break;
      }
    }
    EXPECT_TRUE(has_variation) << "3D model preview rendered as uniform color";

    // Orbit angle + zoom change renders cleanly and differs from initial angle.
    int rw = 0;
    int rh = 0;
    std::vector<uint8_t> orb_pixels(needed);
    const size_t orb_bytes = me_asset_preview_copy_pixels(
        ctx, "res://Content/cube.obj", 192, 144, 125.0f, 30.0f, 1.4f, 1, &rw,
        &rh, orb_pixels.data(), orb_pixels.size());
    EXPECT_EQ(orb_bytes, needed);
    EXPECT_EQ(rw, 192);
    EXPECT_EQ(rh, 144);
    EXPECT_NE(orb_pixels, pixels);
  }

  // 4) High-poly 3D model decimation cap (>50,000 tris -> <=16,000 tris) &
  // orbit speed
  const fs::path highpoly_obj = content_dir / "highpoly_grid.obj";
  {
    std::ofstream out(highpoly_obj);
    ASSERT_TRUE(out.is_open());
    constexpr int kGrid = 160;  // 160 * 160 * 2 = 51,200 triangles
    out << "o HighPolyGrid\n";
    for (int z = 0; z <= kGrid; ++z) {
      for (int x = 0; x <= kGrid; ++x) {
        const float fx = (static_cast<float>(x) / kGrid - 0.5f) * 2.0f;
        const float fz = (static_cast<float>(z) / kGrid - 0.5f) * 2.0f;
        const float fy = 0.25f * std::sin(fx * 5.0f) * std::cos(fz * 5.0f);
        out << "v " << fx << " " << fy << " " << fz << "\n";
      }
    }
    const int stride = kGrid + 1;
    for (int z = 0; z < kGrid; ++z) {
      for (int x = 0; x < kGrid; ++x) {
        const int i0 = z * stride + x + 1;
        const int i1 = i0 + 1;
        const int i2 = i0 + stride;
        const int i3 = i2 + 1;
        out << "f " << i0 << " " << i2 << " " << i1 << "\n";
        out << "f " << i1 << " " << i2 << " " << i3 << "\n";
      }
    }
  }
  me_select_asset(ctx, "res://Content/highpoly_grid.obj");
  {
    const auto info = wait_for_preview_ready();
    ASSERT_TRUE(info.is_object());
    EXPECT_FALSE(info.value("preview_loading", true));
    EXPECT_GE(info["model_triangles"].get<uint64_t>(), 50000u);
    EXPECT_TRUE(info["model_simplified"].get<bool>());
    EXPECT_GT(info["model_preview_triangles"].get<uint64_t>(), 0u);
    EXPECT_LE(info["model_preview_triangles"].get<uint64_t>(), 16000u);

    std::vector<uint8_t> pixels(320 * 220 * 4);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
      int pw = 0;
      int ph = 0;
      const size_t copied = me_asset_preview_copy_pixels(
          ctx, "res://Content/highpoly_grid.obj", 320, 220,
          static_cast<float>(i * 18), 22.0f, 1.0f, 1, &pw, &ph, pixels.data(),
          pixels.size());
      ASSERT_EQ(copied, pixels.size());
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    EXPECT_LT(elapsed_ms, 500)
        << "20 high-poly preview orbit frames took too long: " << elapsed_ms
        << " ms";

    bool has_variation = false;
    const uint8_t b0 = pixels[0], g0 = pixels[1], r0 = pixels[2];
    for (size_t i = 0; i < pixels.size(); i += 4) {
      if (std::abs(int(pixels[i + 0]) - int(b0)) > 8 ||
          std::abs(int(pixels[i + 1]) - int(g0)) > 8 ||
          std::abs(int(pixels[i + 2]) - int(r0)) > 8) {
        has_variation = true;
        break;
      }
    }
    EXPECT_TRUE(has_variation);
  }

  // 5) Material .masset metadata + 3D sphere preview
  {
    const auto entries = nlohmann::json::parse(
        TakeJsonString(me_list_project_dir_json(ctx, "Content")));
    std::string mat_res;
    for (const auto& e : entries) {
      if (e["ext"].get<std::string>() == ".masset") {
        mat_res = e["res_path"].get<std::string>();
        break;
      }
    }
    ASSERT_FALSE(mat_res.empty());
    me_select_asset(ctx, mat_res.c_str());
    const auto info = wait_for_preview_ready();
    ASSERT_TRUE(info.is_object());
    EXPECT_FALSE(info.value("preview_loading", true));
    EXPECT_EQ(info["kind"].get<std::string>(), "material");
    EXPECT_EQ(info["type"].get<std::string>(), "Material");
    EXPECT_TRUE(info["has_preview"].get<bool>());
    EXPECT_TRUE(info["preview_is_3d"].get<bool>());
    EXPECT_TRUE(info["properties"].is_array());
    EXPECT_GT(info["properties"].size(), 0u);

    int mw = 0;
    int mh = 0;
    const size_t needed =
        me_asset_preview_copy_pixels(ctx, mat_res.c_str(), 128, 128, 35.0f,
                                     22.0f, 1.0f, 1, &mw, &mh, nullptr, 0);
    ASSERT_GT(needed, 0u);
    EXPECT_EQ(mw, 128);
    EXPECT_EQ(mh, 128);
  }

  // 6) Script/text file metadata + deletion clears selection
  me_select_asset(ctx, "res://Content/sample.cc");
  {
    const auto info =
        nlohmann::json::parse(TakeJsonString(me_get_asset_inspector_json(ctx)));
    ASSERT_TRUE(info.is_object());
    EXPECT_EQ(info["kind"].get<std::string>(), "script");
    EXPECT_EQ(info["type"].get<std::string>(), "C++ Source");
    EXPECT_EQ(info["line_count"].get<int>(), 4);
    EXPECT_GT(info["size_bytes"].get<uint64_t>(), 0u);
    EXPECT_FALSE(info["has_preview"].get<bool>());
  }

  EXPECT_EQ(me_delete_project_path(ctx, "Content/sample.cc"), 1);
  {
    const auto info =
        nlohmann::json::parse(TakeJsonString(me_get_asset_inspector_json(ctx)));
    EXPECT_TRUE(info.is_null());
  }

  me_destroy(ctx);
}

TEST(EditorFfiTest, UiBuilderRendersVisibleElementsWithoutStepping3DScene) {
  namespace fs = std::filesystem;
  const auto tmp_root =
      fs::temp_directory_path() /
      ("mercury_ffi_uibuilder_test_" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code ec;
  fs::create_directories(tmp_root, ec);
  ASSERT_FALSE(ec);

  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code e;
      fs::remove_all(dir, e);
    }
  } cleanup{tmp_root};

  MercuryEditorContext* ctx = me_create(nullptr, nullptr);
  ASSERT_NE(ctx, nullptr);

  const auto create_res = nlohmann::json::parse(TakeJsonString(
      me_create_project_json(ctx, tmp_root.string().c_str(), "UiApp", 1)));
  ASSERT_TRUE(create_res["ok"].get<bool>()) << create_res.dump();

  const fs::path ui_dir = tmp_root / "UiApp" / "Content" / "ui";
  fs::create_directories(ui_dir, ec);
  ASSERT_FALSE(ec);

  const fs::path uxml_path = ui_dir / "test_menu.uxml";
  {
    std::ofstream out(uxml_path);
    ASSERT_TRUE(out.is_open());
    out << "<UXML>\n"
        << "  <VisualElement name=\"root\" style=\"width: 100%; height: 100%; "
           "align-items: center; justify-content: center;\">\n"
        << "    <VisualElement name=\"card\" style=\"width: 360px; height: "
           "180px; background-color: #3a7afe; border-radius: 12px; "
           "align-items: center; justify-content: center;\">\n"
        << "      <Button name=\"play-btn\" text=\"PLAY\" style=\"width: "
           "160px; height: 48px; background-color: #f59e0b; color: #ffffff;\" "
           "/>\n"
        << "    </VisualElement>\n"
        << "  </VisualElement>\n"
        << "</UXML>\n";
  }

  // Let initial scene settle first.
  MeFastTickState fast{};
  for (int i = 0; i < 6; ++i) {
    me_step_frame(ctx);
    me_poll_tick_state(ctx, &fast);
  }
  const uint64_t settled_scene_frame = fast.scene_frame_id;

  // Open the UXML document in UI Builder and step until async readback
  // completes.
  me_ui_open(ctx, "res://Content/ui/test_menu.uxml");
  uint64_t ui_frame_after_open = 0;
  for (int i = 0; i < 12; ++i) {
    me_step_frame(ctx);
    me_poll_tick_state(ctx, &fast);
    if (fast.ui_frame_id > 0) {
      ui_frame_after_open = fast.ui_frame_id;
      break;
    }
  }
  ASSERT_GT(ui_frame_after_open, 0u)
      << "UI Builder readback never produced a frame after me_ui_open";

  // Verify the rendered UI Builder canvas actually contains visible elements
  // (non-uniform pixels rather than a blank clear background).
  int uw = 0;
  int uh = 0;
  uint64_t fid = 0;
  const size_t needed = me_ui_copy_pixels(ctx, 1, &uw, &uh, &fid, nullptr, 0);
  ASSERT_GT(needed, 0u);
  EXPECT_GT(uw, 0);
  EXPECT_GT(uh, 0);
  std::vector<uint8_t> ui_pixels(needed);
  const size_t copied = me_ui_copy_pixels(ctx, 1, &uw, &uh, &fid,
                                          ui_pixels.data(), ui_pixels.size());
  ASSERT_EQ(copied, needed);

  bool has_visible_ui = false;
  const uint8_t b0 = ui_pixels[0];
  const uint8_t g0 = ui_pixels[1];
  const uint8_t r0 = ui_pixels[2];
  for (size_t i = 0; i < ui_pixels.size(); i += 4) {
    if (std::abs(int(ui_pixels[i + 0]) - int(b0)) > 16 ||
        std::abs(int(ui_pixels[i + 1]) - int(g0)) > 16 ||
        std::abs(int(ui_pixels[i + 2]) - int(r0)) > 16) {
      has_visible_ui = true;
      break;
    }
  }
  EXPECT_TRUE(has_visible_ui)
      << "UI Builder canvas rendered as a solid blank background";

  // Ensure subsequent UI-only edits re-render UI Builder WITHOUT re-stepping
  // the 3D scene renderer.
  const uint64_t scene_before_edit = fast.scene_frame_id;
  EXPECT_EQ(scene_before_edit, settled_scene_frame);

  me_ui_set_background(ctx, 0.08f, 0.09f, 0.12f, 1.0f);
  uint64_t ui_frame_after_edit = ui_frame_after_open;
  for (int i = 0; i < 12; ++i) {
    me_step_frame(ctx);
    me_poll_tick_state(ctx, &fast);
    if (fast.ui_frame_id > ui_frame_after_open) {
      ui_frame_after_edit = fast.ui_frame_id;
      break;
    }
  }
  EXPECT_GT(ui_frame_after_edit, ui_frame_after_open);
  EXPECT_EQ(fast.scene_frame_id, scene_before_edit)
      << "UI Builder edit unnecessarily re-rendered the 3D scene";

  me_destroy(ctx);
}

}  // namespace
