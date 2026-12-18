// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "console.h"
#include "overlay_canvas.h"
#include "project/project.h"
#include "templates.h"
#include "test_paths.h"
#include "ui_builder.h"

using namespace Mercury;
using namespace Mercury::UI;
namespace fs = std::filesystem;

namespace {

class RecordingOverlayCanvas : public OverlayCanvas {
 public:
  int rect_count = 0;
  int rect_filled_count = 0;
  int text_count = 0;
  std::vector<std::string> texts;

  void Clear() {
    rect_count = 0;
    rect_filled_count = 0;
    text_count = 0;
    texts.clear();
  }

  void AddLine(glm::vec2, glm::vec2, OverlayColor, float) override {}
  void AddCircle(glm::vec2, float, OverlayColor, float) override {}
  void AddCircleFilled(glm::vec2, float, OverlayColor) override {}
  void AddRect(glm::vec2, glm::vec2, OverlayColor, float, float) override {
    rect_count++;
  }
  void AddRectFilled(glm::vec2, glm::vec2, OverlayColor, float) override {
    rect_filled_count++;
  }
  void AddQuad(glm::vec2, glm::vec2, glm::vec2, glm::vec2, OverlayColor,
               float) override {}
  void AddQuadFilled(glm::vec2, glm::vec2, glm::vec2, glm::vec2,
                     OverlayColor) override {}
  void AddTriangleFilled(glm::vec2, glm::vec2, glm::vec2,
                         OverlayColor) override {}
  void AddText(glm::vec2, OverlayColor, const std::string& text) override {
    text_count++;
    texts.push_back(text);
  }
  glm::vec2 MeasureText(const std::string& text) const override {
    return {static_cast<float>(text.size()) * 7.0f, 14.0f};
  }
};

struct TempUiProject {
  fs::path dir;
  std::shared_ptr<Project> project;

  explicit TempUiProject(const char* name) {
    dir = Mercury::test::CacheDir() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::string err;
    const fs::path mproj = Templates::CreateProject(dir, name, true, &err);
    EXPECT_FALSE(mproj.empty()) << err;
    project = Project::Load(mproj, &err);
    EXPECT_NE(project, nullptr) << err;
    fs::create_directories(project->GetRoot() / "ui", ec);
    WriteText("ui/test.uxml",
              "<ui:UXML xmlns:ui=\"Mercury.UI\">\n"
              "  <Style src=\"test.uss\" />\n"
              "  <ui:VisualElement name=\"panel\" style=\"position: absolute; "
              "left: 100px; top: 80px; width: 200px; height: 120px;\">\n"
              "    <ui:Label name=\"title\" text=\"Hello\" />\n"
              "    <ui:Button name=\"ok\" text=\"OK\" />\n"
              "  </ui:VisualElement>\n"
              "  <ui:Label name=\"footer\" text=\"Footer\" />\n"
              "</ui:UXML>\n");
    WriteText("ui/test.uss",
              ".a { color: white; }\n"
              ".b { font-size: 18px; }\n");
  }

  void WriteText(const std::string& rel, const std::string& text) const {
    std::ofstream out(project->GetRoot() / rel, std::ios::binary);
    out << text;
  }
};

}  // namespace

TEST(UIBuilderTest, CursorAnchoredZoomAndBidirectionalPan) {
  TempUiProject fx("ui_builder_zoom_pan");
  ASSERT_NE(fx.project, nullptr);
  Console console;
  UIBuilder ub(console);
  ub.SetProject(fx.project);
  ASSERT_TRUE(ub.Open("res://ui/test.uxml"));

  const glm::vec2 viewport(800.0f, 600.0f);
  ub.SetZoom(1.0f);
  ub.SetPan({30.0f, -20.0f});

  const glm::vec2 cursor(220.0f, 150.0f);
  const glm::vec2 origin_before = ub.ComputeCanvasOrigin(viewport);
  const glm::vec2 doc_before = ub.ScreenToCanvas(cursor, origin_before);

  ub.OnCanvasWheel(2.0f, 0.0f, true, cursor, viewport);
  const glm::vec2 origin_after = ub.ComputeCanvasOrigin(viewport);
  const glm::vec2 doc_after = ub.ScreenToCanvas(cursor, origin_after);

  EXPECT_GT(ub.Zoom(), 1.0f);
  EXPECT_NEAR(doc_after.x, doc_before.x, 1.5f);
  EXPECT_NEAR(doc_after.y, doc_before.y, 1.5f);

  // Bidirectional scroll pan
  const glm::vec2 pan_before = ub.Pan();
  ub.OnCanvasWheel(-1.0f, 2.0f, false);
  EXPECT_NEAR(ub.Pan().y, pan_before.y - 40.0f, 1e-3f);
  EXPECT_NEAR(ub.Pan().x, pan_before.x + 80.0f, 1e-3f);

  // ScreenToCanvas / CanvasToScreen round-trip
  const glm::vec2 pt(345.0f, 210.0f);
  const glm::vec2 o = ub.ComputeCanvasOrigin(viewport);
  const glm::vec2 back = ub.CanvasToScreen(ub.ScreenToCanvas(pt, o), o);
  EXPECT_NEAR(back.x, pt.x, 1e-3f);
  EXPECT_NEAR(back.y, pt.y, 1e-3f);
}

TEST(UIBuilderTest, UndoToSavedStateClearsDirtyAndGuardsDocumentStyleEdits) {
  TempUiProject fx("ui_builder_undo_dirty");
  ASSERT_NE(fx.project, nullptr);
  Console console;
  UIBuilder ub(console);
  ub.SetProject(fx.project);
  ASSERT_TRUE(ub.Open("res://ui/test.uxml"));
  EXPECT_FALSE(ub.IsDirty());

  // Editing style with kDocument selected must be a no-op (no undo/dirty).
  ub.Select({UIBuilder::Selection::Kind::kDocument});
  ub.SetStyle(ub.SelectedNode(), ub.SelectedRule(), "width", "100px", false);
  EXPECT_FALSE(ub.IsDirty());
  EXPECT_FALSE(ub.CanUndo());

  // Edit element attribute -> dirty, undo -> clean, redo -> dirty.
  ub.Select({UIBuilder::Selection::Kind::kElement, {0, 0}});
  ASSERT_NE(ub.SelectedNode(), nullptr);
  ub.SetAttribute(*ub.SelectedNode(), "text", "Updated", "", false);
  EXPECT_TRUE(ub.IsDirty());
  EXPECT_TRUE(ub.CanUndo());

  ub.Undo();
  EXPECT_FALSE(ub.IsDirty());
  EXPECT_TRUE(ub.CanRedo());

  ub.Redo();
  EXPECT_TRUE(ub.IsDirty());
}

TEST(UIBuilderTest, HierarchyMoveNodeSiblingAndEdgeCases) {
  TempUiProject fx("ui_builder_hierarchy");
  ASSERT_NE(fx.project, nullptr);
  Console console;
  UIBuilder ub(console);
  ub.SetProject(fx.project);
  ASSERT_TRUE(ub.Open("res://ui/test.uxml"));

  // Root move and no-op moves must not mark dirty or push undo.
  ub.MoveNode({}, {0}, 0);
  ub.MoveNode({0}, {}, 0);
  ub.MoveNode({0}, {}, 1);
  EXPECT_FALSE(ub.IsDirty());
  EXPECT_FALSE(ub.CanUndo());

  // Move footer (index 1 at root) up to index 0.
  ub.MoveSibling({1}, -1);
  EXPECT_TRUE(ub.IsDirty());
  ASSERT_NE(ub.NodeAt({0}), nullptr);
  EXPECT_EQ(ub.NodeAt({0})->Name(), "footer");
  ASSERT_NE(ub.NodeAt({1}), nullptr);
  EXPECT_EQ(ub.NodeAt({1})->Name(), "panel");

  // Delete empty element path must be a safe no-op.
  ub.Select({UIBuilder::Selection::Kind::kElement, {}});
  const size_t root_count = ub.Doc()->root.children.size();
  ub.DeleteSelected();
  EXPECT_EQ(ub.Doc()->root.children.size(), root_count);

  EXPECT_TRUE(UIBuilder::IsContainerType("VisualElement"));
  EXPECT_TRUE(UIBuilder::IsContainerType("ScrollView"));
  EXPECT_FALSE(UIBuilder::IsContainerType("Label"));
  EXPECT_FALSE(UIBuilder::IsContainerType("Button"));
}

TEST(UIBuilderTest, DeleteRuleShiftsSelectionAndDuplicateSelectedHandlesRules) {
  TempUiProject fx("ui_builder_rules");
  ASSERT_NE(fx.project, nullptr);
  Console console;
  UIBuilder ub(console);
  ub.SetProject(fx.project);
  ASSERT_TRUE(ub.Open("res://ui/test.uxml"));
  ASSERT_EQ(ub.Sheets().size(), 1u);
  ASSERT_EQ(ub.Sheets()[0].sheet->rules.size(), 2u);

  // Select rule 1 (.b), delete rule 0 (.a) -> selection shifts to rule 0 (.b).
  ub.Select({UIBuilder::Selection::Kind::kSelector, {}, 0, 1});
  ub.DeleteRule(0, 0);
  EXPECT_EQ(ub.CurrentSelection().kind,
            UIBuilder::Selection::Kind::kSelector);
  EXPECT_EQ(ub.CurrentSelection().rule, 0);
  ASSERT_NE(ub.SelectedRule(), nullptr);
  EXPECT_EQ(ub.SelectedRule()->SelectorText(), ".b");

  // DuplicateSelected duplicates the selected rule.
  ub.DuplicateSelected();
  EXPECT_EQ(ub.Sheets()[0].sheet->rules.size(), 2u);
  EXPECT_EQ(ub.CurrentSelection().rule, 1);
}

TEST(UIBuilderTest, PreviewHidesOverlaysAndResizeClampsToNonNegative) {
  TempUiProject fx("ui_builder_overlay_resize");
  ASSERT_NE(fx.project, nullptr);
  Console console;
  UIBuilder ub(console);
  ub.SetProject(fx.project);
  ASSERT_TRUE(ub.Open("res://ui/test.uxml"));
  ub.SetZoom(1.0f);
  ub.SetPan({0.0f, 0.0f});
  ub.UpdatePreview(nullptr, 1.0f / 60.0f);

  const glm::vec2 viewport(1280.0f, 720.0f);
  const glm::vec2 origin = ub.ComputeCanvasOrigin(viewport);

  // Select absolute panel {0}
  ub.Select({UIBuilder::Selection::Kind::kElement, {0}});
  RecordingOverlayCanvas canvas;
  ub.RenderCanvasOverlay(canvas, origin);
  EXPECT_GT(canvas.rect_count, 0);
  EXPECT_GT(canvas.text_count, 0);

  // Preview mode hides all editor overlays and handles.
  ub.SetPreviewMode(true);
  canvas.Clear();
  ub.RenderCanvasOverlay(canvas, origin);
  EXPECT_EQ(canvas.rect_count, 0);
  EXPECT_EQ(canvas.rect_filled_count, 0);
  EXPECT_EQ(canvas.text_count, 0);
  EXPECT_EQ(ub.HitTestHandle({300.0f, 200.0f}, origin),
            UIBuilder::Handle::kNone);
  ub.SetPreviewMode(false);

  // Drag bottom-right corner far left/up -> width/height clamped to 0px, never negative.
  VisualElement* panel_el = ub.ElementFor(ub.SelectedNode());
  ASSERT_NE(panel_el, nullptr);
  const Rect b = panel_el->worldBound();
  const glm::vec2 corner = ub.CanvasToScreen({b.xMax(), b.yMax()}, origin);
  EXPECT_EQ(ub.HitTestHandle(corner, origin), UIBuilder::Handle::kCorner);
  EXPECT_EQ(ub.HitTestHandle(ub.CanvasToScreen({b.x, b.y}, origin), origin),
            UIBuilder::Handle::kTopLeft);

  ub.OnCanvasMouseDown(corner, origin, 0, false);
  ub.OnCanvasMouseDrag(corner + glm::vec2(-500.0f, -500.0f),
                       glm::vec2(-500.0f, -500.0f));
  ub.OnCanvasMouseUp();

  auto decls = ub.InlineDeclarations(*ub.SelectedNode());
  for (const auto& d : decls) {
    if (d.property == "width" || d.property == "height") {
      EXPECT_EQ(d.value, "0px");
    }
  }

  // Test double-click cycle picking through nested elements.
  ub.Undo();
  ub.UpdatePreview(nullptr, 1.0f / 60.0f);
  panel_el = ub.ElementFor(ub.SelectedNode());
  ASSERT_NE(panel_el, nullptr);
  VisualElement* title_el = ub.ElementFor(ub.NodeAt({0, 0}));
  ASSERT_NE(title_el, nullptr);
  const Rect tb = title_el->worldBound();
  const glm::vec2 center = ub.CanvasToScreen(
      {tb.x + tb.width * 0.5f, tb.y + tb.height * 0.5f}, origin);
  ub.Select({UIBuilder::Selection::Kind::kElement, {0, 0}});
  ub.OnCanvasDoubleClick(center, origin);
  EXPECT_EQ(ub.CurrentSelection().element, (std::vector<int>{0}));
}
