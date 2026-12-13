// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "vcs_panel.h"

#include <wx/clipbrd.h>
#include <wx/menu.h>
#include <wx/radiobox.h>

#include <algorithm>
#include <cctype>
#include <filesystem>

#include "dialogs.h"
#include "editor_icons.h"
#include "wx_theme.h"

namespace Mercury::EditorUI {

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxDiffViewLines = 2000;

struct ScopedFlag {
  bool& flag;
  bool prev;
  explicit ScopedFlag(bool& f) : flag(f), prev(f) { flag = true; }
  ~ScopedFlag() { flag = prev; }
};

void RestoreListSelection(wxListCtrl* list, long row) {
  if (list && row >= 0 && row < list->GetItemCount()) {
    list->SetItemState(row, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED,
                       wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED);
  }
}

void UnstageChange(VcsBackend* backend, const VcsChange& ch) {
  if (!backend) return;
  std::vector<std::string> paths = {ch.path};
  if (!ch.from.empty() && ch.from != ch.path) {
    paths.push_back(ch.from);
  }
  backend->Unstage(paths);
}

std::string BranchSelectionKey(const VcsBranch& b) {
  return (b.is_remote ? "R:" : "L:") + b.name;
}

std::string ToLowerStr(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}

wxString FormatChangeRow(const VcsChange& c,
                         const std::map<std::string, VcsLock>& locks) {
  std::string tag =
      c.status_pair.empty() ? std::string(1, c.code) : c.status_pair;
  std::string text = "[" + tag + "] " + c.path;
  if (!c.from.empty()) text += "  <- " + c.from;
  if (auto it = locks.find(c.path); it != locks.end()) {
    text += it->second.owner.empty() ? "  [locked]"
                                     : "  [locked: " + it->second.owner + "]";
  }
  return wxString::FromUTF8(text);
}

std::string OperationBannerText(VcsOperationState state, size_t conflicts) {
  std::string prefix;
  switch (state) {
    case VcsOperationState::kMerging:
      prefix = "Merge in progress";
      break;
    case VcsOperationState::kRebasing:
      prefix = "Rebase in progress";
      break;
    case VcsOperationState::kCherryPicking:
      prefix = "Cherry-pick in progress";
      break;
    case VcsOperationState::kReverting:
      prefix = "Revert in progress";
      break;
    case VcsOperationState::kNone:
      return "";
  }
  if (conflicts > 0) {
    return prefix + " — " + std::to_string(conflicts) +
           " unresolved conflict(s). Resolve then click Continue, or Abort.";
  }
  return prefix + " — ready to Continue, or Abort.";
}

bool ShowLoreOptionsModal(wxWindow* parent, VcsBackend& vcs) {
  wxDialog dlg(parent, wxID_ANY, "Lore Options", wxDefaultPosition,
               wxSize(460, 220), wxDEFAULT_DIALOG_STYLE);

  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* remote_lbl = new wxStaticText(&dlg, wxID_ANY, "Repository Server URL");
  root->Add(remote_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 12);

  auto* remote_ctrl =
      new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(vcs.ReadRemoteUrl()));
  remote_ctrl->SetHint("lore://host:port/repo");
  root->Add(remote_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 6);

  auto* exe_lbl = new wxStaticText(&dlg, wxID_ANY, "lore Executable Path");
  root->Add(exe_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 12);

  auto* exe_ctrl = new wxTextCtrl(
      &dlg, wxID_ANY, wxString::FromUTF8(vcs.Settings().lore_executable));
  exe_ctrl->SetHint("lore");
  root->Add(exe_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 6);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  btns->AddStretchSpacer();
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  auto* ok = new wxButton(&dlg, wxID_OK, "Save");
  ok->SetDefault();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxALL, 12);

  dlg.SetSizer(root);
  dlg.CentreOnParent();
  if (dlg.ShowModal() != wxID_OK) return false;

  const std::string remote = remote_ctrl->GetValue().ToStdString();
  if (!remote.empty()) {
    vcs.WriteRemoteUrl(remote);
  }
  vcs.Settings().lore_executable = exe_ctrl->GetValue().ToStdString();
  vcs.Settings().Save();
  vcs.ClearError();
  vcs.Refresh();
  return true;
}

bool ShowGitOptionsModal(wxWindow* parent, EditorScene& scene,
                         VcsBackend& vcs) {
  wxDialog dlg(parent, wxID_ANY, "Git Options", wxDefaultPosition,
               wxSize(500, 340), wxDEFAULT_DIALOG_STYLE);

  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* exe_lbl = new wxStaticText(&dlg, wxID_ANY, "git Executable Path");
  root->Add(exe_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 12);
  auto* exe_ctrl = new wxTextCtrl(
      &dlg, wxID_ANY, wxString::FromUTF8(vcs.Settings().git_executable));
  exe_ctrl->SetHint("git (from PATH)");
  root->Add(exe_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);

  auto* name_lbl =
      new wxStaticText(&dlg, wxID_ANY, "Repository Author Name (user.name)");
  root->Add(name_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 10);
  auto* name_ctrl =
      new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(vcs.ReadUserName()));
  name_ctrl->SetHint("Your Name");
  root->Add(name_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);

  auto* email_lbl =
      new wxStaticText(&dlg, wxID_ANY, "Repository Author Email (user.email)");
  root->Add(email_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 10);
  auto* email_ctrl =
      new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(vcs.ReadUserEmail()));
  email_ctrl->SetHint("you@example.com");
  root->Add(email_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);

  auto* rebase_cb =
      new wxCheckBox(&dlg, wxID_ANY, "Pull using rebase (--rebase) by default");
  rebase_cb->SetValue(vcs.Settings().git_pull_rebase);
  root->Add(rebase_cb, 0, wxLEFT | wxRIGHT | wxTOP, 12);

  if (vcs.HasProject()) {
    auto* files_row = new wxBoxSizer(wxHORIZONTAL);
    auto* open_ignore = new wxButton(&dlg, wxID_ANY, "Edit .gitignore");
    auto* open_attrs = new wxButton(&dlg, wxID_ANY, "Edit .gitattributes");
    open_ignore->Bind(wxEVT_BUTTON, [&scene, &vcs](wxCommandEvent&) {
      if (auto proj = vcs.GetProject()) {
        const fs::path safe =
            VcsResolveProjectFile(proj->GetRoot(), ".gitignore");
        if (!safe.empty()) scene.OpenInExternalEditor(safe);
      }
    });
    open_attrs->Bind(wxEVT_BUTTON, [&scene, &vcs](wxCommandEvent&) {
      if (auto proj = vcs.GetProject()) {
        const fs::path safe =
            VcsResolveProjectFile(proj->GetRoot(), ".gitattributes");
        if (!safe.empty()) scene.OpenInExternalEditor(safe);
      }
    });
    files_row->Add(open_ignore, 0, wxRIGHT, 8);
    files_row->Add(open_attrs, 0);
    root->Add(files_row, 0, wxLEFT | wxRIGHT | wxTOP, 12);
  }

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  btns->AddStretchSpacer();
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  auto* ok = new wxButton(&dlg, wxID_OK, "Save");
  ok->SetDefault();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxALL, 12);

  dlg.SetSizer(root);
  dlg.Fit();
  dlg.SetMinSize(wxSize(500, dlg.GetSize().y));
  dlg.CentreOnParent();
  if (dlg.ShowModal() != wxID_OK) return false;

  vcs.Settings().git_executable = exe_ctrl->GetValue().ToStdString();
  vcs.Settings().git_pull_rebase = rebase_cb->GetValue();
  vcs.Settings().Save();

  const std::string new_name = name_ctrl->GetValue().ToStdString();
  const std::string new_email = email_ctrl->GetValue().ToStdString();
  vcs.ClearError();
  if (vcs.IsRepository() &&
      (new_name != vcs.ReadUserName() || new_email != vcs.ReadUserEmail())) {
    vcs.WriteUserIdentity(new_name, new_email, /*global=*/false);
  } else {
    vcs.Refresh();
  }
  return true;
}

bool PromptRemoteAddEdit(wxWindow* parent, const wxString& title,
                         std::string* name, std::string* fetch_url,
                         std::string* push_url, bool edit_mode) {
  wxDialog dlg(parent, wxID_ANY, title, wxDefaultPosition, wxSize(480, 260),
               wxDEFAULT_DIALOG_STYLE);
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* name_lbl = new wxStaticText(&dlg, wxID_ANY, "Remote Name");
  root->Add(name_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 12);
  auto* name_ctrl = new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(*name));
  name_ctrl->SetHint("origin");
  if (edit_mode) name_ctrl->Enable(false);
  root->Add(name_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);

  auto* fetch_lbl =
      new wxStaticText(&dlg, wxID_ANY, edit_mode ? "Fetch URL" : "Remote URL");
  root->Add(fetch_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 10);
  auto* fetch_ctrl =
      new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(*fetch_url));
  fetch_ctrl->SetHint("https://host/group/repo.git or git@host:group/repo.git");
  root->Add(fetch_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);

  wxTextCtrl* push_ctrl = nullptr;
  if (edit_mode) {
    auto* push_lbl = new wxStaticText(
        &dlg, wxID_ANY, "Push URL (optional; leave same as Fetch URL)");
    root->Add(push_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 10);
    push_ctrl = new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(*push_url));
    root->Add(push_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);
  }

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  btns->AddStretchSpacer();
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  auto* ok = new wxButton(&dlg, wxID_OK, edit_mode ? "Update" : "Add");
  ok->SetDefault();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxALL, 12);

  dlg.SetSizer(root);
  dlg.Fit();
  dlg.SetMinSize(wxSize(480, dlg.GetSize().y));
  dlg.CentreOnParent();
  if (dlg.ShowModal() != wxID_OK) return false;

  *name = name_ctrl->GetValue().ToStdString();
  *fetch_url = fetch_ctrl->GetValue().ToStdString();
  *push_url = push_ctrl ? push_ctrl->GetValue().ToStdString() : *fetch_url;
  return !VcsTrim(*name).empty() && !VcsTrim(*fetch_url).empty();
}

void ShowGitRemotesModal(wxWindow* parent, VcsBackend& vcs) {
  wxDialog dlg(parent, wxID_ANY, "Manage Git Remotes", wxDefaultPosition,
               wxSize(640, 340), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* list = new wxListCtrl(&dlg, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                              wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_SIMPLE);
  list->InsertColumn(0, "Name", wxLIST_FORMAT_LEFT, 100);
  list->InsertColumn(1, "Fetch URL", wxLIST_FORMAT_LEFT, 250);
  list->InsertColumn(2, "Push URL", wxLIST_FORMAT_LEFT, 250);
  root->Add(list, 1, wxEXPAND | wxALL, 10);

  std::vector<VcsRemote> rows;
  auto populate = [&]() {
    rows = vcs.Remotes();
    list->Freeze();
    list->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(rows.size()); ++i) {
      list->InsertItem(i, wxString::FromUTF8(rows[i].name));
      list->SetItem(i, 1, wxString::FromUTF8(rows[i].fetch_url));
      list->SetItem(i, 2, wxString::FromUTF8(rows[i].push_url));
    }
    list->Thaw();
  };
  populate();

  auto selected_idx = [&]() -> long {
    return list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
  };

  auto* bar = new wxBoxSizer(wxHORIZONTAL);
  auto* add_btn = new wxButton(&dlg, wxID_ANY, "Add...");
  auto* edit_btn = new wxButton(&dlg, wxID_ANY, "Edit URL...");
  auto* rename_btn = new wxButton(&dlg, wxID_ANY, "Rename...");
  auto* remove_btn = new wxButton(&dlg, wxID_ANY, "Remove");
  auto* fetch_btn = new wxButton(&dlg, wxID_ANY, "Fetch");
  auto* close_btn = new wxButton(&dlg, wxID_OK, "Close");
  close_btn->SetDefault();

  bar->Add(add_btn, 0, wxRIGHT, 6);
  bar->Add(edit_btn, 0, wxRIGHT, 6);
  bar->Add(rename_btn, 0, wxRIGHT, 6);
  bar->Add(remove_btn, 0, wxRIGHT, 6);
  bar->Add(fetch_btn, 0, wxRIGHT, 6);
  bar->AddStretchSpacer();
  bar->Add(close_btn, 0);
  root->Add(bar, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);

  add_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    std::string name = rows.empty() ? "origin" : "";
    std::string fetch_url;
    std::string push_url;
    if (PromptRemoteAddEdit(&dlg, "Add Remote", &name, &fetch_url, &push_url,
                            false)) {
      vcs.AddRemote(name, fetch_url);
      dlg.EndModal(wxID_OK);
    }
  });

  edit_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    const long idx = selected_idx();
    if (idx < 0 || idx >= static_cast<long>(rows.size())) return;
    std::string name = rows[idx].name;
    std::string fetch_url = rows[idx].fetch_url;
    std::string push_url = rows[idx].push_url;
    if (PromptRemoteAddEdit(&dlg, "Edit Remote URL", &name, &fetch_url,
                            &push_url, true)) {
      vcs.SetRemoteUrl(name, fetch_url, push_url);
      dlg.EndModal(wxID_OK);
    }
  });

  rename_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    const long idx = selected_idx();
    if (idx < 0 || idx >= static_cast<long>(rows.size())) return;
    if (auto new_name =
            PromptTextDialog(&dlg, "Rename Remote", "New remote name",
                             wxString::FromUTF8(rows[idx].name), "Rename")) {
      vcs.RenameRemote(rows[idx].name, *new_name);
      dlg.EndModal(wxID_OK);
    }
  });

  remove_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    const long idx = selected_idx();
    if (idx < 0 || idx >= static_cast<long>(rows.size())) return;
    if (wxMessageBox(wxString::Format("Remove remote '%s'?",
                                      wxString::FromUTF8(rows[idx].name)),
                     "Remove Remote", wxYES_NO | wxICON_WARNING,
                     &dlg) == wxYES) {
      vcs.RemoveRemote(rows[idx].name);
      dlg.EndModal(wxID_OK);
    }
  });

  fetch_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    const long idx = selected_idx();
    if (idx < 0 || idx >= static_cast<long>(rows.size())) return;
    vcs.FetchRemote(rows[idx].name);
    dlg.EndModal(wxID_OK);
  });

  dlg.SetSizer(root);
  dlg.CentreOnParent();
  dlg.ShowModal();
}

std::optional<VcsResetMode> ShowResetModeModal(wxWindow* parent,
                                               const std::string& short_hash) {
  wxDialog dlg(parent, wxID_ANY, "Reset Current Branch", wxDefaultPosition,
               wxSize(420, 230), wxDEFAULT_DIALOG_STYLE);
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* lbl =
      new wxStaticText(&dlg, wxID_ANY,
                       wxString::Format("Reset current branch to commit %s:",
                                        wxString::FromUTF8(short_hash)));
  root->Add(lbl, 0, wxALL, 12);

  wxArrayString choices;
  choices.Add("Soft — move HEAD, keep changes staged");
  choices.Add("Mixed — move HEAD, keep changes unstaged");
  choices.Add("Hard — discard ALL local tracked changes (destructive)");
  auto* radio = new wxRadioBox(&dlg, wxID_ANY, "Reset Mode", wxDefaultPosition,
                               wxDefaultSize, choices, 1, wxRA_SPECIFY_COLS);
  radio->SetSelection(1);
  root->Add(radio, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 12);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  btns->AddStretchSpacer();
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  auto* ok = new wxButton(&dlg, wxID_OK, "Reset");
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 12);

  dlg.SetSizer(root);
  dlg.Fit();
  dlg.CentreOnParent();
  if (dlg.ShowModal() != wxID_OK) return std::nullopt;
  const int sel = radio->GetSelection();
  if (sel == 0) return VcsResetMode::kSoft;
  if (sel == 2) return VcsResetMode::kHard;
  return VcsResetMode::kMixed;
}

}  // namespace

VcsPanel::VcsPanel(wxWindow* parent, EditorScene& scene)
    : wxPanel(parent, wxID_ANY), scene_(scene), vcs_(scene.VcsRef()) {
  root_sizer_ = new wxBoxSizer(wxVERTICAL);
  SetSizer(root_sizer_);
  RebuildUi();
}

void VcsPanel::SyncFromController() {
  const bool has_proj = vcs_.HasProject();
  const VcsBackend* active = vcs_.Active();
  const std::string backend_id = active ? active->Id() : "";
  const uint64_t rev = vcs_.StateRevision();
  const bool trusted = vcs_.IsProjectTrustedForVcs();

  // Avoid hitting the filesystem on every render frame to probe `.git` /
  // `.lore`; re-check immediately when state/project/backend changes, or at
  // most once per second to notice repositories created externally.
  bool is_repo = last_was_repo_;
  const auto now = std::chrono::steady_clock::now();
  const bool state_changed =
      rev != last_rev_ || has_proj != last_has_project_ ||
      backend_id != last_backend_id_ || trusted != last_trusted_;
  if (state_changed || last_repo_check_.time_since_epoch().count() == 0 ||
      (now - last_repo_check_) >= std::chrono::seconds(1)) {
    is_repo = vcs_.IsRepository();
    last_repo_check_ = now;
  }

  if (has_proj != last_has_project_ || is_repo != last_was_repo_ ||
      trusted != last_trusted_ || backend_id != last_backend_id_) {
    RebuildUi();
    return;
  }
  if (rev != last_rev_) {
    last_rev_ = rev;
    PopulateUi();
  }
}

bool VcsPanel::ConfirmIfDirty(const wxString& action) {
  if (!scene_.IsDirty()) return true;
  return wxMessageBox(
             wxString::Format(
                 "The open map has unsaved changes. Continue with %s?\n"
                 "Disk changes may require reloading the map.",
                 action),
             "Unsaved Map Changes", wxYES_NO | wxICON_WARNING, this) == wxYES;
}

bool VcsPanel::ConfirmDestructive(const wxString& title,
                                  const wxString& message) {
  return wxMessageBox(message, title, wxYES_NO | wxICON_WARNING, this) == wxYES;
}

void VcsPanel::PopulateBackendChoice(wxChoice* choice) {
  if (!choice) return;
  wxArrayString labels;
  int sel = 0;
  const VcsBackend* active = vcs_.Active();
  const auto& backends = vcs_.Backends();
  for (size_t i = 0; i < backends.size(); ++i) {
    labels.Add(wxString::FromUTF8(backends[i]->DisplayName()));
    if (active && backends[i]->Id() == active->Id()) {
      sel = static_cast<int>(i);
    }
  }
  choice->Set(labels);
  if (!labels.empty()) choice->SetSelection(sel);
}

void VcsPanel::BindBackendChoice(wxChoice* choice) {
  if (!choice) return;
  choice->Bind(wxEVT_CHOICE, [this, choice](wxCommandEvent&) {
    const int idx = choice->GetSelection();
    const auto& backends = vcs_.Backends();
    if (idx < 0 || static_cast<size_t>(idx) >= backends.size()) return;
    vcs_.SetActiveBackend(backends[idx]->Id(), /*persist_preference=*/true);
    SyncFromController();
  });
}

void VcsPanel::RebuildUi() {
  VcsBackend* active = vcs_.Active();
  last_has_project_ = vcs_.HasProject();
  last_was_repo_ = vcs_.IsRepository();
  last_trusted_ = vcs_.IsProjectTrustedForVcs();
  last_repo_check_ = std::chrono::steady_clock::now();
  last_backend_id_ = active ? active->Id() : "";
  last_rev_ = vcs_.StateRevision();
  last_commit_success_rev_ = active ? active->CommitSuccessRevision() : 0;
  last_amend_success_rev_ = active ? active->AmendSuccessRevision() : 0;
  last_stash_success_rev_ = active ? active->StashSuccessRevision() : 0;
  last_diff_lines_.clear();
  last_rev_diff_lines_.clear();
  last_stash_diff_lines_.clear();

  Freeze();
  root_sizer_->Clear(true);

  init_panel_ = nullptr;
  init_backend_choice_ = nullptr;
  init_err_ = nullptr;
  git_init_branch_ = nullptr;
  git_init_remote_name_ = nullptr;
  git_init_remote_url_ = nullptr;
  git_init_gitignore_ = nullptr;
  git_init_lfs_ = nullptr;
  git_init_lfs_lockable_ = nullptr;
  git_init_lockable_scenes_ = nullptr;
  git_init_initial_commit_ = nullptr;
  lore_init_server_ = nullptr;
  lore_init_repo_ = nullptr;

  repo_panel_ = nullptr;
  repo_backend_choice_ = nullptr;
  branch_choice_ = nullptr;
  sync_lbl_ = nullptr;
  busy_lbl_ = nullptr;
  cancel_btn_ = nullptr;
  fetch_btn_ = nullptr;
  pull_btn_ = nullptr;
  sync_btn_ = nullptr;
  push_btn_ = nullptr;
  remotes_btn_ = nullptr;
  err_banner_ = nullptr;
  err_text_ = nullptr;
  op_banner_ = nullptr;
  op_text_ = nullptr;
  notebook_ = nullptr;
  changes_tab_idx_ = history_tab_idx_ = branches_tab_idx_ = stashes_tab_idx_ =
      locks_tab_idx_ = -1;

  conflicts_panel_ = nullptr;
  conflicts_lbl_ = nullptr;
  conflicts_list_ = nullptr;
  staged_list_ = nullptr;
  unstaged_list_ = nullptr;
  diff_view_ = nullptr;
  commit_msg_ = nullptr;
  amend_cb_ = nullptr;
  commit_btn_ = nullptr;
  commit_push_btn_ = nullptr;

  history_all_branches_cb_ = nullptr;
  history_filter_ = nullptr;
  history_list_ = nullptr;
  amend_bar_ = nullptr;
  amend_msg_ = nullptr;
  rev_diff_view_ = nullptr;

  branches_list_ = nullptr;
  tags_list_ = nullptr;

  stash_msg_ctrl_ = nullptr;
  stash_untracked_cb_ = nullptr;
  stashes_list_ = nullptr;
  stash_diff_view_ = nullptr;

  lfs_status_lbl_ = nullptr;
  lfs_pattern_ctrl_ = nullptr;
  lfs_lockable_cb_ = nullptr;
  lfs_rules_list_ = nullptr;
  lock_path_ctrl_ = nullptr;
  locks_list_ = nullptr;

  if (!last_has_project_ || !active) {
    auto* lbl = new wxStaticText(this, wxID_ANY,
                                 "Open a project to use Version Control.");
    lbl->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    root_sizer_->Add(lbl, 0, wxALL, 14);
    Layout();
    Thaw();
    return;
  }

  // ------------------------------------------------ Uninitialized Repo UI ---
  if (!last_was_repo_) {
    init_panel_ = new wxPanel(this, wxID_ANY);
    init_panel_->SetName("vcs_init_panel");
    auto* s = new wxBoxSizer(wxVERTICAL);

    auto* hdr_row = new wxBoxSizer(wxHORIZONTAL);
    auto* h = new wxStaticText(
        init_panel_, wxID_ANY,
        wxString::Format("Initialize %s Repository",
                         wxString::FromUTF8(active->DisplayName())));
    h->SetFont(HeaderFont(1));
    hdr_row->Add(h, 1, wxALIGN_CENTER_VERTICAL);

    auto* backend_lbl = new wxStaticText(init_panel_, wxID_ANY, "Backend:");
    hdr_row->Add(backend_lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    init_backend_choice_ = new wxChoice(init_panel_, wxID_ANY);
    init_backend_choice_->SetName("vcs_backend_choice");
    PopulateBackendChoice(init_backend_choice_);
    BindBackendChoice(init_backend_choice_);
    hdr_row->Add(init_backend_choice_, 0, wxALIGN_CENTER_VERTICAL);
    s->Add(hdr_row, 0, wxEXPAND | wxBOTTOM, 6);

    if (active->Id() == "git") {
      if (const fs::path parent_repo = active->ParentRepositoryRoot();
          !parent_repo.empty()) {
        auto* desc = new wxStaticText(
            init_panel_, wxID_ANY,
            "This project is already inside a parent Git repository:\n" +
                wxString::FromUTF8(parent_repo.string()) +
                "\n\nInitializing a nested repository here is disabled to "
                "prevent embedded repositories. Manage Git from the parent "
                "repository root.");
        desc->Wrap(360);
        desc->SetForegroundColour(
            wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
        s->Add(desc, 0, wxBOTTOM, 10);

        auto* opt_btn = new wxButton(init_panel_, wxID_ANY, "Options...");
        opt_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
          if (VcsBackend* b = vcs_.Active()) {
            ShowGitOptionsModal(this, scene_, *b);
          }
        });
        s->Add(opt_btn, 0);
      } else {
        auto* desc = new wxStaticText(
            init_panel_, wxID_ANY,
            "No .git repository was found in this project folder.");
        desc->SetForegroundColour(
            wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
        s->Add(desc, 0, wxBOTTOM, 10);

        auto* grid = new wxFlexGridSizer(2, 6, 10);
        grid->AddGrowableCol(1, 1);

        grid->Add(new wxStaticText(init_panel_, wxID_ANY, "Default Branch:"), 0,
                  wxALIGN_CENTER_VERTICAL);
        git_init_branch_ = new wxTextCtrl(init_panel_, wxID_ANY, "main");
        grid->Add(git_init_branch_, 1, wxEXPAND);

        grid->Add(new wxStaticText(init_panel_, wxID_ANY, "Remote (optional):"),
                  0, wxALIGN_CENTER_VERTICAL);
        auto* rem_row = new wxBoxSizer(wxHORIZONTAL);
        git_init_remote_name_ = new wxTextCtrl(
            init_panel_, wxID_ANY, "origin", wxDefaultPosition, wxSize(90, -1));
        git_init_remote_url_ = new wxTextCtrl(init_panel_, wxID_ANY);
        git_init_remote_url_->SetHint(
            "https://host/group/repo.git or git@host:group/repo.git");
        rem_row->Add(git_init_remote_name_, 0, wxRIGHT, 6);
        rem_row->Add(git_init_remote_url_, 1, wxEXPAND);
        grid->Add(rem_row, 1, wxEXPAND);
        s->Add(grid, 0, wxEXPAND | wxBOTTOM, 10);

        git_init_gitignore_ =
            new wxCheckBox(init_panel_, wxID_ANY,
                           "Create Mercury .gitignore (.mercury/, build/, "
                           "Builds/, IDE files)");
        git_init_gitignore_->SetValue(true);
        s->Add(git_init_gitignore_, 0, wxBOTTOM, 4);

        const wxString lfs_label =
            active->IsLfsAvailable()
                ? wxString::Format(
                      "Initialize Git LFS & game asset .gitattributes (%s)",
                      wxString::FromUTF8(active->LfsVersion()))
                : wxString(
                      "Write game asset .gitattributes (install git-lfs to "
                      "enable LFS)");
        git_init_lfs_ = new wxCheckBox(init_panel_, wxID_ANY, lfs_label);
        git_init_lfs_->SetValue(active->IsLfsAvailable());
        s->Add(git_init_lfs_, 0, wxBOTTOM, 4);

        git_init_lfs_lockable_ = new wxCheckBox(
            init_panel_, wxID_ANY,
            "Mark tracked binary assets lockable (read-only until locked)");
        git_init_lfs_lockable_->SetValue(true);
        git_init_lfs_lockable_->Enable(git_init_lfs_->GetValue());
        s->Add(git_init_lfs_lockable_, 0, wxLEFT | wxBOTTOM, 18);

        git_init_lockable_scenes_ = new wxCheckBox(
            init_panel_, wxID_ANY,
            "Mark Mercury scenes & prefabs (.mmap, .mprefab, .manim) lockable");
        git_init_lockable_scenes_->SetValue(false);
        git_init_lockable_scenes_->Enable(git_init_lfs_->GetValue());
        s->Add(git_init_lockable_scenes_, 0, wxLEFT | wxBOTTOM, 18);

        git_init_lfs_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
          const bool en = git_init_lfs_->GetValue();
          git_init_lfs_lockable_->Enable(en);
          git_init_lockable_scenes_->Enable(en);
        });

        git_init_initial_commit_ =
            new wxCheckBox(init_panel_, wxID_ANY, "Create initial commit");
        git_init_initial_commit_->SetValue(false);
        s->Add(git_init_initial_commit_, 0, wxBOTTOM, 8);

        init_err_ = new wxStaticText(init_panel_, wxID_ANY, wxEmptyString);
        init_err_->SetFont(init_err_->GetFont().Bold());
        s->Add(init_err_, 0, wxBOTTOM, 8);

        auto* btn_row = new wxBoxSizer(wxHORIZONTAL);
        auto* init_btn =
            new wxButton(init_panel_, wxID_ANY, "Initialize Git Repository");
        init_btn->SetName("vcs_git_init_btn");
        init_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
          if (VcsBackend* b = vcs_.Active()) {
            GitInitOptions opts;
            opts.default_branch = git_init_branch_->GetValue().ToStdString();
            opts.remote_name = git_init_remote_name_->GetValue().ToStdString();
            opts.remote_url = git_init_remote_url_->GetValue().ToStdString();
            opts.create_gitignore = git_init_gitignore_->GetValue();
            opts.setup_lfs = git_init_lfs_->GetValue();
            opts.lfs_lockable = git_init_lfs_lockable_->GetValue();
            opts.lockable_scenes = git_init_lockable_scenes_->GetValue();
            opts.initial_commit = git_init_initial_commit_->GetValue();
            b->InitializeGit(opts);
          }
        });
        auto* opt_btn = new wxButton(init_panel_, wxID_ANY, "Options...");
        opt_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
          if (VcsBackend* b = vcs_.Active()) {
            ShowGitOptionsModal(this, scene_, *b);
          }
        });
        btn_row->Add(init_btn, 0, wxRIGHT, 8);
        btn_row->Add(opt_btn, 0);
        s->Add(btn_row, 0);
      }
    } else {
      // Lore initialization form
      auto* desc = new wxStaticText(
          init_panel_, wxID_ANY,
          "No .lore repository was found in this project folder.");
      desc->SetForegroundColour(
          wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
      s->Add(desc, 0, wxBOTTOM, 12);

      auto* srv_lbl = new wxStaticText(init_panel_, wxID_ANY, "Server URL");
      s->Add(srv_lbl, 0, wxBOTTOM, 3);
      lore_init_server_ =
          new wxTextCtrl(init_panel_, wxID_ANY,
                         wxString::FromUTF8(active->Settings().lore_server));
      s->Add(lore_init_server_, 0, wxEXPAND | wxBOTTOM, 8);

      auto* name_lbl =
          new wxStaticText(init_panel_, wxID_ANY, "Repository Name");
      s->Add(name_lbl, 0, wxBOTTOM, 3);
      std::string def_name =
          active->GetProject()
              ? active->GetProject()->GetRoot().filename().string()
              : "project";
      lore_init_repo_ =
          new wxTextCtrl(init_panel_, wxID_ANY, wxString::FromUTF8(def_name));
      s->Add(lore_init_repo_, 0, wxEXPAND | wxBOTTOM, 10);

      init_err_ = new wxStaticText(init_panel_, wxID_ANY, wxEmptyString);
      init_err_->SetFont(init_err_->GetFont().Bold());
      s->Add(init_err_, 0, wxBOTTOM, 8);

      auto* btn_row = new wxBoxSizer(wxHORIZONTAL);
      auto* create_btn =
          new wxButton(init_panel_, wxID_ANY, "Create Lore Repository");
      create_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (VcsBackend* b = vcs_.Active()) {
          b->InitializeLore({lore_init_server_->GetValue().ToStdString(),
                             lore_init_repo_->GetValue().ToStdString()});
        }
      });
      auto* opt_btn = new wxButton(init_panel_, wxID_ANY, "Options...");
      opt_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (VcsBackend* b = vcs_.Active()) {
          ShowLoreOptionsModal(this, *b);
        }
      });
      btn_row->Add(create_btn, 0, wxRIGHT, 8);
      btn_row->Add(opt_btn, 0);
      s->Add(btn_row, 0);
    }

    auto* wrap = new wxBoxSizer(wxVERTICAL);
    wrap->Add(s, 0, wxEXPAND | wxALL, 14);
    init_panel_->SetSizer(wrap);
    root_sizer_->Add(init_panel_, 1, wxEXPAND);
    PopulateUi();
    Layout();
    Thaw();
    return;
  }

  // ------------------------------------------------ Untrusted Repo Gate ---
  if (!last_trusted_) {
    auto* gate_panel = new wxPanel(this, wxID_ANY);
    gate_panel->SetName("vcs_untrusted_panel");
    auto* s = new wxBoxSizer(wxVERTICAL);

    auto* hdr_row = new wxBoxSizer(wxHORIZONTAL);
    auto* h = new wxStaticText(
        gate_panel, wxID_ANY,
        wxString::Format("Trust Project to Enable %s Version Control",
                         wxString::FromUTF8(active->DisplayName())));
    h->SetFont(HeaderFont(1));
    hdr_row->Add(h, 1, wxALIGN_CENTER_VERTICAL);

    auto* backend_lbl = new wxStaticText(gate_panel, wxID_ANY, "Backend:");
    hdr_row->Add(backend_lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    auto* gate_choice = new wxChoice(gate_panel, wxID_ANY);
    gate_choice->SetName("vcs_backend_choice");
    PopulateBackendChoice(gate_choice);
    BindBackendChoice(gate_choice);
    hdr_row->Add(gate_choice, 0, wxALIGN_CENTER_VERTICAL);
    s->Add(hdr_row, 0, wxEXPAND | wxBOTTOM, 10);

    auto* desc = new wxStaticText(
        gate_panel, wxID_ANY,
        "This project contains a Version Control repository, but the project "
        "is not trusted yet. Repository configuration, filters, and remote "
        "helpers are not run automatically for untrusted projects.\n\n"
        "Trust this project to inspect status, diffs, history, and locks.");
    desc->Wrap(420);
    desc->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    s->Add(desc, 0, wxBOTTOM, 12);

    auto* trust_btn = new wxButton(gate_panel, wxID_ANY,
                                   "Trust Project & Enable Version Control");
    trust_btn->SetName("vcs_trust_project_btn");
    trust_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      vcs_.TrustProjectAndRefresh();
      SyncFromController();
    });
    s->Add(trust_btn, 0);

    auto* wrap = new wxBoxSizer(wxVERTICAL);
    wrap->Add(s, 0, wxEXPAND | wxALL, 14);
    gate_panel->SetSizer(wrap);
    root_sizer_->Add(gate_panel, 1, wxEXPAND);
    Layout();
    Thaw();
    return;
  }

  // ------------------------------------------------------- Full Repo UI ---
  const VcsCapabilities caps = active->Capabilities();

  repo_panel_ = new wxPanel(this, wxID_ANY);
  repo_panel_->SetName("vcs_repo_panel");
  auto* rs = new wxBoxSizer(wxVERTICAL);

  // Header toolbar
  auto* bar = new wxPanel(repo_panel_, wxID_ANY);
  auto* bs = new wxBoxSizer(wxHORIZONTAL);

  repo_backend_choice_ = new wxChoice(bar, wxID_ANY);
  repo_backend_choice_->SetName("vcs_backend_choice");
  repo_backend_choice_->SetMinSize(wxSize(72, -1));
  PopulateBackendChoice(repo_backend_choice_);
  BindBackendChoice(repo_backend_choice_);
  bs->Add(repo_backend_choice_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);

  auto* br_lbl = new wxStaticText(bar, wxID_ANY, "Branch:");
  bs->Add(br_lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  branch_choice_ = new wxChoice(bar, wxID_ANY);
  branch_choice_->SetName("vcs_branch_choice");
  branch_choice_->SetMinSize(wxSize(130, -1));
  bs->Add(branch_choice_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);

  sync_lbl_ = new wxStaticText(bar, wxID_ANY, wxEmptyString);
  bs->Add(sync_lbl_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);

  busy_lbl_ = new wxStaticText(bar, wxID_ANY, wxEmptyString);
  busy_lbl_->SetFont(busy_lbl_->GetFont().Bold());
  bs->Add(busy_lbl_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  cancel_btn_ = new wxButton(bar, wxID_ANY, "Cancel", wxDefaultPosition,
                             wxDefaultSize, wxBU_EXACTFIT);
  cancel_btn_->Hide();
  bs->Add(cancel_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

  if (caps.fetch) {
    fetch_btn_ = new wxButton(bar, wxID_ANY, "Fetch");
    ApplyButtonIconAndPadding(fetch_btn_, EditorIcon::kFetch);
    bs->Add(fetch_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  }
  if (caps.pull) {
    pull_btn_ = new wxButton(bar, wxID_ANY, "Pull");
    ApplyButtonIconAndPadding(pull_btn_, EditorIcon::kPull);
    bs->Add(pull_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  }
  if (caps.sync) {
    sync_btn_ = new wxButton(bar, wxID_ANY, "Sync");
    ApplyButtonIconAndPadding(sync_btn_, EditorIcon::kSync);
    bs->Add(sync_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  }

  push_btn_ = new wxButton(bar, wxID_ANY, "Push");
  ApplyButtonIconAndPadding(push_btn_, EditorIcon::kPush);
  bs->Add(push_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  auto* refresh_btn = new wxButton(bar, wxID_ANY, "Refresh");
  ApplyButtonIconAndPadding(refresh_btn, EditorIcon::kRefresh);
  bs->Add(refresh_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  if (caps.multi_remote) {
    remotes_btn_ = new wxButton(bar, wxID_ANY, "Remotes");
    ApplyButtonIconAndPadding(remotes_btn_, EditorIcon::kRemote);
    bs->Add(remotes_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  }

  auto* opt_btn = new wxButton(bar, wxID_ANY, "Options");
  ApplyButtonIconAndPadding(opt_btn, EditorIcon::kOptions);
  bs->Add(opt_btn, 0, wxALIGN_CENTER_VERTICAL);

  auto* bwrap = new wxBoxSizer(wxVERTICAL);
  bwrap->Add(bs, 0, wxEXPAND | wxALL, 5);
  bar->SetSizer(bwrap);
  rs->Add(bar, 0, wxEXPAND);

  // Error banner
  err_banner_ = new wxPanel(repo_panel_, wxID_ANY, wxDefaultPosition,
                            wxDefaultSize, wxBORDER_SIMPLE);
  auto* es = new wxBoxSizer(wxHORIZONTAL);
  err_text_ = new wxStaticText(err_banner_, wxID_ANY, wxEmptyString);
  err_text_->SetFont(err_text_->GetFont().Bold());
  auto* dismiss_btn =
      new wxButton(err_banner_, wxID_ANY, "x", wxDefaultPosition,
                   wxSize(22, 20), wxBU_EXACTFIT);
  es->Add(err_text_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  es->Add(dismiss_btn, 0, wxALIGN_CENTER_VERTICAL);
  auto* ewrap = new wxBoxSizer(wxVERTICAL);
  ewrap->Add(es, 0, wxEXPAND | wxALL, 5);
  err_banner_->SetSizer(ewrap);
  err_banner_->Hide();
  rs->Add(err_banner_, 0, wxEXPAND);

  // Operation banner (Merge / Rebase / Cherry-Pick / Revert in progress)
  if (caps.conflicts) {
    op_banner_ = new wxPanel(repo_panel_, wxID_ANY, wxDefaultPosition,
                             wxDefaultSize, wxBORDER_SIMPLE);
    auto* os = new wxBoxSizer(wxHORIZONTAL);
    op_text_ = new wxStaticText(op_banner_, wxID_ANY, wxEmptyString);
    op_text_->SetFont(op_text_->GetFont().Bold());
    auto* cont_btn = new wxButton(op_banner_, wxID_ANY, "Continue");
    auto* abort_btn = new wxButton(op_banner_, wxID_ANY, "Abort");
    os->Add(op_text_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    os->Add(cont_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    os->Add(abort_btn, 0, wxALIGN_CENTER_VERTICAL);
    auto* owrap = new wxBoxSizer(wxVERTICAL);
    owrap->Add(os, 0, wxEXPAND | wxALL, 5);
    op_banner_->SetSizer(owrap);
    op_banner_->Hide();
    rs->Add(op_banner_, 0, wxEXPAND);

    cont_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) b->ContinueOperation();
    });
    abort_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (!ConfirmDestructive("Abort Operation",
                              "Abort the in-progress Git operation and restore "
                              "the pre-operation state?")) {
        return;
      }
      if (VcsBackend* b = vcs_.Active()) b->AbortOperation();
    });
  }

  // Notebook
  notebook_ = new wxNotebook(repo_panel_, wxID_ANY);
  notebook_->SetName("vcs_notebook");

  // --- Tab: Changes ---
  auto* changes_tab = new wxPanel(notebook_, wxID_ANY);
  auto* cs = new wxBoxSizer(wxVERTICAL);

  auto* split = new wxSplitterWindow(changes_tab, wxID_ANY, wxDefaultPosition,
                                     wxDefaultSize, wxSP_LIVE_UPDATE);
  split->SetMinimumPaneSize(120);

  auto* left_pane = new wxPanel(split, wxID_ANY);
  auto* ls = new wxBoxSizer(wxVERTICAL);

  if (caps.conflicts) {
    conflicts_panel_ = new wxPanel(left_pane, wxID_ANY);
    auto* cfs = new wxBoxSizer(wxVERTICAL);
    conflicts_lbl_ =
        new wxStaticText(conflicts_panel_, wxID_ANY, "Merge Conflicts");
    conflicts_lbl_->SetFont(conflicts_lbl_->GetFont().Bold());
    cfs->Add(conflicts_lbl_, 0, wxALL, 4);
    conflicts_list_ = new wxListCtrl(
        conflicts_panel_, wxID_ANY, wxDefaultPosition, wxSize(-1, 80),
        wxLC_REPORT | wxLC_NO_HEADER | wxLC_SINGLE_SEL | wxBORDER_NONE);
    conflicts_list_->InsertColumn(0, "File", wxLIST_FORMAT_LEFT, 260);
    cfs->Add(conflicts_list_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    conflicts_panel_->SetSizer(cfs);
    conflicts_panel_->Hide();
    ls->Add(conflicts_panel_, 1, wxEXPAND);
  }

  auto* st_hdr = new wxBoxSizer(wxHORIZONTAL);
  auto* st_lbl = new wxStaticText(left_pane, wxID_ANY, "Staged Changes");
  auto* unstage_btn = new wxButton(left_pane, wxID_ANY, "Unstage");
  ApplyButtonPadding(unstage_btn, 6);
  st_hdr->Add(st_lbl, 1, wxALIGN_CENTER_VERTICAL);
  st_hdr->Add(unstage_btn, 0);
  wxButton* unstage_all_btn = nullptr;
  if (active->Id() == "git") {
    unstage_all_btn = new wxButton(left_pane, wxID_ANY, "All");
    ApplyButtonPadding(unstage_all_btn, 6);
    st_hdr->Add(unstage_all_btn, 0, wxLEFT, 4);
  }
  ls->Add(st_hdr, 0, wxEXPAND | wxALL, 4);

  staged_list_ = new wxListCtrl(
      left_pane, wxID_ANY, wxDefaultPosition, wxDefaultSize,
      wxLC_REPORT | wxLC_NO_HEADER | wxLC_SINGLE_SEL | wxBORDER_NONE);
  staged_list_->InsertColumn(0, "File", wxLIST_FORMAT_LEFT, 260);
  ls->Add(staged_list_, 1, wxEXPAND | wxLEFT | wxRIGHT, 4);

  auto* un_hdr = new wxBoxSizer(wxHORIZONTAL);
  auto* un_lbl = new wxStaticText(left_pane, wxID_ANY, "Unstaged Changes");
  auto* stage_all_btn = new wxButton(left_pane, wxID_ANY, "Stage All");
  ApplyButtonPadding(stage_all_btn, 6);
  un_hdr->Add(un_lbl, 1, wxALIGN_CENTER_VERTICAL);
  un_hdr->Add(stage_all_btn, 0);
  wxButton* quick_stash_btn = nullptr;
  if (caps.stashes) {
    quick_stash_btn = new wxButton(left_pane, wxID_ANY, "Stash...");
    ApplyButtonPadding(quick_stash_btn, 6);
    un_hdr->Add(quick_stash_btn, 0, wxLEFT, 4);
  }
  ls->Add(un_hdr, 0, wxEXPAND | wxALL, 4);

  unstaged_list_ = new wxListCtrl(
      left_pane, wxID_ANY, wxDefaultPosition, wxDefaultSize,
      wxLC_REPORT | wxLC_NO_HEADER | wxLC_SINGLE_SEL | wxBORDER_NONE);
  unstaged_list_->InsertColumn(0, "File", wxLIST_FORMAT_LEFT, 260);
  ls->Add(unstaged_list_, 2, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
  left_pane->SetSizer(ls);

  auto* right_pane = new wxPanel(split, wxID_ANY);
  auto* rhs = new wxBoxSizer(wxVERTICAL);

  diff_view_ = new wxTextCtrl(
      right_pane, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
      wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2 | wxHSCROLL | wxBORDER_NONE);
  diff_view_->SetFont(MonospaceFont());
  rhs->Add(diff_view_, 1, wxEXPAND | wxALL, 4);

  commit_msg_ =
      new wxTextCtrl(right_pane, wxID_ANY, wxEmptyString, wxDefaultPosition,
                     wxSize(-1, 56), wxTE_MULTILINE);
  commit_msg_->SetName("vcs_commit_msg");
  commit_msg_->SetHint("Commit message...");
  rhs->Add(commit_msg_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

  if (caps.inline_amend) {
    amend_cb_ = new wxCheckBox(right_pane, wxID_ANY, "Amend previous commit");
    rhs->Add(amend_cb_, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);
    amend_cb_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
      if (amend_cb_->GetValue() &&
          VcsTrim(commit_msg_->GetValue().ToStdString()).empty()) {
        if (VcsBackend* b = vcs_.Active()) {
          commit_msg_->SetValue(wxString::FromUTF8(b->ReadLastCommitMessage()));
        }
      }
      PopulateUi();
    });
  }

  auto* cbtns = new wxBoxSizer(wxHORIZONTAL);
  commit_btn_ = new wxButton(right_pane, wxID_ANY, "Commit");
  commit_btn_->SetName("vcs_commit_btn");
  ApplyButtonIconAndPadding(commit_btn_, EditorIcon::kCommit);
  commit_push_btn_ = new wxButton(right_pane, wxID_ANY, "Commit & Push");
  ApplyButtonIconAndPadding(commit_push_btn_, EditorIcon::kPush);
  cbtns->Add(commit_btn_, 1, wxRIGHT, 6);
  cbtns->Add(commit_push_btn_, 1);
  rhs->Add(cbtns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
  right_pane->SetSizer(rhs);

  split->SplitVertically(left_pane, right_pane, 270);
  cs->Add(split, 1, wxEXPAND);
  changes_tab->SetSizer(cs);
  changes_tab_idx_ = static_cast<int>(notebook_->GetPageCount());
  notebook_->AddPage(changes_tab, "Changes");

  // --- Tab: History ---
  auto* hist_tab = new wxPanel(notebook_, wxID_ANY);
  auto* hsplit = new wxSplitterWindow(hist_tab, wxID_ANY, wxDefaultPosition,
                                      wxDefaultSize, wxSP_LIVE_UPDATE);
  hsplit->SetMinimumPaneSize(110);

  auto* htop = new wxPanel(hsplit, wxID_ANY);
  auto* hts = new wxBoxSizer(wxVERTICAL);

  if (caps.history_all_branches) {
    auto* hfilter_row = new wxBoxSizer(wxHORIZONTAL);
    history_all_branches_cb_ = new wxCheckBox(htop, wxID_ANY, "All Branches");
    history_all_branches_cb_->SetValue(active->ShowAllBranches());
    history_filter_ = new wxTextCtrl(htop, wxID_ANY);
    history_filter_->SetHint("Filter commits by message, author, hash, ref...");
    hfilter_row->Add(history_all_branches_cb_, 0,
                     wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    hfilter_row->Add(history_filter_, 1, wxEXPAND);
    hts->Add(hfilter_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 4);

    history_all_branches_cb_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) {
        b->SetShowAllBranches(history_all_branches_cb_->GetValue());
      }
    });
    history_filter_->Bind(
        wxEVT_TEXT, [this](wxCommandEvent&) { RefreshHistoryListOnly(); });
  }

  history_list_ =
      new wxListCtrl(htop, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                     wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
  history_list_->InsertColumn(0, caps.history_ops ? "Hash" : "Rev",
                              wxLIST_FORMAT_LEFT, 70);
  history_list_->InsertColumn(1, "Author", wxLIST_FORMAT_LEFT, 115);
  history_list_->InsertColumn(2, "Date", wxLIST_FORMAT_LEFT, 95);
  if (caps.history_ops) {
    history_list_->InsertColumn(3, "Refs", wxLIST_FORMAT_LEFT, 130);
    history_list_->InsertColumn(4, "Message", wxLIST_FORMAT_LEFT, 320);
  } else {
    history_list_->InsertColumn(3, "Message", wxLIST_FORMAT_LEFT, 320);
  }
  hts->Add(history_list_, 1, wxEXPAND | wxALL, 4);

  auto* hactions = new wxBoxSizer(wxHORIZONTAL);
  if (caps.sync_to_revision) {
    auto* sync_rev_btn = new wxButton(htop, wxID_ANY, "Sync to Selected Rev");
    ApplyButtonIconAndPadding(sync_rev_btn, EditorIcon::kSync);
    hactions->Add(sync_rev_btn, 0);
    sync_rev_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      const long idx = history_list_->GetNextItem(-1, wxLIST_NEXT_ALL,
                                                  wxLIST_STATE_SELECTED);
      if (idx >= 0 && idx < static_cast<long>(visible_history_.size())) {
        if (VcsBackend* b = vcs_.Active()) {
          b->Sync(std::to_string(visible_history_[idx].number));
        }
      }
    });
  }
  if (caps.history_ops) {
    auto add_hbtn = [&](const char* label,
                        std::function<void(const VcsRevision&)> fn) {
      auto* btn = new wxButton(htop, wxID_ANY, label);
      ApplyButtonPadding(btn, 6);
      btn->Bind(wxEVT_BUTTON, [this, fn](wxCommandEvent&) {
        const long idx = history_list_->GetNextItem(-1, wxLIST_NEXT_ALL,
                                                    wxLIST_STATE_SELECTED);
        if (idx >= 0 && idx < static_cast<long>(visible_history_.size())) {
          fn(visible_history_[idx]);
        }
      });
      hactions->Add(btn, 0, wxRIGHT, 4);
    };
    add_hbtn("Branch Here...", [this](const VcsRevision& rev) {
      if (auto name = PromptTextDialog(
              this, "Create Branch",
              "New branch name at " + wxString::FromUTF8(rev.short_id))) {
        if (VcsBackend* b = vcs_.Active()) b->CreateBranch(*name, rev.id);
      }
    });
    add_hbtn("Tag...", [this](const VcsRevision& rev) {
      if (auto name = PromptTextDialog(
              this, "Create Tag",
              "Tag name for " + wxString::FromUTF8(rev.short_id))) {
        if (VcsBackend* b = vcs_.Active()) b->CreateTag(*name, rev.id);
      }
    });
    add_hbtn("Cherry-Pick", [this](const VcsRevision& rev) {
      if (VcsBackend* b = vcs_.Active()) b->CherryPick(rev.id);
    });
    add_hbtn("Revert", [this](const VcsRevision& rev) {
      if (VcsBackend* b = vcs_.Active()) b->RevertCommit(rev.id);
    });
    add_hbtn("Reset...", [this](const VcsRevision& rev) {
      if (!ConfirmIfDirty("Reset")) return;
      if (auto mode = ShowResetModeModal(this, rev.short_id)) {
        if (VcsBackend* b = vcs_.Active()) b->ResetToCommit(rev.id, *mode);
      }
    });
    add_hbtn("Checkout", [this](const VcsRevision& rev) {
      if (!ConfirmIfDirty("Checkout Commit")) return;
      if (VcsBackend* b = vcs_.Active()) b->CheckoutCommit(rev.id);
    });
  }
  hts->Add(hactions, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);

  if (caps.history_amend_msg) {
    amend_bar_ = new wxPanel(htop, wxID_ANY);
    auto* as = new wxBoxSizer(wxHORIZONTAL);
    amend_msg_ = new wxTextCtrl(amend_bar_, wxID_ANY);
    amend_msg_->SetHint("New message for latest unpushed commit...");
    auto* amend_btn = new wxButton(amend_bar_, wxID_ANY, "Amend");
    as->Add(amend_msg_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    as->Add(amend_btn, 0, wxALIGN_CENTER_VERTICAL);
    amend_bar_->SetSizer(as);
    amend_bar_->Hide();
    hts->Add(amend_bar_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    amend_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      const std::string m = VcsTrim(amend_msg_->GetValue().ToStdString());
      if (!m.empty()) {
        if (VcsBackend* b = vcs_.Active()) b->AmendMessage(m);
      }
    });
  }
  htop->SetSizer(hts);

  rev_diff_view_ = new wxTextCtrl(
      hsplit, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
      wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2 | wxHSCROLL | wxBORDER_NONE);
  rev_diff_view_->SetFont(MonospaceFont());

  hsplit->SplitHorizontally(htop, rev_diff_view_, 190);
  auto* hist_wrap = new wxBoxSizer(wxVERTICAL);
  hist_wrap->Add(hsplit, 1, wxEXPAND);
  hist_tab->SetSizer(hist_wrap);
  history_tab_idx_ = static_cast<int>(notebook_->GetPageCount());
  notebook_->AddPage(hist_tab, "History");

  // --- Tab: Branches & Tags (Git) ---
  if (caps.branches_tab) {
    auto* br_tab = new wxPanel(notebook_, wxID_ANY);
    auto* bsplit = new wxSplitterWindow(br_tab, wxID_ANY, wxDefaultPosition,
                                        wxDefaultSize, wxSP_LIVE_UPDATE);
    bsplit->SetMinimumPaneSize(90);

    auto* btop = new wxPanel(bsplit, wxID_ANY);
    auto* bts = new wxBoxSizer(wxVERTICAL);
    auto* bbar = new wxBoxSizer(wxHORIZONTAL);
    auto* b_new = new wxButton(btop, wxID_ANY, "New...");
    auto* b_switch = new wxButton(btop, wxID_ANY, "Switch");
    auto* b_merge = new wxButton(btop, wxID_ANY, "Merge");
    auto* b_rebase = new wxButton(btop, wxID_ANY, "Rebase");
    auto* b_rename = new wxButton(btop, wxID_ANY, "Rename...");
    auto* b_del = new wxButton(btop, wxID_ANY, "Delete");
    for (auto* btn : {b_new, b_switch, b_merge, b_rebase, b_rename, b_del}) {
      ApplyButtonPadding(btn, 6);
      bbar->Add(btn, 0, wxRIGHT, 4);
    }
    bts->Add(bbar, 0, wxEXPAND | wxALL, 4);

    branches_list_ =
        new wxListCtrl(btop, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                       wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
    branches_list_->InsertColumn(0, "Branch", wxLIST_FORMAT_LEFT, 180);
    branches_list_->InsertColumn(1, "Scope", wxLIST_FORMAT_LEFT, 70);
    branches_list_->InsertColumn(2, "Upstream", wxLIST_FORMAT_LEFT, 150);
    branches_list_->InsertColumn(3, "Status", wxLIST_FORMAT_LEFT, 120);
    branches_list_->InsertColumn(4, "Commit", wxLIST_FORMAT_LEFT, 80);
    bts->Add(branches_list_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    btop->SetSizer(bts);

    auto* bbot = new wxPanel(bsplit, wxID_ANY);
    auto* bbs = new wxBoxSizer(wxVERTICAL);
    auto* tbar = new wxBoxSizer(wxHORIZONTAL);
    auto* t_lbl = new wxStaticText(bbot, wxID_ANY, "Tags");
    auto* t_new = new wxButton(bbot, wxID_ANY, "New Tag...");
    auto* t_del = new wxButton(bbot, wxID_ANY, "Delete Tag");
    auto* t_push = new wxButton(bbot, wxID_ANY, "Push Tags");
    tbar->Add(t_lbl, 1, wxALIGN_CENTER_VERTICAL);
    for (auto* btn : {t_new, t_del, t_push}) {
      ApplyButtonPadding(btn, 6);
      tbar->Add(btn, 0, wxLEFT, 4);
    }
    bbs->Add(tbar, 0, wxEXPAND | wxALL, 4);

    tags_list_ =
        new wxListCtrl(bbot, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                       wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
    tags_list_->InsertColumn(0, "Tag", wxLIST_FORMAT_LEFT, 130);
    tags_list_->InsertColumn(1, "Commit", wxLIST_FORMAT_LEFT, 80);
    tags_list_->InsertColumn(2, "Date", wxLIST_FORMAT_LEFT, 95);
    tags_list_->InsertColumn(3, "Message", wxLIST_FORMAT_LEFT, 280);
    bbs->Add(tags_list_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    bbot->SetSizer(bbs);

    bsplit->SplitHorizontally(btop, bbot, 150);
    auto* bwrap_tab = new wxBoxSizer(wxVERTICAL);
    bwrap_tab->Add(bsplit, 1, wxEXPAND);
    br_tab->SetSizer(bwrap_tab);
    branches_tab_idx_ = static_cast<int>(notebook_->GetPageCount());
    notebook_->AddPage(br_tab, "Branches");

    auto selected_branch = [this]() -> const VcsBranch* {
      const long idx = branches_list_->GetNextItem(-1, wxLIST_NEXT_ALL,
                                                   wxLIST_STATE_SELECTED);
      if (idx < 0 || idx >= static_cast<long>(branch_rows_.size()))
        return nullptr;
      return &branch_rows_[idx];
    };
    b_new->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (auto name = PromptTextDialog(this, "Create Branch", "Branch name")) {
        if (VcsBackend* b = vcs_.Active()) b->CreateBranch(*name);
      }
    });
    b_switch->Bind(wxEVT_BUTTON, [this, selected_branch](wxCommandEvent&) {
      if (const auto* br = selected_branch()) {
        if (!ConfirmIfDirty("Switch Branch")) return;
        if (VcsBackend* b = vcs_.Active()) {
          b->SwitchBranch(br->name, br->is_remote);
        }
      }
    });
    branches_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
      if (populating_ui_) return;
      const long idx = e.GetIndex();
      if (idx >= 0 && idx < static_cast<long>(branch_rows_.size())) {
        selected_branch_key_ = BranchSelectionKey(branch_rows_[idx]);
      }
    });
    branches_list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) {
      const long idx = e.GetIndex();
      if (idx < 0 || idx >= static_cast<long>(branch_rows_.size())) return;
      if (!ConfirmIfDirty("Switch Branch")) return;
      if (VcsBackend* b = vcs_.Active()) {
        b->SwitchBranch(branch_rows_[idx].name, branch_rows_[idx].is_remote);
      }
    });
    b_merge->Bind(wxEVT_BUTTON, [this, selected_branch](wxCommandEvent&) {
      if (const auto* br = selected_branch()) {
        if (!ConfirmIfDirty("Merge Branch")) return;
        if (VcsBackend* b = vcs_.Active()) b->MergeBranch(br->name);
      }
    });
    b_rebase->Bind(wxEVT_BUTTON, [this, selected_branch](wxCommandEvent&) {
      if (const auto* br = selected_branch()) {
        if (!ConfirmIfDirty("Rebase Branch")) return;
        if (VcsBackend* b = vcs_.Active()) b->RebaseBranch(br->name);
      }
    });
    b_rename->Bind(wxEVT_BUTTON, [this, selected_branch](wxCommandEvent&) {
      if (const auto* br = selected_branch(); br && !br->is_remote) {
        if (auto nn =
                PromptTextDialog(this, "Rename Branch", "New branch name",
                                 wxString::FromUTF8(br->name), "Rename")) {
          if (VcsBackend* b = vcs_.Active()) b->RenameBranch(br->name, *nn);
        }
      }
    });
    b_del->Bind(wxEVT_BUTTON, [this, selected_branch](wxCommandEvent&) {
      if (const auto* br = selected_branch();
          br && !br->is_remote && !br->is_current) {
        const int res = wxMessageBox(
            wxString::Format("Delete local branch '%s'?\n\nChoose Yes for safe "
                             "delete (-d) or Cancel.",
                             wxString::FromUTF8(br->name)),
            "Delete Branch", wxYES_NO | wxICON_WARNING, this);
        if (res == wxYES) {
          if (VcsBackend* b = vcs_.Active()) b->DeleteBranch(br->name, false);
        }
      }
    });

    tags_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
      if (populating_ui_) return;
      const long idx = e.GetIndex();
      if (idx >= 0 && idx < static_cast<long>(tag_rows_.size())) {
        selected_tag_name_ = tag_rows_[idx].name;
      }
    });
    t_new->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (auto name =
              PromptTextDialog(this, "Create Tag", "Tag name at HEAD")) {
        if (VcsBackend* b = vcs_.Active()) b->CreateTag(*name, "HEAD");
      }
    });
    t_del->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      const long idx =
          tags_list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
      if (idx >= 0 && idx < static_cast<long>(tag_rows_.size())) {
        if (ConfirmDestructive(
                "Delete Tag",
                wxString::Format("Delete local tag '%s'?",
                                 wxString::FromUTF8(tag_rows_[idx].name)))) {
          if (VcsBackend* b = vcs_.Active()) b->DeleteTag(tag_rows_[idx].name);
        }
      }
    });
    t_push->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) b->PushTags();
    });
  }

  // --- Tab: Stashes (Git) ---
  if (caps.stashes) {
    auto* stash_tab = new wxPanel(notebook_, wxID_ANY);
    auto* ss = new wxBoxSizer(wxVERTICAL);

    auto* sbar = new wxBoxSizer(wxHORIZONTAL);
    stash_msg_ctrl_ = new wxTextCtrl(stash_tab, wxID_ANY);
    stash_msg_ctrl_->SetHint("Optional stash message...");
    stash_untracked_cb_ =
        new wxCheckBox(stash_tab, wxID_ANY, "Include Untracked");
    stash_untracked_cb_->SetValue(true);
    auto* stash_btn = new wxButton(stash_tab, wxID_ANY, "Stash");
    ApplyButtonIconAndPadding(stash_btn, EditorIcon::kStash);
    sbar->Add(stash_msg_ctrl_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    sbar->Add(stash_untracked_cb_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    sbar->Add(stash_btn, 0, wxALIGN_CENTER_VERTICAL);
    ss->Add(sbar, 0, wxEXPAND | wxALL, 6);

    auto* ssplit = new wxSplitterWindow(stash_tab, wxID_ANY, wxDefaultPosition,
                                        wxDefaultSize, wxSP_LIVE_UPDATE);
    ssplit->SetMinimumPaneSize(90);

    auto* stop = new wxPanel(ssplit, wxID_ANY);
    auto* sts = new wxBoxSizer(wxVERTICAL);
    stashes_list_ =
        new wxListCtrl(stop, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                       wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
    stashes_list_->InsertColumn(0, "Ref", wxLIST_FORMAT_LEFT, 95);
    stashes_list_->InsertColumn(1, "Date", wxLIST_FORMAT_LEFT, 95);
    stashes_list_->InsertColumn(2, "Message", wxLIST_FORMAT_LEFT, 360);
    sts->Add(stashes_list_, 1, wxEXPAND | wxLEFT | wxRIGHT, 4);

    auto* sact = new wxBoxSizer(wxHORIZONTAL);
    auto* apply_btn = new wxButton(stop, wxID_ANY, "Apply");
    auto* pop_btn = new wxButton(stop, wxID_ANY, "Pop");
    auto* drop_btn = new wxButton(stop, wxID_ANY, "Drop");
    for (auto* btn : {apply_btn, pop_btn, drop_btn}) {
      ApplyButtonPadding(btn, 6);
      sact->Add(btn, 0, wxRIGHT, 4);
    }
    sts->Add(sact, 0, wxALL, 4);
    stop->SetSizer(sts);

    stash_diff_view_ = new wxTextCtrl(
        ssplit, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
        wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2 | wxHSCROLL |
            wxBORDER_NONE);
    stash_diff_view_->SetFont(MonospaceFont());

    ssplit->SplitHorizontally(stop, stash_diff_view_, 140);
    ss->Add(ssplit, 1, wxEXPAND);
    stash_tab->SetSizer(ss);
    stashes_tab_idx_ = static_cast<int>(notebook_->GetPageCount());
    notebook_->AddPage(stash_tab, "Stashes (0)");

    stash_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) {
        b->StashPush(stash_msg_ctrl_->GetValue().ToStdString(),
                     stash_untracked_cb_->GetValue());
      }
    });
    auto sel_stash = [this]() -> std::string {
      const long idx = stashes_list_->GetNextItem(-1, wxLIST_NEXT_ALL,
                                                  wxLIST_STATE_SELECTED);
      if (idx < 0 || idx >= static_cast<long>(stash_rows_.size())) return "";
      return stash_rows_[idx].ref;
    };
    stashes_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
      if (populating_ui_) return;
      const long idx = e.GetIndex();
      if (idx >= 0 && idx < static_cast<long>(stash_rows_.size())) {
        selected_stash_ref_ = stash_rows_[idx].ref;
        if (VcsBackend* b = vcs_.Active()) b->ShowStash(stash_rows_[idx].ref);
      }
    });
    apply_btn->Bind(wxEVT_BUTTON, [this, sel_stash](wxCommandEvent&) {
      if (auto ref = sel_stash(); !ref.empty()) {
        if (VcsBackend* b = vcs_.Active()) b->StashApply(ref);
      }
    });
    pop_btn->Bind(wxEVT_BUTTON, [this, sel_stash](wxCommandEvent&) {
      if (auto ref = sel_stash(); !ref.empty()) {
        if (!ConfirmIfDirty("Stash Pop")) return;
        if (VcsBackend* b = vcs_.Active()) b->StashPop(ref);
      }
    });
    drop_btn->Bind(wxEVT_BUTTON, [this, sel_stash](wxCommandEvent&) {
      if (auto ref = sel_stash(); !ref.empty()) {
        if (ConfirmDestructive("Drop Stash",
                               wxString::Format("Permanently drop %s?",
                                                wxString::FromUTF8(ref)))) {
          if (VcsBackend* b = vcs_.Active()) b->StashDrop(ref);
        }
      }
    });
  }

  // --- Tab: Locks / LFS & Locks ---
  if (caps.locks) {
    auto* locks_tab = new wxPanel(notebook_, wxID_ANY);
    auto* lks = new wxBoxSizer(wxVERTICAL);

    wxWindow* locks_parent = locks_tab;
    wxBoxSizer* locks_sizer = lks;
    wxSplitterWindow* lfs_split = nullptr;
    wxPanel* lfs_top = nullptr;
    wxPanel* lfs_bot = nullptr;

    if (caps.lfs) {
      auto* lfs_hdr = new wxBoxSizer(wxHORIZONTAL);
      lfs_status_lbl_ = new wxStaticText(locks_tab, wxID_ANY, wxEmptyString);
      auto* install_btn = new wxButton(locks_tab, wxID_ANY, "Install LFS");
      auto* presets_btn =
          new wxButton(locks_tab, wxID_ANY, "Game Asset Presets");
      auto* lfs_pull_btn = new wxButton(locks_tab, wxID_ANY, "LFS Pull");
      auto* lfs_fetch_btn = new wxButton(locks_tab, wxID_ANY, "LFS Fetch");
      lfs_hdr->Add(lfs_status_lbl_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      for (auto* btn :
           {install_btn, presets_btn, lfs_pull_btn, lfs_fetch_btn}) {
        ApplyButtonPadding(btn, 6);
        lfs_hdr->Add(btn, 0, wxLEFT, 4);
      }
      lks->Add(lfs_hdr, 0, wxEXPAND | wxALL, 6);

      lfs_split = new wxSplitterWindow(locks_tab, wxID_ANY, wxDefaultPosition,
                                       wxDefaultSize, wxSP_LIVE_UPDATE);
      lfs_split->SetMinimumPaneSize(80);
      lfs_top = new wxPanel(lfs_split, wxID_ANY);
      lfs_bot = new wxPanel(lfs_split, wxID_ANY);

      auto* tps = new wxBoxSizer(wxVERTICAL);
      auto* tr_bar = new wxBoxSizer(wxHORIZONTAL);
      lfs_pattern_ctrl_ = new wxTextCtrl(lfs_top, wxID_ANY);
      lfs_pattern_ctrl_->SetHint("*.png, *.fbx, Content/Maps/*.mmap");
      lfs_lockable_cb_ = new wxCheckBox(lfs_top, wxID_ANY, "Lockable");
      lfs_lockable_cb_->SetValue(true);
      auto* track_btn = new wxButton(lfs_top, wxID_ANY, "Track");
      auto* untrack_btn = new wxButton(lfs_top, wxID_ANY, "Untrack");
      tr_bar->Add(lfs_pattern_ctrl_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      tr_bar->Add(lfs_lockable_cb_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      tr_bar->Add(track_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
      tr_bar->Add(untrack_btn, 0, wxALIGN_CENTER_VERTICAL);
      tps->Add(tr_bar, 0, wxEXPAND | wxALL, 4);

      lfs_rules_list_ =
          new wxListCtrl(lfs_top, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                         wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
      lfs_rules_list_->InsertColumn(0, "Pattern (.gitattributes)",
                                    wxLIST_FORMAT_LEFT, 260);
      lfs_rules_list_->InsertColumn(1, "LFS", wxLIST_FORMAT_LEFT, 60);
      lfs_rules_list_->InsertColumn(2, "Lockable", wxLIST_FORMAT_LEFT, 80);
      tps->Add(lfs_rules_list_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
      lfs_top->SetSizer(tps);

      locks_parent = lfs_bot;
      locks_sizer = new wxBoxSizer(wxVERTICAL);
      lfs_bot->SetSizer(locks_sizer);

      install_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (VcsBackend* b = vcs_.Active()) b->InstallLfs();
      });
      presets_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const int ans = wxMessageBox(
            "Add Mercury game asset LFS rules (textures, models, audio, fonts) "
            "to .gitattributes with lockable enabled?\n\n"
            "Click Yes to also mark .mmap/.mprefab/.manim scenes lockable, "
            "No for binary media only, or Cancel.",
            "Apply Mercury LFS Presets", wxYES_NO | wxCANCEL | wxICON_QUESTION,
            this);
        if (ans == wxCANCEL) return;
        if (VcsBackend* b = vcs_.Active()) {
          b->ApplyMercuryLfsPresets(/*lockable_binaries=*/true,
                                    /*lockable_scenes=*/ans == wxYES);
        }
      });
      lfs_pull_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (VcsBackend* b = vcs_.Active()) b->LfsPull();
      });
      lfs_fetch_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (VcsBackend* b = vcs_.Active()) b->LfsFetch();
      });
      track_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const std::string pat = lfs_pattern_ctrl_->GetValue().ToStdString();
        if (!pat.empty()) {
          if (VcsBackend* b = vcs_.Active()) {
            b->LfsTrack(pat, lfs_lockable_cb_->GetValue());
          }
          lfs_pattern_ctrl_->Clear();
        }
      });
      lfs_rules_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
        if (populating_ui_) return;
        const long idx = e.GetIndex();
        if (idx >= 0 && idx < static_cast<long>(lfs_rule_rows_.size())) {
          selected_lfs_pattern_ = lfs_rule_rows_[idx].pattern;
        }
      });
      untrack_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const long idx = lfs_rules_list_->GetNextItem(-1, wxLIST_NEXT_ALL,
                                                      wxLIST_STATE_SELECTED);
        if (idx >= 0 && idx < static_cast<long>(lfs_rule_rows_.size())) {
          if (VcsBackend* b = vcs_.Active()) {
            b->LfsUntrack(lfs_rule_rows_[idx].pattern);
          }
        }
      });
    }

    auto* lbar = new wxBoxSizer(wxHORIZONTAL);
    lock_path_ctrl_ = new wxTextCtrl(locks_parent, wxID_ANY);
    lock_path_ctrl_->SetHint("Content/Maps/main.mmap");
    auto* lock_btn = new wxButton(locks_parent, wxID_ANY, "Lock File");
    ApplyButtonIconAndPadding(lock_btn, EditorIcon::kLock);
    auto* unlock_btn = new wxButton(locks_parent, wxID_ANY, "Release Selected");
    ApplyButtonIconAndPadding(unlock_btn, EditorIcon::kUnlock);
    lbar->Add(lock_path_ctrl_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    lbar->Add(lock_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    lbar->Add(unlock_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    if (caps.force_unlock) {
      auto* force_btn = new wxButton(locks_parent, wxID_ANY, "Force Unlock");
      ApplyButtonPadding(force_btn, 6);
      lbar->Add(force_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
      force_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const long idx = locks_list_->GetNextItem(-1, wxLIST_NEXT_ALL,
                                                  wxLIST_STATE_SELECTED);
        if (idx >= 0 && idx < static_cast<long>(lock_keys_.size())) {
          if (ConfirmDestructive(
                  "Force Unlock",
                  wxString::Format(
                      "Force unlock '%s'? This can break another teammate's "
                      "lock.",
                      wxString::FromUTF8(lock_keys_[idx])))) {
            if (VcsBackend* b = vcs_.Active()) {
              b->LockPaths({lock_keys_[idx]}, false, /*force=*/true);
            }
          }
        }
      });
    }
    if (caps.lfs) {
      auto* ref_locks = new wxButton(locks_parent, wxID_ANY, "Sync Locks");
      ApplyButtonPadding(ref_locks, 6);
      lbar->Add(ref_locks, 0, wxALIGN_CENTER_VERTICAL);
      ref_locks->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (VcsBackend* b = vcs_.Active()) b->RefreshLocks();
      });
    }
    locks_sizer->Add(lbar, 0, wxEXPAND | wxALL, 6);

    locks_list_ =
        new wxListCtrl(locks_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                       wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
    locks_list_->InsertColumn(0, "Path", wxLIST_FORMAT_LEFT, 260);
    locks_list_->InsertColumn(1, "Owner", wxLIST_FORMAT_LEFT, 120);
    locks_list_->InsertColumn(2, caps.lfs ? "Scope" : "Branch",
                              wxLIST_FORMAT_LEFT, 110);
    if (caps.lfs) {
      locks_list_->InsertColumn(3, "Locked At", wxLIST_FORMAT_LEFT, 140);
    }
    locks_sizer->Add(locks_list_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);

    if (lfs_split) {
      lfs_split->SplitHorizontally(lfs_top, lfs_bot, 120);
      lks->Add(lfs_split, 1, wxEXPAND);
    }

    locks_tab->SetSizer(lks);
    locks_tab_idx_ = static_cast<int>(notebook_->GetPageCount());
    notebook_->AddPage(locks_tab, caps.lfs ? "LFS & Locks (0)" : "Locks (0)");

    locks_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
      if (populating_ui_) return;
      const long idx = e.GetIndex();
      if (idx >= 0 && idx < static_cast<long>(lock_keys_.size())) {
        selected_lock_path_ = lock_keys_[idx];
      }
    });
    lock_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      const std::string p = VcsTrim(lock_path_ctrl_->GetValue().ToStdString());
      if (!p.empty()) {
        if (VcsBackend* b = vcs_.Active()) {
          const bool valid =
              b->GetProject() &&
              !VcsResolveProjectFile(b->GetProject()->GetRoot(), p).empty();
          if (valid) {
            b->LockPaths({p}, true, false);
            lock_path_ctrl_->Clear();
          } else {
            wxMessageBox("Lock path must be inside the current project.",
                         "Invalid Lock Path", wxOK | wxICON_WARNING, this);
          }
        }
      }
    });
    unlock_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      const long idx =
          locks_list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
      if (idx >= 0 && idx < static_cast<long>(lock_keys_.size())) {
        if (VcsBackend* b = vcs_.Active()) {
          b->LockPaths({lock_keys_[idx]}, false, false);
        }
      }
    });
  }

  rs->Add(notebook_, 1, wxEXPAND);
  repo_panel_->SetSizer(rs);
  root_sizer_->Add(repo_panel_, 1, wxEXPAND);

  // ------------------------------------------------------- Event Bindings ---
  branch_choice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
    const int idx = branch_choice_->GetSelection();
    if (idx < 0 || idx >= static_cast<int>(branch_dropdown_items_.size()))
      return;
    if (branch_dropdown_is_new_[idx]) {
      if (auto name = PromptTextDialog(this, "Create Branch", "Branch name")) {
        if (VcsBackend* b = vcs_.Active()) b->CreateBranch(*name);
      } else {
        PopulateUi();
      }
      return;
    }
    const VcsBranch chosen = branch_dropdown_items_[idx];
    if (VcsBackend* b = vcs_.Active(); b && chosen.name != b->CurrentBranch()) {
      if (!ConfirmIfDirty("Switch Branch")) {
        PopulateUi();
        return;
      }
      b->SwitchBranch(chosen.name, chosen.is_remote);
    }
  });

  cancel_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (VcsBackend* b = vcs_.Active()) b->CancelCurrent();
  });
  if (fetch_btn_) {
    fetch_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) b->Fetch();
    });
  }
  if (pull_btn_) {
    pull_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (!ConfirmIfDirty("Pull")) return;
      if (VcsBackend* b = vcs_.Active()) {
        b->Pull(scene_.Settings().git_pull_rebase);
      }
    });
  }
  if (sync_btn_) {
    sync_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (!ConfirmIfDirty("Sync")) return;
      if (VcsBackend* b = vcs_.Active()) b->Sync();
    });
  }
  push_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (VcsBackend* b = vcs_.Active()) b->Push();
  });
  refresh_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (VcsBackend* b = vcs_.Active()) {
      b->ClearError();
      b->Refresh(/*include_network=*/true);
    }
  });
  if (remotes_btn_) {
    remotes_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) ShowGitRemotesModal(this, *b);
    });
  }
  opt_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (VcsBackend* b = vcs_.Active()) {
      if (b->Id() == "git") {
        ShowGitOptionsModal(this, scene_, *b);
      } else {
        ShowLoreOptionsModal(this, *b);
      }
    }
  });
  dismiss_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (VcsBackend* b = vcs_.Active()) b->ClearError();
  });

  stage_all_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (VcsBackend* b = vcs_.Active()) b->StageAll();
  });
  if (quick_stash_btn) {
    quick_stash_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (auto msg = PromptTextDialog(
              this, "Stash Changes", "Stash message (optional)", "", "Stash")) {
        if (VcsBackend* b = vcs_.Active()) b->StashPush(*msg, true);
      }
    });
  }
  unstage_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    const long idx =
        staged_list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
    if (idx >= 0 && idx < static_cast<long>(staged_items_.size())) {
      UnstageChange(vcs_.Active(), staged_items_[idx]);
    }
  });
  if (unstage_all_btn) {
    unstage_all_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      if (VcsBackend* b = vcs_.Active()) b->UnstageAll();
    });
  }

  // Conflicts list events
  if (conflicts_list_) {
    conflicts_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
      if (populating_ui_) return;
      const long idx = e.GetIndex();
      if (idx >= 0 && idx < static_cast<long>(conflict_items_.size())) {
        selected_conflict_path_ = conflict_items_[idx].path;
        if (VcsBackend* b = vcs_.Active()) b->ShowDiff(conflict_items_[idx]);
      }
    });
    conflicts_list_->Bind(wxEVT_LIST_ITEM_RIGHT_CLICK, [this](wxListEvent& e) {
      const long idx = e.GetIndex();
      if (idx < 0 || idx >= static_cast<long>(conflict_items_.size())) return;
      const auto ch = conflict_items_[idx];
      wxMenu menu;
      menu.Append(1, "Use Ours (Keep Current Branch)");
      menu.Append(2, "Use Theirs (Take Incoming)");
      menu.Append(3, "Mark as Resolved");
      menu.AppendSeparator();
      menu.Append(4, "Open in External Editor");
      menu.Bind(wxEVT_MENU, [this, ch](wxCommandEvent& evt) {
        VcsBackend* b = vcs_.Active();
        if (!b) return;
        if (evt.GetId() == 1)
          b->ResolveConflictOurs(ch.path);
        else if (evt.GetId() == 2)
          b->ResolveConflictTheirs(ch.path);
        else if (evt.GetId() == 3)
          b->MarkResolved(ch.path);
        else if (evt.GetId() == 4 && b->GetProject()) {
          const fs::path safe =
              VcsResolveProjectFile(b->GetProject()->GetRoot(), ch.path);
          if (!safe.empty()) scene_.OpenInExternalEditor(safe);
        }
      });
      conflicts_list_->PopupMenu(&menu);
    });
  }

  // Staged list events
  staged_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
    if (populating_ui_) return;
    const long idx = e.GetIndex();
    if (idx >= 0 && idx < static_cast<long>(staged_items_.size())) {
      selected_staged_path_ = staged_items_[idx].path;
      if (VcsBackend* b = vcs_.Active()) b->ShowDiff(staged_items_[idx]);
    }
  });
  staged_list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) {
    const long idx = e.GetIndex();
    if (idx >= 0 && idx < static_cast<long>(staged_items_.size())) {
      UnstageChange(vcs_.Active(), staged_items_[idx]);
    }
  });
  staged_list_->Bind(wxEVT_LIST_ITEM_RIGHT_CLICK, [this](wxListEvent& e) {
    const long idx = e.GetIndex();
    if (idx < 0 || idx >= static_cast<long>(staged_items_.size())) return;
    VcsBackend* b = vcs_.Active();
    if (!b) return;
    const auto ch = staged_items_[idx];
    const auto c = b->Capabilities();
    const bool locked = b->Locks().count(ch.path) > 0;
    wxMenu menu;
    menu.Append(1, "Unstage");
    menu.Append(2, "Discard Changes...");
    if (c.locks) menu.Append(3, locked ? "Unlock" : "Lock");
    menu.AppendSeparator();
    menu.Append(4, "Open in External Editor");
    menu.Bind(wxEVT_MENU, [this, ch, locked](wxCommandEvent& evt) {
      VcsBackend* cur = vcs_.Active();
      if (!cur) return;
      if (evt.GetId() == 1) {
        UnstageChange(cur, ch);
      } else if (evt.GetId() == 2) {
        if (ConfirmDestructive("Discard Changes",
                               wxString::Format("Discard changes to '%s'?",
                                                wxString::FromUTF8(ch.path)))) {
          cur->Discard(ch);
        }
      } else if (evt.GetId() == 3) {
        cur->LockPaths({ch.path}, !locked, false);
      } else if (evt.GetId() == 4 && cur->GetProject()) {
        const fs::path safe =
            VcsResolveProjectFile(cur->GetProject()->GetRoot(), ch.path);
        if (!safe.empty()) scene_.OpenInExternalEditor(safe);
      }
    });
    staged_list_->PopupMenu(&menu);
  });

  // Unstaged list events
  unstaged_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
    if (populating_ui_) return;
    const long idx = e.GetIndex();
    if (idx >= 0 && idx < static_cast<long>(unstaged_items_.size())) {
      selected_unstaged_path_ = unstaged_items_[idx].path;
      if (VcsBackend* b = vcs_.Active()) b->ShowDiff(unstaged_items_[idx]);
    }
  });
  unstaged_list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) {
    const long idx = e.GetIndex();
    if (idx >= 0 && idx < static_cast<long>(unstaged_items_.size())) {
      if (VcsBackend* b = vcs_.Active()) b->Stage({unstaged_items_[idx].path});
    }
  });
  unstaged_list_->Bind(wxEVT_LIST_ITEM_RIGHT_CLICK, [this](wxListEvent& e) {
    const long idx = e.GetIndex();
    if (idx < 0 || idx >= static_cast<long>(unstaged_items_.size())) return;
    VcsBackend* b = vcs_.Active();
    if (!b) return;
    const auto ch = unstaged_items_[idx];
    const auto c = b->Capabilities();
    const bool locked = b->Locks().count(ch.path) > 0;
    wxMenu menu;
    menu.Append(1, "Stage");
    menu.Append(2, ch.section == VcsSection::kUntracked ? "Delete Untracked..."
                                                        : "Discard Changes...");
    if (c.gitignore) menu.Append(3, "Add to .gitignore");
    if (c.lfs) menu.Append(4, "Track in Git LFS (Lockable)");
    if (c.locks) menu.Append(5, locked ? "Unlock" : "Lock");
    menu.AppendSeparator();
    menu.Append(6, "Open in External Editor");
    menu.Bind(wxEVT_MENU, [this, ch, locked](wxCommandEvent& evt) {
      VcsBackend* cur = vcs_.Active();
      if (!cur) return;
      if (evt.GetId() == 1) {
        cur->Stage({ch.path});
      } else if (evt.GetId() == 2) {
        const wxString prompt =
            ch.section == VcsSection::kUntracked
                ? wxString::Format("Permanently delete untracked file '%s'?",
                                   wxString::FromUTF8(ch.path))
                : wxString::Format("Discard local changes to '%s'?",
                                   wxString::FromUTF8(ch.path));
        if (ConfirmDestructive("Discard Changes", prompt)) {
          cur->Discard(ch);
        }
      } else if (evt.GetId() == 3) {
        cur->AddToGitIgnore(ch.path);
      } else if (evt.GetId() == 4) {
        cur->LfsTrack(ch.path, /*lockable=*/true);
      } else if (evt.GetId() == 5) {
        cur->LockPaths({ch.path}, !locked, false);
      } else if (evt.GetId() == 6 && cur->GetProject()) {
        const fs::path safe =
            VcsResolveProjectFile(cur->GetProject()->GetRoot(), ch.path);
        if (!safe.empty()) scene_.OpenInExternalEditor(safe);
      }
    });
    unstaged_list_->PopupMenu(&menu);
  });

  // Commit buttons (do not clear commit_msg_ until Commit succeeds).
  auto do_commit = [this](bool then_push) {
    VcsBackend* b = vcs_.Active();
    if (!b) return;
    const std::string msg = commit_msg_->GetValue().ToStdString();
    if (VcsTrim(msg).empty()) return;
    const bool amend =
        amend_cb_ && amend_cb_->IsEnabled() && amend_cb_->GetValue();
    b->Commit(msg, amend, then_push);
  };
  commit_btn_->Bind(wxEVT_BUTTON,
                    [do_commit](wxCommandEvent&) { do_commit(false); });
  commit_push_btn_->Bind(wxEVT_BUTTON,
                         [do_commit](wxCommandEvent&) { do_commit(true); });

  // History list events
  history_list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
    if (populating_ui_) return;
    const long idx = e.GetIndex();
    if (idx >= 0 && idx < static_cast<long>(visible_history_.size())) {
      selected_history_id_ = visible_history_[idx].id;
      if (VcsBackend* b = vcs_.Active()) {
        b->ShowRevision(visible_history_[idx]);
      }
    }
  });
  if (caps.history_ops) {
    history_list_->Bind(wxEVT_LIST_ITEM_RIGHT_CLICK, [this](wxListEvent& e) {
      const long idx = e.GetIndex();
      if (idx < 0 || idx >= static_cast<long>(visible_history_.size())) return;
      const auto rev = visible_history_[idx];
      wxMenu menu;
      menu.Append(1, "Copy Commit Hash");
      menu.Append(2, "Create Branch Here...");
      menu.Append(3, "Create Tag...");
      menu.AppendSeparator();
      menu.Append(4, "Cherry-Pick");
      menu.Append(5, "Revert Commit");
      menu.Append(6, "Reset Current Branch Here...");
      menu.Append(7, "Checkout Commit (Detached)");
      menu.Bind(wxEVT_MENU, [this, rev](wxCommandEvent& evt) {
        VcsBackend* b = vcs_.Active();
        if (!b) return;
        switch (evt.GetId()) {
          case 1:
            if (wxTheClipboard->Open()) {
              wxTheClipboard->SetData(
                  new wxTextDataObject(wxString::FromUTF8(rev.id)));
              wxTheClipboard->Flush();
              wxTheClipboard->Close();
            }
            break;
          case 2:
            if (auto n =
                    PromptTextDialog(this, "Create Branch", "Branch name")) {
              b->CreateBranch(*n, rev.id);
            }
            break;
          case 3:
            if (auto n = PromptTextDialog(this, "Create Tag", "Tag name")) {
              b->CreateTag(*n, rev.id);
            }
            break;
          case 4:
            b->CherryPick(rev.id);
            break;
          case 5:
            b->RevertCommit(rev.id);
            break;
          case 6:
            if (ConfirmIfDirty("Reset")) {
              if (auto mode = ShowResetModeModal(this, rev.short_id)) {
                b->ResetToCommit(rev.id, *mode);
              }
            }
            break;
          case 7:
            if (ConfirmIfDirty("Checkout Commit")) b->CheckoutCommit(rev.id);
            break;
        }
      });
      history_list_->PopupMenu(&menu);
    });
  }

  PopulateUi();
  Layout();
  Thaw();
}

void VcsPanel::PopulateDiffText(wxTextCtrl* ctrl,
                                const std::vector<std::string>& lines,
                                std::vector<std::string>* cache) {
  if (!ctrl) return;
  if (cache && *cache == lines) return;
  if (cache) *cache = lines;

  ctrl->Freeze();
  ctrl->Clear();
  const wxColour win_bg = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);
  const bool dark_theme = (win_bg.Red() * 299 + win_bg.Green() * 587 +
                           win_bg.Blue() * 114) < 128000;
  const wxColour fg_col = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT);
  const wxColour gray_col = wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT);
  const wxColour add_col =
      dark_theme ? wxColour(106, 204, 117) : wxColour(30, 130, 45);
  const wxColour del_col =
      dark_theme ? wxColour(235, 102, 102) : wxColour(185, 35, 35);
  const wxColour hunk_col =
      dark_theme ? wxColour(95, 165, 245) : wxColour(35, 95, 190);

  const size_t limit = std::min(lines.size(), kMaxDiffViewLines);
  std::string chunk;
  wxColour chunk_col;
  bool has_chunk = false;

  auto flush = [&]() {
    if (!has_chunk || chunk.empty()) return;
    ctrl->SetDefaultStyle(wxTextAttr(chunk_col));
    ctrl->AppendText(wxString::FromUTF8(chunk));
    chunk.clear();
  };

  for (size_t i = 0; i < limit; ++i) {
    const auto& line = lines[i];
    wxColour col = fg_col;
    if (line.rfind("+++", 0) == 0 || line.rfind("---", 0) == 0 ||
        line.rfind("diff ", 0) == 0 || line.rfind("Index:", 0) == 0 ||
        line.rfind("index ", 0) == 0) {
      col = gray_col;
    } else if (!line.empty() && line[0] == '+') {
      col = add_col;
    } else if (!line.empty() && line[0] == '-') {
      col = del_col;
    } else if (line.rfind("@@", 0) == 0) {
      col = hunk_col;
    }
    if (!has_chunk || col != chunk_col) {
      flush();
      chunk_col = col;
      has_chunk = true;
    }
    chunk += line;
    chunk += '\n';
  }
  flush();

  if (lines.size() > kMaxDiffViewLines) {
    ctrl->SetDefaultStyle(wxTextAttr(gray_col));
    ctrl->AppendText(
        wxString::Format("... (diff truncated: showing %zu of %zu lines)\n",
                         kMaxDiffViewLines, lines.size()));
  }
  ctrl->ShowPosition(0);
  ctrl->Thaw();
}

void VcsPanel::RefreshHistoryListOnly() {
  VcsBackend* active = vcs_.Active();
  if (!active || !history_list_) return;
  ScopedFlag guard(populating_ui_);

  const long prev_sel =
      history_list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
  if (prev_sel >= 0 && prev_sel < static_cast<long>(visible_history_.size())) {
    selected_history_id_ = visible_history_[prev_sel].id;
  }

  const VcsCapabilities caps = active->Capabilities();
  const std::string needle =
      history_filter_ ? ToLowerStr(history_filter_->GetValue().ToStdString())
                      : "";

  visible_history_.clear();
  for (const auto& rev : active->History()) {
    if (!needle.empty()) {
      const std::string hay =
          ToLowerStr(rev.short_id + " " + rev.id + " " + rev.author + " " +
                     rev.refs + " " + rev.message);
      if (hay.find(needle) == std::string::npos) continue;
    }
    visible_history_.push_back(rev);
  }

  long restore_row = -1;
  history_list_->Freeze();
  history_list_->DeleteAllItems();
  for (long i = 0; i < static_cast<long>(visible_history_.size()); ++i) {
    const auto& rev = visible_history_[i];
    history_list_->InsertItem(i, wxString::FromUTF8(rev.short_id));
    history_list_->SetItem(i, 1, wxString::FromUTF8(rev.author));
    history_list_->SetItem(i, 2, wxString::FromUTF8(rev.date));
    if (caps.history_ops) {
      history_list_->SetItem(i, 3, wxString::FromUTF8(rev.refs));
      history_list_->SetItem(i, 4, wxString::FromUTF8(rev.message));
    } else {
      history_list_->SetItem(i, 3, wxString::FromUTF8(rev.message));
    }
    if (!selected_history_id_.empty() && rev.id == selected_history_id_) {
      restore_row = i;
    }
  }
  RestoreListSelection(history_list_, restore_row);
  if (restore_row < 0) selected_history_id_.clear();
  history_list_->Thaw();
}

void VcsPanel::PopulateUi() {
  VcsBackend* active = vcs_.Active();
  if (!active) return;
  ScopedFlag guard(populating_ui_);

  if (!last_was_repo_) {
    if (init_err_) {
      init_err_->SetLabel(wxString::FromUTF8(active->LastError()));
      if (init_panel_) init_panel_->Layout();
    }
    if (git_init_lfs_ && active->Id() == "git") {
      const wxString lfs_label =
          active->IsLfsAvailable()
              ? wxString::Format(
                    "Initialize Git LFS & game asset .gitattributes (%s)",
                    wxString::FromUTF8(active->LfsVersion()))
              : wxString(
                    "Write game asset .gitattributes (install git-lfs to "
                    "enable LFS)");
      git_init_lfs_->SetLabel(lfs_label);
    }
    return;
  }
  if (!last_trusted_) return;

  // Clear message inputs only after their corresponding async command
  // succeeded, so failed commits/amends/stashes never discard user text.
  if (active->CommitSuccessRevision() != last_commit_success_rev_) {
    last_commit_success_rev_ = active->CommitSuccessRevision();
    if (commit_msg_) commit_msg_->Clear();
    if (amend_cb_) amend_cb_->SetValue(false);
  }
  if (active->AmendSuccessRevision() != last_amend_success_rev_) {
    last_amend_success_rev_ = active->AmendSuccessRevision();
    if (amend_msg_) amend_msg_->Clear();
  }
  if (active->StashSuccessRevision() != last_stash_success_rev_) {
    last_stash_success_rev_ = active->StashSuccessRevision();
    if (stash_msg_ctrl_) stash_msg_ctrl_->Clear();
  }

  const VcsCapabilities caps = active->Capabilities();

  // Branches dropdown
  if (branch_choice_) {
    branch_dropdown_items_.clear();
    branch_dropdown_is_new_.clear();
    wxArrayString labels;
    int sel = 0;

    auto add_branch = [&](const VcsBranch& b, const std::string& label) {
      if (b.name == active->CurrentBranch() && !b.is_remote) {
        sel = static_cast<int>(labels.size());
      }
      branch_dropdown_items_.push_back(b);
      branch_dropdown_is_new_.push_back(false);
      labels.Add(wxString::FromUTF8(label));
    };

    const auto& blist = active->BranchList();
    if (blist.empty() && !active->CurrentBranch().empty()) {
      VcsBranch cur;
      cur.name = active->CurrentBranch();
      cur.is_current = true;
      add_branch(cur, cur.name);
    }
    for (const auto& b : blist) {
      if (!b.is_remote) add_branch(b, b.name);
    }
    for (const auto& b : blist) {
      if (b.is_remote) add_branch(b, b.name + " (remote)");
    }
    branch_dropdown_items_.push_back({});
    branch_dropdown_is_new_.push_back(true);
    labels.Add("<New Branch...>");

    branch_choice_->Set(labels);
    if (!labels.empty()) branch_choice_->SetSelection(sel);
  }

  // Toolbar status & buttons
  if (sync_lbl_) {
    std::string status = active->HeadSummary();
    const std::string sync = active->SyncSummary();
    if (!sync.empty()) status += " — " + sync;
    sync_lbl_->SetLabel(wxString::FromUTF8(status));
    sync_lbl_->SetFont((active->CanPush() || active->BehindCount() > 0)
                           ? GetFont().Bold()
                           : GetFont());
  }
  const bool busy = active->IsBusy();
  if (busy_lbl_) {
    busy_lbl_->SetLabel(busy ? wxString::FromUTF8("Running " +
                                                  active->CurrentOperation() +
                                                  "...")
                             : wxString());
  }
  if (cancel_btn_) cancel_btn_->Show(busy);
  if (fetch_btn_) fetch_btn_->Enable(!busy && !active->Remotes().empty());
  if (pull_btn_) pull_btn_->Enable(!busy && !active->Remotes().empty());
  if (sync_btn_) sync_btn_->Enable(!busy);
  if (push_btn_) {
    if (active->AheadCount() > 0) {
      push_btn_->SetLabel(wxString::Format("Push (%d)", active->AheadCount()));
    } else {
      push_btn_->SetLabel("Push");
    }
    const bool enable_push = caps.multi_remote
                                 ? (!busy && !active->Remotes().empty())
                                 : (!busy && active->CanPush());
    push_btn_->Enable(enable_push);
  }

  // Error banner
  if (err_banner_ && err_text_) {
    if (active->LastError().empty()) {
      err_banner_->Hide();
    } else {
      err_text_->SetLabel(wxString::FromUTF8(active->LastError()));
      err_banner_->Show();
    }
  }

  // Changes lists
  conflict_items_.clear();
  staged_items_.clear();
  unstaged_items_.clear();
  for (const auto& c : active->Changes()) {
    if (c.section == VcsSection::kConflicted)
      conflict_items_.push_back(c);
    else if (c.section == VcsSection::kStaged)
      staged_items_.push_back(c);
    else
      unstaged_items_.push_back(c);
  }

  // In-progress operation banner
  if (op_banner_ && op_text_) {
    const auto op_state = active->OperationState();
    if (op_state == VcsOperationState::kNone) {
      op_banner_->Hide();
    } else {
      op_text_->SetLabel(wxString::FromUTF8(
          OperationBannerText(op_state, conflict_items_.size())));
      op_banner_->Show();
    }
  }

  const auto& locks = active->Locks();
  if (conflicts_panel_ && conflicts_list_) {
    conflicts_panel_->Show(!conflict_items_.empty());
    if (conflicts_lbl_) {
      conflicts_lbl_->SetLabel(
          wxString::Format("Merge Conflicts (%zu)", conflict_items_.size()));
    }
    long restore_row = -1;
    conflicts_list_->Freeze();
    conflicts_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(conflict_items_.size()); ++i) {
      conflicts_list_->InsertItem(i,
                                  FormatChangeRow(conflict_items_[i], locks));
      if (!selected_conflict_path_.empty() &&
          conflict_items_[i].path == selected_conflict_path_) {
        restore_row = i;
      }
    }
    RestoreListSelection(conflicts_list_, restore_row);
    if (restore_row < 0) selected_conflict_path_.clear();
    conflicts_list_->Thaw();
  }
  if (staged_list_) {
    long restore_row = -1;
    staged_list_->Freeze();
    staged_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(staged_items_.size()); ++i) {
      staged_list_->InsertItem(i, FormatChangeRow(staged_items_[i], locks));
      if (!selected_staged_path_.empty() &&
          staged_items_[i].path == selected_staged_path_) {
        restore_row = i;
      }
    }
    RestoreListSelection(staged_list_, restore_row);
    if (restore_row < 0) selected_staged_path_.clear();
    staged_list_->Thaw();
  }
  if (unstaged_list_) {
    long restore_row = -1;
    unstaged_list_->Freeze();
    unstaged_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(unstaged_items_.size()); ++i) {
      unstaged_list_->InsertItem(i, FormatChangeRow(unstaged_items_[i], locks));
      if (!selected_unstaged_path_.empty() &&
          unstaged_items_[i].path == selected_unstaged_path_) {
        restore_row = i;
      }
    }
    RestoreListSelection(unstaged_list_, restore_row);
    if (restore_row < 0) selected_unstaged_path_.clear();
    unstaged_list_->Thaw();
  }

  const bool can_amend =
      !active->History().empty() && active->HeadSummary() != "unborn";
  if (amend_cb_) {
    if (!can_amend && amend_cb_->GetValue()) {
      amend_cb_->SetValue(false);
    }
    amend_cb_->Enable(!busy && can_amend);
  }

  const bool allow_commit =
      !busy && conflict_items_.empty() &&
      (!staged_items_.empty() ||
       (amend_cb_ && can_amend && amend_cb_->GetValue()) ||
       active->OperationState() == VcsOperationState::kMerging);
  if (commit_btn_) commit_btn_->Enable(allow_commit);
  if (commit_push_btn_) {
    commit_push_btn_->Enable(
        allow_commit && (!caps.multi_remote || !active->Remotes().empty()));
  }
  if (notebook_ && changes_tab_idx_ >= 0) {
    const size_t total =
        conflict_items_.size() + staged_items_.size() + unstaged_items_.size();
    notebook_->SetPageText(changes_tab_idx_,
                           total > 0 ? wxString::Format("Changes (%zu)", total)
                                     : wxString("Changes"));
  }

  PopulateDiffText(diff_view_, active->DiffLines(), &last_diff_lines_);

  // History tab
  RefreshHistoryListOnly();
  if (amend_bar_) amend_bar_->Show(active->HasUnpushedCommit());
  PopulateDiffText(rev_diff_view_, active->RevisionLines(),
                   &last_rev_diff_lines_);

  // Branches & Tags tab
  if (branches_list_) {
    branch_rows_ = active->BranchList();
    long restore_row = -1;
    branches_list_->Freeze();
    branches_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(branch_rows_.size()); ++i) {
      const auto& b = branch_rows_[i];
      branches_list_->InsertItem(
          i, wxString::FromUTF8((b.is_current ? "* " : "  ") + b.name));
      branches_list_->SetItem(i, 1, b.is_remote ? "remote" : "local");
      branches_list_->SetItem(i, 2, wxString::FromUTF8(b.upstream));
      branches_list_->SetItem(i, 3, wxString::FromUTF8(b.track_summary));
      branches_list_->SetItem(i, 4, wxString::FromUTF8(b.short_id));
      if (!selected_branch_key_.empty() &&
          BranchSelectionKey(b) == selected_branch_key_) {
        restore_row = i;
      }
    }
    RestoreListSelection(branches_list_, restore_row);
    if (restore_row < 0) selected_branch_key_.clear();
    branches_list_->Thaw();
  }
  if (tags_list_) {
    tag_rows_ = active->Tags();
    long restore_row = -1;
    tags_list_->Freeze();
    tags_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(tag_rows_.size()); ++i) {
      const auto& t = tag_rows_[i];
      tags_list_->InsertItem(i, wxString::FromUTF8(t.name));
      tags_list_->SetItem(i, 1, wxString::FromUTF8(t.short_id));
      tags_list_->SetItem(i, 2, wxString::FromUTF8(t.date));
      tags_list_->SetItem(i, 3, wxString::FromUTF8(t.message));
      if (!selected_tag_name_.empty() && t.name == selected_tag_name_) {
        restore_row = i;
      }
    }
    RestoreListSelection(tags_list_, restore_row);
    if (restore_row < 0) selected_tag_name_.clear();
    tags_list_->Thaw();
  }

  // Stashes tab
  if (stashes_list_) {
    stash_rows_ = active->Stashes();
    long restore_row = -1;
    stashes_list_->Freeze();
    stashes_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(stash_rows_.size()); ++i) {
      stashes_list_->InsertItem(i, wxString::FromUTF8(stash_rows_[i].ref));
      stashes_list_->SetItem(i, 1, wxString::FromUTF8(stash_rows_[i].date));
      stashes_list_->SetItem(i, 2, wxString::FromUTF8(stash_rows_[i].message));
      if (!selected_stash_ref_.empty() &&
          stash_rows_[i].ref == selected_stash_ref_) {
        restore_row = i;
      }
    }
    RestoreListSelection(stashes_list_, restore_row);
    if (restore_row < 0) selected_stash_ref_.clear();
    stashes_list_->Thaw();
    PopulateDiffText(stash_diff_view_, active->StashDiffLines(),
                     &last_stash_diff_lines_);
    if (notebook_ && stashes_tab_idx_ >= 0) {
      notebook_->SetPageText(
          stashes_tab_idx_,
          wxString::Format("Stashes (%zu)", stash_rows_.size()));
    }
  }

  // LFS & Locks tab
  if (lfs_status_lbl_) {
    std::string status = active->IsLfsAvailable()
                             ? ("Git LFS: " + active->LfsVersion())
                             : "Git LFS not installed";
    if (!active->LfsStatusMessage().empty()) {
      status += " — " + active->LfsStatusMessage();
    }
    lfs_status_lbl_->SetLabel(wxString::FromUTF8(status));
  }
  if (lfs_rules_list_) {
    lfs_rule_rows_ = active->LfsRules();
    long restore_row = -1;
    lfs_rules_list_->Freeze();
    lfs_rules_list_->DeleteAllItems();
    for (long i = 0; i < static_cast<long>(lfs_rule_rows_.size()); ++i) {
      lfs_rules_list_->InsertItem(
          i, wxString::FromUTF8(lfs_rule_rows_[i].pattern));
      lfs_rules_list_->SetItem(i, 1, lfs_rule_rows_[i].lfs ? "yes" : "no");
      lfs_rules_list_->SetItem(i, 2, lfs_rule_rows_[i].lockable ? "yes" : "no");
      if (!selected_lfs_pattern_.empty() &&
          lfs_rule_rows_[i].pattern == selected_lfs_pattern_) {
        restore_row = i;
      }
    }
    RestoreListSelection(lfs_rules_list_, restore_row);
    if (restore_row < 0) selected_lfs_pattern_.clear();
    lfs_rules_list_->Thaw();
  }
  lock_keys_.clear();
  if (locks_list_) {
    long restore_row = -1;
    locks_list_->Freeze();
    locks_list_->DeleteAllItems();
    long row = 0;
    for (const auto& [path, info] : locks) {
      lock_keys_.push_back(path);
      locks_list_->InsertItem(row, wxString::FromUTF8(path));
      locks_list_->SetItem(row, 1, wxString::FromUTF8(info.owner));
      if (caps.lfs) {
        locks_list_->SetItem(row, 2, info.ours ? "Ours" : "Theirs");
        locks_list_->SetItem(row, 3, wxString::FromUTF8(info.locked_at));
      } else {
        locks_list_->SetItem(row, 2, wxString::FromUTF8(info.branch));
      }
      if (!selected_lock_path_.empty() && path == selected_lock_path_) {
        restore_row = row;
      }
      ++row;
    }
    RestoreListSelection(locks_list_, restore_row);
    if (restore_row < 0) selected_lock_path_.clear();
    locks_list_->Thaw();
  }
  if (notebook_ && locks_tab_idx_ >= 0) {
    notebook_->SetPageText(
        locks_tab_idx_,
        wxString::Format(caps.lfs ? "LFS & Locks (%zu)" : "Locks (%zu)",
                         locks.size()));
  }

  repo_panel_->Layout();
}

}  // namespace Mercury::EditorUI
