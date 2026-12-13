// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "dialogs.h"

#include "debugger/crash_reporter.h"
#include "debugger/sentry_reporting.h"
#include "os/process.h"

#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/clipbrd.h>
#include <wx/dataobj.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/image.h>
#include <wx/listctrl.h>
#include <wx/msgdlg.h>
#include <wx/notebook.h>
#include <wx/panel.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/statbmp.h>
#include <wx/statbox.h>
#include <wx/statline.h>
#include <wx/timer.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>

#include "cmake_build.h"
#include "editor_icons.h"
#include "os/filesystem.h"
#include "project_trust.h"
#include "scripting/type_registry.h"
#include "templates.h"
#include "updater.h"
#include "version.h"
#include "wx_theme.h"

namespace Mercury::EditorUI {

namespace fs = std::filesystem;

namespace {

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}

}  // namespace

std::optional<std::string> PromptTextDialog(wxWindow* parent,
                                            const wxString& title,
                                            const wxString& label,
                                            const wxString& initial_value,
                                            const wxString& confirm_label) {
  wxDialog dlg(parent, wxID_ANY, title, wxDefaultPosition, wxSize(420, -1));
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* lbl = new wxStaticText(&dlg, wxID_ANY, label);
  root->Add(lbl, 0, wxLEFT | wxRIGHT | wxTOP, 14);

  auto* input = new wxTextCtrl(&dlg, wxID_ANY, initial_value, wxDefaultPosition,
                               wxDefaultSize, wxTE_PROCESS_ENTER);
  root->Add(input, 0, wxEXPAND | wxALL, 14);
  input->SetSelection(-1, -1);
  input->SetFocus();

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* ok = new wxButton(&dlg, wxID_OK, confirm_label);
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  ok->SetDefault();
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  input->Bind(wxEVT_TEXT_ENTER, [&](wxCommandEvent&) {
    if (!input->GetValue().Strip(wxString::both).IsEmpty()) {
      dlg.EndModal(wxID_OK);
    }
  });

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(420, dlg.GetSize().y));
  dlg.CenterOnParent();
  if (dlg.ShowModal() != wxID_OK) return std::nullopt;
  wxString val = input->GetValue().Strip(wxString::both);
  if (val.IsEmpty()) return std::nullopt;
  return val.ToStdString();
}

namespace {

const char* ScriptKindLabel(Templates::ScriptKind kind) {
  switch (kind) {
    case Templates::ScriptKind::kCppBehaviour:
      return "C++ Behaviour";
    case Templates::ScriptKind::kCppSystem:
      return "C++ System";
    case Templates::ScriptKind::kCppEditorSystem:
      return "C++ Editor System";
  }
  return "C++ Behaviour";
}

}  // namespace

std::optional<NewScriptRequest> ShowNewScriptDialog(
    wxWindow* parent, EditorScene& scene,
    const std::vector<Templates::ScriptKind>& allowed_kinds) {
  auto project = scene.GetProject();
  if (!project) return std::nullopt;
  const fs::path root = project->GetRoot();
  const EditorSettings& settings = scene.Settings();

  std::vector<Templates::ScriptKind> choices;
  if (allowed_kinds.empty()) {
    choices = {Templates::ScriptKind::kCppBehaviour,
               Templates::ScriptKind::kCppSystem,
               Templates::ScriptKind::kCppEditorSystem};
  } else {
    choices = allowed_kinds;
  }
  if (choices.empty()) return std::nullopt;

  int initial = 0;
  for (size_t i = 0; i < choices.size(); i++) {
    if (choices[i] == settings.new_script_kind) {
      initial = static_cast<int>(i);
      break;
    }
  }

  wxDialog dlg(parent, wxID_ANY, "New Script", wxDefaultPosition,
               wxSize(500, -1));
  dlg.SetName("new_script_dialog");
  auto* root_sizer = new wxBoxSizer(wxVERTICAL);

  root_sizer->Add(new wxStaticText(&dlg, wxID_ANY, "Kind:"), 0,
                  wxLEFT | wxRIGHT | wxTOP, 14);
  auto* kind = new wxChoice(&dlg, wxID_ANY);
  kind->SetName("script_kind");
  for (Templates::ScriptKind choice : choices) {
    kind->Append(wxString::FromUTF8(ScriptKindLabel(choice)));
  }
  kind->SetSelection(initial);
  if (choices.size() == 1) kind->Disable();
  root_sizer->Add(kind, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);

  auto* name_lbl = new wxStaticText(&dlg, wxID_ANY, "Class Name (C++):");
  root_sizer->Add(name_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 14);

  auto* input = new wxTextCtrl(&dlg, wxID_ANY, wxEmptyString, wxDefaultPosition,
                               wxDefaultSize, wxTE_PROCESS_ENTER);
  input->SetName("script_class_name");
  root_sizer->Add(input, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);

  auto* preview =
      new wxStaticText(&dlg, wxID_ANY, "Enter a valid C++ class name");
  // Room for "Will create:" plus a header and a source path, so the live
  // preview does not grow the dialog line by line.
  preview->SetMinSize(wxSize(-1, 62));
  preview->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  root_sizer->Add(preview, 0, wxLEFT | wxRIGHT | wxTOP, 8);

  auto* open_after = new wxCheckBox(&dlg, wxID_ANY, "Open after creating");
  open_after->SetName("script_open_after");
  open_after->SetValue(settings.open_script_after_create);
  root_sizer->Add(open_after, 0, wxLEFT | wxRIGHT | wxTOP, 10);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* ok = new wxButton(&dlg, wxID_OK, "Create");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  ok->Enable(false);
  ok->SetDefault();
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root_sizer->Add(btns, 0, wxEXPAND | wxALL, 14);

  auto selected_kind = [&]() {
    const int sel = kind->GetSelection();
    if (sel < 0 || static_cast<size_t>(sel) >= choices.size()) {
      return choices.front();
    }
    return choices[static_cast<size_t>(sel)];
  };

  auto update = [&]() {
    const Templates::ScriptKind chosen = selected_kind();
    name_lbl->SetLabel("Class Name (C++):");
    name_lbl->GetParent()->Layout();

    const std::string name = input->GetValue().ToStdString();
    auto show_message = [&](const wxString& text, bool error) {
      preview->SetLabel(text);
      preview->SetForegroundColour(
          error ? wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT)
                : wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
      preview->SetFont(error ? dlg.GetFont().Bold() : dlg.GetFont());
      preview->GetParent()->Layout();
    };

    if (name.empty()) {
      ok->Enable(false);
      show_message("Enter a valid C++ class name", false);
      return;
    }
    const std::string reason = Templates::ValidateScriptName(name, chosen);
    if (!reason.empty()) {
      ok->Enable(false);
      show_message(wxString::FromUTF8(reason), true);
      return;
    }
    const ProjectLayout& layout = project->GetLayout();
    std::string folder_error;
    if (os::EnsureProjectContentDir(
            root, Templates::ScriptKindFolder(chosen, layout), &folder_error)
            .empty()) {
      ok->Enable(false);
      show_message(wxString::FromUTF8(folder_error), true);
      return;
    }

    auto relative = [&](const fs::path& file) {
      std::error_code rel_ec;
      const fs::path rel = fs::relative(file, root, rel_ec);
      return (rel_ec ? file.filename() : rel).generic_string();
    };

    const Templates::ScriptPaths paths =
        Templates::GetScriptPaths(root, chosen, name, layout);
    std::error_code ec;
    for (const fs::path& file : {paths.header, paths.source}) {
      if (file.empty()) continue;
      if (fs::symlink_status(file, ec).type() != fs::file_type::not_found) {
        ok->Enable(false);
        show_message(wxString::FromUTF8("Already exists: " + relative(file) +
                                        " (choose another name)"),
                     true);
        return;
      }
    }

    wxString text = "Will create:";
    for (const fs::path& file : {paths.header, paths.source}) {
      if (file.empty()) continue;
      text += "\n  " + wxString::FromUTF8(relative(file));
    }
    if (!Templates::IsEditorSystem(chosen) &&
        project->GetBuildTarget().empty()) {
      text += "\n\nWill set [build] target = " +
              wxString::FromUTF8(Templates::ToTargetName(project->GetName())) +
              " so Play builds this project.";
    }
    ok->Enable(true);
    show_message(text, false);
  };

  kind->Bind(wxEVT_CHOICE, [&](wxCommandEvent&) { update(); });
  input->Bind(wxEVT_TEXT, [&](wxCommandEvent&) { update(); });
  input->Bind(wxEVT_TEXT_ENTER, [&](wxCommandEvent&) {
    if (ok->IsEnabled()) dlg.EndModal(wxID_OK);
  });
  update();
  input->SetFocus();

  dlg.SetSizerAndFit(root_sizer);
  dlg.SetSize(wxSize(500, dlg.GetSize().y));
  dlg.CenterOnParent();
  if (dlg.ShowModal() != wxID_OK) return std::nullopt;

  NewScriptRequest request;
  request.kind = selected_kind();
  request.class_name = input->GetValue().Strip(wxString::both).ToStdString();
  request.open_after_create = open_after->GetValue();
  return request;
}

bool EnsureNativeProjectTrusted(wxWindow* parent, EditorScene& scene) {
  auto project = scene.GetProject();
  if (!project || project->GetBuildTarget().empty()) return true;
  const fs::path root = project->GetRoot();
  EditorSettings& settings = scene.Settings();
  if (!settings.HasProjectTrustDecision(root)) {
    wxMessageDialog dialog(
        parent,
        "This project builds and runs C++ code from its own folder. Only "
        "trust projects you wrote or obtained from a source you trust.",
        "Trust Project?", wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
    dialog.SetYesNoLabels("Trust and Continue", "Cancel");
    if (dialog.ShowModal() != wxID_YES) return false;
    SetProjectTrust(settings, root, true, scene.ConsoleRef());
  }
  if (!settings.IsProjectTrusted(root)) {
    wxMessageBox(
        "This project is marked as not trusted. Change the decision in "
        "Project > Trust Editor Systems.",
        "Mercury", wxOK | wxICON_WARNING, parent);
    return false;
  }
  return true;
}

bool ShowReleaseBuildDialog(wxWindow* parent, EditorScene& scene,
                            ReleaseBuild::Target initial_target) {
  auto project = scene.GetProject();
  if (!project) return false;
  if (!EnsureNativeProjectTrusted(parent, scene)) return false;

  wxInitAllImageHandlers();

  wxDialog dlg(parent, wxID_ANY, "Build & Package Game", wxDefaultPosition,
               wxSize(560, -1));
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* desc = new wxStaticText(
      &dlg, wxID_ANY,
      "Packages the Release player, compiled engine materials, and packed "
      "project assets for distribution on macOS, Linux, or WebAssembly.");
  desc->Wrap(520);
  root->Add(desc, 0, wxLEFT | wxRIGHT | wxTOP, 14);

  auto target_to_index = [](ReleaseBuild::Target t) {
    switch (t) {
      case ReleaseBuild::Target::kMacOS:
        return 0;
      case ReleaseBuild::Target::kLinux:
        return 1;
      case ReleaseBuild::Target::kWeb:
        return 2;
    }
    return 0;
  };
  auto index_to_target = [](int idx) {
    switch (idx) {
      case 0:
        return ReleaseBuild::Target::kMacOS;
      case 1:
        return ReleaseBuild::Target::kLinux;
      case 2:
        return ReleaseBuild::Target::kWeb;
    }
    return ReleaseBuild::DefaultHostTarget();
  };

  auto* grid = new wxFlexGridSizer(2, 8, 10);
  grid->AddGrowableCol(1, 1);

  auto* target_lbl = new wxStaticText(&dlg, wxID_ANY, "Target Platform:");
  wxArrayString target_choices;
  target_choices.Add("macOS (.app Bundle)");
  target_choices.Add("Linux (Application Folder)");
  target_choices.Add("Web (WebAssembly)");
  auto* target_choice = new wxChoice(&dlg, wxID_ANY, wxDefaultPosition,
                                     wxDefaultSize, target_choices);
  target_choice->SetSelection(target_to_index(initial_target));

  ReleaseBuild::Target current_target = initial_target;
  std::string initial_out = project->GetBuildOutput();
  const std::string host_default = ReleaseBuild::DefaultOutput(*project);
  const std::string target_default =
      ReleaseBuild::DefaultOutput(*project, initial_target);
  if (initial_out.empty() ||
      (initial_target != ReleaseBuild::DefaultHostTarget() &&
       (initial_out == host_default ||
        initial_out == ("Builds/" + project->GetName())))) {
    initial_out = target_default;
  }

  auto* out_lbl = new wxStaticText(&dlg, wxID_ANY, "Output Folder:");
  auto* out_row = new wxBoxSizer(wxHORIZONTAL);
  auto* out_ctrl =
      new wxTextCtrl(&dlg, wxID_ANY, wxString::FromUTF8(initial_out));
  auto* browse = new wxButton(&dlg, wxID_ANY, "Browse...");
  out_row->Add(out_ctrl, 1, wxEXPAND | wxRIGHT, 6);
  out_row->Add(browse, 0);

  auto* pack_lbl = new wxStaticText(&dlg, wxID_ANY, "Pack Split Size:");
  wxArrayString pack_choices;
  int pack_sel = 0;
  for (size_t i = 0; i < EditorScene::kNumPackSizes; ++i) {
    pack_choices.Add(EditorScene::kPackSizes[i].label);
    if (EditorScene::kPackSizes[i].megabytes == scene.Settings().pack_size_mb) {
      pack_sel = static_cast<int>(i);
    }
  }
  auto* pack_choice = new wxChoice(&dlg, wxID_ANY, wxDefaultPosition,
                                   wxDefaultSize, pack_choices);
  pack_choice->SetSelection(pack_sel);

  auto* comp_lbl = new wxStaticText(&dlg, wxID_ANY, "Compression:");
  wxArrayString comp_choices;
  int comp_sel = 2;  // Balanced
  for (size_t i = 0; i < EditorScene::kNumPackCompressions; ++i) {
    comp_choices.Add(EditorScene::kPackCompressions[i].label);
    if (EditorScene::kPackCompressions[i].id ==
        scene.Settings().pack_compression) {
      comp_sel = static_cast<int>(i);
    }
  }
  auto* comp_choice = new wxChoice(&dlg, wxID_ANY, wxDefaultPosition,
                                   wxDefaultSize, comp_choices);
  comp_choice->SetSelection(comp_sel);

  auto* referenced_check = new wxCheckBox(
      &dlg, wxID_ANY, "Pack only referenced assets (recommended)");
  referenced_check->SetValue(!scene.Settings().pack_all_files);
  referenced_check->SetToolTip(
      "Walk maps, prefabs, UI, models, and C++ res:// literals starting from "
      "the .mproj instead of packing unused files in the project folder.");

  auto* archive_check = new wxCheckBox(
      &dlg, wxID_ANY, "Create distributable archive (.zip / .tar.gz)");
  archive_check->SetValue(true);

  grid->Add(target_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(target_choice, 1, wxEXPAND);
  grid->Add(out_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(out_row, 1, wxEXPAND);
  grid->Add(pack_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(pack_choice, 1, wxEXPAND);
  grid->Add(comp_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(comp_choice, 1, wxEXPAND);
  grid->AddSpacer(0);
  grid->Add(referenced_check, 0, wxALIGN_CENTER_VERTICAL);
  grid->AddSpacer(0);
  grid->Add(archive_check, 0, wxALIGN_CENTER_VERTICAL);
  root->Add(grid, 0, wxEXPAND | wxALL, 14);

  auto* target_note = new wxStaticText(&dlg, wxID_ANY, "");
  target_note->SetForegroundColour(wxColour(205, 160, 70));
  root->Add(target_note, 0, wxLEFT | wxRIGHT | wxBOTTOM, 10);

  const auto update_target_note = [=](ReleaseBuild::Target t) {
#if !defined(__linux__)
    if (t == ReleaseBuild::Target::kLinux) {
      target_note->SetLabel(
          "Note: Compiling native Linux binaries requires running on a Linux "
          "host.");
      target_note->Show();
      return;
    }
#endif
#if !defined(__APPLE__)
    if (t == ReleaseBuild::Target::kMacOS) {
      target_note->SetLabel(
          "Note: Packaging macOS .app bundles requires running on macOS.");
      target_note->Show();
      return;
    }
#endif
    if (t == ReleaseBuild::Target::kWeb) {
      target_note->SetLabel(
          "Outputs a self-contained WebGL 2 + WebAssembly bundle (index.html, "
          ".wasm, .js, .mpack).");
      target_note->Show();
      return;
    }
    target_note->Hide();
  };
  update_target_note(initial_target);

  // Package metadata, persisted in the project's [package] section.
  auto* meta_box = new wxStaticBoxSizer(wxVERTICAL, &dlg, "Package Metadata");
  auto* meta_grid = new wxFlexGridSizer(2, 8, 10);
  meta_grid->AddGrowableCol(1, 1);
  wxWindow* mbox = meta_box->GetStaticBox();

  auto* title_ctrl = new wxTextCtrl(
      mbox, wxID_ANY, wxString::FromUTF8(project->GetPackageTitle()));
  auto* publisher_ctrl = new wxTextCtrl(
      mbox, wxID_ANY, wxString::FromUTF8(project->GetPackagePublisher()));
  auto* version_ctrl = new wxTextCtrl(
      mbox, wxID_ANY, wxString::FromUTF8(project->GetPackageVersion()));
  auto* bundle_id_ctrl = new wxTextCtrl(
      mbox, wxID_ANY, wxString::FromUTF8(project->GetPackageBundleId()));
  auto* desc_ctrl = new wxTextCtrl(
      mbox, wxID_ANY, wxString::FromUTF8(project->GetPackageDescription()));

  auto* icon_row = new wxBoxSizer(wxHORIZONTAL);
  auto* icon_preview = new wxStaticBitmap(mbox, wxID_ANY, wxBitmap(24, 24),
                                          wxDefaultPosition, wxSize(24, 24));
  auto* icon_ctrl = new wxTextCtrl(
      mbox, wxID_ANY, wxString::FromUTF8(project->GetPackageIcon()));
  auto* icon_browse = new wxButton(mbox, wxID_ANY, "Browse...");
  icon_row->Add(icon_preview, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  icon_row->Add(icon_ctrl, 1, wxEXPAND | wxRIGHT, 6);
  icon_row->Add(icon_browse, 0);

  const auto refresh_icon_preview = [=]() {
    const std::string raw = icon_ctrl->GetValue().ToStdString();
    const fs::path resolved = raw.empty() ? fs::path() : project->Resolve(raw);
    std::error_code ec;
    if (!resolved.empty() && fs::is_regular_file(resolved, ec)) {
      wxLogNull no_log;
      wxImage img(wxString::FromUTF8(resolved.string()));
      if (img.IsOk()) {
        img.Rescale(24, 24, wxIMAGE_QUALITY_HIGH);
        icon_preview->SetBitmap(wxBitmap(img));
        icon_preview->Show();
        return;
      }
    }
    wxBitmap empty_bmp(24, 24);
    icon_preview->SetBitmap(empty_bmp);
  };
  refresh_icon_preview();

  meta_grid->Add(new wxStaticText(mbox, wxID_ANY, "Game Title:"), 0,
                 wxALIGN_CENTER_VERTICAL);
  meta_grid->Add(title_ctrl, 1, wxEXPAND);
  meta_grid->Add(new wxStaticText(mbox, wxID_ANY, "Publisher:"), 0,
                 wxALIGN_CENTER_VERTICAL);
  meta_grid->Add(publisher_ctrl, 1, wxEXPAND);
  meta_grid->Add(new wxStaticText(mbox, wxID_ANY, "Version:"), 0,
                 wxALIGN_CENTER_VERTICAL);
  meta_grid->Add(version_ctrl, 1, wxEXPAND);
  meta_grid->Add(new wxStaticText(mbox, wxID_ANY, "Bundle ID:"), 0,
                 wxALIGN_CENTER_VERTICAL);
  meta_grid->Add(bundle_id_ctrl, 1, wxEXPAND);
  meta_grid->Add(new wxStaticText(mbox, wxID_ANY, "Description:"), 0,
                 wxALIGN_CENTER_VERTICAL);
  meta_grid->Add(desc_ctrl, 1, wxEXPAND);
  meta_grid->Add(new wxStaticText(mbox, wxID_ANY, "Icon:"), 0,
                 wxALIGN_CENTER_VERTICAL);
  meta_grid->Add(icon_row, 1, wxEXPAND);
  meta_box->Add(meta_grid, 1, wxEXPAND | wxALL, 8);
  root->Add(meta_box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  icon_ctrl->Bind(wxEVT_TEXT, [=](wxCommandEvent&) { refresh_icon_preview(); });
  icon_browse->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    wxFileDialog file_dlg(
        &dlg, "Select Game Icon",
        wxString::FromUTF8(project->GetRoot().string()), "",
        "Images (*.png;*.icns)|*.png;*.icns|All Files (*.*)|*.*",
        wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (file_dlg.ShowModal() != wxID_OK) return;
    fs::path chosen(file_dlg.GetPath().ToStdString());
    std::string res = project->ToResPath(chosen);
    if (!res.starts_with("res://")) {
      std::string dir_err;
      const fs::path assets =
          os::EnsureProjectContentDir(project->GetRoot(), "assets", &dir_err);
      if (!assets.empty()) {
        std::error_code ec;
        const fs::path icons_dir = assets / "icons";
        fs::create_directories(icons_dir, ec);
        const fs::path copied =
            os::CopyFileWithoutOverwriting(chosen, icons_dir, ec);
        if (!copied.empty()) {
          res = project->ToResPath(copied);
        }
      }
    }
    icon_ctrl->SetValue(wxString::FromUTF8(res));
    refresh_icon_preview();
  });

  // Rendering options, written to the project's [render] section.
  auto* render_box = new wxStaticBoxSizer(wxVERTICAL, &dlg, "Rendering");
  auto* render_grid = new wxFlexGridSizer(2, 10, 10);
  render_grid->AddGrowableCol(1, 1);
  wxWindow* box = render_box->GetStaticBox();

  wxArrayString aa_choices;
  aa_choices.Add("None");
  aa_choices.Add("FXAA");
  aa_choices.Add("TAA");
  auto* aa_choice =
      new wxChoice(box, wxID_ANY, wxDefaultPosition, wxDefaultSize, aa_choices);
  const std::string aa_mode = project->GetRenderAntiAliasing();
  aa_choice->SetSelection(aa_mode == "none" ? 0 : aa_mode == "fxaa" ? 1 : 2);
  aa_choice->SetToolTip(
      "TAA is the default and the best partner for FSR 1. Filament discourages "
      "running FXAA before FSR, so prefer TAA when upscaling.");

  auto* fsr_check = new wxCheckBox(box, wxID_ANY, "FSR 1 upscaling");
  fsr_check->SetValue(project->GetRenderFsr());
  fsr_check->SetToolTip(
      "Draws the scene smaller and upscales it with AMD FidelityFX Super "
      "Resolution 1. FSR 1 works best with TAA; FXAA before FSR is "
      "discouraged by Filament.");

  wxArrayString quality_choices;
  quality_choices.Add("High");
  quality_choices.Add("Ultra");
  auto* quality_choice = new wxChoice(box, wxID_ANY, wxDefaultPosition,
                                      wxDefaultSize, quality_choices);
  quality_choice->SetSelection(project->GetRenderFsrQuality() == "high" ? 0
                                                                        : 1);

  auto* scale_slider = new wxSlider(
      box, wxID_ANY,
      static_cast<int>(std::lround(project->GetRenderScale() * 100)), 50, 100,
      wxDefaultPosition, wxDefaultSize, wxSL_HORIZONTAL | wxSL_LABELS);
  auto* sharpness_slider = new wxSlider(
      box, wxID_ANY,
      static_cast<int>(std::lround(project->GetRenderFsrSharpness() * 100)), 0,
      100, wxDefaultPosition, wxDefaultSize, wxSL_HORIZONTAL | wxSL_LABELS);

  auto* quality_lbl = new wxStaticText(box, wxID_ANY, "FSR Quality:");
  auto* scale_lbl = new wxStaticText(box, wxID_ANY, "Render Scale (%):");
  auto* sharpness_lbl = new wxStaticText(box, wxID_ANY, "Sharpness (%):");
  auto* gi_check = new wxCheckBox(
      box, wxID_ANY,
      "Raytraced multi-bounce GI probe grid (.mgi on Web / auto-bake Native)");
  gi_check->SetValue(project->GetRenderGiEnabled());
  gi_check->SetToolTip(
      "Enables directional 3D Spherical Harmonics multi-bounce indirect "
      "lighting and raytraced sky occlusion under overhangs and interiors. "
      "Pre-baked .mgi files run on Metal, Vulkan, and WebGL2; native builds "
      "also auto-bake and cache on first load.");
  auto* proc_sky_check = new wxCheckBox(
      box, wxID_ANY, "Procedural physical sky (when no skybox is set)");
  proc_sky_check->SetValue(project->GetRenderProceduralSky());
  proc_sky_check->SetToolTip(
      "Generates a sun-aligned Rayleigh + Mie HDR sky dome and IBL whenever a "
      "camera clears with skybox and has no panorama texture (supported on "
      "Metal, Vulkan, and WebGL2).");
  auto* bent_normals_check =
      new wxCheckBox(box, wxID_ANY, "GTAO bent normals & specular AO");
  bent_normals_check->SetValue(project->GetRenderAoBentNormals());
  bent_normals_check->SetToolTip(
      "Uses GTAO bent normals for directional indirect lighting and specular "
      "occlusion in recessed areas (supported on Metal, Vulkan, and WebGL2).");
  auto* contact_shadows_check = new wxCheckBox(
      box, wxID_ANY, "Screen-space contact shadows (Native only)");
  contact_shadows_check->SetValue(project->GetRenderContactShadows());
  contact_shadows_check->SetToolTip(
      "Adds crisp fine-detail contact shadows on cobblestones, bollards, "
      "furniture legs, and foliage. Enabled on macOS/Windows/Linux; skipped "
      "automatically on Web builds.");
  auto* ssct_check = new wxCheckBox(
      box, wxID_ANY, "SSCT directional micro-shadows (Native only)");
  ssct_check->SetValue(project->GetRenderSsct());
  ssct_check->SetToolTip(
      "Filament Screen-Space Cone Tracing aligned to the directional sun for "
      "soft micro-occlusion. Enabled on native builds; skipped on Web.");
  auto* hq_ao_check =
      new wxCheckBox(box, wxID_ANY, "High-quality GTAO sampling (Native only)");
  hq_ao_check->SetValue(project->GetRenderHighQualityAo());
  hq_ao_check->SetToolTip(
      "Uses HIGH half-res GTAO sampling and bilateral upsampling on native "
      "builds; off by default for maximum FPS, and skipped on Web builds.");

  render_grid->Add(new wxStaticText(box, wxID_ANY, "Anti-aliasing:"), 0,
                   wxALIGN_CENTER_VERTICAL);
  render_grid->Add(aa_choice, 1, wxEXPAND);
  render_grid->AddSpacer(0);
  render_grid->Add(fsr_check, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->Add(quality_lbl, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->Add(quality_choice, 1, wxEXPAND);
  render_grid->Add(scale_lbl, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->Add(scale_slider, 1, wxEXPAND);
  render_grid->Add(sharpness_lbl, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->Add(sharpness_slider, 1, wxEXPAND);
  render_grid->Add(new wxStaticText(box, wxID_ANY, "Lighting:"), 0,
                   wxALIGN_CENTER_VERTICAL);
  render_grid->Add(gi_check, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->AddSpacer(0);
  render_grid->Add(proc_sky_check, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->AddSpacer(0);
  render_grid->Add(bent_normals_check, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->AddSpacer(0);
  render_grid->Add(contact_shadows_check, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->AddSpacer(0);
  render_grid->Add(ssct_check, 0, wxALIGN_CENTER_VERTICAL);
  render_grid->AddSpacer(0);
  render_grid->Add(hq_ao_check, 0, wxALIGN_CENTER_VERTICAL);
  render_box->Add(render_grid, 1, wxEXPAND | wxALL, 8);
  root->Add(render_box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  const auto update_fsr_controls = [=]() {
    const bool on = fsr_check->GetValue();
    quality_lbl->Enable(on);
    quality_choice->Enable(on);
    scale_lbl->Enable(on);
    scale_slider->Enable(on);
    sharpness_lbl->Enable(on);
    sharpness_slider->Enable(on);
  };
  update_fsr_controls();
  fsr_check->Bind(wxEVT_CHECKBOX,
                  [=](wxCommandEvent&) { update_fsr_controls(); });

  target_choice->Bind(wxEVT_CHOICE, [&](wxCommandEvent&) {
    const ReleaseBuild::Target next =
        index_to_target(target_choice->GetSelection());
    const std::string cur_out = out_ctrl->GetValue().ToStdString();
    const std::string prev_def =
        ReleaseBuild::DefaultOutput(*project, current_target);
    if (cur_out.empty() || cur_out == prev_def || cur_out == host_default) {
      out_ctrl->SetValue(
          wxString::FromUTF8(ReleaseBuild::DefaultOutput(*project, next)));
    }
    current_target = next;
    update_target_note(next);
    dlg.Layout();
    dlg.Fit();
  });

  browse->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    fs::path initial = project->Resolve(out_ctrl->GetValue().ToStdString());
    if (!fs::exists(initial)) initial = project->GetRoot();
    wxDirDialog dir_dlg(&dlg, "Select Build Output Folder",
                        wxString::FromUTF8(initial.string()),
                        wxDD_DEFAULT_STYLE);
    if (dir_dlg.ShowModal() == wxID_OK) {
      out_ctrl->SetValue(wxString::FromUTF8(
          project->ToResPath(dir_dlg.GetPath().ToStdString())));
    }
  });

  // Crash reporting & basic telemetry configuration, persisted in the
  // project's [crash_reporting] section (opt-in).
  auto* crash_box = new wxStaticBoxSizer(wxVERTICAL, &dlg,
                                         "Crash Reporting & Basic Telemetry");
  wxWindow* cbox = crash_box->GetStaticBox();
  auto* build_crash_cb = new wxCheckBox(
      cbox, wxID_ANY,
      "Enable Sentry error reporting & basic telemetry for this game");
  build_crash_cb->SetName("build_crash_reporting_enabled");
  build_crash_cb->SetValue(project->GetCrashReportingEnabled());
  build_crash_cb->SetToolTip(
      "Opt-in: sends crash/error reports and basic anonymous release-health "
      "telemetry. Players can also disable it with --no-crash-reporting or "
      "DO_NOT_TRACK=1.");

  auto* build_dsn_grid = new wxFlexGridSizer(2, 8, 10);
  build_dsn_grid->AddGrowableCol(1, 1);
  auto* build_dsn_lbl =
      new wxStaticText(cbox, wxID_ANY, "Sentry DSN (optional):");
  auto* build_dsn_ctrl =
      new wxTextCtrl(cbox, wxID_ANY,
                     wxString::FromUTF8(project->GetCrashReportingSentryDsn()));
  build_dsn_ctrl->SetName("build_crash_reporting_dsn");
  build_dsn_ctrl->SetHint("Leave empty to report game crashes to Mercury");
  build_dsn_grid->Add(build_dsn_lbl, 0, wxALIGN_CENTER_VERTICAL);
  build_dsn_grid->Add(build_dsn_ctrl, 1, wxEXPAND);

  auto* build_dsn_err = new wxStaticText(cbox, wxID_ANY, wxEmptyString);
  build_dsn_err->SetForegroundColour(Colors::kAxisX);
  build_dsn_err->Hide();

  crash_box->Add(build_crash_cb, 0, wxALL, 8);
  crash_box->Add(build_dsn_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);
  crash_box->Add(build_dsn_err, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);
  root->Add(crash_box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* ok = new wxButton(&dlg, wxID_OK, "Build & Package");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  ok->SetDefault();
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  auto refresh_build_crash = [&]() {
    const bool enabled = build_crash_cb->GetValue();
    build_dsn_lbl->Enable(enabled);
    build_dsn_ctrl->Enable(enabled);
    std::string raw = build_dsn_ctrl->GetValue().ToStdString();
    while (!raw.empty() &&
           std::isspace(static_cast<unsigned char>(raw.front())))
      raw.erase(raw.begin());
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())))
      raw.pop_back();
    const bool valid = !enabled || Sentry::IsValidDsn(raw);
    if (!valid) {
      build_dsn_err->SetLabel(
          "Enter a valid Sentry DSN (e.g. "
          "https://<key>@o<org>.ingest.sentry.io/<id>) "
          "or leave empty.");
      build_dsn_err->Wrap(500);
      build_dsn_err->Show();
    } else {
      build_dsn_err->Hide();
    }
    if (dlg.GetSizer()) {
      cbox->Layout();
      dlg.Layout();
      dlg.Fit();
      dlg.SetSize(wxSize(std::max(560, dlg.GetSize().x), dlg.GetSize().y));
    }
    ok->Enable(valid);
  };
  build_crash_cb->Bind(wxEVT_CHECKBOX,
                       [&](wxCommandEvent&) { refresh_build_crash(); });
  build_dsn_ctrl->Bind(wxEVT_TEXT,
                       [&](wxCommandEvent&) { refresh_build_crash(); });
  refresh_build_crash();

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(560, dlg.GetSize().y));
  dlg.CenterOnParent();
  if (dlg.ShowModal() != wxID_OK) return false;

  bool settings_dirty = false;
  const int idx = pack_choice->GetSelection();
  if (idx >= 0 && static_cast<size_t>(idx) < EditorScene::kNumPackSizes) {
    scene.Settings().pack_size_mb = EditorScene::kPackSizes[idx].megabytes;
    settings_dirty = true;
  }
  const int comp_idx = comp_choice->GetSelection();
  if (comp_idx >= 0 &&
      static_cast<size_t>(comp_idx) < EditorScene::kNumPackCompressions) {
    scene.Settings().pack_compression =
        EditorScene::kPackCompressions[comp_idx].id;
    settings_dirty = true;
  }
  scene.Settings().pack_all_files = !referenced_check->GetValue();
  settings_dirty = true;
  if (settings_dirty) scene.Settings().Save();
  project->SetPackageTitle(title_ctrl->GetValue().ToStdString());
  project->SetPackagePublisher(publisher_ctrl->GetValue().ToStdString());
  project->SetPackageVersion(version_ctrl->GetValue().ToStdString());
  project->SetPackageBundleId(bundle_id_ctrl->GetValue().ToStdString());
  project->SetPackageDescription(desc_ctrl->GetValue().ToStdString());
  project->SetPackageIcon(icon_ctrl->GetValue().ToStdString());

  static constexpr const char* kAntiAliasing[] = {"none", "fxaa", "taa"};
  const int aa_sel = aa_choice->GetSelection();
  project->SetRenderAntiAliasing(
      kAntiAliasing[aa_sel >= 0 && aa_sel < 3 ? aa_sel : 2]);
  project->SetRenderFsr(fsr_check->GetValue());
  project->SetRenderFsrQuality(quality_choice->GetSelection() == 0 ? "high"
                                                                   : "ultra");
  project->SetRenderScale(static_cast<float>(scale_slider->GetValue()) /
                          100.0f);
  project->SetRenderFsrSharpness(
      static_cast<float>(sharpness_slider->GetValue()) / 100.0f);
  project->SetRenderGiEnabled(gi_check->GetValue());
  project->SetRenderProceduralSky(proc_sky_check->GetValue());
  project->SetRenderAoBentNormals(bent_normals_check->GetValue());
  project->SetRenderContactShadows(contact_shadows_check->GetValue());
  project->SetRenderSsct(ssct_check->GetValue());
  project->SetRenderHighQualityAo(hq_ao_check->GetValue());
  const bool build_crash_enabled = build_crash_cb->GetValue();
  project->SetCrashReportingEnabled(build_crash_enabled);
  const bool build_dsn_ok = project->SetCrashReportingSentryDsn(
      build_dsn_ctrl->GetValue().ToStdString());
  if (build_crash_enabled && !build_dsn_ok) {
    wxMessageBox(
        "The custom Sentry DSN is invalid. Enter a valid Sentry DSN "
        "(e.g. https://<key>@o<org>.ingest.sentry.io/<id>) or leave it empty "
        "before building.",
        "Build & Package", wxOK | wxICON_ERROR, parent);
    return false;
  }
  if (!project->Save()) {
    wxMessageBox(
        "Could not save the build and rendering options to the "
        "project file.",
        "Build & Package", wxOK | wxICON_WARNING, parent);
  }

  ReleaseBuild::Options opts;
  opts.target = index_to_target(target_choice->GetSelection());
  opts.compression =
      EditorScene::PackCompressionFromName(scene.Settings().pack_compression);
  opts.pack_all_files = scene.Settings().pack_all_files;
  opts.create_archive = archive_check->GetValue();
  opts.max_archive_bytes = static_cast<uint64_t>(scene.Settings().pack_size_mb)
                           << 20;
  opts.metadata = ReleaseBuild::ResolveMetadata(*project);
  return scene.BuildGame(out_ctrl->GetValue().ToStdString(), opts);
}

bool ShowPreferencesDialog(wxWindow* parent, EditorScene& scene) {
  wxDialog dlg(parent, wxID_ANY, "Editor Settings", wxDefaultPosition,
               wxSize(640, -1), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  dlg.SetName("preferences_dialog");
  auto* root = new wxBoxSizer(wxVERTICAL);
  auto* notebook = new wxNotebook(&dlg, wxID_ANY);
  notebook->SetName("prefs_notebook");

  // ---- General tab: the previous settings page, behaviour unchanged. ----
  auto* general = new wxPanel(notebook);
  auto* general_box = new wxBoxSizer(wxVERTICAL);

  auto* grid = new wxFlexGridSizer(2, 10, 12);
  grid->AddGrowableCol(1, 1);

  auto* ed_lbl = new wxStaticText(general, wxID_ANY, "External Script Editor:");
  auto* ed_ctrl = new wxTextCtrl(
      general, wxID_ANY, wxString::FromUTF8(scene.Settings().external_editor));
  ed_ctrl->SetToolTip(
      "Command template with {project} and {file} placeholders. Leave empty "
      "for system default app.");

  auto* preset_lbl = new wxStaticText(general, wxID_ANY, "Presets:");
  auto* preset_row = new wxBoxSizer(wxHORIZONTAL);
  auto add_preset = [&](const char* name, const char* cmd) {
    auto* btn = new wxButton(general, wxID_ANY, name);
    ApplyButtonPadding(btn, 8);
    btn->Bind(wxEVT_BUTTON,
              [ed_ctrl, cmd](wxCommandEvent&) { ed_ctrl->SetValue(cmd); });
    preset_row->Add(btn, 0, wxRIGHT, 6);
  };
  add_preset("System Default", "");
  add_preset("VS Code", "code {project} {file}");
  add_preset("Neovim", "nvim {file}");
  add_preset("Sublime", "subl {project} {file}");

  auto* console_scale_lbl =
      new wxStaticText(general, wxID_ANY, "Console Text Scale:");
  auto* console_scale_row = new wxBoxSizer(wxHORIZONTAL);
  const int initial_console_scale = std::clamp(
      scene.Settings().console_text_scale, EditorSettings::kMinConsoleTextScale,
      EditorSettings::kMaxConsoleTextScale);
  auto* console_scale_slider =
      new wxSlider(general, wxID_ANY, initial_console_scale,
                   EditorSettings::kMinConsoleTextScale,
                   EditorSettings::kMaxConsoleTextScale, wxDefaultPosition,
                   wxDefaultSize, wxSL_HORIZONTAL);
  console_scale_slider->SetName("console_text_scale");
  console_scale_slider->SetToolTip(
      "Scales the Console panel font size (50% - 300%). Increase this on "
      "macOS if console output looks small.");
  auto* console_scale_val = new wxStaticText(
      general, wxID_ANY, wxString::Format("%d%%", initial_console_scale));
  console_scale_val->SetMinSize(
      wxSize(console_scale_val->GetTextExtent("300%").x + 6, -1));
  auto* console_scale_reset = new wxButton(general, wxID_ANY, "Reset");
  ApplyButtonPadding(console_scale_reset, 6);
  console_scale_row->Add(console_scale_slider, 1, wxALIGN_CENTER_VERTICAL);
  console_scale_row->Add(console_scale_val, 0,
                         wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 8);
  console_scale_row->Add(console_scale_reset, 0, wxALIGN_CENTER_VERTICAL);
  console_scale_slider->Bind(
      wxEVT_SLIDER, [console_scale_slider, console_scale_val](wxCommandEvent&) {
        console_scale_val->SetLabel(
            wxString::Format("%d%%", console_scale_slider->GetValue()));
      });
  console_scale_reset->Bind(
      wxEVT_BUTTON, [console_scale_slider, console_scale_val](wxCommandEvent&) {
        console_scale_slider->SetValue(100);
        console_scale_val->SetLabel("100%");
      });

#if defined(__APPLE__)
  auto* hud_lbl = new wxStaticText(general, wxID_ANY, "Metal Performance HUD:");
  auto* hud_check = new wxCheckBox(general, wxID_ANY,
                                   "Show Metal Performance HUD when playing");
  hud_check->SetName("show_metal_hud");
  hud_check->SetValue(scene.Settings().show_metal_hud);
  hud_check->SetToolTip(
      "Sets MTL_HUD_ENABLED=1 for the launched game process on Play, showing "
      "Metal's FPS, GPU, and memory statistics overlay on macOS.");
#endif

  auto* git_exe_lbl = new wxStaticText(general, wxID_ANY, "Git Executable:");
  auto* git_exe_ctrl = new wxTextCtrl(
      general, wxID_ANY, wxString::FromUTF8(scene.Settings().git_executable));
  git_exe_ctrl->SetName("git_executable");
  git_exe_ctrl->SetHint("git (from PATH)");

  auto* lore_exe_lbl = new wxStaticText(general, wxID_ANY, "Lore Executable:");
  auto* lore_exe_ctrl = new wxTextCtrl(
      general, wxID_ANY, wxString::FromUTF8(scene.Settings().lore_executable));

  auto* lore_srv_lbl = new wxStaticText(general, wxID_ANY, "Lore Server URL:");
  auto* lore_srv_ctrl = new wxTextCtrl(
      general, wxID_ANY, wxString::FromUTF8(scene.Settings().lore_server));

  grid->Add(ed_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(ed_ctrl, 1, wxEXPAND);
  grid->Add(preset_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(preset_row, 1, wxEXPAND);
  grid->Add(console_scale_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(console_scale_row, 1, wxEXPAND);
#if defined(__APPLE__)
  if (hud_check) {
    grid->Add(hud_lbl, 0, wxALIGN_CENTER_VERTICAL);
    grid->Add(hud_check, 0);
  }
#endif
  grid->Add(git_exe_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(git_exe_ctrl, 1, wxEXPAND);
  grid->Add(lore_exe_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(lore_exe_ctrl, 1, wxEXPAND);
  grid->Add(lore_srv_lbl, 0, wxALIGN_CENTER_VERTICAL);
  grid->Add(lore_srv_ctrl, 1, wxEXPAND);
  general_box->Add(grid, 0, wxEXPAND | wxALL, 14);

  general->SetSizer(general_box);
  notebook->AddPage(general, "General");

  // ---- CLI / gRPC tab: the local gRPC server for the `mercury` CLI. ----
  auto* rpc = new wxPanel(notebook);
  auto* rpc_box = new wxBoxSizer(wxVERTICAL);

  auto* enable_check =
      new wxCheckBox(rpc, wxID_ANY, "Enable CLI / gRPC server");
  enable_check->SetName("rpc_enable");
  enable_check->SetValue(scene.Settings().rpc_enabled);
  enable_check->SetToolTip(
      "Exposes the open project to the `mercury` CLI over a local gRPC "
      "tunnel (127.0.0.1). The server runs while the editor is open.");

  auto* rpc_grid = new wxFlexGridSizer(2, 8, 10);
  rpc_grid->AddGrowableCol(1, 1);

  auto* port_lbl = new wxStaticText(rpc, wxID_ANY, "Port:");
  auto* port_row = new wxBoxSizer(wxHORIZONTAL);
  auto* port_ctrl = new wxSpinCtrl(
      rpc, wxID_ANY, "49152", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS,
      1024, 65535, std::clamp(scene.Settings().rpc_port, 1024, 65535));
  port_ctrl->SetName("rpc_port");
  port_ctrl->SetToolTip("Fixed port for the local gRPC server.");
  auto* ephemeral_check =
      new wxCheckBox(rpc, wxID_ANY, "Pick a free port automatically");
  ephemeral_check->SetName("rpc_ephemeral");
  ephemeral_check->SetValue(scene.Settings().rpc_ephemeral);
  ephemeral_check->SetToolTip(
      "The server picks an unused port each time it starts; the fixed Port "
      "value is ignored. Ports below 1024 are never used.");
  port_row->Add(port_ctrl, 0, wxRIGHT, 8);
  port_row->Add(ephemeral_check, 0, wxALIGN_CENTER_VERTICAL);

  auto* access_lbl = new wxStaticText(rpc, wxID_ANY, "Access Mode:");
  auto* access_choice = new wxChoice(rpc, wxID_ANY);
  access_choice->SetName("rpc_access");
  access_choice->Append("Read-Only");
  access_choice->Append("Allow Scene Edits");
  access_choice->SetSelection(scene.Settings().rpc_allow_edits ? 1 : 0);
  access_choice->SetToolTip(
      "Allow Scene Edits lets the `mercury` CLI create and change scene "
      "nodes, build scripts, and run Play sessions.");

  rpc_grid->Add(port_lbl, 0, wxALIGN_CENTER_VERTICAL);
  rpc_grid->Add(port_row, 1, wxEXPAND);
  rpc_grid->Add(access_lbl, 0, wxALIGN_CENTER_VERTICAL);
  rpc_grid->Add(access_choice, 1, wxEXPAND);

  auto* status = new wxStaticText(rpc, wxID_ANY, wxEmptyString);
  status->SetName("rpc_status");
  status->SetMinSize(wxSize(-1, status->GetCharHeight() + 4));

  auto* url_ctrl =
      new wxTextCtrl(rpc, wxID_ANY, wxEmptyString, wxDefaultPosition,
                     wxDefaultSize, wxTE_READONLY);
  url_ctrl->SetName("rpc_endpoint");
  url_ctrl->SetToolTip(
      "The gRPC endpoint URL. With \"Pick a free port automatically\", the "
      "port is chosen when the server starts.");
  auto* url_copy = new wxButton(rpc, wxID_ANY, "Copy");
  auto* url_row = new wxBoxSizer(wxHORIZONTAL);
  url_row->Add(url_ctrl, 1, wxEXPAND | wxRIGHT, 6);
  url_row->Add(url_copy, 0, wxALIGN_CENTER_VERTICAL);

  auto copy_text = [](const wxString& text) {
    if (wxTheClipboard->Open()) {
      wxTheClipboard->SetData(new wxTextDataObject(text));
      wxTheClipboard->Flush();
      wxTheClipboard->Close();
    }
  };
  url_copy->Bind(wxEVT_BUTTON, [url_ctrl, copy_text](wxCommandEvent&) {
    copy_text(url_ctrl->GetValue());
  });

  const wxString kEphemeralPlaceholder =
      "http://127.0.0.1:<chosen when the server starts>";
  auto current_url = [&]() -> wxString {
    if (scene.Rpc().Running()) {
      const wxString live = wxString::FromUTF8(scene.Rpc().Url());
      if (!live.empty()) return live;
    }
    if (ephemeral_check->GetValue()) return kEphemeralPlaceholder;
    return "http://127.0.0.1:" + std::to_string(port_ctrl->GetValue());
  };
  auto has_real_url = [&]() {
    if (!ephemeral_check->GetValue()) return true;
    return scene.Rpc().Running() &&
           !wxString::FromUTF8(scene.Rpc().Url()).empty();
  };
  auto refresh_rpc = [&]() {
    port_ctrl->Enable(!ephemeral_check->GetValue());
    const bool real_url = has_real_url();
    url_ctrl->SetValue(current_url());
    url_copy->Enable(real_url);
    if (scene.Rpc().Running()) {
      status->SetLabel("Running at " + wxString::FromUTF8(scene.Rpc().Url()));
      status->SetForegroundColour(
          wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT));
    } else {
      const std::string error = scene.Rpc().LastError();
      if (error.empty()) {
        status->SetLabel("Stopped");
        status->SetForegroundColour(
            wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
      } else {
        status->SetLabel("Error: " + wxString::FromUTF8(error));
        status->SetForegroundColour(Colors::kAxisX);
      }
    }
  };
  ephemeral_check->Bind(wxEVT_CHECKBOX,
                        [&](wxCommandEvent&) { refresh_rpc(); });
  port_ctrl->Bind(wxEVT_SPINCTRL, [&](wxSpinEvent&) { refresh_rpc(); });
  port_ctrl->Bind(wxEVT_TEXT, [&](wxCommandEvent&) { refresh_rpc(); });

  wxTimer status_timer;
  status_timer.Bind(wxEVT_TIMER, [&](wxTimerEvent&) { refresh_rpc(); });
  status_timer.Start(1000);
  refresh_rpc();

  rpc_box->Add(enable_check, 0, wxALL, 14);
  rpc_box->Add(rpc_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);
  rpc_box->Add(status, 0, wxLEFT | wxRIGHT | wxTOP, 14);
  rpc_box->Add(url_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);
  rpc_box->Add(new wxStaticText(rpc, wxID_ANY,
                                "Run \"mercury editor state\" in a terminal to "
                                "verify the connection."),
               0, wxLEFT | wxRIGHT | wxTOP, 10);
  rpc_box->AddSpacer(4);
  rpc->SetSizer(rpc_box);
  notebook->AddPage(rpc, "CLI / gRPC");

  // ---- Updates tab: CLI-driven update checking (no resident daemon). ----
  auto* updates = new wxPanel(notebook);
  auto* updates_box = new wxBoxSizer(wxVERTICAL);

  auto* auto_check_cb = new wxCheckBox(
      updates, wxID_ANY, "Check for updates automatically on startup");
  auto_check_cb->SetName("updates_auto_check");
  auto_check_cb->SetValue(scene.Settings().auto_check_updates);
  auto_check_cb->SetToolTip(
      "Runs `mercury update --check` once at startup when the cached check is "
      "older than the configured interval (no background daemon is kept "
      "running).");

  auto* upd_grid = new wxFlexGridSizer(2, 8, 10);
  upd_grid->AddGrowableCol(1, 1);

  auto* ch_lbl = new wxStaticText(updates, wxID_ANY, "Release Channel:");
  auto* ch_choice = new wxChoice(updates, wxID_ANY);
  ch_choice->SetName("updates_channel");
  ch_choice->Append("Stable");
  ch_choice->Append("Release Candidate (rc)");
  ch_choice->SetSelection(scene.Settings().update_channel == "rc" ? 1 : 0);

  auto* interval_lbl =
      new wxStaticText(updates, wxID_ANY, "Check Interval (hours):");
  auto* interval_ctrl = new wxSpinCtrl(
      updates, wxID_ANY, "4", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS,
      1, 168, std::clamp(scene.Settings().update_check_interval_hours, 1, 168));
  interval_ctrl->SetName("updates_interval");

  upd_grid->Add(ch_lbl, 0, wxALIGN_CENTER_VERTICAL);
  upd_grid->Add(ch_choice, 1, wxEXPAND);
  upd_grid->Add(interval_lbl, 0, wxALIGN_CENTER_VERTICAL);
  upd_grid->Add(interval_ctrl, 0);

  auto* upd_status = new wxStaticText(updates, wxID_ANY, wxEmptyString);
  upd_status->SetName("updates_status");
  auto* upd_check_btn = new wxButton(updates, wxID_ANY, "Check Now");
  ApplyButtonPadding(upd_check_btn, 8);

  auto refresh_upd_status = [upd_status]() {
    const auto st = EditorUpdater::LoadState();
    if (!st.loaded) {
      upd_status->SetLabel("Status: Never checked yet.");
    } else if (!st.last_error.empty()) {
      upd_status->SetLabel("Last check error: " +
                           wxString::FromUTF8(st.last_error));
    } else if (st.editor_update_available && !st.latest_version.empty()) {
      upd_status->SetLabel(
          "Update available: v" + wxString::FromUTF8(st.latest_version) +
          " (last checked " + wxString::FromUTF8(st.last_checked_at) + ")");
    } else {
      upd_status->SetLabel("Up to date (latest: " +
                           wxString::FromUTF8(st.latest_version.empty()
                                                  ? st.latest_tag
                                                  : st.latest_version) +
                           ")");
    }
  };
  refresh_upd_status();

  upd_check_btn->Bind(wxEVT_BUTTON, [&, upd_status](wxCommandEvent&) {
    EditorSettings preview = scene.Settings();
    preview.update_channel = ch_choice->GetSelection() == 1 ? "rc" : "stable";
    std::string err;
    if (!EditorUpdater::LaunchUpdateCheck(preview, &err)) {
      upd_status->SetLabel(wxString::FromUTF8(err));
    } else {
      upd_status->SetLabel(
          "Checking for updates via `mercury update --check`...");
    }
  });

  updates_box->Add(auto_check_cb, 0, wxALL, 14);
  updates_box->Add(upd_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);
  updates_box->Add(upd_status, 0, wxLEFT | wxRIGHT | wxTOP, 14);
  updates_box->Add(upd_check_btn, 0, wxLEFT | wxRIGHT | wxTOP, 10);
  updates->SetSizer(updates_box);
  notebook->AddPage(updates, "Updates");

  // ---- Privacy & Telemetry tab: granular opt-in Sentry telemetry. ----
  auto* crash_tab = new wxPanel(notebook);
  auto* crash_tab_box = new wxBoxSizer(wxVERTICAL);

  auto* editor_cr_box =
      new wxStaticBoxSizer(wxVERTICAL, crash_tab, "Mercury Editor");
  wxWindow* ec_parent = editor_cr_box->GetStaticBox();

  auto* policy_hdr = new wxBoxSizer(wxHORIZONTAL);
  const bool policy_agreed = !scene.Settings().NeedsPrivacyPolicyAgreement();
  auto* policy_status_lbl = new wxStaticText(
      ec_parent, wxID_ANY,
      policy_agreed
          ? wxString::Format("Privacy Policy v%d (Agreed)",
                             Sentry::kCurrentPrivacyPolicyVersion)
          : wxString::Format(
                "Privacy Policy v%d (Pending — click Save Settings to confirm)",
                Sentry::kCurrentPrivacyPolicyVersion));
  policy_status_lbl->SetName("editor_privacy_policy_status");
  policy_status_lbl->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  auto* view_policy_btn =
      new wxButton(ec_parent, wxID_ANY, "View Privacy Policy...");
  view_policy_btn->SetName("editor_view_privacy_policy");
  view_policy_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent&) {
    wxLaunchDefaultBrowser(
        wxString::FromUTF8(std::string(Sentry::kPrivacyPolicyUrl)));
  });
  policy_hdr->Add(policy_status_lbl, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
  policy_hdr->Add(view_policy_btn, 0, wxALIGN_CENTER_VERTICAL);
  editor_cr_box->Add(policy_hdr, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

  auto add_telemetry_toggle = [&](const char* name, const char* label,
                                  const char* desc,
                                  bool checked) -> wxCheckBox* {
    auto* cb = new wxCheckBox(ec_parent, wxID_ANY, label);
    cb->SetName(name);
    cb->SetValue(checked);
    auto* note = new wxStaticText(ec_parent, wxID_ANY, desc);
    note->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    note->Wrap(540);
    editor_cr_box->Add(cb, 0, wxLEFT | wxRIGHT | wxTOP, 10);
    editor_cr_box->Add(note, 0, wxLEFT | wxRIGHT | wxTOP, 2);
    return cb;
  };

  auto* editor_crash_cb = add_telemetry_toggle(
      "editor_telemetry_crash_reports", "Crash & error reports",
      "Share native crashes, unhandled exceptions, stack traces, and recent "
      "error breadcrumbs via Sentry.",
      scene.Settings().telemetry_crash_reports);
  auto* editor_session_cb = add_telemetry_toggle(
      "editor_telemetry_session_health", "Session & release health",
      "Share anonymous session status (healthy vs. crashed) and OS, "
      "architecture, and editor version metadata.",
      scene.Settings().telemetry_session_health);
  auto* editor_traces_cb = add_telemetry_toggle(
      "editor_telemetry_performance_traces", "Performance traces",
      "Share Sentry timing traces for discrete workflows (startup, project & "
      "map load/save, builds, Play launch, imports, RPC calls).",
      scene.Settings().telemetry_performance_traces);
  auto* editor_usage_cb = add_telemetry_toggle(
      "editor_telemetry_product_usage", "Product usage analytics",
      "Share anonymous feature counts (panels opened, VCS backend, build "
      "targets, asset/script types). Never collects project files, code, or "
      "paths.",
      scene.Settings().telemetry_product_usage);

  if (Sentry::IsDisabledByEnv()) {
    auto* env_note = new wxStaticText(
        ec_parent, wxID_ANY,
        "Note: Sentry telemetry is currently disabled by an environment "
        "variable (MERCURY_DISABLE_SENTRY, DO_NOT_TRACK, or empty "
        "MERCURY_SENTRY_DSN).");
    env_note->SetForegroundColour(Colors::kAxisX);
    env_note->Wrap(540);
    editor_cr_box->Add(env_note, 0, wxLEFT | wxRIGHT | wxTOP, 10);
  }
  editor_cr_box->AddSpacer(10);
  crash_tab_box->Add(editor_cr_box, 0, wxEXPAND | wxALL, 14);

  auto open_project = scene.GetProject();
  wxCheckBox* proj_err_cb = nullptr;
  wxTextCtrl* proj_dsn_ctrl = nullptr;
  wxStaticText* proj_dsn_lbl = nullptr;
  wxStaticText* proj_dsn_err = nullptr;

  auto* proj_cr_box =
      new wxStaticBoxSizer(wxVERTICAL, crash_tab, "Game Project");
  wxWindow* pc_parent = proj_cr_box->GetStaticBox();
  if (open_project) {
    proj_err_cb = new wxCheckBox(
        pc_parent, wxID_ANY,
        "Enable Sentry error reporting & basic telemetry for this game");
    proj_err_cb->SetName("project_error_reporting");
    proj_err_cb->SetValue(open_project->GetCrashReportingEnabled());

    auto* pdsn_grid = new wxFlexGridSizer(2, 8, 10);
    pdsn_grid->AddGrowableCol(1, 1);
    proj_dsn_lbl =
        new wxStaticText(pc_parent, wxID_ANY, "Custom Sentry DSN (optional):");
    proj_dsn_ctrl = new wxTextCtrl(
        pc_parent, wxID_ANY,
        wxString::FromUTF8(open_project->GetCrashReportingSentryDsn()));
    proj_dsn_ctrl->SetName("project_sentry_dsn");
    proj_dsn_ctrl->SetHint("Leave empty to report game crashes to Mercury");
    pdsn_grid->Add(proj_dsn_lbl, 0, wxALIGN_CENTER_VERTICAL);
    pdsn_grid->Add(proj_dsn_ctrl, 1, wxEXPAND);

    proj_dsn_err = new wxStaticText(pc_parent, wxID_ANY, wxEmptyString);
    proj_dsn_err->SetName("project_sentry_dsn_error");
    proj_dsn_err->SetForegroundColour(Colors::kAxisX);
    proj_dsn_err->Hide();

    auto* proj_err_note = new wxStaticText(
        pc_parent, wxID_ANY,
        "Opt-in: disabled by default. When enabled with an empty DSN, game "
        "crashes and basic release-health telemetry are sent to Mercury to "
        "help fix engine bugs. Paste your own Sentry DSN to send reports to "
        "your project instead.");
    proj_err_note->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    proj_err_note->Wrap(540);

    proj_cr_box->Add(proj_err_cb, 0, wxALL, 10);
    proj_cr_box->Add(pdsn_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
    proj_cr_box->Add(proj_dsn_err, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);
    proj_cr_box->Add(proj_err_note, 0, wxLEFT | wxRIGHT | wxBOTTOM, 10);
  } else {
    auto* no_proj_note = new wxStaticText(
        pc_parent, wxID_ANY,
        "Open a project to configure game crash reporting and custom Sentry "
        "DSN settings.");
    no_proj_note->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    no_proj_note->Wrap(540);
    proj_cr_box->Add(no_proj_note, 0, wxALL, 10);
  }
  crash_tab_box->Add(proj_cr_box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                     14);
  crash_tab->SetSizer(crash_tab_box);
  notebook->AddPage(crash_tab, "Privacy & Telemetry");

  root->Add(notebook, 1, wxEXPAND | wxALL, 14);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* ok = new wxButton(&dlg, wxID_OK, "Save Settings");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  ok->SetDefault();
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(ok, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  auto refresh_proj_crash = [&]() {
    if (!proj_err_cb || !proj_dsn_ctrl || !proj_dsn_lbl || !proj_dsn_err) {
      return;
    }
    const bool enabled = proj_err_cb->GetValue();
    proj_dsn_lbl->Enable(enabled);
    proj_dsn_ctrl->Enable(enabled);
    std::string raw = proj_dsn_ctrl->GetValue().ToStdString();
    while (!raw.empty() &&
           std::isspace(static_cast<unsigned char>(raw.front())))
      raw.erase(raw.begin());
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())))
      raw.pop_back();
    const bool valid = !enabled || Sentry::IsValidDsn(raw);
    if (!valid) {
      proj_dsn_err->SetLabel(
          "Invalid Sentry DSN (expected https://<key>@<host>/<project_id>).");
      proj_dsn_err->Wrap(540);
      proj_dsn_err->Show();
    } else {
      proj_dsn_err->Hide();
    }
    if (dlg.GetSizer()) {
      if (pc_parent) pc_parent->Layout();
      crash_tab->Layout();
      notebook->Layout();
      dlg.Layout();
      const wxSize best = dlg.GetBestSize();
      const wxSize cur = dlg.GetSize();
      if (best.y > cur.y) {
        dlg.SetSize(wxSize(std::max(cur.x, 640), best.y));
      }
    }
    ok->Enable(valid);
  };
  if (proj_err_cb && proj_dsn_ctrl) {
    proj_err_cb->Bind(wxEVT_CHECKBOX,
                      [&](wxCommandEvent&) { refresh_proj_crash(); });
    proj_dsn_ctrl->Bind(wxEVT_TEXT,
                        [&](wxCommandEvent&) { refresh_proj_crash(); });
    refresh_proj_crash();
  }

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(640, dlg.GetSize().y));
  dlg.CenterOnParent();
  if (dlg.ShowModal() != wxID_OK) return false;

  scene.Settings().console_text_scale = console_scale_slider->GetValue();
#if defined(__APPLE__)
  if (hud_check) scene.Settings().show_metal_hud = hud_check->GetValue();
#endif
  scene.Settings().external_editor = ed_ctrl->GetValue().ToStdString();
  scene.Settings().git_executable = git_exe_ctrl->GetValue().ToStdString();
  scene.Settings().lore_executable = lore_exe_ctrl->GetValue().ToStdString();
  scene.Settings().lore_server = lore_srv_ctrl->GetValue().ToStdString();
  scene.Settings().rpc_enabled = enable_check->GetValue();
  scene.Settings().rpc_port = port_ctrl->GetValue();
  scene.Settings().rpc_ephemeral = ephemeral_check->GetValue();
  scene.Settings().rpc_allow_edits = access_choice->GetSelection() == 1;
  scene.Settings().auto_check_updates = auto_check_cb->GetValue();
  scene.Settings().update_channel =
      ch_choice->GetSelection() == 1 ? "rc" : "stable";
  scene.Settings().update_check_interval_hours = interval_ctrl->GetValue();
  scene.Settings().telemetry_crash_reports = editor_crash_cb->GetValue();
  scene.Settings().telemetry_session_health = editor_session_cb->GetValue();
  scene.Settings().telemetry_performance_traces = editor_traces_cb->GetValue();
  scene.Settings().telemetry_product_usage = editor_usage_cb->GetValue();
  scene.Settings().privacy_policy_version =
      Sentry::kCurrentPrivacyPolicyVersion;
  scene.Settings().error_reporting_enabled =
      scene.Settings().AnyTelemetryEnabled();
  scene.Settings().error_reporting_prompted = true;
  scene.Settings().Save();
  Sentry::SetPreferences(scene.Settings().EffectiveTelemetryPreferences());
  if (open_project && proj_err_cb && proj_dsn_ctrl) {
    const bool proj_enabled = proj_err_cb->GetValue();
    open_project->SetCrashReportingEnabled(proj_enabled);
    const bool dsn_ok = open_project->SetCrashReportingSentryDsn(
        proj_dsn_ctrl->GetValue().ToStdString());
    if (proj_enabled && !dsn_ok) {
      wxMessageBox(
          "The custom Sentry DSN is invalid and was not saved. Enter a valid "
          "Sentry DSN or leave it empty.",
          "Crash Reporting", wxOK | wxICON_WARNING, parent);
    }
    // Always persist the enabled/disabled toggle even if an invalid leftover
    // DSN remained in the disabled field.
    open_project->Save();
  }
  scene.Rpc().ApplySettings();
  return true;
}

std::optional<bool> ShowTrustSystemsDialog(
    wxWindow* parent, const std::filesystem::path& root,
    const std::string& systems_target, const std::filesystem::path& source_dir,
    bool currently_trusted, bool first_time) {
  wxDialog dlg(parent, wxID_ANY,
               first_time ? "Trust Editor Systems?" : "Editor System Trust",
               wxDefaultPosition, wxSize(600, -1));
  dlg.SetName("trust_systems_dialog");
  auto* sizer = new wxBoxSizer(wxVERTICAL);

  wxString message =
      "This project contains native C++ code (gameplay scripts and/or editor "
      "systems). Building and loading them runs arbitrary code with your user "
      "permissions.\n\n"
      "Only trust projects you trust. The decision is remembered for future "
      "changes to this project; you can change it later with Project > Trust "
      "Editor Systems.";
  if (!first_time) {
    message += currently_trusted ? "\n\nThis project is currently trusted."
                                 : "\n\nThis project is currently not trusted.";
  }
  auto* label = new wxStaticText(&dlg, wxID_ANY, message);
  label->Wrap(560);
  sizer->Add(label, 0, wxALL, 16);

  auto* path =
      new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(root.string()),
                       wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_MIDDLE);
  path->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  sizer->Add(path, 0, wxLEFT | wxRIGHT | wxBOTTOM, 16);

  const wxString build_info = wxString::Format(
      "Systems target: %s\nSource: %s",
      systems_target.empty() ? wxString("(none)")
                             : wxString::FromUTF8(systems_target),
      wxString::FromUTF8(source_dir.string()));
  auto* build_label = new wxStaticText(&dlg, wxID_ANY, build_info);
  build_label->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  sizer->Add(build_label, 0, wxLEFT | wxRIGHT | wxBOTTOM, 16);

  auto* buttons = new wxBoxSizer(wxHORIZONTAL);
  auto* trust = new wxButton(&dlg, wxID_YES, "Trust");
  auto* distrust = new wxButton(&dlg, wxID_NO, "Don't Trust");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  trust->SetName("trust_systems_trust");
  distrust->SetName("trust_systems_distrust");
  cancel->SetName("trust_systems_cancel");
  cancel->SetDefault();
  // wxDialog only ends itself for the affirmative id (wxID_OK) and the escape
  // id (wxID_CANCEL); wxID_YES and wxID_NO need explicit handlers or a click
  // leaves the dialog open and ShowModal never returns.
  trust->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.EndModal(wxID_YES); });
  distrust->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.EndModal(wxID_NO); });
  cancel->Bind(wxEVT_BUTTON,
               [&](wxCommandEvent&) { dlg.EndModal(wxID_CANCEL); });
  buttons->AddStretchSpacer();
  buttons->Add(cancel, 0, wxRIGHT, 8);
  buttons->Add(distrust, 0, wxRIGHT, 8);
  buttons->Add(trust, 0);
  sizer->Add(buttons, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 16);

  dlg.SetSizerAndFit(sizer);
  dlg.SetSize(wxSize(560, dlg.GetSize().y));
  dlg.CenterOnParent();

  switch (dlg.ShowModal()) {
    case wxID_YES:
      return true;
    case wxID_NO:
      return false;
    default:
      return std::nullopt;
  }
}

ProjectMigrationDialogResult ShowProjectMigrationDialog(
    wxWindow* parent, const ProjectMigrationPlan& initial_plan,
    bool auto_prompt) {
  ProjectMigrationDialogResult result;

  wxDialog dlg(
      parent, wxID_ANY,
      auto_prompt ? "Migrate Project Structure?" : "Migrate Project Structure",
      wxDefaultPosition, wxSize(660, 520),
      wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  dlg.SetName("project_migration_dialog");
  auto* sizer = new wxBoxSizer(wxVERTICAL);

  wxString intro = wxString::Format(
      "This project uses layout v%d, and this version of Mercury supports "
      "layout v%d.\n"
      "Older layouts remain fully supported if you choose %s, and you can "
      "migrate later from Project > Migrate Project Structure.",
      initial_plan.from_version, initial_plan.to_version,
      auto_prompt ? "Not Now" : "Cancel");
  auto* header = new wxStaticText(&dlg, wxID_ANY, intro);
  header->Wrap(620);
  sizer->Add(header, 0, wxALL, 16);

  auto* path_lbl = new wxStaticText(
      &dlg, wxID_ANY, wxString::FromUTF8(initial_plan.project_root.string()),
      wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_MIDDLE);
  path_lbl->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  sizer->Add(path_lbl, 0, wxLEFT | wxRIGHT | wxBOTTOM, 16);

  auto* preview_lbl = new wxStaticText(&dlg, wxID_ANY, "Migration Preview:");
  sizer->Add(preview_lbl, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);

  auto* preview = new wxTextCtrl(&dlg, wxID_ANY, wxEmptyString,
                                 wxDefaultPosition, wxSize(-1, 220),
                                 wxTE_MULTILINE | wxTE_READONLY | wxHSCROLL);
  preview->SetName("project_migration_preview");
  preview->SetFont(wxFontInfo(9).Family(wxFONTFAMILY_TELETYPE));
  sizer->Add(preview, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 12);

  auto* backup_cb = new wxCheckBox(
      &dlg, wxID_ANY,
      "Create a backup in .mercury/backups/ before migrating (recommended)");
  backup_cb->SetName("migration_backup_checkbox");
  backup_cb->SetValue(true);
  sizer->Add(backup_cb, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);

  auto* cpp_cb = new wxCheckBox(
      &dlg, wxID_ANY,
      "Rewrite C++ res:// string literals and generated #include paths");
  cpp_cb->SetName("migration_cpp_checkbox");
  cpp_cb->SetValue(true);
  sizer->Add(cpp_cb, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);

  wxCheckBox* dont_ask_cb = nullptr;
  if (auto_prompt) {
    dont_ask_cb = new wxCheckBox(
        &dlg, wxID_ANY,
        wxString::Format("Don't ask again for this project (layout v%d)",
                         initial_plan.to_version));
    dont_ask_cb->SetName("migration_dont_ask_checkbox");
    dont_ask_cb->SetValue(false);
    sizer->Add(dont_ask_cb, 0, wxLEFT | wxRIGHT | wxBOTTOM, 12);
  }

  auto* buttons = new wxBoxSizer(wxHORIZONTAL);
  auto* cancel_btn =
      new wxButton(&dlg, wxID_CANCEL, auto_prompt ? "Not Now" : "Cancel");
  auto* migrate_btn = new wxButton(&dlg, wxID_OK, "Migrate Now");
  cancel_btn->SetName("project_migration_cancel");
  migrate_btn->SetName("project_migration_confirm");
  migrate_btn->SetDefault();
  buttons->AddStretchSpacer();
  buttons->Add(cancel_btn, 0, wxRIGHT, 8);
  buttons->Add(migrate_btn, 0);
  sizer->Add(buttons, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 16);

  auto populate_preview = [&](bool rewrite_cpp) {
    const ProjectMigrationPlan& plan = initial_plan;
    std::string text;
    if (!plan.steps.empty()) {
      text += "Steps:\n";
      for (const std::string& step : plan.steps) {
        text += "  - " + step + "\n";
      }
      text += "\n";
    }
    if (!plan.conflicts.empty()) {
      text += "Conflicts (must be resolved before migrating):\n";
      for (const std::string& conflict : plan.conflicts) {
        text += "  [!] " + conflict + "\n";
      }
      text += "\n";
    }
    if (!plan.folder_moves.empty()) {
      text += "Folders to move (" + std::to_string(plan.folder_moves.size()) +
              "):\n";
      for (const PlannedFolderMove& move : plan.folder_moves) {
        text += "  " + move.from_rel + "/  ->  " + move.to_rel + "/\n";
      }
      text += "\n";
    } else {
      text += "Folders to move: (none)\n\n";
    }
    size_t rewrite_count = 0;
    for (const PlannedFileRewrite& file : plan.file_rewrites) {
      if (rewrite_cpp || !file.is_cpp_source) ++rewrite_count;
    }
    if (rewrite_count > 0) {
      text += "Files to update (" + std::to_string(rewrite_count) + "):\n";
      for (const PlannedFileRewrite& file : plan.file_rewrites) {
        if (!rewrite_cpp && file.is_cpp_source) continue;
        text += "  " + file.path_after + (file.is_cpp_source ? " [C++]" : "") +
                " (" + std::to_string(file.replacement_count) +
                (file.replacement_count == 1 ? " change" : " changes") + ")\n";
        for (const std::string& sample : file.sample_changes) {
          text += "      " + sample + "\n";
        }
      }
      text += "\n";
    }
    std::vector<std::string> warnings = plan.warnings;
    if (!rewrite_cpp) {
      for (const PlannedFileRewrite& file : plan.file_rewrites) {
        if (!file.is_cpp_source) continue;
        warnings.push_back(
            file.path_after + " has " + std::to_string(file.replacement_count) +
            " reference(s) to update manually (e.g. " +
            (file.sample_changes.empty() ? std::string("res://...")
                                         : file.sample_changes.front()) +
            ")");
      }
    }
    if (!warnings.empty()) {
      text += "Warnings:\n";
      for (const std::string& warn : warnings) {
        text += "  * " + warn + "\n";
      }
    }
    preview->SetValue(wxString::FromUTF8(text));
    migrate_btn->Enable(plan.CanApply());
  };

  populate_preview(cpp_cb->GetValue());

  cpp_cb->Bind(wxEVT_CHECKBOX,
               [&](wxCommandEvent&) { populate_preview(cpp_cb->GetValue()); });

  migrate_btn->Bind(wxEVT_BUTTON,
                    [&](wxCommandEvent&) { dlg.EndModal(wxID_OK); });
  cancel_btn->Bind(wxEVT_BUTTON,
                   [&](wxCommandEvent&) { dlg.EndModal(wxID_CANCEL); });

  dlg.SetSizerAndFit(sizer);
  dlg.SetSize(wxSize(660, std::max(500, dlg.GetSize().y)));
  dlg.CenterOnParent();

  const int modal = dlg.ShowModal();
  result.create_backup = backup_cb->GetValue();
  result.rewrite_cpp_sources = cpp_cb->GetValue();
  result.dont_ask_again = dont_ask_cb ? dont_ask_cb->GetValue() : false;
  result.action = (modal == wxID_OK) ? ProjectMigrationAction::kMigrate
                                     : ProjectMigrationAction::kNotNow;
  return result;
}

UnsavedChoice ShowUnsavedChangesDialog(wxWindow* parent,
                                       const wxString& message) {
  wxDialog dlg(parent, wxID_ANY, "Unsaved Changes", wxDefaultPosition,
               wxSize(420, -1));
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* lbl = new wxStaticText(&dlg, wxID_ANY, message);
  lbl->Wrap(380);
  root->Add(lbl, 0, wxALL, 16);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* save = new wxButton(&dlg, wxID_YES, "Save");
  auto* dont_save = new wxButton(&dlg, wxID_NO, "Don't Save");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  save->SetDefault();
  save->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.EndModal(wxID_YES); });
  dont_save->Bind(wxEVT_BUTTON,
                  [&](wxCommandEvent&) { dlg.EndModal(wxID_NO); });
  cancel->Bind(wxEVT_BUTTON,
               [&](wxCommandEvent&) { dlg.EndModal(wxID_CANCEL); });

  btns->Add(dont_save, 0);
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(save, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(420, dlg.GetSize().y));
  dlg.CenterOnParent();
  const int res = dlg.ShowModal();
  if (res == wxID_YES) return UnsavedChoice::kSave;
  if (res == wxID_NO) return UnsavedChoice::kDontSave;
  return UnsavedChoice::kCancel;
}

bool ShowDeleteConfirmDialog(wxWindow* parent, const fs::path& target) {
  wxDialog dlg(parent, wxID_ANY, "Confirm Delete", wxDefaultPosition,
               wxSize(420, -1));
  auto* root = new wxBoxSizer(wxVERTICAL);

  std::error_code ec;
  const wxString kind = fs::is_directory(target, ec) ? "folder" : "file";
  auto* lbl = new wxStaticText(
      &dlg, wxID_ANY,
      wxString::Format("Delete %s '%s' from disk? This cannot be undone.", kind,
                       wxString::FromUTF8(target.filename().string())));
  lbl->Wrap(380);
  root->Add(lbl, 0, wxALL, 16);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* del = new wxButton(&dlg, wxID_OK, "Delete");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  cancel->SetDefault();
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(del, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(420, dlg.GetSize().y));
  dlg.CenterOnParent();
  return dlg.ShowModal() == wxID_OK;
}

std::optional<std::string> ShowAddComponentDialog(wxWindow* parent,
                                                  const MapNode& node) {
  wxDialog dlg(parent, wxID_ANY, "Add Component", wxDefaultPosition,
               wxSize(360, 460), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* search =
      new wxTextCtrl(&dlg, wxID_ANY, wxEmptyString, wxDefaultPosition,
                     wxDefaultSize, wxTE_PROCESS_ENTER);
  search->SetHint("Search components...");
  root->Add(search, 0, wxEXPAND | wxALL, 10);

  auto* list = new wxListCtrl(
      &dlg, wxID_ANY, wxDefaultPosition, wxDefaultSize,
      wxLC_REPORT | wxLC_NO_HEADER | wxLC_SINGLE_SEL | wxBORDER_SIMPLE);
  list->InsertColumn(0, "Component", wxLIST_FORMAT_LEFT, 320);
  root->Add(list, 1, wxEXPAND | wxLEFT | wxRIGHT, 10);

  auto* info_lbl = new wxStaticText(&dlg, wxID_ANY, wxEmptyString);
  info_lbl->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  root->Add(info_lbl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* new_script = new wxButton(&dlg, wxID_ANY, "New Script...");
  auto* add_btn = new wxButton(&dlg, wxID_OK, "Add");
  auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
  add_btn->Enable(false);
  btns->Add(new_script, 0);
  btns->AddStretchSpacer();
  btns->Add(cancel, 0, wxRIGHT, 8);
  btns->Add(add_btn, 0);
  root->Add(btns, 0, wxEXPAND | wxALL, 10);

  struct Row {
    bool is_header = false;
    std::string name;
    std::string category;
    std::string description;
  };
  std::vector<Row> rows;
  std::optional<std::string> chosen;

  auto populate = [&]() {
    list->DeleteAllItems();
    rows.clear();
    const std::string needle = Lower(search->GetValue().ToStdString());
    std::string category;
    bool any_scripts = false;
    for (const ComponentInfo* info : TypeRegistry::Instance().Components()) {
      if (node.FindComponent(info->name)) continue;
      if (!needle.empty() &&
          Lower(info->name).find(needle) == std::string::npos) {
        continue;
      }
      if (info->category != category) {
        category = info->category;
        rows.push_back({true, "--- " + category + " ---", category, ""});
      }
      any_scripts |= info->is_script;
      rows.push_back({false, info->name, info->category, info->description});
    }
    if (!any_scripts && needle.empty()) {
      rows.push_back(
          {true, "Scripts: Build the project to list scripts", "Scripts", ""});
    }
    for (size_t i = 0; i < rows.size(); ++i) {
      const long idx = list->InsertItem(static_cast<long>(i),
                                        wxString::FromUTF8(rows[i].name));
      if (rows[i].is_header) {
        list->SetItemTextColour(
            idx, wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
        list->SetItemFont(idx, list->GetFont().Bold());
      }
    }
    add_btn->Enable(false);
  };

  populate();

  list->Bind(wxEVT_SIZE, [list](wxSizeEvent& e) {
    list->SetColumnWidth(0, std::max(120, list->GetClientSize().x - 16));
    e.Skip();
  });
  list->Bind(wxEVT_LIST_ITEM_SELECTED, [&](wxListEvent& evt) {
    const long idx = evt.GetIndex();
    if (idx >= 0 && static_cast<size_t>(idx) < rows.size() &&
        !rows[idx].is_header) {
      chosen = rows[idx].name;
      add_btn->Enable(true);
      info_lbl->SetLabel(wxString::FromUTF8(rows[idx].description));
    } else {
      chosen.reset();
      add_btn->Enable(false);
      info_lbl->SetLabel(wxEmptyString);
    }
  });
  list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [&](wxListEvent& evt) {
    const long idx = evt.GetIndex();
    if (idx >= 0 && static_cast<size_t>(idx) < rows.size() &&
        !rows[idx].is_header) {
      chosen = rows[idx].name;
      dlg.EndModal(wxID_OK);
    }
  });
  search->Bind(wxEVT_TEXT, [&](wxCommandEvent&) { populate(); });
  search->Bind(wxEVT_TEXT_ENTER, [&](wxCommandEvent&) {
    for (const auto& r : rows) {
      if (!r.is_header) {
        chosen = r.name;
        dlg.EndModal(wxID_OK);
        return;
      }
    }
  });
  new_script->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    chosen = "__NEW_SCRIPT__";
    dlg.EndModal(wxID_OK);
  });

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(420, 460));
  search->SetFocus();
  dlg.CenterOnParent();
  if (dlg.ShowModal() != wxID_OK) return std::nullopt;
  return chosen;
}

EditorVersionInfo GetEditorVersionInfo() {
  EditorVersionInfo info;
  info.version = MERCURY_VERSION_STRING;
  info.tag = MERCURY_VERSION_TAG;
  info.commit = MERCURY_GIT_COMMIT;
  info.build_type = MERCURY_BUILD_TYPE;
  return info;
}

std::string FormatEditorVersionDisplay(const EditorVersionInfo& info) {
  std::string text = "Version " + info.version;
  if (!info.tag.empty() && info.tag != info.version) {
    text += " (" + info.tag + ")";
  }
  return text;
}

std::string FormatEditorVersionClipboardText(const EditorVersionInfo& info) {
  std::string out = "Mercury Editor " + info.version;
  if (!info.tag.empty()) out += "\nRelease Tag: " + info.tag;
  if (!info.build_type.empty()) out += "\nBuild: " + info.build_type;
  if (!info.commit.empty()) out += "\nCommit: " + info.commit;
  return out;
}

const std::vector<ThirdPartyCredit>& GetThirdPartyCredits() {
  static const std::vector<ThirdPartyCredit> kCredits = {
      {"Filament", "Apache License 2.0",
       "Real-time physically based rendering engine.\n"
       "Copyright (c) Google LLC / Filament Authors.\n"
       "Licensed under the Apache License, Version 2.0."},
      {"EnTT", "MIT License",
       "Entity-Component-System (ECS) library.\n"
       "Copyright (c) 2017-2021 Michele Caini, author of EnTT.\n"
       "Licensed under the MIT License."},
      {"Jolt Physics", "MIT License",
       "Multi-core friendly rigid body physics and collision detection.\n"
       "Copyright 2021 Jorrit Rouwe.\n"
       "Licensed under the MIT License."},
      {"Yoga", "MIT License",
       "Cross-platform Flexbox layout engine for Mercury UI.\n"
       "Copyright (c) Facebook, Inc. and its affiliates.\n"
       "Licensed under the MIT License."},
      {"Assimp", "BSD 3-Clause License",
       "Open Asset Import Library for 3D model loading.\n"
       "Copyright (c) 2006-2026, assimp team. All rights reserved.\n"
       "Licensed under the 3-Clause BSD License."},
      {"GLFW", "zlib/libpng License",
       "Multi-platform windowing, OpenGL/Vulkan context, and input.\n"
       "Copyright (c) 2002-2006 Marcus Geelnard; 2006-2019 Camilla Lowy.\n"
       "Licensed under the zlib/libpng License."},
      {"GLM", "Happy Bunny / MIT License",
       "OpenGL Mathematics header-only math library.\n"
       "Licensed under The Happy Bunny License or MIT License."},
      {"meshoptimizer", "MIT License",
       "Mesh indexing, vertex cache optimization, and simplification.\n"
       "Copyright (c) 2016-2026 Arseny Kapoulkine.\n"
       "Licensed under the MIT License."},
      {"miniaudio", "Unlicense / MIT-0",
       "Audio playback and device abstraction library.\n"
       "Copyright 2026 David Reid.\n"
       "Dual-licensed under Public Domain (Unlicense) and MIT-0."},
      {"NanoSVG", "zlib License",
       "Simple stupid SVG parser and rasterizer.\n"
       "Copyright (c) 2013-14 Mikko Mononen.\n"
       "Licensed under the zlib License."},
      {"stb", "Public Domain / MIT License",
       "Single-file public domain libraries (stb_image, stb_truetype, etc.).\n"
       "Copyright (c) 2017 Sean Barrett.\n"
       "Dual-licensed under Public Domain (Unlicense) and MIT License."},
      {"TinyXML-2", "zlib License",
       "Lightweight C++ XML parser.\n"
       "Licensed under the zlib License."},
      {"toml++", "MIT License",
       "Header-only TOML parser and serializer for Mercury text formats.\n"
       "Copyright (c) Mark Gillard.\n"
       "Licensed under the MIT License."},
      {"nlohmann/json", "MIT License",
       "JSON for Modern C++.\n"
       "Copyright (c) 2013-2025 Niels Lohmann.\n"
       "Licensed under the MIT License."},
      {"wxWidgets", "wxWindows Library Licence",
       "Cross-platform native GUI toolkit powering Mercury Editor.\n"
       "Licensed under the wxWindows Library Licence (LGPL with static "
       "linking exception)."},
      {"cxx", "MIT / Apache-2.0",
       "Safe interop between Rust and C++.\n"
       "Dual-licensed under the MIT and Apache 2.0 Licenses."},
      {"Sentry Native SDK", "MIT License",
       "Native crash and error reporting SDK.\n"
       "Copyright (c) 2019 Sentry (https://sentry.io) and individual "
       "contributors.\n"
       "Licensed under the MIT License."},
      {"zlib", "zlib License",
       "General-purpose lossless data compression library."},
      {"Zstandard (zstd)", "BSD 3-Clause / GPLv2",
       "Fast real-time compression algorithm (bundled via Filament)."},
      {"MoltenVK", "Apache License 2.0",
       "Vulkan portability layer over Apple Metal on macOS."},
  };
  return kCredits;
}

void ShowAboutDialog(wxWindow* parent) {
  const EditorVersionInfo info = GetEditorVersionInfo();
  const auto& credits = GetThirdPartyCredits();

  wxDialog dlg(parent, wxID_ANY, "About Mercury Editor", wxDefaultPosition,
               wxSize(560, 440), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  dlg.SetName("about_dialog");
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* title = new wxStaticText(&dlg, wxID_ANY, "Mercury Editor");
  title->SetFont(HeaderFont(14));
  root->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, 16);

  auto* version_lbl = new wxStaticText(
      &dlg, wxID_ANY, wxString::FromUTF8(FormatEditorVersionDisplay(info)));
  version_lbl->SetName("about_version_text");
  version_lbl->SetFont(HeaderFont(1));
  version_lbl->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  root->Add(version_lbl, 0, wxLEFT | wxRIGHT | wxTOP, 6);

  auto* notebook = new wxNotebook(&dlg, wxID_ANY);
  notebook->SetName("about_notebook");

  // --- About tab ---
  auto* about_panel = new wxPanel(notebook);
  auto* about_box = new wxBoxSizer(wxVERTICAL);
  auto* grid = new wxFlexGridSizer(2, 10, 16);
  grid->AddGrowableCol(1, 1);

  auto add_row = [&](const char* label, const std::string& value,
                     const char* name, bool mono = false) {
    auto* k = new wxStaticText(about_panel, wxID_ANY, label);
    k->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    auto* v =
        new wxStaticText(about_panel, wxID_ANY, wxString::FromUTF8(value));
    v->SetName(name);
    if (mono) v->SetFont(MonospaceFont());
    grid->Add(k, 0, wxALIGN_CENTER_VERTICAL);
    grid->Add(v, 1, wxALIGN_CENTER_VERTICAL);
  };

  add_row("Engine Version:", info.version, "about_engine_version");
  if (!info.tag.empty()) {
    add_row("Release Tag:", info.tag, "about_release_tag");
  }
  if (!info.build_type.empty()) {
    add_row("Build Type:", info.build_type, "about_build_type");
  }
  if (!info.commit.empty()) {
    add_row("Git Commit:", info.commit, "about_commit", true);
  }
  add_row("License:", "Mozilla Public License 2.0", "about_license");

  about_box->Add(grid, 0, wxEXPAND | wxALL, 14);
  about_panel->SetSizer(about_box);
  notebook->AddPage(about_panel, "About", true);

  // --- Third-Party Credits tab ---
  auto* credits_panel = new wxPanel(notebook);
  auto* credits_box = new wxBoxSizer(wxVERTICAL);

  auto* credits_intro = new wxStaticText(
      credits_panel, wxID_ANY,
      "Mercury Engine and Mercury Editor incorporate the following third-party "
      "software:");
  credits_intro->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  credits_box->Add(credits_intro, 0, wxLEFT | wxRIGHT | wxTOP, 10);

  auto* credits_list =
      new wxListCtrl(credits_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                     wxLC_REPORT | wxLC_SINGLE_SEL);
  credits_list->SetName("about_credits_list");
  credits_list->InsertColumn(0, "Library", wxLIST_FORMAT_LEFT, 170);
  credits_list->InsertColumn(1, "License", wxLIST_FORMAT_LEFT, 290);
  for (size_t i = 0; i < credits.size(); ++i) {
    const long row = credits_list->InsertItem(
        static_cast<long>(i), wxString::FromUTF8(credits[i].name));
    credits_list->SetItem(row, 1, wxString::FromUTF8(credits[i].license));
  }
  credits_box->Add(credits_list, 1, wxEXPAND | wxALL, 10);

  auto* detail_ctrl = new wxTextCtrl(
      credits_panel, wxID_ANY,
      credits.empty() ? wxString() : wxString::FromUTF8(credits[0].notice),
      wxDefaultPosition, wxSize(-1, 78),
      wxTE_MULTILINE | wxTE_READONLY | wxTE_WORDWRAP);
  detail_ctrl->SetName("about_credit_details");
  credits_box->Add(detail_ctrl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);

  if (!credits.empty()) {
    credits_list->SetItemState(0, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
  }
  credits_list->Bind(
      wxEVT_LIST_ITEM_SELECTED, [&credits, detail_ctrl](wxListEvent& evt) {
        const long idx = evt.GetIndex();
        if (idx >= 0 && static_cast<size_t>(idx) < credits.size()) {
          detail_ctrl->SetValue(wxString::FromUTF8(credits[idx].notice));
        }
      });
  credits_list->Bind(wxEVT_SIZE, [credits_list](wxSizeEvent& evt) {
    const int w = credits_list->GetClientSize().x;
    const int lib_w = std::clamp(w * 36 / 100, 140, 220);
    credits_list->SetColumnWidth(0, lib_w);
    credits_list->SetColumnWidth(1, std::max(160, w - lib_w - 8));
    evt.Skip();
  });

  credits_panel->SetSizer(credits_box);
  notebook->AddPage(credits_panel, "Third-Party Credits");

  root->Add(notebook, 1, wxEXPAND | wxALL, 12);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* copy_btn = new wxButton(&dlg, wxID_ANY, "Copy Version Info");
  copy_btn->SetName("about_copy_btn");
  ApplyButtonPadding(copy_btn, 10);
  auto* close_btn = new wxButton(&dlg, wxID_OK, "Close");
  ApplyButtonPadding(close_btn, 12);
  close_btn->SetDefault();
  btns->Add(copy_btn, 0);
  btns->AddStretchSpacer();
  btns->Add(close_btn, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  copy_btn->Bind(wxEVT_BUTTON, [info, copy_btn](wxCommandEvent&) {
    if (wxTheClipboard && wxTheClipboard->Open()) {
      wxTheClipboard->SetData(new wxTextDataObject(
          wxString::FromUTF8(FormatEditorVersionClipboardText(info))));
      wxTheClipboard->Flush();
      wxTheClipboard->Close();
      copy_btn->SetLabel("Copied");
    }
  });

  dlg.SetSizer(root);
  dlg.SetMinSize(wxSize(500, 380));
  dlg.SetSize(wxSize(560, 440));
  if (parent) {
    dlg.CenterOnParent();
  } else {
    dlg.CentreOnScreen();
  }
  dlg.ShowModal();
}

void ShowCheckForUpdatesDialog(wxWindow* parent, EditorScene& scene,
                               std::function<void()> on_quit_for_update) {
  const EditorVersionInfo info = GetEditorVersionInfo();

  wxDialog dlg(parent, wxID_ANY, "Check for Updates", wxDefaultPosition,
               wxSize(540, 380), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  dlg.SetName("updates_dialog");
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* header = new wxStaticText(&dlg, wxID_ANY, "Mercury Updates");
  header->SetFont(HeaderFont(13));
  root->Add(header, 0, wxLEFT | wxRIGHT | wxTOP, 16);

  auto* summary = new wxStaticText(&dlg, wxID_ANY, "");
  summary->Wrap(500);
  root->Add(summary, 0, wxLEFT | wxRIGHT | wxTOP, 10);

  auto* meta = new wxStaticText(&dlg, wxID_ANY, "");
  meta->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  root->Add(meta, 0, wxLEFT | wxRIGHT | wxTOP, 6);

  auto* notes =
      new wxTextCtrl(&dlg, wxID_ANY, "", wxDefaultPosition, wxSize(-1, 140),
                     wxTE_MULTILINE | wxTE_READONLY | wxTE_WORDWRAP);
  root->Add(notes, 1, wxEXPAND | wxALL, 12);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* check_btn = new wxButton(&dlg, wxID_ANY, "Check Now");
  auto* apply_btn = new wxButton(&dlg, wxID_ANY, "Update & Restart");
  auto* close_btn = new wxButton(&dlg, wxID_OK, "Close");
  ApplyButtonPadding(check_btn, 10);
  ApplyButtonPadding(apply_btn, 10);
  ApplyButtonPadding(close_btn, 12);
  close_btn->SetDefault();
  btns->Add(check_btn, 0, wxRIGHT, 8);
  btns->Add(apply_btn, 0);
  btns->AddStretchSpacer();
  btns->Add(close_btn, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

  auto refresh_ui = [&](bool checking = false) {
    const auto st = EditorUpdater::LoadState();
    const bool has_cli = !EditorUpdater::FindMercuryCli().empty();
    if (checking) {
      summary->SetLabel("Checking for updates via `mercury update --check`...");
      apply_btn->Enable(false);
      return;
    }
    if (!st.loaded) {
      summary->SetLabel(
          "No update check recorded yet. Click \"Check Now\" to check for "
          "Mercury Editor, SDK, and CLI updates.");
      meta->SetLabel("Installed version: " + wxString::FromUTF8(info.version) +
                     "  |  Channel: " +
                     wxString::FromUTF8(scene.Settings().update_channel));
      notes->SetValue(has_cli
                          ? "Updates are downloaded and verified by the "
                            "`mercury` CLI."
                          : "The `mercury` CLI was not found on PATH. Install "
                            "the CLI to enable one-click updates.");
      apply_btn->Enable(false);
      return;
    }

    if (!st.last_error.empty()) {
      summary->SetLabel("Last update check failed: " +
                        wxString::FromUTF8(st.last_error));
    } else if (st.editor_update_available) {
      summary->SetLabel("A new version of Mercury Editor is available: " +
                        wxString::FromUTF8(st.latest_tag.empty()
                                               ? st.latest_version
                                               : st.latest_tag));
    } else {
      summary->SetLabel("Mercury Editor is up to date.");
    }
    meta->SetLabel(
        "Installed: " + wxString::FromUTF8(info.version) + "  |  Latest: " +
        wxString::FromUTF8(st.latest_version.empty() ? "-"
                                                     : st.latest_version) +
        "  |  Channel: " +
        wxString::FromUTF8(st.channel.empty() ? scene.Settings().update_channel
                                              : st.channel) +
        "  |  Checked: " + wxString::FromUTF8(st.last_checked_at));
    if (!st.release_notes.empty()) {
      notes->SetValue(wxString::FromUTF8(st.release_notes));
    } else if (!st.release_url.empty()) {
      notes->SetValue("Release URL: " + wxString::FromUTF8(st.release_url));
    } else {
      notes->SetValue(
          "Run `mercury update` in a terminal at any time to update the CLI, "
          "SDK, and Editor.");
    }
    apply_btn->Enable(has_cli && st.editor_update_available);
  };

  std::string prior_timestamp = EditorUpdater::LoadState().last_checked_at;
  wxTimer poll_timer;
  int poll_ticks = 0;
  poll_timer.Bind(wxEVT_TIMER, [&](wxTimerEvent&) {
    poll_ticks++;
    const auto st = EditorUpdater::LoadState();
    if ((st.loaded && st.last_checked_at != prior_timestamp) ||
        poll_ticks >= 30) {
      poll_timer.Stop();
      refresh_ui(false);
    }
  });

  check_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    prior_timestamp = EditorUpdater::LoadState().last_checked_at;
    std::string err;
    if (!EditorUpdater::LaunchUpdateCheck(scene.Settings(), &err)) {
      summary->SetLabel(wxString::FromUTF8(err));
      return;
    }
    refresh_ui(true);
    poll_ticks = 0;
    poll_timer.Start(500);
  });

  apply_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    if (scene.HasUnsavedChanges()) {
      const UnsavedChoice choice = ShowUnsavedChangesDialog(
          &dlg, "Save changes before updating and restarting Mercury Editor?");
      if (choice == UnsavedChoice::kCancel) return;
      if (choice == UnsavedChoice::kSave && !scene.SaveAllDirty()) return;
    }
    fs::path mproj;
    if (auto proj = scene.GetProject()) mproj = proj->GetFile();
    std::string err;
    if (!EditorUpdater::LaunchEditorUpdateAndRelaunch(scene.Settings(), mproj,
                                                      &err)) {
      wxMessageBox(wxString::FromUTF8(err), "Update Failed",
                   wxOK | wxICON_ERROR, &dlg);
      return;
    }
    dlg.EndModal(wxID_OK);
    if (on_quit_for_update) on_quit_for_update();
  });

  refresh_ui(false);
  dlg.SetSizer(root);
  dlg.SetMinSize(wxSize(480, 340));
  if (parent) {
    dlg.CenterOnParent();
  } else {
    dlg.CentreOnScreen();
  }
  dlg.ShowModal();
}

void ShowCrashReportsDialog(wxWindow* parent, bool unread_banner) {
  auto reports = CrashReporter::ListReports(50);

  wxDialog dlg(parent, wxID_ANY,
               unread_banner ? "Mercury Editor - Previous Crash Detected"
                             : "Mercury Crash Reports",
               wxDefaultPosition, wxSize(820, 540),
               wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
  auto* root = new wxBoxSizer(wxVERTICAL);

  if (unread_banner) {
    auto* banner = new wxStaticText(
        &dlg, wxID_ANY,
        "Mercury recorded a crash report during a previous session. Inspect "
        "the stack trace and profiler scope below, or copy it to attach to a "
        "bug report.");
    banner->Wrap(760);
    root->Add(banner, 0, wxEXPAND | wxALL, 10);
  }

  auto* split = new wxBoxSizer(wxHORIZONTAL);
  auto* list =
      new wxListBox(&dlg, wxID_ANY, wxDefaultPosition, wxSize(240, -1));
  auto* viewer =
      new wxTextCtrl(&dlg, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                     wxTE_MULTILINE | wxTE_READONLY | wxHSCROLL);
  wxFont mono(10, wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL,
              wxFONTWEIGHT_NORMAL);
  viewer->SetFont(mono);

  auto populate = [&]() {
    list->Clear();
    for (const auto& r : reports) {
      std::string label = r.filename;
      if (r.unread) label = "* " + label;
      list->Append(wxString::FromUTF8(label));
    }
    if (!reports.empty()) {
      list->SetSelection(0);
      viewer->SetValue(wxString::FromUTF8(reports[0].full_text));
    } else {
      viewer->SetValue("No crash reports recorded.\n\nCrash directory: " +
                       CrashReporter::CrashDirectory().string());
    }
  };
  populate();

  list->Bind(wxEVT_LISTBOX, [&](wxCommandEvent&) {
    const int sel = list->GetSelection();
    if (sel >= 0 && sel < static_cast<int>(reports.size())) {
      viewer->SetValue(wxString::FromUTF8(reports[sel].full_text));
    }
  });

  split->Add(list, 0, wxEXPAND | wxRIGHT, 8);
  split->Add(viewer, 1, wxEXPAND);
  root->Add(split, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

  auto* consent_note = new wxStaticText(
      &dlg, wxID_ANY,
      Sentry::CrashReportsEnabled()
          ? "Crash & error reporting to Mercury is enabled. Manage in "
            "File > Preferences > Privacy & Telemetry."
          : "Crash & error reporting to Mercury is disabled (opt-in). Manage "
            "in File > Preferences > Privacy & Telemetry.");
  consent_note->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  root->Add(consent_note, 0, wxLEFT | wxRIGHT | wxTOP, 10);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* copy_btn = new wxButton(&dlg, wxID_ANY, "Copy Report");
  auto* folder_btn = new wxButton(&dlg, wxID_ANY, "Open Crash Folder");
  auto* clear_btn = new wxButton(&dlg, wxID_ANY, "Clear All");
  auto* close_btn = new wxButton(&dlg, wxID_OK, "Close");

  copy_btn->Bind(wxEVT_BUTTON, [viewer, copy_btn](wxCommandEvent&) {
    if (wxTheClipboard && wxTheClipboard->Open()) {
      wxTheClipboard->SetData(new wxTextDataObject(viewer->GetValue()));
      wxTheClipboard->Flush();
      wxTheClipboard->Close();
      copy_btn->SetLabel("Copied");
    }
  });
  folder_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent&) {
    os::OpenWithDefaultApp(CrashReporter::CrashDirectory());
  });
  clear_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    CrashReporter::ClearReports();
    reports.clear();
    populate();
  });

  btns->Add(copy_btn, 0, wxRIGHT, 6);
  btns->Add(folder_btn, 0, wxRIGHT, 6);
  btns->Add(clear_btn, 0);
  btns->AddStretchSpacer();
  btns->Add(close_btn, 0);
  root->Add(btns, 0, wxEXPAND | wxALL, 10);

  dlg.SetSizer(root);
  if (parent) {
    dlg.CenterOnParent();
  } else {
    dlg.CentreOnScreen();
  }
  dlg.ShowModal();
  CrashReporter::MarkAllRead();
}

TelemetryConsentDialogResult ShowErrorReportingConsentDialog(
    wxWindow* parent, const Sentry::TelemetryPreferences& initial_prefs,
    bool policy_updated) {
  wxDialog dlg(parent, wxID_ANY,
               policy_updated ? "Updated Privacy Policy — Mercury Engine"
                              : "Help Improve Mercury Engine",
               wxDefaultPosition, wxSize(560, -1), wxDEFAULT_DIALOG_STYLE);
  dlg.SetName("error_reporting_consent_dialog");
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* heading = new wxStaticText(
      &dlg, wxID_ANY,
      policy_updated
          ? wxString::Format("Privacy Policy Updated (v%d)",
                             Sentry::kCurrentPrivacyPolicyVersion)
          : wxString::Format("Choose Telemetry & Privacy Settings (v%d)",
                             Sentry::kCurrentPrivacyPolicyVersion));
  wxFont heading_font = heading->GetFont();
  heading_font.MakeBold();
  heading_font.SetPointSize(heading_font.GetPointSize() + 1);
  heading->SetFont(heading_font);
  root->Add(heading, 0, wxLEFT | wxRIGHT | wxTOP, 16);

  const wxString intro =
      policy_updated
          ? "Mercury's Privacy Policy has been updated to add granular Sentry "
            "telemetry controls (including optional performance traces and "
            "anonymous product usage analytics). Telemetry is paused until you "
            "review and confirm your choices below."
          : "Telemetry in Mercury Editor is strictly opt-in — nothing is sent "
            "unless you enable it below. Pick and choose what you wish to "
            "share with Mercury via Sentry. You can change these at any time "
            "in File > Preferences > Privacy & Telemetry.";
  auto* body = new wxStaticText(&dlg, wxID_ANY, intro);
  body->Wrap(520);
  root->Add(body, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 16);

  auto* toggles_box =
      new wxStaticBoxSizer(wxVERTICAL, &dlg, "What You Wish to Send");
  wxWindow* tb_parent = toggles_box->GetStaticBox();

  auto add_toggle = [&](const char* name, const char* label, const char* desc,
                        bool checked) -> wxCheckBox* {
    auto* cb = new wxCheckBox(tb_parent, wxID_ANY, label);
    cb->SetName(name);
    cb->SetValue(checked);
    auto* note = new wxStaticText(tb_parent, wxID_ANY, desc);
    note->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    note->Wrap(496);
    toggles_box->Add(cb, 0, wxLEFT | wxRIGHT | wxTOP, 8);
    toggles_box->Add(note, 0, wxLEFT | wxRIGHT | wxTOP, 2);
    return cb;
  };

  auto* crash_cb = add_toggle(
      "consent_crash_reports", "Crash & error reports",
      "Native crashes, unhandled exceptions, stack traces, and error "
      "breadcrumbs.",
      initial_prefs.crash_reports);
  auto* session_cb = add_toggle(
      "consent_session_health", "Session & release health",
      "Anonymous session status (healthy vs. crashed) and OS / architecture / "
      "version metadata.",
      initial_prefs.session_health);
  auto* traces_cb = add_toggle(
      "consent_performance_traces", "Performance traces",
      "Sentry timing traces for startup, project/map load & save, builds, Play "
      "launch, imports, and RPC calls.",
      initial_prefs.performance_traces);
  auto* usage_cb = add_toggle(
      "consent_product_usage", "Product usage analytics",
      "Anonymous feature counts (panels, VCS backend, build targets, asset & "
      "script types). Never collects project files, source code, or paths.",
      initial_prefs.product_usage);
  toggles_box->AddSpacer(8);
  root->Add(toggles_box, 0, wxEXPAND | wxALL, 16);

  auto* btns = new wxBoxSizer(wxHORIZONTAL);
  auto* policy_btn = new wxButton(&dlg, wxID_ANY, "Read Privacy Policy...");
  policy_btn->SetName("consent_view_privacy_policy_btn");
  ApplyButtonPadding(policy_btn, 8);
  policy_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent&) {
    wxLaunchDefaultBrowser(
        wxString::FromUTF8(std::string(Sentry::kPrivacyPolicyUrl)));
  });

  auto* decline_btn = new wxButton(&dlg, wxID_CANCEL, "Keep All Disabled");
  decline_btn->SetName("consent_decline_btn");
  ApplyButtonPadding(decline_btn, 10);

  auto* save_btn = new wxButton(&dlg, wxID_OK, "Save Selection");
  save_btn->SetName("consent_save_btn");
  ApplyButtonPadding(save_btn, 10);

  constexpr int kIdAllowAll = wxID_HIGHEST + 41;
  auto* allow_all_btn = new wxButton(&dlg, kIdAllowAll, "Enable All");
  allow_all_btn->SetName("consent_allow_btn");
  ApplyButtonPadding(allow_all_btn, 10);
  allow_all_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
    crash_cb->SetValue(true);
    session_cb->SetValue(true);
    traces_cb->SetValue(true);
    usage_cb->SetValue(true);
    dlg.EndModal(wxID_OK);
  });

  btns->Add(policy_btn, 0, wxRIGHT, 8);
  btns->AddStretchSpacer();
  btns->Add(decline_btn, 0, wxRIGHT, 8);
  btns->Add(save_btn, 0, wxRIGHT, 8);
  btns->Add(allow_all_btn, 0);
  root->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 16);

  dlg.SetSizerAndFit(root);
  dlg.SetSize(wxSize(std::max(560, dlg.GetSize().x), dlg.GetSize().y));
  if (parent) {
    dlg.CenterOnParent();
  } else {
    dlg.CentreOnScreen();
  }

  TelemetryConsentDialogResult result;
  result.answered = true;
  if (dlg.ShowModal() == wxID_OK) {
    result.preferences.crash_reports = crash_cb->GetValue();
    result.preferences.session_health = session_cb->GetValue();
    result.preferences.performance_traces = traces_cb->GetValue();
    result.preferences.product_usage = usage_cb->GetValue();
  }
  return result;
}

}  // namespace Mercury::EditorUI
