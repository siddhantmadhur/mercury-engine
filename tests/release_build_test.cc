// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "release_build.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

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

}  // namespace
}  // namespace Mercury
