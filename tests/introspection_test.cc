// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests for the introspection API: the schema JSON, did-you-mean
// suggestions, project validation (typo fixtures, missing res:// files,
// the roll_a_ball example) and asset inspection.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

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
#include "test_paths.h"
#include "test_scripts.h"

namespace fs = std::filesystem;

namespace {

// A native script (MERCURY_SCRIPT) with a reflected field, so the runtime
// dump has to read a script component through TypeRegistry accessors.
class DumpProbe : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override { r.Field("speed", speed); }
  float speed = 0.0f;
};
MERCURY_TEST_BEHAVIOUR(DumpProbe);

// A throwaway project: a .mproj in a per-test temp folder, so fixtures can
// be written beside it and found through res:// paths.
std::shared_ptr<Mercury::Project> MakeProject(const fs::path& dir) {
  // Start from a clean folder: the temp dir survives between runs, and a
  // stale fixture would make the tests order-dependent.
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  auto project = Mercury::Project::Create(dir / "test.mproj", "Test");
  return project;
}

void WriteFile(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path);
  out << text;
}

bool HasDiagnostic(const Mercury::introspection::ValidationReport& report,
                   const std::string& needle) {
  for (const auto& diagnostic : report.diagnostics) {
    if (diagnostic.message.find(needle) != std::string::npos ||
        diagnostic.suggestion.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

// A minimal 16-bit PCM WAV, so the audio inspector has something to read
// without a binary fixture.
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
  // "hsot" -> "shot" is one adjacent transposition.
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
  EXPECT_LE(suggestions.size(), 2);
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
  EXPECT_GT((*material)["fields"].size(), 0);
}

class ValidateTest : public ::testing::Test {
 protected:
  void SetUp() override {
    project_ = MakeProject(fs::path(testing::TempDir()) /
                           "mercury_introspection_validate");
    WriteFile(project_->GetRoot() / "maps" / "main.mmap", R"([mmap]
format = 2

[[ext_resource]]
id = "1"
path = "res://assets/tex.png"
type = "Texture"

[[component]]
node = "."
type = "Transform"

[[component]]
node = "."
type = "Rigidbdy"

[[component]]
node = "."
type = "Rigidbody"
[component.props]
masss = 2.0
motion_type = "kinemtaic"

[[component]]
node = "."
type = "MeshRenderer"
[component.props]
material = { ext = "1" }
model = { res = "res://assets/missing.png" }

[[node]]
name = "Root"
)");
    WriteFile(project_->GetRoot() / "assets" / "tex.png", "not really a png");
  }

  std::shared_ptr<Mercury::Project> project_;
};

TEST_F(ValidateTest, TypoFixturesGetSuggestions) {
  const auto report = Mercury::introspection::ValidateProject(*project_);
  EXPECT_TRUE(HasDiagnostic(report, "Rigidbody")) << report.ToText();
  EXPECT_TRUE(HasDiagnostic(report, "mass")) << report.ToText();
  EXPECT_TRUE(HasDiagnostic(report, "kinematic")) << report.ToText();
  // Unknown component types may be unloaded scripts, so they are warnings;
  // an unknown field or enum value on a registered component is a typo the
  // loader silently drops, so it is an error.
  for (const auto& diagnostic : report.diagnostics) {
    if (diagnostic.message.find("Rigidbdy") != std::string::npos) {
      EXPECT_EQ(diagnostic.severity, "warning");
      EXPECT_EQ(diagnostic.file, "res://maps/main.mmap");
      EXPECT_GT(diagnostic.line, 0);
    }
    if (diagnostic.message.find("masss") != std::string::npos ||
        diagnostic.message.find("kinemtaic") != std::string::npos) {
      EXPECT_EQ(diagnostic.severity, "error");
      EXPECT_EQ(diagnostic.file, "res://maps/main.mmap");
      EXPECT_GT(diagnostic.line, 0);
    }
  }
}

TEST_F(ValidateTest, MissingResReferenceIsAnError) {
  const auto report = Mercury::introspection::ValidateProject(*project_);
  EXPECT_TRUE(report.HasErrors());
  bool found = false;
  for (const auto& diagnostic : report.diagnostics) {
    if (diagnostic.severity != "error") continue;
    // The [ext_resource] entry and the direct res value are both reported.
    if (diagnostic.message.find("res://assets/missing.png") !=
        std::string::npos) {
      found = true;
      EXPECT_EQ(diagnostic.file, "res://maps/main.mmap");
      EXPECT_GT(diagnostic.line, 0);
    }
  }
  EXPECT_TRUE(found) << report.ToText();
}

TEST_F(ValidateTest, ReportJsonAndTextCarryTheFindings) {
  const auto report = Mercury::introspection::ValidateProject(*project_);
  const auto json = nlohmann::json::parse(report.ToJson());
  EXPECT_EQ(json["has_errors"], report.HasErrors());
  EXPECT_EQ(json["diagnostics"].size(), report.diagnostics.size());
  const std::string text = report.ToText();
  EXPECT_NE(text.find("res://maps/main.mmap"), std::string::npos);
  EXPECT_NE(text.find("Did you mean"), std::string::npos);
}

TEST(ValidateCleanTest, AWellFormedProjectHasNoDiagnostics) {
  auto project =
      MakeProject(fs::path(testing::TempDir()) / "mercury_introspection_clean");
  WriteFile(project->GetRoot() / "maps" / "main.mmap", R"([mmap]
format = 2

[[component]]
node = "."
type = "Rigidbody"
[component.props]
mass = 2.0
motion_type = "dynamic"

[[node]]
name = "Root"
)");
  WriteFile(project->GetRoot() / "assets" / "thing.masset", R"([masset]
format = 2
type = "PhysicsMaterial"
[masset.props]
friction = 0.5
)");
  const auto report = Mercury::introspection::ValidateProject(*project);
  EXPECT_FALSE(report.HasErrors()) << report.ToText();
  EXPECT_TRUE(report.diagnostics.empty()) << report.ToText();
}

TEST(ValidateStrictKeysTest, EveryFormatReportsUnknownAndMisplacedKeys) {
  auto project =
      MakeProject(fs::path(testing::TempDir()) / "mercury_strict_keys");
  // A settings key in the wrong table (format 2 keeps values in props).
  WriteFile(project->GetRoot() / "strict.mproj", R"([project]
format = 2
[project.props]
name = "Strict"
main_map = "res://maps/main.mmap"

[[physics]]
tick_rate = 30
)");
  // A node key no loader reads.
  WriteFile(project->GetRoot() / "maps" / "main.mmap", R"([mmap]
format = 2

[[component]]
node = "."
type = "Transform"

[[node]]
name = "Root"
colour = "red"
)");
  // The .manim mistake from #558: `type` in [parameter.props].
  WriteFile(project->GetRoot() / "anim" / "player.manim", R"([manimator]
format = 2

[[parameter]]
name = "attack"
[parameter.props]
type = "trigger"

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Idle"
[state.props]
clip = "Idle"
)");
  // A .minput property on the section line.
  WriteFile(project->GetRoot() / "input" / "actions.minput", R"([minput]
format = 2

[[action]]
name = "Player/Jump"
bindings = ["<Keyboard>/space"]
)");
  // An unknown import setting.
  WriteFile(project->GetRoot() / "models" / "hero.obj.mimport", R"([mimport]
format = 2
conventions = "unity"
)");

  const auto report = Mercury::introspection::ValidateProject(*project);
  EXPECT_TRUE(report.HasErrors());
  const std::string text = report.ToText();
  EXPECT_NE(text.find("belongs in [physics.props]"), std::string::npos) << text;
  EXPECT_NE(text.find("unknown key \"colour\""), std::string::npos) << text;
  EXPECT_NE(text.find("belongs on the [[parameter]] section line"),
            std::string::npos)
      << text;
  EXPECT_NE(text.find("belongs in [action.props]"), std::string::npos) << text;
  EXPECT_NE(text.find("unknown key \"conventions\""), std::string::npos)
      << text;
  for (const auto& diagnostic : report.diagnostics) {
    if (diagnostic.message.find("belongs") != std::string::npos ||
        diagnostic.message.find("unknown key") != std::string::npos) {
      EXPECT_GT(diagnostic.line, 0) << diagnostic.message;
    }
  }
}

TEST(ValidateStrictKeysTest, InspectAssetDescribesAnAnimatorController) {
  auto project =
      MakeProject(fs::path(testing::TempDir()) / "mercury_inspect_manim");
  WriteFile(project->GetRoot() / "anim" / "player.manim", R"([manimator]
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
  std::string json_text;
  std::string error;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project, "res://anim/player.manim", &json_text, &error))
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
  EXPECT_TRUE(json["warnings"].is_array());
}

TEST(ValidateExampleTest, RollABallHasNoErrors) {
  const auto project =
      Mercury::Project::Load(fs::path(MERCURY_SOURCE_DIR) / "examples" /
                             "roll_a_ball" / "roll_a_ball.mproj");
  ASSERT_TRUE(project);
  const auto report = Mercury::introspection::ValidateProject(*project);
  EXPECT_FALSE(report.HasErrors()) << report.ToText();
  // Script components (GameManager, PlayerController, ...) are known only
  // through the project's schema, which a fresh checkout has not written
  // yet: they show up as warnings until the editor plays the project.
  EXPECT_TRUE(HasDiagnostic(report, "is not registered")) << report.ToText();
}

// ValidateProject may load a project's scripts.mschema — but only into a
// registry that has no script types yet. An editor's or game's registry is
// theirs; loading a schema would even drop their schema-loaded entries
// (LoadSchema starts with ClearSchemaScripts).
TEST(ValidateSideEffectTest, LeavesARegistryWithScriptsAlone) {
  auto project = MakeProject(fs::path(testing::TempDir()) /
                             "mercury_introspection_sideeffect");
  // A project schema declaring a script component the test registry does
  // not have.
  WriteFile(project->GetRoot() / ".mercury" / "scripts.mschema", R"([mschema]
format = 2

[[script]]
name = "SchemaScript"

[[field]]
script = "SchemaScript"
name = "speed"
[field.props]
default = 60.0
)");
  WriteFile(project->GetRoot() / "maps" / "main.mmap", R"([mmap]
format = 2

[[component]]
node = "."
type = "SchemaScript"

[[node]]
name = "Root"
)");
  auto& registry = Mercury::TypeRegistry::Instance();
  Mercury::ComponentInfo fake;
  fake.name = "IntrospectionFakeScript";
  fake.description = "registered before ValidateProject";
  fake.is_script = true;
  registry.RegisterComponent(fake);

  const auto report = Mercury::introspection::ValidateProject(*project);

  // The registry is unchanged: the fake script survived, and the schema's
  // component was not added behind the caller's back.
  const Mercury::ComponentInfo* kept =
      registry.FindComponent("IntrospectionFakeScript");
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(kept->description, "registered before ValidateProject");
  EXPECT_EQ(registry.FindComponent("SchemaScript"), nullptr);
  // The schema's component still reports as unknown, with no suggestion.
  EXPECT_TRUE(HasDiagnostic(report, "SchemaScript")) << report.ToText();
}

class InspectAssetTest : public ::testing::Test {
 protected:
  void SetUp() override {
    project_ = MakeProject(fs::path(testing::TempDir()) /
                           "mercury_introspection_inspect");
  }

  std::shared_ptr<Mercury::Project> project_;
};

TEST_F(InspectAssetTest, ModelBoundsNodesAndClips) {
  WriteFile(project_->GetRoot() / "models" / "triangle.obj",
            "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
  std::string json, error;
  ASSERT_TRUE(Mercury::introspection::InspectAsset(
      *project_, "res://models/triangle.obj", &json, &error))
      << error;
  const auto document = nlohmann::json::parse(json);
  EXPECT_EQ(document["type"], "Model");
  EXPECT_TRUE(document.contains("note"));
  EXPECT_EQ(document["bounds"]["min"], (std::vector<double>{0.0, 0.0, 0.0}));
  EXPECT_EQ(document["bounds"]["max"], (std::vector<double>{1.0, 1.0, 0.0}));
  ASSERT_GT(document["nodes"].size(), 0);
  EXPECT_FALSE(document["nodes"][0]["name"].get<std::string>().empty());
}

TEST_F(InspectAssetTest, TextureDimensionsAndFormat) {
  const fs::path texture =
      fs::path(MERCURY_SOURCE_DIR) / "assets" / "button_square_flat.png";
  ASSERT_TRUE(fs::exists(texture)) << texture;
  fs::create_directories(project_->GetRoot() / "assets");
  fs::copy(texture, project_->GetRoot() / "assets" / "button.png");
  std::string json, error;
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
            MakeWav(48000, 2, 48000));  // exactly one second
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
  std::string json, error;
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
  std::string error;
  ASSERT_TRUE(map.LoadFromString(R"([mmap]
format = 2

[[component]]
node = "Ball"
type = "Rigidbody"
[component.props]
mass = 2.0

[[component]]
node = "Ball"
type = "DumpProbe"
[component.props]
speed = 12.5

[[node]]
name = "Root"

[[node]]
name = "Ball"
parent = "."
tag = "ball"
layer = 3
)",
                                 &error))
      << error;
  Mercury::MapScene scene(project, Mercury::MapScene::Mode::kPlay);
  scene.Instantiate(map);
  Mercury::GameObject ball = scene.Find("Ball");
  ASSERT_TRUE(ball);
  ball.GetTransform()->SetPosition({1.0f, 2.0f, -3.0f});
  ball.GetTransform()->SetRotate({0.0f, 90.0f, 0.0f});
  ball.GetTransform()->SetScale({2.0f, 2.0f, 2.0f});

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
  std::string error;
  ASSERT_TRUE(map.LoadFromString(R"([mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Child"
parent = "."
)",
                                 &error))
      << error;
  Mercury::MapScene scene(project, Mercury::MapScene::Mode::kPlay);
  scene.Instantiate(map);
  const auto document = nlohmann::json::parse(
      Mercury::introspection::DumpSceneJson(scene, {}, &error));
  ASSERT_TRUE(error.empty()) << error;
  EXPECT_EQ(document["nodes"].size(), 2u);
}

// Regression for #572: ValidateProject surfaces invalid .manim transition
// condition operators and lengths.
TEST(ValidateProjectTest, ReportsInvalidAnimatorConditionOperators) {
  auto project =
      MakeProject(Mercury::test::CacheDir() / "validate_bad_manim_cond");
  WriteFile(project->GetRoot() / "anim" / "bad.manim", R"([manimator]
format = 2

[[parameter]]
name = "Speed"
type = "float"

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Idle"
default = true
[state.props]
clip = "Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Idle"
[transition.props]
conditions = [["Speed", ">", 0.5]]
)");
  const auto report = Mercury::introspection::ValidateProject(*project);
  bool found = false;
  for (const auto& d : report.diagnostics) {
    if (d.message.find("unknown operator") != std::string::npos) {
      found = true;
      EXPECT_GT(d.line, 0);
    }
  }
  EXPECT_TRUE(found);
}

// Regression for #430: ClearSchemaScripts also removes schema-loaded asset
// types, and ValidateProject does not mutate TypeRegistry::Instance().
TEST(TypeRegistryIsolationTest, ClearSchemaScriptsAndValidateProjectIsolated) {
  Mercury::TypeRegistry reg = Mercury::TypeRegistry::CloneBuiltins();
  Mercury::AssetTypeInfo schema_asset;
  schema_asset.name = "LeakedSchemaAsset";
  schema_asset.from_game = true;
  schema_asset.native_asset = false;
  reg.RegisterAssetType(schema_asset);
  ASSERT_NE(reg.FindAssetType("LeakedSchemaAsset"), nullptr);
  reg.ClearSchemaScripts();
  EXPECT_EQ(reg.FindAssetType("LeakedSchemaAsset"), nullptr);

  auto project =
      MakeProject(Mercury::test::CacheDir() / "validate_registry_isolated");
  WriteFile(project->GetRoot() / ".mercury" / "scripts.mschema", R"([mschema]
format = 2

[[script]]
name = "ProjectOnlyScript"

[[asset]]
name = "ProjectOnlyAsset"
)");
  Mercury::TypeRegistry::Instance().ClearSchemaScripts();
  (void)Mercury::introspection::ValidateProject(*project);
  EXPECT_EQ(
      Mercury::TypeRegistry::Instance().FindComponent("ProjectOnlyScript"),
      nullptr);
  EXPECT_EQ(Mercury::TypeRegistry::Instance().FindAssetType("ProjectOnlyAsset"),
            nullptr);
}

// Regression for #543: PrefabCache retries loading a prefab once it exists
// instead of caching a load failure forever.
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
  const Mercury::Map* loaded = cache.Get("res://prefabs/enemy.mprefab");
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->GetRoot(), nullptr);
  EXPECT_EQ(loaded->GetRoot()->name, "Enemy");
}

// Regression for #515: os::CopyFileAtomic replaces symlinks at dest instead
// of overwriting the symlink target.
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

// Regression for #510: Model texture / MTL references must stay contained
// within allowed_root (project root) and never read files outside it.
TEST(ModelContainmentTest, RejectsExternalTextureAndMtlTraversal) {
  const fs::path base = Mercury::test::CacheDir() / "model_containment_test";
  std::error_code ec;
  fs::remove_all(base, ec);
  const fs::path proj = base / "proj";
  fs::create_directories(proj / "assets");

  // Put a real 1x1 PNG and MTL outside the project root.
  const unsigned char kTinyPng[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
      0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00,
      0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
      0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99, 0x3D, 0x1D, 0x00, 0x00,
      0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
  {
    std::ofstream png(base / "secret.png", std::ios::binary);
    png.write(reinterpret_cast<const char*>(kTinyPng), sizeof(kTinyPng));
  }
  WriteFile(proj / "assets" / "m.mtl",
            "newmtl Mat\nKd 1 1 1\nmap_Kd ../../secret.png\n");
  WriteFile(proj / "assets" / "m.obj",
            "mtllib m.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Mat\nf 1 2 3\n");

  Mercury::ModelImportSettings settings;
  settings.allowed_root = proj;
  std::string error;
  auto model = Mercury::Model::Load((proj / "assets" / "m.obj").string(),
                                    settings, &error);
  ASSERT_NE(model, nullptr) << error;
  for (const auto& mat : model->Materials()) {
    EXPECT_EQ(mat.texture, nullptr)
        << "texture outside project root must not be loaded";
  }
  fs::remove_all(base, ec);
}
