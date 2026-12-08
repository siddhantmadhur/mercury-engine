// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * updater.h
 *
 * CLI-driven update integration for Mercury Editor (#524).
 *
 * Instead of running a resident background daemon, Mercury Editor delegates
 * update checks and verified atomic installs to the `mercury` CLI:
 *   - On startup (when auto_check_updates is enabled and the cached check is
 *     older than update_check_interval_hours), spawns `mercury update --check`
 *     once detached; the CLI writes `<ConfigDir>/updater/state.json` and exits.
 *   - On user action ("Update & Restart"), spawns `mercury update --component
 *     editor --wait-pid <pid> --relaunch <self>` detached and closes the
 *     editor cleanly so the CLI can perform an atomic swap and relaunch it.
 */
#ifndef MERCURY_EDITOR_UPDATER_H
#define MERCURY_EDITOR_UPDATER_H

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "editor_settings.h"

namespace Mercury::EditorUpdater {

struct UpdaterState {
  bool loaded = false;
  std::string last_checked_at;
  std::string source;
  std::string channel;
  std::string latest_tag;
  std::string latest_version;
  std::string release_url;
  std::string release_notes;
  std::string current_editor_version;
  bool editor_update_available = false;
  bool sdk_update_available = false;
  bool cli_update_available = false;
  std::string last_error;
};

// Returns `<ConfigDir>/updater/state.json`.
std::filesystem::path DefaultStatePath();

// Loads updater state from `state_path` (or DefaultStatePath() when empty).
// Never throws; returns `loaded == false` when the file is missing or invalid.
UpdaterState LoadState(const std::filesystem::path& state_path = {});

// Parses an RFC 3339 / ISO 8601 UTC timestamp (`YYYY-MM-DDTHH:MM:SSZ`) into
// Unix seconds, or std::nullopt if malformed.
std::optional<int64_t> ParseIso8601Utc(std::string_view timestamp);

// True when automatic checks are enabled and `state.last_checked_at` is empty
// or older than `settings.update_check_interval_hours`.
bool ShouldAutoCheck(const EditorSettings& settings, const UpdaterState& state,
                     int64_t now_unix_seconds = 0);

// Locates the `mercury` CLI binary (PATH, next to the running editor, or the
// dev build tree). Returns empty string if unavailable.
std::string FindMercuryCli();

// Spawns `mercury update --check --component all --channel <ch> --quiet`
// detached so the editor UI never blocks.
bool LaunchUpdateCheck(const EditorSettings& settings,
                       std::string* error = nullptr);

// Spawns `mercury update --component editor --channel <ch> --wait-pid <pid>
// --relaunch <self> [--relaunch-project <mproj>]` detached so the CLI replaces
// the editor safely once this process exits.
bool LaunchEditorUpdateAndRelaunch(const EditorSettings& settings,
                                   const std::filesystem::path& project_mproj,
                                   std::string* error = nullptr);

}  // namespace Mercury::EditorUpdater

#endif  // MERCURY_EDITOR_UPDATER_H
