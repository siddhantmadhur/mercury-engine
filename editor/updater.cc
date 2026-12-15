// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "updater.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "cmake_build.h"
#include "os/filesystem.h"
#include "os/process.h"

namespace Mercury::EditorUpdater {

namespace fs = std::filesystem;

namespace {

int CurrentPid() {
#if defined(_WIN32)
  return _getpid();
#else
  return static_cast<int>(::getpid());
#endif
}

int64_t NowUnixSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Converts UTC calendar fields to Unix epoch seconds (Howard Hinnant's civil
// calendar algorithm, portable across POSIX & Windows without timegm).
int64_t DaysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2 ? 1 : 0;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) -
         719468;
}

// On macOS, if running from `<dir>/Mercury Editor.app/Contents/MacOS/`,
// returns `<dir>/Mercury Editor.app`. Otherwise returns
// `<exe_dir>/mercury_editor`.
fs::path CurrentEditorInstallTarget(fs::path* app_dir_out) {
  const fs::path exe_dir = os::ExecutableDir();
  if (exe_dir.empty()) return {};
#if defined(__APPLE__)
  for (fs::path cur = exe_dir; !cur.empty() && cur != cur.parent_path();
       cur = cur.parent_path()) {
    if (cur.extension() == ".app") {
      if (app_dir_out) *app_dir_out = cur.parent_path();
      return cur;
    }
  }
#endif
  if (app_dir_out) *app_dir_out = exe_dir;
#if defined(_WIN32)
  return exe_dir / "mercury_editor.exe";
#else
  return exe_dir / "mercury_editor";
#endif
}

}  // namespace

fs::path DefaultStatePath() {
  return EditorSettings::ConfigDir() / "updater" / "state.json";
}

UpdaterState LoadState(const fs::path& state_path) {
  UpdaterState out;
  const fs::path path = state_path.empty() ? DefaultStatePath() : state_path;
  auto text = os::ReadText(path);
  if (!text) return out;
  try {
    const auto j = nlohmann::json::parse(*text);
    if (!j.is_object()) return out;
    out.loaded = true;
    out.last_checked_at = j.value("last_checked_at", "");
    out.source = j.value("source", "");
    out.channel = j.value("channel", "");
    out.latest_tag = j.value("latest_tag", "");
    out.latest_version = j.value("latest_version", "");
    out.release_url = j.value("release_url", "");
    out.release_notes = j.value("release_notes", "");
    out.current_editor_version = j.value("current_editor_version", "");
    out.editor_update_available = j.value("editor_update_available", false);
    out.sdk_update_available = j.value("sdk_update_available", false);
    out.cli_update_available = j.value("cli_update_available", false);
    out.last_error = j.value("last_error", "");
  } catch (...) {
    return UpdaterState{};
  }
  return out;
}

std::optional<int64_t> ParseIso8601Utc(std::string_view timestamp) {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  std::string copy(timestamp);
  if (std::sscanf(copy.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi,
                  &s) != 6) {
    return std::nullopt;
  }
  if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 ||
      mi > 59 || s < 0 || s > 60) {
    return std::nullopt;
  }
  const int64_t days =
      DaysFromCivil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
  return days * 86400 + h * 3600 + mi * 60 + s;
}

bool ShouldAutoCheck(const EditorSettings& settings, const UpdaterState& state,
                     int64_t now_unix_seconds) {
  if (!settings.auto_check_updates) return false;
  if (!state.loaded || state.last_checked_at.empty()) return true;
  const auto parsed = ParseIso8601Utc(state.last_checked_at);
  if (!parsed) return true;
  if (now_unix_seconds <= 0) now_unix_seconds = NowUnixSeconds();
  const int hours = std::clamp(settings.update_check_interval_hours, 1, 168);
  const int64_t interval_seconds = static_cast<int64_t>(hours) * 3600;
  return (now_unix_seconds - *parsed) >= interval_seconds;
}

std::string FindMercuryCli() {
#if defined(_WIN32)
  constexpr const char* kBinName = "mercury.exe";
#else
  constexpr const char* kBinName = "mercury";
#endif
  std::error_code ec;
  const fs::path exe_dir = os::ExecutableDir();
  if (!exe_dir.empty()) {
    const fs::path sibling = exe_dir / kBinName;
    if (fs::is_regular_file(sibling, ec) && !ec) return sibling.string();
  }
  const fs::path build_dir = cmake_build::BuildDir();
  if (!build_dir.empty()) {
    const fs::path dev_bin = build_dir / "bin" / kBinName;
    if (fs::is_regular_file(dev_bin, ec) && !ec) return dev_bin.string();
  }
  if (os::IsOnPath("mercury")) return "mercury";
  return "";
}

bool LaunchUpdateCheck(const EditorSettings& settings, std::string* error) {
  const std::string cli = FindMercuryCli();
  if (cli.empty()) {
    if (error) {
      *error =
          "The `mercury` CLI was not found on PATH. Install the Mercury "
          "CLI to enable automatic updates.";
    }
    return false;
  }
  const std::string channel =
      (settings.update_channel == "rc" || settings.update_channel == "nightly")
          ? settings.update_channel
          : std::string("stable");
  std::vector<std::string> args = {cli,   "update",    "--check", "--component",
                                   "all", "--channel", channel,   "--quiet"};
  return os::LaunchDetached(args, error);
}

bool LaunchEditorUpdateAndRelaunch(const EditorSettings& settings,
                                   const fs::path& project_mproj,
                                   std::string* error) {
  const std::string cli = FindMercuryCli();
  if (cli.empty()) {
    if (error) {
      *error =
          "The `mercury` CLI was not found on PATH. Run `mercury update "
          "--component editor` from a terminal after installing the CLI.";
    }
    return false;
  }
  fs::path app_dir;
  const fs::path target = CurrentEditorInstallTarget(&app_dir);
  const std::string channel =
      (settings.update_channel == "rc" || settings.update_channel == "nightly")
          ? settings.update_channel
          : std::string("stable");
  std::vector<std::string> args = {
      cli,         "update", "--component", "editor",
      "--channel", channel,  "--wait-pid",  std::to_string(CurrentPid()),
  };
  if (!app_dir.empty()) {
    args.push_back("--app-dir");
    args.push_back(app_dir.string());
  }
  if (!target.empty()) {
    args.push_back("--relaunch");
    args.push_back(target.string());
  }
  if (!project_mproj.empty()) {
    args.push_back("--relaunch-project");
    args.push_back(project_mproj.string());
  }
  return os::LaunchDetached(args, error);
}

}  // namespace Mercury::EditorUpdater
