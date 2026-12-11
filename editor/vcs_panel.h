// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * vcs_panel.h
 *
 * Unified dockable Version Control panel driven by VcsManager and
 * VcsBackend::Capabilities(). Supports Git (+ Git LFS file locking) and
 * Epic's Lore from a single adaptive UI with backend auto-detection and
 * switching.
 */
#ifndef MERCURY_EDITOR_VCS_PANEL_H
#define MERCURY_EDITOR_VCS_PANEL_H

#include <wx/listctrl.h>
#include <wx/notebook.h>
#include <wx/splitter.h>
#include <wx/wx.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "editor_scene.h"
#include "vcs_backend.h"

namespace Mercury::EditorUI {

class VcsPanel : public wxPanel {
 public:
  VcsPanel(wxWindow* parent, EditorScene& scene);

  void SyncFromController();

 private:
  void RebuildUi();
  void PopulateUi();
  void PopulateDiffText(wxTextCtrl* ctrl, const std::vector<std::string>& lines,
                        std::vector<std::string>* cache);
  bool ConfirmIfDirty(const wxString& action);
  bool ConfirmDestructive(const wxString& title, const wxString& message);
  void PopulateBackendChoice(wxChoice* choice);
  void BindBackendChoice(wxChoice* choice);
  void RefreshHistoryListOnly();

  EditorScene& scene_;
  VcsManager& vcs_;

  uint64_t last_rev_ = 0;
  bool last_was_repo_ = false;
  bool last_has_project_ = false;
  bool last_trusted_ = false;
  bool populating_ui_ = false;
  std::chrono::steady_clock::time_point last_repo_check_{};
  std::string last_backend_id_;

  uint64_t last_commit_success_rev_ = 0;
  uint64_t last_amend_success_rev_ = 0;
  uint64_t last_stash_success_rev_ = 0;

  // Selected row identities preserved across PopulateUi() /
  // RefreshHistoryListOnly() list rebuilds.
  std::string selected_conflict_path_;
  std::string selected_staged_path_;
  std::string selected_unstaged_path_;
  std::string selected_history_id_;
  std::string selected_branch_key_;
  std::string selected_tag_name_;
  std::string selected_stash_ref_;
  std::string selected_lfs_pattern_;
  std::string selected_lock_path_;

  // Last rendered diff contents per viewer to skip redundant re-renders and
  // preserve scroll position.
  std::vector<std::string> last_diff_lines_;
  std::vector<std::string> last_rev_diff_lines_;
  std::vector<std::string> last_stash_diff_lines_;

  wxBoxSizer* root_sizer_ = nullptr;

  // Uninitialized state widgets
  wxPanel* init_panel_ = nullptr;
  wxChoice* init_backend_choice_ = nullptr;
  wxStaticText* init_err_ = nullptr;

  // Git init widgets
  wxTextCtrl* git_init_branch_ = nullptr;
  wxTextCtrl* git_init_remote_name_ = nullptr;
  wxTextCtrl* git_init_remote_url_ = nullptr;
  wxCheckBox* git_init_gitignore_ = nullptr;
  wxCheckBox* git_init_lfs_ = nullptr;
  wxCheckBox* git_init_lfs_lockable_ = nullptr;
  wxCheckBox* git_init_lockable_scenes_ = nullptr;
  wxCheckBox* git_init_initial_commit_ = nullptr;

  // Lore init widgets
  wxTextCtrl* lore_init_server_ = nullptr;
  wxTextCtrl* lore_init_repo_ = nullptr;

  // Active repo state widgets
  wxPanel* repo_panel_ = nullptr;
  wxChoice* repo_backend_choice_ = nullptr;
  wxChoice* branch_choice_ = nullptr;
  std::vector<VcsBranch> branch_dropdown_items_;
  std::vector<bool> branch_dropdown_is_new_;
  wxStaticText* sync_lbl_ = nullptr;
  wxStaticText* busy_lbl_ = nullptr;
  wxButton* cancel_btn_ = nullptr;
  wxButton* fetch_btn_ = nullptr;
  wxButton* pull_btn_ = nullptr;
  wxButton* sync_btn_ = nullptr;
  wxButton* push_btn_ = nullptr;
  wxButton* remotes_btn_ = nullptr;

  wxPanel* err_banner_ = nullptr;
  wxStaticText* err_text_ = nullptr;
  wxPanel* op_banner_ = nullptr;
  wxStaticText* op_text_ = nullptr;

  wxNotebook* notebook_ = nullptr;
  int changes_tab_idx_ = -1;
  int history_tab_idx_ = -1;
  int branches_tab_idx_ = -1;
  int stashes_tab_idx_ = -1;
  int locks_tab_idx_ = -1;

  // Changes tab
  wxPanel* conflicts_panel_ = nullptr;
  wxStaticText* conflicts_lbl_ = nullptr;
  wxListCtrl* conflicts_list_ = nullptr;
  wxListCtrl* staged_list_ = nullptr;
  wxListCtrl* unstaged_list_ = nullptr;
  std::vector<VcsChange> conflict_items_;
  std::vector<VcsChange> staged_items_;
  std::vector<VcsChange> unstaged_items_;
  wxTextCtrl* diff_view_ = nullptr;
  wxTextCtrl* commit_msg_ = nullptr;
  wxCheckBox* amend_cb_ = nullptr;
  wxButton* commit_btn_ = nullptr;
  wxButton* commit_push_btn_ = nullptr;

  // History tab
  wxCheckBox* history_all_branches_cb_ = nullptr;
  wxTextCtrl* history_filter_ = nullptr;
  wxListCtrl* history_list_ = nullptr;
  wxPanel* amend_bar_ = nullptr;
  wxTextCtrl* amend_msg_ = nullptr;
  wxTextCtrl* rev_diff_view_ = nullptr;
  std::vector<VcsRevision> visible_history_;

  // Branches & Tags tab (Git)
  wxListCtrl* branches_list_ = nullptr;
  wxListCtrl* tags_list_ = nullptr;
  std::vector<VcsBranch> branch_rows_;
  std::vector<VcsTag> tag_rows_;

  // Stashes tab (Git)
  wxTextCtrl* stash_msg_ctrl_ = nullptr;
  wxCheckBox* stash_untracked_cb_ = nullptr;
  wxListCtrl* stashes_list_ = nullptr;
  wxTextCtrl* stash_diff_view_ = nullptr;
  std::vector<VcsStash> stash_rows_;

  // Locks / LFS & Locks tab
  wxStaticText* lfs_status_lbl_ = nullptr;
  wxTextCtrl* lfs_pattern_ctrl_ = nullptr;
  wxCheckBox* lfs_lockable_cb_ = nullptr;
  wxListCtrl* lfs_rules_list_ = nullptr;
  std::vector<VcsLfsRule> lfs_rule_rows_;
  wxTextCtrl* lock_path_ctrl_ = nullptr;
  wxListCtrl* locks_list_ = nullptr;
  std::vector<std::string> lock_keys_;
};

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_VCS_PANEL_H
