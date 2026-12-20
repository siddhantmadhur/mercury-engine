// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "type_registry.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

#include <nlohmann/json.hpp>

#include "debugger/debugger.h"
#include "scene/map_scene.h"

namespace Mercury {

namespace {

nlohmann::json EncodeVariant(const mtext::Variant& v) {
  switch (v.GetType()) {
    case mtext::Variant::Type::kNil:
      return {{"t", "nil"}};
    case mtext::Variant::Type::kBool:
      return {{"t", "b"}, {"v", *v.Get<bool>()}};
    case mtext::Variant::Type::kInt:
      return {{"t", "i"}, {"v", *v.Get<int64_t>()}};
    case mtext::Variant::Type::kFloat:
      return {{"t", "f"}, {"v", *v.Get<double>()}};
    case mtext::Variant::Type::kString:
      return {{"t", "s"}, {"v", *v.Get<std::string>()}};
    case mtext::Variant::Type::kVector2: {
      const auto vec = *v.Get<glm::vec2>();
      return {{"t", "v2"}, {"v", {vec.x, vec.y}}};
    }
    case mtext::Variant::Type::kVector3: {
      const auto vec = *v.Get<glm::vec3>();
      return {{"t", "v3"}, {"v", {vec.x, vec.y, vec.z}}};
    }
    case mtext::Variant::Type::kColor: {
      const auto c = v.Get<mtext::Color>()->rgba;
      return {{"t", "c"}, {"v", {c.r, c.g, c.b, c.a}}};
    }
    case mtext::Variant::Type::kNodePath:
      return {{"t", "np"}, {"v", v.Get<mtext::NodePath>()->path}};
    case mtext::Variant::Type::kExtResource:
      return {{"t", "ext"}, {"v", v.Get<mtext::ExtResource>()->id}};
    case mtext::Variant::Type::kResource:
      return {{"t", "res"}, {"v", v.Get<mtext::Resource>()->path}};
    case mtext::Variant::Type::kArray: {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& item : *v.Get<mtext::Array>()) {
        arr.push_back(EncodeVariant(item));
      }
      return {{"t", "a"}, {"v", std::move(arr)}};
    }
  }
  return {{"t", "nil"}};
}

bool DecodeVariant(const nlohmann::json& j, mtext::Variant& out,
                   int depth = 0) {
  if (depth > 64 || !j.is_object() || !j.contains("t") || !j["t"].is_string()) {
    return false;
  }
  const std::string t = j["t"].get<std::string>();
  if (t == "nil") {
    out = mtext::Variant{};
    return true;
  }
  if (!j.contains("v")) return false;
  const auto& v = j["v"];
  if (t == "b" && v.is_boolean()) {
    out = mtext::Variant(v.get<bool>());
    return true;
  }
  if (t == "i" && v.is_number_integer()) {
    out = mtext::Variant(v.get<int64_t>());
    return true;
  }
  if (t == "f" && v.is_number()) {
    out = mtext::Variant(v.get<double>());
    return true;
  }
  if (t == "s" && v.is_string()) {
    out = mtext::Variant(v.get<std::string>());
    return true;
  }
  if (t == "v2" && v.is_array() && v.size() == 2 && v[0].is_number() &&
      v[1].is_number()) {
    out = mtext::Variant(glm::vec2(v[0].get<float>(), v[1].get<float>()));
    return true;
  }
  if (t == "v3" && v.is_array() && v.size() == 3 && v[0].is_number() &&
      v[1].is_number() && v[2].is_number()) {
    out = mtext::Variant(
        glm::vec3(v[0].get<float>(), v[1].get<float>(), v[2].get<float>()));
    return true;
  }
  if (t == "c" && v.is_array() && v.size() == 4 && v[0].is_number() &&
      v[1].is_number() && v[2].is_number() && v[3].is_number()) {
    out = mtext::Variant(
        mtext::Color{glm::vec4(v[0].get<float>(), v[1].get<float>(),
                               v[2].get<float>(), v[3].get<float>())});
    return true;
  }
  if (t == "np" && v.is_string()) {
    out = mtext::Variant(mtext::NodePath{v.get<std::string>()});
    return true;
  }
  if (t == "ext" && v.is_string()) {
    out = mtext::Variant(mtext::ExtResource{v.get<std::string>()});
    return true;
  }
  if (t == "res" && v.is_string()) {
    out = mtext::Variant(mtext::Resource{v.get<std::string>()});
    return true;
  }
  if (t == "a" && v.is_array()) {
    mtext::Array arr;
    arr.reserve(v.size());
    for (const auto& elem : v) {
      mtext::Variant item;
      if (!DecodeVariant(elem, item, depth + 1)) return false;
      arr.push_back(std::move(item));
    }
    out = mtext::Variant(std::move(arr));
    return true;
  }
  return false;
}

// A snapshot is the component's properties encoded as typed JSON so every
// mtext::Variant type round-trips cleanly without a TOML parser.
bool EncodeProperties(const mtext::PropertyList& properties,
                      std::vector<uint8_t>& out) {
  nlohmann::json entries = nlohmann::json::array();
  for (const auto& prop : properties) {
    entries.push_back({{"k", prop.key}, {"v", EncodeVariant(prop.value)}});
  }
  const std::string text = entries.dump();
  out.assign(text.begin(), text.end());
  return true;
}

bool DecodeProperties(std::span<const uint8_t> bytes,
                      mtext::PropertyList& out) {
  if (bytes.empty()) return false;
  auto parsed = nlohmann::json::parse(bytes.begin(), bytes.end(), nullptr,
                                      /*allow_exceptions=*/false);
  if (parsed.is_discarded() || !parsed.is_array()) return false;
  mtext::PropertyList decoded;
  for (const auto& entry : parsed) {
    if (!entry.is_object() || !entry.contains("k") || !entry["k"].is_string() ||
        !entry.contains("v")) {
      return false;
    }
    mtext::Variant value;
    if (!DecodeVariant(entry["v"], value)) return false;
    decoded.Set(entry["k"].get<std::string>(), std::move(value));
  }
  out = std::move(decoded);
  return true;
}

// Rejects NaN and infinity in the numeric field types a snapshot can carry,
// including lists. Vector3(1e300, ...) narrows to inf, and a bare `inf` is a
// valid scalar literal, so both must be checked.
bool IsFiniteValue(const mtext::Variant& value) {
  switch (value.GetType()) {
    case mtext::Variant::Type::kFloat: {
      const double* number = value.Get<double>();
      return number && std::isfinite(*number);
    }
    case mtext::Variant::Type::kVector2: {
      const glm::vec2* vector = value.Get<glm::vec2>();
      return vector && std::isfinite(vector->x) && std::isfinite(vector->y);
    }
    case mtext::Variant::Type::kVector3: {
      const glm::vec3* vector = value.Get<glm::vec3>();
      return vector && std::isfinite(vector->x) && std::isfinite(vector->y) &&
             std::isfinite(vector->z);
    }
    case mtext::Variant::Type::kColor: {
      const mtext::Color* color = value.Get<mtext::Color>();
      if (!color) return true;
      return std::isfinite(color->rgba.r) && std::isfinite(color->rgba.g) &&
             std::isfinite(color->rgba.b) && std::isfinite(color->rgba.a);
    }
    case mtext::Variant::Type::kArray: {
      const mtext::Array* array = value.Get<mtext::Array>();
      if (!array) return true;
      for (const mtext::Variant& item : *array) {
        if (!IsFiniteValue(item)) return false;
      }
      return true;
    }
    default:
      return true;
  }
}

}  // namespace

const FieldInfo* ComponentInfo::FindField(std::string_view field) const {
  for (const auto& info : fields) {
    if (info.name == field) return &info;
  }
  return nullptr;
}

const FieldInfo* AssetTypeInfo::FindField(std::string_view field) const {
  for (const auto& info : fields) {
    if (info.name == field) return &info;
  }
  return nullptr;
}

TypeRegistry& TypeRegistry::Instance() {
  static TypeRegistry registry;
  return registry;
}

TypeRegistry TypeRegistry::CloneBuiltins() {
  TypeRegistry copy = Instance();
  copy.ClearSchemaScripts();
  return copy;
}

void TypeRegistry::RegisterComponent(ComponentInfo info) {
  for (auto& existing : components_) {
    if (existing.name == info.name) {
      existing = std::move(info);
      return;
    }
  }
  components_.push_back(std::move(info));
}

void TypeRegistry::RegisterAssetType(AssetTypeInfo info) {
  for (auto& existing : asset_types_) {
    if (existing.name == info.name) {
      existing = std::move(info);
      return;
    }
  }
  asset_types_.push_back(std::move(info));
}

const ComponentInfo* TypeRegistry::FindComponent(std::string_view name) const {
  for (const auto& info : components_) {
    if (info.name == name) return &info;
  }
  return nullptr;
}

const AssetTypeInfo* TypeRegistry::FindAssetType(std::string_view name) const {
  for (const auto& info : asset_types_) {
    if (info.name == name) return &info;
  }
  return nullptr;
}

std::vector<const ComponentInfo*> TypeRegistry::Components() const {
  std::vector<const ComponentInfo*> list;
  for (const auto& info : components_) list.push_back(&info);
  std::stable_sort(list.begin(), list.end(), [](auto a, auto b) {
    if (a->is_script != b->is_script) return !a->is_script;
    if (a->category != b->category) return a->category < b->category;
    return a->name < b->name;
  });
  return list;
}

std::vector<const AssetTypeInfo*> TypeRegistry::AssetTypes() const {
  std::vector<const AssetTypeInfo*> list;
  for (const auto& info : asset_types_) list.push_back(&info);
  return list;
}

bool TypeRegistry::UnregisterComponent(std::string_view name) {
  const size_t before = components_.size();
  std::erase_if(components_, [name](const ComponentInfo& info) {
    return info.name == name;
  });
  return components_.size() != before;
}

void TypeRegistry::ClearSchemaScripts() {
  std::erase_if(components_, [](const ComponentInfo& info) {
    return info.is_script && !info.attach;
  });
  std::erase_if(asset_types_, [](const AssetTypeInfo& info) {
    return info.from_game && !info.native_asset;
  });
}

void TypeRegistry::ClearGameTypes() {
  // Dynamically registered types are dropped here; native scripts
  // (MERCURY_SCRIPT) are linked into the executable and must stay.
  std::erase_if(components_, [](const ComponentInfo& info) {
    return info.is_script && info.attach && !info.native_script;
  });
  std::erase_if(asset_types_, [](const AssetTypeInfo& info) {
    return info.from_game && !info.native_asset;
  });
}

bool TypeRegistry::SerializeComponent(MapScene& scene, kEntityId entity,
                                      std::string_view type,
                                      mtext::PropertyList& out) const {
  const ComponentInfo* info = FindComponent(type);
  if (!info || !info->get_field) return false;
  out.clear();
  for (const FieldInfo& field : info->fields) {
    mtext::Variant value;
    if (info->get_field(scene, entity, field.name, &value)) {
      out.Set(field.name, std::move(value));
    }
  }
  return true;
}

bool TypeRegistry::DeserializeComponent(
    MapScene& scene, kEntityId entity, std::string_view type,
    const mtext::PropertyList& in,
    const ComponentDeserializeOptions& options) const {
  const ComponentInfo* info = FindComponent(type);
  if (!info || !info->set_field) return false;

  size_t applied = 0;
  for (const auto& property : in) {
    const FieldInfo* field = info->FindField(property.key);
    if (!field) continue;
    if (options.require_runtime_writable && !field->runtime_writable) continue;
    if (options.reject_non_finite && !IsFiniteValue(property.value)) {
      PDebug::warn("{} . {}: rejected a non-finite value", type, property.key);
      continue;
    }
    if (info->set_field(scene, entity, property.key, property.value)) {
      applied++;
    }
  }
  // A snapshot that changed nothing is a failed apply, not a silent success.
  return applied > 0;
}

bool TypeRegistry::SerializeComponent(MapScene& scene, kEntityId entity,
                                      std::string_view type,
                                      std::vector<uint8_t>& out) const {
  mtext::PropertyList properties;
  if (!SerializeComponent(scene, entity, type, properties)) return false;
  return EncodeProperties(properties, out);
}

bool TypeRegistry::DeserializeComponent(MapScene& scene, kEntityId entity,
                                        std::string_view type,
                                        std::span<const uint8_t> in) const {
  mtext::PropertyList properties;
  if (!DecodeProperties(in, properties)) return false;
  return DeserializeComponent(scene, entity, type, properties,
                              ComponentDeserializeOptions{});
}

bool TypeRegistry::SaveSchema(const std::filesystem::path& path) const {
  mtext::Document document;
  document.Add("mschema").attributes.Set("format", 2);
  for (const auto* info : Components()) {
    // Scripts and game-registered data components alike: the editor never runs
    // game code, so this file is the only way a game's custom types reach it.
    // Engine built-ins are left out; the editor already has them.
    if (!info->is_script && !info->from_game) continue;
    auto& script = document.Add("script");
    script.attributes.Set("name", info->name);
    // Every field is one [[field]] entry carrying its name, default value
    // and details. One representation, and file order is declaration order:
    // the reader sorts table keys, so fields cannot live in [script.props].
    for (const auto& field : info->fields) {
      auto& section = document.Add("field");
      section.attributes.Set("script", info->name);
      section.attributes.Set("name", field.name);
      section.properties.Set("default", field.default_value);
      if (field.type == FieldType::kEnum) {
        mtext::Array values;
        for (const auto& v : field.enum_values) values.emplace_back(v);
        section.properties.Set("enum", values);
      }
      if ((field.type == FieldType::kAsset || field.type == FieldType::kList) &&
          !field.asset_type.empty()) {
        section.properties.Set("asset_type", field.asset_type);
      }
      if (field.type == FieldType::kList) {
        section.properties.Set("element", FieldTypeName(field.element_type));
      }
      if (field.type == FieldType::kEvent)
        section.properties.Set("event", true);
      if (!field.tooltip.empty()) {
        section.properties.Set("tooltip", field.tooltip);
      }
    }
    for (const auto& method : info->methods) {
      auto& section = document.Add("method");
      section.attributes.Set("script", info->name);
      section.attributes.Set("name", method.name);
      section.attributes.Set("arg", method.arg);
    }
  }
  for (const auto& asset : asset_types_) {
    if (!asset.from_game) continue;
    auto& section = document.Add("asset");
    section.attributes.Set("name", asset.name);
    if (!asset.description.empty()) {
      section.attributes.Set("description", asset.description);
    }
    for (const auto& field : asset.fields) {
      section.properties.Set(field.name, field.default_value);
    }
  }
  return mtext::SaveFile(path, document);
}

void LogReflectionWarnings(const Reflector& reflector,
                           std::string_view context) {
  for (const auto& warning : reflector.GetWarnings()) {
    PDebug::warn("{}: {}", context, warning);
  }
}

}  // namespace Mercury
