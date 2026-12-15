// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// The scene write tool group: apply_scene_operations (a batch of edits as one
// undo step), select_node, save_map, undo and redo. The Go catalogue (the specs
// and the argument schemas agents read) is
// cli/internal/catalogue/catalogue.go (for scene_write.rs; the field names
// parsed here are the ones declared there.
//
// How a batch is applied (apply_scene_operations)
//
//   1. Parse and check every operation without touching the map: the shape
//      and unknown fields, component types and fields against the
//      TypeRegistry, values with JsonToPropertyValue (res:// files must
//      exist), prefab files, aliases (an alias must be defined by an earlier
//      operation's "id") and node reference syntax. All errors are collected;
//      with "dry_run" a uid/path is also required to name a node in the map
//      as it is BEFORE the batch, and the response reports the errors without
//      starting an edit. Real applies leave path existence to step 2, which
//      sees the nodes earlier operations created, renamed and reparented.
//   2. Apply the operations in order to the open map, inside one editor edit
//      (BeginEdit .. MarkChanged .. CommitEdit), after taking a copy of the
//      map. What only the live map can answer (does that path name a node?
//      would that reparent make a cycle? does the node have that component?)
//      fails here; a failure restores the copy, so nothing of the batch
//      remains, and the editor's undo history was never touched. Nothing
//      notifies the editor (MarkChanged) until every operation succeeded.
//   3. On success one MarkChanged records ONE undo step for the whole batch.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "components/components.h"
#include "editor_scene.h"
#include "introspection/introspection.h"
#include "rpc/tool_registry.h"
#include "rpc/tools/scene_json.h"
#include "rpc/tools/spatial_math.h"
#include "os/filesystem.h"
#include "project/map.h"
#include "project/prefab_cache.h"
#include "project/project.h"
#include "properties/transform.h"
#include "scripting/reflection.h"
#include "scripting/type_registry.h"

namespace Mercury {

namespace {

using nlohmann::json;
using rpc::ToolResult;

constexpr size_t kMaxOperations = 1000;
// Recomputed transforms (reparent keeping the world transform) are rounded to
// this many steps per unit so float noise does not reach the saved map.
constexpr float kRoundScale = 1.0e5f;
constexpr float kSameEpsilon = 1.0e-4f;

// ------------------------------------------------------------------ Errors --

// What went wrong with one operation, before the index prefix is added.
struct Failure {
  std::string message;
  std::string suggestion;  // the bare did-you-mean candidate, or ""
};

std::string DidYouMean(const std::string& suggestion) {
  return suggestion.empty()
             ? std::string()
             : std::format(" (did you mean \"{}\"?)", suggestion);
}

// The best match for `word` among `candidates`, or "".
std::string Closest(const std::string& word,
                    const std::vector<std::string>& candidates) {
  const auto close = introspection::Suggest(word, candidates, 1);
  return close.empty() ? std::string() : close.front();
}

bool Fail(Failure* failure, std::string message, std::string suggestion = {}) {
  failure->message = std::move(message);
  failure->suggestion = std::move(suggestion);
  return false;
}

// An unknown name: "<what> "<name>" ... (did you mean "<best>"?)".
bool FailUnknown(Failure* failure, const std::string& what,
                 const std::string& name,
                 const std::vector<std::string>& candidates) {
  const std::string best = Closest(name, candidates);
  return Fail(failure,
              std::format("unknown {} \"{}\"{}", what, name, DidYouMean(best)),
              best);
}

ToolResult ErrorResult(std::string message, std::string suggestion = {}) {
  json result{{"error", std::move(message)}};
  if (!suggestion.empty()) result["suggestion"] = std::move(suggestion);
  return ToolResult{false, std::move(result), {}};
}

// ----------------------------------------------------------- Parsed model --

enum class OpKind {
  kCreate,
  kInstantiatePrefab,
  kDelete,
  kReparent,
  kSetTransform,
  kSetProperty,
  kAddComponent,
  kRemoveComponent,
  kPlace,
};

struct KindName {
  const char* name;
  OpKind kind;
};
constexpr KindName kKinds[] = {
    {"create", OpKind::kCreate},
    {"instantiate_prefab", OpKind::kInstantiatePrefab},
    {"delete", OpKind::kDelete},
    {"reparent", OpKind::kReparent},
    {"set_transform", OpKind::kSetTransform},
    {"set_property", OpKind::kSetProperty},
    {"add_component", OpKind::kAddComponent},
    {"remove_component", OpKind::kRemoveComponent},
    {"place", OpKind::kPlace},
};

// The keys each kind accepts (besides "op"); anything else is an error with a
// did-you-mean, so a typo does not silently do nothing.
// Keep cli/internal/catalogue/catalogue.go (sceneOperationDef) in sync: its
// oneOf branch for each op lists exactly these keys, and its required lists
// match what ParseOperation below requires.
std::vector<std::string> AllowedKeys(OpKind kind) {
  switch (kind) {
    case OpKind::kCreate:
      return {"name", "parent", "transform", "components", "id"};
    case OpKind::kInstantiatePrefab:
      return {"prefab", "parent", "name", "transform", "id"};
    case OpKind::kDelete:
      return {"node"};
    case OpKind::kReparent:
      return {"node", "new_parent", "keep_world_transform"};
    case OpKind::kSetTransform:
      return {"node", "position", "rotation_euler_degrees", "rotation_quat",
              "scale"};
    case OpKind::kSetProperty:
      return {"node", "component", "field", "value"};
    case OpKind::kAddComponent:
      return {"node", "type", "props"};
    case OpKind::kRemoveComponent:
      return {"node", "type"};
    case OpKind::kPlace:
      return {"node",         "on", "offset", "face", "align_to_surface",
              "avoid_overlap"};
  }
  return {};
}

struct TransformSpec {
  std::optional<glm::vec3> position;
  std::optional<glm::vec3> euler_degrees;
  std::optional<glm::vec3> scale;
  bool Any() const { return position || euler_degrees || scale; }
};

struct PropValue {
  FieldInfo field;
  mtext::Variant value;
};

struct ComponentSpec {
  std::string type;
  std::vector<PropValue> props;
};

struct Operation {
  size_t index = 0;
  OpKind kind = OpKind::kCreate;
  std::string kind_name;
  std::string id;  // alias, "" when none
  json node;       // node references as the client wrote them
  json parent;     // null when absent (the root)
  json new_parent;
  std::string name;
  std::string prefab;
  const Map* prefab_map = nullptr;  // owned by the scene's PrefabCache
  TransformSpec transform;
  std::vector<ComponentSpec> components;  // create
  std::string type;    // component type for the component ops
  PropValue property;  // set_property
  bool keep_world_transform = true;
  // place op fields
  bool place_on_ground = false;
  json place_on_node;
  glm::vec3 place_offset{0.0f};
  bool has_face_point = false;
  glm::vec3 face_point{0.0f};
  json face_node;
  bool align_to_surface = false;
  bool avoid_overlap = false;
};

// ------------------------------------------------------------ Op parsing ----

bool IsAbsent(const json& object, const char* key) {
  return !object.contains(key) || object.at(key).is_null();
}

bool GetString(const json& object, const char* key, bool required,
               std::string* out, Failure* failure) {
  if (IsAbsent(object, key)) {
    if (required) return Fail(failure, std::format("missing \"{}\"", key));
    return true;
  }
  const json& value = object.at(key);
  if (!value.is_string() || value.get_ref<const std::string&>().empty()) {
    return Fail(failure, std::format("\"{}\" must be a non-empty string", key));
  }
  *out = value.get<std::string>();
  return true;
}

bool CheckKeys(const json& object, const std::vector<std::string>& allowed,
               const std::string& what, Failure* failure) {
  for (const auto& [key, value] : object.items()) {
    if (std::find(allowed.begin(), allowed.end(), key) != allowed.end()) {
      continue;
    }
    const std::string best = Closest(key, allowed);
    std::string list;
    for (const std::string& name : allowed) {
      list += (list.empty() ? "" : ", ") + name;
    }
    return Fail(failure,
                std::format("unknown field \"{}\" in {}{}; the fields are: {}",
                            key, what, DidYouMean(best), list),
                best);
  }
  return true;
}

// A node reference: {"uid"}, {"path"} or {"alias"}. `aliases` are the ids
// earlier operations define.
bool CheckRef(const json& ref, const char* field,
              const std::set<std::string>& aliases, Failure* failure) {
  if (ref.is_object() && ref.contains("alias")) {
    if (ref.size() != 1 || !ref.at("alias").is_string() ||
        ref.at("alias").get_ref<const std::string&>().empty()) {
      return Fail(failure, std::format("\"{}\": an alias reference is exactly "
                                       "{{\"alias\": \"<id>\"}}, got {}",
                                       field, ref.dump()));
    }
    const std::string id = ref.at("alias").get<std::string>();
    if (!aliases.contains(id)) {
      const std::string best =
          Closest(id, std::vector<std::string>(aliases.begin(), aliases.end()));
      return Fail(failure,
                  std::format("\"{}\": alias \"{}\" is not defined by an "
                              "earlier operation (give that operation "
                              "\"id\": \"{}\"){}",
                              field, id, id, DidYouMean(best)),
                  best);
    }
    return true;
  }
  std::string error;
  if (!rpc::NodeSelector::Parse(ref, nullptr, &error)) {
    return Fail(failure, std::format("\"{}\": {}", field, error));
  }
  return true;
}

// Syntax was checked by CheckRef; this asks the map whether a uid/path names a
// node. Aliases and absent parents are resolved later, against the live map.
// Used only by a dry run, against the map as it is BEFORE the batch: a path an
// earlier operation would create, rename or reparent is reported as missing
// even though a real apply would resolve it in pass 2.
bool CheckRefExists(EditorScene& scene, const json& ref, const char* field,
                    Failure* failure) {
  if (ref.is_null() || (ref.is_object() && ref.contains("alias"))) return true;
  std::string error;
  std::string suggestion;
  if (!rpc::ResolveNode(scene, ref, &error, &suggestion)) {
    return Fail(failure, std::format("\"{}\": {}", field, error), suggestion);
  }
  return true;
}

bool ParseVec3(const json& value, const char* key, glm::vec3* out,
               Failure* failure) {
  FieldInfo field;
  field.name = key;
  field.type = FieldType::kVector3;
  mtext::Variant parsed;
  std::string error;
  if (!rpc::JsonToPropertyValue(field, value, parsed, &error)) {
    return Fail(failure, error);
  }
  *out = *parsed.Get<glm::vec3>();
  return true;
}

// {position, rotation_euler_degrees | rotation_quat, scale}. The quaternion
// is stored as Euler degrees, the way the Transform component holds rotation.
bool ParseTransform(const json& object, TransformSpec* out, Failure* failure) {
  if (!object.is_object()) {
    return Fail(failure,
                "a transform must be an object like {\"position\": "
                "[x, y, z], \"rotation_euler_degrees\": [x, y, z], "
                "\"scale\": [x, y, z]}");
  }
  if (!CheckKeys(
          object,
          {"position", "rotation_euler_degrees", "rotation_quat", "scale"},
          "a transform", failure)) {
    return false;
  }
  TransformSpec spec;
  glm::vec3 vec;
  if (!IsAbsent(object, "position")) {
    if (!ParseVec3(object.at("position"), "position", &vec, failure)) {
      return false;
    }
    spec.position = vec;
  }
  if (!IsAbsent(object, "scale")) {
    if (!ParseVec3(object.at("scale"), "scale", &vec, failure)) return false;
    spec.scale = vec;
  }
  const bool has_euler = !IsAbsent(object, "rotation_euler_degrees");
  const bool has_quat = !IsAbsent(object, "rotation_quat");
  if (has_euler && has_quat) {
    return Fail(failure,
                "give either \"rotation_euler_degrees\" or \"rotation_quat\", "
                "not both");
  }
  if (has_euler) {
    if (!ParseVec3(object.at("rotation_euler_degrees"),
                   "rotation_euler_degrees", &vec, failure)) {
      return false;
    }
    spec.euler_degrees = vec;
  }
  if (has_quat) {
    const json& quat = object.at("rotation_quat");
    bool good = quat.is_array() && quat.size() == 4;
    double v[4] = {0, 0, 0, 0};
    for (size_t i = 0; good && i < 4; i++) {
      good = quat[i].is_number() && std::isfinite(quat[i].get<double>());
      if (good) v[i] = quat[i].get<double>();
    }
    const double length =
        std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]);
    if (!good) {
      return Fail(failure,
                  "\"rotation_quat\" must be [x, y, z, w] with finite numbers");
    }
    if (length < 1.0e-9) {
      return Fail(failure, "\"rotation_quat\" must not be all zeros");
    }
    // In double precision: near +-90 degrees about Y the conversion amplifies
    // float rounding into visible error. Same convention as
    // Transform::QuatToEuler (glm::eulerAngles, degrees about X, Y, Z).
    const glm::dquat rotation(v[3] / length, v[0] / length, v[1] / length,
                              v[2] / length);
    glm::vec3 degrees(glm::degrees(glm::eulerAngles(rotation)));
    for (int i = 0; i < 3; i++) {
      degrees[i] = std::round(degrees[i] * kRoundScale) / kRoundScale + 0.0f;
    }
    spec.euler_degrees = degrees;
  }
  *out = spec;
  return true;
}

bool FindComponentType(const std::string& type, const ComponentInfo** out,
                       Failure* failure) {
  const ComponentInfo* info = TypeRegistry::Instance().FindComponent(type);
  if (info) {
    *out = info;
    return true;
  }
  std::vector<std::string> names;
  for (const ComponentInfo* component : TypeRegistry::Instance().Components()) {
    names.push_back(component->name);
  }
  return FailUnknown(failure, "component type", type, names);
}

bool FindField(const ComponentInfo& info, const std::string& name,
               const FieldInfo** out, Failure* failure) {
  if (const FieldInfo* field = info.FindField(name)) {
    *out = field;
    return true;
  }
  std::vector<std::string> names;
  for (const FieldInfo& field : info.fields) names.push_back(field.name);
  const std::string best = Closest(name, names);
  std::string list;
  for (const std::string& field : names) {
    list += (list.empty() ? "" : ", ") + field;
  }
  return Fail(
      failure,
      std::format("component \"{}\" has no field \"{}\"{}{}", info.name, name,
                  DidYouMean(best),
                  list.empty() ? std::string()
                               : std::format("; its fields are: {}", list)),
      best);
}

bool ParseProps(const ComponentInfo& info, const json& props,
                const Project* project, std::vector<PropValue>* out,
                Failure* failure) {
  if (!props.is_object()) {
    return Fail(failure,
                std::format("\"props\" of {} must be an object of field "
                            "values",
                            info.name));
  }
  for (const auto& [key, value] : props.items()) {
    const FieldInfo* field = nullptr;
    if (!FindField(info, key, &field, failure)) return false;
    mtext::Variant parsed;
    std::string error;
    if (!rpc::JsonToPropertyValue(*field, value, parsed, &error, project)) {
      return Fail(failure,
                  std::format("component \"{}\": {}", info.name, error));
    }
    out->push_back(PropValue{*field, std::move(parsed)});
  }
  return true;
}

bool ResExists(const Project& project, const std::string& path) {
  const std::filesystem::path file = project.Resolve(path);
  if (file.empty()) return false;
  if (os::IsPacked(file)) return true;
  std::error_code ec;
  return std::filesystem::exists(file, ec);
}

bool CheckPrefab(EditorScene& scene, const std::string& path, const Map** out,
                 Failure* failure) {
  const std::shared_ptr<Project> project = scene.GetProject();
  if (!project) return Fail(failure, "no project is open");
  if (!IsResPath(path) || !path.ends_with(kPrefabExtension)) {
    return Fail(failure, std::format("\"{}\" is not a prefab path like "
                                     "\"res://prefabs/crate.mprefab\"",
                                     path));
  }
  if (!ResExists(*project, path)) {
    const std::string best =
        Closest(path, scene.ListProjectFiles({".mprefab"}));
    return Fail(
        failure,
        std::format("prefab {} does not exist{}", path, DidYouMean(best)),
        best);
  }
  const Map* prefab = scene.GetPrefabCache().Get(path);
  if (!prefab) {
    return Fail(failure, std::format("prefab {} could not be loaded (see the "
                                     "editor console)",
                                     path));
  }
  *out = prefab;
  return true;
}

bool ParseComponents(const json& list, const Project* project,
                     std::vector<ComponentSpec>* out, Failure* failure) {
  if (!list.is_array()) {
    return Fail(failure,
                "\"components\" must be an array of {\"type\": ..., "
                "\"props\": {...}}");
  }
  std::set<std::string> seen;
  for (size_t i = 0; i < list.size(); i++) {
    const json& entry = list[i];
    const std::string where = std::format("components[{}]", i);
    if (!entry.is_object()) {
      return Fail(failure, where + " must be an object {\"type\": ...}");
    }
    if (!CheckKeys(entry, {"type", "props"}, where, failure)) return false;
    ComponentSpec spec;
    if (!GetString(entry, "type", true, &spec.type, failure)) {
      failure->message = where + ": " + failure->message;
      return false;
    }
    if (spec.type == "Transform") {
      return Fail(failure, where +
                               ": a node always has its Transform; set it with "
                               "\"transform\" instead");
    }
    if (!seen.insert(spec.type).second) {
      return Fail(failure,
                  std::format("{}: the node would get two \"{}\" components; "
                              "a node holds one of each type",
                              where, spec.type));
    }
    const ComponentInfo* info = nullptr;
    if (!FindComponentType(spec.type, &info, failure)) {
      failure->message = where + ": " + failure->message;
      return false;
    }
    if (!IsAbsent(entry, "props") &&
        !ParseProps(*info, entry.at("props"), project, &spec.props, failure)) {
      failure->message = where + ": " + failure->message;
      return false;
    }
    out->push_back(std::move(spec));
  }
  return true;
}

// Validates and publishes an operation's `id` alias. Published as soon as the
// id is known to be usable, so a later operation can still refer to it when
// something else in this operation turns out to be wrong.
bool DefineAlias(const json& json_op, size_t index, std::string* id,
                 std::set<std::string>* aliases,
                 std::map<std::string, size_t>* alias_owner, Failure* failure) {
  if (!GetString(json_op, "id", false, id, failure)) return false;
  if (id->empty()) return true;
  const auto taken = alias_owner->find(*id);
  if (taken != alias_owner->end()) {
    return Fail(failure, std::format("\"id\" \"{}\" is already used by "
                                     "operations[{}]; an alias names one node",
                                     *id, taken->second));
  }
  aliases->insert(*id);
  (*alias_owner)[*id] = index;
  return true;
}

// Fills `op` from `json_op` (everything that does not need the live map).
bool ParseOperation(EditorScene& scene, const json& json_op, size_t index,
                    std::set<std::string>* aliases,
                    std::map<std::string, size_t>* alias_owner, Operation* op,
                    Failure* failure) {
  const Project* project = scene.GetProject().get();
  op->index = index;
  if (!json_op.is_object()) {
    return Fail(failure,
                "an operation must be an object like {\"op\": "
                "\"create\", ...}");
  }
  if (!json_op.contains("op") || !json_op.at("op").is_string()) {
    return Fail(failure,
                "missing \"op\" (one of create, instantiate_prefab, "
                "delete, reparent, set_transform, set_property, "
                "add_component, remove_component)");
  }
  const std::string kind_name = json_op.at("op").get<std::string>();
  op->kind_name = kind_name;
  bool known = false;
  for (const KindName& entry : kKinds) {
    if (kind_name == entry.name) {
      op->kind = entry.kind;
      known = true;
    }
  }
  if (!known) {
    std::vector<std::string> names;
    for (const KindName& entry : kKinds) names.push_back(entry.name);
    return FailUnknown(failure, "operation", kind_name, names);
  }
  std::vector<std::string> allowed = AllowedKeys(op->kind);
  allowed.push_back("op");
  if (!CheckKeys(json_op, allowed, "this operation", failure)) return false;

  auto require_ref = [&](const char* key, json* out) {
    if (IsAbsent(json_op, key))
      return Fail(failure, std::format("missing \"{}\"", key));
    if (!CheckRef(json_op.at(key), key, *aliases, failure)) return false;
    *out = json_op.at(key);
    return true;
  };
  auto optional_ref = [&](const char* key, json* out) {
    if (IsAbsent(json_op, key)) return true;
    if (!CheckRef(json_op.at(key), key, *aliases, failure)) return false;
    *out = json_op.at(key);
    return true;
  };
  auto define_alias = [&]() {
    return DefineAlias(json_op, index, &op->id, aliases, alias_owner, failure);
  };

  switch (op->kind) {
    case OpKind::kCreate: {
      if (!GetString(json_op, "name", true, &op->name, failure) ||
          !optional_ref("parent", &op->parent) || !define_alias()) {
        return false;
      }
      if (!IsAbsent(json_op, "transform") &&
          !ParseTransform(json_op.at("transform"), &op->transform, failure)) {
        failure->message = "transform: " + failure->message;
        return false;
      }
      if (!IsAbsent(json_op, "components") &&
          !ParseComponents(json_op.at("components"), project, &op->components,
                           failure)) {
        return false;
      }
      return true;
    }
    case OpKind::kInstantiatePrefab: {
      if (!GetString(json_op, "prefab", true, &op->prefab, failure) ||
          !GetString(json_op, "name", false, &op->name, failure) ||
          !optional_ref("parent", &op->parent) || !define_alias()) {
        return false;
      }
      if (!CheckPrefab(scene, op->prefab, &op->prefab_map, failure))
        return false;
      if (op->name.empty()) {
        op->name = std::filesystem::path(op->prefab).stem().string();
      }
      if (!IsAbsent(json_op, "transform") &&
          !ParseTransform(json_op.at("transform"), &op->transform, failure)) {
        failure->message = "transform: " + failure->message;
        return false;
      }
      return true;
    }
    case OpKind::kDelete:
      return require_ref("node", &op->node);
    case OpKind::kReparent: {
      if (!require_ref("node", &op->node) ||
          !require_ref("new_parent", &op->new_parent)) {
        return false;
      }
      if (!IsAbsent(json_op, "keep_world_transform")) {
        const json& keep = json_op.at("keep_world_transform");
        if (!keep.is_boolean()) {
          return Fail(failure,
                      "\"keep_world_transform\" must be true or false");
        }
        op->keep_world_transform = keep.get<bool>();
      }
      return true;
    }
    case OpKind::kSetTransform: {
      if (!require_ref("node", &op->node)) return false;
      json transform = json::object();
      for (const char* key :
           {"position", "rotation_euler_degrees", "rotation_quat", "scale"}) {
        if (!IsAbsent(json_op, key)) transform[key] = json_op.at(key);
      }
      if (!ParseTransform(transform, &op->transform, failure)) return false;
      if (!op->transform.Any()) {
        return Fail(failure,
                    "nothing to change: give at least one of \"position\", "
                    "\"rotation_euler_degrees\", \"rotation_quat\", \"scale\"");
      }
      return true;
    }
    case OpKind::kSetProperty: {
      std::string field_name;
      if (!require_ref("node", &op->node) ||
          !GetString(json_op, "component", true, &op->type, failure) ||
          !GetString(json_op, "field", true, &field_name, failure)) {
        return false;
      }
      if (!json_op.contains("value")) return Fail(failure, "missing \"value\"");
      const ComponentInfo* info = nullptr;
      const FieldInfo* field = nullptr;
      if (!FindComponentType(op->type, &info, failure) ||
          !FindField(*info, field_name, &field, failure)) {
        return false;
      }
      mtext::Variant parsed;
      std::string error;
      if (!rpc::JsonToPropertyValue(*field, json_op.at("value"), parsed, &error,
                                    project)) {
        return Fail(failure,
                    std::format("component \"{}\": {}", info->name, error));
      }
      op->property = PropValue{*field, std::move(parsed)};
      return true;
    }
    case OpKind::kAddComponent: {
      if (!require_ref("node", &op->node) ||
          !GetString(json_op, "type", true, &op->type, failure)) {
        return false;
      }
      const ComponentInfo* info = nullptr;
      if (!FindComponentType(op->type, &info, failure)) return false;
      ComponentSpec spec;
      spec.type = op->type;
      if (!IsAbsent(json_op, "props") &&
          !ParseProps(*info, json_op.at("props"), project, &spec.props,
                      failure)) {
        return false;
      }
      op->components.push_back(std::move(spec));
      return true;
    }
    case OpKind::kRemoveComponent:
      // The type is checked against the node's own components when applied
      // (a map may carry types the registry does not know, which can still
      // be removed).
      return require_ref("node", &op->node) &&
             GetString(json_op, "type", true, &op->type, failure);
    case OpKind::kPlace: {
      if (!require_ref("node", &op->node)) return false;
      if (!IsAbsent(json_op, "on")) {
        const json& on_val = json_op.at("on");
        if (on_val.is_string() &&
            on_val.get_ref<const std::string&>() == "ground") {
          op->place_on_ground = true;
        } else if (on_val.is_object()) {
          if (!CheckRef(on_val, "on", *aliases, failure)) return false;
          op->place_on_node = on_val;
        } else {
          return Fail(failure,
                      "\"on\" must be \"ground\" or a node reference "
                      "({\"uid\"}, {\"path\"}, or {\"alias\"})");
        }
      }
      if (!IsAbsent(json_op, "offset")) {
        if (!ParseVec3(json_op.at("offset"), "offset", &op->place_offset,
                       failure)) {
          return false;
        }
      }
      if (!IsAbsent(json_op, "face")) {
        const json& face_val = json_op.at("face");
        if (face_val.is_array()) {
          if (!ParseVec3(face_val, "face", &op->face_point, failure)) {
            return false;
          }
          op->has_face_point = true;
        } else if (face_val.is_object()) {
          if (!CheckRef(face_val, "face", *aliases, failure)) return false;
          op->face_node = face_val;
        } else {
          return Fail(failure,
                      "\"face\" must be [x, y, z] or a node reference "
                      "({\"uid\"}, {\"path\"}, or {\"alias\"})");
        }
      }
      if (!IsAbsent(json_op, "align_to_surface")) {
        if (!json_op.at("align_to_surface").is_boolean()) {
          return Fail(failure, "\"align_to_surface\" must be true or false");
        }
        op->align_to_surface = json_op.at("align_to_surface").get<bool>();
      }
      if (!IsAbsent(json_op, "avoid_overlap")) {
        if (!json_op.at("avoid_overlap").is_boolean()) {
          return Fail(failure, "\"avoid_overlap\" must be true or false");
        }
        op->avoid_overlap = json_op.at("avoid_overlap").get<bool>();
      }
      return true;
    }
  }
  return true;
}

// -------------------------------------------------------------- Applying ----

// A transform decomposed, for the reparent math below.
struct Trs {
  glm::vec3 position{0.0f};
  glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
  glm::vec3 scale{1.0f};
};

Trs LocalTrs(const MapNode& node) {
  TransformComponent transform;
  if (const ComponentData* data = node.FindComponent("Transform")) {
    Reflector reader = Reflector::Read(data->properties);
    transform.Reflect(reader);
  }
  return Trs{transform.position, Transform::EulerToQuat(transform.rotation),
             transform.scale};
}

// The same composition the runtime uses (MapScene::UpdateEntityTransform
// Hierarchy): world position = parent position + parent rotation * (parent
// scale * local position), rotations multiply, scales multiply.
Trs WorldTrs(const MapNode& node) {
  const Trs local = LocalTrs(node);
  if (!node.parent) return local;
  const Trs parent = WorldTrs(*node.parent);
  return Trs{
      parent.position + parent.rotation * (parent.scale * local.position),
      parent.rotation * local.rotation, parent.scale * local.scale};
}

ComponentData& EnsureTransform(MapNode& node) {
  if (ComponentData* existing = node.FindComponent("Transform")) {
    return *existing;
  }
  node.components.insert(node.components.begin(),
                         ComponentData{"Transform", {}});
  return node.components.front();
}

// Stores a property, dropping it when it equals the field's default (the map
// format leaves fields at their default out; the inspector does the same).
void StoreProperty(ComponentData& component, const std::string& name,
                   const mtext::Variant& value,
                   const mtext::Variant& default_value) {
  if (value == default_value) {
    component.properties.Remove(name);
  } else {
    component.properties.Set(name, value);
  }
}

void StoreVec3(ComponentData& transform, const char* name, glm::vec3 value,
               glm::vec3 default_value) {
  StoreProperty(transform, name, mtext::Variant(value),
                mtext::Variant(default_value));
}

void ApplyTransform(MapNode& node, const TransformSpec& spec) {
  if (!spec.Any()) return;
  ComponentData& transform = EnsureTransform(node);
  if (spec.position) {
    StoreVec3(transform, "position", *spec.position, glm::vec3(0.0f));
  }
  if (spec.euler_degrees) {
    StoreVec3(transform, "rotation", *spec.euler_degrees, glm::vec3(0.0f));
  }
  if (spec.scale) {
    StoreVec3(transform, "scale", *spec.scale, glm::vec3(1.0f));
  }
}

glm::vec3 Round(glm::vec3 value) {
  for (int i = 0; i < 3; i++) {
    value[i] = std::round(value[i] * kRoundScale) / kRoundScale + 0.0f;
  }
  return value;
}

bool Near(glm::vec3 a, glm::vec3 b) {
  return glm::all(glm::lessThan(glm::abs(a - b), glm::vec3(kSameEpsilon)));
}

std::string ComponentTypes(const MapNode& node) {
  std::string list;
  for (const ComponentData& component : node.components) {
    list += (list.empty() ? "" : ", ") + component.type;
  }
  return list.empty() ? "none" : list;
}

// One batch being applied to the live map.
class Batch {
 public:
  explicit Batch(EditorScene& scene) : scene_(scene), map_(scene.GetMap()) {}

  // Applies one operation and records which node it touched (or deleted), so
  // the reply can return the state the batch produced.
  bool Apply(const Operation& op, Failure* failure) {
    uint64_t target = 0;
    if (op.kind != OpKind::kCreate && op.kind != OpKind::kInstantiatePrefab) {
      Failure ignored;
      if (MapNode* node = Resolve(op.node, &ignored)) target = node->uid;
    }
    if (!ApplyKind(op, failure)) return false;
    if (op.kind == OpKind::kDelete) {
      if (target != 0) deleted_.push_back(target);
    } else if (target != 0) {
      Touch(target);
    }
    return true;
  }

  // The touched nodes that still exist, in first-touched order, as
  // rpc::NodeToJson with components: what an agent would otherwise have to
  // read back with get_node to see clamped values or renamed nodes.
  json TouchedState() const {
    json nodes = json::array();
    for (const uint64_t uid : touched_) {
      if (const MapNode* node = map_.FindByUid(uid)) {
        nodes.push_back(rpc::NodeToJson(scene_, *node, true));
      }
    }
    return nodes;
  }

  json Deleted() const {
    json uids = json::array();
    for (const uint64_t uid : deleted_) {
      if (!map_.FindByUid(uid)) uids.push_back(uid);
    }
    return uids;
  }

 private:
  void Touch(uint64_t uid) {
    if (touched_set_.insert(uid).second) touched_.push_back(uid);
  }

 public:
  bool ApplyKind(const Operation& op, Failure* failure) {
    switch (op.kind) {
      case OpKind::kCreate:
        return Create(op, failure);
      case OpKind::kInstantiatePrefab:
        return Instantiate(op, failure);
      case OpKind::kDelete:
        return Delete(op, failure);
      case OpKind::kReparent:
        return Reparent(op, failure);
      case OpKind::kSetTransform:
        return SetTransform(op, failure);
      case OpKind::kSetProperty:
        return SetProperty(op, failure);
      case OpKind::kAddComponent:
        return AddComponent(op, failure);
      case OpKind::kRemoveComponent:
        return RemoveComponent(op, failure);
      case OpKind::kPlace:
        return Place(op, failure);
    }
    return true;
  }

  // The node a reference names now: an alias of this batch, or what
  // ResolveNode finds in the live map (which includes nodes earlier
  // operations created, by uid or path).
  MapNode* Resolve(const json& ref, Failure* failure) {
    if (ref.is_object() && ref.contains("alias")) {
      const std::string id = ref.at("alias").get<std::string>();
      const auto found = aliases_.find(id);
      MapNode* node =
          found == aliases_.end() ? nullptr : map_.FindByUid(found->second);
      if (!node) {
        Fail(failure, std::format("alias \"{}\" names a node that an earlier "
                                  "operation deleted",
                                  id));
      }
      return node;
    }
    std::string error;
    std::string suggestion;
    MapNode* node = rpc::ResolveNode(scene_, ref, &error, &suggestion);
    if (!node) Fail(failure, error, suggestion);
    return node;
  }

  // The parent of a create/instantiate: the reference, or the root.
  MapNode* ResolveParent(const json& ref, Failure* failure) {
    return ref.is_null() ? map_.GetRoot() : Resolve(ref, failure);
  }

  json TakeCreated() { return std::move(created_); }
  json TakeWarnings() { return std::move(warnings_); }

 private:
  void Warn(std::string message) { warnings_.push_back(std::move(message)); }

  void NoteCreated(const Operation& op, const MapNode& node) {
    json entry{
        {"op", op.index}, {"uid", node.uid}, {"path", rpc::FullNodePath(node)}};
    if (!op.id.empty()) {
      entry["alias"] = op.id;
      aliases_[op.id] = node.uid;
    }
    created_.push_back(std::move(entry));
    Touch(node.uid);
    if (node.name != SanitizeNodeName(op.name)) {
      Warn(
          std::format("operations[{}]: the name \"{}\" was already taken "
                      "under that parent; the node is \"{}\"",
                      op.index, SanitizeNodeName(op.name), node.name));
    } else if (SanitizeNodeName(op.name) != op.name) {
      Warn(
          std::format("operations[{}]: the name \"{}\" was changed to \"{}\" "
                      "(slashes, quotes and backslashes are removed)",
                      op.index, op.name, node.name));
    }
  }

  void WarnIfFromPrefab(const Operation& op, const MapNode& node,
                        const char* what) {
    if (!node.from_prefab) return;
    const MapNode* root = node.GetPrefabInstanceRoot();
    Warn(std::format(
        "operations[{}]: \"{}\" belongs to the prefab instance \"{}\"; {} is "
        "kept in the open map but a saved map stores a prefab instance's "
        "children from the prefab, so this may not survive a save and reload",
        op.index, rpc::FullNodePath(node),
        root ? rpc::FullNodePath(*root) : std::string("?"), what));
  }

  bool Create(const Operation& op, Failure* failure) {
    MapNode* parent = ResolveParent(op.parent, failure);
    if (!parent) return false;
    MapNode* node = map_.AddNode(parent, op.name);
    node->components.push_back(ComponentData{"Transform", {}});
    ApplyTransform(*node, op.transform);
    for (const ComponentSpec& spec : op.components) {
      ComponentData component{spec.type, {}};
      for (const PropValue& prop : spec.props) {
        StoreProperty(component, prop.field.name, prop.value,
                      prop.field.default_value);
      }
      node->components.push_back(std::move(component));
    }
    NoteCreated(op, *node);
    return true;
  }

  bool Instantiate(const Operation& op, Failure* failure) {
    MapNode* parent = ResolveParent(op.parent, failure);
    if (!parent) return false;
    MapNode* node =
        map_.AddPrefabInstance(parent, op.name, op.prefab, *op.prefab_map);
    ApplyTransform(*node, op.transform);
    NoteCreated(op, *node);
    return true;
  }

  bool Delete(const Operation& op, Failure* failure) {
    MapNode* node = Resolve(op.node, failure);
    if (!node) return false;
    if (node->IsRoot()) {
      return Fail(failure, "the root node cannot be deleted");
    }
    WarnIfFromPrefab(op, *node, "the deletion");
    map_.RemoveNode(node);
    return true;
  }

  bool Reparent(const Operation& op, Failure* failure) {
    MapNode* node = Resolve(op.node, failure);
    if (!node) return false;
    MapNode* new_parent = Resolve(op.new_parent, failure);
    if (!new_parent) return false;
    if (node->IsRoot()) return Fail(failure, "the root node cannot be moved");
    if (node == new_parent || node->IsAncestorOf(new_parent)) {
      return Fail(failure,
                  std::format("cannot move \"{}\" under \"{}\": a node cannot "
                              "become its own descendant",
                              rpc::FullNodePath(*node),
                              rpc::FullNodePath(*new_parent)));
    }
    if (node->parent == new_parent) {
      Warn(std::format(
          "operations[{}]: \"{}\" is already a child of \"{}\"; "
          "nothing changed",
          op.index, rpc::FullNodePath(*node), rpc::FullNodePath(*new_parent)));
      return true;
    }
    WarnIfFromPrefab(op, *node, "the move");
    const Trs world = WorldTrs(*node);
    const std::string old_name = node->name;
    if (!map_.ReparentNode(node, new_parent)) {
      return Fail(failure, "the node could not be moved");
    }
    if (node->name != old_name) {
      Warn(std::format(
          "operations[{}]: \"{}\" already had a child named "
          "\"{}\"; the moved node is now \"{}\"",
          op.index, rpc::FullNodePath(*new_parent), old_name, node->name));
    }
    if (op.keep_world_transform) KeepWorldTransform(*node, world);
    return true;
  }

  // Rewrites the node's local transform so its world transform is `world`
  // under the new parent (the inverse of the runtime's composition, like
  // MapScene::OnWorldTransformChanged).
  void KeepWorldTransform(MapNode& node, const Trs& world) {
    const Trs parent = WorldTrs(*node.parent);
    const glm::vec3 safe(
        std::abs(parent.scale.x) < 1e-6f ? 1.0f : parent.scale.x,
        std::abs(parent.scale.y) < 1e-6f ? 1.0f : parent.scale.y,
        std::abs(parent.scale.z) < 1e-6f ? 1.0f : parent.scale.z);
    const glm::quat inverse = glm::inverse(parent.rotation);
    const glm::vec3 position =
        Round((inverse * (world.position - parent.position)) / safe);
    const glm::quat rotation = inverse * world.rotation;
    const glm::vec3 scale = Round(world.scale / safe);

    const Trs old_local = LocalTrs(node);
    TransformSpec spec;
    if (!Near(position, old_local.position)) spec.position = position;
    if (!Near(scale, old_local.scale)) spec.scale = scale;
    // q and -q are the same rotation.
    if (std::abs(glm::dot(rotation, old_local.rotation)) < 1.0f - 1.0e-6f) {
      spec.euler_degrees = Round(Transform::QuatToEuler(rotation));
    }
    ApplyTransform(node, spec);
  }

  bool SetTransform(const Operation& op, Failure* failure) {
    MapNode* node = Resolve(op.node, failure);
    if (!node) return false;
    ApplyTransform(*node, op.transform);
    return true;
  }

  // The node's component of `type`, or a failure listing what it has.
  ComponentData* FindOnNode(MapNode& node, const std::string& type,
                            Failure* failure) {
    if (ComponentData* component = node.FindComponent(type)) return component;
    std::vector<std::string> types;
    for (const ComponentData& component : node.components) {
      types.push_back(component.type);
    }
    const std::string best = Closest(type, types);
    Fail(failure,
         std::format("node \"{}\" has no \"{}\" component{} (it has: {})",
                     rpc::FullNodePath(node), type, DidYouMean(best),
                     ComponentTypes(node)),
         best);
    return nullptr;
  }

  bool SetProperty(const Operation& op, Failure* failure) {
    MapNode* node = Resolve(op.node, failure);
    if (!node) return false;
    ComponentData* component = FindOnNode(*node, op.type, failure);
    if (!component) {
      failure->message += "; add it first with an add_component operation";
      return false;
    }
    StoreProperty(*component, op.property.field.name, op.property.value,
                  op.property.field.default_value);
    return true;
  }

  bool AddComponent(const Operation& op, Failure* failure) {
    MapNode* node = Resolve(op.node, failure);
    if (!node) return false;
    if (node->FindComponent(op.type)) {
      return Fail(failure,
                  std::format("node \"{}\" already has a \"{}\" component; "
                              "change it with set_property",
                              rpc::FullNodePath(*node), op.type));
    }
    const ComponentSpec& spec = op.components.front();
    ComponentData component{spec.type, {}};
    for (const PropValue& prop : spec.props) {
      StoreProperty(component, prop.field.name, prop.value,
                    prop.field.default_value);
    }
    node->components.push_back(std::move(component));
    return true;
  }

  bool RemoveComponent(const Operation& op, Failure* failure) {
    MapNode* node = Resolve(op.node, failure);
    if (!node) return false;
    ComponentData* component = FindOnNode(*node, op.type, failure);
    if (!component) return false;
    const ComponentInfo* info = TypeRegistry::Instance().FindComponent(op.type);
    if (op.type == "Transform" || (info && !info->removable)) {
      return Fail(failure, std::format("the \"{}\" component cannot be removed",
                                       op.type));
    }
    node->components.erase(node->components.begin() +
                           (component - node->components.data()));
    return true;
  }

  static bool IsDescendantOrSelf(const MapNode* candidate,
                                 const MapNode* ancestor) {
    for (const MapNode* cur = candidate; cur; cur = cur->parent) {
      if (cur == ancestor) return true;
    }
    return false;
  }

  static glm::quat QuatFromTo(glm::vec3 from, glm::vec3 to) {
    from = glm::normalize(from);
    to = glm::normalize(to);
    const float cos_theta = glm::clamp(glm::dot(from, to), -1.0f, 1.0f);
    if (cos_theta > 1.0f - 1e-6f) return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
    if (cos_theta < -1.0f + 1e-6f) {
      glm::vec3 axis = glm::cross(glm::vec3(1.0f, 0.0f, 0.0f), from);
      if (glm::dot(axis, axis) < 1e-6f) {
        axis = glm::cross(glm::vec3(0.0f, 0.0f, 1.0f), from);
      }
      return glm::angleAxis(glm::pi<float>(), glm::normalize(axis));
    }
    const glm::vec3 axis = glm::cross(from, to);
    const float s = std::sqrt((1.0f + cos_theta) * 2.0f);
    return glm::normalize(
        glm::quat(s * 0.5f, axis.x / s, axis.y / s, axis.z / s));
  }

  static glm::quat LookRotationNegZ(glm::vec3 forward, glm::vec3 up) {
    up = glm::normalize(up);
    glm::vec3 f = forward - up * glm::dot(forward, up);
    if (glm::dot(f, f) < 1e-8f) {
      return QuatFromTo(glm::vec3(0.0f, 1.0f, 0.0f), up);
    }
    f = glm::normalize(f);
    // Mercury cameras/nodes look down -Z, so local +Z is -f.
    const glm::vec3 z_axis = -f;
    const glm::vec3 x_axis = glm::normalize(glm::cross(up, z_axis));
    const glm::vec3 y_axis = glm::cross(z_axis, x_axis);
    glm::mat3 basis(x_axis, y_axis, z_axis);
    return glm::normalize(glm::quat_cast(basis));
  }

  // Computes oriented and world AABB bounds for a node directly from the live
  // Map tree (so nodes created or moved earlier in this same batch are seen).
  bool ComputeLiveBounds(const MapNode& node,
                         EditorScene::NodeWorldBounds& out) const {
    const Trs world = WorldTrs(node);
    const glm::vec3 abs_scale =
        glm::max(glm::abs(world.scale), glm::vec3(1e-4f));
    glm::vec3 local_min(0.0f);
    glm::vec3 local_max(0.0f);
    bool with_scale = false;
    bool found = false;

    if (const ComponentData* box = node.FindComponent("BoxCollider")) {
      BoxCollider c;
      Reflector r = Reflector::Read(box->properties);
      c.Reflect(r);
      const glm::vec3 half = glm::abs(c.size * abs_scale) * 0.5f;
      local_min = -half;
      local_max = half;
      found = true;
    } else if (const ComponentData* sph =
                   node.FindComponent("SphereCollider")) {
      SphereCollider c;
      Reflector r = Reflector::Read(sph->properties);
      c.Reflect(r);
      const float rad =
          c.radius * std::max({abs_scale.x, abs_scale.y, abs_scale.z});
      local_min = glm::vec3(-rad);
      local_max = glm::vec3(rad);
      found = true;
    } else if (const ComponentData* cap =
                   node.FindComponent("CapsuleCollider")) {
      CapsuleCollider c;
      Reflector r = Reflector::Read(cap->properties);
      c.Reflect(r);
      const float rad = c.radius * std::max(abs_scale.x, abs_scale.z);
      const float half_y = std::max(c.height * abs_scale.y * 0.5f, rad);
      local_min = glm::vec3(-rad, -half_y, -rad);
      local_max = glm::vec3(rad, half_y, rad);
      found = true;
    } else if (const ComponentData* cyl =
                   node.FindComponent("CylinderCollider")) {
      CylinderCollider c;
      Reflector r = Reflector::Read(cyl->properties);
      c.Reflect(r);
      const float rad = c.radius * std::max(abs_scale.x, abs_scale.z);
      const float half_y = c.height * abs_scale.y * 0.5f;
      local_min = glm::vec3(-rad, -half_y, -rad);
      local_max = glm::vec3(rad, half_y, rad);
      found = true;
    } else if (node.FindComponent("MeshRenderer") ||
               node.FindComponent("SpriteRenderer")) {
      EditorScene::NodeWorldBounds existing;
      if (scene_.GetNodeWorldBounds(node, existing)) {
        local_min = existing.local_min;
        local_max = existing.local_max;
        with_scale = true;
        found = true;
      } else {
        local_min = glm::vec3(-0.5f);
        local_max = glm::vec3(0.5f);
        with_scale = true;
        found = true;
      }
    } else {
      EditorScene::NodeWorldBounds existing;
      if (scene_.GetNodeWorldBounds(node, existing)) {
        local_min = existing.local_min;
        local_max = existing.local_max;
        with_scale = true;
        found = true;
      }
    }
    if (!found) return false;

    glm::mat4 model = glm::translate(glm::mat4(1.0f), world.position) *
                      glm::mat4_cast(world.rotation);
    if (with_scale) {
      glm::vec3 safe_scale = world.scale;
      for (int i = 0; i < 3; i++) {
        if (std::abs(safe_scale[i]) < 1e-4f) {
          safe_scale[i] = safe_scale[i] < 0.0f ? -1e-4f : 1e-4f;
        }
      }
      model = glm::scale(model, safe_scale);
    }

    out.model = model;
    out.local_min = local_min;
    out.local_max = local_max;
    out.world_min = glm::vec3(std::numeric_limits<float>::max());
    out.world_max = glm::vec3(std::numeric_limits<float>::lowest());
    for (int i = 0; i < 8; i++) {
      const glm::vec3 corner(i & 1 ? local_max.x : local_min.x,
                             i & 2 ? local_max.y : local_min.y,
                             i & 4 ? local_max.z : local_min.z);
      const glm::vec3 wp(model * glm::vec4(corner, 1.0f));
      out.world_min = glm::min(out.world_min, wp);
      out.world_max = glm::max(out.world_max, wp);
    }
    return true;
  }

  struct SurfaceHit {
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    const MapNode* hit_node = nullptr;
    float distance = std::numeric_limits<float>::max();
  };

  std::optional<SurfaceHit> RaycastDownExcluding(glm::vec3 origin,
                                                 const MapNode* exclude_root) {
    const glm::vec3 direction(0.0f, -1.0f, 0.0f);
    std::optional<SurfaceHit> best;
    map_.Visit([&](MapNode& other) {
      if (other.IsRoot() || IsDescendantOrSelf(&other, exclude_root)) return;
      EditorScene::NodeWorldBounds bounds;
      if (!ComputeLiveBounds(other, bounds)) return;
      glm::vec3 min = bounds.local_min;
      glm::vec3 max = bounds.local_max;
      for (int i = 0; i < 3; i++) {
        if (max[i] - min[i] < 1e-4f) {
          min[i] -= 1e-3f;
          max[i] += 1e-3f;
        }
      }
      const glm::mat4 inv = glm::inverse(bounds.model);
      const glm::vec3 local_origin(inv * glm::vec4(origin, 1.0f));
      const glm::vec3 local_dir(inv * glm::vec4(direction, 0.0f));
      const auto hit = rpc::RayBox(local_origin, local_dir, min, max);
      if (!hit || hit->t < 0.0f) return;
      if (best && hit->t >= best->distance) return;
      const glm::mat3 normal_mat =
          glm::transpose(glm::inverse(glm::mat3(bounds.model)));
      glm::vec3 world_normal = normal_mat * hit->normal;
      if (glm::length(world_normal) > 1e-6f) {
        world_normal = glm::normalize(world_normal);
      } else {
        world_normal = glm::vec3(0.0f, 1.0f, 0.0f);
      }
      SurfaceHit s;
      s.point = origin + direction * hit->t;
      s.normal = world_normal;
      s.hit_node = &other;
      s.distance = hit->t;
      best = s;
    });
    return best;
  }

  bool Place(const Operation& op, Failure* failure) {
    MapNode* target = Resolve(op.node, failure);
    if (!target) return false;
    if (target->IsRoot()) {
      return Fail(failure, "cannot place the map root node");
    }

    const Trs start_world = WorldTrs(*target);
    glm::vec3 world_pos = start_world.position;
    glm::quat world_rot = start_world.rotation;
    glm::vec3 surface_normal(0.0f, 1.0f, 0.0f);

    EditorScene::NodeWorldBounds target_bounds;
    const bool has_target_bounds = ComputeLiveBounds(*target, target_bounds);
    const float bottom_offset =
        has_target_bounds
            ? std::max(0.0f, world_pos.y - target_bounds.world_min.y)
            : 0.0f;
    const glm::vec3 target_half =
        has_target_bounds
            ? glm::max(
                  (target_bounds.world_max - target_bounds.world_min) * 0.5f,
                  glm::vec3(0.05f))
            : glm::vec3(0.5f);
    const glm::vec3 bounds_center_offset =
        has_target_bounds
            ? ((target_bounds.world_min + target_bounds.world_max) * 0.5f -
               world_pos)
            : glm::vec3(0.0f);

    const MapNode* support_node = nullptr;
    if (op.place_on_ground) {
      const float local_top = has_target_bounds
                                  ? target_bounds.world_max.y + 0.05f
                                  : world_pos.y + 0.05f;
      auto hit = RaycastDownExcluding(
          glm::vec3(world_pos.x, local_top, world_pos.z), target);
      if (!hit) {
        hit = RaycastDownExcluding(
            glm::vec3(world_pos.x, std::max(local_top, 1000.0f), world_pos.z),
            target);
      }
      if (!hit) {
        return Fail(failure,
                    std::format("place on \"ground\": no surface found below "
                                "node \"{}\"",
                                rpc::FullNodePath(*target)));
      }
      surface_normal = hit->normal;
      support_node = hit->hit_node;
      world_pos = hit->point +
                  (op.align_to_surface ? surface_normal : glm::vec3(0, 1, 0)) *
                      bottom_offset;
    } else if (!op.place_on_node.is_null()) {
      MapNode* support = Resolve(op.place_on_node, failure);
      if (!support) return false;
      if (IsDescendantOrSelf(support, target)) {
        return Fail(failure, "cannot place a node on itself or its descendant");
      }
      support_node = support;
      EditorScene::NodeWorldBounds support_bounds;
      if (ComputeLiveBounds(*support, support_bounds)) {
        world_pos = glm::vec3(
            (support_bounds.world_min.x + support_bounds.world_max.x) * 0.5f,
            support_bounds.world_max.y + bottom_offset,
            (support_bounds.world_min.z + support_bounds.world_max.z) * 0.5f);
      } else {
        world_pos =
            WorldTrs(*support).position + glm::vec3(0.0f, bottom_offset, 0.0f);
      }
    }

    world_pos += op.place_offset;

    bool update_rotation = false;
    if (op.align_to_surface) {
      world_rot = QuatFromTo(glm::vec3(0.0f, 1.0f, 0.0f), surface_normal);
      update_rotation = true;
    }
    if (op.has_face_point || !op.face_node.is_null()) {
      glm::vec3 look_target = op.face_point;
      if (!op.face_node.is_null()) {
        MapNode* face = Resolve(op.face_node, failure);
        if (!face) return false;
        look_target = WorldTrs(*face).position;
      }
      const glm::vec3 up =
          op.align_to_surface ? surface_normal : glm::vec3(0.0f, 1.0f, 0.0f);
      world_rot = LookRotationNegZ(look_target - world_pos, up);
      update_rotation = true;
    }

    if (op.avoid_overlap) {
      struct Obstacle {
        glm::vec3 min;
        glm::vec3 max;
      };
      std::vector<Obstacle> obstacles;
      map_.Visit([&](MapNode& other) {
        if (other.IsRoot() || &other == support_node ||
            IsDescendantOrSelf(&other, target) ||
            IsDescendantOrSelf(target, &other)) {
          return;
        }
        EditorScene::NodeWorldBounds ob;
        if (!ComputeLiveBounds(other, ob)) return;
        obstacles.push_back({ob.world_min, ob.world_max});
      });

      auto overlaps_any = [&](glm::vec3 pos) -> const Obstacle* {
        const glm::vec3 c = pos + bounds_center_offset;
        const glm::vec3 mn = c - target_half;
        const glm::vec3 mx = c + target_half;
        constexpr float kEps = 1e-3f;
        for (const Obstacle& ob : obstacles) {
          // Ignore resting contact on a surface beneath the node.
          if (ob.max.y <= mn.y + kEps) continue;
          if (mn.x < ob.max.x - kEps && mx.x > ob.min.x + kEps &&
              mn.y < ob.max.y - kEps && mx.y > ob.min.y + kEps &&
              mn.z < ob.max.z - kEps && mx.z > ob.min.z + kEps) {
            return &ob;
          }
        }
        return nullptr;
      };

      if (overlaps_any(world_pos) != nullptr) {
        const float step =
            std::max({target_half.x * 2.0f, target_half.z * 2.0f, 0.5f}) +
            0.05f;
        constexpr float kDirs[8][2] = {
            {1, 0}, {-1, 0}, {0, 1},  {0, -1},
            {1, 1}, {-1, 1}, {1, -1}, {-1, -1},
        };
        bool resolved = false;
        for (int ring = 1; ring <= 8 && !resolved; ring++) {
          for (const auto& d : kDirs) {
            const glm::vec2 dir = glm::normalize(glm::vec2(d[0], d[1]));
            glm::vec3 cand = world_pos + glm::vec3(dir.x * step * ring, 0.0f,
                                                   dir.y * step * ring);
            if (op.place_on_ground) {
              if (auto hit = RaycastDownExcluding(
                      glm::vec3(cand.x, std::max(cand.y + 10.0f, 1000.0f),
                                cand.z),
                      target)) {
                cand.y = hit->point.y + bottom_offset + op.place_offset.y;
              }
            }
            if (overlaps_any(cand) == nullptr) {
              world_pos = cand;
              resolved = true;
              break;
            }
          }
        }
      }
    }

    const Trs parent_world = target->parent ? WorldTrs(*target->parent) : Trs{};
    glm::vec3 safe_parent_scale = parent_world.scale;
    for (int i = 0; i < 3; i++) {
      if (std::abs(safe_parent_scale[i]) < 1e-6f) safe_parent_scale[i] = 1.0f;
    }
    const glm::quat inv_parent_rot = glm::inverse(parent_world.rotation);
    const glm::vec3 local_pos =
        Round((inv_parent_rot * (world_pos - parent_world.position)) /
              safe_parent_scale);

    ComponentData& transform = EnsureTransform(*target);
    StoreVec3(transform, "position", local_pos, glm::vec3(0.0f));
    if (update_rotation) {
      const glm::quat local_rot = glm::normalize(inv_parent_rot * world_rot);
      StoreVec3(transform, "rotation", Round(Transform::QuatToEuler(local_rot)),
                glm::vec3(0.0f));
    }
    return true;
  }

  EditorScene& scene_;
  Map& map_;
  std::map<std::string, uint64_t> aliases_;
  json created_ = json::array();
  json warnings_ = json::array();
  std::vector<uint64_t> touched_;
  std::set<uint64_t> touched_set_;
  std::vector<uint64_t> deleted_;
};

ToolResult OperationError(const Operation* op, size_t index,
                          const Failure& failure) {
  const std::string where =
      op ? std::format("operations[{}] ({})", index, op->kind_name)
         : std::format("operations[{}]", index);
  ToolResult result = ErrorResult(std::format("{}: {}", where, failure.message),
                                  failure.suggestion);
  result.result["operation"] = index;
  result.result["applied"] = 0;
  return result;
}

ToolResult ApplySceneOperations(EditorScene& scene, const json& args) {
  if (!args.is_object()) return ErrorResult("arguments must be an object");
  scene.RefreshScriptSchemaIfChanged();
  Failure top;
  if (!CheckKeys(args, {"operations", "select", "dry_run", "return_state"},
                 "the arguments", &top)) {
    return ErrorResult(top.message, top.suggestion);
  }
  if (!scene.GetProject()) return ErrorResult("no project is open");
  if (!args.contains("operations") || !args.at("operations").is_array()) {
    return ErrorResult("\"operations\" must be an array of operations");
  }
  const json& list = args.at("operations");
  if (list.empty())
    return ErrorResult("\"operations\" is empty: nothing to do");
  if (list.size() > kMaxOperations) {
    return ErrorResult(
        std::format("too many operations ({}); send at most {} "
                    "per batch",
                    list.size(), kMaxOperations));
  }
  bool dry_run = false;
  if (!IsAbsent(args, "dry_run")) {
    if (!args.at("dry_run").is_boolean()) {
      return ErrorResult("\"dry_run\" must be true or false");
    }
    dry_run = args.at("dry_run").get<bool>();
  }
  bool return_state = true;
  if (!IsAbsent(args, "return_state")) {
    if (!args.at("return_state").is_boolean()) {
      return ErrorResult("\"return_state\" must be true or false");
    }
    return_state = args.at("return_state").get<bool>();
  }

  // 1. Check every operation, collecting ALL errors, without touching the map.
  //    The live map is read as it is before the batch: a uid/path that an
  //    earlier operation would delete or reparent is reported as missing.
  std::vector<Operation> operations(list.size());
  std::vector<bool> validated(list.size(), false);
  std::set<std::string> aliases;
  std::map<std::string, size_t> alias_owner;
  json errors = json::array();
  std::optional<ToolResult> first_error;
  for (size_t i = 0; i < list.size(); i++) {
    Failure failure;
    bool ok = ParseOperation(scene, list[i], i, &aliases, &alias_owner,
                             &operations[i], &failure);
    if (ok && dry_run) {
      // Only a dry run needs the pre-batch answer: a real apply resolves each
      // reference in pass 2, after earlier operations changed the map.
      ok = CheckRefExists(scene, operations[i].node, "node", &failure) &&
           CheckRefExists(scene, operations[i].parent, "parent", &failure) &&
           CheckRefExists(scene, operations[i].new_parent, "new_parent",
                          &failure) &&
           CheckRefExists(scene, operations[i].place_on_node, "on", &failure) &&
           CheckRefExists(scene, operations[i].face_node, "face", &failure);
    }
    if (!ok) {
      // A failed operation may still have declared a usable id. Keep its alias
      // so references in later operations do not cascade into "not defined".
      const json& op_json = list[i];
      if (op_json.is_object() && op_json.contains("op") &&
          op_json.at("op").is_string()) {
        const std::string kind = op_json.at("op").get<std::string>();
        if (kind == "create" || kind == "instantiate_prefab") {
          std::string id;
          Failure ignored;
          DefineAlias(op_json, i, &id, &aliases, &alias_owner, &ignored);
        }
      }
      ToolResult result = OperationError(
          !operations[i].kind_name.empty() ? &operations[i] : nullptr, i,
          failure);
      json entry = result.result;
      entry["op"] = i;
      entry["index"] = i;
      errors.push_back(std::move(entry));
      if (!first_error) first_error = std::move(result);
      continue;
    }
    validated[i] = true;
  }
  json select;
  Failure select_failure;
  bool select_invalid = false;
  if (!IsAbsent(args, "select")) {
    if (!CheckRef(args.at("select"), "select", aliases, &select_failure)) {
      select_invalid = true;
    } else if (dry_run && !CheckRefExists(scene, args.at("select"), "select",
                                          &select_failure)) {
      select_invalid = true;
    } else {
      select = args.at("select");
    }
  }
  if (select_invalid) {
    ToolResult result = ErrorResult("select: " + select_failure.message,
                                    select_failure.suggestion);
    json entry = result.result;
    entry["op"] = -1;
    entry["index"] = -1;
    errors.push_back(std::move(entry));
  }

  // A dry run ends here: no edit, no map change, no undo history, no selection.
  if (dry_run) {
    json created = json::array();
    for (size_t i = 0; i < operations.size(); i++) {
      if (!validated[i]) continue;
      const Operation& op = operations[i];
      if (op.kind != OpKind::kCreate && op.kind != OpKind::kInstantiatePrefab) {
        continue;
      }
      json entry{{"op", i}, {"uid", "<pending>"}, {"path", "<pending>"}};
      if (!op.id.empty()) entry["alias"] = op.id;
      created.push_back(std::move(entry));
    }
    json result{{"dry_run", true},
                {"valid", errors.empty()},
                {"applied", 0},
                {"would_apply", operations.size()},
                {"created", std::move(created)},
                {"warnings", json::array()},
                {"errors", std::move(errors)}};
    return ToolResult{true, std::move(result), {}};
  }

  if (first_error || select_invalid) {
    ToolResult result = first_error
                            ? std::move(*first_error)
                            : ErrorResult("select: " + select_failure.message,
                                          select_failure.suggestion);
    result.result["errors"] = std::move(errors);
    return result;
  }

  // 2. Apply, as one edit. The copy restores the map if the live state makes
  // an operation fail; the editor's history is untouched until the end.
  scene.CommitEdit();  // close any edit still open: the batch is its own step
  scene.BeginEdit();
  const Map snapshot = scene.GetMap();
  Batch batch(scene);
  MapNode* selected = nullptr;
  std::optional<ToolResult> failed;
  try {
    for (const Operation& op : operations) {
      Failure failure;
      if (!batch.Apply(op, &failure)) {
        failed = OperationError(&op, op.index, failure);
        break;
      }
    }
    if (!failed && !select.is_null()) {
      Failure failure;
      selected = batch.Resolve(select, &failure);
      if (!selected) {
        failed = ErrorResult("select: " + failure.message, failure.suggestion);
        failed->result["applied"] = 0;
      }
    }
  } catch (const std::exception& error) {
    failed = ErrorResult(std::string("internal error while applying: ") +
                         error.what());
    failed->result["applied"] = 0;
  }
  if (failed) {
    scene.GetMap() = snapshot;
    scene.CommitEdit();
    return std::move(*failed);
  }

  // 3. One undo step for the whole batch.
  const uint64_t selected_uid = selected ? selected->uid : 0;
  scene.MarkChanged(/*rebuild_scene=*/true);
  scene.CommitEdit();
  scene.NotifyHierarchyChanged();  // the hierarchy panel rebuilds on this
  if (selected_uid != 0) {
    scene.Select(scene.GetMap().FindByUid(selected_uid));
  } else if (scene.GetSelectedUid() != 0 && !scene.GetSelectedNode()) {
    scene.Select(nullptr);  // the selected node was deleted
  }

  json result{{"applied", operations.size()},
              {"created", batch.TakeCreated()},
              {"warnings", batch.TakeWarnings()}};
  if (return_state) {
    result["nodes"] = batch.TouchedState();
    result["deleted"] = batch.Deleted();
  }
  if (selected_uid != 0) result["selected"] = scene.GetSelectedUid();
  return ToolResult{true, std::move(result), {}};
}

// ------------------------------------------------------------ The others ----

ToolResult SelectNode(EditorScene& scene, const json& args) {
  if (!args.is_object() || !args.contains("node")) {
    return ErrorResult(
        "missing \"node\": {\"uid\": n} or {\"path\": "
        "\"Root/Child\"}");
  }
  Failure unknown;
  if (!CheckKeys(args, {"node"}, "the arguments", &unknown)) {
    return ErrorResult(unknown.message, unknown.suggestion);
  }
  std::string error;
  std::string suggestion;
  MapNode* node = rpc::ResolveNode(scene, args.at("node"), &error, &suggestion);
  if (!node) return ErrorResult(error, suggestion);
  scene.Select(node);
  return ToolResult{
      true, json{{"selected", rpc::NodeToJson(scene, *node, false)}}, {}};
}

ToolResult SaveMap(EditorScene& scene, const json&) {
  if (!scene.GetProject()) return ErrorResult("no project is open");
  if (scene.GetMapPath().empty()) {
    return ErrorResult(
        "the open map has no file yet; it cannot be saved "
        "from here");
  }
  if (!scene.SaveMap()) {
    return ErrorResult("could not save " + scene.GetMapPath() +
                       " (see the editor console)");
  }
  // Read the file back: a save that reported success but left the map dirty
  // or wrote something other than the open map must fail loudly, not let an
  // agent believe its edits are on disk.
  if (scene.IsDirty()) {
    return ErrorResult("saved " + scene.GetMapPath() +
                       " but the map is still marked unsaved; save again from "
                       "the editor and check the console");
  }
  const std::filesystem::path file =
      scene.GetProject()->Resolve(scene.GetMapPath());
  const std::optional<std::string> on_disk = os::ReadText(file);
  auto type_of = [&scene](const std::string& path) {
    return scene.Assets().TypeOf(path);
  };
  if (!on_disk || *on_disk != scene.GetMap().SaveToString(type_of)) {
    return ErrorResult("saved " + scene.GetMapPath() +
                       " but the file on disk does not match the open map; "
                       "another program may have changed it");
  }
  return ToolResult{true,
                    json{{"path", scene.GetMapPath()},
                         {"verified", true},
                         {"bytes", on_disk->size()}},
                    {}};
}

json HistoryState(const EditorScene& scene) {
  return json{{"can_undo", scene.CanUndo()}, {"can_redo", scene.CanRedo()}};
}

ToolResult UndoTool(EditorScene& scene, const json&) {
  const bool can = scene.CanUndo();
  if (can) scene.Undo();
  json result = HistoryState(scene);
  result["undone"] = can;
  return ToolResult{true, std::move(result), {}};
}

ToolResult RedoTool(EditorScene& scene, const json&) {
  const bool can = scene.CanRedo();
  if (can) scene.Redo();
  json result = HistoryState(scene);
  result["redone"] = can;
  return ToolResult{true, std::move(result), {}};
}

}  // namespace

MERCURY_RPC_TOOL("apply_scene_operations", kWrite, &ApplySceneOperations);
MERCURY_RPC_TOOL("select_node", kRead, &SelectNode);
MERCURY_RPC_TOOL("save_map", kWrite, &SaveMap);
MERCURY_RPC_TOOL("undo", kWrite, &UndoTool);
MERCURY_RPC_TOOL("redo", kWrite, &RedoTool);

}  // namespace Mercury
