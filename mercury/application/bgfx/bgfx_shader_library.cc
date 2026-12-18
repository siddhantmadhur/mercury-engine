// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/bgfx_shader_library.h"

#include <cstring>
#include <vector>

#include "debugger/debugger.h"
#include "os/filesystem.h"

namespace Mercury::gfx {

namespace {

void DestroyUniform(bgfx::UniformHandle& h) {
  if (bgfx::isValid(h)) {
    bgfx::destroy(h);
    h = BGFX_INVALID_HANDLE;
  }
}

}  // namespace

BgfxShaderLibrary::~BgfxShaderLibrary() { Shutdown(); }

const char* BgfxShaderLibrary::BackendSuffix() const {
  switch (bgfx::getRendererType()) {
    case bgfx::RendererType::Metal:
      return ".mtl.shbin";
    case bgfx::RendererType::Vulkan:
      return ".spv.shbin";
    case bgfx::RendererType::OpenGLES:
      return ".essl.shbin";
    default:
      return ".mtl.shbin";
  }
}

bool BgfxShaderLibrary::Init() {
  if (initialized_) return true;

  auto vec4_u = [](const char* name, uint16_t n = 1) {
    return bgfx::createUniform(name, bgfx::UniformType::Vec4, n);
  };
  auto mat4_u = [](const char* name, uint16_t n = 1) {
    return bgfx::createUniform(name, bgfx::UniformType::Mat4, n);
  };
  auto samp_u = [](const char* name) {
    return bgfx::createUniform(name, bgfx::UniformType::Sampler, 1);
  };

#if defined(__EMSCRIPTEN__)
  constexpr uint16_t kMaxPointLights = 16;
  constexpr uint16_t kMaxAreaLights = 4;
#else
  const uint16_t kMaxPointLights =
      IsWebGlBackend() ? uint16_t{16} : uint16_t{64};
  const uint16_t kMaxAreaLights = IsWebGlBackend() ? uint16_t{4} : uint16_t{8};
#endif

  uniforms_.prev_view_proj = mat4_u("u_prevViewProj");
  uniforms_.shadow_view_proj = mat4_u("u_shadowViewProj", 4);
  uniforms_.shadow_cascades = vec4_u("u_shadowCascades", 4);
  uniforms_.local_shadow_view_proj = mat4_u("u_localShadowViewProj", 8);
  uniforms_.local_shadow_params = vec4_u("u_localShadowParams", 8);
  uniforms_.local_shadow_atlas = vec4_u("u_localShadowAtlas");
  uniforms_.point_light_shadow = vec4_u("u_pointLightShadow", kMaxPointLights);
  uniforms_.sun_shape = vec4_u("u_sunShape");
  uniforms_.flame_params = vec4_u("u_flameParams");
  uniforms_.flame_core = vec4_u("u_flameCore");
  uniforms_.flame_edge = vec4_u("u_flameEdge");
  uniforms_.s_local_shadow_depth = samp_u("s_localShadowDepth");
  uniforms_.s_sun_shadow_depth = samp_u("s_sunShadowDepth");
  uniforms_.shadow_params = vec4_u("u_shadowParams");
  uniforms_.camera_pos = vec4_u("u_cameraPos");
  uniforms_.clip_params = vec4_u("u_clipParams");
  uniforms_.sun_dir = vec4_u("u_sunDir");
  uniforms_.sun_color = vec4_u("u_sunColor");
  uniforms_.ambient_sky = vec4_u("u_ambientSky");
  uniforms_.ambient_ground = vec4_u("u_ambientGround");
  uniforms_.exposure_params0 = vec4_u("u_exposureParams0");
  uniforms_.exposure_params1 = vec4_u("u_exposureParams1");
  uniforms_.s_exposure = samp_u("s_exposure");
  uniforms_.ssgi_params = vec4_u("u_ssgiParams");
  uniforms_.lens_params0 = vec4_u("u_lensParams0");
  uniforms_.lens_params1 = vec4_u("u_lensParams1");
  uniforms_.lut_params = vec4_u("u_lutParams");
  uniforms_.grade_shadows = vec4_u("u_gradeShadows");
  uniforms_.grade_midtones = vec4_u("u_gradeMidtones");
  uniforms_.grade_highlights = vec4_u("u_gradeHighlights");
  uniforms_.s_lut = samp_u("s_lut");
  uniforms_.fog_limits = vec4_u("u_fogLimits");
  uniforms_.fog_camera = vec4_u("u_fogCamera");
  uniforms_.s_guide = samp_u("s_guide");
  uniforms_.s_ssgi = samp_u("s_ssgi");
  uniforms_.gi_origin = vec4_u("u_giOrigin");
  uniforms_.gi_cells = vec4_u("u_giCells");
  uniforms_.gi_atlas = vec4_u("u_giAtlas");
  uniforms_.gi_params = vec4_u("u_giParams");
  uniforms_.probe_box_min = vec4_u("u_probeBoxMin");
  uniforms_.probe_box_max = vec4_u("u_probeBoxMax");
  uniforms_.probe_center = vec4_u("u_probeCenter");
  uniforms_.refl_center = vec4_u("u_reflCenter", 16);
  uniforms_.refl_box_min = vec4_u("u_reflBoxMin", 16);
  uniforms_.refl_box_max = vec4_u("u_reflBoxMax", 16);
  uniforms_.refl_luma = vec4_u("u_reflLuma", 32);
  uniforms_.fog_params0 = vec4_u("u_fogParams0");
  uniforms_.fog_params1 = vec4_u("u_fogParams1");
  uniforms_.fog_color = vec4_u("u_fogColor");
  uniforms_.light_counts = vec4_u("u_lightCounts");
  uniforms_.screen_params = vec4_u("u_screenParams");
  uniforms_.taa_params = vec4_u("u_taaParams");
  uniforms_.post_params0 = vec4_u("u_postParams0");
  uniforms_.post_params1 = vec4_u("u_postParams1");
  uniforms_.post_params2 = vec4_u("u_postParams2");
  uniforms_.ao_params = vec4_u("u_aoParams");
  uniforms_.ssr_params = vec4_u("u_ssrParams");

  uniforms_.mat_base_color = vec4_u("u_matBaseColor");
  uniforms_.mat_uv_transform = vec4_u("u_matUvTransform");
  uniforms_.mat_pbr_params = vec4_u("u_matPbrParams");
  uniforms_.mat_emissive = vec4_u("u_matEmissive");
  uniforms_.mat_transmission = vec4_u("u_matTransmission");
  uniforms_.mat_layer = vec4_u("u_matLayer");
  uniforms_.mat_transmission_color = vec4_u("u_matTransmissionColor");
  uniforms_.outline_color = vec4_u("u_outlineColor");

  uniforms_.point_light_pos_range =
      vec4_u("u_pointLightPosRange", kMaxPointLights);
  uniforms_.point_light_color = vec4_u("u_pointLightColor", kMaxPointLights);
  uniforms_.area_light_pos_range =
      vec4_u("u_areaLightPosRange", kMaxAreaLights);
  uniforms_.area_light_right = vec4_u("u_areaLightRight", kMaxAreaLights);
  uniforms_.area_light_up = vec4_u("u_areaLightUp", kMaxAreaLights);
  uniforms_.area_light_color = vec4_u("u_areaLightColor", kMaxAreaLights);

  uniforms_.gtao_params = vec4_u("u_gtaoParams");
  uniforms_.motion = mat4_u("u_motion");
  uniforms_.cull_planes = vec4_u("u_cullPlanes", 6);
  uniforms_.cull_config = vec4_u("u_cullConfig");

  uniforms_.s_tex_base_color = samp_u("s_texBaseColor");
  uniforms_.s_tex_normal = samp_u("s_texNormal");
  uniforms_.s_tex_orm = samp_u("s_texOrm");
  uniforms_.s_tex_emissive = samp_u("s_texEmissive");
  uniforms_.s_tex_gi_grid = samp_u("s_texGiGrid");
  uniforms_.s_tex_refraction = samp_u("s_texRefraction");
  uniforms_.s_tex_shadow_atlas = samp_u("s_texShadowAtlas");
  uniforms_.s_tex_local_shadow = samp_u("s_texLocalShadow");
  uniforms_.s_tex_ibl_irradiance = samp_u("s_texIblIrradiance");
  uniforms_.s_tex_ibl_prefilter = samp_u("s_texIblPrefilter");
  uniforms_.s_tex_brdf_lut = samp_u("s_texBrdfLut");
  uniforms_.s_tex_reflections = samp_u("s_texReflections");

  uniforms_.s_gbuffer0 = samp_u("s_gbuffer0");
  uniforms_.s_gbuffer1 = samp_u("s_gbuffer1");
  uniforms_.s_gbuffer3 = samp_u("s_gbuffer3");
  uniforms_.s_gbuffer2 = samp_u("s_gbuffer2");
  uniforms_.s_depth = samp_u("s_depth");
  uniforms_.s_gtao = samp_u("s_gtao");
  uniforms_.s_contact_shadow = samp_u("s_contactShadow");
  uniforms_.s_ssr = samp_u("s_ssr");
  uniforms_.s_volumetric_fog = samp_u("s_volumetricFog");

  uniforms_.s_cluster_grid = samp_u("s_clusterGrid");
  uniforms_.s_cluster_indices = samp_u("s_clusterIndices");
  uniforms_.s_light_data = samp_u("s_lightData");

  uniforms_.s_color = samp_u("s_color");
  uniforms_.s_history = samp_u("s_history");
  uniforms_.s_velocity = samp_u("s_velocity");
  uniforms_.s_bloom = samp_u("s_bloom");
  uniforms_.s_bloom_prev = samp_u("s_bloomPrev");
  uniforms_.s_gtao_raw = samp_u("s_gtaoRaw");
  uniforms_.s_froxel_in = samp_u("s_froxelIn");
  uniforms_.s_src_depth = samp_u("s_srcDepth");
  uniforms_.s_hiz_pyramid = samp_u("s_hizPyramid");

  initialized_ = true;
  return true;
}

void BgfxShaderLibrary::Shutdown() {
  if (!initialized_) return;
  for (auto& [key, prog] : programs_) {
    if (bgfx::isValid(prog)) bgfx::destroy(prog);
  }
  programs_.clear();
  for (auto& [key, sh] : shaders_) {
    if (bgfx::isValid(sh)) bgfx::destroy(sh);
  }
  shaders_.clear();

  DestroyUniform(uniforms_.prev_view_proj);
  DestroyUniform(uniforms_.shadow_view_proj);
  DestroyUniform(uniforms_.shadow_cascades);
  DestroyUniform(uniforms_.local_shadow_view_proj);
  DestroyUniform(uniforms_.local_shadow_params);
  DestroyUniform(uniforms_.local_shadow_atlas);
  DestroyUniform(uniforms_.point_light_shadow);
  DestroyUniform(uniforms_.sun_shape);
  DestroyUniform(uniforms_.flame_params);
  DestroyUniform(uniforms_.flame_core);
  DestroyUniform(uniforms_.flame_edge);
  DestroyUniform(uniforms_.s_local_shadow_depth);
  DestroyUniform(uniforms_.s_sun_shadow_depth);
  DestroyUniform(uniforms_.shadow_params);
  DestroyUniform(uniforms_.camera_pos);
  DestroyUniform(uniforms_.clip_params);
  DestroyUniform(uniforms_.sun_dir);
  DestroyUniform(uniforms_.sun_color);
  DestroyUniform(uniforms_.ambient_sky);
  DestroyUniform(uniforms_.ambient_ground);
  DestroyUniform(uniforms_.exposure_params0);
  DestroyUniform(uniforms_.exposure_params1);
  DestroyUniform(uniforms_.s_exposure);
  DestroyUniform(uniforms_.ssgi_params);
  DestroyUniform(uniforms_.lens_params0);
  DestroyUniform(uniforms_.lens_params1);
  DestroyUniform(uniforms_.lut_params);
  DestroyUniform(uniforms_.grade_shadows);
  DestroyUniform(uniforms_.grade_midtones);
  DestroyUniform(uniforms_.grade_highlights);
  DestroyUniform(uniforms_.s_lut);
  DestroyUniform(uniforms_.fog_limits);
  DestroyUniform(uniforms_.fog_camera);
  DestroyUniform(uniforms_.s_guide);
  DestroyUniform(uniforms_.s_ssgi);
  DestroyUniform(uniforms_.gi_origin);
  DestroyUniform(uniforms_.gi_cells);
  DestroyUniform(uniforms_.gi_atlas);
  DestroyUniform(uniforms_.gi_params);
  DestroyUniform(uniforms_.probe_box_min);
  DestroyUniform(uniforms_.probe_box_max);
  DestroyUniform(uniforms_.probe_center);
  DestroyUniform(uniforms_.refl_center);
  DestroyUniform(uniforms_.refl_box_min);
  DestroyUniform(uniforms_.refl_box_max);
  DestroyUniform(uniforms_.refl_luma);
  DestroyUniform(uniforms_.fog_params0);
  DestroyUniform(uniforms_.fog_params1);
  DestroyUniform(uniforms_.fog_color);
  DestroyUniform(uniforms_.light_counts);
  DestroyUniform(uniforms_.screen_params);
  DestroyUniform(uniforms_.taa_params);
  DestroyUniform(uniforms_.post_params0);
  DestroyUniform(uniforms_.post_params1);
  DestroyUniform(uniforms_.post_params2);
  DestroyUniform(uniforms_.ao_params);
  DestroyUniform(uniforms_.ssr_params);
  DestroyUniform(uniforms_.mat_base_color);
  DestroyUniform(uniforms_.mat_uv_transform);
  DestroyUniform(uniforms_.mat_pbr_params);
  DestroyUniform(uniforms_.mat_emissive);
  DestroyUniform(uniforms_.mat_transmission);
  DestroyUniform(uniforms_.mat_layer);
  DestroyUniform(uniforms_.mat_transmission_color);
  DestroyUniform(uniforms_.outline_color);
  DestroyUniform(uniforms_.point_light_pos_range);
  DestroyUniform(uniforms_.point_light_color);
  DestroyUniform(uniforms_.area_light_pos_range);
  DestroyUniform(uniforms_.area_light_right);
  DestroyUniform(uniforms_.area_light_up);
  DestroyUniform(uniforms_.area_light_color);
  DestroyUniform(uniforms_.gtao_params);
  DestroyUniform(uniforms_.motion);
  DestroyUniform(uniforms_.cull_planes);
  DestroyUniform(uniforms_.cull_config);

  DestroyUniform(uniforms_.s_tex_base_color);
  DestroyUniform(uniforms_.s_tex_normal);
  DestroyUniform(uniforms_.s_tex_orm);
  DestroyUniform(uniforms_.s_tex_emissive);
  DestroyUniform(uniforms_.s_tex_gi_grid);
  DestroyUniform(uniforms_.s_tex_refraction);
  DestroyUniform(uniforms_.s_tex_shadow_atlas);
  DestroyUniform(uniforms_.s_tex_local_shadow);
  DestroyUniform(uniforms_.s_tex_ibl_irradiance);
  DestroyUniform(uniforms_.s_tex_ibl_prefilter);
  DestroyUniform(uniforms_.s_tex_brdf_lut);
  DestroyUniform(uniforms_.s_tex_reflections);
  DestroyUniform(uniforms_.s_gbuffer0);
  DestroyUniform(uniforms_.s_gbuffer1);
  DestroyUniform(uniforms_.s_gbuffer3);
  DestroyUniform(uniforms_.s_gbuffer2);
  DestroyUniform(uniforms_.s_depth);
  DestroyUniform(uniforms_.s_gtao);
  DestroyUniform(uniforms_.s_contact_shadow);
  DestroyUniform(uniforms_.s_ssr);
  DestroyUniform(uniforms_.s_volumetric_fog);
  DestroyUniform(uniforms_.s_cluster_grid);
  DestroyUniform(uniforms_.s_cluster_indices);
  DestroyUniform(uniforms_.s_light_data);
  DestroyUniform(uniforms_.s_color);
  DestroyUniform(uniforms_.s_history);
  DestroyUniform(uniforms_.s_velocity);
  DestroyUniform(uniforms_.s_bloom);
  DestroyUniform(uniforms_.s_bloom_prev);
  DestroyUniform(uniforms_.s_gtao_raw);
  DestroyUniform(uniforms_.s_froxel_in);
  DestroyUniform(uniforms_.s_src_depth);
  DestroyUniform(uniforms_.s_hiz_pyramid);

  initialized_ = false;
}

bgfx::ShaderHandle BgfxShaderLibrary::LoadShader(const char* name) {
  if (!name) return BGFX_INVALID_HANDLE;
  auto it = shaders_.find(std::string_view(name));
  if (it != shaders_.end()) return it->second;

  if (bgfx::getRendererType() == bgfx::RendererType::Noop) {
    return BGFX_INVALID_HANDLE;
  }

  const fs::path shader_path =
      os::EngineMaterialDir() / (std::string(name) + BackendSuffix());
  const auto bytes = os::ReadBytes(shader_path);
  if (!bytes || bytes->empty()) {
    PDebug::error("BgfxShaderLibrary: failed to read shader {}",
                  shader_path.string());
    shaders_[name] = BGFX_INVALID_HANDLE;
    return BGFX_INVALID_HANDLE;
  }

  const bgfx::Memory* mem =
      bgfx::copy(bytes->data(), static_cast<uint32_t>(bytes->size()));
  bgfx::ShaderHandle sh = bgfx::createShader(mem);
  if (bgfx::isValid(sh)) {
    bgfx::setName(sh, name);
  } else {
    PDebug::error("BgfxShaderLibrary: bgfx::createShader failed for {}", name);
  }
  shaders_[name] = sh;
  return sh;
}

bgfx::ProgramHandle BgfxShaderLibrary::GetProgram(const char* vs_name,
                                                  const char* fs_name) {
  if (!vs_name || !fs_name) return BGFX_INVALID_HANDLE;
  const size_t vlen = std::strlen(vs_name);
  const size_t flen = std::strlen(fs_name);
  char stack_key[192];
  std::string heap_key;
  std::string_view key_sv;
  if (vlen + 1 + flen <= sizeof(stack_key)) {
    std::memcpy(stack_key, vs_name, vlen);
    stack_key[vlen] = '|';
    std::memcpy(stack_key + vlen + 1, fs_name, flen);
    key_sv = std::string_view(stack_key, vlen + 1 + flen);
  } else {
    heap_key.reserve(vlen + 1 + flen);
    heap_key.append(vs_name, vlen);
    heap_key.push_back('|');
    heap_key.append(fs_name, flen);
    key_sv = heap_key;
  }
  auto it = programs_.find(key_sv);
  if (it != programs_.end()) return it->second;

  bgfx::ShaderHandle vsh = LoadShader(vs_name);
  bgfx::ShaderHandle fsh = LoadShader(fs_name);
  if (!bgfx::isValid(vsh) || !bgfx::isValid(fsh)) {
    programs_.emplace(std::string(key_sv),
                      bgfx::ProgramHandle(BGFX_INVALID_HANDLE));
    return BGFX_INVALID_HANDLE;
  }
  bgfx::ProgramHandle prog = bgfx::createProgram(vsh, fsh, false);
  programs_.emplace(std::string(key_sv), prog);
  return prog;
}

bgfx::ProgramHandle BgfxShaderLibrary::GetComputeProgram(const char* cs_name) {
  if (!cs_name) return BGFX_INVALID_HANDLE;
  if ((bgfx::getCaps()->supported & BGFX_CAPS_COMPUTE) == 0) {
    return BGFX_INVALID_HANDLE;
  }
  const size_t clen = std::strlen(cs_name);
  char stack_key[192];
  std::string heap_key;
  std::string_view key_sv;
  if (3 + clen <= sizeof(stack_key)) {
    std::memcpy(stack_key, "CS|", 3);
    std::memcpy(stack_key + 3, cs_name, clen);
    key_sv = std::string_view(stack_key, 3 + clen);
  } else {
    heap_key.reserve(3 + clen);
    heap_key.append("CS|", 3);
    heap_key.append(cs_name, clen);
    key_sv = heap_key;
  }
  auto it = programs_.find(key_sv);
  if (it != programs_.end()) return it->second;

  bgfx::ShaderHandle csh = LoadShader(cs_name);
  if (!bgfx::isValid(csh)) {
    programs_.emplace(std::string(key_sv),
                      bgfx::ProgramHandle(BGFX_INVALID_HANDLE));
    return BGFX_INVALID_HANDLE;
  }
  bgfx::ProgramHandle prog = bgfx::createProgram(csh, false);
  programs_.emplace(std::string(key_sv), prog);
  return prog;
}

bool BgfxShaderLibrary::ReloadShader(const char* name) {
  if (!initialized_ || !name || !*name) return false;
  if (bgfx::getRendererType() == bgfx::RendererType::Noop) return false;

  const fs::path shader_path =
      os::EngineMaterialDir() / (std::string(name) + BackendSuffix());
  const auto bytes = os::ReadBytes(shader_path);
  if (!bytes || bytes->empty()) {
    PDebug::error("BgfxShaderLibrary::ReloadShader: failed to read {}",
                  shader_path.string());
    return false;
  }

  const bgfx::Memory* mem =
      bgfx::copy(bytes->data(), static_cast<uint32_t>(bytes->size()));
  bgfx::ShaderHandle fresh = bgfx::createShader(mem);
  if (!bgfx::isValid(fresh)) {
    PDebug::error(
        "BgfxShaderLibrary::ReloadShader: createShader failed for {}; keeping "
        "previous shader",
        name);
    return false;
  }
  bgfx::setName(fresh, name);

  auto sh_it = shaders_.find(name);
  const bgfx::ShaderHandle old_sh =
      sh_it != shaders_.end() ? sh_it->second
                              : bgfx::ShaderHandle(BGFX_INVALID_HANDLE);
  shaders_[name] = fresh;

  // Rebuild every cached program that references `name`.
  const std::string target(name);
  for (auto& [key, prog] : programs_) {
    if (key.starts_with("CS|")) {
      if (key.substr(3) != target) continue;
      bgfx::ProgramHandle new_prog = bgfx::createProgram(fresh, false);
      if (bgfx::isValid(new_prog)) {
        if (bgfx::isValid(prog)) bgfx::destroy(prog);
        prog = new_prog;
      }
      continue;
    }
    const size_t sep = key.find('|');
    if (sep == std::string::npos) continue;
    const std::string vs = key.substr(0, sep);
    const std::string fs = key.substr(sep + 1);
    if (vs != target && fs != target) continue;
    auto vs_it = shaders_.find(vs);
    auto fs_it = shaders_.find(fs);
    if (vs_it == shaders_.end() || fs_it == shaders_.end()) continue;
    if (!bgfx::isValid(vs_it->second) || !bgfx::isValid(fs_it->second)) {
      continue;
    }
    bgfx::ProgramHandle new_prog =
        bgfx::createProgram(vs_it->second, fs_it->second, false);
    if (bgfx::isValid(new_prog)) {
      if (bgfx::isValid(prog)) bgfx::destroy(prog);
      prog = new_prog;
    }
  }

  if (bgfx::isValid(old_sh)) {
    bgfx::destroy(old_sh);
  }
  return true;
}

}  // namespace Mercury::gfx
