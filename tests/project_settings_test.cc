// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the build and package settings derived from cooked Project assets.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "project/project.h"
#include "serialization/mtext.h"
#include "test_cook_helper.h"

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
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto project = Project::Load(file, &error);
  ASSERT_NE(project, nullptr) << error;
  EXPECT_EQ(project->GetBuildSystemsTarget(), "game_systems");

  // An explicit [build] systems_target wins.
  project->GetDocument().Find("build")->properties.Set("systems_target",
                                                       "my_tools");
  EXPECT_EQ(project->GetBuildSystemsTarget(), "my_tools");

  // Without a build target there is no default systems target.
  const auto as_dir = dir / "as_sub";
  std::filesystem::create_directories(as_dir);
  auto anascript = as_dir / "as.mproj";
  {
    std::ofstream out(anascript);
    out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
           "[project.props]\nname = \"As\"\n";
  }
  ASSERT_TRUE(Mercury::test::CookProject(as_dir, &error, true)) << error;
  auto as_project = Project::Load(anascript, &error);
  ASSERT_NE(as_project, nullptr) << error;
  EXPECT_EQ(as_project->GetBuildSystemsTarget(), "");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(ProjectSettings, RejectsTargetsThatCouldInjectCMake) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_project_bad_targets_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);

  for (const std::string& bad : {"game)", "-game", "a/b", "game;evil",
                                 "game\nexecute_process(rm)", "game name"}) {
    const auto sub = dir / ("bad_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(sub);
    const auto file = sub / "bad.mproj";
    {
      std::ofstream out(file);
      out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
             "[project.props]\nname = \"Bad\"\n\n[[build]]\n[build.props]\n"
             "target = "
          << mtext::WriteValue(mtext::Variant(bad)) << "\n";
    }
    std::string cook_err;
    const bool cooked = Mercury::test::CookProject(sub, &cook_err, true);
    if (cooked) {
      std::string error;
      EXPECT_EQ(Project::Load(file, &error), nullptr) << bad;
      EXPECT_NE(error.find("[build] target"), std::string::npos) << error;
    }
  }

  // A name that is valid CMake syntax still loads.
  const auto good_dir = dir / "good";
  std::filesystem::create_directories(good_dir);
  const auto good = good_dir / "good.mproj";
  {
    std::ofstream out(good);
    out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
           "[project.props]\nname = \"Good\"\n\n[[build]]\n[build.props]\n"
           "target = \"game_1.0+debug\"\n";
  }
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(good_dir, &error, true)) << error;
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

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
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
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto reloaded = Project::Load(file, &error);
  ASSERT_NE(reloaded, nullptr) << error;
  EXPECT_EQ(reloaded->GetPackageTitle(), "Cool Game Deluxe");
  EXPECT_EQ(reloaded->GetPackagePublisher(), "Mercury Studio");
  EXPECT_EQ(reloaded->GetPackageVersion(), "2.3.4");
  EXPECT_EQ(reloaded->GetPackageBundleId(), "com.example.coolgame");
  EXPECT_EQ(reloaded->GetPackageDescription(), "An arcade physics game");
  EXPECT_EQ(reloaded->GetPackageIcon(), "res://assets/icons/game.png");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(ProjectSettings, DeclarativeBuildFieldsRoundTripAndRejectInjection) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("mercury_project_build_fields_" +
                    std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);
  const auto file = dir / "game.mproj";

  auto project = Project::Create(file, "Declarative Build");
  ASSERT_NE(project, nullptr);
  EXPECT_TRUE(project->SetBuildTarget("decl_game"));
  EXPECT_TRUE(project->SetBuildDefines({"ENABLE_HUD=1", "DEMO_MODE"}));
  EXPECT_TRUE(
      project->SetBuildIncludeDirs({"third_party/enet/include", "inc"}));
  EXPECT_TRUE(project->SetBuildLibraries({"enet", "z", "Foo::Bar"}));
  ASSERT_TRUE(project->Save());

  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(dir, &error, true)) << error;
  auto reloaded = Project::Load(file, &error);
  ASSERT_NE(reloaded, nullptr) << error;
  EXPECT_EQ(reloaded->GetBuildDefines(),
            (std::vector<std::string>{"ENABLE_HUD=1", "DEMO_MODE"}));
  EXPECT_EQ(reloaded->GetBuildIncludeDirs(),
            (std::vector<std::string>{"third_party/enet/include", "inc"}));
  EXPECT_EQ(reloaded->GetBuildLibraries(),
            (std::vector<std::string>{"enet", "z", "Foo::Bar"}));

  // Setters reject invalid / injection values without modifying existing state.
  EXPECT_FALSE(reloaded->SetBuildDefines({"BAD=1)\nexecute_process(rm)"}));
  EXPECT_FALSE(reloaded->SetBuildDefines({"1STARTS_WITH_DIGIT"}));
  EXPECT_FALSE(reloaded->SetBuildDefines({"HAS SPACE=1"}));
  EXPECT_FALSE(reloaded->SetBuildIncludeDirs({"../outside"}));
  EXPECT_FALSE(reloaded->SetBuildIncludeDirs({"/etc/passwd"}));
  EXPECT_FALSE(reloaded->SetBuildIncludeDirs({"a/b;evil"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"-Wl,--evil"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"enet)\nexecute_process(x)"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"../libevil.a"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"C:/outside/foo.lib"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"D:foo.lib"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"Foo::"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"Foo:::Bar"}));
  EXPECT_FALSE(reloaded->SetBuildLibraries({"Foo::Bar/baz"}));
  EXPECT_TRUE(
      reloaded->SetBuildLibraries({"enet", "Foo::Bar", "third_party/liba.a"}));

  // Malformed entries fail either at cook time or Project::Load.
  for (const std::string& snippet : {
           "defines = [\"BAD=1;evil\"]\n",
           "include_dirs = [\"../escape\"]\n",
           "libraries = [\"-lbad\"]\n",
           "libraries = [\"C:/outside/foo.lib\"]\n",
       }) {
    const auto sub = dir / ("bad_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(sub);
    const auto bad = sub / "bad_fields.mproj";
    {
      std::ofstream out(bad);
      out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
             "[project.props]\nname = \"Bad\"\n\n[[build]]\n[build.props]\n"
             "target = \"game\"\n"
          << snippet;
    }
    std::string cook_err;
    if (Mercury::test::CookProject(sub, &cook_err, true)) {
      std::string load_err;
      EXPECT_EQ(Project::Load(bad, &load_err), nullptr) << snippet;
      EXPECT_NE(load_err.find("[build]"), std::string::npos) << load_err;
    }
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(ProjectSettings, RejectsFutureLayoutVersion) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("mercury_future_layout_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);

  const auto future = dir / "future.mproj";
  {
    std::ofstream out(future);
    out << "[project]\nformat = 2\neditor_version = \"3.0.0\"\n"
           "[project.props]\nname = \"Future\"\nlayout_version = 99\n";
  }
  std::string cook_err;
  if (Mercury::test::CookProject(dir, &cook_err, true)) {
    std::string error;
    EXPECT_EQ(Project::Load(future, &error), nullptr);
    EXPECT_NE(error.find("layout_version 99"), std::string::npos) << error;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
