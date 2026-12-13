// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the per-project editor-managed files: .mercury/cmake/CMakeLists.txt
// refreshed from .mproj without polluting the project root, .clangd refreshed
// from the running engine and [build] settings, and the compile_commands link.

#include "project_scaffold.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

#include "cmake_build.h"
#include "os/filesystem.h"
#include "project/project.h"

namespace fs = std::filesystem;
using namespace Mercury;

namespace {

std::string Read(const fs::path& file) {
  std::ifstream in(file);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

fs::path MakeProject() {
  const fs::path root =
      fs::temp_directory_path() /
      ("mercury_scaffold_" + std::to_string(std::random_device{}()));
  fs::create_directories(root);
  auto project = Project::Create(root / "scaffold.mproj", "Scaffold Test");
  EXPECT_TRUE(project->Save());
  return root;
}

}  // namespace

TEST(ProjectScaffold, WritesManagedCmakeAndClangdWithoutRootCmakeFiles) {
  const fs::path root = MakeProject();
  auto project = Project::Load(root / "scaffold.mproj");
  ASSERT_TRUE(project);
  ASSERT_TRUE(project->SetBuildDefines({"ENABLE_HUD=1", "DEMO_MODE"}));
  ASSERT_TRUE(project->SetBuildIncludeDirs({"third_party/foo/include"}));
  ASSERT_TRUE(project->SetBuildLibraries(
      {"enet", "z", "Foo::Bar", "third_party/enet/libenet.a", "local.lib"}));
  ASSERT_TRUE(project->Save());

  EditorUI::ScaffoldProject(*project);

  // Project root stays free of CMakeLists.txt and CMake preset files.
  EXPECT_FALSE(fs::exists(root / "CMakeLists.txt"));
  EXPECT_FALSE(fs::exists(root / "CMakePresets.json"));
  EXPECT_FALSE(fs::exists(root / "CMakeUserPresets.json"));
  EXPECT_FALSE(EditorUI::HasLegacyProjectCMakeLists(root));

  const fs::path managed_cmake = root / ".mercury" / "cmake" / "CMakeLists.txt";
  ASSERT_TRUE(fs::is_regular_file(managed_cmake));
  const std::string cmake = Read(managed_cmake);
  EXPECT_NE(cmake.find("mercury_add_game(scaffold_test"), std::string::npos)
      << cmake;
  EXPECT_NE(cmake.find("mercury_add_editor_system(scaffold_test_systems"),
            std::string::npos)
      << cmake;
  EXPECT_NE(cmake.find("ENABLE_HUD=1"), std::string::npos) << cmake;
  EXPECT_NE(cmake.find("DEMO_MODE"), std::string::npos) << cmake;
  EXPECT_NE(cmake.find("${MERCURY_PROJECT_DIR}/third_party/foo/include"),
            std::string::npos)
      << cmake;
  EXPECT_NE(cmake.find("\"enet\""), std::string::npos) << cmake;
  EXPECT_NE(cmake.find("\"z\""), std::string::npos) << cmake;
  EXPECT_NE(cmake.find("\"Foo::Bar\""), std::string::npos) << cmake;
  EXPECT_NE(cmake.find("\"${MERCURY_PROJECT_DIR}/third_party/enet/libenet.a\""),
            std::string::npos)
      << cmake;
  EXPECT_NE(cmake.find("\"${MERCURY_PROJECT_DIR}/local.lib\""),
            std::string::npos)
      << cmake;

  const std::string clangd = Read(root / ".clangd");
  EXPECT_NE(clangd.find("CompilationDatabase: .mercury/build/debug"),
            std::string::npos)
      << clangd;
  EXPECT_NE(clangd.find("-std=c++20"), std::string::npos);
  EXPECT_NE(clangd.find("-DENABLE_HUD=1"), std::string::npos) << clangd;
  EXPECT_NE(clangd.find("-DDEMO_MODE"), std::string::npos) << clangd;
  EXPECT_NE(clangd.find((root / "third_party/foo/include").string()),
            std::string::npos)
      << clangd;
  EXPECT_NE(clangd.find((root / "Source").string()), std::string::npos)
      << clangd;
  EXPECT_NE(clangd.find((root / "Extensions").string()), std::string::npos)
      << clangd;
  for (const fs::path& dir : os::EngineSdkDir().include_dirs) {
    EXPECT_NE(clangd.find(dir.string()), std::string::npos)
        << "missing " << dir << " in .clangd";
  }

  // Re-scaffolding with unchanged settings preserves both CMakeLists.txt and
  // .clangd mtimes so CMake and clangd do not reload unnecessarily.
  const fs::path clangd_file = root / ".clangd";
  const auto past =
      fs::last_write_time(managed_cmake) - std::chrono::seconds(30);
  fs::last_write_time(managed_cmake, past);
  fs::last_write_time(clangd_file, past);
  EditorUI::ScaffoldProject(*project);
  EXPECT_EQ(fs::last_write_time(managed_cmake), past);
  EXPECT_EQ(fs::last_write_time(clangd_file), past);

  // Changing a [build] setting regenerates both .mercury/cmake/CMakeLists.txt
  // and .clangd.
  ASSERT_TRUE(project->SetBuildDefines({"ENABLE_HUD=2"}));
  EditorUI::ScaffoldProject(*project);
  const std::string updated_cmake = Read(managed_cmake);
  EXPECT_NE(updated_cmake.find("ENABLE_HUD=2"), std::string::npos)
      << updated_cmake;
  EXPECT_GT(fs::last_write_time(managed_cmake), past);
  EXPECT_GT(fs::last_write_time(clangd_file), past);

  // A leftover root CMakeLists.txt is detected by HasLegacyProjectCMakeLists
  // and never touched or overwritten.
  std::ofstream(root / "CMakeLists.txt") << "# legacy\n";
  EXPECT_TRUE(EditorUI::HasLegacyProjectCMakeLists(root));
  EditorUI::ScaffoldProject(*project);
  EXPECT_EQ(Read(root / "CMakeLists.txt"), "# legacy\n");

  fs::remove_all(root);
}

TEST(ProjectBuildLock, SerializesProjectBuilds) {
  const fs::path first = fs::temp_directory_path() / "mercury_build_a";
  const fs::path second = fs::temp_directory_path() / "mercury_build_b";
  ASSERT_TRUE(cmake_build::TryAcquireProjectBuild(first));
  EXPECT_TRUE(cmake_build::IsProjectBuildBusy());
  EXPECT_FALSE(cmake_build::TryAcquireProjectBuild(second));
  cmake_build::ReleaseProjectBuild(first);
  EXPECT_FALSE(cmake_build::IsProjectBuildBusy());
  // Releasing a project that does not hold the lock is a no-op.
  cmake_build::ReleaseProjectBuild(second);
  ASSERT_TRUE(cmake_build::TryAcquireProjectBuild(second));
  cmake_build::ReleaseProjectBuild(second);
  EXPECT_FALSE(cmake_build::IsProjectBuildBusy());
}

TEST(ProjectScaffold, LinksOnlyADatabaseThisEditorConfigured) {
  const fs::path root = MakeProject();
  auto project = Project::Load(root / "scaffold.mproj");
  ASSERT_TRUE(project);
  const fs::path build = root / ".mercury" / "build" / "debug";
  const fs::path db = build / "compile_commands.json";
  fs::create_directories(build);
  std::ofstream(db) << "[]\n";

  const fs::path link = root / "compile_commands.json";
  // Shipped build output has no editor marker: never expose it to clangd.
  EditorUI::ScaffoldProject(*project);
  EXPECT_FALSE(fs::exists(link));

  // A database written after this editor configured the tree is linked.
  fs::remove_all(root / ".mercury" / "build");
  std::string error;
  ASSERT_FALSE(os::EnsureProjectBuildDir(root, "debug", &error).empty())
      << error;
  std::ofstream(db) << "[]\n";
  EditorUI::ScaffoldProject(*project);
  ASSERT_TRUE(fs::exists(link));
  EXPECT_EQ(Read(link), "[]\n");
#if !defined(_WIN32)
  EXPECT_TRUE(fs::is_symlink(link));
#endif

  fs::remove_all(root);
}

TEST(ProjectScaffold, NeverInterpolatesAMalformedTarget) {
  const fs::path root = MakeProject();
  auto project = Project::Load(root / "scaffold.mproj");
  ASSERT_TRUE(project);

  // A document edited in memory (Project::Load would reject this file) must
  // not reach the generated CMakeLists.
  project->GetDocument().Add("build").properties.Set(
      "target", "game)\nexecute_process(COMMAND echo pwned)\n#");
  const fs::path managed_cmake = root / ".mercury" / "cmake" / "CMakeLists.txt";
  ASSERT_FALSE(fs::exists(managed_cmake));
  EditorUI::ScaffoldProject(*project);
  EXPECT_FALSE(fs::exists(managed_cmake));
  EXPECT_FALSE(fs::exists(root / "CMakeLists.txt"));
  // The LSP files still describe the project safely.
  EXPECT_TRUE(fs::exists(root / ".clangd"));

  fs::remove_all(root);
}

TEST(ProjectScaffold, PreservesLegacyV1SourceAndSystemFolders) {
  const fs::path root =
      fs::temp_directory_path() /
      ("mercury_scaffold_v1_" + std::to_string(std::random_device{}()));
  fs::create_directories(root);
  auto project = Project::Create(root / "v1.mproj", "V1 Game",
                                 kLegacyProjectLayoutVersion);
  ASSERT_TRUE(project->Save());

  EditorUI::ScaffoldProject(*project);

  const std::string cmake =
      Read(root / ".mercury" / "cmake" / "CMakeLists.txt");
  EXPECT_NE(cmake.find("Game code in src/"), std::string::npos) << cmake;
  EXPECT_NE(cmake.find("Editor extensions in system/"), std::string::npos)
      << cmake;

  const std::string clangd = Read(root / ".clangd");
  EXPECT_NE(clangd.find((root / "src").string()), std::string::npos) << clangd;
  EXPECT_NE(clangd.find((root / "system").string()), std::string::npos)
      << clangd;

  fs::remove_all(root);
}
