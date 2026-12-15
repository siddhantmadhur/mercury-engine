// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "editor_settings.h"
#include "updater.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

namespace Mercury {
namespace {

namespace fs = std::filesystem;

struct ConfigEnvGuard {
  fs::path dir;
  bool had_prev = false;
  std::string prev;
  const char* env_name =
#if defined(_WIN32)
      "APPDATA";
#else
      "XDG_CONFIG_HOME";
#endif

  ConfigEnvGuard() {
    dir = fs::temp_directory_path() / ("mercury_editor_settings_test_" +
                                       std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    if (const char* old = std::getenv(env_name)) {
      had_prev = true;
      prev = old;
    }
#if defined(_WIN32)
    _putenv_s(env_name, dir.string().c_str());
#else
    setenv(env_name, dir.c_str(), 1);
#endif
  }

  ~ConfigEnvGuard() {
#if defined(_WIN32)
    _putenv_s(env_name, had_prev ? prev.c_str() : "");
#else
    if (had_prev) {
      setenv(env_name, prev.c_str(), 1);
    } else {
      unsetenv(env_name);
    }
#endif
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

TEST(EditorSettingsTest, DefaultsAreSensibleWhenConfigMissing) {
  ConfigEnvGuard env;
  EditorSettings settings;
  settings.Load();

  EXPECT_TRUE(settings.show_hierarchy);
  EXPECT_TRUE(settings.show_scene);
  EXPECT_TRUE(settings.show_inspector);
  EXPECT_TRUE(settings.show_project);
  EXPECT_TRUE(settings.show_console);
  EXPECT_TRUE(settings.show_vcs);
  EXPECT_EQ(settings.vcs_backend, "auto");
  EXPECT_TRUE(settings.git_executable.empty());
  EXPECT_FALSE(settings.git_pull_rebase);
  EXPECT_FALSE(settings.show_ui_builder);
  EXPECT_FALSE(settings.show_input_actions);
  EXPECT_FALSE(settings.popout_camera_preview);
  EXPECT_FALSE(settings.popout_ui_builder);
  EXPECT_FALSE(settings.popout_input_actions);
  EXPECT_TRUE(settings.aui_perspective.empty());
  EXPECT_FALSE(settings.editor_window.has_geometry);
  EXPECT_FALSE(settings.launcher_window.has_geometry);
  EXPECT_EQ(settings.rpc_port, 49152);
  EXPECT_TRUE(settings.rpc_enabled);
  EXPECT_TRUE(settings.rpc_ephemeral);
  EXPECT_TRUE(settings.rpc_allow_edits);
}

TEST(EditorSettingsTest, PersistsWindowsLayoutGeometriesAndRpcConfig) {
  ConfigEnvGuard env;

  EditorSettings saved;
  saved.external_editor = "code {project} {file}";
  saved.console_text_scale = 140;
  saved.pack_size_mb = 512;
  saved.pack_compression = "fast";
  saved.pack_all_files = true;
  saved.rpc_enabled = false;
  saved.rpc_port = 51234;
  saved.rpc_ephemeral = false;
  saved.rpc_allow_edits = false;
  saved.lore_executable = "/usr/local/bin/lore";
  saved.lore_server = "lore://127.0.0.1:42000";
  saved.git_executable = "/usr/bin/git";
  saved.git_pull_rebase = true;
  saved.vcs_backend = "git";

  saved.show_hierarchy = false;
  saved.show_scene = true;
  saved.show_inspector = false;
  saved.show_project = true;
  saved.show_console = false;
  saved.show_vcs = false;
  saved.show_ui_builder = true;
  saved.show_input_actions = true;
  saved.popout_camera_preview = true;
  saved.popout_ui_builder = true;
  saved.popout_input_actions = false;
  saved.aui_perspective =
      "layout2|name=scene;caption=Scene Viewport;state=2044;dir=5;layer=0|"
      "name=inspector;caption=Inspector;state=2099198;dir=2;layer=1|"
      "dock_size(5,0,0)=800|";

  saved.editor_window = {true, 120, 60, 1440, 900, true};
  saved.launcher_window = {true, 200, 140, 900, 600, false};
  saved.camera_preview_window = {true, 1600, 100, 480, 320, false};
  saved.ui_builder_window = {true, 40, 80, 1280, 800, false};
  saved.input_actions_window = {true, 80, 120, 1000, 640, true};

  ASSERT_TRUE(saved.Save());
  EXPECT_TRUE(fs::exists(EditorSettings::ConfigDir() / "editor.cfg"));

  EditorSettings loaded;
  loaded.Load();

  EXPECT_EQ(loaded.external_editor, "code {project} {file}");
  EXPECT_EQ(loaded.console_text_scale, 140);
  EXPECT_EQ(loaded.pack_size_mb, 512);
  EXPECT_EQ(loaded.pack_compression, "fast");
  EXPECT_TRUE(loaded.pack_all_files);
  EXPECT_FALSE(loaded.rpc_enabled);
  EXPECT_EQ(loaded.rpc_port, 51234);
  EXPECT_FALSE(loaded.rpc_ephemeral);
  EXPECT_FALSE(loaded.rpc_allow_edits);
  EXPECT_EQ(loaded.lore_executable, "/usr/local/bin/lore");
  EXPECT_EQ(loaded.lore_server, "lore://127.0.0.1:42000");
  EXPECT_EQ(loaded.git_executable, "/usr/bin/git");
  EXPECT_TRUE(loaded.git_pull_rebase);
  EXPECT_EQ(loaded.vcs_backend, "git");

  EXPECT_FALSE(loaded.show_hierarchy);
  EXPECT_TRUE(loaded.show_scene);
  EXPECT_FALSE(loaded.show_inspector);
  EXPECT_TRUE(loaded.show_project);
  EXPECT_FALSE(loaded.show_console);
  EXPECT_FALSE(loaded.show_vcs);
  EXPECT_TRUE(loaded.show_ui_builder);
  EXPECT_TRUE(loaded.show_input_actions);
  EXPECT_TRUE(loaded.popout_camera_preview);
  EXPECT_TRUE(loaded.popout_ui_builder);
  EXPECT_FALSE(loaded.popout_input_actions);
  EXPECT_EQ(loaded.aui_perspective, saved.aui_perspective);

  auto expect_geom = [](const WindowGeometry& actual,
                        const WindowGeometry& expected) {
    EXPECT_EQ(actual.has_geometry, expected.has_geometry);
    EXPECT_EQ(actual.x, expected.x);
    EXPECT_EQ(actual.y, expected.y);
    EXPECT_EQ(actual.width, expected.width);
    EXPECT_EQ(actual.height, expected.height);
    EXPECT_EQ(actual.maximized, expected.maximized);
  };
  expect_geom(loaded.editor_window, saved.editor_window);
  expect_geom(loaded.launcher_window, saved.launcher_window);
  expect_geom(loaded.camera_preview_window, saved.camera_preview_window);
  expect_geom(loaded.ui_builder_window, saved.ui_builder_window);
  expect_geom(loaded.input_actions_window, saved.input_actions_window);
}

TEST(EditorSettingsTest, IgnoresInvalidWindowGeometryEntries) {
  ConfigEnvGuard env;
  fs::create_directories(EditorSettings::ConfigDir());
  {
    std::ofstream out(EditorSettings::ConfigDir() / "editor.cfg");
    out << "[editor]\n"
           "format = 2\n"
           "[[window_geometry]]\n"
           "id = \"editor\"\n"
           "[window_geometry.props]\n"
           "x = 10\n"
           "y = 20\n"
           "width = 0\n"
           "height = -50\n"
           "[[window_geometry]]\n"
           "id = \"unknown_window\"\n"
           "[window_geometry.props]\n"
           "width = 500\n"
           "height = 400\n";
  }

  EditorSettings loaded;
  loaded.Load();
  EXPECT_FALSE(loaded.editor_window.has_geometry);
}

TEST(EditorSettingsTest, PersistsUpdaterSettingsAndReadsCachedState) {
  ConfigEnvGuard env;

  EditorSettings saved;
  saved.auto_check_updates = false;
  saved.update_channel = "rc";
  saved.update_check_interval_hours = 12;
  ASSERT_TRUE(saved.Save());

  EditorSettings loaded;
  loaded.Load();
  EXPECT_FALSE(loaded.auto_check_updates);
  EXPECT_EQ(loaded.update_channel, "rc");
  EXPECT_EQ(loaded.update_check_interval_hours, 12);

  saved.update_channel = "nightly";
  ASSERT_TRUE(saved.Save());
  EditorSettings loaded_nightly;
  loaded_nightly.Load();
  EXPECT_EQ(loaded_nightly.update_channel, "nightly");

  saved.update_channel = "unknown";
  ASSERT_TRUE(saved.Save());
  EditorSettings loaded_invalid;
  loaded_invalid.Load();
  EXPECT_EQ(loaded_invalid.update_channel, "stable");

  // Write a mock CLI updater state.json and verify LoadState + ShouldAutoCheck.
  const fs::path state_path = EditorUpdater::DefaultStatePath();
  fs::create_directories(state_path.parent_path());
  {
    std::ofstream out(state_path);
    out << R"({
      "last_checked_at": "2026-12-07T10:00:00Z",
      "source": "https://git.smadhur.dev/api/v4/projects/mercury%2Fmercury/releases",
      "channel": "rc",
      "latest_tag": "v1.1.0-rc1",
      "latest_version": "1.1.0-rc1",
      "release_notes": "New updater",
      "editor_update_available": true,
      "sdk_update_available": false,
      "cli_update_available": true
    })";
  }

  const auto st = EditorUpdater::LoadState();
  ASSERT_TRUE(st.loaded);
  EXPECT_EQ(st.latest_tag, "v1.1.0-rc1");
  EXPECT_EQ(st.latest_version, "1.1.0-rc1");
  EXPECT_EQ(st.release_notes, "New updater");
  EXPECT_TRUE(st.editor_update_available);
  EXPECT_FALSE(st.sdk_update_available);
  EXPECT_TRUE(st.cli_update_available);

  const auto ts = EditorUpdater::ParseIso8601Utc(st.last_checked_at);
  ASSERT_TRUE(ts.has_value());

  // Disabled auto-check -> never checks.
  EXPECT_FALSE(EditorUpdater::ShouldAutoCheck(loaded, st, *ts + 100000));

  // Enabled auto-check -> fresh within 12h interval, stale after 12h.
  loaded.auto_check_updates = true;
  EXPECT_FALSE(EditorUpdater::ShouldAutoCheck(loaded, st, *ts + 6 * 3600));
  EXPECT_TRUE(EditorUpdater::ShouldAutoCheck(loaded, st, *ts + 12 * 3600));
}

TEST(EditorSettingsTest, PersistsLayoutMigrationDismissalPerVersion) {
  ConfigEnvGuard env;
  const fs::path proj_a = EditorSettings::ConfigDir() / "proj_a";
  const fs::path proj_b = EditorSettings::ConfigDir() / "proj_b";
  fs::create_directories(proj_a);
  fs::create_directories(proj_b);

  EditorSettings saved;
  EXPECT_FALSE(saved.IsLayoutMigrationDismissed(proj_a, 2));
  saved.DismissLayoutMigration(proj_a, 2);
  EXPECT_TRUE(saved.IsLayoutMigrationDismissed(proj_a, 2));
  // Dismissing v2 must not suppress a future v3 layout migration.
  EXPECT_FALSE(saved.IsLayoutMigrationDismissed(proj_a, 3));
  EXPECT_FALSE(saved.IsLayoutMigrationDismissed(proj_b, 2));
  ASSERT_TRUE(saved.Save());

  EditorSettings loaded;
  loaded.Load();
  EXPECT_TRUE(loaded.IsLayoutMigrationDismissed(proj_a, 2));
  EXPECT_FALSE(loaded.IsLayoutMigrationDismissed(proj_a, 3));
  EXPECT_FALSE(loaded.IsLayoutMigrationDismissed(proj_b, 2));

  loaded.ClearLayoutMigrationDismissal(proj_a);
  EXPECT_FALSE(loaded.IsLayoutMigrationDismissed(proj_a, 2));
}

TEST(EditorSettingsTest, MigratesLegacyLoreWindowFlagToVcs) {
  ConfigEnvGuard env;
  fs::create_directories(EditorSettings::ConfigDir());
  {
    std::ofstream out(EditorSettings::ConfigDir() / "editor.cfg");
    out << "[editor]\n"
           "format = 2\n"
           "[[windows]]\n"
           "[windows.props]\n"
           "lore = false\n";
  }

  EditorSettings loaded;
  loaded.Load();
  EXPECT_FALSE(loaded.show_vcs);
}

TEST(EditorSettingsTest, PersistsErrorReportingConsentOptInAndPromptState) {
  ConfigEnvGuard env;

  EditorSettings defaults;
  EXPECT_FALSE(defaults.telemetry_crash_reports);
  EXPECT_FALSE(defaults.telemetry_session_health);
  EXPECT_FALSE(defaults.telemetry_performance_traces);
  EXPECT_FALSE(defaults.telemetry_product_usage);
  EXPECT_EQ(defaults.privacy_policy_version, 0);
  EXPECT_TRUE(defaults.NeedsPrivacyPolicyAgreement());
  EXPECT_FALSE(defaults.EffectiveTelemetryPreferences().AnyEnabled());
  EXPECT_FALSE(defaults.error_reporting_enabled);
  EXPECT_FALSE(defaults.error_reporting_prompted);

  // Even if flags are enabled, telemetry stays paused until policy version
  // matches Sentry::kCurrentPrivacyPolicyVersion.
  defaults.telemetry_crash_reports = true;
  defaults.telemetry_performance_traces = true;
  defaults.privacy_policy_version = Sentry::kCurrentPrivacyPolicyVersion - 1;
  EXPECT_TRUE(defaults.NeedsPrivacyPolicyAgreement());
  EXPECT_FALSE(defaults.EffectiveTelemetryPreferences().AnyEnabled());

  // Agreeing to the current policy version unlocks the selected categories.
  defaults.privacy_policy_version = Sentry::kCurrentPrivacyPolicyVersion;
  defaults.telemetry_product_usage = true;
  EXPECT_FALSE(defaults.NeedsPrivacyPolicyAgreement());
  const auto eff = defaults.EffectiveTelemetryPreferences();
  EXPECT_TRUE(eff.crash_reports);
  EXPECT_FALSE(eff.session_health);
  EXPECT_TRUE(eff.performance_traces);
  EXPECT_TRUE(eff.product_usage);
  ASSERT_TRUE(defaults.Save());

  EditorSettings loaded;
  loaded.Load();
  EXPECT_TRUE(loaded.telemetry_crash_reports);
  EXPECT_FALSE(loaded.telemetry_session_health);
  EXPECT_TRUE(loaded.telemetry_performance_traces);
  EXPECT_TRUE(loaded.telemetry_product_usage);
  EXPECT_EQ(loaded.privacy_policy_version,
            Sentry::kCurrentPrivacyPolicyVersion);
  EXPECT_FALSE(loaded.NeedsPrivacyPolicyAgreement());
  EXPECT_TRUE(loaded.error_reporting_enabled);
  EXPECT_TRUE(loaded.error_reporting_prompted);
}

TEST(EditorSettingsTest, MigratesLegacyV1TelemetryConfigAndPausesUntilV2) {
  ConfigEnvGuard env;
  fs::create_directories(EditorSettings::ConfigDir());
  {
    std::ofstream out(EditorSettings::ConfigDir() / "editor.cfg");
    out << "[editor]\n"
           "format = 2\n"
           "[editor.props]\n"
           "error_reporting_enabled = true\n"
           "error_reporting_prompted = true\n";
  }

  EditorSettings loaded;
  loaded.Load();
  // Prior opt-in carries forward to crash + session for pre-filling the v2
  // prompt, while new categories start unchecked and sending stays paused.
  EXPECT_TRUE(loaded.telemetry_crash_reports);
  EXPECT_TRUE(loaded.telemetry_session_health);
  EXPECT_FALSE(loaded.telemetry_performance_traces);
  EXPECT_FALSE(loaded.telemetry_product_usage);
  EXPECT_EQ(loaded.privacy_policy_version, 0);
  EXPECT_TRUE(loaded.NeedsPrivacyPolicyAgreement());
  EXPECT_FALSE(loaded.EffectiveTelemetryPreferences().AnyEnabled());
}

TEST(EditorSettingsTest, PersistsSelectedTheme) {
  ConfigEnvGuard env;
  EditorSettings defaults;
  EXPECT_EQ(defaults.theme, "dark");

  EditorSettings saved;
  saved.theme = "dracula";
  ASSERT_TRUE(saved.Save());

  EditorSettings loaded;
  loaded.Load();
  EXPECT_EQ(loaded.theme, "dracula");
}

}  // namespace
}  // namespace Mercury
