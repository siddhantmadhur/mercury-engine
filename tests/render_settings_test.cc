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

#include "debugger/profiler.h"
#include "lighting/auto_exposure.h"
#include "lighting/color_lut.h"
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
  // Out-of-the-box lighting engine defaults (zero manual scene setup needed).
  EXPECT_EQ(s.tonemap, 2);
  EXPECT_TRUE(s.auto_exposure);
  EXPECT_TRUE(s.gi_enabled);
  EXPECT_FLOAT_EQ(s.gi_intensity, 1.30f);
  EXPECT_FLOAT_EQ(s.gi_sky_occlusion, 0.95f);
  EXPECT_TRUE(s.auto_reflection_probes);
  EXPECT_TRUE(s.screen_space_reflections);
  EXPECT_TRUE(s.light_shafts_enabled);
  EXPECT_TRUE(s.soft_shadows);
  EXPECT_TRUE(s.auto_point_light_shadows);
  EXPECT_EQ(s.max_shadowed_point_lights, 10);
  EXPECT_TRUE(s.vsm_high_precision);
}

TEST(RenderSettings, PerfDisableFlagsParseAndApply) {
  const uint32_t flags =
      ParsePerfDisableFlags("ssr, soft_shadows, point-shadows, light_shafts, gi");
  EXPECT_NE(flags & kPerfDisableSsr, 0u);
  EXPECT_NE(flags & kPerfDisableSoftShadows, 0u);
  EXPECT_NE(flags & kPerfDisablePointShadows, 0u);
  EXPECT_NE(flags & kPerfDisableLightShafts, 0u);
  EXPECT_NE(flags & kPerfDisableGi, 0u);
  EXPECT_EQ(flags & kPerfDisableAo, 0u);

  RenderSettings base;
  const RenderSettings stripped = ApplyPerfDisableFlags(base, flags);
  EXPECT_FALSE(stripped.screen_space_reflections);
  EXPECT_FALSE(stripped.soft_shadows);
  EXPECT_EQ(stripped.max_shadowed_point_lights, 0);
  EXPECT_FALSE(stripped.auto_point_light_shadows);
  EXPECT_FALSE(stripped.light_shafts_enabled);
  EXPECT_FALSE(stripped.gi_enabled);
  EXPECT_GT(stripped.ssao_intensity, 0.0f);
}

TEST(RenderSettings, ProfilerExportsChromeTraceAndFoldedStacks) {
  Profiler::FrameRecord fr;
  fr.frame_index = 1;
  fr.total_ms = 5.0;
  fr.spans.push_back({"render", "render", 0.0, 4000.0, 0, -1});
  fr.spans.push_back({"sync_scene", "render", 100.0, 1500.0, 1, 0});
  fr.spans.push_back({"sync_lights", "render", 200.0, 500.0, 2, 1});
  fr.counters["draw_calls"] = 150.0;

  const std::string trace = Profiler::ExportChromeTraceJson({fr});
  EXPECT_NE(trace.find("\"traceEvents\""), std::string::npos);
  EXPECT_NE(trace.find("\"sync_lights\""), std::string::npos);
  EXPECT_NE(trace.find("\"draw_calls\""), std::string::npos);

  const std::string folded = Profiler::ExportFoldedStacks({fr});
  EXPECT_NE(folded.find("Frame;render 2500\n"), std::string::npos);
  EXPECT_NE(folded.find("Frame;render;sync_scene 1000\n"), std::string::npos);
  EXPECT_NE(folded.find("Frame;render;sync_scene;sync_lights 500\n"),
            std::string::npos);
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
  EXPECT_TRUE(reloaded->GetRenderAoBentNormals());
  EXPECT_TRUE(reloaded->GetRenderContactShadows());
  EXPECT_TRUE(reloaded->GetRenderSsct());
  EXPECT_TRUE(reloaded->GetRenderHighQualityAo());
  EXPECT_TRUE(reloaded->GetRenderGiEnabled());
  EXPECT_FALSE(reloaded->GetRenderProceduralSky());

  reloaded->SetRenderAoBentNormals(false);
  reloaded->SetRenderContactShadows(false);
  reloaded->SetRenderSsct(false);
  reloaded->SetRenderHighQualityAo(false);
  reloaded->SetRenderGiEnabled(false);
  reloaded->SetRenderProceduralSky(true);
  ASSERT_TRUE(reloaded->Save());

  auto reloaded2 = Project::Load(dir / "test.mproj", &error);
  ASSERT_TRUE(reloaded2) << error;
  EXPECT_FALSE(reloaded2->GetRenderAoBentNormals());
  EXPECT_FALSE(reloaded2->GetRenderContactShadows());
  EXPECT_FALSE(reloaded2->GetRenderSsct());
  EXPECT_FALSE(reloaded2->GetRenderHighQualityAo());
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
  settings.max_sun_vol_per_axis = 24;

  GIGridData grid;
  std::string err;
  ASSERT_TRUE(BakeSceneGI(scene, settings, &grid, &err)) << err;
  ASSERT_TRUE(grid.Valid());
  ASSERT_TRUE(grid.HasSunVolume());

  // Probe near the open sunlit side (+X) should see more sky than under roof.
  auto probe_sky = [&](uint32_t x, uint32_t y, uint32_t z) {
    return grid.meta[(size_t(z) * grid.ny + y) * grid.nx + x].x;
  };
  const uint32_t mid_y = grid.ny / 2;
  const uint32_t mid_z = grid.nz / 2;
  EXPECT_GT(probe_sky(grid.nx - 2, mid_y, mid_z),
            probe_sky(1, mid_y, mid_z) + 0.15f);

  // Verify non-zero warm directional bounce irradiance from the sunlit orange
  // floor (negative Y L1 component indicates light coming from below!).
  float max_bounce_r = 0.0f;
  float min_l1_y = 0.0f;
  for (const glm::vec4& v : grid.sh_r) {
    max_bounce_r = std::max(max_bounce_r, v.x);
    min_l1_y = std::min(min_l1_y, v.z);
  }
  EXPECT_GT(max_bounce_r, 100.0f);
  EXPECT_LT(min_l1_y, -10.0f);

  // Verify sun_volume distinguishes shaded roof interior from open sunlit air.
  uint8_t min_sun = 255u;
  uint8_t max_sun = 0u;
  for (uint8_t v : grid.sun_volume) {
    min_sun = std::min(min_sun, v);
    max_sun = std::max(max_sun, v);
  }
  EXPECT_LT(min_sun, 32u);
  EXPECT_GT(max_sun, 220u);

  // Binary .mgi v4 save/load round-trip.
  const Mercury::test::ScopedTempDir temp("mercury_gi_roundtrip_test");
  const auto path = temp.Path() / "mercury_gi_roundtrip_test.mgi";
  ASSERT_TRUE(SaveGIGrid(path.string(), grid, &err)) << err;
  GIGridData loaded;
  ASSERT_TRUE(LoadGIGrid(path.string(), &loaded, &err)) << err;
  EXPECT_EQ(loaded.nx, grid.nx);
  EXPECT_EQ(loaded.ny, grid.ny);
  EXPECT_EQ(loaded.nz, grid.nz);
  EXPECT_EQ(loaded.sun_nx, grid.sun_nx);
  EXPECT_EQ(loaded.sun_ny, grid.sun_ny);
  EXPECT_EQ(loaded.sun_nz, grid.sun_nz);
  EXPECT_EQ(loaded.scene_hash, grid.scene_hash);
  ASSERT_EQ(loaded.sh_r.size(), grid.sh_r.size());
  ASSERT_EQ(loaded.sun_volume.size(), grid.sun_volume.size());
  EXPECT_FLOAT_EQ(loaded.meta[0].x, grid.meta[0].x);
  EXPECT_FLOAT_EQ(loaded.sh_r[0].x, grid.sh_r[0].x);
  EXPECT_EQ(loaded.auto_probes.size(), grid.auto_probes.size());
}

TEST(LightingTest, GIBakerBlocksPointLightBounceThroughSolidWall) {
  SimpleGIScene scene;
  scene.GetLighting().direction = glm::normalize(glm::vec3(0.0f, -1.0f, 0.0f));
  scene.GetLighting().color = glm::vec3(0.0f);  // point light only
  scene.GetLighting().ambient = glm::vec3(0.0f);
  scene.GetLighting().environment_intensity = 0.0f;

  // Bright orange point light on the +X side of a tall solid wall at x = 0.
  PointLightData pl;
  pl.position = {3.0f, 1.5f, 0.0f};
  pl.color = {10.0f, 5.0f, 1.0f};
  pl.range = 12.0f;
  scene.GetLighting().point_lights.push_back(pl);

  auto add_box_quad = [&](glm::vec3 p0, glm::vec3 p1, glm::vec3 p2,
                          glm::vec3 p3, glm::vec3 normal) {
    auto e = scene.GetRegistry().create();
    scene.GetRegistry().emplace<Transform>(e, Transform(glm::vec3(0.0f)));
    std::vector<ModelVertex> verts(4);
    verts[0].position = p0;
    verts[1].position = p1;
    verts[2].position = p2;
    verts[3].position = p3;
    for (auto& v : verts) v.normal = normal;
    RenderMesh mesh;
    RenderMaterial mat;
    mat.color = {0.85f, 0.85f, 0.85f, 1.0f};
    mat.double_sided = true;
    mesh.materials.push_back(mat);
    RenderDraw draw;
    draw.geometry = MeshGeometry::Create(std::move(verts), {0, 1, 2, 0, 2, 3});
    draw.material = 0;
    mesh.draws.push_back(draw);
    scene.GetRegistry().emplace<RenderMesh>(e, std::move(mesh));
  };
  // Floor from x=-6..+6, z=-4..+4
  add_box_quad({-6, 0, -4}, {6, 0, -4}, {6, 0, 4}, {-6, 0, 4}, {0, 1, 0});
  // Solid dividing wall at x=0, y=0..6, z=-4..+4
  add_box_quad({0, 0, -4}, {0, 6, -4}, {0, 6, 4}, {0, 0, 4}, {1, 0, 0});

  GIBakeSettings settings;
  settings.max_probes_per_axis = 10;
  settings.min_probes_per_axis = 6;
  settings.rays_per_probe = 64;
  settings.bounces = 1;
  settings.max_sun_vol_per_axis = 16;

  GIGridData grid;
  std::string err;
  ASSERT_TRUE(BakeSceneGI(scene, settings, &grid, &err)) << err;
  ASSERT_TRUE(grid.Valid());

  const uint32_t mid_y = grid.ny / 2;
  const uint32_t mid_z = grid.nz / 2;
  auto irr_r = [&](uint32_t x) {
    return grid.sh_r[(size_t(mid_z) * grid.ny + mid_y) * grid.nx + x].x;
  };
  // Lit room (+X) should be dramatically brighter than dark room (-X).
  EXPECT_GT(irr_r(grid.nx - 2), 500.0f);
  EXPECT_LT(irr_r(1), irr_r(grid.nx - 2) * 0.05f);
}

TEST(LightingTest, AutoExposureAdaptsAsymmetricallyAndClamps) {
  AutoExposureController ae;
  AutoExposureParams params;
  params.enabled = true;
  params.min_ev = -1.5f;
  params.max_ev = 1.8f;
  params.speed_up = 2.0f;
  params.speed_down = 4.0f;
  params.key_value = 0.18f;

  // Feed a dark interior frame (RGBA8 ~18/255).
  std::vector<uint8_t> dark(64 * 64 * 4, 18u);
  for (size_t i = 3; i < dark.size(); i += 4) dark[i] = 255u;
  ae.MeasureRgba8(dark.data(), 64, 64, 0.0f, params);
  ASSERT_TRUE(ae.HasMeasurement());
  EXPECT_GT(ae.TargetEv(), 1.0f);
  EXPECT_LE(ae.TargetEv(), params.max_ev);
  float ev1 = ae.Step(0.2f, params);
  EXPECT_GT(ev1, 0.0f);
  EXPECT_LT(ev1, ae.TargetEv());

  // Now step into a bright sunlit exterior (RGBA8 ~235/255) and verify
  // exposure adapts downward smoothly and respects min_ev.
  std::vector<uint8_t> bright(64 * 64 * 4, 235u);
  for (size_t i = 3; i < bright.size(); i += 4) bright[i] = 255u;
  for (int i = 0; i < 4; i++) {
    ae.MeasureRgba8(bright.data(), 64, 64, ev1, params);
  }
  EXPECT_LT(ae.TargetEv(), 0.0f);
  EXPECT_GE(ae.TargetEv(), params.min_ev);
  float ev2 = ae.Step(0.2f, params);
  EXPECT_LT(ev2, ev1);
}

TEST(LightingTest, AutoExposureDeadbandPreventsMicroOscillation) {
  AutoExposureController ae;
  AutoExposureParams params;
  params.enabled = true;
  params.deadband_ev = 0.12f;

  // Steady mid-gray frame should converge cleanly and resist tiny +/-1 LSB
  // luminance jitter without oscillating.
  std::vector<uint8_t> mid(64 * 64 * 4, 118u);
  for (size_t i = 3; i < mid.size(); i += 4) mid[i] = 255u;
  ae.MeasureRgba8(mid.data(), 64, 64, 0.0f, params);
  const float settled_target = ae.TargetEv();

  std::vector<uint8_t> mid_jitter(64 * 64 * 4, 120u);
  for (size_t i = 3; i < mid_jitter.size(); i += 4) mid_jitter[i] = 255u;
  ae.MeasureRgba8(mid_jitter.data(), 64, 64, 0.0f, params);
  EXPECT_FLOAT_EQ(ae.TargetEv(), settled_target);
}

TEST(RenderSettings, DebugViewModeRoundTripsAndParsesAliases) {
  for (int i = 0; i < static_cast<int>(DebugViewMode::kCount); i++) {
    const auto mode = static_cast<DebugViewMode>(i);
    DebugViewMode parsed = DebugViewMode::kLit;
    ASSERT_TRUE(ParseDebugViewMode(DebugViewModeName(mode), &parsed))
        << DebugViewModeName(mode);
    EXPECT_EQ(parsed, mode);
    EXPECT_NE(std::string(DebugViewModeLabel(mode)), "");
  }
  DebugViewMode m = DebugViewMode::kLit;
  EXPECT_TRUE(ParseDebugViewMode("SHADOWS-ONLY", &m));
  EXPECT_EQ(m, DebugViewMode::kShadowsOnly);
  EXPECT_TRUE(ParseDebugViewMode("csm", &m));
  EXPECT_EQ(m, DebugViewMode::kShadowCascades);
  EXPECT_TRUE(ParseDebugViewMode("indirect gi", &m));
  EXPECT_EQ(m, DebugViewMode::kIndirectGi);
  EXPECT_FALSE(ParseDebugViewMode("not_a_mode", &m));
}

TEST(LightingTest, ParseCubeLutLoadsValidAndRejectsInvalid) {
  std::string cube =
      "# Test 2x2x2 identity LUT\n"
      "TITLE \"Identity\"\n"
      "LUT_3D_SIZE 2\n"
      "0.0 0.0 0.0\n"
      "1.0 0.0 0.0\n"
      "0.0 1.0 0.0\n"
      "1.0 1.0 0.0\n"
      "0.0 0.0 1.0\n"
      "1.0 0.0 1.0\n"
      "0.0 1.0 1.0\n"
      "1.0 1.0 1.0\n";
  ColorLut3D lut;
  std::string err;
  ASSERT_TRUE(ParseCubeLut(cube, &lut, &err)) << err;
  ASSERT_TRUE(lut.Valid());
  EXPECT_EQ(lut.dimension, 2u);
  EXPECT_EQ(lut.data.size(), 8u);
  EXPECT_FLOAT_EQ(lut.data[7].r, 1.0f);
  EXPECT_FLOAT_EQ(lut.data[7].b, 1.0f);

  ColorLut3D bad;
  EXPECT_FALSE(ParseCubeLut("LUT_3D_SIZE 2\n0 0 0\n", &bad, &err));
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

}  // namespace
