// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_RENDER_PIPELINE_H
#define MERCURY_APPLICATION_BGFX_RENDER_PIPELINE_H

#include <bgfx/bgfx.h>

#include <cstdint>
#include <functional>
#include <glm/glm.hpp>

#include "application/bgfx/bgfx_resource_cache.h"
#include "application/bgfx/bgfx_scene_renderer.h"
#include "application/bgfx/bgfx_shader_library.h"
#include "application/render_hooks.h"
#include "scene/scene.h"

namespace Mercury::gfx {

struct PipelineFrameInput {
  BgfxSceneRenderer& scene;
  BgfxShaderLibrary& shaders;
  BgfxResourceCache& resources;
  const RenderCamera& camera;
  RenderSettings& settings;
  glm::mat4 prev_view_proj{1.0f};
  glm::vec2 taa_jitter_ndc{0.0f};
  uint32_t width = 0;
  uint32_t height = 0;
  bgfx::ViewId base_view = 68;
  bool editor_fast_mode = false;
  bool enable_taa_velocity = false;
  uint64_t frame_index = 0;
  bool is_main_view = false;
  std::function<void(RenderPassEvent, RenderContext&)> invoke_hooks;
};

struct PipelineOutput {
  bgfx::TextureHandle hdr_color = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle depth = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle velocity = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle hdr_fb = BGFX_INVALID_HANDLE;
  uint32_t draw_calls = 0;
  uint32_t culled_draws = 0;
  uint32_t instanced_batches = 0;
};

// Shared render-target set & pass helpers reused by Deferred and Forward+.
struct SharedPipelineTargets {
  uint32_t width = 0;
  uint32_t height = 0;
  bool has_velocity = false;
  bool has_clustered = false;
  bool has_ao = false;
  bool ao_full_res = false;

  bgfx::TextureHandle hdr_color = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle depth = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle velocity = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle refraction_copy = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle refraction_fb = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle hdr_fb = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle depth_vel_fb = BGFX_INVALID_HANDLE;

  bgfx::TextureHandle cluster_grid = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle cluster_indices = BGFX_INVALID_HANDLE;

  bgfx::TextureHandle gtao_raw = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle gtao = BGFX_INVALID_HANDLE;

  void Ensure(uint32_t w, uint32_t h, bool need_velocity, bool need_clustered,
              bool need_ao, bool ao_at_full_res);
  void Destroy();
};

class IRenderPipeline {
 public:
  virtual ~IRenderPipeline() = default;
  virtual RenderPipelineType Type() const = 0;
  virtual bool Init(BgfxShaderLibrary& shaders,
                    BgfxResourceCache& resources) = 0;
  virtual void Shutdown() = 0;
  virtual PipelineOutput Execute(const PipelineFrameInput& input) = 0;
};

// Shared helpers used by both DeferredPipeline and ForwardPlusPipeline.
namespace pipeline_helpers {

void DispatchClusteredLightCulling(bgfx::ViewId view,
                                   const PipelineFrameInput& input,
                                   SharedPipelineTargets& targets);

// Whether this view gets ambient occlusion, which needs compute.
bool WantsAmbientOcclusion(const PipelineFrameInput& input);

// Ambient occlusion from the prepass depth into `targets.gtao`, on two views.
// Reads G-buffer normals when given, or works them out from the depth.
void DispatchGtao(bgfx::ViewId trace_view, bgfx::ViewId denoise_view,
                  const PipelineFrameInput& input,
                  SharedPipelineTargets& targets, const glm::mat4& api_proj,
                  bgfx::TextureHandle normals);

// A color target with a full mip chain, filled by CopyWithMips.
void CreateMippedCopyTarget(uint32_t w, uint32_t h, bgfx::TextureHandle& tex,
                            bgfx::FrameBufferHandle& fb);
void CopyWithMips(bgfx::ViewId view, const char* name,
                  const PipelineFrameInput& input, bgfx::FrameBufferHandle dst,
                  bgfx::TextureHandle src);

void RenderPrepass(bgfx::ViewId view, const PipelineFrameInput& input,
                   const CulledRenderLists& lists,
                   SharedPipelineTargets& targets, const glm::mat4& api_proj,
                   uint32_t& draw_calls);

void RenderSkyboxAndTransparents(
    bgfx::ViewId sky_view, bgfx::ViewId copy_view, bgfx::ViewId trans_view,
    bgfx::ViewId outline_view, const PipelineFrameInput& input,
    const CulledRenderLists& lists, SharedPipelineTargets& targets,
    const glm::mat4& api_proj, uint32_t& draw_calls,
    bgfx::TextureHandle sky_fog = BGFX_INVALID_HANDLE);

uint32_t PackLinearClearColor(const glm::vec4& srgb_bg);

}  // namespace pipeline_helpers

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_RENDER_PIPELINE_H
