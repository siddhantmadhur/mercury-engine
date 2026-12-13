// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// M5 authoring RPC tools (#538):
//   - wire_event_callback
//   - create_prefab_from_node (extract existing subtree OR build from spec)
//   - preview_ui_document
//   - inspect_or_edit_animator
//   - render_asset_preview

#include <stb/stb_image_write.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "animation/animator_controller.h"
#include "components/components.h"
#include "editor_scene.h"
#include "introspection/introspection.h"
#include "introspection/variant_json.h"
#include "os/filesystem.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/prefab_cache.h"
#include "project/project.h"
#include "properties/render_mesh.h"
#include "rpc/tool_registry.h"
#include "rpc/tools/scene_json.h"
#include "scene/map_scene.h"
#include "scripting/event.h"
#include "scripting/type_registry.h"
#include "serialization/mtext.h"
#include "ui/panel.h"
#include "ui/resources.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"
#include "ui/visual_element.h"

namespace Mercury::rpc {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

ToolResult Error(std::string message, std::string suggestion = {}) {
  json result = {{"error", std::move(message)}};
  if (!suggestion.empty()) result["suggestion"] = std::move(suggestion);
  return ToolResult{false, std::move(result), {}};
}

std::string FirstSuggestion(std::string_view word,
                            const std::vector<std::string>& candidates) {
  auto hits = introspection::Suggest(word, candidates);
  return hits.empty() ? std::string() : hits.front();
}

std::string DidYouMean(const std::string& suggestion) {
  return suggestion.empty()
             ? std::string()
             : std::format(" (did you mean \"{}\"?)", suggestion);
}

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}

bool EncodePng(const std::vector<uint8_t>& rgba, int width, int height,
               std::vector<uint8_t>* out) {
  out->clear();
  auto write_cb = [](void* ctx, void* data, int size) {
    auto* vec = static_cast<std::vector<uint8_t>*>(ctx);
    const auto* bytes = static_cast<const uint8_t*>(data);
    vec->insert(vec->end(), bytes, bytes + size);
  };
  return stbi_write_png_to_func(write_cb, out, width, height, 4, rgba.data(),
                                width * 4) != 0 &&
         !out->empty();
}

std::string NormalizeResPath(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  if (!path.starts_with("res://")) {
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    path = "res://" + path;
  }
  return path;
}

// ==================================================== wire_event_callback ===

bool ConvertEventArgument(const json& arg_json, const std::string& expected_arg,
                          mtext::Variant* out, std::string* error) {
  if (expected_arg.empty()) {
    if (!arg_json.is_null()) {
      *error = "method takes no argument, but an argument was provided";
      return false;
    }
    *out = mtext::Variant{};
    return true;
  }
  if (arg_json.is_null()) {
    *error = std::format("method requires a '{}' argument", expected_arg);
    return false;
  }
  if (expected_arg == "bool") {
    if (!arg_json.is_boolean()) {
      *error = "argument must be a boolean";
      return false;
    }
    *out = mtext::Variant(arg_json.get<bool>());
    return true;
  }
  if (expected_arg == "int") {
    if (!arg_json.is_number_integer()) {
      *error = "argument must be an integer";
      return false;
    }
    *out = mtext::Variant(arg_json.get<int64_t>());
    return true;
  }
  if (expected_arg == "float") {
    if (!arg_json.is_number()) {
      *error = "argument must be a number";
      return false;
    }
    const double v = arg_json.get<double>();
    if (!std::isfinite(v)) {
      *error = "argument must be finite";
      return false;
    }
    *out = mtext::Variant(v);
    return true;
  }
  if (expected_arg == "string") {
    if (!arg_json.is_string()) {
      *error = "argument must be a string";
      return false;
    }
    *out = mtext::Variant(arg_json.get<std::string>());
    return true;
  }
  *error = std::format("unsupported method argument type '{}'", expected_arg);
  return false;
}

json EventCallToJson(const EventCall& call) {
  json j = {
      {"target_path", call.target.path},
      {"component", call.component},
      {"method", call.method},
  };
  if (!call.argument.IsNil()) {
    j["argument"] = introspection::VariantToJson(call.argument);
  }
  return j;
}

ToolResult WireEventCallbackTool(EditorScene& scene, const json& args) {
  scene.RefreshScriptSchemaIfChanged();
  if (!scene.GetProject() || !scene.GetMap().GetRoot()) {
    return Error("no map is open");
  }
  if (!args.contains("source_node")) {
    return Error("source_node is required");
  }
  if (!args.contains("source_component") ||
      !args["source_component"].is_string()) {
    return Error("source_component is required and must be a string");
  }
  if (!args.contains("event_field") || !args["event_field"].is_string()) {
    return Error("event_field is required and must be a string");
  }

  std::string err, suggestion;
  MapNode* source_node =
      ResolveNode(scene, args["source_node"], &err, &suggestion);
  if (!source_node) return Error(err, suggestion);

  const std::string src_comp_name = args["source_component"].get<std::string>();
  const std::string event_field = args["event_field"].get<std::string>();
  const std::string action =
      args.contains("action") && args["action"].is_string()
          ? args["action"].get<std::string>()
          : "add";
  if (action != "add" && action != "remove" && action != "replace" &&
      action != "clear") {
    return Error(std::format(
        "unknown action '{}'; expected add, remove, replace, or clear",
        action));
  }

  ComponentData* src_comp = source_node->FindComponent(src_comp_name);
  if (!src_comp) {
    std::vector<std::string> have;
    for (const auto& c : source_node->components) have.push_back(c.type);
    const std::string sug = FirstSuggestion(src_comp_name, have);
    return Error(
        std::format("source node '{}' has no component '{}'{}",
                    FullNodePath(*source_node), src_comp_name, DidYouMean(sug)),
        sug);
  }

  const auto& registry = TypeRegistry::Instance();
  const ComponentInfo* src_info = registry.FindComponent(src_comp_name);
  if (!src_info) {
    return Error(std::format("component '{}' is not registered in TypeRegistry",
                             src_comp_name));
  }
  const FieldInfo* field_desc = nullptr;
  std::vector<std::string> event_fields;
  for (const auto& f : src_info->fields) {
    if (f.type == FieldType::kEvent) event_fields.push_back(f.name);
    if (f.name == event_field) field_desc = &f;
  }
  if (!field_desc) {
    const std::string sug = FirstSuggestion(event_field, event_fields);
    return Error(std::format("component '{}' has no field '{}'{}",
                             src_comp_name, event_field, DidYouMean(sug)),
                 sug);
  }
  if (field_desc->type != FieldType::kEvent) {
    return Error(std::format("field '{}.{}' is not an Event field",
                             src_comp_name, event_field));
  }

  std::vector<EventCall> calls;
  if (const mtext::Variant* existing = src_comp->properties.Get(event_field)) {
    auto parsed = Event::FromVariant(*existing);
    if (parsed) calls = std::move(*parsed);
  }

  if (action == "clear") {
    scene.CommitEdit();
    scene.BeginEdit();
    src_comp->properties.Remove(event_field);
    scene.MarkChanged(false);
    scene.CommitEdit();
    return ToolResult{true,
                      {{"source_node", FullNodePath(*source_node)},
                       {"source_component", src_comp_name},
                       {"event_field", event_field},
                       {"action", "clear"},
                       {"callbacks", json::array()}},
                      {}};
  }

  // Target validation for add / remove / replace.
  if (!args.contains("target_node")) {
    return Error("target_node is required for action '" + action + "'");
  }
  if (!args.contains("target_component") ||
      !args["target_component"].is_string()) {
    return Error("target_component is required and must be a string");
  }
  if (!args.contains("method") || !args["method"].is_string()) {
    return Error("method is required and must be a string");
  }

  MapNode* target_node =
      ResolveNode(scene, args["target_node"], &err, &suggestion);
  if (!target_node) return Error(err, suggestion);

  const std::string tgt_comp = args["target_component"].get<std::string>();
  const std::string method_name = args["method"].get<std::string>();
  const json arg_json = args.contains("argument") ? args["argument"] : json();

  // Verify target component + method signature compatibility.
  std::vector<std::string> candidate_arg_types;
  if (tgt_comp == "GameObject") {
    if (method_name != "SetActive") {
      return Error(
          std::format("GameObject only exposes callable method 'SetActive' "
                      "(got '{}')",
                      method_name),
          "SetActive");
    }
    candidate_arg_types.push_back("bool");
  } else {
    if (!target_node->FindComponent(tgt_comp)) {
      std::vector<std::string> have = {"GameObject"};
      for (const auto& c : target_node->components) have.push_back(c.type);
      const std::string sug = FirstSuggestion(tgt_comp, have);
      return Error(
          std::format("target node '{}' has no component '{}'{}",
                      FullNodePath(*target_node), tgt_comp, DidYouMean(sug)),
          sug);
    }
    const ComponentInfo* tgt_info = registry.FindComponent(tgt_comp);
    if (!tgt_info) {
      return Error(std::format(
          "target component '{}' is not registered in TypeRegistry", tgt_comp));
    }
    std::vector<std::string> method_names;
    for (const auto& m : tgt_info->methods) {
      method_names.push_back(m.name);
      if (m.name == method_name) candidate_arg_types.push_back(m.arg);
    }
    if (candidate_arg_types.empty()) {
      const std::string sug = FirstSuggestion(method_name, method_names);
      return Error(
          std::format("component '{}' has no reflected callable method '{}'{}",
                      tgt_comp, method_name, DidYouMean(sug)),
          sug);
    }
  }

  mtext::Variant converted_arg;
  std::string last_arg_err;
  bool arg_ok = false;
  for (const auto& expected_arg : candidate_arg_types) {
    if (ConvertEventArgument(arg_json, expected_arg, &converted_arg,
                             &last_arg_err)) {
      arg_ok = true;
      break;
    }
  }
  if (!arg_ok) {
    return Error(std::format("incompatible argument for '{}.{}': {}", tgt_comp,
                             method_name, last_arg_err));
  }

  EventCall new_call;
  new_call.target = NodeRef{target_node->GetPath()};
  new_call.component = tgt_comp;
  new_call.method = method_name;
  new_call.argument = std::move(converted_arg);

  if (action == "replace") {
    calls.clear();
    calls.push_back(std::move(new_call));
  } else if (action == "add") {
    calls.push_back(std::move(new_call));
  } else if (action == "remove") {
    const size_t before = calls.size();
    calls.erase(std::remove_if(calls.begin(), calls.end(),
                               [&](const EventCall& c) {
                                 return c.target.path == new_call.target.path &&
                                        c.component == new_call.component &&
                                        c.method == new_call.method &&
                                        (arg_json.is_null() ||
                                         c.argument == new_call.argument);
                               }),
                calls.end());
    if (calls.size() == before) {
      return Error("no matching callback found to remove");
    }
  }

  scene.CommitEdit();
  scene.BeginEdit();
  if (calls.empty()) {
    src_comp->properties.Remove(event_field);
  } else {
    src_comp->properties.Set(event_field, Event::ToVariant(calls));
  }
  scene.MarkChanged(false);
  scene.CommitEdit();

  json cb_list = json::array();
  for (const auto& c : calls) cb_list.push_back(EventCallToJson(c));
  return ToolResult{true,
                    {{"source_node", FullNodePath(*source_node)},
                     {"source_component", src_comp_name},
                     {"event_field", event_field},
                     {"action", action},
                     {"callbacks", std::move(cb_list)}},
                    {}};
}

// =============================================== create_prefab_from_node ===

bool PopulateSpecNode(const json& spec, Map& map, MapNode* node,
                      const Project* project, std::string* error,
                      std::string* suggestion) {
  if (!spec.is_object()) {
    *error = "spec node must be an object";
    return false;
  }
  if (spec.contains("tag")) {
    if (!spec["tag"].is_string()) {
      *error = "tag must be a string";
      return false;
    }
    node->tag = spec["tag"].get<std::string>();
  }
  if (spec.contains("layer")) {
    if (!spec["layer"].is_number_integer()) {
      *error = "layer must be an integer";
      return false;
    }
    const int layer = spec["layer"].get<int>();
    if (layer < 0 || layer >= 32) {
      *error = "layer must be in 0..31";
      return false;
    }
    node->layer = layer;
  }
  if (spec.contains("active")) {
    if (!spec["active"].is_boolean()) {
      *error = "active must be a boolean";
      return false;
    }
    node->active = spec["active"].get<bool>();
  }

  const auto& registry = TypeRegistry::Instance();
  if (spec.contains("components")) {
    if (!spec["components"].is_array()) {
      *error = "components must be an array";
      return false;
    }
    for (const auto& cjson : spec["components"]) {
      if (!cjson.is_object() || !cjson.contains("type") ||
          !cjson["type"].is_string()) {
        *error = "each component requires a string 'type'";
        return false;
      }
      const std::string type_name = cjson["type"].get<std::string>();
      const ComponentInfo* info = registry.FindComponent(type_name);
      if (!info) {
        std::vector<std::string> names;
        for (const auto* c : registry.Components()) names.push_back(c->name);
        *suggestion = FirstSuggestion(type_name, names);
        *error = std::format("unknown component type '{}'{}", type_name,
                             DidYouMean(*suggestion));
        return false;
      }
      ComponentData comp;
      comp.type = type_name;
      if (cjson.contains("props")) {
        if (!cjson["props"].is_object()) {
          *error = std::format("props for '{}' must be an object", type_name);
          return false;
        }
        std::vector<std::string> field_names;
        for (const auto& f : info->fields) field_names.push_back(f.name);
        for (const auto& [k, v] : cjson["props"].items()) {
          const FieldInfo* fdesc = nullptr;
          for (const auto& f : info->fields) {
            if (f.name == k) {
              fdesc = &f;
              break;
            }
          }
          if (!fdesc) {
            *suggestion = FirstSuggestion(k, field_names);
            *error = std::format("component '{}' has no field '{}'{}",
                                 type_name, k, DidYouMean(*suggestion));
            return false;
          }
          mtext::Variant val;
          std::string verr;
          if (!JsonToPropertyValue(*fdesc, v, val, &verr, project)) {
            *error = std::format("invalid value for '{}.{}': {}", type_name, k,
                                 verr);
            return false;
          }
          comp.properties.Set(k, std::move(val));
        }
      }
      node->components.push_back(std::move(comp));
    }
  }

  // Ensure every node has a Transform component.
  if (!node->FindComponent("Transform")) {
    ComponentData tr;
    tr.type = "Transform";
    node->components.insert(node->components.begin(), std::move(tr));
  }

  if (spec.contains("children")) {
    if (!spec["children"].is_array()) {
      *error = "children must be an array";
      return false;
    }
    for (const auto& child_spec : spec["children"]) {
      if (!child_spec.is_object() || !child_spec.contains("name") ||
          !child_spec["name"].is_string()) {
        *error = "each child in spec requires a string 'name'";
        return false;
      }
      const std::string cname =
          SanitizeNodeName(child_spec["name"].get<std::string>());
      if (cname.empty()) {
        *error = "child name cannot be empty";
        return false;
      }
      MapNode* child = map.AddNode(node, cname);
      if (!PopulateSpecNode(child_spec, map, child, project, error,
                            suggestion)) {
        return false;
      }
    }
  }
  return true;
}

ToolResult CreatePrefabFromNodeTool(EditorScene& scene, const json& args) {
  scene.RefreshScriptSchemaIfChanged();
  auto project = scene.GetProject();
  if (!project) return Error("no project is open");

  if (!args.contains("path") || !args["path"].is_string()) {
    return Error("path is required (e.g. \"res://prefabs/enemy.mprefab\")");
  }
  std::string res_path = NormalizeResPath(args["path"].get<std::string>());
  if (!res_path.ends_with(".mprefab")) {
    return Error("prefab path must end with .mprefab");
  }
  const fs::path abs_path = project->Resolve(res_path);
  if (abs_path.empty()) {
    return Error(
        std::format("prefab path '{}' escapes the project root", res_path));
  }
  const bool overwrite =
      args.contains("overwrite") && args["overwrite"].is_boolean()
          ? args["overwrite"].get<bool>()
          : false;
  std::error_code ec;
  if (!overwrite && fs::exists(abs_path, ec)) {
    return Error(std::format(
        "prefab '{}' already exists (pass overwrite: true to replace)",
        res_path));
  }

  const bool has_node = args.contains("node") && !args["node"].is_null();
  const bool has_spec = args.contains("spec") && !args["spec"].is_null();
  if (has_node == has_spec) {
    return Error(
        "provide exactly one of 'node' (extract from open map) or 'spec' "
        "(build prefab from a declarative node tree)");
  }

  Map prefab;
  MapNode* source_node = nullptr;
  const bool replace_with_instance =
      args.contains("replace_with_instance") &&
              args["replace_with_instance"].is_boolean()
          ? args["replace_with_instance"].get<bool>()
          : true;

  if (has_node) {
    if (!scene.GetMap().GetRoot()) return Error("no map is open");
    std::string err, suggestion;
    source_node = ResolveNode(scene, args["node"], &err, &suggestion);
    if (!source_node) return Error(err, suggestion);
    if (source_node == scene.GetMap().GetRoot() && replace_with_instance) {
      return Error(
          "cannot replace the map root with a prefab instance "
          "(pass replace_with_instance: false to export the root)");
    }
    prefab = Map::ExtractSubtreeAsPrefab(*source_node);
  } else {
    const json& spec = args["spec"];
    if (!spec.is_object()) return Error("spec must be an object");
    const std::string root_name =
        spec.contains("name") && spec["name"].is_string()
            ? SanitizeNodeName(spec["name"].get<std::string>())
            : SanitizeNodeName(abs_path.stem().string());
    if (root_name.empty()) return Error("prefab root name cannot be empty");
    prefab.GetRoot()->name = root_name;
    std::string err, suggestion;
    if (!PopulateSpecNode(spec, prefab, prefab.GetRoot(), project.get(), &err,
                          &suggestion)) {
      return Error(err, suggestion);
    }
  }

  ec.clear();
  fs::create_directories(abs_path.parent_path(), ec);
  if (ec) {
    return Error(std::format("failed to create directory for '{}': {}",
                             res_path, ec.message()));
  }
  if (!prefab.SavePrefab(abs_path)) {
    return Error(std::format("failed to write prefab '{}'", res_path));
  }

  // Refresh prefab cache & asset database.
  scene.GetPrefabCache().Clear();
  scene.Assets().Forget(res_path);

  json out = {
      {"path", res_path},
      {"absolute_path", abs_path.string()},
      {"node_count", prefab.NodeCount()},
      {"replaced_in_scene", false},
  };

  if (source_node && replace_with_instance) {
    MapNode* parent = source_node->parent;
    int sibling_index = -1;
    for (size_t i = 0; i < parent->children.size(); ++i) {
      if (parent->children[i].get() == source_node) {
        sibling_index = static_cast<int>(i);
        break;
      }
    }
    const std::string original_name = source_node->name;
    scene.CommitEdit();
    scene.BeginEdit();
    scene.GetMap().RemoveNode(source_node);
    MapNode* instance = scene.GetMap().AddPrefabInstance(parent, original_name,
                                                         res_path, prefab);
    if (instance && sibling_index >= 0 &&
        sibling_index < static_cast<int>(parent->children.size()) - 1) {
      auto owned = std::move(parent->children.back());
      parent->children.pop_back();
      parent->children.insert(parent->children.begin() + sibling_index,
                              std::move(owned));
    }
    scene.MarkChanged(false);
    scene.CommitEdit();
    scene.NotifyHierarchyChanged();
    if (instance) {
      out["replaced_in_scene"] = true;
      out["instance_node"] = NodeToJson(scene, *instance, false);
    }
  }

  return ToolResult{true, std::move(out), {}};
}

// =================================================== preview_ui_document ===

json CollectUiElementBounds(const UI::VisualElement* elem, bool named_only) {
  const UI::Rect wb = elem->worldBound();
  json node = {
      {"type", elem->typeName()},
      {"name", elem->name()},
      {"classes", elem->GetClasses()},
      {"bounds",
       {{"x", wb.x}, {"y", wb.y}, {"width", wb.width}, {"height", wb.height}}},
  };
  json children = json::array();
  for (const UI::VisualElement* child : elem->Children()) {
    if (!child) continue;
    json c = CollectUiElementBounds(child, named_only);
    if (!named_only || !child->name().empty() || !c["children"].empty()) {
      children.push_back(std::move(c));
    }
  }
  node["children"] = std::move(children);
  return node;
}

void CollectNamedBoundsFlat(const UI::VisualElement* elem, json& out_map) {
  if (!elem->name().empty()) {
    const UI::Rect wb = elem->worldBound();
    out_map[elem->name()] = {
        {"type", elem->typeName()}, {"x", wb.x},           {"y", wb.y},
        {"width", wb.width},        {"height", wb.height},
    };
  }
  for (const UI::VisualElement* child : elem->Children()) {
    if (child) CollectNamedBoundsFlat(child, out_map);
  }
}

ToolResult PreviewUiDocumentTool(EditorScene& scene, const json& args) {
  auto project = scene.GetProject();
  if (!project) return Error("no project is open");
  if (!args.contains("path") || !args["path"].is_string()) {
    return Error("path is required (res:// path to a .uxml file)");
  }

  const std::string res_path =
      NormalizeResPath(args["path"].get<std::string>());
  const fs::path abs_path = project->Resolve(res_path);
  std::error_code ec;
  if (abs_path.empty() || !fs::exists(abs_path, ec) || ec) {
    return Error(std::format("UXML file '{}' not found", res_path));
  }
  auto xml_text = os::ReadText(abs_path);
  if (!xml_text) {
    return Error(std::format("could not read UXML file '{}'", res_path));
  }

  int width = 1280;
  int height = 720;
  float scale = 1.0f;
  bool named_only = false;
  glm::vec4 bg(0.11f, 0.12f, 0.14f, 1.0f);

  if (args.contains("width") && args["width"].is_number_integer()) {
    width = std::clamp(args["width"].get<int>(), 64, 4096);
  }
  if (args.contains("height") && args["height"].is_number_integer()) {
    height = std::clamp(args["height"].get<int>(), 64, 4096);
  }
  if (args.contains("scale") && args["scale"].is_number()) {
    scale = std::clamp(args["scale"].get<float>(), 0.25f, 4.0f);
  }
  if (args.contains("named_only") && args["named_only"].is_boolean()) {
    named_only = args["named_only"].get<bool>();
  }
  if (args.contains("background") && args["background"].is_array() &&
      args["background"].size() == 4) {
    for (int i = 0; i < 4; ++i) {
      if (args["background"][i].is_number()) {
        bg[i] = std::clamp(args["background"][i].get<float>(), 0.0f, 1.0f);
      }
    }
  }

  std::vector<UI::UxmlError> uxml_errors;
  auto doc = UI::VisualTreeAsset::Parse(*xml_text, res_path, &uxml_errors);
  std::vector<std::string> errors;
  for (const auto& ue : uxml_errors) {
    errors.push_back(std::format("line {}: {}", ue.line, ue.message));
  }
  if (!doc) {
    return ToolResult{
        false,
        {{"error", "failed to parse UXML document"}, {"errors", errors}},
        {}};
  }

  UI::UIResources resources;
  resources.on_error = [&](const std::string& msg) { errors.push_back(msg); };
  resources.SetResolver(
      [project](std::string_view p) { return project->Resolve(p); });

  UI::Panel panel(&resources);
  UI::PanelSettings settings;
  settings.scale = scale;
  panel.SetSettings(settings);

  auto root = std::make_unique<UI::TemplateContainer>();
  root->AddToClassList("unity-ui-document__root");
  root->SetPseudoState(UI::kPseudoRoot, true);
  auto& st = root->style();
  st.position = UI::Position::kAbsolute;
  st.left = st.top = st.right = st.bottom = UI::Length::Px(0);

  // Optional extra stylesheets passed explicitly.
  if (args.contains("stylesheets") && args["stylesheets"].is_array()) {
    for (const auto& s_item : args["stylesheets"]) {
      if (!s_item.is_string()) continue;
      const std::string s_res = NormalizeResPath(s_item.get<std::string>());
      if (auto sheet = resources.LoadStyleSheet(s_res)) {
        root->AddStyleSheet(sheet);
      } else {
        errors.push_back(std::format("could not load stylesheet '{}'", s_res));
      }
    }
  }

  doc->CloneTree(root.get(), resources);
  UI::VisualElement* preview_root = panel.visualTree()->Add(std::move(root));
  panel.Update(
      0.0f, glm::vec2(static_cast<float>(width), static_cast<float>(height)));

  json named_bounds = json::object();
  if (preview_root) CollectNamedBoundsFlat(preview_root, named_bounds);

  json out = {
      {"path", res_path},
      {"width", width},
      {"height", height},
      {"scale", scale},
      {"errors", errors},
      {"named_elements", std::move(named_bounds)},
      {"tree", preview_root ? CollectUiElementBounds(preview_root, named_only)
                            : json(nullptr)},
      {"rendered", false},
  };

  std::vector<Png> images;
  if (RenderHost* host = scene.GetRenderHost()) {
    std::vector<uint8_t> rgba;
    std::string why;
    if (host->RenderUIPreviewPixelsNow(panel.drawData(), width, height, bg,
                                       &rgba, &why)) {
      std::vector<uint8_t> png_bytes;
      if (EncodePng(rgba, width, height, &png_bytes)) {
        out["rendered"] = true;
        out["png_bytes"] = png_bytes.size();
        images.push_back(Png{std::move(png_bytes), "ui_preview.png"});
      }
    } else if (!why.empty()) {
      out["render_note"] = why;
    }
  } else {
    out["render_note"] = "no RenderHost attached (layout only)";
  }

  return ToolResult{true, std::move(out), std::move(images)};
}

// =============================================== inspect_or_edit_animator ===

const char* ParamTypeStr(AnimatorParameter::Type t) {
  switch (t) {
    case AnimatorParameter::Type::kFloat:
      return "float";
    case AnimatorParameter::Type::kInt:
      return "int";
    case AnimatorParameter::Type::kBool:
      return "bool";
    case AnimatorParameter::Type::kTrigger:
      return "trigger";
  }
  return "float";
}

bool ParseParamType(const std::string& s, AnimatorParameter::Type* out) {
  if (s == "float") {
    *out = AnimatorParameter::Type::kFloat;
    return true;
  }
  if (s == "int") {
    *out = AnimatorParameter::Type::kInt;
    return true;
  }
  if (s == "bool") {
    *out = AnimatorParameter::Type::kBool;
    return true;
  }
  if (s == "trigger") {
    *out = AnimatorParameter::Type::kTrigger;
    return true;
  }
  return false;
}

const char* BlendStr(AnimatorState::Blend b) {
  switch (b) {
    case AnimatorState::Blend::kClip:
      return "clip";
    case AnimatorState::Blend::k1D:
      return "1d";
    case AnimatorState::Blend::k2DSimple:
      return "2d_simple";
    case AnimatorState::Blend::k2DFreeform:
      return "2d_freeform";
    case AnimatorState::Blend::k2DCartesian:
      return "2d_cartesian";
  }
  return "clip";
}

bool ParseBlend(const std::string& s, AnimatorState::Blend* out) {
  if (s == "clip" || s.empty()) {
    *out = AnimatorState::Blend::kClip;
    return true;
  }
  if (s == "1d") {
    *out = AnimatorState::Blend::k1D;
    return true;
  }
  if (s == "2d_simple") {
    *out = AnimatorState::Blend::k2DSimple;
    return true;
  }
  if (s == "2d_freeform") {
    *out = AnimatorState::Blend::k2DFreeform;
    return true;
  }
  if (s == "2d_cartesian") {
    *out = AnimatorState::Blend::k2DCartesian;
    return true;
  }
  return false;
}

const char* CondModeStr(AnimatorCondition::Mode m) {
  switch (m) {
    case AnimatorCondition::Mode::kIf:
      return "if";
    case AnimatorCondition::Mode::kIfNot:
      return "ifnot";
    case AnimatorCondition::Mode::kGreater:
      return "greater";
    case AnimatorCondition::Mode::kLess:
      return "less";
    case AnimatorCondition::Mode::kEquals:
      return "equals";
    case AnimatorCondition::Mode::kNotEqual:
      return "notequal";
  }
  return "if";
}

bool ParseCondMode(const std::string& s, AnimatorCondition::Mode* out) {
  if (s == "if") {
    *out = AnimatorCondition::Mode::kIf;
    return true;
  }
  if (s == "ifnot") {
    *out = AnimatorCondition::Mode::kIfNot;
    return true;
  }
  if (s == "greater") {
    *out = AnimatorCondition::Mode::kGreater;
    return true;
  }
  if (s == "less") {
    *out = AnimatorCondition::Mode::kLess;
    return true;
  }
  if (s == "equals") {
    *out = AnimatorCondition::Mode::kEquals;
    return true;
  }
  if (s == "notequal") {
    *out = AnimatorCondition::Mode::kNotEqual;
    return true;
  }
  return false;
}

json AnimatorToJson(const AnimatorController& ctrl, const std::string& res_path,
                    const std::vector<std::string>& warnings) {
  json params = json::array();
  for (const auto& p : ctrl.Parameters()) {
    json pj = {{"name", p.name}, {"type", ParamTypeStr(p.type)}};
    if (p.type == AnimatorParameter::Type::kBool) {
      pj["default"] = (p.default_value != 0.0f);
    } else if (p.type == AnimatorParameter::Type::kInt) {
      pj["default"] = static_cast<int>(p.default_value);
    } else if (p.type == AnimatorParameter::Type::kFloat) {
      pj["default"] = p.default_value;
    }
    params.push_back(std::move(pj));
  }

  json layers = json::array();
  for (const auto& layer : ctrl.Layers()) {
    json states = json::array();
    for (size_t i = 0; i < layer.states.size(); ++i) {
      const auto& st = layer.states[i];
      json sj = {
          {"name", st.name},
          {"speed", st.speed},
          {"default", static_cast<int>(i) == layer.default_state},
          {"blend", BlendStr(st.blend)},
          {"clip", st.clip},
      };
      if (!st.speed_parameter.empty())
        sj["speed_parameter"] = st.speed_parameter;
      if (!st.parameter.empty()) sj["parameter"] = st.parameter;
      if (!st.parameter_y.empty()) sj["parameter_y"] = st.parameter_y;
      if (!st.motions.empty()) {
        json motions = json::array();
        for (const auto& m : st.motions) {
          motions.push_back({{"clip", m.clip},
                             {"threshold", m.threshold},
                             {"position", {m.position.x, m.position.y}},
                             {"time_scale", m.time_scale}});
        }
        sj["motions"] = std::move(motions);
      }
      states.push_back(std::move(sj));
    }

    json transitions = json::array();
    for (const auto& tr : layer.transitions) {
      const std::string from_name =
          tr.from < 0 ? "Any State"
                      : (tr.from < static_cast<int>(layer.states.size())
                             ? layer.states[tr.from].name
                             : "");
      const std::string to_name =
          (tr.to >= 0 && tr.to < static_cast<int>(layer.states.size()))
              ? layer.states[tr.to].name
              : "";
      json conds = json::array();
      for (const auto& c : tr.conditions) {
        conds.push_back({{"parameter", c.parameter},
                         {"mode", CondModeStr(c.mode)},
                         {"threshold", c.threshold}});
      }
      transitions.push_back({{"from", from_name},
                             {"to", to_name},
                             {"duration", tr.duration},
                             {"fixed_duration", tr.fixed_duration},
                             {"offset", tr.offset},
                             {"has_exit_time", tr.has_exit_time},
                             {"exit_time", tr.exit_time},
                             {"conditions", std::move(conds)}});
    }

    layers.push_back({{"name", layer.name},
                      {"weight", layer.weight},
                      {"blending", layer.additive ? "additive" : "override"},
                      {"states", std::move(states)},
                      {"transitions", std::move(transitions)}});
  }

  json loop_clips = json::array();
  for (const auto& c : ctrl.LoopClips()) loop_clips.push_back(c);

  return {
      {"path", res_path},
      {"model", ctrl.GetModel()},
      {"loop_all", ctrl.LoopAll()},
      {"loop_clips", std::move(loop_clips)},
      {"root_motion_node", ctrl.GetRootMotionNode()},
      {"parameters", std::move(params)},
      {"layers", std::move(layers)},
      {"warnings", warnings},
  };
}

ToolResult InspectOrEditAnimatorTool(EditorScene& scene, const json& args) {
  auto project = scene.GetProject();
  if (!project) return Error("no project is open");
  if (!args.contains("path") || !args["path"].is_string()) {
    return Error("path is required (res:// path to a .manim file)");
  }
  const std::string res_path =
      NormalizeResPath(args["path"].get<std::string>());
  if (!res_path.ends_with(".manim")) {
    return Error("animator path must end with .manim");
  }
  const fs::path abs_path = project->Resolve(res_path);
  if (abs_path.empty()) {
    return Error(
        std::format("animator path '{}' escapes the project root", res_path));
  }

  const bool create = args.contains("create") && args["create"].is_boolean()
                          ? args["create"].get<bool>()
                          : false;
  const bool has_ops =
      args.contains("ops") && args["ops"].is_array() && !args["ops"].empty();

  std::shared_ptr<AnimatorController> ctrl;
  std::vector<std::string> warnings;
  std::error_code ec;
  if (fs::exists(abs_path, ec) && !ec) {
    std::string err;
    ctrl = AnimatorController::Load(abs_path.string(), &err, &warnings);
    if (!ctrl)
      return Error(std::format("failed to load '{}': {}", res_path, err));
  } else if (create || has_ops) {
    ctrl = std::make_shared<AnimatorController>();
    AnimatorLayer base;
    base.name = "Base";
    ctrl->MutableLayers().push_back(std::move(base));
  } else {
    return Error(std::format(
        "animator file '{}' does not exist (pass create: true to create it)",
        res_path));
  }

  if (!has_ops && !create) {
    return ToolResult{true, AnimatorToJson(*ctrl, res_path, warnings), {}};
  }

  auto find_layer = [&](const std::string& name) -> AnimatorLayer* {
    const std::string lname = name.empty() ? "Base" : name;
    for (auto& l : ctrl->MutableLayers()) {
      if (l.name == lname) return &l;
    }
    return nullptr;
  };
  auto find_state_idx = [](const AnimatorLayer& l, const std::string& name) {
    for (size_t i = 0; i < l.states.size(); ++i) {
      if (l.states[i].name == name) return static_cast<int>(i);
    }
    return -1;
  };

  if (has_ops) {
    for (size_t idx = 0; idx < args["ops"].size(); ++idx) {
      const json& op_obj = args["ops"][idx];
      if (!op_obj.is_object() || !op_obj.contains("op") ||
          !op_obj["op"].is_string()) {
        return Error(
            std::format("ops[{}] must be an object with string 'op'", idx));
      }
      const std::string op = op_obj["op"].get<std::string>();

      if (op == "set_model") {
        if (op_obj.contains("model") && op_obj["model"].is_string()) {
          ctrl->SetModel(op_obj["model"].get<std::string>());
        }
        if (op_obj.contains("root_motion_node") &&
            op_obj["root_motion_node"].is_string()) {
          ctrl->SetRootMotionNode(
              op_obj["root_motion_node"].get<std::string>());
        }
        if (op_obj.contains("loop_all") && op_obj["loop_all"].is_boolean()) {
          ctrl->SetLoopAll(op_obj["loop_all"].get<bool>());
        }
        if (op_obj.contains("loop_clips") && op_obj["loop_clips"].is_array()) {
          std::set<std::string, std::less<>> clips;
          for (const auto& c : op_obj["loop_clips"]) {
            if (c.is_string()) clips.insert(c.get<std::string>());
          }
          ctrl->SetLoopClips(std::move(clips));
        }
      } else if (op == "set_parameter" || op == "add_parameter") {
        if (!op_obj.contains("name") || !op_obj["name"].is_string()) {
          return Error(
              std::format("ops[{}] ({}) requires string 'name'", idx, op));
        }
        const std::string name = op_obj["name"].get<std::string>();
        AnimatorParameter::Type ptype = AnimatorParameter::Type::kFloat;
        if (op_obj.contains("type") && op_obj["type"].is_string()) {
          if (!ParseParamType(op_obj["type"].get<std::string>(), &ptype)) {
            return Error(std::format(
                "ops[{}]: unknown parameter type '{}' (expected float, int, "
                "bool, trigger)",
                idx, op_obj["type"].get<std::string>()));
          }
        }
        float def_val = 0.0f;
        if (op_obj.contains("default")) {
          if (op_obj["default"].is_boolean()) {
            def_val = op_obj["default"].get<bool>() ? 1.0f : 0.0f;
          } else if (op_obj["default"].is_number()) {
            def_val = op_obj["default"].get<float>();
          }
        }
        auto& params = ctrl->MutableParameters();
        auto it = std::find_if(params.begin(), params.end(),
                               [&](const auto& p) { return p.name == name; });
        if (it != params.end()) {
          it->type = ptype;
          it->default_value = def_val;
        } else {
          params.push_back(AnimatorParameter{name, ptype, def_val});
        }
      } else if (op == "remove_parameter") {
        if (!op_obj.contains("name") || !op_obj["name"].is_string()) {
          return Error(std::format("ops[{}] requires string 'name'", idx));
        }
        const std::string name = op_obj["name"].get<std::string>();
        auto& params = ctrl->MutableParameters();
        params.erase(
            std::remove_if(params.begin(), params.end(),
                           [&](const auto& p) { return p.name == name; }),
            params.end());
      } else if (op == "set_layer" || op == "add_layer") {
        if (!op_obj.contains("name") || !op_obj["name"].is_string()) {
          return Error(std::format("ops[{}] requires string 'name'", idx));
        }
        const std::string name = op_obj["name"].get<std::string>();
        AnimatorLayer* layer = find_layer(name);
        if (!layer) {
          AnimatorLayer nl;
          nl.name = name;
          ctrl->MutableLayers().push_back(std::move(nl));
          layer = &ctrl->MutableLayers().back();
        }
        if (op_obj.contains("weight") && op_obj["weight"].is_number()) {
          layer->weight = op_obj["weight"].get<float>();
        }
        if (op_obj.contains("blending") && op_obj["blending"].is_string()) {
          layer->additive =
              (op_obj["blending"].get<std::string>() == "additive");
        }
      } else if (op == "remove_layer") {
        if (!op_obj.contains("name") || !op_obj["name"].is_string()) {
          return Error(std::format("ops[{}] requires string 'name'", idx));
        }
        const std::string name = op_obj["name"].get<std::string>();
        auto& layers = ctrl->MutableLayers();
        layers.erase(
            std::remove_if(layers.begin(), layers.end(),
                           [&](const auto& l) { return l.name == name; }),
            layers.end());
      } else if (op == "set_state" || op == "add_state") {
        const std::string lname =
            op_obj.contains("layer") && op_obj["layer"].is_string()
                ? op_obj["layer"].get<std::string>()
                : "Base";
        AnimatorLayer* layer = find_layer(lname);
        if (!layer) {
          AnimatorLayer nl;
          nl.name = lname;
          ctrl->MutableLayers().push_back(std::move(nl));
          layer = &ctrl->MutableLayers().back();
        }
        if (!op_obj.contains("name") || !op_obj["name"].is_string()) {
          return Error(std::format("ops[{}] requires string 'name'", idx));
        }
        const std::string sname = op_obj["name"].get<std::string>();
        int sidx = find_state_idx(*layer, sname);
        if (sidx < 0) {
          AnimatorState ns;
          ns.name = sname;
          layer->states.push_back(std::move(ns));
          sidx = static_cast<int>(layer->states.size()) - 1;
        }
        AnimatorState& st = layer->states[sidx];
        if (op_obj.contains("clip") && op_obj["clip"].is_string()) {
          st.clip = op_obj["clip"].get<std::string>();
        }
        if (op_obj.contains("speed") && op_obj["speed"].is_number()) {
          st.speed = op_obj["speed"].get<float>();
        }
        if (op_obj.contains("speed_parameter") &&
            op_obj["speed_parameter"].is_string()) {
          st.speed_parameter = op_obj["speed_parameter"].get<std::string>();
        }
        if (op_obj.contains("blend") && op_obj["blend"].is_string()) {
          if (!ParseBlend(op_obj["blend"].get<std::string>(), &st.blend)) {
            return Error(std::format(
                "ops[{}]: unknown blend mode '{}' (expected clip, 1d, "
                "2d_simple, 2d_freeform, 2d_cartesian)",
                idx, op_obj["blend"].get<std::string>()));
          }
        }
        if (op_obj.contains("parameter") && op_obj["parameter"].is_string()) {
          st.parameter = op_obj["parameter"].get<std::string>();
        }
        if (op_obj.contains("parameter_y") &&
            op_obj["parameter_y"].is_string()) {
          st.parameter_y = op_obj["parameter_y"].get<std::string>();
        }
        if (op_obj.contains("motions") && op_obj["motions"].is_array()) {
          st.motions.clear();
          for (const auto& m : op_obj["motions"]) {
            if (!m.is_object()) continue;
            BlendMotion bm;
            if (m.contains("clip") && m["clip"].is_string())
              bm.clip = m["clip"].get<std::string>();
            if (m.contains("threshold") && m["threshold"].is_number())
              bm.threshold = m["threshold"].get<float>();
            if (m.contains("position") && m["position"].is_array() &&
                m["position"].size() == 2 && m["position"][0].is_number() &&
                m["position"][1].is_number()) {
              bm.position = glm::vec2(m["position"][0].get<float>(),
                                      m["position"][1].get<float>());
            }
            if (m.contains("time_scale") && m["time_scale"].is_number())
              bm.time_scale = m["time_scale"].get<float>();
            st.motions.push_back(std::move(bm));
          }
        }
        if (op_obj.contains("default") && op_obj["default"].is_boolean() &&
            op_obj["default"].get<bool>()) {
          layer->default_state = sidx;
        }
      } else if (op == "remove_state") {
        const std::string lname =
            op_obj.contains("layer") && op_obj["layer"].is_string()
                ? op_obj["layer"].get<std::string>()
                : "Base";
        AnimatorLayer* layer = find_layer(lname);
        if (!layer) return Error(std::format("layer '{}' not found", lname));
        if (!op_obj.contains("name") || !op_obj["name"].is_string()) {
          return Error(std::format("ops[{}] requires string 'name'", idx));
        }
        const int sidx =
            find_state_idx(*layer, op_obj["name"].get<std::string>());
        if (sidx < 0) {
          return Error(std::format("state '{}' not found in layer '{}'",
                                   op_obj["name"].get<std::string>(), lname));
        }
        layer->states.erase(layer->states.begin() + sidx);
        // Remove transitions touching sidx and shift indices > sidx.
        layer->transitions.erase(
            std::remove_if(layer->transitions.begin(), layer->transitions.end(),
                           [&](const AnimatorTransition& t) {
                             return t.from == sidx || t.to == sidx;
                           }),
            layer->transitions.end());
        for (auto& t : layer->transitions) {
          if (t.from > sidx) t.from--;
          if (t.to > sidx) t.to--;
        }
        if (layer->default_state == sidx)
          layer->default_state = 0;
        else if (layer->default_state > sidx)
          layer->default_state--;
      } else if (op == "add_transition" || op == "set_transition") {
        const std::string lname =
            op_obj.contains("layer") && op_obj["layer"].is_string()
                ? op_obj["layer"].get<std::string>()
                : "Base";
        AnimatorLayer* layer = find_layer(lname);
        if (!layer) return Error(std::format("layer '{}' not found", lname));
        if (!op_obj.contains("from") || !op_obj["from"].is_string() ||
            !op_obj.contains("to") || !op_obj["to"].is_string()) {
          return Error(
              std::format("ops[{}] requires string 'from' and 'to'", idx));
        }
        const std::string from_s = op_obj["from"].get<std::string>();
        const std::string to_s = op_obj["to"].get<std::string>();
        const int from_idx =
            from_s == "Any State" ? -1 : find_state_idx(*layer, from_s);
        const int to_idx = find_state_idx(*layer, to_s);
        if (from_s != "Any State" && from_idx < 0) {
          return Error(
              std::format("ops[{}]: source state '{}' not found", idx, from_s));
        }
        if (to_idx < 0) {
          return Error(
              std::format("ops[{}]: target state '{}' not found", idx, to_s));
        }

        AnimatorTransition tr;
        tr.from = from_idx;
        tr.to = to_idx;
        if (op_obj.contains("duration") && op_obj["duration"].is_number())
          tr.duration = op_obj["duration"].get<float>();
        if (op_obj.contains("fixed_duration") &&
            op_obj["fixed_duration"].is_boolean())
          tr.fixed_duration = op_obj["fixed_duration"].get<bool>();
        if (op_obj.contains("offset") && op_obj["offset"].is_number())
          tr.offset = op_obj["offset"].get<float>();
        if (op_obj.contains("has_exit_time") &&
            op_obj["has_exit_time"].is_boolean())
          tr.has_exit_time = op_obj["has_exit_time"].get<bool>();
        if (op_obj.contains("exit_time") && op_obj["exit_time"].is_number())
          tr.exit_time = op_obj["exit_time"].get<float>();
        if (op_obj.contains("conditions") && op_obj["conditions"].is_array()) {
          for (const auto& c : op_obj["conditions"]) {
            AnimatorCondition cond;
            if (c.is_object()) {
              if (!c.contains("parameter") || !c["parameter"].is_string() ||
                  !c.contains("mode") || !c["mode"].is_string()) {
                return Error(std::format(
                    "ops[{}]: condition object requires 'parameter' and 'mode'",
                    idx));
              }
              cond.parameter = c["parameter"].get<std::string>();
              if (!ParseCondMode(c["mode"].get<std::string>(), &cond.mode)) {
                return Error(std::format(
                    "ops[{}]: invalid condition mode '{}' (valid: if, ifnot, "
                    "greater, less, equals, notequal)",
                    idx, c["mode"].get<std::string>()));
              }
              if (c.contains("threshold") && c["threshold"].is_number())
                cond.threshold = c["threshold"].get<float>();
            } else if (c.is_array() && c.size() >= 2 && c[0].is_string() &&
                       c[1].is_string()) {
              cond.parameter = c[0].get<std::string>();
              if (!ParseCondMode(c[1].get<std::string>(), &cond.mode)) {
                return Error(std::format(
                    "ops[{}]: invalid condition mode '{}' (valid: if, ifnot, "
                    "greater, less, equals, notequal)",
                    idx, c[1].get<std::string>()));
              }
              if (c.size() >= 3 && c[2].is_number())
                cond.threshold = c[2].get<float>();
            } else {
              return Error(std::format(
                  "ops[{}]: each condition must be [param, mode, threshold?] "
                  "or {{parameter, mode, threshold?}}",
                  idx));
            }
            tr.conditions.push_back(std::move(cond));
          }
        }
        if (op == "set_transition") {
          auto it = std::find_if(
              layer->transitions.begin(), layer->transitions.end(),
              [&](const auto& existing) {
                return existing.from == from_idx && existing.to == to_idx;
              });
          if (it != layer->transitions.end()) {
            *it = std::move(tr);
          } else {
            layer->transitions.push_back(std::move(tr));
          }
        } else {
          layer->transitions.push_back(std::move(tr));
        }
      } else if (op == "remove_transition") {
        const std::string lname =
            op_obj.contains("layer") && op_obj["layer"].is_string()
                ? op_obj["layer"].get<std::string>()
                : "Base";
        AnimatorLayer* layer = find_layer(lname);
        if (!layer) return Error(std::format("layer '{}' not found", lname));
        const std::string from_s =
            op_obj.contains("from") && op_obj["from"].is_string()
                ? op_obj["from"].get<std::string>()
                : "";
        const std::string to_s =
            op_obj.contains("to") && op_obj["to"].is_string()
                ? op_obj["to"].get<std::string>()
                : "";
        const int from_idx =
            from_s == "Any State" ? -1 : find_state_idx(*layer, from_s);
        const int to_idx = find_state_idx(*layer, to_s);
        layer->transitions.erase(
            std::remove_if(layer->transitions.begin(), layer->transitions.end(),
                           [&](const auto& t) {
                             return t.from == from_idx && t.to == to_idx;
                           }),
            layer->transitions.end());
      } else {
        return Error(std::format(
            "ops[{}]: unknown op '{}' (valid: set_model, set_parameter, "
            "remove_parameter, set_layer, remove_layer, set_state, "
            "remove_state, add_transition, set_transition, remove_transition)",
            idx, op));
      }
    }
  }

  // Round-trip validate before writing to disk.
  const std::string serialized = ctrl->SaveToString();
  std::string roundtrip_err;
  std::vector<std::string> roundtrip_warnings;
  auto reloaded = AnimatorController::FromString(serialized, &roundtrip_err,
                                                 &roundtrip_warnings);
  if (!reloaded) {
    return Error(
        std::format("generated .manim failed validation: {}", roundtrip_err));
  }

  ec.clear();
  fs::create_directories(abs_path.parent_path(), ec);
  if (!os::WriteFileAtomic(abs_path, serialized)) {
    return Error(std::format("failed to write '{}'", res_path));
  }
  scene.Assets().Forget(res_path);

  json out = AnimatorToJson(*reloaded, res_path, roundtrip_warnings);
  out["saved"] = true;
  return ToolResult{true, std::move(out), {}};
}

// =================================================== render_asset_preview ===

ToolResult RenderAssetPreviewTool(EditorScene& scene, const json& args) {
  auto project = scene.GetProject();
  if (!project) return Error("no project is open");
  if (!args.contains("res_path") || !args["res_path"].is_string()) {
    return Error("res_path is required (e.g. \"res://models/ship.glb\")");
  }
  const std::string res_path =
      NormalizeResPath(args["res_path"].get<std::string>());
  const fs::path abs_path = project->Resolve(res_path);
  std::error_code ec;
  if (abs_path.empty() || !fs::exists(abs_path, ec) || ec) {
    return Error(std::format("asset '{}' not found", res_path));
  }

  int width = 512;
  int height = 512;
  if (args.contains("width") && args["width"].is_number_integer()) {
    width = std::clamp(args["width"].get<int>(), 64, 2048);
  }
  if (args.contains("height") && args["height"].is_number_integer()) {
    height = std::clamp(args["height"].get<int>(), 64, 2048);
  }
  float yaw_deg = 35.0f;
  float pitch_deg = 22.0f;
  if (args.contains("yaw") && args["yaw"].is_number())
    yaw_deg = args["yaw"].get<float>();
  if (args.contains("pitch") && args["pitch"].is_number())
    pitch_deg = std::clamp(args["pitch"].get<float>(), -85.0f, 85.0f);

  const std::string ext = Lower(abs_path.extension().string());
  const bool is_model = (ext == ".glb" || ext == ".gltf" || ext == ".fbx" ||
                         ext == ".obj" || ext == ".dae");
  const bool is_prefab = (ext == ".mprefab");
  const bool is_asset = (ext == ".masset");
  if (!is_model && !is_prefab && !is_asset) {
    return Error(std::format(
        "unsupported asset type '{}' for render_asset_preview (supported: "
        ".glb, .gltf, .fbx, .obj, .dae, .mprefab, .masset Material)",
        ext));
  }

  Map preview_map;
  // Studio key directional light.
  {
    MapNode* sun = preview_map.AddNode(preview_map.GetRoot(), "KeyLight");
    ComponentData tr;
    tr.type = "Transform";
    tr.properties.Set("rotation", glm::vec3{-40.0f, 35.0f, 0.0f});
    sun->components.push_back(std::move(tr));
    ComponentData dl;
    dl.type = "DirectionalLight";
    dl.properties.Set("intensity", 2.2);
    sun->components.push_back(std::move(dl));
  }

  std::string kind;
  if (is_model) {
    kind = "Model";
    MapNode* node = preview_map.AddNode(preview_map.GetRoot(), "PreviewModel");
    ComponentData tr;
    tr.type = "Transform";
    node->components.push_back(std::move(tr));
    ComponentData mr;
    mr.type = "MeshRenderer";
    mr.properties.Set("mesh", std::string("model"));
    mr.properties.Set("model", mtext::Resource{res_path});
    node->components.push_back(std::move(mr));
  } else if (is_prefab) {
    kind = "Prefab";
    Map prefab;
    std::string perr;
    if (!prefab.Load(abs_path, &perr, scene.GetPrefabCache().Loader())) {
      return Error(
          std::format("failed to load prefab '{}': {}", res_path, perr));
    }
    preview_map.AddPrefabInstance(preview_map.GetRoot(), "PreviewPrefab",
                                  res_path, prefab);
  } else {
    kind = "Material";
    std::string shape = "sphere";
    if (args.contains("shape") && args["shape"].is_string()) {
      const std::string req = args["shape"].get<std::string>();
      if (req == "sphere" || req == "cube" || req == "capsule" ||
          req == "cylinder" || req == "plane") {
        shape = req;
      }
    }
    MapNode* node =
        preview_map.AddNode(preview_map.GetRoot(), "PreviewMaterial");
    ComponentData tr;
    tr.type = "Transform";
    node->components.push_back(std::move(tr));
    ComponentData mr;
    mr.type = "MeshRenderer";
    mr.properties.Set("mesh", shape);
    mr.properties.Set("material", mtext::Resource{res_path});
    node->components.push_back(std::move(mr));
  }

  MapScene preview_scene(project, MapScene::Mode::kEdit);
  preview_scene.Instantiate(preview_map);
  preview_scene.OnFrame(0.0);

  // Compute combined world AABB across all RenderMesh draws.
  glm::vec3 bmin(std::numeric_limits<float>::infinity());
  glm::vec3 bmax(-std::numeric_limits<float>::infinity());
  bool has_bounds = false;
  auto& reg = preview_scene.GetRegistry();
  for (auto [entity, rmesh, tr] :
       reg.view<const RenderMesh, const Transform>().each()) {
    const glm::mat4 world = glm::translate(glm::mat4(1.0f), tr.GetPosition()) *
                            tr.GetRotationMatrix() *
                            glm::scale(glm::mat4(1.0f), tr.GetScale());
    const glm::vec3 lo = rmesh.bounds_min;
    const glm::vec3 hi = rmesh.bounds_max;
    if (glm::length(hi - lo) > 1e-6f) {
      for (int i = 0; i < 8; ++i) {
        glm::vec3 corner((i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y,
                         (i & 4) ? hi.z : lo.z);
        glm::vec3 wpt = glm::vec3(world * glm::vec4(corner, 1.0f));
        bmin = glm::min(bmin, wpt);
        bmax = glm::max(bmax, wpt);
        has_bounds = true;
      }
    }
  }
  if (!has_bounds) {
    bmin = glm::vec3(-0.5f);
    bmax = glm::vec3(0.5f);
  }
  const glm::vec3 center = 0.5f * (bmin + bmax);
  const float radius = std::max(0.25f, 0.5f * glm::length(bmax - bmin));

  const float fov_deg = 45.0f;
  const float dist = (radius / std::sin(glm::radians(fov_deg * 0.5f))) * 1.15f;
  const float yaw = glm::radians(yaw_deg);
  const float pitch = glm::radians(pitch_deg);
  const glm::vec3 dir(std::cos(pitch) * std::sin(yaw), std::sin(pitch),
                      std::cos(pitch) * std::cos(yaw));
  const glm::vec3 eye = center + dir * dist;

  RenderCamera cam;
  cam.position = eye;
  cam.view = glm::lookAt(eye, center, glm::vec3(0.0f, 1.0f, 0.0f));
  cam.near_clip = std::max(0.01f, dist * 0.01f);
  cam.far_clip = std::max(100.0f, dist * 10.0f);
  cam.projection =
      glm::perspective(glm::radians(fov_deg),
                       static_cast<float>(width) / static_cast<float>(height),
                       cam.near_clip, cam.far_clip);
  cam.background = glm::vec4(0.14f, 0.15f, 0.18f, 1.0f);

  json out = {
      {"res_path", res_path},
      {"kind", kind},
      {"width", width},
      {"height", height},
      {"bounds",
       {{"min", {bmin.x, bmin.y, bmin.z}},
        {"max", {bmax.x, bmax.y, bmax.z}},
        {"center", {center.x, center.y, center.z}},
        {"radius", radius}}},
      {"rendered", false},
  };

  std::vector<Png> images;
  if (RenderHost* host = scene.GetRenderHost()) {
    std::vector<uint8_t> rgba;
    std::string why;
    if (host->RenderPreviewSceneNow(preview_scene, cam, width, height, &rgba,
                                    &why)) {
      std::vector<uint8_t> png_bytes;
      if (EncodePng(rgba, width, height, &png_bytes)) {
        out["rendered"] = true;
        out["png_bytes"] = png_bytes.size();
        images.push_back(Png{std::move(png_bytes), "asset_preview.png"});
      }
    } else if (!why.empty()) {
      out["render_note"] = why;
    }
  } else {
    out["render_note"] = "no RenderHost attached (bounds computed only)";
  }

  return ToolResult{true, std::move(out), std::move(images)};
}

}  // namespace

MERCURY_RPC_TOOL("wire_event_callback", kWrite, &WireEventCallbackTool);
MERCURY_RPC_TOOL("create_prefab_from_node", kWrite, &CreatePrefabFromNodeTool);
MERCURY_RPC_TOOL("preview_ui_document", kRead, &PreviewUiDocumentTool);
MERCURY_RPC_TOOL("inspect_or_edit_animator", kWrite,
                 &InspectOrEditAnimatorTool);
MERCURY_RPC_TOOL("render_asset_preview", kRead, &RenderAssetPreviewTool);

}  // namespace Mercury::rpc
