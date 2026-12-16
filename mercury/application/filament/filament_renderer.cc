// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "filament_renderer.h"

#include <filament-iblprefilter/IBLPrefilterContext.h>
#include <filament/Color.h>
#include <filament/Exposure.h>
#include <filament/IndexBuffer.h>
#include <filament/LightManager.h>
#include <filament/RenderableManager.h>
#include <filament/Texture.h>
#include <filament/TextureSampler.h>
#include <filament/TransformManager.h>
#include <filament/VertexBuffer.h>
#include <filament/Viewport.h>
#include <geometry/SurfaceOrientation.h>
#include <math/half.h>
#include <stb/stb_image.h>
#include <utils/EntityManager.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>

#include "components/components.h"
#include "debugger/debugger.h"
#include "debugger/profiler.h"
#include "glm/ext/matrix_transform.hpp"
#include "lighting/procedural_sky.h"
#include "math/time.h"
#include "meshoptimizer/src/meshoptimizer.h"
#include "os/filesystem.h"
#include "properties/transform.h"
#include "scene/map_scene.h"

namespace Mercury::fil {

namespace {

// Filament lights use physical units; Mercury's intensities are Unity-like
// multipliers around 1. The sun anchors the scale at Filament's reference
// 100000 lux. A point light's intensity is luminous power in lumens, so its
// illuminance at distance d is power / (4*pi*d^2); multiplying by 4*pi makes
// an intensity-1 point at 1 m match an intensity-1 sun.
constexpr float kSunLuxPerIntensity = 100000.0f;
constexpr float kPointLumensPerIntensity =
    4.0f * glm::pi<float>() * kSunLuxPerIntensity;
// An authored radiance R maps to R * kSunLuxPerIntensity / pi nits at the sun
// anchor: a Lambertian surface lit to the sun's 100000 lux has radiance
// 100000/pi (nits are candela per square metre, i.e. lux/pi for a Lambertian
// emitter). Lit emissive is converted so it shares the lights' pre-exposed
// scale; Filament then applies the camera exposure (emissive.w = 1).
constexpr float kLuminancePerIntensity = kSunLuxPerIntensity / glm::pi<float>();
// The sun's physical angular radius, as seen from the ground. PCSS takes a
// SUN's shadowBulbRadius = tan(angular radius) directly; without it Filament
// falls back to the sky-drawn sun's 0.545 deg radius scaled by the 10x halo
// size, or 5.45 deg, which is ~20x too soft.
constexpr float kSunAngularRadiusDegrees = 0.266f;
// How often expired mesh/texture sources are swept away.
constexpr uint64_t kSweepEvery = 30;
// The room probe is captured once the scene has been still for this many
// frames, and no more often than every kProbeMinInterval frames.
constexpr uint64_t kProbeQuietFrames = 3;
constexpr uint64_t kProbeMinInterval = 30;
// Glass below this index of refraction hardly bends the view; it keeps
// screen-space refraction (to show what is inside it) even with a probe.
constexpr float kCubemapRefractionMinIor = 1.1f;

// Uploads hand ownership of their buffer to Filament, which releases it
// through this callback once the copy has been consumed.
void DeleteUpload(void* buffer, size_t /*size*/, void* /*user*/) {
  delete[] static_cast<uint8_t*>(buffer);
}

uint8_t* CopyToHeap(const void* data, size_t bytes) {
  auto* copy = new uint8_t[bytes];
  std::memcpy(copy, data, bytes);
  return copy;
}

filament::math::half ToHalfClamped(float v) {
  if (!std::isfinite(v)) return filament::math::half(0.0f);
  return filament::math::half(std::clamp(v, -65000.0f, 65000.0f));
}

glm::vec3 SrgbToLinear(const glm::vec3& c) {
  const filament::LinearColor linear =
      filament::Color::toLinear(filament::sRGBColor{c.r, c.g, c.b});
  return {linear.r, linear.g, linear.b};
}

// Shared per-light shadow settings. Under ShadowType::PCSS Filament derives
// the penumbra from the light's physical size scaled by `penumbraScale`, so
// `soft` selects the PCSS edge: 1 widens it by the bulb radius, 0 collapses
// it to a sharp edge. The constant bias only matters on the PCF path.
filament::LightManager::ShadowOptions MakeShadowOptions(
    float bias, float bulb_radius, bool soft, uint32_t map_size = 1024) {
  filament::LightManager::ShadowOptions options;
  options.mapSize = map_size;
  options.constantBias = std::clamp(bias, 0.0f, 0.05f);
  options.shadowBulbRadius = std::max(bulb_radius, 0.01f);
  options.penumbraScale = soft ? 1.0f : 0.0f;
  return options;
}

// Filament's matrices are column-major like glm's, so the scalar
// constructor takes glm's column order directly.
filament::math::float2 ToFilament(const glm::vec2& v) { return {v.x, v.y}; }
filament::math::float3 ToFilament(const glm::vec3& v) {
  return {v.x, v.y, v.z};
}
filament::math::float4 ToFilament(const glm::vec4& v) {
  return {v.x, v.y, v.z, v.w};
}

const RenderMaterial& DrawMaterial(const RenderMesh& mesh,
                                   const RenderDraw& draw) {
  static const RenderMaterial kDefault;
  return mesh.materials.empty()
             ? kDefault
             : mesh.materials[std::min<size_t>(draw.material,
                                               mesh.materials.size() - 1)];
}

void SetBaseColor(filament::MaterialInstance* instance,
                  const RenderMaterial& material) {
  instance->setParameter(
      "baseColor", ToFilament(glm::vec4(SrgbToLinear(glm::vec3(material.color)),
                                        material.color.a)));
}
filament::math::mat4f ToFilament(const glm::mat4& m) {
  return filament::math::mat4f(
      m[0][0], m[0][1], m[0][2], m[0][3], m[1][0], m[1][1], m[1][2], m[1][3],
      m[2][0], m[2][1], m[2][2], m[2][3], m[3][0], m[3][1], m[3][2], m[3][3]);
}

// One byte per channel, normalized, which is what Filament's COLOR
// attribute takes.
std::vector<uint8_t> PackColors(const MeshGeometry& geometry) {
  std::vector<uint8_t> colors(geometry.vertices.size() * 4);
  for (size_t i = 0; i < geometry.vertices.size(); i++) {
    const glm::vec4 c = glm::clamp(geometry.vertices[i].color, 0.0f, 1.0f);
    colors[i * 4 + 0] = static_cast<uint8_t>(c.r * 255.0f + 0.5f);
    colors[i * 4 + 1] = static_cast<uint8_t>(c.g * 255.0f + 0.5f);
    colors[i * 4 + 2] = static_cast<uint8_t>(c.b * 255.0f + 0.5f);
    colors[i * 4 + 3] = static_cast<uint8_t>(c.a * 255.0f + 0.5f);
  }
  return colors;
}

// Tangent frames as normalized short4 quaternions (8 bytes/vertex vs 16 for
// float4 quatf), Filament's compact TANGENTS representation.
std::vector<filament::math::short4> PackTangentsShort4(
    const std::vector<filament::math::float3>& normals,
    const std::vector<filament::math::float4>& tangents) {
  const size_t count = normals.size();
  filament::geometry::SurfaceOrientation::Builder builder;
  builder.vertexCount(count);
  builder.normals(normals.data(), sizeof(filament::math::float3));
  builder.tangents(tangents.data(), sizeof(filament::math::float4));
  std::unique_ptr<filament::geometry::SurfaceOrientation> orientation(
      builder.build());
  std::vector<filament::math::short4> quats(count);
  if (orientation) {
    orientation->getQuats(quats.data(), count, sizeof(filament::math::short4));
  } else {
    for (size_t i = 0; i < count; i++) quats[i] = {0, 0, 0, 32767};
  }
  return quats;
}

std::vector<filament::math::short4> PackTangents(const MeshGeometry& source) {
  const size_t count = source.vertices.size();
  std::vector<filament::math::float3> normals(count);
  std::vector<filament::math::float4> tangents(count);
  for (size_t i = 0; i < count; i++) {
    const ModelVertex& v = source.vertices[i];
    normals[i] = ToFilament(v.normal);
    tangents[i] = ToFilament(v.tangent);
  }
  return PackTangentsShort4(normals, tangents);
}

}  // namespace

// The IBL prefilter context and its filters, made once (each builds
// materials and a kernel texture) and shared by the skybox and the probe.
struct FilamentRenderer::Prefilter {
  explicit Prefilter(filament::Engine& engine)
      : context(engine),
        to_cube(context),
        // The default specular config has 5 roughness levels; 9 is
        // log2(256) + 1, the full mip chain of the default probe cube, so
        // every roughness step has its own filtered level instead of the
        // roughest surfaces sampling a 16 px one (which shows a small bright
        // emitter as mip-ring bands). Shared with the panorama skybox, which
        // gets the same finer chain.
        specular(context,
                 IBLPrefilterContext::SpecularFilter::Config{
                     .sampleCount = 1024,
                     .levelCount = 9,
                 }),
        irradiance(context) {}
  IBLPrefilterContext context;
  IBLPrefilterContext::EquirectangularToCubemap to_cube;
  IBLPrefilterContext::SpecularFilter specular;
  IBLPrefilterContext::IrradianceFilter irradiance;
};

FilamentRenderer::FilamentRenderer() = default;
FilamentRenderer::~FilamentRenderer() = default;

FilamentRenderer::Prefilter& FilamentRenderer::EnsurePrefilter(
    filament::Engine* engine) {
  if (!prefilter_) prefilter_ = std::make_unique<Prefilter>(*engine);
  return *prefilter_;
}

bool FilamentRenderer::Init(filament::Engine* engine) {
  engine_ = engine;
  lit_[0][0] = LoadMaterial("lit_opaque");
  lit_[0][1] = LoadMaterial("lit_opaque_double_sided");
  lit_opaque_ssr_[0] = LoadMaterial("lit_opaque_ssr");
  lit_opaque_ssr_[1] = LoadMaterial("lit_opaque_ssr_double_sided");
  lit_[1][0] = LoadMaterial("lit_transparent");
  lit_[1][1] = LoadMaterial("lit_transparent_double_sided");
  lit_[2][0] = LoadMaterial("lit_transmissive");
  lit_[2][1] = LoadMaterial("lit_transmissive_double_sided");
  lit_[3][0] = LoadMaterial("lit_masked");
  lit_[3][1] = LoadMaterial("lit_masked_double_sided");
  lit_cubemap_[0] = LoadMaterial("lit_transmissive_cubemap");
  lit_cubemap_[1] = LoadMaterial("lit_transmissive_cubemap_double_sided");
  unlit_ = LoadMaterial("unlit");
  unlit_transparent_ = LoadMaterial("unlit_transparent");
  unlit_additive_ = LoadMaterial("unlit_additive");
  unlit_flame_ = LoadMaterial("unlit_flame");
  octahedral_blit_ = LoadMaterial("octahedral_blit");
  sdf_ = LoadMaterial("text_sdf");
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 2; j++) {
      if (!lit_[i][j]) return false;
    }
  }
  if (!lit_opaque_ssr_[0] || !lit_opaque_ssr_[1]) return false;
  if (!lit_cubemap_[0] || !lit_cubemap_[1]) return false;
  if (!unlit_ || !unlit_transparent_ || !unlit_additive_ || !unlit_flame_ ||
      !octahedral_blit_ || !sdf_) {
    return false;
  }
  scene_ = engine_->createScene();

  // The texture shown when a material has no image: 1x1 white, plus a 1x1
  // flat tangent-space normal. Filament panics at draw time on unbound
  // samplers, so every material sampler is always bound to something.
  auto make_1x1 = [&](filament::Texture::InternalFormat format,
                      const uint8_t pixel[4]) {
    filament::Texture* tex =
        filament::Texture::Builder()
            .width(1)
            .height(1)
            .levels(1)
            .usage(filament::Texture::Usage::SAMPLEABLE |
                   filament::Texture::Usage::UPLOADABLE)
            .format(format)
            .sampler(filament::Texture::Sampler::SAMPLER_2D)
            .build(*engine_);
    if (tex) {
      tex->setImage(
          *engine_, 0,
          filament::Texture::PixelBufferDescriptor(
              CopyToHeap(pixel, 4), 4, filament::backend::PixelDataFormat::RGBA,
              filament::backend::PixelDataType::UBYTE, 1, 0, 0, 0,
              DeleteUpload));
    }
    return tex;
  };
  const uint8_t white_px[4] = {0xff, 0xff, 0xff, 0xff};
  const uint8_t normal_px[4] = {0x80, 0x80, 0xff, 0xff};
  white_ = make_1x1(filament::Texture::InternalFormat::SRGB8_A8, white_px);
  flat_normal_ = make_1x1(filament::Texture::InternalFormat::RGBA8, normal_px);
  gi_dummy_3d_ = filament::Texture::Builder()
                     .width(1)
                     .height(1)
                     .depth(4)
                     .levels(1)
                     .usage(filament::Texture::Usage::SAMPLEABLE |
                            filament::Texture::Usage::UPLOADABLE)
                     .format(filament::Texture::InternalFormat::RGBA16F)
                     .sampler(filament::Texture::Sampler::SAMPLER_3D)
                     .build(*engine_);
  if (gi_dummy_3d_) {
    // 4 slabs: sh_r=0, sh_g=0, sh_b=0, meta=(skyVis=1, sunVis=1, ao=1, valid=1)
    const filament::math::half dummy_px[16] = {
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(1.0f), filament::math::half(1.0f),
        filament::math::half(1.0f), filament::math::half(1.0f)};
    gi_dummy_3d_->setImage(
        *engine_, 0, 0, 0, 0, 1, 1, 4,
        filament::Texture::PixelBufferDescriptor(
            CopyToHeap(dummy_px, sizeof(dummy_px)), sizeof(dummy_px),
            filament::backend::PixelDataFormat::RGBA,
            filament::backend::PixelDataType::HALF, 1, 0, 0, 0, DeleteUpload));
  }
  sun_vol_dummy_3d_ = filament::Texture::Builder()
                          .width(1)
                          .height(1)
                          .depth(1)
                          .levels(1)
                          .usage(filament::Texture::Usage::SAMPLEABLE |
                                 filament::Texture::Usage::UPLOADABLE)
                          .format(filament::Texture::InternalFormat::R8)
                          .sampler(filament::Texture::Sampler::SAMPLER_3D)
                          .build(*engine_);
  if (sun_vol_dummy_3d_) {
    const uint8_t sun_px = 255u;
    sun_vol_dummy_3d_->setImage(
        *engine_, 0, 0, 0, 0, 1, 1, 1,
        filament::Texture::PixelBufferDescriptor(
            CopyToHeap(&sun_px, 1), 1, filament::backend::PixelDataFormat::R,
            filament::backend::PixelDataType::UBYTE, 1, 0, 0, 0, DeleteUpload));
  }
  probe_array_dummy_ =
      filament::Texture::Builder()
          .width(1)
          .height(1)
          .depth(1)
          .levels(1)
          .usage(filament::Texture::Usage::SAMPLEABLE |
                 filament::Texture::Usage::UPLOADABLE)
          .format(filament::Texture::InternalFormat::RGBA16F)
          .sampler(filament::Texture::Sampler::SAMPLER_2D_ARRAY)
          .build(*engine_);
  if (probe_array_dummy_) {
    const filament::math::half zero_px[4] = {
        filament::math::half(0.0f), filament::math::half(0.0f),
        filament::math::half(0.0f), filament::math::half(1.0f)};
    probe_array_dummy_->setImage(
        *engine_, 0, 0, 0, 0, 1, 1, 1,
        filament::Texture::PixelBufferDescriptor(
            CopyToHeap(zero_px, sizeof(zero_px)), sizeof(zero_px),
            filament::backend::PixelDataFormat::RGBA,
            filament::backend::PixelDataType::HALF, 1, 0, 0, 0, DeleteUpload));
  }
  return scene_ != nullptr && white_ != nullptr && flat_normal_ != nullptr &&
         gi_dummy_3d_ != nullptr && sun_vol_dummy_3d_ != nullptr &&
         probe_array_dummy_ != nullptr;
}

filament::Material* FilamentRenderer::LoadMaterial(const char* name) {
  const fs::path path =
      os::EngineMaterialDir() / (std::string(name) + ".filamat");
  const auto bytes = os::ReadBytes(path);
  if (!bytes) {
    PDebug::error("Filament: could not open material {}", path.string());
    return nullptr;
  }
  filament::Material* material = filament::Material::Builder()
                                     .package(bytes->data(), bytes->size())
                                     .build(*engine_);
  if (!material) {
    PDebug::error("Filament: could not compile material {}", name);
  }
  return material;
}

void FilamentRenderer::SetFallbackSkybox(filament::Skybox* skybox) {
  fallback_sky_ = skybox;
  if (scene_ && !has_panorama_ibl_) {
    scene_->setSkybox(fallback_sky_);
  }
}

void FilamentRenderer::SetSkyboxForClear(bool show_panorama) {
  if (!scene_) return;
  const bool suppress_sky =
      debug_view_mode_ == DebugViewMode::kShadowsOnly ||
      debug_view_mode_ == DebugViewMode::kDirectOnly ||
      debug_view_mode_ == DebugViewMode::kIndirectGi ||
      debug_view_mode_ == DebugViewMode::kSkyVisibility ||
      debug_view_mode_ == DebugViewMode::kAmbientOcclusion ||
      debug_view_mode_ == DebugViewMode::kNormals ||
      debug_view_mode_ == DebugViewMode::kAlbedo ||
      debug_view_mode_ == DebugViewMode::kRoughnessMetallic;
  scene_->setSkybox(!suppress_sky && show_panorama && panorama_sky_
                        ? panorama_sky_
                        : fallback_sky_);
}

void FilamentRenderer::SetRenderTextures(
    const std::unordered_map<std::string, filament::Texture*>& textures) {
  if (textures == render_textures_) return;
  render_textures_ = textures;
  const filament::TextureSampler rt_sampler(
      filament::TextureSampler::MagFilter::LINEAR,
      filament::TextureSampler::WrapMode::CLAMP_TO_EDGE);
  for (auto& [entity, record] : proxies_) {
    for (DrawRecord& draw : record.draws) {
      if (draw.render_texture.empty() || !draw.material) continue;
      auto it = render_textures_.find(draw.render_texture);
      filament::Texture* tex =
          (it != render_textures_.end() && it->second) ? it->second : white_;
      if (tex) draw.material->setParameter("baseColorMap", tex, rt_sampler);
    }
  }
}

void FilamentRenderer::SweepGarbage(filament::Engine* engine, bool all) {
  auto ready = [&](const auto& item) {
    return all || item.first + 3 <= frame_;
  };
  // Destroy Skybox and IndirectLight before the Texture objects they sample.
  std::erase_if(garbage_skyboxes_, [&](const auto& item) {
    if (!ready(item)) return false;
    engine->destroy(item.second);
    return true;
  });
  std::erase_if(garbage_indirect_lights_, [&](const auto& item) {
    if (!ready(item)) return false;
    engine->destroy(item.second);
    return true;
  });
  std::erase_if(garbage_textures_, [&](const auto& item) {
    if (!ready(item)) return false;
    engine->destroy(item.second);
    return true;
  });
  std::erase_if(garbage_materials_, [&](const auto& item) {
    if (!ready(item)) return false;
    engine->destroy(item.second);
    return true;
  });
  std::erase_if(garbage_vertex_buffers_, [&](const auto& item) {
    if (!ready(item)) return false;
    engine->destroy(item.second);
    return true;
  });
  std::erase_if(garbage_index_buffers_, [&](const auto& item) {
    if (!ready(item)) return false;
    engine->destroy(item.second);
    return true;
  });
}

void FilamentRenderer::Shutdown(filament::Engine* engine) {
  if (!engine) return;
  for (auto& [entity, record] : proxies_) {
    for (DrawRecord& draw : record.draws) {
      if (scene_ && draw.in_scene) scene_->remove(draw.renderable);
      engine->destroy(draw.renderable);
      utils::EntityManager::get().destroy(draw.renderable);
      if (draw.owns_material && draw.material) engine->destroy(draw.material);
    }
    for (auto& sm : record.shared_materials) {
      if (sm.instance) engine->destroy(sm.instance);
    }
    for (filament::VertexBuffer* vb : record.owned_vertex_buffers) {
      if (vb) engine->destroy(vb);
    }
    for (filament::IndexBuffer* ib : record.owned_index_buffers) {
      if (ib) engine->destroy(ib);
    }
  }
  proxies_.clear();
  render_textures_.clear();
  DestroyFlames(engine);
  ClearReflectionProbes();
  DestroyOctBlitResources(engine);
  DestroyLights(engine);
  if (debug_ao_ibl_) {
    if (scene_) scene_->setIndirectLight(nullptr);
    engine->destroy(debug_ao_ibl_);
    debug_ao_ibl_ = nullptr;
  }
  RetireProbeLight();
  DestroyProbeTargets(engine);
  SweepGarbage(engine, true);
  prefilter_.reset();
  fallback_sky_ = nullptr;
  for (auto& [id, entry] : meshes_) {
    engine->destroy(entry.vertices);
    engine->destroy(entry.indices);
  }
  meshes_.clear();
  for (auto& [id, entry] : textures_) {
    engine->destroy(entry.texture);
  }
  textures_.clear();
  if (white_) {
    engine->destroy(white_);
    white_ = nullptr;
  }
  if (flat_normal_) {
    engine->destroy(flat_normal_);
    flat_normal_ = nullptr;
  }
  if (gi_tex_) {
    engine->destroy(gi_tex_);
    gi_tex_ = nullptr;
  }
  if (sun_vol_tex_) {
    engine->destroy(sun_vol_tex_);
    sun_vol_tex_ = nullptr;
  }
  if (gi_dummy_3d_) {
    engine->destroy(gi_dummy_3d_);
    gi_dummy_3d_ = nullptr;
  }
  if (sun_vol_dummy_3d_) {
    engine->destroy(sun_vol_dummy_3d_);
    sun_vol_dummy_3d_ = nullptr;
  }
  if (probe_array_dummy_) {
    engine->destroy(probe_array_dummy_);
    probe_array_dummy_ = nullptr;
  }
  gi_active_ = false;
  gi_synced_for_map_ = false;
  gi_map_key_.clear();
  gi_baked_hash_ = 0;
  gi_auto_probes_.clear();
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 2; j++) {
      if (lit_[i][j]) {
        engine->destroy(lit_[i][j]);
        lit_[i][j] = nullptr;
      }
    }
  }
  for (filament::Material*& ssr_mat : lit_opaque_ssr_) {
    if (ssr_mat) engine->destroy(ssr_mat);
    ssr_mat = nullptr;
  }
  for (filament::Material*& cubemap : lit_cubemap_) {
    if (cubemap) engine->destroy(cubemap);
    cubemap = nullptr;
  }
  if (unlit_) {
    engine->destroy(unlit_);
    unlit_ = nullptr;
  }
  if (unlit_transparent_) {
    engine->destroy(unlit_transparent_);
    unlit_transparent_ = nullptr;
  }
  if (unlit_additive_) {
    engine->destroy(unlit_additive_);
    unlit_additive_ = nullptr;
  }
  if (unlit_flame_) {
    engine->destroy(unlit_flame_);
    unlit_flame_ = nullptr;
  }
  if (octahedral_blit_) {
    engine->destroy(octahedral_blit_);
    octahedral_blit_ = nullptr;
  }
  if (sdf_) {
    engine->destroy(sdf_);
    sdf_ = nullptr;
  }
  if (scene_) {
    engine->destroy(scene_);
    scene_ = nullptr;
  }
  sun_direction_ = glm::vec3(0.0f);
  sun_color_ = glm::vec3(0.0f);
  sun_shadows_ = false;
  sun_soft_shadows_ = false;
  sun_contact_shadows_ = false;
  engine_ = nullptr;
}

filament::Texture* FilamentRenderer::UploadTexture(
    filament::Engine* engine, const std::shared_ptr<ImageData>& image) {
  if (!image) return nullptr;
  if (auto it = textures_.find(image->id); it != textures_.end()) {
    it->second.source = image;
    return it->second.texture;
  }
  if (image->pixels.empty()) return nullptr;

  filament::Texture* texture =
      filament::Texture::Builder()
          .width(static_cast<uint32_t>(image->width))
          .height(static_cast<uint32_t>(image->height))
          .levels(0xFF)
          .usage(filament::Texture::Usage::SAMPLEABLE |
                 filament::Texture::Usage::UPLOADABLE |
                 filament::Texture::Usage::GEN_MIPMAPPABLE)
          .format(image->srgb ? filament::Texture::InternalFormat::SRGB8_A8
                              : filament::Texture::InternalFormat::RGBA8)
          .sampler(filament::Texture::Sampler::SAMPLER_2D)
          .build(*engine);
  if (!texture) return nullptr;
  const size_t bytes = image->pixels.size();
  texture->setImage(
      *engine, 0,
      filament::Texture::PixelBufferDescriptor(
          CopyToHeap(image->pixels.data(), bytes), bytes,
          filament::backend::PixelDataFormat::RGBA,
          filament::backend::PixelDataType::UBYTE, 1, 0, 0, 0, DeleteUpload));
  texture->generateMipmaps(*engine);

  TextureEntry entry;
  entry.texture = texture;
  entry.source = image;
  textures_.emplace(image->id, entry);
  return texture;
}

bool FilamentRenderer::UploadPackedBatch(
    filament::Engine* engine, const std::vector<glm::vec3>& positions,
    const std::vector<filament::math::short4>& tangents,
    const std::vector<uint8_t>& colors, const std::vector<glm::vec2>& uvs,
    const std::vector<uint32_t>& indices, filament::VertexBuffer** out_vertices,
    filament::IndexBuffer** out_indices) {
  const size_t count = positions.size();
  if (count == 0 || indices.empty()) return false;

  filament::VertexBuffer::Builder builder;
  builder.vertexCount(static_cast<uint32_t>(count))
      .bufferCount(4)
      .attribute(filament::VertexAttribute::POSITION, 0,
                 filament::VertexBuffer::AttributeType::FLOAT3, 0,
                 sizeof(glm::vec3))
      .attribute(filament::VertexAttribute::TANGENTS, 1,
                 filament::VertexBuffer::AttributeType::SHORT4, 0,
                 sizeof(filament::math::short4))
      .normalized(filament::VertexAttribute::TANGENTS)
      .attribute(filament::VertexAttribute::COLOR, 2,
                 filament::VertexBuffer::AttributeType::UBYTE4, 0, 4)
      .normalized(filament::VertexAttribute::COLOR)
      .attribute(filament::VertexAttribute::UV0, 3,
                 filament::VertexBuffer::AttributeType::FLOAT2, 0,
                 sizeof(glm::vec2));
  filament::VertexBuffer* vb = builder.build(*engine);
  if (!vb) return false;

  const size_t pos_bytes = sizeof(glm::vec3) * count;
  const size_t quat_bytes = sizeof(filament::math::short4) * count;
  const size_t color_bytes = colors.size();
  const size_t uv_bytes = sizeof(glm::vec2) * count;
  vb->setBufferAt(
      *engine, 0,
      {CopyToHeap(positions.data(), pos_bytes), pos_bytes, DeleteUpload});
  vb->setBufferAt(
      *engine, 1,
      {CopyToHeap(tangents.data(), quat_bytes), quat_bytes, DeleteUpload});
  vb->setBufferAt(
      *engine, 2,
      {CopyToHeap(colors.data(), color_bytes), color_bytes, DeleteUpload});
  vb->setBufferAt(*engine, 3,
                  {CopyToHeap(uvs.data(), uv_bytes), uv_bytes, DeleteUpload});

  const bool use_u16 = count <= 65535;
  filament::IndexBuffer* ib =
      filament::IndexBuffer::Builder()
          .indexCount(static_cast<uint32_t>(indices.size()))
          .bufferType(use_u16 ? filament::IndexBuffer::IndexType::USHORT
                              : filament::IndexBuffer::IndexType::UINT)
          .build(*engine);
  if (!ib) {
    engine->destroy(vb);
    return false;
  }
  if (use_u16) {
    std::vector<uint16_t> idx16(indices.size());
    for (size_t i = 0; i < indices.size(); i++) {
      idx16[i] = static_cast<uint16_t>(indices[i]);
    }
    const size_t index_bytes = idx16.size() * sizeof(uint16_t);
    ib->setBuffer(*engine, {CopyToHeap(idx16.data(), index_bytes), index_bytes,
                            DeleteUpload});
  } else {
    const size_t index_bytes = indices.size() * sizeof(uint32_t);
    ib->setBuffer(*engine, {CopyToHeap(indices.data(), index_bytes),
                            index_bytes, DeleteUpload});
  }
  *out_vertices = vb;
  *out_indices = ib;
  return true;
}

filament::VertexBuffer* FilamentRenderer::UploadGeometry(
    filament::Engine* engine, const MeshGeometry& geometry,
    filament::Box* bounds) {
  const size_t count = geometry.vertices.size();
  if (count == 0 || geometry.indices.empty()) return nullptr;

  // Pack positions into contiguous 12-byte vec3s (8x smaller than uploading
  // full 96-byte ModelVertex structs) and tangents into 8-byte short4s.
  std::vector<glm::vec3> positions(count);
  std::vector<glm::vec2> uvs(count);
  for (size_t i = 0; i < count; i++) {
    positions[i] = geometry.vertices[i].position;
    uvs[i] = geometry.vertices[i].uv;
  }
  std::vector<uint8_t> colors = PackColors(geometry);
  std::vector<filament::math::short4> quats = PackTangents(geometry);
  // Filament takes bone indices as ushort4; Mercury's are uint32.
  std::vector<uint16_t> joints;
  if (geometry.skinned) {
    joints.resize(count * 4);
    for (size_t i = 0; i < count; i++) {
      for (int b = 0; b < 4; b++)
        joints[i * 4 + b] =
            static_cast<uint16_t>(geometry.vertices[i].joints[b] & 0xffffu);
    }
  }

  filament::VertexBuffer::Builder builder;
  builder.vertexCount(static_cast<uint32_t>(count))
      .bufferCount(geometry.skinned ? 6 : 4)
      .attribute(filament::VertexAttribute::POSITION, 0,
                 filament::VertexBuffer::AttributeType::FLOAT3, 0,
                 sizeof(glm::vec3))
      .attribute(filament::VertexAttribute::TANGENTS, 1,
                 filament::VertexBuffer::AttributeType::SHORT4, 0,
                 sizeof(filament::math::short4))
      .normalized(filament::VertexAttribute::TANGENTS)
      .attribute(filament::VertexAttribute::COLOR, 2,
                 filament::VertexBuffer::AttributeType::UBYTE4, 0, 4)
      .normalized(filament::VertexAttribute::COLOR)
      .attribute(filament::VertexAttribute::UV0, 3,
                 filament::VertexBuffer::AttributeType::FLOAT2, 0,
                 sizeof(glm::vec2));
  if (geometry.skinned) {
    builder.attribute(filament::VertexAttribute::BONE_INDICES, 4,
                      filament::VertexBuffer::AttributeType::USHORT4, 0, 8);
    builder.attribute(filament::VertexAttribute::BONE_WEIGHTS, 5,
                      filament::VertexBuffer::AttributeType::FLOAT4, 0,
                      sizeof(glm::vec4));
  }
  filament::VertexBuffer* vertices = builder.build(*engine);
  if (!vertices) return nullptr;

  const size_t position_bytes = sizeof(glm::vec3) * count;
  const size_t quat_bytes = sizeof(filament::math::short4) * count;
  const size_t color_bytes = colors.size();
  const size_t uv_bytes = sizeof(glm::vec2) * count;
  vertices->setBufferAt(*engine, 0,
                        {CopyToHeap(positions.data(), position_bytes),
                         position_bytes, DeleteUpload});
  vertices->setBufferAt(
      *engine, 1,
      {CopyToHeap(quats.data(), quat_bytes), quat_bytes, DeleteUpload});
  vertices->setBufferAt(
      *engine, 2,
      {CopyToHeap(colors.data(), color_bytes), color_bytes, DeleteUpload});
  vertices->setBufferAt(
      *engine, 3, {CopyToHeap(uvs.data(), uv_bytes), uv_bytes, DeleteUpload});
  if (geometry.skinned) {
    const size_t joint_bytes = joints.size() * sizeof(uint16_t);
    const size_t weight_bytes = count * sizeof(glm::vec4);
    vertices->setBufferAt(
        *engine, 4,
        {CopyToHeap(joints.data(), joint_bytes), joint_bytes, DeleteUpload});
    std::vector<glm::vec4> weights(count);
    for (size_t i = 0; i < count; i++)
      weights[i] = geometry.vertices[i].weights;
    vertices->setBufferAt(
        *engine, 5,
        {CopyToHeap(weights.data(), weight_bytes), weight_bytes, DeleteUpload});
  }

  std::vector<uint32_t> opt_indices = geometry.indices;
  if (!geometry.skinned && opt_indices.size() >= 3) {
    meshopt_optimizeVertexCache(opt_indices.data(), opt_indices.data(),
                                opt_indices.size(), count);
  }
  const bool use_u16 = count <= 65535;
  filament::IndexBuffer* indices =
      filament::IndexBuffer::Builder()
          .indexCount(static_cast<uint32_t>(opt_indices.size()))
          .bufferType(use_u16 ? filament::IndexBuffer::IndexType::USHORT
                              : filament::IndexBuffer::IndexType::UINT)
          .build(*engine);
  if (!indices) {
    engine->destroy(vertices);
    return nullptr;
  }
  if (use_u16) {
    std::vector<uint16_t> idx16(opt_indices.size());
    for (size_t i = 0; i < opt_indices.size(); i++) {
      idx16[i] = static_cast<uint16_t>(opt_indices[i]);
    }
    const size_t index_bytes = idx16.size() * sizeof(uint16_t);
    indices->setBuffer(*engine, {CopyToHeap(idx16.data(), index_bytes),
                                 index_bytes, DeleteUpload});
  } else {
    const size_t index_bytes = opt_indices.size() * sizeof(uint32_t);
    indices->setBuffer(*engine, {CopyToHeap(opt_indices.data(), index_bytes),
                                 index_bytes, DeleteUpload});
  }

  const glm::vec3 half = (geometry.bounds_max - geometry.bounds_min) * 0.5f;
  bounds->center = ToFilament(geometry.bounds_min + half);
  bounds->halfExtent = ToFilament(half);

  MeshEntry entry;
  entry.vertices = vertices;
  entry.indices = indices;
  entry.bounds = *bounds;
  meshes_.emplace(geometry.id, entry);
  return vertices;
}

void FilamentRenderer::DestroyProxy(filament::Engine* engine,
                                    entt::entity entity) {
  auto it = proxies_.find(entity);
  if (it == proxies_.end()) return;
  scene_revision_++;
  for (DrawRecord& draw : it->second.draws) {
    if (scene_ && draw.in_scene) scene_->remove(draw.renderable);
    engine->destroy(draw.renderable);
    utils::EntityManager::get().destroy(draw.renderable);
    if (draw.owns_material && draw.material) {
      garbage_materials_.emplace_back(frame_, draw.material);
    }
  }
  for (auto& sm : it->second.shared_materials) {
    if (sm.instance) garbage_materials_.emplace_back(frame_, sm.instance);
  }
  for (filament::VertexBuffer* vb : it->second.owned_vertex_buffers) {
    if (vb) garbage_vertex_buffers_.emplace_back(frame_, vb);
  }
  for (filament::IndexBuffer* ib : it->second.owned_index_buffers) {
    if (ib) garbage_index_buffers_.emplace_back(frame_, ib);
  }
  proxies_.erase(it);
}

filament::MaterialInstance* FilamentRenderer::CreateMaterialInstance(
    filament::Engine* engine, const RenderMaterial& material,
    const filament::Box* transmissive_box, const glm::mat4* transmissive_world,
    bool* out_transmissive) {
  const bool is_unlit =
      material.sdf_text || material.unlit || material.additive;
  const bool is_transmissive = !is_unlit && material.transmission > 0.0f;
  if (out_transmissive) *out_transmissive = is_transmissive;
  const int surface =
      is_transmissive
          ? 2
          : (material.alpha_masked ? 3 : (material.transparent ? 1 : 0));

  float thickness = material.thickness;
  bool slab = false;
  if (is_transmissive && thickness <= 0.0f && transmissive_box &&
      transmissive_world) {
    const glm::vec3 half(transmissive_box->halfExtent.x,
                         transmissive_box->halfExtent.y,
                         transmissive_box->halfExtent.z);
    const glm::mat4& box_world = *transmissive_world;
    const glm::vec3 extent(
        glm::length(glm::vec3(box_world[0]) * (half.x * 2.0f)),
        glm::length(glm::vec3(box_world[1]) * (half.y * 2.0f)),
        glm::length(glm::vec3(box_world[2]) * (half.z * 2.0f)));
    const float smallest =
        std::max(std::min({extent.x, extent.y, extent.z}), 1e-6f);
    const float largest = std::max({extent.x, extent.y, extent.z});
    thickness = largest / smallest > 10.0f ? 0.001f
                                           : std::clamp(smallest, 0.001f, 2.0f);
    slab = largest / smallest > 4.0f;
  }

  filament::Material* base =
      material.sdf_text
          ? sdf_
          : (material.additive
                 ? unlit_additive_
                 : ((material.transparent || material.alpha_masked)
                        ? unlit_transparent_
                        : unlit_));
  if (!is_unlit) {
    const int side = material.double_sided ? 1 : 0;
    if (is_transmissive && probe_refraction_ && !slab &&
        material.ior > kCubemapRefractionMinIor) {
      base = lit_cubemap_[side];
    } else if (surface == 0) {
      // Only bind the screenSpace reflection shader variant to opaque surfaces
      // that have enough glossy/metallic texels to show visible SSR; rough
      // matte surfaces skip Filament's full-screen SSR raymarch pass and rely
      // on local parallax-corrected reflection probes + sky IBL instead.
      const float base_rough =
          std::clamp(1.0f - material.smoothness, 0.05f, 1.0f);
      const float base_metal = std::clamp(material.metallic, 0.0f, 1.0f);
      constexpr float kRoughCutoff = 0.58f;
      constexpr float kMetalCutoff = 0.35f;
      bool needs_ssr = false;
      if (!material.orm_texture || material.orm_texture->pixels.size() < 4 ||
          material.orm_texture->width <= 0 ||
          material.orm_texture->height <= 0) {
        needs_ssr = base_rough <= kRoughCutoff || base_metal >= kMetalCutoff;
      } else {
        const auto& img = *material.orm_texture;
        // Cache per (orm id, quantized roughness/metallic) to avoid rescanning
        // shared ORM textures across submeshes.
        const uint64_t q_r =
            static_cast<uint64_t>(std::lround(base_rough * 100.0f));
        const uint64_t q_m =
            static_cast<uint64_t>(std::lround(base_metal * 100.0f));
        const uint64_t cache_key =
            img.id ^ (q_r * 0x9e3779b97f4a7c15ULL) ^
            (q_m * 0xbf58476d1ce4e5b9ULL);
        auto it = orm_glossy_cache_.find(cache_key);
        if (it != orm_glossy_cache_.end()) {
          needs_ssr = it->second;
        } else {
          const int sx = std::max(1, img.width / 16);
          const int sy = std::max(1, img.height / 16);
          int glossy = 0;
          int total = 0;
          for (int y = 0; y < img.height; y += sy) {
            for (int x = 0; x < img.width; x += sx) {
              const size_t idx =
                  (static_cast<size_t>(y) * static_cast<size_t>(img.width) +
                   static_cast<size_t>(x)) *
                  4u;
              if (idx + 2 >= img.pixels.size()) continue;
              const float r = base_rough * (img.pixels[idx + 1] / 255.0f);
              const float met = base_metal * (img.pixels[idx + 2] / 255.0f);
              if (r <= kRoughCutoff || (met >= kMetalCutoff && r <= 0.60f)) {
                glossy++;
              }
              total++;
            }
          }
          needs_ssr = total > 0 && (glossy * 20 >= total);
          orm_glossy_cache_[cache_key] = needs_ssr;
        }
      }
      base = needs_ssr ? lit_opaque_ssr_[side] : lit_[0][side];
    } else {
      base = lit_[surface][side];
    }
  }

  auto to_wrap = [](int w) {
    if (w == 1) return filament::TextureSampler::WrapMode::CLAMP_TO_EDGE;
    if (w == 2) return filament::TextureSampler::WrapMode::MIRRORED_REPEAT;
    return filament::TextureSampler::WrapMode::REPEAT;
  };
  filament::TextureSampler sampler(
      filament::TextureSampler::MinFilter::LINEAR_MIPMAP_LINEAR,
      filament::TextureSampler::MagFilter::LINEAR, to_wrap(material.wrap_s),
      to_wrap(material.wrap_t), filament::TextureSampler::WrapMode::REPEAT);

  filament::MaterialInstance* instance = base->createInstance();
  SetBaseColor(instance, material);
  instance->setParameter("tiling", ToFilament(material.tiling));
  instance->setParameter("offset", ToFilament(material.offset));
  if (!is_unlit) {
    instance->setParameter("metallic",
                           std::clamp(material.metallic, 0.0f, 1.0f));
    instance->setParameter("roughness",
                           std::clamp(1.0f - material.smoothness,
                                      is_transmissive ? 0.0f : 0.05f, 1.0f));
    if (!is_transmissive)
      instance->setParameter("reflectance",
                             std::clamp(material.reflectance, 0.0f, 1.0f));

    filament::Texture* normal_tex = flat_normal_;
    bool has_normal = false;
    if (material.normal_texture) {
      if (filament::Texture* uploaded =
              UploadTexture(engine, material.normal_texture)) {
        normal_tex = uploaded;
        has_normal = true;
      }
    }
    instance->setParameter("normalMap", normal_tex, sampler);
    instance->setParameter("normalScale",
                           has_normal ? material.normal_scale : 0.0f);

    filament::Texture* orm_tex = white_;
    bool has_orm = false;
    if (material.orm_texture) {
      if (filament::Texture* uploaded =
              UploadTexture(engine, material.orm_texture)) {
        orm_tex = uploaded;
        has_orm = true;
      }
    }
    instance->setParameter("ormMap", orm_tex, sampler);
    instance->setParameter(
        "aoStrength",
        has_orm ? std::clamp(material.ao_strength, 0.0f, 1.0f) : 0.0f);
    ApplyGIParameters(instance);

    if (is_transmissive) {
      const glm::vec3 trans_color =
          glm::clamp(material.transmission_color, 1e-4f, 1.0f);
      const bool tinted = trans_color != glm::vec3(1.0f);
      const filament::math::float3 absorption =
          tinted && thickness > 0.0f ? filament::Color::absorptionAtDistance(
                                           ToFilament(trans_color), thickness)
                                     : filament::math::float3{0.0f, 0.0f, 0.0f};
      instance->setParameter("transmission",
                             std::clamp(material.transmission, 0.0f, 1.0f));
      instance->setParameter("ior", std::max(material.ior, 1.0f));
      instance->setParameter("thickness", thickness);
      instance->setParameter("absorption", absorption);
    }
  }
  if (!material.sdf_text) {
    instance->setParameter(
        "emissive", ToFilament(glm::vec4(
                        material.emission * kLuminancePerIntensity, 1.0f)));
    filament::Texture* emissive_tex = white_;
    if (material.emission_texture) {
      if (filament::Texture* uploaded =
              UploadTexture(engine, material.emission_texture)) {
        emissive_tex = uploaded;
      }
    }
    instance->setParameter("emissiveMap", emissive_tex, sampler);
  }
  filament::Texture* texture = white_;
  filament::TextureSampler base_sampler = sampler;
  if (!material.render_texture.empty()) {
    auto rt_it = render_textures_.find(material.render_texture);
    if (rt_it != render_textures_.end() && rt_it->second) {
      texture = rt_it->second;
    }
    base_sampler = filament::TextureSampler(
        filament::TextureSampler::MagFilter::LINEAR,
        filament::TextureSampler::WrapMode::CLAMP_TO_EDGE);
  } else if (material.texture) {
    if (filament::Texture* uploaded = UploadTexture(engine, material.texture))
      texture = uploaded;
  }
  instance->setParameter("baseColorMap", texture, base_sampler);
  return instance;
}

void FilamentRenderer::BuildProxy(filament::Engine* engine, GameScene& game,
                                  entt::entity entity, const RenderMesh& mesh,
                                  const Transform& transform,
                                  ProxyRecord& record) {
  auto& registry = game.GetRegistry();
  scene_revision_++;
  const bool inactive = registry.all_of<InactiveTag>(entity);
  uint32_t layer = 0;
  if (auto* info = registry.try_get<NodeInfo>(entity))
    layer = static_cast<uint32_t>(info->layer);

  const ModelPose* pose = nullptr;
  if (mesh.pose_entity != entt::null && registry.valid(mesh.pose_entity)) {
    pose = registry.try_get<ModelPose>(mesh.pose_entity);
  }

  record.mesh = &mesh;
  record.structure_revision = mesh.structure_revision;
  for (DrawRecord& draw : record.draws) {
    if (scene_ && draw.in_scene) scene_->remove(draw.renderable);
    engine->destroy(draw.renderable);
    utils::EntityManager::get().destroy(draw.renderable);
    if (draw.owns_material && draw.material) {
      garbage_materials_.emplace_back(frame_, draw.material);
    }
  }
  record.draws.clear();
  for (auto& sm : record.shared_materials) {
    if (sm.instance) garbage_materials_.emplace_back(frame_, sm.instance);
  }
  record.shared_materials.clear();
  for (filament::VertexBuffer* vb : record.owned_vertex_buffers) {
    if (vb) garbage_vertex_buffers_.emplace_back(frame_, vb);
  }
  record.owned_vertex_buffers.clear();
  for (filament::IndexBuffer* ib : record.owned_index_buffers) {
    if (ib) garbage_index_buffers_.emplace_back(frame_, ib);
  }
  record.owned_index_buffers.clear();

  record.visible = mesh.visible && !inactive;
  if (!record.visible) return;

  auto& renderables = engine->getRenderableManager();
  auto& transforms = engine->getTransformManager();
  const glm::mat4 world =
      glm::translate(glm::mat4(1.0f), transform.GetInterpolatedPosition()) *
      transform.GetRotationMatrix() *
      glm::scale(glm::mat4(1.0f), transform.GetInterpolatedScale());

  // Static submesh spatial batching: large architectural OBJ/glTF models often
  // have hundreds or tens of thousands of small static submeshes sharing a
  // handful of materials (e.g., Bistro Exterior: 22,396 submeshes across 132
  // materials). Deduplicate RenderMaterials by value and merge static submeshes
  // that share identical material properties within coarse spatial cells. This
  // cuts draw calls and VMA allocations by 10-100x while keeping per-cell
  // frustum culling intact.
  struct MaterialKey {
    glm::vec4 color;
    uint64_t texture_id;
    uint64_t emission_texture_id;
    uint64_t normal_texture_id;
    uint64_t orm_texture_id;
    std::string render_texture;
    glm::vec2 tiling;
    glm::vec2 offset;
    float metallic;
    float smoothness;
    glm::vec3 emission;
    float normal_scale;
    float ao_strength;
    float reflectance;
    uint8_t flags;
    bool operator==(const MaterialKey& o) const = default;
  };
  struct MaterialKeyHash {
    size_t operator()(const MaterialKey& k) const noexcept {
      auto mix = [](size_t h, size_t v) {
        return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
      };
      auto hf = [](float f) {
        uint32_t u = 0;
        std::memcpy(&u, &f, sizeof(u));
        return static_cast<size_t>(u);
      };
      size_t h = 0;
      h = mix(h, k.texture_id);
      h = mix(h, k.emission_texture_id);
      h = mix(h, k.normal_texture_id);
      h = mix(h, k.orm_texture_id);
      h = mix(h, std::hash<std::string>{}(k.render_texture));
      h = mix(h, hf(k.color.r));
      h = mix(h, hf(k.color.g));
      h = mix(h, hf(k.color.b));
      h = mix(h, hf(k.color.a));
      h = mix(h, hf(k.metallic));
      h = mix(h, hf(k.smoothness));
      h = mix(h, hf(k.reflectance));
      h = mix(h, hf(k.normal_scale));
      h = mix(h, hf(k.ao_strength));
      h = mix(h, hf(k.tiling.x));
      h = mix(h, hf(k.tiling.y));
      h = mix(h, hf(k.offset.x));
      h = mix(h, hf(k.offset.y));
      h = mix(h, hf(k.emission.r));
      h = mix(h, hf(k.emission.g));
      h = mix(h, hf(k.emission.b));
      h = mix(h, k.flags);
      return h;
    }
  };
  auto make_mat_key = [](const RenderMaterial& m) -> MaterialKey {
    uint8_t flags = 0;
    if (m.transparent) flags |= 1u;
    if (m.alpha_masked) flags |= 2u;
    if (m.double_sided) flags |= 4u;
    if (m.unlit) flags |= 8u;
    if (m.sdf_text) flags |= 16u;
    if (m.additive) flags |= 32u;
    return MaterialKey{
        m.color,
        m.texture ? m.texture->id : 0ULL,
        m.emission_texture ? m.emission_texture->id : 0ULL,
        m.normal_texture ? m.normal_texture->id : 0ULL,
        m.orm_texture ? m.orm_texture->id : 0ULL,
        m.render_texture,
        m.tiling,
        m.offset,
        m.metallic,
        m.smoothness,
        m.emission,
        m.normal_scale,
        m.ao_strength,
        m.reflectance,
        flags,
    };
  };

  bool can_batch = !pose && mesh.draws.size() > 1;
  std::vector<int> draw_mat_group(mesh.draws.size(), -1);
  if (can_batch) {
    std::unordered_map<MaterialKey, int, MaterialKeyHash> key_to_group;
    std::vector<uint32_t> group_counts;
    bool has_duplicate_mat = false;
    for (size_t di = 0; di < mesh.draws.size(); di++) {
      const RenderDraw& d = mesh.draws[di];
      if (d.skin >= 0 || !d.visible) {
        can_batch = false;
        break;
      }
      if (!d.geometry || d.geometry->indices.empty()) continue;
      const RenderMaterial& mat = DrawMaterial(mesh, d);
      if (mat.transmission > 0.0f) continue;
      const MaterialKey key = make_mat_key(mat);
      auto [it, inserted] =
          key_to_group.try_emplace(key, static_cast<int>(group_counts.size()));
      if (inserted) group_counts.push_back(0);
      draw_mat_group[di] = it->second;
      if (++group_counts[it->second] >= 2) has_duplicate_mat = true;
    }
    if (!has_duplicate_mat) can_batch = false;
  }

  std::vector<bool> batched_draw(mesh.draws.size(), false);
  if (can_batch) {
    // Compute entity-space bounds for all batchable draws to size spatial
    // cells.
    glm::vec3 total_min(1e30f);
    glm::vec3 total_max(-1e30f);
    struct StaticItem {
      size_t draw_index;
      int mat_group;
      int first_mat_slot;
      glm::mat4 mat;
      glm::vec3 center;
      uint32_t verts;
      uint32_t tris;
    };
    std::vector<StaticItem> items;
    items.reserve(mesh.draws.size());
    for (size_t di = 0; di < mesh.draws.size(); di++) {
      if (draw_mat_group[di] < 0) continue;
      const RenderDraw& draw = mesh.draws[di];
      const int mat_slot = mesh.materials.empty()
                               ? 0
                               : static_cast<int>(std::min<size_t>(
                                     draw.material, mesh.materials.size() - 1));
      const glm::mat4 m = mesh.DrawMatrix(draw, nullptr);
      const glm::vec3 lo = draw.geometry->bounds_min;
      const glm::vec3 hi = draw.geometry->bounds_max;
      glm::vec3 bmin(1e30f), bmax(-1e30f);
      for (int c = 0; c < 8; c++) {
        const glm::vec3 p((c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y,
                          (c & 4) ? hi.z : lo.z);
        const glm::vec3 wp = glm::vec3(m * glm::vec4(p, 1.0f));
        bmin = glm::min(bmin, wp);
        bmax = glm::max(bmax, wp);
      }
      total_min = glm::min(total_min, bmin);
      total_max = glm::max(total_max, bmax);
      items.push_back(
          {di, draw_mat_group[di], mat_slot, m, (bmin + bmax) * 0.5f,
           static_cast<uint32_t>(draw.geometry->vertices.size()),
           static_cast<uint32_t>(draw.geometry->indices.size() / 3)});
      batched_draw[di] = true;
    }

    const glm::vec3 total_ext =
        glm::max(total_max - total_min, glm::vec3(1.0f));
    const float max_ext = std::max({total_ext.x, total_ext.y, total_ext.z});
    const float cell_size = std::max(max_ext / 6.0f, 4.0f);
    constexpr uint32_t kMaxBatchVerts = 200000;
    constexpr uint32_t kStandaloneTris = 65536;

    struct BucketKey {
      int mat_group;
      int cx, cy, cz;
      int extra;  // non-zero for standalone huge meshes or overflow chunks
      bool operator==(const BucketKey& o) const = default;
    };
    struct BucketKeyHash {
      size_t operator()(const BucketKey& k) const noexcept {
        size_t h = static_cast<size_t>(k.mat_group) * 2654435761u;
        h ^= static_cast<size_t>(k.cx + 4096) * 2246822519u;
        h ^= static_cast<size_t>(k.cy + 4096) * 3266489917u;
        h ^= static_cast<size_t>(k.cz + 4096) * 668265263u;
        h ^= static_cast<size_t>(k.extra) * 374761393u;
        return h;
      }
    };

    std::unordered_map<BucketKey, std::vector<StaticItem>, BucketKeyHash>
        buckets;
    std::unordered_map<int, filament::MaterialInstance*> mat_instances;
    int unique_extra = 1;
    for (const StaticItem& item : items) {
      if (item.tris >= kStandaloneTris) {
        buckets[{item.mat_group, 0, 0, 0, unique_extra++}].push_back(item);
        continue;
      }
      const glm::vec3 rel = (item.center - total_min) / cell_size;
      const int cx = static_cast<int>(std::floor(rel.x));
      const int cy = static_cast<int>(std::floor(rel.y));
      const int cz = static_cast<int>(std::floor(rel.z));
      buckets[{item.mat_group, cx, cy, cz, 0}].push_back(item);
    }

    // Create one shared MaterialInstance per unique deduplicated material.
    for (const auto& [key, list] : buckets) {
      if (mat_instances.contains(key.mat_group)) continue;
      const RenderMaterial& material =
          DrawMaterial(mesh, mesh.draws[list.front().draw_index]);
      filament::MaterialInstance* inst =
          CreateMaterialInstance(engine, material, nullptr, nullptr, nullptr);
      mat_instances[key.mat_group] = inst;
      const bool is_lit =
          !material.sdf_text && !material.unlit && !material.additive;
      record.shared_materials.push_back(
          {list.front().first_mat_slot, inst, is_lit,
           material.texture ? material.texture->id : 0});
    }

    // Emit merged renderables (splitting any oversized cell bucket cleanly).
    for (const auto& [key, list] : buckets) {
      filament::MaterialInstance* inst = mat_instances[key.mat_group];
      const RenderMaterial& material =
          DrawMaterial(mesh, mesh.draws[list.front().draw_index]);

      size_t start = 0;
      while (start < list.size()) {
        size_t end = start;
        uint32_t vert_total = 0;
        uint32_t idx_total = 0;
        while (end < list.size()) {
          if (end > start && vert_total + list[end].verts > kMaxBatchVerts) {
            break;
          }
          vert_total += list[end].verts;
          idx_total += list[end].tris * 3;
          end++;
        }

        // Single-draw bucket with identity local matrix can reuse shared cache.
        if (end - start == 1 && list[start].mat == glm::mat4(1.0f)) {
          const RenderDraw& draw = mesh.draws[list[start].draw_index];
          const MeshGeometry& geometry = *draw.geometry;
          filament::VertexBuffer* vb = nullptr;
          filament::IndexBuffer* ib = nullptr;
          filament::Box box;
          if (auto it = meshes_.find(geometry.id); it != meshes_.end()) {
            vb = it->second.vertices;
            ib = it->second.indices;
            box = it->second.bounds;
          } else {
            vb = UploadGeometry(engine, geometry, &box);
            if (vb) {
              it = meshes_.find(geometry.id);
              ib = it->second.indices;
              it->second.source = draw.geometry;
            }
          }
          if (vb && ib) {
            utils::Entity renderable = utils::EntityManager::get().create();
            filament::RenderableManager::Builder build(1);
            build.boundingBox(box)
                .geometry(0,
                          filament::RenderableManager::PrimitiveType::TRIANGLES,
                          vb, ib)
                .material(0, inst)
                .culling(true)
                .castShadows(mesh.cast_shadows && !material.additive &&
                             !material.transparent)
                .screenSpaceContactShadows(!material.additive &&
                                           !material.transparent)
                .layerMask(0xff, 1u << (layer & 7))
                .blendOrder(0, mesh.blend_order)
                .globalBlendOrderEnabled(0, true);
            if (build.build(*engine, renderable) ==
                filament::RenderableManager::Builder::Success) {
              transforms.setTransform(transforms.getInstance(renderable),
                                      ToFilament(world));
              scene_->addEntity(renderable);
              DrawRecord rec;
              rec.renderable = renderable;
              rec.material = inst;
              rec.layer = layer;
              rec.lit =
                  !material.sdf_text && !material.unlit && !material.additive;
              rec.owns_material = false;
              rec.batched = true;
              if (!material.sdf_text && glm::length(material.emission) > 0.0f)
                rec.emission = material.emission * kLuminancePerIntensity;
              rec.draw_index = static_cast<uint32_t>(list[start].draw_index);
              rec.revision = mesh.revision;
              rec.in_scene = true;
              rec.render_texture = material.render_texture;
              record.draws.push_back(rec);
            } else {
              engine->destroy(renderable);
              utils::EntityManager::get().destroy(renderable);
            }
          }
          start = end;
          continue;
        }

        // Merge [start, end) into one compact GPU VertexBuffer + IndexBuffer.
        std::vector<glm::vec3> positions;
        std::vector<filament::math::float3> normals;
        std::vector<filament::math::float4> tangents;
        std::vector<uint8_t> colors;
        std::vector<glm::vec2> uvs;
        std::vector<uint32_t> indices;
        positions.reserve(vert_total);
        normals.reserve(vert_total);
        tangents.reserve(vert_total);
        colors.reserve(size_t(vert_total) * 4);
        uvs.reserve(vert_total);
        indices.reserve(idx_total);

        glm::vec3 bmin(1e30f), bmax(-1e30f);
        for (size_t k = start; k < end; k++) {
          const RenderDraw& draw = mesh.draws[list[k].draw_index];
          const MeshGeometry& g = *draw.geometry;
          const glm::mat4& m = list[k].mat;
          const bool identity = (m == glm::mat4(1.0f));
          const glm::mat3 m3(m);
          const float det = identity ? 1.0f : glm::determinant(m3);
          const bool flip = det < 0.0f;
          const glm::mat3 norm_mat = (!identity && std::abs(det) > 1e-6f)
                                         ? glm::transpose(glm::inverse(m3))
                                         : glm::mat3(1.0f);
          const uint32_t base_v = static_cast<uint32_t>(positions.size());

          for (const ModelVertex& v : g.vertices) {
            const glm::vec3 pos =
                identity ? v.position
                         : glm::vec3(m * glm::vec4(v.position, 1.0f));
            bmin = glm::min(bmin, pos);
            bmax = glm::max(bmax, pos);
            positions.push_back(pos);
            const glm::vec3 n_raw = identity ? v.normal : (norm_mat * v.normal);
            const float n_len = glm::length(n_raw);
            const glm::vec3 n =
                n_len > 1e-6f ? (n_raw / n_len) : glm::vec3(0.0f, 1.0f, 0.0f);
            const glm::vec3 t_raw =
                identity ? glm::vec3(v.tangent) : (m3 * glm::vec3(v.tangent));
            const float t_len = glm::length(t_raw);
            const glm::vec3 t =
                t_len > 1e-6f ? (t_raw / t_len) : glm::vec3(1.0f, 0.0f, 0.0f);
            normals.push_back(ToFilament(n));
            tangents.push_back(
                {t.x, t.y, t.z, flip ? -v.tangent.w : v.tangent.w});
            const glm::vec4 c = glm::clamp(v.color, 0.0f, 1.0f);
            colors.push_back(static_cast<uint8_t>(c.r * 255.0f + 0.5f));
            colors.push_back(static_cast<uint8_t>(c.g * 255.0f + 0.5f));
            colors.push_back(static_cast<uint8_t>(c.b * 255.0f + 0.5f));
            colors.push_back(static_cast<uint8_t>(c.a * 255.0f + 0.5f));
            uvs.push_back(v.uv);
          }
          const uint32_t v_count = static_cast<uint32_t>(g.vertices.size());
          for (size_t i = 0; i + 2 < g.indices.size(); i += 3) {
            const uint32_t i0 = g.indices[i + 0];
            const uint32_t i1 = g.indices[i + 1];
            const uint32_t i2 = g.indices[i + 2];
            if (i0 >= v_count || i1 >= v_count || i2 >= v_count) continue;
            indices.push_back(base_v + i0);
            indices.push_back(base_v + (flip ? i2 : i1));
            indices.push_back(base_v + (flip ? i1 : i2));
          }
        }

        if (!indices.empty()) {
          meshopt_optimizeVertexCache(indices.data(), indices.data(),
                                      indices.size(), positions.size());
          std::vector<filament::math::short4> quats =
              PackTangentsShort4(normals, tangents);
          filament::VertexBuffer* vb = nullptr;
          filament::IndexBuffer* ib = nullptr;
          if (UploadPackedBatch(engine, positions, quats, colors, uvs, indices,
                                &vb, &ib)) {
            record.owned_vertex_buffers.push_back(vb);
            record.owned_index_buffers.push_back(ib);
            const glm::vec3 half = (bmax - bmin) * 0.5f;
            filament::Box box;
            box.center = ToFilament(bmin + half);
            box.halfExtent = ToFilament(half);

            utils::Entity renderable = utils::EntityManager::get().create();
            filament::RenderableManager::Builder build(1);
            build.boundingBox(box)
                .geometry(0,
                          filament::RenderableManager::PrimitiveType::TRIANGLES,
                          vb, ib)
                .material(0, inst)
                .culling(true)
                .castShadows(mesh.cast_shadows && !material.additive &&
                             !material.transparent)
                .screenSpaceContactShadows(!material.additive &&
                                           !material.transparent)
                .layerMask(0xff, 1u << (layer & 7))
                .blendOrder(0, mesh.blend_order)
                .globalBlendOrderEnabled(0, true);
            if (build.build(*engine, renderable) ==
                filament::RenderableManager::Builder::Success) {
              transforms.setTransform(transforms.getInstance(renderable),
                                      ToFilament(world));
              scene_->addEntity(renderable);
              DrawRecord rec;
              rec.renderable = renderable;
              rec.material = inst;
              rec.layer = layer;
              rec.lit =
                  !material.sdf_text && !material.unlit && !material.additive;
              rec.owns_material = false;
              rec.batched = true;
              if (!material.sdf_text && glm::length(material.emission) > 0.0f)
                rec.emission = material.emission * kLuminancePerIntensity;
              rec.draw_index = static_cast<uint32_t>(list[start].draw_index);
              rec.revision = mesh.revision;
              rec.in_scene = true;
              rec.render_texture = material.render_texture;
              record.draws.push_back(rec);
            } else {
              engine->destroy(renderable);
              utils::EntityManager::get().destroy(renderable);
            }
          }
        }
        start = end;
      }
    }
  }

  std::vector<glm::mat4> skin;
  for (size_t draw_index = 0; draw_index < mesh.draws.size(); draw_index++) {
    if (batched_draw[draw_index]) continue;
    const RenderDraw& draw = mesh.draws[draw_index];
    if (!draw.geometry || draw.geometry->indices.empty()) continue;
    const MeshGeometry& geometry = *draw.geometry;

    filament::VertexBuffer* vertices = nullptr;
    filament::IndexBuffer* indices = nullptr;
    filament::Box box;
    if (auto it = meshes_.find(geometry.id); it != meshes_.end()) {
      vertices = it->second.vertices;
      indices = it->second.indices;
      box = it->second.bounds;
    } else {
      vertices = UploadGeometry(engine, geometry, &box);
      if (!vertices) continue;
      it = meshes_.find(geometry.id);
      indices = it->second.indices;
      it->second.source = draw.geometry;
    }

    const RenderMaterial& material = DrawMaterial(mesh, draw);
    glm::mat4 draw_world = world;
    std::vector<filament::math::mat4f> bones;
    const bool skinned = draw.skin >= 0;
    if (skinned) {
      mesh.SkinMatrices(draw, pose, skin);
      bones.reserve(skin.size());
      for (const glm::mat4& bone : skin) bones.push_back(ToFilament(bone));
    } else {
      draw_world = world * mesh.DrawMatrix(draw, pose);
    }

    bool is_transmissive = false;
    filament::MaterialInstance* instance = CreateMaterialInstance(
        engine, material, &box, &draw_world, &is_transmissive);

    utils::Entity renderable = utils::EntityManager::get().create();
    filament::RenderableManager::Builder build(1);
    build.boundingBox(box)
        .geometry(0, filament::RenderableManager::PrimitiveType::TRIANGLES,
                  vertices, indices)
        .material(0, instance)
        .culling(true)
        .castShadows(mesh.cast_shadows && !material.additive &&
                     !material.transparent)
        .screenSpaceContactShadows(!material.additive && !material.transparent)
        .layerMask(0xff, 1u << (layer & 7))
        .blendOrder(0, mesh.blend_order)
        .globalBlendOrderEnabled(0, true);
    if (skinned) build.skinning(bones.size());
    if (build.build(*engine, renderable) !=
        filament::RenderableManager::Builder::Success) {
      engine->destroy(renderable);
      utils::EntityManager::get().destroy(renderable);
      engine->destroy(instance);
      continue;
    }
    transforms.setTransform(transforms.getInstance(renderable),
                            ToFilament(draw_world));
    if (skinned) {
      renderables.setBones(renderables.getInstance(renderable), bones.data(),
                           bones.size());
    }
    if (draw.visible) {
      scene_->addEntity(renderable);
    }

    DrawRecord record_draw;
    record_draw.renderable = renderable;
    record_draw.material = instance;
    record_draw.layer = layer;
    record_draw.skinned = skinned;
    record_draw.transmissive = is_transmissive;
    record_draw.lit =
        !material.sdf_text && !material.unlit && !material.additive;
    record_draw.owns_material = true;
    record_draw.batched = false;
    if (!material.sdf_text && glm::length(material.emission) > 0.0f)
      record_draw.emission =
          material.emission * kLuminancePerIntensity;  // nits, as set above
    record_draw.draw_index = static_cast<uint32_t>(draw_index);
    record_draw.revision = mesh.revision;
    record_draw.in_scene = draw.visible;
    record_draw.render_texture = material.render_texture;
    record_draw.texture_id = material.texture ? material.texture->id : 0;
    record.draws.push_back(record_draw);
  }
}

void FilamentRenderer::SyncScene(GameScene& game) {
  filament::Engine* engine = engine_;
  auto& registry = game.GetRegistry();
  auto& transforms = engine->getTransformManager();
  auto& renderables = engine->getRenderableManager();
  frame_++;
  SweepGarbage(engine, false);

  // Glass refracts the probe's cubemap while a probe is placed and the
  // screen otherwise; when that flips, transmissive draws change material.
  const bool refract_probe =
      game.GetLighting().probes.placed && game.GetLighting().probes.enabled;
  if (refract_probe != probe_refraction_) {
    probe_refraction_ = refract_probe;
    for (auto& [entity, record] : proxies_) {
      for (const DrawRecord& draw : record.draws) {
        if (draw.transmissive) {
          record.mesh = nullptr;  // rebuilt below
          break;
        }
      }
    }
  }

  {
    MERCURY_PROFILE_SCOPE_CAT("sync_proxies", "render");
    // Entities that went away or lost their RenderMesh/Transform.
    std::vector<entt::entity> gone;
    for (auto& [entity, record] : proxies_) {
      if (!registry.valid(entity) ||
          !registry.all_of<RenderMesh, Transform>(entity)) {
        gone.push_back(entity);
      }
    }
    for (entt::entity entity : gone) DestroyProxy(engine, entity);

    std::vector<glm::mat4> skin;
    for (auto [entity, mesh, transform] :
         registry.view<RenderMesh, Transform>().each()) {
      ProxyRecord& record = proxies_[entity];
      const glm::mat4 world =
          glm::translate(glm::mat4(1.0f), transform.GetInterpolatedPosition()) *
          transform.GetRotationMatrix() *
          glm::scale(glm::mat4(1.0f), transform.GetInterpolatedScale());
      const bool inactive = registry.all_of<InactiveTag>(entity);
      const bool visible = mesh.visible && !inactive;
      const bool moved = world != record.world;
      const ModelPose* pose = nullptr;
      if (mesh.pose_entity != entt::null && registry.valid(mesh.pose_entity)) {
        pose = registry.try_get<ModelPose>(mesh.pose_entity);
      }

      if (record.mesh != &mesh ||
          record.structure_revision != mesh.structure_revision ||
          (!record.visible && visible)) {
        // A different RenderMesh (added, edited, replaced), or one that was
        // hidden when it was built: rebuild this entity's draws.
        BuildProxy(engine, game, entity, mesh, transform, record);
        record.world = world;
        continue;
      }

      if (visible != record.visible) {
        scene_revision_++;
        for (DrawRecord& draw : record.draws) {
          const bool draw_visible =
              visible &&
              (draw.batched || draw.draw_index >= mesh.draws.size() ||
               mesh.draws[draw.draw_index].visible);
          if (draw_visible && !draw.in_scene) {
            scene_->addEntity(draw.renderable);
            draw.in_scene = true;
          } else if (!draw_visible && draw.in_scene) {
            scene_->remove(draw.renderable);
            draw.in_scene = false;
          }
        }
        record.visible = visible;
      }

      // A script can recolor a renderer, scroll UVs, toggle submesh draws, or
      // change its draw order without replacing its RenderMesh. Refresh the
      // existing draws instead of rebuilding the renderables, which would also
      // reset bones/transforms.
      if (!record.draws.empty() &&
          record.draws.front().revision != mesh.revision) {
        scene_revision_++;
        for (auto& sm : record.shared_materials) {
          if (sm.instance && !mesh.materials.empty()) {
            const size_t idx =
                std::min<size_t>(static_cast<size_t>(std::max(0, sm.slot)),
                                 mesh.materials.size() - 1);
            const RenderMaterial& mat = mesh.materials[idx];
            SetBaseColor(sm.instance, mat);
            sm.instance->setParameter("tiling", ToFilament(mat.tiling));
            sm.instance->setParameter("offset", ToFilament(mat.offset));
            if (!mat.sdf_text) {
              sm.instance->setParameter(
                  "emissive",
                  ToFilament(
                      glm::vec4(mat.emission * kLuminancePerIntensity, 1.0f)));
            }
            const uint64_t want_tex = mat.texture ? mat.texture->id : 0;
            if (mat.render_texture.empty() && sm.texture_id != want_tex) {
              filament::Texture* tex = white_;
              if (mat.texture) {
                if (filament::Texture* up = UploadTexture(engine, mat.texture))
                  tex = up;
              }
              auto to_w = [](int w) {
                if (w == 1)
                  return filament::TextureSampler::WrapMode::CLAMP_TO_EDGE;
                if (w == 2)
                  return filament::TextureSampler::WrapMode::MIRRORED_REPEAT;
                return filament::TextureSampler::WrapMode::REPEAT;
              };
              filament::TextureSampler s(
                  filament::TextureSampler::MinFilter::LINEAR_MIPMAP_LINEAR,
                  filament::TextureSampler::MagFilter::LINEAR, to_w(mat.wrap_s),
                  to_w(mat.wrap_t), filament::TextureSampler::WrapMode::REPEAT);
              sm.instance->setParameter("baseColorMap", tex, s);
              sm.texture_id = want_tex;
            }
          }
        }
        for (DrawRecord& draw : record.draws) {
          if (draw.owns_material && draw.draw_index < mesh.draws.size()) {
            const RenderMaterial& mat =
                DrawMaterial(mesh, mesh.draws[draw.draw_index]);
            SetBaseColor(draw.material, mat);
            draw.material->setParameter("tiling", ToFilament(mat.tiling));
            draw.material->setParameter("offset", ToFilament(mat.offset));
            if (!mat.sdf_text) {
              draw.material->setParameter(
                  "emissive",
                  ToFilament(
                      glm::vec4(mat.emission * kLuminancePerIntensity, 1.0f)));
            }
            const uint64_t want_tex = mat.texture ? mat.texture->id : 0;
            if (mat.render_texture.empty() && draw.texture_id != want_tex) {
              filament::Texture* tex = white_;
              if (mat.texture) {
                if (filament::Texture* up = UploadTexture(engine, mat.texture))
                  tex = up;
              }
              auto to_w = [](int w) {
                if (w == 1)
                  return filament::TextureSampler::WrapMode::CLAMP_TO_EDGE;
                if (w == 2)
                  return filament::TextureSampler::WrapMode::MIRRORED_REPEAT;
                return filament::TextureSampler::WrapMode::REPEAT;
              };
              filament::TextureSampler s(
                  filament::TextureSampler::MinFilter::LINEAR_MIPMAP_LINEAR,
                  filament::TextureSampler::MagFilter::LINEAR, to_w(mat.wrap_s),
                  to_w(mat.wrap_t), filament::TextureSampler::WrapMode::REPEAT);
              draw.material->setParameter("baseColorMap", tex, s);
              draw.texture_id = want_tex;
            }
          }
          const bool draw_visible =
              visible &&
              (draw.batched || draw.draw_index >= mesh.draws.size() ||
               mesh.draws[draw.draw_index].visible);
          if (draw_visible && !draw.in_scene) {
            scene_->addEntity(draw.renderable);
            draw.in_scene = true;
          } else if (!draw_visible && draw.in_scene) {
            scene_->remove(draw.renderable);
            draw.in_scene = false;
          }
          const auto instance = renderables.getInstance(draw.renderable);
          renderables.setBlendOrderAt(instance, 0, mesh.blend_order);
          renderables.setGlobalBlendOrderEnabledAt(instance, 0, true);
          draw.revision = mesh.revision;
        }
      }

      if (!moved && !pose) continue;
      record.world = world;
      // Only still scenery is worth a new capture: bodies under physics,
      // skinned meshes and posed models move every frame and would never let
      // the probe settle (or recapture continuously).
      if (moved) {
        bool dynamic = pose != nullptr;
        if (const Rigidbody* body = registry.try_get<Rigidbody>(entity)) {
          dynamic = dynamic || body->motion_type != MotionType::kStatic;
        }
        for (const DrawRecord& draw : record.draws)
          dynamic = dynamic || draw.skinned;
        if (!dynamic) scene_revision_++;
      }

      // What moved: rigid draws shift with the entity (their node matrix is
      // folded into the transform). Skinned draws carry their own bones in
      // entity space, so they take the entity's world matrix as their transform
      // (as BuildProxy sets it) and the new bones.
      for (DrawRecord& draw : record.draws) {
        if (draw.batched) {
          transforms.setTransform(transforms.getInstance(draw.renderable),
                                  ToFilament(world));
          continue;
        }
        const RenderDraw& render = mesh.draws[draw.draw_index];
        if (draw.skinned) {
          if (moved) {
            transforms.setTransform(transforms.getInstance(draw.renderable),
                                    ToFilament(world));
          }
          mesh.SkinMatrices(render, pose, skin);
          std::vector<filament::math::mat4f> bones(skin.size());
          for (size_t i = 0; i < skin.size(); i++)
            bones[i] = ToFilament(skin[i]);
          renderables.setBones(renderables.getInstance(draw.renderable),
                               bones.data(), bones.size());
        } else {
          const glm::mat4 draw_world = world * mesh.DrawMatrix(render, pose);
          transforms.setTransform(transforms.getInstance(draw.renderable),
                                  ToFilament(draw_world));
        }
      }
    }
  }

  // Expired uploads (a map change, freed textures) go away once no frame in
  // flight can still be using them.
  if (frame_ % kSweepEvery == 0) {
    std::erase_if(textures_, [&](auto& entry) {
      if (!entry.second.source.expired()) return false;
      garbage_textures_.emplace_back(frame_, entry.second.texture);
      return true;
    });
    std::erase_if(meshes_, [&](auto& entry) {
      if (!entry.second.source.expired()) return false;
      if (entry.second.vertices) {
        garbage_vertex_buffers_.emplace_back(frame_, entry.second.vertices);
      }
      if (entry.second.indices) {
        garbage_index_buffers_.emplace_back(frame_, entry.second.indices);
      }
      return true;
    });
  }

  {
    MERCURY_PROFILE_SCOPE_CAT("sync_lights", "render");
    SyncLights(engine, game);
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("sync_gi", "render");
    SyncGI(engine, game);
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("sync_probe", "render");
    SyncProbe(engine, game);
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("sync_reflection_probes", "render");
    SyncReflectionProbes(engine, game);
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("sync_flames", "render");
    SyncFlames(engine, game);
  }
  if (debug_view_dirty_) {
    RefreshAllGIMaterials();
    debug_view_dirty_ = false;
  }
}

void FilamentRenderer::SyncLights(filament::Engine* engine, GameScene& game) {
  const SceneLighting& lighting = game.GetLighting();

  const glm::vec3 direction =
      glm::length(lighting.direction) < 1e-4f
          ? glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f))
          : glm::normalize(lighting.direction);
  const glm::vec3 color = glm::max(lighting.color, glm::vec3(0.0f));
  const float raw_shadow_distance = std::max(lighting.shadow_distance, 1.0f);
  float shadow_distance = raw_shadow_distance;
  if (gi_active_) {
    const glm::vec3 gi_extent =
        glm::vec3(1.0f) / glm::max(gi_bounds_inv_size_, glm::vec3(1e-4f));
    const float scene_diag = glm::length(gi_extent);
    if (scene_diag > 1.0f) {
      shadow_distance = std::max(raw_shadow_distance,
                                 std::min(scene_diag * 1.15f, 160.0f));
    }
  }
  const RenderSettings render_settings =
      ApplyPerfDisableFlags(game.GetRenderSettings(), perf_disable_flags_);
  const bool soft_shadows = !editor_fast_mode_ && render_settings.soft_shadows;
#if defined(__EMSCRIPTEN__)
  const bool contact_shadows = false;
#else
  const bool contact_shadows =
      !editor_fast_mode_ && render_settings.contact_shadows;
#endif
  const float sun_angular_radius =
      std::clamp(lighting.sun_angular_radius, 0.1f, 10.0f);
  const bool sun_changed = direction != sun_direction_ || color != sun_color_ ||
                           lighting.cast_shadows != sun_shadows_ ||
                           soft_shadows != sun_soft_shadows_ ||
                           contact_shadows != sun_contact_shadows_ ||
                           shadow_distance != shadow_distance_ ||
                           lighting.shadow_bias != shadow_bias_ ||
                           lighting.shadow_normal_bias != shadow_normal_bias_ ||
                           sun_angular_radius != sun_angular_radius_ ||
                           !sun_.getId();
  if (sun_changed) {
    scene_revision_++;
    if (sun_.getId()) {
      scene_->remove(sun_);
      engine->destroy(sun_);
      utils::EntityManager::get().destroy(sun_);
      sun_ = {};
    }
    const float intensity = std::max({color.r, color.g, color.b, 1e-6f});
    filament::LightManager::ShadowOptions shadow;
    shadow.mapSize = editor_fast_mode_ ? 1024 : 2048;
    shadow.shadowCascades = editor_fast_mode_ ? 1 : 4;
    if (shadow.shadowCascades > 1) {
      filament::LightManager::ShadowCascades::computePracticalSplits(
          shadow.cascadeSplitPositions, shadow.shadowCascades, 0.5f,
          shadow_distance, 0.62f);
    }
    shadow.shadowFar = shadow_distance;
    shadow.shadowNearHint = 1.0f;
    shadow.shadowFarHint = shadow_distance;
    shadow.constantBias = std::clamp(lighting.shadow_bias, 0.0f, 0.05f);
    shadow.normalBias =
        std::clamp(lighting.shadow_normal_bias * 25.0f, 0.25f, 2.5f);
    shadow.shadowBulbRadius = std::tan(glm::radians(sun_angular_radius));
    // LiSPSM improves shadow-map resolution but distorts the PCSS blur
    // kernel, so only use it with the crisp PCF path.
    shadow.lispsm = !soft_shadows;
    shadow.screenSpaceContactShadows = contact_shadows;
    shadow.stepCount = 8;
    shadow.maxShadowDistance = 0.35f;
    sun_ = utils::EntityManager::get().create();
    filament::LightManager::Builder(filament::LightManager::Type::SUN)
        .color(ToFilament(color / intensity))
        .intensity(intensity * kSunLuxPerIntensity)
        .direction(ToFilament(direction))
        .sunAngularRadius(sun_angular_radius)
        .sunHaloSize(10.0f)
        .sunHaloFalloff(80.0f)
        .castShadows(lighting.cast_shadows)
        .shadowOptions(shadow)
        .build(*engine, sun_);
    scene_->addEntity(sun_);
    sun_direction_ = direction;
    sun_color_ = color;
    sun_shadows_ = lighting.cast_shadows;
    sun_soft_shadows_ = soft_shadows;
    sun_contact_shadows_ = contact_shadows;
    shadow_distance_ = shadow_distance;
    shadow_bias_ = lighting.shadow_bias;
    shadow_normal_bias_ = lighting.shadow_normal_bias;
    sun_angular_radius_ = sun_angular_radius;
  }

  // Compute Filament's remaining shadow layer budget (64 total layers minus 4
  // directional cascades and active shadowed area light spots) and prioritize
  // the closest shadow-requesting point lights to the active camera.
  const size_t area_count_budget = std::min<size_t>(lighting.area_lights.size(), 4);
  int area_shadow_layers = 0;
  if (!editor_fast_mode_) {
    for (size_t i = 0; i < area_count_budget; i++) {
      if (lighting.area_lights[i].shadows != 0) {
        area_shadow_layers += lighting.area_lights[i].two_sided ? 2 : 1;
      }
    }
  }
  const int remaining_layers = std::max(0, 64 - 4 - area_shadow_layers);
  const int max_shadowed_points =
      editor_fast_mode_
          ? 0
          : std::clamp(render_settings.max_shadowed_point_lights, 0,
                       remaining_layers / 6);

  std::vector<bool> want_point_shadow(lighting.point_lights.size(), false);
  std::vector<bool> point_shadow_soft(lighting.point_lights.size(), true);
  std::vector<uint32_t> point_shadow_size(lighting.point_lights.size(), 256u);
  uint32_t shadowed_point_count = 0;
  if (max_shadowed_points > 0 && !lighting.point_lights.empty()) {
    struct CandidatePoint {
      size_t index;
      float score;
      bool soft;
      bool behind_camera;
    };
    std::vector<CandidatePoint> all_candidates;
    all_candidates.reserve(lighting.point_lights.size());
    for (size_t i = 0; i < lighting.point_lights.size(); i++) {
      const PointLightData& pl = lighting.point_lights[i];
      const float lum = std::max({pl.color.r, pl.color.g, pl.color.b});
      const bool auto_promote = render_settings.auto_point_light_shadows &&
                                pl.shadows == 0 && lum >= 1.0f &&
                                pl.range >= 4.0f;
      if (pl.shadows == 0 && !auto_promote) continue;
      const glm::vec3 d = pl.position - camera_position_;
      const float dist = glm::length(d);
      const float forward_proj = glm::dot(d, camera_forward_);
      const float eff_range = std::max(pl.range, 1.0f);
      const bool behind = (forward_proj + eff_range < -0.5f);
      float score = dist;
      if (forward_proj < 0.0f) score += 8.0f;
      if (i < point_shadow_flags_.size() && point_shadow_flags_[i]) {
        score = std::max(0.0f, score - 0.75f);
      }
      const bool soft = auto_promote ||
                        pl.shadows == static_cast<int>(LightShadows::kSoft);
      all_candidates.push_back({i, score, soft, behind});
    }

    // When all shadow-eligible point lights fit within the budget, shadow every
    // one unconditionally so distant lights behind walls never bleed and
    // walking never pops shadows on/off. Give the 2 closest visible hero lights
    // crisp 512px faces and the remaining lights 256px faces (packs 8–10 lights
    // into just 1–2 shadow atlas layers under engine.shadows.use_shadow_atlas).
    if (static_cast<int>(all_candidates.size()) <= max_shadowed_points) {
      std::sort(all_candidates.begin(), all_candidates.end(),
                [](const CandidatePoint& a, const CandidatePoint& b) {
                  return a.score < b.score;
                });
      for (size_t r = 0; r < all_candidates.size(); r++) {
        const size_t idx = all_candidates[r].index;
        want_point_shadow[idx] = true;
        point_shadow_soft[idx] = all_candidates[r].soft;
        point_shadow_size[idx] = (r < 2) ? 512u : 256u;
        shadowed_point_count++;
      }
    } else {
      std::vector<CandidatePoint> visible;
      visible.reserve(all_candidates.size());
      for (const CandidatePoint& c : all_candidates) {
        if (!c.behind_camera) visible.push_back(c);
      }
      std::sort(visible.begin(), visible.end(),
                [](const CandidatePoint& a, const CandidatePoint& b) {
                  return a.score < b.score;
                });
      const size_t take = std::min<size_t>(
          visible.size(), static_cast<size_t>(max_shadowed_points));
      for (size_t r = 0; r < take; r++) {
        const size_t idx = visible[r].index;
        want_point_shadow[idx] = true;
        point_shadow_soft[idx] = visible[r].soft;
        point_shadow_size[idx] = (r < 2) ? 512u : 256u;
        shadowed_point_count++;
      }
    }
  }
  active_shadowed_point_lights_ = shadowed_point_count;
  const uint32_t dir_layers =
      lighting.cast_shadows ? (editor_fast_mode_ ? 1u : 4u) : 0u;
  const bool using_atlas = !(perf_disable_flags_ & kPerfDisableShadowAtlas);
  const uint32_t pt_layers =
      shadowed_point_count == 0
          ? 0u
          : (using_atlas ? (shadowed_point_count <= 4u ? 1u : 2u)
                         : shadowed_point_count * 6u);
  active_shadow_layers_ =
      dir_layers + pt_layers + static_cast<uint32_t>(area_shadow_layers);

  bool points_geometry_changed = lighting.point_lights.size() != points_.size();
  for (size_t i = 0; !points_geometry_changed && i < point_values_.size(); i++) {
    const PointLightData& a = lighting.point_lights[i];
    const PointLightData& b = point_values_[i];
    if (a.position != b.position || a.color != b.color || a.range != b.range ||
        a.radius != b.radius || a.shadows != b.shadows ||
        a.shadow_bias != b.shadow_bias) {
      points_geometry_changed = true;
    }
  }
  const bool point_shadows_changed =
      want_point_shadow != point_shadow_flags_ ||
      point_shadow_size != point_shadow_sizes_ ||
      max_shadowed_points != max_shadowed_point_lights_;
  if (points_geometry_changed) {
    scene_revision_++;
    for (utils::Entity point : points_) {
      scene_->remove(point);
      engine->destroy(point);
      utils::EntityManager::get().destroy(point);
    }
    points_.clear();
    for (size_t i = 0; i < lighting.point_lights.size(); i++) {
      const PointLightData& light = lighting.point_lights[i];
      const float intensity =
          std::max({light.color.r, light.color.g, light.color.b, 1e-6f});
      utils::Entity entity = utils::EntityManager::get().create();
      const float shadow_radius =
          (light.shadows == 0 && want_point_shadow[i])
              ? std::max(light.radius, 0.14f)
              : light.radius;
      filament::LightManager::Builder(filament::LightManager::Type::POINT)
          .position(ToFilament(light.position))
          .color(ToFilament(light.color / intensity))
          .intensity(intensity * kPointLumensPerIntensity)
          .falloff(std::max(light.range, 0.1f))
          .castShadows(want_point_shadow[i])
          .shadowOptions(MakeShadowOptions(
              light.shadow_bias, shadow_radius, point_shadow_soft[i],
              point_shadow_size[i]))
          .build(*engine, entity);
      scene_->addEntity(entity);
      points_.push_back(entity);
    }
    point_values_ = lighting.point_lights;
    point_shadow_flags_ = want_point_shadow;
    point_shadow_sizes_ = point_shadow_size;
    max_shadowed_point_lights_ = max_shadowed_points;
  } else if (point_shadows_changed) {
    // Update shadow caster state & resolution in place without destroying
    // entities or bumping scene_revision_ (which would otherwise trigger a
    // full reflection-probe recapture stall while walking).
    auto& lm = engine->getLightManager();
    for (size_t i = 0; i < points_.size() && i < lighting.point_lights.size();
         i++) {
      const auto inst = lm.getInstance(points_[i]);
      if (!inst) continue;
      const PointLightData& light = lighting.point_lights[i];
      const float shadow_radius =
          (light.shadows == 0 && want_point_shadow[i])
              ? std::max(light.radius, 0.14f)
              : light.radius;
      lm.setShadowCaster(inst, want_point_shadow[i]);
      if (want_point_shadow[i]) {
        lm.setShadowOptions(
            inst, MakeShadowOptions(light.shadow_bias, shadow_radius,
                                    point_shadow_soft[i],
                                    point_shadow_size[i]));
      }
    }
    point_shadow_flags_ = want_point_shadow;
    point_shadow_sizes_ = point_shadow_size;
    max_shadowed_point_lights_ = max_shadowed_points;
  }

  // Smooth in-place firelight flicker (no light rebuilds or probe invalidation).
  if (!points_.empty()) {
    auto& lm = engine->getLightManager();
    const float t = static_cast<float>(Time::GetTime());
    for (size_t i = 0; i < points_.size() && i < lighting.point_lights.size();
         i++) {
      const PointLightData& light = lighting.point_lights[i];
      if (light.flicker_intensity <= 1e-4f) continue;
      const auto inst = lm.getInstance(points_[i]);
      if (!inst) continue;
      const float base_int =
          std::max({light.color.r, light.color.g, light.color.b, 1e-6f});
      const float phase = t * light.flicker_speed + light.flicker_seed;
      const float wave = 0.55f * std::sin(phase * 1.37f) +
                         0.30f * std::sin(phase * 2.93f + 1.1f) +
                         0.15f * std::sin(phase * 5.71f + 2.4f);
      const float mul =
          std::max(0.25f, 1.0f + wave * light.flicker_intensity);
      lm.setIntensity(inst, base_int * mul * kPointLumensPerIntensity);
      const glm::vec3 jitter(
          std::sin(phase * 2.1f) * 0.015f * light.flicker_intensity,
          std::sin(phase * 3.3f + 0.7f) * 0.02f * light.flicker_intensity,
          std::cos(phase * 1.9f + 1.3f) * 0.015f * light.flicker_intensity);
      lm.setPosition(inst, ToFilament(light.position + jitter));
    }
  }

  const size_t area_count = std::min<size_t>(lighting.area_lights.size(), 4);
  bool areas_changed = area_count != area_values_.size();
  for (size_t i = 0; !areas_changed && i < area_values_.size(); i++) {
    const AreaLightData& a = lighting.area_lights[i];
    const AreaLightData& b = area_values_[i];
    if (a.position != b.position || a.right != b.right || a.up != b.up ||
        a.color != b.color || a.range != b.range ||
        a.two_sided != b.two_sided || a.shadows != b.shadows ||
        a.shadow_bias != b.shadow_bias) {
      areas_changed = true;
    }
  }
  if (areas_changed) {
    scene_revision_++;
    for (utils::Entity area : areas_) {
      scene_->remove(area);
      engine->destroy(area);
      utils::EntityManager::get().destroy(area);
    }
    areas_.clear();
    area_values_.assign(lighting.area_lights.begin(),
                        lighting.area_lights.begin() + area_count);
    for (const AreaLightData& light : area_values_) {
      const glm::vec3 cross = glm::cross(light.right, light.up);
      const glm::vec3 dir = glm::length(cross) < 1e-4f
                                ? glm::vec3(0.0f, -1.0f, 0.0f)
                                : glm::normalize(cross);
      const float intensity =
          std::max({light.color.r, light.color.g, light.color.b, 1e-6f});
      const float area =
          4.0f * glm::length(light.right) * glm::length(light.up);
      // The authored intensity is radiance R. At the sun anchor its luminance
      // is R * kSunLuxPerIntensity / pi nits, so a Lambertian rectangle of
      // area A emits pi * luminance * A = R * kSunLuxPerIntensity * A lumens.
      const float lumens = intensity * kSunLuxPerIntensity * area;
      // Filament has no rectangular area light, so the panel is approximated
      // by a spot whose cone covers its emission hemisphere (one-sided
      // Lambertian). The penumbra is driven by the panel's half-diagonal,
      // which bounds its extent from the centre in every direction.
      const float bulb = std::max(glm::length(light.right + light.up), 0.01f);
      auto add_spot = [&](const glm::vec3& spot_dir, bool shadows) {
        utils::Entity entity = utils::EntityManager::get().create();
        filament::LightManager::Builder(filament::LightManager::Type::SPOT)
            .position(ToFilament(light.position))
            .direction(ToFilament(spot_dir))
            .color(ToFilament(light.color / intensity))
            .intensity(lumens)
            .falloff(std::max(light.range, 0.1f))
            // A one-sided Lambertian panel emits into the hemisphere around
            // its normal. Filament spot cones must fall short of pi/2, so use
            // 85 degrees with a near-zero inner cone: a wide, one-sided
            // emitter rather than the old fixed 35/75-degree flashlight cone
            // that concentrated the flux into a circular hotspot.
            .spotLightCone(0.0f, glm::radians(85.0f))
            .castShadows(shadows)
            .shadowOptions(MakeShadowOptions(
                light.shadow_bias, bulb,
                light.shadows == static_cast<int>(LightShadows::kSoft)))
            .build(*engine, entity);
        scene_->addEntity(entity);
        areas_.push_back(entity);
      };
      add_spot(dir, !editor_fast_mode_ && light.shadows != 0);
      if (light.two_sided) {
        add_spot(-dir, !editor_fast_mode_ && light.shadows != 0);
      }
    }
  }

  const std::string& skybox_path = game.GetSkyboxPath();
  bool wants_procedural_sky = false;
  if (skybox_path.empty() && render_settings.procedural_sky &&
      !(lighting.probes.placed && lighting.probes.enabled)) {
    auto& reg = game.GetRegistry();
    for (auto [cam_entity, cam] : reg.view<CameraComponent>().each()) {
      if (cam.enabled && cam.clear == CameraClear::kSkybox) {
        wants_procedural_sky = true;
        break;
      }
    }
  }

  const filament::IndirectLight* prev_ambient = ambient_;
  if (!skybox_path.empty()) {
    if (!skybox_synced_ || skybox_path != skybox_path_ ||
        procedural_sky_active_) {
      procedural_sky_active_ = false;
      SyncSkybox(engine, skybox_path, lighting.environment_intensity);
    } else if (has_panorama_ibl_ && ambient_ &&
               lighting.environment_intensity != env_intensity_) {
      ambient_->setIntensity(lighting.environment_intensity);
      env_intensity_ = lighting.environment_intensity;
      scene_revision_++;
    }
  } else if (wants_procedural_sky) {
    const float proc_intensity = lighting.environment_intensity > 0.0f
                                     ? lighting.environment_intensity
                                     : 30000.0f;
    if (!procedural_sky_active_ || direction != procedural_sky_sun_dir_ ||
        color != procedural_sky_sun_color_) {
      SyncProceduralSky(engine, direction, color, proc_intensity);
    } else if (ambient_ && proc_intensity != env_intensity_) {
      ambient_->setIntensity(proc_intensity);
      env_intensity_ = proc_intensity;
      scene_revision_++;
    }
  } else if (!skybox_synced_ || !skybox_path_.empty() ||
             procedural_sky_active_) {
    procedural_sky_active_ = false;
    SyncSkybox(engine, "", lighting.environment_intensity);
  }

  // Ambient hemisphere light as band-1 spherical harmonics when no skybox
  // panorama, procedural sky, or reflection probe is active.
  if (!has_panorama_ibl_ && (lighting.ambient != ambient_sky_ ||
                             lighting.ambient_ground != ambient_ground_)) {
    if (ambient_) {
      scene_->setIndirectLight(nullptr);
      garbage_indirect_lights_.emplace_back(frame_, ambient_);
      ambient_ = nullptr;
    }
    // Light and ambient colors are linear (map-format contract; the old Vulkan
    // renderer uploaded them unchanged).
    const glm::vec3 sky = lighting.ambient;
    const glm::vec3 ground = lighting.ambient_ground;
    const filament::math::float3 sh[4] = {
        ToFilament((sky + ground) * 0.5f),
        ToFilament((sky - ground) * 0.5f),
        {0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f},
    };
    ambient_ = filament::IndirectLight::Builder()
                   .irradiance(2, sh)
                   .intensity(kSunLuxPerIntensity / glm::pi<float>())
                   .build(*engine);
    scene_->setIndirectLight(ambient_);
    scene_revision_++;
    ambient_sky_ = lighting.ambient;
    ambient_ground_ = lighting.ambient_ground;
  }

  if (ambient_ &&
      (ambient_ != prev_ambient ||
       render_settings.skybox_rotation != skybox_rotation_ || sun_changed)) {
    skybox_rotation_ = render_settings.skybox_rotation;
    if (std::abs(skybox_rotation_) > 1e-4f) {
      ambient_->setRotation(filament::math::mat3f::rotation(
          glm::radians(skybox_rotation_),
          filament::math::float3{0.0f, 1.0f, 0.0f}));
    } else {
      ambient_->setRotation(filament::math::mat3f{});
    }
  }

  // Diagnostic view mode lighting isolation (restored automatically in kLit).
  const bool suppress_ibl =
      debug_view_mode_ == DebugViewMode::kShadowsOnly ||
      debug_view_mode_ == DebugViewMode::kDirectOnly ||
      debug_view_mode_ == DebugViewMode::kIndirectGi ||
      debug_view_mode_ == DebugViewMode::kSkyVisibility ||
      debug_view_mode_ == DebugViewMode::kNormals ||
      debug_view_mode_ == DebugViewMode::kAlbedo ||
      debug_view_mode_ == DebugViewMode::kRoughnessMetallic;
  const bool ao_white_ibl = debug_view_mode_ == DebugViewMode::kAmbientOcclusion;
  const bool suppress_direct =
      ao_white_ibl || debug_view_mode_ == DebugViewMode::kReflections ||
      debug_view_mode_ == DebugViewMode::kIndirectGi ||
      debug_view_mode_ == DebugViewMode::kSkyVisibility ||
      debug_view_mode_ == DebugViewMode::kNormals ||
      debug_view_mode_ == DebugViewMode::kAlbedo ||
      debug_view_mode_ == DebugViewMode::kRoughnessMetallic;

  if (ao_white_ibl) {
    if (!debug_ao_ibl_) {
      const filament::math::float3 white_sh[4] = {
          {1.0f, 1.0f, 1.0f},
          {0.0f, 0.0f, 0.0f},
          {0.0f, 0.0f, 0.0f},
          {0.0f, 0.0f, 0.0f},
      };
      debug_ao_ibl_ = filament::IndirectLight::Builder()
                          .irradiance(2, white_sh)
                          .intensity(9500.0f)
                          .build(*engine);
    }
    scene_->setIndirectLight(debug_ao_ibl_);
  } else if (suppress_ibl) {
    scene_->setIndirectLight(nullptr);
  } else {
    scene_->setIndirectLight(probe_light_ ? probe_light_ : ambient_);
  }

  if (suppress_direct != debug_direct_suppressed_ || suppress_direct) {
    auto& lm = engine->getLightManager();
    if (sun_.getId()) {
      auto inst = lm.getInstance(sun_);
      if (inst) {
        const float intensity = std::max({color.r, color.g, color.b, 1e-6f});
        lm.setIntensity(
            inst, suppress_direct ? 0.0f : intensity * kSunLuxPerIntensity);
      }
    }
    for (size_t i = 0; i < points_.size(); i++) {
      auto inst = lm.getInstance(points_[i]);
      if (!inst || i >= point_values_.size()) continue;
      const glm::vec3 pc = glm::max(point_values_[i].color, glm::vec3(0.0f));
      const float pi = std::max({pc.r, pc.g, pc.b, 1e-6f});
      lm.setIntensity(inst,
                      suppress_direct ? 0.0f : pi * kPointLumensPerIntensity);
    }
    if (suppress_direct) {
      for (const utils::Entity e : areas_) {
        if (!e.getId()) continue;
        auto inst = lm.getInstance(e);
        if (inst) lm.setIntensity(inst, 0.0f);
      }
    } else if (debug_direct_suppressed_) {
      // Force area lights to restore their authored intensities next sync.
      area_values_.clear();
    }
    debug_direct_suppressed_ = suppress_direct;
  }
}

void FilamentRenderer::SyncSkybox(filament::Engine* engine,
                                  const std::string& path, float intensity) {
  skybox_path_ = path;
  skybox_synced_ = true;
  env_intensity_ = intensity;
  scene_revision_++;  // the probe's sky and first-bounce light change

  // Retire the current panorama resources (destroyed after 3 frames).
  if (scene_) scene_->setSkybox(fallback_sky_);
  if (panorama_sky_) {
    garbage_skyboxes_.emplace_back(frame_, panorama_sky_);
    panorama_sky_ = nullptr;
  }
  if (ambient_) {
    if (scene_ && scene_->getIndirectLight() == ambient_) {
      scene_->setIndirectLight(nullptr);
    }
    garbage_indirect_lights_.emplace_back(frame_, ambient_);
    ambient_ = nullptr;
  }
  if (sky_cube_) {
    garbage_textures_.emplace_back(frame_, sky_cube_);
    sky_cube_ = nullptr;
  }
  if (ibl_reflections_) {
    garbage_textures_.emplace_back(frame_, ibl_reflections_);
    ibl_reflections_ = nullptr;
  }
  if (ibl_irradiance_) {
    garbage_textures_.emplace_back(frame_, ibl_irradiance_);
    ibl_irradiance_ = nullptr;
  }
  has_panorama_ibl_ = false;
  ambient_sky_ = glm::vec3(-1.0f);
  ambient_ground_ = glm::vec3(-1.0f);

  if (path.empty()) return;

  const bool is_hdr = path.size() >= 4 && [&] {
    std::string ext = path.substr(path.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".hdr";
  }();

  uint32_t image_width = 0;
  uint32_t image_height = 0;
  filament::Texture* equirect = nullptr;

  if (is_hdr) {
    // Radiance HDR panoramas carry values above 1, which is what the IBL
    // prefilter wants: the studio lights keep their intensity and show up in
    // reflections. Upload them as floats instead of 8-bit sRGB.
    auto bytes = os::ReadBytes(path);
    if (!bytes || bytes->empty() || bytes->size() > INT32_MAX) {
      PDebug::warn("Filament: could not read skybox panorama {}", path);
      return;
    }
    int width = 0, height = 0, channels = 0;
    float* pixels =
        stbi_loadf_from_memory(bytes->data(), static_cast<int>(bytes->size()),
                               &width, &height, &channels, 3);
    if (!pixels || width <= 0 || height <= 0) {
      if (pixels) stbi_image_free(pixels);
      PDebug::warn("Filament: could not decode skybox panorama {}", path);
      return;
    }
    image_width = static_cast<uint32_t>(width);
    image_height = static_cast<uint32_t>(height);
    const uint8_t levels = std::max<uint8_t>(
        1, static_cast<uint8_t>(std::ilogbf(static_cast<float>(width)) + 1));
    // Upload pre-converted RGBA16F half-floats so host and device formats match
    // exactly (avoiding Filament Vulkan's linear-tiling blit staging path).
    equirect = filament::Texture::Builder()
                   .width(image_width)
                   .height(image_height)
                   .levels(levels)
                   .usage(filament::Texture::Usage::SAMPLEABLE |
                          filament::Texture::Usage::UPLOADABLE |
                          filament::Texture::Usage::GEN_MIPMAPPABLE)
                   .format(filament::Texture::InternalFormat::RGBA16F)
                   .sampler(filament::Texture::Sampler::SAMPLER_2D)
                   .build(*engine);
    if (!equirect) {
      stbi_image_free(pixels);
      return;
    }
    const size_t pixel_count = size_t{image_width} * image_height;
    auto* half_pixels = new filament::math::half[pixel_count * 4];
    for (size_t i = 0; i < pixel_count; i++) {
      half_pixels[i * 4 + 0] = ToHalfClamped(pixels[i * 3 + 0]);
      half_pixels[i * 4 + 1] = ToHalfClamped(pixels[i * 3 + 1]);
      half_pixels[i * 4 + 2] = ToHalfClamped(pixels[i * 3 + 2]);
      half_pixels[i * 4 + 3] = filament::math::half(1.0f);
    }
    stbi_image_free(pixels);
    const size_t bytes_half = pixel_count * 4 * sizeof(filament::math::half);
    equirect->setImage(
        *engine, 0,
        filament::Texture::PixelBufferDescriptor(
            half_pixels, bytes_half, filament::backend::PixelDataFormat::RGBA,
            filament::backend::PixelDataType::HALF, 1, 0, 0, 0,
            [](void* buffer, size_t, void*) {
              delete[] static_cast<filament::math::half*>(buffer);
            }));
  } else {
    std::shared_ptr<ImageData> image = ImageData::Load(path);
    if (!image || image->pixels.empty() || image->width <= 0 ||
        image->height <= 0) {
      PDebug::warn("Filament: could not load skybox panorama {}", path);
      return;
    }
    if (image->width != 2 * image->height) {
      PDebug::warn(
          "Filament: skybox panorama {} ({}x{}) is not 2:1 equirectangular",
          path, image->width, image->height);
      return;
    }
    image_width = static_cast<uint32_t>(image->width);
    image_height = static_cast<uint32_t>(image->height);
    const uint8_t levels = std::max<uint8_t>(
        1, static_cast<uint8_t>(std::ilogbf(static_cast<float>(image->width)) +
                                1));
    equirect = filament::Texture::Builder()
                   .width(image_width)
                   .height(image_height)
                   .levels(levels)
                   .usage(filament::Texture::Usage::SAMPLEABLE |
                          filament::Texture::Usage::UPLOADABLE |
                          filament::Texture::Usage::GEN_MIPMAPPABLE)
                   .format(filament::Texture::InternalFormat::SRGB8_A8)
                   .sampler(filament::Texture::Sampler::SAMPLER_2D)
                   .build(*engine);
    if (!equirect) return;
    const size_t bytes = image->pixels.size();
    equirect->setImage(
        *engine, 0,
        filament::Texture::PixelBufferDescriptor(
            CopyToHeap(image->pixels.data(), bytes), bytes,
            filament::backend::PixelDataFormat::RGBA,
            filament::backend::PixelDataType::UBYTE, 1, 0, 0, 0, DeleteUpload));
  }

  if (image_width != 2 * image_height) {
    PDebug::warn(
        "Filament: skybox panorama {} ({}x{}) is not 2:1 equirectangular", path,
        image_width, image_height);
    garbage_textures_.emplace_back(frame_, equirect);
    return;
  }

  Prefilter& filters = EnsurePrefilter(engine);
  sky_cube_ = filters.to_cube(equirect);
  garbage_textures_.emplace_back(frame_, equirect);
  if (!sky_cube_) return;

  ibl_reflections_ = filters.specular(sky_cube_);
  IBLPrefilterContext::IrradianceFilter::Options irr_options;
  irr_options.generateMipmap = false;
  ibl_irradiance_ = filters.irradiance(irr_options, sky_cube_);

  panorama_sky_ = filament::Skybox::Builder()
                      .environment(sky_cube_)
                      .intensity(intensity)
                      .build(*engine);
  ambient_ = filament::IndirectLight::Builder()
                 .reflections(ibl_reflections_)
                 .irradiance(ibl_irradiance_)
                 .intensity(intensity)
                 .build(*engine);
  if (scene_) {
    scene_->setSkybox(panorama_sky_);
    scene_->setIndirectLight(ambient_);
  }
  has_panorama_ibl_ = true;
}

void FilamentRenderer::SyncProceduralSky(filament::Engine* engine,
                                         const glm::vec3& sun_dir,
                                         const glm::vec3& sun_color,
                                         float intensity) {
  // Retire previous skybox/IBL resources before uploading the procedural dome.
  SyncSkybox(engine, "", intensity);
  Prefilter& filters = EnsurePrefilter(engine);
  auto upload_equirect_to_cube =
      [&](const ProceduralSkyImage& img) -> filament::Texture* {
    if (img.rgb.empty() || img.width == 0 || img.height == 0) return nullptr;
    const uint8_t levels = std::max<uint8_t>(
        1,
        static_cast<uint8_t>(std::ilogbf(static_cast<float>(img.width)) + 1));
    filament::Texture* equirect =
        filament::Texture::Builder()
            .width(img.width)
            .height(img.height)
            .levels(levels)
            .usage(filament::Texture::Usage::SAMPLEABLE |
                   filament::Texture::Usage::UPLOADABLE |
                   filament::Texture::Usage::GEN_MIPMAPPABLE)
            .format(filament::Texture::InternalFormat::RGBA16F)
            .sampler(filament::Texture::Sampler::SAMPLER_2D)
            .build(*engine);
    if (!equirect) return nullptr;
    const size_t pixel_count = size_t{img.width} * img.height;
    auto* half_pixels = new filament::math::half[pixel_count * 4];
    for (size_t i = 0; i < pixel_count; i++) {
      half_pixels[i * 4 + 0] = ToHalfClamped(img.rgb[i * 3 + 0]);
      half_pixels[i * 4 + 1] = ToHalfClamped(img.rgb[i * 3 + 1]);
      half_pixels[i * 4 + 2] = ToHalfClamped(img.rgb[i * 3 + 2]);
      half_pixels[i * 4 + 3] = filament::math::half(1.0f);
    }
    const size_t bytes_half = pixel_count * 4 * sizeof(filament::math::half);
    equirect->setImage(
        *engine, 0,
        filament::Texture::PixelBufferDescriptor(
            half_pixels, bytes_half, filament::backend::PixelDataFormat::RGBA,
            filament::backend::PixelDataType::HALF, 1, 0, 0, 0,
            [](void* buffer, size_t, void*) {
              delete[] static_cast<filament::math::half*>(buffer);
            }));
    filament::Texture* cube = filters.to_cube(equirect);
    garbage_textures_.emplace_back(frame_, equirect);
    return cube;
  };

  ProceduralSkyParams sky_params;
  sky_params.sun_direction = sun_dir;
  sky_params.sun_color = sun_color;
  sky_params.include_sun_disk = true;
  sky_cube_ = upload_equirect_to_cube(BuildProceduralSkyEquirect(sky_params));
  if (!sky_cube_) return;

  // Prefilter IBL without the HDR solar disk so the directional sun light is
  // not double-counted as an overly bright specular reflection on rough
  // surfaces.
  ProceduralSkyParams ibl_params = sky_params;
  ibl_params.include_sun_disk = false;
  ibl_params.width = 256;
  ibl_params.height = 128;
  filament::Texture* ibl_cube =
      upload_equirect_to_cube(BuildProceduralSkyEquirect(ibl_params));
  filament::Texture* ibl_source = ibl_cube ? ibl_cube : sky_cube_;

  ibl_reflections_ = filters.specular(ibl_source);
  IBLPrefilterContext::IrradianceFilter::Options irr_options;
  irr_options.generateMipmap = false;
  ibl_irradiance_ = filters.irradiance(irr_options, ibl_source);
  if (ibl_cube) {
    garbage_textures_.emplace_back(frame_, ibl_cube);
  }

  panorama_sky_ = filament::Skybox::Builder()
                      .environment(sky_cube_)
                      .intensity(intensity)
                      .build(*engine);
  ambient_ = filament::IndirectLight::Builder()
                 .reflections(ibl_reflections_)
                 .irradiance(ibl_irradiance_)
                 .intensity(intensity)
                 .build(*engine);
  if (scene_) {
    scene_->setSkybox(panorama_sky_);
    scene_->setIndirectLight(ambient_);
  }
  has_panorama_ibl_ = true;
  procedural_sky_active_ = true;
  procedural_sky_sun_dir_ = sun_dir;
  procedural_sky_sun_color_ = sun_color;
  env_intensity_ = intensity;
}

void FilamentRenderer::ApplyGIParameters(
    filament::MaterialInstance* instance) const {
  if (!instance || !gi_dummy_3d_ || !sun_vol_dummy_3d_ || !probe_array_dummy_) {
    return;
  }
  const filament::TextureSampler gi_sampler(
      filament::TextureSampler::MinFilter::LINEAR,
      filament::TextureSampler::MagFilter::LINEAR,
      filament::TextureSampler::WrapMode::CLAMP_TO_EDGE);
  filament::Texture* tex = (gi_active_ && gi_tex_) ? gi_tex_ : gi_dummy_3d_;
  filament::Texture* sun_tex =
      (gi_active_ && sun_vol_tex_) ? sun_vol_tex_ : sun_vol_dummy_3d_;
  instance->setParameter("giGrid", tex, gi_sampler);
  instance->setParameter("giBoundsMin", ToFilament(gi_bounds_min_));
  instance->setParameter("giBoundsInvSize", ToFilament(gi_bounds_inv_size_));
  instance->setParameter("giIntensity",
                         gi_active_ ? std::max(0.0f, gi_intensity_) : 0.0f);
  instance->setParameter(
      "giSkyOcclusion",
      gi_active_ ? std::clamp(gi_sky_occlusion_, 0.0f, 1.0f) : 0.0f);
  instance->setParameter("giHalfTexelZ",
                         0.5f / static_cast<float>(std::max(gi_nz_, 1u)));
  instance->setParameter("sunVolGrid", sun_tex, gi_sampler);
  instance->setParameter("sunDir", ToFilament(shafts_sun_dir_));
  instance->setParameter("lightShaftsColor", ToFilament(shafts_color_dist_));
  instance->setParameter(
      "lightShaftsParams",
      ToFilament(glm::vec4(gi_active_ && sun_vol_tex_ ? shafts_params_.x : 0.0f,
                           shafts_params_.y, shafts_params_.z,
                           shafts_params_.w)));

  const bool has_local_probes =
      reflection_probe_array_ != nullptr && !captured_reflection_probes_.empty();
  const filament::TextureSampler probe_sampler(
      has_local_probes
          ? filament::TextureSampler::MinFilter::LINEAR_MIPMAP_LINEAR
          : filament::TextureSampler::MinFilter::LINEAR,
      filament::TextureSampler::MagFilter::LINEAR,
      filament::TextureSampler::WrapMode::CLAMP_TO_EDGE);
  instance->setParameter(
      "reflectionProbes",
      has_local_probes ? reflection_probe_array_ : probe_array_dummy_,
      probe_sampler);
  const uint32_t probe_count =
      has_local_probes
          ? std::min<uint32_t>(
                static_cast<uint32_t>(captured_reflection_probes_.size()),
                kMaxLocalReflectionProbes)
          : 0u;
  instance->setParameter(
      "probeMeta",
      filament::math::float4{
          static_cast<float>(probe_count),
          static_cast<float>(kOctProbeMipLevels - 1),
          static_cast<float>(static_cast<int>(debug_view_mode_)), 0.0f});
  filament::math::float4 bmin[kMaxLocalReflectionProbes] = {};
  filament::math::float4 bmax[kMaxLocalReflectionProbes] = {};
  filament::math::float4 ppos[kMaxLocalReflectionProbes] = {};
  for (uint32_t i = 0; i < probe_count; i++) {
    const ReflectionProbeData& rp = captured_reflection_probes_[i];
    bmin[i] = {rp.bounds_min.x, rp.bounds_min.y, rp.bounds_min.z,
               std::max(rp.blend_distance, 0.1f)};
    bmax[i] = {rp.bounds_max.x, rp.bounds_max.y, rp.bounds_max.z,
               std::max(rp.intensity, 0.0f)};
    ppos[i] = {rp.position.x, rp.position.y, rp.position.z,
               rp.box_projection ? 1.0f : 0.0f};
  }
  instance->setParameter("probeBoundsMin", bmin, kMaxLocalReflectionProbes);
  instance->setParameter("probeBoundsMax", bmax, kMaxLocalReflectionProbes);
  instance->setParameter("probePos", ppos, kMaxLocalReflectionProbes);
}

void FilamentRenderer::RefreshAllGIMaterials() {
  for (auto& [entity, record] : proxies_) {
    for (const SharedMaterial& sm : record.shared_materials) {
      if (sm.lit && sm.instance) ApplyGIParameters(sm.instance);
    }
    for (const DrawRecord& draw : record.draws) {
      if (draw.owns_material && draw.lit && draw.material) {
        ApplyGIParameters(draw.material);
      }
    }
  }
}

void FilamentRenderer::ClearGIGrid() {
  const bool was_active = gi_active_;
  gi_active_ = false;
  gi_baked_hash_ = 0;
  gi_nz_ = 1;
  gi_auto_probes_.clear();
  if (gi_tex_) {
    garbage_textures_.emplace_back(frame_, gi_tex_);
    gi_tex_ = nullptr;
  }
  if (sun_vol_tex_) {
    garbage_textures_.emplace_back(frame_, sun_vol_tex_);
    sun_vol_tex_ = nullptr;
  }
  if (was_active) RefreshAllGIMaterials();
}

bool FilamentRenderer::UploadGIGrid(filament::Engine* engine,
                                    const GIGridData& grid) {
  if (!engine || !grid.Valid()) return false;
  if (gi_tex_) {
    garbage_textures_.emplace_back(frame_, gi_tex_);
    gi_tex_ = nullptr;
  }
  if (sun_vol_tex_) {
    garbage_textures_.emplace_back(frame_, sun_vol_tex_);
    sun_vol_tex_ = nullptr;
  }
  // Pack 4 Z-slabs (sh_r, sh_g, sh_b, meta) into one RGBA16F 3D texture of
  // depth 4 * nz so lit_*.mat pays only 1 3D sampler across Metal/Vulkan/WebGL2.
  filament::Texture* tex =
      filament::Texture::Builder()
          .width(grid.nx)
          .height(grid.ny)
          .depth(grid.nz * 4u)
          .levels(1)
          .usage(filament::Texture::Usage::SAMPLEABLE |
                 filament::Texture::Usage::UPLOADABLE)
          .format(filament::Texture::InternalFormat::RGBA16F)
          .sampler(filament::Texture::Sampler::SAMPLER_3D)
          .build(*engine);
  if (!tex) {
    ClearGIGrid();
    return false;
  }
  const size_t n = size_t(grid.nx) * grid.ny * grid.nz;
  const size_t total_vox = n * 4u;
  auto* half_probes = new filament::math::half[total_vox * 4u];
  auto copy_slab = [&](size_t slab, const std::vector<glm::vec4>& src) {
    const size_t base = slab * n;
    for (size_t i = 0; i < n; i++) {
      const glm::vec4& p = src[i];
      const size_t o = (base + i) * 4u;
      half_probes[o + 0] = ToHalfClamped(p.r);
      half_probes[o + 1] = ToHalfClamped(p.g);
      half_probes[o + 2] = ToHalfClamped(p.b);
      half_probes[o + 3] = ToHalfClamped(p.a);
    }
  };
  copy_slab(0, grid.sh_r);
  copy_slab(1, grid.sh_g);
  copy_slab(2, grid.sh_b);
  copy_slab(3, grid.meta);
  const size_t bytes = total_vox * 4u * sizeof(filament::math::half);
  tex->setImage(
      *engine, 0, 0, 0, 0, grid.nx, grid.ny, grid.nz * 4u,
      filament::Texture::PixelBufferDescriptor(
          half_probes, bytes, filament::backend::PixelDataFormat::RGBA,
          filament::backend::PixelDataType::HALF, 1, 0, 0, 0,
          [](void* buffer, size_t, void*) {
            delete[] static_cast<filament::math::half*>(buffer);
          }));

  if (grid.HasSunVolume()) {
    filament::Texture* stex =
        filament::Texture::Builder()
            .width(grid.sun_nx)
            .height(grid.sun_ny)
            .depth(grid.sun_nz)
            .levels(1)
            .usage(filament::Texture::Usage::SAMPLEABLE |
                   filament::Texture::Usage::UPLOADABLE)
            .format(filament::Texture::InternalFormat::R8)
            .sampler(filament::Texture::Sampler::SAMPLER_3D)
            .build(*engine);
    if (stex) {
      const size_t sb = grid.sun_volume.size();
      stex->setImage(
          *engine, 0, 0, 0, 0, grid.sun_nx, grid.sun_ny, grid.sun_nz,
          filament::Texture::PixelBufferDescriptor(
              CopyToHeap(grid.sun_volume.data(), sb), sb,
              filament::backend::PixelDataFormat::R,
              filament::backend::PixelDataType::UBYTE, 1, 0, 0, 0,
              DeleteUpload));
      sun_vol_tex_ = stex;
    }
  }

  gi_tex_ = tex;
  gi_nz_ = std::max(grid.nz, 1u);
  gi_bounds_min_ = grid.bounds_min;
  const glm::vec3 ext =
      glm::max(grid.bounds_max - grid.bounds_min, glm::vec3(1e-3f));
  gi_bounds_inv_size_ = glm::vec3(1.0f) / ext;
  gi_baked_hash_ = grid.scene_hash;
  gi_auto_probes_ = grid.auto_probes;
  gi_active_ = true;
  RefreshAllGIMaterials();
  return true;
}

void FilamentRenderer::SyncGI(filament::Engine* engine, GameScene& game) {
  const RenderSettings settings =
      ApplyPerfDisableFlags(game.GetRenderSettings(), perf_disable_flags_);
  const SceneLighting& lighting = game.GetLighting();
  const ProbeVolumeData& probe = lighting.probes;
  const bool probe_override = probe.placed && probe.enabled;

  // Keep volumetric sun shafts, sun direction, and SSR hint in sync with lit
  // shaders even when GI is already uploaded.
  const glm::vec3 sun_dir =
      glm::length(lighting.direction) < 1e-4f
          ? glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f))
          : glm::normalize(lighting.direction);
  const float sun_scale =
      std::max({lighting.color.r, lighting.color.g, lighting.color.b, 0.25f});
  const glm::vec3 shaft_tint =
      SrgbToLinear(glm::vec3(settings.light_shafts_color)) *
      glm::max(lighting.color / sun_scale, glm::vec3(0.2f)) *
      (sun_scale * kLuminancePerIntensity * 0.14f);
  const glm::vec4 target_shaft_color(
      shaft_tint, std::max(settings.light_shafts_max_distance, 1.0f));
  const bool shafts_on =
      !editor_fast_mode_ && settings.light_shafts_enabled &&
      settings.light_shafts_intensity > 0.0f && lighting.cast_shadows;
#if defined(__EMSCRIPTEN__)
  const float ssr_flag = 0.0f;
#else
  const float ssr_flag =
      (!editor_fast_mode_ && settings.post_processing &&
       settings.screen_space_reflections)
          ? 1.0f
          : 0.0f;
#endif
  const glm::vec4 target_shaft_params(
      shafts_on ? std::max(0.0f, settings.light_shafts_intensity) : 0.0f,
      std::max(0.0f, settings.light_shafts_density),
      std::clamp(settings.light_shafts_anisotropy, 0.0f, 0.92f), ssr_flag);
  const bool shafts_changed = sun_dir != shafts_sun_dir_ ||
                              target_shaft_color != shafts_color_dist_ ||
                              target_shaft_params != shafts_params_;
  shafts_sun_dir_ = sun_dir;
  shafts_color_dist_ = target_shaft_color;
  shafts_params_ = target_shaft_params;

  if (!settings.gi_enabled || probe_override) {
    if (gi_active_) ClearGIGrid();
    gi_synced_for_map_ = false;
    return;
  }

  const float target_intensity = std::max(0.0f, settings.gi_intensity);
  const float target_sky_occ =
      std::clamp(settings.gi_sky_occlusion, 0.0f, 1.0f);
  if (gi_active_ && (target_intensity != gi_intensity_ ||
                     target_sky_occ != gi_sky_occlusion_ || shafts_changed)) {
    gi_intensity_ = target_intensity;
    gi_sky_occlusion_ = target_sky_occ;
    RefreshAllGIMaterials();
  } else {
    gi_intensity_ = target_intensity;
    gi_sky_occlusion_ = target_sky_occ;
  }

  if (proxies_.empty()) {
    gi_synced_for_map_ = false;
    return;
  }

  // Only load/bake GI once per loaded map — never re-bake when gameplay
  // entities move!
  std::string cur_map_key;
  auto* map_scene = dynamic_cast<MapScene*>(&game);
  if (map_scene) {
    if (map_scene->IsMapBusy()) return;
    cur_map_key = map_scene->GetMapPath();
  }
  if (gi_synced_for_map_ && cur_map_key == gi_map_key_) return;
  gi_synced_for_map_ = true;
  gi_map_key_ = cur_map_key;

  // 1. Check for a pre-baked <map>.mgi next to the map file (works on Metal,
  // Vulkan, AND WebGL2 including from mounted .mpack archives).
  if (map_scene) {
    if (const auto project = map_scene->GetProject();
        project && !map_scene->GetMapPath().empty()) {
      fs::path map_file = project->Resolve(map_scene->GetMapPath());
      if (!map_file.empty()) {
        fs::path mgi_path = map_file;
        mgi_path.replace_extension(".mgi");
        if (os::Exists(mgi_path)) {
          GIGridData grid;
          if (LoadGIGrid(mgi_path.string(), &grid)) {
            if (!gi_active_ || gi_baked_hash_ != grid.scene_hash) {
              UploadGIGrid(engine, grid);
            }
            return;
          }
        }
      }
    }
  }

#if !defined(__EMSCRIPTEN__)
  const uint64_t hash = ComputeGISceneHash(game);
  if (gi_active_ && hash == gi_baked_hash_) return;

  // 2. Check the local disk cache (<cache>/gi/<hash>.mgi) for instant load.
  fs::path cache_file;
  const fs::path cache_root = os::CacheDir();
  if (!cache_root.empty()) {
    cache_file = cache_root / "gi" / std::format("{:016x}.mgi", hash);
    if (os::Exists(cache_file)) {
      GIGridData cached;
      if (LoadGIGrid(cache_file.string(), &cached) &&
          cached.scene_hash == hash) {
        UploadGIGrid(engine, cached);
        return;
      }
    }
  }

  if (!settings.gi_auto_bake) return;

  // Skip auto-baking trivial unit-test scenes (e.g. a single 12-triangle cube).
  size_t tri_count = 0;
  auto& reg = game.GetRegistry();
  for (auto [entity, mesh, transform] :
       reg.view<RenderMesh, Transform>().each()) {
    if (!mesh.visible || reg.all_of<InactiveTag>(entity)) continue;
    for (const RenderDraw& d : mesh.draws) {
      if (d.geometry) tri_count += d.geometry->indices.size() / 3;
    }
    if (tri_count >= 32) break;
  }
  if (tri_count < 32) return;

  GIGridData baked;
  std::string err;
  if (BakeSceneGI(game, GIBakeSettings{}, &baked, &err)) {
    UploadGIGrid(engine, baked);
    if (!cache_file.empty()) {
      std::error_code ec;
      fs::create_directories(cache_file.parent_path(), ec);
      SaveGIGrid(cache_file.string(), baked);
    }
  }
#endif
}

bool FilamentRenderer::BakeSceneGINow(filament::Engine* engine, GameScene& game,
                                      const std::string& save_path,
                                      RenderHost::GIBakeResult* out,
                                      std::string* why) {
  if (why) why->clear();
  if (!engine || !scene_) {
    if (why) *why = "renderer not ready";
    return false;
  }
  SyncScene(game);
  const auto t0 = std::chrono::steady_clock::now();
  GIGridData grid;
  std::string err;
  if (!BakeSceneGI(game, GIBakeSettings{}, &grid, &err)) {
    if (why) *why = err.empty() ? "GI bake failed" : err;
    return false;
  }
  if (!save_path.empty()) {
    if (!SaveGIGrid(save_path, grid, &err)) {
      if (why) *why = err.empty() ? "could not save .mgi file" : err;
      return false;
    }
  }
  if (!UploadGIGrid(engine, grid)) {
    if (why) *why = "could not upload 3D GI probe texture to GPU";
    return false;
  }
  gi_synced_for_map_ = true;
  if (auto* map_scene = dynamic_cast<MapScene*>(&game)) {
    gi_map_key_ = map_scene->GetMapPath();
  }
  if (out) {
    out->baked = true;
    out->nx = grid.nx;
    out->ny = grid.ny;
    out->nz = grid.nz;
    out->path = save_path;
    out->elapsed_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
  }
  return true;
}

void FilamentRenderer::SyncProbe(filament::Engine* engine, GameScene& game) {
  if (editor_fast_mode_) return;
  const ProbeVolumeData& probe = game.GetLighting().probes;
  const bool wanted = probe.placed && probe.enabled;
  if (!wanted) {
    if (probe_wanted_ || probe_light_) {
      probe_wanted_ = false;
      RetireProbeLight();
      probe_revision_ = 0;
      probe_capture_frame_ = 0;
      // The probe no longer overrides the scene's own image-based light.
      if (scene_) scene_->setIndirectLight(ambient_);
    }
    return;
  }
  probe_wanted_ = true;

  // The probe moving or being retuned is as good as the scene changing.
  if (probe.min != probe_values_.min || probe.max != probe_values_.max ||
      probe.intensity != probe_values_.intensity ||
      probe.bounces != probe_values_.bounces ||
      probe.capture_size != probe_values_.capture_size) {
    probe_values_ = probe;
    scene_revision_++;
  }
  if (scene_revision_ != probe_seen_revision_) {
    probe_seen_revision_ = scene_revision_;
    probe_change_frame_ = frame_;
  }

  // Capture once the scene has settled (a load adds meshes over several
  // frames), and not again until it has been still for a moment.
  const bool stale = !probe_light_ || probe_revision_ != scene_revision_;
  const bool settled = frame_ >= probe_change_frame_ + kProbeQuietFrames;
  // The first capture goes as soon as the scene has settled; later ones (and
  // retries after a failed allocation) wait out the minimum interval.
  const bool rested = probe_capture_frame_ == 0 ||
                      frame_ >= probe_capture_frame_ + kProbeMinInterval;
  // Never capture room reflection probes while direct lights are suppressed by
  // a diagnostic view pass (e.g. --debug-view reflections from frame 0), or
  // the probes would bake a pitch-black scene.
  if (stale && settled && rested && debug_view_mode_ == DebugViewMode::kLit) {
    const uint64_t revision = scene_revision_;
    probe_capture_frame_ = frame_;
    // Only a capture that happened counts as seeing this revision.
    if (CaptureProbe(engine, probe, game.GetRenderSettings().soft_shadows)) {
      probe_revision_ = revision;
    }
  }

  // The probe's light replaces the skybox's (or the ambient hemisphere's).
  if (probe_light_ && scene_ && scene_->getIndirectLight() != probe_light_) {
    scene_->setIndirectLight(probe_light_);
  }
}

bool FilamentRenderer::EnsureProbeTargets(filament::Engine* engine,
                                          uint32_t size) {
  if (probe_cube_ && probe_size_ == size) return true;
  DestroyProbeTargets(engine);

  // The prefilter wants every mip level of a power-of-two cubemap.
  const uint8_t levels = static_cast<uint8_t>(std::bit_width(size));
  probe_cube_ = filament::Texture::Builder()
                    .width(size)
                    .height(size)
                    .levels(levels)
                    .usage(filament::Texture::Usage::COLOR_ATTACHMENT |
                           filament::Texture::Usage::SAMPLEABLE |
                           filament::Texture::Usage::GEN_MIPMAPPABLE)
                    .format(filament::Texture::InternalFormat::RGBA16F)
                    .sampler(filament::Texture::Sampler::SAMPLER_CUBEMAP)
                    .build(*engine);
  const auto depth_format =
      filament::Texture::isTextureFormatSupported(
          *engine, filament::Texture::InternalFormat::DEPTH32F)
          ? filament::Texture::InternalFormat::DEPTH32F
          : filament::Texture::InternalFormat::DEPTH24;
  probe_depth_ = filament::Texture::Builder()
                     .width(size)
                     .height(size)
                     .levels(1)
                     .usage(filament::Texture::Usage::DEPTH_ATTACHMENT)
                     .format(depth_format)
                     .build(*engine);
  if (!probe_cube_ || !probe_depth_) {
    DestroyProbeTargets(engine);
    return false;
  }
  for (int face = 0; face < 6; face++) {
    probe_faces_[face] =
        filament::RenderTarget::Builder()
            .texture(filament::RenderTarget::AttachmentPoint::COLOR0,
                     probe_cube_)
            .face(filament::RenderTarget::AttachmentPoint::COLOR0,
                  static_cast<filament::RenderTarget::CubemapFace>(face))
            .texture(filament::RenderTarget::AttachmentPoint::DEPTH,
                     probe_depth_)
            .build(*engine);
    if (!probe_faces_[face]) {
      DestroyProbeTargets(engine);
      return false;
    }
  }
  probe_size_ = size;

  if (!probe_renderer_) {
    probe_renderer_ = engine->createRenderer();
    // Anything the sky does not cover is black, not left over.
    filament::Renderer::ClearOptions clear;
    clear.clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
    clear.clear = true;
    probe_renderer_->setClearOptions(clear);
  }
  if (!probe_view_) {
    probe_camera_entity_ = utils::EntityManager::get().create();
    probe_camera_ = engine->createCamera(probe_camera_entity_);
    probe_view_ = engine->createView();
    probe_view_->setScene(scene_);
    probe_view_->setCamera(probe_camera_);
    // The raw lit radiance, before any tone mapping or grading: the filters
    // and the IndirectLight work in linear HDR.
    probe_view_->setPostProcessingEnabled(false);
    // Every layer: the probe sees the whole room whatever the main camera's
    // culling mask is.
    probe_view_->setVisibleLayers(0xff, 0xff);
    probe_view_->setAntiAliasing(filament::View::AntiAliasing::NONE);
    probe_view_->setDithering(filament::View::Dithering::NONE);
    probe_view_->setBlendMode(filament::View::BlendMode::OPAQUE);
  }
  probe_view_->setViewport(filament::Viewport(0, 0, size, size));
  return true;
}

void FilamentRenderer::DestroyProbeTargets(filament::Engine* engine) {
  // The six views may still be in flight.
  if (probe_cube_ || probe_view_) engine->flushAndWait();
  if (probe_view_) {
    engine->destroy(probe_view_);
    engine->destroyCameraComponent(probe_camera_entity_);
    utils::EntityManager::get().destroy(probe_camera_entity_);
    probe_view_ = nullptr;
    probe_camera_ = nullptr;
    probe_camera_entity_ = {};
  }
  if (probe_renderer_) {
    engine->destroy(probe_renderer_);
    probe_renderer_ = nullptr;
  }
  for (filament::RenderTarget*& face : probe_faces_) {
    if (face) engine->destroy(face);
    face = nullptr;
  }
  if (probe_depth_) {
    engine->destroy(probe_depth_);
    probe_depth_ = nullptr;
  }
  if (probe_cube_) {
    engine->destroy(probe_cube_);
    probe_cube_ = nullptr;
  }
  probe_size_ = 0;
}

void FilamentRenderer::RetireProbeLight() {
  if (probe_light_) {
    if (scene_ && scene_->getIndirectLight() == probe_light_) {
      scene_->setIndirectLight(ambient_);
    }
    garbage_indirect_lights_.emplace_back(frame_, probe_light_);
    probe_light_ = nullptr;
  }
  if (probe_reflections_) {
    garbage_textures_.emplace_back(frame_, probe_reflections_);
    probe_reflections_ = nullptr;
  }
  if (probe_irradiance_) {
    garbage_textures_.emplace_back(frame_, probe_irradiance_);
    probe_irradiance_ = nullptr;
  }
}

bool FilamentRenderer::CaptureProbe(filament::Engine* engine,
                                    const ProbeVolumeData& probe,
                                    bool soft_shadows) {
  const uint32_t size = std::bit_floor(
      static_cast<uint32_t>(std::clamp(probe.capture_size, 64, 1024)));
  if (!EnsureProbeTargets(engine, size)) {
    PDebug::warn("Filament: could not allocate the {}px light probe", size);
    return false;
  }

  // Start again from the scene's own light, not the previous capture's, so a
  // recapture does not pile bounces on top of old bounces.
  RetireProbeLight();
  filament::Skybox* sky_before = scene_->getSkybox();
  scene_->setSkybox(panorama_sky_ ? panorama_sky_ : fallback_sky_);
  scene_->setIndirectLight(ambient_);
  if (fallback_sky_) fallback_sky_->setColor(probe_background_);

  // With include_emission off the room is captured without emissive
  // surfaces' own glow (an AreaLight stands for it); put it back after.
  auto set_emission = [&](bool on) {
    for (auto& [entity, record] : proxies_) {
      for (DrawRecord& draw : record.draws) {
        if (!draw.material || glm::length(draw.emission) <= 0.0f) continue;
        draw.material->setParameter(
            "emissive",
            ToFilament(glm::vec4(on ? draw.emission : glm::vec3(0.0f), 1.0f)));
      }
    }
  };
  if (!probe.include_emission) set_emission(false);

  // Use PCF (16-bit hardware depth, zero EVSM Gaussian mipmap passes) for the
  // 128x128 prefiltered room reflection probes so probe capture is fast and
  // stall-free.
  (void)soft_shadows;
  probe_view_->setShadowType(filament::ShadowType::PCF);
  probe_camera_->setProjection(90.0, 1.0, 0.02, 200.0);

  // The faces are the usual cubemap ones: +X, -X, +Y, -Y, +Z, -Z, each seen
  // from the probe with these up vectors (the ones OpenGL and Vulkan cube
  // sampling expect).
  struct Face {
    filament::math::double3 forward;
    filament::math::double3 up;
  };
  const Face faces[6] = {
      {{1, 0, 0}, {0, -1, 0}}, {{-1, 0, 0}, {0, -1, 0}},
      {{0, 1, 0}, {0, 0, 1}},  {{0, -1, 0}, {0, 0, -1}},
      {{0, 0, 1}, {0, -1, 0}}, {{0, 0, -1}, {0, -1, 0}},
  };
  const glm::vec3 center = (probe.min + probe.max) * 0.5f;
  const filament::math::double3 eye{center.x, center.y, center.z};

  Prefilter& filters = EnsurePrefilter(engine);
  IBLPrefilterContext::IrradianceFilter::Options irradiance_options;
  irradiance_options.generateMipmap = false;  // the specular pass makes them

  // The captured pixels are exposed (radiance times the camera's exposure);
  // the IndirectLight multiplies them by its intensity and the viewing
  // camera's exposure, so cancel the capturing camera's. The probe camera
  // keeps Filament's default exposure, the same as the scene cameras (the
  // exposure control is in the colour grading), so emissive surfaces read the
  // same in the capture as on screen.
  const float exposure =
      std::max(filament::Exposure::exposure(*probe_camera_), 1e-9f);

  const int bounces = std::clamp(probe.bounces, 1, 4);
  for (int bounce = 0; bounce < bounces; bounce++) {
    for (int face = 0; face < 6; face++) {
      probe_camera_->lookAt(eye, eye + faces[face].forward, faces[face].up);
      probe_view_->setRenderTarget(probe_faces_[face]);
      probe_renderer_->renderStandaloneView(probe_view_);
    }
    filament::Texture* reflections = filters.specular(probe_cube_);
    filament::Texture* irradiance_map =
        filters.irradiance(irradiance_options, probe_cube_);
    // The user's intensity scales only the light that ends up on screen; a
    // bounce lights the next one at face value or the factor would compound.
    const bool last = bounce == bounces - 1;
    const float intensity =
        (last ? std::max(probe.intensity, 0.0f) : 1.0f) / exposure;
    filament::IndirectLight* light = filament::IndirectLight::Builder()
                                         .reflections(reflections)
                                         .irradiance(irradiance_map)
                                         .intensity(intensity)
                                         .build(*engine);
    // The next bounce is lit by this one; the one before it is done with.
    scene_->setIndirectLight(light);
    RetireProbeLight();
    probe_light_ = light;
    probe_reflections_ = reflections;
    probe_irradiance_ = irradiance_map;
  }
  probe_view_->setRenderTarget(nullptr);
  if (!probe.include_emission) set_emission(true);
  scene_->setSkybox(sky_before);
  probe_captures_++;
  return true;
}

void FilamentRenderer::SetProbeBackground(const glm::vec4& srgb) {
  const glm::vec4 clamped = glm::clamp(srgb, 0.0f, 1.0f);
  const filament::math::float4 linear =
      ToFilament(glm::vec4(SrgbToLinear(glm::vec3(clamped)), 1.0f));
  if (linear.x != probe_background_.x || linear.y != probe_background_.y ||
      linear.z != probe_background_.z) {
    probe_background_ = linear;
    scene_revision_++;
  }
}

bool FilamentRenderer::BakeProbesNow(filament::Engine* engine, GameScene& game,
                                     int override_bounces,
                                     int override_capture_size,
                                     RenderHost::LightProbeBakeResult* out,
                                     std::string* why) {
  if (why) why->clear();
  if (!engine || !scene_) {
    if (why) *why = "renderer not ready";
    return false;
  }
  SyncScene(game);
  ProbeVolumeData probe = game.GetLighting().probes;
  if (!probe.placed || !probe.enabled) {
    if (why) *why = "no enabled LightProbeVolume in the active scene";
    return false;
  }
  if (override_bounces > 0) {
    probe.bounces = std::clamp(override_bounces, 1, 4);
  }
  if (override_capture_size > 0) {
    probe.capture_size = std::clamp(override_capture_size, 64, 1024);
  }
  const auto t0 = std::chrono::steady_clock::now();
  const bool ok =
      CaptureProbe(engine, probe, game.GetRenderSettings().soft_shadows);
  const auto t1 = std::chrono::steady_clock::now();
  if (!ok) {
    if (why) *why = "failed to capture light probe cubemap";
    return false;
  }
  probe_wanted_ = true;
  probe_values_ = probe;
  probe_revision_ = scene_revision_;
  probe_capture_frame_ = frame_;
  if (probe_light_ && scene_) {
    scene_->setIndirectLight(probe_light_);
  }
  if (out) {
    out->baked = true;
    out->capture_count = probe_captures_;
    out->bounces = std::clamp(probe.bounces, 1, 4);
    out->capture_size = static_cast<int>(std::bit_floor(
        static_cast<uint32_t>(std::clamp(probe.capture_size, 64, 1024))));
    out->center = (probe.min + probe.max) * 0.5f;
    out->elapsed_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
  }
  return true;
}

bool FilamentRenderer::EnsureOctBlitResources(filament::Engine* engine) {
  if (oct_blit_view_ && oct_blit_mi_) return true;
  if (!octahedral_blit_) return false;

  oct_blit_scene_ = engine->createScene();
  oct_blit_camera_entity_ = utils::EntityManager::get().create();
  oct_blit_camera_ = engine->createCamera(oct_blit_camera_entity_);
  oct_blit_view_ = engine->createView();
  oct_blit_view_->setScene(oct_blit_scene_);
  oct_blit_view_->setCamera(oct_blit_camera_);
  oct_blit_view_->setPostProcessingEnabled(false);
  oct_blit_view_->setScreenSpaceRefractionEnabled(false);
  oct_blit_view_->setShadowingEnabled(false);
  oct_blit_view_->setFrustumCullingEnabled(false);
  oct_blit_view_->setAntiAliasing(filament::View::AntiAliasing::NONE);
  oct_blit_view_->setDithering(filament::View::Dithering::NONE);
  oct_blit_view_->setBlendMode(filament::View::BlendMode::OPAQUE);

  struct BlitVert {
    filament::math::float4 pos;
    filament::math::float2 uv;
  };
  // Reversed-Z near plane (z = 1.0, w = 1.0) matching Filament's IBLPrefilterContext.
  static const BlitVert kVerts[4] = {
      {{-1.0f, -1.0f, 1.0f, 1.0f}, {0.0f, 0.0f}},
      {{1.0f, -1.0f, 1.0f, 1.0f}, {1.0f, 0.0f}},
      {{1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f}},
      {{-1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 1.0f}},
  };
  static const uint16_t kIdx[6] = {0, 1, 2, 0, 2, 3};

  oct_blit_vb_ =
      filament::VertexBuffer::Builder()
          .vertexCount(4)
          .bufferCount(1)
          .attribute(filament::VertexAttribute::POSITION, 0,
                     filament::VertexBuffer::AttributeType::FLOAT4,
                     offsetof(BlitVert, pos), sizeof(BlitVert))
          .attribute(filament::VertexAttribute::UV0, 0,
                     filament::VertexBuffer::AttributeType::FLOAT2,
                     offsetof(BlitVert, uv), sizeof(BlitVert))
          .build(*engine);
  oct_blit_ib_ = filament::IndexBuffer::Builder()
                     .indexCount(6)
                     .bufferType(filament::IndexBuffer::IndexType::USHORT)
                     .build(*engine);
  if (!oct_blit_vb_ || !oct_blit_ib_) {
    DestroyOctBlitResources(engine);
    return false;
  }
  oct_blit_vb_->setBufferAt(
      *engine, 0, {CopyToHeap(kVerts, sizeof(kVerts)), sizeof(kVerts), DeleteUpload});
  oct_blit_ib_->setBuffer(
      *engine, {CopyToHeap(kIdx, sizeof(kIdx)), sizeof(kIdx), DeleteUpload});

  oct_blit_mi_ = octahedral_blit_->createInstance();
  oct_blit_quad_entity_ = utils::EntityManager::get().create();
  filament::RenderableManager::Builder(1)
      .boundingBox({{0, 0, 0}, {1, 1, 1}})
      .geometry(0, filament::RenderableManager::PrimitiveType::TRIANGLES,
                oct_blit_vb_, oct_blit_ib_)
      .material(0, oct_blit_mi_)
      .culling(false)
      .castShadows(false)
      .receiveShadows(false)
      .build(*engine, oct_blit_quad_entity_);
  oct_blit_scene_->addEntity(oct_blit_quad_entity_);
  return true;
}

void FilamentRenderer::DestroyOctBlitResources(filament::Engine* engine) {
  if (!engine) return;
  if (oct_blit_scene_ && oct_blit_quad_entity_.getId()) {
    oct_blit_scene_->remove(oct_blit_quad_entity_);
  }
  if (oct_blit_quad_entity_.getId()) {
    engine->destroy(oct_blit_quad_entity_);
    utils::EntityManager::get().destroy(oct_blit_quad_entity_);
    oct_blit_quad_entity_ = {};
  }
  if (oct_blit_mi_) {
    engine->destroy(oct_blit_mi_);
    oct_blit_mi_ = nullptr;
  }
  if (oct_blit_vb_) {
    engine->destroy(oct_blit_vb_);
    oct_blit_vb_ = nullptr;
  }
  if (oct_blit_ib_) {
    engine->destroy(oct_blit_ib_);
    oct_blit_ib_ = nullptr;
  }
  if (oct_blit_view_) {
    engine->destroy(oct_blit_view_);
    oct_blit_view_ = nullptr;
  }
  if (oct_blit_camera_entity_.getId()) {
    engine->destroyCameraComponent(oct_blit_camera_entity_);
    utils::EntityManager::get().destroy(oct_blit_camera_entity_);
    oct_blit_camera_entity_ = {};
    oct_blit_camera_ = nullptr;
  }
  if (oct_blit_scene_) {
    engine->destroy(oct_blit_scene_);
    oct_blit_scene_ = nullptr;
  }
}

void FilamentRenderer::ClearReflectionProbes() {
  const bool had_probes =
      reflection_probe_array_ != nullptr || !captured_reflection_probes_.empty();
  captured_reflection_probes_.clear();
  active_reflection_probes_.clear();
  reflection_probes_revision_ = 0;
  reflection_probe_array_layers_ = 0;
  if (reflection_probe_array_) {
    garbage_textures_.emplace_back(frame_, reflection_probe_array_);
    reflection_probe_array_ = nullptr;
  }
  if (had_probes) RefreshAllGIMaterials();
}

bool FilamentRenderer::CaptureReflectionProbes(
    filament::Engine* engine, const std::vector<ReflectionProbeData>& probes,
    bool soft_shadows) {
  if (!engine || !scene_ || probes.empty()) return false;
  const uint32_t count = std::min<uint32_t>(
      static_cast<uint32_t>(probes.size()), kMaxLocalReflectionProbes);
  const uint32_t capture_size = 128;
  if (!EnsureProbeTargets(engine, capture_size) ||
      !EnsureOctBlitResources(engine)) {
    return false;
  }

  // Temporarily unbind local reflection probes from lit materials so we never
  // read from the array while rendering into it (and avoid feedback loops).
  captured_reflection_probes_.clear();
  RefreshAllGIMaterials();

  if (!reflection_probe_array_ || reflection_probe_array_layers_ != count) {
    if (reflection_probe_array_) {
      garbage_textures_.emplace_back(frame_, reflection_probe_array_);
      reflection_probe_array_ = nullptr;
    }
    reflection_probe_array_ =
        filament::Texture::Builder()
            .width(kOctProbeSize)
            .height(kOctProbeSize)
            .depth(count)
            .levels(kOctProbeMipLevels)
            .usage(filament::Texture::Usage::COLOR_ATTACHMENT |
                   filament::Texture::Usage::SAMPLEABLE)
            .format(filament::Texture::InternalFormat::RGBA16F)
            .sampler(filament::Texture::Sampler::SAMPLER_2D_ARRAY)
            .build(*engine);
    if (!reflection_probe_array_) {
      reflection_probe_array_layers_ = 0;
      return false;
    }
    reflection_probe_array_layers_ = count;
  }

  filament::Skybox* sky_before = scene_->getSkybox();
  scene_->setSkybox(panorama_sky_ ? panorama_sky_ : fallback_sky_);
  if (fallback_sky_) fallback_sky_->setColor(probe_background_);

  // Use PCF (16-bit hardware depth, zero EVSM Gaussian mipmap passes) for the
  // 128x128 prefiltered room reflection probes so probe capture is fast and
  // stall-free.
  (void)soft_shadows;
  probe_view_->setShadowType(filament::ShadowType::PCF);
  probe_camera_->setProjection(90.0, 1.0, 0.05, 200.0);

  struct Face {
    filament::math::double3 forward;
    filament::math::double3 up;
  };
  static const Face kFaces[6] = {
      {{1, 0, 0}, {0, -1, 0}}, {{-1, 0, 0}, {0, -1, 0}},
      {{0, 1, 0}, {0, 0, 1}},  {{0, -1, 0}, {0, 0, -1}},
      {{0, 0, 1}, {0, -1, 0}}, {{0, 0, -1}, {0, -1, 0}},
  };
  const float probe_exposure =
      std::max(filament::Exposure::exposure(*probe_camera_), 1e-9f);
  const float inv_exposure = 1.0f / probe_exposure;
  Prefilter& filters = EnsurePrefilter(engine);

  const filament::TextureSampler cube_sampler(
      filament::TextureSampler::MinFilter::LINEAR_MIPMAP_LINEAR,
      filament::TextureSampler::MagFilter::LINEAR,
      filament::TextureSampler::WrapMode::CLAMP_TO_EDGE);

  std::vector<filament::RenderTarget*> temp_targets;
  std::vector<filament::Texture*> temp_cubes;
  temp_targets.reserve(size_t(count) * kOctProbeMipLevels);
  temp_cubes.reserve(count);

  for (uint32_t pi = 0; pi < count; pi++) {
    const ReflectionProbeData& rp = probes[pi];
    const filament::math::double3 eye{rp.position.x, rp.position.y,
                                      rp.position.z};
    for (int face = 0; face < 6; face++) {
      probe_camera_->lookAt(eye, eye + kFaces[face].forward, kFaces[face].up);
      probe_view_->setRenderTarget(probe_faces_[face]);
      probe_renderer_->renderStandaloneView(probe_view_);
    }
    filament::Texture* spec_cube = filters.specular(probe_cube_);
    if (!spec_cube) continue;
    temp_cubes.push_back(spec_cube);

    // Blit each prefiltered roughness mip (0..kOctProbeMipLevels-1) into layer
    // `pi` of the octahedral 2D texture array.
    const uint32_t spec_levels = std::max<uint32_t>(spec_cube->getLevels(), 1u);
    for (uint32_t mip = 0; mip < kOctProbeMipLevels; mip++) {
      const uint32_t dim = std::max(1u, kOctProbeSize >> mip);
      filament::RenderTarget* rt =
          filament::RenderTarget::Builder()
              .texture(filament::RenderTarget::AttachmentPoint::COLOR0,
                       reflection_probe_array_)
              .layer(filament::RenderTarget::AttachmentPoint::COLOR0, pi)
              .mipLevel(filament::RenderTarget::AttachmentPoint::COLOR0,
                        static_cast<uint8_t>(mip))
              .build(*engine);
      if (!rt) continue;
      temp_targets.push_back(rt);

      const float src_mip =
          (static_cast<float>(mip) /
           static_cast<float>(std::max(kOctProbeMipLevels - 1u, 1u))) *
          static_cast<float>(std::min(spec_levels - 1u, 6u));
      oct_blit_mi_->setParameter("srcCube", spec_cube, cube_sampler);
      oct_blit_mi_->setParameter("mipLevel", src_mip);
      oct_blit_mi_->setParameter("radianceScale", inv_exposure);
      oct_blit_mi_->commit(*engine);
      oct_blit_view_->setViewport(filament::Viewport(0, 0, dim, dim));
      oct_blit_view_->setRenderTarget(rt);
      probe_renderer_->renderStandaloneView(oct_blit_view_);
    }
  }
  probe_view_->setRenderTarget(nullptr);
  oct_blit_view_->setRenderTarget(nullptr);
  scene_->setSkybox(sky_before);

  // Rebind oct_blit_mi_ to the persistent probe_cube_ AFTER draining the
  // standalone blit commands, then destroy temporary targets/cubes.
  engine->flushAndWait();
  if (oct_blit_mi_ && probe_cube_) {
    oct_blit_mi_->setParameter("srcCube", probe_cube_, cube_sampler);
    oct_blit_mi_->commit(*engine);
  }
  for (filament::RenderTarget* rt : temp_targets) engine->destroy(rt);
  for (filament::Texture* cube : temp_cubes) engine->destroy(cube);

  captured_reflection_probes_.assign(probes.begin(), probes.begin() + count);
  RefreshAllGIMaterials();
  return true;
}

void FilamentRenderer::SyncReflectionProbes(filament::Engine* engine,
                                            GameScene& game) {
  if (editor_fast_mode_) return;
  const SceneLighting& lighting = game.GetLighting();
  const RenderSettings settings =
      ApplyPerfDisableFlags(game.GetRenderSettings(), perf_disable_flags_);
  // Legacy LightProbeVolume replaces the whole scene's IBL; skip local probes
  // when a legacy LightProbeVolume is active so they don't double-count.
  if (lighting.probes.placed && lighting.probes.enabled) {
    if (!captured_reflection_probes_.empty()) ClearReflectionProbes();
    return;
  }

  std::vector<ReflectionProbeData> desired;
  if (!lighting.reflection_probes.empty()) {
    desired = lighting.reflection_probes;
  } else if (settings.auto_reflection_probes && gi_active_ &&
             !gi_auto_probes_.empty()) {
    desired.reserve(gi_auto_probes_.size());
    for (const AutoReflectionProbe& ap : gi_auto_probes_) {
      ReflectionProbeData rp;
      rp.position = ap.position;
      rp.bounds_min = ap.bounds_min;
      rp.bounds_max = ap.bounds_max;
      rp.blend_distance = ap.blend_distance;
      rp.intensity = 0.72f;
      rp.capture_size = 128;
      rp.box_projection = true;
      rp.priority = 0;
      rp.enabled = true;
      desired.push_back(rp);
    }
  }

  if (desired.empty() || proxies_.empty()) {
    if (!captured_reflection_probes_.empty()) ClearReflectionProbes();
    return;
  }

  if (desired.size() > kMaxLocalReflectionProbes) {
    std::sort(desired.begin(), desired.end(),
              [&](const ReflectionProbeData& a, const ReflectionProbeData& b) {
                if (a.priority != b.priority) return a.priority > b.priority;
                const glm::vec3 da = a.position - camera_position_;
                const glm::vec3 db = b.position - camera_position_;
                return glm::dot(da, da) < glm::dot(db, db);
              });
    desired.resize(kMaxLocalReflectionProbes);
  }

  bool list_changed = desired.size() != active_reflection_probes_.size();
  for (size_t i = 0; !list_changed && i < desired.size(); i++) {
    const auto& a = desired[i];
    const auto& b = active_reflection_probes_[i];
    if (a.position != b.position || a.bounds_min != b.bounds_min ||
        a.bounds_max != b.bounds_max || a.blend_distance != b.blend_distance ||
        a.intensity != b.intensity || a.box_projection != b.box_projection) {
      list_changed = true;
    }
  }
  if (list_changed) {
    active_reflection_probes_ = desired;
    scene_revision_++;
  }
  if (scene_revision_ != reflection_probes_seen_revision_) {
    reflection_probes_seen_revision_ = scene_revision_;
    reflection_probes_change_frame_ = frame_;
  }

  const bool stale = captured_reflection_probes_.empty() ||
                     reflection_probes_revision_ != scene_revision_;
  const bool settled =
      frame_ >= reflection_probes_change_frame_ + kProbeQuietFrames;
  const bool rested =
      reflection_probes_capture_frame_ == 0 ||
      frame_ >= reflection_probes_capture_frame_ + kProbeMinInterval;
  // Never capture room reflection probes while direct lights are suppressed by
  // a diagnostic view pass (e.g. --debug-view reflections from frame 0), or
  // the probes would bake a pitch-black scene.
  if (stale && settled && rested && debug_view_mode_ == DebugViewMode::kLit) {
    const uint64_t rev = scene_revision_;
    reflection_probes_capture_frame_ = frame_;
    if (CaptureReflectionProbes(engine, active_reflection_probes_,
                                settings.soft_shadows)) {
      reflection_probes_revision_ = rev;
    }
  }
}

void FilamentRenderer::DestroyFlames(filament::Engine* engine) {
  if (!engine) return;
  for (FlameRecord& rec : flame_records_) {
    if (scene_ && rec.in_scene) scene_->remove(rec.renderable);
    if (rec.renderable.getId()) {
      engine->destroy(rec.renderable);
      utils::EntityManager::get().destroy(rec.renderable);
    }
    if (rec.material) {
      garbage_materials_.emplace_back(frame_, rec.material);
    }
  }
  flame_records_.clear();
  flame_values_.clear();
  if (flame_vb_) {
    engine->destroy(flame_vb_);
    flame_vb_ = nullptr;
  }
  if (flame_ib_) {
    engine->destroy(flame_ib_);
    flame_ib_ = nullptr;
  }
}

void FilamentRenderer::SyncFlames(filament::Engine* engine, GameScene& game) {
  const auto& flames = game.GetLighting().flames;
  if (flames.empty()) {
    if (!flame_records_.empty()) {
      for (FlameRecord& rec : flame_records_) {
        if (scene_ && rec.in_scene) scene_->remove(rec.renderable);
        engine->destroy(rec.renderable);
        utils::EntityManager::get().destroy(rec.renderable);
        if (rec.material) garbage_materials_.emplace_back(frame_, rec.material);
      }
      flame_records_.clear();
      flame_values_.clear();
    }
    return;
  }
  if (!unlit_flame_) return;

  // Build shared crossed-quad flame geometry once (2 orthogonal vertical
  // quads spanning x/z in [-0.5, 0.5], y in [0, 1]).
  if (!flame_vb_ || !flame_ib_) {
    struct FlameVert {
      filament::math::float3 pos;
      filament::math::float2 uv;
    };
    static const FlameVert kVerts[8] = {
        {{-0.5f, 0.0f, 0.0f}, {0.0f, 1.0f}},
        {{0.5f, 0.0f, 0.0f}, {1.0f, 1.0f}},
        {{0.5f, 1.0f, 0.0f}, {1.0f, 0.0f}},
        {{-0.5f, 1.0f, 0.0f}, {0.0f, 0.0f}},
        {{0.0f, 0.0f, -0.5f}, {0.0f, 1.0f}},
        {{0.0f, 0.0f, 0.5f}, {1.0f, 1.0f}},
        {{0.0f, 1.0f, 0.5f}, {1.0f, 0.0f}},
        {{0.0f, 1.0f, -0.5f}, {0.0f, 0.0f}},
    };
    static const uint16_t kIdx[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    flame_vb_ =
        filament::VertexBuffer::Builder()
            .vertexCount(8)
            .bufferCount(1)
            .attribute(filament::VertexAttribute::POSITION, 0,
                       filament::VertexBuffer::AttributeType::FLOAT3,
                       offsetof(FlameVert, pos), sizeof(FlameVert))
            .attribute(filament::VertexAttribute::UV0, 0,
                       filament::VertexBuffer::AttributeType::FLOAT2,
                       offsetof(FlameVert, uv), sizeof(FlameVert))
            .build(*engine);
    flame_ib_ = filament::IndexBuffer::Builder()
                    .indexCount(12)
                    .bufferType(filament::IndexBuffer::IndexType::USHORT)
                    .build(*engine);
    if (!flame_vb_ || !flame_ib_) return;
    flame_vb_->setBufferAt(
        *engine, 0,
        {CopyToHeap(kVerts, sizeof(kVerts)), sizeof(kVerts), DeleteUpload});
    flame_ib_->setBuffer(
        *engine, {CopyToHeap(kIdx, sizeof(kIdx)), sizeof(kIdx), DeleteUpload});
  }

  // Resize flame renderable pool to match active FlameEffect count.
  while (flame_records_.size() > flames.size()) {
    FlameRecord rec = flame_records_.back();
    flame_records_.pop_back();
    if (scene_ && rec.in_scene) scene_->remove(rec.renderable);
    engine->destroy(rec.renderable);
    utils::EntityManager::get().destroy(rec.renderable);
    if (rec.material) garbage_materials_.emplace_back(frame_, rec.material);
  }
  while (flame_records_.size() < flames.size()) {
    FlameRecord rec;
    rec.material = unlit_flame_->createInstance();
    rec.renderable = utils::EntityManager::get().create();
    filament::RenderableManager::Builder(1)
        .boundingBox({{0.0f, 0.5f, 0.0f}, {0.6f, 0.6f, 0.6f}})
        .geometry(0, filament::RenderableManager::PrimitiveType::TRIANGLES,
                  flame_vb_, flame_ib_)
        .material(0, rec.material)
        .culling(true)
        .castShadows(false)
        .receiveShadows(false)
        .build(*engine, rec.renderable);
    scene_->addEntity(rec.renderable);
    rec.in_scene = true;
    flame_records_.push_back(rec);
  }

  auto& transforms = engine->getTransformManager();
  const float elapsed = static_cast<float>(Time::GetTime());
  for (size_t i = 0; i < flames.size(); i++) {
    const FlameEffectData& f = flames[i];
    FlameRecord& rec = flame_records_[i];
    glm::mat4 world = glm::translate(glm::mat4(1.0f), f.position);
    if (f.billboard) {
      const glm::vec3 to_cam = camera_position_ - f.position;
      const float yaw = std::atan2(to_cam.x, to_cam.z);
      world = glm::rotate(world, yaw, glm::vec3(0.0f, 1.0f, 0.0f));
    }
    world = glm::scale(world, f.size);
    transforms.setTransform(transforms.getInstance(rec.renderable),
                            ToFilament(world));
    const glm::vec3 core_lin = SrgbToLinear(f.color_core);
    const glm::vec3 edge_lin = SrgbToLinear(f.color_edge);
    rec.material->setParameter(
        "colorCore", filament::math::float4{core_lin.r, core_lin.g, core_lin.b, 1.0f});
    rec.material->setParameter(
        "colorEdge", filament::math::float4{edge_lin.r, edge_lin.g, edge_lin.b, 1.0f});
    // Unlit additive writes direct pre-exposed HDR luminance (calibrated near
    // Filament's Sunny-16 camera exposure so intensity ~6 glows naturally in
    // bloom without saturating to pure white everywhere).
    rec.material->setParameter(
        "flameParams",
        filament::math::float4{elapsed * f.speed, f.intensity, f.ember_density,
                               f.seed});
  }
  flame_values_ = flames;
}

RenderHost::RenderStats FilamentRenderer::GetStats() const {
  RenderHost::RenderStats stats;
  stats.proxies = static_cast<uint32_t>(proxies_.size());
  stats.meshes = static_cast<uint32_t>(meshes_.size());
  stats.textures = static_cast<uint32_t>(textures_.size());
  stats.probe_captures = probe_captures_;
  stats.shadowed_point_lights = active_shadowed_point_lights_;
  stats.shadow_layers = active_shadow_layers_;
  stats.reflection_probes =
      static_cast<uint32_t>(active_reflection_probes_.size());
  stats.gi_probes = gi_active_ ? gi_nz_ : 0u;
  stats.has_probe = probe_light_ != nullptr;
  for (const auto& [entity, record] : proxies_) {
    stats.meshes += static_cast<uint32_t>(record.owned_vertex_buffers.size());
    if (!record.visible) continue;
    for (const auto& draw : record.draws) {
      if (draw.in_scene) {
        stats.draw_calls++;
        if (draw.material &&
            (draw.material->getMaterial() == lit_opaque_ssr_[0] ||
             draw.material->getMaterial() == lit_opaque_ssr_[1])) {
          stats.ssr_materials++;
        }
      }
    }
  }
  return stats;
}

void FilamentRenderer::DestroyLights(filament::Engine* engine) {
  if (sun_.getId()) {
    if (scene_) scene_->remove(sun_);
    engine->destroy(sun_);
    utils::EntityManager::get().destroy(sun_);
    sun_ = {};
  }
  for (utils::Entity point : points_) {
    if (scene_) scene_->remove(point);
    engine->destroy(point);
    utils::EntityManager::get().destroy(point);
  }
  points_.clear();
  point_values_.clear();
  point_shadow_flags_.clear();
  point_shadow_sizes_.clear();
  for (utils::Entity area : areas_) {
    if (scene_) scene_->remove(area);
    engine->destroy(area);
    utils::EntityManager::get().destroy(area);
  }
  areas_.clear();
  area_values_.clear();
  if (scene_) {
    scene_->setSkybox(nullptr);
    scene_->setIndirectLight(nullptr);
  }
  if (panorama_sky_) {
    engine->destroy(panorama_sky_);
    panorama_sky_ = nullptr;
  }
  if (ambient_) {
    engine->destroy(ambient_);
    ambient_ = nullptr;
  }
  if (sky_cube_) {
    engine->destroy(sky_cube_);
    sky_cube_ = nullptr;
  }
  if (ibl_reflections_) {
    engine->destroy(ibl_reflections_);
    ibl_reflections_ = nullptr;
  }
  if (ibl_irradiance_) {
    engine->destroy(ibl_irradiance_);
    ibl_irradiance_ = nullptr;
  }
  skybox_path_.clear();
  skybox_synced_ = false;
  has_panorama_ibl_ = false;
  procedural_sky_active_ = false;
  procedural_sky_sun_dir_ = glm::vec3(0.0f);
  procedural_sky_sun_color_ = glm::vec3(0.0f);
  env_intensity_ = 0.0f;
  skybox_rotation_ = 0.0f;
  ambient_sky_ = glm::vec3(-1.0f);
  ambient_ground_ = glm::vec3(-1.0f);
}

}  // namespace Mercury::fil
