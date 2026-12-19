// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_HOST_UI_H
#define MERCURY_RUNTIME_HOST_HOST_UI_H

#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <vector>

#include "project/project.h"
#include "ui/draw_data.h"
#include "ui/panel.h"
#include "ui/resources.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"

namespace Mercury::runtime_host {

struct UiLayoutRect {
  uint64_t element_id = 0;
  std::string name;
  std::string type;
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
  uint32_t depth = 0;
};

// Hosts Mercury's UI Toolkit + Yoga layout engine for live UI Builder preview.
class HostUi {
 public:
  HostUi();
  ~HostUi();

  void SetProject(std::shared_ptr<Project> project);

  // Loads cooked FlatBuffers VisualTreeAsset ("MUIX") + StyleSheets ("MUSS"),
  // runs CSS cascade + Yoga layout at (canvas_w, canvas_h), and returns layout
  // rects for every cloned element in pre-order.
  bool LoadCookedUi(std::span<const uint8_t> uxml_fb,
                    const std::vector<std::vector<uint8_t>>& uss_fbs,
                    uint32_t canvas_w, uint32_t canvas_h,
                    const std::string& theme, const glm::vec4& background,
                    std::vector<UiLayoutRect>& out_rects,
                    std::string& out_error);

  // Hot-reloads a single cooked stylesheet or UXML into the active UI preview.
  bool ReloadStyleSheet(const std::string& res_path,
                        std::shared_ptr<UI::StyleSheet> sheet);
  bool ReloadUxml(const std::string& res_path,
                  std::shared_ptr<UI::VisualTreeAsset> tree);

  // Forwards interactive Preview Mode pointer/key events into UI::Panel.
  bool DispatchPointer(const std::string& kind, float x, float y, int button,
                       float wheel_x, float wheel_y, int mods,
                       std::string& out_error);
  bool DispatchKey(int key, int mods, bool pressed, uint32_t character,
                   std::string& out_error);

  bool HasDocument() const { return panel_ != nullptr && doc_ != nullptr; }
  const UI::UIDrawData* DrawData() const {
    return panel_ ? &panel_->drawData() : nullptr;
  }
  glm::ivec2 CanvasSize() const { return canvas_size_; }
  glm::vec4 Background() const { return background_; }

  std::vector<UiLayoutRect> CollectLayoutRects() const;
  static nlohmann::json LayoutRectsToJson(
      const std::vector<UiLayoutRect>& rects);

  std::string HoveredElementName() const;
  std::string FocusedElementName() const;

  // Deterministic CPU software fallback renderer for headless CI without GPU.
  void RenderSoftwareRgba(uint32_t width, uint32_t height,
                          std::vector<uint8_t>& out_rgba) const;

 private:
  void RebuildPanel();

  std::shared_ptr<Project> project_;
  std::unique_ptr<UI::UIResources> resources_;
  std::unique_ptr<UI::Panel> panel_;
  std::shared_ptr<UI::VisualTreeAsset> doc_;
  std::vector<std::shared_ptr<UI::StyleSheet>> sheets_;
  UI::VisualElement* preview_root_ = nullptr;

  glm::ivec2 canvas_size_{1280, 720};
  std::string theme_;
  glm::vec4 background_{0.12f, 0.12f, 0.14f, 1.0f};
  glm::vec2 last_pointer_{-1.0f, -1.0f};
  bool pointer_inside_ = false;
};

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_HOST_UI_H
