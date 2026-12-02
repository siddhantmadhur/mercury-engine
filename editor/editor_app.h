// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * editor_app.h
 *
 * wxApp entrypoint hosting headless DefaultApplication + EditorScene. The
 * editor UI and scene canvas run together at the maximum refresh rate
 * supported by the active display. Also manages LauncherFrame <-> EditorFrame
 * transitions.
 */
#ifndef MERCURY_EDITOR_EDITOR_APP_H
#define MERCURY_EDITOR_EDITOR_APP_H

#include <wx/wx.h>

#include <chrono>
#include <memory>

#include "application/default_application.h"
#include "editor_frame.h"
#include "editor_scene.h"
#include "launcher_frame.h"

namespace Mercury::EditorUI {

class EditorExtensionLoader;

/**
 * @brief wxWidgets entry point for the Mercury Editor
 *
 * Owns one headless `Mercury::DefaultApplication` and one
 * @ref Mercury::EditorScene for the whole process, and hosts either the
 * @ref LauncherFrame or the @ref EditorFrame. A single display-paced timer
 * drives the editor UI, the simulation and the scene canvas at the maximum
 * refresh rate supported by the active display.
 *
 * The application never runs game scripts in-process. Play starts a separate
 * `mercury_player`; the editor asks that process for the scripts' fields with
 * `--dump-schema`.
 *
 * @see @ref editor_guide
 */
class MercuryEditorApp : public wxApp {
 public:
  MercuryEditorApp();
  ~MercuryEditorApp();
  bool OnInit() override;
  int OnExit() override;
  int FilterEvent(wxEvent& evt) override;

 private:
  void OnTimer(wxTimerEvent& evt);
  void ScheduleNextFrame(bool relaxed = false);
  void UpdateDisplayFps(wxWindow* active_win);
  void ShowLauncherFrame();
  void ShowEditorFrame();

  std::unique_ptr<DefaultApplication> application_;
  EditorScene* scene_ = nullptr;
  // Builds, loads and unloads the project's system/ modules.
  std::unique_ptr<EditorExtensionLoader> extensions_;

  LauncherFrame* launcher_frame_ = nullptr;
  EditorFrame* editor_frame_ = nullptr;

  // Display-paced editor UI / simulation timer.
  wxTimer frame_timer_;
  int target_fps_ = 60;
  std::chrono::steady_clock::time_point last_tick_;
  std::chrono::steady_clock::time_point next_tick_;
  std::chrono::steady_clock::time_point last_fps_query_;
  bool in_tick_ = false;
  bool shutting_down_ = false;
};

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_EDITOR_APP_H
