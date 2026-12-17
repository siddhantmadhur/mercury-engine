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
  auto project = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(project) << error;
  project->SetRenderAntiAliasing("fxaa");
  project->SetRenderFsr(true);
  project->SetRenderFsrQuality("high");
  project->SetRenderScale(0.5f);
  project->SetRenderFsrSharpness(0.4f);
  ASSERT_TRUE(project->Save());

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
  auto project = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(project) << error;
  EXPECT_EQ(project->GetRenderAntiAliasing(), "none");
  project->SetRenderAntiAliasing("taa");
  ASSERT_TRUE(project->Save());

  std::ifstream in(dir / "test.mproj");
  const std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  EXPECT_EQ(text.find("fxaa"), std::string::npos) << text;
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

  GIBakeSettings settings;
  settings.max_probes_per_axis = 8;
  settings.min_probes_per_axis = 4;
  settings.rays_per_probe = 64;
  settings.bounces = 2;

  GIGridData grid;
  std::string err;
  ASSERT_TRUE(BakeSceneGI(scene, settings, &grid, &err)) << err;
  ASSERT_TRUE(grid.Valid());

  // Probe near the open sunlit side (+X) should see more sky than under roof.
  auto probe_sky = [&](uint32_t x, uint32_t y, uint32_t z) {
    return grid.probes[(size_t(z) * grid.ny + y) * grid.nx + x].a;
  };
  const uint32_t mid_y = grid.ny / 2;
  const uint32_t mid_z = grid.nz / 2;
  EXPECT_GT(probe_sky(grid.nx - 2, mid_y, mid_z),
            probe_sky(1, mid_y, mid_z) + 0.15f);

  // Verify non-zero warm bounce irradiance from the sunlit orange floor.
  float max_bounce_r = 0.0f;
  for (const glm::vec4& v : grid.probes) {
    max_bounce_r = std::max(max_bounce_r, v.r);
  }
  EXPECT_GT(max_bounce_r, 100.0f);

  // Binary .mgi save/load round-trip.
  const Mercury::test::ScopedTempDir temp("mercury_gi_roundtrip_test");
  const auto path = temp.Path() / "mercury_gi_roundtrip_test.mgi";
  ASSERT_TRUE(SaveGIGrid(path.string(), grid, &err)) << err;
  GIGridData loaded;
  ASSERT_TRUE(LoadGIGrid(path.string(), &loaded, &err)) << err;
  EXPECT_EQ(loaded.nx, grid.nx);
  EXPECT_EQ(loaded.ny, grid.ny);
  EXPECT_EQ(loaded.nz, grid.nz);
  EXPECT_EQ(loaded.scene_hash, grid.scene_hash);
  ASSERT_EQ(loaded.probes.size(), grid.probes.size());
  EXPECT_FLOAT_EQ(loaded.probes[0].a, grid.probes[0].a);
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
  auto reloaded = Project::Load(dir / "game.mproj", &err);
  ASSERT_NE(reloaded, nullptr) << err;
  EXPECT_EQ(reloaded->GetRenderPipeline(), "forward_plus");
  EXPECT_TRUE(reloaded->IsWebExportSupported());
}

}  // namespace
