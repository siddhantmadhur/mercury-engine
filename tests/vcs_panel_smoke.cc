// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Unified Version Control panel (VcsPanel) wxWidgets smoke test.
//
// Opens a temporary project, exercises the uninitialized view across both Git
// and Lore backends, initializes a Git repository, pumps background tasks, and
// verifies the panel transitions cleanly to the 5-tab Git repository UI.

#include <wx/choice.h>
#include <wx/notebook.h>
#include <wx/wx.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "editor_scene.h"
#include "templates.h"
#include "vcs_panel.h"

namespace {

using namespace Mercury;
using namespace Mercury::EditorUI;
namespace fs = std::filesystem;

template <typename T>
T* FindNamed(wxWindow* root, const char* name) {
  if (auto* typed = dynamic_cast<T*>(root); typed && root->GetName() == name) {
    return typed;
  }
  for (wxWindow* child : root->GetChildren()) {
    if (T* found = FindNamed<T>(child, name)) return found;
  }
  return nullptr;
}

void PumpVcs(VcsManager& vcs, VcsPanel& panel, int timeout_ms = 10000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  vcs.Update();
  panel.SyncFromController();
  int quiet_ticks = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    vcs.Update();
    panel.SyncFromController();
    const bool busy = vcs.Active() && vcs.Active()->IsBusy();
    if (!busy) {
      if (++quiet_ticks >= 3) break;
    } else {
      quiet_ticks = 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

class VcsPanelSmokeApp : public wxApp {
 public:
  bool OnInit() override {
    wxInitAllImageHandlers();

    config_dir_ =
        fs::temp_directory_path() /
        ("mercury_vcs_panel_smoke_" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(config_dir_);
    if (const char* old = std::getenv("XDG_CONFIG_HOME")) {
      had_xdg_ = true;
      prev_xdg_ = old;
    }
    setenv("XDG_CONFIG_HOME", config_dir_.c_str(), 1);

    std::string error;
    const fs::path mproj = Templates::CreateProject(
        config_dir_ / "project", "Vcs Smoke Game", false, &error);
    if (mproj.empty()) {
      wxPrintf("FAIL: could not create temp project: %s\n", error);
      return false;
    }

    scene_ = std::make_unique<EditorScene>();
    if (!scene_->OpenProject(mproj)) {
      wxPrintf("FAIL: could not open temp project\n");
      return false;
    }

    frame_ = new wxFrame(nullptr, wxID_ANY, "VCS Panel Smoke",
                         wxDefaultPosition, wxSize(900, 520));
    panel_ = new VcsPanel(frame_, *scene_);
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(panel_, 1, wxEXPAND);
    frame_->SetSizer(sizer);
    frame_->Show(true);
    SetTopWindow(frame_);

    CallAfter([this]() {
      Run();
      ExitMainLoop();
    });
    return true;
  }

  int OnExit() override {
    scene_.reset();
    frame_ = nullptr;
    panel_ = nullptr;
    if (had_xdg_) {
      setenv("XDG_CONFIG_HOME", prev_xdg_.c_str(), 1);
    } else {
      unsetenv("XDG_CONFIG_HOME");
    }
    std::error_code ec;
    fs::remove_all(config_dir_, ec);
    return exit_code_;
  }

 private:
  void Fail(const char* msg) {
    wxPrintf("FAIL: %s\n", msg);
    exit_code_ = 1;
  }

  void Run() {
    auto& vcs = scene_->VcsRef();
    PumpVcs(vcs, *panel_);

    // 1. Uninitialized project shows vcs_init_panel with Git selected.
    if (!FindNamed<wxPanel>(panel_, "vcs_init_panel")) {
      Fail("expected vcs_init_panel before repository initialization");
      return;
    }
    auto* backend_choice = FindNamed<wxChoice>(panel_, "vcs_backend_choice");
    if (!backend_choice || backend_choice->GetCount() < 2) {
      Fail("expected backend selector with Git and Lore choices");
      return;
    }

    // 2. Switching to Lore and back to Git rebuilds the init UI cleanly.
    vcs.SetActiveBackend("lore", false);
    panel_->SyncFromController();
    if (!FindNamed<wxPanel>(panel_, "vcs_init_panel") ||
        FindNamed<wxButton>(panel_, "vcs_git_init_btn") != nullptr) {
      Fail("expected Lore init panel without Git init button");
      return;
    }

    vcs.SetActiveBackend("git", false);
    panel_->SyncFromController();
    if (!FindNamed<wxButton>(panel_, "vcs_git_init_btn")) {
      Fail("expected Git init button after switching back to Git");
      return;
    }

    // 3. Initialize Git repository and verify transition to full 5-tab UI.
    GitInitOptions opts;
    opts.default_branch = "main";
    opts.create_gitignore = true;
    opts.setup_lfs = true;
    opts.lfs_lockable = true;
    opts.initial_commit = false;
    vcs.Active()->InitializeGit(opts);
    PumpVcs(vcs, *panel_);

    if (!vcs.IsRepository()) {
      Fail("Git repository was not initialized");
      return;
    }
    if (!FindNamed<wxPanel>(panel_, "vcs_repo_panel")) {
      Fail("expected vcs_repo_panel after Git initialization");
      return;
    }
    auto* notebook = FindNamed<wxNotebook>(panel_, "vcs_notebook");
    if (!notebook || notebook->GetPageCount() != 5) {
      Fail(
          "expected 5 Git tabs (Changes, History, Branches, Stashes, LFS & "
          "Locks)");
      return;
    }
    if (!FindNamed<wxChoice>(panel_, "vcs_branch_choice") ||
        !FindNamed<wxTextCtrl>(panel_, "vcs_commit_msg") ||
        !FindNamed<wxButton>(panel_, "vcs_commit_btn")) {
      Fail("expected branch choice and commit controls in vcs_repo_panel");
      return;
    }

    wxPrintf("vcs panel smoke: ok\n");
  }

  std::unique_ptr<EditorScene> scene_;
  wxFrame* frame_ = nullptr;
  VcsPanel* panel_ = nullptr;
  fs::path config_dir_;
  std::string prev_xdg_;
  bool had_xdg_ = false;
  int exit_code_ = 0;
};

}  // namespace

wxIMPLEMENT_APP(VcsPanelSmokeApp);
