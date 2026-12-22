// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "lighting/gi_baker.h"
#include "lighting/procedural_sky.h"
#include "project/project.h"
#include "properties/primitives.h"
#include "properties/render_mesh.h"
#include "properties/transform.h"
#include "scene/map_scene.h"
#include "test_cook_helper.h"
#include "test_env.h"

using namespace Mercury;

namespace {

// Writes a project whose [render] section is `render` and reads back the
// settings a MapScene reports for it.
RenderSettings SettingsFor(const std::string& render) {
  const Mercury::test::ScopedTempDir temp("mercury_render_settings_test");
  const auto& dir = temp.Path();
  {
    std::ofstream(dir / "test.mproj")
        << "[project]\nformat = 2\n\n"
           "[project.props]\nmain_map = \"res://maps/a.mmap\"\n"
           "name = \"Test\"\n"
        << (render.empty() ? "" : "\n[[render]]\n[render.props]\n" + render);
  }
  std::string error;
  EXPECT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto project = Project::Load(dir / "test.mproj", &error);
  EXPECT_TRUE(project) << error;
  RenderSettings settings;
  if (project) {
    MapScene scene(project, MapScene::Mode::kPlay);
    settings = scene.GetRenderSettings();
  }
  return settings;
}

TEST(RenderSettings, DefaultsToTaaWithoutFsr) {
  const RenderSettings s = SettingsFor("");
  EXPECT_EQ(s.anti_aliasing, RenderSettings::AntiAliasing::kTaa);
  EXPECT_FALSE(s.fsr);
  EXPECT_EQ(s.fsr_quality, RenderSettings::FsrQuality::kUltra);
  EXPECT_FLOAT_EQ(s.render_scale, 0.75f);
  EXPECT_FLOAT_EQ(s.fsr_sharpness, 0.9f);
}

TEST(RenderSettings, ParsesEachAntiAliasingMode) {
  EXPECT_EQ(SettingsFor("anti_aliasing = \"none\"\n").anti_aliasing,
            RenderSettings::AntiAliasing::kNone);
  EXPECT_EQ(SettingsFor("anti_aliasing = \"fxaa\"\n").anti_aliasing,
            RenderSettings::AntiAliasing::kFxaa);
  EXPECT_EQ(SettingsFor("anti_aliasing = \"taa\"\n").anti_aliasing,
            RenderSettings::AntiAliasing::kTaa);
  // An unknown value falls back to the default.
  EXPECT_EQ(SettingsFor("anti_aliasing = \"msaa\"\n").anti_aliasing,
            RenderSettings::AntiAliasing::kTaa);
}

TEST(RenderSettings, LegacyFxaaBoolIsAFallback) {
  EXPECT_EQ(SettingsFor("fxaa = true\n").anti_aliasing,
            RenderSettings::AntiAliasing::kFxaa);
  EXPECT_EQ(SettingsFor("fxaa = false\n").anti_aliasing,
            RenderSettings::AntiAliasing::kNone);
  // anti_aliasing wins when both are present.
  EXPECT_EQ(
      SettingsFor("anti_aliasing = \"taa\"\nfxaa = false\n").anti_aliasing,
      RenderSettings::AntiAliasing::kTaa);
}

TEST(RenderSettings, ParsesFsrKeys) {
  const RenderSettings s = SettingsFor(
      "fsr = true\nfsr_quality = \"high\"\nfsr_sharpness = 0.25\n"
      "render_scale = 0.6\n");
  EXPECT_TRUE(s.fsr);
  EXPECT_EQ(s.fsr_quality, RenderSettings::FsrQuality::kHigh);
  EXPECT_FLOAT_EQ(s.render_scale, 0.6f);
  EXPECT_FLOAT_EQ(s.fsr_sharpness, 0.25f);
  EXPECT_EQ(SettingsFor("fsr_quality = \"ultra\"\n").fsr_quality,
            RenderSettings::FsrQuality::kUltra);
}

TEST(RenderSettings, ClampsScaleAndSharpness) {
  EXPECT_FLOAT_EQ(SettingsFor("render_scale = 0.1\n").render_scale, 0.5f);
  EXPECT_FLOAT_EQ(SettingsFor("render_scale = 4\n").render_scale, 1.0f);
  EXPECT_FLOAT_EQ(SettingsFor("fsr_sharpness = -2\n").fsr_sharpness, 0.0f);
  EXPECT_FLOAT_EQ(SettingsFor("fsr_sharpness = 3\n").fsr_sharpness, 1.0f);
}

TEST(RenderSettings, ProjectAccessorsRoundTrip) {
  const Mercury::test::ScopedTempDir temp("mercury_render_roundtrip_test");
  const auto& dir = temp.Path();
  std::ofstream(dir / "test.mproj")
      << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n";
  std::string error;
  EXPECT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto project = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(project) << error;
  project->SetRenderAntiAliasing("fxaa");
  project->SetRenderFsr(true);
  project->SetRenderFsrQuality("high");
  project->SetRenderScale(0.5f);
  project->SetRenderFsrSharpness(0.4f);
  ASSERT_TRUE(project->Save());
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;

  auto reloaded = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(reloaded) << error;
  EXPECT_EQ(reloaded->GetRenderAntiAliasing(), "fxaa");
  EXPECT_TRUE(reloaded->GetRenderFsr());
  EXPECT_EQ(reloaded->GetRenderFsrQuality(), "high");
  EXPECT_FLOAT_EQ(reloaded->GetRenderScale(), 0.5f);
  EXPECT_FLOAT_EQ(reloaded->GetRenderFsrSharpness(), 0.4f);
  EXPECT_FALSE(reloaded->GetRenderAoBentNormals());
  EXPECT_FALSE(reloaded->GetRenderContactShadows());
  EXPECT_FALSE(reloaded->GetRenderSsct());
  EXPECT_FALSE(reloaded->GetRenderHighQualityAo());
  EXPECT_TRUE(reloaded->GetRenderGiEnabled());
  EXPECT_FALSE(reloaded->GetRenderProceduralSky());

  reloaded->SetRenderAoBentNormals(true);
  reloaded->SetRenderContactShadows(true);
  reloaded->SetRenderSsct(true);
  reloaded->SetRenderHighQualityAo(true);
  reloaded->SetRenderGiEnabled(false);
  reloaded->SetRenderProceduralSky(true);
  ASSERT_TRUE(reloaded->Save());
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;

  auto reloaded2 = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(reloaded2) << error;
  EXPECT_TRUE(reloaded2->GetRenderAoBentNormals());
  EXPECT_TRUE(reloaded2->GetRenderContactShadows());
  EXPECT_TRUE(reloaded2->GetRenderSsct());
  EXPECT_TRUE(reloaded2->GetRenderHighQualityAo());
  EXPECT_FALSE(reloaded2->GetRenderGiEnabled());
  EXPECT_TRUE(reloaded2->GetRenderProceduralSky());
}

TEST(RenderSettings, SettingAntiAliasingDropsLegacyFxaaKey) {
  const Mercury::test::ScopedTempDir temp("mercury_render_legacy_test");
  const auto& dir = temp.Path();
  std::ofstream(dir / "test.mproj")
      << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n\n"
         "[[render]]\n[render.props]\nfxaa = false\n";
  std::string error;
  EXPECT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto project = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(project) << error;
  EXPECT_EQ(project->GetRenderAntiAliasing(), "none");
  project->SetRenderAntiAliasing("taa");
  ASSERT_TRUE(project->Save());

  std::ifstream in(dir / "test.mproj");
  const std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  EXPECT_EQ(text.find("fxaa"), std::string::npos) << text;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto reloaded = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(reloaded) << error;
  EXPECT_EQ(reloaded->GetRenderAntiAliasing(), "taa");
}

namespace {
class SimpleGIScene : public GameScene {
 public:
  void OnStart() override {}
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}
};
}  // namespace

TEST(LightingTest, GIBakerAndRoundTripComputeSkyOcclusionAndBounce) {
  SimpleGIScene scene;
  scene.GetLighting().direction = glm::normalize(glm::vec3(0.0f, -1.0f, 0.0f));
  scene.GetLighting().color = glm::vec3(1.0f, 0.9f, 0.7f);

  // Large floor + a roof covering only the -X half so probes under the roof
  // have low sky visibility while open-sky probes stay bright.
  auto add_quad = [&](glm::vec3 center, glm::vec2 half_xz, glm::vec4 color) {
    auto e = scene.GetRegistry().create();
    Transform t(center);
    scene.GetRegistry().emplace<Transform>(e, t);
    std::vector<ModelVertex> verts(4);
    verts[0].position = {-half_xz.x, 0.0f, -half_xz.y};
    verts[1].position = {half_xz.x, 0.0f, -half_xz.y};
    verts[2].position = {half_xz.x, 0.0f, half_xz.y};
    verts[3].position = {-half_xz.x, 0.0f, half_xz.y};
    for (auto& v : verts) v.normal = {0.0f, 1.0f, 0.0f};
    RenderMesh mesh;
    RenderMaterial mat;
    mat.color = color;
    mat.double_sided = true;
    mesh.materials.push_back(mat);
    RenderDraw draw;
    draw.geometry = MeshGeometry::Create(std::move(verts), {0, 2, 1, 0, 3, 2});
    draw.material = 0;
    mesh.draws.push_back(draw);
    scene.GetRegistry().emplace<RenderMesh>(e, std::move(mesh));
  };
  add_quad({0.0f, 0.0f, 0.0f}, {10.0f, 5.0f}, {0.9f, 0.5f, 0.2f, 1.0f});
  add_quad({-5.0f, 3.5f, 0.0f}, {5.0f, 5.0f}, {0.7f, 0.7f, 0.7f, 1.0f});

  GISky sky;
  sky.zenith = sky.ground = glm::vec3(1.0f);
  GIBakeSettings settings;
  settings.ray_budget = 0.0;  // just rays_per_probe
  settings.bounces = 2;

  GIVolumeData volume;
  std::string err;
  ASSERT_TRUE(BakeSceneGI(scene, sky, settings, &volume, &err)) << err;
  ASSERT_TRUE(volume.Valid());

  // The floor sees the whole sky in the open and little of it under the roof.
  const glm::vec3 up(0.0f, 1.0f, 0.0f);
  const glm::vec4 open = volume.Sample({8.5f, 0.1f, 0.0f}, up);
  const glm::vec4 covered = volume.Sample({-5.0f, 0.1f, 0.0f}, up);
  EXPECT_GT(open.a, covered.a + 0.15f);

  // The underside of the roof gets warm light off the sunlit orange floor.
  const glm::vec4 bounce =
      volume.Sample({-0.5f, 3.3f, 0.0f}, glm::vec3(0.0f, -1.0f, 0.0f));
  EXPECT_GT(bounce.r, bounce.b * 1.2f);
  EXPECT_GT(bounce.r, 0.05f);

  // Binary .mgi save/load round-trip.
  const Mercury::test::ScopedTempDir temp("mercury_gi_roundtrip_test");
  const auto path = temp.Path() / "mercury_gi_roundtrip_test.mgi";
  ASSERT_TRUE(SaveGIVolume(path.string(), volume, &err)) << err;
  GIVolumeData loaded;
  ASSERT_TRUE(LoadGIVolume(path.string(), &loaded, &err)) << err;
  EXPECT_EQ(loaded.cells, volume.cells);
  EXPECT_EQ(loaded.scene_hash, volume.scene_hash);
  EXPECT_EQ(loaded.index, volume.index);
  EXPECT_EQ(loaded.texels, volume.texels);
  EXPECT_EQ(loaded.reflections.size(), volume.reflections.size());
}

TEST(LightingTest, ProceduralSkyProducesSunAlignedHdrPanorama) {
  ProceduralSkyParams params;
  params.sun_direction = glm::normalize(glm::vec3(0.0f, -0.7f, -0.7f));
  params.width = 256;
  params.height = 128;
  const ProceduralSkyImage img = BuildProceduralSkyEquirect(params);
  ASSERT_EQ(img.width, 256u);
  ASSERT_EQ(img.height, 128u);
  ASSERT_EQ(img.rgb.size(), size_t(256) * 128 * 3);

  float max_val = 0.0f;
  for (float v : img.rgb) {
    ASSERT_TRUE(std::isfinite(v));
    ASSERT_GE(v, 0.0f);
    max_val = std::max(max_val, v);
  }
  // HDR sun disk + aureole must exceed LDR 1.0 in the visible skybox dome.
  EXPECT_GT(max_val, 3.0f);

  // IBL variant omits the HDR solar disk so the directional sun light is not
  // double-counted as an overly bright specular reflection.
  params.include_sun_disk = false;
  const ProceduralSkyImage ibl_img = BuildProceduralSkyEquirect(params);
  float ibl_max = 0.0f;
  for (float v : ibl_img.rgb) {
    ASSERT_TRUE(std::isfinite(v));
    ASSERT_GE(v, 0.0f);
    ibl_max = std::max(ibl_max, v);
  }
  EXPECT_GT(ibl_max, 0.1f);
  EXPECT_LT(ibl_max, 3.0f);
}

TEST(RenderSettings, ParsesRenderPipelineAndWebSupport) {
  EXPECT_EQ(SettingsFor("").pipeline, RenderPipelineType::kDeferred);
  EXPECT_EQ(SettingsFor("renderer = \"deferred\"\n").pipeline,
            RenderPipelineType::kDeferred);
  EXPECT_EQ(SettingsFor("renderer = \"forward_plus\"\n").pipeline,
            RenderPipelineType::kForwardPlus);

  const Mercury::test::ScopedTempDir temp("mercury_pipeline_proj");
  const auto& dir = temp.Path();
  auto proj = Project::Create(dir / "game.mproj", "PipelineGame");
  ASSERT_NE(proj, nullptr);
  EXPECT_EQ(proj->GetRenderPipeline(), "deferred");
  EXPECT_FALSE(proj->IsWebExportSupported());

  proj->SetRenderPipeline("forward_plus");
  EXPECT_TRUE(proj->Save());
  EXPECT_EQ(proj->GetRenderPipeline(), "forward_plus");
  EXPECT_TRUE(proj->IsWebExportSupported());

  std::string err;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &err, true)) << err;
  auto reloaded = Project::Load(dir / "game.mproj", &err);
  ASSERT_NE(reloaded, nullptr) << err;
  EXPECT_EQ(reloaded->GetRenderPipeline(), "forward_plus");
  EXPECT_TRUE(reloaded->IsWebExportSupported());
}

TEST(RenderSettings, GameSceneExposesRenderStatsAndAverageFps) {
  class StubRenderHost final : public RenderHost {
   public:
    RenderStats stats{};
    int fps = 0;

    RenderStats GetRenderStats() const override { return stats; }
    int GetAverageFps() const override { return fps; }
  };

  class StubScene final : public GameScene {
   public:
    void OnStart() override {}
    void OnFrame(double) override {}
    void OnTick(double) override {}
    void OnDestroy() override {}
  };

  StubScene scene;
  const RenderHost::RenderStats empty = scene.GetRenderStats();
  EXPECT_EQ(empty.draw_calls, 0u);
  EXPECT_EQ(empty.triangles, 0u);
  EXPECT_DOUBLE_EQ(empty.gpu_ms, 0.0);
  EXPECT_DOUBLE_EQ(empty.cpu_ms, 0.0);
  EXPECT_EQ(empty.vram_bytes, 0u);
  EXPECT_EQ(scene.GetAverageFps(), 0);

  StubRenderHost host;
  host.stats.draw_calls = 42;
  host.stats.proxies = 128;
  host.stats.meshes = 15;
  host.stats.textures = 9;
  host.stats.ui_renderables = 7;
  host.stats.probe_captures = 2;
  host.stats.has_probe = true;
  host.stats.triangles = 987654;
  host.stats.gpu_ms = 4.25;
  host.stats.cpu_ms = 2.5;
  host.stats.vram_bytes = 64ULL * 1024ULL * 1024ULL;
  host.fps = 120;

  scene.SetRenderHost(&host);
  const RenderHost::RenderStats got = scene.GetRenderStats();
  EXPECT_EQ(got.draw_calls, 42u);
  EXPECT_EQ(got.proxies, 128u);
  EXPECT_EQ(got.meshes, 15u);
  EXPECT_EQ(got.textures, 9u);
  EXPECT_EQ(got.ui_renderables, 7u);
  EXPECT_EQ(got.probe_captures, 2u);
  EXPECT_TRUE(got.has_probe);
  EXPECT_EQ(got.triangles, 987654u);
  EXPECT_DOUBLE_EQ(got.gpu_ms, 4.25);
  EXPECT_DOUBLE_EQ(got.cpu_ms, 2.5);
  EXPECT_EQ(got.vram_bytes, 64ULL * 1024ULL * 1024ULL);
  EXPECT_EQ(scene.GetAverageFps(), 120);

  scene.SetRenderHost(nullptr);
  EXPECT_EQ(scene.GetAverageFps(), 0);
}

}  // namespace
