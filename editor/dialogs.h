// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * dialogs.h
 *
 * Native dark-themed modal dialogs for Mercury Editor (Create Script, New Map,
 * New Folder, Release Build, Settings, Unsaved Changes, Add Component, Delete).
 */
#ifndef MERCURY_EDITOR_DIALOGS_H
#define MERCURY_EDITOR_DIALOGS_H

#include <wx/wx.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "debugger/sentry_reporting.h"
#include "editor_scene.h"
#include "project/project_migration.h"
#include "templates.h"

namespace Mercury::EditorUI {

// Single text input dialog (e.g. New Map, New Folder, New Branch).
std::optional<std::string> PromptTextDialog(
    wxWindow* parent, const wxString& title, const wxString& label,
    const wxString& initial_value = wxEmptyString,
    const wxString& confirm_label = "Create");

// Script class name dialog with identifier check and snake_case path preview.
struct NewScriptRequest {
  Templates::ScriptKind kind = Templates::ScriptKind::kCppBehaviour;
  std::string class_name;
  // Initialized from EditorSettings::open_script_after_create; the caller
  // persists both this and the chosen kind when the user accepts.
  bool open_after_create = true;
};

/**
 * @brief New Script dialog: choose a kind, class name and files to create
 * @param parent Parent window for the modal dialog.
 * @param scene Project whose settings and root the dialog uses.
 * @param allowed_kinds Restricts the Kind choices (empty means all three). The
 *        last used kind is preselected when it is allowed.
 */
std::optional<NewScriptRequest> ShowNewScriptDialog(
    wxWindow* parent, EditorScene& scene,
    const std::vector<Templates::ScriptKind>& allowed_kinds = {});

// Build & Package Game (Release) modal dialog.
bool ShowReleaseBuildDialog(
    wxWindow* parent, EditorScene& scene,
    ReleaseBuild::Target initial_target = ReleaseBuild::DefaultHostTarget());

/**
 * @brief Asks (once) before building/running a project's C++ code
 * @return false when the user cancelled or the project is marked untrusted
 */
bool EnsureNativeProjectTrusted(wxWindow* parent, EditorScene& scene);

// Preferences: General (external script editor & Lore VCS) and CLI / gRPC
// (local server for the `mercury` CLI) tabs.
bool ShowPreferencesDialog(wxWindow* parent, EditorScene& scene);

// Trust prompt for a project whose Extensions/ (or legacy system/) folder
// contains native editor code. Returns true (trust), false (do not trust) or
// std::nullopt (cancel / decide later; the caller should not save a decision).
std::optional<bool> ShowTrustSystemsDialog(
    wxWindow* parent, const std::filesystem::path& root,
    const std::string& systems_target, const std::filesystem::path& source_dir,
    bool currently_trusted, bool first_time);

// Modal popup for migrating a game project across folder layout versions
// (e.g. v1 -> v2, or multi-step future migrations). Previews folder moves,
// file/C++ rewrites, warnings, and conflicts.
enum class ProjectMigrationAction {
  kMigrate,
  kNotNow,
};

struct ProjectMigrationDialogResult {
  ProjectMigrationAction action = ProjectMigrationAction::kNotNow;
  bool create_backup = true;
  bool rewrite_cpp_sources = true;
  bool dont_ask_again = false;
};

ProjectMigrationDialogResult ShowProjectMigrationDialog(
    wxWindow* parent, const ProjectMigrationPlan& initial_plan,
    bool auto_prompt);

// Confirm Save / Don't Save / Cancel before closing project or quitting.
enum class UnsavedChoice { kSave, kDontSave, kCancel };
UnsavedChoice ShowUnsavedChangesDialog(wxWindow* parent,
                                       const wxString& message);

// Delete confirmation dialog for files/folders.
bool ShowDeleteConfirmDialog(wxWindow* parent,
                             const std::filesystem::path& target);

// Searchable grouped component picker. Returns chosen component name, or
// "__NEW_SCRIPT__" if user clicks "New Script...", or std::nullopt if
// cancelled.
std::optional<std::string> ShowAddComponentDialog(wxWindow* parent,
                                                  const MapNode& node);

struct EditorVersionInfo {
  std::string version;
  std::string tag;
  std::string commit;
  std::string build_type;
};

struct ThirdPartyCredit {
  std::string name;
  std::string license;
  std::string notice;
};

// Returns the version metadata compiled into the editor from version.h.
EditorVersionInfo GetEditorVersionInfo();
std::string FormatEditorVersionDisplay(const EditorVersionInfo& info);
std::string FormatEditorVersionClipboardText(const EditorVersionInfo& info);
const std::vector<ThirdPartyCredit>& GetThirdPartyCredits();

// About Mercury Editor modal dialog showing version, release tag, build,
// git commit details, and third-party library attributions.
void ShowAboutDialog(wxWindow* parent);

// Check for Updates modal dialog backed by the `mercury` CLI updater.
// `on_quit_for_update` is invoked after spawning `mercury update --wait-pid`
// when the user clicks "Update & Restart".
void ShowCheckForUpdatesDialog(wxWindow* parent, EditorScene& scene,
                               std::function<void()> on_quit_for_update = {});

// Crash Reports viewer dialog showing captured stack traces, profiler scope
// breadcrumbs, and recent logs; also shown automatically on startup when
// unread crash reports exist from a previous session.
void ShowCrashReportsDialog(wxWindow* parent, bool unread_banner = false);

struct TelemetryConsentDialogResult {
  bool answered = false;
  Sentry::TelemetryPreferences preferences{};
};

// First-startup or Privacy Policy update opt-in prompt letting the user pick
// and choose among the 4 Sentry telemetry categories (crash reports, session
// health, performance traces, product usage). When `policy_updated` is true,
// explains that PRIVACY.md was updated to the new version and pre-fills
// `initial_prefs` for review.
TelemetryConsentDialogResult ShowErrorReportingConsentDialog(
    wxWindow* parent, const Sentry::TelemetryPreferences& initial_prefs = {},
    bool policy_updated = false);

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_DIALOGS_H
