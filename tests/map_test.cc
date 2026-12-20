// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project/map.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#include "project/asset_database.h"
#include "project/project.h"
#include "scene/map_scene.h"
#include "test_cook_helper.h"

using namespace Mercury;

namespace {

const std::filesystem::path kPong =
    std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/pong";
const std::filesystem::path kRollABall =
    std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/roll_a_ball";
const std::filesystem::path kMonkeyBall =
    std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/monkey_ball";

}  // namespace

TEST(Map, EveryRepoExampleCooksAndLoads) {
  const std::filesystem::path examples_dir =
      std::filesystem::path(MERCURY_SOURCE_DIR) / "examples";
  int checked = 0;
  for (const char* name : {"cpp_hello", "roll_a_ball", "pong", "breakout",
                           "space_invaders", "monkey_ball"}) {
    const auto proj_dir = examples_dir / name;
    std::string error;
    ASSERT_TRUE(Mercury::test::CookProject(proj_dir, &error))
        << name << ": " << error;
    for (auto it = std::filesystem::recursive_directory_iterator(proj_dir);
         it != std::filesystem::recursive_directory_iterator(); ++it) {
      if (!it->is_regular_file()) continue;
      if (it->path().string().find(".mercury") != std::string::npos) continue;
      const std::string ext = it->path().extension().string();
      if (ext != ".mmap" && ext != ".mprefab") continue;
      SCOPED_TRACE(it->path().string());
      Map map;
      ASSERT_TRUE(map.Load(it->path(), &error)) << error;
      ASSERT_NE(map.GetRoot(), nullptr);
      checked++;
    }
  }
  EXPECT_GE(checked, 6) << "expected the six example maps";
}

TEST(Project, ReadsGravity) {
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(kRollABall, &error)) << error;
  ASSERT_TRUE(Mercury::test::CookProject(kPong, &error)) << error;
  auto project = Project::Load(kRollABall / "roll_a_ball.mproj", &error);
  ASSERT_TRUE(project) << error;
  EXPECT_FLOAT_EQ(project->GetGravity().y, -9.81f);
  // Projects without a [physics] section get Earth gravity too.
  auto pong = Project::Load(kPong / "pong.mproj", &error);
  ASSERT_TRUE(pong) << error;
  EXPECT_FLOAT_EQ(pong->GetGravity().y, -9.81f);
}

TEST(Map, PongMapStructure) {
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(kPong, &error)) << error;
  Map map;
  ASSERT_TRUE(map.Load(kPong / "Content/Maps/main.mmap", &error)) << error;
  EXPECT_EQ(map.GetRoot()->name, "Pong");
  auto ball = map.FindNode("Ball");
  ASSERT_NE(ball, nullptr);
  auto sprite = ball->FindComponent("SpriteRenderer");
  ASSERT_NE(sprite, nullptr);
  // ExtResource ids become res:// paths in memory.
  EXPECT_EQ(sprite->properties.Get("material")->Get<mtext::Resource>()->path,
            "res://Content/Assets/white.masset");
  auto left = map.FindNode("Walls/Left");
  ASSERT_NE(left, nullptr);
  EXPECT_EQ(left->GetPath(), "Walls/Left");
  EXPECT_EQ(left->parent, map.FindNode("Walls"));
}

TEST(Map, RejectsCorruptCookedBuffers) {
  Map map;
  std::string error;
  const std::vector<uint8_t> garbage = {'N', 'O', 'P', 'E', 1, 2, 3, 4};
  EXPECT_FALSE(map.LoadCooked(garbage, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(map.Load("/nonexistent/does_not_exist.mmap", &error));
}

TEST(Map, EditingKeepsNamesUniqueAndUpdatesNodePaths) {
  Map map;
  auto walls = map.AddNode(map.GetRoot(), "Walls");
  auto left = map.AddNode(walls, "Left");
  auto again = map.AddNode(walls, "Left");
  EXPECT_EQ(again->name, "Left2");

  auto game = map.AddNode(map.GetRoot(), "Game");
  game->components.push_back({"Goal", {}});
  game->components[0].properties.Set("wall", mtext::NodePath{"Walls/Left"});
  game->components[0].properties.Set("group", mtext::NodePath{"Walls"});

  map.RenameNode(walls, "Edges");
  EXPECT_EQ(
      game->components[0].properties.Get("wall")->Get<mtext::NodePath>()->path,
      "Edges/Left");
  EXPECT_EQ(
      game->components[0].properties.Get("group")->Get<mtext::NodePath>()->path,
      "Edges");

  ASSERT_TRUE(map.ReparentNode(left, map.GetRoot()));
  EXPECT_EQ(left->GetPath(), "Left");
  EXPECT_EQ(
      game->components[0].properties.Get("wall")->Get<mtext::NodePath>()->path,
      "Left");
  EXPECT_FALSE(map.ReparentNode(walls, walls));

  auto copy = map.DuplicateNode(game);
  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->name, "Game2");
  EXPECT_NE(copy->uid, game->uid);
  EXPECT_EQ(copy->IndexInParent(), game->IndexInParent() + 1);

  EXPECT_TRUE(map.RemoveNode(walls));
  EXPECT_EQ(map.FindNode("Edges"), nullptr);
  EXPECT_FALSE(map.RemoveNode(map.GetRoot()));

  // A saved, cooked, and reloaded copy has the same structure.
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_map_edit_test_" + std::to_string(std::random_device{}()));
  std::string error;
  const auto saved_path = Mercury::test::WriteAndCookAsset(
      dir, "maps/edited.mmap", map.SaveToString(), &error);
  ASSERT_FALSE(saved_path.empty()) << error;
  Map reloaded;
  ASSERT_TRUE(reloaded.Load(saved_path, &error)) << error;
  EXPECT_EQ(reloaded.NodeCount(), map.NodeCount());
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(Project, ResolvesResPaths) {
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(kPong, &error)) << error;
  auto project = Project::Load(kPong / "pong.mproj", &error);
  ASSERT_TRUE(project) << error;
  EXPECT_EQ(project->GetName(), "Pong");
  EXPECT_EQ(project->GetMainMap(), "res://Content/Maps/main.mmap");
  EXPECT_EQ(project->GetWindowWidth(), 1280);
  const auto map_file = project->Resolve(project->GetMainMap());
  EXPECT_TRUE(std::filesystem::exists(map_file));
  EXPECT_EQ(project->ToResPath(map_file), "res://Content/Maps/main.mmap");
  EXPECT_EQ(project->ToResPath("/definitely/outside"), "");
}

TEST(Project, ResolveStaysInsideProject) {
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(kPong, &error)) << error;
  auto project = Project::Load(kPong / "pong.mproj", &error);
  ASSERT_TRUE(project) << error;
  EXPECT_FALSE(project->Resolve("res://maps/main.mmap").empty());
  EXPECT_FALSE(project->Resolve("res://maps/not_yet_saved.mmap").empty());
  EXPECT_TRUE(project->Resolve("res://../../../../etc/passwd").empty());
  EXPECT_TRUE(project->Resolve("../../../etc/passwd").empty());
  EXPECT_TRUE(project->Resolve("res:///etc/passwd").empty());
  EXPECT_TRUE(project->Resolve("/etc/passwd").empty());
  EXPECT_TRUE(project->Resolve("").empty());
  EXPECT_FALSE(
      project->Resolve((project->GetRoot() / "maps/main.mmap").string())
          .empty());
}

TEST(MapScene, CurrentCameraSetsSkyboxPath) {
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(kPong, &error)) << error;
  auto project = Project::Load(kPong / "pong.mproj", &error);
  ASSERT_TRUE(project) << error;

  Map map;
  auto* cam = map.AddNode(map.GetRoot(), "Camera");
  cam->components.push_back({"Transform", {}});
  ComponentData cam_comp{"Camera", {}};
  cam_comp.properties.Set("skybox", mtext::Resource{"res://assets/sky.png"});
  cam->components.push_back(std::move(cam_comp));

  MapScene scene(project, MapScene::Mode::kEdit);
  scene.Instantiate(map);
  EXPECT_EQ(scene.GetSkyboxPath(), project->Resolve("res://assets/sky.png"));

  // Without a skybox the renderer falls back to the background color.
  scene.Instantiate(Map());
  EXPECT_EQ(scene.GetSkyboxPath(), "");
}

// Load() hands out a snapshot: reloading a changed file must not rewrite the
// Asset a caller is still holding.
TEST(AssetDatabase, ReloadLeavesEarlierSnapshotsUntouched) {
  namespace fs = std::filesystem;
  const fs::path dir =
      fs::temp_directory_path() /
      ("asset_db_test_" + std::to_string(std::random_device{}()));
  fs::create_directories(dir / "assets");
  {
    std::ofstream(dir / "t.mproj")
        << "[project]\nformat = 2\n\n[project.props]\nname = \"t\"\n";
  }
  const auto write = [&](const char* value) {
    std::ofstream(dir / "assets/a.masset")
        << "[masset]\nformat = 2\n\ntype = \"Thing\"\n\n[masset.props]\n"
           "value = \""
        << value << "\"\n";
  };
  write("first");
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, /*force=*/true)) << error;
  auto project = Project::Load(dir / "t.mproj", &error);
  ASSERT_TRUE(project) << error;
  AssetDatabase assets(project);

  auto before = assets.Load("res://assets/a.masset");
  ASSERT_TRUE(before);
  EXPECT_EQ(assets.Load("res://assets/a.masset"), before);  // cached
  EXPECT_EQ(*before->properties.Get("value")->ToString(), "first");

  write("second");
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, /*force=*/true)) << error;
  fs::last_write_time(
      dir / "assets/a.masset",
      fs::last_write_time(dir / "assets/a.masset") + std::chrono::seconds(5));
  auto after = assets.Load("res://assets/a.masset");
  ASSERT_TRUE(after);
  EXPECT_NE(after, before);
  EXPECT_EQ(*after->properties.Get("value")->ToString(), "second");
  // The first snapshot is exactly as it was.
  EXPECT_EQ(*before->properties.Get("value")->ToString(), "first");

  // A path outside the project is refused rather than read.
  EXPECT_FALSE(assets.Load("res://../../../etc/hosts"));

  // A dangling symlink inside the project pointing outside is also rejected.
  std::error_code ec;
  fs::create_symlink("/nonexistent_mercury_outside_target",
                     dir / "assets" / "dangling.masset", ec);
  if (!ec) {
    EXPECT_TRUE(project->Resolve("res://assets/dangling.masset").empty());
  }
  fs::remove_all(dir, ec);
}
