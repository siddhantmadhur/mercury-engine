// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project_trust.h"

#include <system_error>

#include "console.h"
#include "editor_settings.h"
#include "os/filesystem.h"

namespace Mercury::EditorUI {

namespace {

namespace fs = std::filesystem;

enum class WipeResult { kNothing, kRemoved, kFailed };

WipeResult RemoveEntry(const fs::path& path, std::string* error) {
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(path, ec);
  // symlink_status() reports a missing path through a "not found" error code
  // as well as the not_found type. That is nothing to wipe, not a failure:
  // every first-time project lacks .mercury/build and .mercury/systems.
  if (ec == std::errc::no_such_file_or_directory ||
      (!ec && status.type() == fs::file_type::not_found)) {
    return WipeResult::kNothing;
  }
  if (ec) {
    if (error)
      *error = "could not inspect " + path.string() + ": " + ec.message();
    return WipeResult::kFailed;
  }
  if (fs::is_symlink(status)) {
    // Remove the link itself, never what it points at.
    fs::remove(path, ec);
  } else if (fs::is_directory(status)) {
    // remove_all does not follow symlinks inside the tree either.
    fs::remove_all(path, ec);
  } else {
    fs::remove(path, ec);
  }
  if (ec) {
    if (error)
      *error = "could not remove " + path.string() + ": " + ec.message();
    return WipeResult::kFailed;
  }
  return WipeResult::kRemoved;
}

// Saving can fail (a read-only config folder, for example) while the decision
// stays in memory; without this the user would be asked again on the next
// launch with no explanation.
bool SaveDecision(EditorSettings& settings, Console& console,
                  std::string* error_out) {
  if (settings.Save()) return true;
  const std::string msg =
      "Could not save the trust decision to " +
      (EditorSettings::ConfigDir() / "editor.cfg").string() +
      "; the editor will ask again next time. Check the folder's permissions.";
  console.Error(msg);
  if (error_out) *error_out = msg;
  return false;
}

}  // namespace

bool SetProjectTrust(EditorSettings& settings, const fs::path& root,
                     bool trusted, Console& console, std::string* error_out) {
  const bool was_trusted = settings.IsProjectTrusted(root);
  if (!trusted || was_trusted) {
    settings.SetProjectTrusted(root, trusted);
    SaveDecision(settings, console, error_out);
    return true;
  }

  // First grant: the cache must be a real directory, and any build output
  // shipped with the project is removed before it could be configured or run.
  std::string error;
  const fs::path cache = os::EnsureProjectCacheDir(root, &error);
  if (cache.empty()) {
    const std::string msg = "Cannot trust this project: " + error;
    console.Error(msg);
    console.Error(
        "The trust decision was not saved; fix or remove .mercury and try "
        "again.");
    if (error_out) *error_out = msg;
    return false;
  }

  bool removed = false;
  for (const char* name : {"build", "systems"}) {
    switch (RemoveEntry(cache / name, &error)) {
      case WipeResult::kNothing:
        break;
      case WipeResult::kRemoved:
        removed = true;
        break;
      case WipeResult::kFailed:
        const std::string msg = "Cannot trust this project: " + error;
        console.Error(msg);
        console.Error(
            "The trust decision was not saved; remove that folder and try "
            "again.");
        if (error_out) *error_out = msg;
        return false;
    }
  }
  if (removed) {
    console.Info("Cleared pre-existing build output in " + cache.string() +
                 " before the first trusted build.");
  }

  settings.SetProjectTrusted(root, true);
  SaveDecision(settings, console, error_out);
  return true;
}

}  // namespace Mercury::EditorUI
