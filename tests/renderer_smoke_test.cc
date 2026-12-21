// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "application/bgfx/bgfx_views.h"
#include "application/bgfx_application.h"
#include "application/default_application.h"
#include "application/render_hooks.h"
#include "components/components.h"
#include "lighting/gi_baker.h"
#include "os/process.h"
#include "project/map.h"
#include "project/project.h"
#include "properties/camera.h"
#include "properties/model.h"
#include "properties/render_mesh.h"
#include "properties/transform.h"
#include "test_cook_helper.h"
#include "scene/map_scene.h"
#include "scene/scene.h"
#include "ui/ui_texture.h"

using namespace Mercury;

namespace {

constexpr int kWidth = 128;
constexpr int kHeight = 128;

class SmokeScene : public GameScene {
 public:
  RenderSettings GetRenderSettings() const override { return settings_; }
  RenderSettings settings_;

  kEntityId quad_ = entt::null;

  void OnStart() override {
    SetClearColor(glm::vec4(0.05f, 0.1f, 0.25f, 1.0f));
    GetLighting().direction = glm::normalize(glm::vec3(-0.3f, -1.0f, -0.5f));
    GetLighting().color = glm::vec3(1.5f);
    GetLighting().ambient = glm::vec3(0.45f);

    if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
      cam->SetUseObjectRotation(true);
    }
    if (auto* cam_xform =
            object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
      cam_xform->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));
      cam_xform->SnapInterpolation();
    }

    // Quad facing +Z in front of the camera with a bright lit orange material.
    std::vector<ModelVertex> vertices(4);
    vertices[0].position = glm::vec3(0.75f, 0.75f, 0.0f);
    vertices[0].normal = glm::vec3(0.0f, 0.0f, 1.0f);
    vertices[0].uv = glm::vec2(1.0f, 0.0f);
    vertices[1].position = glm::vec3(0.75f, -0.75f, 0.0f);
    vertices[1].normal = glm::vec3(0.0f, 0.0f, 1.0f);
    vertices[1].uv = glm::vec2(1.0f, 1.0f);
    vertices[2].position = glm::vec3(-0.75f, -0.75f, 0.0f);
    vertices[2].normal = glm::vec3(0.0f, 0.0f, 1.0f);
    vertices[2].uv = glm::vec2(0.0f, 1.0f);
    vertices[3].position = glm::vec3(-0.75f, 0.75f, 0.0f);
    vertices[3].normal = glm::vec3(0.0f, 0.0f, 1.0f);
    vertices[3].uv = glm::vec2(0.0f, 0.0f);

    RenderMaterial material;
    material.color = glm::vec4(0.95f, 0.45f, 0.1f, 1.0f);
    material.smoothness = 0.6f;

    RenderDraw draw;
    draw.geometry =
        MeshGeometry::Create(std::move(vertices), {0, 3, 1, 1, 3, 2});

    RenderMesh mesh;
    mesh.draws.push_back(std::move(draw));
    mesh.materials.push_back(std::move(material));
    mesh.ComputeBounds();

    quad_ = object_manager_->NewObject();
    Transform xform(glm::vec3(0.0f));
    xform.SnapInterpolation();
    object_manager_->AddProperty(quad_, std::move(xform));
    object_manager_->AddProperty(quad_, std::move(mesh));
  }
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}
};

// Equal-depth transparent sprites differing in sorting order & color.
class SortedSpritesScene : public GameScene {
 public:
  RenderSettings GetRenderSettings() const override {
    RenderSettings s;
    s.anti_aliasing = RenderSettings::AntiAliasing::kNone;
    return s;
  }
  std::vector<kEntityId> sprites;

  void OnStart() override {
    SetClearColor(glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
      cam->SetUseObjectRotation(true);
    }
    if (auto* xform =
            object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
      xform->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));
      xform->SnapInterpolation();
    }
    AddSprite(-1, glm::vec4(0.95f, 0.05f, 0.05f, 0.9f));
    AddSprite(0, glm::vec4(0.05f, 0.95f, 0.05f, 0.9f));
    AddSprite(5, glm::vec4(0.05f, 0.1f, 0.95f, 0.9f));
  }
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}

 private:
  void AddSprite(int sorting_order, glm::vec4 color) {
    std::vector<ModelVertex> vertices(4);
    const glm::vec2 corners[4] = {{1, 1}, {1, -1}, {-1, -1}, {-1, 1}};
    for (int i = 0; i < 4; i++) {
      vertices[i].position = glm::vec3(corners[i] * 0.75f, 0.0f);
      vertices[i].normal = glm::vec3(0.0f, 0.0f, 1.0f);
      vertices[i].uv = (corners[i] + glm::vec2(1.0f)) * 0.5f;
    }
    RenderMaterial material;
    material.color = color;
    material.unlit = true;
    material.transparent = true;
    material.double_sided = true;

    RenderDraw draw;
    draw.geometry =
        MeshGeometry::Create(std::move(vertices), {0, 3, 1, 1, 3, 2});
    RenderMesh mesh;
    mesh.blend_order = static_cast<uint16_t>(16384 + sorting_order);
    mesh.cast_shadows = false;
    mesh.draws.push_back(std::move(draw));
    mesh.materials.push_back(material);
    mesh.ComputeBounds();

    const kEntityId entity = object_manager_->NewObject();
    Transform xform(glm::vec3(0.0f));
    xform.CaptureTickSnapshot();
    object_manager_->AddProperty(entity, std::move(xform));
    object_manager_->AddProperty(entity, std::move(mesh));
    sprites.push_back(entity);
  }
};

struct RenderResult {
  std::vector<uint8_t> pixels;
  glm::vec2 dynamic_scale{1.0f, 1.0f};
};

template <typename Done>
bool StepUntil(DefaultApplication& app, std::chrono::milliseconds timeout,
               Done done) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    app.StepFrame();
    app.FlushAndWait();
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

void RenderSmokeScene(const RenderSettings& settings, RenderResult& result) {
  DefaultApplication app("BGFX Smoke", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto scene = std::make_unique<SmokeScene>();
  scene->settings_ = settings;
  app.SetGameScene(std::move(scene));
  ASSERT_TRUE(app.StartHosted());

  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  int width = 0;
  int height = 0;
  uint64_t frame_id = 0;
  std::vector<uint8_t>& pixels = result.pixels;
  const bool got_pixels = StepUntil(app, std::chrono::seconds(60), [&] {
    return app.CopyScenePixels(width, height, pixels, &frame_id) &&
           frame_id > 0;
  });

  ASSERT_TRUE(got_pixels);
  for (int i = 0; i < 4; i++) {
    app.StepFrame();
    app.FlushAndWait();
  }
  ASSERT_TRUE(app.CopyScenePixels(width, height, pixels, &frame_id));
  EXPECT_EQ(width, kWidth);
  EXPECT_EQ(height, kHeight);
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kWidth) * kHeight * 4);
  result.dynamic_scale = app.SceneViewDynamicResolutionScaleForTest();
}

void ExpectNonUniform(const std::vector<uint8_t>& pixels) {
  uint8_t min_rgb = 255;
  uint8_t max_rgb = 0;
  for (size_t i = 0; i < pixels.size(); i += 4) {
    min_rgb = std::min({min_rgb, pixels[i], pixels[i + 1], pixels[i + 2]});
    max_rgb = std::max({max_rgb, pixels[i], pixels[i + 1], pixels[i + 2]});
  }
  EXPECT_GT(static_cast<int>(max_rgb) - static_cast<int>(min_rgb), 10)
      << "Rendered frame appears uniform/blank (min=" << int(min_rgb)
      << ", max=" << int(max_rgb) << ")";
}

double MeanAbsDiff(const std::vector<uint8_t>& a,
                   const std::vector<uint8_t>& b) {
  double sum = 0.0;
  size_t count = 0;
  for (size_t i = 0; i < a.size() && i < b.size(); i++) {
    if (i % 4 == 3) continue;
    sum += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    count++;
  }
  return count ? sum / static_cast<double>(count) : 0.0;
}

RenderSettings MakeSettings(
    RenderSettings::AntiAliasing aa, bool fsr,
    RenderPipelineType pipeline = RenderPipelineType::kDeferred) {
  RenderSettings settings;
  settings.pipeline = pipeline;
  settings.post_processing = true;
  settings.anti_aliasing = aa;
  settings.fsr = fsr;
  settings.render_scale = 0.5f;
  return settings;
}

std::array<uint8_t, 3> SampleCenter(const std::vector<uint8_t>& rgba, int w,
                                    int h) {
  const size_t idx = (static_cast<size_t>(h / 2) * static_cast<size_t>(w) +
                      static_cast<size_t>(w / 2)) *
                     4u;
  if (idx + 2 >= rgba.size()) return {0, 0, 0};
  return {rgba[idx], rgba[idx + 1], rgba[idx + 2]};
}

TEST(RendererSmokeTest, HeadlessOffscreenRenderIsNonUniform) {
  RenderResult deferred_res;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kTaa, false,
                                RenderPipelineType::kDeferred),
                   deferred_res);
  ExpectNonUniform(deferred_res.pixels);

  RenderResult fwd_res;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kTaa, false,
                                RenderPipelineType::kForwardPlus),
                   fwd_res);
  ExpectNonUniform(fwd_res.pixels);
}

TEST(RendererSmokeTest, RenderScenePixelsNowWithoutAPresentedFrame) {
  DefaultApplication app("BGFX Offscreen Capture", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto scene = std::make_unique<SmokeScene>();
  app.SetGameScene(std::move(scene));
  ASSERT_TRUE(app.StartHosted());

  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  std::vector<uint8_t> pixels;
  int width = 0;
  int height = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&pixels, &width, &height, &why)) << why;
  EXPECT_EQ(width, kWidth);
  EXPECT_EQ(height, kHeight);
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kWidth) * kHeight * 4);
  ExpectNonUniform(pixels);
}

TEST(RendererSmokeTest, FxaaRendersFullSizeFrame) {
  RenderResult result;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kFxaa, false),
                   result);
  ExpectNonUniform(result.pixels);
}

TEST(RendererSmokeTest, TaaWithFsrRendersFullSizeFrame) {
  RenderResult off;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kTaa, false),
                   off);
  ExpectNonUniform(off.pixels);
  EXPECT_FLOAT_EQ(off.dynamic_scale.x, 1.0f);
  EXPECT_FLOAT_EQ(off.dynamic_scale.y, 1.0f);

  RenderResult on;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kTaa, true), on);
  ExpectNonUniform(on.pixels);
  EXPECT_FLOAT_EQ(on.dynamic_scale.x, 0.5f);
  EXPECT_FLOAT_EQ(on.dynamic_scale.y, 0.5f);
}

TEST(RendererSmokeTest, FsrChangesThePixels) {
  RenderResult off;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kNone, false),
                   off);
  RenderResult on;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kNone, true), on);
  ASSERT_EQ(off.pixels.size(), on.pixels.size());
  EXPECT_FLOAT_EQ(off.dynamic_scale.x, 1.0f);
  EXPECT_FLOAT_EQ(on.dynamic_scale.x, 0.5f);
  const double diff = MeanAbsDiff(off.pixels, on.pixels);
  std::cout << "FSR on/off mean abs pixel diff: " << diff << "\n";
  EXPECT_GT(diff, 0.05);
}

// Closed room (red -X wall, blue +X wall, grey otherwise) around a mirror-like
// metal sphere, lit via multi-bounce LightProbeVolume capture.
class ProbeRoomScene : public GameScene {
 public:
  RenderSettings GetRenderSettings() const override {
    RenderSettings settings;
    settings.pipeline = RenderPipelineType::kForwardPlus;
    settings.anti_aliasing = RenderSettings::AntiAliasing::kNone;
    // The room is shut and has only ambient light, which a bake would keep out.
    settings.gi_enabled = false;
    return settings;
  }

  void OnStart() override {
    SetClearColor(glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    SceneLighting& lighting = GetLighting();
    lighting.direction = glm::normalize(glm::vec3(-0.2f, -1.0f, -0.3f));
    lighting.color = glm::vec3(1.0f);
    lighting.ambient = glm::vec3(1.0f);
    lighting.ambient_ground = glm::vec3(1.0f);
    lighting.probes.enabled = true;
    lighting.probes.placed = true;
    lighting.probes.min = lighting.probes.max = glm::vec3(0.0f, 2.5f, 0.0f);
    lighting.probes.intensity = 3.0f;
    lighting.probes.bounces = 2;
    lighting.probes.capture_size = 64;

    if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
      cam->SetUseObjectRotation(true);
    }
    if (auto* cam_xform =
            object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
      cam_xform->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));
      cam_xform->SnapInterpolation();
    }

    const glm::vec4 grey(0.7f, 0.7f, 0.7f, 1.0f);
    AddWall({-kHalf, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 0, 0},
            {0.9f, 0.05f, 0.05f, 1.0f});
    AddWall({kHalf, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-1, 0, 0},
            {0.05f, 0.05f, 0.9f, 1.0f});
    AddWall({0, -kHalf, 0}, {1, 0, 0}, {0, 0, 1}, {0, 1, 0}, grey);
    AddWall({0, kHalf, 0}, {1, 0, 0}, {0, 0, 1}, {0, -1, 0}, grey);
    AddWall({0, 0, -kHalf}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, grey);
    AddWall({0, 0, kHalf}, {1, 0, 0}, {0, 1, 0}, {0, 0, -1}, grey);
    AddSphere(1.0f);
  }
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}

 private:
  static constexpr float kHalf = 4.0f;

  void AddMesh(std::vector<ModelVertex> vertices, std::vector<uint32_t> indices,
               RenderMaterial material) {
    RenderDraw draw;
    draw.geometry =
        MeshGeometry::Create(std::move(vertices), std::move(indices));
    RenderMesh mesh;
    mesh.draws.push_back(std::move(draw));
    mesh.materials.push_back(std::move(material));
    mesh.ComputeBounds();
    const kEntityId entity = object_manager_->NewObject();
    Transform xform(glm::vec3(0.0f));
    xform.CaptureTickSnapshot();
    object_manager_->AddProperty(entity, std::move(xform));
    object_manager_->AddProperty(entity, std::move(mesh));
  }

  void AddWall(glm::vec3 center, glm::vec3 u, glm::vec3 v, glm::vec3 normal,
               glm::vec4 color) {
    std::vector<ModelVertex> vertices(4);
    const glm::vec2 corners[4] = {{1, 1}, {1, -1}, {-1, -1}, {-1, 1}};
    for (int i = 0; i < 4; i++) {
      vertices[i].position =
          center + u * corners[i].x * kHalf + v * corners[i].y * kHalf;
      vertices[i].normal = normal;
      vertices[i].tangent = glm::vec4(u, 1.0f);
      vertices[i].uv = glm::vec2(0.0f);
    }
    RenderMaterial material;
    material.color = color;
    material.smoothness = 0.0f;
    material.double_sided = true;
    const bool flip = glm::dot(glm::cross(u, v), normal) < 0.0f;
    AddMesh(std::move(vertices),
            flip ? std::vector<uint32_t>{0, 1, 3, 1, 2, 3}
                 : std::vector<uint32_t>{0, 3, 1, 1, 3, 2},
            material);
  }

  void AddSphere(float radius) {
    constexpr int kSegments = 48;
    constexpr int kRings = 24;
    std::vector<ModelVertex> vertices;
    std::vector<uint32_t> indices;
    for (int y = 0; y <= kRings; ++y) {
      const float v = static_cast<float>(y) / kRings;
      const float phi = v * 3.14159265f;
      for (int x = 0; x <= kSegments; ++x) {
        const float u = static_cast<float>(x) / kSegments;
        const float theta = u * 2.0f * 3.14159265f;
        ModelVertex vert;
        vert.normal = glm::vec3(std::sin(phi) * std::cos(theta), std::cos(phi),
                                std::sin(phi) * std::sin(theta));
        vert.position = vert.normal * radius;
        vert.tangent = glm::vec4(-std::sin(theta), 0.0f, std::cos(theta), 1.0f);
        vert.uv = glm::vec2(u, v);
        vertices.push_back(vert);
      }
    }
    for (int y = 0; y < kRings; ++y) {
      for (int x = 0; x < kSegments; ++x) {
        const uint32_t a = static_cast<uint32_t>(y * (kSegments + 1) + x);
        const uint32_t b = a + kSegments + 1;
        indices.insert(indices.end(), {a, a + 1, b, a + 1, b + 1, b});
      }
    }
    RenderMaterial material;
    material.color = glm::vec4(1.0f);
    material.metallic = 1.0f;
    material.smoothness = 0.96f;
    AddMesh(std::move(vertices), std::move(indices), material);
  }
};

TEST(RendererSmokeTest, RevisionUpdatesBaseColorWithoutRebuilding) {
  DefaultApplication app("BGFX Revision", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto game = std::make_unique<SmokeScene>();
  SmokeScene* game_ptr = game.get();
  app.SetGameScene(std::move(game));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  std::vector<uint8_t> rgba0;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba0, &w, &h, &why)) << why;
  const uint32_t mesh_count_before = app.GetRenderStats().meshes;
  const auto c0 = SampleCenter(rgba0, w, h);
  EXPECT_GT(c0[0], c0[2] + 30);

  RenderMesh* mesh =
      game_ptr->GetRegistry().try_get<RenderMesh>(game_ptr->quad_);
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->revision, 0u);
  mesh->materials[0].color = glm::vec4(0.05f, 0.15f, 0.95f, 1.0f);
  mesh->revision++;

  std::vector<uint8_t> rgba1;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba1, &w, &h, &why)) << why;
  const auto c1 = SampleCenter(rgba1, w, h);
  EXPECT_GT(c1[2], c1[0] + 30);
  EXPECT_EQ(mesh->structure_revision, 0u);
  EXPECT_EQ(app.GetRenderStats().meshes, mesh_count_before);
}

TEST(RendererSmokeTest, EqualDepthSpritesUseGlobalBlendOrder) {
  DefaultApplication app("BGFX Sorting", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto game = std::make_unique<SortedSpritesScene>();
  SortedSpritesScene* game_ptr = game.get();
  app.SetGameScene(std::move(game));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  std::vector<uint8_t> rgba;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
  const auto c0 = SampleCenter(rgba, w, h);
  // Sprite 2 (blue, blend_order 16384+5) draws last over red & green.
  EXPECT_GT(c0[2], c0[0] + 60);

  // Move sprite 0 (red) to blend_order 16384+9 -> now draws last on top.
  ASSERT_EQ(game_ptr->sprites.size(), 3u);
  RenderMesh* mesh =
      game_ptr->GetRegistry().try_get<RenderMesh>(game_ptr->sprites[0]);
  ASSERT_NE(mesh, nullptr);
  mesh->blend_order = static_cast<uint16_t>(16384 + 9);
  mesh->revision++;

  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
  const auto c1 = SampleCenter(rgba, w, h);
  EXPECT_GT(c1[0], c1[2] + 60);
}

TEST(RendererSmokeTest, ProbeCaptureLightsAndReflectsTheRoom) {
  DefaultApplication app("BGFX Probe", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<ProbeRoomScene>());
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  int width = 0;
  int height = 0;
  uint64_t frame_id = 0;
  std::vector<uint8_t> pixels;
  const bool got_pixels = StepUntil(app, std::chrono::seconds(60), [&] {
    return app.CopyScenePixels(width, height, pixels, &frame_id) &&
           frame_id >= 15 && app.GetRenderStats().has_probe;
  });
  ASSERT_TRUE(got_pixels);
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kWidth) * kWidth * 4);

  auto patch = [&](int cx, int cy, int half) {
    glm::vec3 sum(0.0f);
    int count = 0;
    for (int y = cy - half; y <= cy + half; y++) {
      for (int x = cx - half; x <= cx + half; x++) {
        const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
        sum += glm::vec3(pixels[i], pixels[i + 1], pixels[i + 2]);
        count++;
      }
    }
    return sum / static_cast<float>(count);
  };
  const glm::vec3 left = patch(kWidth / 2 - 22, kHeight / 2, 4);
  const glm::vec3 right = patch(kWidth / 2 + 22, kHeight / 2, 4);
  EXPECT_GT(left.r, left.b + 10.0f)
      << "left flank should reflect red wall: " << left.r << "," << left.g
      << "," << left.b;
  EXPECT_GT(right.b, right.r + 10.0f)
      << "right flank should reflect blue wall: " << right.r << "," << right.g
      << "," << right.b;
  EXPECT_GT(glm::max(left.r, right.b), 25.0f);
}

TEST(RendererSmokeTest, UiRendererReusesStaticFramesAndFreesResources) {
  constexpr int kSize = 64;
  DefaultApplication app("BGFX UI Cache", kSize, kSize);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SmokeScene>());
  ASSERT_TRUE(app.StartHosted());

  auto tex = UI::UITextureRegistry::Instance().Create(
      4, 4, std::vector<uint8_t>(4 * 4 * 4, 255));
  ASSERT_NE(tex, nullptr);

  UI::UIDrawData data;
  data.target_size = {kSize, kSize};
  data.vertices.resize(4);
  data.vertices[0].position = {0.0f, 0.0f};
  data.vertices[1].position = {32.0f, 0.0f};
  data.vertices[2].position = {32.0f, 32.0f};
  data.vertices[3].position = {0.0f, 32.0f};
  for (auto& v : data.vertices) {
    v.color = 0xffffffffu;
    v.params = {1.0f, 0.5f, 0.0f, 0.0f};
  }
  data.indices = {0, 1, 2, 0, 2, 3};
  data.commands.push_back({tex->id, {0, 0, kSize, kSize}, 0, 6});

  gfx::BgfxUiRenderer& ui = app.UiRendererForTest();
  const uint64_t baseline_uploads = ui.UploadCount();
  std::vector<uint8_t> rgba;
  std::string why;
  ASSERT_TRUE(app.RenderUIPreviewPixelsNow(
      data, kSize, kSize, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f), &rgba, &why))
      << why;

  bgfx::FrameBufferHandle fb = BGFX_INVALID_HANDLE;
  ui.Render(gfx::Views::kFrameBase, fb, data, kSize, kSize);
  const uint64_t after_first_upload = ui.UploadCount();
  EXPECT_EQ(after_first_upload, baseline_uploads + 1);
  EXPECT_EQ(ui.CommandCount(), 1u);
  EXPECT_EQ(ui.TextureCount(), 1u);

  // Unchanged draw data must reuse GPU buffers without re-uploading.
  for (int i = 0; i < 100; ++i) {
    ui.Render(gfx::Views::kFrameBase, fb, data, kSize, kSize);
  }
  EXPECT_EQ(ui.UploadCount(), after_first_upload);

  // Releasing UITexture must prune cached GPU textures cleanly.
  UI::UITextureRegistry::Instance().Release(tex->id);
  tex.reset();
  for (int i = 0; i < 5; ++i) {
    ui.Render(gfx::Views::kFrameBase, fb, UI::UIDrawData{}, kSize, kSize);
  }
  EXPECT_EQ(ui.TextureCount(), 0u);
  app.FlushAndWait();
}

class ScopedEnvVar {
 public:
  ScopedEnvVar(const char* name, const std::string& value) : name_(name) {
    if (const char* prev = std::getenv(name)) {
      had_prev_ = true;
      prev_ = prev;
    }
    Set(value);
  }
  ~ScopedEnvVar() {
    if (had_prev_) {
      Set(prev_);
    } else {
      Unset();
    }
  }

 private:
  void Set(const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name_, value.c_str());
#else
    setenv(name_, value.c_str(), 1);
#endif
  }
  void Unset() {
#if defined(_WIN32)
    _putenv_s(name_, "");
#else
    unsetenv(name_);
#endif
  }
  const char* name_;
  bool had_prev_ = false;
  std::string prev_;
};

class ScopedTempDir {
 public:
  explicit ScopedTempDir(const std::string& prefix) {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            (prefix + "_" + std::to_string(stamp));
    std::error_code ec;
    std::filesystem::create_directories(path_, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// The same room with a lamp behind the sphere, off at first. The side of the
// sphere that the camera sees gets only what the walls bounce.
class BounceRoomScene : public ProbeRoomScene {
 public:
  RenderSettings GetRenderSettings() const override {
    RenderSettings settings = ProbeRoomScene::GetRenderSettings();
    settings.gi_enabled = true;
    return settings;
  }
  void OnStart() override {
    ProbeRoomScene::OnStart();
    SceneLighting& lighting = GetLighting();
    lighting.color = lighting.ambient = lighting.ambient_ground =
        glm::vec3(0.0f);
    lighting.probes = {};
    PointLightData lamp;
    lamp.position = glm::vec3(0.0f, 0.0f, -2.5f);
    lamp.color = glm::vec3(0.0f);
    lamp.range = 20.0f;
    lighting.point_lights = {lamp};
  }
  void SetLamp(const glm::vec3& color) {
    GetLighting().point_lights.at(0).color = color;
  }
};

TEST(RendererSmokeTest, BakedLightFollowsTheLamps) {
  ScopedTempDir cache("mercury_gi_follow");
  ScopedEnvVar scope("MERCURY_CACHE_DIR", cache.path().string());
  constexpr int kSize = 96;
  DefaultApplication app("BGFX GI Follow", kSize, kSize);
  app.EnableHeadlessMode(true);
  auto owned = std::make_unique<BounceRoomScene>();
  BounceRoomScene* scene = owned.get();
  app.SetGameScene(std::move(owned));
  ASSERT_TRUE(app.StartHosted());

  // A full bake takes over a minute on a busy CI machine. With the lamp off
  // there is no light to find, so leave a quick one in the cache to start from.
  GIBakeSettings quick;
  quick.rays_per_probe = 16;
  quick.ray_budget = 0.0;
  quick.bounces = 1;
  quick.max_reflections = 0;
  quick.fit_density = 1.0f;
  quick.fit_rays = 16;
  GIVolumeData dark;
  std::string error;
  ASSERT_TRUE(BakeSceneGI(*scene, GISky{}, quick, &dark, &error)) << error;
  const std::filesystem::path gi_cache = cache.path() / "gi";
  std::filesystem::create_directories(gi_cache);
  ASSERT_TRUE(SaveGIVolume(
      (gi_cache / std::format("{:016x}.mgi", ComputeGISceneHash(*scene)))
          .string(),
      dark, &error))
      << error;

  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kSize, kSize);

  int width = 0;
  int height = 0;
  uint64_t frame_id = 0;
  std::vector<uint8_t> pixels;
  glm::vec3 middle(0.0f);
  const auto read = [&] {
    if (!app.CopyScenePixels(width, height, pixels, &frame_id) ||
        width != kSize || height != kSize) {
      return false;
    }
    const size_t i = (size_t(kSize / 2) * kSize + kSize / 2) * 4;
    middle = glm::vec3(pixels[i], pixels[i + 1], pixels[i + 2]);
    return true;
  };
  constexpr auto kWait = std::chrono::seconds(180);
  ASSERT_TRUE(StepUntil(app, kWait, [&] { return read() && frame_id > 10; }));
  EXPECT_LT(middle.g, 4.0f);
  scene->SetLamp(glm::vec3(30.0f));
  EXPECT_TRUE(StepUntil(app, kWait, [&] { return read() && middle.g > 12.0f; }))
      << "the bounce never came: " << middle.g;
  scene->SetLamp(glm::vec3(0.0f));
  EXPECT_TRUE(StepUntil(app, kWait, [&] { return read() && middle.g < 4.0f; }))
      << "the bounce stayed: " << middle.g;
}

void ExpectValidPng(const std::filesystem::path& file) {
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::is_regular_file(file, ec)) << file;
  ASSERT_GT(std::filesystem::file_size(file, ec), 8u) << file;
  std::ifstream in(file, std::ios::binary);
  ASSERT_TRUE(in) << file;
  std::array<unsigned char, 8> header{};
  in.read(reinterpret_cast<char*>(header.data()), header.size());
  ASSERT_EQ(in.gcount(), 8) << file;
  const std::array<unsigned char, 8> kPngSig = {0x89, 'P',  'N',  'G',
                                                0x0d, 0x0a, 0x1a, 0x0a};
  EXPECT_EQ(header, kPngSig) << file;
}

void ExpectValidMp4(const std::filesystem::path& file) {
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::is_regular_file(file, ec)) << file;
  ASSERT_GT(std::filesystem::file_size(file, ec), 128u) << file;
  std::ifstream in(file, std::ios::binary);
  ASSERT_TRUE(in) << file;
  std::array<char, 12> header{};
  in.read(header.data(), header.size());
  ASSERT_EQ(in.gcount(), 12) << file;
  EXPECT_EQ(std::string(header.data() + 4, 4), "ftyp") << file;
}

TEST(RendererSmokeTest, HeadlessInputScriptCaptureWritesPngBeforeQuit) {
  ScopedTempDir tmp("mercury_headless_script_capture");
  const std::filesystem::path out1 = tmp.path() / "sub" / "frame10.png";
  const std::filesystem::path out2 = tmp.path() / "sub" / "frame20.png";
  const std::filesystem::path script = tmp.path() / "capture.input";
  {
    std::ofstream out(script);
    ASSERT_TRUE(out) << script;
    out << "10 capture " << out1.string() << "\n"
        << "20 capture " << out2.string() << "\n"
        << "200 quit\n";
  }

  ScopedEnvVar env_script("MERCURY_INPUT_SCRIPT", script.string());
  DefaultApplication app("Headless Script Capture", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SmokeScene>());
  ASSERT_EQ(app.Run(), 0);

  ExpectValidPng(out1);
  ExpectValidPng(out2);
}

TEST(RendererSmokeTest, HeadlessEnvCaptureWritesPngAndQuits) {
  ScopedTempDir tmp("mercury_headless_env_capture");
  const std::filesystem::path out = tmp.path() / "env_capture.png";

  ScopedEnvVar env_path("MERCURY_CAPTURE", out.string());
  ScopedEnvVar env_frame("MERCURY_CAPTURE_FRAME", "10");
  ScopedEnvVar env_quit("MERCURY_CAPTURE_QUIT", "1");

  DefaultApplication app("Headless Env Capture", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SmokeScene>());
  ASSERT_TRUE(app.StartHosted());

  for (int i = 0; i < 20 && !app.ShouldQuit(); i++) {
    app.StepFrame();
  }
  EXPECT_TRUE(app.ShouldQuit());
  ExpectValidPng(out);
}

TEST(RendererSmokeTest, HeadlessFfmpegRecordsLowRes30FpsClip) {
  if (!os::IsOnPath("ffmpeg")) {
    GTEST_SKIP() << "ffmpeg not found on PATH";
  }

  ScopedTempDir tmp("mercury_headless_ffmpeg_record");
  const std::filesystem::path clip = tmp.path() / "debug_clip.mp4";
  const std::filesystem::path script = tmp.path() / "record.input";
  {
    std::ofstream out(script);
    ASSERT_TRUE(out) << script;
    out << "2 record clip " << clip.string() << " 10 320 180 30\n"
        << "30 quit\n";
  }

  ScopedEnvVar env_script("MERCURY_INPUT_SCRIPT", script.string());
  DefaultApplication app("Headless Video Record", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SmokeScene>());
  ASSERT_EQ(app.Run(), 0);

  ExpectValidMp4(clip);
}

TEST(RendererSmokeTest, HeadlessEnvRecordWritesMp4AndQuits) {
  if (!os::IsOnPath("ffmpeg")) {
    GTEST_SKIP() << "ffmpeg not found on PATH";
  }

  ScopedTempDir tmp("mercury_headless_env_record");
  const std::filesystem::path clip = tmp.path() / "env_clip.mp4";

  ScopedEnvVar env_path("MERCURY_RECORD", clip.string());
  ScopedEnvVar env_width("MERCURY_RECORD_WIDTH", "320");
  ScopedEnvVar env_height("MERCURY_RECORD_HEIGHT", "180");
  ScopedEnvVar env_fps("MERCURY_RECORD_FPS", "30");
  ScopedEnvVar env_frames("MERCURY_RECORD_FRAMES", "8");
  ScopedEnvVar env_quit("MERCURY_RECORD_QUIT", "1");

  DefaultApplication app("Headless Env Video Record", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SmokeScene>());
  ASSERT_TRUE(app.StartHosted());

  for (int i = 0; i < 40 && !app.ShouldQuit(); i++) {
    app.StepFrame();
  }
  EXPECT_TRUE(app.ShouldQuit());
  ExpectValidMp4(clip);
}

TEST(RendererSmokeTest, SdfTextAndUnlitRenderWithSoftShadowsWithoutAbort) {
  class SdfTextSoftShadowScene : public GameScene {
   public:
    RenderSettings GetRenderSettings() const override {
      RenderSettings s;
      s.soft_shadows = true;
      return s;
    }

    void OnStart() override {
      lighting_.cast_shadows = true;
      lighting_.color = glm::vec3(2.0f);
      if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
        cam->SetUseObjectRotation(true);
      }
      if (auto* cam_t =
              object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
        cam_t->SetPosition(glm::vec3(0.0f, 0.0f, 4.0f));
        cam_t->SnapInterpolation();
      }

      std::vector<ModelVertex> verts(4);
      verts[0].position = glm::vec3(0.5f, 0.5f, 0.0f);
      verts[0].normal = glm::vec3(0.0f, 0.0f, 1.0f);
      verts[0].uv = glm::vec2(1.0f, 0.0f);
      verts[1].position = glm::vec3(0.5f, -0.5f, 0.0f);
      verts[1].normal = glm::vec3(0.0f, 0.0f, 1.0f);
      verts[1].uv = glm::vec2(1.0f, 1.0f);
      verts[2].position = glm::vec3(-0.5f, -0.5f, 0.0f);
      verts[2].normal = glm::vec3(0.0f, 0.0f, 1.0f);
      verts[2].uv = glm::vec2(0.0f, 1.0f);
      verts[3].position = glm::vec3(-0.5f, 0.5f, 0.0f);
      verts[3].normal = glm::vec3(0.0f, 0.0f, 1.0f);
      verts[3].uv = glm::vec2(0.0f, 0.0f);
      auto geom = MeshGeometry::Create(std::move(verts), {0, 3, 1, 1, 3, 2});

      auto add_quad = [&](glm::vec3 pos, bool sdf, bool transparent) {
        const kEntityId e = object_manager_->NewObject();
        object_manager_->AddProperty(e, Transform(pos));
        RenderMesh mesh;
        mesh.cast_shadows = false;
        RenderDraw draw;
        draw.geometry = geom;
        mesh.draws.push_back(draw);
        RenderMaterial mat;
        mat.unlit = true;
        mat.sdf_text = sdf;
        mat.transparent = transparent;
        mat.double_sided = true;
        mat.color = glm::vec4(1.0f);
        mesh.materials.push_back(mat);
        mesh.ComputeBounds();
        object_manager_->AddProperty(e, std::move(mesh));
      };
      add_quad(glm::vec3(-1.2f, 0.0f, 0.0f), true, true);
      add_quad(glm::vec3(0.0f, 0.0f, 0.0f), false, true);
      add_quad(glm::vec3(1.2f, 0.0f, 0.0f), false, false);
    }

    void OnFrame(double) override {}
    void OnTick(double) override {}
    void OnDestroy() override {}
  };

  DefaultApplication app("SDF Text Soft Shadow Smoke", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SdfTextSoftShadowScene>());
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);
  for (int i = 0; i < 4; i++) app.StepFrame();

  std::vector<uint8_t> rgba;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
  EXPECT_EQ(w, kWidth);
  EXPECT_EQ(h, kHeight);
  EXPECT_EQ(rgba.size(), static_cast<size_t>(kWidth * kHeight * 4));
}

TEST(RendererSmokeTest, RelativeInputScriptResolvesAgainstProjectRoot) {
  ScopedTempDir tmp("mercury_rel_input_script");
  const std::filesystem::path proj_dir = tmp.path() / "proj";
  const std::filesystem::path other_cwd = tmp.path() / "other_cwd";
  std::filesystem::create_directories(proj_dir / ".mercury");
  std::filesystem::create_directories(other_cwd);
  {
    std::ofstream out(proj_dir / ".mercury" / "run.txt");
    ASSERT_TRUE(out);
    out << "1 quit\n";
  }
  auto project = Project::Create(proj_dir / "rel.mproj", "RelTest");
  ASSERT_NE(project, nullptr);
  ASSERT_TRUE(project->Save());

  const std::filesystem::path saved_cwd = std::filesystem::current_path();
  std::filesystem::current_path(other_cwd);
  struct CwdGuard {
    std::filesystem::path prev;
    ~CwdGuard() {
      std::error_code ec;
      std::filesystem::current_path(prev, ec);
    }
  } cwd_guard{saved_cwd};

  ScopedEnvVar env_script("MERCURY_INPUT_SCRIPT", ".mercury/run.txt");
  DefaultApplication app("Relative Input Script", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<MapScene>(project, MapScene::Mode::kPlay));
  ASSERT_TRUE(app.StartHosted());
  app.StepFrame();
  app.StepFrame();
  EXPECT_TRUE(app.ShouldQuit());
}

TEST(RendererSmokeTest, MeshRendererSetModelRebuildsProxyAcrossSwaps) {
  RegisterBuiltinTypes();
  ScopedTempDir tmp("mercury_set_model_swap");
  const std::filesystem::path proj_dir = tmp.path() / "proj";
  std::filesystem::create_directories(proj_dir / "maps");

  auto write_quad_obj = [&](const std::string& stem, float r, float g,
                            float b) {
    {
      std::ofstream mtl(proj_dir / (stem + ".mtl"));
      ASSERT_TRUE(mtl);
      mtl << "newmtl mat\n"
          << "Kd " << r << " " << g << " " << b << "\n"
          << "Ke " << (r * 0.35f) << " " << (g * 0.35f) << " " << (b * 0.35f)
          << "\n";
    }
    {
      std::ofstream obj(proj_dir / (stem + ".obj"));
      ASSERT_TRUE(obj);
      obj << "mtllib " << stem << ".mtl\n"
          << "usemtl mat\n"
          << "v -1 -1 0\n"
          << "v 1 -1 0\n"
          << "v 1 1 0\n"
          << "v -1 1 0\n"
          << "vn 0 0 1\n"
          << "f 1//1 2//1 3//1\n"
          << "f 1//1 3//1 4//1\n";
    }
  };
  write_quad_obj("red", 0.95f, 0.0f, 0.0f);
  write_quad_obj("green", 0.0f, 0.95f, 0.0f);

  auto project = Project::Create(proj_dir / "swap.mproj", "SwapTest");
  ASSERT_NE(project, nullptr);
  ASSERT_TRUE(project->Save());

  const std::filesystem::path main_map_path =
      project->Resolve(project->GetMainMap());
  std::filesystem::create_directories(main_map_path.parent_path());
  {
    std::ofstream mmap(main_map_path);
    ASSERT_TRUE(mmap);
    mmap << "[mmap]\nformat = 2\n\n"
         << "[[node]]\nname = \"Root\"\n\n"
         << "[[node]]\nname = \"Camera\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"Target\"\nparent = \".\"\n\n"
         << "[[component]]\nnode = \".\"\ntype = \"Transform\"\n\n"
         << "[[component]]\nnode = \"Camera\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [0.0, 0.0, 3.0] }\n\n"
         << "[[component]]\nnode = \"Camera\"\ntype = \"Camera\"\n\n"
         << "[[component]]\nnode = \"Target\"\ntype = \"Transform\"\n\n"
         << "[[component]]\nnode = \"Target\"\ntype = \"MeshRenderer\"\n"
         << "[component.props]\nmesh = \"model\"\n"
         << "model = { res = \"res://red.obj\" }\n";
  }

  Map map;
  std::string load_error;
  ASSERT_TRUE(Mercury::test::CookProject(proj_dir, &load_error, true))
      << load_error;
  ASSERT_TRUE(map.Load(main_map_path, &load_error)) << load_error;
  auto scene = std::make_unique<MapScene>(project, MapScene::Mode::kPlay);
  MapScene* scene_ptr = scene.get();
  scene_ptr->Instantiate(map);
  DefaultApplication app("SetModel Swap Smoke", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::move(scene));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);
  app.StepFrame();

  auto sample_center = [&]() -> std::array<uint8_t, 3> {
    for (int i = 0; i < 3; i++) app.StepFrame();
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    std::string why;
    EXPECT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
    return SampleCenter(rgba, w, h);
  };

  GameObject target = scene_ptr->Find("Target");
  ASSERT_TRUE(target.IsValid());
  auto* mr = target.GetComponent<MeshRenderer>();
  ASSERT_NE(mr, nullptr);
  auto* rm = scene_ptr->Objects().GetProperty<RenderMesh>(target.GetEntity());
  ASSERT_NE(rm, nullptr);
  EXPECT_EQ(rm->structure_revision, 0u);

  const auto c0 = sample_center();
  EXPECT_GT(c0[0], c0[1] + 60);

  mr->SetModel("res://green.obj");
  EXPECT_EQ(rm->structure_revision, 1u);
  EXPECT_EQ(rm->revision, 1u);
  const auto c1 = sample_center();
  EXPECT_GT(c1[1], c1[0] + 60);

  mr->SetModel("res://red.obj");
  EXPECT_EQ(rm->structure_revision, 2u);
  EXPECT_EQ(rm->revision, 2u);
  const auto c2 = sample_center();
  EXPECT_GT(c2[0], c2[1] + 60);
}

TEST(RendererSmokeTest, DeferredVsForwardPlusParity) {
  RenderResult def_res;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kNone, false,
                                RenderPipelineType::kDeferred),
                   def_res);
  RenderResult fwd_res;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kNone, false,
                                RenderPipelineType::kForwardPlus),
                   fwd_res);

  ExpectNonUniform(def_res.pixels);
  ExpectNonUniform(fwd_res.pixels);

  const auto def_c = SampleCenter(def_res.pixels, kWidth, kHeight);
  const auto fwd_c = SampleCenter(fwd_res.pixels, kWidth, kHeight);
  // Both pipelines must shade the orange center quad brightly and consistently.
  EXPECT_GT(def_c[0], def_c[2] + 30);
  EXPECT_GT(fwd_c[0], fwd_c[2] + 30);
}

TEST(RendererSmokeTest, AutoInstancingCollapsesIdenticalDraws) {
  class InstancedCubesScene : public GameScene {
   public:
    RenderSettings GetRenderSettings() const override {
      RenderSettings s;
      s.pipeline = RenderPipelineType::kForwardPlus;
      s.gpu_occlusion_culling = false;
      s.soft_shadows = false;
      return s;
    }

    void OnStart() override {
      if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
        cam->SetUseObjectRotation(true);
      }
      if (auto* t =
              object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
        t->SetPosition(glm::vec3(0.0f, 0.0f, 25.0f));
        t->SnapInterpolation();
      }
      std::vector<ModelVertex> verts(4);
      verts[0].position = glm::vec3(0.3f, 0.3f, 0.0f);
      verts[1].position = glm::vec3(0.3f, -0.3f, 0.0f);
      verts[2].position = glm::vec3(-0.3f, -0.3f, 0.0f);
      verts[3].position = glm::vec3(-0.3f, 0.3f, 0.0f);
      for (auto& v : verts) v.normal = glm::vec3(0.0f, 0.0f, 1.0f);
      auto geom = MeshGeometry::Create(std::move(verts), {0, 3, 1, 1, 3, 2});

      RenderMaterial mat;
      mat.color = glm::vec4(0.8f, 0.4f, 0.2f, 1.0f);

      for (int y = 0; y < 10; ++y) {
        for (int x = 0; x < 10; ++x) {
          RenderMesh rm;
          RenderDraw draw;
          draw.geometry = geom;
          rm.draws.push_back(draw);
          rm.materials.push_back(mat);
          rm.ComputeBounds();
          const kEntityId e = object_manager_->NewObject();
          Transform tr(glm::vec3((x - 4.5f) * 1.0f, (y - 4.5f) * 1.0f, 0.0f));
          tr.SnapInterpolation();
          object_manager_->AddProperty(e, std::move(tr));
          object_manager_->AddProperty(e, std::move(rm));
        }
      }
    }
    void OnFrame(double) override {}
    void OnTick(double) override {}
    void OnDestroy() override {}
  };

  DefaultApplication app("BGFX Auto-Instancing", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<InstancedCubesScene>());
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  std::vector<uint8_t> rgba;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;

  const auto ext = app.GetExtendedRenderStats();
  EXPECT_EQ(ext.instanced_batches, 1u);
  EXPECT_LT(ext.draw_calls, 20u);
}

TEST(RendererSmokeTest, HiZOcclusionAndFrustumCullingSkipsHiddenObjects) {
  class CullingTestScene : public GameScene {
   public:
    RenderSettings GetRenderSettings() const override {
      RenderSettings s;
      s.pipeline = RenderPipelineType::kDeferred;
      s.gpu_occlusion_culling = true;
      s.soft_shadows = false;
      return s;
    }

    void OnStart() override {
      if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
        cam->SetUseObjectRotation(true);
      }
      if (auto* t =
              object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
        t->SetPosition(glm::vec3(0.0f, 0.0f, 5.0f));
        t->SnapInterpolation();
      }
      std::vector<ModelVertex> verts(4);
      verts[0].position = glm::vec3(1.0f, 1.0f, 0.0f);
      verts[1].position = glm::vec3(1.0f, -1.0f, 0.0f);
      verts[2].position = glm::vec3(-1.0f, -1.0f, 0.0f);
      verts[3].position = glm::vec3(-1.0f, 1.0f, 0.0f);
      for (auto& v : verts) v.normal = glm::vec3(0.0f, 0.0f, 1.0f);
      auto geom = MeshGeometry::Create(std::move(verts), {0, 3, 1, 1, 3, 2});

      auto spawn = [&](glm::vec3 pos, glm::vec4 col, glm::vec3 scale) {
        RenderMesh rm;
        RenderDraw d;
        d.geometry = geom;
        rm.draws.push_back(d);
        RenderMaterial m;
        m.color = col;
        rm.materials.push_back(m);
        rm.ComputeBounds();
        const kEntityId e = object_manager_->NewObject();
        Transform tr(pos);
        tr.SetScale(scale);
        tr.SnapInterpolation();
        object_manager_->AddProperty(e, std::move(tr));
        object_manager_->AddProperty(e, std::move(rm));
        return e;
      };
      // Large visible occluder wall in front of camera
      wall_ = spawn({0.0f, 0.0f, 2.0f}, {0.8f, 0.2f, 0.2f, 1.0f},
                    {4.0f, 4.0f, 1.0f});
      // Occluded quad directly behind the wall
      spawn({0.0f, 0.0f, -2.0f}, {0.2f, 0.8f, 0.2f, 1.0f}, {0.5f, 0.5f, 1.0f});
      // Behind camera (frustum culled on CPU)
      spawn({0.0f, 0.0f, 50.0f}, {0.2f, 0.2f, 0.9f, 1.0f}, {1.0f, 1.0f, 1.0f});
    }
    void MoveWall(float z) {
      auto* t = GetRegistry().try_get<Transform>(wall_);
      ASSERT_NE(t, nullptr);
      t->SetPosition(glm::vec3(0.0f, 0.0f, z));
      t->SnapInterpolation();
    }

    void OnFrame(double) override {}
    void OnTick(double) override {}
    void OnDestroy() override {}

   private:
    kEntityId wall_{};
  };

  DefaultApplication app("BGFX Hi-Z & Frustum Cull", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto owned = std::make_unique<CullingTestScene>();
  CullingTestScene* scene = owned.get();
  app.SetGameScene(std::move(owned));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  std::vector<uint8_t> rgba;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;

  const auto ext = app.GetExtendedRenderStats();
  EXPECT_GE(ext.culled_draws, 1u);
  const auto center = SampleCenter(rgba, w, h);
  EXPECT_GT(center[0], center[1] + 20);

  // A flat wall shares its depth with its own bounds. At these distances
  // rounding used to make it hide itself.
  for (const float z : {3.83405f, 3.50458f, 2.96481f, 2.87368f, 2.4671f,
                        2.20072f, 1.89228f, 1.84321f, 1.00201f, -1.34634f}) {
    scene->MoveWall(z);
    ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
    const auto wall = SampleCenter(rgba, w, h);
    EXPECT_GT(wall[0], wall[1] + 20) << "wall at " << z;
  }
}

TEST(RendererSmokeTest, ScriptableRenderPassHookOverridesSettings) {
  DefaultApplication app("BGFX Scriptable Hook", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto scene = std::make_unique<SmokeScene>();
  scene->settings_.fsr = false;
  app.SetGameScene(std::move(scene));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  int hook_id = RenderHooks::Instance().AddPass(
      RenderPassEvent::kBeforeShadows, [](RenderContext& ctx) {
        ctx.settings.post_processing = true;
        ctx.settings.fsr = true;
        ctx.settings.render_scale = 0.5f;
      });

  std::vector<uint8_t> rgba;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
  ExpectNonUniform(rgba);
  EXPECT_FLOAT_EQ(app.SceneViewDynamicResolutionScaleForTest().x, 0.5f);

  RenderHooks::Instance().Remove(hook_id);
}

// ---------------------------------------------------------------------------
// Regressions: each scene looks straight down -Z (or down at a floor) at a few
// plain shapes, and the tests compare spots of the picture.
// ---------------------------------------------------------------------------

class ShapesScene : public GameScene {
 public:
  explicit ShapesScene(std::function<void(ShapesScene&)> build)
      : build_(std::move(build)) {
    settings_.anti_aliasing = RenderSettings::AntiAliasing::kNone;
    settings_.ssao_intensity = 0.0f;
    settings_.gi_enabled = false;
  }
  RenderSettings GetRenderSettings() const override { return settings_; }
  std::vector<RenderCamera> GetRenderCameras(float width,
                                             float height) override {
    auto& registry = GetRegistry();
    auto& view = registry.get<Camera>(GetPlayerCamera());
    const auto& xform = registry.get<Transform>(GetPlayerCamera());
    RenderCamera camera;
    camera.entity = GetPlayerCamera();
    camera.view = view.GetView(xform);
    camera.projection = view.GetProjection(width, height);
    camera.position = xform.GetInterpolatedPosition();
    camera.background = GetClearColor();
    camera.culling_mask = culling_mask_;
    camera.clear = static_cast<int>(CameraClear::kColor);
    return {camera};
  }
  RenderSettings settings_;
  uint32_t culling_mask_ = 0xffffffffu;

  void OnStart() override {
    SetClearColor(glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    GetLighting().color = glm::vec3(0.0f);
    GetLighting().ambient = GetLighting().ambient_ground = glm::vec3(0.4f);
    PlaceCamera(glm::vec3(0.0f, 0.0f, 5.0f), glm::vec3(0.0f));
    build_(*this);
  }
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}

  // `rotation` is pitch, yaw and roll in degrees.
  void PlaceCamera(glm::vec3 position, glm::vec3 rotation) {
    object_manager_->GetProperty<Camera>(GetPlayerCamera())
        ->SetUseObjectRotation(true);
    auto* xform = object_manager_->GetProperty<Transform>(GetPlayerCamera());
    xform->SetPosition(position);
    xform->SetRotate(rotation);
    xform->SnapInterpolation();
  }

  static std::shared_ptr<const MeshGeometry> Box() {
    static const std::shared_ptr<const MeshGeometry> box = [] {
      std::vector<ModelVertex> vertices;
      std::vector<uint32_t> indices;
      for (int axis = 0; axis < 3; ++axis) {
        for (const float side : {-1.0f, 1.0f}) {
          glm::vec3 n(0.0f), u(0.0f);
          n[axis] = side;
          u[(axis + 1) % 3] = 1.0f;
          const glm::vec3 v = glm::cross(n, u);
          const uint32_t base = static_cast<uint32_t>(vertices.size());
          for (const glm::vec2 c :
               {glm::vec2(-1, -1), {1, -1}, {1, 1}, {-1, 1}}) {
            ModelVertex vertex;
            vertex.position = 0.5f * (n + u * c.x + v * c.y);
            vertex.normal = n;
            vertex.uv = c * 0.5f + 0.5f;
            vertices.push_back(vertex);
          }
          for (const uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
            indices.push_back(base + i);
        }
      }
      return MeshGeometry::Create(std::move(vertices), std::move(indices));
    }();
    return box;
  }

  kEntityId AddBox(glm::vec3 position, glm::vec3 scale,
                   const RenderMaterial& material, uint16_t blend_order = 16384,
                   int layer = 0) {
    RenderDraw draw;
    draw.geometry = Box();
    RenderMesh mesh;
    mesh.blend_order = blend_order;
    mesh.draws.push_back(std::move(draw));
    mesh.materials.push_back(material);
    mesh.ComputeBounds();
    const kEntityId entity = object_manager_->NewObject();
    Transform xform(position);
    xform.SetScale(scale);
    xform.SnapInterpolation();
    object_manager_->AddProperty(entity, std::move(xform));
    object_manager_->AddProperty(entity, std::move(mesh));
    NodeInfo info;
    info.layer = layer;
    object_manager_->AddProperty(entity, std::move(info));
    return entity;
  }

 private:
  std::function<void(ShapesScene&)> build_;
};

RenderMaterial Plain(glm::vec3 color) {
  RenderMaterial material;
  material.color = glm::vec4(color, 1.0f);
  material.smoothness = 0.0f;
  return material;
}

// Draws the scene a few times and returns a sampler: (x, y) in [0, 1] from the
// top-left corner to the color there.
std::function<glm::vec3(float, float)> Picture(
    RenderPipelineType pipeline, std::function<void(ShapesScene&)> build) {
  DefaultApplication app("BGFX Shapes", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto scene = std::make_unique<ShapesScene>(std::move(build));
  scene->settings_.pipeline = pipeline;
  app.SetGameScene(std::move(scene));
  EXPECT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);
  auto pixels = std::make_shared<std::vector<uint8_t>>();
  int w = 0, h = 0;
  std::string why;
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(app.RenderScenePixelsNow(pixels.get(), &w, &h, &why)) << why;
  }
  return [pixels, w, h](float x, float y) {
    const int px = std::clamp(static_cast<int>(x * w), 0, w - 1);
    const int py = std::clamp(static_cast<int>(y * h), 0, h - 1);
    const uint8_t* p = pixels->data() + (size_t(py) * w + px) * 4;
    return glm::vec3(p[0], p[1], p[2]);
  };
}

class BothPipelinesTest : public testing::TestWithParam<RenderPipelineType> {};
INSTANTIATE_TEST_SUITE_P(Renderer, BothPipelinesTest,
                         testing::Values(RenderPipelineType::kDeferred,
                                         RenderPipelineType::kForwardPlus),
                         [](const auto& info) {
                           return info.param == RenderPipelineType::kDeferred
                                      ? "Deferred"
                                      : "ForwardPlus";
                         });

// A floor seen from above with a box hovering over its left half.
void FloorUnderABox(ShapesScene& scene) {
  scene.PlaceCamera(glm::vec3(0.0f, 8.0f, 0.0f), glm::vec3(-90.0f, 0.0f, 0.0f));
  scene.AddBox({0.0f, -0.5f, 0.0f}, {20.0f, 1.0f, 20.0f},
               Plain(glm::vec3(0.8f)));
  scene.AddBox({-3.0f, 2.0f, 0.0f}, {1.5f, 0.2f, 1.5f}, Plain(glm::vec3(0.8f)));
}

TEST_P(BothPipelinesTest, SunCastsAShadowWhereItFalls) {
  const auto at = Picture(GetParam(), [](ShapesScene& scene) {
    FloorUnderABox(scene);
    scene.GetLighting().ambient = scene.GetLighting().ambient_ground =
        glm::vec3(0.05f);
    scene.GetLighting().color = glm::vec3(0.5f);
    scene.GetLighting().direction =
        glm::normalize(glm::vec3(1.5f, -1.0f, 0.0f));
  });
  // The box is 2 up, so its shadow lands 3 to the right: the picture's middle.
  EXPECT_GT(at(0.85f, 0.5f).r, at(0.5f, 0.5f).r + 40.0f);
  EXPECT_GT(at(0.5f, 0.85f).r, at(0.5f, 0.5f).r + 40.0f);
}

TEST_P(BothPipelinesTest, PointLightCastsAShadow) {
  for (const int shadows : {0, 2}) {
    const auto at = Picture(GetParam(), [shadows](ShapesScene& scene) {
      FloorUnderABox(scene);
      scene.GetLighting().ambient = scene.GetLighting().ambient_ground =
          glm::vec3(0.02f);
      PointLightData light;
      light.position = glm::vec3(-6.0f, 4.0f, 0.0f);
      light.color = glm::vec3(20.0f);
      light.range = 30.0f;
      light.shadows = shadows;
      scene.GetLighting().point_lights.push_back(light);
    });
    // From the light over the box, the shadow also ends up in the middle.
    const float shaded = at(0.5f, 0.5f).r;
    const float lit = at(0.5f, 0.8f).r;
    if (shadows) {
      EXPECT_GT(lit, shaded + 40.0f);
    } else {
      EXPECT_LT(std::abs(lit - shaded), 40.0f);
    }
  }
}

TEST_P(BothPipelinesTest, InstancingKeepsMaterialsThatDifferOnlyInOffset) {
  auto halves = std::make_shared<ImageData>();
  halves->width = 2;
  halves->height = 1;
  halves->pixels = {255, 0, 0, 255, 0, 0, 255, 255};
  const auto at = Picture(GetParam(), [&](ShapesScene& scene) {
    for (int i = 0; i < 2; ++i) {
      RenderMaterial material = Plain(glm::vec3(1.0f));
      material.unlit = false;
      material.texture = halves;
      material.tiling = glm::vec2(0.0f);
      material.offset = glm::vec2(i == 0 ? 0.25f : 0.75f, 0.5f);
      scene.AddBox({i * 3.0f - 1.5f, 0.0f, 0.0f}, glm::vec3(2.0f), material);
    }
  });
  EXPECT_GT(at(0.25f, 0.5f).r, at(0.25f, 0.5f).b + 60.0f);
  EXPECT_GT(at(0.75f, 0.5f).b, at(0.75f, 0.5f).r + 60.0f);
}

TEST_P(BothPipelinesTest, MirroredAndPartlyHiddenMeshesAreDrawn) {
  const auto at = Picture(GetParam(), [](ShapesScene& scene) {
    // A mirrored box, and a wide one whose middle hides behind a small one.
    scene.AddBox({-1.8f, 1.2f, 0.0f}, {-1.2f, 1.2f, 1.2f},
                 Plain({0.0f, 1.0f, 0.0f}));
    scene.AddBox({0.0f, -1.2f, -1.0f}, {5.0f, 1.2f, 0.2f},
                 Plain({1.0f, 0.0f, 0.0f}));
    scene.AddBox({0.0f, -1.0f, 1.0f}, {1.2f, 1.6f, 0.2f},
                 Plain({0.0f, 0.0f, 1.0f}));
  });
  EXPECT_GT(at(0.2f, 0.3f).g, 60.0f);
  EXPECT_GT(at(0.2f, 0.68f).r, 60.0f);
  EXPECT_GT(at(0.5f, 0.68f).b, 60.0f);
}

TEST_P(BothPipelinesTest, BlendOrderHoldsAcrossDifferentShaders) {
  const auto at = Picture(GetParam(), [](ShapesScene& scene) {
    // Lit and unlit materials use different shaders; the last one wins.
    for (int i = 0; i < 4; ++i) {
      RenderMaterial material =
          Plain(i == 3 ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0));
      material.transparent = true;
      material.unlit = i % 2 == 1;
      material.color.a = 0.95f;
      scene.AddBox(glm::vec3(0.0f), glm::vec3(2.0f), material,
                   static_cast<uint16_t>(16384 + (i == 3 ? 9 : i)));
    }
  });
  EXPECT_GT(at(0.5f, 0.5f).g, at(0.5f, 0.5f).r + 60.0f);
}

TEST_P(BothPipelinesTest, CameraDrawsOnlyTheLayersInItsMask) {
  const auto at = Picture(GetParam(), [](ShapesScene& scene) {
    scene.AddBox({-1.5f, 0.0f, 0.0f}, glm::vec3(2.0f), Plain(glm::vec3(1.0f)),
                 16384, 3);
    scene.AddBox({1.5f, 0.0f, 0.0f}, glm::vec3(2.0f), Plain(glm::vec3(1.0f)),
                 16384, 5);
    scene.culling_mask_ = 1u << 5;
  });
  EXPECT_LT(at(0.25f, 0.5f).r, 20.0f);
  EXPECT_GT(at(0.75f, 0.5f).r, 60.0f);
}

TEST_P(BothPipelinesTest, RemovingLastPointLightClearsClusteredLight) {
  DefaultApplication app("BGFX Zero Point Lights", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  auto owned = std::make_unique<SmokeScene>();
  SmokeScene* scene = owned.get();
  scene->settings_.pipeline = GetParam();
  scene->settings_.anti_aliasing = RenderSettings::AntiAliasing::kNone;
  scene->settings_.soft_shadows = false;
  scene->settings_.gi_enabled = false;
  scene->settings_.gi_auto_bake = false;
  app.SetGameScene(std::move(owned));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  // Dark ambient & no sun so the point light is the sole source of light.
  auto& lighting = scene->GetLighting();
  lighting.color = glm::vec3(0.0f);
  lighting.ambient = glm::vec3(0.0f);
  lighting.ambient_ground = glm::vec3(0.0f);
  PointLightData pl;
  pl.position = glm::vec3(0.0f, 0.0f, 2.0f);
  pl.color = glm::vec3(8.0f, 8.0f, 8.0f);
  pl.range = 10.0f;
  lighting.point_lights.push_back(pl);

  std::vector<uint8_t> lit_px, dark_px;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&lit_px, &w, &h, &why)) << why;
  const auto lit_c = SampleCenter(lit_px, w, h);
  EXPECT_GT(lit_c[0], 60) << "quad should be brightly lit by point light";

  // Remove the last point light; clustered light buffers must not leak ghost
  // light from the previous frame.
  lighting.point_lights.clear();
  ASSERT_TRUE(app.RenderScenePixelsNow(&dark_px, &w, &h, &why)) << why;
  const auto dark_c = SampleCenter(dark_px, w, h);
  EXPECT_LT(dark_c[0], 15)
      << "quad stayed lit after removing the last point light";
}

TEST_P(BothPipelinesTest, NearestTextureFilterKeepsCrispTexelBoundary) {
  // 2x1 texture: left texel pure red, right texel pure blue.
  auto make_checker = [] {
    std::vector<uint8_t> px = {
        255, 0, 0,   255,  // left: red
        0,   0, 255, 255,  // right: blue
    };
    return ImageData::FromPixels(2, 1, std::move(px), "checker_2x1");
  };
  auto shared_image = make_checker();

  // Draw the SAME ImageData on two stacked quads centered at x = 0:
  // top quad uses Nearest, bottom quad uses Linear.
  // Both cache cleanly without colliding in BgfxResourceCache.
  const auto at = Picture(GetParam(), [&](ShapesScene& scene) {
    RenderMaterial nearest_mat;
    nearest_mat.unlit = true;
    nearest_mat.texture = shared_image;
    nearest_mat.wrap_s = 1;
    nearest_mat.wrap_t = 1;
    nearest_mat.texture_filter = TextureFilterMode::kNearest;
    scene.AddBox({0.0f, 1.0f, 0.0f}, {3.0f, 1.5f, 0.1f}, nearest_mat);

    RenderMaterial linear_mat = nearest_mat;
    linear_mat.texture_filter = TextureFilterMode::kLinear;
    scene.AddBox({0.0f, -1.0f, 0.0f}, {3.0f, 1.5f, 0.1f}, linear_mat);
  });

  // Just left and right of the exact center seam (x = 0.5) on the Nearest quad:
  // texel boundary stays crisp with zero red/blue blending.
  const glm::vec3 near_left = at(0.46f, 0.25f);
  EXPECT_GT(near_left.r, 180.0f);
  EXPECT_LT(near_left.b, 30.0f);
  EXPECT_GT(near_left.r, near_left.b + 140.0f);

  const glm::vec3 near_right = at(0.54f, 0.25f);
  EXPECT_GT(near_right.b, 180.0f);
  EXPECT_LT(near_right.r, 30.0f);
  EXPECT_GT(near_right.b, near_right.r + 140.0f);

  // At the center seam (x = 0.5) of the Linear quad, red and blue blend.
  const glm::vec3 lin_center = at(0.50f, 0.75f);
  EXPECT_GT(lin_center.r, 60.0f);
  EXPECT_GT(lin_center.b, 60.0f);
}

}  // namespace
