// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "editor_frame.h"

#include <wx/aui/floatpane.h>
#include <wx/bookctrl.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/dcbuffer.h>
#include <wx/dcclient.h>
#include <wx/dcmemory.h>
#include <wx/filedlg.h>
#include <wx/image.h>
#include <wx/mstream.h>
#include <wx/listctrl.h>
#include <wx/menu.h>
#include <wx/notebook.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/statline.h>
#include <wx/textentry.h>
#include <wx/weakref.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include "create_menu.h"
#include "debugger/profiler.h"
#include "debugger/sentry_reporting.h"
#include "dialogs.h"
#include "editor_icons.h"
#include "extension.h"
#include "updater.h"
#include "wx_theme.h"

#if defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace Mercury::EditorUI {

namespace fs = std::filesystem;

namespace {

enum MenuId {
  kIdFileNewMap = wxID_HIGHEST + 100,
  kIdFileOpenMap,
  kIdFileSave,
  kIdFileSaveAs,
  kIdFileSetMainMap,
  kIdFileBuildGame,
  kIdFilePreferences,
  kIdFileCloseProject,
  kIdFileExit,

  kIdEditUndo,
  kIdEditRedo,
  kIdEditDuplicate,
  kIdEditDelete,

  kIdProjectBuildScripts,
  kIdProjectTogglePlay,
  kIdProjectBakeGI,
  kIdProjectOpenInIde,
  kIdProjectMetalHud,
  kIdProjectReloadSystems,
  kIdProjectTrustSystems,
  kIdProjectMigrateStructure,

  kIdBuildPackageDialog,
  kIdBuildPackageMacOS,
  kIdBuildPackageLinux,
  kIdBuildPackageWeb,
  kIdBuildScripts,

  kIdWinHierarchy,
  kIdWinScene,
  kIdWinInspector,
  kIdWinProject,
  kIdWinConsole,
  kIdWinVcs,
  kIdWinUIBuilder,
  kIdWinInputActions,
  kIdWinAnimator,
  kIdWinFlamegraph,
  kIdWinPopoutUIBuilder,
  kIdWinPopoutInputActions,
  kIdWinPopoutAnimator,
  kIdWinCameraPreview,
  kIdWinDockAll,
  kIdWinResetLayout,
  kIdHelpCrashReports,
  kIdHelpCheckForUpdates,

  kIdCreateBase = wxID_HIGHEST + 300,
};

// Extensions allocate menu ids from this block so one wxEVT_MENU binding can
// handle all of them.
constexpr int kExtensionMenuIdBase = wxID_HIGHEST + 1000;
constexpr int kExtensionMenuIdCount = 1000;

struct PresetMenuItem {
  int offset;
  const char* label;
  EditorScene::Preset preset;
  const char* submenu;
};

const PresetMenuItem kPresets[] = {
    {0, "Empty Node", EditorScene::Preset::kEmpty, nullptr},
    {1, "Cube", EditorScene::Preset::kCube, "3D Object"},
    {2, "Sphere", EditorScene::Preset::kSphere, "3D Object"},
    {3, "Capsule", EditorScene::Preset::kCapsule, "3D Object"},
    {4, "Cylinder", EditorScene::Preset::kCylinder, "3D Object"},
    {5, "Plane", EditorScene::Preset::kPlane, "3D Object"},
    {6, "Quad", EditorScene::Preset::kQuad, "3D Object"},
    {7, "Directional Light", EditorScene::Preset::kDirectionalLight, "Light"},
    {8, "Point Light", EditorScene::Preset::kPointLight, "Light"},
    {9, "Area Light", EditorScene::Preset::kAreaLight, "Light"},
    {10, "Light Probe Volume", EditorScene::Preset::kLightProbeVolume, "Light"},
    {11, "2D Sprite", EditorScene::Preset::kSprite, nullptr},
    {12, "Camera", EditorScene::Preset::kCamera, nullptr},
};

fs::path LayoutFilePath() {
  return EditorSettings::ConfigDir() / "editor_aui_layout.txt";
}

bool IsTextInputFocused() {
  wxWindow* focus = wxWindow::FindFocus();
  if (!focus) return false;
  return dynamic_cast<wxTextEntryBase*>(focus) != nullptr ||
         dynamic_cast<wxSpinCtrl*>(focus) != nullptr;
}

bool IsListOrTreeFocused() {
  wxWindow* focus = wxWindow::FindFocus();
  if (!focus) return false;
  return dynamic_cast<wxTreeCtrl*>(focus) != nullptr ||
         dynamic_cast<wxListBox*>(focus) != nullptr ||
         dynamic_cast<wxListCtrl*>(focus) != nullptr ||
         dynamic_cast<wxChoice*>(focus) != nullptr ||
         dynamic_cast<wxComboBox*>(focus) != nullptr ||
         dynamic_cast<wxSlider*>(focus) != nullptr;
}

bool IsDescendantOf(const wxWindow* win, const wxWindow* ancestor) {
  if (!win || !ancestor) return false;
  for (const wxWindow* cur = win; cur != nullptr; cur = cur->GetParent()) {
    if (cur == ancestor) return true;
    if (cur->IsTopLevel()) break;
  }
  return false;
}

}  // namespace

MercuryAuiManager::MercuryAuiManager(EditorFrame* owner, unsigned int flags)
    : wxAuiManager(owner, flags), owner_(owner) {}

bool MercuryAuiManager::IsCaptionOrChromeHit(const wxPoint& client_pt) {
  wxAuiDockUIPart* part = HitTest(client_pt.x, client_pt.y);
  if (!part) return false;
  return part->type == wxAuiDockUIPart::typeCaption ||
         part->type == wxAuiDockUIPart::typeGripper ||
         part->type == wxAuiDockUIPart::typeDock ||
         part->type == wxAuiDockUIPart::typeBackground;
}

wxAuiFloatingFrame* MercuryAuiManager::CreateFloatingFrame(
    wxWindow* parent, const wxAuiPaneInfo& p) {
  wxAuiFloatingFrame* ff = wxAuiManager::CreateFloatingFrame(parent, p);
  if (!ff || !owner_) return ff;

  wxWeakRef<wxAuiFloatingFrame> weak_ff(ff);
  wxWeakRef<EditorFrame> weak_owner(owner_);
  const wxString pane_name = p.name;
  const wxString caption = p.caption.empty() ? p.name : p.caption;

  ff->CallAfter([weak_owner, weak_ff, pane_name, caption]() {
    if (!weak_ff || !weak_owner) return;
    wxAuiManager& fm = weak_ff->GetAuiManager();
    if (fm.GetPane("mercury_dock_bar").IsOk()) return;

    auto* bar = new wxPanel(weak_ff.get());
    auto* bs = new wxBoxSizer(wxHORIZONTAL);
    auto* lbl = new wxStaticText(bar, wxID_ANY, caption);
    lbl->SetFont(HeaderFont());
    auto* dock_btn = new wxButton(bar, wxID_ANY, "Dock");
    dock_btn->SetToolTip("Dock panel back into main window");
    ApplyButtonIconAndPadding(dock_btn, EditorIcon::kDock, 10, 14);
    dock_btn->Bind(wxEVT_BUTTON, [weak_owner, pane_name](wxCommandEvent&) {
      if (weak_owner) {
        weak_owner->CallAfter([weak_owner, pane_name]() {
          if (weak_owner) weak_owner->DockPane(pane_name);
        });
      }
    });

    bs->Add(lbl, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    bs->Add(dock_btn, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    bar->SetSizer(bs);

    auto show_win_menu = [weak_owner](wxContextMenuEvent& evt) {
      if (weak_owner) weak_owner->ShowWindowsPopupMenu(evt.GetPosition());
    };
    bar->Bind(wxEVT_CONTEXT_MENU, show_win_menu);
    lbl->Bind(wxEVT_CONTEXT_MENU, show_win_menu);

    fm.AddPane(bar, wxAuiPaneInfo()
                        .Name("mercury_dock_bar")
                        .ToolbarPane()
                        .Top()
                        .PaneBorder(false)
                        .Gripper(false)
                        .DockFixed(true)
                        .LeftDockable(false)
                        .RightDockable(false)
                        .BottomDockable(false)
                        .MinSize(wxSize(-1, 30))
                        .BestSize(wxSize(-1, 30)));
    fm.Update();
  });

  return ff;
}

namespace {

EditorScene::PanelCaptureResult CaptureWxWindowToPng(wxWindow* win) {
  EditorScene::PanelCaptureResult res;
  if (!win) {
    res.error = "window is null";
    return res;
  }
  const wxSize sz = win->GetSize();
  if (sz.x <= 0 || sz.y <= 0) {
    res.error = "panel has zero size (it may be hidden)";
    return res;
  }
#if defined(__APPLE__)
  id nsview = reinterpret_cast<id>(win->GetHandle());
  if (nsview) {
    using BoundsFn = CGRect (*)(id, SEL);
    CGRect bounds = reinterpret_cast<BoundsFn>(objc_msgSend)(
        nsview, sel_registerName("bounds"));
    if (bounds.size.width > 0 && bounds.size.height > 0) {
      using RepFn = id (*)(id, SEL, CGRect);
      id rep = reinterpret_cast<RepFn>(objc_msgSend)(
          nsview, sel_registerName("bitmapImageRepForCachingDisplayInRect:"),
          bounds);
      if (rep) {
        using CacheFn = void (*)(id, SEL, CGRect, id);
        reinterpret_cast<CacheFn>(objc_msgSend)(
            nsview, sel_registerName("cacheDisplayInRect:toBitmapImageRep:"),
            bounds, rep);
        using PixelsFn = long (*)(id, SEL);
        long pw = reinterpret_cast<PixelsFn>(objc_msgSend)(
            rep, sel_registerName("pixelsWide"));
        long ph = reinterpret_cast<PixelsFn>(objc_msgSend)(
            rep, sel_registerName("pixelsHigh"));
        // NSBitmapImageFileTypePNG = 4
        using PngFn = id (*)(id, SEL, unsigned long, id);
        id nsdata = reinterpret_cast<PngFn>(objc_msgSend)(
            rep, sel_registerName("representationUsingType:properties:"), 4UL,
            nullptr);
        if (nsdata) {
          using LenFn = unsigned long (*)(id, SEL);
          using BytesFn = const void* (*)(id, SEL);
          const unsigned long len = reinterpret_cast<LenFn>(objc_msgSend)(
              nsdata, sel_registerName("length"));
          const void* ptr = reinterpret_cast<BytesFn>(objc_msgSend)(
              nsdata, sel_registerName("bytes"));
          if (ptr && len > 0) {
            const auto* b = static_cast<const uint8_t*>(ptr);
            res.png_bytes.assign(b, b + len);
            res.width = static_cast<int>(pw > 0 ? pw : sz.x);
            res.height = static_cast<int>(ph > 0 ? ph : sz.y);
            res.ok = true;
            return res;
          }
        }
      }
    }
  }
#endif
  // Fallback (Windows / Linux): blit via wxWindowDC into a wxBitmap.
  wxBitmap bmp(sz.x, sz.y, 24);
  {
    wxMemoryDC mem(bmp);
    wxWindowDC src(win);
    mem.Blit(0, 0, sz.x, sz.y, &src, 0, 0);
  }
  wxImage img = bmp.ConvertToImage();
  wxMemoryOutputStream stream;
  if (!img.IsOk() || !img.SaveFile(stream, wxBITMAP_TYPE_PNG)) {
    res.error = "failed to encode panel PNG";
    return res;
  }
  const size_t len = stream.GetLength();
  res.png_bytes.resize(len);
  stream.CopyTo(res.png_bytes.data(), len);
  res.width = sz.x;
  res.height = sz.y;
  res.ok = true;
  return res;
}

}  // namespace

EditorFrame::EditorFrame(EditorScene& scene,
                         std::function<void()> on_close_project,
                         std::function<void()> on_exit_app)
    : wxFrame(nullptr, wxID_ANY, wxString::FromUTF8(scene.WindowTitle()),
              wxDefaultPosition, wxSize(1560, 920)),
      scene_(scene),
      on_close_project_(std::move(on_close_project)),
      on_exit_app_(std::move(on_exit_app)),
      aui_(this, wxAUI_MGR_DEFAULT | wxAUI_MGR_ALLOW_ACTIVE_PANE |
                     wxAUI_MGR_LIVE_RESIZE) {
  BuildMenuBar();
  BuildToolbar();
  BuildAuiPanes();
  SetupMenuBindings();
  // Items and panel toggles extensions add at run time use ids from one
  // contiguous block, so a single handler covers them.
  Bind(wxEVT_MENU, &EditorFrame::OnExtensionMenu, this, kExtensionMenuIdBase,
       kExtensionMenuIdBase + kExtensionMenuIdCount - 1);

  // Status bar for live hints & path info
  CreateStatusBar(2);
  if (auto* sb = GetStatusBar()) {
    const int widths[2] = {-1, 280};
    sb->SetStatusWidths(2, widths);
  }

  Bind(wxEVT_CHAR_HOOK, &EditorFrame::OnCharHook, this);
  Bind(wxEVT_CLOSE_WINDOW, &EditorFrame::OnClose, this);
  Bind(wxEVT_ACTIVATE, [this](wxActivateEvent& evt) {
    if (!evt.GetActive() && scene_panel_) {
      scene_panel_->ResetKeyState();
    }
    evt.Skip();
  });
  aui_.Bind(wxEVT_AUI_PANE_CLOSE, &EditorFrame::OnAuiPaneClose, this);
  aui_.Bind(wxEVT_AUI_PANE_BUTTON, &EditorFrame::OnAuiPaneButton, this);
  Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent& evt) {
    const wxPoint screen_pos = evt.GetPosition();
    if (screen_pos == wxDefaultPosition) {
      evt.Skip();
      return;
    }
    const wxPoint client_pt = ScreenToClient(screen_pos);
    if (aui_.IsCaptionOrChromeHit(client_pt)) {
      ShowWindowsPopupMenu(screen_pos);
      return;
    }
    evt.Skip();
  });

  SyncWindowMenuChecks();
#if defined(__APPLE__)
  SyncMetalHudControls();
#endif
  RefreshToolbarAndStatus();
  RestoreWindowGeometry(*this, scene_.Settings().editor_window,
                        wxSize(1560, 920));
  Bind(wxEVT_MOVE, [this](wxMoveEvent& evt) {
    if (!closing_ && IsShownOnScreen()) {
      CaptureWindowGeometry(*this, scene_.Settings().editor_window);
    }
    evt.Skip();
  });
  Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
    if (!closing_ && IsShownOnScreen()) {
      CaptureWindowGeometry(*this, scene_.Settings().editor_window);
    }
    evt.Skip();
  });
  if (scene_.Settings().popout_ui_builder ||
      scene_.Settings().popout_input_actions ||
      scene_.Settings().popout_camera_preview) {
    CallAfter([this]() {
      if (closing_) return;
      if (scene_.Settings().popout_ui_builder) ShowUIBuilderPopout(true);
      if (scene_.Settings().popout_input_actions) ShowInputActionsPopout(true);
      if (scene_.Settings().popout_animator) ShowAnimatorPopout(true);
      if (scene_.Settings().popout_camera_preview) {
        ShowCameraPreviewPopout(true);
      }
    });
  }

  CallAfter([this]() {
    if (closing_) return;
    const auto state = EditorUpdater::LoadState();
    if (state.loaded && state.editor_update_available) {
      available_update_version_ =
          state.latest_tag.empty() ? state.latest_version : state.latest_tag;
    }
    if (EditorUpdater::ShouldAutoCheck(scene_.Settings(), state)) {
      EditorUpdater::LaunchUpdateCheck(scene_.Settings());
    }
  });

  scene_.SetPanelCaptureHooks(
      [this]() {
        std::vector<EditorScene::PanelInfo> list;
        const wxSize fsz = GetSize();
        list.push_back(
            {"editor", "Mercury Editor", IsShownOnScreen(), fsz.x, fsz.y});
        auto& panes = aui_.GetAllPanes();
        for (size_t i = 0; i < panes.GetCount(); ++i) {
          const wxAuiPaneInfo& p = panes.Item(i);
          if (!p.window) continue;
          const wxSize psz = p.window->GetSize();
          list.push_back({p.name.ToStdString(), p.caption.ToStdString(),
                          p.IsShown(), psz.x, psz.y});
        }
        if (ui_builder_frame_) {
          const wxSize s = ui_builder_frame_->GetSize();
          list.push_back({"ui_builder_popout", "UI Builder (Popout)",
                          ui_builder_frame_->IsShownOnScreen(), s.x, s.y});
        }
        if (input_actions_frame_) {
          const wxSize s = input_actions_frame_->GetSize();
          list.push_back({"input_actions_popout", "Input Actions (Popout)",
                          input_actions_frame_->IsShownOnScreen(), s.x, s.y});
        }
        if (animator_frame_) {
          const wxSize s = animator_frame_->GetSize();
          list.push_back({"animator_popout", "Animator (Popout)",
                          animator_frame_->IsShownOnScreen(), s.x, s.y});
        }
        if (camera_preview_frame_) {
          const wxSize s = camera_preview_frame_->GetSize();
          list.push_back({"camera_preview", "Camera Preview",
                          camera_preview_frame_->IsShownOnScreen(), s.x, s.y});
        }
        return list;
      },
      [this](std::string_view panel_id) -> EditorScene::PanelCaptureResult {
        wxWindow* target = nullptr;
        if (panel_id == "editor" || panel_id == "window") {
          target = this;
        } else if (panel_id == "camera_preview" && camera_preview_frame_) {
          target = camera_preview_frame_;
        } else if (panel_id == "ui_builder" && ui_builder_frame_ &&
                   ui_builder_frame_->IsShown()) {
          target = ui_builder_frame_;
        } else if (panel_id == "input_actions" && input_actions_frame_ &&
                   input_actions_frame_->IsShown()) {
          target = input_actions_frame_;
        } else if (panel_id == "animator" && animator_frame_ &&
                   animator_frame_->IsShown()) {
          target = animator_frame_;
        } else {
          wxAuiPaneInfo& pane = aui_.GetPane(std::string(panel_id));
          if (pane.IsOk() && pane.window) {
            if (!pane.IsShown()) {
              return {false,
                      0,
                      0,
                      {},
                      std::format("panel '{}' is currently hidden", panel_id)};
            }
            target = pane.window;
          }
        }
        if (!target) {
          return {false,
                  0,
                  0,
                  {},
                  std::format("unknown editor panel '{}' (call with "
                              "panel=\"list\" to see available panels)",
                              panel_id)};
        }
        return CaptureWxWindowToPng(target);
      });
}

EditorFrame::~EditorFrame() {
  CallAfter([this]() {
    if (closing_) return;
    const auto state = EditorUpdater::LoadState();
    if (state.loaded && state.editor_update_available) {
      available_update_version_ =
          state.latest_tag.empty() ? state.latest_version : state.latest_tag;
    }
    if (EditorUpdater::ShouldAutoCheck(scene_.Settings(), state)) {
      EditorUpdater::LaunchUpdateCheck(scene_.Settings());
    }
  });

  scene_.SetPanelCaptureHooks({}, {});
  DestroyChildFrames();
  aui_.UnInit();
}

void EditorFrame::DestroyChildFrames() {
  if (camera_preview_frame_) {
    CaptureWindowGeometry(*camera_preview_frame_,
                          scene_.Settings().camera_preview_window);
    camera_preview_frame_->ClearOnClosed();
    camera_preview_frame_->Destroy();
    camera_preview_frame_ = nullptr;
  }
  if (ui_builder_frame_) {
    CaptureWindowGeometry(*ui_builder_frame_,
                          scene_.Settings().ui_builder_window);
    ui_builder_frame_->ClearOnClosed();
    ui_builder_frame_->Destroy();
    ui_builder_frame_ = nullptr;
  }
  if (input_actions_frame_) {
    CaptureWindowGeometry(*input_actions_frame_,
                          scene_.Settings().input_actions_window);
    input_actions_frame_->ClearOnClosed();
    input_actions_frame_->Destroy();
    input_actions_frame_ = nullptr;
  }
  if (animator_frame_) {
    CaptureWindowGeometry(*animator_frame_, scene_.Settings().animator_window);
    animator_frame_->ClearOnClosed();
    animator_frame_->Destroy();
    animator_frame_ = nullptr;
  }
}

void EditorFrame::BuildMenuBar() {
  auto* mb = new wxMenuBar();

  auto* file_menu = new wxMenu();
  file_menu->Append(kIdFileNewMap, "New Map...\tCtrl+N");
  file_menu->Append(kIdFileOpenMap, "Open Map...\tCtrl+O");
  file_menu->Append(kIdFileSave, "Save\tCtrl+S");
  file_menu->Append(kIdFileSaveAs, "Save Map As...\tCtrl+Shift+S");
  file_menu->Append(kIdFileSetMainMap, "Set Current Map as Main Map");
  file_menu->AppendSeparator();
  file_menu->Append(kIdFileBuildGame, "Build Game...");
  file_menu->Append(kIdFilePreferences, "Preferences...");
  file_menu->AppendSeparator();
  file_menu->Append(kIdFileCloseProject, "Close Project");
  file_menu->Append(kIdFileExit, "Exit\tCtrl+Q");
  mb->Append(file_menu, "&File");

  // Note: Omit accelerator tabs on Undo/Redo/Duplicate/Delete so wxTextCtrl
  // continues receiving Del/Backspace/Ctrl+Z natively; CHAR_HOOK handles them
  // cleanly whenever focus is outside text entry widgets.
  auto* edit_menu = new wxMenu();
  edit_menu->Append(kIdEditUndo, "Undo    (Ctrl+Z)");
  edit_menu->Append(kIdEditRedo, "Redo    (Ctrl+Shift+Z)");
  edit_menu->AppendSeparator();
  edit_menu->Append(kIdEditDuplicate, "Duplicate    (Ctrl+D)");
  edit_menu->Append(kIdEditDelete, "Delete    (Del)");
  mb->Append(edit_menu, "&Edit");

  auto* go_menu = new wxMenu();
  auto* sub_3d = new wxMenu();
  auto* sub_light = new wxMenu();
  bool inserted_3d = false;
  bool inserted_light = false;
  for (const auto& item : kPresets) {
    const int id = kIdCreateBase + item.offset;
    if (!item.submenu) {
      if (item.offset == 0) {
        go_menu->Append(id, item.label);
        go_menu->AppendSeparator();
      } else {
        go_menu->Append(id, item.label);
      }
    } else if (std::string(item.submenu) == "3D Object") {
      sub_3d->Append(id, item.label);
      if (!inserted_3d) {
        go_menu->AppendSubMenu(sub_3d, "3D Object");
        inserted_3d = true;
      }
    } else if (std::string(item.submenu) == "Light") {
      sub_light->Append(id, item.label);
      if (!inserted_light) {
        go_menu->AppendSubMenu(sub_light, "Light");
        inserted_light = true;
      }
    }
  }
  mb->Append(go_menu, "&GameObject");

  auto* proj_menu = new wxMenu();
  proj_menu->Append(kIdProjectBuildScripts, "Build Project\tF7");
  proj_menu->Append(kIdProjectTogglePlay, "Play / Stop\tF5");
  proj_menu->Append(
      kIdProjectBakeGI, "Bake Scene GI (.mgi)",
      "Bake multi-bounce 3D SH indirect lighting and sky occlusion next to "
      "the current map for instant native and WebGL2 playback");
  proj_menu->Append(kIdProjectOpenInIde, "Open in IDE\tCtrl+Shift+I");
#if defined(__APPLE__)
  mi_metal_hud_ = proj_menu->AppendCheckItem(
      kIdProjectMetalHud, "Metal Performance HUD on Play",
      "Show macOS Metal FPS, GPU, and memory HUD for the game during Play");
#endif
  proj_menu->AppendSeparator();
  proj_menu->Append(kIdProjectReloadSystems, "Reload Systems");
  proj_menu->Append(kIdProjectTrustSystems, "Trust Editor Systems...");
  proj_menu->AppendSeparator();
  proj_menu->Append(kIdProjectMigrateStructure, "Migrate Project Structure...");
  mb->Append(proj_menu, "&Project");

  auto* build_menu = new wxMenu();
  build_menu->Append(kIdBuildPackageDialog, "Build & Package...\tCtrl+B");
  build_menu->AppendSeparator();
  build_menu->Append(kIdBuildPackageMacOS, "Package for macOS...");
  build_menu->Append(kIdBuildPackageLinux, "Package for Linux...");
  build_menu->Append(kIdBuildPackageWeb, "Package for Web (WebAssembly)...");
  build_menu->AppendSeparator();
  build_menu->Append(kIdBuildScripts, "Build Project Scripts\tF7");
  mb->Append(build_menu, "&Build");

  window_menu_ = new wxMenu();
  mi_hierarchy_ = window_menu_->AppendCheckItem(kIdWinHierarchy, "Hierarchy");
  mi_scene_ = window_menu_->AppendCheckItem(kIdWinScene, "Scene Viewport");
  mi_inspector_ = window_menu_->AppendCheckItem(kIdWinInspector, "Inspector");
  mi_project_ = window_menu_->AppendCheckItem(kIdWinProject, "Project Browser");
  mi_console_ = window_menu_->AppendCheckItem(kIdWinConsole, "Console");
  mi_vcs_ = window_menu_->AppendCheckItem(kIdWinVcs, "Version Control");
  window_menu_->AppendSeparator();
  mi_uibuilder_ = window_menu_->AppendCheckItem(kIdWinUIBuilder, "UI Builder");
  mi_input_actions_ =
      window_menu_->AppendCheckItem(kIdWinInputActions, "Input Actions");
  mi_animator_ = window_menu_->AppendCheckItem(kIdWinAnimator, "Animator");
  mi_flamegraph_ =
      window_menu_->AppendCheckItem(kIdWinFlamegraph, "Flamegraph Profiler");
  window_menu_->Append(kIdWinPopoutUIBuilder, "Pop Out UI Builder Window...");
  window_menu_->Append(kIdWinPopoutInputActions,
                       "Pop Out Input Actions Window...");
  window_menu_->Append(kIdWinPopoutAnimator, "Pop Out Animator Window...");
  mi_cam_preview_ = window_menu_->AppendCheckItem(
      kIdWinCameraPreview, "Camera Preview Floating Window");
  window_menu_->AppendSeparator();
  window_menu_->Append(kIdWinDockAll, "Dock All Floating Panels");
  window_menu_->Append(kIdWinResetLayout, "Reset Window Layout");
  mb->Append(window_menu_, "&Window");

  auto* help_menu = new wxMenu();
  help_menu->Append(kIdHelpCheckForUpdates, "Check for Updates...");
  help_menu->Append(kIdHelpCrashReports, "Crash Reports...");
  help_menu->AppendSeparator();
  help_menu->Append(wxID_ABOUT, "About Mercury Editor");
  mb->Append(help_menu, "&Help");

  SetMenuBar(mb);
}

void EditorFrame::BuildToolbar() {
  toolbar_ = new wxPanel(this);
  auto* s = new wxBoxSizer(wxHORIZONTAL);

  play_btn_ = new wxButton(toolbar_, wxID_ANY, "Play (F5)");
  play_btn_->Bind(wxEVT_BUTTON,
                  [this](wxCommandEvent&) { HandleTogglePlay(); });

  build_scripts_btn_ = new wxButton(toolbar_, wxID_ANY, "Build");
  build_scripts_btn_->Bind(wxEVT_BUTTON,
                           [this](wxCommandEvent&) { HandleBuildProject(); });

  build_game_btn_ = new wxButton(toolbar_, wxID_ANY, "Build Game...");
  build_game_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    ShowReleaseBuildDialog(this, scene_);
  });

  open_ide_btn_ = new wxButton(toolbar_, wxID_ANY, "Open in IDE");
  open_ide_btn_->SetToolTip(
      "Open the project in your configured IDE with Mercury SDK include paths "
      "(INCLUDE / compile_commands.json)");
  open_ide_btn_->Bind(wxEVT_BUTTON,
                      [this](wxCommandEvent&) { scene_.OpenProjectInIDE(); });

  windows_btn_ = new wxButton(toolbar_, wxID_ANY,
                              wxString::FromUTF8("Windows \xE2\x96\xBE"));
  windows_btn_->SetToolTip(
      "Show or hide editor panels (Console, Version Control, Inspector, etc.)");
  windows_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    const wxPoint below =
        windows_btn_->ClientToScreen(wxPoint(0, windows_btn_->GetSize().y));
    ShowWindowsPopupMenu(below);
  });

#if defined(__APPLE__)
  metal_hud_cb_ = new wxCheckBox(toolbar_, wxID_ANY, "Metal HUD");
  metal_hud_cb_->SetToolTip(
      "Show macOS Metal Performance HUD (FPS, GPU, memory) in the game when "
      "pressing Play");
  metal_hud_cb_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& evt) {
    SetMetalHudEnabled(evt.IsChecked());
  });
#endif

  save_btn_ = new wxButton(toolbar_, wxID_ANY, "Save");
  save_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    scene_.SaveAllDirty();
    RefreshToolbarAndStatus();
  });

  undo_btn_ = new wxButton(toolbar_, wxID_ANY, "Undo");
  redo_btn_ = new wxButton(toolbar_, wxID_ANY, "Redo");
  undo_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { scene_.Undo(); });
  redo_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { scene_.Redo(); });

  ApplyButtonIconAndPadding(save_btn_, EditorIcon::kSave);
  ApplyButtonIconAndPadding(undo_btn_, EditorIcon::kUndo);
  ApplyButtonIconAndPadding(redo_btn_, EditorIcon::kRedo);
  ApplyButtonIconAndPadding(play_btn_, EditorIcon::kPlay);
  ApplyButtonIconAndPadding(build_scripts_btn_, EditorIcon::kBuildScripts);
  ApplyButtonIconAndPadding(build_game_btn_, EditorIcon::kBuildGame);

  map_status_lbl_ = new wxStaticText(toolbar_, wxID_ANY, "");

  fps_lbl_ = new wxStaticText(toolbar_, wxID_ANY, "0 fps");
  fps_lbl_->SetForegroundColour(
      wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  fps_lbl_->SetToolTip("Game renderer frames per second");

  s->AddSpacer(6);
  s->Add(save_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  s->Add(undo_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  s->Add(redo_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
  s->Add(new wxStaticLine(toolbar_, wxID_ANY, wxDefaultPosition, wxSize(1, 20),
                          wxLI_VERTICAL),
         0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
  s->Add(play_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  s->Add(build_scripts_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  s->Add(build_game_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  s->Add(open_ide_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
  s->Add(windows_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
#if defined(__APPLE__)
  if (metal_hud_cb_) {
    s->Add(metal_hud_cb_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
  }
#endif
  s->Add(map_status_lbl_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
  s->Add(fps_lbl_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);
  toolbar_->SetSizer(s);
  toolbar_->SetMinSize(wxSize(-1, 38));

  auto on_toolbar_context = [this](wxContextMenuEvent& evt) {
    ShowWindowsPopupMenu(evt.GetPosition());
  };
  toolbar_->Bind(wxEVT_CONTEXT_MENU, on_toolbar_context);
  map_status_lbl_->Bind(wxEVT_CONTEXT_MENU, on_toolbar_context);
  fps_lbl_->Bind(wxEVT_CONTEXT_MENU, on_toolbar_context);
}

void EditorFrame::BuildAuiPanes() {
  scene_panel_ = new SceneViewportPanel(this, scene_);

  hierarchy_panel_ = new HierarchyPanel(this, scene_);
  inspector_panel_ = new InspectorPanel(this, scene_);
  project_panel_ = new ProjectBrowserPanel(this, scene_);
  console_panel_ = new ConsolePanel(this, scene_);
  vcs_panel_ = new VcsPanel(this, scene_);
  ui_builder_panel_ = new UIBuilderPanel(this, scene_);
  input_actions_panel_ = new InputActionsPanel(this, scene_);
  animator_panel_ = new AnimatorPanel(this, scene_);
  flamegraph_panel_ = new FlamegraphPanel(this, scene_);

  scene_panel_->SetOnPopoutPreview(
      [this](bool show) { ShowCameraPreviewPopout(show); });
  ui_builder_panel_->SetOnPopout(
      [this](bool show) { ShowUIBuilderPopout(show); });
  input_actions_panel_->SetOnPopout(
      [this](bool show) { ShowInputActionsPopout(show); });
  animator_panel_->SetOnPopout([this](bool show) { ShowAnimatorPopout(show); });

  aui_.AddPane(toolbar_, wxAuiPaneInfo()
                             .Name("toolbar")
                             .ToolbarPane()
                             .Top()
                             .PaneBorder(false)
                             .Gripper(false)
                             .LeftDockable(false)
                             .RightDockable(false)
                             .BottomDockable(false)
                             .MinSize(wxSize(-1, 38))
                             .BestSize(wxSize(-1, 38)));

  aui_.AddPane(scene_panel_, wxAuiPaneInfo()
                                 .Name("scene")
                                 .Caption("Scene Viewport")
                                 .CenterPane()
                                 .Show(scene_.Settings().show_scene));

  aui_.AddPane(hierarchy_panel_, wxAuiPaneInfo()
                                     .Name("hierarchy")
                                     .Caption("Hierarchy")
                                     .Left()
                                     .Layer(1)
                                     .BestSize(wxSize(270, 520))
                                     .MinSize(wxSize(190, 200))
                                     .Show(scene_.Settings().show_hierarchy)
                                     .PinButton(true)
                                     .CloseButton(true));

  aui_.AddPane(inspector_panel_, wxAuiPaneInfo()
                                     .Name("inspector")
                                     .Caption("Inspector")
                                     .Right()
                                     .Layer(1)
                                     .BestSize(wxSize(360, 520))
                                     .MinSize(wxSize(260, 200))
                                     .Show(scene_.Settings().show_inspector)
                                     .PinButton(true)
                                     .CloseButton(true));

  aui_.AddPane(project_panel_, wxAuiPaneInfo()
                                   .Name("project")
                                   .Caption("Project Browser")
                                   .Bottom()
                                   .Layer(0)
                                   .Position(0)
                                   .BestSize(wxSize(680, 250))
                                   .MinSize(wxSize(240, 150))
                                   .Show(scene_.Settings().show_project)
                                   .PinButton(true)
                                   .CloseButton(true));

  aui_.AddPane(console_panel_, wxAuiPaneInfo()
                                   .Name("console")
                                   .Caption("Console")
                                   .Bottom()
                                   .Layer(0)
                                   .Position(1)
                                   .BestSize(wxSize(460, 250))
                                   .MinSize(wxSize(220, 150))
                                   .Show(scene_.Settings().show_console)
                                   .PinButton(true)
                                   .CloseButton(true));

  aui_.AddPane(vcs_panel_, wxAuiPaneInfo()
                               .Name("vcs")
                               .Caption("Version Control")
                               .Bottom()
                               .Layer(0)
                               .Position(2)
                               .BestSize(wxSize(480, 260))
                               .MinSize(wxSize(240, 160))
                               .Show(scene_.Settings().show_vcs)
                               .PinButton(true)
                               .CloseButton(true));

  aui_.AddPane(flamegraph_panel_, wxAuiPaneInfo()
                                      .Name("flamegraph")
                                      .Caption("Flamegraph Profiler")
                                      .Bottom()
                                      .Layer(0)
                                      .Position(3)
                                      .BestSize(wxSize(640, 260))
                                      .MinSize(wxSize(320, 180))
                                      .Show(scene_.Settings().show_flamegraph)
                                      .PinButton(true)
                                      .CloseButton(true));

  aui_.AddPane(ui_builder_panel_,
               wxAuiPaneInfo()
                   .Name("ui_builder")
                   .Caption("UI Builder")
                   .Bottom()
                   .Layer(2)
                   .BestSize(wxSize(980, 380))
                   .MinSize(wxSize(480, 280))
                   .Show(scene_.Settings().show_ui_builder &&
                         !scene_.Settings().popout_ui_builder)
                   .PinButton(true)
                   .CloseButton(true));

  aui_.AddPane(input_actions_panel_,
               wxAuiPaneInfo()
                   .Name("input_actions")
                   .Caption("Input Actions")
                   .Bottom()
                   .Layer(2)
                   .BestSize(wxSize(880, 360))
                   .MinSize(wxSize(440, 260))
                   .Show(scene_.Settings().show_input_actions &&
                         !scene_.Settings().popout_input_actions)
                   .PinButton(true)
                   .CloseButton(true));

  aui_.AddPane(animator_panel_, wxAuiPaneInfo()
                                    .Name("animator")
                                    .Caption("Animator")
                                    .Bottom()
                                    .Layer(2)
                                    .BestSize(wxSize(980, 400))
                                    .MinSize(wxSize(520, 280))
                                    .Show(scene_.Settings().show_animator &&
                                          !scene_.Settings().popout_animator)
                                    .PinButton(true)
                                    .CloseButton(true));

  aui_.Update();
  default_perspective_ = aui_.SavePerspective();

  // Load saved perspective from editor.cfg (falling back to legacy
  // editor_aui_layout.txt if present).
  std::string saved = scene_.Settings().aui_perspective;
  if (saved.empty()) {
    std::ifstream in(LayoutFilePath());
    if (in.is_open()) {
      std::ostringstream ss;
      ss << in.rdbuf();
      saved = ss.str();
    }
  }
  if (!saved.empty()) {
    aui_.LoadPerspective(wxString::FromUTF8(saved), false);
    auto apply_show = [&](const char* name, bool show) {
      if (auto& p = aui_.GetPane(name); p.IsOk()) p.Show(show);
    };
    apply_show("hierarchy", scene_.Settings().show_hierarchy);
    apply_show("scene", scene_.Settings().show_scene);
    apply_show("inspector", scene_.Settings().show_inspector);
    apply_show("project", scene_.Settings().show_project);
    apply_show("console", scene_.Settings().show_console);
    apply_show("vcs", scene_.Settings().show_vcs);
    apply_show("flamegraph", scene_.Settings().show_flamegraph);
    apply_show("ui_builder", scene_.Settings().show_ui_builder &&
                                 !scene_.Settings().popout_ui_builder);
    apply_show("input_actions", scene_.Settings().show_input_actions &&
                                    !scene_.Settings().popout_input_actions);
    wxAuiPaneInfoArray& panes = aui_.GetAllPanes();
    for (size_t i = 0; i < panes.GetCount(); ++i) {
      auto& p = panes.Item(i);
      if (p.name != "toolbar" && p.name != "scene") {
        p.PinButton(true);
      }
    }
    aui_.Update();
  }
}

void EditorFrame::SetupMenuBindings() {
  Bind(wxEVT_MENU, [this](wxCommandEvent&) { HandleNewMap(); }, kIdFileNewMap);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { HandleOpenMap(); }, kIdFileOpenMap);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { scene_.SaveAllDirty(); },
      kIdFileSave);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { HandleSaveMapAs(); },
      kIdFileSaveAs);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { scene_.SetMainMap(); },
      kIdFileSetMainMap);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) { ShowReleaseBuildDialog(this, scene_); },
      kIdFileBuildGame);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        if (ShowPreferencesDialog(this, scene_)) {
          if (console_panel_) console_panel_->ApplySettings();
#if defined(__APPLE__)
          SyncMetalHudControls();
#endif
        }
      },
      kIdFilePreferences);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        if (!ConfirmDiscardOrSave("Close this project?")) return;
        PersistWindowStates();
        DestroyChildFrames();
        scene_.CloseProject();
        if (on_close_project_) {
          CallAfter([cb = on_close_project_]() { cb(); });
        }
      },
      kIdFileCloseProject);
  Bind(wxEVT_MENU, [this](wxCommandEvent&) { Close(false); }, kIdFileExit);

  Bind(wxEVT_MENU, [this](wxCommandEvent&) { scene_.Undo(); }, kIdEditUndo);
  Bind(wxEVT_MENU, [this](wxCommandEvent&) { scene_.Redo(); }, kIdEditRedo);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { scene_.DuplicateSelected(); },
      kIdEditDuplicate);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { scene_.DeleteSelected(); },
      kIdEditDelete);

  for (const auto& item : kPresets) {
    Bind(
        wxEVT_MENU,
        [this, preset = item.preset](wxCommandEvent&) {
          MapNode* parent = scene_.GetSelectedNode();
          if (!parent) parent = scene_.GetMap().GetRoot();
          if (parent) scene_.CreatePreset(parent, preset);
        },
        kIdCreateBase + item.offset);
  }

  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { HandleBuildProject(); },
      kIdProjectBuildScripts);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) { ShowReleaseBuildDialog(this, scene_); },
      kIdBuildPackageDialog);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        ShowReleaseBuildDialog(this, scene_, ReleaseBuild::Target::kMacOS);
      },
      kIdBuildPackageMacOS);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        ShowReleaseBuildDialog(this, scene_, ReleaseBuild::Target::kLinux);
      },
      kIdBuildPackageLinux);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        ShowReleaseBuildDialog(this, scene_, ReleaseBuild::Target::kWeb);
      },
      kIdBuildPackageWeb);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { HandleBuildProject(); },
      kIdBuildScripts);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { HandleTogglePlay(); },
      kIdProjectTogglePlay);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        auto* host = scene_.GetRenderHost();
        if (!host) {
          PDebug::warn("Bake Scene GI: renderer not ready");
          return;
        }
        std::string save_path;
        if (auto proj = scene_.GetProject();
            proj && !scene_.GetMapPath().empty()) {
          std::filesystem::path map_file = proj->Resolve(scene_.GetMapPath());
          if (!map_file.empty()) {
            map_file.replace_extension(".mgi");
            save_path = map_file.string();
          }
        }
        RenderHost::GIBakeResult result;
        std::string err;
        if (!host->BakeSceneGINow(save_path, &result, &err)) {
          PDebug::error("Bake Scene GI failed: {}", err);
          return;
        }
        PDebug::info("Baked Scene GI ({}x{}x{} probes) in {:.0f} ms{}",
                     result.nx, result.ny, result.nz, result.elapsed_ms,
                     result.path.empty() ? "" : " -> " + result.path);
      },
      kIdProjectBakeGI);
#if defined(__APPLE__)
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { SetMetalHudEnabled(evt.IsChecked()); },
      kIdProjectMetalHud);
#endif
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        if (on_reload_systems_) on_reload_systems_();
      },
      kIdProjectReloadSystems);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { scene_.OpenProjectInIDE(); },
      kIdProjectOpenInIde);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        if (on_trust_systems_) on_trust_systems_();
      },
      kIdProjectTrustSystems);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { HandleMigrateProject(false); },
      kIdProjectMigrateStructure);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        ShowCheckForUpdatesDialog(this, scene_, [this]() {
          if (on_exit_app_) on_exit_app_();
        });
      },
      kIdHelpCheckForUpdates);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { ShowCrashReportsDialog(this); },
      kIdHelpCrashReports);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { ShowAboutDialog(this); },
      wxID_ABOUT);

  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { TogglePane("hierarchy", evt.IsChecked()); },
      kIdWinHierarchy);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { TogglePane("scene", evt.IsChecked()); },
      kIdWinScene);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { TogglePane("inspector", evt.IsChecked()); },
      kIdWinInspector);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { TogglePane("project", evt.IsChecked()); },
      kIdWinProject);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { TogglePane("console", evt.IsChecked()); },
      kIdWinConsole);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) {
        scene_.Settings().show_vcs = evt.IsChecked();
        scene_.Settings().Save();
        TogglePane("vcs", evt.IsChecked());
      },
      kIdWinVcs);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) {
        scene_.Settings().show_flamegraph = evt.IsChecked();
        scene_.Settings().Save();
        TogglePane("flamegraph", evt.IsChecked());
      },
      kIdWinFlamegraph);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) {
        scene_.Settings().show_ui_builder = evt.IsChecked();
        scene_.Settings().Save();
        if (evt.IsChecked() && ui_builder_frame_) {
          ui_builder_frame_->Raise();
        } else {
          if (!evt.IsChecked() && ui_builder_frame_) {
            ShowUIBuilderPopout(false);
          }
          TogglePane("ui_builder", evt.IsChecked());
        }
      },
      kIdWinUIBuilder);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) {
        scene_.Settings().show_input_actions = evt.IsChecked();
        scene_.Settings().Save();
        if (evt.IsChecked() && input_actions_frame_) {
          input_actions_frame_->Raise();
        } else {
          if (!evt.IsChecked() && input_actions_frame_) {
            ShowInputActionsPopout(false);
          }
          TogglePane("input_actions", evt.IsChecked());
        }
      },
      kIdWinInputActions);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) {
        scene_.Settings().show_animator = evt.IsChecked();
        scene_.Settings().Save();
        if (evt.IsChecked() && animator_frame_) {
          animator_frame_->Raise();
        } else {
          if (!evt.IsChecked() && animator_frame_) {
            ShowAnimatorPopout(false);
          }
          TogglePane("animator", evt.IsChecked());
        }
      },
      kIdWinAnimator);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { ShowUIBuilderPopout(true); },
      kIdWinPopoutUIBuilder);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { ShowInputActionsPopout(true); },
      kIdWinPopoutInputActions);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { ShowAnimatorPopout(true); },
      kIdWinPopoutAnimator);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent& evt) { ShowCameraPreviewPopout(evt.IsChecked()); },
      kIdWinCameraPreview);
  Bind(
      wxEVT_MENU, [this](wxCommandEvent&) { DockAllFloatingPanels(); },
      kIdWinDockAll);
  Bind(
      wxEVT_MENU,
      [this](wxCommandEvent&) {
        if (!default_perspective_.empty()) {
          ShowCameraPreviewPopout(false);
          if (ui_builder_frame_) {
            CaptureWindowGeometry(*ui_builder_frame_,
                                  scene_.Settings().ui_builder_window);
            ui_builder_frame_->ClearOnClosed();
            ui_builder_frame_->Destroy();
            ui_builder_frame_ = nullptr;
          }
          if (input_actions_frame_) {
            CaptureWindowGeometry(*input_actions_frame_,
                                  scene_.Settings().input_actions_window);
            input_actions_frame_->ClearOnClosed();
            input_actions_frame_->Destroy();
            input_actions_frame_ = nullptr;
          }
          if (animator_frame_) {
            CaptureWindowGeometry(*animator_frame_,
                                  scene_.Settings().animator_window);
            animator_frame_->ClearOnClosed();
            animator_frame_->Destroy();
            animator_frame_ = nullptr;
          }
          aui_.LoadPerspective(default_perspective_, true);
          scene_.Settings().popout_camera_preview = false;
          scene_.Settings().popout_ui_builder = false;
          scene_.Settings().popout_input_actions = false;
          scene_.Settings().popout_animator = false;
          PersistWindowStates();
          SyncWindowMenuChecks();
        }
      },
      kIdWinResetLayout);
}

void EditorFrame::TogglePane(const char* pane_name, bool show) {
  auto& pane = aui_.GetPane(pane_name);
  if (!pane.IsOk()) return;
  const bool was_shown = pane.IsShown();
  pane.Show(show);
  aui_.Update();
  PersistWindowStates();
  SyncWindowMenuChecks();
  if (show && !was_shown && pane_name && *pane_name) {
    Sentry::RecordUsageCount("mercury.editor.panel.opened", 1,
                             {{"panel", pane_name}, {"mode", "docked"}});
  }
}

void EditorFrame::DockPane(const wxString& pane_name) {
  if (closing_) return;
  auto& pane = aui_.GetPane(pane_name);
  if (!pane.IsOk()) return;
  pane.Dock().Show(true);
  if (pane_name == "ui_builder") {
    scene_.Settings().popout_ui_builder = false;
  } else if (pane_name == "input_actions") {
    scene_.Settings().popout_input_actions = false;
  } else if (pane_name == "animator") {
    scene_.Settings().popout_animator = false;
  }
  aui_.Update();
  PersistWindowStates();
  SyncWindowMenuChecks();
}

void EditorFrame::DockAllFloatingPanels() {
  if (closing_) return;
  wxAuiPaneInfoArray& panes = aui_.GetAllPanes();
  for (size_t i = 0; i < panes.GetCount(); ++i) {
    auto& p = panes.Item(i);
    if (p.IsFloating()) {
      p.Dock();
    }
  }
  if (ui_builder_frame_) {
    CaptureWindowGeometry(*ui_builder_frame_,
                          scene_.Settings().ui_builder_window);
    ui_builder_frame_->ClearOnClosed();
    ui_builder_frame_->Destroy();
    ui_builder_frame_ = nullptr;
    scene_.Settings().popout_ui_builder = false;
    if (auto& p = aui_.GetPane("ui_builder"); p.IsOk()) {
      p.Dock().Show(true);
    }
  }
  if (input_actions_frame_) {
    CaptureWindowGeometry(*input_actions_frame_,
                          scene_.Settings().input_actions_window);
    input_actions_frame_->ClearOnClosed();
    input_actions_frame_->Destroy();
    input_actions_frame_ = nullptr;
    scene_.Settings().popout_input_actions = false;
    if (auto& p = aui_.GetPane("input_actions"); p.IsOk()) {
      p.Dock().Show(true);
    }
  }
  if (animator_frame_) {
    CaptureWindowGeometry(*animator_frame_, scene_.Settings().animator_window);
    animator_frame_->ClearOnClosed();
    animator_frame_->Destroy();
    animator_frame_ = nullptr;
    scene_.Settings().popout_animator = false;
    if (auto& p = aui_.GetPane("animator"); p.IsOk()) {
      p.Dock().Show(true);
    }
  }
  ShowCameraPreviewPopout(false);
  aui_.Update();
  PersistWindowStates();
  SyncWindowMenuChecks();
}

void EditorFrame::ShowCameraPreviewPopout(bool show) {
  if (show) {
    if (!camera_preview_frame_) {
      camera_preview_frame_ = new CameraPreviewFrame(this, scene_, [this]() {
        if (camera_preview_frame_) {
          CaptureWindowGeometry(*camera_preview_frame_,
                                scene_.Settings().camera_preview_window);
        }
        camera_preview_frame_ = nullptr;
        if (!closing_ && scene_panel_) {
          scene_panel_->SetPreviewPoppedOut(false);
          scene_.Settings().popout_camera_preview = false;
          PersistWindowStates();
          SyncWindowMenuChecks();
        }
      });
      RestoreWindowGeometry(*camera_preview_frame_,
                            scene_.Settings().camera_preview_window,
                            wxSize(420, 290));
      camera_preview_frame_->Bind(wxEVT_MOVE, [this](wxMoveEvent& evt) {
        if (!closing_ && camera_preview_frame_ &&
            camera_preview_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*camera_preview_frame_,
                                scene_.Settings().camera_preview_window);
        }
        evt.Skip();
      });
      camera_preview_frame_->Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
        if (!closing_ && camera_preview_frame_ &&
            camera_preview_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*camera_preview_frame_,
                                scene_.Settings().camera_preview_window);
        }
        evt.Skip();
      });
    }
    camera_preview_frame_->Show();
    camera_preview_frame_->Raise();
    scene_panel_->SetPreviewPoppedOut(true);
    scene_.Settings().popout_camera_preview = true;
  } else if (camera_preview_frame_) {
    CaptureWindowGeometry(*camera_preview_frame_,
                          scene_.Settings().camera_preview_window);
    camera_preview_frame_->ClearOnClosed();
    camera_preview_frame_->Destroy();
    camera_preview_frame_ = nullptr;
    scene_panel_->SetPreviewPoppedOut(false);
    scene_.Settings().popout_camera_preview = false;
  }
  PersistWindowStates();
  SyncWindowMenuChecks();
}

void EditorFrame::ShowUIBuilderPopout(bool show) {
  if (show) {
    if (!ui_builder_frame_) {
      Sentry::RecordUsageCount("mercury.editor.panel.opened", 1,
                               {{"panel", "ui_builder"}, {"mode", "popout"}});
    }
    scene_.Settings().show_ui_builder = true;
    scene_.Settings().popout_ui_builder = true;
    if (auto& p = aui_.GetPane("ui_builder"); p.IsOk()) {
      p.Show(false);
      aui_.Update();
    }
    if (!ui_builder_frame_) {
      ui_builder_frame_ = new UIBuilderFrame(this, scene_, [this]() {
        if (ui_builder_frame_) {
          CaptureWindowGeometry(*ui_builder_frame_,
                                scene_.Settings().ui_builder_window);
        }
        ui_builder_frame_ = nullptr;
        if (!closing_) {
          DockPane("ui_builder");
        }
      });
      RestoreWindowGeometry(*ui_builder_frame_,
                            scene_.Settings().ui_builder_window,
                            wxSize(1280, 780));
      ui_builder_frame_->Bind(wxEVT_MOVE, [this](wxMoveEvent& evt) {
        if (!closing_ && ui_builder_frame_ &&
            ui_builder_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*ui_builder_frame_,
                                scene_.Settings().ui_builder_window);
        }
        evt.Skip();
      });
      ui_builder_frame_->Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
        if (!closing_ && ui_builder_frame_ &&
            ui_builder_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*ui_builder_frame_,
                                scene_.Settings().ui_builder_window);
        }
        evt.Skip();
      });
    }
    ui_builder_frame_->Show();
    ui_builder_frame_->Raise();
  } else {
    if (ui_builder_frame_) {
      CaptureWindowGeometry(*ui_builder_frame_,
                            scene_.Settings().ui_builder_window);
      ui_builder_frame_->ClearOnClosed();
      ui_builder_frame_->Destroy();
      ui_builder_frame_ = nullptr;
    }
    scene_.Settings().popout_ui_builder = false;
    if (scene_.Settings().show_ui_builder) {
      DockPane("ui_builder");
      return;
    }
    if (auto& p = aui_.GetPane("ui_builder"); p.IsOk()) {
      p.Show(false);
      aui_.Update();
    }
  }
  PersistWindowStates();
  SyncWindowMenuChecks();
}

void EditorFrame::ShowInputActionsPopout(bool show) {
  if (show) {
    if (!input_actions_frame_) {
      Sentry::RecordUsageCount(
          "mercury.editor.panel.opened", 1,
          {{"panel", "input_actions"}, {"mode", "popout"}});
    }
    scene_.Settings().show_input_actions = true;
    scene_.Settings().popout_input_actions = true;
    if (auto& p = aui_.GetPane("input_actions"); p.IsOk()) {
      p.Show(false);
      aui_.Update();
    }
    if (!input_actions_frame_) {
      input_actions_frame_ = new InputActionsFrame(this, scene_, [this]() {
        if (input_actions_frame_) {
          CaptureWindowGeometry(*input_actions_frame_,
                                scene_.Settings().input_actions_window);
        }
        input_actions_frame_ = nullptr;
        if (!closing_) {
          DockPane("input_actions");
        }
      });
      RestoreWindowGeometry(*input_actions_frame_,
                            scene_.Settings().input_actions_window,
                            wxSize(980, 620));
      input_actions_frame_->Bind(wxEVT_MOVE, [this](wxMoveEvent& evt) {
        if (!closing_ && input_actions_frame_ &&
            input_actions_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*input_actions_frame_,
                                scene_.Settings().input_actions_window);
        }
        evt.Skip();
      });
      input_actions_frame_->Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
        if (!closing_ && input_actions_frame_ &&
            input_actions_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*input_actions_frame_,
                                scene_.Settings().input_actions_window);
        }
        evt.Skip();
      });
    }
    input_actions_frame_->Show();
    input_actions_frame_->Raise();
  } else {
    if (input_actions_frame_) {
      CaptureWindowGeometry(*input_actions_frame_,
                            scene_.Settings().input_actions_window);
      input_actions_frame_->ClearOnClosed();
      input_actions_frame_->Destroy();
      input_actions_frame_ = nullptr;
    }
    scene_.Settings().popout_input_actions = false;
    if (scene_.Settings().show_input_actions) {
      DockPane("input_actions");
      return;
    }
    if (auto& p = aui_.GetPane("input_actions"); p.IsOk()) {
      p.Show(false);
      aui_.Update();
    }
  }
  PersistWindowStates();
  SyncWindowMenuChecks();
}

void EditorFrame::RevealUIBuilder() {
  scene_.Settings().show_ui_builder = true;
  if (ui_builder_frame_) {
    ui_builder_frame_->Show();
    ui_builder_frame_->Raise();
  } else {
    TogglePane("ui_builder", true);
  }
}

void EditorFrame::RevealInputActions() {
  scene_.Settings().show_input_actions = true;
  if (input_actions_frame_) {
    input_actions_frame_->Show();
    input_actions_frame_->Raise();
  } else {
    TogglePane("input_actions", true);
  }
}

void EditorFrame::ShowAnimatorPopout(bool show) {
  if (show) {
    if (!animator_frame_) {
      Sentry::RecordUsageCount("mercury.editor.panel.opened", 1,
                               {{"panel", "animator"}, {"mode", "popout"}});
    }
    scene_.Settings().show_animator = true;
    scene_.Settings().popout_animator = true;
    if (auto& p = aui_.GetPane("animator"); p.IsOk()) {
      p.Show(false);
      aui_.Update();
    }
    if (!animator_frame_) {
      animator_frame_ = new AnimatorFrame(this, scene_, [this]() {
        if (animator_frame_) {
          CaptureWindowGeometry(*animator_frame_,
                                scene_.Settings().animator_window);
        }
        animator_frame_ = nullptr;
        if (!closing_) {
          DockPane("animator");
        }
      });
      RestoreWindowGeometry(*animator_frame_, scene_.Settings().animator_window,
                            wxSize(1120, 680));
      animator_frame_->Bind(wxEVT_MOVE, [this](wxMoveEvent& evt) {
        if (!closing_ && animator_frame_ &&
            animator_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*animator_frame_,
                                scene_.Settings().animator_window);
        }
        evt.Skip();
      });
      animator_frame_->Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
        if (!closing_ && animator_frame_ &&
            animator_frame_->IsShownOnScreen()) {
          CaptureWindowGeometry(*animator_frame_,
                                scene_.Settings().animator_window);
        }
        evt.Skip();
      });
    }
    animator_frame_->Show();
    animator_frame_->Raise();
  } else {
    if (animator_frame_) {
      CaptureWindowGeometry(*animator_frame_,
                            scene_.Settings().animator_window);
      animator_frame_->ClearOnClosed();
      animator_frame_->Destroy();
      animator_frame_ = nullptr;
    }
    scene_.Settings().popout_animator = false;
    if (scene_.Settings().show_animator) {
      DockPane("animator");
      return;
    }
  }
  PersistWindowStates();
  SyncWindowMenuChecks();
}

void EditorFrame::RevealAnimator() {
  scene_.Settings().show_animator = true;
  if (animator_frame_) {
    animator_frame_->Show();
    animator_frame_->Raise();
  } else {
    TogglePane("animator", true);
  }
}

void EditorFrame::SyncWindowMenuChecks() {
  if (!window_menu_) return;
  auto is_shown = [&](const char* name) {
    auto& p = aui_.GetPane(name);
    return p.IsOk() && p.IsShown();
  };
  mi_hierarchy_->Check(is_shown("hierarchy"));
  mi_scene_->Check(is_shown("scene"));
  mi_inspector_->Check(is_shown("inspector"));
  mi_project_->Check(is_shown("project"));
  mi_console_->Check(is_shown("console"));
  mi_vcs_->Check(is_shown("vcs"));
  if (mi_flamegraph_) mi_flamegraph_->Check(is_shown("flamegraph"));
  mi_uibuilder_->Check(is_shown("ui_builder") || ui_builder_frame_ != nullptr);
  mi_input_actions_->Check(is_shown("input_actions") ||
                           input_actions_frame_ != nullptr);
  mi_animator_->Check(is_shown("animator") || animator_frame_ != nullptr);
  mi_cam_preview_->Check(camera_preview_frame_ != nullptr);
}

void EditorFrame::PopulateWindowsPopupMenu(wxMenu& menu) const {
  auto is_shown = [&](const char* name) {
    const wxAuiPaneInfo& p = const_cast<MercuryAuiManager&>(aui_).GetPane(name);
    return p.IsOk() && p.IsShown();
  };
  auto add_check = [&](int id, const wxString& label, bool checked) {
    wxMenuItem* item = menu.AppendCheckItem(id, label);
    if (item) item->Check(checked);
  };

  add_check(kIdWinHierarchy, "Hierarchy", is_shown("hierarchy"));
  add_check(kIdWinScene, "Scene Viewport", is_shown("scene"));
  add_check(kIdWinInspector, "Inspector", is_shown("inspector"));
  add_check(kIdWinProject, "Project Browser", is_shown("project"));
  add_check(kIdWinConsole, "Console", is_shown("console"));
  add_check(kIdWinVcs, "Version Control", is_shown("vcs"));
  menu.AppendSeparator();
  add_check(kIdWinUIBuilder, "UI Builder",
            is_shown("ui_builder") || ui_builder_frame_ != nullptr);
  add_check(kIdWinInputActions, "Input Actions",
            is_shown("input_actions") || input_actions_frame_ != nullptr);
  add_check(kIdWinAnimator, "Animator",
            is_shown("animator") || animator_frame_ != nullptr);
  add_check(kIdWinFlamegraph, "Flamegraph Profiler", is_shown("flamegraph"));
  add_check(kIdWinCameraPreview, "Camera Preview Floating Window",
            camera_preview_frame_ != nullptr);

  if (!extension_panes_.empty()) {
    menu.AppendSeparator();
    for (const ExtensionPane& entry : extension_panes_) {
      if (!entry.window || entry.toggle_id < 0) continue;
      const wxAuiPaneInfo& pane =
          const_cast<MercuryAuiManager&>(aui_).GetPane(entry.window);
      const wxString label = pane.IsOk() && !pane.caption.empty()
                                 ? pane.caption
                                 : wxString::FromUTF8(entry.id);
      add_check(entry.toggle_id, label, pane.IsOk() && pane.IsShown());
    }
  }

  menu.AppendSeparator();
  menu.Append(kIdWinDockAll, "Dock All Floating Panels");
  menu.Append(kIdWinResetLayout, "Reset Window Layout");
}

void EditorFrame::ShowWindowsPopupMenu(const wxPoint& screen_pos) {
  if (closing_) return;
  wxMenu menu;
  PopulateWindowsPopupMenu(menu);
  const wxPoint pos =
      (screen_pos == wxDefaultPosition) ? wxGetMousePosition() : screen_pos;
  PopupMenu(&menu, ScreenToClient(pos));
}

#if defined(__APPLE__)
void EditorFrame::SetMetalHudEnabled(bool enabled) {
  scene_.Settings().show_metal_hud = enabled;
  scene_.Settings().Save();
  SyncMetalHudControls();
}

void EditorFrame::SyncMetalHudControls() {
  const bool enabled = scene_.Settings().show_metal_hud;
  if (mi_metal_hud_) mi_metal_hud_->Check(enabled);
  if (metal_hud_cb_) metal_hud_cb_->SetValue(enabled);
}
#endif

void EditorFrame::HandleBuildProject() {
  if (!EnsureNativeProjectTrusted(this, scene_)) return;
  scene_.CancelScriptReconfigure();
  if (auto p = scene_.GetProject()) scene_.PlayRef().Build(*p);
}

void EditorFrame::HandleTogglePlay() {
  auto proj = scene_.GetProject();
  if (!proj) return;
  auto& play = scene_.PlayRef();
  if (play.GetState() == PlaySession::State::kIdle) {
    if (!EnsureNativeProjectTrusted(this, scene_)) return;
    scene_.CancelScriptReconfigure();
    if (scene_.IsDirty()) scene_.SaveMap();
    play.Play(*proj, scene_.GetMapPath());
  } else {
    play.Stop();
  }
}

void EditorFrame::HandleNewMap() {
  auto proj = scene_.GetProject();
  const ProjectLayout& layout =
      proj ? proj->GetLayout()
           : ProjectLayoutForVersion(kLatestProjectLayoutVersion);
  const std::string example = layout.ResPath(layout.maps_dir, "level2.mmap");
  const std::string initial = layout.ResPath(layout.maps_dir, "new_map.mmap");
  auto name = PromptTextDialog(
      this, "New Map",
      wxString::FromUTF8("Map resource path (e.g. " + example + "):"),
      wxString::FromUTF8(initial));
  if (name.has_value() && !name->empty()) {
    scene_.NewMap(*name);
  }
}

void EditorFrame::HandleOpenMap() {
  auto proj = scene_.GetProject();
  if (!proj) return;
  if (!ConfirmDiscardOrSave("Open another map?")) return;

  std::string default_dir = proj->GetRoot().string();
  const fs::path maps_dir =
      proj->GetRoot() / std::string(proj->GetLayout().maps_dir);
  if (fs::exists(maps_dir)) {
    default_dir = maps_dir.string();
  }
  wxFileDialog dlg(this, "Open Map", wxString::FromUTF8(default_dir), "",
                   "Mercury Map (*.mmap)|*.mmap",
                   wxFD_OPEN | wxFD_FILE_MUST_EXIST);
  if (dlg.ShowModal() == wxID_OK) {
    std::string res = proj->ToResPath(fs::path(dlg.GetPath().ToStdString()));
    if (!res.empty()) scene_.OpenMap(res);
  }
}

void EditorFrame::HandleSaveMapAs() {
  auto proj = scene_.GetProject();
  if (!proj) return;
  std::string initial = scene_.GetMapPath().empty()
                            ? std::string(proj->GetLayout().default_main_map)
                            : scene_.GetMapPath();
  auto res =
      PromptTextDialog(this, "Save Map As",
                       "Resource path:", wxString::FromUTF8(initial), "Save");
  if (res.has_value() && !res->empty()) {
    scene_.SaveNewMapAs(*res);
  }
}

void EditorFrame::PromptProjectMigrationIfNeeded() {
  HandleMigrateProject(/*auto_prompt=*/true);
}

void EditorFrame::HandleMigrateProject(bool auto_prompt) {
  auto proj = scene_.GetProject();
  if (!proj) return;

  if (!proj->NeedsLayoutMigration()) {
    if (!auto_prompt) {
      wxMessageBox(
          wxString::Format(
              "This project is already using the latest folder structure "
              "(layout v%d).",
              proj->GetLayoutVersion()),
          "Project Structure Up to Date", wxOK | wxICON_INFORMATION, this);
    }
    return;
  }

  if (auto_prompt && scene_.Settings().IsLayoutMigrationDismissed(
                         proj->GetRoot(), kLatestProjectLayoutVersion)) {
    return;
  }

  ProjectMigrationOptions preview_opts;
  preview_opts.target_version = kLatestProjectLayoutVersion;
  preview_opts.rewrite_cpp_sources = true;
  const ProjectMigrationPlan plan =
      PlanProjectMigration(proj->GetFile(), preview_opts);

  const ProjectMigrationDialogResult choice =
      ShowProjectMigrationDialog(this, plan, auto_prompt);
  if (choice.action != ProjectMigrationAction::kMigrate) {
    if (auto_prompt && choice.dont_ask_again) {
      scene_.Settings().DismissLayoutMigration(proj->GetRoot(),
                                               kLatestProjectLayoutVersion);
      scene_.Settings().Save();
    }
    return;
  }

  if (scene_.HasUnsavedChanges() &&
      !ConfirmDiscardOrSave(
          "Save unsaved changes before migrating the project structure?")) {
    return;
  }

  const fs::path mproj_file = proj->GetFile();
  const fs::path project_root = proj->GetRoot();

  scene_.PlayRef().Stop();
  scene_.ReleaseRef().Cancel();
  scene_.CancelScriptReconfigure();
  scene_.VcsRef().SetProject(nullptr);
  if (on_unload_systems_) on_unload_systems_();

  ProjectMigrationOptions apply_opts;
  apply_opts.target_version = kLatestProjectLayoutVersion;
  apply_opts.rewrite_cpp_sources = choice.rewrite_cpp_sources;
  apply_opts.create_backup = choice.create_backup;

  const ProjectMigrationResult result =
      ApplyProjectMigration(mproj_file, apply_opts);
  if (!result.ok) {
    scene_.VcsRef().SetProject(proj);
    if (on_reload_systems_) on_reload_systems_();
    std::string msg = "Migration failed: " + result.error;
    if (result.rolled_back) {
      msg += "\n\nAll changes were rolled back cleanly.";
    }
    scene_.ConsoleRef().Error(msg);
    wxMessageBox(wxString::FromUTF8(msg), "Migration Failed",
                 wxOK | wxICON_ERROR, this);
    return;
  }

  scene_.Settings().ClearLayoutMigrationDismissal(project_root);
  scene_.Settings().Save();

  for (const std::string& warning : result.warnings) {
    scene_.ConsoleRef().Warn("Migration: " + warning);
  }
  scene_.ConsoleRef().Info(std::format(
      "Migrated project layout v{} -> v{} ({} folder(s) moved, {} file(s) "
      "updated, {} reference(s) rewritten).",
      result.from_version, result.to_version, result.folders_moved,
      result.files_rewritten, result.references_updated));

  // Reopen the migrated project so all panels, maps, and scaffolded files
  // reflect the new v2 layout.
  scene_.OpenProject(mproj_file);
  if (project_panel_) project_panel_->RefreshAll(true);
  if (on_reload_systems_) on_reload_systems_();

  std::string done = std::format(
      "Project migrated from layout v{} to v{}.\n\n"
      "Folders moved: {}\n"
      "Files updated: {}\n"
      "References rewritten: {}",
      result.from_version, result.to_version, result.folders_moved,
      result.files_rewritten, result.references_updated);
  if (!result.backup_path.empty()) {
    done += "\n\nBackup saved to:\n" + result.backup_path.string();
  }
  wxMessageBox(wxString::FromUTF8(done), "Project Migration Complete",
               wxOK | wxICON_INFORMATION, this);
}

bool EditorFrame::ConfirmDiscardOrSave(const wxString& action_prompt) {
  if (!scene_.HasUnsavedChanges()) return true;
  UnsavedChoice choice = ShowUnsavedChangesDialog(
      this, action_prompt + "\nYou have unsaved changes.");
  if (choice == UnsavedChoice::kCancel) return false;
  if (choice == UnsavedChoice::kSave) {
    if (!scene_.SaveAllDirty()) return false;
  } else {
    scene_.DiscardAllChanges();
  }
  return true;
}

void EditorFrame::CaptureWindowStates() {
  auto& s = scene_.Settings();
  CaptureWindowGeometry(*this, s.editor_window);
  if (camera_preview_frame_) {
    CaptureWindowGeometry(*camera_preview_frame_, s.camera_preview_window);
  }
  if (ui_builder_frame_) {
    CaptureWindowGeometry(*ui_builder_frame_, s.ui_builder_window);
  }
  if (input_actions_frame_) {
    CaptureWindowGeometry(*input_actions_frame_, s.input_actions_window);
  }
  if (animator_frame_) {
    CaptureWindowGeometry(*animator_frame_, s.animator_window);
  }
  auto pane_shown = [&](const char* name) {
    auto& p = aui_.GetPane(name);
    return p.IsOk() && p.IsShown();
  };
  s.show_hierarchy = pane_shown("hierarchy");
  s.show_scene = pane_shown("scene");
  s.show_inspector = pane_shown("inspector");
  s.show_project = pane_shown("project");
  s.show_console = pane_shown("console");
  s.show_vcs = pane_shown("vcs");
  s.show_flamegraph = pane_shown("flamegraph");
  s.popout_camera_preview = camera_preview_frame_ != nullptr;
  s.popout_ui_builder = ui_builder_frame_ != nullptr;
  s.popout_input_actions = input_actions_frame_ != nullptr;
  s.popout_animator = animator_frame_ != nullptr;
  s.show_ui_builder = pane_shown("ui_builder") || s.popout_ui_builder;
  s.show_input_actions = pane_shown("input_actions") || s.popout_input_actions;
  s.show_animator = pane_shown("animator") || s.popout_animator;
  s.aui_perspective = aui_.SavePerspective().ToStdString();
}

void EditorFrame::PersistWindowStates() {
  CaptureWindowStates();
  scene_.Settings().Save();
}

void EditorFrame::SaveLayoutPerspective() {
  PersistWindowStates();
  std::error_code ec;
  fs::create_directories(EditorSettings::ConfigDir(), ec);
  std::ofstream out(LayoutFilePath(), std::ios::trunc);
  if (out.is_open()) {
    out << scene_.Settings().aui_perspective;
  }
}

void EditorFrame::OnAuiPaneClose(wxAuiManagerEvent& evt) {
  wxAuiPaneInfo* pane = evt.GetPane();
  if (!pane) return;
  // Reset floating state so reopening a closed pane returns it docked.
  pane->Dock();
  pane->Show(false);
  CallAfter([this]() {
    if (closing_) return;
    PersistWindowStates();
    SyncWindowMenuChecks();
  });
}

void EditorFrame::OnAuiPaneButton(wxAuiManagerEvent& evt) {
  wxAuiPaneInfo* pane = evt.GetPane();
  if (!pane) {
    evt.Skip();
    return;
  }
  if (evt.GetButton() == wxAUI_BUTTON_PIN) {
    if (pane->IsFloating()) {
      pane->Dock().Show(true);
    } else {
      pane->Float();
    }
    aui_.Update();
    PersistWindowStates();
    SyncWindowMenuChecks();
    return;
  }
  evt.Skip();
}

void EditorFrame::NotifyGlobalKeyUp(wxKeyEvent& evt) {
  if (scene_panel_) {
    scene_panel_->HandleKeyUp(evt);
  }
}

void EditorFrame::OnCharHook(wxKeyEvent& evt) {
  if ((ui_builder_frame_ && ui_builder_frame_->IsActive()) ||
      (input_actions_frame_ && input_actions_frame_->IsActive()) ||
      (animator_frame_ && animator_frame_->IsActive()) ||
      (camera_preview_frame_ && camera_preview_frame_->IsActive())) {
    if (scene_panel_) scene_panel_->ResetKeyState();
    evt.Skip();
    return;
  }
  wxWindow* focus = wxWindow::FindFocus();
  if (IsDescendantOf(focus, ui_builder_panel_) ||
      IsDescendantOf(focus, input_actions_panel_) ||
      IsDescendantOf(focus, animator_panel_)) {
    if (scene_panel_) scene_panel_->ResetKeyState();
    evt.Skip();
    return;
  }
  if (IsTextInputFocused()) {
    if (scene_panel_) scene_panel_->ResetKeyState();
    evt.Skip();
    return;
  }
  const int kc = evt.GetKeyCode();
  const bool ctrl = evt.ControlDown();
  const bool shift = evt.ShiftDown();

  if (ctrl && !shift && (kc == 'Z' || kc == 'z')) {
    scene_.Undo();
    return;
  }
  if ((ctrl && shift && (kc == 'Z' || kc == 'z')) ||
      (ctrl && !shift && (kc == 'Y' || kc == 'y'))) {
    scene_.Redo();
    return;
  }
  if (ctrl && !shift && (kc == 'D' || kc == 'd')) {
    scene_.DuplicateSelected();
    return;
  }
  if (kc == WXK_DELETE) {
    scene_.DeleteSelected();
    return;
  }

  if (scene_panel_ && scene_panel_->IsShownOnScreen()) {
    const bool allow_viewport_keys =
        scene_panel_->IsCanvasFocused() || scene_panel_->IsRightMouseDown() ||
        (scene_panel_->IsHovered() && !IsListOrTreeFocused()) ||
        !IsListOrTreeFocused();
    if (allow_viewport_keys && scene_panel_->HandleKeyDown(evt)) {
      return;
    }
  }

  if (!ctrl && (kc == 'F' || kc == 'f')) {
    if (scene_.GetSelectedNode())
      scene_.FrameSelected();
    else
      scene_.FrameMap();
    return;
  }
  if (!ctrl && (kc == 'G' || kc == 'g')) {
    scene_.ToggleHandleSpace();
    return;
  }
  evt.Skip();
}

void EditorFrame::OnClose(wxCloseEvent& evt) {
  if (closing_) {
    evt.Skip();
    return;
  }
  if (evt.CanVeto() && !ConfirmDiscardOrSave("Exit Mercury Editor?")) {
    evt.Veto();
    return;
  }
  closing_ = true;
  SaveLayoutPerspective();
  DestroyChildFrames();
  if (on_exit_app_) on_exit_app_();
  evt.Skip();
}

void EditorFrame::RefreshToolbarAndStatus() {
  auto& play = scene_.PlayRef();
  const auto pstate = play.GetState();
  if (!toolbar_synced_once_ || pstate != last_play_state_) {
    toolbar_synced_once_ = true;
    last_play_state_ = pstate;
    if (pstate == PlaySession::State::kIdle) {
      play_btn_->SetLabel("Play (F5)");
      ApplyButtonIconAndPadding(play_btn_, EditorIcon::kPlay);
    } else if (pstate == PlaySession::State::kBuilding ||
               pstate == PlaySession::State::kDumpingSchema) {
      play_btn_->SetLabel("Building...");
      ApplyButtonIconAndPadding(play_btn_, EditorIcon::kBuilding);
    } else {
      play_btn_->SetLabel("Stop (F5)");
      ApplyButtonIconAndPadding(play_btn_, EditorIcon::kStop);
    }
    toolbar_->Layout();
  }
  const bool play_enabled =
      (pstate == PlaySession::State::kIdle)
          ? (scene_.GetProject() != nullptr)
          : (pstate != PlaySession::State::kBuilding &&
             pstate != PlaySession::State::kDumpingSchema);
  const bool busy = play.IsBusy() || scene_.ReleaseRef().IsBusy();
  const bool build_enabled = !busy && scene_.GetProject() != nullptr;
  const bool save_enabled = scene_.HasUnsavedChanges();
  const bool undo_enabled = scene_.CanUndo();
  const bool redo_enabled = scene_.CanRedo();

  if (!status_synced_once_ || play_enabled != last_play_enabled_) {
    play_btn_->Enable(play_enabled);
    last_play_enabled_ = play_enabled;
  }
  if (!status_synced_once_ || build_enabled != last_build_enabled_) {
    build_scripts_btn_->Enable(build_enabled);
    build_game_btn_->Enable(build_enabled);
    if (open_ide_btn_) open_ide_btn_->Enable(scene_.GetProject() != nullptr);
    last_build_enabled_ = build_enabled;
  }
  if (!status_synced_once_ || save_enabled != last_save_enabled_) {
    save_btn_->Enable(save_enabled);
    last_save_enabled_ = save_enabled;
  }
  if (!status_synced_once_ || undo_enabled != last_undo_enabled_) {
    undo_btn_->Enable(undo_enabled);
    last_undo_enabled_ = undo_enabled;
  }
  if (!status_synced_once_ || redo_enabled != last_redo_enabled_) {
    redo_btn_->Enable(redo_enabled);
    last_redo_enabled_ = redo_enabled;
  }

  std::string map_lbl = scene_.MapDisplayName();
  if (scene_.IsDirty()) map_lbl += " *";
  if (!status_synced_once_ || map_lbl != last_map_label_) {
    map_status_lbl_->SetLabel(wxString::FromUTF8(map_lbl));
    last_map_label_ = std::move(map_lbl);
  }

  const auto now = std::chrono::steady_clock::now();
  if (!status_synced_once_ ||
      now - last_fps_update_ >= std::chrono::milliseconds(500)) {
    last_fps_update_ = now;
    const int game_fps =
        scene_.GetRenderHost() ? scene_.GetRenderHost()->GetAverageFps() : 0;
    if (!status_synced_once_ || game_fps != last_game_fps_) {
      fps_lbl_->SetLabel(wxString::Format("%d fps", game_fps));
      last_game_fps_ = game_fps;
    }
  }

  if (!status_synced_once_ ||
      now - last_update_state_poll_ >= std::chrono::seconds(10)) {
    last_update_state_poll_ = now;
    const auto st = EditorUpdater::LoadState();
    if (st.loaded && st.editor_update_available) {
      available_update_version_ =
          st.latest_tag.empty() ? st.latest_version : st.latest_tag;
    } else {
      available_update_version_.clear();
    }
  }

  if (auto* sb = GetStatusBar()) {
    const char* hint = scene_.GetHintText();
    const std::string hint_str = hint ? hint : "";
    if (!status_synced_once_ || hint_str != last_status_hint_) {
      sb->SetStatusText(wxString::FromUTF8(hint_str), 0);
      last_status_hint_ = hint_str;
    }
    std::string proj_name =
        scene_.GetProject() ? scene_.GetProject()->GetName() : "No Project";
    if (!available_update_version_.empty()) {
      proj_name += "  |  Update " + available_update_version_;
    }
    if (!status_synced_once_ || proj_name != last_status_proj_) {
      sb->SetStatusText(wxString::FromUTF8(proj_name), 1);
      last_status_proj_ = proj_name;
    }
  }
  status_synced_once_ = true;
}

void EditorFrame::SyncFromController(float dt) {
  if (closing_) return;

  if (scene_.ConsumeUIBuilderFocusRequest()) RevealUIBuilder();
  if (scene_.ConsumeInputActionsFocusRequest()) RevealInputActions();
  if (scene_.ConsumeAnimatorFocusRequest()) RevealAnimator();

  {
    MERCURY_PROFILE_SCOPE_CAT("ToolbarStatus", "ui");
    RefreshToolbarAndStatus();
  }

  if (hierarchy_panel_ && hierarchy_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("HierarchySync", "ui");
    hierarchy_panel_->SyncFromController();
  }
  if (inspector_panel_ && inspector_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("InspectorSync", "ui");
    inspector_panel_->SyncFromController();
  }
  if (project_panel_ && project_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("ProjectBrowserSync", "ui");
    project_panel_->SyncFromController();
  }
  if (console_panel_ && console_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("ConsoleSync", "ui");
    console_panel_->SyncFromController();
  }
  if (vcs_panel_ && vcs_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("VcsSync", "ui");
    vcs_panel_->SyncFromController();
  }
  if (flamegraph_panel_ && flamegraph_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("FlamegraphSync", "ui");
    flamegraph_panel_->SyncFromController();
  }
  if (ui_builder_panel_ && ui_builder_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("UIBuilderSync", "ui");
    ui_builder_panel_->SyncFromController(dt);
  }
  if (input_actions_panel_ && input_actions_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("InputActionsSync", "ui");
    input_actions_panel_->SyncFromController(dt);
  }
  if (animator_panel_ && animator_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("AnimatorSync", "ui");
    animator_panel_->SyncFromController(dt);
  }

  if (ui_builder_frame_) ui_builder_frame_->SyncFromController(dt);
  if (input_actions_frame_) input_actions_frame_->SyncFromController(dt);
  if (animator_frame_) animator_frame_->SyncFromController(dt);

  if (scene_panel_ && scene_panel_->IsShownOnScreen()) {
    MERCURY_PROFILE_SCOPE_CAT("SceneViewportSync", "ui");
    scene_panel_->SyncFromController(dt);
  }
  if (camera_preview_frame_) camera_preview_frame_->SyncFromController();
}

// ---------------------------------------------------------- extensions ---

namespace {

std::string NormalizeMenuLabel(std::string label) {
  label.erase(std::remove(label.begin(), label.end(), '&'), label.end());
  for (char& c : label) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return label;
}

}  // namespace

int EditorFrame::NextExtensionMenuId() {
  const int slot = extension_ids_.Acquire();
  if (slot < 0) {
    PDebug::error("Editor extension menu id range is exhausted");
    return -1;
  }
  return kExtensionMenuIdBase + slot;
}

void EditorFrame::ReleaseExtensionMenuId(int id) {
  if (id >= kExtensionMenuIdBase) {
    extension_ids_.Release(id - kExtensionMenuIdBase);
  }
}

void EditorFrame::ApplyExtensions() {
  auto& registry = EditorExtensionRegistry::Instance();

  registry.ForEachPanel([&](const EditorExtensionRegistry::PanelEntry& entry) {
    const EditorPanelInfo& info = entry.info;
    if (!info.create || info.id.empty()) return;
    wxWindow* window = RunExtensionCallback(
        entry.module, "panel factory", [&] { return info.create(this); },
        [] { return static_cast<wxWindow*>(nullptr); });
    if (!window) return;
    window->SetName(wxString::FromUTF8(info.id));

    const int toggle_id = NextExtensionMenuId();
    wxMenuItem* toggle = nullptr;
    if (toggle_id >= 0 && window_menu_) {
      toggle = window_menu_->AppendCheckItem(toggle_id,
                                             wxString::FromUTF8(info.title));
      toggle->Check(true);
    }

    extension_panes_.push_back(
        {entry.module, info.id, window, toggle_id, toggle});
    aui_.AddPane(window, wxAuiPaneInfo()
                             .Name(wxString::FromUTF8(info.id))
                             .Caption(wxString::FromUTF8(info.title))
                             .Right()
                             .CloseButton(true)
                             .Floatable(true)
                             .Resizable(true));
  });
  if (!extension_panes_.empty()) aui_.Update();

  registry.ForEachMenuItem(
      [&](const EditorExtensionRegistry::MenuItemEntry& entry) {
        ApplyExtensionMenuItem(entry.module, entry.info.menu, entry.info.label,
                               entry.info.accelerator, entry.info.callback);
      });

  // The custom inspectors and viewport overlays may have changed too.
  if (inspector_panel_) inspector_panel_->RequestRebuild();
  if (scene_panel_) scene_panel_->Refresh();
}

void EditorFrame::ApplyExtensionMenuItem(std::string module,
                                         const std::string& menu_name,
                                         const std::string& label,
                                         const std::string& accelerator,
                                         std::function<void()> callback) {
  wxMenuBar* bar = GetMenuBar();
  if (!bar) return;

  const std::string wanted = NormalizeMenuLabel(menu_name);
  wxMenu* menu = nullptr;
  for (size_t i = 0; i < bar->GetMenuCount(); i++) {
    if (NormalizeMenuLabel(bar->GetMenuLabelText(i).ToStdString()) == wanted) {
      menu = bar->GetMenu(i);
      break;
    }
  }
  if (!menu) {
    menu = new wxMenu();
    bar->Append(menu, wxString::FromUTF8(menu_name));
    extension_owned_menus_.push_back(menu);
  }

  const int id = NextExtensionMenuId();
  if (id < 0) return;
  wxString text = wxString::FromUTF8(label);
  if (!accelerator.empty()) text += "\t" + wxString::FromUTF8(accelerator);
  menu->Append(id, text);
  // Wrap the module callback with the re-entrancy and exception boundary.
  extension_callbacks_[id] = [module, callback = std::move(callback)]() {
    if (callback) RunExtensionCallback(module, "menu callback", callback);
  };
  extension_menu_items_.push_back({std::move(module), id, menu});
}

void EditorFrame::RemoveExtensionUI(std::string_view module) {
  // Menu items first: their callbacks point into the module that is about to
  // be unloaded.
  for (auto it = extension_menu_items_.begin();
       it != extension_menu_items_.end();) {
    if (it->module != module) {
      ++it;
      continue;
    }
    if (it->menu) it->menu->Delete(it->id);
    ReleaseExtensionMenuId(it->id);
    extension_callbacks_.erase(it->id);
    it = extension_menu_items_.erase(it);
  }

  for (auto it = extension_panes_.begin(); it != extension_panes_.end();) {
    if (it->module != module) {
      ++it;
      continue;
    }
    if (window_menu_ && it->toggle_id >= 0) {
      window_menu_->Delete(it->toggle_id);
      ReleaseExtensionMenuId(it->toggle_id);
    }
    extension_callbacks_.erase(it->toggle_id);
    if (it->window) {
      aui_.DetachPane(it->window);
      it->window->Destroy();
    }
    it = extension_panes_.erase(it);
  }

  // Menus the extensions created disappear once their last item is gone.
  wxMenuBar* bar = GetMenuBar();
  for (auto it = extension_owned_menus_.begin();
       it != extension_owned_menus_.end();) {
    wxMenu* menu = *it;
    if (menu->GetMenuItemCount() != 0) {
      ++it;
      continue;
    }
    if (bar) {
      for (size_t i = 0; i < bar->GetMenuCount(); i++) {
        if (bar->GetMenu(i) == menu) {
          bar->Remove(i);
          break;
        }
      }
    }
    delete menu;
    it = extension_owned_menus_.erase(it);
  }

  // The module's inspector entry has already been removed from the registry;
  // rebuild now so its custom inspector window is destroyed while the
  // module's library is still mapped.
  if (inspector_panel_) inspector_panel_->RebuildFromExtensions();

  // When the last module is gone, the whole id block is free again.
  if (EditorExtensionRegistry::Instance().Count() == 0) extension_ids_.Reset();

  aui_.Update();
}

void EditorFrame::ToggleExtensionPane(int toggle_id) {
  for (ExtensionPane& entry : extension_panes_) {
    if (entry.toggle_id != toggle_id || !entry.window) continue;
    wxAuiPaneInfo& pane = aui_.GetPane(entry.window);
    pane.Show(!pane.IsShown());
    if (entry.menu_item) entry.menu_item->Check(pane.IsShown());
    aui_.Update();
    return;
  }
}

void EditorFrame::OnExtensionMenu(wxCommandEvent& evt) {
  const int id = evt.GetId();
  for (const ExtensionPane& entry : extension_panes_) {
    if (entry.toggle_id == id) {
      ToggleExtensionPane(id);
      return;
    }
  }
  auto it = extension_callbacks_.find(id);
  if (it != extension_callbacks_.end() && it->second) it->second();
}

}  // namespace Mercury::EditorUI
