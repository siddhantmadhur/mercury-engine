// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "flamegraph_panel.h"

#include <wx/dcbuffer.h>
#include <wx/filedlg.h>
#include <wx/graphics.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/statline.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "os/filesystem.h"

namespace Mercury::EditorUI {

namespace {

wxColour CategoryColor(const std::string& category, const std::string& name) {
  // Deterministic subtle hue variation by span name hash inside each category.
  size_t h = std::hash<std::string>{}(name);
  const int delta = static_cast<int>(h % 28) - 14;
  auto clamp_c = [](int v) -> unsigned char {
    return static_cast<unsigned char>(std::clamp(v, 25, 240));
  };
  if (category == "render") {
    return wxColour(clamp_c(215 + delta), clamp_c(95 + delta / 2),
                    clamp_c(70 + delta / 2));
  }
  if (category == "physics") {
    return wxColour(clamp_c(70 + delta / 2), clamp_c(165 + delta),
                    clamp_c(115 + delta / 2));
  }
  if (category == "script") {
    return wxColour(clamp_c(195 + delta), clamp_c(150 + delta / 2),
                    clamp_c(60 + delta / 2));
  }
  if (category == "ui") {
    return wxColour(clamp_c(85 + delta / 2), clamp_c(135 + delta),
                    clamp_c(215 + delta / 2));
  }
  if (category == "editor") {
    return wxColour(clamp_c(150 + delta / 2), clamp_c(105 + delta),
                    clamp_c(205 + delta / 2));
  }
  if (category == "rpc") {
    return wxColour(clamp_c(65 + delta / 2), clamp_c(175 + delta),
                    clamp_c(190 + delta / 2));
  }
  return wxColour(clamp_c(140 + delta), clamp_c(145 + delta / 2),
                  clamp_c(155 + delta / 2));
}

}  // namespace

class FlamegraphCanvas : public wxPanel {
 public:
  FlamegraphCanvas(wxWindow* parent,
                   std::function<void(const std::string&)> on_hover)
      : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                wxFULL_REPAINT_ON_RESIZE | wxBORDER_SIMPLE),
        on_hover_(std::move(on_hover)) {
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetMinSize(wxSize(300, 140));
    Bind(wxEVT_PAINT, &FlamegraphCanvas::OnPaint, this);
    Bind(wxEVT_MOTION, &FlamegraphCanvas::OnMouseMove, this);
    Bind(wxEVT_LEFT_DOWN, &FlamegraphCanvas::OnLeftDown, this);
    Bind(wxEVT_LEFT_DCLICK, &FlamegraphCanvas::OnLeftDClick, this);
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) {
      hovered_span_ = -1;
      hovered_frame_bar_ = -1;
      if (on_hover_) on_hover_("");
      Refresh(false);
    });
  }

  void SetSnapshot(std::vector<Profiler::FrameRecord> history) {
    history_ = std::move(history);
    if (!pinned_frame_index_.has_value() && !history_.empty()) {
      selected_frame_ = history_.back();
      has_selected_ = true;
    } else if (pinned_frame_index_.has_value()) {
      for (const auto& f : history_) {
        if (f.frame_index == *pinned_frame_index_) {
          selected_frame_ = f;
          has_selected_ = true;
          break;
        }
      }
    }
    Refresh(false);
  }

  void SelectSlowest() {
    if (history_.empty()) return;
    const Profiler::FrameRecord* best = &history_.front();
    for (const auto& f : history_) {
      if (f.total_ms > best->total_ms) best = &f;
    }
    pinned_frame_index_ = best->frame_index;
    selected_frame_ = *best;
    has_selected_ = true;
    ResetZoom();
  }

  void ResetZoom() {
    zoom_start_us_ = 0.0;
    zoom_end_us_ = -1.0;
    Refresh(false);
  }

  void Clear() {
    history_.clear();
    has_selected_ = false;
    pinned_frame_index_.reset();
    hovered_span_ = -1;
    hovered_frame_bar_ = -1;
    ResetZoom();
  }

  const std::vector<Profiler::FrameRecord>& History() const { return history_; }
  const Profiler::FrameRecord* SelectedFrame() const {
    return has_selected_ ? &selected_frame_ : nullptr;
  }

 private:
  static constexpr int kTimelineHeight = 52;
  static constexpr int kPadding = 6;
  static constexpr int kRowHeight = 20;
  static constexpr int kRowGap = 2;

  struct DrawnRect {
    wxRect rect;
    int span_idx = -1;
  };

  double EffectiveZoomStart() const { return std::max(0.0, zoom_start_us_); }
  double EffectiveZoomEnd() const {
    const double frame_us =
        has_selected_ ? std::max(selected_frame_.total_ms * 1000.0, 10.0)
                      : 16666.0;
    if (zoom_end_us_ > zoom_start_us_ + 1.0) return zoom_end_us_;
    return frame_us;
  }

  void OnPaint(wxPaintEvent&) {
    wxAutoBufferedPaintDC dc(this);
    const wxSize sz = GetClientSize();
    dc.SetBrush(wxBrush(wxColour(26, 28, 34)));
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(0, 0, sz.x, sz.y);

    drawn_spans_.clear();
    frame_bars_.clear();
    if (sz.x < 40 || sz.y < 60) return;

    // --- 1. Rolling Frame Timeline Bar Chart ---
    const wxRect timeline_rect(kPadding, kPadding, sz.x - 2 * kPadding,
                               kTimelineHeight);
    dc.SetBrush(wxBrush(wxColour(18, 20, 25)));
    dc.SetPen(wxPen(wxColour(55, 60, 72)));
    dc.DrawRectangle(timeline_rect);

    double max_ms = 20.0;
    for (const auto& f : history_) max_ms = std::max(max_ms, f.total_ms);
    max_ms = std::min(max_ms * 1.15, 250.0);

    // 16.6ms (60fps) and 33.3ms (30fps) reference lines.
    auto draw_budget = [&](double ms, const wxColour& col) {
      if (ms > max_ms) return;
      const int y =
          timeline_rect.GetBottom() -
          static_cast<int>((ms / max_ms) * (timeline_rect.height - 4));
      dc.SetPen(wxPen(col, 1, wxPENSTYLE_DOT));
      dc.DrawLine(timeline_rect.GetLeft() + 1, y, timeline_rect.GetRight() - 1,
                  y);
    };
    draw_budget(16.67, wxColour(80, 160, 90));
    draw_budget(33.33, wxColour(200, 140, 60));

    if (!history_.empty()) {
      const int n = static_cast<int>(history_.size());
      const double bar_w = std::max(
          2.0, static_cast<double>(timeline_rect.width - 2) / std::max(n, 60));
      const int start_x =
          timeline_rect.GetRight() - 1 - static_cast<int>(std::ceil(n * bar_w));
      for (int i = 0; i < n; ++i) {
        const auto& f = history_[i];
        const int x0 = start_x + static_cast<int>(std::floor(i * bar_w));
        const int w = std::max(1, static_cast<int>(std::ceil(bar_w)) - 1);
        const double frac = std::clamp(f.total_ms / max_ms, 0.0, 1.0);
        const int h =
            std::max(2, static_cast<int>(frac * (timeline_rect.height - 4)));
        const int y0 = timeline_rect.GetBottom() - h;
        wxColour bar_col(72, 175, 105);
        if (f.total_ms > 33.33)
          bar_col = wxColour(215, 75, 70);
        else if (f.total_ms > 16.67)
          bar_col = wxColour(225, 165, 55);
        if (has_selected_ && f.frame_index == selected_frame_.frame_index) {
          bar_col = wxColour(110, 180, 255);
        }
        dc.SetBrush(wxBrush(bar_col));
        dc.SetPen(*wxTRANSPARENT_PEN);
        const wxRect r(x0, y0, w, h);
        dc.DrawRectangle(r);
        frame_bars_.push_back({wxRect(x0, timeline_rect.y, std::max(w + 1, 2),
                                      timeline_rect.height),
                               i});
      }
    }

    // --- 2. Hierarchical Flamegraph Area ---
    const int fg_top = timeline_rect.GetBottom() + 8;
    const wxRect fg_rect(kPadding, fg_top, sz.x - 2 * kPadding,
                         std::max(1, sz.y - fg_top - kPadding));
    dc.SetBrush(wxBrush(wxColour(20, 22, 28)));
    dc.SetPen(wxPen(wxColour(55, 60, 72)));
    dc.DrawRectangle(fg_rect);

    if (!has_selected_ || selected_frame_.spans.empty()) {
      dc.SetTextForeground(wxColour(150, 155, 165));
      dc.DrawText("No spans recorded yet (waiting for frames...)",
                  fg_rect.x + 10, fg_rect.y + 10);
      return;
    }

    const double z0 = EffectiveZoomStart();
    const double z1 = EffectiveZoomEnd();
    const double zspan = std::max(1.0, z1 - z0);

    wxFont font = GetFont();
    font.SetPointSize(std::max(8, font.GetPointSize() - 1));
    dc.SetFont(font);
    dc.SetClippingRegion(fg_rect);

    for (size_t i = 0; i < selected_frame_.spans.size(); ++i) {
      const auto& sp = selected_frame_.spans[i];
      const double s0 = sp.start_us;
      const double s1 = sp.start_us + std::max(sp.duration_us, 0.5);
      if (s1 < z0 || s0 > z1) continue;

      const double nx0 = std::clamp((s0 - z0) / zspan, 0.0, 1.0);
      const double nx1 = std::clamp((s1 - z0) / zspan, 0.0, 1.0);
      const int x0 =
          fg_rect.x + 2 + static_cast<int>(nx0 * (fg_rect.width - 4));
      const int x1 =
          fg_rect.x + 2 + static_cast<int>(nx1 * (fg_rect.width - 4));
      const int w = std::max(2, x1 - x0);
      const int y0 = fg_rect.y + 4 + sp.depth * (kRowHeight + kRowGap);
      if (y0 > fg_rect.GetBottom()) continue;

      wxColour fill = CategoryColor(sp.category, sp.name);
      if (static_cast<int>(i) == hovered_span_) {
        fill = fill.ChangeLightness(125);
      }
      dc.SetBrush(wxBrush(fill));
      dc.SetPen(wxPen(static_cast<int>(i) == hovered_span_
                          ? wxColour(255, 255, 255)
                          : wxColour(25, 27, 32)));
      const wxRect r(x0, y0, w, kRowHeight);
      dc.DrawRectangle(r);
      drawn_spans_.push_back({r, static_cast<int>(i)});

      if (w > 28) {
        const std::string label =
            std::format("{} ({:.2f} ms)", sp.name, sp.duration_us / 1000.0);
        dc.SetTextForeground(wxColour(245, 247, 250));
        wxDCClipper clip(dc, r.Deflate(3, 1));
        dc.DrawText(wxString::FromUTF8(label), r.x + 4, r.y + 2);
      }
    }
    dc.DestroyClippingRegion();
  }

  void OnMouseMove(wxMouseEvent& evt) {
    const wxPoint pt = evt.GetPosition();
    int hit_span = -1;
    for (const auto& d : drawn_spans_) {
      if (d.rect.Contains(pt)) {
        hit_span = d.span_idx;
        break;
      }
    }
    int hit_bar = -1;
    if (hit_span < 0) {
      for (const auto& b : frame_bars_) {
        if (b.rect.Contains(pt)) {
          hit_bar = b.span_idx;
          break;
        }
      }
    }
    if (hit_span != hovered_span_ || hit_bar != hovered_frame_bar_) {
      hovered_span_ = hit_span;
      hovered_frame_bar_ = hit_bar;
      if (on_hover_) {
        if (hit_span >= 0 &&
            hit_span < static_cast<int>(selected_frame_.spans.size())) {
          const auto& sp = selected_frame_.spans[hit_span];
          double child_us = 0.0;
          for (const auto& other : selected_frame_.spans) {
            if (other.parent == hit_span) child_us += other.duration_us;
          }
          const double self_us = std::max(0.0, sp.duration_us - child_us);
          const double pct =
              selected_frame_.total_ms > 1e-6
                  ? (sp.duration_us / (selected_frame_.total_ms * 1000.0)) *
                        100.0
                  : 0.0;
          on_hover_(std::format(
              "{} [{}]  total: {:.3f} ms ({:.1f}%)  self: {:.3f} ms  start: "
              "+{:.2f} ms   (click to zoom, double-click to reset)",
              sp.name, sp.category, sp.duration_us / 1000.0, pct,
              self_us / 1000.0, sp.start_us / 1000.0));
        } else if (hit_bar >= 0 &&
                   hit_bar < static_cast<int>(history_.size())) {
          const auto& f = history_[hit_bar];
          on_hover_(std::format(
              "Frame #{}  {:.3f} ms ({:.1f} fps)  {} spans   (click to pin)",
              f.frame_index, f.total_ms, 1000.0 / std::max(f.total_ms, 1e-6),
              f.spans.size()));
        } else {
          on_hover_("");
        }
      }
      Refresh(false);
    }
  }

  void OnLeftDown(wxMouseEvent& evt) {
    const wxPoint pt = evt.GetPosition();
    for (const auto& b : frame_bars_) {
      if (b.rect.Contains(pt) && b.span_idx >= 0 &&
          b.span_idx < static_cast<int>(history_.size())) {
        const auto& f = history_[b.span_idx];
        pinned_frame_index_ = f.frame_index;
        selected_frame_ = f;
        has_selected_ = true;
        ResetZoom();
        return;
      }
    }
    for (const auto& d : drawn_spans_) {
      if (d.rect.Contains(pt) && d.span_idx >= 0 &&
          d.span_idx < static_cast<int>(selected_frame_.spans.size())) {
        const auto& sp = selected_frame_.spans[d.span_idx];
        zoom_start_us_ = sp.start_us;
        zoom_end_us_ = sp.start_us + std::max(sp.duration_us, 5.0);
        Refresh(false);
        return;
      }
    }
  }

  void OnLeftDClick(wxMouseEvent&) {
    pinned_frame_index_.reset();
    ResetZoom();
  }

  std::function<void(const std::string&)> on_hover_;
  std::vector<Profiler::FrameRecord> history_;
  Profiler::FrameRecord selected_frame_;
  bool has_selected_ = false;
  std::optional<uint64_t> pinned_frame_index_;
  double zoom_start_us_ = 0.0;
  double zoom_end_us_ = -1.0;
  int hovered_span_ = -1;
  int hovered_frame_bar_ = -1;
  std::vector<DrawnRect> drawn_spans_;
  std::vector<DrawnRect> frame_bars_;
};

FlamegraphPanel::FlamegraphPanel(wxWindow* parent, EditorScene& scene)
    : wxPanel(parent, wxID_ANY), scene_(scene) {
  auto* root = new wxBoxSizer(wxVERTICAL);

  auto* bar = new wxBoxSizer(wxHORIZONTAL);
  pause_btn_ = new wxButton(this, wxID_ANY, "Pause");
  pause_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnTogglePause(); });
  slowest_btn_ = new wxButton(this, wxID_ANY, "Slowest Frame");
  slowest_btn_->Bind(wxEVT_BUTTON,
                     [this](wxCommandEvent&) { OnSelectSlowest(); });
  reset_zoom_btn_ = new wxButton(this, wxID_ANY, "Reset Zoom");
  reset_zoom_btn_->Bind(wxEVT_BUTTON,
                        [this](wxCommandEvent&) { OnResetZoom(); });
  clear_btn_ = new wxButton(this, wxID_ANY, "Clear");
  clear_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnClear(); });
  export_btn_ = new wxButton(this, wxID_ANY, "Export JSON...");
  export_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnExportJson(); });
  stats_lbl_ = new wxStaticText(this, wxID_ANY, "Waiting for frames...");

  bar->Add(pause_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  bar->Add(slowest_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  bar->Add(reset_zoom_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  bar->Add(clear_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
  bar->Add(export_btn_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);
  bar->Add(stats_lbl_, 1, wxALIGN_CENTER_VERTICAL);

  hover_lbl_ = new wxStaticText(
      this, wxID_ANY,
      "Hover any span for self/total timing. Click a frame bar to pin, click a "
      "span to zoom, double-click to follow latest.");

  canvas_ = new FlamegraphCanvas(this, [this](const std::string& text) {
    if (text.empty()) {
      hover_lbl_->SetLabel(
          "Hover any span for self/total timing. Click a frame bar to pin, "
          "click a span to zoom, double-click to follow latest.");
    } else {
      hover_lbl_->SetLabel(wxString::FromUTF8(text));
    }
  });

  root->Add(bar, 0, wxEXPAND | wxALL, 4);
  root->Add(canvas_, 1, wxEXPAND | wxLEFT | wxRIGHT, 4);
  root->Add(hover_lbl_, 0, wxEXPAND | wxALL, 4);
  SetSizer(root);
}

void FlamegraphPanel::SyncFromController() {
  if (paused_local_) return;
  const uint64_t latest = Profiler::Frame();
  if (latest == last_rendered_frame_) return;
  last_rendered_frame_ = latest;
  canvas_->SetSnapshot(Profiler::GetHistory());
  UpdateSummaryLabel();
}

void FlamegraphPanel::UpdateSummaryLabel() {
  const auto& hist = canvas_->History();
  if (hist.empty()) {
    stats_lbl_->SetLabel("No frames recorded");
    return;
  }
  double sum = 0.0;
  double mx = 0.0;
  for (const auto& f : hist) {
    sum += f.total_ms;
    mx = std::max(mx, f.total_ms);
  }
  const double avg = sum / static_cast<double>(hist.size());
  const double fps = 1000.0 / std::max(avg, 1e-6);
  std::string extra;
  if (RenderHost* host = scene_.GetRenderHost()) {
    const auto rs = host->GetRenderStats();
    extra =
        std::format("  |  draws: {}  proxies: {}", rs.draw_calls, rs.proxies);
  }
  stats_lbl_->SetLabel(wxString::FromUTF8(
      std::format("frames: {}  avg: {:.2f} ms ({:.0f} fps)  max: {:.2f} ms{}",
                  hist.size(), avg, fps, mx, extra)));
}

void FlamegraphPanel::OnTogglePause() {
  paused_local_ = !paused_local_;
  Profiler::SetRecording(!paused_local_);
  pause_btn_->SetLabel(paused_local_ ? "Resume" : "Pause");
}

void FlamegraphPanel::OnSelectSlowest() {
  if (!paused_local_) OnTogglePause();
  canvas_->SelectSlowest();
}

void FlamegraphPanel::OnResetZoom() { canvas_->ResetZoom(); }

void FlamegraphPanel::OnClear() {
  Profiler::ClearHistory();
  canvas_->Clear();
  UpdateSummaryLabel();
}

void FlamegraphPanel::OnExportJson() {
  wxFileDialog dlg(this, "Export Flamegraph JSON", "",
                   "mercury_flamegraph.json", "JSON files (*.json)|*.json",
                   wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
  if (dlg.ShowModal() != wxID_OK) return;

  nlohmann::json out = nlohmann::json::array();
  for (const auto& f : canvas_->History()) {
    nlohmann::json spans = nlohmann::json::array();
    for (const auto& sp : f.spans) {
      spans.push_back({{"name", sp.name},
                       {"category", sp.category},
                       {"start_us", sp.start_us},
                       {"duration_us", sp.duration_us},
                       {"depth", sp.depth},
                       {"parent", sp.parent}});
    }
    out.push_back({{"frame_index", f.frame_index},
                   {"total_ms", f.total_ms},
                   {"counters", f.counters},
                   {"spans", std::move(spans)}});
  }
  if (!os::WriteFileAtomic(dlg.GetPath().ToStdString(), out.dump(2))) {
    wxMessageBox("Failed to write flamegraph JSON to:\n" + dlg.GetPath(),
                 "Export Failed", wxOK | wxICON_ERROR, this);
  }
}

}  // namespace Mercury::EditorUI
