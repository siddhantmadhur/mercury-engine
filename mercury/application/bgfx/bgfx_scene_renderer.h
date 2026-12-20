// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_SCENE_RENDERER_H
#define MERCURY_APPLICATION_BGFX_SCENE_RENDERER_H

#include <bgfx/bgfx.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "application/bgfx/bgfx_resource_cache.h"
#include "application/bgfx/bgfx_shader_library.h"
#include "properties/render_mesh.h"
#include "scene/scene.h"

namespace Mercury::gfx {

// Whether `world` turns triangle winding around (an odd number of negative
// scales). Draws under it need BGFX_STATE_FRONT_CCW flipped.
bool IsMirrored(const glm::mat4& world);

struct FrustumPlanes {
  glm::vec4 planes[6]{};      // xyz normal (inward), w distance
  glm::vec4 abs_planes[6]{};  // |nx|, |ny|, |nz|, 0 for branchless AABB test
  static FrustumPlanes FromViewProj(const glm::mat4& vp);
  bool IntersectsAabb(const glm::vec3& bmin, const glm::vec3& bmax) const;
  bool IntersectsSphere(const glm::vec3& center, float radius) const;
};

struct MaterialSnapshot {
  glm::vec4 base_color{1.0f};  // linear RGBA
  glm::vec4 uv_transform{1.0f, 1.0f, 0.0f, 0.0f};
  glm::vec4 pbr_params{0.0f, 0.5f, 0.5f,
                       1.0f};                  // metallic, rough, refl, nscale
  glm::vec4 emissive{0.0f, 0.0f, 0.0f, 1.0f};  // rgb, ao_strength
  glm::vec4 transmission{0.0f, 1.5f, 0.0f, 0.0f};
  glm::vec4 transmission_color{1.0f, 1.0f, 1.0f, 0.5f};
  glm::vec4 layer{0.0f};  // kind (layers.sh) and its values

  bgfx::TextureHandle tex_base = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle tex_normal = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle tex_orm = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle tex_emissive = BGFX_INVALID_HANDLE;
  bool transparent = false;
  bool alpha_masked = false;
  bool double_sided = false;
  bool unlit = false;
  bool additive = false;
  bool sdf_text = false;
  bool transmissive = false;
  uint64_t hash = 0;
};

struct DrawCommand {
  const GpuMesh* mesh = nullptr;
  uint32_t start_index = 0;
  uint32_t index_count = 0;
  const glm::mat4* world = nullptr;
  const glm::mat4* motion = nullptr;  // prev_world * inverse(world)
  glm::vec3 world_min{0.0f};
  glm::vec3 world_max{0.0f};
  const MaterialSnapshot* mat = nullptr;
  const std::vector<glm::mat4>* bones = nullptr;
  uint32_t rendering_layers = 1;
  uint16_t blend_order = 16384;
  bool cast_shadows = true;
  bool is_mirrored = false;
  float view_depth = 0.0f;
  uint64_t sort_key = 0;
};

struct InstancedBatch {
  const GpuMesh* mesh = nullptr;
  uint32_t start_index = 0;
  uint32_t index_count = 0;
  const MaterialSnapshot* mat = nullptr;
  uint32_t instance_offset = 0;
  uint32_t instance_count = 0;
  glm::vec3 bounds_min{0.0f};
  glm::vec3 bounds_max{0.0f};
  uint64_t sort_key = 0;
};

struct CulledRenderLists {
  std::vector<InstancedBatch> opaque_batches;
  std::vector<glm::mat4> batch_worlds;
  std::vector<glm::vec4> batch_motions;
  // Depth-only instanced batches (solid opaque draws grouped by mesh +
  // double_sided, ignoring material — cuts Z-Prepass draw calls massively when
  // materials are unique).
  std::vector<InstancedBatch> depth_batches;
  std::vector<glm::mat4> depth_worlds;
  std::vector<glm::vec4> depth_motions;
  std::vector<DrawCommand> opaque_single;  // skinned or unique draws
  std::vector<DrawCommand> transparent_draws;
  std::vector<DrawCommand> transmissive_draws;
  std::vector<DrawCommand> outline_draws;
  uint32_t total_candidates = 0;
  uint32_t culled_count = 0;

  void Clear() {
    opaque_batches.clear();
    batch_worlds.clear();
    batch_motions.clear();
    depth_batches.clear();
    depth_worlds.clear();
    depth_motions.clear();
    opaque_single.clear();
    transparent_draws.clear();
    transmissive_draws.clear();
    outline_draws.clear();
    total_candidates = 0;
    culled_count = 0;
  }
};

// Synchronizes GameScene entities, materials, lighting, IBL, 3D GI,
// LightProbes, CSM shadows, frustum/cluster culling, and auto-instancing for
// BGFX.
class BgfxSceneRenderer {
 public:
  BgfxSceneRenderer() = default;
  ~BgfxSceneRenderer();

  bool Init(BgfxShaderLibrary* shaders, BgfxResourceCache* resources);
  void Shutdown();

  void SetEditorFastMode(bool enabled) { editor_fast_mode_ = enabled; }
  bool EditorFastMode() const { return editor_fast_mode_; }
  void SetRenderTextures(
      const std::unordered_map<std::string, bgfx::TextureHandle>& textures);
  void SetProbeBackground(const glm::vec4& srgb);
  void InvalidateProbe() { scene_revision_++; }
  void SetShowSkyPanorama(bool show) { show_sky_panorama_ = show; }

  void SyncScene(GameScene& game);

  // Light is baked on other threads while the game runs. Captures and
  // benchmarks wait for it instead, so that every run shows the same thing.
  void SetWaitForGI(bool wait) { wait_for_gi_ = wait; }
  bool IsBakingGI() const { return gi_job_.valid(); }

  // Frustum + cluster AABB culling and auto-instancing (zero-alloc reuse).
  void BuildRenderListsInto(CulledRenderLists& out, const RenderCamera& cam,
                            uint32_t culling_mask, bool for_shadows = false,
                            bool allow_instancing = true,
                            float cull_sphere_radius = 0.0f) const;
  // Builds material-agnostic solid opaque batches for Z-Prepass.
  void BuildDepthBatches(CulledRenderLists& lists) const;
  CulledRenderLists BuildRenderLists(const RenderCamera& cam,
                                     uint32_t culling_mask,
                                     bool for_shadows = false,
                                     bool allow_instancing = true) const;

  // Renders 4 texel-snapped Cascaded Shadow Maps into the shadow atlas.
  void RenderShadows(bgfx::ViewId base_view, const RenderCamera& main_cam);

  // Uniform upload granularity so compute/helper passes skip unused light,
  // shadow, and reflection uniforms.
  enum class UniformTier : uint8_t { kCameraOnly, kFull };
  void BindClipParamsOnly(float far_clip = 1.0f) const;

  // Uploads per-frame lighting, shadow, GI, fog, and IBL uniforms to `view`.
  void BindFrameAndLightingUniforms(
      const RenderCamera& cam, const RenderSettings& settings,
      const glm::mat4& prev_view_proj, uint32_t width, uint32_t height,
      bool use_clustered, float cluster_z_far,
      UniformTier tier = UniformTier::kFull) const;

  // Submits a single draw command using the provided program & state.
  // How much of a material a pass reads. Depth-only passes need no more than an
  // alpha cutoff does, which is nothing at all for solid surfaces.
  enum class MaterialUse { kShaded, kDepth };
  void SubmitDraw(bgfx::ViewId view, bgfx::ProgramHandle prog,
                  const DrawCommand& draw, uint64_t state,
                  bgfx::TextureHandle refraction_tex = BGFX_INVALID_HANDLE,
                  MaterialUse use = MaterialUse::kShaded) const;
  void SubmitDrawWithMaterial(
      bgfx::ViewId view, bgfx::ProgramHandle prog, const DrawCommand& draw,
      const MaterialSnapshot& mat, uint64_t state,
      bgfx::TextureHandle refraction_tex = BGFX_INVALID_HANDLE,
      MaterialUse use = MaterialUse::kShaded) const;
  void SubmitRawDraw(bgfx::ViewId view, bgfx::ProgramHandle prog,
                     const GpuMesh* mesh, uint32_t start_index,
                     uint32_t index_count, const glm::mat4& world,
                     const glm::mat4* motion, const MaterialSnapshot& mat,
                     uint64_t state,
                     MaterialUse use = MaterialUse::kShaded) const;

  // Submits an auto-instanced batch using an InstanceDataBuffer.
  void SubmitInstancedBatch(bgfx::ViewId view, bgfx::ProgramHandle prog,
                            const CulledRenderLists& lists,
                            const InstancedBatch& batch, uint64_t state,
                            MaterialUse use = MaterialUse::kShaded) const;
  void SubmitDepthBatch(bgfx::ViewId view, bgfx::ProgramHandle prog,
                        const CulledRenderLists& lists,
                        const InstancedBatch& batch, uint64_t state) const;

  // Binds as many of a batch's instances from `offset` on as fit, and returns
  // how many that is.
  static uint32_t BindInstances(const CulledRenderLists& lists,
                                const InstancedBatch& batch, uint32_t offset);
  static uint32_t BindDepthInstances(const CulledRenderLists& lists,
                                     const InstancedBatch& batch,
                                     uint32_t offset);

  // Sub-pixel jitter (NDC) and frame index of a temporally accumulated view;
  // zeros for one without TAA.
  void SetTemporal(const glm::vec2& jitter, float frame) {
    temporal_ = glm::vec4(jitter, 0.0f, frame);
  }

  // Strength of the light the deferred pipeline found on screen; 0 without it.
  void SetScreenLight(float strength) { screen_light_ = strength; }

  // Helper to apply material uniforms & textures for a MaterialSnapshot.
  void BindDepthMaterial(const MaterialSnapshot& mat) const;
  void BindMaterial(
      const MaterialSnapshot& mat,
      bgfx::TextureHandle refraction_tex = BGFX_INVALID_HANDLE) const;

  // Fills the view behind everything drawn so far with the sky panorama, or
  // with the sRGB `background` color.
  void SubmitSky(bgfx::ViewId view, bgfx::ProgramHandle prog,
                 const glm::vec4& background, bool panorama) const;

  // Draws the scene's flames into `view`, which holds the lit scene.
  uint32_t SubmitFlames(bgfx::ViewId view, const RenderCamera& cam) const;
  bool HasFlames() const { return !lighting_.flames.empty(); }

  // Updates light_data_tex_ (256x3 RGBA32F) for desktop clustered culling.
  void EnsureLightDataTexture();
  bgfx::TextureHandle LightDataTexture() const { return light_data_tex_; }
  bgfx::TextureHandle ShadowAtlasTexture() const {
    return bgfx::isValid(shadow_atlas_) ? shadow_atlas_ : no_shadow_;
  }
  bgfx::TextureHandle LocalShadowTexture() const;

  bool BakeProbesNow(GameScene& game, int override_bounces,
                     int override_capture_size,
                     RenderHost::LightProbeBakeResult* out, std::string* why);
  bool BakeSceneGINow(GameScene& game, const std::string& save_path,
                      RenderHost::GIBakeResult* out, std::string* why);

  struct ExtendedStats {
    uint32_t draw_calls = 0;
    uint32_t culled_draws = 0;
    uint32_t instanced_batches = 0;
  };
  void SetLastFrameDrawStats(const ExtendedStats& ext) { ext_stats_ = ext; }
  RenderHost::RenderStats GetStats() const;
  ExtendedStats GetExtendedStats() const { return ext_stats_; }

  bool HasSkyPanorama() const { return show_sky_panorama_ && sky_ibl_.valid; }
  const IblEnvironment& ActiveIbl() const {
    return probe_ibl_.valid ? probe_ibl_ : sky_ibl_;
  }
  const IblEnvironment& SkyIbl() const { return sky_ibl_; }
  bool HasProbe() const { return probe_ibl_.valid; }
  // Whether baked light is in use, and how many reflection probes came with it.
  bool HasBakedGI() const { return gi_active_; }
  size_t ReflectionProbeCount() const { return reflections_ready_; }
  uint32_t ProbeCaptureCount() const { return probe_captures_; }
  const SceneLighting& CurrentLighting() const { return lighting_; }
  const RenderSettings& CurrentSettings() const { return settings_; }

 private:
  struct WorldAabb {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
  };

  struct DrawProxy {
    const GpuMesh* mesh = nullptr;
    int material_index = 0;
    int node = -1;
    glm::mat4 local{1.0f};
    glm::mat4 prev_local{1.0f};
    glm::mat4 world{1.0f};
    glm::mat4 prev_world{1.0f};
    glm::mat4 motion{1.0f};  // prev_world * inverse(world)
    glm::vec3 world_min{0.0f};
    glm::vec3 world_max{0.0f};
    glm::vec4 move_delta{0.0f};  // world[3] - prev_world[3]
    int skin = -1;
    bool visible = true;
    bool is_mirrored = false;
    bool world_dirty = true;
    std::vector<glm::mat4> skin_matrices;
    MaterialSnapshot mat;
    std::string render_texture;  // a camera's target drawn as the base color
  };

  struct EntityProxy {
    entt::entity entity = entt::null;
    std::vector<DrawProxy> draws;
    std::vector<MaterialSnapshot> materials;
    glm::mat4 world{1.0f};
    glm::mat4 prev_world{1.0f};
    glm::vec3 last_pos{0.0f};
    glm::quat last_rot{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 last_scale{1.0f};
    glm::vec3 bounds_min{0.0f};
    glm::vec3 bounds_max{0.0f};
    glm::vec3 world_min{0.0f};
    glm::vec3 world_max{0.0f};
    uint32_t structure_revision = 0;
    uint32_t revision = 0;
    uint32_t rendering_layers = 1;
    uint32_t layer_bit = 1;  // the node's layer, for Camera.culling_mask
    uint16_t blend_order = 16384;
    bool visible = true;
    bool cast_shadows = true;
    bool has_pose_or_node = false;
    bool has_skinned = false;
    bool has_render_texture = false;
    uint64_t seen_frame = 0;
    bool fresh = true;  // draws not placed yet, so nothing to compare with
  };

  struct SortEntry {
    uint64_t sort_key = 0;
    uint32_t proxy_idx = 0;
    uint32_t draw_idx = 0;
    int32_t cluster_idx = -1;  // -1 = whole mesh
    float view_depth = 0.0f;
  };

  MaterialSnapshot BuildMaterialSnapshot(const RenderMaterial& rm) const;
  void RebuildProxy(GameScene& game, entt::entity entity, const RenderMesh& rm,
                    const Transform& tr, EntityProxy& proxy);
  void SyncLightsAndSky(GameScene& game);
  void SyncGI(GameScene& game);
  void ClearGI();
  bool ApplyGI(GIVolumeData&& volume);
  GISky BakeSky(GameScene& game) const;
  GIBakeSettings BakeSettings() const;
  void CancelBake();
  // Starts a quick bake when the lights are no longer those of the last one.
  void FollowLights(GameScene& game);
  // Captures the baked volume's reflection probes, one per frame.
  void SyncReflections();
  // Renders what is seen from `center` into a filtered cubemap.
  bool CaptureRoom(const glm::vec3& center, uint16_t size, bool emission,
                   IblEnvironment* out, bool flush_frame = false);
  void SyncProbe(GameScene& game);
  bool CaptureProbe(const ProbeVolumeData& probe);
  bool EnsureProbeTargets(uint16_t size);
  void DestroyProbeTargets();

  // A bounding sphere that a shadow cascade covers.
  struct ShadowFit {
    glm::vec3 center{0.0f};
    float radius = 0.0f;
  };
  // A cascade as it was last drawn.
  struct CachedCascade {
    ShadowFit fit;
    uint64_t revision = 0;
    bool valid = false;
    bool fresh = false;  // good for this frame as it is
  };
  void MarkDirtyShadowAabb(const glm::vec3& bmin, const glm::vec3& bmax);
  void KeepShadowCascades(std::array<ShadowFit, 4>& fits,
                          uint32_t culling_mask);
  void RenderProbeShadows(bgfx::ViewId base_view, const glm::vec3& center);
  void RenderShadowCascades(bgfx::ViewId base_view,
                            const std::array<ShadowFit, 4>& fits,
                            float far_distance, uint32_t culling_mask);
  // Panorama texels to exposed scene units.
  float SkyScale() const;
  void EnsureShadowAtlas(uint16_t size);
  static bgfx::TextureHandle CreateShadowTexture(uint16_t size);
  void DrawShadowCasters(bgfx::ViewId view, const RenderCamera& cam,
                         uint32_t culling_mask,
                         float cull_sphere_radius = 0.0f) const;
  // Point and area light shadow maps, redrawn only when something changed.
  void RenderLocalShadows();
  void UploadLightData();
  void RefreshReflectionUniformCache();
  float PointShadowTile(size_t light) const;
  float PointFaceTangent() const;
  float AreaShadowTile(size_t light) const;
  // A light's brightness right now: torches waver.
  static float Flicker(const PointLightData& light);

  BgfxShaderLibrary* shaders_ = nullptr;
  BgfxResourceCache* resources_ = nullptr;

  // Compact 32-byte per-proxy culling record kept in lockstep with proxies_ so
  // frustum culling streams sequentially through L1 cache.
  struct CullProxy {
    glm::vec3 world_min{0.0f};
    uint32_t layer_bit = 1;
    glm::vec3 world_max{0.0f};
    uint32_t flags = 0;  // bit 0: visible, bit 1: cast_shadows, bit 2: outline
  };

  // Flat contiguous proxy storage for cache-friendly culling/sync iteration.
  std::vector<EntityProxy> proxies_;
  std::vector<CullProxy> cull_proxies_;
  std::unordered_map<entt::entity, uint32_t> proxy_index_;
  std::unordered_map<std::string, bgfx::TextureHandle> render_textures_;
  uint32_t render_texture_proxy_count_ = 0;
  bool has_animated_casters_ = false;
  bool probe_valid_last_ = false;

  // Reusable culling & sorting scratch buffers (zero per-frame heap allocs).
  mutable std::vector<SortEntry> sort_entries_;
  mutable std::vector<SortEntry> depth_sort_entries_;
  mutable CulledRenderLists shadow_lists_;
  mutable CulledRenderLists probe_lists_;

  // Dirty shadow caster tracking for surgical cascade & local-tile updates.
  std::vector<WorldAabb> dirty_shadow_aabbs_;
  bool dirty_all_shadows_ = true;
  uint64_t shadow_revision_ = 1;
  bool local_lights_changed_ = true;

  // Cached light upload buffer & dirty tracking.
  std::array<glm::vec4, 256 * 3> light_data_cpu_{};
  bool light_data_dirty_ = true;
  bool any_light_flickers_ = false;
  std::array<glm::vec4, 16> refl_center_cache_{};
  std::array<glm::vec4, 16> refl_box_min_cache_{};
  std::array<glm::vec4, 16> refl_box_max_cache_{};
  std::array<glm::vec4, 32> refl_luma_cache_{};
  float refl_luma_scale_cache_ = -1.0f;
  size_t refl_count_cache_ = 0;
  bool refl_cache_dirty_ = true;

  SceneLighting lighting_;
  RenderSettings settings_;

  // Skybox & IBL
  IblEnvironment sky_ibl_;
  IblEnvironment probe_ibl_;
  std::string skybox_path_;
  std::string skybox_failed_path_;
  uint64_t skybox_failed_revision_ = 0;
  uint64_t skybox_retry_frame_ = 0;
  bool procedural_sky_active_ = false;
  glm::vec3 procedural_sun_dir_{0.0f};
  glm::vec3 procedural_sun_color_{0.0f};
  bool show_sky_panorama_ = false;

  // Shadows (4-cascade 2x2 atlas)
  bgfx::TextureHandle shadow_atlas_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle shadow_fb_ = BGFX_INVALID_HANDLE;
  uint16_t shadow_atlas_size_ = 0;
  glm::mat4 shadow_view_projs_[4]{};
  // x = depth units per world unit, y = world size of a texel.
  glm::vec4 shadow_cascades_[4]{};
  float shadow_far_ = 120.0f;
  std::array<CachedCascade, 4> cascades_{};
  glm::vec3 cascade_light_{0.0f};
  uint32_t cascade_mask_ = 0;
  bgfx::TextureHandle no_shadow_ = BGFX_INVALID_HANDLE;
  bool shadows_active_ = false;

  // Point and area light shadows: a 4x4 grid of perspective maps
  // in one atlas. Area lights take the first tiles, one each, then point lights
  // six each. The grid grows with the number of lights; the tiles shrink.
  static constexpr size_t kMaxPointShadows = 40;
  static constexpr size_t kMaxAreaShadows = 8;
  static constexpr int kMaxLocalTiles =
      static_cast<int>(kMaxPointShadows * 6 + kMaxAreaShadows);
  bgfx::TextureHandle local_atlas_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle local_fb_ = BGFX_INVALID_HANDLE;
  uint16_t local_atlas_size_ = 0;
  int local_grid_ = 4;  // tiles in a row
  glm::mat4 local_view_projs_[kMaxAreaShadows]{};
  glm::vec4 local_params_[kMaxAreaShadows]{};
  std::array<float, kMaxPointShadows> point_tiles_{};
  std::array<float, kMaxAreaShadows> area_tiles_{};
  // Tiles still to redraw; a frame draws so many and leaves the rest.
  std::vector<uint8_t> local_dirty_;
  size_t local_cursor_ = 0;
  uint64_t local_shadow_revision_ = 0;

  // Point light data texture for clustered culling (256 x 3 RGBA32F)
  bgfx::TextureHandle light_data_tex_ = BGFX_INVALID_HANDLE;

  // Baked light. The texels live on the GPU only.
  GIVolumeData gi_volume_;
  bool gi_active_ = false;
  bool gi_synced_for_map_ = false;
  std::string gi_map_key_;
  struct BakeResult {
    GIVolumeData volume;
    std::string cache_file;
    std::string error;
    bool ok = false;
  };
  std::future<BakeResult> gi_job_;
  std::shared_ptr<std::atomic<bool>> gi_cancel_;
  bool wait_for_gi_ = false;
  // Copy of the still geometry for baking again in other light.
  std::shared_ptr<GIBakeScene> gi_scene_;
  SceneLighting gi_lights_;          // what the baked light was made with
  SceneLighting reflection_lights_;  // what reflections were captured in
  SceneLighting gi_seen_lights_;     // the latest change
  std::string gi_sky_path_;
  bool gi_change_seen_ = false;
  std::chrono::steady_clock::time_point gi_change_time_;
  std::chrono::steady_clock::time_point gi_done_time_;
  size_t reflections_ready_ = 0;  // captured at least once
  size_t reflections_next_ = 0;   // the next one to capture
  uint64_t last_reflection_capture_frame_ = 0;
  bool capturing_ = false;
  bool reflections_pending_ = false;
  bool ibl_views_used_this_frame_ = false;

  // LightProbeVolume state
  bgfx::TextureHandle probe_cube_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle probe_depth_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle probe_fbs_[6]{
      BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE,
      BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE};
  uint16_t probe_size_ = 0;
  float probe_scale_ = 1.0f;
  ProbeVolumeData probe_values_;
  glm::vec4 probe_background_{0.0f, 0.0f, 0.0f, 1.0f};
  bool probe_wanted_ = false;
  uint32_t probe_captures_ = 0;
  uint64_t scene_revision_ = 1;
  uint64_t probe_revision_ = 0;
  uint64_t probe_seen_revision_ = 0;
  uint64_t probe_change_frame_ = 0;
  uint64_t probe_capture_frame_ = 0;

  uint64_t frame_ = 0;
  glm::vec4 temporal_{0.0f};
  float screen_light_ = 0.0f;
  bool editor_fast_mode_ = false;
  ExtendedStats ext_stats_;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_SCENE_RENDERER_H
