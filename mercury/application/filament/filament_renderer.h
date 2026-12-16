// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * filament_renderer.h
 *
 * Bridges Mercury's world to Filament: RenderMesh entities become Filament
 * renderables (with skinned bones), ImageData becomes Filament textures, and
 * SceneLighting becomes Filament lights plus a constant ambient
 * IndirectLight. The caller owns the Engine and the Views; this class owns
 * the Scene and everything in it.
 */
#ifndef MERCURY_ENGINE_FILAMENT_FILAMENT_RENDERER_H
#define MERCURY_ENGINE_FILAMENT_FILAMENT_RENDERER_H

#include <filament/Box.h>
#include <filament/Camera.h>
#include <filament/Engine.h>
#include <filament/IndirectLight.h>
#include <filament/LightManager.h>
#include <filament/Material.h>
#include <filament/MaterialInstance.h>
#include <filament/RenderTarget.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/Texture.h>
#include <filament/View.h>
#include <utils/Entity.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "globals.h"
#include "lighting/gi_baker.h"
#include "properties/render_mesh.h"
#include "scene/scene.h"

namespace Mercury::fil {

class FilamentRenderer {
 public:
  FilamentRenderer();
  ~FilamentRenderer();  // Shutdown() must have been called

  bool Init(filament::Engine* engine);
  void Shutdown(filament::Engine* engine);

  filament::Scene* scene() const { return scene_; }
  void SetFallbackSkybox(filament::Skybox* skybox);
  // Draws the panorama or the solid clear color. The IBL is the same either
  // way, so a camera can reflect the environment without showing it.
  void SetSkyboxForClear(bool show_panorama);
  // Registers offscreen RenderTexture color attachments keyed by res:// path.
  void SetRenderTextures(
      const std::unordered_map<std::string, filament::Texture*>& textures);
  // Enables editor fast viewport mode (disables heavy shadow cascades,
  // point/area light shadows, contact shadows, and automatic probe recaptures).
  void SetEditorFastMode(bool enabled) { editor_fast_mode_ = enabled; }
  // Diagnostic view mode (Shadows Only, Shadow Cascades, GI, AO, etc.).
  void SetDebugViewMode(DebugViewMode mode) {
    if (debug_view_mode_ != mode) {
      debug_view_mode_ = mode;
      debug_view_dirty_ = true;
    }
  }
  DebugViewMode GetDebugViewMode() const { return debug_view_mode_; }
  // Updates the active camera world position and forward direction for
  // frustum-prioritized point light shadows and billboard flames.
  void SetCameraPosition(const glm::vec3& pos) { camera_position_ = pos; }
  void SetCameraPose(const glm::vec3& pos, const glm::vec3& forward) {
    camera_position_ = pos;
    const float len = glm::length(forward);
    if (len > 1e-4f) camera_forward_ = forward / len;
  }
  void SetPerfDisableFlags(uint32_t flags) { perf_disable_flags_ = flags; }
  uint32_t GetPerfDisableFlags() const { return perf_disable_flags_; }

  // Brings the Filament world in step with the game's registry and lighting:
  // creates/removes renderables, updates transforms, bones and visibility,
  // and rebuilds the lights when the scene's lighting values change.
  void SyncScene(GameScene& game);

  // The colour the room probe's sky shows where nothing covers it (the main
  // camera's background, sRGB). A change recaptures the probe.
  void SetProbeBackground(const glm::vec4& srgb);

  // Marks the room probe's capture as stale so it is taken again once the
  // scene has been still for a few frames.
  void InvalidateProbe() { scene_revision_++; }
  // True once a LightProbeVolume's capture lights the scene.
  bool HasProbe() const { return probe_light_ != nullptr; }
  // How many room captures (all bounces count once) have been taken.
  uint32_t ProbeCaptureCount() const { return probe_captures_; }

  // Forces an immediate multi-bounce probe capture for the scene's active
  // LightProbeVolume (bypassing quiet/interval delays). Returns false if no
  // enabled LightProbeVolume is placed or capture fails.
  bool BakeProbesNow(filament::Engine* engine, GameScene& game,
                     int override_bounces, int override_capture_size,
                     RenderHost::LightProbeBakeResult* out, std::string* why);
  bool BakeSceneGINow(filament::Engine* engine, GameScene& game,
                      const std::string& save_path,
                      RenderHost::GIBakeResult* out, std::string* why);

  RenderHost::RenderStats GetStats() const;

 private:
  struct MeshEntry {
    filament::VertexBuffer* vertices = nullptr;
    filament::IndexBuffer* indices = nullptr;
    filament::Box bounds;
    std::weak_ptr<const MeshGeometry> source;
  };
  struct TextureEntry {
    filament::Texture* texture = nullptr;
    std::weak_ptr<const ImageData> source;
  };
  struct DrawRecord {
    utils::Entity renderable;
    filament::MaterialInstance* material = nullptr;
    uint32_t layer = 0;
    uint32_t draw_index = 0;  // index into RenderMesh::draws
    uint32_t revision = 0;    // RenderMesh revision this draw was built from
    bool skinned = false;
    bool transmissive = false;
    bool lit = false;
    bool owns_material = true;
    bool batched = false;
    // Emissive radiance in nits (as uploaded to Filament); zero when the
    // draw does not glow.
    glm::vec3 emission = glm::vec3(0.0f);
    bool in_scene = false;
    std::string render_texture;
    uint64_t texture_id = 0;
  };
  struct SharedMaterial {
    int slot = 0;
    filament::MaterialInstance* instance = nullptr;
    bool lit = false;
    uint64_t texture_id = 0;
  };
  struct ProxyRecord {
    std::vector<DrawRecord> draws;
    // Owned material instances shared across spatially batched draws.
    std::vector<SharedMaterial> shared_materials;
    // Owned GPU buffers built specifically for spatially batched static draws.
    std::vector<filament::VertexBuffer*> owned_vertex_buffers;
    std::vector<filament::IndexBuffer*> owned_index_buffers;
    const RenderMesh* mesh = nullptr;
    uint32_t structure_revision = 0;
    glm::mat4 world = glm::mat4(1.0f);
    bool visible = false;
    uint64_t frame = 0;
  };

  filament::Material* LoadMaterial(const char* name);
  filament::MaterialInstance* CreateMaterialInstance(
      filament::Engine* engine, const RenderMaterial& material,
      const filament::Box* transmissive_box,
      const glm::mat4* transmissive_world, bool* out_transmissive = nullptr);
  filament::VertexBuffer* UploadGeometry(filament::Engine* engine,
                                         const MeshGeometry& geometry,
                                         filament::Box* bounds);
  bool UploadPackedBatch(filament::Engine* engine,
                         const std::vector<glm::vec3>& positions,
                         const std::vector<filament::math::short4>& tangents,
                         const std::vector<uint8_t>& colors,
                         const std::vector<glm::vec2>& uvs,
                         const std::vector<uint32_t>& indices,
                         filament::VertexBuffer** out_vertices,
                         filament::IndexBuffer** out_indices);
  filament::Texture* UploadTexture(filament::Engine* engine,
                                   const std::shared_ptr<ImageData>& image);
  // Destroys this entity's renderables (and their material instances).
  void DestroyProxy(filament::Engine* engine, entt::entity entity);
  // (Re)builds every draw of the entity from its RenderMesh.
  void BuildProxy(filament::Engine* engine, GameScene& game,
                  entt::entity entity, const RenderMesh& mesh,
                  const Transform& transform, ProxyRecord& record);
  // Recreates the sun, point lights, skybox and IBL when values changed.
  void SyncLights(filament::Engine* engine, GameScene& game);
  void SyncSkybox(filament::Engine* engine, const std::string& path,
                  float intensity);
  void SyncProceduralSky(filament::Engine* engine, const glm::vec3& sun_dir,
                         const glm::vec3& sun_color, float intensity);
  void SyncGI(filament::Engine* engine, GameScene& game);
  bool UploadGIGrid(filament::Engine* engine, const GIGridData& grid);
  void ClearGIGrid();
  void ApplyGIParameters(filament::MaterialInstance* instance) const;
  void RefreshAllGIMaterials();
  // Multi-room parallax-corrected local reflection probes (explicit
  // ReflectionProbe components or auto-discovered from GI BVH).
  void SyncReflectionProbes(filament::Engine* engine, GameScene& game);
  bool CaptureReflectionProbes(
      filament::Engine* engine,
      const std::vector<ReflectionProbeData>& probes, bool soft_shadows);
  bool EnsureOctBlitResources(filament::Engine* engine);
  void DestroyOctBlitResources(filament::Engine* engine);
  void ClearReflectionProbes();
  // Procedural HDR flames (FlameEffect components).
  void SyncFlames(filament::Engine* engine, GameScene& game);
  void DestroyFlames(filament::Engine* engine);
  // The room probe: a LightProbeVolume is captured into a cubemap, filtered
  // into reflections and irradiance, and becomes the scene's IndirectLight.
  void SyncProbe(filament::Engine* engine, GameScene& game);
  // False when the probe's targets could not be allocated (nothing captured).
  bool CaptureProbe(filament::Engine* engine, const ProbeVolumeData& probe,
                    bool soft_shadows);
  bool EnsureProbeTargets(filament::Engine* engine, uint32_t size);
  void DestroyProbeTargets(filament::Engine* engine);
  // Retires the probe's IndirectLight and filtered cubemaps.
  void RetireProbeLight();
  void SweepGarbage(filament::Engine* engine, bool all);
  void DestroyLights(filament::Engine* engine);

  struct Prefilter;
  Prefilter& EnsurePrefilter(filament::Engine* engine);

  filament::Engine* engine_ = nullptr;
  filament::Scene* scene_ = nullptr;
  std::unique_ptr<Prefilter> prefilter_;

  // [0=opaque, 1=transparent, 2=transmissive, 3=masked][double_sided]
  filament::Material* lit_[4][2] = {};
  // Opaque materials with screen-space reflections enabled (bound only to
  // smooth/metallic surfaces so matte geometry skips Filament's SSR raymarch).
  filament::Material* lit_opaque_ssr_[2] = {};
  // Transmissive materials that refract the probe's cubemap: [double_sided]
  filament::Material* lit_cubemap_[2] = {};
  filament::Material* unlit_ = nullptr;
  filament::Material* unlit_transparent_ = nullptr;
  filament::Material* unlit_additive_ = nullptr;
  filament::Material* unlit_flame_ = nullptr;
  filament::Material* octahedral_blit_ = nullptr;
  filament::Material* sdf_ = nullptr;
  filament::Texture* white_ = nullptr;        // 1x1 white fallback
  filament::Texture* flat_normal_ = nullptr;  // 1x1 (0,0,1) normal fallback
  filament::Texture* gi_dummy_3d_ = nullptr;  // 1x1x4 dummy 3D GI fallback
  filament::Texture* sun_vol_dummy_3d_ = nullptr;  // 1x1x1 R8 sun vol fallback
  filament::Texture* probe_array_dummy_ = nullptr;  // 1x1x1 RGBA16F 2DArray

  std::unordered_map<uint64_t, MeshEntry> meshes_;
  std::unordered_map<uint64_t, TextureEntry> textures_;
  std::unordered_map<std::string, filament::Texture*> render_textures_;
  std::unordered_map<entt::entity, ProxyRecord> proxies_;

  utils::Entity sun_ = {};
  std::vector<utils::Entity> points_;
  std::vector<bool> point_shadow_flags_;
  std::vector<uint32_t> point_shadow_sizes_;
  std::vector<utils::Entity> areas_;
  filament::IndirectLight* ambient_ = nullptr;
  filament::Skybox* fallback_sky_ = nullptr;
  filament::Skybox* panorama_sky_ = nullptr;
  filament::Texture* sky_cube_ = nullptr;
  filament::Texture* ibl_reflections_ = nullptr;
  filament::Texture* ibl_irradiance_ = nullptr;
  std::string skybox_path_;
  bool skybox_synced_ = false;
  bool has_panorama_ibl_ = false;
  bool procedural_sky_active_ = false;
  glm::vec3 procedural_sky_sun_dir_ = glm::vec3(0.0f);
  glm::vec3 procedural_sky_sun_color_ = glm::vec3(0.0f);
  float env_intensity_ = 0.0f;
  float skybox_rotation_ = 0.0f;
  DebugViewMode debug_view_mode_ = DebugViewMode::kLit;
  bool debug_view_dirty_ = false;
  bool debug_direct_suppressed_ = false;
  filament::IndirectLight* debug_ao_ibl_ = nullptr;
  std::vector<std::pair<uint64_t, filament::IndirectLight*>>
      garbage_indirect_lights_;
  std::vector<std::pair<uint64_t, filament::Skybox*>> garbage_skyboxes_;
  std::vector<std::pair<uint64_t, filament::Texture*>> garbage_textures_;
  std::vector<std::pair<uint64_t, filament::MaterialInstance*>>
      garbage_materials_;
  std::vector<std::pair<uint64_t, filament::VertexBuffer*>>
      garbage_vertex_buffers_;
  std::vector<std::pair<uint64_t, filament::IndexBuffer*>>
      garbage_index_buffers_;
  // What the current lights were built from, to notice changes.
  glm::vec3 sun_direction_ = glm::vec3(0.0f);
  glm::vec3 sun_color_ = glm::vec3(0.0f);
  bool sun_shadows_ = false;
  bool sun_soft_shadows_ = false;
  bool sun_contact_shadows_ = false;
  float shadow_distance_ = 0.0f;
  float shadow_bias_ = 0.0f;
  float shadow_normal_bias_ = 0.0f;
  float sun_angular_radius_ = 0.0f;
  int max_shadowed_point_lights_ = 10;
  uint32_t active_shadowed_point_lights_ = 0;
  uint32_t active_shadow_layers_ = 0;
  uint32_t perf_disable_flags_ = 0;
  glm::vec3 camera_forward_ = glm::vec3(0.0f, 0.0f, -1.0f);
  std::unordered_map<uint64_t, bool> orm_glossy_cache_;
  std::vector<PointLightData> point_values_;
  std::vector<AreaLightData> area_values_;
  glm::vec3 ambient_sky_ = glm::vec3(-1.0f);
  glm::vec3 ambient_ground_ = glm::vec3(-1.0f);

  // Room probe (LightProbeVolume).
  filament::Renderer* probe_renderer_ = nullptr;
  filament::View* probe_view_ = nullptr;
  filament::Camera* probe_camera_ = nullptr;
  utils::Entity probe_camera_entity_ = {};
  filament::Texture* probe_cube_ = nullptr;   // the captured room
  filament::Texture* probe_depth_ = nullptr;  // shared by the six faces
  filament::RenderTarget* probe_faces_[6] = {};
  uint32_t probe_size_ = 0;
  filament::IndirectLight* probe_light_ = nullptr;
  filament::Texture* probe_reflections_ = nullptr;
  filament::Texture* probe_irradiance_ = nullptr;
  ProbeVolumeData probe_values_;
  bool probe_wanted_ = false;
  bool probe_refraction_ = false;  // glass refracts the probe cubemap
  filament::math::float4 probe_background_ = {0.0f, 0.0f, 0.0f, 1.0f};
  uint32_t probe_captures_ = 0;
  uint64_t scene_revision_ = 1;  // bumps when the scene or its lights change
  uint64_t probe_revision_ = 0;  // the revision the current capture saw
  uint64_t probe_seen_revision_ = 0;
  uint64_t probe_change_frame_ = 0;  // when the revision last changed
  uint64_t probe_capture_frame_ = 0;

  // 4-slab RGBA16F 3D Directional L1 SH GI probe grid + R8 3D volumetric
  // sun-visibility grid. Synced once per map load (never re-baked in play).
  filament::Texture* gi_tex_ = nullptr;
  filament::Texture* sun_vol_tex_ = nullptr;
  uint32_t gi_nz_ = 1;
  glm::vec3 gi_bounds_min_ = glm::vec3(0.0f);
  glm::vec3 gi_bounds_inv_size_ = glm::vec3(1.0f);
  float gi_intensity_ = 1.35f;
  float gi_sky_occlusion_ = 0.94f;
  bool gi_active_ = false;
  bool gi_synced_for_map_ = false;
  std::string gi_map_key_;
  uint64_t gi_baked_hash_ = 0;
  std::vector<AutoReflectionProbe> gi_auto_probes_;

  // Volumetric sun shafts & SSR shader state (pushed to lit materials).
  glm::vec3 shafts_sun_dir_ = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f));
  glm::vec4 shafts_color_dist_ = glm::vec4(1.0f, 0.90f, 0.72f, 45.0f);
  glm::vec4 shafts_params_ = glm::vec4(0.0f, 0.25f, 0.68f, 0.0f);

  // Multi-room parallax-corrected local reflection probes (octahedral 2DArray).
  static constexpr uint32_t kMaxLocalReflectionProbes = 8;
  static constexpr uint32_t kOctProbeSize = 128;
  static constexpr uint32_t kOctProbeMipLevels = 6;  // 128..4
  filament::Texture* reflection_probe_array_ = nullptr;
  uint32_t reflection_probe_array_layers_ = 0;
  std::vector<ReflectionProbeData> active_reflection_probes_;
  std::vector<ReflectionProbeData> captured_reflection_probes_;
  uint64_t reflection_probes_revision_ = 0;
  uint64_t reflection_probes_seen_revision_ = 0;
  uint64_t reflection_probes_change_frame_ = 0;
  uint64_t reflection_probes_capture_frame_ = 0;
  // GPU fullscreen-quad resources for cubemap -> octahedral 2DArray blit.
  filament::Scene* oct_blit_scene_ = nullptr;
  filament::View* oct_blit_view_ = nullptr;
  filament::Camera* oct_blit_camera_ = nullptr;
  utils::Entity oct_blit_camera_entity_ = {};
  utils::Entity oct_blit_quad_entity_ = {};
  filament::VertexBuffer* oct_blit_vb_ = nullptr;
  filament::IndexBuffer* oct_blit_ib_ = nullptr;
  filament::MaterialInstance* oct_blit_mi_ = nullptr;

  // Procedural HDR flames (FlameEffect).
  struct FlameRecord {
    utils::Entity renderable = {};
    filament::MaterialInstance* material = nullptr;
    bool in_scene = false;
  };
  filament::VertexBuffer* flame_vb_ = nullptr;
  filament::IndexBuffer* flame_ib_ = nullptr;
  std::vector<FlameRecord> flame_records_;
  std::vector<FlameEffectData> flame_values_;

  glm::vec3 camera_position_ = glm::vec3(0.0f);
  uint64_t frame_ = 0;
  bool editor_fast_mode_ = false;
};

}  // namespace Mercury::fil

#endif  // MERCURY_ENGINE_FILAMENT_FILAMENT_RENDERER_H
