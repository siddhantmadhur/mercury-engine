// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// mercury_model_info: prints what Mercury's model loader sees in a model file
// as JSON (nodes, meshes with their materials, clips), for import tools.
//
//   mercury_model_info [--unity] model.fbx [more.fbx ...]
//
// --unity loads with the Unity convention (see properties/model.h).

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "properties/model.h"

namespace {

nlohmann::json ModelToJson(const std::string& path, bool unity) {
  Mercury::ModelImportSettings settings;
  settings.convention = unity ? Mercury::ModelConvention::kUnity
                              : Mercury::ModelConvention::kNative;
  std::string error;
  auto model = Mercury::Model::Load(path, settings, &error);
  if (!model) {
    return {{"path", path}, {"error", error}};
  }

  nlohmann::json nodes_json = nlohmann::json::array();
  for (const auto& n : model->Nodes()) {
    nodes_json.push_back({
        {"name", n.name},
        {"parent", n.parent},
        {"position", {n.position.x, n.position.y, n.position.z}},
        {"rotation", {n.rotation.x, n.rotation.y, n.rotation.z, n.rotation.w}},
        {"scale", {n.scale.x, n.scale.y, n.scale.z}},
        {"meshes", n.meshes},
    });
  }

  nlohmann::json meshes_json = nlohmann::json::array();
  for (const auto& m : model->Meshes()) {
    const auto& g = *m.geometry;
    meshes_json.push_back({
        {"name", m.name},
        {"node", m.node},
        {"material", m.material},
        {"skinned", !m.bones.empty()},
        {"vertices", g.vertices.size()},
        {"bounds",
         {{g.bounds_min.x, g.bounds_min.y, g.bounds_min.z},
          {g.bounds_max.x, g.bounds_max.y, g.bounds_max.z}}},
    });
  }

  nlohmann::json materials_json = nlohmann::json::array();
  for (const auto& m : model->Materials()) {
    materials_json.push_back({
        {"name", m.name},
        {"color", {m.color.r, m.color.g, m.color.b, m.color.a}},
        {"texture", m.texture ? m.texture->source : ""},
    });
  }

  nlohmann::json clips_json = nlohmann::json::array();
  for (const auto& c : model->Clips()) {
    clips_json.push_back({{"name", c.name}, {"duration", c.duration}});
  }

  return {
      {"path", path},
      {"nodes", std::move(nodes_json)},
      {"meshes", std::move(meshes_json)},
      {"materials", std::move(materials_json)},
      {"clips", std::move(clips_json)},
  };
}

}  // namespace

int main(int argc, char** argv) {
  bool unity = false;
  nlohmann::json results = nlohmann::json::array();
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--unity") {
      unity = true;
      continue;
    }
    results.push_back(ModelToJson(argv[i], unity));
  }
  std::puts(
      results.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
          .c_str());
  return 0;
}
