// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_HOST_SCENE_H
#define MERCURY_RUNTIME_HOST_HOST_SCENE_H

#include <cstdint>
#include <filesystem>
#include <functional>
#include <glm/glm.hpp>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "project/map.h"
#include "project/project.h"
#include "scene/map_scene.h"

namespace Mercury::runtime_host {

struct ViewportCameraState {
  bool view_2d = false;
  bool orthographic = false;
  float ortho_size = 10.0f;
  glm::vec3 target{0.0f, 0.0f, 0.0f};
  glm::vec3 position{0.0f, 4.0f, 8.0f};
  bool has_explicit_position = false;
  float distance = 10.0f;
  float yaw = 35.0f;
  float pitch = -25.0f;
  float fov = 60.0f;
  float near_clip = 0.05f;
  float far_clip = 2000.0f;

  bool has_explicit_view = false;
  glm::mat4 explicit_view{1.0f};
  bool has_explicit_proj = false;
  glm::mat4 explicit_proj{1.0f};

  std::string render_mode = "lit";  // "lit" | "wireframe" | "unlit"
  bool lighting_enabled = true;
  bool grid_enabled = true;
  bool skybox_enabled = true;
  bool has_explicit_background = false;
  glm::vec4 background{0.11f, 0.12f, 0.15f, 1.0f};
  uint64_t camera_entity_uid = 0;

  glm::vec3 Forward() const;
  glm::vec3 EyePosition() const;
};

struct NodeWorldBounds {
  glm::mat4 model{1.0f};
  glm::vec3 local_min{0.0f};
  glm::vec3 local_max{0.0f};
  glm::vec3 world_min{0.0f};
  glm::vec3 world_max{0.0f};
};

struct RaycastHit {
  uint64_t uid = 0;
  glm::vec3 point{0.0f};
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
  float distance = 0.0f;
};

struct PickResult {
  std::optional<uint64_t> uid;
  float distance = 0.0f;
  glm::vec3 point{0.0f};
};

struct DeltaSummary {
  uint64_t added = 0;
  uint64_t updated = 0;
  uint64_t removed = 0;
  uint64_t transforms = 0;
  uint64_t node_count = 0;
  bool fast_path = false;
};

struct BakeProbesSummary {
  uint64_t probes_count = 0;
  uint32_t brick_count = 0;
  glm::ivec3 cells{0};
  std::vector<uint8_t> cooked_bytes;
};

// Edit-mode MapScene mirror hosted inside mercury_runtime_host.
class HostMapScene : public MapScene {
 public:
  HostMapScene();
  ~HostMapScene() override;

  // MapScene / GameScene overrides.
  void OnStart() override;
  void OnFrame(double delta_t) override;
  void OnTick(double /*delta_t*/) override {}
  void SimulatePhysics(int /*steps*/) override {}
  RenderSettings GetRenderSettings() const override;
  std::vector<RenderCamera> GetRenderCameras(float width,
                                             float height) override;

  // Project context.
  bool SetProjectRoot(const std::string& project_root,
                      const std::string& cooked_profile,
                      std::string& out_project_name, bool& out_has_mproj,
                      std::string& out_error);
  const std::string& CookedProfile() const { return cooked_profile_; }
  const std::filesystem::path& ProjectRootPath() const { return project_root_; }

  // Scene mirror (in-memory FlatBuffers + incremental deltas).
  bool LoadCookedMap(std::span<const uint8_t> flatbuf_bytes,
                     const std::string& map_path, uint64_t& out_node_count,
                     uint64_t& out_root_uid, std::string& out_error);
  bool ApplySceneDelta(const nlohmann::json& params, DeltaSummary& out_summary,
                       std::string& out_error);
  bool SetSelectedUid(uint64_t uid);
  uint64_t SelectedUid() const { return selected_uid_; }

  // Hot-reload cooked asset bytes in memory (zero disk I/O).
  bool ReloadCookedAsset(const std::string& res_path,
                         std::span<const uint8_t> data, std::string& out_kind,
                         uint64_t& out_reloaded_count, std::string& out_error);

  // Camera state & projection helpers.
  void ApplyCameraParams(const nlohmann::json& params,
                         ViewportCameraState& target_cam) const;
  ViewportCameraState& MainCamera() { return main_camera_; }
  const ViewportCameraState& MainCamera() const { return main_camera_; }
  ViewportCameraState& PreviewCameraState() { return preview_camera_; }
  const ViewportCameraState& PreviewCameraState() const {
    return preview_camera_;
  }
  void SetMainCamera(const ViewportCameraState& state);
  void SyncDefaultCameraEntity();

  RenderCamera BuildRenderCamera(const ViewportCameraState& state, float width,
                                 float height) const;
  std::optional<RenderCamera> BuildPreviewEntityCamera(uint64_t camera_uid,
                                                       float width,
                                                       float height) const;
  glm::mat4 GetViewProjection(const ViewportCameraState& state, float width,
                              float height) const;
  void ScreenRay(const ViewportCameraState& state, glm::vec2 pixel, float width,
                 float height, glm::vec3& out_origin,
                 glm::vec3& out_dir) const;

  // Spatial queries.
  bool GetEntityWorldBounds(kEntityId entity, NodeWorldBounds& out) const;
  bool GetNodeWorldBounds(uint64_t uid, NodeWorldBounds& out) const;
  nlohmann::json QueryNodeBounds(const std::vector<uint64_t>& uids) const;
  // Polls background model preloader; returns newly updated bounds entries
  // (empty if no models finished loading since the last poll).
  nlohmann::json PollAsyncModelBounds();

  std::optional<RaycastHit> Raycast(
      const glm::vec3& origin, const glm::vec3& dir, float max_distance,
      const std::unordered_set<uint64_t>& exclude_uids) const;
  PickResult PickAt(float x, float y, float width, float height) const;

  // Asset inspection & GI baking.
  bool InspectAsset(const std::string& res_path, nlohmann::json& out_metadata,
                    std::string& out_error) const;
  bool BakeLightProbes(
      const nlohmann::json& params,
      const std::function<void(const std::string& stage, float progress,
                               uint64_t probes_count)>& progress_cb,
      BakeProbesSummary& out_summary, std::string& out_error);

  const Map& GetMap() const { return map_; }
  Map& GetMap() { return map_; }

 private:
  glm::mat4 GetEntityMatrix(kEntityId entity, bool with_scale) const;
  bool GetEntityLocalBounds(kEntityId entity, glm::mat4& model, glm::vec3& min,
                            glm::vec3& max) const;
  void ApplySelectionHighlight();

  Map map_;
  std::string current_map_path_;
  std::filesystem::path project_root_;
  std::string cooked_profile_ = "desktop";
  uint64_t selected_uid_ = 0;

  ViewportCameraState main_camera_;
  ViewportCameraState preview_camera_;
};

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_HOST_SCENE_H
