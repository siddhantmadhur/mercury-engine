// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>
#include <zstd.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <glm/gtc/type_ptr.hpp>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "animation/animator_controller.h"
#include "animator_generated.h"
#include "asset_generated.h"
#include "common_generated.h"
#include "input/input_actions.h"
#include "input_actions_generated.h"
#include "map_generated.h"
#include "model_generated.h"
#include "project/asset_database.h"
#include "project/cooked_asset.h"
#include "project/map.h"
#include "project/project.h"
#include "project_generated.h"
#include "properties/model.h"
#include "properties/texture2d.h"
#include "save_data_generated.h"
#include "storage/local_storage_backend.h"
#include "storage/user_storage.h"
#include "ui/controls.h"
#include "ui/resources.h"
#include "ui/style_resolver.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"
#include "ui_generated.h"
#include "ui_stylesheet_generated.h"

namespace Mercury {
namespace {

namespace fs = std::filesystem;
namespace Fbs = Mercury::Fbs;

struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() / ("mercury_cooked_fbs_test_" +
                                        std::to_string(std::random_device{}()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct StorageResetGuard {
  ~StorageResetGuard() { UserStorage::Shutdown(); }
};

void WriteBytesFile(const fs::path& path, std::span<const uint8_t> bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  ASSERT_TRUE(out.good());
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  ASSERT_TRUE(out.good());
}

void AppendLe32(std::vector<uint8_t>& buf, uint32_t v) {
  buf.push_back(static_cast<uint8_t>(v & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void AppendLe64(std::vector<uint8_t>& buf, uint64_t v) {
  AppendLe32(buf, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
  AppendLe32(buf, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

// Helper to build a spec-compliant KTX2 2D texture binary.
std::vector<uint8_t> BuildKtx2(uint32_t vk_format, uint32_t width,
                               uint32_t height,
                               const std::vector<std::vector<uint8_t>>& mips,
                               uint32_t supercompression = 0) {
  static constexpr uint8_t kMagic[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                         0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};

  std::vector<std::vector<uint8_t>> stored_mips;
  stored_mips.reserve(mips.size());
  for (const auto& mip : mips) {
    if (supercompression == 2) {
      const size_t bound = ZSTD_compressBound(mip.size());
      std::vector<uint8_t> comp(bound);
      const size_t written =
          ZSTD_compress(comp.data(), comp.size(), mip.data(), mip.size(), 1);
      EXPECT_FALSE(ZSTD_isError(written));
      comp.resize(written);
      stored_mips.push_back(std::move(comp));
    } else {
      stored_mips.push_back(mip);
    }
  }

  std::vector<uint8_t> out;
  out.insert(out.end(), std::begin(kMagic), std::end(kMagic));
  AppendLe32(out, vk_format);
  AppendLe32(out, 1);  // typeSize
  AppendLe32(out, width);
  AppendLe32(out, height);
  AppendLe32(out, 0);  // pixelDepth
  AppendLe32(out, 0);  // layerCount
  AppendLe32(out, 1);  // faceCount
  AppendLe32(out, static_cast<uint32_t>(mips.size()));
  AppendLe32(out, supercompression);
  // DFD / KVD / SGD offsets & lengths (0 = none)
  AppendLe32(out, 0);
  AppendLe32(out, 0);
  AppendLe32(out, 0);
  AppendLe32(out, 0);
  AppendLe64(out, 0);
  AppendLe64(out, 0);

  const uint64_t data_start = 80ULL + 24ULL * mips.size();
  uint64_t cursor = data_start;
  for (size_t i = 0; i < mips.size(); ++i) {
    AppendLe64(out, cursor);
    AppendLe64(out, stored_mips[i].size());
    AppendLe64(out, mips[i].size());
    cursor += stored_mips[i].size();
  }
  for (const auto& blob : stored_mips) {
    out.insert(out.end(), blob.begin(), blob.end());
  }
  return out;
}

Fbs::Mat4 MakeFbsMat4(const glm::mat4& m) {
  float raw[16];
  std::memcpy(raw, glm::value_ptr(m), sizeof(raw));
  return Fbs::Mat4(flatbuffers::span<const float, 16>(raw, 16));
}

// ===========================================================================
// 1. CookedProject ("MPRJ")
// ===========================================================================
TEST(CookedFbsReadersTest, ProjectRoundTripAndCookedFirstLookup) {
  flatbuffers::FlatBufferBuilder fbb(1024);

  auto main_map = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://maps/level1.mmap"), "res://maps/level1.mmap");
  auto icon = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://icon.png"), "res://icon.png");
  auto profile = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://post.masset"), "res://post.masset");
  auto input_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://input/game.minput"),
      "res://input/game.minput");

  auto win =
      Fbs::CreateCookedWindowSettingsDirect(fbb, "Cooked Game", 1920, 1080);
  auto pkg = Fbs::CreateCookedPackageSettingsDirect(
      fbb, "Cooked Title", "Mercury Studio", "2.3.4", "com.mercury.cooked",
      "A cooked test game", icon);
  auto crash = Fbs::CreateCookedCrashReportingSettingsDirect(
      fbb, true, "https://abc@example.ingest.sentry.io/42");
  std::vector<flatbuffers::Offset<flatbuffers::String>> defines = {
      fbb.CreateString("COOKED_MODE=1"), fbb.CreateString("ENABLE_HUD")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> inc_dirs = {
      fbb.CreateString("third_party/foo/include")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> libs = {
      fbb.CreateString("foo_lib")};
  auto build = Fbs::CreateCookedBuildSettingsDirect(
      fbb, "Builds/Cooked", "cooked_game", "cooked_game_systems", &defines,
      &inc_dirs, &libs);

  const Fbs::Color fog_col(0.2f, 0.3f, 0.4f, 1.0f);
  const Fbs::Color outline_col(1.0f, 0.8f, 0.1f, 1.0f);
  auto render = Fbs::CreateCookedRenderSettings(
      fbb, Fbs::RenderPipeline::ForwardPlus, Fbs::AntiAliasingMode::Fxaa, true,
      Fbs::FsrQuality::High, 0.8f, 0.75f, true, 1.2f, 0.6f, 24, true, true,
      true, 0.65f, true, false, false, true, 1.5f, 0.8f, true, 45.0f, true,
      true, 30.0f, 0.02f, 2.0f, 0.5f, &fog_col, false, 10.0f, 20.0f, false,
      40.0f, 0.3f, true, false, 7u, 4.0f, &outline_col, profile);

  const Fbs::Vec3 grav(0.0f, -15.0f, 0.0f);
  auto physics = Fbs::CreateCookedPhysicsSettings(fbb, &grav, 120, false);
  auto import_set = Fbs::CreateCookedImportSettingsDirect(fbb, "unity");

  std::vector<flatbuffers::Offset<flatbuffers::String>> layers = {
      fbb.CreateString("Default"), fbb.CreateString("Player"),
      fbb.CreateString("Enemy")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> tags = {
      fbb.CreateString("Boss"), fbb.CreateString("Pickup")};

  mtext::Section extra_sec;
  extra_sec.tag = "custom_meta";
  extra_sec.properties.Set("author", "test_runner");
  extra_sec.properties.Set("build_num", int64_t{99});
  std::vector<flatbuffers::Offset<Fbs::CookedSection>> extras = {
      cooked::SectionToFbs(fbb, extra_sec)};

  auto root = Fbs::CreateCookedProjectDirect(
      fbb, 2, "1.0.0-dev", "1.0.0", 2, "CookedProj", "2.3.4", main_map, win,
      pkg, crash, build, render, physics, import_set, input_ref, &layers, &tags,
      &extras);
  Fbs::FinishCookedProjectBuffer(fbb, root);

  const std::span<const uint8_t> bytes(fbb.GetBufferPointer(), fbb.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedProjectBuffer(verifier));

  std::string err;
  auto proj = Project::LoadCooked(bytes, {}, &err);
  ASSERT_NE(proj, nullptr) << err;
  EXPECT_EQ(proj->GetName(), "CookedProj");
  EXPECT_EQ(proj->GetVersion(), "2.3.4");
  EXPECT_EQ(proj->GetLayoutVersion(), 2);
  EXPECT_EQ(proj->GetMainMap(), "res://maps/level1.mmap");
  EXPECT_EQ(proj->GetWindowTitle(), "Cooked Game");
  EXPECT_EQ(proj->GetWindowWidth(), 1920);
  EXPECT_EQ(proj->GetWindowHeight(), 1080);
  EXPECT_EQ(proj->GetPackageTitle(), "Cooked Title");
  EXPECT_EQ(proj->GetPackagePublisher(), "Mercury Studio");
  EXPECT_EQ(proj->GetPackageVersion(), "2.3.4");
  EXPECT_EQ(proj->GetPackageBundleId(), "com.mercury.cooked");
  EXPECT_EQ(proj->GetPackageDescription(), "A cooked test game");
  EXPECT_EQ(proj->GetPackageIcon(), "res://icon.png");
  EXPECT_TRUE(proj->GetCrashReportingEnabled());
  EXPECT_EQ(proj->GetCrashReportingSentryDsn(),
            "https://abc@example.ingest.sentry.io/42");
  EXPECT_EQ(proj->GetBuildOutput(), "Builds/Cooked");
  EXPECT_EQ(proj->GetBuildTarget(), "cooked_game");
  EXPECT_EQ(proj->GetBuildSystemsTarget(), "cooked_game_systems");
  EXPECT_EQ(proj->GetBuildDefines(),
            (std::vector<std::string>{"COOKED_MODE=1", "ENABLE_HUD"}));
  EXPECT_EQ(proj->GetBuildIncludeDirs(),
            (std::vector<std::string>{"third_party/foo/include"}));
  EXPECT_EQ(proj->GetBuildLibraries(), (std::vector<std::string>{"foo_lib"}));
  EXPECT_EQ(proj->GetRenderPipeline(), "forward_plus");
  EXPECT_EQ(proj->GetRenderAntiAliasing(), "fxaa");
  EXPECT_TRUE(proj->GetRenderFsr());
  EXPECT_EQ(proj->GetRenderFsrQuality(), "high");
  EXPECT_FLOAT_EQ(proj->GetRenderScale(), 0.8f);
  EXPECT_FLOAT_EQ(proj->GetRenderFsrSharpness(), 0.75f);
  EXPECT_TRUE(proj->GetRenderAoBentNormals());
  EXPECT_TRUE(proj->GetRenderContactShadows());
  EXPECT_TRUE(proj->GetRenderSsct());
  EXPECT_TRUE(proj->GetRenderHighQualityAo());
  EXPECT_FALSE(proj->GetRenderGiEnabled());
  EXPECT_TRUE(proj->GetRenderProceduralSky());
  EXPECT_EQ(proj->GetGravity(), glm::vec3(0.0f, -15.0f, 0.0f));
  EXPECT_EQ(proj->GetTickRate(), 120);
  EXPECT_FALSE(proj->GetQueriesHitTriggers());
  EXPECT_EQ(proj->GetModelConvention(), "unity");
  EXPECT_EQ(proj->GetInputActionsPath(), "res://input/game.minput");
  EXPECT_EQ(proj->LayerName(1), "Player");
  EXPECT_EQ(proj->LayerName(2), "Enemy");
  const auto all_tags = proj->GetTags();
  EXPECT_NE(std::find(all_tags.begin(), all_tags.end(), "Boss"),
            all_tags.end());
  const auto* loaded_extra = proj->GetDocument().Find("custom_meta");
  ASSERT_NE(loaded_extra, nullptr);
  EXPECT_EQ(loaded_extra->properties.GetString("author"), "test_runner");
  EXPECT_EQ(loaded_extra->properties.GetInt("build_num"), 99);

  // Verify cooked-first lookup via .mercury/cooked/<profile>/game.mproj.mbin.
  TempDir tmp;
  const fs::path cooked_mproj = tmp.path / ".mercury" / "cooked" /
                                cooked::DefaultCookedProfile() /
                                "game.mproj.mbin";
  WriteBytesFile(cooked_mproj, bytes);
  auto loaded_from_cache = Project::Load(tmp.path / "game.mproj", &err);
  ASSERT_NE(loaded_from_cache, nullptr) << err;
  EXPECT_EQ(loaded_from_cache->GetName(), "CookedProj");
}

// ===========================================================================
// 2. CookedMap ("MMAP")
// ===========================================================================
TEST(CookedFbsReadersTest, MapPreOrderHierarchyAndAllVariantTypes) {
  flatbuffers::FlatBufferBuilder fbb(1024);

  auto ext_res_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://mat/hero.masset"), "res://mat/hero.masset");
  std::vector<flatbuffers::Offset<Fbs::CookedExtResource>> exts = {
      Fbs::CreateCookedExtResourceDirect(fbb, "mat_1", "Material",
                                         ext_res_ref)};

  // Build properties covering every VariantValue union type.
  mtext::PropertyList tr_props;
  tr_props.Set("position", glm::vec3(1.0f, 2.0f, 3.0f));
  tr_props.Set("uv_offset", glm::vec2(0.5f, 0.25f));
  tr_props.Set("tint", mtext::Color{glm::vec4(0.1f, 0.2f, 0.3f, 1.0f)});
  tr_props.Set("enabled", true);
  tr_props.Set("hp", int64_t{100});
  tr_props.Set("speed", 7.5);
  tr_props.Set("label", "Hero");
  tr_props.Set("target", mtext::NodePath{"Weapon"});
  tr_props.Set("material", mtext::ExtResource{"mat_1"});
  tr_props.Set("mesh", mtext::Resource{"res://models/hero.glb"});
  mtext::Array tags_arr;
  tags_arr.emplace_back(int64_t{10});
  tags_arr.emplace_back("nested");
  tr_props.Set("items", std::move(tags_arr));

  auto tr_props_fbs = cooked::PropertyListToFbs(fbb, tr_props);
  std::vector<flatbuffers::Offset<Fbs::CookedComponent>> player_comps = {
      Fbs::CreateCookedComponentDirect(fbb, "Transform",
                                       cooked::Fnv1a64("Transform"), nullptr)};
  // Recreate with tr_props_fbs properly.
  player_comps.clear();
  player_comps.push_back(
      Fbs::CreateCookedComponent(fbb, fbb.CreateString("Transform"),
                                 cooked::Fnv1a64("Transform"), tr_props_fbs));

  auto prefab_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://prefabs/hero.mprefab"),
      "res://prefabs/hero.mprefab");

  std::vector<flatbuffers::Offset<Fbs::CookedNode>> nodes;
  // 0: Root (parent -1)
  nodes.push_back(Fbs::CreateCookedNodeDirect(fbb, -1, 1001, "World", "", 0,
                                              true, nullptr, 0, false));
  // 1: Player (parent 0)
  nodes.push_back(Fbs::CreateCookedNode(
      fbb, 0, 1002, fbb.CreateString("Player"), fbb.CreateString("Player"), 3,
      true, fbb.CreateVector(player_comps), prefab_ref, true));
  // 2: Weapon (parent 1)
  nodes.push_back(Fbs::CreateCookedNodeDirect(fbb, 1, 1003, "Weapon", "Equip",
                                              4, false, nullptr, 0, true));

  auto root = Fbs::CreateCookedMapDirect(fbb, 2, "1.0.0", false, &nodes, &exts);
  Fbs::FinishCookedMapBuffer(fbb, root);

  const std::span<const uint8_t> bytes(fbb.GetBufferPointer(), fbb.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedMapBuffer(verifier));

  Map map;
  std::string err;
  ASSERT_TRUE(map.LoadCooked(bytes, &err)) << err;
  ASSERT_EQ(map.NodeCount(), 3u);
  ASSERT_NE(map.GetRoot(), nullptr);
  EXPECT_EQ(map.GetRoot()->name, "World");
  EXPECT_EQ(map.GetRoot()->uid, 1001u);

  const MapNode* player = map.FindNode("Player");
  ASSERT_NE(player, nullptr);
  EXPECT_EQ(player->uid, 1002u);
  EXPECT_EQ(player->tag, "Player");
  EXPECT_EQ(player->layer, 3);
  EXPECT_TRUE(player->active);
  EXPECT_EQ(player->prefab, "res://prefabs/hero.mprefab");
  EXPECT_TRUE(player->from_prefab);

  const ComponentData* tr = player->FindComponent("Transform");
  ASSERT_NE(tr, nullptr);
  EXPECT_EQ(*tr->properties.Get("position")->Get<glm::vec3>(),
            glm::vec3(1.0f, 2.0f, 3.0f));
  EXPECT_EQ(*tr->properties.Get("uv_offset")->Get<glm::vec2>(),
            glm::vec2(0.5f, 0.25f));
  EXPECT_EQ(tr->properties.Get("tint")->Get<mtext::Color>()->rgba,
            glm::vec4(0.1f, 0.2f, 0.3f, 1.0f));
  EXPECT_TRUE(tr->properties.GetBool("enabled"));
  EXPECT_EQ(tr->properties.GetInt("hp"), 100);
  EXPECT_DOUBLE_EQ(tr->properties.GetFloat("speed"), 7.5);
  EXPECT_EQ(tr->properties.GetString("label"), "Hero");
  EXPECT_EQ(tr->properties.Get("target")->Get<mtext::NodePath>()->path,
            "Weapon");
  // ExtResource resolved to Resource!
  ASSERT_NE(tr->properties.Get("material")->Get<mtext::Resource>(), nullptr);
  EXPECT_EQ(tr->properties.Get("material")->Get<mtext::Resource>()->path,
            "res://mat/hero.masset");
  EXPECT_EQ(tr->properties.Get("mesh")->Get<mtext::Resource>()->path,
            "res://models/hero.glb");
  const auto* items = tr->properties.Get("items")->Get<mtext::Array>();
  ASSERT_NE(items, nullptr);
  ASSERT_EQ(items->size(), 2u);
  EXPECT_EQ(*(*items)[0].Get<int64_t>(), 10);
  EXPECT_EQ(*(*items)[1].Get<std::string>(), "nested");

  const MapNode* weapon = map.FindNode("Player/Weapon");
  ASSERT_NE(weapon, nullptr);
  EXPECT_EQ(weapon->uid, 1003u);
  EXPECT_EQ(weapon->tag, "Equip");
  EXPECT_EQ(weapon->layer, 4);
  EXPECT_FALSE(weapon->active);
  EXPECT_TRUE(weapon->from_prefab);

  // Cooked-first Map::Load with sidecar .mbin.
  TempDir tmp;
  WriteBytesFile(tmp.path / "level.mmap.mbin", bytes);
  Map map_from_disk;
  ASSERT_TRUE(map_from_disk.Load(tmp.path / "level.mmap", &err)) << err;
  EXPECT_EQ(map_from_disk.NodeCount(), 3u);
  EXPECT_NE(map_from_disk.FindNode("Player/Weapon"), nullptr);
}

// ===========================================================================
// 3. CookedAsset ("MAST")
// ===========================================================================
TEST(CookedFbsReadersTest, AssetAndAssetDatabaseLoadCooked) {
  flatbuffers::FlatBufferBuilder fbb(512);
  auto res_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://materials/gold.masset"),
      "res://materials/gold.masset");
  auto dep_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://textures/gold.ktx2"),
      "res://textures/gold.ktx2");
  std::vector<flatbuffers::Offset<Fbs::ResourceRef>> deps = {dep_ref};

  mtext::PropertyList props;
  props.Set("metallic", 0.95);
  props.Set("smoothness", 0.85);
  props.Set("color", mtext::Color{glm::vec4(1.0f, 0.84f, 0.0f, 1.0f)});
  props.Set("albedo", mtext::Resource{"res://textures/gold.ktx2"});
  auto props_fbs = cooked::PropertyListToFbs(fbb, props);

  auto root = Fbs::CreateCookedAsset(fbb, 2, fbb.CreateString("Material"),
                                     cooked::Fnv1a64("Material"), res_ref,
                                     props_fbs, fbb.CreateVector(deps));
  Fbs::FinishCookedAssetBuffer(fbb, root);

  const std::span<const uint8_t> bytes(fbb.GetBufferPointer(), fbb.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedAssetBuffer(verifier));

  std::string err;
  auto asset = Asset::LoadCooked(bytes, &err);
  ASSERT_NE(asset, nullptr) << err;
  EXPECT_EQ(asset->type, "Material");
  EXPECT_EQ(asset->path, "res://materials/gold.masset");
  EXPECT_DOUBLE_EQ(asset->properties.GetFloat("metallic"), 0.95);
  EXPECT_DOUBLE_EQ(asset->properties.GetFloat("smoothness"), 0.85);
  EXPECT_EQ(asset->properties.Get("albedo")->Get<mtext::Resource>()->path,
            "res://textures/gold.ktx2");

  TempDir tmp;
  auto proj = Project::Create(tmp.path / "test.mproj", "TestProj");
  AssetDatabase db(proj);
  auto db_asset = db.LoadCooked(bytes, &err);
  ASSERT_NE(db_asset, nullptr) << err;
  EXPECT_EQ(db_asset->type, "Material");

  // Also test cooked-first via AssetDatabase::Load with .mercury/cooked/ cache.
  WriteBytesFile(tmp.path / ".mercury" / "cooked" /
                     cooked::DefaultCookedProfile() / "materials" /
                     "gold.masset.mbin",
                 bytes);
  db.Clear();
  auto cached_asset = db.Load("res://materials/gold.masset");
  ASSERT_NE(cached_asset, nullptr);
  EXPECT_EQ(cached_asset->type, "Material");
  EXPECT_DOUBLE_EQ(cached_asset->properties.GetFloat("metallic"), 0.95);
}

// ===========================================================================
// 4. CookedAnimatorController ("MANM")
// ===========================================================================
TEST(CookedFbsReadersTest, AnimatorControllerLoadCooked) {
  flatbuffers::FlatBufferBuilder fbb(1024);

  auto model_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://chars/hero.glb"), "res://chars/hero.glb");
  std::vector<flatbuffers::Offset<flatbuffers::String>> loop_clips = {
      fbb.CreateString("Idle"), fbb.CreateString("Run")};

  std::vector<flatbuffers::Offset<Fbs::CookedAnimatorParameter>> params = {
      Fbs::CreateCookedAnimatorParameterDirect(
          fbb, "Speed", Fbs::AnimatorParamType::Float, 0.5f),
      Fbs::CreateCookedAnimatorParameterDirect(
          fbb, "Combo", Fbs::AnimatorParamType::Int, 2.0f),
      Fbs::CreateCookedAnimatorParameterDirect(
          fbb, "Grounded", Fbs::AnimatorParamType::Bool, 1.0f),
      Fbs::CreateCookedAnimatorParameterDirect(
          fbb, "Jump", Fbs::AnimatorParamType::Trigger, 0.0f)};

  const Fbs::Vec2 pos0(0.0f, 0.0f);
  const Fbs::Vec2 pos1(1.0f, 0.0f);
  std::vector<flatbuffers::Offset<Fbs::CookedBlendMotion>> motions = {
      Fbs::CreateCookedBlendMotionDirect(fbb, "Idle", 0.0f, &pos0, 1.0f),
      Fbs::CreateCookedBlendMotionDirect(fbb, "Run", 1.0f, &pos1, 1.25f)};

  const Fbs::Vec2 state0_pos(100.0f, 200.0f);
  const Fbs::Vec2 state1_pos(300.0f, 200.0f);
  std::vector<flatbuffers::Offset<Fbs::CookedAnimatorState>> states = {
      Fbs::CreateCookedAnimatorStateDirect(
          fbb, "Locomotion", 1.0f, "Speed",
          Fbs::AnimatorBlendType::Blend2DFreeform, "", "Speed", "Strafe",
          &motions, true, &state0_pos),
      Fbs::CreateCookedAnimatorStateDirect(fbb, "JumpState", 1.2f, "",
                                           Fbs::AnimatorBlendType::Clip, "Jump",
                                           "", "", nullptr, true, &state1_pos)};

  std::vector<flatbuffers::Offset<Fbs::CookedAnimatorCondition>> conds = {
      Fbs::CreateCookedAnimatorConditionDirect(
          fbb, "", 3 /* resolves "Jump" from parameters[3] */,
          Fbs::AnimatorConditionMode::If, 0.0f),
      Fbs::CreateCookedAnimatorConditionDirect(
          fbb, "Speed", 0, Fbs::AnimatorConditionMode::Greater, 0.1f)};
  std::vector<flatbuffers::Offset<Fbs::CookedAnimatorTransition>> transitions =
      {Fbs::CreateCookedAnimatorTransitionDirect(fbb, 0, 1, 0.15f, false, 0.05f,
                                                 true, 0.85f, &conds)};

  const Fbs::Vec2 entry_pos(10.0f, 20.0f);
  const Fbs::Vec2 any_pos(10.0f, 80.0f);
  std::vector<flatbuffers::Offset<Fbs::CookedAnimatorLayer>> layers = {
      Fbs::CreateCookedAnimatorLayerDirect(fbb, "Base", 1.0f, false, &states, 0,
                                           &transitions, true, &entry_pos, true,
                                           &any_pos)};

  auto root = Fbs::CreateCookedAnimatorControllerDirect(
      fbb, 2, model_ref, false, &loop_clips, "Hips", &params, &layers);
  Fbs::FinishCookedAnimatorControllerBuffer(fbb, root);

  const std::span<const uint8_t> bytes(fbb.GetBufferPointer(), fbb.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedAnimatorControllerBuffer(verifier));

  std::string err;
  auto ctrl = AnimatorController::LoadCooked(bytes, &err);
  ASSERT_NE(ctrl, nullptr) << err;
  EXPECT_EQ(ctrl->GetModel(), "res://chars/hero.glb");
  EXPECT_FALSE(ctrl->LoopAll());
  EXPECT_TRUE(ctrl->IsLooping("Idle"));
  EXPECT_TRUE(ctrl->IsLooping("Run"));
  EXPECT_FALSE(ctrl->IsLooping("Jump"));
  EXPECT_EQ(ctrl->GetRootMotionNode(), "Hips");

  ASSERT_EQ(ctrl->Parameters().size(), 4u);
  EXPECT_EQ(ctrl->Parameters()[0].name, "Speed");
  EXPECT_EQ(ctrl->Parameters()[0].type, AnimatorParameter::Type::kFloat);
  EXPECT_FLOAT_EQ(ctrl->Parameters()[0].default_value, 0.5f);
  EXPECT_EQ(ctrl->Parameters()[1].type, AnimatorParameter::Type::kInt);
  EXPECT_EQ(ctrl->Parameters()[2].type, AnimatorParameter::Type::kBool);
  EXPECT_EQ(ctrl->Parameters()[3].type, AnimatorParameter::Type::kTrigger);

  ASSERT_EQ(ctrl->Layers().size(), 1u);
  const auto& layer = ctrl->Layers()[0];
  EXPECT_EQ(layer.name, "Base");
  EXPECT_FLOAT_EQ(layer.weight, 1.0f);
  EXPECT_FALSE(layer.additive);
  ASSERT_TRUE(layer.entry_pos.has_value());
  EXPECT_EQ(*layer.entry_pos, glm::vec2(10.0f, 20.0f));
  ASSERT_TRUE(layer.any_state_pos.has_value());
  EXPECT_EQ(*layer.any_state_pos, glm::vec2(10.0f, 80.0f));

  ASSERT_EQ(layer.states.size(), 2u);
  EXPECT_EQ(layer.states[0].name, "Locomotion");
  EXPECT_EQ(layer.states[0].blend, AnimatorState::Blend::k2DFreeform);
  EXPECT_EQ(layer.states[0].speed_parameter, "Speed");
  ASSERT_EQ(layer.states[0].motions.size(), 2u);
  EXPECT_FLOAT_EQ(layer.states[0].motions[1].time_scale, 1.25f);
  ASSERT_TRUE(layer.states[0].editor_pos.has_value());
  EXPECT_EQ(*layer.states[0].editor_pos, glm::vec2(100.0f, 200.0f));

  ASSERT_EQ(layer.transitions.size(), 1u);
  const auto& tr = layer.transitions[0];
  EXPECT_EQ(tr.from, 0);
  EXPECT_EQ(tr.to, 1);
  EXPECT_FLOAT_EQ(tr.duration, 0.15f);
  EXPECT_FALSE(tr.fixed_duration);
  EXPECT_FLOAT_EQ(tr.offset, 0.05f);
  EXPECT_TRUE(tr.has_exit_time);
  EXPECT_FLOAT_EQ(tr.exit_time, 0.85f);
  ASSERT_EQ(tr.conditions.size(), 2u);
  EXPECT_EQ(tr.conditions[0].parameter, "Jump");
  EXPECT_EQ(tr.conditions[0].mode, AnimatorCondition::Mode::kIf);
  EXPECT_EQ(tr.conditions[1].parameter, "Speed");
  EXPECT_EQ(tr.conditions[1].mode, AnimatorCondition::Mode::kGreater);
  EXPECT_FLOAT_EQ(tr.conditions[1].threshold, 0.1f);
}

// ===========================================================================
// 5. CookedInputActions ("MINP")
// ===========================================================================
TEST(CookedFbsReadersTest, InputActionsLoadCooked) {
  flatbuffers::FlatBufferBuilder fbb(512);

  std::vector<flatbuffers::Offset<flatbuffers::String>> maps = {
      fbb.CreateString("Player"), fbb.CreateString("UI")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> jump_bindings = {
      fbb.CreateString("<Keyboard>/space"),
      fbb.CreateString("<Gamepad>/buttonSouth")};

  std::vector<flatbuffers::Offset<flatbuffers::String>> up = {
      fbb.CreateString("<Keyboard>/w")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> down = {
      fbb.CreateString("<Keyboard>/s")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> left = {
      fbb.CreateString("<Keyboard>/a")};
  std::vector<flatbuffers::Offset<flatbuffers::String>> right = {
      fbb.CreateString("<Keyboard>/d")};
  std::vector<flatbuffers::Offset<Fbs::CookedComposite2D>> comps = {
      Fbs::CreateCookedComposite2DDirect(fbb, &up, &down, &left, &right)};

  std::vector<flatbuffers::Offset<Fbs::CookedInputAction>> actions = {
      Fbs::CreateCookedInputActionDirect(fbb, "Player", "Jump",
                                         Fbs::InputActionType::Button, false,
                                         &jump_bindings, nullptr),
      Fbs::CreateCookedInputActionDirect(fbb, "Player", "Move",
                                         Fbs::InputActionType::Value, true,
                                         nullptr, &comps),
      Fbs::CreateCookedInputActionDirect(fbb, "UI", "Point",
                                         Fbs::InputActionType::PassThrough,
                                         true, nullptr, nullptr)};

  auto root = Fbs::CreateCookedInputActionsDirect(
      fbb, 2, &maps, &actions, "res://src/game_input.h", "GameInput");
  Fbs::FinishCookedInputActionsBuffer(fbb, root);

  const std::span<const uint8_t> bytes(fbb.GetBufferPointer(), fbb.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedInputActionsBuffer(verifier));

  InputActionsDesc desc;
  std::string err;
  ASSERT_TRUE(ParseCookedInputActions(bytes, &desc, &err)) << err;
  EXPECT_EQ(desc.maps, (std::vector<std::string>{"Player", "UI"}));
  EXPECT_EQ(desc.header, "res://src/game_input.h");
  EXPECT_EQ(desc.class_name, "GameInput");
  ASSERT_EQ(desc.actions.size(), 3u);
  EXPECT_EQ(desc.actions[0].FullName(), "Player/Jump");
  EXPECT_EQ(desc.actions[0].type, InputAction::Type::kButton);
  EXPECT_EQ(desc.actions[0].bindings.size(), 2u);
  EXPECT_EQ(desc.actions[1].FullName(), "Player/Move");
  EXPECT_EQ(desc.actions[1].type, InputAction::Type::kValue);
  EXPECT_TRUE(desc.actions[1].vector2);
  ASSERT_EQ(desc.actions[1].composites.size(), 1u);
  EXPECT_EQ(desc.actions[1].composites[0].up,
            (std::vector<std::string>{"<Keyboard>/w"}));
  EXPECT_EQ(desc.actions[2].type, InputAction::Type::kPassThrough);

  auto asset = InputActionAsset::FromCooked(bytes, &err);
  ASSERT_NE(asset, nullptr) << err;
  EXPECT_NE(asset->Find("Player/Jump"), nullptr);
  EXPECT_NE(asset->Find("Player/Move"), nullptr);
  EXPECT_NE(asset->Find("UI/Point"), nullptr);
}

// ===========================================================================
// 6 & 7. CookedStyleSheet ("MUSS") & CookedVisualTree ("MUIX")
// ===========================================================================
TEST(CookedFbsReadersTest, StyleSheetAndVisualTreeZeroCssParsing) {
  // --- Build CookedStyleSheet ("MUSS") ---
  flatbuffers::FlatBufferBuilder uss_fbb(2048);

  auto uss_src = Fbs::CreateResourceRefDirect(
      uss_fbb, cooked::Fnv1a64("res://ui/hud.uss"), "res://ui/hud.uss");
  auto imp_ref = Fbs::CreateResourceRefDirect(
      uss_fbb, cooked::Fnv1a64("res://ui/common.uss"), "res://ui/common.uss");
  std::vector<flatbuffers::Offset<Fbs::ResourceRef>> imports = {imp_ref};

  // Rule 0: :root { --accent: #ff8800; }
  std::vector<flatbuffers::Offset<Fbs::CookedSimpleSelector>> root_parts = {
      Fbs::CreateCookedSimpleSelectorDirect(uss_fbb, "", "", nullptr,
                                            UI::kPseudoRoot, 0)};
  std::vector<flatbuffers::Offset<Fbs::CookedComplexSelector>> root_sels = {
      Fbs::CreateCookedComplexSelectorDirect(uss_fbb, &root_parts, nullptr, 10,
                                             ":root")};
  std::vector<flatbuffers::Offset<Fbs::CookedStyleToken>> accent_toks = {
      Fbs::CreateCookedStyleTokenDirect(uss_fbb, Fbs::StyleTokenKind::Hash,
                                        "ff8800", 0.0f, "", 0)};
  std::vector<flatbuffers::Offset<Fbs::CookedVarDeclaration>> root_vars = {
      Fbs::CreateCookedVarDeclarationDirect(uss_fbb, "--accent", "#ff8800",
                                            &accent_toks)};
  auto rule0 = Fbs::CreateCookedStyleRuleDirect(uss_fbb, &root_sels, nullptr,
                                                &root_vars, 1);

  // Rule 1: VisualElement > Label.title#score:enabled { typed decls +
  // var(--accent) }
  std::vector<flatbuffers::Offset<flatbuffers::String>> classes = {
      uss_fbb.CreateString("title")};
  std::vector<flatbuffers::Offset<Fbs::CookedSimpleSelector>> r1_parts = {
      Fbs::CreateCookedSimpleSelectorDirect(uss_fbb, "VisualElement", "",
                                            nullptr, 0, 0),
      Fbs::CreateCookedSimpleSelectorDirect(uss_fbb, "Label", "score", &classes,
                                            0, UI::kPseudoDisabled)};
  std::vector<Fbs::SelectorCombinator> r1_combs = {
      Fbs::SelectorCombinator::Child};
  std::vector<flatbuffers::Offset<Fbs::CookedComplexSelector>> r1_sels = {
      Fbs::CreateCookedComplexSelectorDirect(
          uss_fbb, &r1_parts, &r1_combs, 112,
          "VisualElement > Label.title#score:enabled")};

  std::vector<flatbuffers::Offset<Fbs::CookedTypedDeclaration>> decls;
  const Fbs::StyleLength w_len(250.0f, Fbs::LengthUnit::Pixel);
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::Width, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(uss_fbb, &w_len).Union()));
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::Opacity, Fbs::StyleValue::StyleFloatValue,
      Fbs::CreateStyleFloatValue(uss_fbb, 0.75f).Union()));
  const Fbs::Color bg_col(0.1f, 0.2f, 0.3f, 0.9f);
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::BackgroundColor,
      Fbs::StyleValue::StyleColorValue,
      Fbs::CreateStyleColorValue(uss_fbb, &bg_col).Union()));
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::FlexDirection,
      Fbs::StyleValue::StyleEnumValue,
      Fbs::CreateStyleEnumValue(uss_fbb,
                                static_cast<int32_t>(UI::FlexDirection::kRow))
          .Union()));
  const Fbs::Vec2 sc(1.2f, 1.5f);
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::Scale, Fbs::StyleValue::StyleScaleValue,
      Fbs::CreateStyleScaleValue(uss_fbb, &sc).Union()));
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::Rotate, Fbs::StyleValue::StyleRotateValue,
      Fbs::CreateStyleRotateValue(uss_fbb, 15.0f).Union()));
  const Fbs::Vec2 shadow_off(2.0f, 3.0f);
  const Fbs::Color shadow_col(0.0f, 0.0f, 0.0f, 0.5f);
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::TextShadow,
      Fbs::StyleValue::StyleTextShadowValue,
      Fbs::CreateStyleTextShadowValue(uss_fbb, &shadow_off, 4.0f, &shadow_col)
          .Union()));
  std::vector<Fbs::EasingMode> easings = {Fbs::EasingMode::EaseOutCubic};
  decls.push_back(Fbs::CreateCookedTypedDeclaration(
      uss_fbb, Fbs::StylePropertyId::TransitionTimingFunction,
      Fbs::StyleValue::StyleEasingListValue,
      Fbs::CreateStyleEasingListValueDirect(uss_fbb, &easings).Union()));

  // Var declaration: color: var(--accent);
  std::vector<flatbuffers::Offset<Fbs::CookedStyleToken>> var_toks = {
      Fbs::CreateCookedStyleTokenDirect(uss_fbb, Fbs::StyleTokenKind::Function,
                                        "var", 0.0f, "", 0),
      Fbs::CreateCookedStyleTokenDirect(uss_fbb, Fbs::StyleTokenKind::Ident,
                                        "--accent", 0.0f, "", 1)};
  std::vector<flatbuffers::Offset<Fbs::CookedVarDeclaration>> r1_vars = {
      Fbs::CreateCookedVarDeclarationDirect(uss_fbb, "color", "var(--accent)",
                                            &var_toks)};

  auto rule1 =
      Fbs::CreateCookedStyleRuleDirect(uss_fbb, &r1_sels, &decls, &r1_vars, 5);
  std::vector<flatbuffers::Offset<Fbs::CookedStyleRule>> rules = {rule0, rule1};

  auto uss_root =
      Fbs::CreateCookedStyleSheetDirect(uss_fbb, 1, uss_src, &imports, &rules);
  Fbs::FinishCookedStyleSheetBuffer(uss_fbb, uss_root);

  const std::span<const uint8_t> uss_bytes(uss_fbb.GetBufferPointer(),
                                           uss_fbb.GetSize());
  flatbuffers::Verifier uss_verifier(uss_bytes.data(), uss_bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedStyleSheetBuffer(uss_verifier));

  std::string err;
  auto sheet = UI::StyleSheet::LoadCooked(uss_bytes, &err);
  ASSERT_NE(sheet, nullptr) << err;
  EXPECT_EQ(sheet->path, "res://ui/hud.uss");
  EXPECT_EQ(sheet->imports, (std::vector<std::string>{"res://ui/common.uss"}));
  ASSERT_EQ(sheet->rules.size(), 2u);
  EXPECT_EQ(sheet->rules[1].typed_declarations.size(), 8u);
  ASSERT_EQ(sheet->rules[1].declarations.size(), 1u);
  EXPECT_EQ(sheet->rules[1].declarations[0].property, "color");
  ASSERT_EQ(sheet->rules[1].declarations[0].tokens.size(), 1u);
  EXPECT_EQ(sheet->rules[1].declarations[0].tokens[0].type,
            UI::StyleToken::Type::kFunction);
  ASSERT_EQ(sheet->rules[1].declarations[0].tokens[0].args.size(), 1u);
  EXPECT_EQ(sheet->rules[1].declarations[0].tokens[0].args[0].text, "--accent");

  // --- Build CookedVisualTree ("MUIX") ---
  flatbuffers::FlatBufferBuilder uxml_fbb(1024);
  auto uxml_src = Fbs::CreateResourceRefDirect(
      uxml_fbb, cooked::Fnv1a64("res://ui/hud.uxml"), "res://ui/hud.uxml");
  auto tmpl_src = Fbs::CreateResourceRefDirect(
      uxml_fbb, cooked::Fnv1a64("res://ui/row.uxml"), "res://ui/row.uxml");
  std::vector<flatbuffers::Offset<Fbs::CookedUxmlTemplateRef>> tmpls = {
      Fbs::CreateCookedUxmlTemplateRefDirect(uxml_fbb, "Row", tmpl_src)};

  std::vector<flatbuffers::Offset<Fbs::CookedUxmlAttribute>> label_attrs = {
      Fbs::CreateCookedUxmlAttributeDirect(uxml_fbb, "name", "score"),
      Fbs::CreateCookedUxmlAttributeDirect(uxml_fbb, "class", "title"),
      Fbs::CreateCookedUxmlAttributeDirect(uxml_fbb, "text", "1234")};
  const Fbs::StyleLength h_len(48.0f, Fbs::LengthUnit::Pixel);
  std::vector<flatbuffers::Offset<Fbs::CookedTypedDeclaration>> inline_decls = {
      Fbs::CreateCookedTypedDeclaration(
          uxml_fbb, Fbs::StylePropertyId::Height,
          Fbs::StyleValue::StyleLengthValue,
          Fbs::CreateStyleLengthValue(uxml_fbb, &h_len).Union())};
  std::vector<flatbuffers::Offset<Fbs::CookedUxmlBinding>> bindings = {
      Fbs::CreateCookedUxmlBindingDirect(uxml_fbb, "text", "player.score",
                                         Fbs::UxmlBindingMode::TwoWay)};

  std::vector<flatbuffers::Offset<Fbs::CookedUxmlNode>> unodes;
  // 0: UXML root
  unodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      uxml_fbb, -1, "UXML", nullptr, nullptr, nullptr, nullptr, nullptr, 1));
  // 1: Label child
  unodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      uxml_fbb, 0, "Label", &label_attrs, nullptr, &inline_decls, &bindings,
      nullptr, 2));

  auto uxml_root =
      Fbs::CreateCookedVisualTreeDirect(uxml_fbb, 1, uxml_src, &tmpls, &unodes);
  Fbs::FinishCookedVisualTreeBuffer(uxml_fbb, uxml_root);

  const std::span<const uint8_t> uxml_bytes(uxml_fbb.GetBufferPointer(),
                                            uxml_fbb.GetSize());
  flatbuffers::Verifier uxml_verifier(uxml_bytes.data(), uxml_bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedVisualTreeBuffer(uxml_verifier));

  auto tree = UI::VisualTreeAsset::LoadCooked(uxml_bytes, &err);
  ASSERT_NE(tree, nullptr) << err;
  EXPECT_EQ(tree->path, "res://ui/hud.uxml");
  ASSERT_EQ(tree->templates.size(), 1u);
  EXPECT_EQ(tree->templates[0].name, "Row");
  EXPECT_EQ(tree->templates[0].src, "res://ui/row.uxml");
  ASSERT_EQ(tree->root.children.size(), 1u);
  EXPECT_EQ(tree->root.children[0].type, "Label");
  ASSERT_EQ(tree->root.children[0].inline_style.size(), 1u);
  ASSERT_EQ(tree->root.children[0].bindings.size(), 1u);
  EXPECT_EQ(tree->root.children[0].bindings[0].mode, UI::BindingMode::kTwoWay);

  // End-to-end CloneTree + ResolveStyles using cooked sheet + cooked UXML!
  UI::UIResources resources;
  UI::VisualElement root_el;
  root_el.SetPseudoState(UI::kPseudoRoot, true);
  tree->CloneTree(&root_el, resources);
  ASSERT_EQ(root_el.hierarchyChildren().size(), 1u);
  UI::VisualElement* label = root_el.hierarchyChildren()[0].get();
  EXPECT_EQ(label->name(), "score");
  EXPECT_TRUE(label->ClassListContains("title"));

  UI::ResolveStyles(&root_el, resources, {sheet.get()}, false);
  const auto& cs = label->computedStyle();
  EXPECT_EQ(cs.width, UI::Length::Px(250.0f));
  EXPECT_EQ(cs.height, UI::Length::Px(48.0f));  // from cooked inline_style!
  EXPECT_FLOAT_EQ(cs.opacity, 0.75f);
  EXPECT_EQ(cs.flexDirection, UI::FlexDirection::kRow);
  EXPECT_EQ(cs.scale.value, glm::vec2(1.2f, 1.5f));
  EXPECT_FLOAT_EQ(cs.rotate.degrees, 15.0f);
  EXPECT_EQ(cs.textShadow.offset, glm::vec2(2.0f, 3.0f));
  EXPECT_FLOAT_EQ(cs.textShadow.blur_radius, 4.0f);
  ASSERT_EQ(cs.transitionTimingFunction.modes.size(), 1u);
  EXPECT_EQ(cs.transitionTimingFunction.modes[0],
            UI::EasingMode::kEaseOutCubic);
  // Resolved var(--accent) = #ff8800!
  EXPECT_NEAR(cs.color.rgba.r, 1.0f, 1e-2f);
  EXPECT_NEAR(cs.color.rgba.g, 0x88 / 255.0f, 1e-2f);
  EXPECT_NEAR(cs.color.rgba.b, 0.0f, 1e-2f);
}

// ===========================================================================
// 8. CookedModel ("MMDL")
// ===========================================================================
TEST(CookedFbsReadersTest, ModelLoadCookedDirectWithoutAssimp) {
  flatbuffers::FlatBufferBuilder fbb(4096);

  auto src_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://models/crate.glb"), "res://models/crate.glb");

  // 2x2 embedded RGBA8 texture
  std::vector<uint8_t> img_pixels(2 * 2 * 4, 200);
  std::vector<flatbuffers::Offset<Fbs::CookedEmbeddedImage>> embedded_imgs = {
      Fbs::CreateCookedEmbeddedImageDirect(fbb, 2, 2, true, "crate_albedo",
                                           &img_pixels)};

  // 2 nodes: 0 = Root, 1 = BoneA
  const Fbs::Vec3 n0_pos(0.0f, 0.0f, 0.0f);
  const Fbs::Quat n0_rot(0.0f, 0.0f, 0.0f, 1.0f);
  const Fbs::Vec3 n0_scale(1.0f, 1.0f, 1.0f);
  std::vector<int32_t> n0_children = {1};
  std::vector<int32_t> n0_meshes = {0};

  const Fbs::Vec3 n1_pos(0.0f, 2.0f, 0.0f);
  const Fbs::Quat n1_rot(0.0f, 0.70710678f, 0.0f, 0.70710678f);
  const Fbs::Vec3 n1_scale(1.0f, 1.0f, 1.0f);

  std::vector<flatbuffers::Offset<Fbs::CookedModelNode>> nodes = {
      Fbs::CreateCookedModelNodeDirect(fbb, "Root", -1, &n0_children,
                                       &n0_meshes, &n0_pos, &n0_rot, &n0_scale),
      Fbs::CreateCookedModelNodeDirect(fbb, "BoneA", 0, nullptr, nullptr,
                                       &n1_pos, &n1_rot, &n1_scale)};

  glm::mat4 g0(1.0f);
  glm::mat4 g1 = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 2.0f, 0.0f));
  std::vector<Fbs::Mat4> bind_globals = {MakeFbsMat4(g0), MakeFbsMat4(g1)};

  // Material
  const Fbs::Color mat_col(0.8f, 0.6f, 0.4f, 1.0f);
  const Fbs::Vec3 mat_em(0.1f, 0.0f, 0.0f);
  const Fbs::Vec3 mat_tc(0.9f, 0.95f, 1.0f);
  const Fbs::CookedSurfaceLayers layers(0.5f, 0.2f, 0.3f, 30.0f,
                                        Fbs::Vec3(0.2f, 0.3f, 0.4f), 0.15f);
  auto albedo_slot = Fbs::CreateCookedTextureSlot(
      fbb, 0, Fbs::ModelTextureUse::Color, 1.0f, 0);
  std::vector<flatbuffers::Offset<Fbs::CookedModelMaterial>> materials = {
      Fbs::CreateCookedModelMaterialDirect(
          fbb, "CrateMat", &mat_col, 0.25f, 0.7f, &mat_em, 1.1f, 0.9f, false,
          true, true, 0.1f, 1.45f, &mat_tc, 0.2f, 0.6f, &layers,
          Fbs::TextureWrapMode::ClampToEdge,
          Fbs::TextureWrapMode::MirroredRepeat, false, false, albedo_slot)};

  // Vertex & index blobs (1 triangle, 3 ModelVertex96 vertices + uint16
  // indices)
  ModelVertex verts[3];
  verts[0].position = glm::vec3(0.0f, 0.0f, 0.0f);
  verts[1].position = glm::vec3(1.0f, 0.0f, 0.0f);
  verts[2].position = glm::vec3(0.0f, 1.0f, 0.0f);
  verts[0].joints = glm::uvec4(0, 0, 0, 0);
  verts[0].weights = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
  std::vector<uint8_t> vblob(sizeof(verts));
  std::memcpy(vblob.data(), verts, sizeof(verts));

  const uint16_t raw_indices[3] = {0, 1, 2};
  std::vector<uint8_t> iblob(sizeof(raw_indices));
  std::memcpy(iblob.data(), raw_indices, sizeof(raw_indices));

  std::vector<Fbs::CookedMeshCluster> clusters = {
      Fbs::CookedMeshCluster(0, 3, Fbs::Vec3(0, 0, 0), Fbs::Vec3(1, 1, 0))};
  std::vector<Fbs::CookedModelBone> bones = {
      Fbs::CookedModelBone(1, MakeFbsMat4(glm::inverse(g1)))};
  const Fbs::Vec3 mb_min(0, 0, 0);
  const Fbs::Vec3 mb_max(1, 1, 0);
  std::vector<flatbuffers::Offset<Fbs::CookedModelMesh>> meshes = {
      Fbs::CreateCookedModelMeshDirect(
          fbb, "CrateMesh", 0, 0, Fbs::VertexFormat::ModelVertex96, 96, 0, 3,
          Fbs::IndexFormat::Uint16, 0, 3, &mb_min, &mb_max, true, &clusters,
          &bones)};

  // Animation clip
  std::vector<float> ptimes = {0.0f, 1.0f};
  std::vector<Fbs::Vec3> pvals = {Fbs::Vec3(0, 2, 0), Fbs::Vec3(0, 3, 0)};
  std::vector<float> rtimes = {0.0f};
  std::vector<Fbs::Quat> rvals = {Fbs::Quat(0, 0, 0, 1)};
  std::vector<float> stimes = {0.0f};
  std::vector<Fbs::Vec3> svals = {Fbs::Vec3(1, 1, 1)};
  std::vector<flatbuffers::Offset<Fbs::CookedAnimationChannel>> chans = {
      Fbs::CreateCookedAnimationChannelDirect(fbb, 1, &ptimes, &pvals, &rtimes,
                                              &rvals, &stimes, &svals)};
  std::vector<flatbuffers::Offset<Fbs::CookedAnimationClip>> clips = {
      Fbs::CreateCookedAnimationClipDirect(fbb, "Armature|Bounce", 1.0f,
                                           &chans)};

  const Fbs::Vec3 bmin(-1, -1, -1);
  const Fbs::Vec3 bmax(1, 2, 1);
  auto vblob_off = fbb.CreateVector(vblob);
  auto iblob_off = fbb.CreateVector(iblob);
  auto root = Fbs::CreateCookedModelDirect(fbb, 1, src_ref, true, &bmin, &bmax,
                                           &nodes, &bind_globals, &materials,
                                           &meshes, &clips, &embedded_imgs);
  // Rebuild with vertex_blob & index_blob passed in.
  flatbuffers::FlatBufferBuilder fbb2(4096);
  // Use direct vectors cleanly on fbb2:
  auto src2 = Fbs::CreateResourceRefDirect(
      fbb2, cooked::Fnv1a64("res://models/crate.glb"),
      "res://models/crate.glb");
  std::vector<flatbuffers::Offset<Fbs::CookedEmbeddedImage>> eimgs2 = {
      Fbs::CreateCookedEmbeddedImageDirect(fbb2, 2, 2, true, "crate_albedo",
                                           &img_pixels)};
  std::vector<flatbuffers::Offset<Fbs::CookedModelNode>> nodes2 = {
      Fbs::CreateCookedModelNodeDirect(fbb2, "Root", -1, &n0_children,
                                       &n0_meshes, &n0_pos, &n0_rot, &n0_scale),
      Fbs::CreateCookedModelNodeDirect(fbb2, "BoneA", 0, nullptr, nullptr,
                                       &n1_pos, &n1_rot, &n1_scale)};
  auto albedo2 = Fbs::CreateCookedTextureSlot(
      fbb2, 0, Fbs::ModelTextureUse::Color, 1.0f, 0);
  std::vector<flatbuffers::Offset<Fbs::CookedModelMaterial>> mats2 = {
      Fbs::CreateCookedModelMaterialDirect(
          fbb2, "CrateMat", &mat_col, 0.25f, 0.7f, &mat_em, 1.1f, 0.9f, false,
          true, true, 0.1f, 1.45f, &mat_tc, 0.2f, 0.6f, &layers,
          Fbs::TextureWrapMode::ClampToEdge,
          Fbs::TextureWrapMode::MirroredRepeat, false, false, albedo2)};
  std::vector<flatbuffers::Offset<Fbs::CookedModelMesh>> meshes2 = {
      Fbs::CreateCookedModelMeshDirect(
          fbb2, "CrateMesh", 0, 0, Fbs::VertexFormat::ModelVertex96, 96, 0, 3,
          Fbs::IndexFormat::Uint16, 0, 3, &mb_min, &mb_max, true, &clusters,
          &bones)};
  std::vector<flatbuffers::Offset<Fbs::CookedAnimationChannel>> chans2 = {
      Fbs::CreateCookedAnimationChannelDirect(fbb2, 1, &ptimes, &pvals, &rtimes,
                                              &rvals, &stimes, &svals)};
  std::vector<flatbuffers::Offset<Fbs::CookedAnimationClip>> clips2 = {
      Fbs::CreateCookedAnimationClipDirect(fbb2, "Armature|Bounce", 1.0f,
                                           &chans2)};
  auto root2 = Fbs::CreateCookedModelDirect(
      fbb2, 1, src2, true, &bmin, &bmax, &nodes2, &bind_globals, &mats2,
      &meshes2, &clips2, &eimgs2, &vblob, &iblob);
  Fbs::FinishCookedModelBuffer(fbb2, root2);
  (void)vblob_off;
  (void)iblob_off;
  (void)root;

  const std::span<const uint8_t> bytes(fbb2.GetBufferPointer(), fbb2.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedModelBuffer(verifier));

  std::string err;
  auto model = Model::LoadCooked(bytes, &err);
  ASSERT_NE(model, nullptr) << err;
  EXPECT_EQ(model->GetPath(), "res://models/crate.glb");
  EXPECT_TRUE(model->RootOnObject());
  EXPECT_EQ(model->BoundsMin(), glm::vec3(-1, -1, -1));
  EXPECT_EQ(model->BoundsMax(), glm::vec3(1, 2, 1));
  ASSERT_EQ(model->Nodes().size(), 2u);
  EXPECT_EQ(model->Nodes()[0].name, "Root");
  EXPECT_EQ(model->Nodes()[1].name, "BoneA");
  EXPECT_EQ(model->Nodes()[1].parent, 0);
  EXPECT_EQ(model->Nodes()[1].position, glm::vec3(0, 2, 0));
  ASSERT_EQ(model->BindGlobals().size(), 2u);
  EXPECT_FLOAT_EQ(model->BindGlobals()[1][3][1], 2.0f);

  ASSERT_EQ(model->Materials().size(), 1u);
  const auto& mat = model->Materials()[0];
  EXPECT_EQ(mat.name, "CrateMat");
  EXPECT_FLOAT_EQ(mat.metallic, 0.25f);
  EXPECT_FLOAT_EQ(mat.smoothness, 0.7f);
  EXPECT_TRUE(mat.alpha_masked);
  EXPECT_TRUE(mat.double_sided);
  EXPECT_FLOAT_EQ(mat.layers.clear_coat, 0.5f);
  EXPECT_FLOAT_EQ(mat.layers.translucency, 0.15f);
  EXPECT_EQ(mat.wrap_s, 1);
  EXPECT_EQ(mat.wrap_t, 2);
  EXPECT_EQ(mat.texture_filter, TextureFilterMode::kLinear);
  ASSERT_NE(mat.texture, nullptr);
  EXPECT_EQ(mat.texture->width, 2);
  EXPECT_EQ(mat.texture->height, 2);
  EXPECT_EQ(mat.texture->pixels[0], 200);

  ASSERT_EQ(model->Meshes().size(), 1u);
  const auto& mesh = model->Meshes()[0];
  EXPECT_EQ(mesh.name, "CrateMesh");
  ASSERT_NE(mesh.geometry, nullptr);
  ASSERT_EQ(mesh.geometry->vertices.size(), 3u);
  EXPECT_EQ(mesh.geometry->vertices[1].position, glm::vec3(1, 0, 0));
  EXPECT_EQ(mesh.geometry->indices, (std::vector<uint32_t>{0, 1, 2}));
  EXPECT_TRUE(mesh.geometry->skinned);
  ASSERT_EQ(mesh.geometry->clusters.size(), 1u);
  EXPECT_EQ(mesh.geometry->clusters[0].index_count, 3u);
  ASSERT_EQ(mesh.bones.size(), 1u);
  EXPECT_EQ(mesh.bones[0].node, 1);
  EXPECT_FLOAT_EQ(mesh.bones[0].offset[3][1], -2.0f);

  ASSERT_EQ(model->Clips().size(), 1u);
  EXPECT_EQ(model->Clips()[0].name, "Armature|Bounce");
  EXPECT_FLOAT_EQ(model->Clips()[0].duration, 1.0f);
  ASSERT_EQ(model->Clips()[0].channels.size(), 1u);
  EXPECT_EQ(model->Clips()[0].channels[0].positions.size(), 2u);
  EXPECT_EQ(model->Clips()[0].channels[0].positions[1], glm::vec3(0, 3, 0));
}

TEST(CookedFbsReadersTest, ModelLoadCookedPreservesTextureFilterMode) {
  flatbuffers::FlatBufferBuilder fbb(1024);
  auto src_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://models/pixel.glb"), "res://models/pixel.glb");
  const Fbs::Color white(1.0f, 1.0f, 1.0f, 1.0f);
  std::vector<flatbuffers::Offset<Fbs::CookedModelMaterial>> mats = {
      Fbs::CreateCookedModelMaterialDirect(
          fbb, "LinearMat", &white, 0.0f, 0.5f, nullptr, 1.0f, 1.0f, false,
          false, false, 0.0f, 1.5f, nullptr, 0.0f, 0.5f, nullptr,
          Fbs::TextureWrapMode::Repeat, Fbs::TextureWrapMode::Repeat, false,
          false, 0, 0, 0, 0, 0, Fbs::TextureFilterMode::Linear),
      Fbs::CreateCookedModelMaterialDirect(
          fbb, "NearestMat", &white, 0.0f, 0.5f, nullptr, 1.0f, 1.0f, false,
          false, false, 0.0f, 1.5f, nullptr, 0.0f, 0.5f, nullptr,
          Fbs::TextureWrapMode::Repeat, Fbs::TextureWrapMode::Repeat, false,
          false, 0, 0, 0, 0, 0, Fbs::TextureFilterMode::Nearest),
  };
  auto root = Fbs::CreateCookedModelDirect(fbb, 1, src_ref, false, nullptr,
                                           nullptr, nullptr, nullptr, &mats);
  Fbs::FinishCookedModelBuffer(fbb, root);

  std::string err;
  auto model = Model::LoadCooked(
      std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()), &err);
  ASSERT_NE(model, nullptr) << err;
  ASSERT_EQ(model->Materials().size(), 2u);
  EXPECT_EQ(model->Materials()[0].name, "LinearMat");
  EXPECT_EQ(model->Materials()[0].texture_filter, TextureFilterMode::kLinear);
  EXPECT_EQ(model->Materials()[1].name, "NearestMat");
  EXPECT_EQ(model->Materials()[1].texture_filter, TextureFilterMode::kNearest);
}

// ===========================================================================
// 9. CookedSaveData ("MSAV") + UserStorage::SaveData/LoadData +
// SaveJson/LoadJson
// ===========================================================================
TEST(CookedFbsReadersTest, UserStorageSaveDataAndJsonRoundTrip) {
  TempDir tmp;
  StorageResetGuard guard;

  auto backend = std::make_shared<LocalUserStorageBackend>(tmp.path / "saves");
  std::string err;
  ASSERT_TRUE(UserStorage::SetBackend(backend, "cooked-test", &err)) << err;

  UserStorage::ValueMap save;
  save.Set("slot", int64_t{3});
  save.Set("hero", "Aria");
  save.Set("hardcore", true);
  save.Set("playtime", 123.45);
  save.Set("checkpoint", glm::vec3(10.0f, 2.0f, -5.0f));
  save.Set("tint", mtext::Color{glm::vec4(0.5f, 0.6f, 0.7f, 1.0f)});

  const auto raw_bytes = UserStorage::SerializeSaveData(save);
  flatbuffers::Verifier verifier(raw_bytes.data(), raw_bytes.size());
  ASSERT_TRUE(Fbs::VerifyCookedSaveDataBuffer(verifier));
  ASSERT_TRUE(cooked::HasFlatBufferIdentifier(raw_bytes, "MSAV"));

  ASSERT_TRUE(UserStorage::SaveData("slots/slot3.sav", save));
  auto loaded = UserStorage::LoadData("user://slots/slot3.sav");
  ASSERT_TRUE(loaded.ok) << loaded.error;
  EXPECT_EQ(loaded.value.GetInt("slot"), 3);
  EXPECT_EQ(loaded.value.GetString("hero"), "Aria");
  EXPECT_TRUE(loaded.value.GetBool("hardcore"));
  EXPECT_DOUBLE_EQ(loaded.value.GetFloat("playtime"), 123.45);
  EXPECT_EQ(*loaded.value.Get("checkpoint")->Get<glm::vec3>(),
            glm::vec3(10.0f, 2.0f, -5.0f));

  // Full document round-trip in CookedSaveData.sections
  mtext::Document doc;
  auto& sec = doc.Add("progress");
  sec.attributes.Set("version", int64_t{2});
  sec.properties.Set("level", "castle");
  ASSERT_TRUE(UserStorage::SaveDataDocument("slots/doc.sav", doc));
  auto loaded_doc = UserStorage::LoadDataDocument("slots/doc.sav");
  ASSERT_TRUE(loaded_doc.ok) << loaded_doc.error;
  const auto* psec = loaded_doc.value.Find("progress");
  ASSERT_NE(psec, nullptr);
  EXPECT_EQ(psec->attributes.GetInt("version"), 2);
  EXPECT_EQ(psec->properties.GetString("level"), "castle");

  // SaveJson / LoadJson
  ASSERT_TRUE(
      UserStorage::SaveJson("settings.json", R"({"volume":0.8,"mute":false})"));
  auto loaded_json = UserStorage::LoadJson("settings.json");
  ASSERT_TRUE(loaded_json.ok) << loaded_json.error;
  EXPECT_EQ(loaded_json.value, R"({"volume":0.8,"mute":false})");

  // Malformed JSON rejected on save and load
  EXPECT_FALSE(UserStorage::SaveJson("bad.json", "{not valid json").ok);
  ASSERT_TRUE(UserStorage::WriteText("corrupt.json", "{broken"));
  EXPECT_FALSE(UserStorage::LoadJson("corrupt.json").ok);

  // Corrupted binary save rejected safely
  ASSERT_TRUE(UserStorage::WriteText("corrupt.sav", "not-a-flatbuffer"));
  EXPECT_FALSE(UserStorage::LoadData("corrupt.sav").ok);
}

// ===========================================================================
// 10. Cooked KTX2 Texture2D (RGBA8, BC7+Zstd, ASTC4x4, ETC2A + mipmaps)
// ===========================================================================
TEST(CookedFbsReadersTest, Texture2DLoadCookedKtx2FormatsAndMips) {
  // 1) Uncompressed RGBA8_SRGB 4x4 with 3 mips (4x4, 2x2, 1x1)
  std::vector<uint8_t> mip0(4 * 4 * 4, 0xAA);
  std::vector<uint8_t> mip1(2 * 2 * 4, 0x55);
  std::vector<uint8_t> mip2(1 * 1 * 4, 0xFF);
  const auto rgba_ktx2 =
      BuildKtx2(43 /* VK_FORMAT_R8G8B8A8_SRGB */, 4, 4, {mip0, mip1, mip2}, 0);

  std::string err;
  auto tex = Texture2D::LoadCookedKtx2(rgba_ktx2, &err);
  ASSERT_NE(tex, nullptr) << err;
  EXPECT_TRUE(tex->IsValid());
  EXPECT_TRUE(tex->IsCooked());
  EXPECT_EQ(tex->GetWidth(), 4);
  EXPECT_EQ(tex->GetHeight(), 4);
  EXPECT_EQ(tex->GetCookedFormat(), CookedTextureFormat::kRGBA8);
  EXPECT_TRUE(tex->IsSrgb());
  EXPECT_EQ(tex->GetMipCount(), 3u);
  EXPECT_EQ(tex->GetMipData(0).size(), mip0.size());
  EXPECT_EQ(tex->GetMipData(1).size(), mip1.size());
  EXPECT_EQ(tex->GetMipData(2).size(), mip2.size());
  EXPECT_EQ(tex->GetMipData(0)[0], 0xAA);
  EXPECT_EQ(tex->GetMipData(1)[0], 0x55);
  EXPECT_EQ(tex->GetMipData(2)[0], 0xFF);
  ASSERT_NE(tex->GetData(), nullptr);
  EXPECT_EQ(tex->GetData()[0], 0xAA);

  // 2) BC7_SRGB 8x8 with 2 mips (8x8 = 4 blocks * 16 = 64B, 4x4 = 16B) + Zstd
  std::vector<uint8_t> bc7_m0(64, 0x3C);
  std::vector<uint8_t> bc7_m1(16, 0x7E);
  const auto bc7_ktx2 = BuildKtx2(146 /* VK_FORMAT_BC7_SRGB_BLOCK */, 8, 8,
                                  {bc7_m0, bc7_m1}, 2 /* Zstd */);
  auto bc7_tex = Texture2D::LoadCookedKtx2(bc7_ktx2, &err);
  ASSERT_NE(bc7_tex, nullptr) << err;
  EXPECT_TRUE(bc7_tex->IsValid());
  EXPECT_EQ(bc7_tex->GetCookedFormat(), CookedTextureFormat::kBC7);
  EXPECT_TRUE(bc7_tex->IsSrgb());
  EXPECT_EQ(bc7_tex->GetMipCount(), 2u);
  EXPECT_EQ(bc7_tex->GetMipData(0).size(), 64u);
  EXPECT_EQ(bc7_tex->GetMipData(0)[63], 0x3C);
  EXPECT_EQ(bc7_tex->GetMipData(1)[15], 0x7E);

  // 3) ASTC 4x4 UNORM 8x8
  std::vector<uint8_t> astc_m0(64, 0x11);
  const auto astc_ktx2 =
      BuildKtx2(157 /* VK_FORMAT_ASTC_4x4_UNORM_BLOCK */, 8, 8, {astc_m0}, 0);
  auto astc_tex = Texture2D::LoadCookedKtx2(astc_ktx2, &err);
  ASSERT_NE(astc_tex, nullptr) << err;
  EXPECT_EQ(astc_tex->GetCookedFormat(), CookedTextureFormat::kASTC4x4);
  EXPECT_FALSE(astc_tex->IsSrgb());

  // 4) ETC2A SRGB 4x4
  std::vector<uint8_t> etc2_m0(16, 0x22);
  const auto etc2_ktx2 = BuildKtx2(152 /* VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK */,
                                   4, 4, {etc2_m0}, 0);
  auto etc2_tex = Texture2D::LoadCookedKtx2(etc2_ktx2, &err);
  ASSERT_NE(etc2_tex, nullptr) << err;
  EXPECT_EQ(etc2_tex->GetCookedFormat(), CookedTextureFormat::kETC2A);
  EXPECT_TRUE(etc2_tex->IsSrgb());
}

// ===========================================================================
// 11. Corrupted / Truncated / Malicious Buffer Rejection Across All Readers
// ===========================================================================
TEST(CookedFbsReadersTest, CorruptedAndTruncatedBuffersSafelyRejected) {
  const std::vector<std::vector<uint8_t>> bad_buffers = {
      {},
      {0x01, 0x02, 0x03},
      {'B', 'A', 'D', '!', 'M', 'P', 'R', 'J'},
      {0xFF, 0xFF, 0xFF, 0xFF, 'M', 'M', 'A', 'P', 0x00, 0x00, 0x00, 0x00},
      {0x10, 0x00, 0x00, 0x00, 'M', 'M', 'D', 'L', 0xFF, 0xFF},
      {0x10, 0x00, 0x00, 0x00, 'M', 'A', 'S', 'T', 0x01, 0x02, 0x03},
      {0x10, 0x00, 0x00, 0x00, 'M', 'A', 'N', 'M', 0xDE, 0xAD},
      {0x10, 0x00, 0x00, 0x00, 'M', 'I', 'N', 'P', 0xBE, 0xEF},
      {0x10, 0x00, 0x00, 0x00, 'M', 'U', 'I', 'X', 0xAA, 0xBB},
      {0x10, 0x00, 0x00, 0x00, 'M', 'U', 'S', 'S', 0xCC, 0xDD},
      {0x10, 0x00, 0x00, 0x00, 'M', 'S', 'A', 'V', 0x11, 0x22},
      {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A},
  };

  for (const auto& buf : bad_buffers) {
    std::string err;
    EXPECT_EQ(Project::LoadCooked(buf, {}, &err), nullptr);
    Map map;
    EXPECT_FALSE(map.LoadCooked(buf, &err));
    EXPECT_EQ(Asset::LoadCooked(buf, &err), nullptr);
    EXPECT_EQ(AnimatorController::LoadCooked(buf, &err), nullptr);
    InputActionAsset ia;
    EXPECT_FALSE(ia.LoadCooked(buf, &err));
    EXPECT_EQ(UI::VisualTreeAsset::LoadCooked(buf, &err), nullptr);
    EXPECT_EQ(UI::StyleSheet::LoadCooked(buf, &err), nullptr);
    EXPECT_EQ(Model::LoadCooked(buf, &err), nullptr);
    EXPECT_FALSE(UserStorage::DeserializeSaveData(buf).ok);
    EXPECT_EQ(Texture2D::LoadCookedKtx2(buf, &err), nullptr);
  }

  // Invalid pre-order parent_idx in CookedMap must be rejected.
  {
    flatbuffers::FlatBufferBuilder fbb(256);
    std::vector<flatbuffers::Offset<Fbs::CookedNode>> nodes = {
        Fbs::CreateCookedNodeDirect(fbb, -1, 1, "Root"),
        Fbs::CreateCookedNodeDirect(fbb, 5 /* out of range */, 2, "BadChild")};
    auto root = Fbs::CreateCookedMapDirect(fbb, 2, "1.0.0", false, &nodes);
    Fbs::FinishCookedMapBuffer(fbb, root);
    Map map;
    std::string err;
    EXPECT_FALSE(map.LoadCooked({fbb.GetBufferPointer(), fbb.GetSize()}, &err));
  }

  // Out-of-bounds vertex slice in CookedModel must be rejected.
  {
    flatbuffers::FlatBufferBuilder fbb(256);
    std::vector<flatbuffers::Offset<Fbs::CookedModelNode>> nodes = {
        Fbs::CreateCookedModelNodeDirect(fbb, "Root", -1)};
    std::vector<flatbuffers::Offset<Fbs::CookedModelMesh>> meshes = {
        Fbs::CreateCookedModelMeshDirect(
            fbb, "BadMesh", 0, 0, Fbs::VertexFormat::ModelVertex96, 96, 0,
            1000 /* exceeds empty vertex_blob */, Fbs::IndexFormat::Uint32, 0,
            0)};
    auto root = Fbs::CreateCookedModelDirect(fbb, 1, 0, false, nullptr, nullptr,
                                             &nodes, nullptr, nullptr, &meshes);
    Fbs::FinishCookedModelBuffer(fbb, root);
    std::string err;
    EXPECT_EQ(Model::LoadCooked({fbb.GetBufferPointer(), fbb.GetSize()}, &err),
              nullptr);
  }

  // Corrupted Zstd payload in KTX2 must be rejected.
  {
    std::vector<uint8_t> mip0(16, 0xAA);
    auto ktx2 = BuildKtx2(146, 4, 4, {mip0}, 2);
    ASSERT_GT(ktx2.size(), 105u);
    ktx2.back() ^= 0xFF;  // corrupt compressed payload
    std::string err;
    EXPECT_EQ(Texture2D::LoadCookedKtx2(ktx2, &err), nullptr);
  }
}

TEST(CookedFbsReadersTest, ModelLoadCookedSharesDeduplicatedMeshGeometry) {
  std::vector<ModelVertex> verts(3);
  verts[0].position = glm::vec3(0.0f, 0.0f, 0.0f);
  verts[1].position = glm::vec3(1.0f, 0.0f, 0.0f);
  verts[2].position = glm::vec3(0.0f, 1.0f, 0.0f);
  const std::vector<uint32_t> indices = {0, 1, 2};

  std::vector<uint8_t> vblob(verts.size() * sizeof(ModelVertex));
  std::memcpy(vblob.data(), verts.data(), vblob.size());
  std::vector<uint8_t> iblob(indices.size() * sizeof(uint32_t));
  std::memcpy(iblob.data(), indices.data(), iblob.size());

  flatbuffers::FlatBufferBuilder fbb(2048);
  auto src_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64("res://models/forest.gltf"),
      "res://models/forest.gltf");
  const Fbs::Color white(1.0f, 1.0f, 1.0f, 1.0f);
  std::vector<flatbuffers::Offset<Fbs::CookedModelMaterial>> mats = {
      Fbs::CreateCookedModelMaterialDirect(fbb, "Leaf", &white),
  };

  const Fbs::Vec3 zero(0.0f, 0.0f, 0.0f);
  const Fbs::Vec3 one(1.0f, 1.0f, 1.0f);
  const Fbs::Vec3 offset_b(10.0f, 0.0f, 0.0f);
  const Fbs::Quat ident_q(0.0f, 0.0f, 0.0f, 1.0f);
  const std::vector<int32_t> node0_meshes = {0};
  const std::vector<int32_t> node1_meshes = {1};
  std::vector<flatbuffers::Offset<Fbs::CookedModelNode>> nodes = {
      Fbs::CreateCookedModelNodeDirect(fbb, "TreeA", -1, nullptr, &node0_meshes,
                                       &zero, &ident_q, &one),
      Fbs::CreateCookedModelNodeDirect(fbb, "TreeB", -1, nullptr, &node1_meshes,
                                       &offset_b, &ident_q, &one),
  };

  const Fbs::Vec3 bmin(0.0f, 0.0f, 0.0f);
  const Fbs::Vec3 bmax(1.0f, 1.0f, 0.0f);
  const std::vector<Fbs::CookedMeshCluster> clusters = {
      Fbs::CookedMeshCluster(0, 3, bmin, bmax),
  };
  // Both meshes point to the exact same vertex_offset=0 / index_offset=0 slice.
  std::vector<flatbuffers::Offset<Fbs::CookedModelMesh>> meshes = {
      Fbs::CreateCookedModelMeshDirect(
          fbb, "TreeProto", 0, 0, Fbs::VertexFormat::ModelVertex96,
          sizeof(ModelVertex), 0, 3, Fbs::IndexFormat::Uint32, 0, 3, &bmin,
          &bmax, false, &clusters),
      Fbs::CreateCookedModelMeshDirect(
          fbb, "TreeProto", 1, 0, Fbs::VertexFormat::ModelVertex96,
          sizeof(ModelVertex), 0, 3, Fbs::IndexFormat::Uint32, 0, 3, &bmin,
          &bmax, false, &clusters),
  };

  const Fbs::Vec3 total_max(11.0f, 1.0f, 0.0f);
  auto root = Fbs::CreateCookedModelDirect(
      fbb, 1, src_ref, false, &bmin, &total_max, &nodes, nullptr, &mats,
      &meshes, nullptr, nullptr, &vblob, &iblob);
  Fbs::FinishCookedModelBuffer(fbb, root);

  std::string err;
  auto model = Model::LoadCooked({fbb.GetBufferPointer(), fbb.GetSize()}, &err);
  ASSERT_NE(model, nullptr) << err;
  ASSERT_EQ(model->Meshes().size(), 2u);
  EXPECT_EQ(model->Meshes()[0].node, 0);
  EXPECT_EQ(model->Meshes()[1].node, 1);
  // Both instances must share the exact same MeshGeometry (and GPU cache id).
  ASSERT_NE(model->Meshes()[0].geometry, nullptr);
  EXPECT_EQ(model->Meshes()[0].geometry.get(),
            model->Meshes()[1].geometry.get());
  EXPECT_EQ(model->Meshes()[0].geometry->id, model->Meshes()[1].geometry->id);
}

}  // namespace
}  // namespace Mercury
