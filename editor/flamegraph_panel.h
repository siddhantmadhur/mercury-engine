// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * flamegraph_panel.h
 *
 * Interactive in-editor Flamegraph profiler panel: shows a rolling 240-frame
 * timeline bar chart and a zoomable, hoverable hierarchical flamegraph of
 * CPU/editor/UI/render/physics spans, plus top hotspots and JSON export.
 */
#ifndef MERCURY_EDITOR_FLAMEGRAPH_PANEL_H
#define MERCURY_EDITOR_FLAMEGRAPH_PANEL_H

#include <wx/button.h>
#include <wx/panel.h>
#include <wx/stattext.h>

#include <cstdint>
#include <optional>
#include <vector>

#include "debugger/profiler.h"
#include "editor_scene.h"

namespace Mercury::EditorUI {

class FlamegraphCanvas;

class FlamegraphPanel : public wxPanel {
 public:
  FlamegraphPanel(wxWindow* parent, EditorScene& scene);

  void SyncFromController();

 private:
  void OnTogglePause();
  void OnSelectSlowest();
  void OnResetZoom();
  void OnClear();
  void OnExportJson();
  void UpdateSummaryLabel();

  EditorScene& scene_;
  wxButton* pause_btn_ = nullptr;
  wxButton* slowest_btn_ = nullptr;
  wxButton* reset_zoom_btn_ = nullptr;
  wxButton* clear_btn_ = nullptr;
  wxButton* export_btn_ = nullptr;
  wxStaticText* stats_lbl_ = nullptr;
  wxStaticText* hover_lbl_ = nullptr;
  FlamegraphCanvas* canvas_ = nullptr;
  uint64_t last_rendered_frame_ = 0;
  bool paused_local_ = false;
};

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_FLAMEGRAPH_PANEL_H
