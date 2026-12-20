// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests for the runtime introspection API: schema JSON, did-you-mean
// suggestions, asset inspection, runtime scene dump, PrefabCache, and
// CopyFileAtomic. (Project source validation lives in Rust mercury-cook.)

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "components/components.h"
#include "introspection/introspection.h"
#include "introspection/runtime_dump.h"
#include "os/filesystem.h"
#include "project/map.h"
#include "project/prefab_cache.h"
#include "project/project.h"
#include "properties/model.h"
#include "properties/transform.h"
#include "scene/map_scene.h"
#include "scripting/type_registry.h"
#include "test_cook_helper.h"
#include "test_paths.h"
#include "test_scripts.h"

namespace fs = std::filesystem;

namespace {

class DumpProbe : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override { r.Field("speed", speed); }
  float speed = 0.0f;
};
MERCURY_TEST_BEHAVIOUR(DumpProbe);

std::shared_ptr<Mercury::Project> MakeProject(const fs::path& dir) {
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  auto project = Mercury::Project::Create(dir / "test.mproj", "Test");
  (void)project->Save();
  return project;
}

void WriteFile(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string MakeWav(int frames, int channels, int sample_rate) {
  const int bytes = frames * channels * 2;
  std::string data;
  data += "RIFF";
  const uint32_t riff_size = 36 + bytes;
  data.append(reinterpret_cast<const char*>(&riff_size), 4);
  data += "WAVEfmt ";
  const uint32_t chunk = 16;
  data.append(reinterpret_cast<const char*>(&chunk), 4);
  const uint16_t pcm = 1, block = channels * 2;
  const uint32_t byte_rate = sample_rate * block;
  data.append(reinterpret_cast<const char*>(&pcm), 2);
  const uint16_t mono = channels;
  data.append(reinterpret_cast<const char*>(&mono), 2);
  data.append(reinterpret_cast<const char*>(&sample_rate), 4);
  data.append(reinterpret_cast<const char*>(&byte_rate), 4);
  data.append(reinterpret_cast<const char*>(&block), 2);
  const uint16_t bits = 16;
  data.append(reinterpret_cast<const char*>(&bits), 2);
  data += "data";
  data.append(reinterpret_cast<const char*>(&bytes), 4);
  for (int i = 0; i < frames; i++) {
    for (int c = 0; c < channels; c++) {
      const int16_t sample = static_cast<int16_t>(i * 300);
      data.append(reinterpret_cast<const char*>(&sample), 2);
    }
  }
  return data;
}

}  // namespace

TEST(SuggestTest, FindsNearbyComponentName) {
  const std::vector<std::string> candidates = {"Transform", "Rigidbody",
                                               "BoxCollider", "SpriteRenderer"};
  const auto suggestions =
      Mercury::introspection::Suggest("Rigidbdy", candidates);
  ASSERT_FALSE(suggestions.empty());
  EXPECT_EQ(suggestions.front(), "Rigidbody");
}

TEST(SuggestTest, FindsNearbyFieldName) {
  const auto suggestions = Mercury::introspection::Suggest(
      "masss", {"mass", "speed", "friction", "restitution"});
  ASSERT_FALSE(suggestions.empty());
  EXPECT_EQ(suggestions.front(), "mass");
}

TEST(SuggestTest, IsCaseInsensitive) {
  const auto suggestions =
      Mercury::introspection::Suggest("RIGIDBODY", {"Rigidbody"});
  ASSERT_FALSE(suggestions.empty());
  EXPECT_EQ(suggestions.front(), "Rigidbody");
}

TEST(SuggestTest, HandlesTransposition) {
  const auto suggestions = Mercury::introspection::Suggest("hsot", {"shot"});
  ASSERT_FALSE(suggestions.empty());
  EXPECT_EQ(suggestions.front(), "shot");
}

TEST(SuggestTest, ReturnsNothingForUnrelatedWords) {
  EXPECT_TRUE(Mercury::introspection::Suggest("totallydifferent",
                                              {"Rigidbody", "Transform"})
                  .empty());
  EXPECT_TRUE(Mercury::introspection::Suggest("x", {"speed"}).empty());
  EXPECT_TRUE(Mercury::introspection::Suggest("", {"speed"}).empty());
}

TEST(SuggestTest, RespectsMax) {
  const auto suggestions = Mercury::introspection::Suggest(
      "mas", {"mass", "masss", "mastic", "maxed", "unrelated"}, 2);
  EXPECT_LE(suggestions.size(), 2u);
}

TEST(EngineSchemaTest, ListsComponentsAndAssetTypes) {
  const std::string json = Mercury::introspection::EngineSchemaJson();
  const auto document = nlohmann::json::parse(json);
  ASSERT_TRUE(document.contains("components"));
  ASSERT_TRUE(document.contains("asset_types"));

  const auto& components = document["components"];
  const auto rigidbody = std::find_if(
      components.begin(), components.end(),
      [](const nlohmann::json& c) { return c["name"] == "Rigidbody"; });
  ASSERT_NE(rigidbody, components.end()) << json;
  const auto& fields = (*rigidbody)["fields"];
  const auto mass =
      std::find_if(fields.begin(), fields.end(),
                   [](const nlohmann::json& f) { return f["name"] == "mass"; });
  ASSERT_NE(mass, fields.end());
  EXPECT_EQ((*mass)["type"], "float");
  EXPECT_TRUE((*mass)["default"].is_number());

  const auto motion_type = std::find_if(
      fields.begin(), fields.end(),
      [](const nlohmann::json& f) { return f["name"] == "motion_type"; });
  ASSERT_NE(motion_type, fields.end());
  EXPECT_EQ((*motion_type)["type"], "enum");
  EXPECT_EQ((*motion_type)["enum_values"],
            (std::vector<std::string>{"static", "kinematic", "dynamic"}));

  const auto& asset_types = document["asset_types"];
  const auto material = std::find_if(
      asset_types.begin(), asset_types.end(),
      [](const nlohmann::json& a) { return a["name"] == "Material"; });
  ASSERT_NE(material, asset_types.end()) << json;
  EXPECT_GT((*material)["fields"].size(), 0u);
}

class InspectAssetTest : public ::testing::Test {
 protected:
  void SetUp() override {
    project_ = MakeProject(fs::path(testing::TempDir()) /
                           "mercury_introspection_inspect");
  }

  std::shared_ptr<Mercury::Project> project_;
};

TEST_F(InspectAssetTest, AnimatorControllerInspection) {
  WriteFile(project_->GetRoot() / "anim" / "player.manim", R"([manimator]
format = 2

[[parameter]]
name = "attack"
type = "trigger"

[[parameter]]
name = "speed"
type = "float"
default = 1.5

[[layer]]
name = "Base"
[layer.props]
weight = 0.5

[[state]]
layer = "Base"
name = "Move"
[state.props]
clip = "Armature|Run"

[[transition]]
layer = "Base"
from = "Any State"
to = "Move"
[transition.props]
duration = 0.2
conditions = [["speed", "greater", 0.1]]
)");
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(project_->GetRoot(), &error, true))
      << error;
  std::string json_text;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project_, "res://anim/player.manim", &json_text, &error))
      << error;
  const auto json = nlohmann::json::parse(json_text);
  EXPECT_EQ(json["type"], "AnimatorController");
  ASSERT_EQ(json["parameters"].size(), 2u);
  EXPECT_EQ(json["parameters"][0]["type"], "trigger");
  EXPECT_EQ(json["parameters"][1]["default"], 1.5);
  ASSERT_EQ(json["layers"].size(), 1u);
  EXPECT_EQ(json["layers"][0]["weight"], 0.5);
  ASSERT_EQ(json["layers"][0]["states"].size(), 1u);
  EXPECT_EQ(json["layers"][0]["states"][0]["clip"], "Armature|Run");
  ASSERT_EQ(json["layers"][0]["transitions"].size(), 1u);
  EXPECT_EQ(json["layers"][0]["transitions"][0]["from"], -1);
}

TEST_F(InspectAssetTest, ModelBoundsNodesAndClips) {
  WriteFile(project_->GetRoot() / "models" / "triangle.obj",
            "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(project_->GetRoot(), &error, true))
      << error;
  std::string json;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project_, "res://models/triangle.obj", &json, &error))
      << error;
  const auto document = nlohmann::json::parse(json);
  EXPECT_EQ(document["type"], "Model");
  EXPECT_TRUE(document.contains("note"));
  EXPECT_EQ(document["bounds"]["min"], (std::vector<double>{0.0, 0.0, 0.0}));
  EXPECT_EQ(document["bounds"]["max"], (std::vector<double>{1.0, 1.0, 0.0}));
  ASSERT_GT(document["nodes"].size(), 0u);
  EXPECT_FALSE(document["nodes"][0]["name"].get<std::string>().empty());
}

TEST_F(InspectAssetTest, TextureDimensionsAndFormat) {
  const fs::path texture =
      fs::path(MERCURY_SOURCE_DIR) / "assets" / "button_square_flat.png";
  ASSERT_TRUE(fs::exists(texture)) << texture;
  fs::create_directories(project_->GetRoot() / "assets");
  fs::copy(texture, project_->GetRoot() / "assets" / "button.png");
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(project_->GetRoot(), &error, true))
      << error;
  std::string json;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project_, "res://assets/button.png", &json, &error))
      << error;
  const auto document = nlohmann::json::parse(json);
  EXPECT_EQ(document["type"], "Texture");
  EXPECT_GT(document["width"].get<int>(), 0);
  EXPECT_GT(document["height"].get<int>(), 0);
  EXPECT_EQ(document["format"], "RGBA8");
}

TEST_F(InspectAssetTest, AudioClipDurationChannelsAndRate) {
  WriteFile(project_->GetRoot() / "audio" / "blip.wav",
            MakeWav(48000, 2, 48000));
  std::string json, error;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project_, "res://audio/blip.wav", &json, &error))
      << error;
  const auto document = nlohmann::json::parse(json);
  EXPECT_EQ(document["type"], "AudioClip");
  EXPECT_EQ(document["channels"], 2);
  EXPECT_EQ(document["sample_rate"], 48000);
  EXPECT_NEAR(document["duration"].get<double>(), 1.0, 0.01);
}

TEST_F(InspectAssetTest, DataAssetTypeAndFields) {
  WriteFile(project_->GetRoot() / "assets" / "mat.masset", R"([masset]
format = 2
type = "Material"
[masset.props]
color = { color = [0.95, 0.95, 0.95, 1.0] }
)");
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(project_->GetRoot(), &error, true))
      << error;
  std::string json;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project_, "res://assets/mat.masset", &json, &error))
      << error;
  const auto document = nlohmann::json::parse(json);
  EXPECT_EQ(document["type"], "Material");
  const auto& fields = document["fields"];
  const auto color = std::find_if(
      fields.begin(), fields.end(),
      [](const nlohmann::json& f) { return f["name"] == "color"; });
  ASSERT_NE(color, fields.end());
  EXPECT_TRUE((*color)["set"]);
  const auto roughness = std::find_if(
      fields.begin(), fields.end(),
      [](const nlohmann::json& f) { return f["name"] == "roughness"; });
  ASSERT_NE(roughness, fields.end());
  EXPECT_FALSE((*roughness)["set"]);
}

TEST_F(InspectAssetTest, ReportsErrorsForMissingAndBadPaths) {
  std::string json, error;
  EXPECT_FALSE(Mercury::introspection::InspectAsset(
      *project_, "res://assets/nothing.png", &json, &error));
  EXPECT_NE(error.find("not found"), std::string::npos);
  EXPECT_FALSE(Mercury::introspection::InspectAsset(*project_, "../outside.png",
                                                    &json, &error));
  EXPECT_NE(error.find("res://"), std::string::npos);
}

TEST(RuntimeDumpTest, DumpsWorldTransformRigidbodyAndScriptFields) {
  auto project = MakeProject(Mercury::test::CacheDir() / "runtime_dump");
  Mercury::RegisterBuiltinTypes();
  Mercury::Map map;
  auto* ball_node = map.AddNode(map.GetRoot(), "Ball");
  ball_node->tag = "ball";
  ball_node->layer = 3;
  {
    Mercury::ComponentData rb{"Rigidbody", {}};
    rb.properties.Set("mass", 2.0);
    ball_node->components.push_back(std::move(rb));
  }
  {
    Mercury::ComponentData probe{"DumpProbe", {}};
    probe.properties.Set("speed", 12.5);
    ball_node->components.push_back(std::move(probe));
  }

  Mercury::MapScene scene(project, Mercury::MapScene::Mode::kPlay);
  scene.Instantiate(map);
  Mercury::GameObject ball = scene.Find("Ball");
  ASSERT_TRUE(ball);
  ball.GetTransform()->SetPosition({1.0f, 2.0f, -3.0f});
  ball.GetTransform()->SetRotate({0.0f, 90.0f, 0.0f});
  ball.GetTransform()->SetScale({2.0f, 2.0f, 2.0f});

  std::string error;
  const std::string dumped =
      Mercury::introspection::DumpSceneJson(scene, {"Ball", "Missing"}, &error);
  ASSERT_TRUE(error.empty()) << error;
  const auto document = nlohmann::json::parse(dumped);
  ASSERT_EQ(document["nodes"].size(), 1u);
  const auto& node = document["nodes"][0];
  EXPECT_EQ(node["path"], "Ball");
  EXPECT_EQ(node["tag"], "ball");
  EXPECT_EQ(node["layer"], 3);
  EXPECT_EQ(node["active"], true);
  EXPECT_EQ(node["transform"]["position"][2], -3.0);
  EXPECT_EQ(node["transform"]["rotation"][1], 90.0);
  EXPECT_NEAR(node["transform"]["scale"][0].get<double>(), 2.0, 0.0001);
  EXPECT_EQ(node["components"]["Rigidbody"]["mass"], 2.0);
  EXPECT_EQ(node["components"]["DumpProbe"]["speed"], 12.5);
  ASSERT_EQ(document["errors"].size(), 1u);
  EXPECT_EQ(document["errors"][0], "node not found: Missing");
}

TEST(RuntimeDumpTest, NoNodesMeansEveryNode) {
  auto project = MakeProject(Mercury::test::CacheDir() / "runtime_dump_all");
  Mercury::RegisterBuiltinTypes();
  Mercury::Map map;
  map.AddNode(map.GetRoot(), "Child");
  Mercury::MapScene scene(project, Mercury::MapScene::Mode::kPlay);
  scene.Instantiate(map);
  std::string error;
  const auto document = nlohmann::json::parse(
      Mercury::introspection::DumpSceneJson(scene, {}, &error));
  ASSERT_TRUE(error.empty()) << error;
  EXPECT_EQ(document["nodes"].size(), 2u);
}

TEST(TypeRegistryIsolationTest, ClearSchemaScriptsRemovesSchemaAssets) {
  Mercury::TypeRegistry reg = Mercury::TypeRegistry::CloneBuiltins();
  Mercury::AssetTypeInfo schema_asset;
  schema_asset.name = "LeakedSchemaAsset";
  schema_asset.from_game = true;
  schema_asset.native_asset = false;
  reg.RegisterAssetType(schema_asset);
  ASSERT_NE(reg.FindAssetType("LeakedSchemaAsset"), nullptr);
  reg.ClearSchemaScripts();
  EXPECT_EQ(reg.FindAssetType("LeakedSchemaAsset"), nullptr);
}

TEST(PrefabCacheTest, RetriesAfterInitialLoadFailure) {
  auto project =
      MakeProject(Mercury::test::CacheDir() / "prefab_cache_retry_test");
  Mercury::PrefabCache cache(project);
  EXPECT_EQ(cache.Get("res://prefabs/enemy.mprefab"), nullptr);
  WriteFile(project->GetRoot() / "prefabs" / "enemy.mprefab", R"([mmap]
format = 2

[[node]]
name = "Enemy"
)");
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(project->GetRoot(), &error, true))
      << error;
  const Mercury::Map* loaded = cache.Get("res://prefabs/enemy.mprefab");
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->GetRoot(), nullptr);
  EXPECT_EQ(loaded->GetRoot()->name, "Enemy");
}

TEST(CopyFileAtomicTest, ReplacesSymlinkWithoutOverwritingTarget) {
#if !defined(_WIN32)
  const fs::path dir = Mercury::test::CacheDir() / "copy_file_atomic_symlink";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const fs::path victim = dir / "victim.txt";
  const fs::path src = dir / "src.txt";
  const fs::path link = dir / "dest_link.txt";
  WriteFile(victim, "ORIGINAL_SECRET");
  WriteFile(src, "NEW_PAYLOAD");
  fs::create_symlink(victim, link);

  ASSERT_TRUE(Mercury::os::CopyFileAtomic(src, link, ec)) << ec.message();
  EXPECT_FALSE(fs::is_symlink(fs::symlink_status(link)));
  EXPECT_EQ(Mercury::os::ReadText(victim).value_or(""), "ORIGINAL_SECRET");
  EXPECT_EQ(Mercury::os::ReadText(link).value_or(""), "NEW_PAYLOAD");
  fs::remove_all(dir, ec);
#endif
}
