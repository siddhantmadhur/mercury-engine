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
}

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
  // A missing file is the first run, not an error.
  std::error_code exists_ec;
  if (!fs::exists(path, exists_ec)) return;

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
    open_scripts_in_editor =
        editor->properties.GetBool("open_scripts_in_editor", true);
    open_script_after_create =
        editor->properties.GetBool("open_script_after_create", true);
    new_script_kind = Templates::ScriptKindFromName(
        editor->properties.GetString("new_script_kind", "angel_script"));
    vim_mode = editor->properties.GetBool("vim_mode", false);
    console_text_scale = static_cast<int>(std::clamp<int64_t>(
        editor->properties.GetInt("console_text_scale", 100),
        kMinConsoleTextScale, kMaxConsoleTextScale));
#if defined(__APPLE__)
    show_metal_hud = editor->properties.GetBool("show_metal_hud", false);
#endif
    pack_size_mb = static_cast<int>(
        std::max<int64_t>(0, editor->properties.GetInt("pack_size_mb", 256)));
    mcp_enabled = editor->properties.GetBool("mcp_enabled", false);
    mcp_port = static_cast<int>(std::clamp<int64_t>(
        editor->properties.GetInt("mcp_port", 49152), 0, 65535));
    mcp_ephemeral = editor->properties.GetBool("mcp_ephemeral", false);
    mcp_allow_edits = editor->properties.GetBool("mcp_allow_edits", false);
    mcp_write_config = editor->properties.GetBool("mcp_write_config", true);
    mcp_token = editor->properties.GetString("mcp_token");
  }
  if (auto windows = document.Find("windows")) {
    show_ui_builder = windows->properties.GetBool("ui_builder", false);
    show_input_actions = windows->properties.GetBool("input_actions", false);
    show_lore = windows->properties.GetBool("lore", true);
  }
  if (auto lore = document.Find("lore")) {
    lore_executable = lore->properties.GetString("executable");
    const std::string server = lore->properties.GetString("server");
    if (!server.empty()) lore_server = server;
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

bool EditorSettings::Save() const {
  mtext::Document document;
  auto& editor = document.Add("editor").properties;
  editor.Set("external_editor", external_editor);
  editor.Set("open_scripts_in_editor", open_scripts_in_editor);
  editor.Set("open_script_after_create", open_script_after_create);
  editor.Set("new_script_kind", Templates::ScriptKindName(new_script_kind));
  editor.Set("vim_mode", vim_mode);
  editor.Set("console_text_scale", static_cast<int64_t>(console_text_scale));
#if defined(__APPLE__)
  editor.Set("show_metal_hud", show_metal_hud);
#endif
  editor.Set("pack_size_mb", static_cast<int64_t>(pack_size_mb));
  editor.Set("mcp_enabled", mcp_enabled);
  editor.Set("mcp_port", static_cast<int64_t>(mcp_port));
  editor.Set("mcp_ephemeral", mcp_ephemeral);
  editor.Set("mcp_allow_edits", mcp_allow_edits);
  editor.Set("mcp_write_config", mcp_write_config);
  editor.Set("mcp_token", mcp_token);
  mtext::Array projects;
  for (const auto& path : recent_projects) projects.emplace_back(path);
  document.Add("recent").properties.Set("projects", projects);
  auto& trust = document.Add("trust").properties;
  mtext::Array trusted;
  for (const std::string& path : trusted_projects) trusted.emplace_back(path);
  mtext::Array distrusted;
  for (const std::string& path : distrusted_projects) {
    distrusted.emplace_back(path);
  }
  trust.Set("trusted", trusted);
  trust.Set("distrusted", distrusted);
  auto& windows = document.Add("windows").properties;
  windows.Set("ui_builder", show_ui_builder);
  windows.Set("input_actions", show_input_actions);
  windows.Set("lore", show_lore);
  auto& lore = document.Add("lore").properties;
  lore.Set("executable", lore_executable);
  lore.Set("server", lore_server);
  return mtext::SaveFile(ConfigDir() / "editor.cfg", document);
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
  const std::string path = CanonicalProjectPath(root);
  return std::find(trusted_projects.begin(), trusted_projects.end(), path) !=
             trusted_projects.end() ||
         std::find(distrusted_projects.begin(), distrusted_projects.end(),
                   path) != distrusted_projects.end();
}

bool EditorSettings::IsProjectTrusted(const fs::path& root) const {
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
}

}  // namespace Mercury
