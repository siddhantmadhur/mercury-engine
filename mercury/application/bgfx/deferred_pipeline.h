// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_DEFERRED_PIPELINE_H
#define MERCURY_APPLICATION_BGFX_DEFERRED_PIPELINE_H

#include <array>
#include <cstdint>
#include <vector>

#include "application/bgfx/render_pipeline.h"

namespace Mercury::gfx {

// Flagship desktop high-FPS Deferred Shading + Forward Transparents pipeline.
// Implements Reverse-Z Z-Prepass + Velocity, Hi-Z GPU occlusion & frustum
// culling, compact 3-RT G-Buffer, half-res GTAO + bilateral denoise, contact
// shadows, optional Hi-Z SSR, froxel volumetric fog, clustered PBR lighting,
// skybox, and shared forward transparents.
class DeferredPipeline final : public IRenderPipeline {
 public:
  // Number of contiguous ViewIds consumed by Execute() starting at base_view.
  static constexpr uint16_t kViewCount = 24;
  // Their offsets from base_view, in the order they run.
  enum Pass : uint16_t {
    kPrepass = 0,
    kHiZ = 1,  // one per mip
    kCull = 5,
    kGBuffer = 6,
    kLightCull = 7,
    kOcclusion = 8,  // GTAO, or the trace of screen-space GI
    kOcclusionBlur = 9,
    kContactShadows = 10,
    kReflections = 11,
    kGiBlurWide = 12,
    kGiAccumulate = 13,
    kReflectionsAccumulate = 14,
    kFogInject = 15,
    kFogIntegrate = 16,
    kLighting = 17,
    kSkybox = 18,
    kRefractionCopy = 19,
    kTransparents = 20,
    kOutlines = 21,
    kHistoryCopy = 22,
  };

  RenderPipelineType Type() const override {
    return RenderPipelineType::kDeferred;
  }
  bool Init(BgfxShaderLibrary& shaders, BgfxResourceCache& resources) override;
  void Shutdown() override;
  PipelineOutput Execute(const PipelineFrameInput& input) override;

 private:
  void EnsureDeferredTargets(uint32_t w, uint32_t h, bool need_ao,
                             bool need_contact, bool need_ssr, bool need_ssgi,
                             bool need_volumetric, bool need_hiz);
  // Screen-space GI and occlusion: trace, blur, gather over time.
  void DispatchSsgi(const PipelineFrameInput& input, const glm::mat4& api_proj);
  // Blends a noisy half-resolution pass into its history; returns the result.
  bgfx::TextureHandle Accumulate(bgfx::ViewId view, const char* name,
                                 const PipelineFrameInput& input,
                                 const glm::mat4& api_proj,
                                 bgfx::TextureHandle noisy,
                                 std::array<bgfx::TextureHandle, 2>& history,
                                 float keep, float stray);
  void DestroyDeferredTargets();

  SharedPipelineTargets shared_;

  // Compact 3-RT G-Buffer (16 bytes/px + shared hardware depth)
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bgfx::TextureHandle gb0_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle gb1_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle gb2_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle gb3_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle gbuffer_fb_ = BGFX_INVALID_HANDLE;

  // Screen-space half-res buffers
  bgfx::TextureHandle contact_tex_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle contact_fb_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle ssr_tex_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle ssr_fb_ = BGFX_INVALID_HANDLE;
  std::array<bgfx::TextureHandle, 2> ssr_history_{
      {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE}};
  // Two buffers to blur between, and the history.
  std::array<bgfx::TextureHandle, 2> ssgi_{
      {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE}};
  std::array<bgfx::TextureHandle, 2> ssgi_history_{
      {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE}};
  bgfx::TextureHandle guide_ = BGFX_INVALID_HANDLE;  // see cs_guide.sc
  size_t latest_ = 0;  // which history was written last
  bgfx::TextureHandle prev_hdr_color_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle prev_hdr_fb_ = BGFX_INVALID_HANDLE;

  // Froxel volumetric fog 3D textures (160 x 90 x 64)
  // The fog of this frame and the last, in turns.
  std::array<bgfx::TextureHandle, 2> froxel_inject_{
      {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE}};
  size_t froxel_latest_ = 0;
  bool has_froxel_history_ = false;
  glm::vec3 froxel_camera_{0.0f};
  bgfx::TextureHandle froxel_accum_ = BGFX_INVALID_HANDLE;

  // Hi-Z occlusion culling resources
  static constexpr uint32_t kHiZMips = 4;
  std::array<bgfx::TextureHandle, kHiZMips> hiz_mips_{
      {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE,
       BGFX_INVALID_HANDLE}};
  bgfx::TextureHandle hiz_pyramid_ = BGFX_INVALID_HANDLE;
  bgfx::VertexLayout cull_item_layout_;
  bgfx::DynamicVertexBufferHandle cull_items_buf_ = BGFX_INVALID_HANDLE;
  bgfx::IndirectBufferHandle indirect_buf_ = BGFX_INVALID_HANDLE;
  uint32_t indirect_capacity_ = 0;

  // Reusable per-frame CPU scratch buffers (zero heap churn)
  struct IndirectStaticEntry {
    const InstancedBatch* batch = nullptr;
    const DrawCommand* single = nullptr;
  };
  CulledRenderLists lists_;
  std::vector<IndirectStaticEntry> indirect_entries_;
  std::vector<glm::vec4> cull_data_;

  // Cached screen-space states
  bool has_ao_ = false;
  bool has_contact_ = false;
  bool has_ssr_ = false;
  bool has_ssgi_ = false;
  bool has_history_ = false;
  bool has_volumetric_ = false;
  bool has_hiz_ = false;
  bool has_prev_hdr_ = false;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_DEFERRED_PIPELINE_H
