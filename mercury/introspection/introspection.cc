// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// The introspection API's implementation. One translation unit on purpose:
// nlohmann/json stays inside it (like toml++, a private dependency), so the
// public header surface is unchanged. Reuses the existing loaders —
// Map, AssetDatabase, AnimatorController, InputActions, Project, Model —
// instead of re-parsing anything they already understand.

#include "introspection/introspection.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <utility>

#include <miniaudio/miniaudio.h>
#include <nlohmann/json.hpp>

#include "animation/animator_controller.h"
#include "input/input_actions.h"
#include "introspection/variant_json.h"
#include "os/filesystem.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/prefab_cache.h"
#include "properties/model.h"
#include "scripting/reflection.h"
#include "scripting/type_registry.h"
#include "serialization/mtext.h"

namespace Mercury::introspection {

namespace {

namespace fs = std::filesystem;

// ------------------------------------------------------------- JSON helpers --

nlohmann::json FieldsJson(const std::vector<FieldInfo>& fields) {
  nlohmann::json out = nlohmann::json::array();
  for (const FieldInfo& field : fields) {
    nlohmann::json entry;
    entry["name"] = field.name;
    entry["type"] = FieldTypeName(field.type);
    entry["default"] = VariantToJson(field.default_value);
    entry["enum_values"] = field.enum_values;
    entry["asset_type"] = field.asset_type;
    entry["tooltip"] = field.tooltip;
    entry["element"] =
        field.type == FieldType::kList ? FieldTypeName(field.element_type) : "";
    entry["runtime_writable"] = field.runtime_writable;
    // Clearer name for the same flag: it says whether the generic field API
    // (the runtime snapshot API) may write the field, not whether the
    // component has a setter at all.
    entry["script_field_writable"] = field.runtime_writable;
    out.push_back(std::move(entry));
  }
  return out;
}

// Runtime APIs that are not reflected fields. Native components keep their
// methods in C++, so the schema carries a hand-maintained table.
nlohmann::json NativeMethodsJson(std::string_view component) {
  struct Method {
    const char* name;
    const char* signature;
    const char* doc;
    const char* languages;
  };
  static const std::map<std::string_view, std::vector<Method>> kMethods = {
      {"CharacterController",
       {{"Move", "uint Move(Vector3 motion)",
         "Moves with collision; returns CharacterCollisionFlags bits", "cpp"},
        {"IsGrounded", "bool IsGrounded()",
         "True when the last Move ended on walkable ground", "cpp"},
        {"GetVelocity", "Vector3 GetVelocity()", "Velocity of the last Move",
         "cpp"},
        {"SetHeight", "void SetHeight(float height)",
         "Changes the capsule height and rebuilds the shape", "cpp"},
        {"SetCenter", "void SetCenter(Vector3 center)",
         "Changes the capsule center", "cpp"},
        {"SetRadius", "void SetRadius(float radius)",
         "Changes the capsule radius", "cpp"},
        {"SetCollideWithCharacters", "void SetCollideWithCharacters(bool)",
         "Turns character-character blocking on/off at run time", "cpp"}}},
      {"Animator",
       {{"SetFloat", "void SetFloat(string name, float value)",
         "Sets a float parameter", "cpp"},
        {"SetInteger", "void SetInteger(string name, int value)",
         "Sets an int parameter", "cpp"},
        {"SetBool", "void SetBool(string name, bool value)",
         "Sets a bool parameter", "cpp"},
        {"SetTrigger", "void SetTrigger(string name)",
         "Sets a trigger parameter (consumed by the next transition)", "cpp"},
        {"ResetTrigger", "void ResetTrigger(string name)",
         "Clears a trigger parameter", "cpp"},
        {"GetFloat", "float GetFloat(string name)", "Reads a float parameter",
         "cpp"},
        {"GetBool", "bool GetBool(string name)", "Reads a bool parameter",
         "cpp"},
        {"GetInteger", "int GetInteger(string name)", "Reads an int parameter",
         "cpp"},
        {"Play",
         "void Play(string state, int layer = -1, float "
         "normalizedTime = 0)",
         "Jumps a layer to a state", "cpp"},
        {"GetCurrentState", "string GetCurrentState(int layer = 0)",
         "The current state's name", "cpp"}}},
      {"MeshRenderer",
       {{"SetModel", "void SetModel(string res_path)",
         "Swaps the model through the model cache at run time", "cpp"}}},
      {"UIDocument",
       {{"rootVisualElement", "VisualElement* rootVisualElement()",
         "Root of the runtime UI tree (null in the editor or on load "
         "failure); use Q<Label>(name)->SetText from C++",
         "cpp"}}},
  };
  nlohmann::json out = nlohmann::json::array();
  const auto it = kMethods.find(component);
  if (it == kMethods.end()) return out;
  for (const Method& method : it->second) {
    out.push_back({{"name", method.name},
                   {"signature", method.signature},
                   {"doc", method.doc},
                   {"languages", nlohmann::json::array({method.languages})}});
  }
  return out;
}

nlohmann::json MethodsJson(const ComponentInfo& component) {
  nlohmann::json out = NativeMethodsJson(component.name);
  for (const MethodDesc& method : component.methods) {
    const std::string signature =
        method.arg.empty() ? "void " + method.name + "()"
                           : "void " + method.name + "(" + method.arg + ")";
    out.push_back({{"name", method.name},
                   {"signature", signature},
                   {"doc", "Callable from an Event field saved in the map"},
                   {"languages", nlohmann::json::array({"cpp"})}});
  }
  return out;
}

// --------------------------------------------------------------- Suggesting --

std::string ToLower(std::string_view text) {
  std::string out(text);
  for (char& c : out)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// Restricted Damerau-Levenshtein (adjacent transpositions, no substring
// edits), case-insensitive: the usual did-you-mean metric.
size_t EditDistance(std::string_view a, std::string_view b) {
  const std::string x = ToLower(a);
  const std::string y = ToLower(b);
  const size_t n = x.size();
  const size_t m = y.size();
  if (n == 0) return m;
  if (m == 0) return n;
  // Three rolling rows of the (n+1) x (m+1) dynamic program.
  std::vector<size_t> prev2(m + 1, 0), prev(m + 1, 0), cur(m + 1, 0);
  for (size_t j = 0; j <= m; j++) prev[j] = j;
  for (size_t i = 1; i <= n; i++) {
    cur[0] = i;
    for (size_t j = 1; j <= m; j++) {
      const size_t substitution = prev[j - 1] + (x[i - 1] == y[j - 1] ? 0 : 1);
      size_t best = std::min({substitution, prev[j] + 1, cur[j - 1] + 1});
      if (i > 1 && j > 1 && x[i - 1] == y[j - 2] && x[i - 2] == y[j - 1]) {
        best = std::min(best, prev2[j - 2] + 1);
      }
      cur[j] = best;
    }
    prev2 = prev;
    prev = cur;
  }
  return prev[m];
}

// The furthest distance a mistyped word may be from a suggestion: anything
// further reads as an unrelated word. Longer words get more room, very short
// ones only a single edit so one-letter differences stay informative.
size_t SuggestLimit(size_t word_length) {
  if (word_length <= 3) return 1;
  return std::max<size_t>(2, word_length / 3);
}

// --------------------------------------------------------------- Diagnostics
// --

}  // namespace

// ------------------------------------------------------------------ Suggest --

std::vector<std::string> Suggest(std::string_view word,
                                 const std::vector<std::string>& candidates,
                                 int max) {
  if (max <= 0 || word.empty()) return {};
  struct Match {
    std::string name;
    size_t distance;
  };
  std::vector<Match> matches;
  const size_t limit = SuggestLimit(word.size());
  for (const std::string& candidate : candidates) {
    if (candidate.empty()) continue;
    const size_t distance = EditDistance(word, candidate);
    if (distance <= limit) matches.push_back({candidate, distance});
  }
  std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
    if (a.distance != b.distance) return a.distance < b.distance;
    return a.name < b.name;
  });
  std::vector<std::string> out;
  out.reserve(std::min<size_t>(matches.size(), static_cast<size_t>(max)));
  for (size_t i = 0; i < matches.size() && static_cast<int>(out.size()) < max;
       i++) {
    out.push_back(std::move(matches[i].name));
  }
  return out;
}

// -------------------------------------------------------------
// EngineSchemaJson --

std::string EngineSchemaJson() {
  RegisterBuiltinTypes();
  const TypeRegistry& registry = TypeRegistry::Instance();

  nlohmann::json out;
  out["runtime_writable_note"] =
      "runtime_writable (also reported as script_field_writable) means the "
      "field can be set through the generic script field API. It does not "
      "mean the component has no runtime setter: see methods for the C++ API "
      "(for example CharacterController.Move).";
  nlohmann::json components = nlohmann::json::array();
  for (const ComponentInfo* component : registry.Components()) {
    nlohmann::json entry;
    entry["name"] = component->name;
    entry["category"] = component->category;
    entry["description"] = component->description;
    entry["is_script"] = component->is_script;
    entry["removable"] = component->removable;
    entry["fields"] = FieldsJson(component->fields);
    entry["methods"] = MethodsJson(*component);
    components.push_back(std::move(entry));
  }
  out["components"] = std::move(components);

  nlohmann::json asset_types = nlohmann::json::array();
  for (const AssetTypeInfo* asset_type : registry.AssetTypes()) {
    nlohmann::json entry;
    entry["name"] = asset_type->name;
    entry["description"] = asset_type->description;
    entry["fields"] = FieldsJson(asset_type->fields);
    asset_types.push_back(std::move(entry));
  }
  out["asset_types"] = std::move(asset_types);
  return out.dump(2);
}

// --------------------------------------------------------------- InspectAsset
// --

namespace {

// Models, textures and audio clips: what the import keeps, without owning a
// renderer or an audio device.
bool InspectModel(const fs::path& file, const fs::path& project_root,
                  const std::string& res_path, std::string* json_out,
                  std::string* error) {
  ModelImportSettings defaults;
  defaults.allowed_root = project_root;
  const ModelImportSettings settings =
      ModelImportSettings::ForFile(file.string(), defaults);
  std::string load_error;
  auto model = Model::Load(file.string(), settings, &load_error);
  if (!model) {
    if (error) {
      *error = std::format("could not load model {}: {}", res_path,
                           load_error.empty() ? "import failed" : load_error);
    }
    return false;
  }
  nlohmann::json out;
  out["path"] = res_path;
  out["type"] = "Model";
  const glm::vec3 min = model->BoundsMin();
  const glm::vec3 max = model->BoundsMax();
  out["bounds"] = {
      {"min", nlohmann::json::array({min.x, min.y, min.z})},
      {"max", nlohmann::json::array({max.x, max.y, max.z})},
  };
  nlohmann::json nodes = nlohmann::json::array();
  for (const ModelNode& node : model->Nodes()) {
    nlohmann::json entry;
    entry["name"] = node.name;
    entry["parent"] = node.parent;
    const glm::quat r = node.rotation;
    entry["position"] = nlohmann::json::array(
        {node.position.x, node.position.y, node.position.z});
    entry["rotation"] = nlohmann::json::array({r.x, r.y, r.z, r.w});
    entry["scale"] =
        nlohmann::json::array({node.scale.x, node.scale.y, node.scale.z});
    nodes.push_back(std::move(entry));
  }
  out["nodes"] = std::move(nodes);
  nlohmann::json clips = nlohmann::json::array();
  for (const AnimationClip& clip : model->Clips()) {
    clips.push_back({{"name", clip.name}, {"duration", clip.duration}});
  }
  out["clips"] = std::move(clips);
  out["note"] =
      "Pivots are flattened at import: the source file's pivot offsets are "
      "baked into each node's transform, so nodes report the transforms the "
      "engine actually draws with.";
  if (json_out) *json_out = out.dump(2);
  return true;
}

bool InspectTexture(const fs::path& file, const std::string& res_path,
                    std::string* json_out, std::string* error) {
  auto image = ImageData::Load(file.string());
  if (!image) {
    if (error) {
      *error = std::format("could not decode texture {}", res_path);
    }
    return false;
  }
  // ImageData decodes to RGBA8 whatever the file's own compression is.
  nlohmann::json out;
  out["path"] = res_path;
  out["type"] = "Texture";
  out["width"] = image->width;
  out["height"] = image->height;
  out["format"] = "RGBA8";
  out["srgb"] = image->srgb;
  if (json_out) *json_out = out.dump(2);
  return true;
}

bool InspectAudioClip(const fs::path& file, const std::string& res_path,
                      std::string* json_out, std::string* error) {
  // A decoder without an audio device: miniaudio reads the file's headers
  // only, which keeps an RPC call cheap and works for packed files too.
  const auto bytes = os::ReadBytes(file);
  if (!bytes) {
    if (error) *error = std::format("could not read {}", res_path);
    return false;
  }
  ma_decoder decoder;
  if (ma_decoder_init_memory(bytes->data(), bytes->size(), nullptr, &decoder) !=
      MA_SUCCESS) {
    if (error) {
      *error = std::format("could not decode audio {}", res_path);
    }
    return false;
  }
  const ma_uint32 channels = decoder.outputChannels;
  const ma_uint32 sample_rate = decoder.outputSampleRate;
  ma_uint64 frames = 0;
  ma_decoder_get_length_in_pcm_frames(&decoder, &frames);
  ma_decoder_uninit(&decoder);

  nlohmann::json out;
  out["path"] = res_path;
  out["type"] = "AudioClip";
  out["channels"] = channels;
  out["sample_rate"] = sample_rate;
  // WAV and FLAC report their length from the headers; a compressed format
  // may need a scan, and when the decoder cannot say, the field is null
  // rather than guessed.
  if (frames > 0 && sample_rate > 0) {
    out["duration"] = std::round(static_cast<double>(frames) /
                                 static_cast<double>(sample_rate) * 1000.0) /
                      1000.0;
  } else {
    out["duration"] = nullptr;
  }
  if (json_out) *json_out = out.dump(2);
  return true;
}

bool InspectAnimator(const fs::path& file, const std::string& res_path,
                     std::string* json_out, std::string* error) {
  std::string load_error;
  std::vector<std::string> warnings;
  auto controller =
      AnimatorController::Load(file.string(), &load_error, &warnings);
  if (!controller) {
    if (error) *error = std::format("{}: {}", res_path, load_error);
    return false;
  }
  nlohmann::json out;
  out["path"] = res_path;
  out["type"] = "AnimatorController";
  out["model"] = controller->GetModel();
  out["root_motion_node"] = controller->GetRootMotionNode();
  nlohmann::json parameters = nlohmann::json::array();
  for (const AnimatorParameter& parameter : controller->Parameters()) {
    const char* type = "float";
    switch (parameter.type) {
      case AnimatorParameter::Type::kFloat:
        type = "float";
        break;
      case AnimatorParameter::Type::kInt:
        type = "int";
        break;
      case AnimatorParameter::Type::kBool:
        type = "bool";
        break;
      case AnimatorParameter::Type::kTrigger:
        type = "trigger";
        break;
    }
    parameters.push_back({{"name", parameter.name},
                          {"type", type},
                          {"default", parameter.default_value}});
  }
  out["parameters"] = std::move(parameters);
  nlohmann::json layers = nlohmann::json::array();
  for (const AnimatorLayer& layer : controller->Layers()) {
    nlohmann::json states = nlohmann::json::array();
    for (const AnimatorState& state : layer.states) {
      nlohmann::json motions = nlohmann::json::array();
      for (const BlendMotion& motion : state.motions) {
        motions.push_back({{"clip", motion.clip},
                           {"threshold", motion.threshold},
                           {"x", motion.position.x},
                           {"y", motion.position.y},
                           {"time_scale", motion.time_scale}});
      }
      states.push_back({{"name", state.name},
                        {"clip", state.clip},
                        {"speed", state.speed},
                        {"speed_parameter", state.speed_parameter},
                        {"blend", static_cast<int>(state.blend)},
                        {"parameter", state.parameter},
                        {"parameter_y", state.parameter_y},
                        {"motions", std::move(motions)}});
    }
    nlohmann::json transitions = nlohmann::json::array();
    for (const AnimatorTransition& transition : layer.transitions) {
      nlohmann::json conditions = nlohmann::json::array();
      for (const AnimatorCondition& condition : transition.conditions) {
        conditions.push_back({{"parameter", condition.parameter},
                              {"mode", static_cast<int>(condition.mode)},
                              {"threshold", condition.threshold}});
      }
      transitions.push_back({{"from", transition.from},
                             {"to", transition.to},
                             {"duration", transition.duration},
                             {"has_exit_time", transition.has_exit_time},
                             {"exit_time", transition.exit_time},
                             {"conditions", std::move(conditions)}});
    }
    layers.push_back({{"name", layer.name},
                      {"weight", layer.weight},
                      {"additive", layer.additive},
                      {"default_state", layer.default_state},
                      {"states", std::move(states)},
                      {"transitions", std::move(transitions)}});
  }
  out["layers"] = std::move(layers);
  out["warnings"] = warnings;
  if (json_out) *json_out = out.dump(2);
  return true;
}

bool InspectDataAsset(const fs::path& file, const std::string& res_path,
                      std::string* json_out, std::string* error) {
  Asset asset;
  std::string load_error;
  if (!LoadAssetFile(file, asset, &load_error)) {
    if (error) *error = std::format("{}: {}", res_path, load_error);
    return false;
  }
  RegisterBuiltinTypes();
  const TypeRegistry& registry = TypeRegistry::Instance();
  nlohmann::json out;
  out["path"] = res_path;
  out["type"] = asset.type;
  nlohmann::json properties = nlohmann::json::object();
  for (const auto& property : asset.properties) {
    properties[property.key] = VariantToJson(property.value);
  }
  out["properties"] = std::move(properties);
  if (const AssetTypeInfo* info = registry.FindAssetType(asset.type)) {
    nlohmann::json fields = nlohmann::json::array();
    for (const FieldInfo& field : info->fields) {
      fields.push_back({
          {"name", field.name},
          {"type", FieldTypeName(field.type)},
          {"default", VariantToJson(field.default_value)},
          {"tooltip", field.tooltip},
          {"set", asset.properties.Has(field.name)},
      });
    }
    out["fields"] = std::move(fields);
  } else {
    out["registered"] = false;
  }
  if (json_out) *json_out = out.dump(2);
  return true;
}

}  // namespace

bool InspectAsset(const Project& project, std::string_view res_path,
                  std::string* json_out, std::string* error) {
  if (!IsResPath(res_path)) {
    if (error) *error = std::format("not a res:// path: {}", res_path);
    return false;
  }
  const fs::path file = project.Resolve(res_path);
  if (file.empty()) {
    if (error) {
      *error = std::format("{} escapes the project root", res_path);
    }
    return false;
  }
  std::error_code ec;
  if (!os::IsPacked(file) && (!fs::is_regular_file(file, ec) || ec)) {
    if (error) *error = std::format("asset not found: {}", res_path);
    return false;
  }

  if (res_path.ends_with(kAssetExtension)) {
    return InspectDataAsset(file, std::string(res_path), json_out, error);
  }
  if (res_path.ends_with(".manim")) {
    return InspectAnimator(file, std::string(res_path), json_out, error);
  }
  const std::string type = AssetDatabase::TypeFromExtension(res_path);
  if (type == "Model") {
    return InspectModel(file, project.GetRoot(), std::string(res_path),
                        json_out, error);
  }
  if (type == "Texture") {
    return InspectTexture(file, std::string(res_path), json_out, error);
  }
  if (type == "AudioClip") {
    return InspectAudioClip(file, std::string(res_path), json_out, error);
  }
  // Every other type (maps, prefabs, fonts, UXML, ...): what it is and how
  // big, nothing more — the loaders that understand those files are the
  // validation side of this module.
  nlohmann::json out;
  out["path"] = res_path;
  out["type"] = type.empty() ? "Unknown" : type;
  if (!os::IsPacked(file)) {
    const uintmax_t bytes = fs::file_size(file, ec);
    if (!ec) out["bytes"] = bytes;
  }
  if (json_out) *json_out = out.dump(2);
  return true;
}

}  // namespace Mercury::introspection
