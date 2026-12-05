// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the build settings the editor derives from a project.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "project/project.h"
#include "serialization/mtext.h"

using namespace Mercury;

TEST(ProjectSettings, BuildSystemsTargetDefaultsToTheBuildTargetSuffix) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_project_targets_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);
  const auto file = dir / "test.mproj";
  {
    std::ofstream out(file);
    out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
           "[project.props]\nname = \"Targets\"\n\n[[build]]\n[build.props]\n"
           "target = \"game\"\n";
  }

  std::string error;
  auto project = Project::Load(file, &error);
  ASSERT_NE(project, nullptr) << error;
  EXPECT_EQ(project->GetBuildSystemsTarget(), "game_systems");

  // An explicit [build] systems_target wins.
  project->GetDocument().Find("build")->properties.Set("systems_target",
                                                       "my_tools");
  EXPECT_EQ(project->GetBuildSystemsTarget(), "my_tools");

  // Without a build target there is no default systems target.
  auto anascript = dir / "as.mproj";
  {
    std::ofstream out(anascript);
    out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
           "[project.props]\nname = \"As\"\n";
  }
  auto as_project = Project::Load(anascript, &error);
  ASSERT_NE(as_project, nullptr) << error;
  EXPECT_EQ(as_project->GetBuildSystemsTarget(), "");

  std::filesystem::remove_all(dir);
}

TEST(ProjectSettings, RejectsTargetsThatCouldInjectCMake) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_project_bad_targets_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);

  for (const std::string& bad : {"game)", "-game", "a/b", "game;evil",
                                 "game\nexecute_process(rm)", "game name"}) {
    const auto file = dir / "bad.mproj";
    {
      std::ofstream out(file);
      out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
             "[project.props]\nname = \"Bad\"\n\n[[build]]\n[build.props]\n"
             "target = "
          << mtext::WriteValue(mtext::Variant(bad)) << "\n";
    }
    std::string error;
    EXPECT_EQ(Project::Load(file, &error), nullptr) << bad;
    EXPECT_NE(error.find("invalid [build] target"), std::string::npos) << error;
  }

  // A name that is valid CMake syntax still loads.
  const auto good = dir / "good.mproj";
  {
    std::ofstream out(good);
    out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
           "[project.props]\nname = \"Good\"\n\n[[build]]\n[build.props]\n"
           "target = \"game_1.0+debug\"\n";
  }
  std::string error;
  auto project = Project::Load(good, &error);
  ASSERT_NE(project, nullptr) << error;
  EXPECT_EQ(project->GetBuildTarget(), "game_1.0+debug");

  // Setters and documents edited in memory are checked too.
  EXPECT_TRUE(project->SetBuildTarget("another-game"));
  EXPECT_EQ(project->GetBuildTarget(), "another-game");
  EXPECT_FALSE(project->SetBuildTarget("bad name"));
  EXPECT_EQ(project->GetBuildTarget(), "another-game");
  project->GetDocument().Find("build")->properties.Set(
      "target", "game)\nexecute_process(rm)");
  EXPECT_EQ(project->GetBuildTarget(), "");
  project->GetDocument().Find("build")->properties.Set("systems_target",
                                                       "../escape");
  EXPECT_EQ(project->GetBuildSystemsTarget(), "");

  std::filesystem::remove_all(dir);
}

TEST(ProjectSettings, PackageMetadataDefaultsAndRoundTrip) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_project_package_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);
  const auto file = dir / "game.mproj";

  auto project = Project::Create(file, "Cool Game");
  ASSERT_NE(project, nullptr);
  EXPECT_EQ(project->GetPackageTitle(), "Cool Game");
  EXPECT_EQ(project->GetPackagePublisher(), "");
  EXPECT_EQ(project->GetPackageVersion(), "1.0.0");
  EXPECT_EQ(project->GetPackageBundleId(), "com.mercury.cool-game");
  EXPECT_EQ(project->GetPackageDescription(), "");
  EXPECT_EQ(project->GetPackageIcon(), "");

  project->SetPackageTitle("Cool Game Deluxe");
  project->SetPackagePublisher("Mercury Studio");
  project->SetPackageVersion("2.3.4");
  project->SetPackageBundleId("com.example.coolgame");
  project->SetPackageDescription("An arcade physics game");
  project->SetPackageIcon("res://assets/icons/game.png");
  ASSERT_TRUE(project->Save());

  std::string error;
  auto reloaded = Project::Load(file, &error);
  ASSERT_NE(reloaded, nullptr) << error;
  EXPECT_EQ(reloaded->GetPackageTitle(), "Cool Game Deluxe");
  EXPECT_EQ(reloaded->GetPackagePublisher(), "Mercury Studio");
  EXPECT_EQ(reloaded->GetPackageVersion(), "2.3.4");
  EXPECT_EQ(reloaded->GetPackageBundleId(), "com.example.coolgame");
  EXPECT_EQ(reloaded->GetPackageDescription(), "An arcade physics game");
  EXPECT_EQ(reloaded->GetPackageIcon(), "res://assets/icons/game.png");

  std::filesystem::remove_all(dir);
}
