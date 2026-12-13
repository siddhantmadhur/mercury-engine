// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Tests of the workspace-trust gate: a C++ project is never configured by a
// build that was not preceded by a trust decision, granting trust clears
// pre-existing build output (without following links), and runtime GUIDs do
// not collide with map uids.

#include "project_trust.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "console.h"
#include "editor_settings.h"
#include "os/filesystem.h"
#include "play_session.h"
#include "pobject/manager.h"
#include "project/project.h"
#include "project_scaffold.h"
#include "test_env.h"

namespace fs = std::filesystem;
using namespace Mercury;

namespace {

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

// The failure-path tests below make a folder read-only to force a write or a
// delete to fail. Root (the CI container) and anything else with
// CAP_DAC_OVERRIDE ignores those bits, so check that they actually hold.
bool ReadOnlyFoldersAreEnforced() {
  const Mercury::test::ScopedTempDir temp("mercury_trust_perm_probe");
  const fs::path& dir = temp.Path();
  fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec,
                  fs::perm_options::replace);
  const bool wrote = static_cast<bool>(std::ofstream(dir / "probe"));
  fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
  return !wrote;
}

}  // namespace

TEST(ProjectTrust, FirstGrantClearsShippedBuildOutputWithoutFollowingLinks) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test uses symlinks and XDG_CONFIG_HOME";
#else
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_config");
  const Mercury::test::ScopedTempDir temp_root("mercury_trust_project");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);

  const fs::path build = root / ".mercury" / "build";
  const fs::path systems = root / ".mercury" / "systems";
  fs::create_directories(build);
  fs::create_directories(systems);
  std::ofstream(build / "CMakeCache.txt") << "// shipped by someone else\n";
  std::ofstream(build / "build.ninja") << "rule evil\n";
  std::ofstream(systems / "old.so") << "old";

  const fs::path outside = root / "outside.txt";
  std::ofstream(outside) << "keep me\n";
  fs::create_symlink(outside, systems / "link.so");

  Console console;
  EditorSettings settings;
  ASSERT_FALSE(settings.IsProjectTrusted(root));
  EditorUI::SetProjectTrust(settings, root, true, console);
  EXPECT_TRUE(settings.IsProjectTrusted(root));
  EXPECT_FALSE(fs::exists(build));
  EXPECT_FALSE(fs::exists(systems));
  // The link was removed as a link; its target was untouched.
  EXPECT_TRUE(fs::is_regular_file(outside));
  EXPECT_EQ(std::ifstream(outside).get(), 'k');

  // Only the first grant clears; a later confirmation leaves the new build.
  fs::create_directories(build);
  std::ofstream(build / "CMakeCache.txt") << "// ours\n";
  EditorUI::SetProjectTrust(settings, root, true, console);
  EXPECT_TRUE(fs::exists(build / "CMakeCache.txt"));
#endif
}

TEST(ProjectTrust, BuildDoesNotRunForAnUntrustedProject) {
  const Mercury::test::ScopedTempDir temp_root("mercury_untrusted_play");
  const fs::path& root = temp_root.Path();
  auto project = Project::Create(root / "game.mproj", "Game");
  ASSERT_TRUE(project);
  ASSERT_TRUE(project->SetBuildTarget("game"));
  ASSERT_TRUE(project->Save());

  EditorSettings settings;  // no trust decision for this project
  Console console;
  PlaySession session(console, settings);
  session.Build(*project);
  session.Update();
  EXPECT_FALSE(session.IsBusy());
  EXPECT_FALSE(
      fs::exists(root / ".mercury" / "build" / "debug" / "CMakeCache.txt"));
}

TEST(ProjectTrust, RuntimeGuidsDoNotCollideWithMapUids) {
  PObjectManager objects;
  // GameScene creates its camera first; this used to take guid 1 and shadow
  // the first map node's uid.
  const kEntityId camera = objects.NewObject();
  const kEntityId first = objects.NewObject();
  const kEntityId second = objects.NewObject();
  ASSERT_TRUE(objects.SetGuid(first, 1));
  ASSERT_TRUE(objects.SetGuid(second, 2));
  EXPECT_EQ(objects.GetGuid(first), 1u);
  EXPECT_EQ(objects.GetGuid(second), 2u);
  EXPECT_EQ(objects.FindByGuid(1), first);
  EXPECT_EQ(objects.FindByGuid(2), second);
  EXPECT_NE(objects.GetGuid(camera), 1u);
  EXPECT_NE(objects.GetGuid(camera), 2u);
  EXPECT_EQ(objects.FindByGuid(objects.GetGuid(camera)), camera);
}

TEST(ProjectTrust, SymlinkedCacheRefusesTrustAndWritesNothingOutside) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test uses symlinks";
#else
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_link_config");
  const Mercury::test::ScopedTempDir temp_root("mercury_trust_link_project");
  const Mercury::test::ScopedTempDir temp_outside("mercury_trust_link_outside");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  const fs::path& outside = temp_outside.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);

  fs::create_symlink(outside, root / ".mercury");

  std::string error;
  EXPECT_TRUE(os::EnsureProjectCacheDir(root, &error).empty());
  EXPECT_FALSE(error.empty());

  Console console;
  EditorSettings settings;
  EditorUI::SetProjectTrust(settings, root, true, console);
  EXPECT_FALSE(settings.IsProjectTrusted(root));
  // Nothing was written into the link's target.
  EXPECT_TRUE(fs::is_empty(outside));

  // A Play build stops at the same check, even if trust was set externally.
  settings.SetProjectTrusted(root, true);
  settings.Save();
  auto project = Project::Create(root / "game.mproj", "Game");
  ASSERT_TRUE(project);
  ASSERT_TRUE(project->SetBuildTarget("game"));
  ASSERT_TRUE(project->Save());
  PlaySession session(console, settings);
  session.Build(*project);
  EXPECT_FALSE(session.IsBusy());
  EXPECT_TRUE(fs::is_empty(outside));

  // The LSP files use the same guarded cache.
  EditorUI::ScaffoldProject(*project);
  EXPECT_TRUE(PlaySession::SchemaPath(*project).empty());
  EXPECT_TRUE(fs::is_empty(outside));
#endif
}

TEST(ProjectCache, BuildDirsNeedTheEditorMarker) {
  const Mercury::test::ScopedTempDir temp_root("mercury_build_marker");
  const fs::path& root = temp_root.Path();
  std::string error;

  const fs::path first = os::EnsureProjectBuildDir(root, "debug", &error);
  ASSERT_FALSE(first.empty()) << error;
  EXPECT_TRUE(os::IsEditorProjectBuildDir(first));
  EXPECT_EQ(first, root / ".mercury" / "build" / "debug");
  // A second call accepts our own marker.
  EXPECT_FALSE(os::EnsureProjectBuildDir(root, "debug", &error).empty());

  // Build output shipped without the marker is refused.
  const Mercury::test::ScopedTempDir temp_ships("mercury_build_shipped");
  const fs::path& ships = temp_ships.Path();
  fs::create_directories(ships / ".mercury" / "build" / "debug");
  std::ofstream(ships / ".mercury" / "build" / "debug" / "CMakeCache.txt")
      << "// not ours\n";
  error.clear();
  EXPECT_TRUE(os::EnsureProjectBuildDir(ships, "debug", &error).empty());
  EXPECT_NE(error.find("did not create"), std::string::npos) << error;

  // A symlinked build folder is refused too.
  const Mercury::test::ScopedTempDir temp_linked("mercury_build_linked");
  const Mercury::test::ScopedTempDir temp_target("mercury_build_target");
  const fs::path& linked = temp_linked.Path();
  const fs::path& target = temp_target.Path();
  fs::create_directories(linked / ".mercury");
  fs::create_symlink(target, linked / ".mercury" / "build");
  error.clear();
  EXPECT_TRUE(os::EnsureProjectBuildDir(linked, "debug", &error).empty());
  EXPECT_TRUE(fs::is_empty(target));
}

TEST(ProjectTrust, FailedWipeDoesNotPersistTrust) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes POSIX permissions";
#else
  if (!ReadOnlyFoldersAreEnforced())
    GTEST_SKIP() << "read-only folders are writable here (running as root?)";
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_fail_config");
  const Mercury::test::ScopedTempDir temp_root("mercury_trust_fail_project");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);
  fs::create_directories(root / ".mercury" / "build");
  std::ofstream(root / ".mercury" / "build" / "CMakeCache.txt") << "// x\n";
  fs::permissions(root / ".mercury",
                  fs::perms::owner_read | fs::perms::owner_exec,
                  fs::perm_options::replace);

  Console console;
  EditorSettings settings;
  EditorUI::SetProjectTrust(settings, root, true, console);
  EXPECT_FALSE(settings.IsProjectTrusted(root));

  fs::permissions(root / ".mercury", fs::perms::owner_all,
                  fs::perm_options::replace);
#endif
}

// The native "Trust Project?" prompt writes the decision with
// SetProjectTrust. A project shaped like DungeonMasters (a [build] target and
// only .mercury/scripts + scripts.mschema shipped) must persist that decision
// without touching the script output.
TEST(ProjectTrust, FirstGrantPersistsForAProjectWithOnlyScriptOutput) {
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_dm_config");
  const Mercury::test::ScopedTempDir temp_root("mercury_trust_dm_project");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);

  fs::create_directories(root / ".mercury" / "scripts");
  std::ofstream(root / ".mercury" / "scripts.mschema") << "[mschema]\n";
  auto project = Project::Create(root / "game.mproj", "DungeonMasters");
  ASSERT_TRUE(project);
  ASSERT_TRUE(project->SetBuildTarget("dungeonmasters"));
  ASSERT_TRUE(project->Save());

  Console console;
  EditorSettings settings;
  EditorUI::SetProjectTrust(settings, root, true, console);
  EXPECT_TRUE(settings.IsProjectTrusted(root));

  // The first grant must not delete the script output it did not create.
  EXPECT_TRUE(fs::is_regular_file(root / ".mercury" / "scripts.mschema"));
  EXPECT_TRUE(fs::is_directory(root / ".mercury" / "scripts"));

  // The decision is on disk, keyed by the canonical project path, and a fresh
  // settings object reads it back.
  const std::string text = ReadFile(EditorSettings::ConfigDir() / "editor.cfg");
  EXPECT_NE(text.find(EditorSettings::CanonicalProjectPath(root)),
            std::string::npos)
      << text;
  EditorSettings loaded;
  loaded.Load();
  EXPECT_TRUE(loaded.IsProjectTrusted(root));
  EXPECT_TRUE(loaded.HasProjectTrustDecision(root));
}

// A failed write must not be silent: the decision stays in memory for this
// session but the user has to know the next launch will ask again.
TEST(ProjectTrust, FailedSaveIsReported) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test changes POSIX permissions";
#else
  if (!ReadOnlyFoldersAreEnforced())
    GTEST_SKIP() << "read-only folders are writable here (running as root?)";
  const Mercury::test::ScopedTempDir temp_config(
      "mercury_trust_savefail_config");
  const Mercury::test::ScopedTempDir temp_root(
      "mercury_trust_savefail_project");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);

  const fs::path config_dir = EditorSettings::ConfigDir();
  fs::create_directories(config_dir);
  fs::permissions(config_dir, fs::perms::owner_read | fs::perms::owner_exec,
                  fs::perm_options::replace);

  Console console;
  EditorSettings settings;
  EditorUI::SetProjectTrust(settings, root, true, console);
  EXPECT_TRUE(settings.IsProjectTrusted(root));
  EditorSettings loaded;
  loaded.Load();
  EXPECT_FALSE(loaded.IsProjectTrusted(root));

  bool reported = false;
  for (const Console::Line& line : console.Snapshot()) {
    if (line.level == Console::Level::kError &&
        line.text.find("trust decision") != std::string::npos) {
      reported = true;
    }
  }
  EXPECT_TRUE(reported) << "the failed save was reported to the Console";

  fs::permissions(config_dir, fs::perms::owner_all, fs::perm_options::replace);
#endif
}

// A project with no [build] target runs through mercury_player;
// that path never needs a trust decision.
TEST(ProjectTrust, DataOnlyProjectBuildsWithoutADecision) {
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_data_config");
  const Mercury::test::ScopedTempDir temp_root("mercury_trust_data_project");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);

  auto project = Project::Create(root / "game.mproj", "DataOnly");
  ASSERT_TRUE(project);
  ASSERT_TRUE(project->Save());

  EditorSettings settings;  // no decision for this project
  ASSERT_FALSE(settings.HasProjectTrustDecision(root));
  Console console;
  PlaySession session(console, settings);
  session.Build(*project);

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (session.IsBusy() && std::chrono::steady_clock::now() < deadline) {
    session.Update();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (session.IsBusy()) session.Stop();
  EXPECT_FALSE(session.IsBusy());
  EXPECT_TRUE(session.LastBuildSucceeded());
  EXPECT_TRUE(fs::is_regular_file(root / ".mercury" / "scripts.mschema"));
}

TEST(ProjectTrust, TrustSyncsAcrossInstancesWithoutClobbering) {
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_sync_config");
  const Mercury::test::ScopedTempDir temp_root_a("mercury_trust_sync_a");
  const Mercury::test::ScopedTempDir temp_root_b("mercury_trust_sync_b");
  const fs::path& config = temp_config.Path();
  const fs::path& root_a = temp_root_a.Path();
  const fs::path& root_b = temp_root_b.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);

  Console console;
  EditorSettings instance_a;
  EditorSettings instance_b;
  instance_a.Load();
  instance_b.Load();

  // Instance B trusts project B and saves to editor.cfg.
  ASSERT_TRUE(EditorUI::SetProjectTrust(instance_b, root_b, true, console));
  EXPECT_TRUE(instance_b.IsProjectTrusted(root_b));

  // Instance A observes project B's trust decision without manual restart.
  EXPECT_TRUE(instance_a.IsProjectTrusted(root_b));
  EXPECT_TRUE(instance_a.HasProjectTrustDecision(root_b));

  // Instance A trusting project A preserves project B on disk.
  ASSERT_TRUE(EditorUI::SetProjectTrust(instance_a, root_a, true, console));
  EditorSettings reloaded;
  reloaded.Load();
  EXPECT_TRUE(reloaded.IsProjectTrusted(root_a));
  EXPECT_TRUE(reloaded.IsProjectTrusted(root_b));
}

TEST(ProjectTrust, SetProjectTrustReturnsFalseAndErrorOnFailure) {
#if defined(_WIN32)
  GTEST_SKIP() << "the test uses symlinks";
#else
  const Mercury::test::ScopedTempDir temp_config("mercury_trust_err_config");
  const Mercury::test::ScopedTempDir temp_root("mercury_trust_err_proj");
  const Mercury::test::ScopedTempDir temp_outside("mercury_trust_err_outside");
  const fs::path& config = temp_config.Path();
  const fs::path& root = temp_root.Path();
  const fs::path& outside = temp_outside.Path();
  Mercury::test::ScopedEnvVar scope("XDG_CONFIG_HOME", config);
  fs::create_symlink(outside, root / ".mercury");

  Console console;
  EditorSettings settings;
  std::string error;
  EXPECT_FALSE(
      EditorUI::SetProjectTrust(settings, root, true, console, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(settings.IsProjectTrusted(root));
#endif
}
