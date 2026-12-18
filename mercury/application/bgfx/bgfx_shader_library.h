// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_SHADER_LIBRARY_H
#define MERCURY_APPLICATION_BGFX_SHADER_LIBRARY_H

#include <bgfx/bgfx.h>

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Mercury::gfx {

// Centralized uniform & sampler handles shared across all render passes.
struct ShaderUniforms {
  bgfx::UniformHandle prev_view_proj = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle shadow_view_proj = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle shadow_cascades = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle local_shadow_view_proj = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle local_shadow_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle local_shadow_atlas = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle point_light_shadow = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle sun_shape = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle flame_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle flame_core = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle flame_edge = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_local_shadow_depth = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_sun_shadow_depth = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle shadow_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle camera_pos = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle clip_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle sun_dir = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle sun_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle ambient_sky = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle ambient_ground = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle exposure_params0 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle exposure_params1 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_exposure = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle ssgi_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle lens_params0 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle lens_params1 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle lut_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle grade_shadows = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle grade_midtones = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle grade_highlights = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_lut = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle fog_limits = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle fog_camera = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_guide = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_ssgi = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle gi_origin = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle gi_cells = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle gi_atlas = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle gi_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle probe_box_min = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle probe_box_max = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle probe_center = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle refl_center = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle refl_box_min = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle refl_box_max = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle refl_luma = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle fog_params0 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle fog_params1 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle fog_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle light_counts = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle screen_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle taa_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle post_params0 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle post_params1 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle post_params2 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle ao_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle ssr_params = BGFX_INVALID_HANDLE;

  bgfx::UniformHandle mat_base_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle mat_uv_transform = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle mat_pbr_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle mat_emissive = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle mat_transmission = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle mat_layer = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle mat_transmission_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle outline_color = BGFX_INVALID_HANDLE;

  bgfx::UniformHandle point_light_pos_range = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle point_light_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle area_light_pos_range = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle area_light_right = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle area_light_up = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle area_light_color = BGFX_INVALID_HANDLE;

  bgfx::UniformHandle gtao_params = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle motion = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle cull_planes = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle cull_config = BGFX_INVALID_HANDLE;

  // Samplers
  bgfx::UniformHandle s_tex_base_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_normal = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_orm = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_emissive = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_gi_grid = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_refraction = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_shadow_atlas = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_local_shadow = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_ibl_irradiance = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_ibl_prefilter = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_brdf_lut = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_tex_reflections = BGFX_INVALID_HANDLE;

  bgfx::UniformHandle s_gbuffer0 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_gbuffer1 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_gbuffer3 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_gbuffer2 = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_depth = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_gtao = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_contact_shadow = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_ssr = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_volumetric_fog = BGFX_INVALID_HANDLE;

  bgfx::UniformHandle s_cluster_grid = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_cluster_indices = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_light_data = BGFX_INVALID_HANDLE;

  bgfx::UniformHandle s_color = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_history = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_velocity = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_bloom = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_bloom_prev = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_gtao_raw = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_froxel_in = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_src_depth = BGFX_INVALID_HANDLE;
  bgfx::UniformHandle s_hiz_pyramid = BGFX_INVALID_HANDLE;
};

// Loads compiled .shbin shaders from os::EngineMaterialDir() (disk or VFS)
// and manages all BGFX ProgramHandles and shared ShaderUniforms.
class BgfxShaderLibrary {
 public:
  BgfxShaderLibrary() = default;
  ~BgfxShaderLibrary();

  bool Init();
  void Shutdown();

  bgfx::ProgramHandle GetProgram(const char* vs_name, const char* fs_name);
  bgfx::ProgramHandle GetComputeProgram(const char* cs_name);

  // Atomically reloads a compiled .shbin shader by base name (e.g.
  // "fs_deferred") and recreates any cached programs referencing it. Leaves
  // existing working handles intact if the new file fails to read or compile.
  bool ReloadShader(const char* name);

  const ShaderUniforms& Uniforms() const { return uniforms_; }
  bool IsWebGlBackend() const {
    return bgfx::getRendererType() == bgfx::RendererType::OpenGLES;
  }

 private:
  bgfx::ShaderHandle LoadShader(const char* name);
  const char* BackendSuffix() const;

  struct StringHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
    size_t operator()(const std::string& s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
    size_t operator()(const char* s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
  };

  bool initialized_ = false;
  ShaderUniforms uniforms_;
  std::unordered_map<std::string, bgfx::ShaderHandle, StringHash,
                     std::equal_to<>>
      shaders_;
  std::unordered_map<std::string, bgfx::ProgramHandle, StringHash,
                     std::equal_to<>>
      programs_;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_SHADER_LIBRARY_H
