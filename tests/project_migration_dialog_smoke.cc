// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Mercury project migration dialog smoke test.
//
// Drives the real modal ShowProjectMigrationDialog with CallAfter, checking
// both "Not Now" (+ Don't ask again) and "Migrate Now" (+ backup / C++ toggle).

#include <wx/checkbox.h>
#include <wx/timer.h>
#include <wx/wx.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "dialogs.h"
#include "project/project_migration.h"
#include "test_env.h"

namespace {

using namespace Mercury;
using namespace Mercury::EditorUI;
namespace fs = std::filesystem;

constexpr int kWatchdogMs = 2000;

class MigrationDialogSmokeApp : public wxApp {
 public:
  bool OnInit() override {
    wxInitAllImageHandlers();
    frame_ = new wxFrame(nullptr, wxID_ANY, "Migration dialog smoke");
    frame_->Show(true);
    SetTopWindow(frame_);
    CallAfter([this]() {
      Run();
      ExitMainLoop();
    });
    return true;
  }

  int OnRun() override {
    wxApp::OnRun();
    return exit_code_;
  }

  int OnExit() override {
    temp_dir_.reset();
    return exit_code_;
  }

 private:
  void Run() {
    temp_dir_.emplace("mercury_migration_dialog_smoke");
    const fs::path& root = temp_dir_->Path();
    std::error_code ec;
    fs::create_directories(root / "src", ec);
    fs::create_directories(root / "maps", ec);
    const fs::path mproj = root / "smoke.mproj";
    {
      std::ofstream out(mproj);
      out << "[project]\nformat = 2\neditor_version = \"1.0.0\"\n"
             "[project.props]\nname = \"Smoke\"\n"
             "main_map = \"res://maps/main.mmap\"\n";
    }
    {
      std::ofstream out(root / "maps" / "main.mmap");
      out << "[mmap]\nformat = 2\neditor_version = \"1.0.0\"\n";
    }

    const ProjectMigrationPlan plan = PlanProjectMigration(mproj);
    if (!plan.CanApply()) {
      wxPrintf("FAIL: sample plan cannot apply\n");
      exit_code_ = 1;
      return;
    }

    bool ok = true;

    // Case 1: Auto-prompt -> check "Don't ask again" -> click "Not Now".
    {
      wxTimer watchdog;
      watchdog.Bind(wxEVT_TIMER,
                    [](wxTimerEvent&) { EndOpenDialog(wxID_CANCEL); });
      watchdog.StartOnce(kWatchdogMs);
      CallAfter([this]() {
        wxDialog* dlg = FindDialog();
        if (!dlg) return;
        if (auto* cb = dynamic_cast<wxCheckBox*>(
                dlg->FindWindowByName("migration_dont_ask_checkbox"))) {
          cb->SetValue(true);
        }
        if (auto* btn = dlg->FindWindow(wxID_CANCEL)) {
          wxCommandEvent click(wxEVT_BUTTON, wxID_CANCEL);
          click.SetEventObject(btn);
          btn->GetEventHandler()->ProcessEvent(click);
        }
      });
      const auto res = ShowProjectMigrationDialog(frame_, plan, true);
      watchdog.Stop();
      if (res.action != ProjectMigrationAction::kNotNow ||
          !res.dont_ask_again) {
        wxPrintf("FAIL: Not Now + dont_ask_again mismatch\n");
        ok = false;
      }
    }

    // Case 2: Manual prompt -> uncheck backup -> click "Migrate Now".
    {
      wxTimer watchdog;
      watchdog.Bind(wxEVT_TIMER,
                    [](wxTimerEvent&) { EndOpenDialog(wxID_CANCEL); });
      watchdog.StartOnce(kWatchdogMs);
      CallAfter([this]() {
        wxDialog* dlg = FindDialog();
        if (!dlg) return;
        if (auto* cb = dynamic_cast<wxCheckBox*>(
                dlg->FindWindowByName("migration_backup_checkbox"))) {
          cb->SetValue(false);
        }
        if (auto* btn = dlg->FindWindow(wxID_OK)) {
          wxCommandEvent click(wxEVT_BUTTON, wxID_OK);
          click.SetEventObject(btn);
          btn->GetEventHandler()->ProcessEvent(click);
        }
      });
      const auto res = ShowProjectMigrationDialog(frame_, plan, false);
      watchdog.Stop();
      if (res.action != ProjectMigrationAction::kMigrate || res.create_backup ||
          !res.rewrite_cpp_sources) {
        wxPrintf("FAIL: Migrate Now options mismatch\n");
        ok = false;
      }
    }

    wxPrintf("project migration dialog: %s\n", ok ? "ok" : "failed");
    exit_code_ = ok ? 0 : 1;
  }

  wxDialog* FindDialog() const {
    for (wxWindow* window : wxTopLevelWindows) {
      auto* dialog = dynamic_cast<wxDialog*>(window);
      if (dialog && dialog->IsModal() &&
          dialog->GetName() == "project_migration_dialog") {
        return dialog;
      }
    }
    return nullptr;
  }

  static void EndOpenDialog(int code) {
    for (wxWindow* window : wxTopLevelWindows) {
      auto* dialog = dynamic_cast<wxDialog*>(window);
      if (dialog && dialog->IsModal()) dialog->EndModal(code);
    }
  }

  wxFrame* frame_ = nullptr;
  std::optional<Mercury::test::ScopedTempDir> temp_dir_;
  int exit_code_ = 0;
};

}  // namespace

wxIMPLEMENT_APP(MigrationDialogSmokeApp);
