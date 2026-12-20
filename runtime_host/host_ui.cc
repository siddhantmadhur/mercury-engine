// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "host_ui.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>

#include "ui/controls.h"
#include "ui/input.h"
#include "ui_generated.h"
#include "ui_stylesheet_generated.h"

namespace Mercury::runtime_host {

namespace {

void ClearUxmlSources(UI::VisualElement* root) {
  if (!root) return;
  std::function<void(UI::VisualElement*)> walk = [&](UI::VisualElement* el) {
    el->uxmlSource = nullptr;
    for (const auto& child : el->hierarchyChildren()) {
      walk(child.get());
    }
  };
  walk(root);
}

uint8_t FloatToByte(float v) {
  return static_cast<uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

void BlendPixel(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (a == 0) return;
  if (a == 255) {
    dst[0] = r;
    dst[1] = g;
    dst[2] = b;
    dst[3] = 255;
    return;
  }
  const uint32_t alpha = a;
  const uint32_t inv = 255u - alpha;
  dst[0] = static_cast<uint8_t>((r * alpha + dst[0] * inv) / 255u);
  dst[1] = static_cast<uint8_t>((g * alpha + dst[1] * inv) / 255u);
  dst[2] = static_cast<uint8_t>((b * alpha + dst[2] * inv) / 255u);
  dst[3] = 255;
}

}  // namespace

HostUi::HostUi() {
  resources_ = std::make_unique<UI::UIResources>();
  resources_->on_error = [](const std::string&) {};
}

HostUi::~HostUi() {
  ClearUxmlSources(preview_root_);
  panel_.reset();
  doc_.reset();
  sheets_.clear();
}

void HostUi::SetProject(std::shared_ptr<Project> project) {
  project_ = std::move(project);
  if (!resources_) {
    resources_ = std::make_unique<UI::UIResources>();
    resources_->on_error = [](const std::string&) {};
  }
  resources_->SetResolver([project = project_](std::string_view path) {
    return project ? project->Resolve(path)
                   : std::filesystem::path(std::string(path));
  });
}

bool HostUi::LoadCookedUi(std::span<const uint8_t> uxml_fb,
                          const std::vector<std::vector<uint8_t>>& uss_fbs,
                          uint32_t canvas_w, uint32_t canvas_h,
                          const std::string& theme, const glm::vec4& background,
                          std::vector<UiLayoutRect>& out_rects,
                          std::string& out_error) {
  out_rects.clear();
  if (uxml_fb.empty()) {
    out_error = "uxml_fb is empty";
    return false;
  }

  flatbuffers::Verifier uxml_verifier(uxml_fb.data(), uxml_fb.size());
  if (!Mercury::Fbs::VerifyCookedVisualTreeBuffer(uxml_verifier)) {
    out_error = "FlatBuffers verification failed for CookedVisualTree (MUIX)";
    return false;
  }

  auto loaded_doc = UI::VisualTreeAsset::LoadCooked(uxml_fb, &out_error);
  if (!loaded_doc) {
    if (out_error.empty()) out_error = "VisualTreeAsset::LoadCooked failed";
    return false;
  }

  std::vector<std::shared_ptr<UI::StyleSheet>> loaded_sheets;
  loaded_sheets.reserve(uss_fbs.size());
  for (size_t i = 0; i < uss_fbs.size(); ++i) {
    const auto& bytes = uss_fbs[i];
    if (bytes.empty()) continue;
    flatbuffers::Verifier uss_verifier(bytes.data(), bytes.size());
    if (!Mercury::Fbs::VerifyCookedStyleSheetBuffer(uss_verifier)) {
      out_error = "FlatBuffers verification failed for CookedStyleSheet[" +
                  std::to_string(i) + "] (MUSS)";
      return false;
    }
    std::string sheet_err;
    auto sheet = UI::StyleSheet::LoadCooked(bytes, &sheet_err);
    if (!sheet) {
      out_error = "StyleSheet::LoadCooked[" + std::to_string(i) +
                  "] failed: " + sheet_err;
      return false;
    }
    loaded_sheets.push_back(std::move(sheet));
  }

  ClearUxmlSources(preview_root_);
  preview_root_ = nullptr;
  doc_ = std::move(loaded_doc);
  sheets_ = std::move(loaded_sheets);
  canvas_size_ = glm::ivec2(std::clamp(static_cast<int>(canvas_w), 1, 8192),
                            std::clamp(static_cast<int>(canvas_h), 1, 8192));
  theme_ = theme;
  background_ = background;

  RebuildPanel();
  out_rects = CollectLayoutRects();
  return true;
}

void HostUi::RebuildPanel() {
  if (!doc_) return;
  if (!resources_) {
    resources_ = std::make_unique<UI::UIResources>();
    resources_->on_error = [](const std::string&) {};
  }
  resources_->ClearOverrides();
  resources_->Reload();
  for (const auto& sheet : sheets_) {
    if (sheet && !sheet->path.empty()) {
      resources_->Override(sheet->path, sheet);
    }
  }

  panel_ = std::make_unique<UI::Panel>(resources_.get());
  UI::PanelSettings settings;
  settings.scale = 1.0f;
  settings.theme_style_sheet = theme_;
  panel_->SetSettings(settings);

  auto root = std::make_unique<UI::TemplateContainer>();
  root->AddToClassList("unity-ui-document__root");
  root->SetPickingMode(UI::PickingMode::kIgnore);
  root->SetPseudoState(UI::kPseudoRoot, true);
  auto& s = root->style();
  s.position = UI::Position::kAbsolute;
  s.left = s.top = s.right = s.bottom = UI::Length::Px(0.0f);

  doc_->CloneTree(root.get(), *resources_);

  // Ensure any cooked stylesheets passed explicitly alongside the UXML apply
  // even if the UXML did not have a matching <Style src="..."> tag.
  for (const auto& sheet : sheets_) {
    if (!sheet) continue;
    bool already_attached = false;
    for (const auto& existing : root->styleSheets()) {
      if (existing.get() == sheet.get() ||
          (!sheet->path.empty() && existing && existing->path == sheet->path)) {
        already_attached = true;
        break;
      }
    }
    if (!already_attached) {
      root->AddStyleSheet(sheet);
    }
  }

  preview_root_ = panel_->visualTree()->Add(std::move(root));
  panel_->RestyleAll();
  panel_->Update(0.0, glm::vec2(static_cast<float>(canvas_size_.x),
                                static_cast<float>(canvas_size_.y)));
}

bool HostUi::ReloadStyleSheet(const std::string& res_path,
                              std::shared_ptr<UI::StyleSheet> sheet) {
  if (!sheet) return false;
  if (resources_) {
    resources_->UpdateStyleSheet(res_path, sheet);
  }
  bool replaced = false;
  for (auto& existing : sheets_) {
    if (existing && existing->path == res_path) {
      existing = sheet;
      replaced = true;
    }
  }
  if (!replaced && doc_) {
    sheets_.push_back(sheet);
  }
  if (doc_) {
    RebuildPanel();
  }
  return true;
}

bool HostUi::ReloadUxml(const std::string& res_path,
                        std::shared_ptr<UI::VisualTreeAsset> tree) {
  if (!tree) return false;
  if (resources_) {
    resources_->UpdateUxml(res_path, tree);
  }
  if (doc_ && doc_->path == res_path) {
    ClearUxmlSources(preview_root_);
    preview_root_ = nullptr;
    doc_ = std::move(tree);
    RebuildPanel();
  }
  return true;
}

bool HostUi::DispatchPointer(const std::string& kind, float x, float y,
                             int button, float wheel_x, float wheel_y, int mods,
                             std::string& out_error) {
  if (!panel_) {
    out_error = "no UI document loaded (call LoadCookedUi first)";
    return false;
  }

  UI::UIInputFrame frame;
  frame.pointer = glm::vec2(x, y);
  frame.pointer_inside = (kind != "leave");
  frame.mouse_available = true;
  frame.keyboard_available = true;

  last_pointer_ = frame.pointer;
  pointer_inside_ = frame.pointer_inside;

  if (kind == "down") {
    UI::UIInputEvent ev;
    ev.type = UI::UIInputEvent::Type::kPointerDown;
    ev.button = button;
    ev.modifiers = mods;
    frame.events.push_back(ev);
  } else if (kind == "up") {
    UI::UIInputEvent ev;
    ev.type = UI::UIInputEvent::Type::kPointerUp;
    ev.button = button;
    ev.modifiers = mods;
    frame.events.push_back(ev);
  } else if (kind == "wheel") {
    UI::UIInputEvent ev;
    ev.type = UI::UIInputEvent::Type::kWheel;
    ev.wheel = glm::vec2(wheel_x, wheel_y);
    ev.modifiers = mods;
    frame.events.push_back(ev);
  } else if (kind != "move" && kind != "leave") {
    out_error = "unknown pointer event kind: " + kind;
    return false;
  }

  panel_->DispatchInput(frame);
  panel_->Update(1.0 / 60.0, glm::vec2(static_cast<float>(canvas_size_.x),
                                       static_cast<float>(canvas_size_.y)));
  return true;
}

bool HostUi::DispatchKey(int key, int mods, bool pressed, uint32_t character,
                         std::string& out_error) {
  if (!panel_) {
    out_error = "no UI document loaded (call LoadCookedUi first)";
    return false;
  }

  UI::UIInputFrame frame;
  frame.pointer = last_pointer_;
  frame.pointer_inside = pointer_inside_;
  frame.mouse_available = true;
  frame.keyboard_available = true;

  UI::UIInputEvent key_ev;
  key_ev.type = pressed ? UI::UIInputEvent::Type::kKeyDown
                        : UI::UIInputEvent::Type::kKeyUp;
  key_ev.key = static_cast<UI::KeyCode>(key);
  key_ev.modifiers = mods;
  frame.events.push_back(key_ev);

  if (pressed && character != 0) {
    UI::UIInputEvent char_ev;
    char_ev.type = UI::UIInputEvent::Type::kChar;
    char_ev.character = static_cast<char32_t>(character);
    char_ev.modifiers = mods;
    frame.events.push_back(char_ev);
  }

  panel_->DispatchInput(frame);
  panel_->Update(1.0 / 60.0, glm::vec2(static_cast<float>(canvas_size_.x),
                                       static_cast<float>(canvas_size_.y)));
  return true;
}

std::vector<UiLayoutRect> HostUi::CollectLayoutRects() const {
  std::vector<UiLayoutRect> rects;
  if (!preview_root_) return rects;

  uint64_t next_id = 1;
  std::function<void(const UI::VisualElement*, uint32_t)> walk =
      [&](const UI::VisualElement* el, uint32_t depth) {
        if (!el) return;
        const UI::Rect wb = el->worldBound();
        UiLayoutRect r;
        r.element_id = next_id++;
        r.name = el->name();
        r.type = el->typeName() ? el->typeName() : "VisualElement";
        r.x = wb.x;
        r.y = wb.y;
        r.width = wb.width;
        r.height = wb.height;
        r.depth = depth;
        rects.push_back(std::move(r));
        for (const auto& child : el->hierarchyChildren()) {
          walk(child.get(), depth + 1);
        }
      };

  for (const auto& top : preview_root_->hierarchyChildren()) {
    walk(top.get(), 0);
  }
  return rects;
}

nlohmann::json HostUi::LayoutRectsToJson(
    const std::vector<UiLayoutRect>& rects) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& r : rects) {
    arr.push_back(nlohmann::json{
        {"element_id", r.element_id},
        {"name", r.name},
        {"type", r.type},
        {"x", r.x},
        {"y", r.y},
        {"width", r.width},
        {"height", r.height},
        {"depth", r.depth},
    });
  }
  return arr;
}

std::string HostUi::HoveredElementName() const {
  if (!panel_ || !panel_->hoveredElement()) return {};
  return panel_->hoveredElement()->name();
}

std::string HostUi::FocusedElementName() const {
  if (!panel_ || !panel_->focusedElement()) return {};
  return panel_->focusedElement()->name();
}

void HostUi::RenderSoftwareRgba(uint32_t width, uint32_t height,
                                std::vector<uint8_t>& out_rgba) const {
  out_rgba.assign(static_cast<size_t>(width) * height * 4u, 0);
  const uint8_t bg_r = FloatToByte(background_.r);
  const uint8_t bg_g = FloatToByte(background_.g);
  const uint8_t bg_b = FloatToByte(background_.b);
  const uint8_t bg_a = FloatToByte(background_.a);
  for (size_t i = 0; i < out_rgba.size(); i += 4) {
    out_rgba[i + 0] = bg_r;
    out_rgba[i + 1] = bg_g;
    out_rgba[i + 2] = bg_b;
    out_rgba[i + 3] = bg_a;
  }

  if (!preview_root_ || canvas_size_.x <= 0 || canvas_size_.y <= 0) return;

  const float sx =
      static_cast<float>(width) / static_cast<float>(canvas_size_.x);
  const float sy =
      static_cast<float>(height) / static_cast<float>(canvas_size_.y);

  std::function<void(const UI::VisualElement*)> draw_el =
      [&](const UI::VisualElement* el) {
        if (!el || !el->visible()) return;
        const auto& st = el->resolvedStyle();
        const UI::Rect wb = el->worldBound();
        const int x0 = std::clamp(static_cast<int>(std::floor(wb.x * sx)), 0,
                                  static_cast<int>(width));
        const int y0 = std::clamp(static_cast<int>(std::floor(wb.y * sy)), 0,
                                  static_cast<int>(height));
        const int x1 =
            std::clamp(static_cast<int>(std::ceil((wb.x + wb.width) * sx)), 0,
                       static_cast<int>(width));
        const int y1 =
            std::clamp(static_cast<int>(std::ceil((wb.y + wb.height) * sy)), 0,
                       static_cast<int>(height));

        const glm::vec4 col = st.backgroundColor.rgba;
        const float alpha = col.a * st.opacity;
        if (alpha > 1e-3f && x1 > x0 && y1 > y0) {
          const uint8_t r = FloatToByte(col.r);
          const uint8_t g = FloatToByte(col.g);
          const uint8_t b = FloatToByte(col.b);
          const uint8_t a = FloatToByte(alpha);
          for (int y = y0; y < y1; ++y) {
            uint8_t* row =
                out_rgba.data() + static_cast<size_t>(y) * width * 4u;
            for (int x = x0; x < x1; ++x) {
              BlendPixel(row + static_cast<size_t>(x) * 4u, r, g, b, a);
            }
          }
        }
        for (const auto& child : el->hierarchyChildren()) {
          draw_el(child.get());
        }
      };

  for (const auto& top : preview_root_->hierarchyChildren()) {
    draw_el(top.get());
  }
}

}  // namespace Mercury::runtime_host
