// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURYENGINE_FILAMENT_APPLICATION_H
#define MERCURYENGINE_FILAMENT_APPLICATION_H

#include <filament/Camera.h>
#include <filament/ColorGrading.h>
#include <filament/Engine.h>
#include <filament/RenderTarget.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/SwapChain.h>
#include <filament/Texture.h>
#include <filament/View.h>
#include <utils/Entity.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "application.h"
#include "filament/filament_renderer.h"
#include "filament/filament_ui.h"
#include "filament/metal_surface.h"
#include "filament/vulkan_platform_glfw.h"
#include "lighting/auto_exposure.h"
#include "video_recorder.h"

namespace Mercury {

/**
 * @brief Mercury's renderer: Filament (google/filament) on Vulkan
 *
 * The scene's RenderMesh entities, materials, textures and lights are
 * mirrored into Filament every frame; each output (the window, the
 * editor's offscreen viewports and the UI Builder canvas) is a View, so
 * Filament's PBR shading, shadowing, ambient occlusion, bloom and
 * post-processing all come from the library.
 */
class FilamentApplication : public Application {
 public:
  FilamentApplication(const std::string& window_title,
                      float initial_width = 1280, float initial_height = 720);
  ~FilamentApplication() override;

  // RenderHost (the editor's offscreen viewports).
  void EnableSceneTexture(bool enabled) override;
  void SetEditorFastMode(bool enabled) override;
  void SetDebugViewMode(DebugViewMode mode) override;
  DebugViewMode GetDebugViewMode() const override { return debug_view_mode_; }
  void SetDebugShadowLayer(int layer) override;
  int GetDebugShadowLayer() const override { return debug_shadow_layer_; }
  void SetPerfDisableFlags(uint32_t flags) override {
    perf_disable_flags_ = flags;
    scene_renderer_.SetPerfDisableFlags(flags);
  }
  uint32_t GetPerfDisableFlags() const override { return perf_disable_flags_; }
  void* AcquireSceneSurfaceMacOS(int& width, int& height,
                                 uint64_t* frame_id) override;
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

  // The live Filament objects behind the renderer. Game code, editor systems
  // and systems use them to add their own renderables, materials or view
  // settings without the engine wrapping Filament. Null until the application
  // has loaded.
  filament::Engine* GetEngine() const { return engine_; }
  filament::Renderer* GetRenderer() const { return renderer_; }
  filament::Scene* GetScene() const { return scene_renderer_.scene(); }
  filament::View* GetView() const { return scene_view_; }
  filament::Camera* GetCamera() const { return scene_camera_; }

  // Test only: the dynamic resolution scale Filament applied to the editor
  // scene viewport on its last frame ({1,1} when FSR is off).
  filament::math::float2 SceneViewDynamicResolutionScaleForTest() const;

 protected:
  bool OnLoad() override;
  void Render() override;
  bool Initialize() override;
  void OnResize(int32_t width, int32_t height) override;
  void RequestCapture(const std::string& file) override;
  void RequestCaptureSized(const std::string& file, uint32_t width,
                           uint32_t height) override;
  void StartRecording(const std::string& file, uint64_t max_frames,
                      uint32_t width, uint32_t height, uint32_t fps) override;
  void StopRecording() override;
  bool IsRecording() const override { return video_recorder_.IsRecording(); }
  bool HasPendingCapture() const override { return !capture_path_.empty(); }

 private:
  // An offscreen output: a RenderTarget with its color/depth textures, the
  // View rendering into it, and the last frame's read-back pixels.
  struct Offscreen {
    filament::RenderTarget* target = nullptr;
    filament::RenderTarget* alt_target = nullptr;
    filament::Texture* color = nullptr;
    filament::Texture* alt_color = nullptr;
    filament::Texture* depth = nullptr;
    filament::View* view = nullptr;
    filament::Camera* camera = nullptr;
    utils::Entity camera_entity;
    uint32_t width = 0;
    uint32_t height = 0;
    bool uses_imported_surface = false;
    mutable std::mutex mutex;
    std::vector<uint8_t> pixels;          // RGBA, top row first
    std::vector<uint8_t> staging_pixels;  // Reusable async readback target
    bool has_pixels = false;
    uint64_t frame_id = 0;
    bool readback_pending = false;
    uint64_t pending_frame_id = 0;
    float pending_ev = 0.0f;
    float captured_ev = 0.0f;
  };

  // (Re)creates the offscreen target at `width` x `height` when it changed.
  void EnsureOffscreen(Offscreen& target, uint32_t width, uint32_t height,
                       filament::Scene* scene, bool is_ui,
                       bool use_macos_surface = false);
  void DestroyOffscreen(Offscreen& target);
  // Copies the latest frame out of `target` (top-down RGBA) if there is one.
  bool CopyOffscreen(Offscreen& target, int& width, int& height,
                     std::vector<uint8_t>& rgba_out, uint64_t* frame_id);
  size_t CopyOffscreenDirect(Offscreen& target, uint64_t last_frame_id,
                             bool swap_rb, int& width, int& height,
                             uint64_t* frame_id, uint8_t* dst, size_t dst_cap);
  uint64_t OffscreenFrameId(const Offscreen& target) const;
  // Points `camera` at what `render` sees, with its sky color and optional
  // pre-bloom eye-adaptation EV offset.
  void SetupCamera(filament::Camera* camera, const RenderCamera& render,
                   float adaptation_ev = 0.0f);
  // Schedules a tiny full-FOV 64x36 offscreen luminance metering pass on
  // windowed views (or ingests existing offscreen pixels) for auto-exposure.
  void UpdateAutoExposureFromOffscreen(const Offscreen& target,
                                       const RenderSettings& settings);
  void RenderAutoExposureMeteringPass(const RenderCamera& main,
                                      const RenderSettings& settings,
                                      float captured_ev);
  void RebuildColorGradingIfNeeded(const RenderSettings& settings);
  void ApplyDebugRegistry();
  bool EffectiveEditorFastMode() const {
    return editor_fast_mode_ && !DebugViewNeedsFullPipeline(debug_view_mode_);
  }
  // Applies RenderSettings (tonemap, exposure, bloom, vignette, GTAO, FXAA or
  // TAA). `main_view` is true only for the main scene views, which honour TAA
  // and the FSR 1 upscaling options; every other view renders at native
  // resolution and uses FXAA in place of TAA.
  void ApplyPostProcess(filament::View* view, const RenderSettings& settings,
                        const RenderCamera& camera, bool main_view = false);
  // Lightweight post-process for the interactive editor viewport: keeps
  // accurate tonemapping and fog while disabling TAA, GTAO, SSCT, SSR, bloom,
  // vignette, dynamic resolution, and shadow passes.
  void ApplyEditorFastPostProcess(filament::View* view,
                                  const RenderSettings& settings,
                                  const RenderCamera& camera);
  // The cameras this frame, like the Vulkan backend's FrameCameras.
  std::vector<RenderCamera> FrameCameras(float width, float height);
  // Reads `target`'s pixels into its CPU buffer (top-down RGBA).
  void ReadOffscreen(Offscreen& target, float captured_ev = 0.0f);
  void ReadCaptureSettings();
  void WriteCapture(const std::vector<uint8_t>& pixels, uint32_t width,
                    uint32_t height);

  filament::Engine* engine_ = nullptr;
  filament::Renderer* renderer_ = nullptr;
  filament::SwapChain* swapchain_ = nullptr;
  filament::SwapChain* headless_swap_ = nullptr;  // drives frames offscreen
#if !defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  fil::VulkanPlatformPtr vulkan_platform_{nullptr,
                                          fil::VulkanPlatformDeleter{}};
  bool wayland_swapchain_dirty_ = false;
#endif

  filament::View* scene_view_ = nullptr;
  filament::Camera* scene_camera_ = nullptr;
  utils::Entity scene_camera_entity_;
  filament::Skybox* scene_sky_ = nullptr;

  filament::View* ui_view_ = nullptr;
  filament::Camera* ui_camera_ = nullptr;
  utils::Entity ui_camera_entity_;

  // The UI Builder canvas' background (the UI scene's skybox).
  filament::Skybox* ui_preview_sky_ = nullptr;

  fil::FilamentRenderer scene_renderer_;
  fil::FilamentUiRenderer ui_renderer_;
  fil::FilamentUiRenderer ui_preview_renderer_;

  // The editor's offscreen outputs.
  bool scene_texture_enabled_ = false;
  bool editor_fast_mode_ = false;
  bool last_render_skipped_ = false;
  int scene_color_slot_ = 0;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  std::shared_ptr<fil::MetalViewportSurface> scene_surface_;
  bool surface_callback_installed_ = false;
#endif
  Offscreen scene_target_;
  Offscreen preview_target_;
  Offscreen ui_preview_target_;
  // Headless capture: the main camera rendered into its own target, since
  // there is no window to read back.
  Offscreen capture_target_;
  // Low-res offscreen target for ffmpeg gameplay clip recording.
  Offscreen record_target_;
  std::unordered_map<std::string, Offscreen> render_texture_targets_;
  kEntityId preview_camera_ = entt::null;
  const UI::UIDrawData* ui_preview_data_ = nullptr;
  glm::vec4 ui_preview_background_ = glm::vec4(0.0f);

  bool show_stats_ = true;
  uint64_t frame_counter_ = 0;
  uint32_t last_gpu_frame_id_ = 0;

  filament::ColorGrading* color_grading_ = nullptr;
  int cached_tonemap_ = -1;
  float cached_exposure_ = -1.0f;
  float cached_contrast_ = -1.0f;
  float cached_saturation_ = -1.0f;
  float cached_temperature_ = 0.0f;
  float cached_tint_ = 0.0f;
  float cached_vibrance_ = -1.0f;
  bool cached_luminance_scaling_ = false;
  bool cached_gamut_mapping_ = false;
  glm::vec4 cached_shadows_ = glm::vec4(0.0f);
  glm::vec4 cached_midtones_ = glm::vec4(0.0f);
  glm::vec4 cached_highlights_ = glm::vec4(0.0f);
  std::string cached_lut_path_;
  std::vector<std::pair<uint64_t, filament::ColorGrading*>>
      garbage_color_gradings_;

  // Pre-bloom eye adaptation (histogram auto-exposure).
  AutoExposureController auto_exposure_;
  float adapted_ev_ = 0.0f;
  uint64_t last_ae_offscreen_frame_ = 0;
  std::chrono::steady_clock::time_point last_ae_time_{};
  bool has_ae_time_ = false;
  Offscreen ae_target_;  // 64x36 full-FOV offscreen metering pass for windowed play
  // Headless GPU benchmark target (used when --headless + MERCURY_BENCH_FRAMES
  // so headless benchmarks actually render full GPU frames without VSync).
  Offscreen bench_target_;
  uint32_t perf_disable_flags_ = 0;

  // MERCURY_CAPTURE=<file.png> saves a frame of the window.
  std::string capture_path_;
  uint64_t capture_frame_ = 90;
  bool capture_quit_ = false;
  std::vector<uint8_t> capture_pixels_;
  uint32_t capture_width_ = 0;
  uint32_t capture_height_ = 0;

  // MERCURY_RECORD=<file.mp4> / `record` input-script command.
  VideoRecorder video_recorder_;
  bool record_quit_ = false;

  // Diagnostic view mode (Shadows Only, Shadow Cascades, Shadow Atlas, etc.).
  DebugViewMode debug_view_mode_ = DebugViewMode::kLit;
  int debug_shadow_layer_ = 0;
  bool debug_f9_was_down_ = false;
  bool debug_f8_was_down_ = false;
};

}  // namespace Mercury

#endif  // MERCURYENGINE_FILAMENT_APPLICATION_H
