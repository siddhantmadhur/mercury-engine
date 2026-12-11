// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * editor_frame.h
 *
 * Main retained-mode Editor OS window with wxAuiManager docking layout,
 * native wxMenuBar, Source 2 / Glacier styled toolbar, persistent layout
 * perspective, global shortcuts, unsaved-changes guard, and detachable
 * native frames (CameraPreviewFrame, UIBuilderFrame, InputActionsFrame).
 */
#ifndef MERCURY_EDITOR_EDITOR_FRAME_H
#define MERCURY_EDITOR_EDITOR_FRAME_H

#include <wx/aui/aui.h>
#include <wx/notebook.h>
#include <wx/wx.h>

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "console_panel.h"
#include "editor_scene.h"
#include "flamegraph_panel.h"
#include "extension.h"
#include "hierarchy_panel.h"
#include "animator_panel.h"
#include "input_actions_panel.h"
#include "inspector_panel.h"
#include "project_browser_panel.h"
#include "scene_viewport_panel.h"
#include "ui_builder_panel.h"
#include "vcs_panel.h"

namespace Mercury::EditorUI {

class EditorFrame;

class MercuryAuiManager : public wxAuiManager {
 public:
  MercuryAuiManager(EditorFrame* owner, unsigned int flags);

  wxAuiFloatingFrame* CreateFloatingFrame(wxWindow* parent,
                                          const wxAuiPaneInfo& p) override;
  bool IsCaptionOrChromeHit(const wxPoint& client_pt);

 private:
  EditorFrame* owner_ = nullptr;
};

/**
 * @brief The main editor window: menus, toolbar, docked panels and tabs
 *
 * EditorFrame owns the wxAUI layout and the panels (Hierarchy, Inspector,
 * Scene Viewport, Project Browser, Console, UI Builder, Input Actions,
 * Version Control). It forwards menu and toolbar commands to @ref
 * Mercury::EditorScene, which is the model; the frame is the view.
 *
 * Panels are synced from the controller every frame (`SyncFromController`).
 * Closing a project returns to the launcher; closing the frame exits the app.
 */
class EditorFrame : public wxFrame {
 public:
  EditorFrame(EditorScene& scene, std::function<void()> on_close_project,
              std::function<void()> on_exit_app);
  ~EditorFrame() override;

  void SyncFromController(float dt);
  void SaveLayoutPerspective();
  bool ConfirmDiscardOrSave(const wxString& action_prompt);
  void DestroyChildFrames();
  void DockPane(const wxString& pane_name);
  void DockAllFloatingPanels();
  void ShowWindowsPopupMenu(const wxPoint& screen_pos);
  void NotifyGlobalKeyUp(wxKeyEvent& evt);

  // --- extensions (editor/extension.h) -----------------------------------
  //
  // Applies the panels and menu items loaded project systems registered, and
  // removes one module's UI before its library is unloaded. A reload calls
  // RemoveExtensionUI, unloads, then ApplyExtensions.
  void ApplyExtensions();
  void RemoveExtensionUI(std::string_view module);
  void SetOnReloadSystems(std::function<void()> callback) {
    on_reload_systems_ = std::move(callback);
  }
  void SetOnUnloadSystems(std::function<void()> callback) {
    on_unload_systems_ = std::move(callback);
  }
  void SetOnTrustSystems(std::function<void()> callback) {
    on_trust_systems_ = std::move(callback);
  }
  void PromptProjectMigrationIfNeeded();
  wxAuiManager& GetAuiManager() { return aui_; }

 private:
  void BuildMenuBar();
  void BuildToolbar();
  void BuildAuiPanes();
  void SetupMenuBindings();
  void RefreshToolbarAndStatus();
  void SyncWindowMenuChecks();
  void PopulateWindowsPopupMenu(wxMenu& menu) const;
  void CaptureWindowStates();
  void PersistWindowStates();
#if defined(__APPLE__)
  void SetMetalHudEnabled(bool enabled);
  void SyncMetalHudControls();
#endif

  void TogglePane(const char* pane_name, bool show);
  void ShowCameraPreviewPopout(bool show);
  void ShowUIBuilderPopout(bool show);
  void ShowInputActionsPopout(bool show);
  void ShowAnimatorPopout(bool show);
  void RevealUIBuilder();
  void RevealInputActions();
  void RevealAnimator();
  void HandleTogglePlay();
  void HandleBuildProject();
  void HandleNewMap();
  void HandleOpenMap();
  void HandleSaveMapAs();
  void HandleMigrateProject(bool auto_prompt);

  void OnCharHook(wxKeyEvent& evt);
  void OnClose(wxCloseEvent& evt);
  void OnAuiPaneClose(wxAuiManagerEvent& evt);
  void OnAuiPaneButton(wxAuiManagerEvent& evt);

  // Extension UI bookkeeping.
  void OnExtensionMenu(wxCommandEvent& evt);
  void ApplyExtensionMenuItem(std::string module, const std::string& menu,
                              const std::string& label,
                              const std::string& accelerator,
                              std::function<void()> callback);
  void ToggleExtensionPane(int toggle_id);
  int NextExtensionMenuId();
  void ReleaseExtensionMenuId(int id);

  struct ExtensionPane {
    std::string module;
    std::string id;
    wxWindow* window = nullptr;
    int toggle_id = 0;
    wxMenuItem* menu_item = nullptr;
  };
  struct ExtensionMenuEntry {
    std::string module;
    int id = 0;
    wxMenu* menu = nullptr;
  };
  std::vector<ExtensionPane> extension_panes_;
  std::vector<ExtensionMenuEntry> extension_menu_items_;
  std::vector<wxMenu*> extension_owned_menus_;
  std::unordered_map<int, std::function<void()>> extension_callbacks_;
  EditorMenuIdPool extension_ids_;
  std::function<void()> on_reload_systems_;
  std::function<void()> on_unload_systems_;
  std::function<void()> on_trust_systems_;

  EditorScene& scene_;
  std::function<void()> on_close_project_;
  std::function<void()> on_exit_app_;

  MercuryAuiManager aui_;
  wxString default_perspective_;
  bool closing_ = false;

  // Toolbar widgets
  wxPanel* toolbar_ = nullptr;
  wxButton* play_btn_ = nullptr;
#if defined(__APPLE__)
  wxCheckBox* metal_hud_cb_ = nullptr;
#endif
  wxButton* build_scripts_btn_ = nullptr;
  wxButton* build_game_btn_ = nullptr;
  wxButton* open_ide_btn_ = nullptr;
  wxButton* windows_btn_ = nullptr;
  wxButton* save_btn_ = nullptr;
  wxButton* undo_btn_ = nullptr;
  wxButton* redo_btn_ = nullptr;
  wxStaticText* map_status_lbl_ = nullptr;
  wxStaticText* fps_lbl_ = nullptr;
  bool toolbar_synced_once_ = false;
  PlaySession::State last_play_state_ = PlaySession::State::kIdle;
  bool status_synced_once_ = false;
  bool last_play_enabled_ = false;
  bool last_build_enabled_ = false;
  bool last_save_enabled_ = false;
  bool last_undo_enabled_ = false;
  bool last_redo_enabled_ = false;
  std::string last_map_label_;
  std::string last_status_hint_;
  std::string last_status_proj_;

  // Docked panels
  HierarchyPanel* hierarchy_panel_ = nullptr;
  SceneViewportPanel* scene_panel_ = nullptr;
  InspectorPanel* inspector_panel_ = nullptr;
  ProjectBrowserPanel* project_panel_ = nullptr;
  ConsolePanel* console_panel_ = nullptr;
  VcsPanel* vcs_panel_ = nullptr;
  UIBuilderPanel* ui_builder_panel_ = nullptr;
  InputActionsPanel* input_actions_panel_ = nullptr;
  AnimatorPanel* animator_panel_ = nullptr;
  FlamegraphPanel* flamegraph_panel_ = nullptr;

  // Pop-out OS frames
  CameraPreviewFrame* camera_preview_frame_ = nullptr;
  UIBuilderFrame* ui_builder_frame_ = nullptr;
  InputActionsFrame* input_actions_frame_ = nullptr;
  AnimatorFrame* animator_frame_ = nullptr;

  // Window menu check items
  wxMenu* window_menu_ = nullptr;
  wxMenuItem* mi_hierarchy_ = nullptr;
  wxMenuItem* mi_scene_ = nullptr;
  wxMenuItem* mi_inspector_ = nullptr;
  wxMenuItem* mi_project_ = nullptr;
  wxMenuItem* mi_console_ = nullptr;
  wxMenuItem* mi_vcs_ = nullptr;
  wxMenuItem* mi_uibuilder_ = nullptr;
  wxMenuItem* mi_input_actions_ = nullptr;
  wxMenuItem* mi_animator_ = nullptr;
  wxMenuItem* mi_flamegraph_ = nullptr;
  wxMenuItem* mi_cam_preview_ = nullptr;
#if defined(__APPLE__)
  wxMenuItem* mi_metal_hud_ = nullptr;
#endif

  int last_game_fps_ = -1;
  std::chrono::steady_clock::time_point last_fps_update_{};
  std::chrono::steady_clock::time_point last_update_state_poll_{};
  std::string available_update_version_;
};

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_EDITOR_FRAME_H
