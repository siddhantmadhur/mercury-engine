// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_APPLICATION_H
#define MERCURY_APPLICATION_BGFX_APPLICATION_H

#include <bgfx/bgfx.h>

#include <cstdint>
#include <glm/glm.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "application/application.h"
#include "application/bgfx/bgfx_post_process.h"
#include "application/bgfx/bgfx_resource_cache.h"
#include "application/bgfx/bgfx_scene_renderer.h"
#include "application/bgfx/bgfx_shader_library.h"
#include "application/bgfx/bgfx_ui_renderer.h"
#include "application/bgfx/deferred_pipeline.h"
#include "application/bgfx/forward_plus_pipeline.h"
#include "application/bgfx/metal_surface.h"
#include "application/video_recorder.h"

namespace Mercury {

/**
 * @brief Mercury's cross-platform BGFX rendering host (Metal, Vulkan and WebGL2
 * via Forward+ or desktop Deferred Shading).
 */
class BgfxApplication : public Application {
 public:
  BgfxApplication(const std::string& window_title, float initial_width = 1280,
                  float initial_height = 720);
  ~BgfxApplication() override;

  // RenderHost overrides (editor offscreen viewports, captures, GI & probes).
  void EnableSceneTexture(bool enabled) override;
  void SetEditorFastMode(bool enabled) override;
  void* AcquireSceneSurfaceMacOS(int& width, int& height,
                                 uint64_t* frame_id) override;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  std::shared_ptr<gfx::MetalViewportSurface> SceneSurfaceMacOS() const {
    return scene_surface_;
  }
  // Resizes the macOS MetalViewportSurface and binds its external RGBA8
  // MTLTextures directly as bgfx ping-pong framebuffers (no staging readback).
  bool ResizeSceneSurfaceMacOS(uint32_t width, uint32_t height);
  // Zero-copy GPU-only render into the macOS MetalViewportSurface IOSurface
  // ring via bgfx Metal + rgba_to_nv12 Metal compute (zero bgfx::readTexture).
  bool RenderSceneToMacosSurfaceNow(int& out_slot, uint64_t& out_frame_id,
                                    uint64_t& out_generation,
                                    std::string* why);
#endif
  bool LastRenderSkipped() const override { return last_render_skipped_; }
  void SetSceneViewportSize(int width, int height) override;
  bool CopyScenePixels(int& width, int& height, std::vector<uint8_t>& rgba_out,
                       uint64_t* frame_id = nullptr) override;
  size_t CopyScenePixelsDirect(uint64_t last_frame_id, bool swap_rb, int& width,
                               int& height, uint64_t* frame_id, uint8_t* dst,
                               size_t dst_cap) override;
  uint64_t SceneFrameId() const override;
  bool RenderScenePixelsNow(std::vector<uint8_t>* rgba, int* width, int* height,
                            std::string* why) override;
  void SetPreviewCamera(kEntityId camera, int width, int height) override;
  bool CopyPreviewPixels(int& width, int& height,
                         std::vector<uint8_t>& rgba_out,
                         uint64_t* frame_id = nullptr) override;
  size_t CopyPreviewPixelsDirect(uint64_t last_frame_id, bool swap_rb,
                                 int& width, int& height, uint64_t* frame_id,
                                 uint8_t* dst, size_t dst_cap) override;
  uint64_t PreviewFrameId() const override;
  void SetUIPreview(const UI::UIDrawData* draw_data, int width, int height,
                    glm::vec4 background) override;
  bool CopyUIPreviewPixels(int& width, int& height,
                           std::vector<uint8_t>& rgba_out,
                           uint64_t* frame_id = nullptr) override;
  size_t CopyUIPreviewPixelsDirect(uint64_t last_frame_id, bool swap_rb,
                                   int& width, int& height, uint64_t* frame_id,
                                   uint8_t* dst, size_t dst_cap) override;
  uint64_t UIPreviewFrameId() const override;
  bool StepUIPreviewOnly(bool submit_draw) override;
  bool HasPendingReadback() const override;
  bool RenderUIPreviewPixelsNow(const UI::UIDrawData& draw_data, int width,
                                int height, glm::vec4 background,
                                std::vector<uint8_t>* rgba,
                                std::string* why) override;
  bool RenderPreviewSceneNow(GameScene& preview_scene,
                             const RenderCamera& camera, int width, int height,
                             std::vector<uint8_t>* rgba,
                             std::string* why) override;
  bool BakeLightProbesNow(int override_bounces, int override_capture_size,
                          LightProbeBakeResult* out, std::string* why) override;
  bool BakeSceneGINow(const std::string& save_path, GIBakeResult* out,
                      std::string* why) override;
  RenderStats GetRenderStats() const override;
  void SetShowRenderStats(bool show) override { show_stats_ = show; }

  // BGFX diagnostics / test inspection helpers.
  gfx::BgfxSceneRenderer::ExtendedStats GetExtendedRenderStats() const {
    return scene_renderer_.GetExtendedStats();
  }
  glm::vec2 SceneViewDynamicResolutionScaleForTest() const {
    return last_scene_dynamic_scale_;
  }
  gfx::BgfxUiRenderer& UiRendererForTest() { return ui_renderer_; }
  void FlushAndWait();

 protected:
  bool OnLoad() override;
  void Render() override;
  void OnResize(int32_t width, int32_t height) override;
  void RequestCapture(const std::string& file) override;
  void RequestCaptureSized(const std::string& file, uint32_t width,
                           uint32_t height) override;
  void StartRecording(const std::string& file, uint64_t max_frames,
                      uint32_t width, uint32_t height, uint32_t fps) override;
  void StopRecording() override;

 private:
  struct PipelineSet {
    gfx::DeferredPipeline deferred;
    gfx::ForwardPlusPipeline forward_plus;
    gfx::BgfxPostProcess post;
    bool initialized = false;
    glm::mat4 prev_view_proj{1.0f};
    bool has_prev_vp = false;

    void EnsureInit(gfx::BgfxShaderLibrary& shaders,
                    gfx::BgfxResourceCache& resources);
    void Shutdown();
  };

  struct OffscreenTarget {
    uint32_t width = 0;
    uint32_t height = 0;
    bgfx::TextureHandle color = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle alt_color = BGFX_INVALID_HANDLE;
    bgfx::FrameBufferHandle fb = BGFX_INVALID_HANDLE;
    bgfx::FrameBufferHandle alt_fb = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle staging = BGFX_INVALID_HANDLE;
    bool uses_imported_surface = false;

    PipelineSet pipelines;

    mutable std::mutex mutex;
    std::vector<uint8_t> pixels;
    std::vector<uint8_t> staging_pixels;
    bool has_pixels = false;
    bool readback_pending = false;
    uint64_t frame_id = 0;
    uint64_t pending_frame_id = 0;
    uint32_t ready_bgfx_frame = 0;
  };

  void EnsureOffscreen(OffscreenTarget& target, uint32_t width, uint32_t height,
                       bool need_staging, bool use_macos_surface = false);
  void DestroyOffscreen(OffscreenTarget& target);
  void QueueReadback(OffscreenTarget& target, bgfx::ViewId blit_view,
                     bgfx::TextureHandle src_tex);
  void FinalizeReadback(OffscreenTarget& target);
  void FinalizeAllReadbacks();

  bool CopyOffscreen(OffscreenTarget& target, int& width, int& height,
                     std::vector<uint8_t>& rgba_out, uint64_t* frame_id);
  size_t CopyOffscreenDirect(OffscreenTarget& target, uint64_t last_frame_id,
                             bool swap_rb, int& width, int& height,
                             uint64_t* frame_id, uint8_t* dst, size_t dst_cap);
  uint64_t OffscreenFrameId(const OffscreenTarget& target) const;

  void RenderCameraToTarget(
      gfx::BgfxSceneRenderer& renderer, PipelineSet& pipelines,
      const RenderCamera& cam, RenderSettings settings,
      bgfx::FrameBufferHandle out_fb, uint32_t out_w, uint32_t out_h,
      bool is_main_view, bool editor_fast_mode,
      const UI::UIDrawData* overlay_ui, bgfx::ViewId& view_cursor,
      uint32_t& draw_calls, uint32_t& culled_draws, uint32_t& instanced_batches,
      bool invoke_render_hooks,
      std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>>* hook_insertions);

  std::vector<RenderCamera> FrameCameras(float width, float height);
  void ApplyViewOrder(const std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>>&
                          hook_insertions);
  void ReadCaptureSettings();
  void WriteCapture(const std::vector<uint8_t>& pixels, uint32_t width,
                    uint32_t height);

  bool bgfx_initialized_ = false;
  uint32_t reset_flags_ = 0;
  uint32_t swapchain_w_ = 0;
  uint32_t swapchain_h_ = 0;
  uint32_t last_bgfx_frame_ = 0;

  gfx::BgfxShaderLibrary shaders_;
  gfx::BgfxResourceCache resources_;
  gfx::BgfxSceneRenderer scene_renderer_;
  gfx::BgfxUiRenderer ui_renderer_;
  gfx::BgfxUiRenderer ui_preview_renderer_;

  PipelineSet main_pipelines_;

  bool scene_texture_enabled_ = false;
  bool editor_fast_mode_ = false;
  bool last_render_skipped_ = false;
  int scene_color_slot_ = 0;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  std::shared_ptr<gfx::MetalViewportSurface> scene_surface_;
#endif

  OffscreenTarget scene_target_;
  OffscreenTarget preview_target_;
  OffscreenTarget ui_preview_target_;
  OffscreenTarget capture_target_;
  OffscreenTarget record_target_;
  std::unordered_map<std::string, OffscreenTarget> render_texture_targets_;

  kEntityId preview_camera_ = entt::null;
  const UI::UIDrawData* ui_preview_data_ = nullptr;
  glm::vec4 ui_preview_background_{0.0f};

  glm::vec2 last_scene_dynamic_scale_{1.0f, 1.0f};
  bool show_stats_ = true;
  uint64_t frame_counter_ = 0;
  double gpu_ms_ = 0.0;  // smoothed GPU time of a frame

  // Sum of milliseconds and number of frames per render pass, with
  // MERCURY_GPU_PASSES=1.
  bool gpu_passes_ = false;
  std::map<std::string, std::pair<double, uint64_t>> gpu_pass_totals_;

  // Frames after loading a map in which auto exposure need not ease in.
  static constexpr int kExposureSettlingFrames = 8;
  int exposure_settling_ = kExposureSettlingFrames;

  std::string capture_path_;
  bool capture_after_load_ = false;
  uint64_t capture_frame_ = 90;
  bool capture_quit_ = false;
  std::vector<uint8_t> capture_pixels_;
  uint32_t capture_width_ = 0;
  uint32_t capture_height_ = 0;

  VideoRecorder video_recorder_;
  bool record_quit_ = false;
  const void* shader_reload_wired_scene_ = nullptr;
};

}  // namespace Mercury

#endif  // MERCURY_APPLICATION_BGFX_APPLICATION_H
