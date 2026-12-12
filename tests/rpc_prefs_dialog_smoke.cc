// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Mercury Preferences dialog (CLI / gRPC tab) smoke test.
//
// The dialog is modal, so this is a standalone wx executable: it opens the
// real dialog and a CallAfter flips to the CLI / gRPC tab, exercises the
// controls, and closes it.

#include <wx/checkbox.h>
#include <wx/dialog.h>
#include <wx/notebook.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/textctrl.h>
#include <wx/wx.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#include "dialogs.h"
#include "editor_scene.h"
#include "project/project.h"
#include "templates.h"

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

wxDialog* FindPrefsDialog() {
  for (wxWindow* window : wxTopLevelWindows) {
    auto* dialog = dynamic_cast<wxDialog*>(window);
    if (dialog && dialog->GetName() == "preferences_dialog") return dialog;
  }
  return nullptr;
}

class RpcPrefsSmokeApp : public wxApp {
 public:
  bool OnInit() override {
    wxInitAllImageHandlers();

    config_dir_ =
        fs::temp_directory_path() /
        ("mercury_rpc_prefs_smoke_" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(config_dir_);
    previous_xdg_ = std::getenv("XDG_CONFIG_HOME")
                        ? std::getenv("XDG_CONFIG_HOME")
                        : std::string();
    had_xdg_ = std::getenv("XDG_CONFIG_HOME") != nullptr;
    setenv("XDG_CONFIG_HOME", config_dir_.c_str(), 1);

    const fs::path parent = config_dir_ / "project";
    std::string error;
    const fs::path mproj =
        Templates::CreateProject(parent, "RPC Prefs Smoke", false, &error);
    if (mproj.empty()) {
      wxPrintf("could not create the project: %s\n", error);
      return false;
    }

    frame_ = new wxFrame(nullptr, wxID_ANY, "RPC preferences smoke");
    frame_->Show(true);
    SetTopWindow(frame_);

    scene_ = std::make_unique<EditorScene>();
    if (!scene_->OpenProject(mproj)) {
      wxPrintf("could not open the project\n");
      return false;
    }

    CallAfter([this]() {
      Run();
      ExitMainLoop();
    });
    return true;
  }

  int OnExit() override {
    scene_.reset();
    frame_ = nullptr;
    if (had_xdg_) {
      setenv("XDG_CONFIG_HOME", previous_xdg_.c_str(), 1);
    } else {
      unsetenv("XDG_CONFIG_HOME");
    }
    std::error_code ec;
    fs::remove_all(config_dir_, ec);
    return exit_code_;
  }

 private:
  enum class Mode { kCancel, kSave };

  void OpenDialog(Mode mode) {
    pending_mode_ = mode;
    CallAfter([this]() { FillAndClose(); });
    ShowPreferencesDialog(frame_, *scene_);
  }

  void Run() {
    // Cancel drops the flipped settings and keeps defaults intact.
    OpenDialog(Mode::kCancel);
    const bool cancel_is_clean = scene_->Settings().rpc_enabled &&
                                 scene_->Settings().rpc_port == 49152 &&
                                 scene_->Settings().rpc_ephemeral &&
                                 scene_->Settings().rpc_allow_edits &&
                                 !scene_->Settings().telemetry_crash_reports &&
                                 !scene_->Settings().telemetry_session_health &&
                                 !scene_->Settings().telemetry_performance_traces &&
                                 !scene_->Settings().telemetry_product_usage &&
                                 scene_->Settings().privacy_policy_version == 0 &&
#if defined(__APPLE__)
                                 !scene_->Settings().show_metal_hud &&
#endif
                                 scene_->Settings().console_text_scale == 100;
    if (!cancel_is_clean) {
      wxPrintf("FAIL: Cancel applied RPC or telemetry settings\n");
      exit_code_ = 1;
    }

    // Save persists updated settings and keeps the gRPC server running.
    OpenDialog(Mode::kSave);
    const EditorSettings& settings = scene_->Settings();
    if (!settings.rpc_enabled || settings.rpc_port != 50153 ||
        !settings.rpc_ephemeral || settings.rpc_allow_edits ||
        !settings.telemetry_crash_reports ||
        settings.telemetry_session_health ||
        !settings.telemetry_performance_traces ||
        settings.telemetry_product_usage ||
        settings.privacy_policy_version != Sentry::kCurrentPrivacyPolicyVersion ||
        settings.console_text_scale != 160
#if defined(__APPLE__)
        || !settings.show_metal_hud
#endif
    ) {
      wxPrintf("FAIL: Save did not persist the preferences settings\n");
      exit_code_ = 1;
    }
    if (scene_->Rpc().Url().find("127.0.0.1") == std::string::npos) {
      wxPrintf("FAIL: the RPC host URL is missing\n");
      exit_code_ = 1;
    }
    wxPrintf("rpc prefs dialog: %s\n", exit_code_ == 0 ? "ok" : "failed");
  }

  void FillAndClose() {
    wxDialog* dialog = FindPrefsDialog();
    if (!dialog) {
      wxPrintf("FAIL: the dialog did not appear\n");
      exit_code_ = 1;
      return;
    }
    auto* notebook = FindNamed<wxNotebook>(dialog, "prefs_notebook");
    if (!notebook) {
      wxPrintf("FAIL: the preferences notebook is missing\n");
      exit_code_ = 1;
      return;
    }
    if (notebook->GetPageCount() != 4) {
      wxPrintf(
          "FAIL: expected General, CLI / gRPC, Updates, and Privacy & "
          "Telemetry tabs\n");
      exit_code_ = 1;
    }
    auto* crash_cb =
        FindNamed<wxCheckBox>(dialog, "editor_telemetry_crash_reports");
    auto* session_cb =
        FindNamed<wxCheckBox>(dialog, "editor_telemetry_session_health");
    auto* traces_cb =
        FindNamed<wxCheckBox>(dialog, "editor_telemetry_performance_traces");
    auto* usage_cb =
        FindNamed<wxCheckBox>(dialog, "editor_telemetry_product_usage");
    if (!crash_cb || !session_cb || !traces_cb || !usage_cb) {
      wxPrintf("FAIL: one or more editor telemetry checkboxes are missing\n");
      exit_code_ = 1;
    } else {
      crash_cb->SetValue(true);
      session_cb->SetValue(false);
      traces_cb->SetValue(true);
      usage_cb->SetValue(false);
    }
    auto* console_scale = FindNamed<wxSlider>(dialog, "console_text_scale");
    if (!console_scale) {
      wxPrintf("FAIL: the console text scale slider is missing\n");
      exit_code_ = 1;
      dialog->EndModal(wxID_CANCEL);
      return;
    }
    console_scale->SetValue(160);
#if defined(__APPLE__)
    auto* metal_hud = FindNamed<wxCheckBox>(dialog, "show_metal_hud");
    if (!metal_hud) {
      wxPrintf("FAIL: the Metal HUD checkbox is missing\n");
      exit_code_ = 1;
      dialog->EndModal(wxID_CANCEL);
      return;
    }
    metal_hud->SetValue(true);
#endif
    notebook->SetSelection(1);
    if (notebook->GetSelection() != 1) {
      wxPrintf("FAIL: could not switch to the CLI / gRPC tab\n");
      exit_code_ = 1;
    }

    if (!FindNamed<wxCheckBox>(dialog, "rpc_enable") ||
        !FindNamed<wxSpinCtrl>(dialog, "rpc_port") ||
        !FindNamed<wxCheckBox>(dialog, "rpc_ephemeral") ||
        !FindNamed<wxChoice>(dialog, "rpc_access") ||
        !FindNamed<wxTextCtrl>(dialog, "rpc_endpoint")) {
      wxPrintf("FAIL: the CLI / gRPC tab controls are missing\n");
      exit_code_ = 1;
      dialog->EndModal(wxID_CANCEL);
      return;
    }

    if (auto* enable = FindNamed<wxCheckBox>(dialog, "rpc_enable")) {
      enable->SetValue(pending_mode_ == Mode::kSave);
    }
    if (auto* port = FindNamed<wxSpinCtrl>(dialog, "rpc_port")) {
      port->SetValue(50153);
    }
    if (auto* ephemeral = FindNamed<wxCheckBox>(dialog, "rpc_ephemeral")) {
      ephemeral->SetValue(pending_mode_ == Mode::kSave);
    }
    if (auto* access = FindNamed<wxChoice>(dialog, "rpc_access")) {
      access->SetSelection(0);  // Read-Only (differs from default Allow Edits)
    }

    dialog->EndModal(pending_mode_ == Mode::kSave ? wxID_OK : wxID_CANCEL);
  }

  Mode pending_mode_ = Mode::kCancel;
  std::unique_ptr<EditorScene> scene_;
  wxFrame* frame_ = nullptr;
  fs::path config_dir_;
  std::string previous_xdg_;
  bool had_xdg_ = false;
  int exit_code_ = 0;
};

}  // namespace

wxIMPLEMENT_APP(RpcPrefsSmokeApp);
