// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "editor_settings.h"

#include <algorithm>
#include <cstdlib>
#include <system_error>

#include "debugger/debugger.h"
#include "serialization/mtext.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {
constexpr size_t kMaxRecentProjects = 10;

bool ReadCfgStamp(const fs::path& path, fs::file_time_type& mtime,
                  std::uintmax_t& size) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec) || ec) return false;
  const auto mt = fs::last_write_time(path, ec);
  if (ec) return false;
  const auto sz = fs::file_size(path, ec);
  if (ec) return false;
  mtime = mt;
  size = sz;
  return true;
}

bool ReadTrustFromFile(const fs::path& path, std::vector<std::string>& trusted,
                       std::vector<std::string>& distrusted) {
  mtext::Document document;
  mtext::ParseError error;
  if (!mtext::LoadFile(path, document, &error)) return false;
  trusted.clear();
  distrusted.clear();
  if (auto trust = document.Find("trust")) {
    auto read_list = [&](const char* key, std::vector<std::string>& out) {
      const mtext::Variant* list = trust->properties.Get(key);
      if (!list) return;
      if (auto array = list->Get<mtext::Array>()) {
        for (const auto& item : *array) {
          if (auto p = item.ToString()) out.push_back(*p);
        }
      }
    };
    read_list("trusted", trusted);
    read_list("distrusted", distrusted);
  }
  return true;
}

void ApplyTrustOverrides(
    std::vector<std::string>& trusted, std::vector<std::string>& distrusted,
    const std::vector<std::pair<std::string, bool>>& overrides) {
  for (const auto& [path, decision] : overrides) {
    std::erase(trusted, path);
    std::erase(distrusted, path);
    if (decision) {
      trusted.push_back(path);
    } else {
      distrusted.push_back(path);
    }
  }
}
}  // namespace

fs::path EditorSettings::ConfigDir() {
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA")) {
    return fs::path(appdata) / "Mercury";
  }
#else
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
    return fs::path(xdg) / "mercury";
  }
  if (const char* home = std::getenv("HOME")) {
    return fs::path(home) / ".config" / "mercury";
  }
#endif
  return fs::current_path() / ".mercury-editor";
}

fs::path EditorSettings::HomeDir() {
#if defined(_WIN32)
  const char* home = std::getenv("USERPROFILE");
#else
  const char* home = std::getenv("HOME");
#endif
  return home ? fs::path(home) : fs::current_path();
}

void EditorSettings::Load() {
  const fs::path path = ConfigDir() / "editor.cfg";
  loaded_from_disk_ = true;
  dirty_trust_decisions_.clear();
  // A missing file is the first run, not an error.
  std::error_code exists_ec;
  if (!fs::exists(path, exists_ec)) {
    has_disk_cfg_stamp_ = false;
    return;
  }

  has_disk_cfg_stamp_ = ReadCfgStamp(path, disk_cfg_mtime_, disk_cfg_size_);

  mtext::Document document;
  mtext::ParseError error;
  if (!mtext::LoadFile(path, document, &error)) {
    // A config that does not parse is not fatal: the defaults apply and the
    // next Save rewrites the file in the current format. Old format-1 files
    // are not migrated.
    PDebug::warn(
        "{}: the editor settings could not be read ({}); using the defaults "
        "(the next save rewrites the file)",
        path.string(), error.ToString());
    return;
  }
  if (auto editor = document.Find("editor")) {
    external_editor = editor->properties.GetString("external_editor");
    open_script_after_create =
        editor->properties.GetBool("open_script_after_create", true);
    new_script_kind = Templates::ScriptKindFromName(
        editor->properties.GetString("new_script_kind", "cpp_behaviour"));
    console_text_scale = static_cast<int>(std::clamp<int64_t>(
        editor->properties.GetInt("console_text_scale", 100),
        kMinConsoleTextScale, kMaxConsoleTextScale));
    const std::string saved_theme =
        editor->properties.GetString("theme", "dark");
    theme = saved_theme.empty() ? "dark" : saved_theme;
#if defined(__APPLE__)
    show_metal_hud = editor->properties.GetBool("show_metal_hud", false);
#endif
    pack_size_mb = static_cast<int>(
        std::max<int64_t>(0, editor->properties.GetInt("pack_size_mb", 256)));
    const std::string comp =
        editor->properties.GetString("pack_compression", "balanced");
    if (comp == "none" || comp == "fast" || comp == "balanced" ||
        comp == "max") {
      pack_compression = comp;
    } else {
      pack_compression = "balanced";
    }
    pack_all_files = editor->properties.GetBool("pack_all_files", false);
    rpc_enabled = editor->properties.GetBool("rpc_enabled", true);
    rpc_port = static_cast<int>(std::clamp<int64_t>(
        editor->properties.GetInt("rpc_port", 49152), 0, 65535));
    rpc_ephemeral = editor->properties.GetBool("rpc_ephemeral", true);
    rpc_allow_edits = editor->properties.GetBool("rpc_allow_edits", true);
    rpc_require_client_approval =
        editor->properties.GetBool("rpc_require_client_approval", true);
    rpc_approval_timeout_secs = static_cast<int>(std::clamp<int64_t>(
        editor->properties.GetInt("rpc_approval_timeout_secs", 30), 1, 600));
    rpc_review_edits = editor->properties.GetBool("rpc_review_edits", false);
    rpc_review_timeout_secs = static_cast<int>(std::clamp<int64_t>(
        editor->properties.GetInt("rpc_review_timeout_secs", 600), 5, 3600));
    error_reporting_enabled =
        editor->properties.GetBool("error_reporting_enabled", false);
    error_reporting_prompted =
        editor->properties.GetBool("error_reporting_prompted", false);
    privacy_policy_version = static_cast<int>(std::max<int64_t>(
        0, editor->properties.GetInt("privacy_policy_version", 0)));
    const bool has_granular_telemetry =
        editor->properties.Get("telemetry_crash_reports") != nullptr ||
        editor->properties.Get("telemetry_session_health") != nullptr ||
        editor->properties.Get("telemetry_performance_traces") != nullptr ||
        editor->properties.Get("telemetry_product_usage") != nullptr;
    if (has_granular_telemetry) {
      telemetry_crash_reports =
          editor->properties.GetBool("telemetry_crash_reports", false);
      telemetry_session_health =
          editor->properties.GetBool("telemetry_session_health", false);
      telemetry_performance_traces =
          editor->properties.GetBool("telemetry_performance_traces", false);
      telemetry_product_usage =
          editor->properties.GetBool("telemetry_product_usage", false);
    } else {
      // Legacy v1 config migration: carry forward crash/session preference for
      // pre-filling the v2 re-consent dialog while keeping new categories off
      // and leaving privacy_policy_version = 0 so sending stays paused until
      // the user agrees to the updated Privacy Policy.
      telemetry_crash_reports = error_reporting_enabled;
      telemetry_session_health = error_reporting_enabled;
      telemetry_performance_traces = false;
      telemetry_product_usage = false;
    }
  }
  if (auto windows = document.Find("windows")) {
    show_hierarchy = windows->properties.GetBool("hierarchy", true);
    show_scene = windows->properties.GetBool("scene", true);
    show_inspector = windows->properties.GetBool("inspector", true);
    show_project = windows->properties.GetBool("project", true);
    show_console = windows->properties.GetBool("console", true);
    if (windows->properties.Get("vcs")) {
      show_vcs = windows->properties.GetBool("vcs", true);
    } else {
      // Legacy config migration: older builds persisted the Lore panel under
      // "lore".
      show_vcs = windows->properties.GetBool("lore", true);
    }
    show_ui_builder = windows->properties.GetBool("ui_builder", false);
    show_input_actions = windows->properties.GetBool("input_actions", false);
    show_animator = windows->properties.GetBool("animator", false);
    show_flamegraph = windows->properties.GetBool("flamegraph", false);
    popout_camera_preview =
        windows->properties.GetBool("popout_camera_preview", false);
    popout_ui_builder = windows->properties.GetBool("popout_ui_builder", false);
    popout_input_actions =
        windows->properties.GetBool("popout_input_actions", false);
    popout_animator = windows->properties.GetBool("popout_animator", false);
    aui_perspective = windows->properties.GetString("aui_perspective");
  }
  auto target_geometry = [&](std::string_view id) -> WindowGeometry* {
    if (id == "editor") return &editor_window;
    if (id == "launcher") return &launcher_window;
    if (id == "camera_preview") return &camera_preview_window;
    if (id == "ui_builder") return &ui_builder_window;
    if (id == "input_actions") return &input_actions_window;
    if (id == "animator") return &animator_window;
    return nullptr;
  };
  for (const auto* sec : document.FindAll("window_geometry")) {
    const std::string id = sec->attributes.GetString("id");
    WindowGeometry* geom = target_geometry(id);
    if (!geom) continue;
    const int width = static_cast<int>(sec->properties.GetInt("width", 0));
    const int height = static_cast<int>(sec->properties.GetInt("height", 0));
    if (width <= 0 || height <= 0) continue;
    geom->has_geometry = true;
    geom->x = static_cast<int>(sec->properties.GetInt("x", 0));
    geom->y = static_cast<int>(sec->properties.GetInt("y", 0));
    geom->width = width;
    geom->height = height;
    geom->maximized = sec->properties.GetBool("maximized", false);
  }
  if (auto lore = document.Find("lore")) {
    lore_executable = lore->properties.GetString("executable");
    const std::string server = lore->properties.GetString("server");
    if (!server.empty()) lore_server = server;
  }
  if (auto git = document.Find("git")) {
    git_executable = git->properties.GetString("executable");
    git_pull_rebase = git->properties.GetBool("pull_rebase", false);
  }
  if (auto vcs = document.Find("vcs")) {
    const std::string backend = vcs->properties.GetString("backend", "auto");
    if (backend == "auto" || backend == "git" || backend == "lore") {
      vcs_backend = backend;
    } else {
      vcs_backend = "auto";
    }
  }
  if (auto updates = document.Find("updates")) {
    auto_check_updates = updates->properties.GetBool("auto_check", true);
    const std::string ch = updates->properties.GetString("channel", "stable");
    update_channel =
        (ch == "rc" || ch == "nightly") ? ch : std::string("stable");
    update_check_interval_hours = static_cast<int>(std::clamp<int64_t>(
        updates->properties.GetInt("interval_hours", 4), 1, 168));
  }
  rpc_client_grants.clear();
  for (const auto& sec : document.sections) {
    if (sec.tag != "rpc_client_grant") continue;
    RpcClientGrant g;
    g.project_root = sec.properties.GetString("project");
    g.client = sec.properties.GetString("client");
    g.scope = RpcClientScopeFromName(sec.properties.GetString("scope", "read"));
    if (sec.properties.Get("review_edits") != nullptr) {
      g.review_edits = sec.properties.GetBool("review_edits", false);
    }
    if (!g.client.empty()) {
      rpc_client_grants.push_back(std::move(g));
    }
  }
  if (auto trust = document.Find("trust")) {
    auto read_list = [&](const char* key, std::vector<std::string>& out) {
      const mtext::Variant* list = trust->properties.Get(key);
      if (!list) return;
      if (auto array = list->Get<mtext::Array>()) {
        for (const auto& item : *array) {
          if (auto path = item.ToString()) out.push_back(*path);
        }
      }
    };
    read_list("trusted", trusted_projects);
    read_list("distrusted", distrusted_projects);
  }
  if (auto migration = document.Find("migration")) {
    if (auto list = migration->properties.Get("dismissed")) {
      if (auto array = list->Get<mtext::Array>()) {
        for (const auto& item : *array) {
          if (auto entry = item.ToString()) {
            dismissed_layout_migrations.push_back(*entry);
          }
        }
      }
    }
  }
  if (auto recent = document.Find("recent")) {
    if (auto list = recent->properties.Get("projects")) {
      if (auto array = list->Get<mtext::Array>()) {
        for (const auto& item : *array) {
          if (auto path = item.ToString()) recent_projects.push_back(*path);
        }
      }
    }
  }
}

bool EditorSettings::ReloadTrustIfChanged() const {
  if (!loaded_from_disk_) return false;
  const fs::path path = ConfigDir() / "editor.cfg";
  fs::file_time_type mtime{};
  std::uintmax_t size = 0;
  if (!ReadCfgStamp(path, mtime, size)) return false;
  if (has_disk_cfg_stamp_ && mtime == disk_cfg_mtime_ &&
      size == disk_cfg_size_) {
    return false;
  }
  std::vector<std::string> disk_trusted;
  std::vector<std::string> disk_distrusted;
  if (!ReadTrustFromFile(path, disk_trusted, disk_distrusted)) return false;
  ApplyTrustOverrides(disk_trusted, disk_distrusted, dirty_trust_decisions_);
  const bool changed = (disk_trusted != trusted_projects) ||
                       (disk_distrusted != distrusted_projects);
  trusted_projects = std::move(disk_trusted);
  distrusted_projects = std::move(disk_distrusted);
  disk_cfg_mtime_ = mtime;
  disk_cfg_size_ = size;
  has_disk_cfg_stamp_ = true;
  return changed;
}

bool EditorSettings::Save() const {
  const fs::path cfg_path = ConfigDir() / "editor.cfg";
  std::vector<std::string> save_trusted = trusted_projects;
  std::vector<std::string> save_distrusted = distrusted_projects;
  if (loaded_from_disk_) {
    fs::file_time_type mtime{};
    std::uintmax_t size = 0;
    if (ReadCfgStamp(cfg_path, mtime, size) &&
        (!has_disk_cfg_stamp_ || mtime != disk_cfg_mtime_ ||
         size != disk_cfg_size_)) {
      std::vector<std::string> disk_trusted;
      std::vector<std::string> disk_distrusted;
      if (ReadTrustFromFile(cfg_path, disk_trusted, disk_distrusted)) {
        ApplyTrustOverrides(disk_trusted, disk_distrusted,
                            dirty_trust_decisions_);
        save_trusted = std::move(disk_trusted);
        save_distrusted = std::move(disk_distrusted);
      }
    }
  }

  mtext::Document document;
  auto& editor = document.Add("editor").properties;
  editor.Set("external_editor", external_editor);
  editor.Set("open_script_after_create", open_script_after_create);
  editor.Set("new_script_kind", Templates::ScriptKindName(new_script_kind));
  editor.Set("console_text_scale", static_cast<int64_t>(console_text_scale));
  editor.Set("theme", theme.empty() ? std::string("dark") : theme);
#if defined(__APPLE__)
  editor.Set("show_metal_hud", show_metal_hud);
#endif
  editor.Set("pack_size_mb", static_cast<int64_t>(pack_size_mb));
  editor.Set("pack_compression", pack_compression);
  editor.Set("pack_all_files", pack_all_files);
  editor.Set("rpc_enabled", rpc_enabled);
  editor.Set("rpc_port", static_cast<int64_t>(rpc_port));
  editor.Set("rpc_ephemeral", rpc_ephemeral);
  editor.Set("rpc_allow_edits", rpc_allow_edits);
  editor.Set("rpc_require_client_approval", rpc_require_client_approval);
  editor.Set(
      "rpc_approval_timeout_secs",
      static_cast<int64_t>(std::clamp(rpc_approval_timeout_secs, 1, 600)));
  editor.Set("rpc_review_edits", rpc_review_edits);
  editor.Set("rpc_review_timeout_secs", static_cast<int64_t>(std::clamp(
                                            rpc_review_timeout_secs, 5, 3600)));
  editor.Set("telemetry_crash_reports", telemetry_crash_reports);
  editor.Set("telemetry_session_health", telemetry_session_health);
  editor.Set("telemetry_performance_traces", telemetry_performance_traces);
  editor.Set("telemetry_product_usage", telemetry_product_usage);
  editor.Set("privacy_policy_version",
             static_cast<int64_t>(std::max(0, privacy_policy_version)));
  editor.Set("error_reporting_enabled", AnyTelemetryEnabled());
  editor.Set("error_reporting_prompted",
             error_reporting_prompted || privacy_policy_version > 0);
  mtext::Array projects;
  for (const auto& path : recent_projects) projects.emplace_back(path);
  document.Add("recent").properties.Set("projects", projects);
  auto& trust = document.Add("trust").properties;
  mtext::Array trusted;
  for (const std::string& path : save_trusted) trusted.emplace_back(path);
  mtext::Array distrusted;
  for (const std::string& path : save_distrusted) {
    distrusted.emplace_back(path);
  }
  trust.Set("trusted", trusted);
  trust.Set("distrusted", distrusted);
  if (!dismissed_layout_migrations.empty()) {
    mtext::Array dismissed;
    for (const std::string& entry : dismissed_layout_migrations) {
      dismissed.emplace_back(entry);
    }
    document.Add("migration").properties.Set("dismissed", dismissed);
  }
  auto& windows = document.Add("windows").properties;
  windows.Set("hierarchy", show_hierarchy);
  windows.Set("scene", show_scene);
  windows.Set("inspector", show_inspector);
  windows.Set("project", show_project);
  windows.Set("console", show_console);
  windows.Set("vcs", show_vcs);
  windows.Set("ui_builder", show_ui_builder);
  windows.Set("input_actions", show_input_actions);
  windows.Set("animator", show_animator);
  windows.Set("flamegraph", show_flamegraph);
  windows.Set("popout_camera_preview", popout_camera_preview);
  windows.Set("popout_ui_builder", popout_ui_builder);
  windows.Set("popout_input_actions", popout_input_actions);
  windows.Set("popout_animator", popout_animator);
  windows.Set("aui_perspective", aui_perspective);
  auto write_geometry = [&](const char* id, const WindowGeometry& geom) {
    if (!geom.has_geometry || geom.width <= 0 || geom.height <= 0) return;
    auto& sec = document.Add("window_geometry");
    sec.attributes.Set("id", std::string(id));
    sec.properties.Set("x", static_cast<int64_t>(geom.x));
    sec.properties.Set("y", static_cast<int64_t>(geom.y));
    sec.properties.Set("width", static_cast<int64_t>(geom.width));
    sec.properties.Set("height", static_cast<int64_t>(geom.height));
    sec.properties.Set("maximized", geom.maximized);
  };
  write_geometry("editor", editor_window);
  write_geometry("launcher", launcher_window);
  write_geometry("camera_preview", camera_preview_window);
  write_geometry("ui_builder", ui_builder_window);
  write_geometry("input_actions", input_actions_window);
  write_geometry("animator", animator_window);
  auto& lore = document.Add("lore").properties;
  lore.Set("executable", lore_executable);
  lore.Set("server", lore_server);
  auto& git = document.Add("git").properties;
  git.Set("executable", git_executable);
  git.Set("pull_rebase", git_pull_rebase);
  auto& vcs = document.Add("vcs").properties;
  vcs.Set("backend", vcs_backend);
  auto& updates = document.Add("updates").properties;
  updates.Set("auto_check", auto_check_updates);
  updates.Set("channel", (update_channel == "rc" || update_channel == "nightly")
                             ? update_channel
                             : std::string("stable"));
  updates.Set("interval_hours", static_cast<int64_t>(std::clamp(
                                    update_check_interval_hours, 1, 168)));
  for (const auto& grant : rpc_client_grants) {
    if (grant.client.empty()) continue;
    auto& sec = document.Add("rpc_client_grant").properties;
    sec.Set("project", grant.project_root);
    sec.Set("client", grant.client);
    sec.Set("scope", RpcClientScopeName(grant.scope));
    if (grant.review_edits.has_value()) {
      sec.Set("review_edits", *grant.review_edits);
    }
  }
  if (!mtext::SaveFile(cfg_path, document)) return false;
  trusted_projects = std::move(save_trusted);
  distrusted_projects = std::move(save_distrusted);
  loaded_from_disk_ = true;
  dirty_trust_decisions_.clear();
  has_disk_cfg_stamp_ = ReadCfgStamp(cfg_path, disk_cfg_mtime_, disk_cfg_size_);
  return true;
}

Sentry::TelemetryPreferences EditorSettings::EffectiveTelemetryPreferences()
    const {
  if (NeedsPrivacyPolicyAgreement()) {
    return {};
  }
  Sentry::TelemetryPreferences prefs;
  prefs.crash_reports = telemetry_crash_reports;
  prefs.session_health = telemetry_session_health;
  prefs.performance_traces = telemetry_performance_traces;
  prefs.product_usage = telemetry_product_usage;
  return prefs;
}

void EditorSettings::AddRecentProject(const fs::path& mproj) {
  const std::string path = mproj.string();
  std::erase(recent_projects, path);
  recent_projects.insert(recent_projects.begin(), path);
  if (recent_projects.size() > kMaxRecentProjects) {
    recent_projects.resize(kMaxRecentProjects);
  }
}

std::string EditorSettings::CanonicalProjectPath(const fs::path& root) {
  std::error_code ec;
  const fs::path canonical = fs::weakly_canonical(root, ec);
  if (!ec) return canonical.lexically_normal().string();
  const fs::path absolute = fs::absolute(root, ec);
  return (ec ? root : absolute).lexically_normal().string();
}

bool EditorSettings::HasProjectTrustDecision(const fs::path& root) const {
  ReloadTrustIfChanged();
  const std::string path = CanonicalProjectPath(root);
  return std::find(trusted_projects.begin(), trusted_projects.end(), path) !=
             trusted_projects.end() ||
         std::find(distrusted_projects.begin(), distrusted_projects.end(),
                   path) != distrusted_projects.end();
}

bool EditorSettings::IsProjectTrusted(const fs::path& root) const {
  ReloadTrustIfChanged();
  const std::string path = CanonicalProjectPath(root);
  return std::find(trusted_projects.begin(), trusted_projects.end(), path) !=
         trusted_projects.end();
}

void EditorSettings::SetProjectTrusted(const fs::path& root, bool trusted) {
  const std::string path = CanonicalProjectPath(root);
  std::erase(trusted_projects, path);
  std::erase(distrusted_projects, path);
  if (trusted) {
    trusted_projects.push_back(path);
  } else {
    distrusted_projects.push_back(path);
  }
  std::erase_if(dirty_trust_decisions_,
                [&](const auto& entry) { return entry.first == path; });
  dirty_trust_decisions_.emplace_back(path, trusted);
}

bool EditorSettings::IsLayoutMigrationDismissed(const fs::path& root,
                                                int target_version) const {
  const std::string path = CanonicalProjectPath(root);
  for (const std::string& entry : dismissed_layout_migrations) {
    const size_t sep = entry.find('|');
    if (sep == std::string::npos) continue;
    if (entry.substr(sep + 1) != path) continue;
    try {
      const int dismissed_ver = std::stoi(entry.substr(0, sep));
      if (dismissed_ver >= target_version) return true;
    } catch (...) {
    }
  }
  return false;
}

void EditorSettings::DismissLayoutMigration(const fs::path& root,
                                            int target_version) {
  ClearLayoutMigrationDismissal(root);
  dismissed_layout_migrations.push_back(std::to_string(target_version) + "|" +
                                        CanonicalProjectPath(root));
}

void EditorSettings::ClearLayoutMigrationDismissal(const fs::path& root) {
  const std::string path = CanonicalProjectPath(root);
  std::erase_if(dismissed_layout_migrations, [&](const std::string& entry) {
    const size_t sep = entry.find('|');
    return sep != std::string::npos && entry.substr(sep + 1) == path;
  });
}

std::string RpcClientScopeName(RpcClientScope scope) {
  switch (scope) {
    case RpcClientScope::kDeny:
      return "deny";
    case RpcClientScope::kReadOnly:
      return "read";
    case RpcClientScope::kAssetsAndScripts:
      return "assets";
    case RpcClientScope::kFull:
      return "full";
  }
  return "read";
}

RpcClientScope RpcClientScopeFromName(std::string_view name) {
  if (name == "deny") return RpcClientScope::kDeny;
  if (name == "assets") return RpcClientScope::kAssetsAndScripts;
  if (name == "full") return RpcClientScope::kFull;
  return RpcClientScope::kReadOnly;
}

namespace {

std::string GrantProjectKey(const fs::path& project_root) {
  if (project_root.empty()) return "*";
  return EditorSettings::CanonicalProjectPath(project_root);
}

}  // namespace

std::optional<RpcClientGrant> EditorSettings::FindRpcClientGrant(
    const fs::path& project_root, std::string_view client) const {
  const std::string key = GrantProjectKey(project_root);
  for (const auto& g : rpc_client_grants) {
    if (g.project_root == key && g.client == client) return g;
  }
  return std::nullopt;
}

void EditorSettings::SetRpcClientGrant(const fs::path& project_root,
                                       std::string client, RpcClientScope scope,
                                       std::optional<bool> review_edits) {
  if (client.empty()) return;
  const std::string key = GrantProjectKey(project_root);
  for (auto& g : rpc_client_grants) {
    if (g.project_root == key && g.client == client) {
      g.scope = scope;
      if (review_edits.has_value()) g.review_edits = review_edits;
      return;
    }
  }
  RpcClientGrant g;
  g.project_root = key;
  g.client = std::move(client);
  g.scope = scope;
  g.review_edits = review_edits;
  rpc_client_grants.push_back(std::move(g));
}

void EditorSettings::RemoveRpcClientGrant(const fs::path& project_root,
                                          std::string_view client) {
  const std::string key = GrantProjectKey(project_root);
  std::erase_if(rpc_client_grants, [&](const RpcClientGrant& g) {
    return g.project_root == key && g.client == client;
  });
}

std::vector<RpcClientGrant> EditorSettings::ListRpcClientGrantsForProject(
    const fs::path& project_root) const {
  const std::string key = GrantProjectKey(project_root);
  std::vector<RpcClientGrant> out;
  for (const auto& g : rpc_client_grants) {
    if (g.project_root == key) out.push_back(g);
  }
  return out;
}

bool EditorSettings::ShouldReviewAgentEdits(const fs::path& project_root,
                                            std::string_view client) const {
  if (auto g = FindRpcClientGrant(project_root, client);
      g && g->review_edits.has_value()) {
    return *g->review_edits;
  }
  return rpc_review_edits;
}

}  // namespace Mercury
