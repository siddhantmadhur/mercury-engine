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
  static constexpr uint16_t kViewCount = 20;

  RenderPipelineType Type() const override {
    return RenderPipelineType::kDeferred;
  }
  bool Init(BgfxShaderLibrary& shaders, BgfxResourceCache& resources) override;
  void Shutdown() override;
  PipelineOutput Execute(const PipelineFrameInput& input) override;

 private:
  void EnsureDeferredTargets(uint32_t w, uint32_t h, bool need_ao,
                             bool need_contact, bool need_ssr,
                             bool need_volumetric, bool need_hiz);
  void DestroyDeferredTargets();

  SharedPipelineTargets shared_;

  // Compact 3-RT G-Buffer (16 bytes/px + shared hardware depth)
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bgfx::TextureHandle gb0_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle gb1_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle gb2_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle gbuffer_fb_ = BGFX_INVALID_HANDLE;

  // Screen-space half-res buffers
  bgfx::TextureHandle contact_tex_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle contact_fb_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle ssr_tex_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle ssr_fb_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle prev_hdr_color_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle prev_hdr_fb_ = BGFX_INVALID_HANDLE;

  // Froxel volumetric fog 3D textures (160 x 90 x 64)
  bgfx::TextureHandle froxel_inject_ = BGFX_INVALID_HANDLE;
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

  // Cached screen-space states
  bool has_ao_ = false;
  bool has_contact_ = false;
  bool has_ssr_ = false;
  bool has_volumetric_ = false;
  bool has_hiz_ = false;
  bool has_prev_hdr_ = false;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_DEFERRED_PIPELINE_H
