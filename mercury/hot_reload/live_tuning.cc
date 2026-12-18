// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "hot_reload/live_tuning.h"

#include <cmath>
#include <format>

#include "components/components.h"
#include "debugger/debugger.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "scene/map_scene.h"
#include "scripting/type_registry.h"

namespace Mercury::hot_reload {

namespace {

bool IsFiniteNumber(double v) { return std::isfinite(v); }

}  // namespace

bool LivePropertyEditor::IsFiniteVariant(const mtext::Variant& value) {
  switch (value.GetType()) {
    case mtext::Variant::Type::kFloat: {
      const double* v = value.Get<double>();
      return v && IsFiniteNumber(*v);
    }
    case mtext::Variant::Type::kVector2: {
      const glm::vec2* v = value.Get<glm::vec2>();
      return v && std::isfinite(v->x) && std::isfinite(v->y);
    }
    case mtext::Variant::Type::kVector3: {
      const glm::vec3* v = value.Get<glm::vec3>();
      return v && std::isfinite(v->x) && std::isfinite(v->y) &&
             std::isfinite(v->z);
    }
    case mtext::Variant::Type::kColor: {
      const mtext::Color* c = value.Get<mtext::Color>();
      if (!c) return true;
      return std::isfinite(c->rgba.r) && std::isfinite(c->rgba.g) &&
             std::isfinite(c->rgba.b) && std::isfinite(c->rgba.a);
    }
    case mtext::Variant::Type::kArray: {
      const mtext::Array* arr = value.Get<mtext::Array>();
      if (!arr) return true;
      for (const auto& item : *arr) {
        if (!IsFiniteVariant(item)) return false;
      }
      return true;
    }
    default:
      return true;
  }
}

std::string LivePropertyEditor::MakeKey(bool is_material,
                                        std::string_view target,
                                        std::string_view component,
                                        std::string_view field) {
  return std::format("{}|{}|{}|{}", is_material ? "M" : "E", target, component,
                     field);
}

bool LivePropertyEditor::GetProperty(std::string_view node_path,
                                     std::string_view component,
                                     std::string_view field,
                                     mtext::Variant* out,
                                     std::string* error) const {
  if (!out) {
    if (error) *error = "output variant is null";
    return false;
  }
  const GameObject obj = scene_.Find(node_path);
  if (!obj.IsValid()) {
    if (error) *error = std::format("node not found: {}", node_path);
    return false;
  }
  const kEntityId entity = obj.GetEntity();

  // Transform is stored on Transform engine property rather than only
  // TransformComponent, so handle it directly when asked.
  if (component == "Transform") {
    if (const Transform* tr = scene_.Objects().GetProperty<Transform>(entity)) {
      if (field == "position") {
        *out = mtext::Variant(tr->GetPosition());
        return true;
      }
      if (field == "rotation") {
        *out = mtext::Variant(tr->GetRotate());
        return true;
      }
      if (field == "scale") {
        *out = mtext::Variant(tr->GetScale());
        return true;
      }
      if (error) *error = std::format("unknown Transform field: {}", field);
      return false;
    }
  }

  const ComponentInfo* info =
      TypeRegistry::Instance().FindComponent(component);
  if (!info || !info->has || !info->get_field) {
    if (error) *error = std::format("unknown component type: {}", component);
    return false;
  }
  if (!info->has(scene_, entity)) {
    if (error) {
      *error = std::format("node '{}' has no '{}' component", node_path,
                           component);
    }
    return false;
  }
  if (!info->get_field(scene_, entity, field, out)) {
    if (error) {
      *error = std::format("field '{}' not found on '{}.{}'", field, node_path,
                           component);
    }
    return false;
  }
  return true;
}

void LivePropertyEditor::SyncAfterSet(uint32_t entity_id,
                                      std::string_view component,
                                      std::string_view /*field*/) {
  const kEntityId entity = static_cast<kEntityId>(entity_id);
  if (component == "Transform") {
    scene_.OnLocalTransformChanged(entity);
    scene_.UpdateEntityTransformHierarchy(entity);
  } else if (component == "MeshRenderer") {
    if (auto* mr = scene_.Objects().GetProperty<MeshRenderer>(entity)) {
      RebuildMeshRenderer(scene_, entity, *mr);
    }
  } else if (component == "DirectionalLight" || component == "PointLight" ||
             component == "SpotLight" || component == "AreaLight" ||
             component == "PostProcessVolume") {
    scene_.RefreshEnvironment();
  }
}

LiveEditResult LivePropertyEditor::SetProperty(std::string_view node_path,
                                               std::string_view component,
                                               std::string_view field,
                                               const mtext::Variant& value) {
  LiveEditResult result;
  if (!IsFiniteVariant(value)) {
    result.error =
        std::format("rejected non-finite value for '{}.{}.{}'", node_path,
                    component, field);
    return result;
  }
  const GameObject obj = scene_.Find(node_path);
  if (!obj.IsValid()) {
    result.error = std::format("node not found: {}", node_path);
    return result;
  }
  const kEntityId entity = obj.GetEntity();

  // Capture previous value before writing.
  std::string get_err;
  if (!GetProperty(node_path, component, field, &result.previous, &get_err)) {
    result.error = get_err;
    return result;
  }

  // Transform fast-path: update live Transform component directly so hierarchy
  // and physics pick up position/rotation/scale immediately.
  if (component == "Transform") {
    auto* tr = scene_.Objects().GetProperty<Transform>(entity);
    if (!tr) {
      result.error = std::format("node '{}' has no Transform", node_path);
      return result;
    }
    auto to_vec3 = [](const mtext::Variant& v, glm::vec3* out) -> bool {
      if (const auto* p = v.Get<glm::vec3>()) {
        *out = *p;
        return true;
      }
      if (const auto* arr = v.Get<mtext::Array>(); arr && arr->size() == 3) {
        auto x = (*arr)[0].ToFloat();
        auto y = (*arr)[1].ToFloat();
        auto z = (*arr)[2].ToFloat();
        if (x && y && z) {
          *out = glm::vec3(static_cast<float>(*x), static_cast<float>(*y),
                           static_cast<float>(*z));
          return true;
        }
      }
      return false;
    };
    glm::vec3 v3(0.0f);
    if (!to_vec3(value, &v3)) {
      result.error =
          std::format("Transform.{} expects a vec3 value", field);
      return result;
    }
    if (field == "position") {
      tr->SetPosition(v3);
    } else if (field == "rotation") {
      tr->SetRotate(v3);
    } else if (field == "scale") {
      tr->SetScale(v3);
    } else {
      result.error = std::format("unknown Transform field: {}", field);
      return result;
    }
    if (auto* tc = scene_.Objects().GetProperty<TransformComponent>(entity)) {
      if (field == "position") tc->position = v3;
      if (field == "rotation") tc->rotation = v3;
      if (field == "scale") tc->scale = v3;
    }
    SyncAfterSet(static_cast<uint32_t>(entity), component, field);
    result.applied = mtext::Variant(v3);
    result.ok = true;
  } else {
    const ComponentInfo* info =
        TypeRegistry::Instance().FindComponent(component);
    if (!info || !info->set_field) {
      result.error =
          std::format("component '{}' does not support live editing", component);
      return result;
    }
    if (!info->has || !info->has(scene_, entity)) {
      result.error = std::format("node '{}' has no '{}' component", node_path,
                                 component);
      return result;
    }
    // Note: if the caller sent a plain JSON array [x,y,z] or [r,g,b,a], check
    // the FieldInfo type and coerce cleanly so LLMs/CLI can pass natural JSON.
    mtext::Variant coerced = value;
    if (const FieldInfo* fi = info->FindField(field)) {
      if (const auto* arr = value.Get<mtext::Array>()) {
        if (fi->type == FieldType::kVector2 && arr->size() == 2) {
          auto x = (*arr)[0].ToFloat();
          auto y = (*arr)[1].ToFloat();
          if (x && y) {
            coerced = mtext::Variant(
                glm::vec2(static_cast<float>(*x), static_cast<float>(*y)));
          }
        } else if (fi->type == FieldType::kVector3 && arr->size() == 3) {
          auto x = (*arr)[0].ToFloat();
          auto y = (*arr)[1].ToFloat();
          auto z = (*arr)[2].ToFloat();
          if (x && y && z) {
            coerced = mtext::Variant(glm::vec3(static_cast<float>(*x),
                                               static_cast<float>(*y),
                                               static_cast<float>(*z)));
          }
        } else if (fi->type == FieldType::kColor &&
                   (arr->size() == 3 || arr->size() == 4)) {
          auto r = (*arr)[0].ToFloat();
          auto g = (*arr)[1].ToFloat();
          auto b = (*arr)[2].ToFloat();
          auto a = arr->size() == 4 ? (*arr)[3].ToFloat()
                                    : std::optional<double>(1.0);
          if (r && g && b && a) {
            coerced = mtext::Variant(mtext::Color{glm::vec4(
                static_cast<float>(*r), static_cast<float>(*g),
                static_cast<float>(*b), static_cast<float>(*a))});
          }
        }
      } else if (fi->type == FieldType::kAsset) {
        if (const auto s = value.ToString()) {
          coerced = mtext::Variant(mtext::Resource{*s});
        }
      } else if (fi->type == FieldType::kNodeRef) {
        if (const auto s = value.ToString()) {
          coerced = mtext::Variant(mtext::NodePath{*s});
        }
      }
    }
    if (!IsFiniteVariant(coerced)) {
      result.error =
          std::format("rejected non-finite value for '{}.{}.{}'", node_path,
                      component, field);
      return result;
    }
    if (!info->set_field(scene_, entity, field, coerced)) {
      result.error = std::format("failed to set '{}.{}.{}' (type mismatch?)",
                                 node_path, component, field);
      return result;
    }
    SyncAfterSet(static_cast<uint32_t>(entity), component, field);
    info->get_field(scene_, entity, field, &result.applied);
    result.ok = true;
  }

  const std::string key = MakeKey(false, node_path, component, field);
  auto it = overrides_.find(key);
  if (it == overrides_.end()) {
    overrides_.emplace(key,
                       LiveOverrideEntry{std::string(node_path),
                                         std::string(component),
                                         std::string(field), false,
                                         result.previous, result.applied});
  } else {
    it->second.current = result.applied;
  }
  return result;
}

bool LivePropertyEditor::GetMaterialProperty(std::string_view res_path,
                                             std::string_view field,
                                             mtext::Variant* out,
                                             std::string* error) const {
  if (!out) {
    if (error) *error = "output variant is null";
    return false;
  }
  auto asset = scene_.Assets().Load(res_path);
  if (!asset) {
    if (error) *error = std::format("material asset not found: {}", res_path);
    return false;
  }
  if (const mtext::Variant* val = asset->properties.Get(field)) {
    *out = *val;
    return true;
  }
  // Fall back to AssetTypeInfo default value if field exists on the schema.
  if (const AssetTypeInfo* info =
          TypeRegistry::Instance().FindAssetType(asset->type)) {
    if (const FieldInfo* fi = info->FindField(field)) {
      *out = fi->default_value;
      return true;
    }
  }
  if (error) {
    *error = std::format("field '{}' not found on material '{}'", field,
                         res_path);
  }
  return false;
}

LiveEditResult LivePropertyEditor::SetMaterialProperty(
    std::string_view res_path, std::string_view field,
    const mtext::Variant& value, bool persist) {
  LiveEditResult result;
  if (!IsFiniteVariant(value)) {
    result.error =
        std::format("rejected non-finite value for material '{}.{}'", res_path,
                    field);
    return result;
  }
  auto existing = scene_.Assets().Load(res_path);
  if (!existing) {
    result.error = std::format("material asset not found: {}", res_path);
    return result;
  }

  // Record baseline value before mutation.
  std::string get_err;
  if (!GetMaterialProperty(res_path, field, &result.previous, &get_err)) {
    // Allow setting a newly specified material field even if omitted on disk.
    result.previous = mtext::Variant();
  }

  // Coerce plain arrays into Color / Vector2 / Vector3 when schema says so.
  mtext::Variant coerced = value;
  if (const AssetTypeInfo* info =
          TypeRegistry::Instance().FindAssetType(existing->type)) {
    if (const FieldInfo* fi = info->FindField(field)) {
      if (const auto* arr = value.Get<mtext::Array>()) {
        if (fi->type == FieldType::kColor &&
            (arr->size() == 3 || arr->size() == 4)) {
          auto r = (*arr)[0].ToFloat();
          auto g = (*arr)[1].ToFloat();
          auto b = (*arr)[2].ToFloat();
          auto a = arr->size() == 4 ? (*arr)[3].ToFloat()
                                    : std::optional<double>(1.0);
          if (r && g && b && a) {
            coerced = mtext::Variant(mtext::Color{glm::vec4(
                static_cast<float>(*r), static_cast<float>(*g),
                static_cast<float>(*b), static_cast<float>(*a))});
          }
        } else if (fi->type == FieldType::kVector2 && arr->size() == 2) {
          auto x = (*arr)[0].ToFloat();
          auto y = (*arr)[1].ToFloat();
          if (x && y) {
            coerced = mtext::Variant(
                glm::vec2(static_cast<float>(*x), static_cast<float>(*y)));
          }
        } else if (fi->type == FieldType::kVector3 && arr->size() == 3) {
          auto x = (*arr)[0].ToFloat();
          auto y = (*arr)[1].ToFloat();
          auto z = (*arr)[2].ToFloat();
          if (x && y && z) {
            coerced = mtext::Variant(glm::vec3(static_cast<float>(*x),
                                               static_cast<float>(*y),
                                               static_cast<float>(*z)));
          }
        }
      } else if (fi->type == FieldType::kAsset) {
        if (const auto s = value.ToString()) {
          coerced = mtext::Variant(mtext::Resource{*s});
        }
      }
    }
  }

  Asset updated = *existing;
  updated.properties.Set(field, coerced);

  if (persist) {
    if (!scene_.Assets().Save(updated)) {
      result.error = std::format("failed to persist asset '{}'", res_path);
      return result;
    }
  } else {
    // Store in-memory snapshot in AssetDatabase so LoadAs<MaterialAsset> sees
    // the live tweak immediately without overwriting the disk file.
    scene_.Assets().SetOverride(res_path,
                                std::make_shared<Asset>(updated));
  }

  scene_.ReloadMaterialReferences(res_path);
  result.applied = coerced;
  result.ok = true;

  const std::string key = MakeKey(true, res_path, updated.type, field);
  auto it = overrides_.find(key);
  if (it == overrides_.end()) {
    overrides_.emplace(
        key, LiveOverrideEntry{std::string(res_path), updated.type,
                               std::string(field), true, result.previous,
                               result.applied});
  } else {
    it->second.current = result.applied;
  }
  return result;
}

std::vector<LiveOverrideEntry> LivePropertyEditor::ListOverrides() const {
  std::vector<LiveOverrideEntry> list;
  list.reserve(overrides_.size());
  for (const auto& [key, entry] : overrides_) list.push_back(entry);
  return list;
}

bool LivePropertyEditor::RevertOverride(std::string_view node_path,
                                        std::string_view component,
                                        std::string_view field,
                                        std::string* error) {
  const std::string key = MakeKey(false, node_path, component, field);
  auto it = overrides_.find(key);
  if (it == overrides_.end()) {
    if (error) {
      *error = std::format("no live override for '{}.{}.{}'", node_path,
                           component, field);
    }
    return false;
  }
  const mtext::Variant original = it->second.original;
  overrides_.erase(it);
  LiveEditResult res = SetProperty(node_path, component, field, original);
  // Remove the re-recorded override entry created by SetProperty.
  overrides_.erase(key);
  if (!res.ok && error) *error = res.error;
  return res.ok;
}

bool LivePropertyEditor::RevertMaterialOverride(std::string_view res_path,
                                                std::string_view field,
                                                std::string* error) {
  for (auto it = overrides_.begin(); it != overrides_.end(); ++it) {
    if (!it->second.is_material) continue;
    if (it->second.target != res_path || it->second.field != field) continue;
    const mtext::Variant original = it->second.original;
    const std::string key = it->first;
    overrides_.erase(it);
    scene_.Assets().ForgetOverride(res_path);
    auto asset = scene_.Assets().Load(res_path);
    if (asset && !original.IsNil()) {
      Asset reverted = *asset;
      reverted.properties.Set(field, original);
      // Only keep as memory override if there are still other overrides on
      // the same material.
      bool has_other = false;
      for (const auto& [k, e] : overrides_) {
        if (e.is_material && e.target == res_path) {
          reverted.properties.Set(e.field, e.current);
          has_other = true;
        }
      }
      if (has_other) {
        scene_.Assets().SetOverride(res_path,
                                    std::make_shared<Asset>(reverted));
      }
    }
    scene_.ReloadMaterialReferences(res_path);
    return true;
  }
  if (error) {
    *error = std::format("no live override for material '{}.{}'", res_path,
                         field);
  }
  return false;
}

size_t LivePropertyEditor::RevertAll() {
  const auto entries = ListOverrides();
  size_t reverted = 0;
  for (const auto& entry : entries) {
    if (entry.is_material) {
      if (RevertMaterialOverride(entry.target, entry.field)) reverted++;
    } else {
      if (RevertOverride(entry.target, entry.component, entry.field)) reverted++;
    }
  }
  overrides_.clear();
  return reverted;
}

size_t LivePropertyEditor::ApplyOverridesToMap(Map& map,
                                               bool persist_materials) {
  size_t applied = 0;
  // Build path -> MapNode* index once.
  for (const auto& [key, entry] : overrides_) {
    if (entry.is_material) {
      if (persist_materials) {
        if (auto asset = scene_.Assets().Load(entry.target)) {
          Asset saved = *asset;
          saved.properties.Set(entry.field, entry.current);
          if (scene_.Assets().Save(saved)) {
            scene_.Assets().ForgetOverride(entry.target);
            applied++;
          }
        }
      }
      continue;
    }

    // Resolve node path -> node uid using the live scene first, falling back
    // to direct path lookup in `map`.
    MapNode* node = nullptr;
    const GameObject obj = scene_.Find(entry.target);
    if (obj.IsValid()) {
      const uint64_t uid = scene_.GetNodeUid(obj.GetEntity());
      if (uid != 0) node = map.FindByUid(uid);
    }
    if (!node) node = map.FindNode(entry.target);
    if (!node) continue;

    ComponentData* comp = node->FindComponent(entry.component);
    if (!comp) {
      if (entry.component == "Transform") {
        node->components.push_back(ComponentData{"Transform", {}});
        comp = &node->components.back();
      } else {
        continue;
      }
    }
    comp->properties.Set(entry.field, entry.current);
    applied++;
  }
  return applied;
}

}  // namespace Mercury::hot_reload
