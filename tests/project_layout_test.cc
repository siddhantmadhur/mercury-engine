// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "project/project.h"
#include "project/project_layout.h"
#include "test_cook_helper.h"
#include "test_env.h"

using namespace Mercury;

TEST(ProjectLayout, VersionDescriptorsMatchV1AndV2Conventions) {
  const ProjectLayout& v1 = ProjectLayoutForVersion(1);
  EXPECT_EQ(v1.version, 1);
  EXPECT_EQ(v1.source_dir, "src");
  EXPECT_EQ(v1.generated_dir, "src/generated");
  EXPECT_EQ(v1.extensions_dir, "system");
  EXPECT_EQ(v1.content_dir, "");
  EXPECT_EQ(v1.maps_dir, "maps");
  EXPECT_EQ(v1.assets_dir, "assets");
  EXPECT_EQ(v1.materials_dir, "assets");
  EXPECT_EQ(v1.interface_dir, "ui");
  EXPECT_EQ(v1.input_dir, "input");
  EXPECT_EQ(v1.animations_dir, "animations");
  EXPECT_EQ(v1.tests_dir, "tests");
  EXPECT_EQ(v1.builds_dir, "Builds");
  EXPECT_EQ(v1.default_main_map, "res://maps/main.mmap");
  EXPECT_EQ(v1.default_input_header, "res://src/generated/game_input.h");

  const ProjectLayout& v2 = ProjectLayoutForVersion(2);
  EXPECT_EQ(v2.version, 2);
  EXPECT_EQ(v2.source_dir, "Source");
  EXPECT_EQ(v2.generated_dir, "Source/Generated");
  EXPECT_EQ(v2.extensions_dir, "Extensions");
  EXPECT_EQ(v2.content_dir, "Content");
  EXPECT_EQ(v2.maps_dir, "Content/Maps");
  EXPECT_EQ(v2.assets_dir, "Content/Assets");
  EXPECT_EQ(v2.materials_dir, "Content/Materials");
  EXPECT_EQ(v2.prefabs_dir, "Content/Prefabs");
  EXPECT_EQ(v2.animations_dir, "Content/Animations");
  EXPECT_EQ(v2.interface_dir, "Content/Interface");
  EXPECT_EQ(v2.input_dir, "Content/Input");
  EXPECT_EQ(v2.tests_dir, "Tests");
  EXPECT_EQ(v2.builds_dir, "Builds");
  EXPECT_EQ(v2.default_main_map, "res://Content/Maps/main.mmap");
  EXPECT_EQ(v2.default_material_asset,
            "res://Content/Materials/default.masset");
  EXPECT_EQ(v2.default_input_actions, "res://Content/Input/actions.minput");
  EXPECT_EQ(v2.default_input_header, "res://Source/Generated/game_input.h");
  EXPECT_EQ(v2.default_input_include, "Generated/game_input.h");

  EXPECT_TRUE(v2.IsSourceResPath("res://Source/player.cc"));
  EXPECT_FALSE(v2.IsSourceResPath("res://Sources/player.cc"));
  EXPECT_TRUE(v2.IsExtensionsResPath("res://Extensions/tool.cc"));
  EXPECT_EQ(v2.ResPath(v2.maps_dir, "level1.mmap"),
            "res://Content/Maps/level1.mmap");
}

TEST(ProjectLayout, MissingLayoutVersionDefaultsToLegacyV1) {
  const Mercury::test::ScopedTempDir temp("mercury_layout_v1");
  const auto& dir = temp.Path();
  const auto file = dir / "legacy.mproj";
  {
    std::ofstream out(file);
    out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
           "[project.props]\nname = \"Legacy\"\n"
           "main_map = \"res://maps/main.mmap\"\n";
  }

  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto project = Project::Load(file, &error);
  ASSERT_NE(project, nullptr) << error;
  EXPECT_EQ(project->GetLayoutVersion(), 1);
  EXPECT_TRUE(project->NeedsLayoutMigration());
  EXPECT_EQ(project->GetLayout().source_dir, "src");
  EXPECT_EQ(project->GetLayout().extensions_dir, "system");
}

TEST(ProjectLayout, V2ProjectRoundTripsLayoutVersion) {
  const Mercury::test::ScopedTempDir temp("mercury_layout_v2");
  const auto& dir = temp.Path();
  const auto file = dir / "modern.mproj";
  auto created = Project::Create(file, "Modern", kLatestProjectLayoutVersion);
  ASSERT_NE(created, nullptr);
  EXPECT_EQ(created->GetLayoutVersion(), 2);
  EXPECT_FALSE(created->NeedsLayoutMigration());
  EXPECT_EQ(created->GetMainMap(), "res://Content/Maps/main.mmap");
  ASSERT_TRUE(created->Save());

  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto loaded = Project::Load(file, &error);
  ASSERT_NE(loaded, nullptr) << error;
  EXPECT_EQ(loaded->GetLayoutVersion(), 2);
  EXPECT_FALSE(loaded->NeedsLayoutMigration());
  EXPECT_EQ(loaded->GetLayout().source_dir, "Source");
  EXPECT_EQ(loaded->GetLayout().extensions_dir, "Extensions");
  EXPECT_EQ(loaded->GetMainMap(), "res://Content/Maps/main.mmap");
}

TEST(ProjectLayout, RejectsUnsupportedOrInvalidLayoutVersions) {
  {
    const Mercury::test::ScopedTempDir temp("mercury_layout_newer");
    const auto& dir = temp.Path();
    const auto newer = dir / "newer.mproj";
    {
      std::ofstream out(newer);
      out << "[project]\nformat = 2\neditor_version = \"2.0.0\"\n"
             "[project.props]\nname = \"Future\"\nlayout_version = 99\n";
    }
    std::string cook_err;
    if (Mercury::test::CookProject(dir, &cook_err, true)) {
      std::string error;
      EXPECT_EQ(Project::Load(newer, &error), nullptr);
      EXPECT_NE(error.find("newer than this engine supports"),
                std::string::npos)
          << error;
    }
  }

  {
    const Mercury::test::ScopedTempDir temp("mercury_layout_zero");
    const auto& dir = temp.Path();
    const auto zero = dir / "zero.mproj";
    {
      std::ofstream out(zero);
      out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
             "[project.props]\nname = \"Zero\"\nlayout_version = 0\n";
    }
    std::string cook_err;
    if (Mercury::test::CookProject(dir, &cook_err, true)) {
      std::string error;
      EXPECT_EQ(Project::Load(zero, &error), nullptr);
      EXPECT_NE(error.find("invalid"), std::string::npos) << error;
    }
  }
}
