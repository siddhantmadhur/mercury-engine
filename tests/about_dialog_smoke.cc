// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <wx/button.h>
#include <wx/dialog.h>
#include <wx/listctrl.h>
#include <wx/notebook.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/wx.h>

#include "dialogs.h"
#include "version.h"

namespace {

using namespace Mercury::EditorUI;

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

wxDialog* FindAboutDialog() {
  for (wxWindow* window : wxTopLevelWindows) {
    auto* dialog = dynamic_cast<wxDialog*>(window);
    if (dialog && dialog->GetName() == "about_dialog") return dialog;
  }
  return nullptr;
}

class AboutDialogSmokeApp : public wxApp {
 public:
  bool OnInit() override {
    frame_ = new wxFrame(nullptr, wxID_ANY, "About dialog smoke");
    frame_->Show(true);
    SetTopWindow(frame_);

    CallAfter([this]() {
      Run();
      ExitMainLoop();
    });
    return true;
  }

  int OnExit() override {
    frame_ = nullptr;
    return exit_code_;
  }

 private:
  void Run() {
    CallAfter([this]() { InspectAndClose(); });
    ShowAboutDialog(frame_);
    wxPrintf("about dialog: %s\n", exit_code_ == 0 ? "ok" : "failed");
  }

  void InspectAndClose() {
    wxDialog* dialog = FindAboutDialog();
    if (!dialog) {
      wxPrintf("FAIL: about_dialog did not appear\n");
      exit_code_ = 1;
      return;
    }
    auto* version_lbl = FindNamed<wxStaticText>(dialog, "about_version_text");
    auto* notebook = FindNamed<wxNotebook>(dialog, "about_notebook");
    auto* engine_lbl = FindNamed<wxStaticText>(dialog, "about_engine_version");
    auto* credits_list = FindNamed<wxListCtrl>(dialog, "about_credits_list");
    auto* credit_details =
        FindNamed<wxTextCtrl>(dialog, "about_credit_details");
    auto* copy_btn = FindNamed<wxButton>(dialog, "about_copy_btn");
    if (!version_lbl || !notebook || !engine_lbl || !credits_list ||
        !credit_details || !copy_btn) {
      wxPrintf("FAIL: about dialog controls are missing\n");
      exit_code_ = 1;
      dialog->EndModal(wxID_OK);
      return;
    }
    if (notebook->GetPageCount() != 2 || credits_list->GetItemCount() < 10) {
      wxPrintf("FAIL: expected 2 tabs and third-party credits rows\n");
      exit_code_ = 1;
    }
    notebook->SetSelection(1);
    if (credit_details->GetValue().IsEmpty()) {
      wxPrintf("FAIL: expected credit details to be populated\n");
      exit_code_ = 1;
    }
    if (engine_lbl->GetLabel() != MERCURY_VERSION_STRING) {
      wxPrintf("FAIL: expected engine version '%s', got '%s'\n",
               MERCURY_VERSION_STRING,
               engine_lbl->GetLabel().ToStdString().c_str());
      exit_code_ = 1;
    }
    if (auto* commit_lbl = FindNamed<wxStaticText>(dialog, "about_commit")) {
      if (commit_lbl->GetFont().GetPointSize() !=
          engine_lbl->GetFont().GetPointSize()) {
        wxPrintf("FAIL: commit font size (%d) != body font size (%d)\n",
                 commit_lbl->GetFont().GetPointSize(),
                 engine_lbl->GetFont().GetPointSize());
        exit_code_ = 1;
      }
    }
    dialog->EndModal(wxID_OK);
  }

  wxFrame* frame_ = nullptr;
  int exit_code_ = 0;
};

}  // namespace

wxIMPLEMENT_APP(AboutDialogSmokeApp);
