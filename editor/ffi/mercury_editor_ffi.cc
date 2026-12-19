// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mercury_editor_ffi.h"

#if defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "application/default_application.h"
#include "asset_preview_renderer.h"
#include "cmake_build.h"
#include "debugger/crash_reporter.h"
#include "debugger/profiler.h"
#include "debugger/sentry_reporting.h"
#include "editor_scene.h"
#include "editor_version.h"
#include "input/input_actions.h"
#include "os/filesystem.h"
#include "overlay_canvas.h"
#include "project/asset_database.h"
#include "project/prefab_cache.h"
#include "project/project_migration.h"
#include "project_trust.h"
#include "properties/model.h"
#include "properties/render_mesh.h"
#include "properties/texture2d.h"
#include "properties/transform.h"
#include "rpc/rpc_host.h"
#include "rpc/tools/async_tick.h"
#include "scene/map_scene.h"
#include "scripting/type_registry.h"
#include "serialization/mtext.h"
#include "templates.h"
#include "ui/style.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"
#include "updater.h"
#include "version.h"

namespace {

namespace fs = std::filesystem;
using nlohmann::json;

char* AllocCString(const std::string& s) {
  char* out = static_cast<char*>(std::malloc(s.size() + 1));
  if (!out) return nullptr;
  std::memcpy(out, s.data(), s.size());
  out[s.size()] = '\0';
  return out;
}

char* AllocJson(const json& j) {
  return AllocCString(
      j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

uint32_t PackColor(Mercury::OverlayColor c) {
  return static_cast<uint32_t>(c.r) | (static_cast<uint32_t>(c.g) << 8) |
         (static_cast<uint32_t>(c.b) << 16) |
         (static_cast<uint32_t>(c.a) << 24);
}

std::vector<int> ParsePathCsv(const char* csv) {
  std::vector<int> out;
  if (!csv || csv[0] == '\0') return out;
  std::stringstream ss(csv);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) {
      try {
        out.push_back(std::stoi(item));
      } catch (...) {
      }
    }
  }
  return out;
}

std::string EncodePathCsv(const std::vector<int>& path) {
  std::string out;
  for (size_t i = 0; i < path.size(); ++i) {
    if (i > 0) out.push_back(',');
    out += std::to_string(path[i]);
  }
  return out;
}

// Lightweight OverlayCanvas recorder that emits POD MeOverlayCmd entries for
// GPU-accelerated rendering inside GPUI's canvas() element.
class FfiOverlayCanvas : public Mercury::OverlayCanvas {
 public:
  void Clear() {
    cmds_.clear();
    text_.clear();
  }

  const std::vector<MeOverlayCmd>& Commands() const { return cmds_; }
  const std::string& TextBuffer() const { return text_; }

  void AddLine(glm::vec2 a, glm::vec2 b, Mercury::OverlayColor color,
               float thickness = 1.0f) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_LINE;
    cmd.rgba = PackColor(color);
    cmd.p[0] = a.x;
    cmd.p[1] = a.y;
    cmd.p[2] = b.x;
    cmd.p[3] = b.y;
    cmd.thickness = thickness;
    cmds_.push_back(cmd);
  }

  void AddCircle(glm::vec2 center, float radius, Mercury::OverlayColor color,
                 float thickness = 1.0f) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_CIRCLE;
    cmd.rgba = PackColor(color);
    cmd.p[0] = center.x;
    cmd.p[1] = center.y;
    cmd.p[2] = radius;
    cmd.thickness = thickness;
    cmds_.push_back(cmd);
  }

  void AddCircleFilled(glm::vec2 center, float radius,
                       Mercury::OverlayColor color) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_CIRCLE_FILLED;
    cmd.rgba = PackColor(color);
    cmd.p[0] = center.x;
    cmd.p[1] = center.y;
    cmd.p[2] = radius;
    cmds_.push_back(cmd);
  }

  void AddRect(glm::vec2 min, glm::vec2 max, Mercury::OverlayColor color,
               float rounding = 0.0f, float thickness = 1.0f) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_RECT;
    cmd.rgba = PackColor(color);
    cmd.p[0] = min.x;
    cmd.p[1] = min.y;
    cmd.p[2] = max.x;
    cmd.p[3] = max.y;
    cmd.rounding = rounding;
    cmd.thickness = thickness;
    cmds_.push_back(cmd);
  }

  void AddRectFilled(glm::vec2 min, glm::vec2 max, Mercury::OverlayColor color,
                     float rounding = 0.0f) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_RECT_FILLED;
    cmd.rgba = PackColor(color);
    cmd.p[0] = min.x;
    cmd.p[1] = min.y;
    cmd.p[2] = max.x;
    cmd.p[3] = max.y;
    cmd.rounding = rounding;
    cmds_.push_back(cmd);
  }

  void AddQuad(glm::vec2 p0, glm::vec2 p1, glm::vec2 p2, glm::vec2 p3,
               Mercury::OverlayColor color, float thickness = 1.0f) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_QUAD;
    cmd.rgba = PackColor(color);
    cmd.p[0] = p0.x;
    cmd.p[1] = p0.y;
    cmd.p[2] = p1.x;
    cmd.p[3] = p1.y;
    cmd.p[4] = p2.x;
    cmd.p[5] = p2.y;
    cmd.p[6] = p3.x;
    cmd.p[7] = p3.y;
    cmd.thickness = thickness;
    cmds_.push_back(cmd);
  }

  void AddQuadFilled(glm::vec2 p0, glm::vec2 p1, glm::vec2 p2, glm::vec2 p3,
                     Mercury::OverlayColor color) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_QUAD_FILLED;
    cmd.rgba = PackColor(color);
    cmd.p[0] = p0.x;
    cmd.p[1] = p0.y;
    cmd.p[2] = p1.x;
    cmd.p[3] = p1.y;
    cmd.p[4] = p2.x;
    cmd.p[5] = p2.y;
    cmd.p[6] = p3.x;
    cmd.p[7] = p3.y;
    cmds_.push_back(cmd);
  }

  void AddTriangleFilled(glm::vec2 p0, glm::vec2 p1, glm::vec2 p2,
                         Mercury::OverlayColor color) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_TRIANGLE_FILLED;
    cmd.rgba = PackColor(color);
    cmd.p[0] = p0.x;
    cmd.p[1] = p0.y;
    cmd.p[2] = p1.x;
    cmd.p[3] = p1.y;
    cmd.p[4] = p2.x;
    cmd.p[5] = p2.y;
    cmds_.push_back(cmd);
  }

  void AddText(glm::vec2 pos, Mercury::OverlayColor color,
               const std::string& text) override {
    MeOverlayCmd cmd{};
    cmd.kind = ME_OVERLAY_TEXT;
    cmd.rgba = PackColor(color);
    cmd.p[0] = pos.x;
    cmd.p[1] = pos.y;
    cmd.text_offset = static_cast<uint32_t>(text_.size());
    cmd.text_len = static_cast<uint32_t>(text.size());
    text_.append(text);
    cmds_.push_back(cmd);
  }

  glm::vec2 MeasureText(const std::string& text) const override {
    return {static_cast<float>(text.size()) * 6.8f, 14.0f};
  }

 private:
  std::vector<MeOverlayCmd> cmds_;
  std::string text_;
};

void AppendHierarchyNodes(const Mercury::MapNode* node, uint64_t parent_uid,
                          int depth, json& out) {
  if (!node) return;
  out.push_back({
      {"uid", node->uid},
      {"parent_uid", parent_uid},
      {"depth", depth},
      {"name", node->name},
      {"path", node->GetPath()},
      {"active", node->active},
      {"has_children", !node->children.empty()},
      {"component_count", node->components.size()},
  });
  for (const auto& child : node->children) {
    AppendHierarchyNodes(child.get(), node->uid, depth + 1, out);
  }
}

json SerializeVariant(const std::string& key, const Mercury::mtext::Variant& v,
                      const Mercury::FieldInfo* field = nullptr) {
  using T = Mercury::mtext::Variant::Type;
  json out;
  switch (v.GetType()) {
    case T::kBool:
      out = {{"name", key}, {"kind", "bool"}, {"value", *v.Get<bool>()}};
      break;
    case T::kInt:
      out = {{"name", key}, {"kind", "int"}, {"value", *v.Get<int64_t>()}};
      break;
    case T::kFloat:
      out = {{"name", key}, {"kind", "float"}, {"value", *v.Get<double>()}};
      break;
    case T::kString:
      out = {
          {"name", key}, {"kind", "string"}, {"value", *v.Get<std::string>()}};
      break;
    case T::kVector2: {
      const auto vec = *v.Get<glm::vec2>();
      out = {{"name", key}, {"kind", "vec2"}, {"value", {vec.x, vec.y}}};
      break;
    }
    case T::kVector3: {
      const auto vec = *v.Get<glm::vec3>();
      out = {{"name", key}, {"kind", "vec3"}, {"value", {vec.x, vec.y, vec.z}}};
      break;
    }
    case T::kColor: {
      const auto col = v.Get<Mercury::mtext::Color>()->rgba;
      out = {{"name", key},
             {"kind", "color"},
             {"value", {col.r, col.g, col.b, col.a}}};
      break;
    }
    case T::kResource:
      out = {{"name", key},
             {"kind", "resource"},
             {"value", v.Get<Mercury::mtext::Resource>()->path}};
      break;
    case T::kNodePath:
      out = {{"name", key},
             {"kind", "node_path"},
             {"value", v.Get<Mercury::mtext::NodePath>()->path}};
      break;
    default:
      out = {{"name", key},
             {"kind", "raw"},
             {"value", Mercury::mtext::WriteValue(v)}};
      break;
  }
  if (field) {
    if (field->type == Mercury::FieldType::kEnum &&
        !field->enum_values.empty()) {
      out["kind"] = "enum";
      out["enum_values"] = field->enum_values;
    }
    if (!field->asset_type.empty()) {
      out["asset_type"] = field->asset_type;
    }
    if (!field->tooltip.empty()) {
      out["tooltip"] = field->tooltip;
    }
  }
  return out;
}

json SerializePropertyList(const Mercury::mtext::PropertyList& props,
                           const std::vector<Mercury::FieldInfo>* fields) {
  json arr = json::array();
  if (fields) {
    for (const auto& field : *fields) {
      const Mercury::mtext::Variant* cur = props.Get(field.name);
      Mercury::mtext::Variant fallback =
          field.default_value.GetType() != Mercury::mtext::Variant::Type::kNil
              ? field.default_value
              : Mercury::EmptyValueFor(field.type);
      json entry = SerializeVariant(field.name, cur ? *cur : fallback, &field);
      entry["overridden"] = (cur != nullptr);
      arr.push_back(std::move(entry));
    }
  }
  for (const auto& prop : props) {
    bool covered = false;
    if (fields) {
      for (const auto& f : *fields) {
        if (f.name == prop.key) {
          covered = true;
          break;
        }
      }
    }
    if (!covered) {
      arr.push_back(SerializeVariant(prop.key, prop.value, nullptr));
    }
  }
  return arr;
}

const char* PlayStateName(Mercury::PlaySession::State state) {
  switch (state) {
    case Mercury::PlaySession::State::kIdle:
      return "idle";
    case Mercury::PlaySession::State::kBuilding:
      return "building";
    case Mercury::PlaySession::State::kDumpingSchema:
      return "schema";
    case Mercury::PlaySession::State::kRunning:
      return "running";
  }
  return "idle";
}

const char* ToolName(Mercury::EditorScene::Tool tool) {
  switch (tool) {
    case Mercury::EditorScene::Tool::kMove:
      return "move";
    case Mercury::EditorScene::Tool::kRotate:
      return "rotate";
    case Mercury::EditorScene::Tool::kScale:
      return "scale";
  }
  return "move";
}

fs::path ResolveProjectDir(Mercury::EditorScene& scene, const char* rel_dir) {
  const auto proj = scene.GetProject();
  if (!proj) return {};
  fs::path dir = proj->GetRoot();
  if (rel_dir && rel_dir[0] != '\0') {
    dir = (dir / rel_dir).lexically_normal();
  }
  return dir;
}

void AppendUiNodes(const Mercury::UIBuilder& ub,
                   const Mercury::UI::UxmlNode& node, std::vector<int>& path,
                   int depth, json& out) {
  std::string classes;
  if (const auto* c = node.FindAttribute("class")) classes = *c;
  bool is_abs = false;
  if (const auto* el = ub.ElementFor(&node)) {
    is_abs = Mercury::UIBuilder::IsElementAbsolute(el);
  } else if (const auto* st = node.FindAttribute("style")) {
    is_abs = st->find("position: absolute") != std::string::npos ||
             st->find("position:absolute") != std::string::npos;
  }
  out.push_back({
      {"path", EncodePathCsv(path)},
      {"depth", depth},
      {"type", node.type},
      {"label", Mercury::UIBuilder::NodeLabel(node)},
      {"name", node.Name()},
      {"classes", classes},
      {"has_children", !node.children.empty()},
      {"child_count", node.children.size()},
      {"is_container", Mercury::UIBuilder::IsContainerType(node.type)},
      {"is_absolute", is_abs},
  });
  for (size_t i = 0; i < node.children.size(); ++i) {
    path.push_back(static_cast<int>(i));
    AppendUiNodes(ub, node.children[i], path, depth + 1, out);
    path.pop_back();
  }
}

// UI Builder UX helpers
const char* UiFieldTypeName(Mercury::FieldType t) {
  switch (t) {
    case Mercury::FieldType::kBool:
      return "bool";
    case Mercury::FieldType::kInt:
      return "int";
    case Mercury::FieldType::kFloat:
      return "float";
    case Mercury::FieldType::kColor:
      return "color";
    case Mercury::FieldType::kAsset:
      return "asset";
    case Mercury::FieldType::kEnum:
      return "enum";
    default:
      return "string";
  }
}

const char* UiStylePropertyKind(Mercury::UI::StylePropertyId id) {
  using P = Mercury::UI::StylePropertyId;
  switch (id) {
    case P::kColor:
    case P::kTextOutlineColor:
    case P::kBackgroundColor:
    case P::kBackgroundImageTintColor:
    case P::kBorderLeftColor:
    case P::kBorderTopColor:
    case P::kBorderRightColor:
    case P::kBorderBottomColor:
      return "color";
    case P::kLeft:
    case P::kTop:
    case P::kRight:
    case P::kBottom:
    case P::kFlexBasis:
    case P::kWidth:
    case P::kHeight:
    case P::kMinWidth:
    case P::kMinHeight:
    case P::kMaxWidth:
    case P::kMaxHeight:
    case P::kMarginLeft:
    case P::kMarginTop:
    case P::kMarginRight:
    case P::kMarginBottom:
    case P::kPaddingLeft:
    case P::kPaddingTop:
    case P::kPaddingRight:
    case P::kPaddingBottom:
    case P::kFontSize:
    case P::kLetterSpacing:
    case P::kWordSpacing:
    case P::kParagraphSpacing:
    case P::kTextOutlineWidth:
    case P::kBorderLeftWidth:
    case P::kBorderTopWidth:
    case P::kBorderRightWidth:
    case P::kBorderBottomWidth:
    case P::kBorderTopLeftRadius:
    case P::kBorderTopRightRadius:
    case P::kBorderBottomRightRadius:
    case P::kBorderBottomLeftRadius:
      return "length";
    case P::kOpacity:
    case P::kFlexShrink:
    case P::kFlexGrow:
    case P::kSliceLeft:
    case P::kSliceTop:
    case P::kSliceRight:
    case P::kSliceBottom:
    case P::kSliceScale:
      return "number";
    case P::kFont:
    case P::kBackgroundImage:
      return "asset";
    case P::kTransitionProperty:
    case P::kTransitionDuration:
    case P::kTransitionTimingFunction:
    case P::kTransitionDelay:
      return "list";
    default:
      return Mercury::UI::StyleKeywords(id).empty() ? "text" : "enum";
  }
}
// End UI Builder UX helpers

const char* VcsSectionName(Mercury::VcsSection s) {
  switch (s) {
    case Mercury::VcsSection::kConflicted:
      return "conflicted";
    case Mercury::VcsSection::kStaged:
      return "staged";
    case Mercury::VcsSection::kUnstaged:
      return "unstaged";
    case Mercury::VcsSection::kUntracked:
      return "untracked";
  }
  return "unstaged";
}

Mercury::VcsSection VcsSectionFromInt(int s) {
  switch (s) {
    case 0:
      return Mercury::VcsSection::kConflicted;
    case 1:
      return Mercury::VcsSection::kStaged;
    case 3:
      return Mercury::VcsSection::kUntracked;
    default:
      return Mercury::VcsSection::kUnstaged;
  }
}

std::string LowerExt(const fs::path& p) {
  std::string ext = p.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return ext;
}

bool IsImagePreviewExt(const std::string& ext) {
  return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" ||
         ext == ".bmp" || ext == ".gif" || ext == ".psd" || ext == ".hdr" ||
         ext == ".svg" || ext == ".pic" || ext == ".pnm" || ext == ".ppm" ||
         ext == ".pgm";
}

bool IsImageExt(const std::string& ext) {
  return IsImagePreviewExt(ext) || ext == ".ktx" || ext == ".ktx2" ||
         ext == ".webp" || ext == ".dds" || ext == ".exr" || ext == ".tif" ||
         ext == ".tiff";
}

bool IsModelExt(const std::string& ext) {
  return ext == ".glb" || ext == ".gltf" || ext == ".obj" || ext == ".fbx" ||
         ext == ".dae";
}

bool IsAudioExt(const std::string& ext) {
  return ext == ".wav" || ext == ".mp3" || ext == ".ogg" || ext == ".flac";
}

bool IsScriptExt(const std::string& ext) {
  return ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c" ||
         ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".lua" ||
         ext == ".as" || ext == ".js" || ext == ".ts" || ext == ".py" ||
         ext == ".rs" || ext == ".glsl" || ext == ".sc" || ext == ".sh";
}

bool IsTextExt(const std::string& ext) {
  return IsScriptExt(ext) || ext == ".txt" || ext == ".md" || ext == ".json" ||
         ext == ".toml" || ext == ".yaml" || ext == ".yml" || ext == ".xml" ||
         ext == ".csv" || ext == ".ini" || ext == ".cfg" || ext == ".uxml" ||
         ext == ".uss" || ext == ".mmap" || ext == ".mprefab" ||
         ext == ".minput" || ext == ".manim" || ext == ".masset" ||
         ext == ".mproj" || ext == ".mimport" || ext == ".cmake" ||
         ext == ".mtl";
}

std::string ImageFormatLabel(const std::string& ext) {
  if (ext == ".png") return "PNG";
  if (ext == ".jpg" || ext == ".jpeg") return "JPEG";
  if (ext == ".tga") return "TGA";
  if (ext == ".bmp") return "BMP";
  if (ext == ".gif") return "GIF";
  if (ext == ".psd") return "PSD";
  if (ext == ".hdr") return "HDR";
  if (ext == ".svg") return "SVG";
  if (ext == ".ktx" || ext == ".ktx2") return "KTX";
  if (ext == ".webp") return "WebP";
  if (ext == ".dds") return "DDS";
  if (ext == ".exr") return "EXR";
  if (ext == ".tif" || ext == ".tiff") return "TIFF";
  if (ext.size() > 1) {
    std::string up = ext.substr(1);
    std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) {
      return static_cast<char>(std::toupper(c));
    });
    return up;
  }
  return "Image";
}

std::pair<std::string, std::string> ClassifyEntry(bool is_dir,
                                                  const std::string& ext) {
  if (is_dir) return {"folder", "Folder"};
  if (IsImageExt(ext)) return {"image", ImageFormatLabel(ext) + " Image"};
  if (IsModelExt(ext)) {
    if (ext == ".glb") return {"model", "glTF Binary"};
    if (ext == ".gltf") return {"model", "glTF Model"};
    if (ext == ".obj") return {"model", "OBJ Model"};
    if (ext == ".fbx") return {"model", "FBX Model"};
    if (ext == ".dae") return {"model", "COLLADA Model"};
    if (ext == ".stl") return {"model", "STL Mesh"};
    if (ext == ".ply") return {"model", "PLY Mesh"};
    return {"model", "3D Model"};
  }
  if (IsAudioExt(ext)) return {"audio", "AudioClip"};
  if (ext == ".mmap") return {"map", "Map"};
  if (ext == ".mprefab") return {"prefab", "Prefab"};
  if (ext == ".uxml") return {"ui", "UI Document"};
  if (ext == ".uss") return {"ui", "Style Sheet"};
  if (ext == ".minput") return {"input", "Input Actions"};
  if (ext == ".manim") return {"animator", "Animator"};
  if (ext == ".mproj") return {"text", "Project"};
  if (ext == ".mimport") return {"text", "Import Settings"};
  if (ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c") {
    return {"script", "C++ Source"};
  }
  if (ext == ".h" || ext == ".hpp" || ext == ".hh") {
    return {"script", "C++ Header"};
  }
  if (ext == ".glsl" || ext == ".sc") return {"script", "Shader"};
  if (IsScriptExt(ext)) return {"script", "Script"};
  if (ext == ".json") return {"text", "JSON"};
  if (ext == ".toml") return {"text", "TOML"};
  if (ext == ".md") return {"text", "Markdown"};
  if (IsTextExt(ext)) return {"text", "Text File"};
  return {"file", "File"};
}

int64_t FileModifiedUnix(const fs::path& abs, std::string* formatted_out) {
  std::error_code ec;
  const auto ftime = fs::last_write_time(abs, ec);
  if (ec) {
    if (formatted_out) formatted_out->clear();
    return 0;
  }
  const auto sys_tp = std::chrono::time_point_cast<std::chrono::seconds>(
      std::chrono::system_clock::now() +
      (ftime - fs::file_time_type::clock::now()));
  const std::time_t tt = std::chrono::system_clock::to_time_t(sys_tp);
  if (formatted_out) {
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char buf[32] = {};
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_buf) > 0) {
      *formatted_out = buf;
    } else {
      formatted_out->clear();
    }
  }
  return static_cast<int64_t>(tt);
}

int CountTextLines(const fs::path& abs, uintmax_t size_bytes) {
  if (size_bytes == 0 || size_bytes > 2 * 1024 * 1024) return 0;
  std::ifstream in(abs, std::ios::binary);
  if (!in) return 0;
  int lines = 0;
  char buf[8192];
  bool last_was_newline = true;
  bool any_bytes = false;
  while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
    const std::streamsize n = in.gcount();
    any_bytes = true;
    for (std::streamsize i = 0; i < n; ++i) {
      if (buf[i] == '\n') {
        ++lines;
        last_was_newline = true;
      } else {
        last_was_newline = false;
      }
    }
  }
  if (any_bytes && !last_was_newline) ++lines;
  return lines;
}

std::vector<uint8_t> BoxDownscaleRgba(const uint8_t* src, int sw, int sh,
                                      int dw, int dh) {
  std::vector<uint8_t> out(static_cast<size_t>(dw) * dh * 4u, 0);
  const float sx = static_cast<float>(sw) / static_cast<float>(dw);
  const float sy = static_cast<float>(sh) / static_cast<float>(dh);
  for (int y = 0; y < dh; ++y) {
    const int y0 = std::clamp(static_cast<int>(std::floor(y * sy)), 0, sh - 1);
    const int y1 =
        std::clamp(static_cast<int>(std::ceil((y + 1) * sy)), y0 + 1, sh);
    for (int x = 0; x < dw; ++x) {
      const int x0 =
          std::clamp(static_cast<int>(std::floor(x * sx)), 0, sw - 1);
      const int x1 =
          std::clamp(static_cast<int>(std::ceil((x + 1) * sx)), x0 + 1, sw);
      uint64_t r = 0, g = 0, b = 0, a = 0;
      uint64_t count = 0;
      for (int py = y0; py < y1; ++py) {
        const uint8_t* row = src + (static_cast<size_t>(py) * sw + x0) * 4u;
        for (int px = x0; px < x1; ++px) {
          r += row[0];
          g += row[1];
          b += row[2];
          a += row[3];
          row += 4;
          ++count;
        }
      }
      if (count == 0) count = 1;
      uint8_t* dst = out.data() + (static_cast<size_t>(y) * dw + x) * 4u;
      dst[0] = static_cast<uint8_t>((r + count / 2) / count);
      dst[1] = static_cast<uint8_t>((g + count / 2) / count);
      dst[2] = static_cast<uint8_t>((b + count / 2) / count);
      dst[3] = static_cast<uint8_t>((a + count / 2) / count);
    }
  }
  return out;
}

void CompositeCheckerboardIfAlpha(std::vector<uint8_t>& rgba, int w, int h) {
  bool has_alpha = false;
  for (size_t i = 3; i < rgba.size(); i += 4) {
    if (rgba[i] < 255) {
      has_alpha = true;
      break;
    }
  }
  if (!has_alpha) return;
  constexpr int kTile = 8;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      uint8_t* p = rgba.data() + (static_cast<size_t>(y) * w + x) * 4u;
      const uint8_t a = p[3];
      if (a == 255) continue;
      const bool light = (((x / kTile) + (y / kTile)) & 1) == 0;
      const uint8_t bg_r = light ? 44 : 32;
      const uint8_t bg_g = light ? 48 : 36;
      const uint8_t bg_b = light ? 56 : 42;
      const uint32_t alpha = a;
      const uint32_t inv = 255u - alpha;
      p[0] = static_cast<uint8_t>((p[0] * alpha + bg_r * inv + 127u) / 255u);
      p[1] = static_cast<uint8_t>((p[1] * alpha + bg_g * inv + 127u) / 255u);
      p[2] = static_cast<uint8_t>((p[2] * alpha + bg_b * inv + 127u) / 255u);
      p[3] = 255;
    }
  }
}

size_t CopyRgbaOrBgra(const std::vector<uint8_t>& rgba, bool swap_rb,
                      uint8_t* dst, size_t dst_cap) {
  const size_t bytes = rgba.size();
  if (!dst || dst_cap < bytes) return bytes;
  if (!swap_rb) {
    std::memcpy(dst, rgba.data(), bytes);
    return bytes;
  }
  for (size_t i = 0; i < bytes; i += 4) {
    dst[i + 0] = rgba[i + 2];
    dst[i + 1] = rgba[i + 1];
    dst[i + 2] = rgba[i + 0];
    dst[i + 3] = rgba[i + 3];
  }
  return bytes;
}

bool DecodeImagePreviewRgba(const fs::path& abs, int max_w, int max_h,
                            std::vector<uint8_t>& rgba_out, int& out_w,
                            int& out_h) {
  out_w = 0;
  out_h = 0;
  rgba_out.clear();

  const std::string path_str = abs.string();
  const std::string ext = LowerExt(abs);
  int src_w = 0;
  int src_h = 0;
  int src_comp = 0;
  std::vector<uint8_t> decoded;

  if (ext == ".hdr") {
    auto bytes = Mercury::os::ReadBytes(path_str);
    if (!bytes || bytes->empty() || bytes->size() > INT32_MAX) return false;
    float* hdr =
        stbi_loadf_from_memory(bytes->data(), static_cast<int>(bytes->size()),
                               &src_w, &src_h, &src_comp, 4);
    if (!hdr || src_w <= 0 || src_h <= 0) {
      if (hdr) stbi_image_free(hdr);
      return false;
    }
    const size_t px_count = static_cast<size_t>(src_w) * src_h;
    decoded.resize(px_count * 4u);
    for (size_t i = 0; i < px_count; ++i) {
      for (int c = 0; c < 3; ++c) {
        const float v = std::max(0.0f, hdr[i * 4 + c]);
        const float mapped = v / (1.0f + v);
        const float srgb = std::pow(mapped, 1.0f / 2.2f);
        decoded[i * 4 + c] = static_cast<uint8_t>(
            std::clamp(srgb * 255.0f + 0.5f, 0.0f, 255.0f));
      }
      decoded[i * 4 + 3] = 255;
    }
    stbi_image_free(hdr);
  } else {
    stbi_uc* px =
        Mercury::LoadImageFile(path_str, &src_w, &src_h, &src_comp, 4);
    if (!px || src_w <= 0 || src_h <= 0) {
      if (px) stbi_image_free(px);
      return false;
    }
    const size_t bytes = static_cast<size_t>(src_w) * src_h * 4u;
    decoded.assign(px, px + bytes);
    stbi_image_free(px);
  }

  int dst_w = src_w;
  int dst_h = src_h;
  if (src_w > max_w || src_h > max_h) {
    const double scale =
        std::min(static_cast<double>(max_w) / static_cast<double>(src_w),
                 static_cast<double>(max_h) / static_cast<double>(src_h));
    dst_w = std::max(1, static_cast<int>(std::round(src_w * scale)));
    dst_h = std::max(1, static_cast<int>(std::round(src_h * scale)));
    rgba_out = BoxDownscaleRgba(decoded.data(), src_w, src_h, dst_w, dst_h);
  } else {
    rgba_out = std::move(decoded);
  }
  CompositeCheckerboardIfAlpha(rgba_out, dst_w, dst_h);
  out_w = dst_w;
  out_h = dst_h;
  return true;
}

}  // namespace

struct MercuryEditorContext {
  std::unique_ptr<Mercury::DefaultApplication> application;
  Mercury::EditorScene* scene = nullptr;
  FfiOverlayCanvas overlay_canvas;
  FfiOverlayCanvas ui_overlay_canvas;

  // Thread-safe queue for RpcHost callbacks dispatched from Go goroutines.
  std::mutex dispatch_mutex;
  std::deque<std::function<void()>> dispatch_queue;

  std::chrono::steady_clock::time_point last_fps_time =
      std::chrono::steady_clock::now();
  int frame_counter = 0;
  float measured_fps = 0.0f;

  // On-demand render tracking: keeps GPU idle on the Launcher and static
  // scenes while still settling async GPU surface/readback completions cleanly.
  static constexpr int kIdleSettleFrames = 1;
  uint64_t last_rendered_view_rev = UINT64_MAX;
  uint64_t last_rendered_map_rev = UINT64_MAX;
  uint64_t last_rendered_ui_rev = UINT64_MAX;
  uint64_t settle_min_frame_id = 0;
  int idle_settle_frames = kIdleSettleFrames;
  int settle_attempts = 0;
  bool preview_requested = false;
  bool last_step_rendered = false;
  bool last_step_gpu_busy = false;

  // Cached decoded image or rasterized 3D preview for the Inspector panel.
  struct AssetPreviewCache {
    std::string res_path;
    int max_w = 0;
    int max_h = 0;
    int yaw_tenths = 0;
    int pitch_tenths = 0;
    int zoom_hundredths = 100;
    int64_t mtime_unix = 0;
    uint64_t rev = 0;
    int width = 0;
    int height = 0;
    bool is_bgra = false;
    std::vector<uint8_t> pixels;
  } asset_preview;
  uint64_t asset_preview_rev = 1;
  Mercury::AssetPreviewManager preview_manager;
  bool ui_preview_was_open = false;

  void DrainDispatchQueue() {
    std::deque<std::function<void()>> pending;
    {
      std::lock_guard<std::mutex> lock(dispatch_mutex);
      pending.swap(dispatch_queue);
    }
    for (auto& fn : pending) {
      if (fn) fn();
    }
  }
};

extern "C" {

MercuryEditorContext* me_create(const char* initial_project,
                                const char* initial_map) {
  Mercury::CrashReporter::Install("mercury_editor", MERCURY_VERSION_STRING);
  Mercury::cmake_build::EnsureMacOSGuiToolPath();

  auto ctx = std::make_unique<MercuryEditorContext>();
  ctx->application = std::make_unique<Mercury::DefaultApplication>(
      "Mercury Editor", 1600, 900);
  ctx->application->EnableHeadlessMode(true);

  fs::path proj_path;
  if (initial_project && initial_project[0] != '\0') {
    proj_path = Mercury::os::UserPath(initial_project);
  }
  std::string map_str = (initial_map && initial_map[0] != '\0')
                            ? std::string(initial_map)
                            : std::string();

  auto scene = std::make_unique<Mercury::EditorScene>(proj_path, map_str);
  ctx->scene = scene.get();

  // Initialize Sentry with the user's persisted opt-in telemetry preferences.
  if (!Mercury::Sentry::IsDisabledByEnv()) {
    Mercury::Sentry::Config sentry_cfg;
    sentry_cfg.dsn = std::string(Mercury::Sentry::kEditorDefaultDsn);
    sentry_cfg.release =
        std::string("mercury-editor@") + MERCURY_VERSION_STRING;
    sentry_cfg.environment =
        Mercury::Sentry::ResolveEnvironment({}, MERCURY_VERSION_STRING);
    sentry_cfg.database_path =
        Mercury::CrashReporter::CrashDirectory().parent_path() / "sentry" /
        "editor";
    sentry_cfg.preferences =
        ctx->scene->Settings().EffectiveTelemetryPreferences();
    Mercury::Sentry::Init(sentry_cfg);
  }

  // Trigger a detached background update check if configured and stale.
  {
    const auto st = Mercury::EditorUpdater::LoadState();
    if (Mercury::EditorUpdater::ShouldAutoCheck(ctx->scene->Settings(), st)) {
      std::string err;
      Mercury::EditorUpdater::LaunchUpdateCheck(ctx->scene->Settings(), &err);
    }
  }

  ctx->scene->UIBuilderRef().list_files =
      [sc = ctx->scene](const std::vector<std::string>& exts) {
        return sc->ListProjectFiles(exts);
      };
  ctx->application->SetGameScene(std::move(scene));

  MercuryEditorContext* raw = ctx.get();
  Mercury::RpcHost::SetDefaultDispatcher([raw](std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(raw->dispatch_mutex);
    raw->dispatch_queue.push_back(std::move(fn));
  });
  Mercury::rpc::SetSpatialCaptureFrameLoopActive(true);

  if (!ctx->application->StartHosted()) {
    Mercury::rpc::SetSpatialCaptureFrameLoopActive(false);
    Mercury::RpcHost::SetDefaultDispatcher({});
    return nullptr;
  }

  ctx->application->EnableSceneTexture(true);
  ctx->application->SetEditorFastMode(true);
  Mercury::Profiler::SetRecording(true);
  return ctx.release();
}

void me_destroy(MercuryEditorContext* ctx) {
  if (!ctx) return;
  me_set_cursor_locked(0);
  Mercury::rpc::SetSpatialCaptureFrameLoopActive(false);
  Mercury::RpcHost::SetDefaultDispatcher({});
  if (ctx->scene) {
    ctx->scene->OnDestroy();
    ctx->scene = nullptr;
  }
  ctx->application.reset();
  Mercury::Sentry::Shutdown();
  delete ctx;
}

void me_step_frame(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->application) return;

  ctx->DrainDispatchQueue();
  if (ctx->scene) ctx->scene->Consent().Tick();
  Mercury::rpc::TickAsyncTools();

  const bool has_project = ctx->scene && ctx->scene->GetProject() != nullptr;
  if (!has_project) {
    if (ctx->scene) ctx->scene->UpdateBackgroundTasks();
    ctx->last_step_rendered = false;
    ctx->last_step_gpu_busy = false;
    return;
  }

  auto& scene = *ctx->scene;
  auto* host = scene.GetRenderHost();

  // Keep UI Builder preview draw data synchronized BEFORE any GPU render pass
  // so the first frame after opening or editing a .uxml draws live elements.
  auto& ub = scene.UIBuilderRef();
  const bool ui_open = ub.IsOpen();
  const uint64_t ui_prev_rev = ui_open ? ub.PreviewRevision() : 0;
  bool ui_dirty = false;
  if (ui_open) {
    ctx->ui_preview_was_open = true;
    ui_dirty =
        (ui_prev_rev != ctx->last_rendered_ui_rev) ||
        (host && host->UIPreviewFrameId() == 0 && !host->HasPendingReadback());
    if (ui_dirty) {
      ub.UpdatePreview(host, 1.0f / 60.0f);
    }
  } else if (ctx->ui_preview_was_open) {
    ctx->ui_preview_was_open = false;
    ctx->last_rendered_ui_rev = UINT64_MAX;
    if (host) host->SetUIPreview(nullptr, 1, 1, ub.Background());
  }

  const uint64_t view_rev = scene.ViewRevision();
  const uint64_t map_rev = scene.MapRevision();
  const bool scene_rev_changed = (view_rev != ctx->last_rendered_view_rev) ||
                                 (map_rev != ctx->last_rendered_map_rev);
  if (scene_rev_changed) {
    ctx->idle_settle_frames = MercuryEditorContext::kIdleSettleFrames;
    ctx->settle_min_frame_id = host ? host->SceneFrameId() : 0;
    ctx->settle_attempts = 0;
  }
  const bool continuous = scene.NeedsContinuousRedraw() ||
                          scene.IsModelPreloading() ||
                          scene.PlayRef().IsBusy() || ctx->preview_requested;
  ctx->preview_requested = false;

  const bool need_scene_step =
      scene_rev_changed || continuous || ctx->idle_settle_frames > 0;
  const bool pending_readback = host && host->HasPendingReadback();

  if (!need_scene_step) {
    // Scene is static: pump lightweight background tasks / VCS / schema sync.
    scene.OnFrame(0.0);
    if (scene.ViewRevision() != ctx->last_rendered_view_rev ||
        scene.MapRevision() != ctx->last_rendered_map_rev ||
        scene.NeedsContinuousRedraw() || scene.IsModelPreloading()) {
      ctx->idle_settle_frames = MercuryEditorContext::kIdleSettleFrames;
      ctx->settle_min_frame_id = host ? host->SceneFrameId() : 0;
      ctx->settle_attempts = 0;
    }

    // Fast UI-only GPU step when UI Builder needs a render or is draining an
    // async readback: completely skips re-rendering the 3D scene!
    if (host && (ui_dirty || pending_readback)) {
      host->StepUIPreviewOnly(ui_dirty);
      if (ui_dirty) ctx->last_rendered_ui_rev = ui_prev_rev;
      ctx->last_step_rendered = host->HasPendingReadback();
      ctx->last_step_gpu_busy = false;
      return;
    }

    ctx->last_step_rendered = false;
    ctx->last_step_gpu_busy = false;
    return;
  }

  const bool was_idle = !ctx->last_step_rendered;
  ctx->last_step_rendered = true;
  if (was_idle) {
    // Reset the FPS measurement window when waking from idle so static pauses
    // never dilute active FPS into bogus drops.
    ctx->frame_counter = 0;
    ctx->last_fps_time = std::chrono::steady_clock::now();
  }
  Mercury::Profiler::BeginFrame();
  {
    MERCURY_PROFILE_SCOPE_CAT("EditorStep", "editor");
    ctx->application->StepFrame();
  }
  Mercury::Profiler::EndFrame();

  const bool gpu_busy = host && host->LastRenderSkipped();
  ctx->last_step_gpu_busy = gpu_busy;

  const uint64_t post_view = scene.ViewRevision();
  const uint64_t post_map = scene.MapRevision();
  const uint64_t cur_fid = host ? host->SceneFrameId() : 0;
  if (post_view != view_rev || post_map != map_rev) {
    ctx->idle_settle_frames = MercuryEditorContext::kIdleSettleFrames;
    ctx->settle_min_frame_id = cur_fid;
    ctx->settle_attempts = 0;
  } else if (ctx->idle_settle_frames > 0) {
    ++ctx->settle_attempts;
    if (cur_fid > ctx->settle_min_frame_id) {
      ctx->settle_min_frame_id = cur_fid;
      --ctx->idle_settle_frames;
      ctx->settle_attempts = 0;
    } else if (!host ||
               (!host->HasPendingReadback() && ctx->settle_attempts >= 4)) {
      // Viewport has not been sized yet (no offscreen target) or no GPU
      // transfer is in flight.
      ctx->idle_settle_frames = 0;
    }
  }
  ctx->last_rendered_view_rev = post_view;
  ctx->last_rendered_map_rev = post_map;
  if (ui_open && ui_dirty) {
    ctx->last_rendered_ui_rev = ui_prev_rev;
  }

  if (!gpu_busy) {
    ++ctx->frame_counter;
  }
  const auto now = std::chrono::steady_clock::now();
  const double elapsed =
      std::chrono::duration<double>(now - ctx->last_fps_time).count();
  if (elapsed >= 0.25) {
    const float instant =
        static_cast<float>(ctx->frame_counter / std::max(elapsed, 1e-4));
    ctx->measured_fps = ctx->measured_fps > 0.0f
                            ? (ctx->measured_fps * 0.65f + instant * 0.35f)
                            : instant;
    ctx->frame_counter = 0;
    ctx->last_fps_time = now;
  }
}

int me_poll_tick_state(MercuryEditorContext* ctx, MeFastTickState* out) {
  if (!ctx || !ctx->scene || !out) return 0;
  auto& s = *ctx->scene;
  const auto proj = s.GetProject();
  const auto* host = s.GetRenderHost();

  out->hierarchy_revision = s.HierarchyRevision();
  out->map_revision = s.MapRevision();
  out->selection_revision = s.SelectionRevision();
  out->view_revision = s.ViewRevision();
  out->console_version = s.ConsoleRef().GetVersion();
  out->selected_uid = s.GetSelectedUid();
  out->ui_builder_rev =
      s.UIBuilderRef().DocRevision() + s.UIBuilderRef().SelectionRevision();
  out->input_actions_rev = s.InputActionsRef().StateRevision();
  out->animator_rev = s.AnimatorRef().StateRevision();
  out->vcs_rev = s.VcsRef().StateRevision();
  out->activity_rev = s.Activity().Revision();
  out->agent_edit_count = s.Activity().AgentEditCount();
  out->consent_rev = s.Consent().Revision();
  out->scene_frame_id = host ? host->SceneFrameId() : 0;
  out->preview_frame_id = host ? host->PreviewFrameId() : 0;
  out->ui_frame_id = host ? host->UIPreviewFrameId() : 0;
  out->asset_preview_rev =
      ctx->preview_manager.ReadyRevision() + ctx->asset_preview_rev;
  out->fps = ctx->measured_fps;

  switch (s.GetTool()) {
    case Mercury::EditorScene::Tool::kRotate:
      out->tool = 1;
      break;
    case Mercury::EditorScene::Tool::kScale:
      out->tool = 2;
      break;
    default:
      out->tool = 0;
      break;
  }
  out->handle_space =
      s.GetHandleSpace() == Mercury::EditorScene::HandleSpace::kGlobal ? 1 : 0;
  switch (s.PlayRef().GetState()) {
    case Mercury::PlaySession::State::kBuilding:
      out->play_state = 1;
      break;
    case Mercury::PlaySession::State::kDumpingSchema:
      out->play_state = 2;
      break;
    case Mercury::PlaySession::State::kRunning:
      out->play_state = 3;
      break;
    default:
      out->play_state = 0;
      break;
  }

  uint32_t flags = 0;
  if (proj != nullptr) flags |= ME_TICK_FLAG_HAS_PROJECT;
  if (s.IsDirty()) flags |= ME_TICK_FLAG_DIRTY;
  if (s.HasUnsavedChanges()) flags |= ME_TICK_FLAG_HAS_UNSAVED;
  if (s.CanUndo()) flags |= ME_TICK_FLAG_CAN_UNDO;
  if (s.CanRedo()) flags |= ME_TICK_FLAG_CAN_REDO;
  if (s.PlayRef().IsBusy()) flags |= ME_TICK_FLAG_IS_PLAYING;
  if (s.IsView2D()) flags |= ME_TICK_FLAG_VIEW_2D;
  if (s.ReleaseRef().IsBusy()) flags |= ME_TICK_FLAG_RELEASE_BUSY;
  if (s.IsModelPreloading()) flags |= ME_TICK_FLAG_MODEL_PRELOADING;
  if (s.ConsumeUIBuilderFocusRequest()) flags |= ME_TICK_FLAG_FOCUS_UI;
  if (s.ConsumeInputActionsFocusRequest()) flags |= ME_TICK_FLAG_FOCUS_INPUT;
  if (s.ConsumeAnimatorFocusRequest()) flags |= ME_TICK_FLAG_FOCUS_ANIM;
#if defined(__APPLE__)
  if (s.Settings().show_metal_hud) flags |= ME_TICK_FLAG_SHOW_METAL_HUD;
#endif
  if (ctx->last_step_rendered || ctx->idle_settle_frames > 0) {
    flags |= ME_TICK_FLAG_RENDER_ACTIVE;
  }
  if (ctx->last_step_gpu_busy) {
    flags |= ME_TICK_FLAG_GPU_BUSY;
  }
  out->flags = flags;
  return 1;
}

void me_free_string(char* str) { std::free(str); }

void me_set_modal_dialog(MercuryEditorContext* ctx, const char* title) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->Rpc().SetModalDialog(title ? std::string(title) : std::string());
}

void me_install_macos_gpui_drag_fix(void) {
#if defined(__APPLE__)
  static bool installed = false;
  if (installed) return;
  Class cls = objc_getClass("GPUIView");
  if (!cls) return;
  Method drag_method =
      class_getInstanceMethod(cls, sel_registerName("mouseDragged:"));
  if (!drag_method) return;
  IMP imp = method_getImplementation(drag_method);
  const char* types = method_getTypeEncoding(drag_method);
  class_addMethod(cls, sel_registerName("rightMouseDragged:"), imp, types);
  class_addMethod(cls, sel_registerName("otherMouseDragged:"), imp, types);
  installed = true;
#endif
}

void me_set_cursor_locked(int locked) {
#if defined(__APPLE__)
  static bool g_cursor_locked = false;
  const bool want = (locked != 0);
  if (want == g_cursor_locked) return;
  Class ns_cursor = objc_getClass("NSCursor");
  if (want) {
    CGAssociateMouseAndMouseCursorPosition(false);
    int32_t dx = 0, dy = 0;
    CGGetLastMouseDelta(&dx, &dy);  // flush stale delta
    if (ns_cursor) {
      reinterpret_cast<void (*)(Class, SEL)>(objc_msgSend)(
          ns_cursor, sel_registerName("hide"));
    }
    g_cursor_locked = true;
  } else {
    CGAssociateMouseAndMouseCursorPosition(true);
    if (ns_cursor) {
      reinterpret_cast<void (*)(Class, SEL)>(objc_msgSend)(
          ns_cursor, sel_registerName("unhide"));
    }
    g_cursor_locked = false;
  }
#else
  (void)locked;
#endif
}

int me_consume_cursor_delta(float* out_dx, float* out_dy) {
  if (out_dx) *out_dx = 0.0f;
  if (out_dy) *out_dy = 0.0f;
#if defined(__APPLE__)
  int32_t dx = 0;
  int32_t dy = 0;
  CGGetLastMouseDelta(&dx, &dy);
  if (out_dx) *out_dx = static_cast<float>(dx);
  if (out_dy) *out_dy = static_cast<float>(dy);
  return 1;
#else
  return 0;
#endif
}

#if defined(__APPLE__)
namespace {

std::mutex g_macos_window_menu_mu;
std::unordered_set<std::string> g_macos_checked_window_titles;
IMP g_orig_menu_will_open_imp = nullptr;

id MakeNSString(const char* utf8) {
  Class ns_string = objc_getClass("NSString");
  if (!ns_string) return nullptr;
  return reinterpret_cast<id (*)(Class, SEL, const char*)>(objc_msgSend)(
      ns_string, sel_registerName("stringWithUTF8String:"), utf8 ? utf8 : "");
}

const char* NSStringToUtf8(id ns_str) {
  if (!ns_str) return "";
  const char* s = reinterpret_cast<const char* (*)(id, SEL)>(objc_msgSend)(
      ns_str, sel_registerName("UTF8String"));
  return s ? s : "";
}

void CleanAndCheckWindowSubmenu(id submenu) {
  if (!submenu) return;
  SEL gpui_action_sel = sel_registerName("handleGPUIMenuItem:");
  SEL item_array_sel = sel_registerName("itemArray");
  SEL count_sel = sel_registerName("count");
  SEL obj_at_sel = sel_registerName("objectAtIndex:");
  SEL is_sep_sel = sel_registerName("isSeparatorItem");
  SEL action_sel = sel_registerName("action");
  SEL remove_item_sel = sel_registerName("removeItem:");
  SEL title_sel = sel_registerName("title");
  SEL set_state_sel = sel_registerName("setState:");

  // Snapshot current items so we can safely remove system-injected entries.
  id items =
      reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(submenu, item_array_sel);
  if (!items) return;
  const unsigned long count = reinterpret_cast<unsigned long (*)(id, SEL)>(
      objc_msgSend)(items, count_sel);
  std::vector<id> snapshot;
  snapshot.reserve(count);
  for (unsigned long i = 0; i < count; ++i) {
    snapshot.push_back(reinterpret_cast<id (*)(id, SEL, unsigned long)>(
        objc_msgSend)(items, obj_at_sel, i));
  }

  // Strip any macOS-injected item (Move & Resize, Full Screen Tile, Move to X,
  // Show Tab Bar, Merge All Windows, Bring All to Front, window list, etc.).
  std::vector<id> kept;
  kept.reserve(snapshot.size());
  for (id item : snapshot) {
    if (!item) continue;
    const signed char is_sep = reinterpret_cast<signed char (*)(id, SEL)>(
        objc_msgSend)(item, is_sep_sel);
    if (is_sep) {
      kept.push_back(item);
      continue;
    }
    SEL act =
        reinterpret_cast<SEL (*)(id, SEL)>(objc_msgSend)(item, action_sel);
    if (act != gpui_action_sel) {
      reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
          submenu, remove_item_sel, item);
    } else {
      kept.push_back(item);
    }
  }

  // Collapse leading, trailing, or consecutive separators left behind.
  bool prev_was_sep = true;
  std::vector<id> final_items;
  for (id item : kept) {
    const signed char is_sep = reinterpret_cast<signed char (*)(id, SEL)>(
        objc_msgSend)(item, is_sep_sel);
    if (is_sep) {
      if (prev_was_sep) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
            submenu, remove_item_sel, item);
      } else {
        final_items.push_back(item);
        prev_was_sep = true;
      }
    } else {
      final_items.push_back(item);
      prev_was_sep = false;
    }
  }
  while (!final_items.empty()) {
    id last = final_items.back();
    const signed char is_sep = reinterpret_cast<signed char (*)(id, SEL)>(
        objc_msgSend)(last, is_sep_sel);
    if (!is_sep) break;
    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
        submenu, remove_item_sel, last);
    final_items.pop_back();
  }

  // Apply OBS-style native checkmarks (`NSControlStateValueOn` = 1, `Off` = 0).
  std::unordered_set<std::string> checked_copy;
  {
    std::lock_guard<std::mutex> lk(g_macos_window_menu_mu);
    checked_copy = g_macos_checked_window_titles;
  }
  for (id item : final_items) {
    const signed char is_sep = reinterpret_cast<signed char (*)(id, SEL)>(
        objc_msgSend)(item, is_sep_sel);
    if (is_sep) continue;
    id t = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(item, title_sel);
    std::string title = NSStringToUtf8(t);
    const long state = checked_copy.count(title) ? 1L : 0L;
    reinterpret_cast<void (*)(id, SEL, long)>(objc_msgSend)(item, set_state_sel,
                                                            state);
  }
}

void MercuryMenuWillOpen(id self, SEL cmd, id menu) {
  if (g_orig_menu_will_open_imp) {
    reinterpret_cast<void (*)(id, SEL, id)>(g_orig_menu_will_open_imp)(
        self, cmd, menu);
  }
  if (!menu) return;
  id title_obj = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      menu, sel_registerName("title"));
  if (std::strcmp(NSStringToUtf8(title_obj), "Window") == 0) {
    CleanAndCheckWindowSubmenu(menu);
  }
}

void EnsureMacosWindowMenuHookInstalled() {
  static bool hooked = false;
  if (hooked) return;
  hooked = true;

  // Disable automatic macOS window tabbing items (Show Tab Bar, Merge All...).
  Class ns_window_cls = objc_getClass("NSWindow");
  SEL set_tabbing_sel = sel_registerName("setAllowsAutomaticWindowTabbing:");
  if (ns_window_cls &&
      reinterpret_cast<signed char (*)(Class, SEL, SEL)>(objc_msgSend)(
          ns_window_cls, sel_registerName("respondsToSelector:"),
          set_tabbing_sel)) {
    reinterpret_cast<void (*)(Class, SEL, signed char)>(objc_msgSend)(
        ns_window_cls, set_tabbing_sel, 0);
  }

  // Disable automatic Enter Full Screen injection into unrelated menus.
  Class ns_defaults_cls = objc_getClass("NSUserDefaults");
  if (ns_defaults_cls) {
    id defaults = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(
        ns_defaults_cls, sel_registerName("standardUserDefaults"));
    if (defaults) {
      id key = MakeNSString("NSFullScreenMenuItemEverywhere");
      reinterpret_cast<void (*)(id, SEL, signed char, id)>(objc_msgSend)(
          defaults, sel_registerName("setBool:forKey:"), 0, key);
    }
  }

  // Wrap GPUIApplicationDelegate's `menuWillOpen:` so any late AppKit
  // injections into "Window" are stripped right before the menu opens.
  Class delegate_cls = objc_getClass("GPUIApplicationDelegate");
  if (delegate_cls) {
    Method m = class_getInstanceMethod(delegate_cls,
                                       sel_registerName("menuWillOpen:"));
    if (m) {
      g_orig_menu_will_open_imp = method_setImplementation(
          m, reinterpret_cast<IMP>(MercuryMenuWillOpen));
    }
  }
}

}  // namespace
#endif

void me_macos_sync_window_menu(const char* checked_titles_pipe) {
#if defined(__APPLE__)
  EnsureMacosWindowMenuHookInstalled();

  {
    std::unordered_set<std::string> next;
    if (checked_titles_pipe && checked_titles_pipe[0] != '\0') {
      std::stringstream ss(checked_titles_pipe);
      std::string tok;
      while (std::getline(ss, tok, '|')) {
        if (!tok.empty()) next.insert(tok);
      }
    }
    std::lock_guard<std::mutex> lk(g_macos_window_menu_mu);
    g_macos_checked_window_titles = std::move(next);
  }

  Class ns_app_cls = objc_getClass("NSApplication");
  if (!ns_app_cls) return;
  id app = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(
      ns_app_cls, sel_registerName("sharedApplication"));
  if (!app) return;

  // Redirect AppKit's automatic Windows menu (Move & Resize, Move to <Display>,
  // Full Screen Tile, open window list) to a hidden unattached NSMenu so our
  // visible "Window" menu stays a clean OBS-style toggle list.
  static id hidden_windows_menu = nullptr;
  if (!hidden_windows_menu) {
    Class ns_menu_cls = objc_getClass("NSMenu");
    if (ns_menu_cls) {
      id alloced = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(
          ns_menu_cls, sel_registerName("alloc"));
      hidden_windows_menu = reinterpret_cast<id (*)(id, SEL, id)>(objc_msgSend)(
          alloced, sel_registerName("initWithTitle:"),
          MakeNSString("_MercuryHiddenWindows"));
    }
  }
  if (hidden_windows_menu) {
    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
        app, sel_registerName("setWindowsMenu:"), hidden_windows_menu);
  }

  id main_menu = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      app, sel_registerName("mainMenu"));
  if (!main_menu) return;
  id win_item = reinterpret_cast<id (*)(id, SEL, id)>(objc_msgSend)(
      main_menu, sel_registerName("itemWithTitle:"), MakeNSString("Window"));
  if (!win_item) return;
  id win_sub = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      win_item, sel_registerName("submenu"));
  CleanAndCheckWindowSubmenu(win_sub);
#else
  (void)checked_titles_pipe;
#endif
}

void me_macos_show_about_panel(void) {
#if defined(__APPLE__)
  Class ns_app_cls = objc_getClass("NSApplication");
  Class ns_dict_cls = objc_getClass("NSMutableDictionary");
  if (!ns_app_cls || !ns_dict_cls) return;
  id app = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(
      ns_app_cls, sel_registerName("sharedApplication"));
  if (!app) return;
  id opts = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(
      ns_dict_cls, sel_registerName("dictionary"));
  if (!opts) return;
  SEL set_obj_sel = sel_registerName("setObject:forKey:");
  std::string ver_display = MERCURY_VERSION_STRING;
  const std::string tag = MERCURY_VERSION_TAG;
  if (!tag.empty() && tag != ver_display) {
    ver_display += " (" + tag + ")";
  }
  const std::string commit = MERCURY_GIT_COMMIT;
  const std::string build_type = MERCURY_BUILD_TYPE;
  std::string sub_ver = build_type;
  if (!commit.empty()) {
    if (!sub_ver.empty()) sub_ver += " · ";
    sub_ver += commit;
  }
  reinterpret_cast<void (*)(id, SEL, id, id)>(objc_msgSend)(
      opts, set_obj_sel, MakeNSString("Mercury Editor"),
      MakeNSString("ApplicationName"));
  reinterpret_cast<void (*)(id, SEL, id, id)>(objc_msgSend)(
      opts, set_obj_sel, MakeNSString(ver_display.c_str()),
      MakeNSString("ApplicationVersion"));
  reinterpret_cast<void (*)(id, SEL, id, id)>(objc_msgSend)(
      opts, set_obj_sel, MakeNSString(sub_ver.c_str()),
      MakeNSString("Version"));
  reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
      app, sel_registerName("orderFrontStandardAboutPanelWithOptions:"), opts);
#endif
}

int me_has_project(const MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->GetProject() != nullptr ? 1 : 0;
}

char* me_get_state_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("{}");
  auto& s = *ctx->scene;
  const auto proj = s.GetProject();

  json recent = json::array();
  for (const auto& p : s.Settings().recent_projects) {
    fs::path fp(p);
    std::error_code ec;
    recent.push_back({
        {"name", fp.stem().string()},
        {"path", p},
        {"exists", fs::exists(fp, ec)},
    });
  }

  json examples = json::array();

  const bool focus_ui = s.ConsumeUIBuilderFocusRequest();
  const bool focus_input = s.ConsumeInputActionsFocusRequest();
  const bool focus_anim = s.ConsumeAnimatorFocusRequest();
  const bool show_metal_hud =
#if defined(__APPLE__)
      s.Settings().show_metal_hud;
#else
      false;
#endif
  const bool needs_migration =
      proj && proj->NeedsLayoutMigration() &&
      !s.Settings().IsLayoutMigrationDismissed(
          proj->GetRoot(), Mercury::kLatestProjectLayoutVersion);

  json state = {
      {"version", MERCURY_VERSION_STRING},
      {"version_tag", MERCURY_VERSION_TAG},
      {"git_commit", MERCURY_GIT_COMMIT},
      {"build_type", MERCURY_BUILD_TYPE},
      {"has_project", proj != nullptr},
      {"project_name", proj ? proj->GetName() : ""},
      {"project_root", proj ? proj->GetRoot().string() : ""},
      {"map_display_name", proj ? s.MapDisplayName() : ""},
      {"map_path", s.GetMapPath()},
      {"window_title", proj ? s.WindowTitle() : "Mercury Editor"},
      {"dirty", s.IsDirty()},
      {"has_unsaved_changes", s.HasUnsavedChanges()},
      {"release_busy", s.ReleaseRef().IsBusy()},
      {"show_metal_hud", show_metal_hud},
      {"needs_privacy_consent", s.Settings().NeedsPrivacyPolicyAgreement() &&
                                    !Mercury::Sentry::IsDisabledByEnv()},
      {"has_unread_crashes", Mercury::CrashReporter::HasUnreadReports()},
      {"needs_layout_migration", needs_migration},
      {"project_trusted",
       proj ? s.Settings().IsProjectTrusted(proj->GetRoot()) : false},
      {"has_trust_decision",
       proj ? s.Settings().HasProjectTrustDecision(proj->GetRoot()) : false},
      {"model_preloading", s.IsModelPreloading()},
      {"pending_import_path", s.PendingImportResPath()},
      {"console_text_scale", s.Settings().console_text_scale},
      {"theme", s.Settings().theme},
      {"can_undo", s.CanUndo()},
      {"can_redo", s.CanRedo()},
      {"is_playing", s.PlayRef().IsBusy()},
      {"play_state", PlayStateName(s.PlayRef().GetState())},
      {"tool", ToolName(s.GetTool())},
      {"handle_space",
       s.GetHandleSpace() == Mercury::EditorScene::HandleSpace::kGlobal
           ? "global"
           : "local"},
      {"view_2d", s.IsView2D()},
      {"hint_text", s.GetHintText() ? s.GetHintText() : ""},
      {"hierarchy_revision", s.HierarchyRevision()},
      {"map_revision", s.MapRevision()},
      {"selection_revision", s.SelectionRevision()},
      {"view_revision", s.ViewRevision()},
      {"console_version", s.ConsoleRef().GetVersion()},
      {"selected_uid", s.GetSelectedUid()},
      {"selected_asset", s.GetSelectedAsset()},
      {"ui_builder_rev",
       s.UIBuilderRef().DocRevision() + s.UIBuilderRef().SelectionRevision()},
      {"input_actions_rev", s.InputActionsRef().StateRevision()},
      {"animator_rev", s.AnimatorRef().StateRevision()},
      {"vcs_rev", s.VcsRef().StateRevision()},
      {"focus_ui_builder", focus_ui},
      {"focus_input_actions", focus_input},
      {"focus_animator", focus_anim},
      {"fps", ctx->measured_fps},
      {"recent_projects", recent},
      {"example_projects", examples},
  };
  return AllocCString(state.dump());
}

int me_open_project(MercuryEditorContext* ctx, const char* path) {
  if (!ctx || !ctx->scene || !path) return 0;
  return ctx->scene->OpenProjectOrDirectory(Mercury::os::UserPath(path)) ? 1
                                                                         : 0;
}

char* me_create_project_json(MercuryEditorContext* ctx,
                             const char* parent_folder, const char* name,
                             int is_3d) {
  if (!ctx || !ctx->scene) {
    return AllocCString(
        json({{"ok", false}, {"error", "Editor context unavailable."}}).dump());
  }
  const std::string folder = parent_folder ? parent_folder : "";
  const std::string proj_name = name ? name : "";
  std::string err;
  fs::path mproj = Mercury::Templates::CreateProject(
      Mercury::os::UserPath(folder), proj_name, is_3d != 0, &err);
  if (mproj.empty()) {
    return AllocCString(
        json({{"ok", false},
              {"error", err.empty() ? "Failed to create project." : err}})
            .dump());
  }
  if (!ctx->scene->OpenProjectOrDirectory(mproj)) {
    return AllocCString(
        json({{"ok", false},
              {"error", "Project created, but failed to open it."}})
            .dump());
  }
  return AllocCString(json({{"ok", true}, {"path", mproj.string()}}).dump());
}

void me_remove_recent_project(MercuryEditorContext* ctx, const char* path) {
  if (!ctx || !ctx->scene || !path) return;
  auto& rec = ctx->scene->Settings().recent_projects;
  rec.erase(std::remove(rec.begin(), rec.end(), std::string(path)), rec.end());
  ctx->scene->Settings().Save();
}

void me_close_project(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->CloseProject();
}

int me_save_map(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->SaveAllDirty() ? 1 : 0;
}

int me_save_all_dirty(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->SaveAllDirty() ? 1 : 0;
}

void me_discard_all_changes(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->DiscardAllChanges();
}

int me_save_map_as(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return 0;
  return ctx->scene->SaveNewMapAs(res_path) ? 1 : 0;
}

void me_new_map(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return;
  ctx->scene->NewMap(res_path);
}

int me_set_main_map(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->SetMainMap() ? 1 : 0;
}

int me_open_map_res(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return 0;
  if (ctx->scene->IsDirty()) ctx->scene->SaveMap();
  return ctx->scene->OpenMap(res_path) ? 1 : 0;
}

void me_undo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->Undo();
}

void me_redo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->Redo();
}

void me_toggle_play(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  auto& s = *ctx->scene;
  if (s.PlayRef().IsBusy()) {
    s.PlayRef().Stop();
  } else if (const auto proj = s.GetProject()) {
    s.SaveAllDirty();
    s.PlayRef().Play(*proj, s.GetMapPath());
  }
}

void me_build_scripts(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  if (const auto proj = ctx->scene->GetProject()) {
    ctx->scene->PlayRef().Build(*proj);
  }
}

int me_build_game(MercuryEditorContext* ctx, const char* output_dir) {
  if (!ctx || !ctx->scene) return 0;
  std::string out = (output_dir && output_dir[0] != '\0')
                        ? std::string(output_dir)
                        : std::string("dist");
  return ctx->scene->BuildGame(out) ? 1 : 0;
}

int me_open_project_in_ide(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->OpenProjectInIDE() ? 1 : 0;
}

void me_open_in_external_editor(MercuryEditorContext* ctx,
                                const char* rel_or_abs_path) {
  if (!ctx || !ctx->scene || !rel_or_abs_path || rel_or_abs_path[0] == '\0') {
    return;
  }
  const auto proj = ctx->scene->GetProject();
  fs::path p(rel_or_abs_path);
  if (proj && !p.is_absolute()) {
    if (std::string_view(rel_or_abs_path).starts_with(Mercury::kResPrefix)) {
      p = proj->Resolve(rel_or_abs_path);
    } else {
      p = (proj->GetRoot() / p).lexically_normal();
    }
  }
  ctx->scene->OpenInExternalEditor(p);
}

void me_import_model(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return;
  ctx->scene->ImportModel(res_path);
}

void me_frame_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->FrameSelected();
}

void me_frame_map(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->FrameMap();
}

void me_set_tool(MercuryEditorContext* ctx, int tool) {
  if (!ctx || !ctx->scene) return;
  switch (tool) {
    case 1:
      ctx->scene->SetTool(Mercury::EditorScene::Tool::kRotate);
      break;
    case 2:
      ctx->scene->SetTool(Mercury::EditorScene::Tool::kScale);
      break;
    default:
      ctx->scene->SetTool(Mercury::EditorScene::Tool::kMove);
      break;
  }
}

void me_toggle_handle_space(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->ToggleHandleSpace();
}

void me_toggle_view_2d(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->ToggleView2D();
}

void me_open_in_ui_builder(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return;
  ctx->scene->OpenInUIBuilder(res_path);
}

void me_open_in_input_actions(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return;
  ctx->scene->OpenInInputActions(res_path);
}

void me_open_in_animator(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return;
  ctx->scene->OpenInAnimator(res_path);
}

int me_create_folder(MercuryEditorContext* ctx, const char* rel_dir,
                     const char* name) {
  if (!ctx || !ctx->scene || !name || name[0] == '\0') return 0;
  const fs::path dir = ResolveProjectDir(*ctx->scene, rel_dir);
  if (dir.empty()) return 0;
  return ctx->scene->CreateFolder(dir, name) ? 1 : 0;
}

void me_create_asset(MercuryEditorContext* ctx, const char* rel_dir,
                     const char* asset_type) {
  if (!ctx || !ctx->scene || !asset_type) return;
  const fs::path dir = ResolveProjectDir(*ctx->scene, rel_dir);
  if (dir.empty()) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  ctx->scene->CreateAsset(dir, asset_type);
}

void me_create_ui_file(MercuryEditorContext* ctx, const char* rel_dir,
                       const char* kind) {
  if (!ctx || !ctx->scene || !kind) return;
  const fs::path dir = ResolveProjectDir(*ctx->scene, rel_dir);
  if (dir.empty()) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  ctx->scene->CreateUIFile(dir, kind);
}

void me_create_input_actions_file(MercuryEditorContext* ctx,
                                  const char* rel_dir) {
  if (!ctx || !ctx->scene) return;
  const fs::path dir = ResolveProjectDir(*ctx->scene, rel_dir);
  if (dir.empty()) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  ctx->scene->CreateInputActionsFile(dir);
}

void me_create_animator_file(MercuryEditorContext* ctx, const char* rel_dir) {
  if (!ctx || !ctx->scene) return;
  const fs::path dir = ResolveProjectDir(*ctx->scene, rel_dir);
  if (dir.empty()) return;
  std::error_code ec;
  fs::create_directories(dir, ec);
  ctx->scene->CreateAnimatorFile(dir);
}

int me_create_script(MercuryEditorContext* ctx, int kind,
                     const char* class_name) {
  if (!ctx || !ctx->scene || !class_name || class_name[0] == '\0') return 0;
  auto sk = Mercury::Templates::ScriptKind::kCppBehaviour;
  if (kind == 1) sk = Mercury::Templates::ScriptKind::kCppSystem;
  if (kind == 2) sk = Mercury::Templates::ScriptKind::kCppEditorSystem;
  return ctx->scene->CreateScript(sk, class_name, true) ? 1 : 0;
}

int me_delete_project_path(MercuryEditorContext* ctx, const char* rel_path) {
  if (!ctx || !ctx->scene || !rel_path || rel_path[0] == '\0') return 0;
  const auto proj = ctx->scene->GetProject();
  if (!proj) return 0;
  const fs::path target = (proj->GetRoot() / rel_path).lexically_normal();
  // Guard against deleting the currently open map.
  const std::string cur_map = ctx->scene->GetMapPath();
  if (!cur_map.empty()) {
    std::error_code ec;
    const fs::path cur_abs = proj->Resolve(cur_map);
    if (fs::equivalent(target, cur_abs, ec)) {
      ctx->scene->ConsoleRef().Error("Cannot delete the currently open map.");
      return 0;
    }
  }
  const bool deleted = ctx->scene->DeleteProjectPath(target);
  if (deleted) {
    const std::string sel = ctx->scene->GetSelectedAsset();
    if (!sel.empty()) {
      std::error_code ec;
      const fs::path sel_abs = proj->Resolve(sel);
      if (sel_abs.empty() || !fs::exists(sel_abs, ec)) {
        ctx->scene->SelectAsset("");
      }
    }
    ctx->asset_preview.res_path.clear();
    ctx->asset_preview.pixels.clear();
    ctx->preview_manager.Invalidate();
  }
  return deleted ? 1 : 0;
}

char* me_list_project_files_json(MercuryEditorContext* ctx,
                                 const char* asset_type) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString("[]");
  }
  const std::string at = asset_type ? asset_type : "";
  std::vector<std::string> listed;
  bool filter_by_asset_type = false;
  if (at == "Texture") {
    listed = ctx->scene->ListProjectFiles(
        {".png", ".jpg", ".jpeg", ".tga", ".bmp", ".hdr", ".ktx"});
  } else if (at == "Model") {
    listed = ctx->scene->ListProjectFiles({".obj", ".glb", ".gltf", ".fbx"});
  } else if (at == "Font") {
    listed = ctx->scene->ListProjectFiles({".ttf", ".otf"});
  } else if (at == "UXML") {
    listed =
        ctx->scene->ListProjectFiles({std::string(Mercury::kUxmlExtension)});
  } else if (at == "StyleSheet") {
    listed =
        ctx->scene->ListProjectFiles({std::string(Mercury::kUssExtension)});
  } else if (at == "AnimatorController") {
    listed = ctx->scene->ListProjectFiles(
        {std::string(Mercury::kAnimatorExtension)});
  } else if (at == "InputActions") {
    listed = ctx->scene->ListProjectFiles(
        {std::string(Mercury::kInputActionsExtension)});
  } else if (at == "Map") {
    listed =
        ctx->scene->ListProjectFiles({std::string(Mercury::kMapExtension)});
  } else if (at == "AudioClip") {
    listed = ctx->scene->ListProjectFiles({".wav", ".ogg", ".mp3", ".flac"});
  } else if (!at.empty()) {
    listed =
        ctx->scene->ListProjectFiles({std::string(Mercury::kAssetExtension)});
    filter_by_asset_type = true;
  } else {
    listed = ctx->scene->ListProjectFiles({});
  }

  json arr = json::array();
  for (const auto& f : listed) {
    if (filter_by_asset_type && ctx->scene->Assets().TypeOf(f) != at) {
      continue;
    }
    arr.push_back(f);
  }
  return AllocCString(arr.dump());
}

// --- Hierarchy & Scene Editing ----------------------------------------------

char* me_get_hierarchy_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("[]");
  json arr = json::array();
  AppendHierarchyNodes(ctx->scene->GetMap().GetRoot(), 0, 0, arr);
  return AllocCString(arr.dump());
}

void me_select_uid(MercuryEditorContext* ctx, uint64_t uid) {
  if (!ctx || !ctx->scene) return;
  if (uid == 0) {
    ctx->scene->Select(nullptr);
    return;
  }
  Mercury::MapNode* node = ctx->scene->GetMap().FindByUid(uid);
  ctx->scene->Select(node);
}

void me_select_asset(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return;
  ctx->scene->SelectAsset(res_path);
}

uint64_t me_create_preset(MercuryEditorContext* ctx, int preset_id) {
  if (!ctx || !ctx->scene) return 0;
  using P = Mercury::EditorScene::Preset;
  P preset = P::kEmpty;
  switch (preset_id) {
    case 0:
      preset = P::kEmpty;
      break;
    case 1:
      preset = P::kCube;
      break;
    case 2:
      preset = P::kSphere;
      break;
    case 3:
      preset = P::kCapsule;
      break;
    case 4:
      preset = P::kCylinder;
      break;
    case 5:
      preset = P::kPlane;
      break;
    case 6:
      preset = P::kQuad;
      break;
    case 7:
      preset = P::kSprite;
      break;
    case 8:
      preset = P::kDirectionalLight;
      break;
    case 9:
      preset = P::kCamera;
      break;
    case 10:
      preset = P::kPointLight;
      break;
    case 11:
      preset = P::kAreaLight;
      break;
    case 12:
      preset = P::kLightProbeVolume;
      break;
    default:
      preset = P::kEmpty;
      break;
  }
  Mercury::MapNode* parent = ctx->scene->GetSelectedNode();
  if (!parent) parent = ctx->scene->GetMap().GetRoot();
  Mercury::MapNode* created = ctx->scene->CreatePreset(parent, preset);
  if (created) {
    ctx->scene->Select(created);
    return created->uid;
  }
  return 0;
}

int me_reparent_node(MercuryEditorContext* ctx, uint64_t uid,
                     uint64_t new_parent_uid, int index) {
  if (!ctx || !ctx->scene) return 0;
  auto* node = ctx->scene->GetMap().FindByUid(uid);
  auto* parent = new_parent_uid == 0
                     ? ctx->scene->GetMap().GetRoot()
                     : ctx->scene->GetMap().FindByUid(new_parent_uid);
  if (!node || !parent) return 0;
  return ctx->scene->ReparentNode(node, parent, index) ? 1 : 0;
}

void me_delete_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->DeleteSelected();
}

void me_duplicate_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->DuplicateSelected();
}

// --- Inspector (Node + Asset) -----------------------------------------------

char* me_get_inspector_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("null");
  const Mercury::MapNode* node = ctx->scene->GetSelectedNode();
  if (!node) return AllocCString("null");

  json comps = json::array();
  for (size_t i = 0; i < node->components.size(); ++i) {
    const auto& comp = node->components[i];
    const auto* info =
        Mercury::TypeRegistry::Instance().FindComponent(comp.type);
    json props =
        SerializePropertyList(comp.properties, info ? &info->fields : nullptr);
    comps.push_back({
        {"index", i},
        {"type", comp.type},
        {"removable", info ? info->removable : (comp.type != "Transform")},
        {"properties", props},
    });
  }

  glm::vec3 pos(0.0f);
  glm::vec3 rot(0.0f);
  glm::vec3 scale(1.0f);
  bool has_transform = false;
  if (const auto* tf = node->FindComponent("Transform")) {
    has_transform = true;
    if (const auto* v = tf->properties.Get("position")) {
      if (const auto* g = v->Get<glm::vec3>()) pos = *g;
    }
    if (const auto* v = tf->properties.Get("rotation")) {
      if (const auto* g = v->Get<glm::vec3>()) rot = *g;
    }
    if (const auto* v = tf->properties.Get("scale")) {
      if (const auto* g = v->Get<glm::vec3>()) scale = *g;
    }
  }

  json out = {
      {"uid", node->uid},
      {"name", node->name},
      {"path", node->GetPath()},
      {"tag", node->tag},
      {"layer", node->layer},
      {"active", node->active},
      {"is_root", node->IsRoot()},
      {"has_transform", has_transform},
      {"position", {pos.x, pos.y, pos.z}},
      {"rotation", {rot.x, rot.y, rot.z}},
      {"scale", {scale.x, scale.y, scale.z}},
      {"components", comps},
  };
  return AllocCString(out.dump());
}

char* me_get_asset_inspector_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString("null");
  }
  const std::string res_path = ctx->scene->GetSelectedAsset();
  if (res_path.empty()) return AllocCString("null");
  const auto proj = ctx->scene->GetProject();
  const fs::path abs = proj->Resolve(res_path);
  std::error_code ec;
  if (abs.empty() || !fs::exists(abs, ec) || ec) {
    return AllocCString("null");
  }

  const bool is_dir = fs::is_directory(abs, ec);
  const std::string ext = is_dir ? std::string() : LowerExt(abs);
  const std::string rel_path =
      fs::relative(abs, proj->GetRoot(), ec).generic_string();
  std::string modified_str;
  const int64_t modified_unix = FileModifiedUnix(abs, &modified_str);

  auto [kind, type_label] = ClassifyEntry(is_dir, ext);

  uintmax_t size_bytes = 0;
  int dir_item_count = 0;
  int dir_file_count = 0;
  int dir_folder_count = 0;
  if (is_dir) {
    for (const auto& it : fs::directory_iterator(abs, ec)) {
      const std::string n = it.path().filename().string();
      if (n.empty() || n[0] == '.') continue;
      ++dir_item_count;
      std::error_code iec;
      if (it.is_directory(iec)) {
        ++dir_folder_count;
      } else {
        ++dir_file_count;
        size_bytes += it.file_size(iec);
      }
    }
  } else {
    size_bytes = fs::file_size(abs, ec);
  }

  const bool is_audio = (!is_dir && IsAudioExt(ext));
  const float audio_len =
      is_audio ? ctx->scene->GetAudioClipLength(res_path) : 0.0f;

  // Image metadata (fast header read without full decode for raster images).
  int image_width = 0;
  int image_height = 0;
  int image_channels = 0;
  std::string image_format;
  bool image_is_hdr = false;
  bool image_has_alpha = false;
  bool has_preview = false;
  bool preview_is_3d = false;
  std::string error;

  if (!is_dir && kind == "image") {
    image_format = ImageFormatLabel(ext);
    if (ext == ".svg") {
      int w = 0, h = 0, ch = 0;
      if (stbi_uc* px = Mercury::LoadImageFile(abs.string(), &w, &h, &ch, 4)) {
        stbi_image_free(px);
        image_width = w;
        image_height = h;
        image_channels = ch;
        image_has_alpha = true;
        has_preview = true;
      }
    } else if (IsImagePreviewExt(ext)) {
      if (auto bytes = Mercury::os::ReadBytes(abs.string());
          bytes && !bytes->empty() && bytes->size() <= INT32_MAX) {
        int w = 0, h = 0, ch = 0;
        if (stbi_info_from_memory(
                bytes->data(), static_cast<int>(bytes->size()), &w, &h, &ch)) {
          image_width = w;
          image_height = h;
          image_channels = ch;
          image_is_hdr =
              stbi_is_hdr_from_memory(bytes->data(),
                                      static_cast<int>(bytes->size())) != 0;
          image_has_alpha = (ch == 2 || ch == 4);
          has_preview = (w > 0 && h > 0);
        }
      }
    }
  }

  // 3D model / prefab / material metadata & async proxy mesh (non-blocking).
  int model_meshes = 0;
  uint64_t model_vertices = 0;
  uint64_t model_triangles = 0;
  uint64_t model_preview_triangles = 0;
  bool model_simplified = false;
  int model_materials = 0;
  int model_nodes = 0;
  int model_animations = 0;
  bool model_skinned = false;
  json model_bounds_min = {0.0f, 0.0f, 0.0f};
  json model_bounds_max = {0.0f, 0.0f, 0.0f};
  json model_dimensions = {0.0f, 0.0f, 0.0f};
  json model_material_names = json::array();
  json model_animation_names = json::array();
  bool preview_loading = false;
  float preview_progress = 0.0f;

  if (!is_dir && kind == "model") {
    has_preview = true;
    preview_is_3d = true;
    auto proxy = ctx->preview_manager.RequestOrGet(
        proj, res_path, abs, ext, modified_unix, ctx->asset_preview_rev,
        &preview_loading, &preview_progress);
    if (proxy) {
      if (!proxy->error.empty()) {
        error = proxy->error;
      } else {
        const auto& st = proxy->stats;
        model_meshes = st.meshes;
        model_vertices = st.vertices;
        model_triangles = st.triangles;
        model_preview_triangles = st.preview_triangles;
        model_simplified = st.simplified;
        model_materials = st.materials;
        model_nodes = st.nodes;
        model_animations = st.animations;
        model_skinned = st.skinned;
        model_bounds_min = {st.bounds_min.x, st.bounds_min.y, st.bounds_min.z};
        model_bounds_max = {st.bounds_max.x, st.bounds_max.y, st.bounds_max.z};
        model_dimensions = {st.dimensions.x, st.dimensions.y, st.dimensions.z};
        for (const auto& mn : st.material_names) {
          model_material_names.push_back(mn);
        }
        for (const auto& an : st.animation_names) {
          model_animation_names.push_back(an);
        }
      }
    }
  }

  if (!is_dir && kind == "prefab") {
    has_preview = true;
    preview_is_3d = true;
    ctx->preview_manager.RequestOrGet(proj, res_path, abs, ext, modified_unix,
                                      ctx->asset_preview_rev, &preview_loading,
                                      &preview_progress);
  }

  int line_count = 0;
  if (!is_dir && IsTextExt(ext)) {
    line_count = CountTextLines(abs, size_bytes);
  }

  json properties = json::array();
  if (!is_dir && ext == ".masset") {
    Mercury::Asset asset;
    std::string aerr;
    if (!Mercury::LoadAssetFile(abs, asset, &aerr)) {
      kind = "asset";
      type_label = "Error";
      error = aerr;
    } else {
      const auto* info =
          Mercury::TypeRegistry::Instance().FindAssetType(asset.type);
      type_label = asset.type;
      if (asset.type == "Material") {
        kind = "material";
        has_preview = true;
        preview_is_3d = true;
        ctx->preview_manager.RequestOrGet(proj, res_path, abs, ext,
                                          modified_unix, ctx->asset_preview_rev,
                                          &preview_loading, &preview_progress);
      } else {
        kind = "asset";
      }
      properties = SerializePropertyList(asset.properties,
                                         info ? &info->fields : nullptr);
    }
  }

  json out = {
      {"path", res_path},
      {"rel_path", rel_path},
      {"abs_path", abs.string()},
      {"name", abs.filename().string()},
      {"ext", ext},
      {"kind", kind},
      {"type", type_label},
      {"is_dir", is_dir},
      {"error", error},
      {"is_audio", is_audio},
      {"audio_length", audio_len},
      {"size_bytes", size_bytes},
      {"modified", modified_str},
      {"modified_unix", modified_unix},
      {"has_preview", has_preview},
      {"preview_is_3d", preview_is_3d},
      {"preview_loading", preview_loading},
      {"preview_progress", preview_progress},
      {"dir_item_count", dir_item_count},
      {"dir_file_count", dir_file_count},
      {"dir_folder_count", dir_folder_count},
      {"image_width", image_width},
      {"image_height", image_height},
      {"image_channels", image_channels},
      {"image_format", image_format},
      {"image_is_hdr", image_is_hdr},
      {"image_has_alpha", image_has_alpha},
      {"model_meshes", model_meshes},
      {"model_vertices", model_vertices},
      {"model_triangles", model_triangles},
      {"model_preview_triangles", model_preview_triangles},
      {"model_simplified", model_simplified},
      {"model_materials", model_materials},
      {"model_nodes", model_nodes},
      {"model_animations", model_animations},
      {"model_skinned", model_skinned},
      {"model_bounds_min", model_bounds_min},
      {"model_bounds_max", model_bounds_max},
      {"model_dimensions", model_dimensions},
      {"model_material_names", model_material_names},
      {"model_animation_names", model_animation_names},
      {"line_count", line_count},
      {"properties", properties},
  };
  return AllocJson(out);
}

size_t me_asset_preview_copy_pixels(MercuryEditorContext* ctx,
                                    const char* res_path, int max_width,
                                    int max_height, float yaw_deg,
                                    float pitch_deg, float zoom, int swap_rb,
                                    int* out_w, int* out_h, uint8_t* dst,
                                    size_t dst_cap) {
  if (out_w) *out_w = 0;
  if (out_h) *out_h = 0;
  if (!ctx || !ctx->scene || !ctx->scene->GetProject() || !res_path ||
      res_path[0] == '\0') {
    return 0;
  }
  const int mw = std::clamp(max_width, 32, 1024);
  const int mh = std::clamp(max_height, 32, 1024);
  const float safe_zoom = std::clamp(zoom > 0.0f ? zoom : 1.0f, 0.35f, 3.5f);
  const auto proj = ctx->scene->GetProject();
  const fs::path abs = proj->Resolve(res_path);
  std::error_code ec;
  if (abs.empty() || !fs::exists(abs, ec) || fs::is_directory(abs, ec)) {
    return 0;
  }

  const int64_t mtime_unix = FileModifiedUnix(abs, nullptr);
  const int yaw_tenths = static_cast<int>(std::round(yaw_deg * 10.0f));
  const int pitch_tenths = static_cast<int>(std::round(pitch_deg * 10.0f));
  const int zoom_hundredths = static_cast<int>(std::round(safe_zoom * 100.0f));
  const std::string path_str(res_path);
  const bool want_bgra = (swap_rb != 0);

  auto& cache = ctx->asset_preview;
  const bool cache_hit =
      !cache.pixels.empty() && cache.res_path == path_str &&
      cache.max_w == mw && cache.max_h == mh &&
      cache.yaw_tenths == yaw_tenths && cache.pitch_tenths == pitch_tenths &&
      cache.zoom_hundredths == zoom_hundredths &&
      cache.mtime_unix == mtime_unix && cache.rev == ctx->asset_preview_rev &&
      cache.is_bgra == want_bgra;

  if (!cache_hit) {
    const std::string ext = LowerExt(abs);
    std::vector<uint8_t> pixels;
    int pw = 0;
    int ph = 0;
    bool ok = false;
    if (IsImagePreviewExt(ext)) {
      std::vector<uint8_t> rgba;
      if (DecodeImagePreviewRgba(abs, mw, mh, rgba, pw, ph)) {
        pixels.resize(rgba.size());
        CopyRgbaOrBgra(rgba, want_bgra, pixels.data(), pixels.size());
        ok = true;
      }
    } else if (IsModelExt(ext) || ext == ".mprefab" || ext == ".masset") {
      auto proxy = ctx->preview_manager.RequestOrGet(
          proj, path_str, abs, ext, mtime_unix, ctx->asset_preview_rev);
      if (proxy && proxy->HasGeometry()) {
        ok = Mercury::RasterizePreviewProxy(*proxy, mw, mh, yaw_deg, pitch_deg,
                                            safe_zoom, want_bgra, pixels);
        if (ok) {
          pw = mw;
          ph = mh;
        }
      }
    }
    if (!ok || pw <= 0 || ph <= 0 || pixels.empty()) {
      return 0;
    }
    cache.res_path = path_str;
    cache.max_w = mw;
    cache.max_h = mh;
    cache.yaw_tenths = yaw_tenths;
    cache.pitch_tenths = pitch_tenths;
    cache.zoom_hundredths = zoom_hundredths;
    cache.mtime_unix = mtime_unix;
    cache.rev = ctx->asset_preview_rev;
    cache.width = pw;
    cache.height = ph;
    cache.is_bgra = want_bgra;
    cache.pixels = std::move(pixels);
  }

  if (out_w) *out_w = cache.width;
  if (out_h) *out_h = cache.height;
  const size_t bytes = cache.pixels.size();
  if (!dst || dst_cap < bytes) return bytes;
  std::memcpy(dst, cache.pixels.data(), bytes);
  return bytes;
}

int me_set_asset_prop(MercuryEditorContext* ctx, const char* prop_name,
                      const char* kind, const char* value_json) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject() || !prop_name || !kind ||
      !value_json) {
    return 0;
  }
  const std::string res_path = ctx->scene->GetSelectedAsset();
  if (res_path.empty()) return 0;
  const auto proj = ctx->scene->GetProject();
  Mercury::Asset asset;
  if (!Mercury::LoadAssetFile(proj->Resolve(res_path), asset)) return 0;
  asset.path = res_path;

  json parsed = json::parse(value_json, nullptr, false);
  if (parsed.is_discarded()) return 0;
  const std::string k(kind);
  if (k == "bool") {
    asset.properties.Set(prop_name, parsed.get<bool>());
  } else if (k == "int") {
    asset.properties.Set(prop_name, parsed.get<int64_t>());
  } else if (k == "float") {
    asset.properties.Set(prop_name, parsed.get<double>());
  } else if (k == "string" || k == "enum") {
    asset.properties.Set(prop_name, parsed.get<std::string>());
  } else if (k == "resource") {
    asset.properties.Set(prop_name,
                         Mercury::mtext::Resource{parsed.get<std::string>()});
  } else if (k == "color" && parsed.is_array() && parsed.size() >= 4) {
    asset.properties.Set(prop_name,
                         Mercury::mtext::Color{glm::vec4(
                             parsed[0].get<float>(), parsed[1].get<float>(),
                             parsed[2].get<float>(), parsed[3].get<float>())});
  } else if (k == "vec2" && parsed.is_array() && parsed.size() >= 2) {
    asset.properties.Set(
        prop_name, glm::vec2(parsed[0].get<float>(), parsed[1].get<float>()));
  } else if (k == "vec3" && parsed.is_array() && parsed.size() >= 3) {
    asset.properties.Set(
        prop_name, glm::vec3(parsed[0].get<float>(), parsed[1].get<float>(),
                             parsed[2].get<float>()));
  } else {
    return 0;
  }
  const bool saved = ctx->scene->SaveAsset(asset);
  if (saved) {
    ++ctx->asset_preview_rev;
    ctx->asset_preview.res_path.clear();
    ctx->asset_preview.pixels.clear();
    ctx->preview_manager.Invalidate(res_path);
  }
  return saved ? 1 : 0;
}

char* me_get_available_components_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("[]");
  const Mercury::MapNode* node = ctx->scene->GetSelectedNode();
  json arr = json::array();
  for (const Mercury::ComponentInfo* info :
       Mercury::TypeRegistry::Instance().Components()) {
    if (!info) continue;
    if (node && node->FindComponent(info->name)) continue;
    arr.push_back({
        {"name", info->name},
        {"category", info->category},
        {"description", info->description},
        {"is_script", info->is_script},
    });
  }
  return AllocCString(arr.dump());
}

void me_set_selected_name(MercuryEditorContext* ctx, const char* name) {
  if (!ctx || !ctx->scene || !name) return;
  if (auto* node = ctx->scene->GetSelectedNode()) {
    ctx->scene->RenameNode(node, name);
  }
}

void me_set_selected_tag(MercuryEditorContext* ctx, const char* tag) {
  if (!ctx || !ctx->scene || !tag) return;
  if (auto* node = ctx->scene->GetSelectedNode()) {
    ctx->scene->BeginEdit();
    node->tag = tag;
    ctx->scene->MarkChanged(true, false);
    ctx->scene->CommitEdit();
  }
}

void me_set_selected_layer(MercuryEditorContext* ctx, int layer) {
  if (!ctx || !ctx->scene) return;
  if (auto* node = ctx->scene->GetSelectedNode()) {
    ctx->scene->BeginEdit();
    node->layer = layer;
    ctx->scene->MarkChanged(true, false);
    ctx->scene->CommitEdit();
  }
}

void me_set_selected_active(MercuryEditorContext* ctx, int active) {
  if (!ctx || !ctx->scene) return;
  if (auto* node = ctx->scene->GetSelectedNode()) {
    ctx->scene->BeginEdit();
    node->active = (active != 0);
    ctx->scene->MarkChanged(true, false);
    ctx->scene->CommitEdit();
  }
}

void me_set_selected_transform(MercuryEditorContext* ctx, const float pos[3],
                               const float rot[3], const float scale[3],
                               int coalesced) {
  if (!ctx || !ctx->scene || !pos || !rot || !scale) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node) return;
  auto* tf = node->FindComponent("Transform");
  if (!tf) return;
  if (!coalesced) ctx->scene->BeginEdit();
  tf->properties.Set("position", glm::vec3(pos[0], pos[1], pos[2]));
  tf->properties.Set("rotation", glm::vec3(rot[0], rot[1], rot[2]));
  tf->properties.Set("scale", glm::vec3(scale[0], scale[1], scale[2]));
  ctx->scene->NotifyTransformEdited(node->uid, coalesced != 0);
  if (!coalesced) ctx->scene->CommitEdit();
}

void me_commit_edit(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->CommitEdit();
}

void me_set_component_bool(MercuryEditorContext* ctx, size_t comp_index,
                           const char* prop_name, int val) {
  if (!ctx || !ctx->scene || !prop_name) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name, val != 0);
  ctx->scene->MarkChanged(true, false);
  ctx->scene->CommitEdit();
}

void me_set_component_float(MercuryEditorContext* ctx, size_t comp_index,
                            const char* prop_name, double val, int coalesced) {
  if (!ctx || !ctx->scene || !prop_name) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  if (!coalesced) ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name, val);
  ctx->scene->MarkChanged(true, coalesced != 0);
  if (!coalesced) ctx->scene->CommitEdit();
}

void me_set_component_int(MercuryEditorContext* ctx, size_t comp_index,
                          const char* prop_name, int64_t val, int coalesced) {
  if (!ctx || !ctx->scene || !prop_name) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  if (!coalesced) ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name, val);
  ctx->scene->MarkChanged(true, coalesced != 0);
  if (!coalesced) ctx->scene->CommitEdit();
}

void me_set_component_string(MercuryEditorContext* ctx, size_t comp_index,
                             const char* prop_name, const char* val) {
  if (!ctx || !ctx->scene || !prop_name || !val) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name, std::string(val));
  ctx->scene->MarkChanged(true, false);
  ctx->scene->CommitEdit();
}

void me_set_component_vec2(MercuryEditorContext* ctx, size_t comp_index,
                           const char* prop_name, const float v[2],
                           int coalesced) {
  if (!ctx || !ctx->scene || !prop_name || !v) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  if (!coalesced) ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name, glm::vec2(v[0], v[1]));
  ctx->scene->MarkChanged(true, coalesced != 0);
  if (!coalesced) ctx->scene->CommitEdit();
}

void me_set_component_vec3(MercuryEditorContext* ctx, size_t comp_index,
                           const char* prop_name, const float v[3],
                           int coalesced) {
  if (!ctx || !ctx->scene || !prop_name || !v) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  if (!coalesced) ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name,
                                              glm::vec3(v[0], v[1], v[2]));
  if (node->components[comp_index].type == "Transform") {
    ctx->scene->NotifyTransformEdited(node->uid, coalesced != 0);
  } else {
    ctx->scene->MarkChanged(true, coalesced != 0);
  }
  if (!coalesced) ctx->scene->CommitEdit();
}

void me_set_component_color(MercuryEditorContext* ctx, size_t comp_index,
                            const char* prop_name, const float rgba[4],
                            int coalesced) {
  if (!ctx || !ctx->scene || !prop_name || !rgba) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  if (!coalesced) ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(
      prop_name,
      Mercury::mtext::Color{glm::vec4(rgba[0], rgba[1], rgba[2], rgba[3])});
  ctx->scene->MarkChanged(true, coalesced != 0);
  if (!coalesced) ctx->scene->CommitEdit();
}

void me_set_component_resource(MercuryEditorContext* ctx, size_t comp_index,
                               const char* prop_name, const char* res_path) {
  if (!ctx || !ctx->scene || !prop_name || !res_path) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(
      prop_name, Mercury::mtext::Resource{std::string(res_path)});
  ctx->scene->MarkChanged(true, false);
  ctx->scene->CommitEdit();
}

void me_set_component_node_path(MercuryEditorContext* ctx, size_t comp_index,
                                const char* prop_name, const char* node_path) {
  if (!ctx || !ctx->scene || !prop_name || !node_path) return;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return;
  ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(
      prop_name, Mercury::mtext::NodePath{std::string(node_path)});
  ctx->scene->MarkChanged(true, false);
  ctx->scene->CommitEdit();
}

int me_add_component(MercuryEditorContext* ctx, const char* comp_type) {
  if (!ctx || !ctx->scene || !comp_type) return 0;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node) return 0;
  return ctx->scene->AddComponent(node, comp_type) ? 1 : 0;
}

int me_remove_component(MercuryEditorContext* ctx, size_t comp_index) {
  if (!ctx || !ctx->scene) return 0;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node) return 0;
  return ctx->scene->RemoveComponent(node, comp_index) ? 1 : 0;
}

int me_move_component(MercuryEditorContext* ctx, size_t from_index,
                      size_t to_index) {
  if (!ctx || !ctx->scene) return 0;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node) return 0;
  return ctx->scene->MoveComponent(node, from_index, to_index) ? 1 : 0;
}

int me_reset_component(MercuryEditorContext* ctx, size_t comp_index) {
  if (!ctx || !ctx->scene) return 0;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node) return 0;
  return ctx->scene->ResetComponentToDefaults(node, comp_index) ? 1 : 0;
}

int me_reset_component_prop(MercuryEditorContext* ctx, size_t comp_index,
                            const char* prop_name) {
  if (!ctx || !ctx->scene || !prop_name) return 0;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return 0;
  ctx->scene->BeginEdit();
  node->components[comp_index].properties.Remove(prop_name);
  ctx->scene->MarkChanged(true, false);
  ctx->scene->CommitEdit();
  return 1;
}

int me_set_component_raw_value(MercuryEditorContext* ctx, size_t comp_index,
                               const char* prop_name, const char* raw_text) {
  if (!ctx || !ctx->scene || !prop_name || !raw_text) return 0;
  auto* node = ctx->scene->GetSelectedNode();
  if (!node || comp_index >= node->components.size()) return 0;
  auto parsed = Mercury::mtext::ParseValue(raw_text);
  if (!parsed) {
    return 0;
  }
  ctx->scene->BeginEdit();
  node->components[comp_index].properties.Set(prop_name, std::move(*parsed));
  ctx->scene->MarkChanged(true, false);
  ctx->scene->CommitEdit();
  return 1;
}

void me_preview_audio_clip(MercuryEditorContext* ctx, const char* res_path) {
  if (ctx && ctx->scene && res_path) {
    ctx->scene->PreviewAudioClip(res_path);
  }
}

void me_stop_audio_preview(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->StopAudioPreview();
}

// --- Console & Project Browser ----------------------------------------------

char* me_get_console_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("[]");
  const auto lines = ctx->scene->ConsoleRef().Snapshot();
  json arr = json::array();
  for (const auto& line : lines) {
    const char* level = "info";
    if (line.level == Mercury::Console::Level::kWarning) level = "warn";
    if (line.level == Mercury::Console::Level::kError) level = "error";
    const char* source = "editor";
    switch (line.source) {
      case Mercury::Console::Source::kEditor:
        source = "editor";
        break;
      case Mercury::Console::Source::kBuild:
        source = "build";
        break;
      case Mercury::Console::Source::kGame:
        source = "game";
        break;
      case Mercury::Console::Source::kLore:
        source = "lore";
        break;
      case Mercury::Console::Source::kGit:
        source = "git";
        break;
    }
    arr.push_back({{"level", level}, {"source", source}, {"text", line.text}});
  }
  return AllocCString(arr.dump());
}

void me_console_clear(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->ConsoleRef().Clear();
}

int me_console_open_script_location(MercuryEditorContext* ctx,
                                    const char* line_text) {
  if (!ctx || !ctx->scene || !line_text) return 0;
  auto loc = Mercury::Console::FindScriptLocation(line_text);
  if (!loc) return 0;
  ctx->scene->OpenScriptFile(loc->path, loc->line);
  return 1;
}

char* me_search_project_files_json(MercuryEditorContext* ctx,
                                   const char* query) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject() || !query) {
    return AllocCString("[]");
  }
  std::string q(query);
  std::transform(q.begin(), q.end(), q.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  const auto proj = ctx->scene->GetProject();
  const fs::path root = proj->GetRoot();
  std::error_code ec;
  json arr = json::array();
  for (auto it = fs::recursive_directory_iterator(
           root, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (name.empty() || name[0] == '.' || name == "build" || name == "Builds") {
      if (it->is_directory(ec)) it.disable_recursion_pending();
      continue;
    }
    std::string lower = name;
    std::transform(
        lower.begin(), lower.end(), lower.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find(q) == std::string::npos) continue;
    const std::string rel = fs::relative(it->path(), root, ec).generic_string();
    arr.push_back({
        {"name", name},
        {"rel_path", rel},
        {"res_path", proj->ToResPath(it->path())},
        {"ext", it->path().extension().string()},
        {"is_dir", it->is_directory(ec)},
    });
    if (arr.size() >= 150) break;
  }
  return AllocCString(arr.dump());
}

void me_reveal_in_os(MercuryEditorContext* ctx, const char* rel_path) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) return;
  const fs::path root = ctx->scene->GetProject()->GetRoot();
  fs::path target = (rel_path && rel_path[0] != '\0')
                        ? (root / rel_path).lexically_normal()
                        : root;
  std::error_code ec;
  if (!fs::is_directory(target, ec)) {
    target = target.parent_path();
  }
  Mercury::os::OpenWithDefaultApp(target);
}

char* me_list_project_dir_json(MercuryEditorContext* ctx, const char* rel_dir) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString("[]");
  }
  const auto proj = ctx->scene->GetProject();
  const fs::path root = proj->GetRoot();
  fs::path dir = root;
  if (rel_dir && rel_dir[0] != '\0') {
    dir = (root / rel_dir).lexically_normal();
  }
  std::error_code ec;
  if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
    return AllocCString("[]");
  }

  struct Entry {
    std::string name;
    std::string rel;
    std::string res_path;
    std::string ext;
    bool is_dir = false;
  };
  std::vector<Entry> items;
  for (const auto& it : fs::directory_iterator(dir, ec)) {
    const std::string name = it.path().filename().string();
    if (name.empty() || name[0] == '.') continue;
    Entry e;
    e.name = name;
    e.is_dir = it.is_directory(ec);
    e.rel = fs::relative(it.path(), root, ec).generic_string();
    e.res_path = proj->ToResPath(it.path());
    e.ext = it.path().extension().string();
    items.push_back(std::move(e));
  }
  std::sort(items.begin(), items.end(), [](const Entry& a, const Entry& b) {
    if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
    return a.name < b.name;
  });

  json arr = json::array();
  for (const auto& e : items) {
    arr.push_back({
        {"name", e.name},
        {"rel_path", e.rel},
        {"res_path", e.res_path},
        {"ext", e.ext},
        {"is_dir", e.is_dir},
    });
  }
  return AllocCString(arr.dump());
}

// --- Scene Viewport, Camera Preview & GPU Overlays --------------------------

void me_viewport_set_size(MercuryEditorContext* ctx, int width, int height) {
  if (!ctx || !ctx->scene || width <= 0 || height <= 0) return;
  ctx->scene->SetSceneViewportSize(
      {static_cast<float>(width), static_cast<float>(height)});
}

size_t me_viewport_copy_pixels(MercuryEditorContext* ctx, int swap_rb,
                               int* out_w, int* out_h, uint64_t* out_frame_id,
                               uint8_t* dst, size_t dst_cap) {
  return me_viewport_copy_pixels_direct(ctx, 0, swap_rb, out_w, out_h,
                                        out_frame_id, dst, dst_cap);
}

size_t me_viewport_copy_pixels_direct(MercuryEditorContext* ctx,
                                      uint64_t last_frame_id, int swap_rb,
                                      int* out_w, int* out_h,
                                      uint64_t* out_frame_id, uint8_t* dst,
                                      size_t dst_cap) {
  if (!ctx || !ctx->scene) return 0;
  auto* host = ctx->scene->GetRenderHost();
  if (!host) return 0;
  int w = 0;
  int h = 0;
  uint64_t fid = 0;
  const size_t n = host->CopyScenePixelsDirect(last_frame_id, swap_rb != 0, w,
                                               h, &fid, dst, dst_cap);
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
  if (out_frame_id) *out_frame_id = fid;
  return n;
}

void* me_viewport_acquire_macos_surface(MercuryEditorContext* ctx,
                                        uint64_t last_frame_id, int* out_w,
                                        int* out_h, uint64_t* out_frame_id) {
  if (out_w) *out_w = 0;
  if (out_h) *out_h = 0;
  if (out_frame_id) *out_frame_id = 0;
  if (!ctx || !ctx->scene) return nullptr;
  auto* host = ctx->scene->GetRenderHost();
  if (!host) return nullptr;
  const uint64_t latest = host->SceneFrameId();
  if (latest == 0 || (last_frame_id != 0 && latest == last_frame_id)) {
    return nullptr;
  }
  int w = 0;
  int h = 0;
  uint64_t fid = 0;
  void* surface = host->AcquireSceneSurfaceMacOS(w, h, &fid);
  if (!surface) return nullptr;
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
  if (out_frame_id) *out_frame_id = fid;
  return surface;
}

size_t me_preview_copy_pixels(MercuryEditorContext* ctx, int req_w, int req_h,
                              int swap_rb, int* out_w, int* out_h,
                              uint64_t* out_frame_id, char* label_buf,
                              size_t label_cap, uint8_t* dst, size_t dst_cap) {
  return me_preview_copy_pixels_direct(ctx, req_w, req_h, 0, swap_rb, out_w,
                                       out_h, out_frame_id, label_buf,
                                       label_cap, dst, dst_cap);
}

size_t me_preview_copy_pixels_direct(MercuryEditorContext* ctx, int req_w,
                                     int req_h, uint64_t last_frame_id,
                                     int swap_rb, int* out_w, int* out_h,
                                     uint64_t* out_frame_id, char* label_buf,
                                     size_t label_cap, uint8_t* dst,
                                     size_t dst_cap) {
  if (!ctx || !ctx->scene) return 0;
  ctx->preview_requested = true;
  const auto info = ctx->scene->UpdatePreviewCamera(req_w, req_h);
  if (label_buf && label_cap > 0) {
    const size_t n = std::min(label_cap - 1, info.label.size());
    std::memcpy(label_buf, info.label.data(), n);
    label_buf[n] = '\0';
  }
  auto* host = ctx->scene->GetRenderHost();
  if (!host) return 0;
  int w = 0;
  int h = 0;
  uint64_t fid = 0;
  const size_t n = host->CopyPreviewPixelsDirect(last_frame_id, swap_rb != 0, w,
                                                 h, &fid, dst, dst_cap);
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
  if (out_frame_id) *out_frame_id = fid;
  return n;
}

void me_viewport_mouse_down(MercuryEditorContext* ctx, float x, float y,
                            int button, int alt_down) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->OnViewportMouseDown({x, y}, button, alt_down != 0);
}

void me_viewport_mouse_drag(MercuryEditorContext* ctx, float x, float y,
                            int ctrl_snap) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->OnViewportMouseDrag({x, y}, ctrl_snap != 0);
}

void me_viewport_mouse_up(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->OnViewportMouseUp();
}

void me_viewport_mouse_hover(MercuryEditorContext* ctx, float x, float y,
                             int hovered, int alt_down, int right_down) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UpdateHoveredHandle({x, y}, hovered != 0, alt_down != 0,
                                  right_down != 0);
}

void me_viewport_wheel(MercuryEditorContext* ctx, float wheel_steps, float x,
                       float y) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->OnViewportWheel(wheel_steps, {x, y});
}

void me_viewport_navigate(MercuryEditorContext* ctx, float dx, float dy,
                          int left_down, int right_down, int middle_down,
                          int wasdqe_mask, int shift_down, float dt) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UpdateViewportNavigation({dx, dy}, left_down != 0,
                                       right_down != 0, middle_down != 0,
                                       wasdqe_mask, shift_down != 0, dt);
}

size_t me_viewport_build_overlays(MercuryEditorContext* ctx, float mouse_x,
                                  float mouse_y, int hovered, int alt_down,
                                  int right_down, const MeOverlayCmd** out_cmds,
                                  const char** out_text_buf,
                                  size_t* out_text_len) {
  if (!ctx || !ctx->scene) {
    if (out_cmds) *out_cmds = nullptr;
    if (out_text_buf) *out_text_buf = nullptr;
    if (out_text_len) *out_text_len = 0;
    return 0;
  }
  ctx->overlay_canvas.Clear();
  ctx->scene->RenderOverlays(ctx->overlay_canvas, {mouse_x, mouse_y},
                             hovered != 0, alt_down != 0, right_down != 0);
  const auto& cmds = ctx->overlay_canvas.Commands();
  const auto& text = ctx->overlay_canvas.TextBuffer();
  if (out_cmds) *out_cmds = cmds.empty() ? nullptr : cmds.data();
  if (out_text_buf) *out_text_buf = text.empty() ? nullptr : text.data();
  if (out_text_len) *out_text_len = text.size();
  return cmds.size();
}

// --- UI Builder (.uxml / .uss) ----------------------------------------------

char* me_ui_get_state_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("{\"open\":false}");
  auto& ub = ctx->scene->UIBuilderRef();
  const auto uxml_files =
      ctx->scene->ListProjectFiles({std::string(Mercury::kUxmlExtension)});
  const auto uss_files =
      ctx->scene->ListProjectFiles({std::string(Mercury::kUssExtension)});

  json library = json::array();
  for (const auto* t : Mercury::UI::UxmlFactoryRegistry::Instance().Types()) {
    if (!t) continue;
    library.push_back({{"name", t->name}, {"category", t->category}});
  }

  if (!ub.IsOpen()) {
    json out = {
        {"open", false},
        {"uxml_files", uxml_files},
        {"uss_files", uss_files},
        {"library", library},
    };
    return AllocCString(out.dump());
  }

  // Sheets & rules
  json sheets = json::array();
  for (size_t si = 0; si < ub.Sheets().size(); ++si) {
    const auto& se = ub.Sheets()[si];
    json rules = json::array();
    if (se.sheet) {
      for (size_t ri = 0; ri < se.sheet->rules.size(); ++ri) {
        rules.push_back({
            {"index", ri},
            {"selector", se.sheet->rules[ri].SelectorText()},
            {"decl_count", se.sheet->rules[ri].declarations.size()},
        });
      }
    }
    sheets.push_back({
        {"index", si},
        {"src", se.src},
        {"res_path", se.res_path},
        {"dirty", se.dirty},
        {"code", ub.WriteSheet(si)},
        {"rules", rules},
    });
  }

  // Hierarchy
  json hierarchy = json::array();
  if (const auto doc = ub.Doc()) {
    for (size_t i = 0; i < doc->root.children.size(); ++i) {
      std::vector<int> path = {static_cast<int>(i)};
      AppendUiNodes(ub, doc->root.children[i], path, 0, hierarchy);
    }
  }

  // Selection
  const auto sel = ub.CurrentSelection();
  const char* sel_kind = "none";
  if (sel.kind == Mercury::UIBuilder::Selection::Kind::kDocument)
    sel_kind = "document";
  else if (sel.kind == Mercury::UIBuilder::Selection::Kind::kElement)
    sel_kind = "element";
  else if (sel.kind == Mercury::UIBuilder::Selection::Kind::kSelector)
    sel_kind = "selector";

  // Selected element attributes & styles (or selector rule styles)
  json attrs = json::array();
  std::string classes_str;
  std::string sel_type;
  std::string sel_name;
  std::string sel_selector_text;

  Mercury::UI::UxmlNode* node = ub.SelectedNode();
  Mercury::UI::StyleRule* rule = ub.SelectedRule();
  if (node) {
    sel_type = node->type;
    sel_name = node->Name();
    if (const auto* c = node->FindAttribute("class")) classes_str = *c;
    const auto* tinfo =
        Mercury::UI::UxmlFactoryRegistry::Instance().Find(node->type);
    std::vector<std::string> emitted;
    if (tinfo) {
      for (const auto& ad : tinfo->attributes) {
        if (ad.name == "class" || ad.name == "style") continue;
        const auto* cur = node->FindAttribute(ad.name);
        attrs.push_back({
            {"name", ad.name},
            {"value", cur ? *cur : ad.default_value},
            {"default_value", ad.default_value},
            {"is_set", cur != nullptr},
            {"type", UiFieldTypeName(ad.type)},
            {"tooltip", ad.tooltip},
            {"enum_values", ad.enum_values},
        });
        emitted.push_back(ad.name);
      }
    }
    for (const auto& a : node->attributes) {
      if (a.name == "class" || a.name == "style") continue;
      if (std::find(emitted.begin(), emitted.end(), a.name) != emitted.end()) {
        continue;
      }
      attrs.push_back({
          {"name", a.name},
          {"value", a.value},
          {"default_value", ""},
          {"is_set", true},
          {"type", "string"},
          {"tooltip", ""},
          {"enum_values", json::array()},
      });
    }
  } else if (rule) {
    sel_selector_text = rule->SelectorText();
  }

  // UI Builder UX metadata: matching selectors, inline count, rule variables
  json matching_rules = json::array();
  size_t inline_count = 0;
  if (node) {
    inline_count = ub.InlineDeclarations(*node).size();
    if (auto* elem = ub.ElementFor(node)) {
      for (const auto& mr : ub.MatchingSelectors(elem)) {
        matching_rules.push_back({
            {"selector", mr.selector_text},
            {"sheet_file", mr.sheet_file},
            {"sheet_index", mr.sheet_index},
            {"rule_order", mr.rule_order},
            {"tooltip", mr.tooltip},
        });
      }
    }
  }
  json selected_variables = json::array();
  if (rule) {
    for (size_t di = 0; di < rule->declarations.size(); ++di) {
      const auto& d = rule->declarations[di];
      if (d.property.starts_with("--")) {
        selected_variables.push_back({
            {"decl_index", di},
            {"property", d.property},
            {"value", d.value},
        });
      }
    }
  }

  // Resolved style groups
  json style_groups = json::array();
  if (node || rule) {
    std::vector<std::optional<Mercury::UI::StyleValue>> declared;
    std::vector<std::string> declared_text;
    ub.ResolveDeclaredStyles(node, rule, declared, declared_text);
    for (const auto& grp : Mercury::UIBuilder::StyleGroups()) {
      json props = json::array();
      for (const auto pid : grp.properties) {
        const size_t idx = static_cast<size_t>(pid);
        const auto& info = Mercury::UI::GetStylePropertyInfo(pid);
        const bool is_set = idx < declared.size() && declared[idx].has_value();
        std::string val_text =
            (idx < declared_text.size() && !declared_text[idx].empty())
                ? declared_text[idx]
                : (is_set ? Mercury::UI::FormatStyleValue(pid, *declared[idx])
                          : "");
        props.push_back({
            {"name", info.name},
            {"value", val_text},
            {"is_set", is_set},
            {"kind", UiStylePropertyKind(pid)},
            {"keywords", Mercury::UI::StyleKeywords(pid)},
        });
      }
      style_groups.push_back({{"name", grp.name}, {"properties", props}});
    }
  }

  const auto csize = ub.CanvasSize();
  const auto pan = ub.Pan();
  const auto bg = ub.Background();
  const bool is_elem =
      (sel.kind == Mercury::UIBuilder::Selection::Kind::kElement &&
       node != nullptr && !sel.element.empty());
  const bool is_rule =
      (sel.kind == Mercury::UIBuilder::Selection::Kind::kSelector &&
       rule != nullptr);
  json out = {
      {"open", true},
      {"path", ub.path()},
      {"dirty", ub.IsDirty()},
      {"can_undo", ub.CanUndo()},
      {"can_redo", ub.CanRedo()},
      {"preview_mode", ub.PreviewMode()},
      {"canvas_w", csize.x},
      {"canvas_h", csize.y},
      {"zoom", ub.Zoom()},
      {"pan_x", pan.x},
      {"pan_y", pan.y},
      {"bg_r", bg.r},
      {"bg_g", bg.g},
      {"bg_b", bg.b},
      {"bg_a", bg.a},
      {"theme", ub.Theme()},
      {"active_sheet", ub.ActiveSheetIndex()},
      {"uxml_code", ub.WriteUxml()},
      {"uxml_files", uxml_files},
      {"uss_files", uss_files},
      {"library", library},
      {"sheets", sheets},
      {"hierarchy", hierarchy},
      {"selection",
       {{"kind", sel_kind},
        {"element_path", EncodePathCsv(sel.element)},
        {"sheet", sel.sheet},
        {"rule", sel.rule}}},
      {"selected_type", sel_type},
      {"selected_name", sel_name},
      {"selected_classes", classes_str},
      {"selected_selector", sel_selector_text},
      {"selected_inline_count", inline_count},
      {"can_wrap", is_elem},
      {"can_unwrap", is_elem && !node->children.empty()},
      {"can_duplicate", is_elem || is_rule},
      {"can_delete", is_elem || is_rule},
      {"matching_rules", matching_rules},
      {"selected_variables", selected_variables},
      {"attributes", attrs},
      {"style_groups", style_groups},
  };
  return AllocCString(out.dump());
}

int me_ui_open(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return 0;
  return ctx->scene->UIBuilderRef().Open(res_path) ? 1 : 0;
}

void me_ui_close(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().Close();
}

int me_ui_save(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->UIBuilderRef().Save() ? 1 : 0;
}

int me_ui_revert(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  auto& ub = ctx->scene->UIBuilderRef();
  if (!ub.IsOpen()) return 0;
  const std::string p = ub.path();
  return ub.Open(p) ? 1 : 0;
}

void me_ui_undo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().Undo();
}

void me_ui_redo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().Redo();
}

void me_ui_duplicate(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().DuplicateSelected();
}

void me_ui_delete(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().DeleteSelected();
}

void me_ui_set_preview_mode(MercuryEditorContext* ctx, int enabled) {
  if (ctx && ctx->scene)
    ctx->scene->UIBuilderRef().SetPreviewMode(enabled != 0);
}

void me_ui_set_canvas_size(MercuryEditorContext* ctx, int w, int h, int fit) {
  if (ctx && ctx->scene && w > 0 && h > 0) {
    ctx->scene->UIBuilderRef().SetCanvasSize({w, h}, fit != 0);
  }
}

void me_ui_fit(MercuryEditorContext* ctx, float vw, float vh) {
  if (ctx && ctx->scene && vw > 1.0f && vh > 1.0f) {
    ctx->scene->UIBuilderRef().FitToViewport({vw, vh});
  }
}

void me_ui_reset_zoom(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().ResetZoom1To1();
}

void me_ui_set_theme(MercuryEditorContext* ctx, const char* theme_res_path) {
  if (ctx && ctx->scene && theme_res_path) {
    ctx->scene->UIBuilderRef().SetTheme(theme_res_path);
  }
}

void me_ui_select_document(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  Mercury::UIBuilder::Selection sel;
  sel.kind = Mercury::UIBuilder::Selection::Kind::kDocument;
  ctx->scene->UIBuilderRef().Select(sel);
}

void me_ui_select_element(MercuryEditorContext* ctx, const char* path_csv) {
  if (!ctx || !ctx->scene) return;
  Mercury::UIBuilder::Selection sel;
  sel.kind = Mercury::UIBuilder::Selection::Kind::kElement;
  sel.element = ParsePathCsv(path_csv);
  ctx->scene->UIBuilderRef().Select(sel);
}

void me_ui_select_selector(MercuryEditorContext* ctx, int sheet_idx,
                           int rule_idx) {
  if (!ctx || !ctx->scene) return;
  Mercury::UIBuilder::Selection sel;
  sel.kind = Mercury::UIBuilder::Selection::Kind::kSelector;
  sel.sheet = sheet_idx;
  sel.rule = rule_idx;
  ctx->scene->UIBuilderRef().SetActiveSheet(sheet_idx);
  ctx->scene->UIBuilderRef().Select(sel);
}

void me_ui_add_element(MercuryEditorContext* ctx, const char* type_name,
                       const char* parent_path_csv) {
  if (!ctx || !ctx->scene || !type_name) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (!ub.IsOpen()) return;
  std::vector<int> parent = ParsePathCsv(parent_path_csv);
  int insert_idx = -1;
  if (parent.empty() && (!parent_path_csv || parent_path_csv[0] == '\0') &&
      ub.CurrentSelection().kind ==
          Mercury::UIBuilder::Selection::Kind::kElement &&
      !ub.CurrentSelection().element.empty()) {
    const auto sel_path = ub.CurrentSelection().element;
    if (auto* sel_node = ub.NodeAt(sel_path);
        sel_node && !Mercury::UIBuilder::IsContainerType(sel_node->type)) {
      // Smart insert: adding a control while a leaf control is selected
      // inserts as the next sibling instead of nesting inside a Label/Button.
      parent.assign(sel_path.begin(), sel_path.end() - 1);
      insert_idx = sel_path.back() + 1;
    } else {
      parent = sel_path;
    }
  }
  auto* parent_node = parent.empty() ? &ub.Doc()->root : ub.NodeAt(parent);
  if (insert_idx < 0) {
    insert_idx =
        parent_node ? static_cast<int>(parent_node->children.size()) : 0;
  }
  ub.InsertNode(parent, insert_idx, ub.NewNode(type_name));
}

void me_ui_wrap_element(MercuryEditorContext* ctx, const char* path_csv) {
  if (!ctx || !ctx->scene) return;
  const auto path = ParsePathCsv(path_csv);
  if (!path.empty()) ctx->scene->UIBuilderRef().WrapInVisualElement(path);
}

void me_ui_unwrap_element(MercuryEditorContext* ctx, const char* path_csv) {
  if (!ctx || !ctx->scene) return;
  const auto path = ParsePathCsv(path_csv);
  if (!path.empty()) ctx->scene->UIBuilderRef().UnwrapElement(path);
}

void me_ui_set_attribute(MercuryEditorContext* ctx, const char* name,
                         const char* value) {
  if (!ctx || !ctx->scene || !name || !value) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (auto* node = ub.SelectedNode()) {
    std::string def;
    if (const auto* t =
            Mercury::UI::UxmlFactoryRegistry::Instance().Find(node->type)) {
      for (const auto& ad : t->attributes) {
        if (ad.name == name) {
          def = ad.default_value;
          break;
        }
      }
    }
    ub.SetAttribute(*node, name, value, def, false);
  }
}

void me_ui_set_classes(MercuryEditorContext* ctx, const char* classes_ws) {
  if (!ctx || !ctx->scene || !classes_ws) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (auto* node = ub.SelectedNode()) {
    std::vector<std::string> classes;
    std::istringstream iss(classes_ws);
    std::string tok;
    while (iss >> tok) classes.push_back(tok);
    ub.SetClassList(*node, classes);
  }
}

void me_ui_set_style(MercuryEditorContext* ctx, const char* property,
                     const char* value) {
  if (!ctx || !ctx->scene || !property || !value) return;
  auto& ub = ctx->scene->UIBuilderRef();
  ub.SetStyle(ub.SelectedNode(), ub.SelectedRule(), property, value, false);
}

void me_ui_unset_style(MercuryEditorContext* ctx, const char* property) {
  if (!ctx || !ctx->scene || !property) return;
  auto& ub = ctx->scene->UIBuilderRef();
  ub.UnsetStyle(ub.SelectedNode(), ub.SelectedRule(), property);
}

int me_ui_add_sheet(MercuryEditorContext* ctx, const char* src) {
  if (!ctx || !ctx->scene || !src) return -1;
  return ctx->scene->UIBuilderRef().AddSheet(src);
}

int me_ui_create_sheet(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return -1;
  return ctx->scene->UIBuilderRef().CreateNewSheetNextToDoc();
}

void me_ui_remove_sheet(MercuryEditorContext* ctx, int sheet_idx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().RemoveSheet(sheet_idx);
}

int me_ui_add_rule(MercuryEditorContext* ctx, const char* selector_text) {
  if (!ctx || !ctx->scene || !selector_text) return 0;
  return ctx->scene->UIBuilderRef().AddRuleToActiveSheet(selector_text) ? 1 : 0;
}

void me_ui_delete_rule(MercuryEditorContext* ctx, int sheet_idx, int rule_idx) {
  if (ctx && ctx->scene) {
    ctx->scene->UIBuilderRef().DeleteRule(sheet_idx, rule_idx);
  }
}

void me_ui_update_preview(MercuryEditorContext* ctx, float dt) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UIBuilderRef().UpdatePreview(ctx->scene->GetRenderHost(), dt);
}

size_t me_ui_copy_pixels(MercuryEditorContext* ctx, int swap_rb, int* out_w,
                         int* out_h, uint64_t* out_frame_id, uint8_t* dst,
                         size_t dst_cap) {
  return me_ui_copy_pixels_direct(ctx, 0, swap_rb, out_w, out_h, out_frame_id,
                                  dst, dst_cap);
}

size_t me_ui_copy_pixels_direct(MercuryEditorContext* ctx,
                                uint64_t last_frame_id, int swap_rb, int* out_w,
                                int* out_h, uint64_t* out_frame_id,
                                uint8_t* dst, size_t dst_cap) {
  if (!ctx || !ctx->scene) return 0;
  auto* host = ctx->scene->GetRenderHost();
  if (!host) return 0;
  int w = 0;
  int h = 0;
  uint64_t fid = 0;
  const size_t n = host->CopyUIPreviewPixelsDirect(last_frame_id, swap_rb != 0,
                                                   w, h, &fid, dst, dst_cap);
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
  if (out_frame_id) *out_frame_id = fid;
  return n;
}

size_t me_ui_build_overlays(MercuryEditorContext* ctx, float vw, float vh,
                            const MeOverlayCmd** out_cmds,
                            const char** out_text_buf, size_t* out_text_len) {
  if (!ctx || !ctx->scene || !ctx->scene->UIBuilderRef().IsOpen()) {
    if (out_cmds) *out_cmds = nullptr;
    if (out_text_buf) *out_text_buf = nullptr;
    if (out_text_len) *out_text_len = 0;
    return 0;
  }
  auto& ub = ctx->scene->UIBuilderRef();
  ub.FitIfRequested({vw, vh});
  const glm::vec2 origin = ub.ComputeCanvasOrigin({vw, vh});
  ctx->ui_overlay_canvas.Clear();
  ub.RenderCanvasOverlay(ctx->ui_overlay_canvas, origin);
  const auto& cmds = ctx->ui_overlay_canvas.Commands();
  const auto& text = ctx->ui_overlay_canvas.TextBuffer();
  if (out_cmds) *out_cmds = cmds.empty() ? nullptr : cmds.data();
  if (out_text_buf) *out_text_buf = text.empty() ? nullptr : text.data();
  if (out_text_len) *out_text_len = text.size();
  return cmds.size();
}

void me_ui_canvas_mouse_down(MercuryEditorContext* ctx, float lx, float ly,
                             float vw, float vh, int button, int alt_down) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  const glm::vec2 origin = ub.ComputeCanvasOrigin({vw, vh});
  ub.OnCanvasMouseDown({lx, ly}, origin, button, alt_down != 0);
}

void me_ui_canvas_mouse_drag(MercuryEditorContext* ctx, float lx, float ly,
                             float dx, float dy) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UIBuilderRef().OnCanvasMouseDrag({lx, ly}, {dx, dy});
}

void me_ui_canvas_mouse_up(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->UIBuilderRef().OnCanvasMouseUp();
}

int me_ui_canvas_mouse_move(MercuryEditorContext* ctx, float lx, float ly,
                            float vw, float vh) {
  if (!ctx || !ctx->scene) return 0;
  auto& ub = ctx->scene->UIBuilderRef();
  const glm::vec2 origin = ub.ComputeCanvasOrigin({vw, vh});
  return ub.UpdateHoveredElement({lx, ly}, origin) ? 1 : 0;
}

void me_ui_canvas_wheel(MercuryEditorContext* ctx, float delta, int ctrl_down) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UIBuilderRef().OnCanvasWheel(delta, 0.0f, ctrl_down != 0);
}

// UI Builder UX additions
void me_ui_canvas_wheel_ex(MercuryEditorContext* ctx, float delta_y,
                           float delta_x, float lx, float ly, float vw,
                           float vh, int ctrl_down) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (vw > 1.0f && vh > 1.0f) {
    ub.OnCanvasWheel(delta_y, delta_x, ctrl_down != 0, glm::vec2(lx, ly),
                     glm::vec2(vw, vh));
  } else {
    ub.OnCanvasWheel(delta_y, delta_x, ctrl_down != 0);
  }
}

void me_ui_canvas_zoom_by(MercuryEditorContext* ctx, float factor, float lx,
                          float ly, float vw, float vh) {
  if (!ctx || !ctx->scene || factor <= 0.0f) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (vw > 1.0f && vh > 1.0f) {
    ub.ZoomBy(factor, glm::vec2(lx, ly), glm::vec2(vw, vh));
  } else {
    ub.ZoomBy(factor);
  }
}

void me_ui_canvas_double_click(MercuryEditorContext* ctx, float lx, float ly,
                               float vw, float vh) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  const glm::vec2 origin = ub.ComputeCanvasOrigin({vw, vh});
  ub.OnCanvasDoubleClick({lx, ly}, origin);
}

void me_ui_canvas_layout(MercuryEditorContext* ctx, float vw, float vh,
                         float* out_ox, float* out_oy, float* out_draw_w,
                         float* out_draw_h, float* out_zoom, float* out_pan_x,
                         float* out_pan_y) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (vw > 1.0f && vh > 1.0f) ub.FitIfRequested({vw, vh});
  const float zoom = ub.Zoom();
  const auto csize = ub.CanvasSize();
  const auto pan = ub.Pan();
  const glm::vec2 origin = ub.ComputeCanvasOrigin({vw, vh});
  if (out_ox) *out_ox = origin.x;
  if (out_oy) *out_oy = origin.y;
  if (out_draw_w) *out_draw_w = std::round(csize.x * zoom);
  if (out_draw_h) *out_draw_h = std::round(csize.y * zoom);
  if (out_zoom) *out_zoom = zoom;
  if (out_pan_x) *out_pan_x = pan.x;
  if (out_pan_y) *out_pan_y = pan.y;
}

void me_ui_set_background(MercuryEditorContext* ctx, float r, float g, float b,
                          float a) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UIBuilderRef().SetBackground({r, g, b, a});
}

void me_ui_move_element(MercuryEditorContext* ctx, const char* from_csv,
                        const char* parent_csv, int index) {
  if (!ctx || !ctx->scene || !from_csv) return;
  ctx->scene->UIBuilderRef().MoveNode(ParsePathCsv(from_csv),
                                      ParsePathCsv(parent_csv), index);
}

void me_ui_move_sibling(MercuryEditorContext* ctx, const char* path_csv,
                        int delta) {
  if (!ctx || !ctx->scene || !path_csv) return;
  ctx->scene->UIBuilderRef().MoveSibling(ParsePathCsv(path_csv), delta);
}

void me_ui_select_parent(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UIBuilderRef().SelectParent();
}

void me_ui_set_hovered_element(MercuryEditorContext* ctx,
                               const char* path_csv) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (!path_csv || path_csv[0] == '\0') {
    ub.ClearHoveredNode();
    return;
  }
  ub.SetHoveredNode(ub.NodeAt(ParsePathCsv(path_csv)));
}

void me_ui_duplicate_rule(MercuryEditorContext* ctx, int sheet_idx,
                          int rule_idx) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->UIBuilderRef().DuplicateRule(sheet_idx, rule_idx);
}

int me_ui_rename_rule(MercuryEditorContext* ctx, int sheet_idx, int rule_idx,
                      const char* selector_text) {
  if (!ctx || !ctx->scene || !selector_text) return 0;
  auto& ub = ctx->scene->UIBuilderRef();
  if (sheet_idx < 0 || sheet_idx >= static_cast<int>(ub.Sheets().size()))
    return 0;
  auto& rules = ub.Sheets()[sheet_idx].sheet->rules;
  if (rule_idx < 0 || rule_idx >= static_cast<int>(rules.size())) return 0;
  return ub.RenameRule(&rules[rule_idx], sheet_idx, selector_text) ? 1 : 0;
}

char* me_ui_add_rule_checked(MercuryEditorContext* ctx,
                             const char* selector_text) {
  if (!ctx || !ctx->scene || !selector_text)
    return AllocCString("UI Builder is not available");
  std::string err;
  if (ctx->scene->UIBuilderRef().AddRuleToActiveSheet(selector_text, &err)) {
    return AllocCString("");
  }
  if (err.empty()) err = "Invalid selector syntax";
  return AllocCString(err);
}

void me_ui_extract_to_class(MercuryEditorContext* ctx, const char* class_name) {
  if (!ctx || !ctx->scene || !class_name) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (auto* node = ub.SelectedNode()) {
    ub.ExtractInlineStylesToClass(*node, class_name);
  }
}

void me_ui_preview_pointer(MercuryEditorContext* ctx, float lx, float ly,
                           float vw, float vh, int button, int action,
                           float wheel_y, float wheel_x) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (!ub.PreviewMode()) return;
  const glm::vec2 origin = ub.ComputeCanvasOrigin({vw, vh});
  Mercury::UI::UIInputFrame frame;
  frame.pointer = ub.ScreenToCanvas({lx, ly}, origin);
  frame.pointer_inside = true;
  if (action == 1) {
    Mercury::UI::UIInputEvent ev;
    ev.type = Mercury::UI::UIInputEvent::Type::kPointerDown;
    ev.button = button;
    frame.events.push_back(ev);
  } else if (action == 2) {
    Mercury::UI::UIInputEvent ev;
    ev.type = Mercury::UI::UIInputEvent::Type::kPointerUp;
    ev.button = button;
    frame.events.push_back(ev);
  } else if (action == 3) {
    Mercury::UI::UIInputEvent ev;
    ev.type = Mercury::UI::UIInputEvent::Type::kWheel;
    ev.wheel = {wheel_x, wheel_y};
    frame.events.push_back(ev);
  }
  ub.DispatchPreviewInput(frame);
}

void me_ui_preview_key(MercuryEditorContext* ctx, int key_code, int down,
                       int mods, uint32_t character) {
  if (!ctx || !ctx->scene) return;
  auto& ub = ctx->scene->UIBuilderRef();
  if (!ub.PreviewMode()) return;
  Mercury::UI::UIInputFrame frame;
  frame.mouse_available = false;
  if (key_code >= 0) {
    Mercury::UI::UIInputEvent ev;
    ev.type = down ? Mercury::UI::UIInputEvent::Type::kKeyDown
                   : Mercury::UI::UIInputEvent::Type::kKeyUp;
    ev.key = static_cast<Mercury::UI::KeyCode>(key_code);
    ev.modifiers = mods;
    frame.events.push_back(ev);
  }
  if (down && character >= 32) {
    Mercury::UI::UIInputEvent ev;
    ev.type = Mercury::UI::UIInputEvent::Type::kChar;
    ev.character = static_cast<char32_t>(character);
    ev.modifiers = mods;
    frame.events.push_back(ev);
  }
  ub.DispatchPreviewInput(frame);
}
// End UI Builder UX additions

// --- Input Actions (.minput) ------------------------------------------------

char* me_input_get_state_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("{\"open\":false}");
  auto& ia = ctx->scene->InputActionsRef();
  const auto minput_files = ctx->scene->ListProjectFiles(
      {std::string(Mercury::kInputActionsExtension)});
  if (!ia.IsOpen()) {
    json out = {{"open", false}, {"files", minput_files}};
    return AllocCString(out.dump());
  }

  const auto& desc = ia.Desc();
  json actions = json::array();
  for (size_t i = 0; i < desc.actions.size(); ++i) {
    const auto& a = desc.actions[i];
    const char* tname = "button";
    if (a.type == Mercury::InputAction::Type::kValue) tname = "value";
    if (a.type == Mercury::InputAction::Type::kPassThrough)
      tname = "passthrough";
    json comps = json::array();
    for (const auto& c : a.composites) {
      comps.push_back({
          {"up", c.up},
          {"down", c.down},
          {"left", c.left},
          {"right", c.right},
      });
    }
    actions.push_back({
        {"index", i},
        {"map", a.map},
        {"name", a.name},
        {"type", tname},
        {"vector2", a.vector2},
        {"bindings", a.bindings},
        {"composites", comps},
        {"usage", ia.ActionUsageSnippet(static_cast<int>(i))},
    });
  }

  const auto sel = ia.CurrentSelection();
  const char* sel_kind = "none";
  if (sel.kind == Mercury::InputActionsWindow::Selection::Kind::kAction)
    sel_kind = "action";
  else if (sel.kind == Mercury::InputActionsWindow::Selection::Kind::kBinding)
    sel_kind = "binding";
  else if (sel.kind == Mercury::InputActionsWindow::Selection::Kind::kComposite)
    sel_kind = "composite";

  json known = json::array();
  for (auto sv : Mercury::KnownControlPaths()) {
    known.push_back(std::string(sv));
  }

  json out = {
      {"open", true},
      {"path", ia.path()},
      {"dirty", ia.IsDirty()},
      {"can_undo", ia.CanUndo()},
      {"can_redo", ia.CanRedo()},
      {"is_project_actions", ia.IsProjectActions()},
      {"header", desc.header},
      {"class_name", desc.class_name},
      {"header_errors", ia.HeaderErrors()},
      {"maps", desc.maps},
      {"selected_map", ia.SelectedMapIndex()},
      {"actions", actions},
      {"selection",
       {{"kind", sel_kind}, {"action", sel.action}, {"index", sel.index}}},
      {"known_controls", known},
      {"files", minput_files},
  };
  return AllocCString(out.dump());
}

int me_input_open(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return 0;
  return ctx->scene->InputActionsRef().Open(res_path) ? 1 : 0;
}

void me_input_close(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().Close();
}

int me_input_save(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->InputActionsRef().Save() ? 1 : 0;
}

void me_input_undo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().Undo();
}

void me_input_redo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().Redo();
}

void me_input_set_as_project(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().SetAsProjectActions();
}

int me_input_write_header(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->InputActionsRef().WriteHeader() ? 1 : 0;
}

void me_input_select_map(MercuryEditorContext* ctx, int index) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().SelectMap(index);
}

int me_input_add_map(MercuryEditorContext* ctx, const char* name) {
  if (!ctx || !ctx->scene) return -1;
  return ctx->scene->InputActionsRef().AddMap(name ? name : "");
}

void me_input_delete_map(MercuryEditorContext* ctx, const char* name) {
  if (ctx && ctx->scene && name) ctx->scene->InputActionsRef().DeleteMap(name);
}

void me_input_select(MercuryEditorContext* ctx, int kind, int action_idx,
                     int sub_idx) {
  if (!ctx || !ctx->scene) return;
  Mercury::InputActionsWindow::Selection sel;
  using K = Mercury::InputActionsWindow::Selection::Kind;
  sel.kind = kind == 1   ? K::kAction
             : kind == 2 ? K::kBinding
             : kind == 3 ? K::kComposite
                         : K::kNone;
  sel.action = action_idx;
  sel.index = sub_idx;
  ctx->scene->InputActionsRef().Select(sel);
}

int me_input_add_action(MercuryEditorContext* ctx, const char* map_name) {
  if (!ctx || !ctx->scene || !map_name) return -1;
  return ctx->scene->InputActionsRef().AddAction(map_name);
}

int me_input_add_binding(MercuryEditorContext* ctx, int action_idx) {
  if (!ctx || !ctx->scene) return -1;
  return ctx->scene->InputActionsRef().AddBinding(action_idx);
}

int me_input_add_composite(MercuryEditorContext* ctx, int action_idx) {
  if (!ctx || !ctx->scene) return -1;
  return ctx->scene->InputActionsRef().AddComposite(action_idx);
}

void me_input_delete_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().DeleteSelected();
}

void me_input_duplicate_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->InputActionsRef().DuplicateSelected();
}

void me_input_set_action_name(MercuryEditorContext* ctx, int action_idx,
                              const char* name) {
  if (ctx && ctx->scene && name) {
    ctx->scene->InputActionsRef().SetActionName(action_idx, name, true);
  }
}

void me_input_set_action_type(MercuryEditorContext* ctx, int action_idx,
                              int type_id) {
  if (!ctx || !ctx->scene) return;
  using T = Mercury::InputAction::Type;
  const T t = type_id == 1   ? T::kValue
              : type_id == 2 ? T::kPassThrough
                             : T::kButton;
  ctx->scene->InputActionsRef().SetActionType(action_idx, t);
}

void me_input_set_action_vector2(MercuryEditorContext* ctx, int action_idx,
                                 int vector2) {
  if (ctx && ctx->scene) {
    ctx->scene->InputActionsRef().SetActionVector2(action_idx, vector2 != 0);
  }
}

void me_input_set_binding_path(MercuryEditorContext* ctx, int action_idx,
                               int binding_idx, const char* path) {
  if (ctx && ctx->scene && path) {
    ctx->scene->InputActionsRef().SetBindingPath(action_idx, binding_idx, path,
                                                 false);
  }
}

void me_input_set_composite_part_path(MercuryEditorContext* ctx, int action_idx,
                                      int composite_idx, int part, int idx,
                                      const char* path) {
  if (ctx && ctx->scene && path) {
    ctx->scene->InputActionsRef().SetCompositePartPath(
        action_idx, composite_idx, part, idx, path, false);
  }
}

void me_input_add_composite_part_path(MercuryEditorContext* ctx, int action_idx,
                                      int composite_idx, int part) {
  if (ctx && ctx->scene) {
    ctx->scene->InputActionsRef().AddCompositePartPath(action_idx,
                                                       composite_idx, part);
  }
}

void me_input_remove_composite_part_path(MercuryEditorContext* ctx,
                                         int action_idx, int composite_idx,
                                         int part, int idx) {
  if (ctx && ctx->scene) {
    ctx->scene->InputActionsRef().RemoveCompositePartPath(
        action_idx, composite_idx, part, idx);
  }
}

void me_input_set_generate_header(MercuryEditorContext* ctx, int enabled) {
  if (ctx && ctx->scene) {
    ctx->scene->InputActionsRef().SetGenerateHeader(enabled != 0);
  }
}

void me_input_set_class_name(MercuryEditorContext* ctx,
                             const char* class_name) {
  if (ctx && ctx->scene && class_name) {
    ctx->scene->InputActionsRef().SetClassName(class_name, false);
  }
}

void me_input_set_header_path(MercuryEditorContext* ctx,
                              const char* header_path) {
  if (ctx && ctx->scene && header_path) {
    ctx->scene->InputActionsRef().SetHeaderPath(header_path, false);
  }
}

// --- Animator Controller (.manim) -------------------------------------------

char* me_anim_get_state_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("{\"open\":false}");
  auto& aw = ctx->scene->AnimatorRef();
  const auto files =
      ctx->scene->ListProjectFiles({std::string(Mercury::kAnimatorExtension)});
  const auto models =
      ctx->scene->ListProjectFiles({".obj", ".glb", ".gltf", ".fbx"});
  if (!aw.IsOpen()) {
    json out = {{"open", false}, {"files", files}, {"models", models}};
    return AllocCString(out.dump());
  }

  const auto& ctrl = aw.Controller();
  json params = json::array();
  for (size_t i = 0; i < ctrl.Parameters().size(); ++i) {
    const auto& p = ctrl.Parameters()[i];
    params.push_back({
        {"index", i},
        {"name", p.name},
        {"type", Mercury::AnimatorWindow::ParamTypeLabel(p.type)},
        {"default", p.default_value},
    });
  }

  json layers = json::array();
  for (size_t i = 0; i < ctrl.Layers().size(); ++i) {
    const auto& l = ctrl.Layers()[i];
    layers.push_back({
        {"index", i},
        {"name", l.name},
        {"weight", l.weight},
        {"additive", l.additive},
        {"default_state", l.default_state},
        {"state_count", l.states.size()},
    });
  }

  const int li = aw.SelectedLayerIndex();
  json states = json::array();
  json transitions = json::array();
  glm::vec2 entry_pos = aw.EntryPos(li);
  glm::vec2 any_pos = aw.AnyStatePos(li);
  int default_state = 0;
  if (const auto* layer = aw.SelectedLayer()) {
    default_state = layer->default_state;
    for (size_t i = 0; i < layer->states.size(); ++i) {
      const auto& st = layer->states[i];
      const glm::vec2 pos = aw.StatePos(li, static_cast<int>(i));
      states.push_back({
          {"index", i},
          {"name", st.name},
          {"clip", st.clip},
          {"speed", st.speed},
          {"blend", Mercury::AnimatorWindow::BlendModeLabel(st.blend)},
          {"is_default", static_cast<int>(i) == layer->default_state},
          {"x", pos.x},
          {"y", pos.y},
      });
    }
    for (size_t i = 0; i < layer->transitions.size(); ++i) {
      const auto& tr = layer->transitions[i];
      json conds = json::array();
      for (size_t ci = 0; ci < tr.conditions.size(); ++ci) {
        const auto& cd = tr.conditions[ci];
        conds.push_back({
            {"index", ci},
            {"parameter", cd.parameter},
            {"mode", Mercury::AnimatorWindow::ConditionModeLabel(cd.mode)},
            {"threshold", cd.threshold},
        });
      }
      transitions.push_back({
          {"index", i},
          {"from", tr.from},
          {"to", tr.to},
          {"duration", tr.duration},
          {"fixed_duration", tr.fixed_duration},
          {"offset", tr.offset},
          {"has_exit_time", tr.has_exit_time},
          {"exit_time", tr.exit_time},
          {"conditions", conds},
      });
    }
  }

  const auto sel = aw.CurrentSelection();
  const char* sel_kind = "none";
  switch (sel.kind) {
    case Mercury::AnimatorWindow::Selection::Kind::kState:
      sel_kind = "state";
      break;
    case Mercury::AnimatorWindow::Selection::Kind::kTransition:
      sel_kind = "transition";
      break;
    case Mercury::AnimatorWindow::Selection::Kind::kEntry:
      sel_kind = "entry";
      break;
    case Mercury::AnimatorWindow::Selection::Kind::kAnyState:
      sel_kind = "any_state";
      break;
    default:
      break;
  }

  json out = {
      {"open", true},
      {"path", aw.path()},
      {"dirty", aw.IsDirty()},
      {"can_undo", aw.CanUndo()},
      {"can_redo", aw.CanRedo()},
      {"model", ctrl.GetModel()},
      {"root_motion_node", ctrl.GetRootMotionNode()},
      {"loop_all", ctrl.LoopAll()},
      {"available_clips", aw.AvailableClips()},
      {"available_nodes", aw.AvailableNodes()},
      {"warnings", aw.Warnings()},
      {"parameters", params},
      {"layers", layers},
      {"selected_layer", li},
      {"default_state", default_state},
      {"entry_pos", {entry_pos.x, entry_pos.y}},
      {"any_state_pos", {any_pos.x, any_pos.y}},
      {"states", states},
      {"transitions", transitions},
      {"selection", {{"kind", sel_kind}, {"index", sel.index}}},
      {"files", files},
      {"models", models},
  };
  return AllocCString(out.dump());
}

int me_anim_open(MercuryEditorContext* ctx, const char* res_path) {
  if (!ctx || !ctx->scene || !res_path) return 0;
  return ctx->scene->AnimatorRef().Open(res_path) ? 1 : 0;
}

void me_anim_close(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().Close();
}

int me_anim_save(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->AnimatorRef().Save() ? 1 : 0;
}

void me_anim_undo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().Undo();
}

void me_anim_redo(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().Redo();
}

void me_anim_auto_layout(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.AutoLayout(aw.SelectedLayerIndex());
}

void me_anim_set_model(MercuryEditorContext* ctx, const char* model_res) {
  if (ctx && ctx->scene && model_res) {
    ctx->scene->AnimatorRef().SetModel(model_res);
  }
}

void me_anim_set_loop_all(MercuryEditorContext* ctx, int loop_all) {
  if (ctx && ctx->scene) {
    ctx->scene->AnimatorRef().SetLoopAll(loop_all != 0);
  }
}

void me_anim_select_layer(MercuryEditorContext* ctx, int layer_idx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().SelectLayer(layer_idx);
}

int me_anim_add_layer(MercuryEditorContext* ctx, const char* name) {
  if (!ctx || !ctx->scene) return -1;
  return ctx->scene->AnimatorRef().AddLayer(name ? name : "");
}

void me_anim_remove_layer(MercuryEditorContext* ctx, int layer_idx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().RemoveLayer(layer_idx);
}

void me_anim_set_layer_weight(MercuryEditorContext* ctx, int layer_idx,
                              float weight) {
  if (ctx && ctx->scene) {
    ctx->scene->AnimatorRef().SetLayerWeight(layer_idx, weight, false);
  }
}

void me_anim_set_layer_additive(MercuryEditorContext* ctx, int layer_idx,
                                int additive) {
  if (ctx && ctx->scene) {
    ctx->scene->AnimatorRef().SetLayerAdditive(layer_idx, additive != 0);
  }
}

int me_anim_add_param(MercuryEditorContext* ctx, int type_id,
                      const char* name) {
  if (!ctx || !ctx->scene) return -1;
  using T = Mercury::AnimatorParameter::Type;
  const T t = type_id == 1   ? T::kInt
              : type_id == 2 ? T::kBool
              : type_id == 3 ? T::kTrigger
                             : T::kFloat;
  return ctx->scene->AnimatorRef().AddParameter(t, name ? name : "");
}

void me_anim_remove_param(MercuryEditorContext* ctx, int param_idx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().RemoveParameter(param_idx);
}

void me_anim_set_param_default(MercuryEditorContext* ctx, int param_idx,
                               float value) {
  if (ctx && ctx->scene) {
    ctx->scene->AnimatorRef().SetParameterDefault(param_idx, value, false);
  }
}

void me_anim_rename_param(MercuryEditorContext* ctx, int param_idx,
                          const char* name) {
  if (ctx && ctx->scene && name) {
    ctx->scene->AnimatorRef().RenameParameter(param_idx, name);
  }
}

void me_anim_select(MercuryEditorContext* ctx, int kind, int index) {
  if (!ctx || !ctx->scene) return;
  Mercury::AnimatorWindow::Selection sel;
  using K = Mercury::AnimatorWindow::Selection::Kind;
  sel.kind = kind == 1   ? K::kState
             : kind == 2 ? K::kTransition
             : kind == 3 ? K::kEntry
             : kind == 4 ? K::kAnyState
                         : K::kNone;
  sel.index = index;
  ctx->scene->AnimatorRef().Select(sel);
}

int me_anim_add_state(MercuryEditorContext* ctx, const char* name, float x,
                      float y) {
  if (!ctx || !ctx->scene) return -1;
  auto& aw = ctx->scene->AnimatorRef();
  return aw.AddState(aw.SelectedLayerIndex(), name ? name : "State", {x, y});
}

void me_anim_delete_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().DeleteSelected();
}

void me_anim_duplicate_selected(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().DuplicateSelected();
}

void me_anim_set_default_state(MercuryEditorContext* ctx, int state_idx) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetDefaultState(aw.SelectedLayerIndex(), state_idx);
}

void me_anim_set_state_pos(MercuryEditorContext* ctx, int state_idx, float x,
                           float y, int coalesced) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetStatePos(aw.SelectedLayerIndex(), state_idx, {x, y}, coalesced != 0);
}

void me_anim_set_state_clip(MercuryEditorContext* ctx, int state_idx,
                            const char* clip) {
  if (!ctx || !ctx->scene || !clip) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetStateClip(aw.SelectedLayerIndex(), state_idx, clip);
}

void me_anim_set_state_speed(MercuryEditorContext* ctx, int state_idx,
                             float speed) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetStateSpeed(aw.SelectedLayerIndex(), state_idx, speed, false);
}

void me_anim_rename_state(MercuryEditorContext* ctx, int state_idx,
                          const char* name) {
  if (!ctx || !ctx->scene || !name) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.RenameState(aw.SelectedLayerIndex(), state_idx, name);
}

int me_anim_add_transition(MercuryEditorContext* ctx, int from_idx,
                           int to_idx) {
  if (!ctx || !ctx->scene) return -1;
  auto& aw = ctx->scene->AnimatorRef();
  return aw.AddTransition(aw.SelectedLayerIndex(), from_idx, to_idx);
}

void me_anim_set_transition_duration(MercuryEditorContext* ctx, int trans_idx,
                                     float duration) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetTransitionDuration(aw.SelectedLayerIndex(), trans_idx, duration, false);
}

void me_anim_set_transition_exit_time(MercuryEditorContext* ctx, int trans_idx,
                                      int has_exit_time, float exit_time) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  const int li = aw.SelectedLayerIndex();
  aw.BeginEdit();
  aw.SetTransitionHasExitTime(li, trans_idx, has_exit_time != 0);
  aw.SetTransitionExitTime(li, trans_idx, exit_time, true);
  aw.CommitEdit();
}

int me_anim_add_condition(MercuryEditorContext* ctx, int trans_idx) {
  if (!ctx || !ctx->scene) return -1;
  auto& aw = ctx->scene->AnimatorRef();
  return aw.AddCondition(aw.SelectedLayerIndex(), trans_idx);
}

void me_anim_remove_condition(MercuryEditorContext* ctx, int trans_idx,
                              int cond_idx) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.RemoveCondition(aw.SelectedLayerIndex(), trans_idx, cond_idx);
}

void me_anim_set_condition(MercuryEditorContext* ctx, int trans_idx,
                           int cond_idx, const char* param, int mode_id,
                           float threshold) {
  if (!ctx || !ctx->scene || !param) return;
  auto& aw = ctx->scene->AnimatorRef();
  const int li = aw.SelectedLayerIndex();
  const auto* layer = aw.SelectedLayer();
  if (!layer || trans_idx < 0 ||
      trans_idx >= static_cast<int>(layer->transitions.size())) {
    return;
  }
  const auto& conds = layer->transitions[trans_idx].conditions;
  if (cond_idx < 0 || cond_idx >= static_cast<int>(conds.size())) return;

  using M = Mercury::AnimatorCondition::Mode;
  const M m = mode_id == 1   ? M::kIfNot
              : mode_id == 2 ? M::kGreater
              : mode_id == 3 ? M::kLess
              : mode_id == 4 ? M::kEquals
              : mode_id == 5 ? M::kNotEqual
                             : M::kIf;

  const bool param_changed = (conds[cond_idx].parameter != param);
  aw.BeginEdit();
  if (param_changed) {
    aw.SetConditionParameter(li, trans_idx, cond_idx, param);
    // Keep caller's requested mode only if it is valid for the new parameter.
    for (const auto& p : aw.Controller().Parameters()) {
      if (p.name == param) {
        if (Mercury::AnimatorWindow::IsModeValidForParam(p.type, m)) {
          aw.SetConditionMode(li, trans_idx, cond_idx, m);
        }
        break;
      }
    }
  } else {
    aw.SetConditionMode(li, trans_idx, cond_idx, m);
  }
  aw.SetConditionThreshold(li, trans_idx, cond_idx, threshold, true);
  aw.CommitEdit();
}

// Animator UX helpers
void me_anim_begin_edit(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().BeginEdit();
}

void me_anim_commit_edit(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->AnimatorRef().CommitEdit();
}

void me_anim_set_entry_pos(MercuryEditorContext* ctx, float x, float y,
                           int coalesced) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetEntryPos(aw.SelectedLayerIndex(), {x, y}, coalesced != 0);
}

void me_anim_set_any_state_pos(MercuryEditorContext* ctx, float x, float y,
                               int coalesced) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetAnyStatePos(aw.SelectedLayerIndex(), {x, y}, coalesced != 0);
}

void me_anim_move_param(MercuryEditorContext* ctx, int param_idx, int delta) {
  if (ctx && ctx->scene) {
    ctx->scene->AnimatorRef().MoveParameter(param_idx, delta);
  }
}

void me_anim_set_param_type(MercuryEditorContext* ctx, int param_idx,
                            int type_id) {
  if (!ctx || !ctx->scene) return;
  using T = Mercury::AnimatorParameter::Type;
  const T t = type_id == 1   ? T::kInt
              : type_id == 2 ? T::kBool
              : type_id == 3 ? T::kTrigger
                             : T::kFloat;
  ctx->scene->AnimatorRef().SetParameterType(param_idx, t);
}

void me_anim_move_layer(MercuryEditorContext* ctx, int layer_idx, int delta) {
  if (ctx && ctx->scene) {
    ctx->scene->AnimatorRef().MoveLayer(layer_idx, delta);
  }
}

void me_anim_remove_state(MercuryEditorContext* ctx, int state_idx) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.RemoveState(aw.SelectedLayerIndex(), state_idx);
}

int me_anim_duplicate_state(MercuryEditorContext* ctx, int state_idx) {
  if (!ctx || !ctx->scene) return -1;
  auto& aw = ctx->scene->AnimatorRef();
  return aw.DuplicateState(aw.SelectedLayerIndex(), state_idx);
}

void me_anim_remove_transition(MercuryEditorContext* ctx, int trans_idx) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.RemoveTransition(aw.SelectedLayerIndex(), trans_idx);
}

void me_anim_move_transition(MercuryEditorContext* ctx, int trans_idx,
                             int delta) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.MoveTransition(aw.SelectedLayerIndex(), trans_idx, delta);
}

void me_anim_set_transition_fixed_duration(MercuryEditorContext* ctx,
                                           int trans_idx, int fixed) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetTransitionFixedDuration(aw.SelectedLayerIndex(), trans_idx, fixed != 0);
}

void me_anim_set_transition_offset(MercuryEditorContext* ctx, int trans_idx,
                                   float offset) {
  if (!ctx || !ctx->scene) return;
  auto& aw = ctx->scene->AnimatorRef();
  aw.SetTransitionOffset(aw.SelectedLayerIndex(), trans_idx, offset, false);
}

// --- Version Control (Git / Lore) -------------------------------------------

char* me_vcs_get_state_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("{\"has_project\":false}");
  auto& mgr = ctx->scene->VcsRef();
  auto* b = mgr.Active();
  if (!b) {
    return AllocCString("{\"has_project\":false,\"is_repo\":false}");
  }
  const auto caps = b->Capabilities();
  json changes = json::array();
  for (const auto& c : b->Changes()) {
    changes.push_back({
        {"code", std::string(1, c.code)},
        {"path", c.path},
        {"section", VcsSectionName(c.section)},
        {"section_id", static_cast<int>(c.section)},
    });
  }
  json branches = json::array();
  for (const auto& br : b->BranchList()) {
    branches.push_back({
        {"name", br.name},
        {"is_current", br.is_current},
        {"is_remote", br.is_remote},
        {"short_id", br.short_id},
    });
  }
  json history = json::array();
  const auto& hist = b->History();
  const size_t max_hist = std::min<size_t>(hist.size(), 60);
  for (size_t i = 0; i < max_hist; ++i) {
    const auto& r = hist[i];
    history.push_back({
        {"id", r.id},
        {"short_id", r.short_id},
        {"author", r.author},
        {"date", r.date},
        {"message", r.message},
    });
  }

  json backends = json::array();
  for (const auto& bk : mgr.Backends()) {
    if (!bk) continue;
    backends.push_back({
        {"id", bk->Id()},
        {"name", bk->DisplayName()},
        {"active", bk.get() == b},
    });
  }
  json tags = json::array();
  for (const auto& t : b->Tags()) {
    tags.push_back({{"name", t.name},
                    {"short_id", t.short_id},
                    {"date", t.date},
                    {"message", t.message}});
  }
  json stashes = json::array();
  for (const auto& st : b->Stashes()) {
    stashes.push_back(
        {{"ref", st.ref}, {"date", st.date}, {"message", st.message}});
  }
  json lfs_rules = json::array();
  for (const auto& lr : b->LfsRules()) {
    lfs_rules.push_back(
        {{"pattern", lr.pattern}, {"lfs", lr.lfs}, {"lockable", lr.lockable}});
  }
  json locks = json::array();
  for (const auto& [lpath, lk] : b->Locks()) {
    locks.push_back({{"path", lpath},
                     {"owner", lk.owner},
                     {"ours", lk.ours},
                     {"locked_at", lk.locked_at}});
  }
  const char* op_state = "none";
  switch (b->OperationState()) {
    case Mercury::VcsOperationState::kMerging:
      op_state = "merging";
      break;
    case Mercury::VcsOperationState::kRebasing:
      op_state = "rebasing";
      break;
    case Mercury::VcsOperationState::kCherryPicking:
      op_state = "cherry_picking";
      break;
    case Mercury::VcsOperationState::kReverting:
      op_state = "reverting";
      break;
    default:
      break;
  }

  json out = {
      {"has_project", mgr.HasProject()},
      {"trusted", mgr.IsProjectTrustedForVcs()},
      {"is_repo", b->IsRepository()},
      {"backend_id", b->Id()},
      {"backend", b->DisplayName()},
      {"backends", backends},
      {"busy", b->IsBusy()},
      {"operation", b->CurrentOperation()},
      {"op_state", op_state},
      {"error", b->LastError()},
      {"branch", b->CurrentBranch()},
      {"sync_summary", b->SyncSummary()},
      {"ahead", b->AheadCount()},
      {"behind", b->BehindCount()},
      {"can_push", b->CanPush()},
      {"cap_fetch", caps.fetch},
      {"cap_pull", caps.pull},
      {"cap_sync", caps.sync},
      {"cap_amend", caps.inline_amend},
      {"cap_branches", caps.branches_tab},
      {"cap_stashes", caps.stashes},
      {"cap_lfs", caps.lfs},
      {"cap_locks", caps.locks},
      {"cap_conflicts", caps.conflicts},
      {"cap_history_ops", caps.history_ops},
      {"all_branches", b->ShowAllBranches()},
      {"lfs_available", b->IsLfsAvailable()},
      {"changes", changes},
      {"branches", branches},
      {"tags", tags},
      {"stashes", stashes},
      {"lfs_rules", lfs_rules},
      {"locks", locks},
      {"history", history},
      {"selected_path", b->SelectedPath()},
      {"diff_lines", b->DiffLines()},
      {"selected_rev_id", b->SelectedRevisionId()},
      {"revision_lines", b->RevisionLines()},
  };
  return AllocCString(out.dump());
}

void me_vcs_trust(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) ctx->scene->VcsRef().TrustProjectAndRefresh();
}

void me_vcs_refresh(MercuryEditorContext* ctx, int include_network) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) {
      b->Refresh(include_network != 0);
    }
  }
}

void me_vcs_fetch(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->Fetch();
  }
}

void me_vcs_pull(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->Pull(false);
  }
}

void me_vcs_sync(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->Sync();
  }
}

void me_vcs_push(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->Push();
  }
}

void me_vcs_stage(MercuryEditorContext* ctx, const char* path) {
  if (ctx && ctx->scene && path) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->Stage({std::string(path)});
  }
}

void me_vcs_stage_all(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->StageAll();
  }
}

void me_vcs_unstage(MercuryEditorContext* ctx, const char* path) {
  if (ctx && ctx->scene && path) {
    if (auto* b = ctx->scene->VcsRef().Active())
      b->Unstage({std::string(path)});
  }
}

void me_vcs_unstage_all(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->UnstageAll();
  }
}

void me_vcs_discard(MercuryEditorContext* ctx, int section, const char* path) {
  if (ctx && ctx->scene && path) {
    if (auto* b = ctx->scene->VcsRef().Active()) {
      Mercury::VcsChange ch;
      ch.section = VcsSectionFromInt(section);
      ch.path = path;
      b->Discard(ch);
    }
  }
}

void me_vcs_commit(MercuryEditorContext* ctx, const char* message, int amend,
                   int then_push) {
  if (ctx && ctx->scene && message) {
    if (auto* b = ctx->scene->VcsRef().Active()) {
      b->Commit(message, amend != 0, then_push != 0);
    }
  }
}

void me_vcs_switch_branch(MercuryEditorContext* ctx, const char* name,
                          int is_remote) {
  if (ctx && ctx->scene && name) {
    if (auto* b = ctx->scene->VcsRef().Active()) {
      b->SwitchBranch(name, is_remote != 0);
    }
  }
}

void me_vcs_select_diff(MercuryEditorContext* ctx, int section,
                        const char* path) {
  if (ctx && ctx->scene && path) {
    if (auto* b = ctx->scene->VcsRef().Active()) {
      Mercury::VcsChange ch;
      ch.section = VcsSectionFromInt(section);
      ch.path = path;
      b->ShowDiff(ch);
    }
  }
}

// --- Flamegraph Profiler ----------------------------------------------------

char* me_prof_get_state_json(MercuryEditorContext* /*ctx*/,
                             uint64_t selected_frame) {
  const auto history = Mercury::Profiler::GetHistory();
  json frames = json::array();
  const Mercury::Profiler::FrameRecord* picked = nullptr;
  for (const auto& f : history) {
    frames.push_back({{"index", f.frame_index}, {"total_ms", f.total_ms}});
    if (selected_frame != 0 && f.frame_index == selected_frame) {
      picked = &f;
    }
  }
  if (!picked && !history.empty()) {
    picked = &history.back();
  }

  json spans = json::array();
  double frame_ms = 0.0;
  uint64_t frame_idx = 0;
  if (picked) {
    frame_ms = picked->total_ms;
    frame_idx = picked->frame_index;
    for (const auto& sp : picked->spans) {
      spans.push_back({
          {"name", sp.name},
          {"category", sp.category},
          {"start_ms", sp.start_us / 1000.0},
          {"duration_ms", sp.duration_us / 1000.0},
          {"depth", sp.depth},
      });
    }
  }

  json out = {
      {"recording", Mercury::Profiler::IsRecording()},
      {"selected_frame", frame_idx},
      {"selected_ms", frame_ms},
      {"frames", frames},
      {"spans", spans},
  };
  return AllocCString(out.dump());
}

void me_prof_set_recording(MercuryEditorContext* /*ctx*/, int enabled) {
  Mercury::Profiler::SetRecording(enabled != 0);
}

void me_prof_clear(MercuryEditorContext* /*ctx*/) {
  Mercury::Profiler::ClearHistory();
}

// --- Preferences, Build & Package, GI, Trust, Migration, Updates, Crashes ---

void me_set_metal_hud(MercuryEditorContext* ctx, int enabled) {
  if (!ctx || !ctx->scene) return;
#if defined(__APPLE__)
  ctx->scene->Settings().show_metal_hud = (enabled != 0);
  ctx->scene->Settings().Save();
#else
  (void)enabled;
#endif
}

char* me_bake_scene_gi_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString(
        json({{"ok", false}, {"error", "No project open."}}).dump());
  }
  auto* host = ctx->scene->GetRenderHost();
  if (!host) {
    return AllocCString(
        json({{"ok", false}, {"error", "Render host unavailable."}}).dump());
  }
  const auto proj = ctx->scene->GetProject();
  const std::string map_res = ctx->scene->GetMapPath();
  if (map_res.empty()) {
    return AllocCString(
        json({{"ok", false}, {"error", "Save the map before baking GI."}})
            .dump());
  }
  fs::path gi_path = proj->Resolve(map_res);
  gi_path.replace_extension(".mgi");
  Mercury::Application::GIBakeResult result{};
  std::string err;
  const bool ok = host->BakeSceneGINow(gi_path.string(), &result, &err);
  if (ok) {
    ctx->scene->ConsoleRef().Info("Baked Scene GI to " + gi_path.string());
  } else {
    ctx->scene->ConsoleRef().Error("GI bake failed: " + err);
  }
  return AllocCString(
      json({{"ok", ok}, {"path", gi_path.string()}, {"error", err}}).dump());
}

char* me_get_preferences_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) return AllocCString("{}");
  const auto& st = ctx->scene->Settings();
  const auto& rpc = ctx->scene->Rpc();
  const auto proj = ctx->scene->GetProject();
  const auto upd = Mercury::EditorUpdater::LoadState();
  json out = {
      {"external_editor", st.external_editor},
      {"console_text_scale", st.console_text_scale},
      {"theme", st.theme},
      {"open_script_after_create", st.open_script_after_create},
      {"show_metal_hud",
#if defined(__APPLE__)
       st.show_metal_hud
#else
       false
#endif
      },
      {"git_executable", st.git_executable},
      {"git_pull_rebase", st.git_pull_rebase},
      {"lore_executable", st.lore_executable},
      {"lore_server", st.lore_server},
      {"vcs_backend", st.vcs_backend},
      {"rpc_enabled", st.rpc_enabled},
      {"rpc_port", st.rpc_port},
      {"rpc_ephemeral", st.rpc_ephemeral},
      {"rpc_allow_edits", st.rpc_allow_edits},
      {"rpc_require_client_approval", st.rpc_require_client_approval},
      {"rpc_review_edits", st.rpc_review_edits},
      {"rpc_review_timeout_secs", st.rpc_review_timeout_secs},
      {"rpc_running", rpc.Running()},
      {"rpc_url", rpc.Url()},
      {"rpc_error", rpc.LastError()},
      {"auto_check_updates", st.auto_check_updates},
      {"update_channel", st.update_channel},
      {"update_check_interval_hours", st.update_check_interval_hours},
      {"update_last_checked", upd.last_checked_at},
      {"update_latest", upd.latest_version},
      {"update_available", upd.editor_update_available},
      {"telemetry_crash_reports", st.telemetry_crash_reports},
      {"telemetry_session_health", st.telemetry_session_health},
      {"telemetry_performance_traces", st.telemetry_performance_traces},
      {"telemetry_product_usage", st.telemetry_product_usage},
      {"privacy_policy_version", st.privacy_policy_version},
      {"current_privacy_policy_version",
       Mercury::Sentry::kCurrentPrivacyPolicyVersion},
      {"privacy_policy_url", std::string(Mercury::Sentry::kPrivacyPolicyUrl)},
      {"sentry_disabled_by_env", Mercury::Sentry::IsDisabledByEnv()},
      {"has_project", proj != nullptr},
      {"game_crash_reporting", proj ? proj->GetCrashReportingEnabled() : false},
      {"game_sentry_dsn", proj ? proj->GetCrashReportingSentryDsn() : ""},
  };
  return AllocCString(out.dump());
}

char* me_save_preferences_json(MercuryEditorContext* ctx,
                               const char* prefs_json) {
  if (!ctx || !ctx->scene || !prefs_json) {
    return AllocCString(
        json({{"ok", false}, {"error", "Invalid arguments."}}).dump());
  }
  json p = json::parse(prefs_json, nullptr, false);
  if (p.is_discarded() || !p.is_object()) {
    return AllocCString(
        json({{"ok", false}, {"error", "Invalid JSON."}}).dump());
  }
  auto& st = ctx->scene->Settings();
  if (p.contains("external_editor"))
    st.external_editor = p["external_editor"].get<std::string>();
  if (p.contains("console_text_scale")) {
    st.console_text_scale =
        std::clamp(p["console_text_scale"].get<int>(),
                   Mercury::EditorSettings::kMinConsoleTextScale,
                   Mercury::EditorSettings::kMaxConsoleTextScale);
  }
  if (p.contains("theme") && p["theme"].is_string()) {
    const std::string t = p["theme"].get<std::string>();
    if (!t.empty()) st.theme = t;
  }
  if (p.contains("open_script_after_create"))
    st.open_script_after_create = p["open_script_after_create"].get<bool>();
#if defined(__APPLE__)
  if (p.contains("show_metal_hud"))
    st.show_metal_hud = p["show_metal_hud"].get<bool>();
#endif
  if (p.contains("git_executable"))
    st.git_executable = p["git_executable"].get<std::string>();
  if (p.contains("git_pull_rebase"))
    st.git_pull_rebase = p["git_pull_rebase"].get<bool>();
  if (p.contains("lore_executable"))
    st.lore_executable = p["lore_executable"].get<std::string>();
  if (p.contains("lore_server"))
    st.lore_server = p["lore_server"].get<std::string>();
  if (p.contains("vcs_backend"))
    st.vcs_backend = p["vcs_backend"].get<std::string>();
  if (p.contains("rpc_enabled")) st.rpc_enabled = p["rpc_enabled"].get<bool>();
  if (p.contains("rpc_port"))
    st.rpc_port = std::clamp(p["rpc_port"].get<int>(), 1024, 65535);
  if (p.contains("rpc_ephemeral"))
    st.rpc_ephemeral = p["rpc_ephemeral"].get<bool>();
  if (p.contains("rpc_allow_edits"))
    st.rpc_allow_edits = p["rpc_allow_edits"].get<bool>();
  if (p.contains("rpc_require_client_approval"))
    st.rpc_require_client_approval =
        p["rpc_require_client_approval"].get<bool>();
  if (p.contains("rpc_review_edits"))
    st.rpc_review_edits = p["rpc_review_edits"].get<bool>();
  if (p.contains("rpc_review_timeout_secs"))
    st.rpc_review_timeout_secs =
        std::clamp(p["rpc_review_timeout_secs"].get<int>(), 5, 3600);
  if (p.contains("auto_check_updates"))
    st.auto_check_updates = p["auto_check_updates"].get<bool>();
  if (p.contains("update_channel"))
    st.update_channel = p["update_channel"].get<std::string>();
  if (p.contains("update_check_interval_hours")) {
    st.update_check_interval_hours =
        std::clamp(p["update_check_interval_hours"].get<int>(), 1, 168);
  }
  if (p.contains("telemetry_crash_reports"))
    st.telemetry_crash_reports = p["telemetry_crash_reports"].get<bool>();
  if (p.contains("telemetry_session_health"))
    st.telemetry_session_health = p["telemetry_session_health"].get<bool>();
  if (p.contains("telemetry_performance_traces"))
    st.telemetry_performance_traces =
        p["telemetry_performance_traces"].get<bool>();
  if (p.contains("telemetry_product_usage"))
    st.telemetry_product_usage = p["telemetry_product_usage"].get<bool>();
  if (p.value("accept_privacy_policy", false)) {
    st.privacy_policy_version = Mercury::Sentry::kCurrentPrivacyPolicyVersion;
  }

  if (auto proj = ctx->scene->GetProject()) {
    bool proj_changed = false;
    if (p.contains("game_crash_reporting")) {
      proj->SetCrashReportingEnabled(p["game_crash_reporting"].get<bool>());
      proj_changed = true;
    }
    if (p.contains("game_sentry_dsn")) {
      const std::string dsn = p["game_sentry_dsn"].get<std::string>();
      if (!dsn.empty() && !Mercury::Sentry::IsValidDsn(dsn)) {
        return AllocCString(
            json({{"ok", false}, {"error", "Invalid Sentry DSN format."}})
                .dump());
      }
      proj->SetCrashReportingSentryDsn(dsn);
      proj_changed = true;
    }
    if (proj_changed) proj->Save();
  }

  const bool saved = st.Save();
  Mercury::Sentry::SetPreferences(st.EffectiveTelemetryPreferences());
  ctx->scene->Rpc().ApplySettings();
  return AllocCString(
      json(
          {{"ok", saved}, {"error", saved ? "" : "Could not write editor.cfg"}})
          .dump());
}

char* me_get_build_config_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString("{\"has_project\":false}");
  }
  const auto proj = ctx->scene->GetProject();
  const auto& st = ctx->scene->Settings();
  const auto def_target = Mercury::ReleaseBuild::DefaultHostTarget();
  const auto meta = Mercury::ReleaseBuild::ResolveMetadata(*proj);
  json out = {
      {"has_project", true},
      {"target", std::string(Mercury::ReleaseBuild::TargetSlug(def_target))},
      {"output_dir", Mercury::ReleaseBuild::DefaultOutput(*proj, def_target)},
      {"pack_size_mb", st.pack_size_mb},
      {"pack_compression", st.pack_compression},
      {"pack_all_files", st.pack_all_files},
      {"create_archive", false},
      {"title", meta.title},
      {"publisher", meta.publisher},
      {"version", meta.version},
      {"bundle_id", meta.bundle_id},
      {"description", meta.description},
      {"icon_path", meta.icon_path},
      {"render_pipeline", proj->GetRenderPipeline()},
      {"web_supported", proj->IsWebExportSupported()},
      {"render_aa", proj->GetRenderAntiAliasing()},
      {"render_fsr", proj->GetRenderFsr()},
      {"render_fsr_quality", proj->GetRenderFsrQuality()},
      {"render_scale", proj->GetRenderScale()},
      {"render_fsr_sharpness", proj->GetRenderFsrSharpness()},
      {"render_gi", proj->GetRenderGiEnabled()},
      {"render_sky", proj->GetRenderProceduralSky()},
      {"render_ao_bent_normals", proj->GetRenderAoBentNormals()},
      {"render_contact_shadows", proj->GetRenderContactShadows()},
      {"render_ssct", proj->GetRenderSsct()},
      {"render_hq_ao", proj->GetRenderHighQualityAo()},
      {"game_crash_reporting", proj->GetCrashReportingEnabled()},
      {"game_sentry_dsn", proj->GetCrashReportingSentryDsn()},
      {"busy", ctx->scene->ReleaseRef().IsBusy()},
  };
  return AllocCString(out.dump());
}

char* me_build_game_config_json(MercuryEditorContext* ctx,
                                const char* config_json) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject() || !config_json) {
    return AllocCString(
        json({{"ok", false}, {"error", "No project open."}}).dump());
  }
  json cfg = json::parse(config_json, nullptr, false);
  if (cfg.is_discarded() || !cfg.is_object()) {
    return AllocCString(
        json({{"ok", false}, {"error", "Invalid build configuration."}})
            .dump());
  }
  auto proj = ctx->scene->GetProject();
  auto& st = ctx->scene->Settings();

  Mercury::ReleaseBuild::Options opts;
  const std::string target_s = cfg.value("target", "macos");
  if (target_s == "linux") {
    opts.target = Mercury::ReleaseBuild::Target::kLinux;
  } else if (target_s == "web") {
    opts.target = Mercury::ReleaseBuild::Target::kWeb;
  } else {
    opts.target = Mercury::ReleaseBuild::Target::kMacOS;
  }

  const int pack_mb = std::max(0, cfg.value("pack_size_mb", st.pack_size_mb));
  opts.max_archive_bytes = static_cast<uint64_t>(pack_mb) * 1024ULL * 1024ULL;
  const std::string comp = cfg.value("pack_compression", st.pack_compression);
  opts.compression = Mercury::EditorScene::PackCompressionFromName(comp);
  opts.pack_all_files = cfg.value("pack_all_files", st.pack_all_files);
  opts.create_archive = cfg.value("create_archive", false);

  st.pack_size_mb = pack_mb;
  st.pack_compression = comp;
  st.pack_all_files = opts.pack_all_files;
  st.Save();

  opts.metadata.title = cfg.value("title", proj->GetPackageTitle());
  opts.metadata.publisher = cfg.value("publisher", proj->GetPackagePublisher());
  opts.metadata.version = cfg.value("version", proj->GetPackageVersion());
  opts.metadata.bundle_id = cfg.value("bundle_id", proj->GetPackageBundleId());
  opts.metadata.description =
      cfg.value("description", proj->GetPackageDescription());
  opts.metadata.icon_path = cfg.value("icon_path", proj->GetPackageIcon());

  proj->SetPackageTitle(opts.metadata.title);
  proj->SetPackagePublisher(opts.metadata.publisher);
  proj->SetPackageVersion(opts.metadata.version);
  proj->SetPackageBundleId(opts.metadata.bundle_id);
  proj->SetPackageDescription(opts.metadata.description);
  proj->SetPackageIcon(opts.metadata.icon_path);

  if (cfg.contains("render_pipeline"))
    proj->SetRenderPipeline(cfg["render_pipeline"].get<std::string>());
  if (cfg.contains("render_aa"))
    proj->SetRenderAntiAliasing(cfg["render_aa"].get<std::string>());
  if (cfg.contains("render_fsr"))
    proj->SetRenderFsr(cfg["render_fsr"].get<bool>());
  if (cfg.contains("render_fsr_quality"))
    proj->SetRenderFsrQuality(cfg["render_fsr_quality"].get<std::string>());
  if (cfg.contains("render_scale"))
    proj->SetRenderScale(cfg["render_scale"].get<float>());
  if (cfg.contains("render_fsr_sharpness"))
    proj->SetRenderFsrSharpness(cfg["render_fsr_sharpness"].get<float>());
  if (cfg.contains("render_gi"))
    proj->SetRenderGiEnabled(cfg["render_gi"].get<bool>());
  if (cfg.contains("render_sky"))
    proj->SetRenderProceduralSky(cfg["render_sky"].get<bool>());
  if (cfg.contains("render_ao_bent_normals"))
    proj->SetRenderAoBentNormals(cfg["render_ao_bent_normals"].get<bool>());
  if (cfg.contains("render_contact_shadows"))
    proj->SetRenderContactShadows(cfg["render_contact_shadows"].get<bool>());
  if (cfg.contains("render_ssct"))
    proj->SetRenderSsct(cfg["render_ssct"].get<bool>());
  if (cfg.contains("render_hq_ao"))
    proj->SetRenderHighQualityAo(cfg["render_hq_ao"].get<bool>());
  if (cfg.contains("game_crash_reporting"))
    proj->SetCrashReportingEnabled(cfg["game_crash_reporting"].get<bool>());
  if (cfg.contains("game_sentry_dsn")) {
    const std::string dsn = cfg["game_sentry_dsn"].get<std::string>();
    if (!dsn.empty() && !Mercury::Sentry::IsValidDsn(dsn)) {
      return AllocCString(
          json({{"ok", false}, {"error", "Invalid Sentry DSN format."}})
              .dump());
    }
    proj->SetCrashReportingSentryDsn(dsn);
  }
  proj->Save();

  const std::string out_dir = cfg.value(
      "output_dir", Mercury::ReleaseBuild::DefaultOutput(*proj, opts.target));
  const bool started = ctx->scene->BuildGame(out_dir, opts);
  return AllocCString(
      json({{"ok", started},
            {"error", started ? "" : "Could not start build (check Console)."}})
          .dump());
}

char* me_get_about_json(MercuryEditorContext* /*ctx*/) {
  const auto info = Mercury::EditorUI::GetEditorVersionInfo();
  json credits = json::array();
  for (const auto& c : Mercury::EditorUI::GetThirdPartyCredits()) {
    credits.push_back(
        {{"name", c.name}, {"license", c.license}, {"notice", c.notice}});
  }
  json out = {
      {"version", info.version},
      {"tag", info.tag},
      {"commit", info.commit},
      {"build_type", info.build_type},
      {"display", Mercury::EditorUI::FormatEditorVersionDisplay(info)},
      {"clipboard", Mercury::EditorUI::FormatEditorVersionClipboardText(info)},
      {"license", "Mozilla Public License 2.0"},
      {"credits", credits},
  };
  return AllocCString(out.dump());
}

char* me_get_updater_state_json(MercuryEditorContext* ctx) {
  const auto st = Mercury::EditorUpdater::LoadState();
  const bool has_cli = !Mercury::EditorUpdater::FindMercuryCli().empty();
  const std::string ch = ctx && ctx->scene
                             ? ctx->scene->Settings().update_channel
                             : std::string("stable");
  json out = {
      {"loaded", st.loaded},
      {"has_cli", has_cli},
      {"channel", st.channel.empty() ? ch : st.channel},
      {"current_version", MERCURY_VERSION_STRING},
      {"latest_version", st.latest_version},
      {"latest_tag", st.latest_tag},
      {"last_checked_at", st.last_checked_at},
      {"release_url", st.release_url},
      {"release_notes", st.release_notes},
      {"editor_update_available", st.editor_update_available},
      {"last_error", st.last_error},
  };
  return AllocCString(out.dump());
}

char* me_launch_update_check_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) {
    return AllocCString(json({{"ok", false}, {"error", "No context."}}).dump());
  }
  std::string err;
  const bool ok =
      Mercury::EditorUpdater::LaunchUpdateCheck(ctx->scene->Settings(), &err);
  return AllocCString(json({{"ok", ok}, {"error", err}}).dump());
}

char* me_launch_update_and_relaunch_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) {
    return AllocCString(json({{"ok", false}, {"error", "No context."}}).dump());
  }
  fs::path mproj;
  if (auto p = ctx->scene->GetProject()) mproj = p->GetFile();
  std::string err;
  const bool ok = Mercury::EditorUpdater::LaunchEditorUpdateAndRelaunch(
      ctx->scene->Settings(), mproj, &err);
  return AllocCString(json({{"ok", ok}, {"error", err}}).dump());
}

char* me_get_crash_reports_json(MercuryEditorContext* /*ctx*/) {
  const auto reports = Mercury::CrashReporter::ListReports(50);
  json arr = json::array();
  for (const auto& r : reports) {
    arr.push_back({
        {"filename", r.filename},
        {"timestamp", r.timestamp},
        {"reason", r.reason},
        {"full_text", r.full_text},
        {"unread", r.unread},
    });
  }
  json out = {
      {"dir", Mercury::CrashReporter::CrashDirectory().string()},
      {"reports", arr},
  };
  return AllocCString(out.dump());
}

void me_mark_crashes_read(MercuryEditorContext* /*ctx*/) {
  Mercury::CrashReporter::MarkAllRead();
}

void me_clear_crash_reports(MercuryEditorContext* /*ctx*/) {
  Mercury::CrashReporter::ClearReports();
}

void me_open_crash_folder(MercuryEditorContext* /*ctx*/) {
  Mercury::os::OpenWithDefaultApp(Mercury::CrashReporter::CrashDirectory());
}

char* me_get_project_trust_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString("{\"has_project\":false}");
  }
  const auto proj = ctx->scene->GetProject();
  const auto& st = ctx->scene->Settings();
  json out = {
      {"has_project", true},
      {"project_name", proj->GetName()},
      {"project_root", proj->GetRoot().string()},
      {"has_decision", st.HasProjectTrustDecision(proj->GetRoot())},
      {"trusted", st.IsProjectTrusted(proj->GetRoot())},
  };
  return AllocCString(out.dump());
}

char* me_set_project_trust_json(MercuryEditorContext* ctx, int trusted) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString(
        json({{"ok", false}, {"error", "No project open."}}).dump());
  }
  std::string err;
  const bool ok = Mercury::EditorUI::SetProjectTrust(
      ctx->scene->Settings(), ctx->scene->GetProject()->GetRoot(), trusted != 0,
      ctx->scene->ConsoleRef(), &err);
  return AllocCString(json({{"ok", ok}, {"error", err}}).dump());
}

char* me_get_migration_plan_json(MercuryEditorContext* ctx, int rewrite_cpp,
                                 int create_backup) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString("{\"has_project\":false}");
  }
  Mercury::ProjectMigrationOptions opts;
  opts.rewrite_cpp_sources = (rewrite_cpp != 0);
  opts.create_backup = (create_backup != 0);
  const auto plan =
      Mercury::PlanProjectMigration(ctx->scene->GetProject()->GetFile(), opts);
  json moves = json::array();
  for (const auto& m : plan.folder_moves) {
    moves.push_back({{"from", m.from_rel}, {"to", m.to_rel}});
  }
  json rewrites = json::array();
  for (const auto& r : plan.file_rewrites) {
    rewrites.push_back({{"path", r.path_before},
                        {"count", r.replacement_count},
                        {"is_cpp", r.is_cpp_source}});
  }
  json out = {
      {"has_project", true},
      {"from_version", plan.from_version},
      {"to_version", plan.to_version},
      {"already_up_to_date", plan.AlreadyUpToDate()},
      {"can_apply", plan.CanApply()},
      {"steps", plan.steps},
      {"folder_moves", moves},
      {"file_rewrites", rewrites},
      {"conflicts", plan.conflicts},
      {"warnings", plan.warnings},
  };
  return AllocCString(out.dump());
}

char* me_apply_migration_json(MercuryEditorContext* ctx, int rewrite_cpp,
                              int create_backup) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) {
    return AllocCString(
        json({{"ok", false}, {"error", "No project open."}}).dump());
  }
  const fs::path mproj = ctx->scene->GetProject()->GetFile();
  const fs::path root = ctx->scene->GetProject()->GetRoot();
  ctx->scene->SaveAllDirty();
  ctx->scene->CloseProject();

  Mercury::ProjectMigrationOptions opts;
  opts.rewrite_cpp_sources = (rewrite_cpp != 0);
  opts.create_backup = (create_backup != 0);
  const auto res = Mercury::ApplyProjectMigration(mproj, opts);
  if (res.ok) {
    ctx->scene->Settings().ClearLayoutMigrationDismissal(root);
    ctx->scene->Settings().Save();
  }
  ctx->scene->OpenProjectOrDirectory(mproj);
  return AllocCString(json({{"ok", res.ok},
                            {"folders_moved", res.folders_moved},
                            {"files_rewritten", res.files_rewritten},
                            {"references_updated", res.references_updated},
                            {"backup_path", res.backup_path.string()},
                            {"error", res.error}})
                          .dump());
}

void me_dismiss_migration(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene || !ctx->scene->GetProject()) return;
  ctx->scene->Settings().DismissLayoutMigration(
      ctx->scene->GetProject()->GetRoot(),
      Mercury::kLatestProjectLayoutVersion);
  ctx->scene->Settings().Save();
}

// --- Extended VCS & Animator Actions ----------------------------------------

void me_vcs_set_backend(MercuryEditorContext* ctx, const char* backend_id) {
  if (ctx && ctx->scene && backend_id) {
    ctx->scene->VcsRef().SetActiveBackend(backend_id, true);
  }
}

void me_vcs_init_git_json(MercuryEditorContext* ctx, const char* opts_json) {
  if (!ctx || !ctx->scene || !opts_json) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  json j = json::parse(opts_json, nullptr, false);
  Mercury::GitInitOptions opts;
  if (j.is_object()) {
    opts.default_branch = j.value("default_branch", "main");
    opts.remote_name = j.value("remote_name", "origin");
    opts.remote_url = j.value("remote_url", "");
    opts.create_gitignore = j.value("create_gitignore", true);
    opts.setup_lfs = j.value("setup_lfs", true);
    opts.lfs_lockable = j.value("lfs_lockable", true);
    opts.lockable_scenes = j.value("lockable_scenes", false);
    opts.initial_commit = j.value("initial_commit", false);
  }
  b->InitializeGit(opts);
}

void me_vcs_init_lore(MercuryEditorContext* ctx, const char* server_url,
                      const char* repo_name) {
  if (!ctx || !ctx->scene) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  Mercury::LoreInitOptions opts;
  opts.server_url = server_url ? server_url : "";
  opts.repo_name = repo_name ? repo_name : "";
  b->InitializeLore(opts);
}

void me_vcs_cancel(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->CancelCurrent();
  }
}

void me_vcs_clear_error(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->ClearError();
  }
}

void me_vcs_op_action(MercuryEditorContext* ctx, const char* action) {
  if (!ctx || !ctx->scene || !action) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string a(action);
  if (a == "continue")
    b->ContinueOperation();
  else if (a == "abort")
    b->AbortOperation();
}

void me_vcs_resolve_conflict(MercuryEditorContext* ctx, const char* path,
                             const char* mode) {
  if (!ctx || !ctx->scene || !path || !mode) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string m(mode);
  if (m == "ours")
    b->ResolveConflictOurs(path);
  else if (m == "theirs")
    b->ResolveConflictTheirs(path);
  else if (m == "resolved")
    b->MarkResolved(path);
}

void me_vcs_branch_action(MercuryEditorContext* ctx, const char* action,
                          const char* name, const char* extra) {
  if (!ctx || !ctx->scene || !action || !name) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string a(action);
  const std::string ex = extra ? extra : "";
  if (a == "create")
    b->CreateBranch(name, ex);
  else if (a == "delete")
    b->DeleteBranch(name, ex == "force");
  else if (a == "rename" && !ex.empty())
    b->RenameBranch(name, ex);
  else if (a == "merge")
    b->MergeBranch(name);
  else if (a == "rebase")
    b->RebaseBranch(name);
}

void me_vcs_tag_action(MercuryEditorContext* ctx, const char* action,
                       const char* name, const char* target) {
  if (!ctx || !ctx->scene || !action) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string a(action);
  const std::string n = name ? name : "";
  const std::string t = target ? target : "";
  if (a == "create" && !n.empty())
    b->CreateTag(n, t);
  else if (a == "delete" && !n.empty())
    b->DeleteTag(n);
  else if (a == "push_all")
    b->PushTags();
}

void me_vcs_stash_action(MercuryEditorContext* ctx, const char* action,
                         const char* arg) {
  if (!ctx || !ctx->scene || !action) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string a(action);
  const std::string s = arg ? arg : "";
  if (a == "push")
    b->StashPush(s, true);
  else if (a == "apply")
    b->StashApply(s);
  else if (a == "pop")
    b->StashPop(s);
  else if (a == "drop")
    b->StashDrop(s);
}

void me_vcs_lfs_action(MercuryEditorContext* ctx, const char* action,
                       const char* arg) {
  if (!ctx || !ctx->scene || !action) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string a(action);
  const std::string s = arg ? arg : "";
  if (a == "install")
    b->InstallLfs();
  else if (a == "presets")
    b->ApplyMercuryLfsPresets(true, false);
  else if (a == "track" && !s.empty())
    b->LfsTrack(s, true);
  else if (a == "untrack" && !s.empty())
    b->LfsUntrack(s);
  else if (a == "pull")
    b->LfsPull();
  else if (a == "fetch")
    b->LfsFetch();
  else if (a == "refresh_locks")
    b->RefreshLocks();
  else if (a == "lock" && !s.empty())
    b->LockPaths({s}, true, false);
  else if (a == "unlock" && !s.empty())
    b->LockPaths({s}, false, false);
  else if (a == "force_unlock" && !s.empty())
    b->LockPaths({s}, false, true);
}

void me_vcs_add_to_gitignore(MercuryEditorContext* ctx, const char* path) {
  if (ctx && ctx->scene && path) {
    if (auto* b = ctx->scene->VcsRef().Active()) b->AddToGitIgnore(path);
  }
}

void me_vcs_show_revision(MercuryEditorContext* ctx, const char* rev_id) {
  if (!ctx || !ctx->scene || !rev_id) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  for (const auto& r : b->History()) {
    if (r.id == rev_id || r.short_id == rev_id) {
      b->ShowRevision(r);
      break;
    }
  }
}

void me_vcs_set_all_branches(MercuryEditorContext* ctx, int show_all) {
  if (ctx && ctx->scene) {
    if (auto* b = ctx->scene->VcsRef().Active()) {
      b->SetShowAllBranches(show_all != 0);
    }
  }
}

void me_vcs_history_action(MercuryEditorContext* ctx, const char* action,
                           const char* rev_id) {
  if (!ctx || !ctx->scene || !action || !rev_id) return;
  auto* b = ctx->scene->VcsRef().Active();
  if (!b) return;
  const std::string a(action);
  if (a == "cherry_pick")
    b->CherryPick(rev_id);
  else if (a == "revert")
    b->RevertCommit(rev_id);
  else if (a == "reset_soft")
    b->ResetToCommit(rev_id, Mercury::VcsResetMode::kSoft);
  else if (a == "reset_mixed")
    b->ResetToCommit(rev_id, Mercury::VcsResetMode::kMixed);
  else if (a == "reset_hard")
    b->ResetToCommit(rev_id, Mercury::VcsResetMode::kHard);
  else if (a == "checkout")
    b->CheckoutCommit(rev_id);
  else if (a == "sync_rev")
    b->Sync(rev_id);
}

void me_anim_set_root_motion_node(MercuryEditorContext* ctx,
                                  const char* node_name) {
  if (ctx && ctx->scene && node_name) {
    ctx->scene->AnimatorRef().SetRootMotionNode(node_name);
  }
}

void me_anim_set_clip_looping(MercuryEditorContext* ctx, const char* clip_name,
                              int loop_on) {
  if (ctx && ctx->scene && clip_name) {
    ctx->scene->AnimatorRef().SetClipLooping(clip_name, loop_on != 0);
  }
}

void me_anim_rename_layer(MercuryEditorContext* ctx, int layer_idx,
                          const char* name) {
  if (ctx && ctx->scene && name) {
    ctx->scene->AnimatorRef().RenameLayer(layer_idx, name);
  }
}

// --- Agent Activity & Checkpoints -------------------------------------------

char* me_get_activity_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) {
    return AllocJson(nlohmann::json{{"entries", nlohmann::json::array()}});
  }
  auto& s = *ctx->scene;
  const auto entries = s.Activity().Entries();
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& e : entries) {
    arr.push_back(nlohmann::json{
        {"seq", e.seq},
        {"time", e.time},
        {"client", e.client},
        {"tool", e.tool},
        {"args_summary", e.args_summary},
        {"ok", e.ok},
        {"mutating", e.mutating},
        {"undo_depth_before", e.undo_depth_before},
        {"undo_depth_after", e.undo_depth_after},
    });
  }
  const auto* vcs = s.VcsRef().Active();
  const bool checkpoints_supported =
      vcs && vcs->SupportsCheckpoints() && vcs->IsRepository();
  return AllocJson(nlohmann::json{
      {"revision", s.Activity().Revision()},
      {"agent_edit_count", s.Activity().AgentEditCount()},
      {"undo_depth", s.UndoDepth()},
      {"last_undo_source", s.LastUndoSource()},
      {"checkpoints_supported", checkpoints_supported},
      {"vcs_backend", vcs ? vcs->DisplayName() : std::string()},
      {"entries", std::move(arr)},
  });
}

void me_clear_activity(MercuryEditorContext* ctx) {
  if (ctx && ctx->scene) {
    ctx->scene->Activity().Clear();
  }
}

char* me_revert_agent_session_json(MercuryEditorContext* ctx,
                                   const char* client) {
  if (!ctx || !ctx->scene) {
    return AllocJson(
        nlohmann::json{{"ok", false}, {"error", "no editor scene"}});
  }
  const auto res =
      ctx->scene->RevertAgentSession(client ? std::string(client) : "");
  return AllocJson(nlohmann::json{
      {"ok", res.ok},
      {"steps_reverted", res.steps_reverted},
      {"client", res.client},
      {"error", res.error},
  });
}

char* me_list_checkpoints_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) {
    return AllocJson(nlohmann::json{
        {"ok", false},
        {"supported", false},
        {"checkpoints", nlohmann::json::array()},
        {"error", "no editor scene"},
    });
  }
  auto* vcs = ctx->scene->VcsRef().Active();
  if (!vcs) {
    return AllocJson(nlohmann::json{
        {"ok", false},
        {"supported", false},
        {"checkpoints", nlohmann::json::array()},
        {"error", "no VCS backend"},
    });
  }
  std::vector<Mercury::VcsCheckpoint> cps;
  std::string err;
  const bool ok = vcs->ListCheckpoints(cps, &err);
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& cp : cps) {
    arr.push_back(nlohmann::json{
        {"name", cp.name},
        {"ref", cp.ref},
        {"commit", cp.commit},
        {"date", cp.date},
        {"message", cp.message},
    });
  }
  return AllocJson(nlohmann::json{
      {"ok", ok},
      {"supported", vcs->SupportsCheckpoints()},
      {"backend", vcs->DisplayName()},
      {"checkpoints", std::move(arr)},
      {"error", err},
  });
}

char* me_create_checkpoint_json(MercuryEditorContext* ctx, const char* label) {
  if (!ctx || !ctx->scene) {
    return AllocJson(
        nlohmann::json{{"ok", false}, {"error", "no editor scene"}});
  }
  auto* vcs = ctx->scene->VcsRef().Active();
  if (!vcs) {
    return AllocJson(
        nlohmann::json{{"ok", false}, {"error", "no VCS backend"}});
  }
  const auto res = vcs->CreateCheckpoint(label ? std::string(label) : "");
  nlohmann::json out{
      {"ok", res.ok},
      {"error", res.error},
  };
  if (res.ok) {
    out["checkpoint"] = nlohmann::json{
        {"name", res.checkpoint.name},       {"ref", res.checkpoint.ref},
        {"commit", res.checkpoint.commit},   {"date", res.checkpoint.date},
        {"message", res.checkpoint.message},
    };
  }
  return AllocJson(out);
}

char* me_restore_checkpoint_json(MercuryEditorContext* ctx, const char* ref) {
  if (!ctx || !ctx->scene || !ref) {
    return AllocJson(
        nlohmann::json{{"ok", false}, {"error", "invalid arguments"}});
  }
  auto* vcs = ctx->scene->VcsRef().Active();
  if (!vcs) {
    return AllocJson(
        nlohmann::json{{"ok", false}, {"error", "no VCS backend"}});
  }
  std::string err;
  const bool ok = vcs->RestoreCheckpoint(ref, &err);
  bool reloaded = false;
  if (ok && !ctx->scene->GetMapPath().empty()) {
    reloaded = ctx->scene->OpenMap(ctx->scene->GetMapPath());
  }
  return AllocJson(nlohmann::json{
      {"ok", ok},
      {"ref", ref},
      {"reloaded_map", reloaded},
      {"error", err},
  });
}

// --- Per-Client Consent & Edit Review (Phase B) -----------------------------

char* me_get_consent_json(MercuryEditorContext* ctx) {
  if (!ctx || !ctx->scene) {
    return AllocJson(nlohmann::json{
        {"pending_approvals", nlohmann::json::array()},
        {"pending_reviews", nlohmann::json::array()},
        {"grants", nlohmann::json::array()},
    });
  }
  auto& s = *ctx->scene;
  const std::filesystem::path proj_root =
      s.GetProject() ? s.GetProject()->GetRoot() : std::filesystem::path{};

  nlohmann::json approvals = nlohmann::json::array();
  for (const auto& a : s.Consent().PendingApprovals()) {
    approvals.push_back(nlohmann::json{
        {"id", a.id},
        {"client", a.client},
        {"first_tool", a.first_tool},
        {"project_root", a.project_root},
        {"created_at", a.created_at},
        {"waiting_calls", a.waiting_calls},
    });
  }

  nlohmann::json reviews = nlohmann::json::array();
  for (const auto& r : s.Consent().PendingReviews()) {
    reviews.push_back(nlohmann::json{
        {"id", r.id},
        {"client", r.client},
        {"tool", r.tool},
        {"summary", r.summary},
        {"diff_json", r.diff_json},
        {"created_at", r.created_at},
    });
  }

  nlohmann::json grants = nlohmann::json::array();
  for (const auto& g : s.Settings().ListRpcClientGrantsForProject(proj_root)) {
    nlohmann::json item{
        {"client", g.client},
        {"scope", Mercury::RpcClientScopeName(g.scope)},
    };
    if (g.review_edits.has_value()) item["review_edits"] = *g.review_edits;
    grants.push_back(std::move(item));
  }

  return AllocJson(nlohmann::json{
      {"revision", s.Consent().Revision()},
      {"require_approval", s.Settings().rpc_require_client_approval},
      {"review_edits", s.Settings().rpc_review_edits},
      {"review_timeout_secs", s.Settings().rpc_review_timeout_secs},
      {"pending_approvals", std::move(approvals)},
      {"pending_reviews", std::move(reviews)},
      {"grants", std::move(grants)},
  });
}

int me_resolve_client_approval(MercuryEditorContext* ctx, const char* client,
                               const char* scope) {
  if (!ctx || !ctx->scene || !client || !scope) return 0;
  auto& s = *ctx->scene;
  const Mercury::RpcClientScope parsed = Mercury::RpcClientScopeFromName(scope);
  const std::filesystem::path proj_root =
      s.GetProject() ? s.GetProject()->GetRoot() : std::filesystem::path{};
  s.Settings().SetRpcClientGrant(proj_root, client, parsed);
  s.Settings().Save();
  return s.Consent().ResolveApproval(client, parsed) ? 1 : 0;
}

int me_resolve_edit_review(MercuryEditorContext* ctx, uint64_t review_id,
                           int accepted, const char* note) {
  if (!ctx || !ctx->scene) return 0;
  return ctx->scene->Consent().ResolveReview(
             review_id, accepted != 0, note ? std::string(note) : std::string())
             ? 1
             : 0;
}

void me_remove_client_grant(MercuryEditorContext* ctx, const char* client) {
  if (!ctx || !ctx->scene || !client) return;
  auto& s = *ctx->scene;
  const std::filesystem::path proj_root =
      s.GetProject() ? s.GetProject()->GetRoot() : std::filesystem::path{};
  s.Settings().RemoveRpcClientGrant(proj_root, client);
  s.Settings().Save();
}

void me_set_review_edits(MercuryEditorContext* ctx, int enabled) {
  if (!ctx || !ctx->scene) return;
  ctx->scene->Settings().rpc_review_edits = (enabled != 0);
  ctx->scene->Settings().Save();
}

}  // extern "C"
