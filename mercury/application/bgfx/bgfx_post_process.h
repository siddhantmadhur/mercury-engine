// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_POST_PROCESS_H
#define MERCURY_APPLICATION_BGFX_POST_PROCESS_H

#include <bgfx/bgfx.h>

#include <array>
#include <cstdint>
#include <functional>
#include <glm/glm.hpp>

#include "application/bgfx/bgfx_resource_cache.h"
#include "application/bgfx/bgfx_shader_library.h"
#include "application/render_hooks.h"
#include "scene/scene.h"

namespace Mercury::gfx {

// Executes TAA / FXAA, FSR 1 (EASU + RCAS), Dual-Filter Kawase Bloom,
// and the Uber Color Grading + Tonemap + Vignette + sRGB + Dither pass.
class BgfxPostProcess {
 public:
  static constexpr uint16_t kViewCount = 20;
  static constexpr uint32_t kBloomLevels = 6;

  bool Init(BgfxShaderLibrary& shaders, BgfxResourceCache& resources);
  void Shutdown();

  // Computes the scene render dimensions given output size and FSR settings.
  static glm::uvec2 ComputeRenderSize(uint32_t out_w, uint32_t out_h,
                                      const RenderSettings& settings,
                                      bool editor_fast_mode,
                                      glm::vec2* out_scale = nullptr);

  // Halton (2,3) sub-pixel jitter in NDC for TAA frames.
  static glm::vec2 ComputeTaaJitterNdc(uint64_t frame_index, uint32_t render_w,
                                       uint32_t render_h);

  // How long the eye has had to adapt since the last frame, or that it should
  // be adapted already: after loading a map, and wherever runs must repeat.
  void SetExposureTiming(float seconds, bool snap) {
    exposure_seconds_ = seconds;
    exposure_snap_ = snap;
  }

  void Execute(
      bgfx::ViewId base_view, bgfx::TextureHandle hdr_color,
      bgfx::TextureHandle velocity, bgfx::FrameBufferHandle hdr_fb,
      bgfx::TextureHandle depth, uint32_t src_w, uint32_t src_h,
      bgfx::FrameBufferHandle out_fb, uint32_t out_w, uint32_t out_h,
      const RenderCamera& camera, RenderSettings& settings,
      const glm::mat4& api_proj, const glm::mat4& prev_view_proj,
      const glm::vec2& jitter_ndc, bool editor_fast_mode, bool is_main_view,
      const std::function<void(RenderPassEvent, RenderContext&)>& invoke_hooks,
      uint32_t& draw_calls);

 private:
  void EnsureTargets(uint32_t src_w, uint32_t src_h, uint32_t out_w,
                     uint32_t out_h, bool need_taa, bool need_fsr,
                     bool need_bloom, bool need_fxaa, bool need_lens);
  void DestroyTargets();
  // Loads the profile's look-up table when it changes.
  void SyncLut(const RenderSettings& settings);
  // Returns the texture with this frame's exposure.
  bgfx::TextureHandle MeterExposure(bgfx::ViewId view,
                                    bgfx::TextureHandle hdr_color,
                                    const RenderSettings& settings);

  BgfxShaderLibrary* shaders_ = nullptr;
  BgfxResourceCache* resources_ = nullptr;

  uint32_t src_w_ = 0;
  uint32_t src_h_ = 0;
  uint32_t out_w_ = 0;
  uint32_t out_h_ = 0;
  bool has_taa_ = false;
  bool has_fsr_ = false;
  bool has_bloom_ = false;
  bool has_fxaa_ = false;
  uint32_t taa_frames_ = 0;  // in the history, up to what it keeps

  bgfx::TextureHandle taa_out_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle taa_history_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle taa_fb_ = BGFX_INVALID_HANDLE;

  bgfx::TextureHandle fsr_easu_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle fsr_easu_fb_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle fsr_rcas_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle fsr_rcas_fb_ = BGFX_INVALID_HANDLE;

  // A zeroed handle is a live one in bgfx, so these must start out invalid.
  struct BloomLevel {
    bgfx::TextureHandle down = BGFX_INVALID_HANDLE;
    bgfx::FrameBufferHandle down_fb = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle up = BGFX_INVALID_HANDLE;  // not on the last level
    bgfx::FrameBufferHandle up_fb = BGFX_INVALID_HANDLE;
  };
  std::array<BloomLevel, kBloomLevels> bloom_;

  // Two full-size buffers for depth of field and motion blur to write in turns.
  std::array<bgfx::TextureHandle, 2> lens_{
      bgfx::TextureHandle(BGFX_INVALID_HANDLE),
      bgfx::TextureHandle(BGFX_INVALID_HANDLE)};
  std::array<bgfx::FrameBufferHandle, 2> lens_fb_{
      bgfx::FrameBufferHandle(BGFX_INVALID_HANDLE),
      bgfx::FrameBufferHandle(BGFX_INVALID_HANDLE)};
  bool has_lens_ = false;
  std::string lut_path_;
  bgfx::TextureHandle lut_ = BGFX_INVALID_HANDLE;
  float lut_size_ = 0.0f;
  uint64_t frame_ = 0;

  // One pixel each, written in turns.
  std::array<bgfx::TextureHandle, 2> exposure_{
      bgfx::TextureHandle(BGFX_INVALID_HANDLE),
      bgfx::TextureHandle(BGFX_INVALID_HANDLE)};
  std::array<bgfx::FrameBufferHandle, 2> exposure_fb_{
      bgfx::FrameBufferHandle(BGFX_INVALID_HANDLE),
      bgfx::FrameBufferHandle(BGFX_INVALID_HANDLE)};
  size_t exposure_latest_ = 0;
  bool exposure_valid_ = false;
  bool exposure_snap_ = false;
  float exposure_seconds_ = 1.0f / 60.0f;

  bgfx::TextureHandle sdr_temp_ = BGFX_INVALID_HANDLE;
  bgfx::FrameBufferHandle sdr_temp_fb_ = BGFX_INVALID_HANDLE;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_POST_PROCESS_H
