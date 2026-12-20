// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "host_scene.h"

#include <zstd.h>

#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>
#undef STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>
#undef STB_IMAGE_WRITE_IMPLEMENTATION

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>
#include <utility>

#include "animation/animator_controller.h"
#include "components/components.h"
#include "input/input_actions.h"
#include "introspection/introspection.h"
#include "lighting/gi_baker.h"
#include "map_generated.h"
#include "os/filesystem.h"
#include "project/cooked_asset.h"
#include "properties/camera.h"
#include "properties/mesh.h"
#include "properties/model.h"
#include "properties/render_mesh.h"
#include "properties/texture2d.h"
#include "properties/transform.h"
#include "scripting/type_registry.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"

#include "ipc_codec.h"

namespace Mercury::runtime_host {

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kSelectionOutlineLayerBit = 1u << 8;  // "Outline" layer
constexpr float kPickRadiusPixels = 7.0f;

struct RayBoxHit {
  float t = 0.0f;
  glm::vec3 normal{0.0f};
};

std::optional<RayBoxHit> IntersectRayBox(const glm::vec3& origin,
                                         const glm::vec3& direction,
                                         const glm::vec3& bmin,
                                         const glm::vec3& bmax) {
  float t_min = -std::numeric_limits<float>::max();
  float t_max = std::numeric_limits<float>::max();
  glm::vec3 normal(0.0f);
  for (int i = 0; i < 3; ++i) {
    if (std::abs(direction[i]) < 1e-9f) {
      if (origin[i] < bmin[i] || origin[i] > bmax[i]) return std::nullopt;
      continue;
    }
    float t_near = (bmin[i] - origin[i]) / direction[i];
    float t_far = (bmax[i] - origin[i]) / direction[i];
    float face = -1.0f;
    if (t_near > t_far) {
      std::swap(t_near, t_far);
      face = 1.0f;
    }
    if (t_near > t_min) {
      t_min = t_near;
      normal = glm::vec3(0.0f);
      normal[i] = face;
    }
    t_max = std::min(t_max, t_far);
    if (t_min > t_max) return std::nullopt;
  }
  if (t_max < 0.0f) return std::nullopt;
  return RayBoxHit{std::max(t_min, 0.0f), normal};
}

// Möller-Trumbore ray-triangle intersection (returns t >= 0 on hit).
std::optional<float> IntersectRayTriangle(const glm::vec3& origin,
                                          const glm::vec3& dir,
                                          const glm::vec3& v0,
                                          const glm::vec3& v1,
                                          const glm::vec3& v2,
                                          glm::vec3& out_normal) {
  constexpr float kEps = 1e-7f;
  const glm::vec3 e1 = v1 - v0;
  const glm::vec3 e2 = v2 - v0;
  const glm::vec3 p = glm::cross(dir, e2);
  const float det = glm::dot(e1, p);
  if (std::abs(det) < kEps) return std::nullopt;
  const float inv_det = 1.0f / det;
  const glm::vec3 tvec = origin - v0;
  const float u = glm::dot(tvec, p) * inv_det;
  if (u < 0.0f || u > 1.0f) return std::nullopt;
  const glm::vec3 q = glm::cross(tvec, e1);
  const float v = glm::dot(dir, q) * inv_det;
  if (v < 0.0f || u + v > 1.0f) return std::nullopt;
  const float t = glm::dot(e2, q) * inv_det;
  if (t < 0.0f) return std::nullopt;
  const glm::vec3 n = glm::cross(e1, e2);
  const float len = glm::length(n);
  out_normal = len > 1e-7f ? (n / len) : glm::vec3(0.0f, 1.0f, 0.0f);
  if (glm::dot(out_normal, dir) > 0.0f) out_normal = -out_normal;
  return t;
}

float DistanceToSegment2D(glm::vec2 p, glm::vec2 a, glm::vec2 b) {
  const glm::vec2 ab = b - a;
  const float len2 = glm::dot(ab, ab);
  if (len2 < 1e-6f) return glm::length(p - a);
  const float t = std::clamp(glm::dot(p - a, ab) / len2, 0.0f, 1.0f);
  return glm::length(p - (a + ab * t));
}

bool HasKtx2Magic(std::span<const uint8_t> data) {
  static constexpr uint8_t kKtx2Magic[12] = {
      0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
  return data.size() >= sizeof(kKtx2Magic) &&
         std::memcmp(data.data(), kKtx2Magic, sizeof(kKtx2Magic)) == 0;
}

// Serializes a GIVolumeData into the exact .mgi binary format matching
// Mercury::SaveGIVolume() in mercury/lighting/gi_baker.cc, entirely in memory.
bool SerializeGIVolumeInMemory(const GIVolumeData& v,
                               std::vector<uint8_t>& out_bytes,
                               std::string* error) {
  out_bytes.clear();
  if (!v.Valid()) {
    if (error) *error = "GI volume is empty";
    return false;
  }

  struct MgiHeader {
    char magic[4];
    uint32_t version;
    uint64_t scene_hash;
    float origin[3];
    float spacing;
    int32_t cells[3];
    uint32_t brick_count;
    uint32_t reflection_count;
  };
  static_assert(sizeof(MgiHeader) == 56);

  MgiHeader header{};
  std::memcpy(header.magic, "MGI3", 4);
  header.version = 3;
  header.scene_hash = v.scene_hash;
  for (int a = 0; a < 3; ++a) {
    header.origin[a] = v.origin[a];
    header.cells[a] = v.cells[a];
  }
  header.spacing = v.spacing;
  header.brick_count = v.brick_count;
  header.reflection_count = static_cast<uint32_t>(v.reflections.size());

  const size_t index_bytes = v.index.size() * sizeof(uint32_t);
  const size_t probe_bytes = v.reflections.size() * sizeof(GIReflectionProbe);
  std::vector<uint8_t> raw(index_bytes + probe_bytes + v.texels.size() * 2u, 0);
  std::memcpy(raw.data(), v.index.data(), index_bytes);
  if (probe_bytes > 0) {
    std::memcpy(raw.data() + index_bytes, v.reflections.data(), probe_bytes);
  }
  const size_t count = v.texels.size() / 4u;
  uint8_t* to = raw.data() + index_bytes + probe_bytes;
  for (int c = 0; c < 4; ++c) {
    for (int byte = 0; byte < 2; ++byte) {
      for (size_t i = 0; i < count; ++i) {
        *to++ = static_cast<uint8_t>((v.texels[i * 4u + c] >> (byte * 8)) &
                                     0xFFu);
      }
    }
  }

  out_bytes.resize(sizeof(header) + ZSTD_compressBound(raw.size()));
  std::memcpy(out_bytes.data(), &header, sizeof(header));
  const size_t packed = ZSTD_compress(out_bytes.data() + sizeof(header),
                                      out_bytes.size() - sizeof(header),
                                      raw.data(), raw.size(), 3);
  if (ZSTD_isError(packed)) {
    out_bytes.clear();
    if (error) *error = "ZSTD_compress failed for GI volume";
    return false;
  }
  out_bytes.resize(sizeof(header) + packed);
  return true;
}

void ApplyComponentsJson(MapNode& node, const nlohmann::json& comps_json) {
  if (!comps_json.is_array()) return;
  node.components.clear();
  for (const auto& comp_j : comps_json) {
    if (!comp_j.is_object()) continue;
    const std::string type = comp_j.value("type", std::string{});
    if (type.empty()) continue;
    ComponentData comp;
    comp.type = type;
    if (comp_j.contains("properties") && comp_j["properties"].is_object()) {
      comp.properties = JsonToPropertyList(comp_j["properties"]);
    }
    node.components.push_back(std::move(comp));
  }
}

bool ApplyTransformEntry(MapNode& node, const nlohmann::json& tr_j) {
  ComponentData* tr = node.FindComponent("Transform");
  if (!tr) {
    ComponentData added;
    added.type = "Transform";
    node.components.insert(node.components.begin(), std::move(added));
    tr = &node.components.front();
  }
  bool changed = false;
  if (tr_j.contains("position")) {
    glm::vec3 pos(0.0f);
    if (ParseVec3(tr_j["position"], pos)) {
      tr->properties.Set("position", pos);
      changed = true;
    }
  }
  if (tr_j.contains("rotation")) {
    glm::vec3 rot(0.0f);
    glm::vec4 quat_v(0.0f, 0.0f, 0.0f, 1.0f);
    if (ParseVec3(tr_j["rotation"], rot)) {
      tr->properties.Set("rotation", rot);
      changed = true;
    } else if (ParseVec4(tr_j["rotation"], quat_v)) {
      const glm::quat q(quat_v.w, quat_v.x, quat_v.y, quat_v.z);
      const glm::vec3 euler_deg = glm::degrees(glm::eulerAngles(q));
      tr->properties.Set("rotation", euler_deg);
      changed = true;
    }
  } else if (tr_j.contains("rotation_quat")) {
    glm::vec4 quat_v(0.0f, 0.0f, 0.0f, 1.0f);
    if (ParseVec4(tr_j["rotation_quat"], quat_v)) {
      const glm::quat q(quat_v.w, quat_v.x, quat_v.y, quat_v.z);
      const glm::vec3 euler_deg = glm::degrees(glm::eulerAngles(q));
      tr->properties.Set("rotation", euler_deg);
      changed = true;
    }
  }
  if (tr_j.contains("scale")) {
    glm::vec3 scale(1.0f);
    if (ParseVec3(tr_j["scale"], scale)) {
      tr->properties.Set("scale", scale);
      changed = true;
    }
  }
  return changed;
}

}  // namespace

glm::vec3 ViewportCameraState::Forward() const {
  if (view_2d) return glm::vec3(0.0f, 0.0f, -1.0f);
  return Transform::EulerToQuat(glm::vec3(pitch, yaw, 0.0f)) *
         glm::vec3(0.0f, 0.0f, -1.0f);
}

glm::vec3 ViewportCameraState::EyePosition() const {
  if (has_explicit_position) return position;
  return target - Forward() * distance;
}

HostMapScene::HostMapScene() : MapScene(nullptr, MapScene::Mode::kEdit) {
  RegisterBuiltinTypes();
  SyncDefaultCameraEntity();
}

HostMapScene::~HostMapScene() = default;

void HostMapScene::OnStart() {
  MapScene::OnStart();
  SyncDefaultCameraEntity();
}

void HostMapScene::OnFrame(double delta_t) {
  MapScene::OnFrame(delta_t);
  SyncDefaultCameraEntity();
}

RenderSettings HostMapScene::GetRenderSettings() const {
  RenderSettings settings = MapScene::GetRenderSettings();
  if (selected_uid_ != 0) {
    settings.outline_layers |= kSelectionOutlineLayerBit;
    settings.outline_color = glm::vec4(1.0f, 0.58f, 0.14f, 1.0f);
    settings.outline_width = 2.5f;
  }
  if (!main_camera_.lighting_enabled || main_camera_.render_mode == "unlit") {
    settings.gi_enabled = false;
    settings.ssao_intensity = 0.0f;
    settings.screen_space_gi = false;
  }
  return settings;
}

std::vector<RenderCamera> HostMapScene::GetRenderCameras(float width,
                                                         float height) {
  return {BuildRenderCamera(main_camera_, width, height)};
}

bool HostMapScene::SetProjectRoot(const std::string& project_root,
                                  const std::string& cooked_profile,
                                  std::string& out_project_name,
                                  bool& out_has_mproj, std::string& out_error) {
  if (project_root.empty()) {
    out_error = "project_root must not be empty";
    return false;
  }

  std::error_code ec;
  fs::path input_path(project_root);
  fs::path mproj_path;
  fs::path root_dir;

  if (fs::is_regular_file(input_path, ec) &&
      input_path.extension() == kProjectExtension) {
    mproj_path = fs::weakly_canonical(input_path, ec);
    if (ec) mproj_path = input_path;
    root_dir = mproj_path.parent_path();
  } else {
    root_dir = fs::weakly_canonical(input_path, ec);
    if (ec) root_dir = input_path;
    if (fs::is_directory(root_dir, ec)) {
      for (const auto& entry : fs::directory_iterator(root_dir, ec)) {
        if (entry.is_regular_file(ec) &&
            entry.path().extension() == kProjectExtension) {
          mproj_path = entry.path();
          break;
        }
      }
    }
  }

  if (!cooked_profile.empty()) {
    cooked_profile_ = cooked_profile;
#if defined(_WIN32)
    _putenv_s("MERCURY_COOKED_PROFILE", cooked_profile_.c_str());
#else
    setenv("MERCURY_COOKED_PROFILE", cooked_profile_.c_str(), 1);
#endif
  } else {
    cooked_profile_ = cooked::DefaultCookedProfile();
  }

  std::shared_ptr<Project> proj;
  out_has_mproj = false;
  if (!mproj_path.empty()) {
    std::string load_err;
    proj = Project::Load(mproj_path, &load_err);
    if (!proj) {
      // Allow opening uncooked projects before background mercury-cook finishes
      // writing .mercury/cooked/<profile>/<name>.mproj.mbin so res:// paths
      // resolve immediately and subsequent reloads pick up cooked assets.
      const std::string fallback_name =
          !mproj_path.stem().empty()
              ? mproj_path.stem().string()
              : (root_dir.filename().empty() ? "Untitled"
                                             : root_dir.filename().string());
      proj = Project::Create(mproj_path, fallback_name);
    }
    out_has_mproj = true;
  } else {
    // Allow setting a bare project directory (e.g. unit tests or scratch
    // workspace) by creating an in-memory Project rooted there.
    const std::string fallback_name =
        root_dir.filename().empty() ? "Untitled" : root_dir.filename().string();
    proj = Project::Create(root_dir / "project.mproj", fallback_name);
  }

  const bool same_root =
      !project_root_.empty() && project_root_ == proj->GetRoot();
  project_root_ = proj->GetRoot();
  out_project_name = proj->GetName();
  SetProject(proj);
  if (same_root && map_.GetRoot() && map_.NodeCount() > 1) {
    SyncFromMap(map_);
    ApplySelectionHighlight();
  }
  SyncDefaultCameraEntity();
  return true;
}

bool HostMapScene::LoadCookedMap(std::span<const uint8_t> flatbuf_bytes,
                                 const std::string& map_path,
                                 uint64_t& out_node_count,
                                 uint64_t& out_root_uid,
                                 std::string& out_error) {
  if (flatbuf_bytes.empty()) {
    out_error = "flatbuf_bytes is empty";
    return false;
  }
  flatbuffers::Verifier verifier(flatbuf_bytes.data(), flatbuf_bytes.size());
  if (!Mercury::Fbs::VerifyCookedMapBuffer(verifier)) {
    out_error = "FlatBuffers verification failed for CookedMap (MMAP)";
    return false;
  }

  Map loaded;
  if (!loaded.LoadCooked(flatbuf_bytes, &out_error)) {
    if (out_error.empty()) out_error = "Map::LoadCooked failed";
    return false;
  }

  map_ = std::move(loaded);
  current_map_path_ = map_path;

  // Cooked models (.mbin) are zero-copy FlatBuffers and load directly inside
  // SyncFromMap; avoid duplicating work on a concurrent preloader thread.
  SyncFromMap(map_);
  SyncDefaultCameraEntity();
  ApplySelectionHighlight();

  out_node_count = static_cast<uint64_t>(map_.NodeCount());
  out_root_uid = map_.GetRoot() ? map_.GetRoot()->uid : 0;
  return true;
}

bool HostMapScene::ApplySceneDelta(const nlohmann::json& params,
                                   DeltaSummary& out_summary,
                                   std::string& out_error) {
  out_summary = DeltaSummary{};

  const bool has_added = params.contains("nodes_added") &&
                         params["nodes_added"].is_array() &&
                         !params["nodes_added"].empty();
  const bool has_updated = params.contains("nodes_updated") &&
                           params["nodes_updated"].is_array() &&
                           !params["nodes_updated"].empty();
  const bool has_removed = params.contains("nodes_removed") &&
                           params["nodes_removed"].is_array() &&
                           !params["nodes_removed"].empty();
  const bool has_transforms = params.contains("set_transforms") &&
                              params["set_transforms"].is_array() &&
                              !params["set_transforms"].empty();

  // Fast path: transform-only updates avoid full scene entity reconstruction.
  if (!has_added && !has_updated && !has_removed && has_transforms) {
    bool all_synced = true;
    for (const auto& tr_j : params["set_transforms"]) {
      if (!tr_j.is_object()) continue;
      const uint64_t uid = tr_j.value("uid", uint64_t{0});
      if (uid == 0) continue;
      MapNode* node = map_.FindByUid(uid);
      if (!node) continue;
      if (ApplyTransformEntry(*node, tr_j)) {
        if (!SyncNodeTransform(*node)) {
          all_synced = false;
        }
        out_summary.transforms += 1;
      }
    }
    if (!all_synced) {
      SyncFromMap(map_);
      ApplySelectionHighlight();
    }
    out_summary.fast_path = all_synced;
    out_summary.node_count = static_cast<uint64_t>(map_.NodeCount());
    return true;
  }

  // Structural delta path: removals -> additions -> updates -> transforms.
  if (has_removed) {
    for (const auto& uid_j : params["nodes_removed"]) {
      if (!uid_j.is_number_unsigned() && !uid_j.is_number_integer()) continue;
      const uint64_t uid = uid_j.get<uint64_t>();
      if (uid == 0) continue;
      if (MapNode* node = map_.FindByUid(uid)) {
        if (!node->IsRoot() && map_.RemoveNode(node)) {
          if (selected_uid_ == uid) selected_uid_ = 0;
          out_summary.removed += 1;
        }
      }
    }
  }

  if (has_added) {
    for (const auto& add_j : params["nodes_added"]) {
      if (!add_j.is_object()) continue;
      const uint64_t parent_uid = add_j.value("parent_uid", uint64_t{0});
      MapNode* parent =
          parent_uid != 0 ? map_.FindByUid(parent_uid) : map_.GetRoot();
      if (!parent) parent = map_.GetRoot();
      if (!parent) {
        out_error = "map has no root node";
        return false;
      }
      const std::string name = add_j.value("name", std::string{"Node"});
      const int index = add_j.value("index", -1);
      MapNode* created = map_.AddNode(parent, name, index);
      if (!created) continue;
      const uint64_t requested_uid = add_j.value("uid", uint64_t{0});
      if (requested_uid != 0) {
        created->uid = requested_uid;
      }
      if (add_j.contains("tag") && add_j["tag"].is_string()) {
        created->tag = add_j["tag"].get<std::string>();
      }
      if (add_j.contains("layer") && add_j["layer"].is_number_integer()) {
        created->layer = add_j["layer"].get<int>();
      }
      if (add_j.contains("active") && add_j["active"].is_boolean()) {
        created->active = add_j["active"].get<bool>();
      }
      if (add_j.contains("components")) {
        ApplyComponentsJson(*created, add_j["components"]);
      }
      out_summary.added += 1;
    }
  }

  if (has_updated) {
    for (const auto& upd_j : params["nodes_updated"]) {
      if (!upd_j.is_object()) continue;
      const uint64_t uid = upd_j.value("uid", uint64_t{0});
      if (uid == 0) continue;
      MapNode* node = map_.FindByUid(uid);
      if (!node) continue;

      if (upd_j.contains("name") && upd_j["name"].is_string() &&
          !node->IsRoot()) {
        const std::string new_name = upd_j["name"].get<std::string>();
        if (!new_name.empty() && new_name != node->name) {
          map_.RenameNode(node, new_name);
        }
      }
      if (upd_j.contains("parent_uid") &&
          (upd_j["parent_uid"].is_number_unsigned() ||
           upd_j["parent_uid"].is_number_integer()) &&
          !node->IsRoot()) {
        const uint64_t new_parent_uid = upd_j["parent_uid"].get<uint64_t>();
        MapNode* new_parent = new_parent_uid != 0
                                  ? map_.FindByUid(new_parent_uid)
                                  : map_.GetRoot();
        const int idx = upd_j.value("index", -1);
        if (new_parent && new_parent != node->parent) {
          map_.ReparentNode(node, new_parent, idx);
        }
      }
      if (upd_j.contains("tag") && upd_j["tag"].is_string()) {
        node->tag = upd_j["tag"].get<std::string>();
      }
      if (upd_j.contains("layer") && upd_j["layer"].is_number_integer()) {
        node->layer = upd_j["layer"].get<int>();
      }
      if (upd_j.contains("active") && upd_j["active"].is_boolean()) {
        node->active = upd_j["active"].get<bool>();
      }
      if (upd_j.contains("components") && upd_j["components"].is_array()) {
        ApplyComponentsJson(*node, upd_j["components"]);
      }
      out_summary.updated += 1;
    }
  }

  if (has_transforms) {
    for (const auto& tr_j : params["set_transforms"]) {
      if (!tr_j.is_object()) continue;
      const uint64_t uid = tr_j.value("uid", uint64_t{0});
      if (uid == 0) continue;
      if (MapNode* node = map_.FindByUid(uid)) {
        if (ApplyTransformEntry(*node, tr_j)) {
          out_summary.transforms += 1;
        }
      }
    }
  }

  if (GetProject()) {
    auto jobs = MissingModels(map_, false);
    if (!jobs.empty()) {
      StartModelPreload(std::move(jobs));
    }
  }

  SyncFromMap(map_);
  SyncDefaultCameraEntity();
  ApplySelectionHighlight();

  out_summary.fast_path = false;
  out_summary.node_count = static_cast<uint64_t>(map_.NodeCount());
  return true;
}

bool HostMapScene::SetSelectedUid(uint64_t uid) {
  selected_uid_ = uid;
  ApplySelectionHighlight();
  if (uid == 0) return false;
  return GetEntityForNode(uid) != entt::null;
}

void HostMapScene::ApplySelectionHighlight() {
  auto& reg = GetRegistry();
  for (auto [entity, rm] : reg.view<RenderMesh>().each()) {
    const uint64_t node_uid = GetNodeUid(entity);
    const uint32_t prev_layers = rm.rendering_layers;
    if (selected_uid_ != 0 && node_uid == selected_uid_) {
      rm.rendering_layers |= kSelectionOutlineLayerBit;
    } else {
      rm.rendering_layers &= ~kSelectionOutlineLayerBit;
    }
    if (rm.rendering_layers != prev_layers) {
      rm.revision += 1;
    }
  }
}

bool HostMapScene::ReloadCookedAsset(const std::string& res_path,
                                     std::span<const uint8_t> data,
                                     std::string& out_kind,
                                     uint64_t& out_reloaded_count,
                                     std::string& out_error) {
  out_kind.clear();
  out_reloaded_count = 0;

  if (res_path.empty()) {
    out_error = "res_path must not be empty";
    return false;
  }
  if (data.empty()) {
    out_error = "cooked asset data is empty";
    return false;
  }

  // 1. CookedAsset ("MAST") -> Material, PanelSettings, PostProcessProfile, etc.
  if (cooked::HasFlatBufferIdentifier(data, "MAST")) {
    auto asset = Asset::LoadCooked(data, &out_error);
    if (!asset) {
      if (out_error.empty()) out_error = "Asset::LoadCooked failed";
      return false;
    }
    asset->path = res_path;
    Assets().SetOverride(res_path, asset);
    out_kind = asset->type.empty() ? "Asset" : asset->type;
    if (asset->type == "Material") {
      out_reloaded_count =
          static_cast<uint64_t>(ReloadMaterialReferences(res_path));
    } else if (asset->type == "PanelSettings") {
      out_reloaded_count = static_cast<uint64_t>(ReloadPanelSettings(res_path));
    } else {
      out_reloaded_count = 1;
    }
    return true;
  }

  // 2. CookedModel ("MMDL")
  if (cooked::HasFlatBufferIdentifier(data, "MMDL")) {
    const fs::path proj_root = GetProject() ? GetProject()->GetRoot() : fs::path{};
    const fs::path model_file =
        GetProject() ? GetProject()->Resolve(res_path) : fs::path{};
    auto model = Model::LoadCooked(data, &out_error, proj_root, model_file);
    if (!model) {
      if (out_error.empty()) out_error = "Model::LoadCooked failed";
      return false;
    }
    out_kind = "Model";
    out_reloaded_count =
        static_cast<uint64_t>(ReloadModelReferences(res_path, model));
    return true;
  }

  // 3. Cooked KTX2 Texture
  if (HasKtx2Magic(data)) {
    auto tex = Texture2D::LoadCookedKtx2(data, &out_error);
    if (!tex) {
      if (out_error.empty()) out_error = "Texture2D::LoadCookedKtx2 failed";
      return false;
    }
    out_kind = "TextureKtx2";
    const auto mip0 = tex->GetMipData(0);
    const int w = tex->GetWidth();
    const int h = tex->GetHeight();
    if ((tex->GetCookedFormat() == CookedTextureFormat::kRGBA8 ||
         tex->GetCookedFormat() == CookedTextureFormat::kBGRA8) &&
        w > 0 && h > 0 &&
        mip0.size() >= static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
      std::vector<uint8_t> rgba(mip0.begin(),
                                mip0.begin() + static_cast<size_t>(w) * h * 4u);
      if (tex->GetCookedFormat() == CookedTextureFormat::kBGRA8) {
        for (size_t i = 0; i < rgba.size(); i += 4) {
          std::swap(rgba[i], rgba[i + 2]);
        }
      }
      auto img = ImageData::FromPixels(w, h, std::move(rgba), res_path);
      img->srgb = tex->IsSrgb();
      out_reloaded_count = static_cast<uint64_t>(ReloadImageAsset(res_path, img));
    }
    return true;
  }

  // 4. CookedAnimatorController ("MANM")
  if (cooked::HasFlatBufferIdentifier(data, "MANM")) {
    auto ctrl = AnimatorController::LoadCooked(data, &out_error);
    if (!ctrl) {
      if (out_error.empty()) out_error = "AnimatorController::LoadCooked failed";
      return false;
    }
    out_kind = "AnimatorController";
    out_reloaded_count =
        static_cast<uint64_t>(ReloadAnimatorController(res_path, ctrl));
    return true;
  }

  // 5. CookedInputActions ("MINP")
  if (cooked::HasFlatBufferIdentifier(data, "MINP")) {
    auto asset = InputActionAsset::FromCooked(data, &out_error);
    if (!asset) {
      if (out_error.empty()) out_error = "InputActionAsset::FromCooked failed";
      return false;
    }
    out_kind = "InputActions";
    SetInputActions(std::move(asset));
    out_reloaded_count = 1;
    return true;
  }

  // 6. CookedVisualTree ("MUIX")
  if (cooked::HasFlatBufferIdentifier(data, "MUIX")) {
    auto tree = UI::VisualTreeAsset::LoadCooked(data, &out_error);
    if (!tree) {
      if (out_error.empty()) out_error = "VisualTreeAsset::LoadCooked failed";
      return false;
    }
    tree->path = res_path;
    GetUI().resources().UpdateUxml(res_path, tree);
    out_kind = "VisualTreeAsset";
    out_reloaded_count = static_cast<uint64_t>(ReloadUIDocuments(res_path));
    return true;
  }

  // 7. CookedStyleSheet ("MUSS")
  if (cooked::HasFlatBufferIdentifier(data, "MUSS")) {
    auto sheet = UI::StyleSheet::LoadCooked(data, &out_error);
    if (!sheet) {
      if (out_error.empty()) out_error = "StyleSheet::LoadCooked failed";
      return false;
    }
    sheet->path = res_path;
    GetUI().resources().UpdateStyleSheet(res_path, sheet);
    out_kind = "StyleSheet";
    out_reloaded_count = 1;
    return true;
  }

  // 8. Raw encoded image fallback (PNG/JPG/etc.) for direct IPC preview pushes
  if (!data.empty() && data.size() <= static_cast<size_t>(INT32_MAX)) {
    int w = 0, h = 0, ch = 0;
    if (stbi_uc* pixels = stbi_load_from_memory(
            data.data(), static_cast<int>(data.size()), &w, &h, &ch, 4)) {
      std::vector<uint8_t> rgba(pixels,
                                pixels + static_cast<size_t>(w) * h * 4);
      stbi_image_free(pixels);
      auto img = ImageData::FromPixels(w, h, std::move(rgba), res_path);
      out_kind = "Texture";
      out_reloaded_count = static_cast<uint64_t>(ReloadImageAsset(res_path, img));
      return true;
    }
  }

  out_error = "unrecognized cooked asset format for '" + res_path + "'";
  return false;
}

void HostMapScene::ApplyCameraParams(const nlohmann::json& params,
                                     ViewportCameraState& cam) const {
  if (!params.is_object()) return;
  if (params.contains("view_2d") && params["view_2d"].is_boolean()) {
    cam.view_2d = params["view_2d"].get<bool>();
  }
  if (params.contains("orthographic") && params["orthographic"].is_boolean()) {
    cam.orthographic = params["orthographic"].get<bool>();
  }
  if (params.contains("ortho_size") && params["ortho_size"].is_number()) {
    cam.ortho_size = std::max(params["ortho_size"].get<float>(), 0.01f);
  }
  if (params.contains("target")) {
    glm::vec3 t(0.0f);
    if (ParseVec3(params["target"], t)) {
      cam.target = t;
      cam.has_explicit_position = false;
    }
  }
  if (params.contains("distance") && params["distance"].is_number()) {
    cam.distance = std::max(params["distance"].get<float>(), 0.01f);
    cam.has_explicit_position = false;
  }
  if (params.contains("yaw") && params["yaw"].is_number()) {
    cam.yaw = params["yaw"].get<float>();
  }
  if (params.contains("pitch") && params["pitch"].is_number()) {
    cam.pitch = params["pitch"].get<float>();
  }
  if (params.contains("position")) {
    glm::vec3 p(0.0f);
    if (ParseVec3(params["position"], p)) {
      cam.position = p;
      cam.has_explicit_position = true;
      // If target was also provided without explicit yaw/pitch, compute look
      // angles so Forward() points toward target.
      if (params.contains("target") && !params.contains("yaw") &&
          !params.contains("pitch")) {
        const glm::vec3 to_target = cam.target - cam.position;
        const float len = glm::length(to_target);
        if (len > 1e-5f) {
          const glm::vec3 d = to_target / len;
          cam.distance = len;
          cam.pitch = glm::degrees(std::asin(std::clamp(d.y, -1.0f, 1.0f)));
          cam.yaw = glm::degrees(std::atan2(-d.x, -d.z));
          cam.has_explicit_position = false;
        }
      }
    }
  }
  if (params.contains("fov") && params["fov"].is_number()) {
    cam.fov = std::clamp(params["fov"].get<float>(), 5.0f, 170.0f);
  }
  if (params.contains("near_clip") && params["near_clip"].is_number()) {
    cam.near_clip = std::max(params["near_clip"].get<float>(), 1e-4f);
  }
  if (params.contains("far_clip") && params["far_clip"].is_number()) {
    cam.far_clip = std::max(params["far_clip"].get<float>(), cam.near_clip + 1.0f);
  }
  if (params.contains("view_matrix")) {
    glm::mat4 m(1.0f);
    if (ParseMat4(params["view_matrix"], m)) {
      cam.explicit_view = m;
      cam.has_explicit_view = true;
    } else if (params["view_matrix"].is_null()) {
      cam.has_explicit_view = false;
    }
  } else if (params.contains("target") || params.contains("position") ||
             params.contains("yaw") || params.contains("pitch") ||
             params.contains("distance") || params.contains("view_2d")) {
    cam.has_explicit_view = false;
  }

  if (params.contains("proj_matrix")) {
    glm::mat4 m(1.0f);
    if (ParseMat4(params["proj_matrix"], m)) {
      cam.explicit_proj = m;
      cam.has_explicit_proj = true;
    } else if (params["proj_matrix"].is_null()) {
      cam.has_explicit_proj = false;
    }
  } else if (params.contains("fov") || params.contains("orthographic") ||
             params.contains("ortho_size") || params.contains("near_clip") ||
             params.contains("far_clip")) {
    cam.has_explicit_proj = false;
  }

  if (params.contains("render_mode") && params["render_mode"].is_string()) {
    const std::string mode = params["render_mode"].get<std::string>();
    if (mode == "lit" || mode == "wireframe" || mode == "unlit") {
      cam.render_mode = mode;
    }
  }
  if (params.contains("lighting_enabled") &&
      params["lighting_enabled"].is_boolean()) {
    cam.lighting_enabled = params["lighting_enabled"].get<bool>();
  }
  if (params.contains("grid_enabled") && params["grid_enabled"].is_boolean()) {
    cam.grid_enabled = params["grid_enabled"].get<bool>();
  }
  if (params.contains("skybox_enabled") &&
      params["skybox_enabled"].is_boolean()) {
    cam.skybox_enabled = params["skybox_enabled"].get<bool>();
  }
  if (params.contains("background")) {
    glm::vec4 bg(0.11f, 0.12f, 0.15f, 1.0f);
    if (ParseVec4(params["background"], bg)) {
      cam.background = bg;
      cam.has_explicit_background = true;
    } else if (params["background"].is_null()) {
      cam.has_explicit_background = false;
    }
  }
  if (params.contains("camera_entity_uid") &&
      (params["camera_entity_uid"].is_number_unsigned() ||
       params["camera_entity_uid"].is_number_integer())) {
    cam.camera_entity_uid = params["camera_entity_uid"].get<uint64_t>();
  }
}

void HostMapScene::SetMainCamera(const ViewportCameraState& state) {
  main_camera_ = state;
  SyncDefaultCameraEntity();
}

void HostMapScene::SyncDefaultCameraEntity() {
  const kEntityId entity = GetDefaultCamera();
  auto* transform = Objects().GetProperty<Transform>(entity);
  auto* camera = Objects().GetProperty<Camera>(entity);
  if (!transform || !camera) return;

  camera->SetUseObjectRotation(true);
  camera->SetFOV(main_camera_.fov);
  camera->SetOrthographic(main_camera_.orthographic, main_camera_.ortho_size);
  const float near_p = main_camera_.near_clip > 0.0f
                           ? main_camera_.near_clip
                           : std::clamp(main_camera_.distance * 0.002f, 0.01f, 1.0f);
  const float far_p = std::max(main_camera_.far_clip, main_camera_.distance * 20.0f);
  camera->SetClipPlanes(near_p, far_p);
  transform->SetPosition(main_camera_.EyePosition());
  transform->SetRotate(
      main_camera_.view_2d
          ? glm::vec3(0.0f)
          : glm::vec3(main_camera_.pitch, main_camera_.yaw, 0.0f));
  transform->SnapInterpolation();
  transform->ClearTransformations();
}

RenderCamera HostMapScene::BuildRenderCamera(const ViewportCameraState& state,
                                             float width, float height) const {
  const float w = std::max(width, 1.0f);
  const float h = std::max(height, 1.0f);

  Camera cam;
  cam.SetUseObjectRotation(true);
  cam.SetFOV(state.fov);
  cam.SetOrthographic(state.orthographic, state.ortho_size);
  const float near_p =
      state.near_clip > 0.0f
          ? state.near_clip
          : std::clamp(state.distance * 0.002f, 0.01f, 1.0f);
  const float far_p = std::max(state.far_clip, state.distance * 20.0f);
  cam.SetClipPlanes(near_p, far_p);

  Transform xform(state.EyePosition());
  xform.SetRotate(state.view_2d ? glm::vec3(0.0f)
                                : glm::vec3(state.pitch, state.yaw, 0.0f));
  xform.SnapInterpolation();

  RenderCamera rc;
  rc.entity = GetDefaultCamera();
  rc.view = state.has_explicit_view ? state.explicit_view : cam.GetView(xform);
  rc.projection =
      state.has_explicit_proj ? state.explicit_proj : cam.GetProjection(w, h);
  rc.position = state.EyePosition();
  if (state.has_explicit_view) {
    const glm::mat4 inv_v = glm::inverse(state.explicit_view);
    rc.position = glm::vec3(inv_v[3]);
  }
  rc.near_clip = near_p;
  rc.far_clip = far_p;
  rc.culling_mask = 0xFFFFFFFFu;
  bool has_scene_camera = false;
  bool scene_wants_procedural_sky = false;
  for (auto [e, cam_comp] : GetRegistry().view<CameraComponent>().each()) {
    (void)e;
    if (!cam_comp.enabled) continue;
    has_scene_camera = true;
    if (cam_comp.clear == CameraClear::kSkybox) {
      scene_wants_procedural_sky = true;
    }
  }
  rc.background = (state.has_explicit_background || !has_scene_camera)
                      ? state.background
                      : GetClearColor();
  const bool has_sky =
      !GetSkyboxPath().empty() ||
      (scene_wants_procedural_sky && GetRenderSettings().procedural_sky);
  rc.clear = (state.skybox_enabled && has_sky)
                 ? static_cast<int>(CameraClear::kSkybox)
                 : static_cast<int>(CameraClear::kColor);
  rc.post_processing = state.render_mode == "lit" && state.lighting_enabled;
  return rc;
}

std::optional<RenderCamera> HostMapScene::BuildPreviewEntityCamera(
    uint64_t camera_uid, float width, float height) const {
  kEntityId entity = entt::null;
  if (camera_uid != 0) {
    entity = GetEntityForNode(camera_uid);
  }
  auto& reg = GetRegistry();
  if (entity == entt::null || !reg.valid(entity) ||
      !reg.all_of<CameraComponent, Transform>(entity)) {
    // Fall back to the first enabled CameraComponent entity in the scene.
    for (auto [e, comp, tr] : reg.view<CameraComponent, Transform>().each()) {
      (void)tr;
      if (comp.enabled) {
        entity = e;
        break;
      }
    }
  }
  if (entity == entt::null || !reg.valid(entity)) return std::nullopt;

  const auto* comp = reg.try_get<CameraComponent>(entity);
  const auto* xform = reg.try_get<Transform>(entity);
  if (!comp || !xform) return std::nullopt;

  const float w = std::max(width, 1.0f);
  const float h = std::max(height, 1.0f);
  Camera cam;
  cam.SetUseObjectRotation(true);
  cam.SetFOV(comp->fov);
  cam.SetClipPlanes(std::max(comp->near_clip, 0.01f),
                    std::max(comp->far_clip, comp->near_clip + 1.0f));
  if (comp->fit_height > 0.0f) {
    cam.SetOrthographic(true, comp->fit_height * 0.5f);
  }

  RenderCamera rc;
  rc.entity = entity;
  rc.view = cam.GetView(*xform);
  rc.projection = cam.GetProjection(w, h);
  rc.position = xform->GetPosition();
  rc.near_clip = comp->near_clip;
  rc.far_clip = comp->far_clip;
  rc.culling_mask = static_cast<uint32_t>(comp->culling_mask);
  rc.clear = static_cast<int>(comp->clear);
  rc.background = comp->background;
  rc.post_processing = comp->post_processing;
  return rc;
}

glm::mat4 HostMapScene::GetViewProjection(const ViewportCameraState& state,
                                          float width, float height) const {
  const RenderCamera rc = BuildRenderCamera(state, width, height);
  return rc.projection * rc.view;
}

void HostMapScene::ScreenRay(const ViewportCameraState& state, glm::vec2 pixel,
                             float width, float height, glm::vec3& out_origin,
                             glm::vec3& out_dir) const {
  const float w = std::max(width, 1.0f);
  const float h = std::max(height, 1.0f);
  const glm::mat4 inv_vp = glm::inverse(GetViewProjection(state, w, h));
  const float ndc_x = (pixel.x / w) * 2.0f - 1.0f;
  const float ndc_y = 1.0f - (pixel.y / h) * 2.0f;
  glm::vec4 near_pt = inv_vp * glm::vec4(ndc_x, ndc_y, 0.0f, 1.0f);
  glm::vec4 far_pt = inv_vp * glm::vec4(ndc_x, ndc_y, 1.0f, 1.0f);
  if (std::abs(near_pt.w) > 1e-7f) near_pt /= near_pt.w;
  if (std::abs(far_pt.w) > 1e-7f) far_pt /= far_pt.w;
  out_origin = glm::vec3(near_pt);
  const glm::vec3 delta = glm::vec3(far_pt) - glm::vec3(near_pt);
  const float len = glm::length(delta);
  out_dir = len > 1e-7f ? (delta / len) : state.Forward();
}

glm::mat4 HostMapScene::GetEntityMatrix(kEntityId entity,
                                        bool with_scale) const {
  const auto* transform = GetRegistry().try_get<Transform>(entity);
  if (!transform) return glm::mat4(1.0f);
  glm::mat4 model = glm::translate(glm::mat4(1.0f), transform->GetPosition()) *
                    glm::mat4_cast(transform->GetRotationQuat());
  if (with_scale) {
    glm::vec3 scale = transform->GetScale();
    for (int i = 0; i < 3; ++i) {
      if (std::abs(scale[i]) < 1e-4f) {
        scale[i] = scale[i] < 0.0f ? -1e-4f : 1e-4f;
      }
    }
    model = glm::scale(model, scale);
  }
  return model;
}

bool HostMapScene::GetEntityLocalBounds(kEntityId entity, glm::mat4& model,
                                        glm::vec3& min, glm::vec3& max) const {
  const auto& reg = GetRegistry();
  if (entity == entt::null || !reg.valid(entity)) return false;
  const auto* transform = reg.try_get<Transform>(entity);
  if (!transform) return false;

  if (const auto* mesh = reg.try_get<Mesh>(entity)) {
    model = GetEntityMatrix(entity, true);
    const mAABB aabb = const_cast<Mesh*>(mesh)->GetAABB();
    min = aabb.min;
    max = aabb.max;
    return true;
  }

  const glm::vec3 scale = glm::abs(transform->GetScale());
  glm::vec3 half(0.0f);
  if (const auto* box = reg.try_get<BoxCollider>(entity)) {
    half = glm::abs(box->size * scale) * 0.5f;
    model = GetEntityMatrix(entity, false);
    min = -half;
    max = half;
    return true;
  }
  if (const auto* sphere = reg.try_get<SphereCollider>(entity)) {
    half = glm::vec3(sphere->radius * std::max({scale.x, scale.y, scale.z}));
    model = GetEntityMatrix(entity, false);
    min = -half;
    max = half;
    return true;
  }
  if (const auto* capsule = reg.try_get<CapsuleCollider>(entity)) {
    const float radius = capsule->radius * std::max(scale.x, scale.z);
    half = glm::vec3(radius, std::max(capsule->height * scale.y * 0.5f, radius),
                     radius);
    model = GetEntityMatrix(entity, false);
    min = -half;
    max = half;
    return true;
  }
  if (const auto* cylinder = reg.try_get<CylinderCollider>(entity)) {
    const float radius = cylinder->radius * std::max(scale.x, scale.z);
    half = glm::vec3(radius, cylinder->height * scale.y * 0.5f, radius);
    model = GetEntityMatrix(entity, false);
    min = -half;
    max = half;
    return true;
  }

  if (const auto* render = reg.try_get<RenderMesh>(entity)) {
    glm::vec3 rmin = render->bounds_min;
    glm::vec3 rmax = render->bounds_max;
    if (glm::any(glm::lessThan(rmax, rmin))) {
      // Compute bounds lazily if not computed yet.
      auto* mutable_render = const_cast<RenderMesh*>(render);
      mutable_render->ComputeBounds();
      rmin = mutable_render->bounds_min;
      rmax = mutable_render->bounds_max;
    }
    if (glm::any(glm::lessThan(rmax, rmin))) return false;
    min = rmin;
    max = rmax;
    model = GetEntityMatrix(entity, true);
    return true;
  }

  return false;
}

bool HostMapScene::GetEntityWorldBounds(kEntityId entity,
                                        NodeWorldBounds& out) const {
  glm::mat4 model(1.0f);
  glm::vec3 min(0.0f);
  glm::vec3 max(0.0f);
  if (!GetEntityLocalBounds(entity, model, min, max)) return false;
  if (glm::any(glm::lessThan(max, min))) return false;

  NodeWorldBounds result;
  result.model = model;
  result.local_min = min;
  result.local_max = max;
  result.world_min = glm::vec3(std::numeric_limits<float>::max());
  result.world_max = glm::vec3(std::numeric_limits<float>::lowest());
  for (int i = 0; i < 8; ++i) {
    const glm::vec3 corner((i & 1) ? max.x : min.x, (i & 2) ? max.y : min.y,
                           (i & 4) ? max.z : min.z);
    const glm::vec3 world(model * glm::vec4(corner, 1.0f));
    result.world_min = glm::min(result.world_min, world);
    result.world_max = glm::max(result.world_max, world);
  }
  out = result;
  return true;
}

bool HostMapScene::GetNodeWorldBounds(uint64_t uid,
                                      NodeWorldBounds& out) const {
  return GetEntityWorldBounds(GetEntityForNode(uid), out);
}

nlohmann::json HostMapScene::QueryNodeBounds(
    const std::vector<uint64_t>& uids) const {
  nlohmann::json arr = nlohmann::json::array();

  auto emit_uid = [&](uint64_t uid) {
    NodeWorldBounds b;
    if (GetNodeWorldBounds(uid, b)) {
      arr.push_back(nlohmann::json{
          {"uid", uid},
          {"min", Vec3ToJson(b.world_min)},
          {"max", Vec3ToJson(b.world_max)},
          {"local_min", Vec3ToJson(b.local_min)},
          {"local_max", Vec3ToJson(b.local_max)},
          {"valid", true},
      });
    } else {
      arr.push_back(nlohmann::json{
          {"uid", uid},
          {"min", nlohmann::json::array({0.0f, 0.0f, 0.0f})},
          {"max", nlohmann::json::array({0.0f, 0.0f, 0.0f})},
          {"valid", false},
      });
    }
  };

  if (uids.empty()) {
    map_.Visit([&](const MapNode& node) {
      if (!node.IsRoot()) emit_uid(node.uid);
    });
  } else {
    for (uint64_t uid : uids) emit_uid(uid);
  }
  return arr;
}

nlohmann::json HostMapScene::PollAsyncModelBounds() {
  if (!PollModelPreload()) {
    return nlohmann::json::array();
  }
  // Newly loaded models became available; rebuild entities and report bounds.
  SyncFromMap(map_);
  ApplySelectionHighlight();
  return QueryNodeBounds({});
}

std::optional<RaycastHit> HostMapScene::Raycast(
    const glm::vec3& origin, const glm::vec3& dir, float max_distance,
    const std::unordered_set<uint64_t>& exclude_uids) const {
  const float dir_len = glm::length(dir);
  if (dir_len < 1e-6f) return std::nullopt;
  const glm::vec3 ray_dir = dir / dir_len;

  std::optional<RaycastHit> best;
  const auto& reg = GetRegistry();

  map_.Visit([&](const MapNode& node) {
    if (node.IsRoot()) return;
    if (exclude_uids.contains(node.uid)) return;

    const kEntityId entity = GetEntityForNode(node.uid);
    if (entity == entt::null || !reg.valid(entity)) return;
    if (const auto* info = reg.try_get<NodeInfo>(entity)) {
      if (!info->active_in_hierarchy) return;
    }

    NodeWorldBounds bounds;
    if (!GetEntityWorldBounds(entity, bounds)) return;

    glm::vec3 bmin = bounds.local_min;
    glm::vec3 bmax = bounds.local_max;
    for (int i = 0; i < 3; ++i) {
      if (bmax[i] - bmin[i] < 1e-4f) {
        bmin[i] -= 1e-3f;
        bmax[i] += 1e-3f;
      }
    }

    const glm::mat4 inv_model = glm::inverse(bounds.model);
    const glm::vec3 local_origin(inv_model * glm::vec4(origin, 1.0f));
    const glm::vec3 local_dir(inv_model * glm::vec4(ray_dir, 0.0f));

    const auto box_hit = IntersectRayBox(local_origin, local_dir, bmin, bmax);
    if (!box_hit || box_hit->t < 0.0f || box_hit->t > max_distance) return;

    float hit_t = box_hit->t;
    glm::vec3 world_normal = glm::normalize(
        glm::transpose(glm::inverse(glm::mat3(bounds.model))) *
        box_hit->normal);

    // Refine against exact RenderMesh triangles when CPU geometry is present
    // and reasonably sized, so curved/non-box meshes hit exact surfaces.
    if (const auto* rm = reg.try_get<RenderMesh>(entity);
        rm && rm->visible && !rm->draws.empty()) {
      const auto* pose = rm->pose_entity != entt::null
                             ? reg.try_get<ModelPose>(rm->pose_entity)
                             : nullptr;
      const glm::mat4 entity_world = GetEntityMatrix(entity, true);
      bool tested_any_tri = false;
      bool hit_tri = false;
      float best_tri_t = max_distance;
      glm::vec3 best_tri_normal(0.0f, 1.0f, 0.0f);

      for (const RenderDraw& draw : rm->draws) {
        if (!draw.visible || !draw.geometry) continue;
        const auto& verts = draw.geometry->vertices;
        const auto& indices = draw.geometry->indices;
        if (verts.empty() || indices.size() < 3) continue;
        // Skip ultra-dense multi-million-triangle meshes to keep interactive
        // raycasts fast; OBB slab hit already handles them.
        if (indices.size() > 300000u) continue;
        tested_any_tri = true;

        const glm::mat4 draw_world = entity_world * rm->DrawMatrix(draw, pose);
        const glm::mat4 inv_draw = glm::inverse(draw_world);
        const glm::vec3 d_origin(inv_draw * glm::vec4(origin, 1.0f));
        const glm::vec3 d_dir(inv_draw * glm::vec4(ray_dir, 0.0f));
        const glm::mat3 norm_mat =
            glm::transpose(glm::inverse(glm::mat3(draw_world)));

        for (size_t i = 0; i + 2 < indices.size(); i += 3) {
          const uint32_t i0 = indices[i];
          const uint32_t i1 = indices[i + 1];
          const uint32_t i2 = indices[i + 2];
          if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size()) {
            continue;
          }
          glm::vec3 local_n(0.0f);
          if (auto t = IntersectRayTriangle(d_origin, d_dir, verts[i0].position,
                                            verts[i1].position,
                                            verts[i2].position, local_n)) {
            if (*t >= 0.0f && *t < best_tri_t) {
              best_tri_t = *t;
              best_tri_normal = glm::normalize(norm_mat * local_n);
              hit_tri = true;
            }
          }
        }
      }

      if (tested_any_tri) {
        if (!hit_tri) return;
        hit_t = best_tri_t;
        world_normal = best_tri_normal;
      }
    }

    if (!best || hit_t < best->distance) {
      RaycastHit h;
      h.uid = node.uid;
      h.distance = hit_t;
      h.point = origin + ray_dir * hit_t;
      h.normal = world_normal;
      best = h;
    }
  });

  return best;
}

PickResult HostMapScene::PickAt(float x, float y, float width,
                                float height) const {
  const float w = std::max(width, 1.0f);
  const float h = std::max(height, 1.0f);
  const glm::vec2 mouse(x, y);
  glm::vec3 ray_origin(0.0f);
  glm::vec3 ray_dir(0.0f, 0.0f, -1.0f);
  ScreenRay(main_camera_, mouse, w, h, ray_origin, ray_dir);

  const glm::mat4 vp = GetViewProjection(main_camera_, w, h);
  auto world_to_screen = [&](const glm::vec3& world, glm::vec2& pixel) -> bool {
    const glm::vec4 clip = vp * glm::vec4(world, 1.0f);
    if (clip.w <= 1e-6f) return false;
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    pixel = glm::vec2((ndc.x + 1.0f) * 0.5f * w, (1.0f - ndc.y) * 0.5f * h);
    return true;
  };

  enum Tier { kBounds = 0, kMarker = 1, kCameraFrame = 2 };
  PickResult best;
  int best_tier = std::numeric_limits<int>::max();
  float best_dist = std::numeric_limits<float>::max();
  float best_size = std::numeric_limits<float>::max();

  auto consider = [&](uint64_t uid, Tier tier, float dist, float size,
                      const glm::vec3& hit_pt) {
    bool better = static_cast<int>(tier) < best_tier;
    if (static_cast<int>(tier) == best_tier) {
      const float tol = 1e-4f * std::max(1.0f, std::abs(best_dist));
      if (dist < best_dist - tol) {
        better = true;
      } else if (std::abs(dist - best_dist) <= tol) {
        better = size < best_size;
      }
    }
    if (better) {
      best.uid = uid;
      best.distance = dist;
      best.point = hit_pt;
      best_tier = static_cast<int>(tier);
      best_dist = dist;
      best_size = size;
    }
  };

  const auto& reg = GetRegistry();
  map_.Visit([&](const MapNode& node) {
    if (node.IsRoot()) return;
    const kEntityId entity = GetEntityForNode(node.uid);
    if (entity == entt::null || !reg.valid(entity)) return;
    if (const auto* info = reg.try_get<NodeInfo>(entity)) {
      if (!info->active_in_hierarchy) return;
    }
    const auto* transform = reg.try_get<Transform>(entity);
    if (!transform) return;
    const glm::vec3 pos = transform->GetPosition();

    NodeWorldBounds bounds;
    if (GetEntityWorldBounds(entity, bounds)) {
      glm::vec3 bmin = bounds.local_min;
      glm::vec3 bmax = bounds.local_max;
      for (int i = 0; i < 3; ++i) {
        if (bmax[i] - bmin[i] < 1e-4f) {
          bmin[i] -= 1e-3f;
          bmax[i] += 1e-3f;
        }
      }
      const glm::mat4 inv = glm::inverse(bounds.model);
      const glm::vec3 lo(inv * glm::vec4(ray_origin, 1.0f));
      const glm::vec3 ld(inv * glm::vec4(ray_dir, 0.0f));
      if (auto hit = IntersectRayBox(lo, ld, bmin, bmax)) {
        const glm::vec3 extent =
            glm::abs(glm::vec3(bounds.model * glm::vec4(bmax - bmin, 0.0f)));
        const float size = std::max(extent.x, 1e-3f) *
                           std::max(extent.y, 1e-3f) *
                           std::max(extent.z, 1e-3f);
        consider(node.uid, kBounds, hit->t, size,
                 ray_origin + ray_dir * hit->t);
      }
      return;
    }

    // Fallback for camera frame or empty marker nodes.
    if (const auto* cam_comp = reg.try_get<CameraComponent>(entity);
        cam_comp && cam_comp->fit_height > 0.0f) {
      const float half_h = cam_comp->fit_height * 0.5f;
      const float half_w = half_h * (w / h);
      const glm::vec3 c(pos.x, pos.y, 0.0f);
      const glm::vec3 corners[4] = {
          c + glm::vec3(-half_w, -half_h, 0.0f),
          c + glm::vec3(half_w, -half_h, 0.0f),
          c + glm::vec3(half_w, half_h, 0.0f),
          c + glm::vec3(-half_w, half_h, 0.0f),
      };
      glm::vec2 proj[4];
      bool ok = true;
      for (int i = 0; i < 4; ++i) ok &= world_to_screen(corners[i], proj[i]);
      if (ok) {
        float min_d = std::numeric_limits<float>::max();
        for (int i = 0; i < 4; ++i) {
          min_d = std::min(min_d,
                           DistanceToSegment2D(mouse, proj[i], proj[(i + 1) % 4]));
        }
        if (min_d < kPickRadiusPixels) {
          consider(node.uid, kCameraFrame, min_d, 0.0f, pos);
          return;
        }
      }
    }

    glm::vec2 screen(0.0f);
    if (world_to_screen(pos, screen)) {
      const float dist = glm::length(mouse - screen);
      if (dist < kPickRadiusPixels * 1.8f) {
        consider(node.uid, kMarker, dist, 0.0f, pos);
      }
    }
  });

  return best;
}

bool HostMapScene::InspectAsset(const std::string& res_path,
                                nlohmann::json& out_metadata,
                                std::string& out_error) const {
  auto project = GetProject();
  if (!project) {
    out_error = "no project root configured (call SetProjectRoot first)";
    return false;
  }
  std::string json_str;
  if (!Mercury::introspection::InspectAsset(*project, res_path, &json_str,
                                            &out_error)) {
    if (out_error.empty()) out_error = "InspectAsset failed for " + res_path;
    return false;
  }
  auto parsed = nlohmann::json::parse(json_str, nullptr, false);
  if (parsed.is_discarded()) {
    out_error = "InspectAsset returned invalid JSON";
    return false;
  }
  out_metadata = std::move(parsed);
  return true;
}

bool HostMapScene::BakeLightProbes(
    const nlohmann::json& params,
    const std::function<void(const std::string&, float, uint64_t)>& progress_cb,
    BakeProbesSummary& out_summary, std::string& out_error) {
  out_summary = BakeProbesSummary{};

  GIBakeSettings settings;
  if (params.is_object()) {
    if (params.contains("min_spacing") && params["min_spacing"].is_number()) {
      settings.min_spacing = std::max(params["min_spacing"].get<float>(), 0.1f);
    }
    if (params.contains("max_bricks") &&
        params["max_bricks"].is_number_unsigned()) {
      settings.max_bricks =
          std::clamp(params["max_bricks"].get<uint32_t>(), 1u, 100000u);
    }
    if (params.contains("rays_per_probe") &&
        params["rays_per_probe"].is_number_unsigned()) {
      settings.rays_per_probe =
          std::clamp(params["rays_per_probe"].get<uint32_t>(), 16u, 4096u);
    }
    if (params.contains("bounces") && params["bounces"].is_number_integer()) {
      settings.bounces = std::clamp(params["bounces"].get<int>(), 0, 8);
    }
    if (params.contains("fit_density") && params["fit_density"].is_number()) {
      settings.fit_density = std::max(params["fit_density"].get<float>(), 0.5f);
    }
    if (params.contains("fit_rays") && params["fit_rays"].is_number_integer()) {
      settings.fit_rays = std::clamp(params["fit_rays"].get<int>(), 8, 2048);
    }
  }

  if (progress_cb) progress_cb("collecting", 0.1f, 0);

  GISky sky;
  sky.zenith = GetLighting().ambient;
  sky.ground = GetLighting().ambient_ground;
  sky.scale = 1.0f;

  GIBakeScene bake_scene = GIBakeScene::Collect(*this, sky);
  if (bake_scene.TriangleCount() == 0) {
    if (progress_cb) progress_cb("complete", 1.0f, 0);
    out_summary.probes_count = 0;
    out_summary.brick_count = 0;
    out_summary.cells = glm::ivec3(0);
    out_summary.cooked_bytes.clear();
    return true;
  }

  if (progress_cb) progress_cb("tracing", 0.35f, 0);

  GIVolumeData volume;
  if (!bake_scene.Bake(settings, &volume, &out_error)) {
    if (out_error.empty()) out_error = "GIBakeScene::Bake failed";
    return false;
  }
  volume.scene_hash = ComputeGISceneHash(*this);

  const uint64_t probes_count =
      static_cast<uint64_t>(volume.brick_count) *
      static_cast<uint64_t>(GIVolumeData::kBrickProbes);
  if (progress_cb) progress_cb("compressing", 0.85f, probes_count);

  if (!SerializeGIVolumeInMemory(volume, out_summary.cooked_bytes, &out_error)) {
    return false;
  }

  if (params.is_object() && params.contains("save_path") &&
      params["save_path"].is_string()) {
    const std::string save_path = params["save_path"].get<std::string>();
    if (!save_path.empty()) {
      fs::path target(save_path);
      if (save_path.rfind("res://", 0) == 0 && GetProject()) {
        target = GetProject()->Resolve(save_path);
      }
      if (!target.empty()) {
        std::string save_err;
        SaveGIVolume(target.string(), volume, &save_err);
      }
    }
  }

  out_summary.probes_count = probes_count;
  out_summary.brick_count = volume.brick_count;
  out_summary.cells = volume.cells;

  if (progress_cb) progress_cb("complete", 1.0f, probes_count);
  return true;
}

}  // namespace Mercury::runtime_host
