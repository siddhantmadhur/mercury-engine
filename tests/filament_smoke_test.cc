// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <filament/Color.h>
#include <filament/RenderableManager.h>
#include <utils/EntityManager.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "application/default_application.h"
#include "application/filament/filament_ui.h"
#include "application/filament_application.h"
#include "components/components.h"
#include "os/process.h"
#include "project/map.h"
#include "project/project.h"
#include "properties/camera.h"
#include "properties/model.h"
#include "properties/render_mesh.h"
#include "properties/transform.h"
#include "scene/map_scene.h"
#include "scene/scene.h"

using namespace Mercury;

namespace {

class SmokeScene : public GameScene {
 public:
  RenderSettings GetRenderSettings() const override { return settings_; }
  RenderSettings settings_;

  kEntityId quad_ = entt::null;

  void OnStart() override {
    SetClearColor(glm::vec4(0.05f, 0.1f, 0.25f, 1.0f));
    GetLighting().direction = glm::normalize(glm::vec3(-0.3f, -1.0f, -0.5f));
    GetLighting().color = glm::vec3(1.0f);
    GetLighting().ambient = glm::vec3(0.35f);

    if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
      cam->SetUseObjectRotation(true);
    }
    if (auto* cam_xform =
            object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
      cam_xform->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));
      cam_xform->CaptureTickSnapshot();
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
    const kEntityId quad = quad_;
    Transform xform(glm::vec3(0.0f));
    xform.CaptureTickSnapshot();
    object_manager_->AddProperty(quad, std::move(xform));
    object_manager_->AddProperty(quad, std::move(mesh));
  }
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}
};

// Transparent sprites at the same depth, differing only in sorting order.
class SortedSpritesScene : public GameScene {
 public:
  RenderSettings GetRenderSettings() const override { return settings_; }
  RenderSettings settings_;
  std::vector<kEntityId> sprites;

  void OnStart() override {
    if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
      cam->SetUseObjectRotation(true);
    }
    if (auto* xform =
            object_manager_->GetProperty<Transform>(GetPlayerCamera())) {
      xform->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));
      xform->CaptureTickSnapshot();
    }
    AddSprite(-1);
    AddSprite(0);
    AddSprite(5);
  }
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}

 private:
  void AddSprite(int sorting_order) {
    std::vector<ModelVertex> vertices(4);
    const glm::vec2 corners[4] = {{1, 1}, {1, -1}, {-1, -1}, {-1, 1}};
    for (int i = 0; i < 4; i++) {
      vertices[i].position = glm::vec3(corners[i] * 0.5f, 0.0f);
      vertices[i].uv = (corners[i] + glm::vec2(1.0f)) * 0.5f;
    }
    RenderMaterial material;
    material.color = glm::vec4(0.8f, 0.5f, 0.2f, 0.8f);
    material.unlit = true;
    material.transparent = true;

    RenderDraw draw;
    draw.geometry =
        MeshGeometry::Create(std::move(vertices), {0, 3, 1, 1, 3, 2});
    RenderMesh mesh;
    mesh.blend_order = static_cast<uint16_t>(sorting_order + 16384);
    mesh.draws.push_back(std::move(draw));
    mesh.materials.push_back(std::move(material));
    mesh.ComputeBounds();

    const kEntityId entity = object_manager_->NewObject();
    Transform xform(glm::vec3(0.0f));
    xform.CaptureTickSnapshot();
    object_manager_->AddProperty(entity, std::move(xform));
    object_manager_->AddProperty(entity, std::move(mesh));
    sprites.push_back(entity);
  }
};

constexpr int kWidth = 128;
constexpr int kHeight = 128;

struct RenderResult {
  std::vector<uint8_t> pixels;
  filament::math::float2 dynamic_scale{1.0f, 1.0f};
};

// Steps the app until `done()` is true or `timeout` elapses. The renderer skips
// frames while the GPU drains queued work, which takes seconds on a software
// rasterizer, so a wait must count wall-clock time, not iterations or frames.
template <typename Done>
bool StepUntil(DefaultApplication& app, std::chrono::milliseconds timeout,
               Done done) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    app.StepFrame();
    if (auto* engine = app.GetEngine()) {
      engine->flushAndWait();
    }
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

// Renders the smoke scene with `settings` and returns the pixels after a few
// extra frames (so TAA history runs) plus the dynamic resolution scale
// Filament applied to the scene viewport.
void RenderSmokeScene(const RenderSettings& settings, RenderResult& result) {
  DefaultApplication app("Filament Smoke", kWidth, kHeight);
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
  // Debug builds can take a while to present the first offscreen frame under
  // load, so allow a generous wall-clock budget rather than a fixed count.
  const bool got_pixels = StepUntil(app, std::chrono::seconds(60), [&] {
    return app.CopyScenePixels(width, height, pixels, &frame_id) &&
           frame_id > 0;
  });

  ASSERT_TRUE(got_pixels);
  // Let the TAA history (and the dynamic resolution controller) settle.
  for (int i = 0; i < 5; i++) {
    app.StepFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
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
    if (i % 4 == 3) continue;  // alpha
    sum += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    count++;
  }
  return count ? sum / static_cast<double>(count) : 0.0;
}

RenderSettings MakeSettings(RenderSettings::AntiAliasing aa, bool fsr) {
  RenderSettings settings;
  settings.anti_aliasing = aa;
  settings.fsr = fsr;
  settings.render_scale = 0.5f;
  return settings;
}

TEST(FilamentSmokeTest, HeadlessOffscreenRenderIsNonUniform) {
  RenderResult result;
  RenderSmokeScene(RenderSettings{}, result);
  ExpectNonUniform(result.pixels);
}

// The on-demand capture path must work without a single StepFrame/presented
// frame, the way capture_viewport needs it to when the editor is minimized.
TEST(FilamentSmokeTest, RenderScenePixelsNowWithoutAPresentedFrame) {
  DefaultApplication app("Filament Offscreen Capture", kWidth, kHeight);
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

TEST(FilamentSmokeTest, FxaaRendersFullSizeFrame) {
  RenderResult result;
  RenderSmokeScene(MakeSettings(RenderSettings::AntiAliasing::kFxaa, false),
                   result);
  ExpectNonUniform(result.pixels);
}

TEST(FilamentSmokeTest, TaaWithFsrRendersFullSizeFrame) {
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

TEST(FilamentSmokeTest, FsrChangesThePixels) {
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

// A closed room (red wall at -X, blue at +X, grey elsewhere) around a smooth
// metal sphere, lit by a LightProbeVolume at the room's center. The sphere
// has nothing but the probe's capture to reflect, so its left side must show
// the red wall and its right side the blue one.
class ProbeRoomScene : public GameScene {
 public:
  RenderSettings GetRenderSettings() const override {
    RenderSettings settings;
    settings.anti_aliasing = RenderSettings::AntiAliasing::kNone;
    return settings;
  }

  void OnStart() override {
    SetClearColor(glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    SceneLighting& lighting = GetLighting();
    lighting.direction = glm::normalize(glm::vec3(-0.2f, -1.0f, -0.3f));
    lighting.color = glm::vec3(1.0f);
    // The ambient light only reaches the final image through the probe's
    // bounces, so make it strong.
    lighting.ambient = glm::vec3(1.0f);
    lighting.ambient_ground = glm::vec3(1.0f);
    lighting.probes.enabled = true;
    lighting.probes.placed = true;
    // Above the sphere, so the capture sees the room and not the sphere.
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
      cam_xform->CaptureTickSnapshot();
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
    // Counter-clockwise as seen along the normal.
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
    for (int ring = 0; ring <= kRings; ring++) {
      const float phi = glm::pi<float>() * ring / kRings;
      for (int seg = 0; seg <= kSegments; seg++) {
        const float theta = 2.0f * glm::pi<float>() * seg / kSegments;
        const glm::vec3 n(std::sin(phi) * std::cos(theta), std::cos(phi),
                          std::sin(phi) * std::sin(theta));
        ModelVertex vertex;
        vertex.position = n * radius;
        vertex.normal = n;
        vertex.tangent =
            glm::vec4(-std::sin(theta), 0.0f, std::cos(theta), 1.0f);
        vertex.uv = glm::vec2(static_cast<float>(seg) / kSegments,
                              static_cast<float>(ring) / kRings);
        vertices.push_back(vertex);
      }
    }
    for (int ring = 0; ring < kRings; ring++) {
      for (int seg = 0; seg < kSegments; seg++) {
        const uint32_t a = ring * (kSegments + 1) + seg;
        const uint32_t b = a + kSegments + 1;
        indices.insert(indices.end(), {a, b, a + 1, a + 1, b, b + 1});
      }
    }
    RenderMaterial material;
    material.color = glm::vec4(1.0f);
    material.metallic = 1.0f;
    material.smoothness = 0.98f;
    material.double_sided = true;
    AddMesh(std::move(vertices), std::move(indices), material);
  }
};

// Reads the uploaded baseColor of the scene's first renderable.
std::optional<filament::math::float4> FirstBaseColor(filament::Engine* engine,
                                                     filament::Scene* scene) {
  if (!engine || !scene) return std::nullopt;
  auto& manager = engine->getRenderableManager();
  std::optional<filament::math::float4> found;
  scene->forEach([&](utils::Entity entity) {
    if (found || !manager.hasComponent(entity)) return;
    if (auto* material =
            manager.getMaterialInstanceAt(manager.getInstance(entity), 0)) {
      found = material->getParameter<filament::math::float4>("baseColor");
    }
  });
  return found;
}

bool Near(const filament::math::float4& a, const filament::math::float4& b) {
  return glm::length(glm::vec4(a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w)) <
         1e-4f;
}

}  // namespace

TEST(FilamentSmokeTest, RevisionUpdatesBaseColorWithoutRebuilding) {
  constexpr int kSize = 128;
  DefaultApplication app("Filament Revision", kSize, kSize);
  app.EnableHeadlessMode(true);
  auto game = std::make_unique<SmokeScene>();
  SmokeScene* game_ptr = game.get();
  app.SetGameScene(std::move(game));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kSize, kSize);

  filament::Engine* engine = app.GetEngine();
  filament::Scene* scene = app.GetScene();
  ASSERT_TRUE(StepUntil(app, std::chrono::seconds(60), [&] {
    return FirstBaseColor(engine, scene).has_value();
  }));
  const auto original = *FirstBaseColor(engine, scene);

  ASSERT_TRUE(game_ptr->GetRegistry().valid(game_ptr->quad_));
  RenderMesh* mesh =
      game_ptr->GetRegistry().try_get<RenderMesh>(game_ptr->quad_);
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->revision, 0u);
  const glm::vec4 changed(0.1f, 0.2f, 0.3f, 0.5f);
  mesh->materials[0].color = changed;
  mesh->revision++;
  // Nothing reaches Filament until SyncScene sees the new revision.
  EXPECT_TRUE(Near(*FirstBaseColor(engine, scene), original));

  const filament::LinearColor linear = filament::Color::toLinear(
      filament::sRGBColor{changed.r, changed.g, changed.b});
  const filament::math::float4 expected{linear.r, linear.g, linear.b,
                                        changed.a};
  ASSERT_TRUE(StepUntil(app, std::chrono::seconds(60), [&] {
    const auto current = FirstBaseColor(engine, scene);
    return current && Near(*current, expected);
  }));
}

TEST(FilamentSmokeTest, EqualDepthSpritesUseGlobalBlendOrder) {
  constexpr int kSize = 128;
  DefaultApplication app("Filament Sorting", kSize, kSize);
  app.EnableHeadlessMode(true);
  auto game = std::make_unique<SortedSpritesScene>();
  SortedSpritesScene* game_ptr = game.get();
  app.SetGameScene(std::move(game));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kSize, kSize);

  filament::Scene* scene = app.GetScene();
  auto& manager = app.GetEngine()->getRenderableManager();
  auto collect = [&]() {
    std::vector<uint16_t> orders;
    scene->forEach([&](utils::Entity entity) {
      if (!manager.hasComponent(entity)) return;
      const auto instance = manager.getInstance(entity);
      if (!manager.isGlobalBlendOrderEnabledAt(instance, 0)) return;
      orders.push_back(manager.getBlendOrderAt(instance, 0));
    });
    return orders;
  };

  ASSERT_TRUE(StepUntil(app, std::chrono::seconds(60),
                        [&] { return collect().size() == 3; }));
  // Only the low 15 bits affect drawing. -1, 0 and 5 map to 16383, 16384
  // and 16389, so higher sorting orders really draw later.
  auto effective = [&]() {
    std::vector<int> values;
    for (uint16_t order : collect()) values.push_back(order & 0x7fff);
    std::sort(values.begin(), values.end());
    return values;
  };
  const auto orders = effective();
  ASSERT_EQ(orders.size(), 3u);
  EXPECT_LT(orders[0], orders[1]);
  EXPECT_LT(orders[1], orders[2]);
  EXPECT_EQ(orders, (std::vector<int>{16383, 16384, 16389}));

  // A runtime sorting-order change reaches the existing renderable.
  ASSERT_EQ(game_ptr->sprites.size(), 3u);
  RenderMesh* mesh =
      game_ptr->GetRegistry().try_get<RenderMesh>(game_ptr->sprites[2]);
  ASSERT_NE(mesh, nullptr);
  mesh->blend_order = static_cast<uint16_t>(16384 + 9);
  mesh->revision++;
  ASSERT_TRUE(StepUntil(app, std::chrono::seconds(60), [&] {
    const auto changed = effective();
    return changed == std::vector<int>{16383, 16384, 16393};
  }));
}

TEST(FilamentSmokeTest, ProbeCaptureLightsAndReflectsTheRoom) {
  constexpr int kSize = 128;
  DefaultApplication app("Filament Probe", kSize, kSize);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<ProbeRoomScene>());
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kSize, kSize);

  // The probe is captured a few frames after the scene loads; wait for a
  // frame well after that.
  int width = 0;
  int height = 0;
  uint64_t frame_id = 0;
  std::vector<uint8_t> pixels;
  // The capture is cheap to submit but its twelve queued faces take seconds to
  // drain on a software rasterizer; frames are skipped meanwhile, so wait on
  // wall-clock time rather than an iteration count.
  const bool got_pixels = StepUntil(app, std::chrono::seconds(60), [&] {
    return app.CopyScenePixels(width, height, pixels, &frame_id) &&
           frame_id >= 20;
  });
  ASSERT_TRUE(got_pixels);
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kSize) * kSize * 4);

  // Mean color of a patch around (cx, cy).
  auto patch = [&](int cx, int cy, int half) {
    glm::vec3 sum(0.0f);
    int count = 0;
    for (int y = cy - half; y <= cy + half; y++) {
      for (int x = cx - half; x <= cx + half; x++) {
        const size_t i = (static_cast<size_t>(y) * kSize + x) * 4;
        sum += glm::vec3(pixels[i], pixels[i + 1], pixels[i + 2]);
        count++;
      }
    }
    return sum / static_cast<float>(count);
  };
  // The sphere fills the middle of the frame; its left and right flanks
  // mirror the -X and +X walls.
  const glm::vec3 left = patch(kSize / 2 - 22, kSize / 2, 4);
  const glm::vec3 right = patch(kSize / 2 + 22, kSize / 2, 4);
  EXPECT_GT(left.r, left.b + 15.0f)
      << "left flank should reflect the red wall: " << left.r << "," << left.g
      << "," << left.b;
  EXPECT_GT(right.b, right.r + 15.0f)
      << "right flank should reflect the blue wall: " << right.r << ","
      << right.g << "," << right.b;
  // Lit by the probe, not black.
  EXPECT_GT(glm::max(left.r, right.b), 40.0f);
}

TEST(FilamentSmokeTest, UiRendererReusesStaticFramesAndFreesEntities) {
  constexpr int kSize = 64;
  DefaultApplication app("Filament UI Entities", kSize, kSize);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::make_unique<SmokeScene>());
  ASSERT_TRUE(app.StartHosted());

  filament::Engine* engine = app.GetEngine();
  ASSERT_NE(engine, nullptr);

  fil::FilamentUiRenderer ui;
  ASSERT_TRUE(ui.Init(engine));

  UI::UIDrawData data;
  data.target_size = {kSize, kSize};
  data.vertices.resize(4);
  data.vertices[0].position = {0.0f, 0.0f};
  data.vertices[1].position = {32.0f, 0.0f};
  data.vertices[2].position = {32.0f, 32.0f};
  data.vertices[3].position = {0.0f, 32.0f};
  for (auto& v : data.vertices) v.color = 0xffffffffu;
  data.indices = {0, 1, 2, 0, 2, 3};
  data.commands.push_back({0, {0, 0, kSize, kSize}, 0, 6});

  auto& em = utils::EntityManager::get();
  const size_t baseline_entities = em.getEntityCount();

  ui.Prepare(engine, data);
  ASSERT_EQ(ui.scene()->getRenderableCount(), 1u);
  EXPECT_EQ(em.getEntityCount(), baseline_entities + 1);

  std::vector<utils::Entity> initial_entities;
  ui.scene()->forEach([&](utils::Entity e) { initial_entities.push_back(e); });
  ASSERT_EQ(initial_entities.size(), 1u);

  // Unchanged draw data across thousands of frames must keep the same
  // renderable entity without churning EntityManager.
  for (int i = 0; i < 5000; i++) {
    ui.Prepare(engine, data);
  }
  EXPECT_EQ(em.getEntityCount(), baseline_entities + 1);
  std::vector<utils::Entity> after_static_entities;
  ui.scene()->forEach(
      [&](utils::Entity e) { after_static_entities.push_back(e); });
  EXPECT_EQ(after_static_entities, initial_entities);

  // Repeated UI rebuilds beyond EntityManager's 17-bit index capacity must
  // recycle entities cleanly instead of exhausting the table.
  UI::UIDrawData batch;
  batch.target_size = {kSize, kSize};
  batch.vertices = data.vertices;
  batch.indices = data.indices;
  for (int i = 0; i < 100; i++) {
    batch.commands.push_back({0, {0, 0, kSize, kSize}, 0, 6});
  }
  for (int i = 0; i < 2000; i++) {
    batch.vertices[0].position.x = static_cast<float>(i % 16);
    ui.Prepare(engine, batch);
    em.advanceEpoch();
    ASSERT_EQ(ui.scene()->getRenderableCount(), 100u);
  }
  EXPECT_EQ(em.getEntityCount(), baseline_entities + 100);

  // Clearing UI releases every renderable entity back to baseline.
  ui.Prepare(engine, UI::UIDrawData{});
  EXPECT_EQ(ui.scene()->getRenderableCount(), 0u);
  EXPECT_EQ(em.getEntityCount(), baseline_entities);

  // Flush 3+ frames so deferred garbage materials are destroyed before
  // Shutdown.
  for (int i = 0; i < 4; i++) {
    ui.Prepare(engine, UI::UIDrawData{});
  }
  ui.Shutdown(engine);
  EXPECT_EQ(em.getEntityCount(), baseline_entities);
}

namespace {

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

}  // namespace

// Regression for #576: on fast headless scenes, FrameSkipper skips frames
// while the first GPU frames compile/drain, so an input-script capture must
// flush and render offscreen instead of being dropped before `quit`.
TEST(FilamentSmokeTest, HeadlessInputScriptCaptureWritesPngBeforeQuit) {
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

// Regression for #576: MERCURY_CAPTURE + MERCURY_CAPTURE_FRAME +
// MERCURY_CAPTURE_QUIT=1 must not spin skipped headless frames past a fast
// map's frame budget without rendering and writing the PNG.
TEST(FilamentSmokeTest, HeadlessEnvCaptureWritesPngAndQuits) {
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

void ExpectValidMp4(const std::filesystem::path& file) {
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::is_regular_file(file, ec)) << file;
  ASSERT_GT(std::filesystem::file_size(file, ec), 128u) << file;
  std::ifstream in(file, std::ios::binary);
  ASSERT_TRUE(in) << file;
  std::array<char, 12> header{};
  in.read(header.data(), header.size());
  ASSERT_EQ(in.gcount(), 12) << file;
  // ISO Base Media / MP4 files start with a size + "ftyp" box.
  EXPECT_EQ(std::string(header.data() + 4, 4), "ftyp") << file;
}

TEST(FilamentSmokeTest, HeadlessFfmpegRecordsLowRes30FpsClip) {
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

TEST(FilamentSmokeTest, HeadlessEnvRecordWritesMp4AndQuits) {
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

TEST(FilamentSmokeTest, SdfTextAndUnlitRenderWithSoftShadowsWithoutAbort) {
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
        cam_t->CaptureTickSnapshot();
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

TEST(FilamentSmokeTest, RelativeInputScriptResolvesAgainstProjectRoot) {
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

TEST(FilamentSmokeTest, MeshRendererSetModelRebuildsFilamentProxyAcrossSwaps) {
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
    const size_t idx = (static_cast<size_t>(h / 2) * static_cast<size_t>(w) +
                        static_cast<size_t>(w / 2)) *
                       4;
    if (idx + 2 >= rgba.size()) return {0, 0, 0};
    return {rgba[idx], rgba[idx + 1], rgba[idx + 2]};
  };

  GameObject target = scene_ptr->Find("Target");
  ASSERT_TRUE(target.IsValid());
  auto* mr = target.GetComponent<MeshRenderer>();
  ASSERT_NE(mr, nullptr);
  auto* rm = scene_ptr->Objects().GetProperty<RenderMesh>(target.GetEntity());
  ASSERT_NE(rm, nullptr);
  EXPECT_EQ(rm->structure_revision, 0u);

  const auto c0 = sample_center();
  EXPECT_GT(c0[0], c0[1] + 80);

  mr->SetModel("res://green.obj");
  EXPECT_EQ(rm->structure_revision, 1u);
  EXPECT_EQ(rm->revision, 1u);
  const auto c1 = sample_center();
  EXPECT_GT(c1[1], c1[0] + 80);

  mr->SetModel("res://red.obj");
  EXPECT_EQ(rm->structure_revision, 2u);
  EXPECT_EQ(rm->revision, 2u);
  const auto c2 = sample_center();
  EXPECT_GT(c2[0], c2[1] + 80);
}

TEST(FilamentSmokeTest, LightingOverhaulPipelineRendersProbesFlamesAndGI) {
  RegisterBuiltinTypes();
  ScopedTempDir tmp("mercury_lighting_overhaul_smoke");
  const std::filesystem::path proj_dir = tmp.path() / "proj";
  std::filesystem::create_directories(proj_dir / "maps");

  auto project = Project::Create(proj_dir / "lit.mproj", "LitTest");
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
         << "[[node]]\nname = \"Sun\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"Floor\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"Roof\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"MetalSphere\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"BrazierLight\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"BrazierFlame\"\nparent = \".\"\n\n"
         << "[[node]]\nname = \"RoomProbe\"\nparent = \".\"\n\n"
         << "[[component]]\nnode = \".\"\ntype = \"Transform\"\n\n"
         << "[[component]]\nnode = \"Camera\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [0.0, 2.0, 6.0] }\n\n"
         << "[[component]]\nnode = \"Camera\"\ntype = \"Camera\"\n\n"
         << "[[component]]\nnode = \"Sun\"\ntype = \"Transform\"\n"
         << "[component.props]\nrotation = { vec3 = [-35.0, -45.0, 0.0] }\n\n"
         << "[[component]]\nnode = \"Sun\"\ntype = \"DirectionalLight\"\n"
         << "[component.props]\nintensity = 3.0\nangular_radius = 1.5\n\n"
         << "[[component]]\nnode = \"Floor\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [0.0, -0.5, 0.0] }\n"
         << "scale = { vec3 = [12.0, 0.5, 12.0] }\n\n"
         << "[[component]]\nnode = \"Floor\"\ntype = \"MeshRenderer\"\n"
         << "[component.props]\nmesh = \"cube\"\n\n"
         << "[[component]]\nnode = \"Roof\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [0.0, 4.5, 0.0] }\n"
         << "scale = { vec3 = [12.0, 0.5, 12.0] }\n\n"
         << "[[component]]\nnode = \"Roof\"\ntype = \"MeshRenderer\"\n"
         << "[component.props]\nmesh = \"cube\"\n\n"
         << "[[component]]\nnode = \"MetalSphere\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [0.0, 1.5, 0.0] }\n\n"
         << "[[component]]\nnode = \"MetalSphere\"\ntype = \"MeshRenderer\"\n"
         << "[component.props]\nmesh = \"sphere\"\nmetallic = 0.95\n"
         << "smoothness = 0.85\n\n"
         << "[[component]]\nnode = \"BrazierLight\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [-2.0, 1.5, 1.0] }\n\n"
         << "[[component]]\nnode = \"BrazierLight\"\ntype = \"PointLight\"\n"
         << "[component.props]\ncolor = { color = [1.0, 0.55, 0.2, 1.0] }\n"
         << "intensity = 4.0\nrange = 10.0\nshadows = \"soft\"\n"
         << "flicker_intensity = 0.2\nflicker_speed = 6.0\n\n"
         << "[[component]]\nnode = \"BrazierFlame\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [-2.0, 1.2, 1.0] }\n\n"
         << "[[component]]\nnode = \"BrazierFlame\"\ntype = \"FlameEffect\"\n"
         << "[component.props]\nintensity = 5.0\n\n"
         << "[[component]]\nnode = \"RoomProbe\"\ntype = \"Transform\"\n"
         << "[component.props]\nposition = { vec3 = [0.0, 2.0, 0.0] }\n\n"
         << "[[component]]\nnode = \"RoomProbe\"\ntype = \"ReflectionProbe\"\n"
         << "[component.props]\nsize = { vec3 = [12.0, 6.0, 12.0] }\n";
  }

  Map map;
  std::string load_error;
  ASSERT_TRUE(map.Load(main_map_path, &load_error)) << load_error;
  auto scene = std::make_unique<MapScene>(project, MapScene::Mode::kPlay);
  scene->Instantiate(map);
  DefaultApplication app("Lighting Overhaul Smoke", kWidth, kHeight);
  app.EnableHeadlessMode(true);
  app.SetGameScene(std::move(scene));
  ASSERT_TRUE(app.StartHosted());
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(kWidth, kHeight);

  // Step enough frames for GI bake + local reflection probe settle & capture +
  // flame/flicker animation + auto-exposure updates.
  for (int i = 0; i < 12; i++) app.StepFrame();

  std::vector<uint8_t> rgba;
  int w = 0, h = 0;
  std::string why;
  ASSERT_TRUE(app.RenderScenePixelsNow(&rgba, &w, &h, &why)) << why;
  ASSERT_EQ(w, kWidth);
  ASSERT_EQ(h, kHeight);

  // Verify the rendered frame is non-uniform and non-black.
  uint8_t min_l = 255, max_l = 0;
  for (size_t i = 0; i + 2 < rgba.size(); i += 4) {
    const uint8_t l = static_cast<uint8_t>(
        (int(rgba[i]) + int(rgba[i + 1]) + int(rgba[i + 2])) / 3);
    min_l = std::min(min_l, l);
    max_l = std::max(max_l, l);
  }
  EXPECT_GT(int(max_l) - int(min_l), 20);

  // Exercise diagnostic view passes (Shadows Only, Cascades, Indirect GI,
  // World Normals) and confirm each renders cleanly without errors and
  // restores kLit.
  const DebugViewMode modes[] = {
      DebugViewMode::kShadowsOnly, DebugViewMode::kShadowCascades,
      DebugViewMode::kIndirectGi, DebugViewMode::kNormals,
      DebugViewMode::kLit,
  };
  std::vector<uint8_t> shadows_px, normals_px;
  for (DebugViewMode mode : modes) {
    app.SetDebugViewMode(mode);
    EXPECT_EQ(app.GetDebugViewMode(), mode);
    app.StepFrame();
    std::vector<uint8_t> dbg_rgba;
    ASSERT_TRUE(app.RenderScenePixelsNow(&dbg_rgba, &w, &h, &why))
        << DebugViewModeName(mode) << ": " << why;
    ASSERT_EQ(dbg_rgba.size(), size_t(kWidth) * kHeight * 4);
    if (mode == DebugViewMode::kShadowsOnly) shadows_px = dbg_rgba;
    if (mode == DebugViewMode::kNormals) normals_px = dbg_rgba;
  }
  EXPECT_NE(shadows_px, normals_px);
}
