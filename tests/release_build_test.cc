// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "release_build.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "cmake_build.h"
#include "console.h"
#include "editor_settings.h"
#include "os/process.h"
#include "pack_dependencies.h"
#include "project/map.h"
#include "project/project.h"
#include "test_env.h"

namespace Mercury {
namespace {

namespace fs = std::filesystem;

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

TEST(ReleaseBuildTest, SlugifyAndBundleNames) {
  EXPECT_EQ(ReleaseBuild::Slugify("Hello, Mercury! 2"), "hello-mercury-2");
  EXPECT_EQ(ReleaseBuild::Slugify("___"), "game");
  EXPECT_EQ(ReleaseBuild::SanitizeBundleName("../My:Game/Title"),
            "My-Game-Title");
}

TEST(ReleaseBuildTest, ResolveMetadataAppliesDefaultsAndOverrides) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_meta");
  const fs::path& dir = temp.Path();
  auto project = Project::Create(dir / "pong.mproj", "Neon Pong");
  ASSERT_NE(project, nullptr);
  project->SetPackagePublisher("Indie Co");

  const ReleaseBuild::PackageMetadata from_proj =
      ReleaseBuild::ResolveMetadata(*project);
  EXPECT_EQ(from_proj.title, "Neon Pong");
  EXPECT_EQ(from_proj.publisher, "Indie Co");
  EXPECT_EQ(from_proj.version, "1.0.0");
  EXPECT_EQ(from_proj.bundle_id, "com.indie-co.neon-pong");

  EXPECT_EQ(ReleaseBuild::DefaultOutput(*project, ReleaseBuild::Target::kWeb),
            "Builds/Neon Pong-web");
  EXPECT_EQ(ReleaseBuild::DefaultOutput(*project, ReleaseBuild::Target::kLinux),
            "Builds/Neon Pong-linux");
  EXPECT_EQ(ReleaseBuild::DefaultOutput(*project, ReleaseBuild::Target::kMacOS),
            "Builds/Neon Pong-macos");

  ReleaseBuild::PackageMetadata over;
  over.title = "Override Title";
  over.icon_path = "res://assets/icon.png";
  const ReleaseBuild::PackageMetadata merged =
      ReleaseBuild::ResolveMetadata(*project, over);
  EXPECT_EQ(merged.title, "Override Title");
  EXPECT_EQ(merged.publisher, "Indie Co");
  EXPECT_EQ(merged.icon_path,
            fs::weakly_canonical(dir / "assets" / "icon.png").string());
}

TEST(ReleaseBuildTest, RenderWebPackageRendersTemplateAndEscapesMetadata) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_web");
  const fs::path& dir = temp.Path();
  const fs::path template_dir =
      fs::path(MERCURY_SOURCE_DIR) / "mercury" / "web";
  const fs::path out_dir = dir / "web_out";
  const fs::path icon_src = dir / "icon.png";
  {
    std::ofstream out(icon_src, std::ios::binary);
    out << "PNG_PLACEHOLDER";
  }

  ReleaseBuild::PackageMetadata meta;
  meta.title = "Game <One> & \"Two\"";
  meta.publisher = "Acme & Co";
  meta.version = "1.2.0";
  meta.bundle_id = "com.acme.game-one";
  meta.description = "Desc with \"quotes\"";

  fs::create_directories(out_dir);
  {
    std::ofstream out(out_dir / "game.mpack", std::ios::binary);
    out << "MPACK_TEST_PAYLOAD";
  }

  std::string error;
  ASSERT_TRUE(ReleaseBuild::RenderWebPackage(
      template_dir, out_dir, meta, "game-one-two.js", "game-one-two.wasm",
      {"engine.mindex", "engine.mpack", "game.mindex", "game.mpack"}, icon_src,
      &error))
      << error;

  const std::string html = ReadFile(out_dir / "index.html");
  EXPECT_NE(html.find("Game &lt;One&gt; &amp; &quot;Two&quot;"),
            std::string::npos);
  EXPECT_NE(html.find("Acme &amp; Co"), std::string::npos);
  EXPECT_NE(html.find("game-one-two.js"), std::string::npos);
  EXPECT_NE(html.find("game-one-two.wasm"), std::string::npos);
  EXPECT_NE(html.find(R"("engine.mpack")"), std::string::npos);
  EXPECT_NE(html.find(R"("game.mpack":{"size":18,"hash":")"),
            std::string::npos);
  EXPECT_NE(html.find(R"("engine.mpack":{"size":0,"hash":""})"),
            std::string::npos);
  EXPECT_NE(html.find(R"(const CACHE_SCOPE = "com.acme.game-one";)"),
            std::string::npos);
  EXPECT_NE(html.find("favicon.png"), std::string::npos);
  EXPECT_TRUE(fs::is_regular_file(out_dir / "favicon.png"));

  const std::string manifest = ReadFile(out_dir / "manifest.webmanifest");
  EXPECT_NE(manifest.find(R"("Game <One> & \"Two\"")"), std::string::npos);
  EXPECT_NE(manifest.find("favicon.png"), std::string::npos);
}

TEST(ReleaseBuildTest, StageLinuxBundleWritesDesktopLaunchScriptAndMetadata) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_linux");
  const fs::path& dir = temp.Path();
  const fs::path out_dir = dir / "linux_out";
  const fs::path fake_exe = dir / "mercury_player";
  const fs::path icon_src = dir / "game.png";
  {
    std::ofstream out(fake_exe, std::ios::binary);
    out << "#!/bin/sh\n";
  }
  {
    std::ofstream out(icon_src, std::ios::binary);
    out << "PNG_PLACEHOLDER";
  }

  ReleaseBuild::PackageMetadata meta;
  meta.title = "Star Fighter";
  meta.publisher = "Nova Games";
  meta.version = "0.9.1";
  meta.bundle_id = "com.nova.starfighter";
  meta.description = "Space shooter";

  std::string error;
  ASSERT_TRUE(
      ReleaseBuild::StageLinuxBundle(out_dir, fake_exe, meta, icon_src, &error))
      << error;

  EXPECT_TRUE(fs::is_regular_file(out_dir / "star-fighter"));
  EXPECT_TRUE(fs::is_regular_file(out_dir / "launch.sh"));
  EXPECT_TRUE(fs::is_regular_file(out_dir / "icon.png"));
  EXPECT_TRUE(fs::is_regular_file(out_dir / "star-fighter.desktop"));
  EXPECT_TRUE(fs::is_regular_file(out_dir / "metadata.json"));

  const std::string desktop = ReadFile(out_dir / "star-fighter.desktop");
  EXPECT_NE(desktop.find("Name=Star Fighter"), std::string::npos);
  EXPECT_NE(desktop.find("Exec=launch.sh"), std::string::npos);
  EXPECT_NE(desktop.find("Icon=icon"), std::string::npos);

  const std::string meta_json = ReadFile(out_dir / "metadata.json");
  EXPECT_NE(meta_json.find(R"("publisher": "Nova Games")"), std::string::npos);
  EXPECT_NE(meta_json.find(R"("executable": "star-fighter")"),
            std::string::npos);
}

#if defined(__linux__)
TEST(ReleaseBuildTest, PackagesAndRunsLinuxBundleAndTarball) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_linux_e2e");
  const fs::path& dir = temp.Path();
  const fs::path project_dir = dir / "project";
  const fs::path maps_dir = project_dir / "maps";
  fs::create_directories(maps_dir);

  auto project = Project::Create(project_dir / "demo.mproj", "Linux Demo");
  ASSERT_NE(project, nullptr);
  Map map;
  ASSERT_TRUE(map.Save(maps_dir / "main.mmap"));
  project->SetMainMap("res://maps/main.mmap");
  project->SetPackageVersion("1.2.3");
  ASSERT_TRUE(project->Save());

  const fs::path out_dir = project_dir / "Builds" / "Linux Demo-linux";
  Console console;
  EditorSettings settings;
  ReleaseBuild release(console, settings);
  ReleaseBuild::Options opts;
  opts.target = ReleaseBuild::Target::kLinux;
  opts.create_archive = true;
  opts.metadata = ReleaseBuild::ResolveMetadata(*project);
  release.Start(*project, out_dir, opts);

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (release.IsBusy() && std::chrono::steady_clock::now() < deadline) {
    release.Update();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  ASSERT_FALSE(release.IsBusy()) << "ReleaseBuild timed out";

  const std::vector<Console::Line> lines = console.Snapshot();
  std::string errors;
  for (const auto& line : lines) {
    if (line.level == Console::Level::kError) {
      errors += line.text + "\n";
    }
  }
  ASSERT_TRUE(errors.empty()) << errors;

  const fs::path exe = out_dir / "linux-demo";
  const fs::path launch = out_dir / "launch.sh";
  const fs::path tgz = out_dir / "linux-demo-1.2.3-linux.tar.gz";
  ASSERT_TRUE(fs::is_regular_file(exe));
  ASSERT_TRUE(fs::is_regular_file(launch));
  ASSERT_TRUE(fs::is_regular_file(out_dir / "engine.mpack"));
  ASSERT_TRUE(fs::is_regular_file(out_dir / "game.mpack"));
  ASSERT_TRUE(fs::is_regular_file(tgz));

  // Extract the tarball into a separate directory and verify the shipped
  // launcher and packed archives boot headlessly outside the project tree.
  const fs::path extracted = dir / "extracted";
  fs::create_directories(extracted);
  {
    os::Process tar;
    std::string err;
    ASSERT_TRUE(
        tar.Start({"tar", "-xzf", tgz.string(), "-C", extracted.string()},
                  extracted, &err))
        << err;
    while (tar.IsRunning()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_EQ(tar.GetExitCode().value_or(-1), 0);
  }

  const fs::path shipped_launch = extracted / "linux-demo" / "launch.sh";
  ASSERT_TRUE(fs::is_regular_file(shipped_launch));
  const auto launch_perms = fs::status(shipped_launch).permissions();
  EXPECT_NE(launch_perms & fs::perms::owner_exec, fs::perms::none);
  const auto exe_perms =
      fs::status(extracted / "linux-demo" / "linux-demo").permissions();
  EXPECT_NE(exe_perms & fs::perms::owner_exec, fs::perms::none);

  {
    os::Process game;
    std::string err;
    ASSERT_TRUE(
        game.Start({shipped_launch.string(), "--headless", "--frames", "2"},
                   extracted / "linux-demo", &err))
        << err;
    while (game.IsRunning()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::string output;
    for (const auto& l : game.TakeOutput()) output += l + "\n";
    EXPECT_EQ(game.GetExitCode().value_or(-1), 0) << output;
  }
}
#endif

TEST(ReleaseBuildTest, RenderWebPackageBlocksScriptBreakoutAndTemplateReeval) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_xss");
  const fs::path& dir = temp.Path();
  const fs::path template_dir =
      fs::path(MERCURY_SOURCE_DIR) / "mercury" / "web";
  const fs::path out_dir = dir / "web_out";
  fs::create_directories(out_dir);

  ReleaseBuild::PackageMetadata meta;
  meta.title = "Title @CACHE_SCOPE@";
  meta.publisher = "Pub";
  meta.version = "../1.0";
  meta.bundle_id = "id</script><script>alert(1)</script>";
  meta.description = "Desc @ICON_LINK@";

  std::string error;
  ASSERT_TRUE(ReleaseBuild::RenderWebPackage(
      template_dir, out_dir, meta, "app.js", "app.wasm", {}, {}, &error))
      << error;

  const std::string html = ReadFile(out_dir / "index.html");
  EXPECT_EQ(html.find("</script><script>alert(1)</script>"), std::string::npos);
  EXPECT_NE(html.find("\\u003c/script\\u003e"), std::string::npos);
  EXPECT_NE(html.find("Title @CACHE_SCOPE@"), std::string::npos);
  EXPECT_NE(html.find("Desc @ICON_LINK@"), std::string::npos);
}

TEST(ReleaseBuildTest, StageLinuxBundleStripsDesktopNewlines) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_desk");
  const fs::path& dir = temp.Path();
  const fs::path out_dir = dir / "linux_out";

  ReleaseBuild::PackageMetadata meta;
  meta.title = "Game\nExec=evil";
  meta.description = "Desc\r\nExec=evil";
  meta.publisher = "Pub\nBadKey=1";
  meta.version = "1.0\nEvil=1";
  meta.bundle_id = "com.test\nEvil=1";

  std::string error;
  ASSERT_TRUE(ReleaseBuild::StageLinuxBundle(out_dir, {}, meta, {}, &error))
      << error;

  const std::string desktop =
      ReadFile(out_dir / (ReleaseBuild::Slugify(meta.title) + ".desktop"));
  EXPECT_NE(desktop.find("Name=GameExec=evil\n"), std::string::npos);
  EXPECT_EQ(desktop.find("\nExec=evil"), std::string::npos);
  EXPECT_EQ(desktop.find("\nBadKey=1"), std::string::npos);
  EXPECT_EQ(desktop.find("\nEvil=1"), std::string::npos);
}

TEST(ReleaseBuildTest,
     StartRejectsOutputDirectoryOutsideProjectBeforeCreating) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_pack");
  const fs::path& dir = temp.Path();
  const fs::path proj_dir = dir / "project";
  const fs::path outside = dir / "outside_out_dir";
  fs::create_directories(proj_dir);
  auto project = Project::Create(proj_dir / "test.mproj", "Test");
  ASSERT_NE(project, nullptr);

  Console console;
  EditorSettings settings;
  ReleaseBuild release(console, settings);
  ReleaseBuild::Options opts;
  opts.target = ReleaseBuild::Target::kWeb;
  release.Start(*project, outside, opts);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (release.IsBusy() && std::chrono::steady_clock::now() < deadline) {
    release.Update();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  EXPECT_FALSE(release.IsBusy());
  EXPECT_FALSE(fs::exists(outside));
}

TEST(ReleaseBuildTest, BuildAugmentedToolPathPreservesOrderAndDeduplicates) {
  const Mercury::test::ScopedTempDir temp("mercury_path_test");
  const fs::path& dir = temp.Path();
  const fs::path bin_a = dir / "bin_a";
  const fs::path bin_b = dir / "bin_b";
  const fs::path missing = dir / "does_not_exist";
  fs::create_directories(bin_a);
  fs::create_directories(bin_b);

#ifdef _WIN32
  const std::string sep = ";";
#else
  const std::string sep = ":";
#endif
  const std::string initial =
      bin_a.string() + sep + "/usr/bin" + sep + bin_a.string();
  const std::string augmented =
      cmake_build::BuildAugmentedToolPath(initial, {bin_a, missing, bin_b});

#ifdef _WIN32
  EXPECT_EQ(augmented,
            bin_a.string() + sep + "/usr/bin" + sep + bin_b.string());
#else
  EXPECT_EQ(augmented,
            bin_a.string() + sep + bin_b.string() + sep + "/usr/bin");
  EXPECT_EQ(
      cmake_build::BuildAugmentedToolPath("/usr/bin:/bin:/usr/sbin:/sbin",
                                          {bin_a, missing, bin_b}),
      bin_a.string() + sep + bin_b.string() + ":/usr/bin:/bin:/usr/sbin:/sbin");
#endif
}

TEST(ReleaseBuildTest,
     NeedsConfigureDetectsIncompleteBuildAndCleansStaleCache) {
  const Mercury::test::ScopedTempDir temp("mercury_cfg_test");
  const fs::path& dir = temp.Path();
  const fs::path src = dir / "src";
  const fs::path build = dir / "build";
  fs::create_directories(src);
  fs::create_directories(build / "CMakeFiles");
  {
    std::ofstream(src / "CMakeLists.txt")
        << "cmake_minimum_required(VERSION 3.20)\n";
    std::ofstream(build / "CMakeCache.txt") << "# partial\n";
    std::ofstream(build / "CMakeFiles" / "stale.txt") << "x";
  }

  // A partial CMakeCache.txt without build.ninja still needs configuring and
  // is cleaned before retrying.
  EXPECT_TRUE(cmake_build::NeedsConfigure(src, build));
  cmake_build::CleanIncompleteConfigure(build);
  EXPECT_FALSE(fs::exists(build / "CMakeCache.txt"));
  EXPECT_FALSE(fs::exists(build / "CMakeFiles"));

  // Once both CMakeCache.txt and build.ninja exist (newer than CMakeLists.txt),
  // configure is skipped and CleanIncompleteConfigure leaves them alone.
  fs::create_directories(build / "CMakeFiles");
  {
    std::ofstream(build / "CMakeCache.txt") << "# complete\n";
    std::ofstream(build / "build.ninja") << "# ninja\n";
  }
  const auto src_time = fs::last_write_time(src / "CMakeLists.txt");
  fs::last_write_time(build / "CMakeCache.txt",
                      src_time + std::chrono::seconds(5));
  fs::last_write_time(build / "build.ninja",
                      src_time + std::chrono::seconds(5));
  EXPECT_FALSE(cmake_build::NeedsConfigure(src, build));
  cmake_build::CleanIncompleteConfigure(build);
  EXPECT_TRUE(fs::exists(build / "CMakeCache.txt"));
  EXPECT_TRUE(fs::exists(build / "CMakeFiles"));

  // Editing CMakeLists.txt newer than build.ninja triggers reconfigure, while
  // CleanIncompleteConfigure preserves the valid cache because build.ninja
  // exists.
  fs::last_write_time(src / "CMakeLists.txt",
                      src_time + std::chrono::seconds(10));
  EXPECT_TRUE(cmake_build::NeedsConfigure(src, build));
  cmake_build::CleanIncompleteConfigure(build);
  EXPECT_TRUE(fs::exists(build / "CMakeCache.txt"));

  // An in-place reconfigure rewrites build.ninja without modifying
  // CMakeCache.txt when no cache variables changed; NeedsConfigure must not
  // keep triggering configure in a loop.
  fs::last_write_time(build / "build.ninja",
                      src_time + std::chrono::seconds(15));
  EXPECT_FALSE(cmake_build::NeedsConfigure(src, build));
}

TEST(ReleaseBuildTest,
     NeedsConfigureDetectsSdkUpgradeSourceMoveAndSdkFileUpdates) {
  const Mercury::test::ScopedTempDir temp("mercury_cfg_upgrade");
  const fs::path& dir = temp.Path();
  const fs::path legacy_src = dir / "project";
  const fs::path managed_src = legacy_src / ".mercury" / "cmake";
  const fs::path build = legacy_src / ".mercury" / "build" / "debug";
  const fs::path sdk_v1 = dir / "sdk_v1" / "cmake";
  const fs::path sdk_v2 = dir / "sdk_v2" / "cmake";
  fs::create_directories(managed_src);
  fs::create_directories(build / "CMakeFiles");
  fs::create_directories(sdk_v1);
  fs::create_directories(sdk_v2);

  std::ofstream(managed_src / "CMakeLists.txt")
      << "cmake_minimum_required(VERSION 3.25)\n";
  std::ofstream(sdk_v1 / "MercuryConfig.cmake") << "# v1\n";
  std::ofstream(sdk_v1 / "MercuryGame.cmake") << "# v1\n";
  std::ofstream(sdk_v2 / "MercuryConfig.cmake") << "# v2\n";
  std::ofstream(sdk_v2 / "MercuryGame.cmake") << "# v2\n";

  // 1. Fresh cache pointing at managed_src and sdk_v1 needs no reconfigure.
  {
    std::ofstream(build / "CMakeCache.txt")
        << "CMAKE_HOME_DIRECTORY:INTERNAL=" << managed_src.generic_string()
        << "\nMercury_DIR:PATH=" << sdk_v1.generic_string() << "\n";
    std::ofstream(build / "build.ninja") << "# ninja\n";
  }
  const auto base_time = fs::last_write_time(managed_src / "CMakeLists.txt");
  fs::last_write_time(sdk_v1 / "MercuryConfig.cmake", base_time);
  fs::last_write_time(sdk_v1 / "MercuryGame.cmake", base_time);
  fs::last_write_time(build / "CMakeCache.txt",
                      base_time + std::chrono::seconds(5));
  fs::last_write_time(build / "build.ninja",
                      base_time + std::chrono::seconds(5));
  EXPECT_FALSE(cmake_build::NeedsConfigure(managed_src, build, sdk_v1));

  // 2. Updating MercuryGame.cmake inside the same SDK triggers reconfigure,
  // and regenerating build.ninja clears NeedsConfigure even when CMakeCache.txt
  // keeps its original mtime.
  fs::last_write_time(sdk_v1 / "MercuryGame.cmake",
                      base_time + std::chrono::seconds(10));
  EXPECT_TRUE(cmake_build::NeedsConfigure(managed_src, build, sdk_v1));
  cmake_build::CleanStaleConfigure(managed_src, build, sdk_v1);
  EXPECT_TRUE(fs::exists(build / "CMakeCache.txt"));

  fs::last_write_time(build / "build.ninja",
                      base_time + std::chrono::seconds(15));
  EXPECT_FALSE(cmake_build::NeedsConfigure(managed_src, build, sdk_v1));

  // Reset mtime so only SDK/source changes are under test.
  fs::last_write_time(sdk_v1 / "MercuryGame.cmake", base_time);
  EXPECT_FALSE(cmake_build::NeedsConfigure(managed_src, build, sdk_v1));

  // 3. Switching to a newer SDK path triggers reconfigure and cleans cache.
  EXPECT_TRUE(cmake_build::NeedsConfigure(managed_src, build, sdk_v2));
  cmake_build::CleanStaleConfigure(managed_src, build, sdk_v2);
  EXPECT_FALSE(fs::exists(build / "CMakeCache.txt"));
  EXPECT_FALSE(fs::exists(build / "build.ninja"));
  EXPECT_FALSE(fs::exists(build / "CMakeFiles"));

  // 4. Legacy cache pointing at project root instead of .mercury/cmake
  // triggers reconfigure and is wiped so CMake doesn't error on source move.
  fs::create_directories(build / "CMakeFiles");
  {
    std::ofstream(build / "CMakeCache.txt")
        << "CMAKE_HOME_DIRECTORY:INTERNAL=" << legacy_src.generic_string()
        << "\nMercury_DIR:PATH=" << sdk_v1.generic_string() << "\n";
    std::ofstream(build / "build.ninja") << "# ninja\n";
  }
  fs::last_write_time(build / "CMakeCache.txt",
                      base_time + std::chrono::seconds(20));
  EXPECT_TRUE(cmake_build::NeedsConfigure(managed_src, build, sdk_v1));
  cmake_build::CleanStaleConfigure(managed_src, build, sdk_v1);
  EXPECT_FALSE(fs::exists(build / "CMakeCache.txt"));
  EXPECT_FALSE(fs::exists(build / "CMakeFiles"));
}

TEST(ReleaseBuildTest, PackagedBundleSdkPathsIncludeGlfwAndRejectDevCheckout) {
  const Mercury::test::ScopedTempDir temp("mercury_bundle_sdk");
  const fs::path& dir = temp.Path();
  const fs::path app = dir / "Mercury.app";
  const fs::path exe = app / "Contents" / "MacOS";
  const fs::path resources = app / "Contents" / "Resources";
  const fs::path sdk = resources / "sdk";
  const fs::path sdk_web = resources / "sdk-web";
  fs::create_directories(exe);
  fs::create_directories(sdk / "include" / "mercury");
  fs::create_directories(sdk / "include" / "editor");
  fs::create_directories(sdk / "include-glfw" / "GLFW");
  fs::create_directories(sdk / "cmake");
  fs::create_directories(sdk / "lib");
  fs::create_directories(sdk_web / "cmake");
  fs::create_directories(sdk_web / "lib");
  {
    std::ofstream(sdk / "cmake" / "MercuryConfig.cmake") << "# native sdk\n";
    std::ofstream(sdk_web / "cmake" / "MercuryConfig.cmake") << "# web sdk\n";
  }

  const os::EngineSdkPaths paths =
      os::MakeEngineSdkPaths(exe, resources, "", "");
  EXPECT_FALSE(paths.development);
  EXPECT_TRUE(paths.build_dir.empty());
  EXPECT_EQ(paths.root, sdk);
  EXPECT_EQ(paths.cmake_dir, sdk / "cmake");
  auto has_dir = [&](const fs::path& needle) {
    return std::find(paths.include_dirs.begin(), paths.include_dirs.end(),
                     needle) != paths.include_dirs.end();
  };
  EXPECT_TRUE(has_dir(sdk / "include"));
  EXPECT_TRUE(has_dir(sdk / "include" / "mercury"));
  EXPECT_TRUE(has_dir(sdk / "include" / "editor"));
  EXPECT_TRUE(has_dir(sdk / "include-glfw"));
}

TEST(ReleaseBuildTest, ShouldBuildBeforePackingHonorsNativeInsideBundle) {
  // Packaged editor (.app): native C++ projects must still build their own
  // executable, while non-native projects reuse the bundled player.
  EXPECT_TRUE(ReleaseBuild::ShouldBuildBeforePacking(true, true, false));
  EXPECT_FALSE(ReleaseBuild::ShouldBuildBeforePacking(false, true, false));
  EXPECT_FALSE(ReleaseBuild::ShouldBuildBeforePacking(false, true, true));

  // Development editor with checkout: builds both native and non-native.
  EXPECT_TRUE(ReleaseBuild::ShouldBuildBeforePacking(true, false, true));
  EXPECT_TRUE(ReleaseBuild::ShouldBuildBeforePacking(false, false, true));

  // Unbundled editor without checkout: native builds if possible, non-native
  // falls back to LocateExecutable.
  EXPECT_TRUE(ReleaseBuild::ShouldBuildBeforePacking(true, false, false));
  EXPECT_FALSE(ReleaseBuild::ShouldBuildBeforePacking(false, false, false));
}

TEST(ReleaseBuildTest,
     CollectReferencedProjectFilesWalksAssetGraphAndSkipsUnused) {
  const Mercury::test::ScopedTempDir temp("mercury_deps_test");
  const fs::path& dir = temp.Path();
  const fs::path root = dir / "project";
  for (const fs::path& sub : {
           root / "maps",
           root / "prefabs",
           root / "assets" / "models" / "Textures",
           root / "assets" / "ui",
           root / "ui",
           root / "src",
           root / "private:",
       }) {
    fs::create_directories(sub);
  }
  auto write = [](const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
  };

  const fs::path mproj = root / "game.mproj";
  write(mproj,
        "[project]\nformat = 2\n[project.props]\nmain_map = "
        "\"res://maps/main.mmap\"\nname = \"Deps\"\n");
  write(root / "maps" / "main.mmap",
        "[mmap]\nformat = 2\n"
        "[[ext_resource]]\nid = \"1\"\n[ext_resource.props]\n"
        "path = \"res://ui/hud.uxml\"\n"
        "[[node]]\nname = \"E\"\n[node.props]\n"
        "instance = \"res://prefabs/enemy.mprefab\"\n"
        "missing = { res = \"res://assets/missing_ref.masset\" }\n");
  write(root / "prefabs" / "enemy.mprefab",
        "[mprefab]\nformat = 2\n[[ext_resource]]\nid = \"1\"\n"
        "[ext_resource.props]\npath = \"res://assets/mat.masset\"\n");
  write(root / "assets" / "mat.masset",
        "[masset]\nformat = 2\n[[asset]]\ntype = \"Mesh\"\n[asset.props]\n"
        "model = { res = \"res://assets/models/house.obj\" }\n"
        "crate = { res = \"res://assets/models/crate.gltf\" }\n");

  write(root / "ui" / "hud.uxml",
        "<ui:UXML xmlns:ui=\"Mercury.UI\">\n"
        "  <Style src=\"base.uss\" />\n"
        "  <ui:VisualElement style=\"background-image: "
        "url('../assets/ui/inline.png');\" />\n"
        "</ui:UXML>\n");
  write(root / "ui" / "base.uss",
        "@import url(\"cycle.uss\");\n"
        ".btn { background-image: url(\"res://assets/ui/bg.png\"); }\n");
  write(root / "ui" / "cycle.uss", "@import url(\"base.uss\");\n");
  write(root / "assets" / "ui" / "inline.png", "png");
  write(root / "assets" / "ui" / "bg.png", "png");

  write(root / "assets" / "models" / "house.obj",
        "mtllib house.mtl\nv 0 0 0\n");
  write(root / "assets" / "models" / "house.obj.mimport",
        "[mimport]\nformat = 2\n[mimport.props]\nscale = 0.01\n"
        "use_file_scale = false\n");
  write(root / "assets" / "models" / "house.mtl",
        "newmtl wall\nmap_Bump -bm 1.0 textures\\brick.png\n");
  write(root / "assets" / "models" / "Textures" / "Brick.PNG", "png");

  write(
      root / "assets" / "models" / "crate.gltf",
      R"({"buffers":[{"uri":"crate.bin"}],"images":[{"uri":"crate%20albedo.png"}]})");
  write(root / "assets" / "models" / "crate.bin", "bin");
  write(root / "assets" / "models" / "crate albedo.png", "png");

  write(root / "src" / "menu.cc",
        "const char* next = \"res://maps/level2.mmap\";\n");
  write(root / "maps" / "level2.mmap", "[mmap]\nformat = 2\n");

  // Unreferenced files that must NOT be packed.
  write(root / "private:" / "San_Miguel.zip", "bigzip");
  write(root / "assets" / "unused.png", "unused");
  write(root / "assets" / "unused.obj", "v 0 0 0\n");
  write(root / "assets" / "unused.obj.mimport",
        "[mimport]\nformat = 2\n[mimport.props]\nscale = 0.01\n");
  write(root / "maps" / "unused.mmap", "[mmap]\nformat = 2\n");

  const PackDependencyResult deps = CollectReferencedProjectFiles(root, mproj);
  EXPECT_FALSE(deps.cancelled);
  ASSERT_FALSE(deps.warnings.empty());
  EXPECT_NE(deps.warnings.front().find("missing_ref.masset"),
            std::string::npos);

  auto has_rel = [&](const std::string& target) {
    for (const fs::path& p : deps.files) {
      if (p.generic_string() == target) return true;
    }
    return false;
  };
  for (const char* expected : {
           "game.mproj",
           "maps/main.mmap",
           "maps/level2.mmap",
           "prefabs/enemy.mprefab",
           "assets/mat.masset",
           "ui/hud.uxml",
           "ui/base.uss",
           "ui/cycle.uss",
           "assets/ui/inline.png",
           "assets/ui/bg.png",
           "assets/models/house.obj",
           "assets/models/house.obj.mimport",
           "assets/models/house.mtl",
           "assets/models/Textures/Brick.PNG",
           "assets/models/crate.gltf",
           "assets/models/crate.bin",
           "assets/models/crate albedo.png",
       }) {
    EXPECT_TRUE(has_rel(expected)) << "missing reachable file: " << expected;
  }
  for (const char* unexpected : {
           "private:/San_Miguel.zip",
           "assets/unused.png",
           "assets/unused.obj",
           "assets/unused.obj.mimport",
           "maps/unused.mmap",
           "src/menu.cc",
       }) {
    EXPECT_FALSE(has_rel(unexpected)) << "unexpected file: " << unexpected;
  }
}

TEST(ReleaseBuildTest, StartRejectsWebExportWhenPipelineIsDeferred) {
  const Mercury::test::ScopedTempDir temp("mercury_rb_deferred_web");
  const fs::path& dir = temp.Path();
  auto project = Project::Create(dir / "test.mproj", "DeferredWebBlock");
  ASSERT_NE(project, nullptr);
  project->SetRenderPipeline("deferred");
  EXPECT_FALSE(project->IsWebExportSupported());

  Console console;
  EditorSettings settings;
  ReleaseBuild release(console, settings);
  ReleaseBuild::Options opts;
  opts.target = ReleaseBuild::Target::kWeb;
  release.Start(*project, dir / "out_web", opts);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (release.IsBusy() && std::chrono::steady_clock::now() < deadline) {
    release.Update();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_FALSE(release.IsBusy());
  EXPECT_FALSE(release.LastBuildSucceeded());
  EXPECT_NE(release.LastError().find("Deferred"), std::string::npos);
}

}  // namespace
}  // namespace Mercury
