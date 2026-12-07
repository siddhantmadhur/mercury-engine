// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "release_build.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>

#include "cmake_build.h"
#include "console.h"
#include "editor_settings.h"
#include "os/process.h"
#include "project/map.h"
#include "project/project.h"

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
  const auto dir =
      fs::temp_directory_path() /
      ("mercury_rb_meta_" + std::to_string(std::random_device{}()));
  fs::create_directories(dir);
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

  fs::remove_all(dir);
}

TEST(ReleaseBuildTest, RenderWebPackageRendersTemplateAndEscapesMetadata) {
  const auto dir = fs::temp_directory_path() /
                   ("mercury_rb_web_" + std::to_string(std::random_device{}()));
  const fs::path template_dir =
      fs::path(MERCURY_SOURCE_DIR) / "mercury" / "web";
  const fs::path out_dir = dir / "web_out";
  const fs::path icon_src = dir / "icon.png";
  fs::create_directories(dir);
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

  fs::remove_all(dir);
}

TEST(ReleaseBuildTest, StageLinuxBundleWritesDesktopLaunchScriptAndMetadata) {
  const auto dir =
      fs::temp_directory_path() /
      ("mercury_rb_linux_" + std::to_string(std::random_device{}()));
  const fs::path out_dir = dir / "linux_out";
  const fs::path fake_exe = dir / "mercury_player";
  const fs::path icon_src = dir / "game.png";
  fs::create_directories(dir);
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

  fs::remove_all(dir);
}

#if defined(__linux__)
TEST(ReleaseBuildTest, PackagesAndRunsLinuxBundleAndTarball) {
  const auto dir =
      fs::temp_directory_path() /
      ("mercury_rb_linux_e2e_" + std::to_string(std::random_device{}()));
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

  fs::remove_all(dir);
}
#endif

TEST(ReleaseBuildTest, RenderWebPackageBlocksScriptBreakoutAndTemplateReeval) {
  const auto dir = fs::temp_directory_path() /
                   ("mercury_rb_xss_" + std::to_string(std::random_device{}()));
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

  fs::remove_all(dir);
}

TEST(ReleaseBuildTest, StageLinuxBundleStripsDesktopNewlines) {
  const auto dir =
      fs::temp_directory_path() /
      ("mercury_rb_desk_" + std::to_string(std::random_device{}()));
  const fs::path out_dir = dir / "linux_out";
  fs::create_directories(dir);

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

  fs::remove_all(dir);
}

TEST(ReleaseBuildTest,
     StartRejectsOutputDirectoryOutsideProjectBeforeCreating) {
  const auto dir =
      fs::temp_directory_path() /
      ("mercury_rb_pack_" + std::to_string(std::random_device{}()));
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

  fs::remove_all(dir);
}

TEST(ReleaseBuildTest, BuildAugmentedToolPathPreservesOrderAndDeduplicates) {
  const auto dir =
      fs::temp_directory_path() /
      ("mercury_path_test_" + std::to_string(std::random_device{}()));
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

  EXPECT_EQ(augmented,
            bin_a.string() + sep + "/usr/bin" + sep + bin_b.string());

  fs::remove_all(dir);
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

}  // namespace
}  // namespace Mercury
