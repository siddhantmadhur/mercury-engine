// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * editor_settings.h
 *
 * Per-user editor preferences, stored in the mtext format (TOML, see
 * serialization/mtext.h) at ~/.config/mercury/editor.cfg
 * (%APPDATA%\Mercury\editor.cfg on Windows):
 *
 *   [editor]
 *   format = 2
 *   editor_version = "1.0.0"
 *   [editor.props]
 *   external_editor = "code {project} {file}"
 *   open_script_after_create = true
 *   new_script_kind = "cpp_behaviour"
 *   console_text_scale = 100
 *   show_metal_hud = false
 *   pack_size_mb = 256
 *   pack_compression = "balanced"
 *   pack_all_files = false
 *   rpc_enabled = true
 *   rpc_port = 49152
 *   rpc_ephemeral = true
 *   rpc_allow_edits = true
 *
 *   [[recent]]
 *   [recent.props]
 *   projects = ["/home/me/games/pong/pong.mproj"]
 *
 *   [[windows]]
 *   [windows.props]
 *   hierarchy = true
 *   scene = true
 *   inspector = true
 *   project = true
 *   console = true
 *   vcs = true
 *   ui_builder = false
 *   input_actions = false
 *   popout_camera_preview = false
 *   popout_ui_builder = false
 *   popout_input_actions = false
 *   aui_perspective = "..."
 *
 *   [[window_geometry]]
 *   id = "editor"
 *   [window_geometry.props]
 *   x = 100
 *   y = 80
 *   width = 1560
 *   height = 920
 *   maximized = false
 *
 *   [[lore]]
 *   [lore.props]
 *   executable = "lore"
 *   server = "lore://127.0.0.1:41337"
 *
 *   [[git]]
 *   [git.props]
 *   executable = "git"
 *   pull_rebase = false
 *
 *   [[vcs]]
 *   [vcs.props]
 *   backend = "auto"
 */
#ifndef MERCURY_EDITOR_EDITOR_SETTINGS_H
#define MERCURY_EDITOR_EDITOR_SETTINGS_H

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "debugger/sentry_reporting.h"
#include "templates.h"

namespace Mercury {

struct WindowGeometry {
  bool has_geometry = false;
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  bool maximized = false;
};

// Local consent scope granted to an RPC client for a specific project.
// Note: this is local user consent, not an OS security boundary (the loopback
// bearer token file is readable by the same OS user).
enum class RpcClientScope {
  kDeny,
  kReadOnly,
  kAssetsAndScripts,
  kFull,
};

struct RpcClientGrant {
  std::string project_root;  // canonical project root, or "*" when no project
  std::string client;
  RpcClientScope scope = RpcClientScope::kReadOnly;
  std::optional<bool> review_edits;  // overrides global rpc_review_edits
};

std::string RpcClientScopeName(RpcClientScope scope);
RpcClientScope RpcClientScopeFromName(std::string_view name);

struct EditorSettings {
  // Command used to open scripts. {file} and {project} are replaced with
  // paths. Empty means the desktop's default application.
  std::string external_editor;
  // New Script dialog: open the created .cc file when the user clicks Create.
  bool open_script_after_create = true;
  // New Script dialog: the kind selected last time (remembered across runs).
  Templates::ScriptKind new_script_kind = Templates::ScriptKind::kCppBehaviour;
  // Console panel text scale as a percentage (100 = default 9 pt monospace).
  static constexpr int kMinConsoleTextScale = 50;
  static constexpr int kMaxConsoleTextScale = 300;
  int console_text_scale = 100;
  // Editor UI color theme id (e.g. "dark", "light", "dracula",
  // "catppuccin_mocha", "nord", "tokyo_night", "gruvbox_dark",
  // "solarized_light").
  std::string theme = "dark";
#if defined(__APPLE__)
  // macOS: set MTL_HUD_ENABLED=1 when Play launches the game, so Metal's FPS,
  // GPU, and memory statistics overlay is visible over the game window only.
  bool show_metal_hud = false;
#endif
  // Build Game: size at which game.mpack rolls over into the next archive,
  // in MiB. 0 keeps the whole pack in one archive.
  int pack_size_mb = 256;
  // Build Game: zstd compression preset ("none", "fast", "balanced", "max").
  std::string pack_compression = "balanced";
  // Build Game: when false (default), pack only assets reachable from .mproj
  // and C++ literals; when true, pack every non-source file in the project.
  bool pack_all_files = false;
  std::vector<std::string> recent_projects;
  // Docked panel open/closed state (Window menu).
  bool show_hierarchy = true;
  bool show_scene = true;
  bool show_inspector = true;
  bool show_project = true;
  bool show_console = true;
  bool show_vcs = true;
  bool show_ui_builder = false;
  bool show_input_actions = false;
  bool show_animator = false;
  bool show_flamegraph = false;
  // Detached popout window open/closed state.
  bool popout_camera_preview = false;
  bool popout_ui_builder = false;
  bool popout_input_actions = false;
  bool popout_animator = false;
  // Docked wxAuiManager layout perspective string.
  std::string aui_perspective;
  // Top-level window positions, sizes, and maximized states.
  WindowGeometry editor_window;
  WindowGeometry launcher_window;
  WindowGeometry camera_preview_window;
  WindowGeometry ui_builder_window;
  WindowGeometry input_actions_window;
  WindowGeometry animator_window;
  // The Lore command line tool; empty means "lore" from PATH.
  std::string lore_executable;
  // Server new Lore repositories are created on.
  std::string lore_server = "lore://127.0.0.1:41337";
  // The Git command line tool; empty means "git" from PATH.
  std::string git_executable;
  // Whether Git Pull uses --rebase by default instead of merge.
  bool git_pull_rebase = false;
  // Preferred VCS backend ("auto", "git", or "lore").
  std::string vcs_backend = "auto";
  // The local CLI / gRPC server (editor/rpc). Enabled by default on an
  // ephemeral loopback port with a per-session instance file.
  bool rpc_enabled = true;
  // The TCP port the server binds on 127.0.0.1. Ignored when rpc_ephemeral.
  int rpc_port = 49152;
  // Bind an OS-assigned ephemeral port instead of rpc_port.
  bool rpc_ephemeral = true;
  // Whether RPC tools may change the project, the map, or the editor.
  bool rpc_allow_edits = true;
  // Require per-client approval on first connection per project (local
  // consent). When false, unknown clients inherit Full scope.
  bool rpc_require_client_approval = true;
  // Seconds an unapproved RPC call waits before telling the agent to ask the
  // user to approve it in Mercury Editor.
  int rpc_approval_timeout_secs = 30;
  // Global Plan/Review mode: when true, apply_scene_operations and
  // create_or_update_asset show a before/after Review card before applying.
  bool rpc_review_edits = false;
  // Seconds a pending review waits before timing out (default 10 minutes).
  int rpc_review_timeout_secs = 600;
  // Per-project, per-client local consent grants.
  std::vector<RpcClientGrant> rpc_client_grants;
  // Granular opt-in Sentry telemetry preferences for Mercury Editor. All four
  // start disabled (false) and remain paused until privacy_policy_version >=
  // Sentry::kCurrentPrivacyPolicyVersion.
  bool telemetry_crash_reports = false;
  bool telemetry_session_health = false;
  bool telemetry_performance_traces = false;
  bool telemetry_product_usage = false;
  // Highest PRIVACY.md version the user has reviewed and answered (0 = never
  // answered or legacy unversioned v1 config).
  int privacy_policy_version = 0;

  // Legacy opt-in flags kept in sync for backwards compatibility & v1 config
  // migration.
  bool error_reporting_enabled = false;
  bool error_reporting_prompted = false;

  // True when the user must review and agree/decline the current PRIVACY.md
  // version before any telemetry may be sent.
  bool NeedsPrivacyPolicyAgreement() const {
    return privacy_policy_version < Sentry::kCurrentPrivacyPolicyVersion;
  }
  bool AnyTelemetryEnabled() const {
    return telemetry_crash_reports || telemetry_session_health ||
           telemetry_performance_traces || telemetry_product_usage;
  }
  // Effective runtime preferences: all false while a Privacy Policy update is
  // pending agreement.
  Sentry::TelemetryPreferences EffectiveTelemetryPreferences() const;

  // CLI-driven update check settings ([updates] in editor.cfg).
  bool auto_check_updates = true;
  std::string update_channel = "stable";  // "stable", "rc", or "nightly"
  int update_check_interval_hours = 4;    // 1..168 hours

  // Canonical project roots whose editor systems the user trusted or refused.
  // A project in neither list has not been asked about yet.
  mutable std::vector<std::string> trusted_projects;
  mutable std::vector<std::string> distrusted_projects;
  // Entries of the form "<target_version>|<canonical_project_root>" for
  // projects where the user chose "Don't ask again" in the layout migration
  // popup. Stored per target version so future layout versions can prompt.
  std::vector<std::string> dismissed_layout_migrations;

  // Whether the user already answered the trust prompt for this project.
  bool HasProjectTrustDecision(const std::filesystem::path& root) const;
  // True only when the user explicitly trusted the project. An unknown
  // project is not trusted.
  bool IsProjectTrusted(const std::filesystem::path& root) const;
  // Records (and replaces) the decision for a project.
  void SetProjectTrusted(const std::filesystem::path& root, bool trusted);

  // Per-project RPC client grants and review settings.
  std::optional<RpcClientGrant> FindRpcClientGrant(
      const std::filesystem::path& project_root, std::string_view client) const;
  void SetRpcClientGrant(const std::filesystem::path& project_root,
                         std::string client, RpcClientScope scope,
                         std::optional<bool> review_edits = std::nullopt);
  void RemoveRpcClientGrant(const std::filesystem::path& project_root,
                            std::string_view client);
  std::vector<RpcClientGrant> ListRpcClientGrantsForProject(
      const std::filesystem::path& project_root) const;
  bool ShouldReviewAgentEdits(const std::filesystem::path& project_root,
                              std::string_view client) const;

  // Per-project layout migration prompt dismissal ("Don't ask again").
  bool IsLayoutMigrationDismissed(const std::filesystem::path& root,
                                  int target_version) const;
  void DismissLayoutMigration(const std::filesystem::path& root,
                              int target_version);
  void ClearLayoutMigrationDismissal(const std::filesystem::path& root);
  // The path key used in the config: weak canonical form when it exists.
  static std::string CanonicalProjectPath(const std::filesystem::path& root);

  static std::filesystem::path ConfigDir();
  static std::filesystem::path HomeDir();
  void Load();
  // Reloads [trust] from editor.cfg when another editor instance changed it on
  // disk. Returns true if the in-memory trust lists were updated.
  bool ReloadTrustIfChanged() const;
  // Writes the settings file. Returns false when it could not be written (for
  // example because the config folder is read-only); the in-memory settings
  // are unchanged in that case.
  bool Save() const;
  void AddRecentProject(const std::filesystem::path& mproj);

 private:
  mutable bool loaded_from_disk_ = false;
  mutable bool has_disk_cfg_stamp_ = false;
  mutable std::filesystem::file_time_type disk_cfg_mtime_{};
  mutable std::uintmax_t disk_cfg_size_ = 0;
  mutable std::vector<std::pair<std::string, bool>> dirty_trust_decisions_;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_EDITOR_SETTINGS_H
