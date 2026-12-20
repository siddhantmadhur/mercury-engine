// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests for Mercury's in-memory Variant/PropertyList/Document model and
// canonical text writer (runtime parsing is handled at cook time by
// mercury-cook; see serialization/mtext.h).

#include "serialization/mtext.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <random>

#include "project/map.h"
#include "test_cook_helper.h"
#include "version.h"

using namespace Mercury;

TEST(MText, PropertyListAccessorsAndVariants) {
  mtext::PropertyList p;
  p.Set("speed", 60.0);
  p.Set("count", int64_t{3});
  p.Set("alive", true);
  p.Set("label", "a \"quoted\" \\ string");
  p.Set("position", glm::vec3(1, -2.5f, 300));
  p.Set("size", glm::vec2(2, 2));
  p.Set("tint", mtext::Color{glm::vec4(1, 0.5f, 0, 1)});
  p.Set("target", mtext::NodePath{"Walls/Left"});
  p.Set("material", mtext::ExtResource{"1"});
  p.Set("texture", mtext::Resource{"res://ball.png"});
  p.Set("tags", mtext::Array{mtext::Variant(1), mtext::Variant("two"),
                             mtext::Array{mtext::Variant(3.0)}});
  p.Set("nothing", mtext::Variant());

  EXPECT_DOUBLE_EQ(p.GetFloat("speed"), 60.0);
  EXPECT_EQ(p.Get("speed")->GetType(), mtext::Variant::Type::kFloat);
  EXPECT_EQ(p.GetInt("count"), 3);
  EXPECT_EQ(p.Get("count")->GetType(), mtext::Variant::Type::kInt);
  EXPECT_TRUE(p.GetBool("alive"));
  EXPECT_EQ(p.GetString("label"), "a \"quoted\" \\ string");
  EXPECT_EQ(*p.Get("position")->Get<glm::vec3>(), glm::vec3(1, -2.5f, 300));
  EXPECT_EQ(*p.Get("size")->Get<glm::vec2>(), glm::vec2(2, 2));
  EXPECT_EQ(p.Get("tint")->Get<mtext::Color>()->rgba, glm::vec4(1, 0.5f, 0, 1));
  EXPECT_EQ(p.Get("target")->Get<mtext::NodePath>()->path, "Walls/Left");
  EXPECT_EQ(p.Get("material")->Get<mtext::ExtResource>()->id, "1");
  EXPECT_EQ(p.Get("texture")->Get<mtext::Resource>()->path, "res://ball.png");
  const auto* tags = p.Get("tags")->Get<mtext::Array>();
  ASSERT_NE(tags, nullptr);
  ASSERT_EQ(tags->size(), 3u);
  EXPECT_EQ(*(*tags)[1].Get<std::string>(), "two");
  EXPECT_TRUE(p.Get("nothing")->IsNil());
}

TEST(MText, WriterFormatsAllVariantTypesAndIsCanonical) {
  mtext::Document doc;
  auto& header = doc.Add("mmap");
  header.attributes.Set("editor_version", MERCURY_VERSION_STRING);
  header.attributes.Set("format", 2);

  auto& node = doc.Add("node");
  node.attributes.Set("parent", ".");
  node.attributes.Set("name", "Ball");
  node.properties.Set("alive", true);
  node.properties.Set("count", int64_t{3});
  node.properties.Set("material", mtext::ExtResource{"1"});
  node.properties.Set("nothing", mtext::Variant());
  node.properties.Set("position", glm::vec3(0.5f, -2.0f, 300.0f));
  node.properties.Set("size", glm::vec2(2.0f, 0.25f));
  node.properties.Set("target", mtext::NodePath{"Walls/Left"});
  node.properties.Set("texture", mtext::Resource{"res://ball.png"});
  node.properties.Set("tint", mtext::Color{glm::vec4(1.0f, 0.5f, 0.0f, 0.8f)});

  auto& component = doc.Add("component");
  component.attributes.Set("type", "Transform");
  component.properties.Set("speed", 0.45);
  component.properties.Set("alive", true);

  auto& ext = doc.Add("ext_resource");
  ext.attributes.Set("path", "res://a.png");
  ext.attributes.Set("id", "1");

  const std::string text = mtext::Write(doc);
  EXPECT_NE(text.find("[mmap]\n"), std::string::npos) << text;
  EXPECT_NE(text.find("format = 2\n"), std::string::npos) << text;
  EXPECT_NE(text.find("editor_version = \"" MERCURY_VERSION_STRING "\"\n"),
            std::string::npos)
      << text;
  EXPECT_NE(text.find("[[component]]"), std::string::npos) << text;
  EXPECT_LT(text.find("[[component]]"), text.find("[[ext_resource]]"));
  EXPECT_LT(text.find("[[ext_resource]]"), text.find("[[node]]"));
  EXPECT_NE(text.find("name = \"Ball\"\nparent = \".\"\n"), std::string::npos)
      << text;
  EXPECT_NE(text.find("position = { vec3 = [0.5, -2.0, 300.0] }"),
            std::string::npos)
      << text;
  EXPECT_NE(text.find("material = { ext = \"1\" }"), std::string::npos) << text;
  EXPECT_NE(text.find("nothing = { nil = true }"), std::string::npos) << text;
  // Deterministic across repeated writes.
  EXPECT_EQ(mtext::Write(doc), text);
}

TEST(MText, FloatFieldsPrintAtFloatPrecision) {
  EXPECT_EQ(mtext::WriteValue(mtext::Variant(0.45f)), "0.45");
  EXPECT_EQ(mtext::WriteValue(mtext::Variant(0.1)), "0.1");
  EXPECT_EQ(mtext::WriteValue(mtext::Variant(-0.0)), "0.0");
  EXPECT_EQ(mtext::WriteValue(mtext::Variant(glm::vec3(-0.0f, 1, 2))),
            "{ vec3 = [0.0, 1.0, 2.0] }");
}

TEST(MText, CookedMapLoadsSectionsInAnyOrder) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_mtext_map_test_" + std::to_string(std::random_device{}()));
  std::string error;
  const auto map_path =
      Mercury::test::WriteAndCookAsset(dir, "maps/main.mmap", R"([mmap]
format = 2

[[component]]
node = "."
type = "Transform"

[component.props]
position = { vec3 = [1.0, 2.0, 3.0] }

[[node]]
name = "Ball"

[[node]]
name = "Walls"
parent = "."

[[component]]
node = "Walls"
type = "MeshRenderer"

[component.props]
texture = { ext = "1" }

[[ext_resource]]
id = "1"
path = "res://mat.png"
type = "Texture"
)",
                                       &error);
  ASSERT_FALSE(map_path.empty()) << error;

  Map map;
  ASSERT_TRUE(map.Load(map_path, &error)) << error;
  const MapNode* root = map.GetRoot();
  ASSERT_NE(root, nullptr);
  EXPECT_EQ(root->name, "Ball");
  const ComponentData* transform = root->FindComponent("Transform", 0);
  ASSERT_NE(transform, nullptr);
  EXPECT_EQ(*transform->properties.Get("position")->Get<glm::vec3>(),
            glm::vec3(1.0f, 2.0f, 3.0f));
  ASSERT_EQ(root->children.size(), 1u);
  EXPECT_EQ(root->children[0]->name, "Walls");
  const ComponentData* mesh =
      root->children[0]->FindComponent("MeshRenderer", 0);
  ASSERT_NE(mesh, nullptr);
  EXPECT_EQ(mesh->properties.Get("texture")->Get<mtext::Resource>()->path,
            "res://mat.png");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
