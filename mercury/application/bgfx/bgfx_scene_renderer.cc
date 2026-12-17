// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/bgfx_scene_renderer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "algorithms/parallel_for.h"
#include "application/bgfx/bgfx_views.h"
#include "components/components.h"
#include "debugger/debugger.h"
#include "math/time.h"
#include "os/filesystem.h"
#include "properties/transform.h"
#include "scene/map_scene.h"

namespace Mercury::gfx {

namespace {

// The room probe is captured once the scene has been still for this many
// frames, and no more often than every kProbeMinInterval frames.
constexpr uint64_t kProbeQuietFrames = 3;
constexpr uint64_t kProbeMinInterval = 30;

glm::mat4 TransformToMat4(const Transform& tr) {
  return glm::translate(glm::mat4(1.0f), tr.GetInterpolatedPosition()) *
         glm::mat4_cast(tr.GetInterpolatedRotationQuat()) *
         glm::scale(glm::mat4(1.0f), tr.GetInterpolatedScale());
}

// Mercury's light intensities are Unity-like multipliers around 1. They are
// anchored at a 100000 lux sun seen by a camera at f/16, 1/125 s, ISO 100,
// whose exposure is 1/38400; the scene is rendered in those exposed units.
constexpr float kLuxToSceneHdr = 1.0f / 38400.0f;
constexpr float kSunLuxPerIntensity = 100000.0f;
// Illuminance of an intensity-1 sun, or an intensity-1 point light at 1 m.
constexpr float kLightScale = kSunLuxPerIntensity * kLuxToSceneHdr;
// Radiance of a Lambertian emitter of authored radiance 1 (also what a white
// surface under an intensity-1 sun reflects).
constexpr float kRadianceScale = kLightScale / glm::pi<float>();
// Glass below this index of refraction hardly bends the view; it keeps
// screen-space refraction (to show what is inside it) even with a probe.
constexpr float kCubemapRefractionMinIor = 1.1f;

uint64_t HashCombine64(uint64_t h, uint64_t k) {
  h ^= k + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h;
}

uint32_t FloatBits(float v) {
  uint32_t u = 0;
  std::memcpy(&u, &v, sizeof(u));
  return u;
}

void TransformAabb(const glm::mat4& m, const glm::vec3& bmin,
                   const glm::vec3& bmax, glm::vec3& out_min,
                   glm::vec3& out_max) {
  const glm::vec3 center = (bmin + bmax) * 0.5f;
  const glm::vec3 extents = glm::max((bmax - bmin) * 0.5f, glm::vec3(0.0f));
  const glm::vec3 world_center = glm::vec3(m * glm::vec4(center, 1.0f));
  glm::vec3 world_extents(0.0f);
  for (int row = 0; row < 3; ++row) {
    world_extents[row] = std::abs(m[0][row]) * extents.x +
                         std::abs(m[1][row]) * extents.y +
                         std::abs(m[2][row]) * extents.z;
  }
  out_min = world_center - world_extents;
  out_max = world_center + world_extents;
}

// Fills in the thickness of glass that left it at 0 from the draw's world
// size, and picks what it refracts: the probe's cubemap, or the screen for
// thin panes and for glass that hardly bends light.
void ResolveRefraction(float size_x, float size_y, float size_z, bool has_probe,
                       MaterialSnapshot& mat) {
  bool slab = false;
  if (mat.transmission.z <= 0.0f) {
    const float smallest = std::max(std::min({size_x, size_y, size_z}), 1e-6f);
    const float ratio = std::max({size_x, size_y, size_z}) / smallest;
    mat.transmission.z =
        ratio > 10.0f ? 0.001f : std::clamp(smallest, 0.001f, 2.0f);
    slab = ratio > 4.0f;
  }
  mat.transmission.w =
      has_probe && !slab && mat.transmission.y > kCubemapRefractionMinIor
          ? 1.0f
          : 0.0f;
}

bool SameLight(const PointLightData& a, const PointLightData& b) {
  return a.position == b.position && a.color == b.color && a.range == b.range &&
         a.shadows == b.shadows && a.shadow_bias == b.shadow_bias;
}

bool SameLight(const AreaLightData& a, const AreaLightData& b) {
  return a.position == b.position && a.right == b.right && a.up == b.up &&
         a.color == b.color && a.range == b.range &&
         a.two_sided == b.two_sided && a.shadows == b.shadows &&
         a.shadow_bias == b.shadow_bias;
}

// x = radius, y = shadow bias, z = whether shadows are soft.
glm::vec4 PointShadowValues(const PointLightData& p) {
  return {std::max(p.radius, 0.0f), std::clamp(p.shadow_bias, 0.0f, 0.2f),
          p.shadows == 2 ? 1.0f : 0.0f, 0.0f};
}

template <typename T>
bool SameLights(const std::vector<T>& a, const std::vector<T>& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                    [](const T& x, const T& y) { return SameLight(x, y); });
}

bool ColorsDiffer(const glm::vec3& a, const glm::vec3& b) {
  const glm::vec3 d = glm::abs(a - b);
  const glm::vec3 most = glm::max(glm::abs(a), glm::abs(b));
  return std::max({d.x, d.y, d.z}) >
         0.08f * std::max({most.x, most.y, most.z, 1e-4f});
}

// Whether the lights changed enough to see it in what they bounce.
bool LightsDiffer(const SceneLighting& a, const SceneLighting& b) {
  if (ColorsDiffer(a.color, b.color) || ColorsDiffer(a.ambient, b.ambient) ||
      ColorsDiffer(a.ambient_ground, b.ambient_ground) ||
      std::abs(a.environment_intensity - b.environment_intensity) >
          0.08f * std::max(a.environment_intensity, 1e-4f) ||
      glm::length(a.direction - b.direction) >
          0.02f * std::max(glm::length(a.direction), 1e-4f)) {
    return true;
  }
  if (a.point_lights.size() != b.point_lights.size() ||
      a.area_lights.size() != b.area_lights.size()) {
    return true;
  }
  for (size_t i = 0; i < a.point_lights.size(); ++i) {
    const PointLightData& p = a.point_lights[i];
    const PointLightData& q = b.point_lights[i];
    if (ColorsDiffer(p.color, q.color) ||
        std::abs(p.range - q.range) > 0.05f * p.range ||
        glm::distance(p.position, q.position) > 0.05f * p.range) {
      return true;
    }
  }
  for (size_t i = 0; i < a.area_lights.size(); ++i) {
    const AreaLightData& p = a.area_lights[i];
    const AreaLightData& q = b.area_lights[i];
    if (ColorsDiffer(p.color, q.color) ||
        glm::distance(p.position, q.position) > 0.1f ||
        glm::distance(p.right, q.right) > 0.1f ||
        glm::distance(p.up, q.up) > 0.1f) {
      return true;
    }
  }
  return false;
}

glm::vec3 SafeNorm(const glm::vec3& v, const glm::vec3& fallback) {
  const float len = glm::length(v);
  return len > 1e-5f ? (v / len) : fallback;
}

}  // namespace

bool IsMirrored(const glm::mat4& world) {
  return glm::determinant(glm::mat3(world)) < 0.0f;
}

FrustumPlanes FrustumPlanes::FromViewProj(const glm::mat4& vp) {
  FrustumPlanes f;
  auto row = [&](int r) {
    return glm::vec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]);
  };
  const glm::vec4 r0 = row(0);
  const glm::vec4 r1 = row(1);
  const glm::vec4 r2 = row(2);
  const glm::vec4 r3 = row(3);

  f.planes[0] = r3 + r0;  // Left
  f.planes[1] = r3 - r0;  // Right
  f.planes[2] = r3 + r1;  // Bottom
  f.planes[3] = r3 - r1;  // Top
  f.planes[4] = r2;       // Near (GLM ZO [0, 1])
  f.planes[5] = r3 - r2;  // Far

  for (int i = 0; i < 6; ++i) {
    const float len = glm::length(glm::vec3(f.planes[i]));
    if (len > 1e-6f) f.planes[i] /= len;
  }
  return f;
}

bool FrustumPlanes::IntersectsAabb(const glm::vec3& bmin,
                                   const glm::vec3& bmax) const {
  for (int i = 0; i < 6; ++i) {
    const glm::vec4& p = planes[i];
    const glm::vec3 pv(p.x >= 0.0f ? bmax.x : bmin.x,
                       p.y >= 0.0f ? bmax.y : bmin.y,
                       p.z >= 0.0f ? bmax.z : bmin.z);
    if (glm::dot(glm::vec3(p), pv) + p.w < 0.0f) return false;
  }
  return true;
}

BgfxSceneRenderer::~BgfxSceneRenderer() { Shutdown(); }

bool BgfxSceneRenderer::Init(BgfxShaderLibrary* shaders,
                             BgfxResourceCache* resources) {
  shaders_ = shaders;
  resources_ = resources;
  if (!shaders_ || !resources_) return false;
  EnsureLightDataTexture();
  // Bound where there are no shadow maps: the shaders never read it, but the
  // slot needs a depth texture.
  if (bgfx::getRendererType() != bgfx::RendererType::Noop) {
    no_shadow_ = CreateShadowTexture(1);
  }
  return true;
}

void BgfxSceneRenderer::Shutdown() {
  CancelBake();
  gi_active_ = false;
  gi_synced_for_map_ = false;
  reflections_ready_ = 0;
  reflections_pending_ = false;
  proxies_.clear();
  if (resources_) {
    resources_->RetireIbl(sky_ibl_);
    resources_->RetireIbl(probe_ibl_);
  }
  if (bgfx::isValid(shadow_fb_)) {
    bgfx::destroy(shadow_fb_);
    shadow_fb_ = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(shadow_atlas_)) {
    bgfx::destroy(shadow_atlas_);
    shadow_atlas_ = BGFX_INVALID_HANDLE;
  }
  shadow_atlas_size_ = 0;
  if (bgfx::isValid(local_fb_)) bgfx::destroy(local_fb_);
  if (bgfx::isValid(local_atlas_)) bgfx::destroy(local_atlas_);
  local_fb_ = BGFX_INVALID_HANDLE;
  local_atlas_ = BGFX_INVALID_HANDLE;
  if (bgfx::isValid(no_shadow_)) bgfx::destroy(no_shadow_);
  no_shadow_ = BGFX_INVALID_HANDLE;
  cascades_ = {};
  if (bgfx::isValid(light_data_tex_)) {
    bgfx::destroy(light_data_tex_);
    light_data_tex_ = BGFX_INVALID_HANDLE;
  }
  DestroyProbeTargets();
  shaders_ = nullptr;
  resources_ = nullptr;
}

void BgfxSceneRenderer::SetRenderTextures(
    const std::unordered_map<std::string, bgfx::TextureHandle>& textures) {
  render_textures_ = textures;
  for (auto& [ent, proxy] : proxies_) {
    for (DrawProxy& draw : proxy.draws) {
      if (draw.render_texture.empty()) continue;
      auto it = render_textures_.find(draw.render_texture);
      draw.mat.tex_base = (it != render_textures_.end())
                              ? it->second
                              : resources_->WhiteTexture();
    }
  }
}

void BgfxSceneRenderer::SetProbeBackground(const glm::vec4& srgb) {
  if (probe_background_ != srgb) {
    probe_background_ = srgb;
    scene_revision_++;
  }
}

void BgfxSceneRenderer::EnsureLightDataTexture() {
  if (bgfx::isValid(light_data_tex_)) return;
  if (bgfx::getRendererType() == bgfx::RendererType::Noop) return;
  light_data_tex_ =
      bgfx::createTexture2D(256, 3, false, 1, bgfx::TextureFormat::RGBA32F,
                            BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT |
                                BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
}

MaterialSnapshot BgfxSceneRenderer::BuildMaterialSnapshot(
    const RenderMaterial& rm) const {
  MaterialSnapshot snap;
  const glm::vec3 lin_rgb = SrgbToLinear(glm::vec3(rm.color));
  snap.base_color = glm::vec4(lin_rgb, std::clamp(rm.color.a, 0.0f, 1.0f));
  snap.uv_transform = glm::vec4(rm.tiling, rm.offset);
  const float roughness = std::clamp(1.0f - rm.smoothness, 0.045f, 1.0f);
  const bool transmissive =
      !rm.unlit && !rm.sdf_text && !rm.additive && rm.transmission > 0.0f;
  const float ior = std::max(rm.ior, 1.0f);
  // Glass gets its reflectance from the index of refraction:
  // 0.16 r^2 = ((ior - 1) / (ior + 1))^2.
  const float reflectance =
      transmissive ? 2.5f * (ior - 1.0f) / (ior + 1.0f) : rm.reflectance;
  snap.pbr_params = glm::vec4(std::clamp(rm.metallic, 0.0f, 1.0f), roughness,
                              std::clamp(reflectance, 0.0f, 1.0f),
                              rm.normal_texture ? rm.normal_scale : 0.0f);
  snap.emissive =
      glm::vec4(glm::max(rm.emission, glm::vec3(0.0f)) * kRadianceScale,
                rm.orm_texture ? std::clamp(rm.ao_strength, 0.0f, 1.0f) : 0.0f);
  // x = transmission, y = ior, z = thickness, w = refracts the probe's cube;
  // BuildRenderLists settles the last two once it knows the draw's size.
  snap.transmission = glm::vec4(std::clamp(rm.transmission, 0.0f, 1.0f), ior,
                                std::max(rm.thickness, 0.0f), 0.0f);
  snap.transmission_color =
      glm::vec4(glm::clamp(rm.transmission_color, 0.0f, 1.0f), 0.5f);

  const SurfaceLayers& layers = rm.layers;
  const auto share = [](float v) { return std::clamp(v, 0.0f, 1.0f); };
  if (layers.clear_coat > 0.0f) {
    snap.layer = glm::vec4(1.0f, share(layers.clear_coat),
                           share(layers.clear_coat_roughness), 0.0f);
  } else if (layers.anisotropy != 0.0f) {
    // Below zero means across instead of along.
    const float turn =
        layers.anisotropy_rotation + (layers.anisotropy < 0.0f ? 90.0f : 0.0f);
    snap.layer = glm::vec4(2.0f, std::min(std::abs(layers.anisotropy), 0.95f),
                           glm::radians(turn), 0.0f);
  } else if (glm::any(glm::greaterThan(layers.sheen, glm::vec3(0.0f)))) {
    snap.layer = glm::vec4(3.0f, glm::clamp(layers.sheen, 0.0f, 1.0f));
  } else if (layers.translucency > 0.0f) {
    snap.layer = glm::vec4(4.0f, share(layers.translucency), 0.0f, 0.0f);
  }

  if (!rm.render_texture.empty()) {
    auto it = render_textures_.find(rm.render_texture);
    snap.tex_base = (it != render_textures_.end()) ? it->second
                                                   : resources_->WhiteTexture();
  } else if (rm.texture) {
    snap.tex_base = resources_->GetOrUploadTexture(rm.texture, rm.wrap_s,
                                                   rm.wrap_t, true, true);
  }
  if (!bgfx::isValid(snap.tex_base)) {
    snap.tex_base = resources_->WhiteTexture();
  }

  if (rm.normal_texture) {
    snap.tex_normal = resources_->GetOrUploadTexture(
        rm.normal_texture, rm.wrap_s, rm.wrap_t, false, true);
  }
  if (!bgfx::isValid(snap.tex_normal)) {
    snap.tex_normal = resources_->FlatNormalTexture();
  }

  if (rm.orm_texture) {
    snap.tex_orm = resources_->GetOrUploadTexture(rm.orm_texture, rm.wrap_s,
                                                  rm.wrap_t, false, true);
  }
  if (!bgfx::isValid(snap.tex_orm)) {
    snap.tex_orm = resources_->WhiteTexture();
  }

  if (rm.emission_texture) {
    snap.tex_emissive = resources_->GetOrUploadTexture(
        rm.emission_texture, rm.wrap_s, rm.wrap_t, true, true);
  }
  if (!bgfx::isValid(snap.tex_emissive)) {
    snap.tex_emissive = resources_->WhiteTexture();
  }

  snap.unlit = rm.unlit;
  snap.sdf_text = rm.sdf_text;
  snap.additive = rm.additive;
  snap.transmissive = transmissive;
  snap.transparent = !transmissive && (rm.additive || rm.sdf_text ||
                                       (rm.transparent && !rm.alpha_masked) ||
                                       (rm.unlit && rm.alpha_masked));
  snap.alpha_masked =
      rm.alpha_masked && !snap.transparent && !snap.transmissive;
  snap.double_sided = rm.double_sided;

  uint64_t h = 14695981039346656037ull;
  h = HashCombine64(h, snap.tex_base.idx);
  h = HashCombine64(h, snap.tex_normal.idx);
  h = HashCombine64(h, snap.tex_orm.idx);
  h = HashCombine64(h, snap.tex_emissive.idx);
  // Draws with equal hashes are batched into one instanced draw, so every
  // value the shaders read has to be part of it.
  for (const glm::vec4& v :
       {snap.base_color, snap.uv_transform, snap.pbr_params, snap.emissive,
        snap.transmission, snap.transmission_color, snap.layer}) {
    for (int c = 0; c < 4; ++c) h = HashCombine64(h, FloatBits(v[c]));
  }
  h = HashCombine64(
      h, uint64_t(snap.double_sided) | (uint64_t(snap.alpha_masked) << 1) |
             (uint64_t(snap.unlit) << 2) | (uint64_t(snap.transparent) << 3) |
             (uint64_t(snap.additive) << 4) | (uint64_t(snap.sdf_text) << 5) |
             (uint64_t(snap.transmissive) << 6));
  snap.hash = h;
  return snap;
}

void BgfxSceneRenderer::RebuildProxy(GameScene& /*game*/,
                                     entt::entity /*entity*/,
                                     const RenderMesh& rm, const Transform& tr,
                                     EntityProxy& proxy) {
  proxy.draws.clear();
  proxy.materials.clear();
  proxy.fresh = true;
  proxy.materials.reserve(rm.materials.size());
  for (const RenderMaterial& m : rm.materials) {
    proxy.materials.push_back(BuildMaterialSnapshot(m));
  }

  for (const RenderDraw& rd : rm.draws) {
    if (!rd.geometry) continue;
    const GpuMesh* gpu = resources_->GetOrUploadMesh(rd.geometry);
    if (!gpu) continue;
    DrawProxy dp;
    dp.mesh = gpu;
    dp.material_index = rd.material;
    dp.node = rd.node;
    dp.local = rd.local;
    dp.skin = rd.skin;
    dp.visible = rd.visible;
    if (rd.material >= 0 &&
        static_cast<size_t>(rd.material) < proxy.materials.size()) {
      dp.mat = proxy.materials[rd.material];
      dp.render_texture = rm.materials[rd.material].render_texture;
    } else {
      dp.mat = BuildMaterialSnapshot(RenderMaterial{});
    }
    proxy.draws.push_back(std::move(dp));
  }

  proxy.structure_revision = rm.structure_revision;
  proxy.revision = rm.revision;
  proxy.world = TransformToMat4(tr);
  proxy.prev_world = proxy.world;
  proxy.bounds_min = rm.bounds_min;
  proxy.bounds_max = rm.bounds_max;
  proxy.rendering_layers = rm.rendering_layers;
  proxy.blend_order = rm.blend_order;
  proxy.visible = rm.visible;
  proxy.cast_shadows = rm.cast_shadows;
}

void BgfxSceneRenderer::SyncScene(GameScene& game) {
  if (!resources_ || !shaders_) return;
  frame_++;
  resources_->Tick(frame_, false);

  settings_ = game.GetRenderSettings();
  auto& reg = game.GetRegistry();

  for (auto [entity, mesh, transform] :
       reg.view<RenderMesh, Transform>().each()) {
    const bool active = mesh.visible && !reg.all_of<InactiveTag>(entity);
    auto it = proxies_.find(entity);
    if (it == proxies_.end()) {
      EntityProxy proxy;
      RebuildProxy(game, entity, mesh, transform, proxy);
      proxy.visible = active;
      proxy.seen_frame = frame_;
      it = proxies_.emplace(entity, std::move(proxy)).first;
      scene_revision_++;
    } else {
      EntityProxy& proxy = it->second;
      proxy.seen_frame = frame_;
      if (proxy.structure_revision != mesh.structure_revision) {
        RebuildProxy(game, entity, mesh, transform, proxy);
        scene_revision_++;
      } else if (proxy.revision != mesh.revision) {
        proxy.materials.clear();
        for (const RenderMaterial& m : mesh.materials) {
          proxy.materials.push_back(BuildMaterialSnapshot(m));
        }
        for (size_t i = 0; i < proxy.draws.size() && i < mesh.draws.size();
             ++i) {
          proxy.draws[i].visible = mesh.draws[i].visible;
          const int mi = mesh.draws[i].material;
          proxy.draws[i].material_index = mi;
          if (mi >= 0 && static_cast<size_t>(mi) < proxy.materials.size()) {
            proxy.draws[i].mat = proxy.materials[mi];
            proxy.draws[i].render_texture = mesh.materials[mi].render_texture;
          }
        }
        proxy.revision = mesh.revision;
        proxy.rendering_layers = mesh.rendering_layers;
        proxy.blend_order = mesh.blend_order;
        proxy.cast_shadows = mesh.cast_shadows;
        scene_revision_++;
      }

      const glm::mat4 world = TransformToMat4(transform);
      proxy.prev_world = proxy.world;
      if (world != proxy.world || active != proxy.visible) {
        proxy.world = world;
        proxy.visible = active;
        scene_revision_++;
      }
      proxy.bounds_min = mesh.bounds_min;
      proxy.bounds_max = mesh.bounds_max;
    }

    // Update pose matrices & draw local transforms
    EntityProxy& proxy = it->second;
    const NodeInfo* info = reg.try_get<NodeInfo>(entity);
    proxy.layer_bit =
        1u << (info ? static_cast<uint32_t>(info->layer) & 31u : 0u);
    const ModelPose* pose = nullptr;
    if (mesh.pose_entity != entt::null && reg.valid(mesh.pose_entity)) {
      pose = reg.try_get<ModelPose>(mesh.pose_entity);
    }
    if (!pose) {
      pose = reg.try_get<ModelPose>(entity);
    }
    for (size_t i = 0; i < proxy.draws.size() && i < mesh.draws.size(); ++i) {
      DrawProxy& dp = proxy.draws[i];
      const RenderDraw& rd = mesh.draws[i];
      const glm::mat4 local = mesh.DrawMatrix(rd, pose);
      dp.prev_local = proxy.fresh ? local : dp.local;
      dp.local = local;
      if (dp.mesh && dp.mesh->skinned && rd.skin >= 0) {
        mesh.SkinMatrices(rd, pose, dp.skin_matrices);
        // Entity space to world space: skinned draws have no other transform.
        for (glm::mat4& bone : dp.skin_matrices) bone = proxy.world * bone;
      } else {
        dp.skin_matrices.clear();
      }
    }
    proxy.fresh = false;
  }

  std::erase_if(proxies_, [&](const auto& item) {
    if (item.second.seen_frame == frame_) return false;
    scene_revision_++;
    return true;
  });

  SyncLightsAndSky(game);
  SyncGI(game);
  RenderLocalShadows();
  UploadLightData();
  SyncProbe(game);
  SyncReflections();
}

void BgfxSceneRenderer::SyncLightsAndSky(GameScene& game) {
  const SceneLighting& l = game.GetLighting();
  if (l.direction != lighting_.direction || l.color != lighting_.color ||
      l.ambient != lighting_.ambient ||
      l.ambient_ground != lighting_.ambient_ground ||
      l.environment_intensity != lighting_.environment_intensity ||
      l.cast_shadows != lighting_.cast_shadows ||
      !SameLights(l.point_lights, lighting_.point_lights) ||
      !SameLights(l.area_lights, lighting_.area_lights)) {
    scene_revision_++;
  }
  lighting_ = l;

  const std::string& sky_path = game.GetSkyboxPath();
  const glm::vec3 sun_dir = SafeNorm(
      lighting_.direction, glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f)));
  const glm::vec3 sun_col = glm::max(lighting_.color, glm::vec3(0.0f));

  // A placed probe lights the scene itself, so only a camera that clears to a
  // skybox without one asks for the procedural sky.
  bool wants_procedural_sky = false;
  if (sky_path.empty() && settings_.procedural_sky &&
      !(lighting_.probes.placed && lighting_.probes.enabled)) {
    for (auto [entity, cam] :
         game.GetRegistry().view<CameraComponent>().each()) {
      if (cam.enabled && cam.clear == CameraClear::kSkybox) {
        wants_procedural_sky = true;
        break;
      }
    }
  }

  if (!sky_path.empty()) {
    if (sky_path != skybox_path_ || procedural_sky_active_) {
      procedural_sky_active_ = false;
      skybox_path_ = sky_path;
      resources_->BuildIblFromEquirectFile(sky_path, *shaders_, Views::kIblBase,
                                           sky_ibl_);
      scene_revision_++;
    }
  } else if (wants_procedural_sky) {
    if (!procedural_sky_active_ || sun_dir != procedural_sun_dir_ ||
        sun_col != procedural_sun_color_) {
      ProceduralSkyParams params;
      params.sun_direction = sun_dir;
      params.sun_color = sun_col;
      params.include_sun_disk = true;
      resources_->BuildIblFromProceduralSky(params, *shaders_, Views::kIblBase,
                                            sky_ibl_);
      scene_revision_++;
      procedural_sky_active_ = true;
      procedural_sun_dir_ = sun_dir;
      procedural_sun_color_ = sun_col;
      skybox_path_.clear();
    }
  } else if (!skybox_path_.empty() || procedural_sky_active_ ||
             sky_ibl_.valid) {
    skybox_path_.clear();
    procedural_sky_active_ = false;
    resources_->RetireIbl(sky_ibl_);
    scene_revision_++;
  }
}

void BgfxSceneRenderer::UploadLightData() {
  // Upload 256x3 RGBA32F light data texture for desktop clustered culling.
  if (bgfx::isValid(light_data_tex_) && !lighting_.point_lights.empty()) {
    const size_t n = std::min<size_t>(lighting_.point_lights.size(), 256);
    std::vector<glm::vec4> data(256 * 3, glm::vec4(0.0f));
    for (size_t i = 0; i < n; ++i) {
      const PointLightData& p = lighting_.point_lights[i];
      data[i] = glm::vec4(p.position, std::max(p.range, 0.01f));
      data[256 + i] =
          glm::vec4(p.color * (kLightScale * Flicker(p)), PointShadowTile(i));
      data[512 + i] = PointShadowValues(p);
    }
    bgfx::updateTexture2D(
        light_data_tex_, 0, 0, 0, 0, 256, 3,
        bgfx::copy(data.data(),
                   static_cast<uint32_t>(data.size() * sizeof(glm::vec4))));
  }
}

void BgfxSceneRenderer::ClearGI() {
  CancelBake();
  if (gi_active_) {
    resources_->ClearGIVolume();
    scene_revision_++;
  }
  gi_active_ = false;
  gi_volume_ = {};
  reflections_ready_ = 0;
  reflections_next_ = 0;
  reflections_pending_ = false;
  gi_scene_.reset();
}

void BgfxSceneRenderer::CancelBake() {
  if (!gi_job_.valid()) return;
  gi_cancel_->store(true);
  gi_job_.wait();
  gi_job_ = {};
}

bool BgfxSceneRenderer::ApplyGI(GIVolumeData&& volume) {
  // The same room in other light keeps its reflections until they are redone.
  const auto same_place = [](const GIReflectionProbe& a,
                             const GIReflectionProbe& b) {
    return glm::distance(a.position, b.position) < 0.01f;
  };
  const bool keep_reflections =
      gi_active_ &&
      std::equal(volume.reflections.begin(), volume.reflections.end(),
                 gi_volume_.reflections.begin(), gi_volume_.reflections.end(),
                 same_place);
  if (!resources_->UploadGIVolume(volume)) return false;
  gi_volume_ = std::move(volume);
  gi_volume_.texels = {};
  gi_volume_.index = {};
  gi_active_ = true;
  if (!keep_reflections) reflections_ready_ = 0;
  reflections_next_ = 0;
  reflections_pending_ = !gi_volume_.reflections.empty();
  scene_revision_++;
  return true;
}

GIBakeSettings BgfxSceneRenderer::BakeSettings() const { return {}; }

// The light from outside, as the skybox and the ambient colors give it.
GISky BgfxSceneRenderer::BakeSky(GameScene& game) const {
  GISky sky;
  const float turn = glm::radians(settings_.skybox_rotation);
  if (procedural_sky_active_) {
    ProceduralSkyParams params;
    params.sun_direction = procedural_sun_dir_;
    params.sun_color = procedural_sun_color_;
    sky = BgfxResourceCache::ProceduralBakeSky(params, turn);
  } else if (sky_ibl_.valid) {
    sky = BgfxResourceCache::LoadBakeSky(game.GetSkyboxPath(), turn);
  }
  if (!sky.panorama.empty()) {
    sky.scale = SkyScale();
    return sky;
  }
  sky.zenith = lighting_.ambient;
  sky.ground = lighting_.ambient_ground;
  sky.scale = kRadianceScale;
  return sky;
}

void BgfxSceneRenderer::SyncGI(GameScene& game) {
  if (!settings_.gi_enabled || proxies_.empty()) {
    if (gi_active_ || gi_job_.valid()) ClearGI();
    gi_synced_for_map_ = false;
    return;
  }

  std::string map_key;
  auto* map_scene = dynamic_cast<MapScene*>(&game);
  if (map_scene) {
    if (map_scene->IsMapBusy()) return;
    map_key = map_scene->GetMapPath();
  }
  if (!gi_synced_for_map_ || map_key != gi_map_key_) {
    gi_synced_for_map_ = true;
    gi_map_key_ = map_key;
    ClearGI();
    gi_lights_ = lighting_;
    gi_sky_path_ = game.GetSkyboxPath();

    // A bake saved next to the map wins: the editor made it on purpose.
    if (map_scene && !map_key.empty()) {
      const auto project = map_scene->GetProject();
      fs::path file = project ? project->Resolve(map_key) : fs::path();
      if (!file.empty()) {
        file.replace_extension(".mgi");
        GIVolumeData volume;
        std::string error;
        if (os::Exists(file)) {
          if (LoadGIVolume(file.string(), &volume, &error) &&
              ApplyGI(std::move(volume))) {
            return;
          }
          PDebug::warn("Baked GI not used: {}. Bake the scene again", error);
        }
      }
    }

#if !defined(__EMSCRIPTEN__)
    const uint64_t hash = ComputeGISceneHash(game);
    std::string cache_file;
    if (const fs::path root = os::CacheDir(); !root.empty()) {
      const fs::path file = root / "gi" / std::format("{:016x}.mgi", hash);
      cache_file = file.string();
      GIVolumeData cached;
      if (os::Exists(file) && LoadGIVolume(cache_file, &cached) &&
          cached.scene_hash == hash && ApplyGI(std::move(cached))) {
        return;
      }
    }
    if (!settings_.gi_auto_bake ||
        bgfx::getRendererType() == bgfx::RendererType::Noop) {
      return;
    }
    auto scene = std::make_shared<GIBakeScene>(
        GIBakeScene::Collect(game, BakeSky(game)));
    if (scene->TriangleCount() < 32) return;
    GIBakeSettings settings = BakeSettings();
    if (!wait_for_gi_) {
      // Leave some cores to the game.
      settings.threads =
          static_cast<uint32_t>(std::max<size_t>(1, WorkerThreadCount() / 2));
    }
    gi_cancel_ = std::make_shared<std::atomic<bool>>(false);
    gi_job_ = std::async(
        std::launch::async, [scene, settings, cache_file, cancel = gi_cancel_] {
          BakeResult r;
          r.ok = scene->Bake(settings, &r.volume, &r.error, cancel.get());
          if (r.ok && !cache_file.empty()) {
            std::error_code ec;
            fs::create_directories(fs::path(cache_file).parent_path(), ec);
            SaveGIVolume(cache_file, r.volume);
          }
          return r;
        });
#endif
  }

  if (gi_job_.valid() &&
      (wait_for_gi_ || gi_job_.wait_for(std::chrono::seconds(0)) ==
                           std::future_status::ready)) {
    BakeResult r = gi_job_.get();
    if (r.ok) {
      ApplyGI(std::move(r.volume));
    } else {
      PDebug::warn("GI bake failed: {}", r.error);
    }
    gi_done_time_ = std::chrono::steady_clock::now();
  }
  FollowLights(game);
}

void BgfxSceneRenderer::FollowLights([[maybe_unused]] GameScene& game) {
#if !defined(__EMSCRIPTEN__)
  if (!gi_active_ || gi_job_.valid() || !settings_.gi_follow_lights ||
      !settings_.gi_auto_bake) {
    return;
  }
  const bool new_sky = game.GetSkyboxPath() != gi_sky_path_;
  if (!new_sky && !LightsDiffer(lighting_, gi_lights_)) {
    gi_change_seen_ = false;
    // A lamp may have been on for just the moment they were captured.
    if (!reflections_pending_ && reflections_ready_ > 0 &&
        LightsDiffer(lighting_, reflection_lights_)) {
      reflections_next_ = 0;
      reflections_pending_ = true;
    }
    return;
  }
  // Wait for a light to come to rest, but not for long: the sun may never.
  using namespace std::chrono_literals;
  const auto now = std::chrono::steady_clock::now();
  if (!gi_change_seen_ || LightsDiffer(lighting_, gi_seen_lights_)) {
    gi_change_seen_ = true;
    gi_seen_lights_ = lighting_;
    gi_change_time_ = now;
  }
  if (now - gi_change_time_ < 200ms && now - gi_done_time_ < 1s) return;
  gi_change_seen_ = false;
  gi_lights_ = lighting_;
  gi_sky_path_ = game.GetSkyboxPath();

  // A copy of a very large scene is not worth its memory.
  constexpr size_t kMaxTriangles = 3000000;
  if (!gi_scene_) {
    gi_scene_ = std::make_shared<GIBakeScene>(
        GIBakeScene::Collect(game, BakeSky(game)));
    if (gi_scene_->TriangleCount() > kMaxTriangles) {
      PDebug::warn(
          "The baked light does not follow the lights: the scene has {} "
          "triangles, and the limit is {}",
          gi_scene_->TriangleCount(), kMaxTriangles);
      *gi_scene_ = GIBakeScene();
    }
  } else if (gi_scene_->TriangleCount() > 0) {
    gi_scene_->Relight(lighting_, BakeSky(game));
  }
  if (gi_scene_->TriangleCount() < 32) return;
  GIBakeSettings settings = BakeSettings();
  settings.rays_per_probe = 96;
  settings.ray_budget = 2e7;
  settings.bounces = 3;
  settings.fit_density = 2.0f;
  settings.fit_rays = 96;
  settings.threads =
      static_cast<uint32_t>(std::max<size_t>(1, WorkerThreadCount() / 2));
  gi_cancel_ = std::make_shared<std::atomic<bool>>(false);
  gi_job_ = std::async(
      std::launch::async, [scene = gi_scene_, settings, cancel = gi_cancel_] {
        BakeResult r;
        r.ok = scene->Bake(settings, &r.volume, &r.error, cancel.get());
        return r;
      });
#endif
}

bool BgfxSceneRenderer::BakeSceneGINow(GameScene& game,
                                       const std::string& save_path,
                                       RenderHost::GIBakeResult* out,
                                       std::string* why) {
  if (why) why->clear();
  auto fail = [&](const std::string& reason) {
    if (why) *why = reason;
    return false;
  };
  if (!resources_) return fail("renderer not ready");
  const bool auto_bake = gi_synced_for_map_;
  gi_synced_for_map_ = true;  // no need to start a bake of its own
  if (auto* map_scene = dynamic_cast<MapScene*>(&game)) {
    gi_map_key_ = map_scene->GetMapPath();
  }
  CancelBake();
  SyncScene(game);
  const auto t0 = std::chrono::steady_clock::now();
  GIBakeSettings settings = BakeSettings();
  settings.rays_per_probe *= 2;
  settings.ray_budget *= 4.0;  // asked for, so take the time to do it well
  GIVolumeData volume;
  std::string err;
  if (!BakeSceneGI(game, BakeSky(game), settings, &volume, &err)) {
    gi_synced_for_map_ = auto_bake;
    return fail(err.empty() ? "GI bake failed" : err);
  }
  if (!save_path.empty() && !SaveGIVolume(save_path, volume, &err)) {
    return fail(err.empty() ? "could not save .mgi file" : err);
  }
  if (out) {
    out->baked = true;
    out->nx = static_cast<uint32_t>(volume.cells.x) * 3 + 1;
    out->ny = static_cast<uint32_t>(volume.cells.y) * 3 + 1;
    out->nz = static_cast<uint32_t>(volume.cells.z) * 3 + 1;
    out->path = save_path;
  }
  if (!ApplyGI(std::move(volume))) {
    return fail("could not upload the GI volume to the GPU");
  }
  if (out) {
    out->elapsed_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
  }
  return true;
}

void BgfxSceneRenderer::SyncReflections() {
  if (!reflections_pending_ || !gi_active_ || editor_fast_mode_) return;
  // A room probe placed by hand takes their place.
  if (lighting_.probes.placed && lighting_.probes.enabled) return;
  const size_t count = std::min<size_t>(gi_volume_.reflections.size(), 16);
  if (!resources_->EnsureReflections(static_cast<uint16_t>(count))) {
    reflections_pending_ = false;
    return;
  }
  if (reflections_next_ == 0) reflection_lights_ = lighting_;
  do {
    IblEnvironment image;
    capturing_ = true;
    const bool captured =
        CaptureRoom(gi_volume_.reflections[reflections_next_].position,
                    BgfxResourceCache::kReflectionSize, true, &image);
    capturing_ = false;
    if (!captured) {
      reflections_pending_ = false;
      return;
    }
    resources_->StoreReflection(Views::kIblBase,
                                static_cast<uint16_t>(reflections_next_),
                                image.prefilter);
    bgfx::frame();
    resources_->RetireIbl(image);
    ++reflections_next_;
    reflections_ready_ = std::max(reflections_ready_, reflections_next_);
  } while (wait_for_gi_ && reflections_next_ < count);
  // The shaders use them once all are there, so captures never show each other.
  if (reflections_next_ >= count) reflections_pending_ = false;
}

void BgfxSceneRenderer::SyncProbe(GameScene& game) {
  if (editor_fast_mode_) return;
  const ProbeVolumeData& probe = lighting_.probes;
  const bool wanted = probe.placed && probe.enabled;
  if (!wanted) {
    if (probe_wanted_ || probe_ibl_.valid) {
      probe_wanted_ = false;
      resources_->RetireIbl(probe_ibl_);
      probe_revision_ = 0;
      probe_capture_frame_ = 0;
    }
    return;
  }
  probe_wanted_ = true;

  if (probe.min != probe_values_.min || probe.max != probe_values_.max ||
      probe.intensity != probe_values_.intensity ||
      probe.bounces != probe_values_.bounces ||
      probe.capture_size != probe_values_.capture_size ||
      probe.include_emission != probe_values_.include_emission) {
    probe_values_ = probe;
    scene_revision_++;
  }
  if (scene_revision_ != probe_seen_revision_) {
    probe_seen_revision_ = scene_revision_;
    probe_change_frame_ = frame_;
  }

  const bool stale = !probe_ibl_.valid || probe_revision_ != scene_revision_;
  const bool settled = frame_ >= probe_change_frame_ + kProbeQuietFrames;
  const bool rested = probe_capture_frame_ == 0 ||
                      frame_ >= probe_capture_frame_ + kProbeMinInterval;
  if (stale && settled && rested) {
    const uint64_t rev = scene_revision_;
    probe_capture_frame_ = frame_;
    if (CaptureProbe(probe)) {
      probe_revision_ = rev;
    }
  }
}

bool BgfxSceneRenderer::EnsureProbeTargets(uint16_t size) {
  if (bgfx::isValid(probe_cube_) && probe_size_ == size) return true;
  DestroyProbeTargets();

  probe_cube_ =
      bgfx::createTextureCube(size, true, 1, bgfx::TextureFormat::RGBA16F,
                              BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP |
                                  BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP);
  const bgfx::TextureFormat::Enum depth_format =
      bgfx::isTextureValid(0, false, 1, bgfx::TextureFormat::D32F,
                           BGFX_TEXTURE_RT)
          ? bgfx::TextureFormat::D32F
          : bgfx::TextureFormat::D24S8;
  probe_depth_ = bgfx::createTexture2D(size, size, false, 1, depth_format,
                                       BGFX_TEXTURE_RT_WRITE_ONLY);
  if (!bgfx::isValid(probe_cube_) || !bgfx::isValid(probe_depth_)) {
    DestroyProbeTargets();
    return false;
  }
  for (uint16_t face = 0; face < 6; ++face) {
    // The mips are generated for the whole cube, so only the last face asks.
    bgfx::Attachment atts[2];
    atts[0].init(
        probe_cube_, bgfx::Access::Write, face, 1, 0,
        face == 5 ? BGFX_ATTACHMENT_AUTO_GEN_MIPS : BGFX_ATTACHMENT_NONE);
    atts[1].init(probe_depth_, bgfx::Access::Write, 0, 1, 0,
                 BGFX_ATTACHMENT_NONE);
    probe_fbs_[face] = bgfx::createFrameBuffer(2, atts, false);
    if (!bgfx::isValid(probe_fbs_[face])) {
      DestroyProbeTargets();
      return false;
    }
  }
  probe_size_ = size;
  return true;
}

void BgfxSceneRenderer::DestroyProbeTargets() {
  for (bgfx::FrameBufferHandle& fb : probe_fbs_) {
    if (bgfx::isValid(fb)) bgfx::destroy(fb);
    fb = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(probe_cube_)) bgfx::destroy(probe_cube_);
  if (bgfx::isValid(probe_depth_)) bgfx::destroy(probe_depth_);
  probe_cube_ = BGFX_INVALID_HANDLE;
  probe_depth_ = BGFX_INVALID_HANDLE;
  probe_size_ = 0;
}

bool BgfxSceneRenderer::CaptureRoom(const glm::vec3& center, uint16_t size,
                                    bool emission, IblEnvironment* out) {
  if (!shaders_ || !resources_ ||
      bgfx::getRendererType() == bgfx::RendererType::Noop) {
    return false;
  }
  if (!EnsureProbeTargets(size)) {
    PDebug::warn("BgfxSceneRenderer: could not allocate the {}px light probe",
                 size);
    return false;
  }

  bgfx::ProgramHandle p_opaque =
      shaders_->GetProgram("vs_forward", "fs_forward_pbr");
  bgfx::ProgramHandle p_skinned =
      shaders_->GetProgram("vs_forward_skinned", "fs_forward_pbr");
  bgfx::ProgramHandle p_masked =
      shaders_->GetProgram("vs_forward", "fs_forward_masked");
  bgfx::ProgramHandle p_unlit = shaders_->GetProgram("vs_forward", "fs_unlit");
  bgfx::ProgramHandle p_sky = shaders_->GetProgram("vs_skybox", "fs_skybox");
  if (!bgfx::isValid(p_opaque)) return false;

  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;
  const uint64_t depth_test =
      reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL : BGFX_STATE_DEPTH_TEST_LEQUAL;
  const ShaderUniforms& u = shaders_->Uniforms();

  // Faces in cubemap order with the direction that is up in each image. Seen
  // from inside, a cubemap's images are mirrored, so the projection flips x;
  // where images start at the bottom row (OpenGL) it flips y as well.
  static const glm::vec3 kDirs[6] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                     {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
  static const glm::vec3 kUps[6] = {{0, 1, 0}, {0, 1, 0}, {0, 0, -1},
                                    {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};
  constexpr float kNear = 0.02f;
  constexpr float kFar = 200.0f;
  glm::mat4 proj =
      glm::perspectiveRH_ZO(glm::radians(90.0f), 1.0f, kNear, kFar);
  proj[0][0] = -proj[0][0];
  if (caps->originBottomLeft) proj[1][1] = -proj[1][1];
  const uint64_t front_face = caps->originBottomLeft ? BGFX_STATE_FRONT_CCW : 0;
  const glm::mat4 api_proj =
      MakeRenderProjection(proj, reverse_z, caps->homogeneousDepth);

  // Fog belongs to the viewing camera, not to the light in the room.
  RenderSettings settings = settings_;
  settings.fog_enabled = false;

  RenderProbeShadows(Views::kProbeShadowBase, center);
  screen_light_ = 0.0f;  // that was the main view's
  {
    for (int face = 0; face < 6; ++face) {
      RenderCamera cam;
      cam.position = center;
      cam.view = glm::lookAtRH(center, center + kDirs[face], kUps[face]);
      cam.projection = proj;
      cam.near_clip = kNear;
      cam.far_clip = kFar;
      cam.background = probe_background_;

      const bgfx::ViewId v =
          static_cast<bgfx::ViewId>(Views::kProbeCaptureBase + face);
      bgfx::setViewName(v, "Probe Capture");
      bgfx::setViewFrameBuffer(v, probe_fbs_[face]);
      bgfx::setViewRect(v, 0, 0, probe_size_, probe_size_);
      bgfx::setViewClear(v, BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH, 0x000000ff,
                         reverse_z ? 0.0f : 1.0f, 0);
      bgfx::setViewTransform(v, &cam.view[0][0], &api_proj[0][0]);
      bgfx::touch(v);

      const CulledRenderLists lists =
          BuildRenderLists(cam, 0xffffffffu, false, false);
      BindFrameAndLightingUniforms(cam, settings, api_proj * cam.view,
                                   probe_size_, probe_size_, false, kFar);

      for (const DrawCommand& dc : lists.opaque_single) {
        bgfx::ProgramHandle prog = p_opaque;
        if (dc.mat.unlit) {
          prog = p_unlit;
        } else if (dc.bones && bgfx::isValid(p_skinned)) {
          prog = p_skinned;
        } else if (dc.mat.alpha_masked && bgfx::isValid(p_masked)) {
          prog = p_masked;
        }
        uint64_t state = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                         BGFX_STATE_WRITE_Z | depth_test | front_face;
        if (!dc.mat.double_sided) state |= BGFX_STATE_CULL_CCW;
        if (!shaders_->IsWebGlBackend()) {
          bgfx::setTexture(11, u.s_cluster_grid, resources_->BlackTexture());
          bgfx::setTexture(12, u.s_cluster_indices, resources_->BlackTexture());
          bgfx::setTexture(13, u.s_light_data, resources_->BlackTexture());
          bgfx::setTexture(15, u.s_gtao, resources_->WhiteTexture());
        }
        DrawCommand captured = dc;
        // The mirror image of a lamp is a pinpoint far too bright to filter: it
        // would come back as specks on everything the probe lights.
        captured.mat.pbr_params.y = std::max(dc.mat.pbr_params.y, 0.3f);
        if (!emission) {
          // An area light stands for the glow of these surfaces.
          captured.mat.emissive =
              glm::vec4(0.0f, 0.0f, 0.0f, dc.mat.emissive.w);
        }
        SubmitDraw(v, prog, captured, state);
      }

      if (bgfx::isValid(p_sky)) {
        const bgfx::ViewId sv =
            static_cast<bgfx::ViewId>(Views::kProbeSkyBase + face);
        bgfx::setViewName(sv, "Probe Sky");
        bgfx::setViewFrameBuffer(sv, probe_fbs_[face]);
        bgfx::setViewRect(sv, 0, 0, probe_size_, probe_size_);
        bgfx::setViewClear(sv, BGFX_CLEAR_NONE);
        const glm::mat4 rot_view = glm::mat4(glm::mat3(cam.view));
        bgfx::setViewTransform(sv, &rot_view[0][0], &api_proj[0][0]);
        SubmitSky(sv, p_sky, probe_background_, sky_ibl_.valid);
      }
    }
  }

  const bool filtered = resources_->FilterCubemapToIbl(
      probe_cube_, probe_size_, *shaders_, Views::kIblBase, *out, false);
  // The next capture reuses these views, so let them run first.
  bgfx::frame();
  return filtered;
}

bool BgfxSceneRenderer::CaptureProbe(const ProbeVolumeData& probe) {
  const uint16_t size = static_cast<uint16_t>(std::bit_floor(
      static_cast<uint32_t>(std::clamp(probe.capture_size, 64, 1024))));
  const glm::vec3 center = (probe.min + probe.max) * 0.5f;
  // Start again from the scene's own light, not the previous capture's, so a
  // recapture does not pile bounces on top of old bounces.
  resources_->RetireIbl(probe_ibl_);
  const int bounces = std::clamp(probe.bounces, 1, 4);
  for (int bounce = 0; bounce < bounces; ++bounce) {
    IblEnvironment next;
    if (!CaptureRoom(center, size, probe.include_emission, &next)) return false;
    resources_->RetireIbl(probe_ibl_);
    probe_ibl_ = next;
    // The user's intensity scales only the light that ends up on screen; a
    // bounce lights the next one at face value or the factor would compound.
    probe_scale_ =
        bounce == bounces - 1 ? std::max(probe.intensity, 0.0f) : 1.0f;
  }
  probe_captures_++;
  return true;
}

void BgfxSceneRenderer::SubmitSky(bgfx::ViewId view, bgfx::ProgramHandle prog,
                                  const glm::vec4& background,
                                  bool panorama) const {
  const ShaderUniforms& u = shaders_->Uniforms();
  const bool reverse_z = !bgfx::getCaps()->homogeneousDepth;
  const float clip[4] = {reverse_z ? 0.0f : 1.0f, reverse_z ? 1.0f : 0.0f,
                         bgfx::getCaps()->originBottomLeft ? 1.0f : 0.0f,
                         1000.0f};
  const float ssr[4] = {0.0f, 0.0f, 0.0f, panorama ? 1.0f : 0.0f};
  const glm::vec3 lin =
      SrgbToLinear(glm::clamp(glm::vec3(background), 0.0f, 1.0f));
  const glm::vec4 sky = panorama
                            ? glm::vec4(glm::radians(settings_.skybox_rotation),
                                        SkyScale(), 0.0f, 0.0f)
                            : glm::vec4(lin, 1.0f);
  bgfx::setUniform(u.clip_params, clip);
  bgfx::setUniform(u.ssr_params, ssr);
  bgfx::setUniform(u.outline_color, &sky.x);
  bgfx::setTexture(8, u.s_tex_ibl_prefilter,
                   panorama && bgfx::isValid(sky_ibl_.sky_cube)
                       ? sky_ibl_.sky_cube
                       : resources_->BlackCubeTexture());
  bgfx::setVertexBuffer(0, resources_->FullscreenVb());
  // The sky sits exactly on the far plane, where nothing was drawn.
  bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                 (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                            : BGFX_STATE_DEPTH_TEST_LEQUAL));
  bgfx::submit(view, prog);
}

float BgfxSceneRenderer::SkyScale() const {
  float lux = std::max(lighting_.environment_intensity, 0.0f);
  if (procedural_sky_active_ && lux <= 0.0f) lux = 30000.0f;
  return lux * kLuxToSceneHdr;
}

bool BgfxSceneRenderer::BakeProbesNow(GameScene& game, int override_bounces,
                                      int override_capture_size,
                                      RenderHost::LightProbeBakeResult* out,
                                      std::string* why) {
  if (why) why->clear();
  SyncScene(game);
  ProbeVolumeData probe = lighting_.probes;
  if (!probe.placed || !probe.enabled) {
    if (why) *why = "no enabled LightProbeVolume in scene";
    return false;
  }
  if (override_bounces > 0) probe.bounces = override_bounces;
  if (override_capture_size > 0) probe.capture_size = override_capture_size;

  const auto t0 = std::chrono::steady_clock::now();
  if (!CaptureProbe(probe)) {
    if (why) *why = "probe capture failed";
    return false;
  }
  probe_wanted_ = true;
  probe_values_ = probe;
  probe_revision_ = scene_revision_;
  probe_capture_frame_ = frame_;
  if (out) {
    out->baked = true;
    out->capture_count = probe_captures_;
    out->bounces = std::clamp(probe.bounces, 1, 4);
    out->capture_size = probe_size_;
    out->center = (probe.min + probe.max) * 0.5f;
    out->elapsed_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
  }
  return true;
}

CulledRenderLists BgfxSceneRenderer::BuildRenderLists(
    const RenderCamera& cam, uint32_t culling_mask, bool for_shadows,
    bool allow_instancing) const {
  CulledRenderLists out;
  const glm::mat4 vp = cam.projection * cam.view;
  const FrustumPlanes frustum = FrustumPlanes::FromViewProj(vp);

  std::vector<DrawCommand> opaque_candidates;
  opaque_candidates.reserve(proxies_.size());

  for (const auto& [entity, proxy] : proxies_) {
    if (!proxy.visible) continue;
    if (for_shadows && !proxy.cast_shadows) continue;
    if ((proxy.layer_bit & culling_mask) == 0 &&
        (proxy.rendering_layers & settings_.outline_layers) == 0) {
      continue;
    }

    for (const DrawProxy& dp : proxy.draws) {
      if (!dp.visible || !dp.mesh) continue;
      if (for_shadows && dp.mat.transparent) continue;

      const glm::mat4 draw_world = proxy.world * dp.local;
      glm::vec3 wmin, wmax;
      if (dp.skin_matrices.empty()) {
        TransformAabb(draw_world, dp.mesh->bounds_min, dp.mesh->bounds_max,
                      wmin, wmax);
      } else {
        TransformAabb(proxy.world, proxy.bounds_min, proxy.bounds_max, wmin,
                      wmax);
      }

      if (!frustum.IntersectsAabb(wmin, wmax)) {
        out.total_candidates++;
        out.culled_count++;
        continue;
      }

      const glm::vec3 center = (wmin + wmax) * 0.5f;
      const float depth = glm::length(center - cam.position);

      auto emit_slice = [&](uint32_t start_idx, uint32_t idx_cnt,
                            const glm::vec3& smin, const glm::vec3& smax) {
        out.total_candidates++;
        DrawCommand cmd;
        cmd.mesh = dp.mesh;
        cmd.start_index = start_idx;
        cmd.index_count = idx_cnt;
        cmd.world = draw_world;
        cmd.prev_world = proxy.prev_world * dp.prev_local;
        cmd.world_min = smin;
        cmd.world_max = smax;
        cmd.mat = dp.mat;
        if (cmd.mat.transmissive) {
          const glm::vec3 size = dp.mesh->bounds_max - dp.mesh->bounds_min;
          ResolveRefraction(glm::length(glm::vec3(draw_world[0])) * size.x,
                            glm::length(glm::vec3(draw_world[1])) * size.y,
                            glm::length(glm::vec3(draw_world[2])) * size.z,
                            probe_ibl_.valid, cmd.mat);
        }
        cmd.bones = dp.skin_matrices.empty() ? nullptr : &dp.skin_matrices;
        cmd.rendering_layers = proxy.rendering_layers;
        cmd.blend_order = proxy.blend_order;
        cmd.cast_shadows = proxy.cast_shadows;
        cmd.view_depth = depth;

        const uint64_t qdepth =
            static_cast<uint64_t>(std::clamp(depth * 100.0f, 0.0f, 1048575.0f));
        const uint64_t mesh_id = dp.mesh->vb.idx & 0xFFFull;
        const uint64_t mat_id = dp.mat.hash & 0xFFFFFFFull;

        if (!for_shadows &&
            (proxy.rendering_layers & settings_.outline_layers) != 0) {
          out.outline_draws.push_back(cmd);
        }

        if ((proxy.layer_bit & culling_mask) == 0) return;

        if (cmd.mat.transmissive && !for_shadows) {
          cmd.sort_key =
              (uint64_t(cmd.blend_order & 0x7FFFu) << 49) |
              ((0x1FFFFFFull - std::min<uint64_t>(qdepth, 0x1FFFFFFull))
               << 24) |
              (mat_id & 0xFFFFFFull);
          out.transmissive_draws.push_back(std::move(cmd));
        } else if (cmd.mat.transparent && !for_shadows) {
          const uint64_t inv_d =
              0x1FFFFFFull - std::min<uint64_t>(qdepth, 0x1FFFFFFull);
          cmd.sort_key = (uint64_t(cmd.blend_order & 0x7FFFu) << 49) |
                         (inv_d << 24) | (mat_id & 0xFFFFFFull);
          out.transparent_draws.push_back(std::move(cmd));
        } else {
          const uint64_t bucket =
              (cmd.mat.unlit ? 2ull : (cmd.mat.alpha_masked ? 1ull : 0ull));
          cmd.sort_key = (bucket << 60) | ((mat_id & 0xFFFFFFFull) << 32) |
                         (mesh_id << 20) | (qdepth & 0xFFFFFull);
          opaque_candidates.push_back(std::move(cmd));
        }
      };

      if (!dp.mesh->clusters.empty() && !dp.mesh->skinned) {
        for (const MeshCluster& cl : dp.mesh->clusters) {
          glm::vec3 cmin, cmax;
          TransformAabb(draw_world, cl.bounds_min, cl.bounds_max, cmin, cmax);
          if (!frustum.IntersectsAabb(cmin, cmax)) {
            out.total_candidates++;
            out.culled_count++;
            continue;
          }
          emit_slice(cl.first_index, cl.index_count, cmin, cmax);
        }
      } else {
        emit_slice(0, dp.mesh->index_count, wmin, wmax);
      }
    }
  }

  // Draw commands are big, so sort their keys and look them up in that order.
  std::vector<std::pair<uint64_t, uint32_t>> order(opaque_candidates.size());
  for (uint32_t n = 0; n < order.size(); ++n) {
    order[n] = {opaque_candidates[n].sort_key, n};
  }
  std::sort(order.begin(), order.end());
  const auto candidate = [&](size_t n) -> DrawCommand& {
    return opaque_candidates[order[n].second];
  };
  const auto by_key = [](const DrawCommand& a, const DrawCommand& b) {
    return a.sort_key < b.sort_key;
  };
  std::stable_sort(out.transparent_draws.begin(), out.transparent_draws.end(),
                   by_key);
  std::stable_sort(out.transmissive_draws.begin(), out.transmissive_draws.end(),
                   by_key);

  // Auto-instancing: group contiguous static opaque candidates sharing
  // (mesh, start_index, index_count, material hash) when count >= 2.
  const bool instancing_supported = allow_instancing;
  size_t i = 0;
  while (i < opaque_candidates.size()) {
    const DrawCommand& first = candidate(i);
    if (!instancing_supported || first.bones != nullptr ||
        IsMirrored(first.world)) {
      out.opaque_single.push_back(std::move(candidate(i)));
      ++i;
      continue;
    }
    size_t j = i + 1;
    while (j < opaque_candidates.size()) {
      const DrawCommand& next = candidate(j);
      if (next.bones != nullptr || next.mesh != first.mesh ||
          next.start_index != first.start_index ||
          next.index_count != first.index_count ||
          next.mat.hash != first.mat.hash || IsMirrored(next.world)) {
        break;
      }
      ++j;
    }
    const size_t run = j - i;
    if (run >= 2) {
      InstancedBatch batch;
      batch.mesh = first.mesh;
      batch.start_index = first.start_index;
      batch.index_count = first.index_count;
      batch.mat = first.mat;
      batch.sort_key = first.sort_key;
      batch.bounds_min = first.world_min;
      batch.bounds_max = first.world_max;
      batch.worlds.reserve(run);
      batch.motions.reserve(run);
      for (size_t k = i; k < j; ++k) {
        batch.worlds.push_back(candidate(k).world);
        batch.motions.push_back(candidate(k).world[3] -
                                candidate(k).prev_world[3]);
        batch.bounds_min = glm::min(batch.bounds_min, candidate(k).world_min);
        batch.bounds_max = glm::max(batch.bounds_max, candidate(k).world_max);
      }
      out.opaque_batches.push_back(std::move(batch));
    } else {
      out.opaque_single.push_back(std::move(candidate(i)));
    }
    i = j;
  }

  return out;
}

bgfx::TextureHandle BgfxSceneRenderer::CreateShadowTexture(uint16_t size) {
  // Fetches compare with the stored depth and blend the four results.
  const uint64_t compare = bgfx::getCaps()->homogeneousDepth
                               ? BGFX_SAMPLER_COMPARE_LEQUAL
                               : BGFX_SAMPLER_COMPARE_GEQUAL;
  for (const bgfx::TextureFormat::Enum fmt :
       {bgfx::TextureFormat::D32F, bgfx::TextureFormat::D24S8,
        bgfx::TextureFormat::D16}) {
    if (!bgfx::isTextureValid(0, false, 1, fmt, BGFX_TEXTURE_RT)) continue;
    return bgfx::createTexture2D(size, size, false, 1, fmt,
                                 BGFX_TEXTURE_RT | compare |
                                     BGFX_SAMPLER_U_CLAMP |
                                     BGFX_SAMPLER_V_CLAMP);
  }
  return BGFX_INVALID_HANDLE;
}

void BgfxSceneRenderer::EnsureShadowAtlas(uint16_t size) {
  if (bgfx::isValid(shadow_fb_) && shadow_atlas_size_ == size) return;
  if (bgfx::isValid(shadow_fb_)) {
    bgfx::destroy(shadow_fb_);
    shadow_fb_ = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(shadow_atlas_)) {
    bgfx::destroy(shadow_atlas_);
    shadow_atlas_ = BGFX_INVALID_HANDLE;
  }
  if (bgfx::getRendererType() == bgfx::RendererType::Noop) return;

  shadow_atlas_ = CreateShadowTexture(size);
  if (bgfx::isValid(shadow_atlas_)) {
    shadow_fb_ = bgfx::createFrameBuffer(1, &shadow_atlas_, false);
    shadow_atlas_size_ = size;
  }
}

void BgfxSceneRenderer::RenderShadows(bgfx::ViewId base_view,
                                      const RenderCamera& main_cam) {
  const float near_c = std::max(main_cam.near_clip, 0.1f);
  const float far_c = std::min(std::max(lighting_.shadow_distance, 5.0f),
                               std::max(main_cam.far_clip, near_c + 5.0f));
  constexpr float kLambda = 0.65f;
  float splits[5] = {near_c, 0, 0, 0, far_c};
  for (int i = 1; i < 4; ++i) {
    const float f = static_cast<float>(i) / 4.0f;
    const float log_s = near_c * std::pow(far_c / near_c, f);
    const float lin_s = near_c + (far_c - near_c) * f;
    splits[i] = kLambda * log_s + (1.0f - kLambda) * lin_s;
  }

  const glm::mat4 inv_cam_vp =
      glm::inverse(main_cam.projection * main_cam.view);
  // NDC depth of a point `dist` in front of the camera.
  const auto proj_z = [&](float dist) {
    const glm::vec4 v =
        main_cam.projection * glm::vec4(0.0f, 0.0f, -dist, 1.0f);
    return std::clamp(v.z / std::max(std::abs(v.w), 1e-6f), 0.0f, 1.0f);
  };

  std::array<ShadowFit, 4> fits;
  for (int c = 0; c < 4; ++c) {
    const float ndc_z[2] = {proj_z(splits[c]), proj_z(splits[c + 1])};
    glm::vec3 corners[8];
    for (int i = 0; i < 8; ++i) {
      const glm::vec4 w =
          inv_cam_vp * glm::vec4((i & 1) ? 1.0f : -1.0f, (i & 2) ? 1.0f : -1.0f,
                                 ndc_z[i >> 2], 1.0f);
      corners[i] = glm::vec3(w) / w.w;
      fits[c].center += corners[i] / 8.0f;
    }
    for (const glm::vec3& corner : corners) {
      fits[c].radius =
          std::max(fits[c].radius, glm::length(corner - fits[c].center));
    }
    fits[c].radius = std::ceil(fits[c].radius * 16.0f) / 16.0f;
  }
  KeepShadowCascades(fits, main_cam.culling_mask);
  RenderShadowCascades(base_view, fits, far_c, main_cam.culling_mask);
}

// Decides which cascades can be used again. Each one is drawn a little larger
// than needed, so it serves until the camera leaves that margin or something in
// the scene changes. While things move, the two far cascades take turns.
void BgfxSceneRenderer::KeepShadowCascades(std::array<ShadowFit, 4>& fits,
                                           uint32_t culling_mask) {
  const bool same_light =
      cascade_light_ == lighting_.direction && cascade_mask_ == culling_mask;
  cascade_light_ = lighting_.direction;
  cascade_mask_ = culling_mask;
  const bool animated = HasAnimatedCasters();
  constexpr float kMargin[4] = {1.1f, 1.15f, 1.2f, 1.2f};
  for (int c = 0; c < 4; ++c) {
    CachedCascade& kept = cascades_[c];
    const bool covers =
        glm::distance(kept.fit.center, fits[c].center) + fits[c].radius <=
            kept.fit.radius &&
        kept.fit.radius <= fits[c].radius * kMargin[c] * 1.1f;
    const bool changed = animated || kept.revision != scene_revision_;
    const bool my_turn = c < 2 || frame_ % 2 == static_cast<uint64_t>(c - 2);
    if (kept.valid && same_light && covers && (!changed || !my_turn)) {
      fits[c] = kept.fit;
      kept.fresh = true;
      continue;
    }
    fits[c].radius = std::ceil(fits[c].radius * kMargin[c] * 16.0f) / 16.0f;
    kept = {fits[c], scene_revision_, true, false};
  }
}

bool BgfxSceneRenderer::HasAnimatedCasters() const {
  return std::any_of(proxies_.begin(), proxies_.end(), [](const auto& item) {
    return item.second.visible && item.second.cast_shadows &&
           std::any_of(
               item.second.draws.begin(), item.second.draws.end(),
               [](const DrawProxy& d) { return !d.skin_matrices.empty(); });
  });
}

void BgfxSceneRenderer::RenderProbeShadows(bgfx::ViewId base_view,
                                           const glm::vec3& center) {
  // The probe looks every way at once, so nest the cascades around it.
  const float far_c = std::max(lighting_.shadow_distance, 5.0f);
  std::array<ShadowFit, 4> fits;
  for (int c = 0; c < 4; ++c) {
    fits[c] = {center, far_c / static_cast<float>(1 << (2 * (3 - c)))};
  }
  cascades_ = {};  // the atlas no longer holds the camera's
  RenderShadowCascades(base_view, fits, far_c, 0xffffffffu);
}

void BgfxSceneRenderer::RenderShadowCascades(
    bgfx::ViewId base_view, const std::array<ShadowFit, 4>& fits,
    float far_distance, uint32_t culling_mask) {
  shadows_active_ = false;
  if (!lighting_.cast_shadows || editor_fast_mode_ ||
      bgfx::getRendererType() == bgfx::RendererType::Noop) {
    cascades_ = {};
    return;
  }

  const uint16_t atlas_size = shaders_->IsWebGlBackend() ? 2048 : 4096;
  if (shadow_atlas_size_ != atlas_size) {
    for (CachedCascade& kept : cascades_) kept.fresh = false;
  }
  EnsureShadowAtlas(atlas_size);
  if (!bgfx::isValid(shadow_fb_)) return;

  const bool reverse_z = !bgfx::getCaps()->homogeneousDepth;
  const bool homogeneous = bgfx::getCaps()->homogeneousDepth;
  const uint16_t quad_size = atlas_size / 2;
  const glm::vec3 sun_dir = SafeNorm(
      lighting_.direction, glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f)));
  const glm::vec3 up_ref = std::abs(sun_dir.y) > 0.99f
                               ? glm::vec3(0.0f, 0.0f, 1.0f)
                               : glm::vec3(0.0f, 1.0f, 0.0f);
  const glm::mat3 to_light =
      glm::mat3(glm::lookAtRH(glm::vec3(0.0f), sun_dir, up_ref));
  shadow_far_ = far_distance;

  for (int c = 0; c < 4; ++c) {
    if (cascades_[c].valid && cascades_[c].fresh) continue;
    const float radius = fits[c].radius;
    // Move the cascade in whole texels, so shadow edges stay still while the
    // camera moves.
    const float texel = (2.0f * radius) / static_cast<float>(quad_size);
    glm::vec3 snapped = to_light * fits[c].center;
    snapped.x = std::floor(snapped.x / texel) * texel;
    snapped.y = std::floor(snapped.y / texel) * texel;
    const glm::vec3 center = glm::transpose(to_light) * snapped;

    // Reach far enough back toward the sun to catch casters out of view.
    constexpr float kCasterReach = 60.0f;
    const float depth_range = 2.0f * (radius + kCasterReach);
    RenderCamera shadow_cam;
    shadow_cam.position = center - sun_dir * (radius + kCasterReach);
    shadow_cam.view = glm::lookAtRH(shadow_cam.position, center, up_ref);
    shadow_cam.projection =
        glm::orthoRH_ZO(-radius, radius, -radius, radius, 0.0f, depth_range);
    const glm::mat4 api_proj =
        MakeRenderProjection(shadow_cam.projection, reverse_z, homogeneous);
    // The lit shaders compare against what the atlas holds, so they need the
    // projection it was rendered with.
    shadow_view_projs_[c] = api_proj * shadow_cam.view;
    shadow_cascades_[c] =
        glm::vec4((homogeneous ? 2.0f : 1.0f) / depth_range, texel, 0.0f, 0.0f);

    const bgfx::ViewId v = static_cast<bgfx::ViewId>(base_view + c);
    bgfx::setViewName(v, "CSM Shadow Cascade");
    bgfx::setViewFrameBuffer(v, shadow_fb_);
    bgfx::setViewRect(v, static_cast<uint16_t>((c & 1) * quad_size),
                      static_cast<uint16_t>((c >> 1) * quad_size), quad_size,
                      quad_size);
    bgfx::setViewClear(v, BGFX_CLEAR_DEPTH, 0, reverse_z ? 0.0f : 1.0f, 0);
    bgfx::setViewTransform(v, &shadow_cam.view[0][0], &api_proj[0][0]);
    bgfx::touch(v);

    DrawShadowCasters(v, shadow_cam, culling_mask);
  }
  shadows_active_ = true;
}

void BgfxSceneRenderer::DrawShadowCasters(bgfx::ViewId v,
                                          const RenderCamera& cam,
                                          uint32_t culling_mask) const {
  bgfx::ProgramHandle p_static = shaders_->GetProgram("vs_depth", "fs_depth");
  bgfx::ProgramHandle p_skinned =
      shaders_->GetProgram("vs_depth_skinned", "fs_depth");
  bgfx::ProgramHandle p_inst =
      shaders_->GetProgram("vs_depth_instanced", "fs_depth");
  bgfx::ProgramHandle p_masked =
      shaders_->GetProgram("vs_depth", "fs_depth_masked");
  if (!bgfx::isValid(p_static)) return;

  const bool reverse_z = !bgfx::getCaps()->homogeneousDepth;
  const CulledRenderLists lists =
      BuildRenderLists(cam, culling_mask, true, true);
  const uint64_t depth_state = BGFX_STATE_WRITE_Z |
                               (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                                          : BGFX_STATE_DEPTH_TEST_LEQUAL) |
                               BGFX_STATE_FRONT_CCW;

  for (const InstancedBatch& batch : lists.opaque_batches) {
    if (batch.mat.alpha_masked || !bgfx::isValid(p_inst)) {
      for (const glm::mat4& w : batch.worlds) {
        DrawCommand dc;
        dc.mesh = batch.mesh;
        dc.start_index = batch.start_index;
        dc.index_count = batch.index_count;
        dc.world = w;
        dc.mat = batch.mat;
        uint64_t st = depth_state;
        if (!dc.mat.double_sided) st |= BGFX_STATE_CULL_CCW;
        SubmitDraw(v,
                   dc.mat.alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                                  : p_static,
                   dc, st, BGFX_INVALID_HANDLE, MaterialUse::kDepth);
      }
    } else {
      uint64_t st = depth_state;
      if (!batch.mat.double_sided) st |= BGFX_STATE_CULL_CCW;
      SubmitInstancedBatch(v, p_inst, batch, st, MaterialUse::kDepth);
    }
  }
  for (const DrawCommand& dc : lists.opaque_single) {
    bgfx::ProgramHandle prog =
        dc.bones && bgfx::isValid(p_skinned)
            ? p_skinned
            : (dc.mat.alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                              : p_static);
    uint64_t st = depth_state;
    if (!dc.mat.double_sided) st |= BGFX_STATE_CULL_CCW;
    SubmitDraw(v, prog, dc, st, BGFX_INVALID_HANDLE, MaterialUse::kDepth);
  }
}

void BgfxSceneRenderer::RenderLocalShadows() {
  const bool enabled =
      !editor_fast_mode_ && bgfx::getRendererType() != bgfx::RendererType::Noop;
  const bool small = shaders_->IsWebGlBackend();
  // Hand out tiles in light order: one for each lit side of an area light, then
  // six for a point light. Lights past the last tile go without.
  const int most = small ? 16 : kMaxLocalTiles;
  std::array<float, kMaxPointShadows> points;
  points.fill(-1.0f);
  std::array<float, kMaxAreaShadows> areas;
  areas.fill(-1.0f);
  int tiles = 0;
  for (size_t i = 0;
       enabled && i < std::min(lighting_.area_lights.size(), areas.size());
       ++i) {
    if (lighting_.area_lights[i].shadows == 0 || tiles + 1 > most) continue;
    areas[i] = static_cast<float>(tiles++);
  }
  for (size_t i = 0;
       enabled && i < std::min(lighting_.point_lights.size(), points.size());
       ++i) {
    if (lighting_.point_lights[i].shadows == 0 || tiles + 6 > most) continue;
    points[i] = static_cast<float>(tiles);
    tiles += 6;
  }

  // Still scenes keep the maps they have. Skinned meshes move without changing
  // the scene revision.
  const bool moved = points != point_tiles_ || areas != area_tiles_ ||
                     local_shadow_revision_ != scene_revision_ ||
                     HasAnimatedCasters();
  point_tiles_ = points;
  area_tiles_ = areas;
  local_shadow_revision_ = scene_revision_;
  if (tiles == 0) {
    local_dirty_.clear();
    return;
  }

  int grid = 4;
  while (grid * grid < tiles) grid += 2;
  const uint16_t size = small || grid == 4 ? 2048 : 4096;
  if (!bgfx::isValid(local_fb_) || local_atlas_size_ != size) {
    if (bgfx::isValid(local_fb_)) bgfx::destroy(local_fb_);
    resources_->DeferDestroy(local_atlas_);
    local_fb_ = BGFX_INVALID_HANDLE;
    local_atlas_ = CreateShadowTexture(size);
    if (!bgfx::isValid(local_atlas_)) return;
    local_fb_ = bgfx::createFrameBuffer(1, &local_atlas_, false);
    local_atlas_size_ = size;
    local_dirty_.clear();
  }
  if (grid != local_grid_) local_dirty_.clear();
  local_grid_ = grid;
  if (moved || local_dirty_.size() != static_cast<size_t>(tiles)) {
    local_dirty_.assign(static_cast<size_t>(tiles), 1);
  }
  if (std::none_of(local_dirty_.begin(), local_dirty_.end(),
                   [](uint8_t d) { return d != 0; })) {
    return;
  }

  const uint16_t tile_size = static_cast<uint16_t>(size / grid);
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;
  bgfx::ViewId next_view = Views::kLocalShadowBase;
  constexpr int kTilesPerFrame = 16;  // as many views as are set aside

  const auto render_tile = [&](int tile, const glm::vec3& eye,
                               const glm::vec3& dir, const glm::vec3& up,
                               float fov, float range) {
    RenderCamera cam;
    cam.position = eye;
    cam.view = glm::lookAtRH(eye, eye + dir, up);
    cam.projection =
        glm::perspectiveRH_ZO(fov, 1.0f, 0.05f, std::max(range, 0.1f));
    const glm::mat4 api_proj =
        MakeRenderProjection(cam.projection, reverse_z, caps->homogeneousDepth);

    const bgfx::ViewId v = next_view++;
    bgfx::setViewName(v, "Local Shadow");
    bgfx::setViewFrameBuffer(v, local_fb_);
    bgfx::setViewRect(v, static_cast<uint16_t>((tile % grid) * tile_size),
                      static_cast<uint16_t>((tile / grid) * tile_size),
                      tile_size, tile_size);
    bgfx::setViewClear(v, BGFX_CLEAR_DEPTH, 0, reverse_z ? 0.0f : 1.0f, 0);
    bgfx::setViewTransform(v, &cam.view[0][0], &api_proj[0][0]);
    bgfx::touch(v);
    DrawShadowCasters(v, cam, 0xffffffffu);
    return api_proj * cam.view;
  };

  // Faces in cubemap order, matching PointShadowCoord in common.sh.
  static const glm::vec3 kDirs[6] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                     {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
  const auto draw = [&](int tile) {
    for (size_t i = 0; i < areas.size(); ++i) {
      if (areas[i] < 0.0f || static_cast<int>(areas[i]) != tile) continue;
      const AreaLightData& a = lighting_.area_lights[i];
      constexpr float kFov = glm::radians(140.0f);
      local_view_projs_[tile] = render_tile(
          tile, a.position,
          SafeNorm(glm::cross(a.right, a.up), glm::vec3(0.0f, -1.0f, 0.0f)),
          SafeNorm(a.up, glm::vec3(0.0f, 1.0f, 0.0f)), kFov, a.range);
      local_params_[tile] = glm::vec4(
          2.0f * std::tan(kFov * 0.5f) / static_cast<float>(tile_size),
          std::clamp(a.shadow_bias, 0.0f, 0.2f), a.shadows == 2 ? 1.0f : 0.0f,
          0.0f);
      return;
    }
    for (size_t i = 0; i < points.size(); ++i) {
      const int face = tile - static_cast<int>(points[i]);
      if (points[i] < 0.0f || face < 0 || face >= 6) continue;
      const PointLightData& p = lighting_.point_lights[i];
      const glm::vec3 up = std::abs(kDirs[face].y) > 0.5f
                               ? glm::vec3(0.0f, 0.0f, 1.0f)
                               : glm::vec3(0.0f, 1.0f, 0.0f);
      render_tile(tile, p.position, kDirs[face], up,
                  2.0f * std::atan(PointFaceTangent()), p.range);
      return;
    }
  };
  for (int n = 0, drawn = 0; n < tiles && drawn < kTilesPerFrame; ++n) {
    local_cursor_ = (local_cursor_ + 1) % static_cast<size_t>(tiles);
    if (!local_dirty_[local_cursor_]) continue;
    local_dirty_[local_cursor_] = 0;
    draw(static_cast<int>(local_cursor_));
    ++drawn;
  }
}

// Point light faces see a little over 90 degrees, which leaves the filter room
// past each face's edge.
float BgfxSceneRenderer::PointFaceTangent() const {
  const float tile =
      static_cast<float>(std::max<int>(local_atlas_size_, 2048) / local_grid_);
  return tile / (tile - 6.0f);
}

float BgfxSceneRenderer::Flicker(const PointLightData& light) {
  if (light.flicker_intensity <= 1e-4f) return 1.0f;
  const float phase = static_cast<float>(std::fmod(
                          Time::GetTime() * light.flicker_speed, 10000.0)) +
                      light.flicker_phase;
  const float wave = 0.55f * std::sin(phase * 1.37f) +
                     0.30f * std::sin(phase * 2.93f + 1.1f) +
                     0.15f * std::sin(phase * 5.71f + 2.4f);
  return std::max(0.25f, 1.0f + wave * light.flicker_intensity);
}

uint32_t BgfxSceneRenderer::SubmitFlames(bgfx::ViewId view,
                                         const RenderCamera& cam) const {
  bgfx::ProgramHandle prog = shaders_->GetProgram("vs_flame", "fs_flame");
  if (!bgfx::isValid(prog)) return 0;
  struct Vertex {
    glm::vec3 position;
    glm::vec2 uv;
  };
  const ShaderUniforms& u = shaders_->Uniforms();
  const bgfx::VertexLayout& layout = resources_->FullscreenLayout();
  const bool reverse_z = !bgfx::getCaps()->homogeneousDepth;
  uint32_t drawn = 0;
  for (const FlameData& f : lighting_.flames) {
    const int planes = f.billboard ? 1 : 2;
    const uint32_t count = static_cast<uint32_t>(planes * 6);
    if (bgfx::getAvailTransientVertexBuffer(count, layout) < count) break;
    bgfx::TransientVertexBuffer vb;
    bgfx::allocTransientVertexBuffer(&vb, count, layout);
    auto* out = reinterpret_cast<Vertex*>(vb.data);
    for (int p = 0; p < planes; ++p) {
      glm::vec3 side = p == 0 ? glm::vec3(f.size.x, 0.0f, 0.0f)
                              : glm::vec3(0.0f, 0.0f, f.size.z);
      if (f.billboard) {
        glm::vec3 to_cam = cam.position - f.position;
        to_cam.y = 0.0f;
        to_cam = SafeNorm(to_cam, glm::vec3(0.0f, 0.0f, 1.0f));
        side = glm::vec3(to_cam.z, 0.0f, -to_cam.x) * f.size.x;
      }
      const glm::vec2 corners[6] = {{0, 0}, {1, 0}, {1, 1},
                                    {0, 0}, {1, 1}, {0, 1}};
      for (const glm::vec2& c : corners) {
        *out++ = {f.position + side * (c.x - 0.5f) +
                      glm::vec3(0.0f, f.size.y * c.y, 0.0f),
                  c};
      }
    }
    const float params[4] = {
        static_cast<float>(std::fmod(Time::GetTime() * f.speed, 1000.0)),
        f.intensity * kRadianceScale, f.ember_density, f.seed};
    const glm::vec4 core(SrgbToLinear(f.color_core), 1.0f);
    const glm::vec4 edge(SrgbToLinear(f.color_edge), 1.0f);
    bgfx::setUniform(u.flame_params, params);
    bgfx::setUniform(u.flame_core, &core.x);
    bgfx::setUniform(u.flame_edge, &edge.x);
    bgfx::setVertexBuffer(0, &vb);
    bgfx::setState(
        BGFX_STATE_WRITE_RGB |
        (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                   : BGFX_STATE_DEPTH_TEST_LEQUAL) |
        BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_ONE));
    bgfx::submit(view, prog);
    ++drawn;
  }
  return drawn;
}

float BgfxSceneRenderer::PointShadowTile(size_t light) const {
  return light < point_tiles_.size() ? point_tiles_[light] : -1.0f;
}

float BgfxSceneRenderer::AreaShadowTile(size_t light) const {
  return light < area_tiles_.size() ? area_tiles_[light] : -1.0f;
}

bgfx::TextureHandle BgfxSceneRenderer::LocalShadowTexture() const {
  return bgfx::isValid(local_atlas_) ? local_atlas_ : no_shadow_;
}

void BgfxSceneRenderer::BindFrameAndLightingUniforms(
    const RenderCamera& cam, const RenderSettings& settings,
    const glm::mat4& prev_view_proj, uint32_t width, uint32_t height,
    bool use_clustered, float cluster_z_far) const {
  const ShaderUniforms& u = shaders_->Uniforms();
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;

  bgfx::setUniform(u.prev_view_proj, &prev_view_proj[0][0]);
  bgfx::setUniform(u.shadow_view_proj, &shadow_view_projs_[0][0][0], 4);
  bgfx::setUniform(u.shadow_cascades, &shadow_cascades_[0].x, 4);
  bgfx::setUniform(u.local_shadow_view_proj, &local_view_projs_[0][0][0],
                   kMaxAreaShadows);
  bgfx::setUniform(u.local_shadow_params, &local_params_[0].x, kMaxAreaShadows);
  const uint16_t local_size = std::max<uint16_t>(local_atlas_size_, 1);
  const float local_atlas[4] = {static_cast<float>(local_grid_),
                                1.0f / static_cast<float>(local_size),
                                PointFaceTangent(),
                                static_cast<float>(local_size / local_grid_) /
                                    static_cast<float>(local_size)};
  bgfx::setUniform(u.local_shadow_atlas, local_atlas);

  const float inv_atlas = shadow_atlas_size_ > 0
                              ? (1.0f / static_cast<float>(shadow_atlas_size_))
                              : (1.0f / 2048.0f);
  const float shadow_params[4] = {
      std::clamp(lighting_.shadow_bias, 0.0f, 0.05f),  // world units
      std::clamp(lighting_.shadow_normal_bias * 25.0f, 0.25f, 2.5f),  // texels
      (!editor_fast_mode_ && settings.soft_shadows) ? 1.0f : 0.0f, inv_atlas};
  bgfx::setUniform(u.shadow_params, shadow_params);

  const float cam_pos[4] = {cam.position.x, cam.position.y, cam.position.z,
                            std::max(cam.near_clip, 0.05f)};
  bgfx::setUniform(u.camera_pos, cam_pos);

  const float clip_params[4] = {
      caps->homogeneousDepth ? 1.0f : 0.0f, reverse_z ? 1.0f : 0.0f,
      caps->originBottomLeft ? 1.0f : 0.0f, std::max(cam.far_clip, 1.0f)};
  bgfx::setUniform(u.clip_params, clip_params);

  const glm::vec3 sun_dir = SafeNorm(
      lighting_.direction, glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f)));
  const float cast_sh = shadows_active_ ? shadow_far_ : 0.0f;
  const float sun_dir_v[4] = {sun_dir.x, sun_dir.y, sun_dir.z, cast_sh};
  bgfx::setUniform(u.sun_dir, sun_dir_v);
  const float sun_shape[4] = {std::tan(glm::radians(std::clamp(
                                  lighting_.sun_angular_radius, 0.0f, 10.0f))),
                              0.0f, 0.0f, 0.0f};
  bgfx::setUniform(u.sun_shape, sun_shape);

  // A captured probe is already in exposed units and world space; a panorama
  // is scaled by the environment's intensity and turned by its rotation.
  const bool probe_lit = probe_ibl_.valid;
  const glm::vec3 sun_col =
      glm::max(lighting_.color, glm::vec3(0.0f)) * kLightScale;
  const float sun_col_v[4] = {sun_col.r, sun_col.g, sun_col.b,
                              probe_lit ? probe_scale_ : SkyScale()};
  bgfx::setUniform(u.sun_color, sun_col_v);

  // The hemisphere ambient stands in for an environment map; it goes when
  // there is one.
  const float hemi = ActiveIbl().valid ? 0.0f : kRadianceScale;
  const float amb_sky[4] = {
      lighting_.ambient.r * hemi, lighting_.ambient.g * hemi,
      lighting_.ambient.b * hemi,
      probe_lit ? 0.0f : glm::radians(settings.skybox_rotation)};
  bgfx::setUniform(u.ambient_sky, amb_sky);

  const float amb_gnd[4] = {lighting_.ambient_ground.r * hemi,
                            lighting_.ambient_ground.g * hemi,
                            lighting_.ambient_ground.b * hemi, 0.0f};
  bgfx::setUniform(u.ambient_ground, amb_gnd);

  const BgfxResourceCache::GiLayout& layout = resources_->GetGiLayout();
  const glm::vec4 gi_origin(gi_volume_.origin,
                            gi_active_ ? 1.0f / gi_volume_.CellSize() : 0.0f);
  const glm::vec4 gi_cells(glm::vec3(gi_volume_.cells), gi_volume_.spacing);
  const glm::vec4 gi_atlas(layout.inv_size, layout.face_depth);
  const size_t reflections =
      gi_active_ && !capturing_ &&
              reflections_ready_ >=
                  std::min<size_t>(gi_volume_.reflections.size(), 16)
          ? reflections_ready_
          : 0;
  // A room probe's intensity is for all indirect light in the room.
  const float gi_scale =
      std::max(settings.gi_intensity, 0.0f) * (probe_lit ? probe_scale_ : 1.0f);
  const glm::vec4 gi_params(
      gi_scale, std::clamp(settings.gi_sky_occlusion, 0.0f, 1.0f),
      layout.index_slice, static_cast<float>(reflections));
  // Things on screen are taken to be about this deep.
  const float ssgi[4] = {0.35f, screen_light_, 0.0f, 0.0f};
  bgfx::setUniform(u.ssgi_params, ssgi);
  bgfx::setUniform(u.gi_origin, &gi_origin.x);
  bgfx::setUniform(u.gi_cells, &gi_cells.x);
  bgfx::setUniform(u.gi_atlas, &gi_atlas.x);
  bgfx::setUniform(u.gi_params, &gi_params.x);

  // A probe without a size shows its surroundings as if far away.
  const bool sized = glm::all(glm::greaterThan(
      probe_values_.max - probe_values_.min, glm::vec3(0.01f)));
  const glm::vec3 reach(sized ? 0.0f : 1e4f);
  const glm::vec4 box_min(probe_values_.min - reach, probe_lit ? 1.0f : 0.0f);
  const glm::vec4 box_max(probe_values_.max + reach, 0.0f);
  const glm::vec4 box_center((probe_values_.min + probe_values_.max) * 0.5f,
                             0.0f);
  bgfx::setUniform(u.probe_box_min, &box_min.x);
  bgfx::setUniform(u.probe_box_max, &box_max.x);
  bgfx::setUniform(u.probe_center, &box_center.x);

  if (reflections > 0) {
    std::array<glm::vec4, 16> center{}, lo{}, hi{};
    std::array<glm::vec4, 32> luma{};
    for (size_t i = 0; i < std::min<size_t>(reflections, 16); ++i) {
      const GIReflectionProbe& p = gi_volume_.reflections[i];
      center[i] = glm::vec4(p.position, 0.0f);
      lo[i] = glm::vec4(p.box_min, 0.0f);
      hi[i] = glm::vec4(p.box_max, 0.0f);
      const auto& l = p.luminance;
      luma[i * 2] = glm::vec4(l[0], l[2], l[4], 0.0f) * gi_params.x;
      luma[i * 2 + 1] = glm::vec4(l[1], l[3], l[5], 0.0f) * gi_params.x;
    }
    bgfx::setUniform(u.refl_center, center.data(), 16);
    bgfx::setUniform(u.refl_box_min, lo.data(), 16);
    bgfx::setUniform(u.refl_box_max, hi.data(), 16);
    bgfx::setUniform(u.refl_luma, luma.data(), 32);
  }

  const float fog0[4] = {
      settings.fog_enabled ? 1.0f : 0.0f, std::max(settings.fog_distance, 0.0f),
      std::max(settings.fog_density, 0.0f), settings.fog_height};
  const float fog1[4] = {
      std::max(settings.fog_height_falloff, 0.0f),
      std::max(settings.fog_in_scattering_start, 0.0f),
      std::max(settings.fog_in_scattering_size, 0.0f),
      settings.fog_color_from_ibl && ActiveIbl().valid ? 1.0f : 0.0f};
  const float fog_col[4] = {settings.fog_color.r, settings.fog_color.g,
                            settings.fog_color.b,
                            (settings.fog_enabled && settings.volumetric_fog &&
                             !editor_fast_mode_ && !shaders_->IsWebGlBackend())
                                ? 1.0f
                                : 0.0f};
  const float fog_limits[4] = {std::clamp(settings.fog_max_opacity, 0.0f, 1.0f),
                               0.0f, 0.0f, 0.0f};
  bgfx::setUniform(u.fog_limits, fog_limits);
  bgfx::setUniform(u.fog_params0, fog0);
  bgfx::setUniform(u.fog_params1, fog1);
  bgfx::setUniform(u.fog_color, fog_col);

  const float scr[4] = {static_cast<float>(std::max(1u, width)),
                        static_cast<float>(std::max(1u, height)),
                        1.0f / static_cast<float>(std::max(1u, width)),
                        1.0f / static_cast<float>(std::max(1u, height))};
  bgfx::setUniform(u.screen_params, scr);

  const float ao[4] = {editor_fast_mode_
                           ? 0.0f
                           : std::clamp(settings.ssao_intensity, 0.0f, 2.0f),
                       std::max(settings.ssao_radius, 0.05f),
                       (!editor_fast_mode_ && settings.post_processing &&
                        settings.screen_space_reflections)
                           ? 1.0f
                           : 0.0f,
                       std::max(settings.reflection_distance, 0.1f)};
  bgfx::setUniform(u.ao_params, ao);

  const float ssr[4] = {
      std::max(settings.reflection_thickness, 0.01f),
      (!editor_fast_mode_ && settings.contact_shadows) ? 1.0f : 0.0f,
      std::clamp(settings.ssct_intensity, 0.0f, 2.0f),
      HasSkyPanorama() ? 1.0f : 0.0f};
  bgfx::setUniform(u.ssr_params, ssr);
  bgfx::setUniform(u.taa_params, &temporal_.x);

#if defined(__EMSCRIPTEN__)
  constexpr size_t kMaxPointUbo = 16;
  constexpr size_t kMaxAreaUbo = 4;
#else
  const size_t kMaxPointUbo = shaders_->IsWebGlBackend() ? 16 : 64;
  const size_t kMaxAreaUbo = shaders_->IsWebGlBackend() ? 4 : 8;
#endif
  const size_t p_count = std::min(lighting_.point_lights.size(),
                                  use_clustered ? size_t{256} : kMaxPointUbo);
  const size_t a_count = std::min(lighting_.area_lights.size(), kMaxAreaUbo);

  const float lcounts[4] = {static_cast<float>(p_count),
                            static_cast<float>(a_count),
                            use_clustered ? 1.0f : 0.0f, cluster_z_far};
  bgfx::setUniform(u.light_counts, lcounts);

  if (p_count > 0 && !use_clustered) {
    const size_t ubo_n = std::min(p_count, kMaxPointUbo);
    std::vector<glm::vec4> pos_r(kMaxPointUbo, glm::vec4(0.0f));
    std::vector<glm::vec4> shadow(kMaxPointUbo, glm::vec4(0.0f));
    std::vector<glm::vec4> col_r(kMaxPointUbo, glm::vec4(0.0f));
    for (size_t i = 0; i < ubo_n; ++i) {
      const auto& p = lighting_.point_lights[i];
      pos_r[i] = glm::vec4(p.position, std::max(p.range, 0.01f));
      col_r[i] =
          glm::vec4(p.color * (kLightScale * Flicker(p)), PointShadowTile(i));
      shadow[i] = PointShadowValues(p);
    }
    bgfx::setUniform(u.point_light_pos_range, pos_r.data(),
                     static_cast<uint16_t>(kMaxPointUbo));
    bgfx::setUniform(u.point_light_shadow, shadow.data(),
                     static_cast<uint16_t>(kMaxPointUbo));
    bgfx::setUniform(u.point_light_color, col_r.data(),
                     static_cast<uint16_t>(kMaxPointUbo));
  }

  if (a_count > 0) {
    std::vector<glm::vec4> pos_r(kMaxAreaUbo, glm::vec4(0.0f));
    std::vector<glm::vec4> right_v(kMaxAreaUbo, glm::vec4(0.0f));
    std::vector<glm::vec4> up_v(kMaxAreaUbo, glm::vec4(0.0f));
    std::vector<glm::vec4> col_v(kMaxAreaUbo, glm::vec4(0.0f));
    for (size_t i = 0; i < a_count; ++i) {
      const auto& a = lighting_.area_lights[i];
      pos_r[i] = glm::vec4(a.position, std::max(a.range, 0.01f));
      right_v[i] = glm::vec4(a.right, a.two_sided ? 1.0f : 0.0f);
      up_v[i] = glm::vec4(a.up, 0.0f);
      col_v[i] = glm::vec4(a.color * kRadianceScale, AreaShadowTile(i));
    }
    bgfx::setUniform(u.area_light_pos_range, pos_r.data(),
                     static_cast<uint16_t>(kMaxAreaUbo));
    bgfx::setUniform(u.area_light_right, right_v.data(),
                     static_cast<uint16_t>(kMaxAreaUbo));
    bgfx::setUniform(u.area_light_up, up_v.data(),
                     static_cast<uint16_t>(kMaxAreaUbo));
    bgfx::setUniform(u.area_light_color, col_v.data(),
                     static_cast<uint16_t>(kMaxAreaUbo));
  }
}

void BgfxSceneRenderer::BindMaterial(const MaterialSnapshot& mat,
                                     bgfx::TextureHandle refraction_tex) const {
  const ShaderUniforms& u = shaders_->Uniforms();
  bgfx::setUniform(u.mat_base_color, &mat.base_color.x);
  bgfx::setUniform(u.mat_uv_transform, &mat.uv_transform.x);
  bgfx::setUniform(u.mat_pbr_params, &mat.pbr_params.x);
  bgfx::setUniform(u.mat_emissive, &mat.emissive.x);
  bgfx::setUniform(u.mat_transmission, &mat.transmission.x);
  bgfx::setUniform(u.mat_layer, &mat.layer.x);
  bgfx::setUniform(u.mat_transmission_color, &mat.transmission_color.x);

  bgfx::setTexture(
      0, u.s_tex_base_color,
      bgfx::isValid(mat.tex_base) ? mat.tex_base : resources_->WhiteTexture());
  bgfx::setTexture(1, u.s_tex_normal,
                   bgfx::isValid(mat.tex_normal)
                       ? mat.tex_normal
                       : resources_->FlatNormalTexture());
  bgfx::setTexture(
      2, u.s_tex_orm,
      bgfx::isValid(mat.tex_orm) ? mat.tex_orm : resources_->WhiteTexture());
  bgfx::setTexture(3, u.s_tex_emissive,
                   bgfx::isValid(mat.tex_emissive)
                       ? mat.tex_emissive
                       : resources_->WhiteTexture());
  bgfx::setTexture(4, u.s_tex_gi_grid, resources_->GiTexture());
  bgfx::setTexture(5, u.s_tex_refraction,
                   bgfx::isValid(refraction_tex) ? refraction_tex
                                                 : resources_->BlackTexture());

  const IblEnvironment& ibl = ActiveIbl();
  bgfx::setTexture(6, u.s_tex_shadow_atlas, ShadowAtlasTexture());
  bgfx::setTexture(7, u.s_tex_ibl_irradiance,
                   bgfx::isValid(ibl.irradiance)
                       ? ibl.irradiance
                       : resources_->BlackCubeTexture());
  bgfx::setTexture(8, u.s_tex_ibl_prefilter,
                   bgfx::isValid(ibl.prefilter)
                       ? ibl.prefilter
                       : resources_->BlackCubeTexture());
  bgfx::setTexture(9, u.s_tex_brdf_lut, resources_->BrdfLutTexture());
  bgfx::setTexture(14, u.s_tex_local_shadow, LocalShadowTexture());
  if (!shaders_->IsWebGlBackend()) {
    bgfx::setTexture(10, u.s_tex_reflections, resources_->ReflectionTexture());
  }
}

void BgfxSceneRenderer::BindDepthMaterial(const MaterialSnapshot& mat) const {
  if (!mat.alpha_masked) return;
  const ShaderUniforms& u = shaders_->Uniforms();
  bgfx::setUniform(u.mat_base_color, &mat.base_color.x);
  bgfx::setUniform(u.mat_uv_transform, &mat.uv_transform.x);
  bgfx::setUniform(u.mat_transmission_color, &mat.transmission_color.x);
  bgfx::setTexture(
      0, u.s_tex_base_color,
      bgfx::isValid(mat.tex_base) ? mat.tex_base : resources_->WhiteTexture());
}

void BgfxSceneRenderer::SubmitDraw(bgfx::ViewId view, bgfx::ProgramHandle prog,
                                   const DrawCommand& draw, uint64_t state,
                                   bgfx::TextureHandle refraction_tex,
                                   MaterialUse use) const {
  if (!draw.mesh || !bgfx::isValid(prog)) return;
  if (draw.bones && !draw.bones->empty()) {
    const uint16_t max_b = shaders_->IsWebGlBackend() ? 48 : 64;
    const uint16_t count =
        static_cast<uint16_t>(std::min<size_t>(draw.bones->size(), max_b));
    bgfx::setTransform(draw.bones->data(), count);
  } else {
    bgfx::setTransform(&draw.world[0][0]);
  }
  const glm::mat4 motion = draw.prev_world == draw.world
                               ? glm::mat4(1.0f)
                               : draw.prev_world * glm::inverse(draw.world);
  bgfx::setUniform(shaders_->Uniforms().motion, &motion[0][0]);
  if (use == MaterialUse::kDepth) {
    BindDepthMaterial(draw.mat);
  } else {
    BindMaterial(draw.mat, refraction_tex);
  }
  bgfx::setVertexBuffer(0, draw.mesh->vb);
  bgfx::setIndexBuffer(draw.mesh->ib, draw.start_index, draw.index_count);
  // A mirroring transform turns the triangles' winding around. The cull flags
  // name a side (CULL_CCW is the back), so they stay as they are.
  if (IsMirrored(draw.world)) state ^= BGFX_STATE_FRONT_CCW;
  bgfx::setState(state);
  bgfx::submit(view, prog);
}

void BgfxSceneRenderer::SubmitInstancedBatch(bgfx::ViewId view,
                                             bgfx::ProgramHandle prog,
                                             const InstancedBatch& batch,
                                             uint64_t state,
                                             MaterialUse use) const {
  if (!batch.mesh || batch.worlds.empty() || !bgfx::isValid(prog)) return;
  const uint32_t total = static_cast<uint32_t>(batch.worlds.size());
  for (uint32_t offset = 0; offset < total;) {
    const uint32_t count = BindInstances(batch, offset);
    if (count == 0) break;
    if (use == MaterialUse::kDepth) {
      BindDepthMaterial(batch.mat);
    } else {
      BindMaterial(batch.mat);
    }
    bgfx::setVertexBuffer(0, batch.mesh->vb);
    bgfx::setIndexBuffer(batch.mesh->ib, batch.start_index, batch.index_count);
    bgfx::setState(state);
    bgfx::submit(view, prog);
    offset += count;
  }
}

uint32_t BgfxSceneRenderer::BindInstances(const InstancedBatch& batch,
                                          uint32_t offset) {
  constexpr uint16_t kStride = sizeof(glm::mat4) + sizeof(glm::vec4);
  const uint32_t count = bgfx::getAvailInstanceDataBuffer(
      static_cast<uint32_t>(batch.worlds.size()) - offset, kStride);
  if (count == 0) return 0;
  bgfx::InstanceDataBuffer idb;
  bgfx::allocInstanceDataBuffer(&idb, count, kStride);
  uint8_t* dst = idb.data;
  for (uint32_t i = 0; i < count; ++i, dst += kStride) {
    std::memcpy(dst, &batch.worlds[offset + i], sizeof(glm::mat4));
    std::memcpy(dst + sizeof(glm::mat4), &batch.motions[offset + i],
                sizeof(glm::vec4));
  }
  bgfx::setInstanceDataBuffer(&idb);
  return count;
}

RenderHost::RenderStats BgfxSceneRenderer::GetStats() const {
  RenderHost::RenderStats s;
  s.draw_calls = ext_stats_.draw_calls;
  s.proxies = static_cast<uint32_t>(proxies_.size());
  s.meshes = resources_ ? resources_->MeshCount() : 0;
  s.textures = resources_ ? resources_->TextureCount() : 0;
  s.probe_captures = probe_captures_;
  s.has_probe = probe_ibl_.valid;
  return s;
}

}  // namespace Mercury::gfx
