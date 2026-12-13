// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "animator_panel.h"

#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/textdlg.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "dnd_payloads.h"
#include "editor_icons.h"
#include "project/project.h"
#include "wx_theme.h"

namespace Mercury::EditorUI {

namespace fs = std::filesystem;

namespace {

// Distance from point p to segment ab.
float DistPointToSegment(glm::vec2 p, glm::vec2 a, glm::vec2 b) {
  const glm::vec2 ab = b - a;
  const float len2 = glm::dot(ab, ab);
  if (len2 <= 1e-6f) return glm::length(p - a);
  const float t = std::clamp(glm::dot(p - a, ab) / len2, 0.0f, 1.0f);
  return glm::length(p - (a + ab * t));
}

// Compute start and end points of a transition arrow (offset perpendicularly
// if a reverse edge also exists between the same pair).
std::pair<glm::vec2, glm::vec2> TransitionEndpoints(
    const AnimatorWindow& win, int layer_idx, int trans_idx,
    const AnimatorLayer& layer, float node_w, float node_h, float spec_w,
    float spec_h) {
  const auto& tr = layer.transitions[trans_idx];
  glm::vec2 a = tr.from < 0 ? win.AnyStatePos(layer_idx) +
                                  glm::vec2(spec_w * 0.5f, spec_h * 0.5f)
                            : win.StatePos(layer_idx, tr.from) +
                                  glm::vec2(node_w * 0.5f, node_h * 0.5f);
  glm::vec2 b =
      win.StatePos(layer_idx, tr.to) + glm::vec2(node_w * 0.5f, node_h * 0.5f);

  bool has_reverse = false;
  int same_dir_index = 0;
  for (int i = 0; i < static_cast<int>(layer.transitions.size()); ++i) {
    if (i == trans_idx) continue;
    const auto& other = layer.transitions[i];
    if (other.from == tr.to && other.to == tr.from) has_reverse = true;
    if (i < trans_idx && other.from == tr.from && other.to == tr.to) {
      ++same_dir_index;
    }
  }
  const glm::vec2 d = b - a;
  const float len = glm::length(d);
  if (len > 1e-3f) {
    const glm::vec2 perp(-d.y / len, d.x / len);
    const float offset =
        (has_reverse ? 7.0f : 0.0f) + static_cast<float>(same_dir_index) * 8.0f;
    a += perp * offset;
    b += perp * offset;
  }
  return {a, b};
}

// Simple interactive 1D/2D blend tree preview widget rendered inside Inspector.
class BlendTreePreview : public wxPanel {
 public:
  BlendTreePreview(wxWindow* parent, AnimatorState state)
      : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, 130),
                wxFULL_REPAINT_ON_RESIZE | wxBORDER_SIMPLE),
        state_(std::move(state)) {
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, &BlendTreePreview::OnPaint, this);
  }

 private:
  void OnPaint(wxPaintEvent&) {
    wxAutoBufferedPaintDC dc(this);
    const wxSize sz = GetClientSize();
    dc.SetBrush(wxBrush(wxColour(28, 30, 34)));
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(0, 0, sz.x, sz.y);

    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    if (!gc) return;

    const double pad = 18.0;
    const double w = std::max(1.0, sz.x - pad * 2.0);
    const double h = std::max(1.0, sz.y - pad * 2.0);
    gc->SetFont(MonospaceFont(-1), wxColour(190, 196, 206));

    if (state_.blend == AnimatorState::Blend::k1D) {
      float lo = 0.0f, hi = 1.0f;
      if (!state_.motions.empty()) {
        lo = hi = state_.motions.front().threshold;
        for (const auto& m : state_.motions) {
          lo = std::min(lo, m.threshold);
          hi = std::max(hi, m.threshold);
        }
        if (hi - lo < 1e-3f) {
          lo -= 0.5f;
          hi += 0.5f;
        }
      }
      const double y_mid = pad + h * 0.55;
      gc->SetPen(wxPen(wxColour(88, 96, 108), 2));
      gc->StrokeLine(pad, y_mid, pad + w, y_mid);

      for (size_t i = 0; i < state_.motions.size(); ++i) {
        const float norm = (state_.motions[i].threshold - lo) / (hi - lo);
        const double x = pad + norm * w;
        gc->SetBrush(wxBrush(wxColour(74, 158, 255)));
        gc->SetPen(wxPen(wxColour(220, 235, 255), 1));
        gc->DrawEllipse(x - 5.0, y_mid - 5.0, 10.0, 10.0);
        const wxString lbl =
            wxString::Format("%.2g", state_.motions[i].threshold);
        gc->DrawText(lbl, x - 10.0, y_mid + 8.0);
      }
      gc->DrawText("1D Thresholds", 6.0, 4.0);
      return;
    }

    // 2D XY scatter plot.
    float max_ext = 1.0f;
    for (const auto& m : state_.motions) {
      max_ext =
          std::max({max_ext, std::abs(m.position.x), std::abs(m.position.y)});
    }
    const double cx = pad + w * 0.5;
    const double cy = pad + h * 0.5;
    const double rx = w * 0.45;
    const double ry = h * 0.45;
    gc->SetPen(wxPen(wxColour(64, 70, 80), 1));
    gc->StrokeLine(pad, cy, pad + w, cy);
    gc->StrokeLine(cx, pad, cx, pad + h);

    for (size_t i = 0; i < state_.motions.size(); ++i) {
      const double x = cx + (state_.motions[i].position.x / max_ext) * rx;
      const double y = cy - (state_.motions[i].position.y / max_ext) * ry;
      gc->SetBrush(wxBrush(wxColour(74, 158, 255)));
      gc->SetPen(wxPen(wxColour(220, 235, 255), 1));
      gc->DrawEllipse(x - 5.0, y - 5.0, 10.0, 10.0);
      const wxString lbl = wxString::FromUTF8(state_.motions[i].clip.empty()
                                                  ? std::to_string(i)
                                                  : state_.motions[i].clip);
      gc->DrawText(lbl, x + 7.0, y - 6.0);
    }
    gc->DrawText("2D Blend Space", 6.0, 4.0);
  }

  AnimatorState state_;
};

}  // namespace

// ==================================================== AnimatorGraphCanvas ===

AnimatorGraphCanvas::AnimatorGraphCanvas(wxWindow* parent, EditorScene& scene)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
              wxFULL_REPAINT_ON_RESIZE | wxWANTS_CHARS),
      scene_(scene) {
  SetBackgroundStyle(wxBG_STYLE_PAINT);

  Bind(wxEVT_PAINT, &AnimatorGraphCanvas::OnPaint, this);
  Bind(wxEVT_LEFT_DOWN, &AnimatorGraphCanvas::OnLeftDown, this);
  Bind(wxEVT_LEFT_UP, &AnimatorGraphCanvas::OnLeftUp, this);
  Bind(wxEVT_MOTION, &AnimatorGraphCanvas::OnMotion, this);
  Bind(wxEVT_RIGHT_DOWN, &AnimatorGraphCanvas::OnRightDown, this);
  Bind(wxEVT_MIDDLE_DOWN, &AnimatorGraphCanvas::OnMiddleDown, this);
  Bind(wxEVT_MIDDLE_UP, &AnimatorGraphCanvas::OnMiddleUp, this);
  Bind(wxEVT_MOUSEWHEEL, &AnimatorGraphCanvas::OnMouseWheel, this);
  Bind(wxEVT_MOUSE_CAPTURE_LOST, &AnimatorGraphCanvas::OnCaptureLost, this);
}

wxPoint2DDouble AnimatorGraphCanvas::GraphToScreen(glm::vec2 p) const {
  return wxPoint2DDouble((p.x + pan_.x) * zoom_, (p.y + pan_.y) * zoom_);
}

glm::vec2 AnimatorGraphCanvas::ScreenToGraph(wxPoint p) const {
  return glm::vec2(p.x / zoom_ - pan_.x, p.y / zoom_ - pan_.y);
}

wxRect2DDouble AnimatorGraphCanvas::NodeRect(NodeHit hit) const {
  const auto& anim = scene_.AnimatorRef();
  const int layer = anim.SelectedLayerIndex();
  if (hit.kind == NodeHit::Kind::kEntry) {
    const glm::vec2 p = anim.EntryPos(layer);
    return wxRect2DDouble(p.x, p.y, kSpecialWidth, kSpecialHeight);
  }
  if (hit.kind == NodeHit::Kind::kAnyState) {
    const glm::vec2 p = anim.AnyStatePos(layer);
    return wxRect2DDouble(p.x, p.y, kSpecialWidth, kSpecialHeight);
  }
  if (hit.kind == NodeHit::Kind::kState) {
    const glm::vec2 p = anim.StatePos(layer, hit.index);
    return wxRect2DDouble(p.x, p.y, kNodeWidth, kNodeHeight);
  }
  return {};
}

AnimatorGraphCanvas::NodeHit AnimatorGraphCanvas::HitTestNode(
    glm::vec2 graph_pos) const {
  const auto& anim = scene_.AnimatorRef();
  const AnimatorLayer* layer = anim.SelectedLayer();
  if (!layer) return {};
  for (int i = static_cast<int>(layer->states.size()) - 1; i >= 0; --i) {
    const wxRect2DDouble r = NodeRect({NodeHit::Kind::kState, i});
    if (r.Contains(wxPoint2DDouble(graph_pos.x, graph_pos.y))) {
      return {NodeHit::Kind::kState, i};
    }
  }
  if (NodeRect({NodeHit::Kind::kAnyState, -1})
          .Contains(wxPoint2DDouble(graph_pos.x, graph_pos.y))) {
    return {NodeHit::Kind::kAnyState, -1};
  }
  if (NodeRect({NodeHit::Kind::kEntry, -1})
          .Contains(wxPoint2DDouble(graph_pos.x, graph_pos.y))) {
    return {NodeHit::Kind::kEntry, -1};
  }
  return {};
}

int AnimatorGraphCanvas::HitTestTransition(glm::vec2 graph_pos) const {
  const auto& anim = scene_.AnimatorRef();
  const AnimatorLayer* layer = anim.SelectedLayer();
  if (!layer) return -1;
  const int layer_idx = anim.SelectedLayerIndex();
  int best = -1;
  float best_dist = 10.0f / zoom_;
  for (int i = 0; i < static_cast<int>(layer->transitions.size()); ++i) {
    const auto& tr = layer->transitions[i];
    if (tr.to < 0 || tr.to >= static_cast<int>(layer->states.size())) continue;
    if (tr.from >= static_cast<int>(layer->states.size())) continue;
    const auto [a, b] =
        TransitionEndpoints(anim, layer_idx, i, *layer, kNodeWidth, kNodeHeight,
                            kSpecialWidth, kSpecialHeight);
    const float dist = DistPointToSegment(graph_pos, a, b);
    if (dist < best_dist) {
      best_dist = dist;
      best = i;
    }
  }
  return best;
}

void AnimatorGraphCanvas::FrameAll() {
  const auto& anim = scene_.AnimatorRef();
  const AnimatorLayer* layer = anim.SelectedLayer();
  if (!layer) return;
  const int layer_idx = anim.SelectedLayerIndex();
  glm::vec2 lo = anim.EntryPos(layer_idx);
  glm::vec2 hi = lo + glm::vec2(kSpecialWidth, kSpecialHeight);
  auto expand = [&](glm::vec2 p, float w, float h) {
    lo = glm::min(lo, p);
    hi = glm::max(hi, p + glm::vec2(w, h));
  };
  expand(anim.AnyStatePos(layer_idx), kSpecialWidth, kSpecialHeight);
  for (int i = 0; i < static_cast<int>(layer->states.size()); ++i) {
    expand(anim.StatePos(layer_idx, i), kNodeWidth, kNodeHeight);
  }
  const wxSize sz = GetClientSize();
  const float bw = std::max(100.0f, hi.x - lo.x + 120.0f);
  const float bh = std::max(100.0f, hi.y - lo.y + 120.0f);
  zoom_ = std::clamp(std::min(sz.x / bw, sz.y / bh), 0.35f, 1.5f);
  const glm::vec2 center = (lo + hi) * 0.5f;
  pan_ =
      glm::vec2(sz.x * 0.5f / zoom_ - center.x, sz.y * 0.5f / zoom_ - center.y);
  Refresh(false);
}

void AnimatorGraphCanvas::OnPaint(wxPaintEvent&) {
  wxAutoBufferedPaintDC dc(this);
  const wxSize sz = GetClientSize();
  dc.SetBrush(wxBrush(wxColour(30, 32, 36)));
  dc.SetPen(*wxTRANSPARENT_PEN);
  dc.DrawRectangle(0, 0, sz.x, sz.y);

  std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
  if (!gc) return;

  // Grid
  const float step = 24.0f * zoom_;
  if (step >= 8.0f) {
    const float ox = std::fmod(pan_.x * zoom_, step);
    const float oy = std::fmod(pan_.y * zoom_, step);
    gc->SetPen(wxPen(wxColour(40, 43, 48), 1));
    for (float x = ox; x < sz.x; x += step) gc->StrokeLine(x, 0, x, sz.y);
    for (float y = oy; y < sz.y; y += step) gc->StrokeLine(0, y, sz.x, y);
  }

  const auto& anim = scene_.AnimatorRef();
  const AnimatorLayer* layer = anim.SelectedLayer();
  if (!anim.IsOpen() || !layer) return;
  const int layer_idx = anim.SelectedLayerIndex();
  const auto sel = anim.CurrentSelection();

  auto draw_arrow = [&](glm::vec2 a_g, glm::vec2 b_g, const wxColour& color,
                        double width, bool dashed) {
    const wxPoint2DDouble a = GraphToScreen(a_g);
    const wxPoint2DDouble b = GraphToScreen(b_g);
    wxPen pen(color, static_cast<int>(std::max(1.0, width)),
              dashed ? wxPENSTYLE_SHORT_DASH : wxPENSTYLE_SOLID);
    gc->SetPen(pen);
    gc->StrokeLine(a.m_x, a.m_y, b.m_x, b.m_y);

    const double dx = b.m_x - a.m_x;
    const double dy = b.m_y - a.m_y;
    const double len = std::hypot(dx, dy);
    if (len < 12.0) return;
    const double ux = dx / len;
    const double uy = dy / len;
    const double mx = (a.m_x + b.m_x) * 0.5;
    const double my = (a.m_y + b.m_y) * 0.5;
    const double head = 9.0 * std::clamp(zoom_, 0.6f, 1.3f);
    wxPoint2DDouble tri[3] = {
        {mx + ux * head * 0.6, my + uy * head * 0.6},
        {mx - ux * head * 0.5 - uy * head * 0.45,
         my - uy * head * 0.5 + ux * head * 0.45},
        {mx - ux * head * 0.5 + uy * head * 0.45,
         my - uy * head * 0.5 - ux * head * 0.45},
    };
    gc->SetBrush(wxBrush(color));
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->DrawLines(3, tri);
  };

  // Entry -> default state arrow
  if (!layer->states.empty()) {
    const int def = std::clamp(layer->default_state, 0,
                               static_cast<int>(layer->states.size()) - 1);
    const glm::vec2 entry_c =
        anim.EntryPos(layer_idx) +
        glm::vec2(kSpecialWidth * 0.5f, kSpecialHeight * 0.5f);
    const glm::vec2 def_c = anim.StatePos(layer_idx, def) +
                            glm::vec2(kNodeWidth * 0.5f, kNodeHeight * 0.5f);
    draw_arrow(entry_c, def_c, wxColour(235, 165, 65), 2.0, true);
  }

  // Transitions
  for (int i = 0; i < static_cast<int>(layer->transitions.size()); ++i) {
    const auto& tr = layer->transitions[i];
    if (tr.to < 0 || tr.to >= static_cast<int>(layer->states.size())) continue;
    if (tr.from >= static_cast<int>(layer->states.size())) continue;
    const auto [a, b] =
        TransitionEndpoints(anim, layer_idx, i, *layer, kNodeWidth, kNodeHeight,
                            kSpecialWidth, kSpecialHeight);
    const bool selected =
        sel.kind == AnimatorWindow::Selection::Kind::kTransition &&
        sel.index == i;
    const wxColour col = selected ? wxColour(95, 178, 255)
                                  : (tr.from < 0 ? wxColour(95, 200, 195)
                                                 : wxColour(195, 200, 210));
    draw_arrow(a, b, col, selected ? 3.0 : 2.0, false);
  }

  // Rubber-band transition preview
  if (making_transition_) {
    const glm::vec2 from_c =
        transition_from_ < 0
            ? anim.AnyStatePos(layer_idx) +
                  glm::vec2(kSpecialWidth * 0.5f, kSpecialHeight * 0.5f)
            : anim.StatePos(layer_idx, transition_from_) +
                  glm::vec2(kNodeWidth * 0.5f, kNodeHeight * 0.5f);
    draw_arrow(from_c, transition_cursor_, wxColour(110, 195, 255), 2.0, true);
  }

  auto draw_card = [&](glm::vec2 pos, float w, float h, const wxColour& fill,
                       const wxColour& border, const wxString& title,
                       const wxString& subtitle, bool selected) {
    const wxPoint2DDouble tl = GraphToScreen(pos);
    const double sw = w * zoom_;
    const double sh = h * zoom_;
    gc->SetBrush(wxBrush(fill));
    gc->SetPen(
        wxPen(selected ? wxColour(100, 185, 255) : border, selected ? 3 : 2));
    gc->DrawRoundedRectangle(tl.m_x, tl.m_y, sw, sh, 6.0 * zoom_);

    wxFont title_font = GetFont();
    title_font.SetPointSize(
        std::max(7, static_cast<int>(std::round(9.5f * zoom_))));
    title_font.SetWeight(wxFONTWEIGHT_BOLD);
    gc->SetFont(title_font, wxColour(240, 244, 248));
    gc->Clip(tl.m_x + 4, tl.m_y + 2, std::max(1.0, sw - 8),
             std::max(1.0, sh - 4));
    gc->DrawText(title, tl.m_x + 10.0 * zoom_, tl.m_y + 8.0 * zoom_);
    if (!subtitle.empty()) {
      wxFont sub_font = GetFont();
      sub_font.SetPointSize(
          std::max(6, static_cast<int>(std::round(8.0f * zoom_))));
      gc->SetFont(sub_font, wxColour(185, 195, 208));
      gc->DrawText(subtitle, tl.m_x + 10.0 * zoom_, tl.m_y + 27.0 * zoom_);
    }
    gc->ResetClip();
  };

  // Entry & Any State cards
  draw_card(anim.EntryPos(layer_idx), kSpecialWidth, kSpecialHeight,
            wxColour(46, 112, 68), wxColour(82, 178, 112), "Entry", "",
            sel.kind == AnimatorWindow::Selection::Kind::kEntry);
  draw_card(anim.AnyStatePos(layer_idx), kSpecialWidth, kSpecialHeight,
            wxColour(46, 112, 122), wxColour(82, 182, 196), "Any State", "",
            sel.kind == AnimatorWindow::Selection::Kind::kAnyState);

  // State cards
  for (int i = 0; i < static_cast<int>(layer->states.size()); ++i) {
    const auto& st = layer->states[i];
    const bool is_def = (i == layer->default_state);
    const bool is_sel =
        sel.kind == AnimatorWindow::Selection::Kind::kState && sel.index == i;
    const wxColour fill = is_def ? wxColour(156, 94, 38)
                                 : (st.blend == AnimatorState::Blend::kClip
                                        ? wxColour(62, 68, 78)
                                        : wxColour(74, 62, 108));
    const wxColour border =
        is_def ? wxColour(238, 162, 74) : wxColour(104, 114, 128);
    wxString sub;
    if (st.blend == AnimatorState::Blend::kClip) {
      sub = st.clip.empty() ? "(no clip)" : wxString::FromUTF8(st.clip);
    } else {
      sub =
          wxString::Format("%s (%zu)", AnimatorWindow::BlendModeLabel(st.blend),
                           st.motions.size());
    }
    draw_card(anim.StatePos(layer_idx, i), kNodeWidth, kNodeHeight, fill,
              border, wxString::FromUTF8(st.name), sub, is_sel);
  }

  // Help hint
  gc->SetFont(MonospaceFont(-1), wxColour(135, 142, 154));
  const wxString hint =
      making_transition_ ? "Click target state to create transition "
                           "(Right-click or Esc to cancel)"
                         : "Right-click: Create State / Make Transition   |   "
                           "Middle-drag or Alt+drag: Pan   |   Wheel: Zoom";
  gc->DrawText(hint, 10, sz.y - 20);
}

void AnimatorGraphCanvas::OnLeftDown(wxMouseEvent& evt) {
  SetFocus();
  auto& anim = scene_.AnimatorRef();
  if (!anim.IsOpen()) return;
  const glm::vec2 g = ScreenToGraph(evt.GetPosition());

  if (evt.AltDown()) {
    panning_ = true;
    pan_start_mouse_ = evt.GetPosition();
    pan_start_offset_ = pan_;
    CaptureMouse();
    return;
  }

  const NodeHit hit = HitTestNode(g);
  if (making_transition_) {
    making_transition_ = false;
    if (hit.kind == NodeHit::Kind::kState) {
      anim.AddTransition(anim.SelectedLayerIndex(), transition_from_,
                         hit.index);
    }
    Refresh(false);
    return;
  }

  if (hit.kind != NodeHit::Kind::kNone) {
    if (hit.kind == NodeHit::Kind::kState) {
      anim.Select({AnimatorWindow::Selection::Kind::kState, hit.index});
      drag_node_start_ = anim.StatePos(anim.SelectedLayerIndex(), hit.index);
    } else if (hit.kind == NodeHit::Kind::kEntry) {
      anim.Select({AnimatorWindow::Selection::Kind::kEntry, -1});
      drag_node_start_ = anim.EntryPos(anim.SelectedLayerIndex());
    } else if (hit.kind == NodeHit::Kind::kAnyState) {
      anim.Select({AnimatorWindow::Selection::Kind::kAnyState, -1});
      drag_node_start_ = anim.AnyStatePos(anim.SelectedLayerIndex());
    }
    dragging_node_ = true;
    drag_hit_ = hit;
    drag_graph_start_ = g;
    anim.BeginEdit();
    CaptureMouse();
    Refresh(false);
    return;
  }

  const int tr = HitTestTransition(g);
  if (tr >= 0) {
    anim.Select({AnimatorWindow::Selection::Kind::kTransition, tr});
  } else {
    anim.Select({});
  }
  Refresh(false);
}

void AnimatorGraphCanvas::OnLeftUp(wxMouseEvent&) {
  if (panning_) {
    panning_ = false;
    if (HasCapture()) ReleaseMouse();
  }
  if (dragging_node_) {
    dragging_node_ = false;
    if (HasCapture()) ReleaseMouse();
    scene_.AnimatorRef().CommitEdit();
  }
}

void AnimatorGraphCanvas::OnMotion(wxMouseEvent& evt) {
  if (panning_) {
    const wxPoint d = evt.GetPosition() - pan_start_mouse_;
    pan_ = pan_start_offset_ + glm::vec2(d.x / zoom_, d.y / zoom_);
    Refresh(false);
    return;
  }
  const glm::vec2 g = ScreenToGraph(evt.GetPosition());
  if (dragging_node_) {
    auto& anim = scene_.AnimatorRef();
    const int layer = anim.SelectedLayerIndex();
    const glm::vec2 next = drag_node_start_ + (g - drag_graph_start_);
    if (drag_hit_.kind == NodeHit::Kind::kState) {
      anim.SetStatePos(layer, drag_hit_.index, next, true);
    } else if (drag_hit_.kind == NodeHit::Kind::kEntry) {
      anim.SetEntryPos(layer, next, true);
    } else if (drag_hit_.kind == NodeHit::Kind::kAnyState) {
      anim.SetAnyStatePos(layer, next, true);
    }
    Refresh(false);
    return;
  }
  if (making_transition_) {
    transition_cursor_ = g;
    Refresh(false);
  }
}

void AnimatorGraphCanvas::OnRightDown(wxMouseEvent& evt) {
  SetFocus();
  if (making_transition_) {
    making_transition_ = false;
    Refresh(false);
    return;
  }
  auto& anim = scene_.AnimatorRef();
  if (!anim.IsOpen()) return;
  const int layer = anim.SelectedLayerIndex();
  const glm::vec2 g = ScreenToGraph(evt.GetPosition());
  const NodeHit hit = HitTestNode(g);

  wxMenu menu;
  if (hit.kind == NodeHit::Kind::kState) {
    anim.Select({AnimatorWindow::Selection::Kind::kState, hit.index});
    menu.Append(101, "Make Transition");
    menu.Append(102, "Set as Default State");
    menu.AppendSeparator();
    menu.Append(103, "Duplicate State");
    menu.Append(104, "Delete State");
    menu.Bind(
        wxEVT_MENU, [this, layer, state_idx = hit.index](wxCommandEvent& e) {
          auto& a = scene_.AnimatorRef();
          switch (e.GetId()) {
            case 101:
              making_transition_ = true;
              transition_from_ = state_idx;
              transition_cursor_ =
                  a.StatePos(layer, state_idx) + glm::vec2(kNodeWidth, 20.0f);
              Refresh(false);
              break;
            case 102:
              a.SetDefaultState(layer, state_idx);
              break;
            case 103:
              a.DuplicateState(layer, state_idx);
              break;
            case 104:
              a.RemoveState(layer, state_idx);
              break;
          }
        });
  } else if (hit.kind == NodeHit::Kind::kAnyState) {
    anim.Select({AnimatorWindow::Selection::Kind::kAnyState, -1});
    menu.Append(105, "Make Transition from Any State");
    menu.Bind(wxEVT_MENU, [this, layer](wxCommandEvent&) {
      making_transition_ = true;
      transition_from_ = -1;
      transition_cursor_ = scene_.AnimatorRef().AnyStatePos(layer) +
                           glm::vec2(kSpecialWidth, 20.0f);
      Refresh(false);
    });
  } else {
    const int tr = HitTestTransition(g);
    if (tr >= 0) {
      anim.Select({AnimatorWindow::Selection::Kind::kTransition, tr});
      menu.Append(106, "Delete Transition");
      menu.Bind(wxEVT_MENU, [this, layer, tr](wxCommandEvent&) {
        scene_.AnimatorRef().RemoveTransition(layer, tr);
      });
    } else {
      menu.Append(201, "Create State");
      menu.Append(202, "Create 1D Blend Tree");
      menu.Append(203, "Create 2D Blend Tree");
      menu.AppendSeparator();
      menu.Append(204, "Auto Layout");
      menu.Append(205, "Frame All");
      menu.Bind(wxEVT_MENU, [this, layer, g](wxCommandEvent& e) {
        auto& a = scene_.AnimatorRef();
        switch (e.GetId()) {
          case 201:
            a.AddState(layer, "New State", g, AnimatorState::Blend::kClip);
            break;
          case 202:
            a.AddState(layer, "Blend 1D", g, AnimatorState::Blend::k1D);
            break;
          case 203:
            a.AddState(layer, "Blend 2D", g, AnimatorState::Blend::k2DFreeform);
            break;
          case 204:
            a.AutoLayout(layer);
            FrameAll();
            break;
          case 205:
            FrameAll();
            break;
        }
      });
    }
  }
  PopupMenu(&menu, evt.GetPosition());
}

void AnimatorGraphCanvas::OnMiddleDown(wxMouseEvent& evt) {
  SetFocus();
  panning_ = true;
  pan_start_mouse_ = evt.GetPosition();
  pan_start_offset_ = pan_;
  CaptureMouse();
}

void AnimatorGraphCanvas::OnMiddleUp(wxMouseEvent&) {
  if (panning_) {
    panning_ = false;
    if (HasCapture()) ReleaseMouse();
  }
}

void AnimatorGraphCanvas::OnMouseWheel(wxMouseEvent& evt) {
  const glm::vec2 before = ScreenToGraph(evt.GetPosition());
  const float factor = evt.GetWheelRotation() > 0 ? 1.12f : (1.0f / 1.12f);
  zoom_ = std::clamp(zoom_ * factor, 0.35f, 2.2f);
  const glm::vec2 after = ScreenToGraph(evt.GetPosition());
  pan_ += (after - before);
  Refresh(false);
}

void AnimatorGraphCanvas::OnCaptureLost(wxMouseCaptureLostEvent&) {
  panning_ = false;
  if (dragging_node_) {
    dragging_node_ = false;
    scene_.AnimatorRef().CommitEdit();
  }
}

// ========================================================== AnimatorPanel ===

AnimatorPanel::AnimatorPanel(wxWindow* parent, EditorScene& scene)
    : wxPanel(parent, wxID_ANY), scene_(scene) {
  BuildLayout();
  Bind(wxEVT_CHAR_HOOK, &AnimatorPanel::OnCharHook, this);
  RefreshAll(true);
}

void AnimatorPanel::SetPoppedOut(bool popped_out) {
  popped_out_ = popped_out;
  if (popout_btn_) {
    popout_btn_->SetLabel(popped_out_ ? "Dock" : "Pop Out");
    ApplyButtonIconAndPadding(
        popout_btn_, popped_out_ ? EditorIcon::kDock : EditorIcon::kPopOut);
  }
}

void AnimatorPanel::BuildLayout() {
  auto* root = new wxBoxSizer(wxVERTICAL);

  // Top toolbar
  auto* top = new wxBoxSizer(wxHORIZONTAL);
  file_choice_ = new wxChoice(this, wxID_ANY);
  file_choice_->SetMinSize(wxSize(220, -1));
  file_choice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
    if (syncing_) return;
    const int sel = file_choice_->GetSelection();
    if (sel >= 0 && sel < static_cast<int>(manim_files_.size())) {
      scene_.AnimatorRef().Open(manim_files_[sel]);
      graph_->FrameAll();
    }
  });
  top->Add(file_choice_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  new_file_btn_ = new wxButton(this, wxID_ANY, "New");
  new_file_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    auto project = scene_.GetProject();
    if (!project) return;
    scene_.CreateAnimatorFile(project->GetRoot() /
                              std::string(project->GetLayout().animations_dir));
  });
  top->Add(new_file_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  save_btn_ = new wxButton(this, wxID_ANY, "Save");
  ApplyButtonIconAndPadding(save_btn_, EditorIcon::kSave);
  save_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (scene_.AnimatorRef().Save()) {
      scene_.Assets().Forget(scene_.AnimatorRef().path());
    }
  });
  top->Add(save_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

  undo_btn_ = new wxButton(this, wxID_ANY, "Undo");
  ApplyButtonIconAndPadding(undo_btn_, EditorIcon::kUndo);
  undo_btn_->Bind(wxEVT_BUTTON,
                  [this](wxCommandEvent&) { scene_.AnimatorRef().Undo(); });
  top->Add(undo_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  redo_btn_ = new wxButton(this, wxID_ANY, "Redo");
  ApplyButtonIconAndPadding(redo_btn_, EditorIcon::kRedo);
  redo_btn_->Bind(wxEVT_BUTTON,
                  [this](wxCommandEvent&) { scene_.AnimatorRef().Redo(); });
  top->Add(redo_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);

  layout_btn_ = new wxButton(this, wxID_ANY, "Auto Layout");
  layout_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    auto& a = scene_.AnimatorRef();
    a.AutoLayout(a.SelectedLayerIndex());
    graph_->FrameAll();
  });
  top->Add(layout_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  frame_btn_ = new wxButton(this, wxID_ANY, "Frame All");
  frame_btn_->Bind(wxEVT_BUTTON,
                   [this](wxCommandEvent&) { graph_->FrameAll(); });
  top->Add(frame_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

  top->AddStretchSpacer(1);

  popout_btn_ = new wxButton(this, wxID_ANY, "Pop Out");
  ApplyButtonIconAndPadding(popout_btn_, EditorIcon::kPopOut);
  popout_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
    if (on_popout_) on_popout_(!popped_out_);
  });
  top->Add(popout_btn_, 0, wxALIGN_CENTER_VERTICAL);
  root->Add(top, 0, wxEXPAND | wxALL, 6);

  // Warnings strip
  warnings_bar_ = new wxPanel(this, wxID_ANY);
  warnings_bar_->SetBackgroundColour(wxColour(92, 66, 24));
  auto* ws = new wxBoxSizer(wxHORIZONTAL);
  warnings_lbl_ = new wxStaticText(warnings_bar_, wxID_ANY, "");
  warnings_lbl_->SetForegroundColour(wxColour(255, 226, 150));
  ws->Add(warnings_lbl_, 1, wxALIGN_CENTER_VERTICAL | wxALL, 4);
  warnings_bar_->SetSizer(ws);
  warnings_bar_->Hide();
  root->Add(warnings_bar_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

  // Empty state banner
  empty_banner_ = new wxPanel(this, wxID_ANY);
  auto* es = new wxBoxSizer(wxVERTICAL);
  es->AddStretchSpacer(1);
  auto* msg = new wxStaticText(empty_banner_, wxID_ANY,
                               "Open a .manim Animator Controller from the "
                               "Project Browser or click New.");
  msg->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
  es->Add(msg, 0, wxALIGN_CENTER | wxALL, 12);
  es->AddStretchSpacer(1);
  empty_banner_->SetSizer(es);
  root->Add(empty_banner_, 1, wxEXPAND);

  // 3-pane workspace
  left_split_ = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition,
                                     wxDefaultSize, wxSP_LIVE_UPDATE);
  left_split_->SetMinimumPaneSize(180);

  // Left pane: notebook (Parameters | Layers | Model)
  auto* left_panel = new wxPanel(left_split_, wxID_ANY);
  auto* ls = new wxBoxSizer(wxVERTICAL);
  left_tabs_ = new wxNotebook(left_panel, wxID_ANY);

  params_scroll_ = new wxScrolledWindow(left_tabs_, wxID_ANY);
  params_scroll_->SetScrollRate(0, 12);
  params_sizer_ = new wxBoxSizer(wxVERTICAL);
  params_scroll_->SetSizer(params_sizer_);
  left_tabs_->AddPage(params_scroll_, "Parameters");

  layers_scroll_ = new wxScrolledWindow(left_tabs_, wxID_ANY);
  layers_scroll_->SetScrollRate(0, 12);
  layers_sizer_ = new wxBoxSizer(wxVERTICAL);
  layers_scroll_->SetSizer(layers_sizer_);
  left_tabs_->AddPage(layers_scroll_, "Layers");

  model_scroll_ = new wxScrolledWindow(left_tabs_, wxID_ANY);
  model_scroll_->SetScrollRate(0, 12);
  model_sizer_ = new wxBoxSizer(wxVERTICAL);
  model_scroll_->SetSizer(model_sizer_);
  left_tabs_->AddPage(model_scroll_, "Model");

  ls->Add(left_tabs_, 1, wxEXPAND);
  left_panel->SetSizer(ls);

  // Right split: Graph canvas | Contextual Inspector
  right_split_ = new wxSplitterWindow(left_split_, wxID_ANY, wxDefaultPosition,
                                      wxDefaultSize, wxSP_LIVE_UPDATE);
  right_split_->SetMinimumPaneSize(220);

  graph_ = new AnimatorGraphCanvas(right_split_, scene_);

  inspector_scroll_ = new wxScrolledWindow(right_split_, wxID_ANY);
  inspector_scroll_->SetScrollRate(0, 12);
  inspector_sizer_ = new wxBoxSizer(wxVERTICAL);
  inspector_scroll_->SetSizer(inspector_sizer_);

  right_split_->SplitVertically(graph_, inspector_scroll_, -310);
  right_split_->SetSashGravity(1.0);
  left_split_->SplitVertically(left_panel, right_split_, 250);
  left_split_->SetSashGravity(0.0);

  root->Add(left_split_, 1, wxEXPAND);
  SetSizer(root);
}

void AnimatorPanel::SyncFromController(float) {
  const auto& anim = scene_.AnimatorRef();
  const uint64_t rev = anim.StateRevision();
  const bool open = anim.IsOpen();
  const auto sel = anim.CurrentSelection();
  const int layer = anim.SelectedLayerIndex();
  if (rev == last_rev_ && open == last_open_ && sel == last_sel_ &&
      layer == last_layer_) {
    return;
  }
  const bool selection_or_layer_changed =
      (sel != last_sel_ || layer != last_layer_ || open != last_open_);
  const bool rev_changed = (rev != last_rev_);
  last_rev_ = rev;
  last_open_ = open;
  last_sel_ = sel;
  last_layer_ = layer;
  if (dragging_ && !selection_or_layer_changed) {
    RefreshTopBar();
    RefreshWarningsBar();
    graph_->RefreshGraph();
    return;
  }
  RefreshAll(selection_or_layer_changed || rev_changed);
}

void AnimatorPanel::RefreshFileChoices() {
  syncing_ = true;
  manim_files_ = scene_.ListProjectFiles({std::string(kAnimatorExtension)});
  file_choice_->Clear();
  int sel = wxNOT_FOUND;
  const std::string& cur = scene_.AnimatorRef().path();
  for (size_t i = 0; i < manim_files_.size(); ++i) {
    file_choice_->Append(wxString::FromUTF8(manim_files_[i]));
    if (manim_files_[i] == cur) sel = static_cast<int>(i);
  }
  if (sel != wxNOT_FOUND) file_choice_->SetSelection(sel);
  syncing_ = false;
}

void AnimatorPanel::RefreshTopBar() {
  const auto& anim = scene_.AnimatorRef();
  const bool open = anim.IsOpen();
  save_btn_->Enable(open && anim.IsDirty());
  save_btn_->SetLabel(anim.IsDirty() ? "Save*" : "Save");
  undo_btn_->Enable(open && anim.CanUndo());
  redo_btn_->Enable(open && anim.CanRedo());
  layout_btn_->Enable(open);
  frame_btn_->Enable(open);
  new_file_btn_->Enable(scene_.GetProject() != nullptr);
}

void AnimatorPanel::RefreshWarningsBar() {
  const auto& warnings = scene_.AnimatorRef().Warnings();
  if (!scene_.AnimatorRef().IsOpen() || warnings.empty()) {
    if (warnings_bar_->IsShown()) {
      warnings_bar_->Hide();
      Layout();
    }
    return;
  }
  std::string summary =
      std::to_string(warnings.size()) + " warning(s): " + warnings.front();
  if (warnings.size() > 1) {
    summary += " (+" + std::to_string(warnings.size() - 1) + " more)";
  }
  warnings_lbl_->SetLabel(wxString::FromUTF8(summary));
  std::string tip;
  for (const auto& w : warnings) tip += w + "\n";
  warnings_lbl_->SetToolTip(wxString::FromUTF8(tip));
  if (!warnings_bar_->IsShown()) {
    warnings_bar_->Show();
    Layout();
  }
}

void AnimatorPanel::RefreshAll(bool rebuild_inspector) {
  RefreshFileChoices();
  RefreshTopBar();
  RefreshWarningsBar();

  const bool open = scene_.AnimatorRef().IsOpen();
  empty_banner_->Show(!open);
  left_split_->Show(open);
  Layout();
  if (!open) return;

  RefreshLeftPane();
  graph_->RefreshGraph();
  if (rebuild_inspector) RefreshInspector();
}

void AnimatorPanel::RefreshLeftPane() {
  RefreshParametersList();
  RefreshLayersList();
  RefreshModelSettings();
}

void AnimatorPanel::RefreshParametersList() {
  params_scroll_->Freeze();
  params_sizer_->Clear(true);

  auto* add_row = new wxBoxSizer(wxHORIZONTAL);
  auto* add_btn = new wxButton(params_scroll_, wxID_ANY, "+ Add Parameter");
  add_btn->Bind(wxEVT_BUTTON, [this, add_btn](wxCommandEvent&) {
    wxMenu menu;
    menu.Append(1, "Float");
    menu.Append(2, "Int");
    menu.Append(3, "Bool");
    menu.Append(4, "Trigger");
    menu.Bind(wxEVT_MENU, [this](wxCommandEvent& e) {
      auto& a = scene_.AnimatorRef();
      switch (e.GetId()) {
        case 1:
          a.AddParameter(AnimatorParameter::Type::kFloat);
          break;
        case 2:
          a.AddParameter(AnimatorParameter::Type::kInt);
          break;
        case 3:
          a.AddParameter(AnimatorParameter::Type::kBool);
          break;
        case 4:
          a.AddParameter(AnimatorParameter::Type::kTrigger);
          break;
      }
    });
    add_btn->PopupMenu(&menu, 0, add_btn->GetSize().y);
  });
  add_row->Add(add_btn, 1, wxEXPAND);
  params_sizer_->Add(add_row, 0, wxEXPAND | wxALL, 6);

  const auto& params = scene_.AnimatorRef().Controller().Parameters();
  for (int i = 0; i < static_cast<int>(params.size()); ++i) {
    const auto& p = params[i];
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* type_lbl = new wxStaticText(params_scroll_, wxID_ANY,
                                      AnimatorWindow::ParamTypeLabel(p.type));
    type_lbl->SetMinSize(wxSize(48, -1));
    type_lbl->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    row->Add(type_lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

    auto* name_btn =
        new wxButton(params_scroll_, wxID_ANY, wxString::FromUTF8(p.name),
                     wxDefaultPosition, wxDefaultSize, wxBU_LEFT);
    name_btn->Bind(wxEVT_BUTTON, [this, i, cur = p.name](wxCommandEvent&) {
      wxTextEntryDialog dlg(this, "Parameter name:", "Rename Parameter",
                            wxString::FromUTF8(cur));
      if (dlg.ShowModal() == wxID_OK) {
        scene_.AnimatorRef().RenameParameter(i, dlg.GetValue().ToUTF8().data());
      }
    });
    row->Add(name_btn, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

    if (p.type == AnimatorParameter::Type::kBool) {
      auto* cb = new wxCheckBox(params_scroll_, wxID_ANY, "");
      cb->SetValue(p.default_value != 0.0f);
      cb->Bind(wxEVT_CHECKBOX, [this, i, cb](wxCommandEvent&) {
        scene_.AnimatorRef().SetParameterDefault(i,
                                                 cb->GetValue() ? 1.0f : 0.0f);
      });
      row->Add(cb, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    } else if (p.type == AnimatorParameter::Type::kFloat ||
               p.type == AnimatorParameter::Type::kInt) {
      auto* num = new DragNumberCtrl(
          params_scroll_, "", wxNullColour, p.default_value,
          p.type == AnimatorParameter::Type::kInt ? 1.0 : 0.05,
          p.type == AnimatorParameter::Type::kInt,
          p.type == AnimatorParameter::Type::kInt ? 0 : 2);
      num->SetMinSize(wxSize(64, -1));
      num->SetCallbacks([this] { BeginDragEdit(); },
                        [this, layer_idx = i](double v) {
                          scene_.AnimatorRef().SetParameterDefault(
                              layer_idx, static_cast<float>(v), true);
                        },
                        [this] { EndDragEdit(); });
      row->Add(num, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    }

    auto* del = new wxButton(params_scroll_, wxID_ANY, "x", wxDefaultPosition,
                             wxSize(22, 22), wxBU_EXACTFIT);
    del->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) {
      scene_.AnimatorRef().RemoveParameter(i);
    });
    row->Add(del, 0, wxALIGN_CENTER_VERTICAL);
    params_sizer_->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
  }

  params_sizer_->Layout();
  params_scroll_->FitInside();
  params_scroll_->Thaw();
}

void AnimatorPanel::RefreshLayersList() {
  layers_scroll_->Freeze();
  layers_sizer_->Clear(true);

  auto* add_btn = new wxButton(layers_scroll_, wxID_ANY, "+ Add Layer");
  add_btn->Bind(wxEVT_BUTTON,
                [this](wxCommandEvent&) { scene_.AnimatorRef().AddLayer(); });
  layers_sizer_->Add(add_btn, 0, wxEXPAND | wxALL, 6);

  const auto& anim = scene_.AnimatorRef();
  const auto& layers = anim.Controller().Layers();
  const int active = anim.SelectedLayerIndex();

  for (int i = 0; i < static_cast<int>(layers.size()); ++i) {
    const auto& l = layers[i];
    auto* box = new wxPanel(layers_scroll_, wxID_ANY, wxDefaultPosition,
                            wxDefaultSize, wxBORDER_SIMPLE);
    if (i == active) box->SetBackgroundColour(wxColour(48, 62, 82));
    auto* bs = new wxBoxSizer(wxVERTICAL);

    auto* r1 = new wxBoxSizer(wxHORIZONTAL);
    auto* sel_btn = new wxButton(box, wxID_ANY, wxString::FromUTF8(l.name),
                                 wxDefaultPosition, wxDefaultSize, wxBU_LEFT);
    sel_btn->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) {
      scene_.AnimatorRef().SelectLayer(i);
    });
    r1->Add(sel_btn, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

    auto* ren_btn = new wxButton(box, wxID_ANY, "Ren", wxDefaultPosition,
                                 wxSize(36, 22), wxBU_EXACTFIT);
    ren_btn->Bind(wxEVT_BUTTON, [this, i, cur = l.name](wxCommandEvent&) {
      wxTextEntryDialog dlg(this, "Layer name:", "Rename Layer",
                            wxString::FromUTF8(cur));
      if (dlg.ShowModal() == wxID_OK) {
        scene_.AnimatorRef().RenameLayer(i, dlg.GetValue().ToUTF8().data());
      }
    });
    r1->Add(ren_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2);

    if (layers.size() > 1) {
      auto* del = new wxButton(box, wxID_ANY, "x", wxDefaultPosition,
                               wxSize(22, 22), wxBU_EXACTFIT);
      del->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) {
        scene_.AnimatorRef().RemoveLayer(i);
      });
      r1->Add(del, 0, wxALIGN_CENTER_VERTICAL);
    }
    bs->Add(r1, 0, wxEXPAND | wxALL, 4);

    auto* r2 = new wxBoxSizer(wxHORIZONTAL);
    r2->Add(new wxStaticText(box, wxID_ANY, "Weight:"), 0,
            wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    auto* weight =
        new DragNumberCtrl(box, "", wxNullColour, l.weight, 0.02, false, 2);
    weight->SetCallbacks([this] { BeginDragEdit(); },
                         [this, i](double v) {
                           scene_.AnimatorRef().SetLayerWeight(
                               i, static_cast<float>(v), true);
                         },
                         [this] { EndDragEdit(); });
    r2->Add(weight, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

    wxArrayString modes;
    modes.Add("Override");
    modes.Add("Additive");
    auto* blend =
        new wxChoice(box, wxID_ANY, wxDefaultPosition, wxDefaultSize, modes);
    blend->SetSelection(l.additive ? 1 : 0);
    blend->Bind(wxEVT_CHOICE, [this, i, blend](wxCommandEvent&) {
      scene_.AnimatorRef().SetLayerAdditive(i, blend->GetSelection() == 1);
    });
    r2->Add(blend, 0, wxALIGN_CENTER_VERTICAL);
    bs->Add(r2, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

    box->SetSizer(bs);
    layers_sizer_->Add(box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
  }

  layers_sizer_->Layout();
  layers_scroll_->FitInside();
  layers_scroll_->Thaw();
}

void AnimatorPanel::RefreshModelSettings() {
  model_scroll_->Freeze();
  model_sizer_->Clear(true);

  const auto& anim = scene_.AnimatorRef();
  const auto& ctrl = anim.Controller();

  // Model selector
  model_sizer_->Add(new wxStaticText(model_scroll_, wxID_ANY, "Target Model"),
                    0, wxLEFT | wxRIGHT | wxTOP, 6);
  auto models = std::make_shared<std::vector<std::string>>();
  models->push_back("");
  wxArrayString model_labels;
  model_labels.Add("(none)");
  int model_sel = ctrl.GetModel().empty() ? 0 : wxNOT_FOUND;
  const std::vector<std::string> kModelExts = {".fbx", ".glb", ".gltf", ".obj",
                                               ".dae"};
  for (const auto& f : scene_.ListProjectFiles(kModelExts)) {
    if (f == ctrl.GetModel()) model_sel = static_cast<int>(models->size());
    models->push_back(f);
    model_labels.Add(wxString::FromUTF8(f));
  }
  if (model_sel == wxNOT_FOUND && !ctrl.GetModel().empty()) {
    model_sel = static_cast<int>(models->size());
    models->push_back(ctrl.GetModel());
    model_labels.Add(wxString::FromUTF8(ctrl.GetModel()));
  }
  auto* model_choice = new wxChoice(model_scroll_, wxID_ANY, wxDefaultPosition,
                                    wxDefaultSize, model_labels);
  if (model_sel != wxNOT_FOUND) model_choice->SetSelection(model_sel);
  model_choice->Bind(wxEVT_CHOICE,
                     [this, model_choice, models](wxCommandEvent&) {
                       const int idx = model_choice->GetSelection();
                       if (idx >= 0 && idx < static_cast<int>(models->size())) {
                         scene_.AnimatorRef().SetModel((*models)[idx]);
                       }
                     });
  model_choice->SetDropTarget(new CompositeDropTarget(
      nullptr, [this](wxCoord, wxCoord, const wxString& text) -> bool {
        if (auto res = ExtractResPathPayload(text)) {
          scene_.AnimatorRef().SetModel(*res);
          return true;
        }
        return false;
      }));
  model_sizer_->Add(model_choice, 0, wxEXPAND | wxALL, 6);

  // Root motion node
  model_sizer_->Add(
      new wxStaticText(model_scroll_, wxID_ANY, "Root Motion Node"), 0,
      wxLEFT | wxRIGHT | wxTOP, 6);
  auto nodes = std::make_shared<std::vector<std::string>>();
  nodes->push_back("");
  wxArrayString node_labels;
  node_labels.Add("(none)");
  int node_sel = ctrl.GetRootMotionNode().empty() ? 0 : wxNOT_FOUND;
  for (const auto& n : anim.AvailableNodes()) {
    if (n == ctrl.GetRootMotionNode())
      node_sel = static_cast<int>(nodes->size());
    nodes->push_back(n);
    node_labels.Add(wxString::FromUTF8(n));
  }
  if (node_sel == wxNOT_FOUND && !ctrl.GetRootMotionNode().empty()) {
    node_sel = static_cast<int>(nodes->size());
    nodes->push_back(ctrl.GetRootMotionNode());
    node_labels.Add(wxString::FromUTF8(ctrl.GetRootMotionNode()));
  }
  auto* node_choice = new wxChoice(model_scroll_, wxID_ANY, wxDefaultPosition,
                                   wxDefaultSize, node_labels);
  if (node_sel != wxNOT_FOUND) node_choice->SetSelection(node_sel);
  node_choice->Bind(wxEVT_CHOICE, [this, node_choice, nodes](wxCommandEvent&) {
    const int idx = node_choice->GetSelection();
    if (idx >= 0 && idx < static_cast<int>(nodes->size())) {
      scene_.AnimatorRef().SetRootMotionNode((*nodes)[idx]);
    }
  });
  model_sizer_->Add(node_choice, 0, wxEXPAND | wxALL, 6);

  // Clip looping
  auto* loop_all = new wxCheckBox(model_scroll_, wxID_ANY, "Loop All Clips");
  loop_all->SetValue(ctrl.LoopAll());
  loop_all->Bind(wxEVT_CHECKBOX, [this, loop_all](wxCommandEvent&) {
    scene_.AnimatorRef().SetLoopAll(loop_all->GetValue());
  });
  model_sizer_->Add(loop_all, 0, wxALL, 6);

  if (!ctrl.LoopAll()) {
    model_sizer_->Add(
        new wxStaticText(model_scroll_, wxID_ANY, "Looping Clips:"), 0,
        wxLEFT | wxRIGHT | wxTOP, 6);
    const auto& clips = anim.AvailableClips();
    if (clips.empty()) {
      auto* none = new wxStaticText(model_scroll_, wxID_ANY,
                                    "Assign a model with clips to configure.");
      none->SetForegroundColour(
          wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
      model_sizer_->Add(none, 0, wxALL, 6);
    } else {
      for (const auto& c : clips) {
        auto* cb =
            new wxCheckBox(model_scroll_, wxID_ANY, wxString::FromUTF8(c));
        cb->SetValue(ctrl.IsLooping(c));
        cb->Bind(wxEVT_CHECKBOX, [this, c, cb](wxCommandEvent&) {
          scene_.AnimatorRef().SetClipLooping(c, cb->GetValue());
        });
        model_sizer_->Add(cb, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);
      }
    }
  }

  model_sizer_->Layout();
  model_scroll_->FitInside();
  model_scroll_->Thaw();
}

void AnimatorPanel::BeginDragEdit() {
  dragging_ = true;
  scene_.AnimatorRef().BeginEdit();
}

void AnimatorPanel::EndDragEdit() {
  dragging_ = false;
  scene_.AnimatorRef().CommitEdit();
  last_rev_ = scene_.AnimatorRef().StateRevision();
  RefreshTopBar();
}

void AnimatorPanel::RefreshInspector() {
  inspector_scroll_->Freeze();
  inspector_sizer_->Clear(true);

  const auto& anim = scene_.AnimatorRef();
  const AnimatorLayer* layer = anim.SelectedLayer();
  if (!anim.IsOpen() || !layer) {
    inspector_sizer_->Layout();
    inspector_scroll_->FitInside();
    inspector_scroll_->Thaw();
    return;
  }
  const int layer_idx = anim.SelectedLayerIndex();
  const auto sel = anim.CurrentSelection();

  auto make_clip_picker =
      [&](wxWindow* parent, const std::string& current,
          std::function<void(const std::string&)> on_pick) -> wxWindow* {
    auto clips = std::make_shared<std::vector<std::string>>();
    clips->push_back("");
    wxArrayString labels;
    labels.Add("(none)");
    int sel_idx = current.empty() ? 0 : wxNOT_FOUND;
    for (const auto& c : anim.AvailableClips()) {
      if (c == current) sel_idx = static_cast<int>(clips->size());
      clips->push_back(c);
      labels.Add(wxString::FromUTF8(c));
    }
    if (sel_idx == wxNOT_FOUND && !current.empty()) {
      sel_idx = static_cast<int>(clips->size());
      clips->push_back(current);
      labels.Add(wxString::FromUTF8(current));
    }
    auto* choice = new wxChoice(parent, wxID_ANY, wxDefaultPosition,
                                wxDefaultSize, labels);
    if (sel_idx != wxNOT_FOUND) choice->SetSelection(sel_idx);
    choice->Bind(wxEVT_CHOICE, [choice, clips, on_pick](wxCommandEvent&) {
      const int idx = choice->GetSelection();
      if (idx >= 0 && idx < static_cast<int>(clips->size())) {
        on_pick((*clips)[idx]);
      }
    });
    return choice;
  };

  auto make_param_picker =
      [&](wxWindow* parent, const std::string& current, bool allow_empty,
          std::function<void(const std::string&)> on_pick) -> wxWindow* {
    auto names = std::make_shared<std::vector<std::string>>();
    wxArrayString labels;
    int sel_idx = wxNOT_FOUND;
    if (allow_empty) {
      names->push_back("");
      labels.Add("(none)");
      if (current.empty()) sel_idx = 0;
    }
    for (const auto& p : anim.Controller().Parameters()) {
      if (p.name == current) sel_idx = static_cast<int>(names->size());
      names->push_back(p.name);
      labels.Add(wxString::FromUTF8(p.name));
    }
    if (sel_idx == wxNOT_FOUND && !current.empty()) {
      sel_idx = static_cast<int>(names->size());
      names->push_back(current);
      labels.Add(wxString::FromUTF8(current + " (missing)"));
    }
    auto* choice = new wxChoice(parent, wxID_ANY, wxDefaultPosition,
                                wxDefaultSize, labels);
    if (sel_idx != wxNOT_FOUND) choice->SetSelection(sel_idx);
    choice->Bind(wxEVT_CHOICE, [choice, names, on_pick](wxCommandEvent&) {
      const int idx = choice->GetSelection();
      if (idx >= 0 && idx < static_cast<int>(names->size())) {
        on_pick((*names)[idx]);
      }
    });
    return choice;
  };

  if (sel.kind == AnimatorWindow::Selection::Kind::kState && sel.index >= 0 &&
      sel.index < static_cast<int>(layer->states.size())) {
    const int st_idx = sel.index;
    const auto& st = layer->states[st_idx];

    auto* hdr = new wxStaticText(inspector_scroll_, wxID_ANY, "State");
    hdr->SetFont(HeaderFont(1));
    inspector_sizer_->Add(hdr, 0, wxALL, 6);

    // Name
    auto* name_row = new wxBoxSizer(wxHORIZONTAL);
    name_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Name"), 0,
                  wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    auto* name_edit =
        new wxTextCtrl(inspector_scroll_, wxID_ANY, wxString::FromUTF8(st.name),
                       wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
    auto commit_name = [this, layer_idx, st_idx, name_edit]() {
      scene_.AnimatorRef().RenameState(layer_idx, st_idx,
                                       name_edit->GetValue().ToUTF8().data());
    };
    name_edit->Bind(wxEVT_TEXT_ENTER,
                    [commit_name](wxCommandEvent&) { commit_name(); });
    name_edit->Bind(wxEVT_KILL_FOCUS, [commit_name](wxFocusEvent& e) {
      commit_name();
      e.Skip();
    });
    name_row->Add(name_edit, 1, wxEXPAND);
    inspector_sizer_->Add(name_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                          6);

    // Default state button
    auto* def_btn =
        new wxButton(inspector_scroll_, wxID_ANY,
                     st_idx == layer->default_state ? "Default State"
                                                    : "Set as Default State");
    def_btn->Enable(st_idx != layer->default_state);
    def_btn->Bind(wxEVT_BUTTON, [this, layer_idx, st_idx](wxCommandEvent&) {
      scene_.AnimatorRef().SetDefaultState(layer_idx, st_idx);
    });
    inspector_sizer_->Add(def_btn, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                          6);

    // Speed + Speed Parameter
    auto* spd_row = new wxBoxSizer(wxHORIZONTAL);
    spd_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Speed"), 0,
                 wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    auto* spd_ctrl = new DragNumberCtrl(inspector_scroll_, "", wxNullColour,
                                        st.speed, 0.05, false, 2);
    spd_ctrl->SetCallbacks([this] { BeginDragEdit(); },
                           [this, layer_idx, st_idx](double v) {
                             scene_.AnimatorRef().SetStateSpeed(
                                 layer_idx, st_idx, static_cast<float>(v),
                                 true);
                           },
                           [this] { EndDragEdit(); });
    spd_row->Add(spd_ctrl, 1, wxEXPAND);
    inspector_sizer_->Add(spd_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                          6);

    auto* sp_row = new wxBoxSizer(wxHORIZONTAL);
    sp_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Speed Param"), 0,
                wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    sp_row->Add(
        make_param_picker(inspector_scroll_, st.speed_parameter, true,
                          [this, layer_idx, st_idx](const std::string& p) {
                            scene_.AnimatorRef().SetStateSpeedParameter(
                                layer_idx, st_idx, p);
                          }),
        1, wxEXPAND);
    inspector_sizer_->Add(sp_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);

    // Blend Mode
    auto* bm_row = new wxBoxSizer(wxHORIZONTAL);
    bm_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Mode"), 0,
                wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    wxArrayString blend_labels;
    blend_labels.Add("Single Clip");
    blend_labels.Add("1D Blend Tree");
    blend_labels.Add("2D Simple Directional");
    blend_labels.Add("2D Freeform Directional");
    blend_labels.Add("2D Freeform Cartesian");
    auto* bm_choice =
        new wxChoice(inspector_scroll_, wxID_ANY, wxDefaultPosition,
                     wxDefaultSize, blend_labels);
    bm_choice->SetSelection(static_cast<int>(st.blend));
    bm_choice->Bind(
        wxEVT_CHOICE, [this, layer_idx, st_idx, bm_choice](wxCommandEvent&) {
          const int idx = bm_choice->GetSelection();
          if (idx >= 0 && idx <= 4) {
            scene_.AnimatorRef().SetStateBlend(
                layer_idx, st_idx, static_cast<AnimatorState::Blend>(idx));
          }
        });
    bm_row->Add(bm_choice, 1, wxEXPAND);
    inspector_sizer_->Add(bm_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);

    if (st.blend == AnimatorState::Blend::kClip) {
      auto* clip_row = new wxBoxSizer(wxHORIZONTAL);
      clip_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Clip"), 0,
                    wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      clip_row->Add(
          make_clip_picker(inspector_scroll_, st.clip,
                           [this, layer_idx, st_idx](const std::string& c) {
                             scene_.AnimatorRef().SetStateClip(layer_idx,
                                                               st_idx, c);
                           }),
          1, wxEXPAND);
      inspector_sizer_->Add(clip_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                            6);
    } else {
      // Blend Tree parameters + visualizer + motions
      auto* p1_row = new wxBoxSizer(wxHORIZONTAL);
      p1_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Param X"), 0,
                  wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      p1_row->Add(
          make_param_picker(inspector_scroll_, st.parameter, true,
                            [this, layer_idx, st_idx](const std::string& p) {
                              scene_.AnimatorRef().SetStateParameter(layer_idx,
                                                                     st_idx, p);
                            }),
          1, wxEXPAND);
      inspector_sizer_->Add(p1_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                            4);

      if (st.blend != AnimatorState::Blend::k1D) {
        auto* p2_row = new wxBoxSizer(wxHORIZONTAL);
        p2_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Param Y"), 0,
                    wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        p2_row->Add(
            make_param_picker(inspector_scroll_, st.parameter_y, true,
                              [this, layer_idx, st_idx](const std::string& p) {
                                scene_.AnimatorRef().SetStateParameterY(
                                    layer_idx, st_idx, p);
                              }),
            1, wxEXPAND);
        inspector_sizer_->Add(p2_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                              4);
      }

      inspector_sizer_->Add(new BlendTreePreview(inspector_scroll_, st), 0,
                            wxEXPAND | wxALL, 6);

      auto* mhdr = new wxBoxSizer(wxHORIZONTAL);
      auto* mlbl = new wxStaticText(inspector_scroll_, wxID_ANY, "Motions");
      mlbl->SetFont(HeaderFont(0));
      mhdr->Add(mlbl, 1, wxALIGN_CENTER_VERTICAL);
      auto* add_m =
          new wxButton(inspector_scroll_, wxID_ANY, "+ Motion",
                       wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
      add_m->Bind(wxEVT_BUTTON, [this, layer_idx, st_idx](wxCommandEvent&) {
        scene_.AnimatorRef().AddBlendMotion(layer_idx, st_idx);
      });
      mhdr->Add(add_m, 0);
      inspector_sizer_->Add(mhdr, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

      for (int m = 0; m < static_cast<int>(st.motions.size()); ++m) {
        const auto& mot = st.motions[m];
        auto* mbox = new wxPanel(inspector_scroll_, wxID_ANY, wxDefaultPosition,
                                 wxDefaultSize, wxBORDER_SIMPLE);
        auto* ms = new wxBoxSizer(wxVERTICAL);

        auto* r1 = new wxBoxSizer(wxHORIZONTAL);
        r1->Add(make_clip_picker(
                    mbox, mot.clip,
                    [this, layer_idx, st_idx, m](const std::string& c) {
                      scene_.AnimatorRef().SetBlendMotionClip(layer_idx, st_idx,
                                                              m, c);
                    }),
                1, wxEXPAND | wxRIGHT, 4);
        auto* del_m = new wxButton(mbox, wxID_ANY, "x", wxDefaultPosition,
                                   wxSize(22, 22), wxBU_EXACTFIT);
        del_m->Bind(
            wxEVT_BUTTON, [this, layer_idx, st_idx, m](wxCommandEvent&) {
              scene_.AnimatorRef().RemoveBlendMotion(layer_idx, st_idx, m);
            });
        r1->Add(del_m, 0, wxALIGN_CENTER_VERTICAL);
        ms->Add(r1, 0, wxEXPAND | wxALL, 4);

        auto* r2 = new wxBoxSizer(wxHORIZONTAL);
        if (st.blend == AnimatorState::Blend::k1D) {
          r2->Add(new wxStaticText(mbox, wxID_ANY, "Thresh"), 0,
                  wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
          auto* thr = new DragNumberCtrl(mbox, "", wxNullColour, mot.threshold,
                                         0.05, false, 2);
          thr->SetCallbacks([this] { BeginDragEdit(); },
                            [this, layer_idx, st_idx, m](double v) {
                              scene_.AnimatorRef().SetBlendMotionThreshold(
                                  layer_idx, st_idx, m, static_cast<float>(v),
                                  true);
                            },
                            [this] { EndDragEdit(); });
          r2->Add(thr, 1, wxRIGHT, 4);
        } else {
          auto* pos = new Vec2Field(mbox, mot.position, 0.05);
          pos->SetCallbacks([this] { BeginDragEdit(); },
                            [this, layer_idx, st_idx, m](glm::vec2 v) {
                              scene_.AnimatorRef().SetBlendMotionPosition(
                                  layer_idx, st_idx, m, v, true);
                            },
                            [this] { EndDragEdit(); });
          r2->Add(pos, 1, wxRIGHT, 4);
        }
        auto* ts = new DragNumberCtrl(mbox, "Spd", wxNullColour, mot.time_scale,
                                      0.05, false, 2);
        ts->SetMinSize(wxSize(68, -1));
        ts->SetCallbacks([this] { BeginDragEdit(); },
                         [this, layer_idx, st_idx, m](double v) {
                           scene_.AnimatorRef().SetBlendMotionTimeScale(
                               layer_idx, st_idx, m, static_cast<float>(v),
                               true);
                         },
                         [this] { EndDragEdit(); });
        r2->Add(ts, 0);
        ms->Add(r2, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

        mbox->SetSizer(ms);
        inspector_sizer_->Add(mbox, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                              4);
      }
    }

    // Outgoing Transitions list (reorderable because first match wins)
    auto* thdr =
        new wxStaticText(inspector_scroll_, wxID_ANY, "Outgoing Transitions");
    thdr->SetFont(HeaderFont(0));
    inspector_sizer_->Add(thdr, 0, wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 6);
    for (int t = 0; t < static_cast<int>(layer->transitions.size()); ++t) {
      const auto& tr = layer->transitions[t];
      if (tr.from != st_idx || tr.to < 0 ||
          tr.to >= static_cast<int>(layer->states.size())) {
        continue;
      }
      auto* row = new wxBoxSizer(wxHORIZONTAL);
      auto* btn =
          new wxButton(inspector_scroll_, wxID_ANY,
                       wxString::FromUTF8("-> " + layer->states[tr.to].name),
                       wxDefaultPosition, wxDefaultSize, wxBU_LEFT);
      btn->Bind(wxEVT_BUTTON, [this, t](wxCommandEvent&) {
        scene_.AnimatorRef().Select(
            {AnimatorWindow::Selection::Kind::kTransition, t});
      });
      row->Add(btn, 1, wxEXPAND | wxRIGHT, 2);

      auto* up = new wxButton(inspector_scroll_, wxID_ANY, "^",
                              wxDefaultPosition, wxSize(22, 22), wxBU_EXACTFIT);
      up->Bind(wxEVT_BUTTON, [this, layer_idx, t](wxCommandEvent&) {
        scene_.AnimatorRef().MoveTransition(layer_idx, t, -1);
      });
      auto* dn = new wxButton(inspector_scroll_, wxID_ANY, "v",
                              wxDefaultPosition, wxSize(22, 22), wxBU_EXACTFIT);
      dn->Bind(wxEVT_BUTTON, [this, layer_idx, t](wxCommandEvent&) {
        scene_.AnimatorRef().MoveTransition(layer_idx, t, 1);
      });
      auto* del =
          new wxButton(inspector_scroll_, wxID_ANY, "x", wxDefaultPosition,
                       wxSize(22, 22), wxBU_EXACTFIT);
      del->Bind(wxEVT_BUTTON, [this, layer_idx, t](wxCommandEvent&) {
        scene_.AnimatorRef().RemoveTransition(layer_idx, t);
      });
      row->Add(up, 0, wxRIGHT, 2);
      row->Add(dn, 0, wxRIGHT, 2);
      row->Add(del, 0);
      inspector_sizer_->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    }
  } else if (sel.kind == AnimatorWindow::Selection::Kind::kTransition &&
             sel.index >= 0 &&
             sel.index < static_cast<int>(layer->transitions.size())) {
    const int tr_idx = sel.index;
    const auto& tr = layer->transitions[tr_idx];
    const std::string from_name =
        tr.from < 0 ? "Any State"
                    : (tr.from < static_cast<int>(layer->states.size())
                           ? layer->states[tr.from].name
                           : "?");
    const std::string to_name =
        (tr.to >= 0 && tr.to < static_cast<int>(layer->states.size()))
            ? layer->states[tr.to].name
            : "?";

    auto* hdr = new wxStaticText(
        inspector_scroll_, wxID_ANY,
        wxString::FromUTF8("Transition: " + from_name + " -> " + to_name));
    hdr->SetFont(HeaderFont(1));
    inspector_sizer_->Add(hdr, 0, wxALL, 6);

    auto* exit_cb =
        new wxCheckBox(inspector_scroll_, wxID_ANY, "Has Exit Time");
    exit_cb->SetValue(tr.has_exit_time);
    exit_cb->Bind(wxEVT_CHECKBOX,
                  [this, layer_idx, tr_idx, exit_cb](wxCommandEvent&) {
                    scene_.AnimatorRef().SetTransitionHasExitTime(
                        layer_idx, tr_idx, exit_cb->GetValue());
                  });
    inspector_sizer_->Add(exit_cb, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);

    if (tr.has_exit_time) {
      auto* r = new wxBoxSizer(wxHORIZONTAL);
      r->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Exit Time"), 0,
             wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      auto* ctrl = new DragNumberCtrl(inspector_scroll_, "", wxNullColour,
                                      tr.exit_time, 0.02, false, 2);
      ctrl->SetCallbacks([this] { BeginDragEdit(); },
                         [this, layer_idx, tr_idx](double v) {
                           scene_.AnimatorRef().SetTransitionExitTime(
                               layer_idx, tr_idx, static_cast<float>(v), true);
                         },
                         [this] { EndDragEdit(); });
      r->Add(ctrl, 1);
      inspector_sizer_->Add(r, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
    }

    auto* fixed_cb =
        new wxCheckBox(inspector_scroll_, wxID_ANY, "Fixed Duration (seconds)");
    fixed_cb->SetValue(tr.fixed_duration);
    fixed_cb->Bind(wxEVT_CHECKBOX,
                   [this, layer_idx, tr_idx, fixed_cb](wxCommandEvent&) {
                     scene_.AnimatorRef().SetTransitionFixedDuration(
                         layer_idx, tr_idx, fixed_cb->GetValue());
                   });
    inspector_sizer_->Add(fixed_cb, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);

    auto* dur_row = new wxBoxSizer(wxHORIZONTAL);
    dur_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Duration"), 0,
                 wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    auto* dur = new DragNumberCtrl(inspector_scroll_, "", wxNullColour,
                                   tr.duration, 0.02, false, 3);
    dur->SetCallbacks([this] { BeginDragEdit(); },
                      [this, layer_idx, tr_idx](double v) {
                        scene_.AnimatorRef().SetTransitionDuration(
                            layer_idx, tr_idx, static_cast<float>(v), true);
                      },
                      [this] { EndDragEdit(); });
    dur_row->Add(dur, 1);
    inspector_sizer_->Add(dur_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                          6);

    auto* off_row = new wxBoxSizer(wxHORIZONTAL);
    off_row->Add(new wxStaticText(inspector_scroll_, wxID_ANY, "Offset"), 0,
                 wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    auto* off = new DragNumberCtrl(inspector_scroll_, "", wxNullColour,
                                   tr.offset, 0.02, false, 2);
    off->SetCallbacks([this] { BeginDragEdit(); },
                      [this, layer_idx, tr_idx](double v) {
                        scene_.AnimatorRef().SetTransitionOffset(
                            layer_idx, tr_idx, static_cast<float>(v), true);
                      },
                      [this] { EndDragEdit(); });
    off_row->Add(off, 1);
    inspector_sizer_->Add(off_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                          6);

    // Conditions
    auto* chdr = new wxBoxSizer(wxHORIZONTAL);
    auto* clbl = new wxStaticText(inspector_scroll_, wxID_ANY, "Conditions");
    clbl->SetFont(HeaderFont(0));
    chdr->Add(clbl, 1, wxALIGN_CENTER_VERTICAL);
    auto* add_c = new wxButton(inspector_scroll_, wxID_ANY, "+ Condition",
                               wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
    add_c->Enable(!anim.Controller().Parameters().empty());
    add_c->Bind(wxEVT_BUTTON, [this, layer_idx, tr_idx](wxCommandEvent&) {
      scene_.AnimatorRef().AddCondition(layer_idx, tr_idx);
    });
    chdr->Add(add_c, 0);
    inspector_sizer_->Add(chdr, 0, wxEXPAND | wxALL, 6);

    for (int c = 0; c < static_cast<int>(tr.conditions.size()); ++c) {
      const auto& cond = tr.conditions[c];
      auto* cbox = new wxPanel(inspector_scroll_, wxID_ANY, wxDefaultPosition,
                               wxDefaultSize, wxBORDER_SIMPLE);
      auto* cs = new wxBoxSizer(wxVERTICAL);

      auto* r1 = new wxBoxSizer(wxHORIZONTAL);
      r1->Add(
          make_param_picker(cbox, cond.parameter, false,
                            [this, layer_idx, tr_idx, c](const std::string& p) {
                              scene_.AnimatorRef().SetConditionParameter(
                                  layer_idx, tr_idx, c, p);
                            }),
          1, wxEXPAND | wxRIGHT, 4);
      auto* del = new wxButton(cbox, wxID_ANY, "x", wxDefaultPosition,
                               wxSize(22, 22), wxBU_EXACTFIT);
      del->Bind(wxEVT_BUTTON, [this, layer_idx, tr_idx, c](wxCommandEvent&) {
        scene_.AnimatorRef().RemoveCondition(layer_idx, tr_idx, c);
      });
      r1->Add(del, 0);
      cs->Add(r1, 0, wxEXPAND | wxALL, 4);

      auto* r2 = new wxBoxSizer(wxHORIZONTAL);
      wxArrayString modes;
      for (int m = 0; m < 6; ++m) {
        modes.Add(AnimatorWindow::ConditionModeLabel(
            static_cast<AnimatorCondition::Mode>(m)));
      }
      auto* mchoice =
          new wxChoice(cbox, wxID_ANY, wxDefaultPosition, wxDefaultSize, modes);
      mchoice->SetSelection(static_cast<int>(cond.mode));
      mchoice->Bind(wxEVT_CHOICE, [this, layer_idx, tr_idx, c,
                                   mchoice](wxCommandEvent&) {
        const int idx = mchoice->GetSelection();
        if (idx >= 0 && idx < 6) {
          scene_.AnimatorRef().SetConditionMode(
              layer_idx, tr_idx, c, static_cast<AnimatorCondition::Mode>(idx));
        }
      });
      r2->Add(mchoice, 1, wxRIGHT, 4);

      const bool needs_threshold = cond.mode != AnimatorCondition::Mode::kIf &&
                                   cond.mode != AnimatorCondition::Mode::kIfNot;
      if (needs_threshold) {
        auto* thr = new DragNumberCtrl(cbox, "", wxNullColour, cond.threshold,
                                       0.05, false, 2);
        thr->SetMinSize(wxSize(68, -1));
        thr->SetCallbacks([this] { BeginDragEdit(); },
                          [this, layer_idx, tr_idx, c](double v) {
                            scene_.AnimatorRef().SetConditionThreshold(
                                layer_idx, tr_idx, c, static_cast<float>(v),
                                true);
                          },
                          [this] { EndDragEdit(); });
        r2->Add(thr, 0);
      }
      cs->Add(r2, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

      cbox->SetSizer(cs);
      inspector_sizer_->Add(cbox, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    }

    auto* del_tr =
        new wxButton(inspector_scroll_, wxID_ANY, "Delete Transition");
    del_tr->Bind(wxEVT_BUTTON, [this, layer_idx, tr_idx](wxCommandEvent&) {
      scene_.AnimatorRef().RemoveTransition(layer_idx, tr_idx);
    });
    inspector_sizer_->Add(del_tr, 0, wxEXPAND | wxALL, 6);
  } else {
    auto* hint = new wxStaticText(
        inspector_scroll_, wxID_ANY,
        "Select a state or transition in the graph to inspect and edit it.");
    hint->Wrap(260);
    hint->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    inspector_sizer_->Add(hint, 0, wxALL, 12);
  }

  inspector_sizer_->Layout();
  inspector_scroll_->FitInside();
  inspector_scroll_->Thaw();
}

void AnimatorPanel::OnCharHook(wxKeyEvent& evt) {
  const int code = evt.GetKeyCode();
  if (code == WXK_ESCAPE && graph_ && graph_->IsMakingTransition()) {
    graph_->CancelTransition();
    return;
  }
  wxWindow* focus = wxWindow::FindFocus();
  const bool in_text = dynamic_cast<wxTextCtrl*>(focus) != nullptr;
  if (!in_text) {
    if (evt.CmdDown() && (code == 'S' || code == 's')) {
      if (scene_.AnimatorRef().Save()) {
        scene_.Assets().Forget(scene_.AnimatorRef().path());
      }
      return;
    }
    if (evt.CmdDown() && (code == 'Z' || code == 'z')) {
      if (evt.ShiftDown()) {
        scene_.AnimatorRef().Redo();
      } else {
        scene_.AnimatorRef().Undo();
      }
      return;
    }
    if (evt.CmdDown() && (code == 'Y' || code == 'y')) {
      scene_.AnimatorRef().Redo();
      return;
    }
    if (evt.CmdDown() && (code == 'D' || code == 'd')) {
      scene_.AnimatorRef().DuplicateSelected();
      return;
    }
    if (code == WXK_DELETE || code == WXK_BACK) {
      scene_.AnimatorRef().DeleteSelected();
      return;
    }
  }
  evt.Skip();
}

// ========================================================== AnimatorFrame ===

AnimatorFrame::AnimatorFrame(wxWindow* parent, EditorScene& scene,
                             std::function<void()> on_closed)
    : wxFrame(parent, wxID_ANY, "Animator", wxDefaultPosition,
              wxSize(1120, 680)),
      scene_(scene),
      on_closed_(std::move(on_closed)) {
  panel_ = new AnimatorPanel(this, scene);
  panel_->SetPoppedOut(true);
  panel_->SetOnPopout([this](bool want_pop) {
    if (!want_pop) Close();
  });
  auto* sizer = new wxBoxSizer(wxVERTICAL);
  sizer->Add(panel_, 1, wxEXPAND);
  SetSizer(sizer);

  Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& evt) {
    if (auto cb = std::move(on_closed_)) {
      on_closed_ = nullptr;
      cb();
    }
    evt.Skip();
  });
}

void AnimatorFrame::SyncFromController(float dt) {
  if (panel_) panel_->SyncFromController(dt);
  if (!panel_) return;
  const auto& anim = scene_.AnimatorRef();
  const std::string& cur_path = anim.path();
  const bool cur_dirty = anim.IsDirty();
  if (cur_path != last_path_ || cur_dirty != last_dirty_) {
    last_path_ = cur_path;
    last_dirty_ = cur_dirty;
    const std::string title =
        last_path_.empty()
            ? "Animator"
            : ("Animator - " + last_path_ + (last_dirty_ ? "*" : ""));
    SetTitle(wxString::FromUTF8(title));
  }
}

}  // namespace Mercury::EditorUI
