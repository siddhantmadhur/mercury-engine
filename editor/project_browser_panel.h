// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * project_browser_panel.h
 *
 * Dockable Project Browser with folder tree, color-coded file view, search,
 * + Create menu, VCS lock badges (Git LFS & Lore), and bidirectional
 * OS/internal drag-and-drop.
 */
#ifndef MERCURY_EDITOR_PROJECT_BROWSER_PANEL_H
#define MERCURY_EDITOR_PROJECT_BROWSER_PANEL_H

#include <wx/listctrl.h>
#include <wx/splitter.h>
#include <wx/timer.h>
#include <wx/treectrl.h>
#include <wx/wx.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

#include "editor_scene.h"

namespace Mercury::EditorUI {

class ProjectBrowserPanel : public wxPanel {
 public:
  ProjectBrowserPanel(wxWindow* parent, EditorScene& scene);
  ~ProjectBrowserPanel() override;

  void SyncFromController();
  void RefreshAll(bool force_tree = false);

 private:
  void RebuildFolderTree();
  void PopulateFolderChildren(const wxTreeItemId& parent_item,
                              const std::filesystem::path& dir);
  void RebuildFileList();

  void ShowCreateMenu(const std::filesystem::path& target_dir, wxWindow* anchor,
                      const wxPoint& pos);
  void ShowFolderContextMenu(const std::filesystem::path& dir,
                             const wxPoint& screen_pos);
  void ShowFileContextMenu(const std::filesystem::path& file,
                           const wxPoint& screen_pos);
  // Appends the entries editor extensions registered for project files.
  void AppendExtensionMenuItems(wxMenu& menu, const std::string& res_path,
                                bool is_directory);
  bool CopyExternalFilesInto(const std::filesystem::path& dest_dir,
                             const wxArrayString& files);
  void HandleCreateScript(
      std::optional<Templates::ScriptKind> kind = std::nullopt);
  void HandleCreateMap(const std::filesystem::path& dir);
  void HandleCreateFolder(const std::filesystem::path& dir);
  void HandleDeletePath(const std::filesystem::path& target);

  EditorScene& scene_;
  wxStaticText* path_label_ = nullptr;
  wxTextCtrl* search_ = nullptr;
  wxSplitterWindow* splitter_ = nullptr;
  wxTreeCtrl* dir_tree_ = nullptr;
  wxListCtrl* file_list_ = nullptr;

  std::filesystem::path current_dir_;
  std::filesystem::path last_project_root_;
  std::vector<std::filesystem::path> visible_files_;
  std::vector<std::string> visible_res_paths_;
  std::unordered_map<std::string, wxTreeItemId> path_to_tree_;
  wxTimer search_timer_;

  uint64_t last_sel_rev_ = 0;
  uint64_t last_vcs_rev_ = 0;
  uint64_t last_scan_ms_ = 0;
  std::string last_signature_;
  bool syncing_tree_ = false;
};

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_PROJECT_BROWSER_PANEL_H
