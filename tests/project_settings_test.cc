// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the build settings the editor derives from a project.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "introspection/introspection.h"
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

  // Malformed entries on disk fail Project::Load.
  for (const std::string& snippet : {
           "defines = [\"BAD=1;evil\"]\n",
           "include_dirs = [\"../escape\"]\n",
           "libraries = [\"-lbad\"]\n",
           "libraries = [\"C:/outside/foo.lib\"]\n",
       }) {
    const auto bad = dir / "bad_fields.mproj";
    {
      std::ofstream out(bad);
      out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
             "[project.props]\nname = \"Bad\"\n\n[[build]]\n[build.props]\n"
             "target = \"game\"\n"
          << snippet;
    }
    std::string load_err;
    EXPECT_EQ(Project::Load(bad, &load_err), nullptr) << snippet;
    EXPECT_NE(load_err.find("invalid [build]"), std::string::npos) << load_err;
  }

  std::filesystem::remove_all(dir);
}

TEST(ProjectSettings, ValidateProjectAcceptsBuildPackageAndCrashReportingKeys) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("mercury_validate_project_keys_" +
                    std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir / "Content" / "Maps");
  {
    std::ofstream map(dir / "Content" / "Maps" / "main.mmap");
    map << "[mmap]\nformat = 2\neditor_version = \"1.0.1\"\n\n"
           "[[node]]\nname = \"Root\"\n";
  }
  const auto file = dir / "game.mproj";
  auto project = Project::Create(file, "Validated Game");
  ASSERT_NE(project, nullptr);
  ASSERT_TRUE(project->SetBuildTarget("validated_game"));
  ASSERT_TRUE(project->SetBuildDefines({"ENABLE_HUD=1", "DEMO_MODE"}));
  ASSERT_TRUE(project->SetBuildIncludeDirs({"third_party/enet/include"}));
  ASSERT_TRUE(
      project->SetBuildLibraries({"enet", "third_party/enet/libenet.a"}));
  project->SetPackageTitle("Validated Game");
  project->SetPackagePublisher("Studio");
  project->SetPackageVersion("1.0.1");
  project->SetPackageBundleId("com.studio.validated");
  project->SetPackageDescription("Test package");
  project->SetCrashReportingEnabled(true);
  ASSERT_TRUE(project->SetCrashReportingSentryDsn(
      "https://public@o12345.ingest.sentry.io/67890"));
  ASSERT_TRUE(project->Save());

  std::string error;
  auto loaded = Project::Load(file, &error);
  ASSERT_NE(loaded, nullptr) << error;

  const auto report = introspection::ValidateProject(*loaded);
  EXPECT_FALSE(report.HasErrors()) << report.ToText();

  // Typos in [crash_reporting] and [package] must be flagged by
  // ValidateProject.
  {
    std::ofstream out(file, std::ios::app);
    out << "\n[[crash_reporting]]\n[crash_reporting.props]\n"
           "sentry_dsnn = \"typo\"\n"
           "\n[[package]]\n[package.props]\n"
           "pubisher = \"typo\"\n";
  }
  const auto bad_report = introspection::ValidateProject(*loaded);
  EXPECT_TRUE(bad_report.HasErrors()) << bad_report.ToText();
  const std::string text = bad_report.ToText();
  EXPECT_NE(text.find("sentry_dsnn"), std::string::npos) << text;
  EXPECT_NE(text.find("pubisher"), std::string::npos) << text;

  std::filesystem::remove_all(dir);
}

TEST(ProjectSettings, RejectsFutureAndNonIntegerLayoutVersion) {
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
  std::string error;
  EXPECT_EQ(Project::Load(future, &error), nullptr);
  EXPECT_NE(error.find("layout_version 99"), std::string::npos) << error;
  EXPECT_NE(error.find("upgrade"), std::string::npos) << error;

  const auto non_int = dir / "non_int.mproj";
  {
    std::ofstream out(non_int);
    out << "[project]\nformat = 2\neditor_version = \"1.0.1\"\n"
           "[project.props]\nname = \"BadFloat\"\nlayout_version = 2.5\n";
  }
  error.clear();
  EXPECT_EQ(Project::Load(non_int, &error), nullptr);
  EXPECT_NE(error.find("invalid [project] layout_version"), std::string::npos)
      << error;

  std::filesystem::remove_all(dir);
}
