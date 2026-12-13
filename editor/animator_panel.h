// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * animator_panel.h
 *
 * Visual Animator Controller (.manim) editor window (Unity Animator style):
 *   - Left pane: Parameters & Layers notebook + Model / Loop Clips settings
 *   - Center pane: Interactive pannable/zoomable State Machine node graph
 *     (Entry, Any State, State & Blend Tree cards, directed transition arrows,
 *     drag-to-move, right-click Make Transition rubber-band)
 *   - Right pane: Contextual Inspector for states, blend trees, and transitions
 *   - Detachable AnimatorFrame popout window
 */
#ifndef MERCURY_EDITOR_ANIMATOR_PANEL_H
#define MERCURY_EDITOR_ANIMATOR_PANEL_H

#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/listbox.h>
#include <wx/notebook.h>
#include <wx/scrolwin.h>
#include <wx/splitter.h>
#include <wx/wx.h>

#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <string>
#include <vector>

#include "editor_scene.h"

namespace Mercury::EditorUI {

class AnimatorGraphCanvas : public wxPanel {
 public:
  AnimatorGraphCanvas(wxWindow* parent, EditorScene& scene);

  void FrameAll();
  void RefreshGraph() { Refresh(false); }
  bool IsMakingTransition() const { return making_transition_; }
  void CancelTransition() {
    if (making_transition_) {
      making_transition_ = false;
      Refresh(false);
    }
  }

 private:
  static constexpr float kNodeWidth = 176.0f;
  static constexpr float kNodeHeight = 52.0f;
  static constexpr float kSpecialWidth = 136.0f;
  static constexpr float kSpecialHeight = 40.0f;

  struct NodeHit {
    enum class Kind { kNone, kEntry, kAnyState, kState };
    Kind kind = Kind::kNone;
    int index = -1;
  };

  wxPoint2DDouble GraphToScreen(glm::vec2 p) const;
  glm::vec2 ScreenToGraph(wxPoint p) const;
  wxRect2DDouble NodeRect(NodeHit hit) const;
  NodeHit HitTestNode(glm::vec2 graph_pos) const;
  int HitTestTransition(glm::vec2 graph_pos) const;

  void OnPaint(wxPaintEvent& evt);
  void OnLeftDown(wxMouseEvent& evt);
  void OnLeftUp(wxMouseEvent& evt);
  void OnMotion(wxMouseEvent& evt);
  void OnRightDown(wxMouseEvent& evt);
  void OnMiddleDown(wxMouseEvent& evt);
  void OnMiddleUp(wxMouseEvent& evt);
  void OnMouseWheel(wxMouseEvent& evt);
  void OnCaptureLost(wxMouseCaptureLostEvent& evt);

  EditorScene& scene_;
  glm::vec2 pan_{30.0f, 30.0f};
  float zoom_ = 1.0f;

  bool panning_ = false;
  wxPoint pan_start_mouse_{};
  glm::vec2 pan_start_offset_{};

  bool dragging_node_ = false;
  NodeHit drag_hit_{};
  glm::vec2 drag_node_start_{};
  glm::vec2 drag_graph_start_{};

  bool making_transition_ = false;
  int transition_from_ = -1;  // -1 = Any State, >= 0 = state index
  glm::vec2 transition_cursor_{};
};

class AnimatorPanel : public wxPanel {
 public:
  AnimatorPanel(wxWindow* parent, EditorScene& scene);

  void SyncFromController(float dt);
  void SetPoppedOut(bool popped_out);
  void SetOnPopout(std::function<void(bool)> cb) { on_popout_ = std::move(cb); }

 private:
  void BuildLayout();
  void RefreshFileChoices();
  void RefreshAll(bool rebuild_inspector = true);
  void RefreshTopBar();
  void RefreshLeftPane();
  void RefreshParametersList();
  void RefreshLayersList();
  void RefreshModelSettings();
  void RefreshInspector();
  void RefreshWarningsBar();
  void BeginDragEdit();
  void EndDragEdit();
  void OnCharHook(wxKeyEvent& evt);

  EditorScene& scene_;
  std::function<void(bool)> on_popout_;
  bool popped_out_ = false;

  uint64_t last_rev_ = 0;
  bool last_open_ = false;
  AnimatorWindow::Selection last_sel_;
  int last_layer_ = -1;
  std::vector<std::string> manim_files_;
  bool syncing_ = false;
  bool dragging_ = false;

  // Top bar
  wxChoice* file_choice_ = nullptr;
  wxButton* new_file_btn_ = nullptr;
  wxButton* save_btn_ = nullptr;
  wxButton* undo_btn_ = nullptr;
  wxButton* redo_btn_ = nullptr;
  wxButton* layout_btn_ = nullptr;
  wxButton* frame_btn_ = nullptr;
  wxButton* popout_btn_ = nullptr;

  wxPanel* warnings_bar_ = nullptr;
  wxStaticText* warnings_lbl_ = nullptr;

  wxPanel* empty_banner_ = nullptr;
  wxSplitterWindow* left_split_ = nullptr;
  wxSplitterWindow* right_split_ = nullptr;

  // Left pane
  wxNotebook* left_tabs_ = nullptr;
  wxScrolledWindow* params_scroll_ = nullptr;
  wxBoxSizer* params_sizer_ = nullptr;
  wxScrolledWindow* layers_scroll_ = nullptr;
  wxBoxSizer* layers_sizer_ = nullptr;
  wxScrolledWindow* model_scroll_ = nullptr;
  wxBoxSizer* model_sizer_ = nullptr;

  // Center pane
  AnimatorGraphCanvas* graph_ = nullptr;

  // Right pane
  wxScrolledWindow* inspector_scroll_ = nullptr;
  wxBoxSizer* inspector_sizer_ = nullptr;
};

class AnimatorFrame : public wxFrame {
 public:
  AnimatorFrame(wxWindow* parent, EditorScene& scene,
                std::function<void()> on_closed);

  AnimatorPanel* Panel() { return panel_; }
  void SyncFromController(float dt);
  void ClearOnClosed() { on_closed_ = nullptr; }

 private:
  EditorScene& scene_;
  AnimatorPanel* panel_ = nullptr;
  std::function<void()> on_closed_;
  bool last_dirty_ = false;
  std::string last_path_;
};

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_ANIMATOR_PANEL_H
