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
bool LocalLightsDiffer(const SceneLighting& a, const SceneLighting& b) {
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

bool LightsDiffer(const SceneLighting& a, const SceneLighting& b) {
  if (ColorsDiffer(a.color, b.color) || ColorsDiffer(a.ambient, b.ambient) ||
      ColorsDiffer(a.ambient_ground, b.ambient_ground) ||
      std::abs(a.environment_intensity - b.environment_intensity) >
          0.08f * std::max(a.environment_intensity, 1e-4f) ||
      glm::length(a.direction - b.direction) >
          0.15f * std::max(glm::length(a.direction), 1e-4f)) {
    return true;
  }
  return LocalLightsDiffer(a, b);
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
    f.abs_planes[i] =
        glm::vec4(std::abs(f.planes[i].x), std::abs(f.planes[i].y),
                  std::abs(f.planes[i].z), 0.0f);
  }
  return f;
}

bool FrustumPlanes::IntersectsAabb(const glm::vec3& bmin,
                                   const glm::vec3& bmax) const {
  const float cx = (bmin.x + bmax.x) * 0.5f;
  const float cy = (bmin.y + bmax.y) * 0.5f;
  const float cz = (bmin.z + bmax.z) * 0.5f;
  const float ex = (bmax.x - bmin.x) * 0.5f;
  const float ey = (bmax.y - bmin.y) * 0.5f;
  const float ez = (bmax.z - bmin.z) * 0.5f;
  for (int i = 0; i < 6; ++i) {
    const glm::vec4& p = planes[i];
    const glm::vec4& ap = abs_planes[i];
    const float d = p.x * cx + p.y * cy + p.z * cz + p.w;
    const float r = ap.x * ex + ap.y * ey + ap.z * ez;
    if (d + r < 0.0f) return false;
  }
  return true;
}

bool FrustumPlanes::IntersectsSphere(const glm::vec3& center,
                                     float radius) const {
  for (int i = 0; i < 6; ++i) {
    const glm::vec4& p = planes[i];
    if (p.x * center.x + p.y * center.y + p.z * center.z + p.w < -radius) {
      return false;
    }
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
  cull_proxies_.clear();
  proxy_index_.clear();
  dirty_shadow_aabbs_.clear();
  render_texture_proxy_count_ = 0;
  has_animated_casters_ = false;
  dirty_all_shadows_ = true;
  local_lights_changed_ = true;
  light_data_dirty_ = true;
  refl_cache_dirty_ = true;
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
  if (textures.empty() && render_textures_.empty()) return;
  if (render_texture_proxy_count_ == 0) {
    render_textures_ = textures;
    return;
  }
  bool changed = (textures.size() != render_textures_.size());
  if (!changed) {
    for (const auto& [k, h] : textures) {
      auto it = render_textures_.find(k);
      if (it == render_textures_.end() || it->second.idx != h.idx) {
        changed = true;
        break;
      }
    }
  }
  if (!changed) return;
  render_textures_ = textures;
  for (EntityProxy& proxy : proxies_) {
    if (!proxy.has_render_texture) continue;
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
    snap.tex_base = resources_->GetOrUploadTexture(
        rm.texture, rm.wrap_s, rm.wrap_t, true, true, rm.texture_filter);
  }
  if (!bgfx::isValid(snap.tex_base)) {
    snap.tex_base = resources_->WhiteTexture();
  }

  if (rm.normal_texture) {
    snap.tex_normal =
        resources_->GetOrUploadTexture(rm.normal_texture, rm.wrap_s, rm.wrap_t,
                                       false, true, rm.texture_filter);
  }
  if (!bgfx::isValid(snap.tex_normal)) {
    snap.tex_normal = resources_->FlatNormalTexture();
  }

  if (rm.orm_texture) {
    snap.tex_orm = resources_->GetOrUploadTexture(
        rm.orm_texture, rm.wrap_s, rm.wrap_t, false, true, rm.texture_filter);
  }
  if (!bgfx::isValid(snap.tex_orm)) {
    snap.tex_orm = resources_->WhiteTexture();
  }

  if (rm.emission_texture) {
    snap.tex_emissive = resources_->GetOrUploadTexture(
        rm.emission_texture, rm.wrap_s, rm.wrap_t, true, true,
        rm.texture_filter);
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

void BgfxSceneRenderer::MarkDirtyShadowAabb(const glm::vec3& bmin,
                                            const glm::vec3& bmax) {
  shadow_revision_++;
  if (dirty_all_shadows_) return;
  if (dirty_shadow_aabbs_.size() >= 64) {
    dirty_all_shadows_ = true;
    dirty_shadow_aabbs_.clear();
    return;
  }
  dirty_shadow_aabbs_.push_back({bmin, bmax});
}

void BgfxSceneRenderer::RebuildProxy(GameScene& /*game*/, entt::entity entity,
                                     const RenderMesh& rm, const Transform& tr,
                                     EntityProxy& proxy) {
  proxy.entity = entity;
  proxy.draws.clear();
  proxy.materials.clear();
  proxy.fresh = true;
  proxy.has_pose_or_node = false;
  proxy.has_skinned = false;
  proxy.has_render_texture = false;
  proxy.materials.reserve(rm.materials.size());
  for (const RenderMaterial& m : rm.materials) {
    if (!m.render_texture.empty()) proxy.has_render_texture = true;
    proxy.materials.push_back(BuildMaterialSnapshot(m));
  }

  proxy.draws.reserve(rm.draws.size());
  for (const RenderDraw& rd : rm.draws) {
    if (!rd.geometry) continue;
    const GpuMesh* gpu = resources_->GetOrUploadMesh(rd.geometry);
    if (!gpu) continue;
    DrawProxy dp;
    dp.mesh = gpu;
    dp.material_index = rd.material;
    dp.node = rd.node;
    dp.local = rd.local;
    dp.prev_local = rd.local;
    dp.skin = rd.skin;
    dp.visible = rd.visible;
    dp.world_dirty = true;
    if (rd.node >= 0 || rd.skin >= 0 || gpu->skinned) {
      proxy.has_pose_or_node = true;
    }
    if (gpu->skinned && rd.skin >= 0) {
      proxy.has_skinned = true;
    }
    if (rd.material >= 0 &&
        static_cast<size_t>(rd.material) < proxy.materials.size()) {
      dp.mat = proxy.materials[rd.material];
      dp.render_texture = rm.materials[rd.material].render_texture;
      if (!dp.render_texture.empty()) proxy.has_render_texture = true;
    } else {
      dp.mat = BuildMaterialSnapshot(RenderMaterial{});
    }
    proxy.draws.push_back(std::move(dp));
  }

  proxy.structure_revision = rm.structure_revision;
  proxy.revision = rm.revision;
  proxy.last_pos = tr.GetInterpolatedPosition();
  proxy.last_rot = tr.GetInterpolatedRotationQuat();
  proxy.last_scale = tr.GetInterpolatedScale();
  proxy.world = glm::translate(glm::mat4(1.0f), proxy.last_pos) *
                glm::mat4_cast(proxy.last_rot) *
                glm::scale(glm::mat4(1.0f), proxy.last_scale);
  proxy.prev_world = proxy.world;
  proxy.bounds_min = rm.bounds_min;
  proxy.bounds_max = rm.bounds_max;
  TransformAabb(proxy.world, proxy.bounds_min, proxy.bounds_max,
                proxy.world_min, proxy.world_max);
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

  // Clear per-frame dirty shadow list from the previous frame.
  dirty_shadow_aabbs_.clear();
  dirty_all_shadows_ = false;
  has_animated_casters_ = false;
  const bool probe_valid_now = probe_ibl_.valid;
  const bool probe_changed = (probe_valid_now != probe_valid_last_);
  probe_valid_last_ = probe_valid_now;

  uint32_t rt_proxy_count = 0;

  for (auto [entity, mesh, transform] :
       reg.view<RenderMesh, Transform>().each()) {
    const bool active = mesh.visible && !reg.all_of<InactiveTag>(entity);
    const glm::vec3 cur_pos = transform.GetInterpolatedPosition();
    const glm::quat cur_rot = transform.GetInterpolatedRotationQuat();
    const glm::vec3 cur_scale = transform.GetInterpolatedScale();

    auto idx_it = proxy_index_.find(entity);
    uint32_t pidx = 0;
    bool need_world_update = false;
    bool shadow_changed = false;
    glm::vec3 old_wmin(0.0f), old_wmax(0.0f);
    bool had_old_shadow = false;

    if (idx_it == proxy_index_.end()) {
      pidx = static_cast<uint32_t>(proxies_.size());
      EntityProxy proxy;
      RebuildProxy(game, entity, mesh, transform, proxy);
      proxy.visible = active;
      proxy.seen_frame = frame_;
      proxies_.push_back(std::move(proxy));
      cull_proxies_.emplace_back();
      proxy_index_.emplace(entity, pidx);
      scene_revision_++;
      need_world_update = true;
      shadow_changed = active && mesh.cast_shadows;
    } else {
      pidx = idx_it->second;
      EntityProxy& proxy = proxies_[pidx];
      proxy.seen_frame = frame_;
      old_wmin = proxy.world_min;
      old_wmax = proxy.world_max;
      had_old_shadow = proxy.visible && proxy.cast_shadows;

      if (proxy.structure_revision != mesh.structure_revision) {
        RebuildProxy(game, entity, mesh, transform, proxy);
        proxy.visible = active;
        scene_revision_++;
        need_world_update = true;
        shadow_changed = had_old_shadow || (active && mesh.cast_shadows);
      } else {
        if (proxy.revision != mesh.revision) {
          proxy.has_render_texture = false;
          proxy.materials.clear();
          for (const RenderMaterial& m : mesh.materials) {
            if (!m.render_texture.empty()) proxy.has_render_texture = true;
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
            proxy.draws[i].world_dirty = true;
          }
          if (proxy.cast_shadows != mesh.cast_shadows) {
            shadow_changed = true;
          }
          proxy.revision = mesh.revision;
          proxy.rendering_layers = mesh.rendering_layers;
          proxy.blend_order = mesh.blend_order;
          proxy.cast_shadows = mesh.cast_shadows;
          scene_revision_++;
          need_world_update = true;
        }

        const bool xform_changed = (cur_pos != proxy.last_pos) ||
                                   (cur_rot != proxy.last_rot) ||
                                   (cur_scale != proxy.last_scale);
        proxy.prev_world = proxy.world;
        if (xform_changed) {
          proxy.last_pos = cur_pos;
          proxy.last_rot = cur_rot;
          proxy.last_scale = cur_scale;
          proxy.world = glm::translate(glm::mat4(1.0f), cur_pos) *
                        glm::mat4_cast(cur_rot) *
                        glm::scale(glm::mat4(1.0f), cur_scale);
          scene_revision_++;
          need_world_update = true;
          if (active && mesh.cast_shadows) shadow_changed = true;
        }
        if (active != proxy.visible) {
          proxy.visible = active;
          scene_revision_++;
          if (had_old_shadow || (active && mesh.cast_shadows)) {
            shadow_changed = true;
          }
        }
        if (mesh.bounds_min != proxy.bounds_min ||
            mesh.bounds_max != proxy.bounds_max) {
          proxy.bounds_min = mesh.bounds_min;
          proxy.bounds_max = mesh.bounds_max;
          need_world_update = true;
          if (active && mesh.cast_shadows) shadow_changed = true;
        }
      }
    }

    EntityProxy& proxy = proxies_[pidx];
    if (proxy.has_render_texture) rt_proxy_count++;

    const NodeInfo* info = reg.try_get<NodeInfo>(entity);
    proxy.layer_bit =
        1u << (info ? static_cast<uint32_t>(info->layer) & 31u : 0u);

    const ModelPose* pose = nullptr;
    if (proxy.has_pose_or_node) {
      if (mesh.pose_entity != entt::null && reg.valid(mesh.pose_entity)) {
        pose = reg.try_get<ModelPose>(mesh.pose_entity);
      }
      if (!pose) {
        pose = reg.try_get<ModelPose>(entity);
      }
    }

    const bool entity_moved = (proxy.prev_world != proxy.world);
    const bool update_draws = proxy.fresh || need_world_update ||
                              entity_moved || pose != nullptr || probe_changed;

    if (update_draws) {
      glm::vec3 emin(0.0f), emax(0.0f);
      bool has_bounds = false;
      for (size_t i = 0; i < proxy.draws.size() && i < mesh.draws.size(); ++i) {
        DrawProxy& dp = proxy.draws[i];
        const RenderDraw& rd = mesh.draws[i];
        bool local_changed = false;
        if (pose != nullptr || rd.node >= 0) {
          const glm::mat4 local = mesh.DrawMatrix(rd, pose);
          dp.prev_local = proxy.fresh ? local : dp.local;
          if (local != dp.local || proxy.fresh) {
            dp.local = local;
            local_changed = true;
          }
        } else {
          dp.prev_local = dp.local;
        }

        const bool draw_needs_xform =
            proxy.fresh || need_world_update || entity_moved || local_changed ||
            dp.world_dirty || !dp.skin_matrices.empty();
        if (draw_needs_xform) {
          dp.prev_world = proxy.fresh ? (proxy.world * dp.local) : dp.world;
          dp.world = proxy.world * dp.local;
          dp.move_delta = dp.world[3] - dp.prev_world[3];
          dp.motion = (dp.prev_world == dp.world)
                          ? glm::mat4(1.0f)
                          : (dp.prev_world * glm::inverse(dp.world));
          dp.is_mirrored = IsMirrored(dp.world);
          dp.world_dirty = false;
          if (dp.mesh && dp.mesh->skinned && rd.skin >= 0) {
            mesh.SkinMatrices(rd, pose, dp.skin_matrices);
            for (glm::mat4& bone : dp.skin_matrices) bone = proxy.world * bone;
            TransformAabb(proxy.world, proxy.bounds_min, proxy.bounds_max,
                          dp.world_min, dp.world_max);
          } else if (dp.mesh) {
            dp.skin_matrices.clear();
            TransformAabb(dp.world, dp.mesh->bounds_min, dp.mesh->bounds_max,
                          dp.world_min, dp.world_max);
          }
        } else if (dp.prev_world != dp.world) {
          // Object came to rest this frame: clear stale motion vector once.
          dp.prev_world = dp.world;
          dp.move_delta = glm::vec4(0.0f);
          dp.motion = glm::mat4(1.0f);
        }

        if (dp.mat.transmissive && dp.mesh) {
          const glm::vec3 size = dp.mesh->bounds_max - dp.mesh->bounds_min;
          ResolveRefraction(glm::length(glm::vec3(dp.world[0])) * size.x,
                            glm::length(glm::vec3(dp.world[1])) * size.y,
                            glm::length(glm::vec3(dp.world[2])) * size.z,
                            probe_valid_now, dp.mat);
        }

        if (dp.visible && dp.mesh) {
          if (!has_bounds) {
            emin = dp.world_min;
            emax = dp.world_max;
            has_bounds = true;
          } else {
            emin = glm::min(emin, dp.world_min);
            emax = glm::max(emax, dp.world_max);
          }
        }
      }
      if (has_bounds) {
        proxy.world_min = emin;
        proxy.world_max = emax;
      } else {
        TransformAabb(proxy.world, proxy.bounds_min, proxy.bounds_max,
                      proxy.world_min, proxy.world_max);
      }
    } else if (proxy.prev_world != proxy.world) {
      // Came to rest: sync draw prev_world & motion once.
      for (DrawProxy& dp : proxy.draws) {
        dp.prev_world = dp.world;
        dp.move_delta = glm::vec4(0.0f);
        dp.motion = glm::mat4(1.0f);
      }
    } else {
      // Fast steady-state clear of previous frame's motion delta if it moved
      // last frame and stopped this frame.
      for (DrawProxy& dp : proxy.draws) {
        if (dp.prev_world != dp.world) {
          dp.prev_world = dp.world;
          dp.move_delta = glm::vec4(0.0f);
          dp.motion = glm::mat4(1.0f);
        }
      }
    }

    if (shadow_changed) {
      if (had_old_shadow) MarkDirtyShadowAabb(old_wmin, old_wmax);
      if (proxy.visible && proxy.cast_shadows) {
        MarkDirtyShadowAabb(proxy.world_min, proxy.world_max);
      }
    }
    if (proxy.visible && proxy.cast_shadows && proxy.has_skinned) {
      has_animated_casters_ = true;
    }
    CullProxy& cp = cull_proxies_[pidx];
    cp.world_min = proxy.world_min;
    cp.world_max = proxy.world_max;
    cp.layer_bit = proxy.layer_bit;
    const uint32_t dc_clamped =
        std::min<uint32_t>(static_cast<uint32_t>(proxy.draws.size()), 0xFFFFu);
    cp.flags =
        (proxy.visible ? 1u : 0u) | (proxy.cast_shadows ? 2u : 0u) |
        ((proxy.rendering_layers & settings_.outline_layers) != 0 ? 4u : 0u) |
        (dc_clamped << 8);
    proxy.fresh = false;
  }

  // Swap-and-pop dead proxies to keep `proxies_` and `cull_proxies_` packed.
  for (size_t i = 0; i < proxies_.size();) {
    if (proxies_[i].seen_frame == frame_) {
      ++i;
      continue;
    }
    if (proxies_[i].visible && proxies_[i].cast_shadows) {
      MarkDirtyShadowAabb(proxies_[i].world_min, proxies_[i].world_max);
    }
    scene_revision_++;
    proxy_index_.erase(proxies_[i].entity);
    const size_t last = proxies_.size() - 1;
    if (i != last) {
      proxies_[i] = std::move(proxies_[last]);
      cull_proxies_[i] = cull_proxies_[last];
      proxy_index_[proxies_[i].entity] = static_cast<uint32_t>(i);
    }
    proxies_.pop_back();
    cull_proxies_.pop_back();
  }

  render_texture_proxy_count_ = rt_proxy_count;

  SyncLightsAndSky(game);
  SyncGI(game);
  RenderLocalShadows();
  UploadLightData();
  SyncProbe(game);
  SyncReflections();
}

void BgfxSceneRenderer::SyncLightsAndSky(GameScene& game) {
  ibl_views_used_this_frame_ = false;
  const SceneLighting& l = game.GetLighting();
  const bool local_changed =
      !SameLights(l.point_lights, lighting_.point_lights) ||
      !SameLights(l.area_lights, lighting_.area_lights);
  if (l.direction != lighting_.direction || l.color != lighting_.color ||
      l.ambient != lighting_.ambient ||
      l.ambient_ground != lighting_.ambient_ground ||
      l.environment_intensity != lighting_.environment_intensity ||
      l.cast_shadows != lighting_.cast_shadows || local_changed) {
    scene_revision_++;
  }
  if (l.direction != lighting_.direction ||
      l.cast_shadows != lighting_.cast_shadows) {
    dirty_all_shadows_ = true;
  }
  if (local_changed) {
    local_lights_changed_ = true;
    light_data_dirty_ = true;
  }
  lighting_ = l;
  any_light_flickers_ = false;
  for (const PointLightData& p : lighting_.point_lights) {
    if (p.flicker_intensity > 1e-4f) {
      any_light_flickers_ = true;
      break;
    }
  }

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
    const bool path_changed =
        sky_path != skybox_path_ || procedural_sky_active_;
    const bool retry_due =
        !sky_ibl_.valid && (sky_path != skybox_failed_path_ ||
                            scene_revision_ != skybox_failed_revision_ ||
                            frame_ >= skybox_retry_frame_);
    if (path_changed || retry_due) {
      procedural_sky_active_ = false;
      if (resources_->BuildIblFromEquirectFile(sky_path, *shaders_,
                                               Views::kIblBase, sky_ibl_)) {
        skybox_path_ = sky_path;
        skybox_failed_path_.clear();
        skybox_retry_frame_ = 0;
        ibl_views_used_this_frame_ = true;
        scene_revision_++;
      } else {
        // Retire any stale skybox from a previous map and schedule a retry so a
        // background-cooked .hdr.ktx2 loads as soon as cooking finishes.
        if (path_changed && sky_ibl_.valid) {
          resources_->RetireIbl(sky_ibl_);
          scene_revision_++;
        }
        skybox_path_.clear();
        skybox_failed_path_ = sky_path;
        skybox_failed_revision_ = scene_revision_;
        skybox_retry_frame_ = frame_ + 120;
      }
    }
  } else if (wants_procedural_sky) {
    const bool sun_moved =
        glm::length(sun_dir - procedural_sun_dir_) > 0.015f ||
        glm::length(sun_col - procedural_sun_color_) > 0.015f;
    if (!procedural_sky_active_ || sun_moved) {
      ProceduralSkyParams params;
      params.sun_direction = sun_dir;
      params.sun_color = sun_col;
      params.include_sun_disk = true;
      resources_->BuildIblFromProceduralSky(params, *shaders_, Views::kIblBase,
                                            sky_ibl_);
      ibl_views_used_this_frame_ = true;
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
  // Upload 256x3 RGBA32F light data texture only when lights changed or
  // flicker.
  if (!bgfx::isValid(light_data_tex_) || lighting_.point_lights.empty()) {
    return;
  }
  if (!light_data_dirty_ && !any_light_flickers_) return;
  const size_t n = std::min<size_t>(lighting_.point_lights.size(), 256);
  std::fill(light_data_cpu_.begin(), light_data_cpu_.begin() + n,
            glm::vec4(0.0f));
  for (size_t i = 0; i < n; ++i) {
    const PointLightData& p = lighting_.point_lights[i];
    light_data_cpu_[i] = glm::vec4(p.position, std::max(p.range, 0.01f));
    light_data_cpu_[256 + i] =
        glm::vec4(p.color * (kLightScale * Flicker(p)), PointShadowTile(i));
    light_data_cpu_[512 + i] = PointShadowValues(p);
  }
  bgfx::updateTexture2D(
      light_data_tex_, 0, 0, 0, 0, 256, 3,
      bgfx::copy(
          light_data_cpu_.data(),
          static_cast<uint32_t>(light_data_cpu_.size() * sizeof(glm::vec4))));
  light_data_dirty_ = false;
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
  refl_cache_dirty_ = true;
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
    // Keep the collected static geometry when reasonably sized so FollowLights
    // does not have to re-collect on the main thread later.
    constexpr size_t kMaxFollowTriangles = 3000000;
    if (scene->TriangleCount() <= kMaxFollowTriangles) {
      gi_scene_ = scene;
    }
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
  // Keep discrete local-light toggles responsive while preventing smooth
  // day-night cycles from re-baking GI every second.
  using namespace std::chrono_literals;
  const auto now = std::chrono::steady_clock::now();
  if (!gi_change_seen_ || LightsDiffer(lighting_, gi_seen_lights_)) {
    gi_change_seen_ = true;
    gi_seen_lights_ = lighting_;
    gi_change_time_ = now;
  }
  const bool local_changed = LocalLightsDiffer(lighting_, gi_lights_);
  const auto min_interval =
      (local_changed || new_sky || wait_for_gi_) ? 1s : 6s;
  if (now - gi_done_time_ < min_interval) {
    if (!local_changed && !new_sky && !wait_for_gi_) return;
    if (now - gi_change_time_ < 200ms) return;
  } else if (now - gi_change_time_ < 200ms && !wait_for_gi_) {
    return;
  }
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
  if (!wait_for_gi_) {
    // Share the normal game frame instead of injecting mid-frame bgfx::frame()
    // presents (which stall VSync and cut live gameplay framerate by 3x).
    if (ibl_views_used_this_frame_) return;
    const uint64_t pace = (reflections_ready_ >= count) ? 4u : 2u;
    if (last_reflection_capture_frame_ != 0 &&
        frame_ < last_reflection_capture_frame_ + pace) {
      return;
    }
  } else if (ibl_views_used_this_frame_) {
    bgfx::frame();
    ibl_views_used_this_frame_ = false;
  }
  if (reflections_next_ == 0) reflection_lights_ = lighting_;
  do {
    IblEnvironment image;
    capturing_ = true;
    const bool captured =
        CaptureRoom(gi_volume_.reflections[reflections_next_].position,
                    BgfxResourceCache::kReflectionSize, true, &image,
                    /*flush_frame=*/false);
    capturing_ = false;
    if (!captured) {
      reflections_pending_ = false;
      return;
    }
    resources_->StoreReflection(Views::kReflectionStore,
                                static_cast<uint16_t>(reflections_next_),
                                image.prefilter);
    resources_->RetireIbl(image);
    ibl_views_used_this_frame_ = true;
    last_reflection_capture_frame_ = frame_;
    ++reflections_next_;
    reflections_ready_ = std::max(reflections_ready_, reflections_next_);
    if (wait_for_gi_ && reflections_next_ < count) {
      // Synchronous multi-probe loop reuses probe & IBL views for the next
      // probe, so flush between iterations only when waiting synchronously.
      bgfx::frame();
      ibl_views_used_this_frame_ = false;
    }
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
                                    bool emission, IblEnvironment* out,
                                    bool flush_frame) {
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
  // where images start at the bottom row (WebGL) it flips y as well.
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

      BuildRenderListsInto(probe_lists_, cam, 0xffffffffu, false, false);
      BindFrameAndLightingUniforms(cam, settings, api_proj * cam.view,
                                   probe_size_, probe_size_, false, kFar);

      for (const DrawCommand& dc : probe_lists_.opaque_single) {
        if (!dc.mat) continue;
        bgfx::ProgramHandle prog = p_opaque;
        if (dc.mat->unlit) {
          prog = p_unlit;
        } else if (dc.bones && bgfx::isValid(p_skinned)) {
          prog = p_skinned;
        } else if (dc.mat->alpha_masked && bgfx::isValid(p_masked)) {
          prog = p_masked;
        }
        uint64_t state = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                         BGFX_STATE_WRITE_Z | depth_test | front_face;
        if (!dc.mat->double_sided) state |= BGFX_STATE_CULL_CCW;
        if (!shaders_->IsWebGlBackend()) {
          bgfx::setTexture(11, u.s_cluster_grid, resources_->BlackTexture());
          bgfx::setTexture(12, u.s_cluster_indices, resources_->BlackTexture());
          bgfx::setTexture(13, u.s_light_data, resources_->BlackTexture());
          bgfx::setTexture(15, u.s_gtao, resources_->WhiteTexture());
        }
        MaterialSnapshot captured_mat = *dc.mat;
        // The mirror image of a lamp is a pinpoint far too bright to filter: it
        // would come back as specks on everything the probe lights.
        captured_mat.pbr_params.y = std::max(dc.mat->pbr_params.y, 0.3f);
        if (!emission) {
          // An area light stands for the glow of these surfaces.
          captured_mat.emissive =
              glm::vec4(0.0f, 0.0f, 0.0f, dc.mat->emissive.w);
        }
        SubmitDrawWithMaterial(v, prog, dc, captured_mat, state);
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
  if (flush_frame) {
    // Only flush when a subsequent capture in the same call will reuse these
    // views; live frames let the single normal bgfx::frame() submit them.
    bgfx::frame();
  }
  return filtered;
}

bool BgfxSceneRenderer::CaptureProbe(const ProbeVolumeData& probe) {
  if (ibl_views_used_this_frame_) {
    if (!wait_for_gi_) return false;
    bgfx::frame();
    ibl_views_used_this_frame_ = false;
  }
  const uint16_t size = static_cast<uint16_t>(std::bit_floor(
      static_cast<uint32_t>(std::clamp(probe.capture_size, 64, 1024))));
  const glm::vec3 center = (probe.min + probe.max) * 0.5f;
  // Start again from the scene's own light, not the previous capture's, so a
  // recapture does not pile bounces on top of old bounces.
  resources_->RetireIbl(probe_ibl_);
  const int bounces = std::clamp(probe.bounces, 1, 4);
  for (int bounce = 0; bounce < bounces; ++bounce) {
    IblEnvironment next;
    const bool more_bounces = (bounce + 1) < bounces;
    if (!CaptureRoom(center, size, probe.include_emission, &next,
                     more_bounces)) {
      return false;
    }
    resources_->RetireIbl(probe_ibl_);
    probe_ibl_ = next;
    // The user's intensity scales only the light that ends up on screen; a
    // bounce lights the next one at face value or the factor would compound.
    probe_scale_ =
        bounce == bounces - 1 ? std::max(probe.intensity, 0.0f) : 1.0f;
  }
  ibl_views_used_this_frame_ = true;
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

void BgfxSceneRenderer::BuildRenderListsInto(
    CulledRenderLists& out, const RenderCamera& cam, uint32_t culling_mask,
    bool for_shadows, bool allow_instancing, float cull_sphere_radius) const {
  out.Clear();
  const glm::mat4 vp = cam.projection * cam.view;
  const FrustumPlanes frustum = FrustumPlanes::FromViewProj(vp);
  const bool use_sphere_cull = (cull_sphere_radius > 0.0f);
  const float sphere_r_sq = cull_sphere_radius * cull_sphere_radius;

  sort_entries_.clear();
  if (sort_entries_.capacity() < proxies_.size()) {
    sort_entries_.reserve(proxies_.size());
  }

  const uint32_t outline_mask = settings_.outline_layers;
  const bool check_outlines = (!for_shadows && outline_mask != 0);

  const uint32_t proxy_count = static_cast<uint32_t>(cull_proxies_.size());
  for (uint32_t pi = 0; pi < proxy_count; ++pi) {
    // Stream 32-byte CullProxy records sequentially in L1 cache; culled
    // proxies never touch the full EntityProxy array.
    const CullProxy& cp = cull_proxies_[pi];
    if ((cp.flags & 1u) == 0) continue;
    if (for_shadows && (cp.flags & 2u) == 0) continue;
    const bool in_mask = (cp.layer_bit & culling_mask) != 0;
    const bool in_outline = check_outlines && ((cp.flags & 4u) != 0);
    if (!in_mask && !in_outline) continue;

    if (use_sphere_cull) {
      const glm::vec3 q = glm::clamp(cam.position, cp.world_min, cp.world_max);
      const glm::vec3 d = q - cam.position;
      if (glm::dot(d, d) > sphere_r_sq) {
        const uint32_t dc_cnt = cp.flags >> 8;
        out.total_candidates += dc_cnt;
        out.culled_count += dc_cnt;
        continue;
      }
    }

    if (!frustum.IntersectsAabb(cp.world_min, cp.world_max)) {
      const uint32_t dc_cnt = cp.flags >> 8;
      out.total_candidates += dc_cnt;
      out.culled_count += dc_cnt;
      continue;
    }

    const EntityProxy& proxy = proxies_[pi];
    const uint32_t draw_count = static_cast<uint32_t>(proxy.draws.size());
    for (uint32_t di = 0; di < draw_count; ++di) {
      const DrawProxy& dp = proxy.draws[di];
      if (!dp.visible || !dp.mesh) continue;
      if (for_shadows && dp.mat.transparent) continue;

      if (draw_count > 1) {
        if (use_sphere_cull) {
          const glm::vec3 q =
              glm::clamp(cam.position, dp.world_min, dp.world_max);
          const glm::vec3 d = q - cam.position;
          if (glm::dot(d, d) > sphere_r_sq) {
            out.total_candidates++;
            out.culled_count++;
            continue;
          }
        }
        if (!frustum.IntersectsAabb(dp.world_min, dp.world_max)) {
          out.total_candidates++;
          out.culled_count++;
          continue;
        }
      }

      // Shadows don't sort front-to-back, so skip sqrt per draw entirely.
      float depth = 0.0f;
      if (!for_shadows) {
        const glm::vec3 center = (dp.world_min + dp.world_max) * 0.5f;
        depth = glm::length(center - cam.position);
      }

      auto emit_slice = [&](int32_t cluster_idx, uint32_t start_idx,
                            uint32_t idx_cnt, const glm::vec3& smin,
                            const glm::vec3& smax) {
        out.total_candidates++;
        const uint64_t mesh_id = dp.mesh->vb.idx & 0xFFFull;
        const uint64_t mat_id = dp.mat.hash & 0xFFFFFFFull;

        if (in_outline) {
          DrawCommand cmd;
          cmd.mesh = dp.mesh;
          cmd.start_index = start_idx;
          cmd.index_count = idx_cnt;
          cmd.world = &dp.world;
          cmd.motion = &dp.motion;
          cmd.world_min = smin;
          cmd.world_max = smax;
          cmd.mat = &dp.mat;
          cmd.bones = dp.skin_matrices.empty() ? nullptr : &dp.skin_matrices;
          cmd.rendering_layers = proxy.rendering_layers;
          cmd.blend_order = proxy.blend_order;
          cmd.cast_shadows = proxy.cast_shadows;
          cmd.is_mirrored = dp.is_mirrored;
          cmd.view_depth = depth;
          out.outline_draws.push_back(cmd);
        }

        if (!in_mask) return;

        if ((dp.mat.transmissive || dp.mat.transparent) && !for_shadows) {
          const uint64_t qdepth = static_cast<uint64_t>(
              std::clamp(depth * 100.0f, 0.0f, 1048575.0f));
          DrawCommand cmd;
          cmd.mesh = dp.mesh;
          cmd.start_index = start_idx;
          cmd.index_count = idx_cnt;
          cmd.world = &dp.world;
          cmd.motion = &dp.motion;
          cmd.world_min = smin;
          cmd.world_max = smax;
          cmd.mat = &dp.mat;
          cmd.bones = dp.skin_matrices.empty() ? nullptr : &dp.skin_matrices;
          cmd.rendering_layers = proxy.rendering_layers;
          cmd.blend_order = proxy.blend_order;
          cmd.cast_shadows = proxy.cast_shadows;
          cmd.is_mirrored = dp.is_mirrored;
          cmd.view_depth = depth;
          const uint64_t inv_d =
              0x1FFFFFFull - std::min<uint64_t>(qdepth, 0x1FFFFFFull);
          cmd.sort_key = (uint64_t(cmd.blend_order & 0x7FFFu) << 49) |
                         (inv_d << 24) | (mat_id & 0xFFFFFFull);
          if (dp.mat.transmissive) {
            out.transmissive_draws.push_back(cmd);
          } else {
            out.transparent_draws.push_back(cmd);
          }
        } else if (for_shadows) {
          // Solid opaque shadow depth ignores material completely: group by
          // (alpha_masked, double_sided, mesh, slice) so unique-material meshes
          // collapse into minimal instanced shadow draws!
          const uint64_t ds = dp.mat.double_sided ? 1ull : 0ull;
          const uint64_t sort_key =
              dp.mat.alpha_masked
                  ? ((1ull << 60) | ((mat_id & 0xFFFFFFFull) << 32) |
                     (mesh_id << 20))
                  : ((ds << 56) | (mesh_id << 32) |
                     (uint64_t(start_idx & 0xFFFFu) << 16) |
                     uint64_t(idx_cnt & 0xFFFFu));
          sort_entries_.push_back({sort_key, pi, di, cluster_idx, 0.0f});
        } else {
          const uint64_t qdepth = static_cast<uint64_t>(
              std::clamp(depth * 100.0f, 0.0f, 1048575.0f));
          const uint64_t bucket =
              (dp.mat.unlit ? 2ull : (dp.mat.alpha_masked ? 1ull : 0ull));
          const uint64_t sort_key = (bucket << 60) |
                                    ((mat_id & 0xFFFFFFFull) << 32) |
                                    (mesh_id << 20) | (qdepth & 0xFFFFFull);
          sort_entries_.push_back({sort_key, pi, di, cluster_idx, depth});
        }
      };

      if (!dp.mesh->clusters.empty() && !dp.mesh->skinned) {
        const auto& clusters = dp.mesh->clusters;
        for (int32_t ci = 0; ci < static_cast<int32_t>(clusters.size()); ++ci) {
          const MeshCluster& cl = clusters[ci];
          glm::vec3 cmin, cmax;
          TransformAabb(dp.world, cl.bounds_min, cl.bounds_max, cmin, cmax);
          if (!frustum.IntersectsAabb(cmin, cmax)) {
            out.total_candidates++;
            out.culled_count++;
            continue;
          }
          emit_slice(ci, cl.first_index, cl.index_count, cmin, cmax);
        }
      } else {
        emit_slice(-1, 0, dp.mesh->index_count, dp.world_min, dp.world_max);
      }
    }
  }

  // Sort compact 24-byte entries in L1 cache.
  std::sort(sort_entries_.begin(), sort_entries_.end(),
            [](const SortEntry& a, const SortEntry& b) {
              return a.sort_key < b.sort_key;
            });

  if (out.transparent_draws.size() > 1 || out.transmissive_draws.size() > 1) {
    const auto by_key = [](const DrawCommand& a, const DrawCommand& b) {
      return a.sort_key < b.sort_key;
    };
    std::stable_sort(out.transparent_draws.begin(), out.transparent_draws.end(),
                     by_key);
    std::stable_sort(out.transmissive_draws.begin(),
                     out.transmissive_draws.end(), by_key);
  }

  const auto make_cmd = [&](const SortEntry& se) -> DrawCommand {
    const EntityProxy& proxy = proxies_[se.proxy_idx];
    const DrawProxy& dp = proxy.draws[se.draw_idx];
    DrawCommand cmd;
    cmd.mesh = dp.mesh;
    if (se.cluster_idx >= 0) {
      const MeshCluster& cl = dp.mesh->clusters[se.cluster_idx];
      cmd.start_index = cl.first_index;
      cmd.index_count = cl.index_count;
      TransformAabb(dp.world, cl.bounds_min, cl.bounds_max, cmd.world_min,
                    cmd.world_max);
    } else {
      cmd.start_index = 0;
      cmd.index_count = dp.mesh->index_count;
      cmd.world_min = dp.world_min;
      cmd.world_max = dp.world_max;
    }
    cmd.world = &dp.world;
    cmd.motion = &dp.motion;
    cmd.mat = &dp.mat;
    cmd.bones = dp.skin_matrices.empty() ? nullptr : &dp.skin_matrices;
    cmd.rendering_layers = proxy.rendering_layers;
    cmd.blend_order = proxy.blend_order;
    cmd.cast_shadows = proxy.cast_shadows;
    cmd.is_mirrored = dp.is_mirrored;
    cmd.view_depth = se.view_depth;
    cmd.sort_key = se.sort_key;
    return cmd;
  };

  // Auto-instancing into contiguous flat batch arena vectors.
  const size_t total_entries = sort_entries_.size();
  size_t i = 0;
  while (i < total_entries) {
    const SortEntry& se0 = sort_entries_[i];
    const DrawProxy& dp0 = proxies_[se0.proxy_idx].draws[se0.draw_idx];
    const uint32_t s0 = se0.cluster_idx >= 0
                            ? dp0.mesh->clusters[se0.cluster_idx].first_index
                            : 0;
    const uint32_t c0 = se0.cluster_idx >= 0
                            ? dp0.mesh->clusters[se0.cluster_idx].index_count
                            : dp0.mesh->index_count;
    const bool depth_agnostic_shadow = for_shadows && !dp0.mat.alpha_masked;

    if (!allow_instancing || !dp0.skin_matrices.empty() || dp0.is_mirrored) {
      out.opaque_single.push_back(make_cmd(se0));
      ++i;
      continue;
    }

    size_t j = i + 1;
    while (j < total_entries) {
      const SortEntry& se1 = sort_entries_[j];
      const DrawProxy& dp1 = proxies_[se1.proxy_idx].draws[se1.draw_idx];
      if (!dp1.skin_matrices.empty() || dp1.mesh != dp0.mesh ||
          dp1.is_mirrored) {
        break;
      }
      if (depth_agnostic_shadow) {
        if (dp1.mat.alpha_masked ||
            dp1.mat.double_sided != dp0.mat.double_sided) {
          break;
        }
      } else if (dp1.mat.hash != dp0.mat.hash) {
        break;
      }
      const uint32_t s1 = se1.cluster_idx >= 0
                              ? dp1.mesh->clusters[se1.cluster_idx].first_index
                              : 0;
      const uint32_t c1 = se1.cluster_idx >= 0
                              ? dp1.mesh->clusters[se1.cluster_idx].index_count
                              : dp1.mesh->index_count;
      if (s1 != s0 || c1 != c0) break;
      ++j;
    }

    const size_t run = j - i;
    if (run >= 2) {
      const uint32_t base_offset =
          static_cast<uint32_t>(out.batch_worlds.size());
      glm::vec3 bmin = dp0.world_min;
      glm::vec3 bmax = dp0.world_max;
      if (se0.cluster_idx >= 0) {
        const MeshCluster& cl = dp0.mesh->clusters[se0.cluster_idx];
        TransformAabb(dp0.world, cl.bounds_min, cl.bounds_max, bmin, bmax);
      }
      for (size_t k = i; k < j; ++k) {
        const SortEntry& sek = sort_entries_[k];
        const DrawProxy& dpk = proxies_[sek.proxy_idx].draws[sek.draw_idx];
        out.batch_worlds.push_back(dpk.world);
        out.batch_motions.push_back(dpk.move_delta);
        if (sek.cluster_idx >= 0) {
          glm::vec3 cmin, cmax;
          const MeshCluster& cl = dpk.mesh->clusters[sek.cluster_idx];
          TransformAabb(dpk.world, cl.bounds_min, cl.bounds_max, cmin, cmax);
          bmin = glm::min(bmin, cmin);
          bmax = glm::max(bmax, cmax);
        } else {
          bmin = glm::min(bmin, dpk.world_min);
          bmax = glm::max(bmax, dpk.world_max);
        }
      }
      InstancedBatch batch;
      batch.mesh = dp0.mesh;
      batch.start_index = s0;
      batch.index_count = c0;
      batch.mat = &dp0.mat;
      batch.instance_offset = base_offset;
      batch.instance_count = static_cast<uint32_t>(run);
      batch.bounds_min = bmin;
      batch.bounds_max = bmax;
      batch.sort_key = se0.sort_key;
      out.opaque_batches.push_back(batch);
    } else {
      out.opaque_single.push_back(make_cmd(se0));
    }
    i = j;
  }
}

void BgfxSceneRenderer::BuildDepthBatches(CulledRenderLists& lists) const {
  lists.depth_batches.clear();
  lists.depth_worlds.clear();
  lists.depth_motions.clear();

  // Only needed when there are multiple opaque batches/singles that can be
  // merged across materials (saves work in the already-fully-instanced case).
  struct DepthRef {
    uint64_t key;
    const GpuMesh* mesh;
    uint32_t start_index;
    uint32_t index_count;
    const MaterialSnapshot* mat;
    uint32_t batch_idx;  // UINT32_MAX = single draw
    uint32_t single_idx;
  };
  static thread_local std::vector<DepthRef> refs;
  refs.clear();
  refs.reserve(lists.opaque_batches.size() + lists.opaque_single.size());

  // Note: only merge already-instanced `opaque_batches` across materials so
  // Z-Prepass and G-Buffer both run the exact same instanced vertex transform
  // (preventing 1-ULP depth-test holes between instanced & non-instanced VS on
  // Metal/AGX fast-math). Shadow passes ignore G-Buffer invariance and merge
  // everything including unique-material singles.
  for (uint32_t bi = 0; bi < static_cast<uint32_t>(lists.opaque_batches.size());
       ++bi) {
    const InstancedBatch& b = lists.opaque_batches[bi];
    if (!b.mat || b.mat->alpha_masked || !b.mesh) continue;
    const uint64_t ds = b.mat->double_sided ? 1ull : 0ull;
    const uint64_t key = (ds << 56) |
                         (uint64_t(b.mesh->vb.idx & 0xFFFFu) << 32) |
                         (uint64_t(b.start_index & 0xFFFFu) << 16) |
                         uint64_t(b.index_count & 0xFFFFu);
    refs.push_back(
        {key, b.mesh, b.start_index, b.index_count, b.mat, bi, UINT32_MAX});
  }

  std::sort(refs.begin(), refs.end(),
            [](const DepthRef& a, const DepthRef& b) { return a.key < b.key; });

  size_t i = 0;
  while (i < refs.size()) {
    size_t j = i + 1;
    while (j < refs.size() && refs[j].key == refs[i].key &&
           refs[j].mesh == refs[i].mesh &&
           refs[j].start_index == refs[i].start_index &&
           refs[j].index_count == refs[i].index_count) {
      ++j;
    }
    const uint32_t base_off = static_cast<uint32_t>(lists.depth_worlds.size());
    for (size_t k = i; k < j; ++k) {
      const DepthRef& r = refs[k];
      if (r.batch_idx != UINT32_MAX) {
        const InstancedBatch& b = lists.opaque_batches[r.batch_idx];
        lists.depth_worlds.insert(
            lists.depth_worlds.end(),
            lists.batch_worlds.begin() + b.instance_offset,
            lists.batch_worlds.begin() + b.instance_offset + b.instance_count);
        lists.depth_motions.insert(
            lists.depth_motions.end(),
            lists.batch_motions.begin() + b.instance_offset,
            lists.batch_motions.begin() + b.instance_offset + b.instance_count);
      } else {
        const DrawCommand& dc = lists.opaque_single[r.single_idx];
        lists.depth_worlds.push_back(*dc.world);
        if (dc.motion) {
          // Extract translation delta for instanced velocity (prev_p - cur_p):
          // motion = prev_world * inv(world), so prev_p = motion * cur_p.
          const glm::vec4 cur_p = (*dc.world)[3];
          const glm::vec4 prev_p = (*dc.motion) * cur_p;
          lists.depth_motions.push_back(cur_p - prev_p);
        } else {
          lists.depth_motions.push_back(glm::vec4(0.0f));
        }
      }
    }
    const uint32_t cnt =
        static_cast<uint32_t>(lists.depth_worlds.size()) - base_off;
    InstancedBatch db;
    db.mesh = refs[i].mesh;
    db.start_index = refs[i].start_index;
    db.index_count = refs[i].index_count;
    db.mat = refs[i].mat;
    db.instance_offset = base_off;
    db.instance_count = cnt;
    lists.depth_batches.push_back(db);
    i = j;
  }
}

CulledRenderLists BgfxSceneRenderer::BuildRenderLists(
    const RenderCamera& cam, uint32_t culling_mask, bool for_shadows,
    bool allow_instancing) const {
  CulledRenderLists out;
  BuildRenderListsInto(out, cam, culling_mask, for_shadows, allow_instancing);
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
// than needed, so it serves until the camera leaves that margin or a
// shadow-casting object overlapping that cascade changes.
void BgfxSceneRenderer::KeepShadowCascades(std::array<ShadowFit, 4>& fits,
                                           uint32_t culling_mask) {
  const bool same_light =
      cascade_light_ == lighting_.direction && cascade_mask_ == culling_mask;
  cascade_light_ = lighting_.direction;
  cascade_mask_ = culling_mask;
  const bool animated = has_animated_casters_;
  const bool any_dirty_aabb = !dirty_shadow_aabbs_.empty();
  const glm::vec3 sun_dir = SafeNorm(
      lighting_.direction, glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f)));
  const glm::vec3 up_ref = std::abs(sun_dir.y) > 0.99f
                               ? glm::vec3(0.0f, 0.0f, 1.0f)
                               : glm::vec3(0.0f, 1.0f, 0.0f);
  const glm::mat3 to_light =
      glm::mat3(glm::lookAtRH(glm::vec3(0.0f), sun_dir, up_ref));
  constexpr float kMargin[4] = {1.1f, 1.15f, 1.2f, 1.2f};
  for (int c = 0; c < 4; ++c) {
    CachedCascade& kept = cascades_[c];
    const bool covers =
        glm::distance(kept.fit.center, fits[c].center) + fits[c].radius <=
            kept.fit.radius &&
        kept.fit.radius <= fits[c].radius * kMargin[c] * 1.1f;

    bool changed = animated || dirty_all_shadows_;
    if (!changed && kept.revision != shadow_revision_ && any_dirty_aabb) {
      const glm::vec3 lc = to_light * kept.fit.center;
      const float r = kept.fit.radius;
      for (const WorldAabb& box : dirty_shadow_aabbs_) {
        const glm::vec3 bc = (box.min + box.max) * 0.5f;
        const glm::vec3 be = (box.max - box.min) * 0.5f;
        const glm::vec3 lbc = to_light * bc;
        // Conservative XY extent in light space.
        const float ex = std::abs(to_light[0][0]) * be.x +
                         std::abs(to_light[1][0]) * be.y +
                         std::abs(to_light[2][0]) * be.z;
        const float ey = std::abs(to_light[0][1]) * be.x +
                         std::abs(to_light[1][1]) * be.y +
                         std::abs(to_light[2][1]) * be.z;
        if (std::abs(lbc.x - lc.x) <= r + ex &&
            std::abs(lbc.y - lc.y) <= r + ey) {
          changed = true;
          break;
        }
      }
    }
    const bool my_turn = c < 2 || frame_ % 2 == static_cast<uint64_t>(c - 2);
    if (kept.valid && same_light && covers && (!changed || !my_turn)) {
      fits[c] = kept.fit;
      kept.fresh = true;
      if (!changed) kept.revision = shadow_revision_;
      continue;
    }
    fits[c].radius = std::ceil(fits[c].radius * kMargin[c] * 16.0f) / 16.0f;
    kept = {fits[c], shadow_revision_, true, false};
  }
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
                                          uint32_t culling_mask,
                                          float cull_sphere_radius) const {
  bgfx::ProgramHandle p_static = shaders_->GetProgram("vs_depth", "fs_depth");
  bgfx::ProgramHandle p_skinned =
      shaders_->GetProgram("vs_depth_skinned", "fs_depth");
  bgfx::ProgramHandle p_inst =
      shaders_->GetProgram("vs_depth_instanced", "fs_depth");
  bgfx::ProgramHandle p_masked =
      shaders_->GetProgram("vs_depth", "fs_depth_masked");
  if (!bgfx::isValid(p_static)) return;

  const bool reverse_z = !bgfx::getCaps()->homogeneousDepth;
  BuildRenderListsInto(shadow_lists_, cam, culling_mask, true, true,
                       cull_sphere_radius);
  const uint64_t depth_state = BGFX_STATE_WRITE_Z |
                               (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                                          : BGFX_STATE_DEPTH_TEST_LEQUAL) |
                               BGFX_STATE_FRONT_CCW;

  for (const InstancedBatch& batch : shadow_lists_.opaque_batches) {
    if (!batch.mat) continue;
    if (batch.mat->alpha_masked || !bgfx::isValid(p_inst)) {
      const uint64_t st =
          depth_state | (batch.mat->double_sided ? 0 : BGFX_STATE_CULL_CCW);
      const bgfx::ProgramHandle prog =
          batch.mat->alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                             : p_static;
      for (uint32_t k = 0; k < batch.instance_count; ++k) {
        const glm::mat4& w =
            shadow_lists_.batch_worlds[batch.instance_offset + k];
        SubmitRawDraw(v, prog, batch.mesh, batch.start_index, batch.index_count,
                      w, nullptr, *batch.mat, st, MaterialUse::kDepth);
      }
    } else {
      uint64_t st = depth_state;
      if (!batch.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      SubmitInstancedBatch(v, p_inst, shadow_lists_, batch, st,
                           MaterialUse::kDepth);
    }
  }
  for (const DrawCommand& dc : shadow_lists_.opaque_single) {
    if (!dc.mat) continue;
    bgfx::ProgramHandle prog =
        dc.bones && bgfx::isValid(p_skinned)
            ? p_skinned
            : (dc.mat->alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                               : p_static);
    uint64_t st = depth_state;
    if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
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

  // Still scenes keep the maps they have. When only a few shadow-casters move,
  // only tiles whose light range and face cone overlap them are marked dirty.
  const bool tiles_changed = (points != point_tiles_ || areas != area_tiles_);
  const bool all_dirty = tiles_changed || local_lights_changed_ ||
                         dirty_all_shadows_ || has_animated_casters_ ||
                         local_dirty_.size() != static_cast<size_t>(tiles);
  if (tiles_changed) light_data_dirty_ = true;
  local_lights_changed_ = false;
  point_tiles_ = points;
  area_tiles_ = areas;
  local_shadow_revision_ = shadow_revision_;
  if (tiles == 0) {
    local_dirty_.clear();
    return;
  }

  int grid = 4;
  while (grid * grid < tiles) grid += 2;
  const uint16_t size = small || grid == 4 ? 2048 : 4096;
  bool atlas_reset = false;
  if (!bgfx::isValid(local_fb_) || local_atlas_size_ != size) {
    if (bgfx::isValid(local_fb_)) bgfx::destroy(local_fb_);
    resources_->DeferDestroy(local_atlas_);
    local_fb_ = BGFX_INVALID_HANDLE;
    local_atlas_ = CreateShadowTexture(size);
    if (!bgfx::isValid(local_atlas_)) return;
    local_fb_ = bgfx::createFrameBuffer(1, &local_atlas_, false);
    local_atlas_size_ = size;
    local_dirty_.clear();
    atlas_reset = true;
  }
  if (grid != local_grid_) {
    local_dirty_.clear();
    atlas_reset = true;
  }
  local_grid_ = grid;

  // Faces in cubemap order, matching PointShadowCoord in common.sh.
  static const glm::vec3 kDirs[6] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                     {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
  if (all_dirty || atlas_reset) {
    local_dirty_.assign(static_cast<size_t>(tiles), 1);
  } else if (!dirty_shadow_aabbs_.empty()) {
    auto aabb_hits_sphere = [](const WorldAabb& b, const glm::vec3& c,
                               float r) {
      const glm::vec3 q = glm::clamp(c, b.min, b.max);
      const glm::vec3 d = q - c;
      return glm::dot(d, d) <= r * r;
    };
    for (size_t i = 0; i < areas.size(); ++i) {
      if (areas[i] < 0.0f) continue;
      const int tile = static_cast<int>(areas[i]);
      if (local_dirty_[tile]) continue;
      const AreaLightData& a = lighting_.area_lights[i];
      for (const WorldAabb& b : dirty_shadow_aabbs_) {
        if (aabb_hits_sphere(b, a.position, a.range)) {
          local_dirty_[tile] = 1;
          break;
        }
      }
    }
    for (size_t i = 0; i < points.size(); ++i) {
      if (points[i] < 0.0f) continue;
      const int base_tile = static_cast<int>(points[i]);
      const PointLightData& p = lighting_.point_lights[i];
      for (const WorldAabb& b : dirty_shadow_aabbs_) {
        if (!aabb_hits_sphere(b, p.position, p.range)) continue;
        // Exact axis-aligned cube-face check (with small margin for the
        // slightly >90 deg filter border).
        const glm::vec3 lo = b.min - p.position;
        const glm::vec3 hi = b.max - p.position;
        const float margin = 1.05f;
        for (int face = 0; face < 6; ++face) {
          if (local_dirty_[base_tile + face]) continue;
          const glm::vec3& dir = kDirs[face];
          const bool hits_face =
              (dir.x > 0.5f && hi.x >= 0.0f && lo.y <= hi.x * margin &&
               hi.y >= -hi.x * margin && lo.z <= hi.x * margin &&
               hi.z >= -hi.x * margin) ||
              (dir.x < -0.5f && lo.x <= 0.0f && lo.y <= -lo.x * margin &&
               hi.y >= lo.x * margin && lo.z <= -lo.x * margin &&
               hi.z >= lo.x * margin) ||
              (dir.y > 0.5f && hi.y >= 0.0f && lo.x <= hi.y * margin &&
               hi.x >= -hi.y * margin && lo.z <= hi.y * margin &&
               hi.z >= -hi.y * margin) ||
              (dir.y < -0.5f && lo.y <= 0.0f && lo.x <= -lo.y * margin &&
               hi.x >= lo.y * margin && lo.z <= -lo.y * margin &&
               hi.z >= lo.y * margin) ||
              (dir.z > 0.5f && hi.z >= 0.0f && lo.x <= hi.z * margin &&
               hi.x >= -hi.z * margin && lo.y <= hi.z * margin &&
               hi.y >= -hi.z * margin) ||
              (dir.z < -0.5f && lo.z <= 0.0f && lo.x <= -lo.z * margin &&
               hi.x >= lo.z * margin && lo.y <= -lo.z * margin &&
               hi.y >= lo.z * margin);
          if (hits_face) local_dirty_[base_tile + face] = 1;
        }
      }
    }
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
    DrawShadowCasters(v, cam, 0xffffffffu, range);
    return api_proj * cam.view;
  };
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

void BgfxSceneRenderer::BindClipParamsOnly(float far_clip) const {
  const ShaderUniforms& u = shaders_->Uniforms();
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;
  const float clip_params[4] = {
      caps->homogeneousDepth ? 1.0f : 0.0f, reverse_z ? 1.0f : 0.0f,
      caps->originBottomLeft ? 1.0f : 0.0f, std::max(far_clip, 1.0f)};
  bgfx::setUniform(u.clip_params, clip_params);
}

void BgfxSceneRenderer::BindFrameAndLightingUniforms(
    const RenderCamera& cam, const RenderSettings& settings,
    const glm::mat4& prev_view_proj, uint32_t width, uint32_t height,
    bool use_clustered, float cluster_z_far, UniformTier tier) const {
  const ShaderUniforms& u = shaders_->Uniforms();
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;

  bgfx::setUniform(u.prev_view_proj, &prev_view_proj[0][0]);

  const float cam_pos[4] = {cam.position.x, cam.position.y, cam.position.z,
                            std::max(cam.near_clip, 0.05f)};
  bgfx::setUniform(u.camera_pos, cam_pos);

  const float clip_params[4] = {
      caps->homogeneousDepth ? 1.0f : 0.0f, reverse_z ? 1.0f : 0.0f,
      caps->originBottomLeft ? 1.0f : 0.0f, std::max(cam.far_clip, 1.0f)};
  bgfx::setUniform(u.clip_params, clip_params);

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

  const glm::vec3 sun_dir = SafeNorm(
      lighting_.direction, glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f)));
  const float cast_sh = shadows_active_ ? shadow_far_ : 0.0f;
  const float sun_dir_v[4] = {sun_dir.x, sun_dir.y, sun_dir.z, cast_sh};
  bgfx::setUniform(u.sun_dir, sun_dir_v);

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

  if (tier == UniformTier::kCameraOnly) {
    return;
  }

  bgfx::setUniform(u.shadow_view_proj, &shadow_view_projs_[0][0][0], 4);
  bgfx::setUniform(u.shadow_cascades, &shadow_cascades_[0].x, 4);
  if (local_atlas_size_ > 0) {
    bgfx::setUniform(u.local_shadow_view_proj, &local_view_projs_[0][0][0],
                     kMaxAreaShadows);
    bgfx::setUniform(u.local_shadow_params, &local_params_[0].x,
                     kMaxAreaShadows);
    const uint16_t local_size = std::max<uint16_t>(local_atlas_size_, 1);
    const float local_atlas[4] = {static_cast<float>(local_grid_),
                                  1.0f / static_cast<float>(local_size),
                                  PointFaceTangent(),
                                  static_cast<float>(local_size / local_grid_) /
                                      static_cast<float>(local_size)};
    bgfx::setUniform(u.local_shadow_atlas, local_atlas);
  }

  const float inv_atlas = shadow_atlas_size_ > 0
                              ? (1.0f / static_cast<float>(shadow_atlas_size_))
                              : (1.0f / 2048.0f);
  const float shadow_params[4] = {
      std::clamp(lighting_.shadow_bias, 0.0f, 0.05f),  // world units
      std::clamp(lighting_.shadow_normal_bias * 25.0f, 0.25f, 2.5f),  // texels
      (!editor_fast_mode_ && settings.soft_shadows) ? 1.0f : 0.0f, inv_atlas};
  bgfx::setUniform(u.shadow_params, shadow_params);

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
    auto* self = const_cast<BgfxSceneRenderer*>(this);
    if (refl_cache_dirty_ || refl_count_cache_ != reflections ||
        refl_luma_scale_cache_ != gi_params.x) {
      self->refl_center_cache_.fill(glm::vec4(0.0f));
      self->refl_box_min_cache_.fill(glm::vec4(0.0f));
      self->refl_box_max_cache_.fill(glm::vec4(0.0f));
      self->refl_luma_cache_.fill(glm::vec4(0.0f));
      const size_t n = std::min<size_t>(reflections, 16);
      for (size_t i = 0; i < n; ++i) {
        const GIReflectionProbe& p = gi_volume_.reflections[i];
        self->refl_center_cache_[i] = glm::vec4(p.position, 0.0f);
        self->refl_box_min_cache_[i] = glm::vec4(p.box_min, 0.0f);
        self->refl_box_max_cache_[i] = glm::vec4(p.box_max, 0.0f);
        const auto& l = p.luminance;
        self->refl_luma_cache_[i * 2] =
            glm::vec4(l[0], l[2], l[4], 0.0f) * gi_params.x;
        self->refl_luma_cache_[i * 2 + 1] =
            glm::vec4(l[1], l[3], l[5], 0.0f) * gi_params.x;
      }
      self->refl_count_cache_ = reflections;
      self->refl_luma_scale_cache_ = gi_params.x;
      self->refl_cache_dirty_ = false;
    }
    bgfx::setUniform(u.refl_center, refl_center_cache_.data(), 16);
    bgfx::setUniform(u.refl_box_min, refl_box_min_cache_.data(), 16);
    bgfx::setUniform(u.refl_box_max, refl_box_max_cache_.data(), 16);
    bgfx::setUniform(u.refl_luma, refl_luma_cache_.data(), 32);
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

  if (p_count > 0 && !use_clustered) {
    const size_t ubo_n = std::min(p_count, kMaxPointUbo);
    std::array<glm::vec4, 64> pos_r{};
    std::array<glm::vec4, 64> shadow{};
    std::array<glm::vec4, 64> col_r{};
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
    std::array<glm::vec4, 8> pos_r{};
    std::array<glm::vec4, 8> right_v{};
    std::array<glm::vec4, 8> up_v{};
    std::array<glm::vec4, 8> col_v{};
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
  if (!draw.mat) return;
  SubmitDrawWithMaterial(view, prog, draw, *draw.mat, state, refraction_tex,
                         use);
}

void BgfxSceneRenderer::SubmitDrawWithMaterial(
    bgfx::ViewId view, bgfx::ProgramHandle prog, const DrawCommand& draw,
    const MaterialSnapshot& mat, uint64_t state,
    bgfx::TextureHandle refraction_tex, MaterialUse use) const {
  if (!draw.mesh || !bgfx::isValid(prog)) return;
  if (draw.bones && !draw.bones->empty()) {
    const uint16_t max_b = shaders_->IsWebGlBackend() ? 48 : 64;
    const uint16_t count =
        static_cast<uint16_t>(std::min<size_t>(draw.bones->size(), max_b));
    bgfx::setTransform(draw.bones->data(), count);
  } else if (draw.world) {
    bgfx::setTransform(&(*draw.world)[0][0]);
  }
  static const glm::mat4 kIdentity(1.0f);
  const glm::mat4& motion = draw.motion ? *draw.motion : kIdentity;
  bgfx::setUniform(shaders_->Uniforms().motion, &motion[0][0]);
  if (use == MaterialUse::kDepth) {
    BindDepthMaterial(mat);
  } else {
    BindMaterial(mat, refraction_tex);
  }
  bgfx::setVertexBuffer(0, draw.mesh->vb);
  bgfx::setIndexBuffer(draw.mesh->ib, draw.start_index, draw.index_count);
  // A mirroring transform turns the triangles' winding around. The cull flags
  // name a side (CULL_CCW is the back), so they stay as they are.
  if (draw.is_mirrored) state ^= BGFX_STATE_FRONT_CCW;
  bgfx::setState(state);
  bgfx::submit(view, prog);
}

void BgfxSceneRenderer::SubmitRawDraw(
    bgfx::ViewId view, bgfx::ProgramHandle prog, const GpuMesh* mesh,
    uint32_t start_index, uint32_t index_count, const glm::mat4& world,
    const glm::mat4* motion, const MaterialSnapshot& mat, uint64_t state,
    MaterialUse use) const {
  if (!mesh || !bgfx::isValid(prog)) return;
  bgfx::setTransform(&world[0][0]);
  static const glm::mat4 kIdentity(1.0f);
  const glm::mat4& m = motion ? *motion : kIdentity;
  bgfx::setUniform(shaders_->Uniforms().motion, &m[0][0]);
  if (use == MaterialUse::kDepth) {
    BindDepthMaterial(mat);
  } else {
    BindMaterial(mat);
  }
  bgfx::setVertexBuffer(0, mesh->vb);
  bgfx::setIndexBuffer(mesh->ib, start_index, index_count);
  if (IsMirrored(world)) state ^= BGFX_STATE_FRONT_CCW;
  bgfx::setState(state);
  bgfx::submit(view, prog);
}

void BgfxSceneRenderer::SubmitInstancedBatch(
    bgfx::ViewId view, bgfx::ProgramHandle prog, const CulledRenderLists& lists,
    const InstancedBatch& batch, uint64_t state, MaterialUse use) const {
  if (!batch.mesh || !batch.mat || batch.instance_count == 0 ||
      !bgfx::isValid(prog)) {
    return;
  }
  const uint32_t total = batch.instance_count;
  for (uint32_t offset = 0; offset < total;) {
    const uint32_t count = BindInstances(lists, batch, offset);
    if (count == 0) break;
    if (use == MaterialUse::kDepth) {
      BindDepthMaterial(*batch.mat);
    } else {
      BindMaterial(*batch.mat);
    }
    bgfx::setVertexBuffer(0, batch.mesh->vb);
    bgfx::setIndexBuffer(batch.mesh->ib, batch.start_index, batch.index_count);
    bgfx::setState(state);
    bgfx::submit(view, prog);
    offset += count;
  }
}

uint32_t BgfxSceneRenderer::BindInstances(const CulledRenderLists& lists,
                                          const InstancedBatch& batch,
                                          uint32_t offset) {
  constexpr uint16_t kStride = sizeof(glm::mat4) + sizeof(glm::vec4);
  const uint32_t count =
      bgfx::getAvailInstanceDataBuffer(batch.instance_count - offset, kStride);
  if (count == 0) return 0;
  bgfx::InstanceDataBuffer idb;
  bgfx::allocInstanceDataBuffer(&idb, count, kStride);
  uint8_t* dst = idb.data;
  const glm::mat4* worlds =
      lists.batch_worlds.data() + batch.instance_offset + offset;
  const glm::vec4* motions =
      lists.batch_motions.data() + batch.instance_offset + offset;
  for (uint32_t i = 0; i < count; ++i, dst += kStride) {
    std::memcpy(dst, &worlds[i], sizeof(glm::mat4));
    std::memcpy(dst + sizeof(glm::mat4), &motions[i], sizeof(glm::vec4));
  }
  bgfx::setInstanceDataBuffer(&idb);
  return count;
}

void BgfxSceneRenderer::SubmitDepthBatch(bgfx::ViewId view,
                                         bgfx::ProgramHandle prog,
                                         const CulledRenderLists& lists,
                                         const InstancedBatch& batch,
                                         uint64_t state) const {
  if (!batch.mesh || batch.instance_count == 0 || !bgfx::isValid(prog)) {
    return;
  }
  const uint32_t total = batch.instance_count;
  for (uint32_t offset = 0; offset < total;) {
    const uint32_t count = BindDepthInstances(lists, batch, offset);
    if (count == 0) break;
    bgfx::setVertexBuffer(0, batch.mesh->vb);
    bgfx::setIndexBuffer(batch.mesh->ib, batch.start_index, batch.index_count);
    bgfx::setState(state);
    bgfx::submit(view, prog);
    offset += count;
  }
}

uint32_t BgfxSceneRenderer::BindDepthInstances(const CulledRenderLists& lists,
                                               const InstancedBatch& batch,
                                               uint32_t offset) {
  constexpr uint16_t kStride = sizeof(glm::mat4) + sizeof(glm::vec4);
  const uint32_t count =
      bgfx::getAvailInstanceDataBuffer(batch.instance_count - offset, kStride);
  if (count == 0) return 0;
  bgfx::InstanceDataBuffer idb;
  bgfx::allocInstanceDataBuffer(&idb, count, kStride);
  uint8_t* dst = idb.data;
  const glm::mat4* worlds =
      lists.depth_worlds.data() + batch.instance_offset + offset;
  const glm::vec4* motions =
      lists.depth_motions.data() + batch.instance_offset + offset;
  for (uint32_t i = 0; i < count; ++i, dst += kStride) {
    std::memcpy(dst, &worlds[i], sizeof(glm::mat4));
    std::memcpy(dst + sizeof(glm::mat4), &motions[i], sizeof(glm::vec4));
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
