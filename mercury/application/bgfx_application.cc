// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx_application.h"

#include <GLFW/glfw3.h>
#include <bimg/bimg.h>
#include <bx/readerwriter.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unordered_set>

#include "application/bgfx/bgfx_platform.h"
#include "application/bgfx/bgfx_views.h"
#include "application/render_hooks.h"
#include "os/filesystem.h"
#include "debugger/profiler.h"
#include "properties/camera.h"
#include "properties/transform.h"
#include "scene/map_scene.h"
#include "debugger/debugger.h"
#include "hot_reload/hot_reload_manager.h"

namespace Mercury {

namespace {

void FlipRowsRgba8(std::vector<uint8_t>& buf, uint32_t width, uint32_t height) {
  if (width == 0 || height <= 1) return;
  const size_t stride = size_t(width) * 4u;
  std::vector<uint8_t> tmp(stride);
  for (uint32_t y = 0; y < height / 2; ++y) {
    uint8_t* top = buf.data() + size_t(y) * stride;
    uint8_t* bot = buf.data() + size_t(height - 1u - y) * stride;
    std::memcpy(tmp.data(), top, stride);
    std::memcpy(top, bot, stride);
    std::memcpy(bot, tmp.data(), stride);
  }
}

uint32_t PackSrgbClearColor(const glm::vec4& srgb) {
  const auto b = [](float f) {
    return static_cast<uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
  };
  return (b(srgb.r) << 24) | (b(srgb.g) << 16) | (b(srgb.b) << 8) | b(srgb.a);
}

bool ShouldDisableVsync() {
  const char* env = std::getenv("MERCURY_DISABLE_VSYNC");
  return env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

class BgfxLogCallback final : public bgfx::CallbackI {
 public:
  void fatal(const char* file_path, uint16_t line, bgfx::Fatal::Enum code,
             const char* str) override {
    std::fprintf(stderr, "[BGFX FATAL %s:%u code=%d] %s\n",
                 file_path ? file_path : "?", line, static_cast<int>(code),
                 str ? str : "");
    std::fflush(stderr);
  }
  void traceVargs(const char* file_path, uint16_t line, const char* format,
                  va_list arg_list) override {
    if (!trace_enabled_) return;
    std::fprintf(stderr, "[BGFX %s:%u] ", file_path ? file_path : "?", line);
    std::vfprintf(stderr, format, arg_list);
  }
  void profilerBegin(const char*, uint32_t, const char*, uint16_t) override {}
  void profilerBeginLiteral(const char*, uint32_t, const char*,
                            uint16_t) override {}
  void profilerEnd() override {}
  uint32_t cacheReadSize(uint64_t) override { return 0; }
  bool cacheRead(uint64_t, void*, uint32_t) override { return false; }
  void cacheWrite(uint64_t, const void*, uint32_t) override {}
  void screenShot(const char*, uint32_t, uint32_t, uint32_t,
                  bgfx::TextureFormat::Enum, const void*, uint32_t,
                  bool) override {}
  void captureBegin(uint32_t, uint32_t, uint32_t, bgfx::TextureFormat::Enum,
                    bool) override {}
  void captureEnd() override {}
  void captureFrame(const void*, uint32_t) override {}

  bool trace_enabled_ = false;
};

BgfxLogCallback g_bgfx_callback;

}  // namespace

void BgfxApplication::PipelineSet::EnsureInit(
    gfx::BgfxShaderLibrary& shaders, gfx::BgfxResourceCache& resources) {
  if (initialized) return;
  deferred.Init(shaders, resources);
  forward_plus.Init(shaders, resources);
  post.Init(shaders, resources);
  initialized = true;
}

void BgfxApplication::PipelineSet::Shutdown() {
  if (!initialized) return;
  post.Shutdown();
  forward_plus.Shutdown();
  deferred.Shutdown();
  initialized = false;
  has_prev_vp = false;
}

BgfxApplication::BgfxApplication(const std::string& window_title,
                                 float initial_width, float initial_height)
    : Application(window_title, initial_width, initial_height) {}

BgfxApplication::~BgfxApplication() {
  if (video_recorder_.IsRecording()) {
    video_recorder_.Stop();
  }
  if (bgfx_initialized_) {
    DestroyOffscreen(scene_target_);
    DestroyOffscreen(preview_target_);
    DestroyOffscreen(ui_preview_target_);
    DestroyOffscreen(capture_target_);
    DestroyOffscreen(record_target_);
    for (auto& [name, rt] : render_texture_targets_) {
      (void)name;
      DestroyOffscreen(rt);
    }
    render_texture_targets_.clear();

    main_pipelines_.Shutdown();
    ui_preview_renderer_.Shutdown();
    ui_renderer_.Shutdown();
    scene_renderer_.Shutdown();
    resources_.Shutdown();
    shaders_.Shutdown();

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
    scene_surface_.reset();
#endif

    bgfx::frame();
    bgfx::frame();
    bgfx::shutdown();
    bgfx_initialized_ = false;
  }
  gfx::ShutdownBgfxPlatform(GetWindow());
}

bool BgfxApplication::OnLoad() {
  bgfx::Init init;
  init.type = gfx::SelectBgfxRendererType(IsHeadless());
  const char* trace_env = std::getenv("MERCURY_BGFX_TRACE");
  g_bgfx_callback.trace_enabled_ = trace_env != nullptr && trace_env[0] == '1';
  init.callback = &g_bgfx_callback;
  init.debug = g_bgfx_callback.trace_enabled_;
  // Times every render pass on the GPU; a little slower, so only on request.
  const char* passes = std::getenv("MERCURY_GPU_PASSES");
  gpu_passes_ = passes != nullptr && passes[0] == '1';
  init.profile = gpu_passes_;
  // With no fallback API, bgfx would go on without drawing. That suits a run
  // with no window, but a window would just stay black.
  init.fallback = IsHeadless();
  // Headless hosts render offscreen (e.g. mercury_runtime_host) with no window
  // swapchain and must never be throttled by display VSync.
  init.reset = (IsHeadless() || ShouldDisableVsync()) ? BGFX_RESET_NONE
                                                      : BGFX_RESET_VSYNC;
  reset_flags_ = init.reset;

  int fb_w = 0;
  int fb_h = 0;
  if (!IsHeadless() && GetWindow()) {
    glfwGetFramebufferSize(GetWindow(), &fb_w, &fb_h);
    fb_w = std::max(1, fb_w);
    fb_h = std::max(1, fb_h);
  }

  init.swapChain.width = static_cast<uint32_t>(fb_w);
  init.swapChain.height = static_cast<uint32_t>(fb_h);
  init.swapChain.flags = BGFX_SWAP_CHAIN_NONE;
  init.swapChain.formatDepthStencil = bgfx::TextureFormat::Count;
  swapchain_w_ = init.swapChain.width;
  swapchain_h_ = init.swapChain.height;

  if (!gfx::FillBgfxPlatformData(GetWindow(), init.platformData,
                                 init.swapChain)) {
    PDebug::error("BGFX: failed to acquire native window surface");
    return false;
  }

  if (!bgfx::init(init)) {
    PDebug::error("BGFX: could not start {}; check the graphics driver",
                  bgfx::getRendererName(init.type));
    return false;
  }
  bgfx_initialized_ = true;
  if (bgfx::getRendererType() != init.type) {
    PDebug::warn("BGFX: could not start {}; running without drawing",
                 bgfx::getRendererName(init.type));
  }
  if (gpu_passes_) bgfx::setDebug(BGFX_DEBUG_PROFILER);

  // The engine submits draws already sorted (transparents by blend order) and
  // sets frame uniforms once per view before the first draw. bgfx's default
  // view mode re-sorts draws by program, which breaks both.
  for (uint16_t v = 0; v < bgfx::getCaps()->limits.maxViews; ++v) {
    bgfx::setViewMode(static_cast<bgfx::ViewId>(v), bgfx::ViewMode::Sequential);
  }

  if (!shaders_.Init()) {
    PDebug::error("BGFX: failed to initialize shader library");
    return false;
  }
  if (!resources_.Init()) {
    PDebug::error("BGFX: failed to initialize resource cache");
    return false;
  }
  if (!scene_renderer_.Init(&shaders_, &resources_)) {
    PDebug::error("BGFX: failed to initialize scene renderer");
    return false;
  }
  if (!ui_renderer_.Init(shaders_, resources_) ||
      !ui_preview_renderer_.Init(shaders_, resources_)) {
    PDebug::error("BGFX: failed to initialize UI renderer");
    return false;
  }
  main_pipelines_.EnsureInit(shaders_, resources_);

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  // The editor runs without a window of its own and shows this surface in its
  // viewport.
  if (bgfx::getRendererType() == bgfx::RendererType::Metal) {
    const bgfx::InternalData* idata = bgfx::getInternalData();
    if (idata) {
      scene_surface_ =
          gfx::MetalViewportSurface::Create(idata->context, idata->queue);
    }
  }
#endif

  ReadCaptureSettings();

  // Benchmarks need frames to measure. Without a window, draw the scene
  // offscreen at the window's size; no display holds the frame rate back there.
  const char* bench = std::getenv("MERCURY_BENCH_FRAMES");
  if (IsHeadless() && bench && std::strtoull(bench, nullptr, 10) > 0) {
    EnableSceneTexture(true);
    SetSceneViewportSize(static_cast<int>(GetWidth()),
                         static_cast<int>(GetHeight()));
  }
  return true;
}

void BgfxApplication::OnResize(int32_t width, int32_t height) {
  Application::OnResize(width, height);
  if (!bgfx_initialized_ || IsHeadless()) return;
  if (width <= 0 || height <= 0) return;

  gfx::ResizeNativeWindowSurface(GetWindow(), width, height);
  const uint32_t uw = static_cast<uint32_t>(width);
  const uint32_t uh = static_cast<uint32_t>(height);
  if (uw != swapchain_w_ || uh != swapchain_h_) {
    swapchain_w_ = uw;
    swapchain_h_ = uh;
    bgfx::SwapChain sc;
    bgfx::PlatformData unused_pd;
    gfx::FillBgfxPlatformData(GetWindow(), unused_pd, sc);
    sc.width = uw;
    sc.height = uh;
    sc.flags = BGFX_SWAP_CHAIN_NONE;
    sc.formatDepthStencil = bgfx::TextureFormat::Count;
    bgfx::reset(reset_flags_, &sc);
  }
}

std::vector<RenderCamera> BgfxApplication::FrameCameras(float width,
                                                        float height) {
  std::vector<RenderCamera> cameras =
      game_scene_->GetRenderCameras(width, height);
  if (!cameras.empty()) return cameras;

  RenderCamera camera;
  glm::mat4x4 view_proj{1.0f};
  glm::mat4x4 sky{1.0f};
  glm::vec3 position(0.0f);
  const kEntityId entity = game_scene_->GetPlayerCamera();
  auto& registry = game_scene_->GetRegistry();
  auto* cam = registry.try_get<Camera>(entity);
  auto* transform = registry.try_get<Transform>(entity);
  if (cam && transform) {
    camera.view = cam->GetView(*transform);
    camera.projection = cam->GetProjection(width, height);
    camera.position = transform->GetInterpolatedPosition();
  } else if (game_scene_->GetCameraMatrices(entity, width, height, view_proj,
                                            sky, position)) {
    camera.projection = view_proj;
    camera.position = position;
  }
  camera.entity = entity;
  camera.background = game_scene_->GetClearColor();
  camera.clear = static_cast<int>(CameraClear::kColor);
  cameras.push_back(camera);
  return cameras;
}

void BgfxApplication::EnsureOffscreen(OffscreenTarget& target, uint32_t width,
                                      uint32_t height, bool need_staging,
                                      bool use_macos_surface) {
#if !defined(__APPLE__) || defined(__EMSCRIPTEN__)
  use_macos_surface = false;
#else
  use_macos_surface =
      use_macos_surface && (&target == &scene_target_) && scene_surface_;
  if (use_macos_surface) {
    width = std::max(2u, (width + 1u) & ~1u);
    height = std::max(2u, (height + 1u) & ~1u);
  }
#endif
  if (bgfx::isValid(target.fb) && target.width == width &&
      target.height == height &&
      target.uses_imported_surface == use_macos_surface &&
      (!need_staging || bgfx::isValid(target.staging))) {
    return;
  }
  DestroyOffscreen(target);
  target.width = width;
  target.height = height;
  target.uses_imported_surface = false;
  target.pipelines.EnsureInit(shaders_, resources_);

  const uint16_t uw = static_cast<uint16_t>(width);
  const uint16_t uh = static_cast<uint16_t>(height);
  const uint64_t rt_clamp =
      BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (use_macos_surface && scene_surface_->Resize(width, height)) {
    const uint64_t e0 = scene_surface_->ExternalColorTexture(0);
    const uint64_t e1 = scene_surface_->ExternalColorTexture(1);
    if (e0 != 0 && e1 != 0) {
      target.color = bgfx::createTexture2D(
          uw, uh, false, 1, bgfx::TextureFormat::RGBA8, rt_clamp, nullptr, e0);
      target.alt_color = bgfx::createTexture2D(
          uw, uh, false, 1, bgfx::TextureFormat::RGBA8, rt_clamp, nullptr, e1);
      target.fb = bgfx::createFrameBuffer(1, &target.color, false);
      target.alt_fb = bgfx::createFrameBuffer(1, &target.alt_color, false);
      target.uses_imported_surface = true;
      scene_color_slot_ = 0;
    }
  }
#endif

  if (!bgfx::isValid(target.fb)) {
    target.color = bgfx::createTexture2D(uw, uh, false, 1,
                                         bgfx::TextureFormat::RGBA8, rt_clamp);
    target.fb = bgfx::createFrameBuffer(1, &target.color, false);
  }

  if (need_staging) {
    target.staging =
        bgfx::createTexture2D(uw, uh, false, 1, bgfx::TextureFormat::RGBA8,
                              BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);
  }
}

void BgfxApplication::DestroyOffscreen(OffscreenTarget& target) {
  if (!bgfx::isValid(target.fb) && !bgfx::isValid(target.staging)) {
    target.pipelines.Shutdown();
    return;
  }
  const bool had_imported_surface =
      (&target == &scene_target_) && target.uses_imported_surface;
  if (bgfx::isValid(target.alt_fb)) {
    bgfx::destroy(target.alt_fb);
    target.alt_fb = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(target.fb)) {
    bgfx::destroy(target.fb);
    target.fb = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(target.alt_color)) {
    bgfx::destroy(target.alt_color);
    target.alt_color = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(target.color)) {
    bgfx::destroy(target.color);
    target.color = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(target.staging)) {
    bgfx::destroy(target.staging);
    target.staging = BGFX_INVALID_HANDLE;
  }
  target.pipelines.Shutdown();
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (had_imported_surface && scene_surface_) {
    // Drain bgfx's render thread so imported external MTLTexture handles are
    // fully released before MetalViewportSurface::Reset() frees them.
    if (bgfx_initialized_) {
      last_bgfx_frame_ = bgfx::frame();
      last_bgfx_frame_ = bgfx::frame();
    }
    scene_surface_->Reset();
  }
#else
  (void)had_imported_surface;
#endif
  target.width = target.height = 0;
  target.uses_imported_surface = false;
  std::lock_guard<std::mutex> lock(target.mutex);
  target.has_pixels = false;
  target.readback_pending = false;
  target.pending_frame_id = 0;
  target.ready_bgfx_frame = 0;
}

void BgfxApplication::QueueReadback(OffscreenTarget& target,
                                    bgfx::ViewId blit_view,
                                    bgfx::TextureHandle src_tex) {
  if (!bgfx::isValid(src_tex) || !bgfx::isValid(target.staging)) return;
  const size_t bytes = size_t(target.width) * target.height * 4u;
  std::lock_guard<std::mutex> lock(target.mutex);
  if (target.readback_pending) return;
  if (target.staging_pixels.size() != bytes)
    target.staging_pixels.resize(bytes);
  if (target.pixels.size() != bytes) target.pixels.resize(bytes);

  bgfx::setViewName(blit_view, "Readback Blit");
  bgfx::blit(blit_view, bgfx::TextureRegion{target.staging},
             bgfx::TextureRegion{src_tex});
  target.ready_bgfx_frame = bgfx::read(bgfx::TextureRegion{target.staging},
                                       target.staging_pixels.data());
  target.readback_pending = true;
  target.pending_frame_id = frame_counter_;
}

void BgfxApplication::FinalizeReadback(OffscreenTarget& target) {
  std::lock_guard<std::mutex> lock(target.mutex);
  if (!target.readback_pending) return;
  if (last_bgfx_frame_ < target.ready_bgfx_frame) return;

  if (bgfx::getCaps()->originBottomLeft) {
    FlipRowsRgba8(target.staging_pixels, target.width, target.height);
  }
  target.pixels.swap(target.staging_pixels);
  target.has_pixels = true;
  target.frame_id = target.pending_frame_id;
  target.readback_pending = false;
}

void BgfxApplication::FinalizeAllReadbacks() {
  FinalizeReadback(scene_target_);
  FinalizeReadback(preview_target_);
  FinalizeReadback(ui_preview_target_);
  FinalizeReadback(capture_target_);
  FinalizeReadback(record_target_);
}

void BgfxApplication::FlushAndWait() {
  if (!bgfx_initialized_) return;
  for (int i = 0; i < 6; ++i) {
    last_bgfx_frame_ = bgfx::frame();
    FinalizeAllReadbacks();
    if (!scene_target_.readback_pending && !preview_target_.readback_pending &&
        !ui_preview_target_.readback_pending &&
        !capture_target_.readback_pending && !record_target_.readback_pending &&
        i >= 1) {
      break;
    }
  }
}

void BgfxApplication::RenderCameraToTarget(
    gfx::BgfxSceneRenderer& renderer, PipelineSet& pipelines,
    const RenderCamera& cam, RenderSettings settings,
    bgfx::FrameBufferHandle out_fb, uint32_t out_w, uint32_t out_h,
    bool is_main_view, bool editor_fast_mode, const UI::UIDrawData* overlay_ui,
    bgfx::ViewId& view_cursor, uint32_t& draw_calls, uint32_t& culled_draws,
    uint32_t& instanced_batches, bool invoke_render_hooks,
    std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>>* hook_insertions) {
  if (out_w == 0 || out_h == 0) return;

  // Keep scene_renderer_'s uniform gating (volumetric fog, soft shadows, AO)
  // synchronized with this pass's `editor_fast_mode` so offscreen full-quality
  // captures don't dispatch volumetric fog while sampling analytical fog.
  const bool prev_fast_mode = renderer.EditorFastMode();
  struct RestoreFastMode {
    gfx::BgfxSceneRenderer& r;
    bool prev;
    ~RestoreFastMode() { r.SetEditorFastMode(prev); }
  } restore_fast_mode{renderer, prev_fast_mode};
  renderer.SetEditorFastMode(editor_fast_mode);

  const bgfx::Caps* caps = bgfx::getCaps();
  const bool is_webgl = shaders_.IsWebGlBackend();
  const bool can_deferred =
      !is_webgl && ((caps->supported & BGFX_CAPS_COMPUTE) != 0);
  bgfx::ViewId next_hook_view = gfx::Views::kHookViewBase;
  bgfx::ViewId current_anchor_view = view_cursor;
  auto hook_invoker = [&](RenderPassEvent ev, RenderContext& ctx) {
    if (!invoke_render_hooks) return;
    ctx.allocate_view = [&]() -> uint16_t {
      if (next_hook_view >=
          gfx::Views::kHookViewBase + gfx::Views::kMaxHookViews) {
        return 0xffff;
      }
      const bgfx::ViewId hv = next_hook_view++;
      if (hook_insertions) {
        hook_insertions->emplace_back(current_anchor_view, hv);
      }
      return hv;
    };
    RenderHooks::Instance().Invoke(ev, ctx);
  };

  // kBeforeShadows hook before render target sizing & shadow maps
  if (invoke_render_hooks) {
    RenderContext ctx{settings,
                      cam,
                      settings.pipeline,
                      out_w,
                      out_h,
                      bgfx::kInvalidHandle,
                      bgfx::kInvalidHandle,
                      out_fb.idx,
                      nullptr};
    current_anchor_view = view_cursor;
    hook_invoker(RenderPassEvent::kBeforeShadows, ctx);
  }

  const bool use_deferred =
      can_deferred && settings.pipeline == RenderPipelineType::kDeferred;

  glm::vec2 dyn_scale{1.0f, 1.0f};
  const glm::uvec2 rsize = gfx::BgfxPostProcess::ComputeRenderSize(
      out_w, out_h, settings, editor_fast_mode, &dyn_scale);
  if (is_main_view) {
    last_scene_dynamic_scale_ = dyn_scale;
  }

  const bool use_taa =
      !editor_fast_mode && is_main_view &&
      settings.anti_aliasing == RenderSettings::AntiAliasing::kTaa;
  const glm::vec2 jitter_ndc = use_taa
                                   ? gfx::BgfxPostProcess::ComputeTaaJitterNdc(
                                         frame_counter_, rsize.x, rsize.y)
                                   : glm::vec2(0.0f);

  const glm::mat4 proj_render = gfx::MakeRenderProjection(
      cam.projection, !caps->homogeneousDepth, caps->homogeneousDepth);
  const glm::mat4 cur_vp = proj_render * cam.view;
  if (!pipelines.has_prev_vp) {
    pipelines.prev_view_proj = cur_vp;
    pipelines.has_prev_vp = true;
  }

  // CSM Shadows (4 cascades)
  renderer.RenderShadows(view_cursor, cam);
  view_cursor = static_cast<bgfx::ViewId>(view_cursor + 4);

  gfx::PipelineFrameInput pinput{
      renderer,
      shaders_,
      resources_,
      cam,
      settings,
      pipelines.prev_view_proj,
      jitter_ndc,
      rsize.x,
      rsize.y,
      view_cursor,
      editor_fast_mode,
      use_taa,
      frame_counter_,
      is_main_view,
      [&](RenderPassEvent ev, RenderContext& ctx) {
        switch (ev) {
          case RenderPassEvent::kAfterGBuffer:
            current_anchor_view =
                static_cast<bgfx::ViewId>(pinput.base_view + 6);
            break;
          case RenderPassEvent::kAfterOpaque:
            current_anchor_view = static_cast<bgfx::ViewId>(
                pinput.base_view +
                (use_deferred ? gfx::DeferredPipeline::kLighting : 4));
            break;
          case RenderPassEvent::kAfterSkybox:
            current_anchor_view = static_cast<bgfx::ViewId>(
                pinput.base_view +
                (use_deferred ? gfx::DeferredPipeline::kSkybox : 5));
            break;
          case RenderPassEvent::kAfterTransparents:
          default:
            current_anchor_view = static_cast<bgfx::ViewId>(
                pinput.base_view +
                (use_deferred ? gfx::DeferredPipeline::kOutlines : 8));
            break;
        }
        hook_invoker(ev, ctx);
      },
  };

  gfx::PipelineOutput pout;
  if (use_deferred) {
    pout = pipelines.deferred.Execute(pinput);
    view_cursor = static_cast<bgfx::ViewId>(view_cursor +
                                            gfx::DeferredPipeline::kViewCount);
  } else {
    pout = pipelines.forward_plus.Execute(pinput);
    view_cursor = static_cast<bgfx::ViewId>(
        view_cursor + gfx::ForwardPlusPipeline::kViewCount);
  }
  const glm::mat4 last_view_proj = pipelines.prev_view_proj;
  pipelines.prev_view_proj = cur_vp;
  glm::mat4 jittered_proj = proj_render;
  jittered_proj[2][0] += jitter_ndc.x;
  jittered_proj[2][1] += jitter_ndc.y;

  draw_calls += pout.draw_calls;
  culled_draws += pout.culled_draws;
  instanced_batches += pout.instanced_batches;

  // Post-processing (FSR 1, TAA/FXAA, Kawase Bloom, Uber Grading + Tonemap)
  const bgfx::ViewId post_base = view_cursor;
  if (IsMapLoading()) exposure_settling_ = kExposureSettlingFrames;
  const float exposure_dt = GetLastDeltaMs() > 0.0
                                ? static_cast<float>(GetLastDeltaMs() / 1000.0)
                                : (1.0f / 60.0f);
  pipelines.post.SetExposureTiming(
      exposure_dt, exposure_settling_ > 0 || capture_after_load_);
  if (is_main_view && exposure_settling_ > 0) --exposure_settling_;
  pipelines.post.Execute(
      post_base, pout.hdr_color, pout.velocity, pout.hdr_fb, pout.depth,
      rsize.x, rsize.y, out_fb, out_w, out_h, cam, settings, jittered_proj,
      last_view_proj, jitter_ndc, editor_fast_mode, is_main_view,
      [&](RenderPassEvent ev, RenderContext& ctx) {
        current_anchor_view = static_cast<bgfx::ViewId>(
            ev == RenderPassEvent::kBeforePostProcess
                ? (post_base - 1)
                : (post_base + gfx::BgfxPostProcess::kViewCount - 1));
        hook_invoker(ev, ctx);
      },
      draw_calls);
  view_cursor =
      static_cast<bgfx::ViewId>(view_cursor + gfx::BgfxPostProcess::kViewCount);

  // UI Toolkit overlay pass (window or capture)
  if (overlay_ui) {
    const bgfx::ViewId ui_view = view_cursor++;
    ui_renderer_.Render(ui_view, out_fb, *overlay_ui, out_w, out_h, false, 0,
                        &draw_calls);
    if (invoke_render_hooks) {
      current_anchor_view = ui_view;
      RenderContext ctx{settings,
                        cam,
                        settings.pipeline,
                        out_w,
                        out_h,
                        bgfx::kInvalidHandle,
                        bgfx::kInvalidHandle,
                        out_fb.idx,
                        nullptr};
      hook_invoker(RenderPassEvent::kAfterUI, ctx);
    }
  } else if (invoke_render_hooks) {
    current_anchor_view = static_cast<bgfx::ViewId>(view_cursor - 1);
    RenderContext ctx{settings,
                      cam,
                      settings.pipeline,
                      out_w,
                      out_h,
                      bgfx::kInvalidHandle,
                      bgfx::kInvalidHandle,
                      out_fb.idx,
                      nullptr};
    hook_invoker(RenderPassEvent::kAfterUI, ctx);
  }
}

void BgfxApplication::ApplyViewOrder(
    const std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>>& hook_insertions) {
  if (hook_insertions.empty()) {
    bgfx::setViewOrder();
    return;
  }
  std::vector<bgfx::ViewId> order;
  order.reserve(256);
  std::unordered_set<bgfx::ViewId> injected;
  for (const auto& [anchor, hv] : hook_insertions) {
    (void)anchor;
    injected.insert(hv);
  }
  for (bgfx::ViewId v = 0; v < 256; ++v) {
    if (injected.contains(v)) continue;
    order.push_back(v);
    for (const auto& [anchor, hv] : hook_insertions) {
      if (anchor == v) {
        order.push_back(hv);
      }
    }
  }
  bgfx::setViewOrder(0, static_cast<uint16_t>(order.size()), order.data());
}

void BgfxApplication::Render() {
  last_render_skipped_ = false;
  if (!bgfx_initialized_ || !game_scene_) {
    last_render_skipped_ = true;
    return;
  }

  MERCURY_PROFILE_SCOPE_CAT("bgfx_render", "render");
  frame_counter_++;
  resources_.Tick(frame_counter_);

  // Wire shader hot-reload callback once when the active MapScene enables it.
  if (auto* map_scene = dynamic_cast<MapScene*>(game_scene_.get());
      map_scene && map_scene->HasHotReload()) {
    if (shader_reload_wired_scene_ != map_scene) {
      shader_reload_wired_scene_ = map_scene;
      map_scene->HotReload().SetShaderReloadCallback(
          [this](std::string_view name) {
            return shaders_.ReloadShader(std::string(name).c_str());
          });
    }
  } else {
    shader_reload_wired_scene_ = nullptr;
  }

  // A scripted capture counts the frames of the loaded map.
  if (capture_after_load_ && IsMapLoading()) ++capture_frame_;
  const bool capture_due =
      !capture_path_.empty() && frame_counter_ >= capture_frame_;
  const double record_dt =
      (IsHeadless() && !HasInputScript()) ? (1000.0 / 60.0) : GetLastDeltaMs();
  const bool recording_due = video_recorder_.IsRecording() &&
                             video_recorder_.ShouldCaptureFrame(record_dt);

  const uint32_t window_width = static_cast<uint32_t>(std::max(1, GetWidth()));
  const uint32_t window_height =
      static_cast<uint32_t>(std::max(1, GetHeight()));
  const uint32_t view_width = scene_texture_enabled_ && scene_target_.width > 0
                                  ? scene_target_.width
                                  : window_width;
  const uint32_t view_height =
      scene_texture_enabled_ && scene_target_.height > 0 ? scene_target_.height
                                                         : window_height;

  std::vector<RenderCamera> cameras = FrameCameras(
      static_cast<float>(view_width), static_cast<float>(view_height));

  // Sync dynamic RenderTexture targets
  std::unordered_set<std::string> active_rts;
  std::unordered_map<std::string, bgfx::TextureHandle> rt_map;
  for (const RenderCamera& cam : cameras) {
    if (cam.target_texture.empty()) continue;
    active_rts.insert(cam.target_texture);
    OffscreenTarget& rt = render_texture_targets_[cam.target_texture];
    const uint32_t w =
        static_cast<uint32_t>(std::clamp(cam.target_width, 1, 8192));
    const uint32_t h =
        static_cast<uint32_t>(std::clamp(cam.target_height, 1, 8192));
    EnsureOffscreen(rt, w, h, false, false);
    if (bgfx::isValid(rt.color)) rt_map[cam.target_texture] = rt.color;
  }
  scene_renderer_.SetRenderTextures(rt_map);
  for (auto it = render_texture_targets_.begin();
       it != render_texture_targets_.end();) {
    if (!active_rts.contains(it->first)) {
      DestroyOffscreen(it->second);
      it = render_texture_targets_.erase(it);
    } else {
      ++it;
    }
  }

  {
    MERCURY_PROFILE_SCOPE_CAT("sync_scene", "render");
    static const bool benchmark = std::getenv("MERCURY_BENCH_FRAMES");
    scene_renderer_.SetWaitForGI(IsHeadless() || benchmark ||
                                 !capture_path_.empty());
    scene_renderer_.SyncScene(*game_scene_);
  }
  const RenderSettings render_settings = game_scene_->GetRenderSettings();

  const UI::UIDrawData* game_ui = nullptr;
  if ((!IsHeadless() || recording_due || capture_due) &&
      !scene_texture_enabled_) {
    game_ui = game_scene_->GetUIDrawData();
  }

  const RenderCamera* main = nullptr;
  for (const RenderCamera& cam : cameras) {
    if (cam.target_texture.empty() && !cam.overlay) {
      main = &cam;
      break;
    }
  }
  if (main) {
    scene_renderer_.SetProbeBackground(main->background);
  }

  uint32_t frame_draw_calls = 0;
  uint32_t frame_culled = 0;
  uint32_t frame_instanced = 0;
  std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>> hook_insertions;
  bgfx::ViewId view_cursor = gfx::Views::kFrameBase;

  // 1. Render offscreen RenderTexture cameras first
  for (const RenderCamera& cam : cameras) {
    if (cam.target_texture.empty()) continue;
    auto it = render_texture_targets_.find(cam.target_texture);
    if (it == render_texture_targets_.end() || !bgfx::isValid(it->second.fb)) {
      continue;
    }
    scene_renderer_.SetShowSkyPanorama(cam.clear ==
                                       static_cast<int>(CameraClear::kSkybox));
    RenderCameraToTarget(scene_renderer_, it->second.pipelines, cam,
                         render_settings, it->second.fb, it->second.width,
                         it->second.height, false, false, nullptr, view_cursor,
                         frame_draw_calls, frame_culled, frame_instanced, false,
                         nullptr);
  }

  // 2. Main window (if windowed and not purely hidden behind offscreen editor
  // viewport)
  if (!IsHeadless() && main) {
    scene_renderer_.SetShowSkyPanorama(main->clear ==
                                       static_cast<int>(CameraClear::kSkybox));
    RenderCameraToTarget(scene_renderer_, main_pipelines_, *main,
                         render_settings, BGFX_INVALID_HANDLE, window_width,
                         window_height, true, false, game_ui, view_cursor,
                         frame_draw_calls, frame_culled, frame_instanced, true,
                         &hook_insertions);
  }

  // 3. Editor Scene viewport offscreen target
  int converted_slot = -1;
  uint64_t converted_gen = 0;
  if (scene_texture_enabled_ && bgfx::isValid(scene_target_.fb) && main) {
    const int active_slot =
        scene_target_.uses_imported_surface ? scene_color_slot_ : 0;
    const bgfx::FrameBufferHandle target_fb =
        (active_slot == 1 && bgfx::isValid(scene_target_.alt_fb))
            ? scene_target_.alt_fb
            : scene_target_.fb;
    const bgfx::TextureHandle target_color =
        (active_slot == 1 && bgfx::isValid(scene_target_.alt_color))
            ? scene_target_.alt_color
            : scene_target_.color;

    scene_renderer_.SetShowSkyPanorama(main->clear ==
                                       static_cast<int>(CameraClear::kSkybox));
    RenderCameraToTarget(scene_renderer_, scene_target_.pipelines, *main,
                         render_settings, target_fb, scene_target_.width,
                         scene_target_.height, IsHeadless(), editor_fast_mode_,
                         nullptr, view_cursor, frame_draw_calls, frame_culled,
                         frame_instanced, IsHeadless(),
                         IsHeadless() ? &hook_insertions : nullptr);

    if (scene_target_.uses_imported_surface) {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      converted_slot = active_slot;
      converted_gen = scene_surface_->Generation();
      scene_color_slot_ =
          (scene_color_slot_ + 1) % gfx::MetalViewportSurface::kColorSlots;
#endif
    } else if (bgfx::isValid(scene_target_.staging)) {
      QueueReadback(scene_target_, view_cursor++, target_color);
    }
  }

  // 4. Editor Camera Preview offscreen target
  if (preview_camera_ != entt::null && bgfx::isValid(preview_target_.fb)) {
    std::vector<RenderCamera> all =
        FrameCameras(static_cast<float>(preview_target_.width),
                     static_cast<float>(preview_target_.height));
    const RenderCamera* pcam = nullptr;
    for (const RenderCamera& c : all) {
      if (c.entity == preview_camera_) {
        pcam = &c;
        break;
      }
    }
    if (pcam) {
      RenderSettings psettings = render_settings;
      psettings.pipeline = RenderPipelineType::kForwardPlus;
      scene_renderer_.SetShowSkyPanorama(
          pcam->clear == static_cast<int>(CameraClear::kSkybox));
      RenderCameraToTarget(scene_renderer_, preview_target_.pipelines, *pcam,
                           psettings, preview_target_.fb, preview_target_.width,
                           preview_target_.height, false, true, nullptr,
                           view_cursor, frame_draw_calls, frame_culled,
                           frame_instanced, false, nullptr);
      QueueReadback(preview_target_, view_cursor++, preview_target_.color);
    }
  }

  // 5. Editor UI Builder Preview offscreen target
  if (ui_preview_data_ && bgfx::isValid(ui_preview_target_.fb)) {
    const bgfx::ViewId uv = view_cursor++;
    ui_preview_renderer_.Render(
        uv, ui_preview_target_.fb, *ui_preview_data_, ui_preview_target_.width,
        ui_preview_target_.height, true,
        PackSrgbClearColor(ui_preview_background_), &frame_draw_calls);
    QueueReadback(ui_preview_target_, view_cursor++, ui_preview_target_.color);
  }

  // 6. Offscreen PNG Capture (headful & headless, with warmup frames for
  // TAA/SSR)
  constexpr uint64_t kCaptureWarmupFrames = 40;
  const bool capture_warming =
      main && !capture_path_.empty() &&
      (frame_counter_ + kCaptureWarmupFrames >= capture_frame_);
  const bool offscreen_capturing =
      capture_warming && frame_counter_ >= capture_frame_;
  if (capture_warming) {
    const uint32_t w = (capture_width_ > 0)
                           ? std::clamp(capture_width_, 64u, 3840u)
                           : std::max(1u, window_width);
    const uint32_t h = (capture_height_ > 0)
                           ? std::clamp(capture_height_, 64u, 2160u)
                           : std::max(1u, window_height);
    EnsureOffscreen(capture_target_, w, h, true, false);
    scene_renderer_.SetShowSkyPanorama(main->clear ==
                                       static_cast<int>(CameraClear::kSkybox));
    RenderCameraToTarget(
        scene_renderer_, capture_target_.pipelines, *main, render_settings,
        capture_target_.fb, w, h, true, false,
        offscreen_capturing ? game_ui : nullptr, view_cursor, frame_draw_calls,
        frame_culled, frame_instanced, IsHeadless() && offscreen_capturing,
        (IsHeadless() && offscreen_capturing) ? &hook_insertions : nullptr);
    if (offscreen_capturing) {
      QueueReadback(capture_target_, view_cursor++, capture_target_.color);
    }
  }

  // 7. FFmpeg gameplay clip recording
  const bool recording_frame = recording_due && main;
  if (recording_frame) {
    const uint32_t w = video_recorder_.Width();
    const uint32_t h = video_recorder_.Height();
    EnsureOffscreen(record_target_, w, h, true, false);
    scene_renderer_.SetShowSkyPanorama(main->clear ==
                                       static_cast<int>(CameraClear::kSkybox));
    RenderCameraToTarget(scene_renderer_, record_target_.pipelines, *main,
                         render_settings, record_target_.fb, w, h, false, false,
                         game_ui, view_cursor, frame_draw_calls, frame_culled,
                         frame_instanced, false, nullptr);
    QueueReadback(record_target_, view_cursor++, record_target_.color);
  }

  scene_renderer_.SetLastFrameDrawStats(
      {frame_draw_calls, frame_culled, frame_instanced});
  {
    const RenderStats rs = GetRenderStats();
    Profiler::SetCounter("draw_calls", static_cast<double>(rs.draw_calls));
    Profiler::SetCounter("proxies", static_cast<double>(rs.proxies));
    Profiler::SetCounter("meshes", static_cast<double>(rs.meshes));
    Profiler::SetCounter("textures", static_cast<double>(rs.textures));
    Profiler::SetCounter("ui_renderables",
                         static_cast<double>(rs.ui_renderables));
    // Of the last frame the GPU finished.
    const bgfx::Stats* stats = bgfx::getStats();
    if (stats && stats->gpuTimerFreq > 0) {
      const double ms =
          1000.0 *
          static_cast<double>(stats->gpuTimeEnd - stats->gpuTimeBegin) /
          static_cast<double>(stats->gpuTimerFreq);
      if (ms >= 0.0) {
        gpu_ms_ = gpu_ms_ > 0.0 ? gpu_ms_ * 0.95 + ms * 0.05 : ms;
        Profiler::SetCounter("gpu_ms", gpu_ms_);
      }
      // Passes of the same name (cascades, bloom levels) count as one.
      if (gpu_passes_) {
        std::map<std::string, double> sums;
        for (uint16_t i = 0; i < stats->numViewStats; ++i) {
          const bgfx::ViewStats& v = stats->viewStats[i];
          sums[v.name] += 1000.0 *
                          static_cast<double>(v.gpuTimeEnd - v.gpuTimeBegin) /
                          static_cast<double>(stats->gpuTimerFreq);
        }
        for (auto& [name, total] : gpu_pass_totals_) total.second++;
        for (const auto& [name, pass_ms] : sums) {
          auto& total = gpu_pass_totals_[name];
          total.first += pass_ms;
          total.second = std::max<uint64_t>(total.second, 1);
        }
        for (const auto& [name, total] : gpu_pass_totals_) {
          Profiler::SetCounter("gpu " + name,
                               total.first / static_cast<double>(total.second));
        }
      }
    }
  }

  ApplyViewOrder(hook_insertions);
  {
    // Encodes the frame and waits for the GPU or the display.
    MERCURY_PROFILE_SCOPE_CAT("bgfx_frame", "render");
    last_bgfx_frame_ = bgfx::frame();
  }
  FinalizeAllReadbacks();

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (converted_slot >= 0 && scene_surface_) {
    // bgfx encodes the frame on its own thread. The next frame() returns only
    // once that is done, so the conversion is sure to queue up behind the scene
    // it reads.
    last_bgfx_frame_ = bgfx::frame();
    FinalizeAllReadbacks();
    scene_surface_->ConvertFromSlotAsync(converted_slot, frame_counter_,
                                         converted_gen);
  }
#else
  (void)converted_slot;
  (void)converted_gen;
#endif

  if (offscreen_capturing) {
    FlushAndWait();
    int cw = 0;
    int ch = 0;
    std::vector<uint8_t> rgba;
    if (CopyOffscreen(capture_target_, cw, ch, rgba, nullptr)) {
      WriteCapture(rgba, static_cast<uint32_t>(cw), static_cast<uint32_t>(ch));
    }
  }
  if (recording_frame) {
    FlushAndWait();
    int rw = 0;
    int rh = 0;
    std::vector<uint8_t> rgba;
    if (CopyOffscreen(record_target_, rw, rh, rgba, nullptr)) {
      video_recorder_.WriteFrame(rgba.data(), rgba.size());
      if (record_quit_ && !video_recorder_.IsRecording()) {
        Quit();
      }
    }
  }
}

void BgfxApplication::EnableSceneTexture(bool enabled) {
  scene_texture_enabled_ = enabled;
  if (game_scene_) {
    const float w = enabled && scene_target_.width
                        ? static_cast<float>(scene_target_.width)
                        : static_cast<float>(GetWidth());
    const float h = enabled && scene_target_.height
                        ? static_cast<float>(scene_target_.height)
                        : static_cast<float>(GetHeight());
    game_scene_->SetWidth(w);
    game_scene_->SetHeight(h);
  }
}

void BgfxApplication::SetEditorFastMode(bool enabled) {
  if (editor_fast_mode_ == enabled) return;
  editor_fast_mode_ = enabled;
  scene_renderer_.SetEditorFastMode(enabled);
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (bgfx_initialized_ && scene_target_.width > 0 &&
      scene_target_.height > 0 && scene_surface_) {
    EnsureOffscreen(scene_target_, scene_target_.width, scene_target_.height,
                    true, enabled);
  }
#endif
}

void* BgfxApplication::AcquireSceneSurfaceMacOS(int& width, int& height,
                                                uint64_t* frame_id) {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (scene_target_.uses_imported_surface && scene_surface_) {
    return scene_surface_->AcquireLatest(width, height, frame_id);
  }
#endif
  width = height = 0;
  if (frame_id) *frame_id = 0;
  return nullptr;
}

void BgfxApplication::SetSceneViewportSize(int width, int height) {
  if (!bgfx_initialized_) return;
  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 8192));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 8192));
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  const bool use_surface = editor_fast_mode_ && scene_surface_ != nullptr;
#else
  const bool use_surface = false;
#endif
  EnsureOffscreen(scene_target_, w, h, true, use_surface);
  if (scene_texture_enabled_ && game_scene_) {
    game_scene_->SetWidth(static_cast<float>(scene_target_.width));
    game_scene_->SetHeight(static_cast<float>(scene_target_.height));
  }
}

bool BgfxApplication::CopyOffscreen(OffscreenTarget& target, int& width,
                                    int& height, std::vector<uint8_t>& rgba_out,
                                    uint64_t* frame_id) {
  std::lock_guard<std::mutex> lock(target.mutex);
  if (!target.has_pixels || target.width == 0 || target.height == 0) {
    return false;
  }
  width = static_cast<int>(target.width);
  height = static_cast<int>(target.height);
  rgba_out = target.pixels;
  if (frame_id) *frame_id = target.frame_id;
  return true;
}

size_t BgfxApplication::CopyOffscreenDirect(OffscreenTarget& target,
                                            uint64_t last_frame_id,
                                            bool swap_rb, int& width,
                                            int& height, uint64_t* frame_id,
                                            uint8_t* dst, size_t dst_cap) {
  std::lock_guard<std::mutex> lock(target.mutex);
  if (!target.has_pixels || target.width == 0 || target.height == 0) return 0;
  const size_t bytes = size_t(target.width) * target.height * 4u;
  width = static_cast<int>(target.width);
  height = static_cast<int>(target.height);
  if (frame_id) *frame_id = target.frame_id;
  if (last_frame_id != 0 && target.frame_id == last_frame_id) return 0;
  // Without room for the pixels this is a question about their size.
  if (!dst || dst_cap < bytes) return bytes;

  if (swap_rb) {
    const uint8_t* src = target.pixels.data();
    for (size_t i = 0; i < bytes; i += 4) {
      dst[i + 0] = src[i + 2];
      dst[i + 1] = src[i + 1];
      dst[i + 2] = src[i + 0];
      dst[i + 3] = src[i + 3];
    }
  } else {
    std::memcpy(dst, target.pixels.data(), bytes);
  }
  return bytes;
}

uint64_t BgfxApplication::OffscreenFrameId(
    const OffscreenTarget& target) const {
  std::lock_guard<std::mutex> lock(target.mutex);
  return target.has_pixels ? target.frame_id : 0;
}

bool BgfxApplication::CopyScenePixels(int& width, int& height,
                                      std::vector<uint8_t>& rgba_out,
                                      uint64_t* frame_id) {
  return CopyOffscreen(scene_target_, width, height, rgba_out, frame_id);
}

size_t BgfxApplication::CopyScenePixelsDirect(uint64_t last_frame_id,
                                              bool swap_rb, int& width,
                                              int& height, uint64_t* frame_id,
                                              uint8_t* dst, size_t dst_cap) {
  return CopyOffscreenDirect(scene_target_, last_frame_id, swap_rb, width,
                             height, frame_id, dst, dst_cap);
}

uint64_t BgfxApplication::SceneFrameId() const {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (scene_target_.uses_imported_surface && scene_surface_) {
    return scene_surface_->LatestFrameId();
  }
#endif
  return OffscreenFrameId(scene_target_);
}

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
bool BgfxApplication::ResizeSceneSurfaceMacOS(uint32_t width, uint32_t height) {
  if (!bgfx_initialized_ || !scene_surface_) return false;
  const uint32_t w = std::clamp(width, 2u, 8192u);
  const uint32_t h = std::clamp(height, 2u, 8192u);
  EnsureOffscreen(scene_target_, w, h, /*need_staging=*/false,
                  /*use_macos_surface=*/true);
  if (!scene_target_.uses_imported_surface ||
      !bgfx::isValid(scene_target_.fb)) {
    return false;
  }
  if (scene_texture_enabled_ && game_scene_) {
    game_scene_->SetWidth(static_cast<float>(scene_target_.width));
    game_scene_->SetHeight(static_cast<float>(scene_target_.height));
  }
  return true;
}

bool BgfxApplication::RenderSceneToMacosSurfaceNow(int& out_slot,
                                                   uint64_t& out_frame_id,
                                                   uint64_t& out_generation,
                                                   std::string* why) {
  out_slot = -1;
  out_frame_id = 0;
  out_generation = 0;
  if (why) why->clear();
  auto fail = [why](const char* r) {
    if (why) *why = r;
    return false;
  };
  if (!bgfx_initialized_ || !game_scene_) return fail("renderer not ready");
  if (!scene_target_.uses_imported_surface || !scene_surface_ ||
      !bgfx::isValid(scene_target_.fb)) {
    return fail("macOS MetalViewportSurface not bound");
  }

  frame_counter_++;
  resources_.Tick(frame_counter_);
  scene_renderer_.SetWaitForGI(false);
  scene_renderer_.SyncScene(*game_scene_);

  const std::vector<RenderCamera> cameras =
      FrameCameras(static_cast<float>(scene_target_.width),
                   static_cast<float>(scene_target_.height));
  const RenderCamera* main = nullptr;
  for (const RenderCamera& cam : cameras) {
    if (cam.target_texture.empty() && !cam.overlay) {
      main = &cam;
      break;
    }
  }
  if (!main) return fail("no scene camera available");

  const RenderSettings settings = game_scene_->GetRenderSettings();
  scene_renderer_.SetProbeBackground(main->background);
  scene_renderer_.SetShowSkyPanorama(main->clear ==
                                     static_cast<int>(CameraClear::kSkybox));

  const int active_slot = scene_color_slot_;
  const bgfx::FrameBufferHandle target_fb =
      (active_slot == 1 && bgfx::isValid(scene_target_.alt_fb))
          ? scene_target_.alt_fb
          : scene_target_.fb;

  bgfx::ViewId cursor = gfx::Views::kFrameBase;
  uint32_t dc = 0;
  uint32_t culled = 0;
  uint32_t inst = 0;
  std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>> hook_insertions;

  RenderCameraToTarget(scene_renderer_, scene_target_.pipelines, *main,
                       settings, target_fb, scene_target_.width,
                       scene_target_.height, true, editor_fast_mode_, nullptr,
                       cursor, dc, culled, inst, true, &hook_insertions);
  scene_renderer_.SetLastFrameDrawStats({dc, culled, inst});

  const uint64_t surface_gen = scene_surface_->Generation();
  scene_color_slot_ =
      (scene_color_slot_ + 1) % gfx::MetalViewportSurface::kColorSlots;

  ApplyViewOrder(hook_insertions);
  // First frame() dispatches encoding to bgfx's render thread; second frame()
  // ensures bgfx has committed its Metal command buffer onto idata->queue so
  // ConvertFromSlotAndWait runs immediately behind it on the same queue.
  last_bgfx_frame_ = bgfx::frame();
  last_bgfx_frame_ = bgfx::frame();

  int surf_slot = -1;
  if (!scene_surface_->ConvertFromSlotAndWait(active_slot, frame_counter_,
                                              surface_gen, surf_slot) ||
      surf_slot < 0) {
    return fail("MetalViewportSurface GPU NV12 conversion failed");
  }

  out_slot = surf_slot;
  out_frame_id = frame_counter_;
  out_generation = surface_gen;
  return true;
}
#endif

bool BgfxApplication::RenderScenePixelsNow(std::vector<uint8_t>* rgba,
                                           int* width, int* height,
                                           std::string* why) {
  if (why) why->clear();
  auto fail = [why](const char* r) {
    if (why) *why = r;
    return false;
  };
  if (!rgba || !width || !height) return fail("invalid output pointers");
  if (!bgfx_initialized_ || !game_scene_) return fail("renderer not ready");

  const uint32_t w =
      *width > 0 ? static_cast<uint32_t>(std::clamp(*width, 1, 8192))
                 : (scene_target_.width > 0
                        ? scene_target_.width
                        : static_cast<uint32_t>(std::max(1, GetWidth())));
  const uint32_t h =
      *height > 0 ? static_cast<uint32_t>(std::clamp(*height, 1, 8192))
                  : (scene_target_.height > 0
                         ? scene_target_.height
                         : static_cast<uint32_t>(std::max(1, GetHeight())));

  // Never clobber an active macOS imported IOSurface live viewport target when
  // taking an arbitrary-size CPU readback capture (e.g. CaptureViewport).
  OffscreenTarget& target =
      scene_target_.uses_imported_surface ? capture_target_ : scene_target_;
  EnsureOffscreen(target, w, h, true, false);

  frame_counter_++;
  resources_.Tick(frame_counter_);
  scene_renderer_.SetWaitForGI(false);
  scene_renderer_.SyncScene(*game_scene_);
  const std::vector<RenderCamera> cameras = FrameCameras(
      static_cast<float>(target.width), static_cast<float>(target.height));
  const RenderCamera* main = nullptr;
  for (const RenderCamera& cam : cameras) {
    if (cam.target_texture.empty() && !cam.overlay) {
      main = &cam;
      break;
    }
  }
  if (!main) return fail("no scene camera available");

  const RenderSettings settings = game_scene_->GetRenderSettings();
  scene_renderer_.SetProbeBackground(main->background);
  scene_renderer_.SetShowSkyPanorama(main->clear ==
                                     static_cast<int>(CameraClear::kSkybox));

  bgfx::ViewId cursor = gfx::Views::kFrameBase;
  uint32_t dc = 0;
  uint32_t culled = 0;
  uint32_t inst = 0;
  std::vector<std::pair<bgfx::ViewId, bgfx::ViewId>> hook_insertions;

  // One-shot viewport captures (including camera_override) should not blend
  // velocity/motion-blur from an unrelated previous camera pose.
  target.pipelines.has_prev_vp = false;
  RenderCameraToTarget(scene_renderer_, target.pipelines, *main, settings,
                       target.fb, target.width, target.height, true, false,
                       nullptr, cursor, dc, culled, inst, true,
                       &hook_insertions);
  scene_renderer_.SetLastFrameDrawStats({dc, culled, inst});
  QueueReadback(target, cursor++, target.color);
  ApplyViewOrder(hook_insertions);
  FlushAndWait();

  if (!CopyOffscreen(target, *width, *height, *rgba, nullptr)) {
    return fail("offscreen readback produced no pixels");
  }
  return true;
}

void BgfxApplication::SetPreviewCamera(kEntityId camera, int width,
                                       int height) {
  preview_camera_ = camera;
  if (!bgfx_initialized_) return;
  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 8192));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 8192));
  EnsureOffscreen(preview_target_, w, h, true, false);
}

bool BgfxApplication::CopyPreviewPixels(int& width, int& height,
                                        std::vector<uint8_t>& rgba_out,
                                        uint64_t* frame_id) {
  return CopyOffscreen(preview_target_, width, height, rgba_out, frame_id);
}

size_t BgfxApplication::CopyPreviewPixelsDirect(uint64_t last_frame_id,
                                                bool swap_rb, int& width,
                                                int& height, uint64_t* frame_id,
                                                uint8_t* dst, size_t dst_cap) {
  return CopyOffscreenDirect(preview_target_, last_frame_id, swap_rb, width,
                             height, frame_id, dst, dst_cap);
}

uint64_t BgfxApplication::PreviewFrameId() const {
  return OffscreenFrameId(preview_target_);
}

void BgfxApplication::SetUIPreview(const UI::UIDrawData* draw_data, int width,
                                   int height, glm::vec4 background) {
  ui_preview_data_ = draw_data;
  ui_preview_background_ = background;
  if (!draw_data || !bgfx_initialized_) return;
  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 8192));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 8192));
  EnsureOffscreen(ui_preview_target_, w, h, true, false);
}

bool BgfxApplication::CopyUIPreviewPixels(int& width, int& height,
                                          std::vector<uint8_t>& rgba_out,
                                          uint64_t* frame_id) {
  return CopyOffscreen(ui_preview_target_, width, height, rgba_out, frame_id);
}

size_t BgfxApplication::CopyUIPreviewPixelsDirect(
    uint64_t last_frame_id, bool swap_rb, int& width, int& height,
    uint64_t* frame_id, uint8_t* dst, size_t dst_cap) {
  return CopyOffscreenDirect(ui_preview_target_, last_frame_id, swap_rb, width,
                             height, frame_id, dst, dst_cap);
}

uint64_t BgfxApplication::UIPreviewFrameId() const {
  return OffscreenFrameId(ui_preview_target_);
}

bool BgfxApplication::StepUIPreviewOnly(bool submit_draw) {
  if (!bgfx_initialized_) return false;
  if (submit_draw && ui_preview_data_ && bgfx::isValid(ui_preview_target_.fb)) {
    frame_counter_++;
    bgfx::ViewId v = gfx::Views::kFrameBase;
    uint32_t dc = 0;
    ui_preview_renderer_.Render(
        v++, ui_preview_target_.fb, *ui_preview_data_, ui_preview_target_.width,
        ui_preview_target_.height, true,
        PackSrgbClearColor(ui_preview_background_), &dc);
    QueueReadback(ui_preview_target_, v++, ui_preview_target_.color);
    bgfx::setViewOrder();
  }
  last_bgfx_frame_ = bgfx::frame();
  FinalizeAllReadbacks();
  return true;
}

bool BgfxApplication::HasPendingReadback() const {
  auto target_pending = [](const OffscreenTarget& target, bool require_first) {
    std::lock_guard<std::mutex> lock(target.mutex);
    if (target.readback_pending) return true;
    return require_first && bgfx::isValid(target.fb) && !target.has_pixels;
  };
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (scene_target_.uses_imported_surface && scene_surface_) {
    if (scene_texture_enabled_ && scene_surface_->HasPendingConversion()) {
      return true;
    }
  } else
#endif
      if (target_pending(scene_target_, scene_texture_enabled_)) {
    return true;
  }
  if (target_pending(preview_target_, preview_camera_ != entt::null)) {
    return true;
  }
  if (target_pending(ui_preview_target_, ui_preview_data_ != nullptr)) {
    return true;
  }
  return false;
}

bool BgfxApplication::RenderUIPreviewPixelsNow(const UI::UIDrawData& draw_data,
                                               int width, int height,
                                               glm::vec4 background,
                                               std::vector<uint8_t>* rgba,
                                               std::string* why) {
  if (why) why->clear();
  auto fail = [why](const char* r) {
    if (why) *why = r;
    return false;
  };
  if (!rgba || width <= 0 || height <= 0) {
    return fail("invalid UI preview arguments");
  }
  if (!bgfx_initialized_) return fail("renderer not ready");

  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 8192));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 8192));
  EnsureOffscreen(ui_preview_target_, w, h, true, false);
  if (!bgfx::isValid(ui_preview_target_.fb)) {
    return fail("offscreen UI preview target unavailable");
  }

  frame_counter_++;
  bgfx::ViewId v = gfx::Views::kFrameBase;
  uint32_t dc = 0;
  ui_preview_renderer_.Render(v++, ui_preview_target_.fb, draw_data, w, h, true,
                              PackSrgbClearColor(background), &dc);
  QueueReadback(ui_preview_target_, v++, ui_preview_target_.color);
  bgfx::setViewOrder();
  FlushAndWait();

  int out_w = 0;
  int out_h = 0;
  if (!CopyOffscreen(ui_preview_target_, out_w, out_h, *rgba, nullptr)) {
    return fail("UI preview readback produced no pixels");
  }
  return true;
}

bool BgfxApplication::RenderPreviewSceneNow(GameScene& preview_scene,
                                            const RenderCamera& camera,
                                            int width, int height,
                                            std::vector<uint8_t>* rgba,
                                            std::string* why) {
  if (why) why->clear();
  auto fail = [why](const char* r) {
    if (why) *why = r;
    return false;
  };
  if (!rgba || width <= 0 || height <= 0) {
    return fail("invalid asset preview arguments");
  }
  if (!bgfx_initialized_) return fail("renderer not ready");

  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 4096));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 4096));

  gfx::BgfxSceneRenderer preview_renderer;
  if (!preview_renderer.Init(&shaders_, &resources_)) {
    return fail("failed to initialize preview renderer");
  }
  preview_renderer.SetProbeBackground(camera.background);
  preview_renderer.SetShowSkyPanorama(camera.clear ==
                                      static_cast<int>(CameraClear::kSkybox));
  preview_renderer.SyncScene(preview_scene);

  OffscreenTarget target;
  EnsureOffscreen(target, w, h, true, false);
  bool ok = false;
  if (bgfx::isValid(target.fb)) {
    RenderSettings settings = preview_scene.GetRenderSettings();
    settings.pipeline = RenderPipelineType::kForwardPlus;
    frame_counter_++;
    bgfx::ViewId cursor = gfx::Views::kFrameBase;
    uint32_t dc = 0;
    uint32_t culled = 0;
    uint32_t inst = 0;
    RenderCameraToTarget(preview_renderer, target.pipelines, camera, settings,
                         target.fb, w, h, false, false, nullptr, cursor, dc,
                         culled, inst, false, nullptr);
    QueueReadback(target, cursor++, target.color);
    bgfx::setViewOrder();
    FlushAndWait();
    FinalizeReadback(target);
    for (int i = 0; i < 6 && target.readback_pending; ++i) {
      last_bgfx_frame_ = bgfx::frame();
      FinalizeAllReadbacks();
      FinalizeReadback(target);
    }

    int out_w = 0;
    int out_h = 0;
    if (CopyOffscreen(target, out_w, out_h, *rgba, nullptr)) {
      ok = true;
    } else if (why) {
      *why = "asset preview readback produced no pixels";
    }
  } else if (why) {
    *why = "failed to allocate offscreen preview target";
  }

  DestroyOffscreen(target);
  preview_renderer.Shutdown();
  return ok;
}

bool BgfxApplication::BakeLightProbesNow(int override_bounces,
                                         int override_capture_size,
                                         LightProbeBakeResult* out,
                                         std::string* why) {
  if (!bgfx_initialized_ || !game_scene_) {
    if (why) *why = "renderer not ready";
    return false;
  }
  const bool ok = scene_renderer_.BakeProbesNow(
      *game_scene_, override_bounces, override_capture_size, out, why);
  if (ok) FlushAndWait();
  return ok;
}

bool BgfxApplication::BakeSceneGINow(const std::string& save_path,
                                     GIBakeResult* out, std::string* why) {
  if (!bgfx_initialized_ || !game_scene_) {
    if (why) *why = "renderer not ready";
    return false;
  }
  return scene_renderer_.BakeSceneGINow(*game_scene_, save_path, out, why);
}

RenderHost::RenderStats BgfxApplication::GetRenderStats() const {
  RenderStats stats = scene_renderer_.GetStats();
  stats.ui_renderables = static_cast<uint32_t>(ui_renderer_.CommandCount());
  stats.gpu_ms = gpu_ms_;
  stats.cpu_ms = GetLastDeltaMs();
  if (bgfx_initialized_) {
    if (const bgfx::Stats* bs = bgfx::getStats()) {
      stats.triangles =
          static_cast<uint64_t>(bs->numPrims[bgfx::Topology::TriList]) +
          static_cast<uint64_t>(bs->numPrims[bgfx::Topology::TriStrip]);
      if (bs->gpuMemoryUsed > 0) {
        stats.vram_bytes = static_cast<uint64_t>(bs->gpuMemoryUsed);
      } else {
        const int64_t est = std::max<int64_t>(0, bs->textureMemoryUsed) +
                            std::max<int64_t>(0, bs->rtMemoryUsed);
        stats.vram_bytes = static_cast<uint64_t>(est);
      }
    }
  }
  return stats;
}

void BgfxApplication::RequestCapture(const std::string& file) {
  RequestCaptureSized(file, 0, 0);
}

void BgfxApplication::RequestCaptureSized(const std::string& file,
                                          uint32_t width, uint32_t height) {
  std::filesystem::path path(file);
  if (auto* scene = dynamic_cast<MapScene*>(game_scene_.get())) {
    if (const auto project = scene->GetProject()) {
      path = project->Resolve(file);
      if (path.empty()) {
        PDebug::error("Capture skipped: path {} escapes the project root",
                      file);
        return;
      }
    }
  }
  capture_path_ = path.string();
  capture_width_ = width;
  capture_height_ = height;
  capture_frame_ = frame_counter_;
  capture_quit_ = false;
}

void BgfxApplication::StartRecording(const std::string& file,
                                     uint64_t max_frames, uint32_t width,
                                     uint32_t height, uint32_t fps) {
  std::filesystem::path path(file);
  if (auto* scene = dynamic_cast<MapScene*>(game_scene_.get())) {
    if (const auto project = scene->GetProject()) {
      path = project->Resolve(file);
      if (path.empty()) {
        PDebug::error("Recording skipped: path {} escapes the project root",
                      file);
        return;
      }
    }
  }
  VideoRecorderOptions options;
  if (width > 0) options.width = width;
  if (height > 0) options.height = height;
  if (fps > 0) options.fps = fps;
  options.max_frames = max_frames;
  record_quit_ = false;
  video_recorder_.Start(path, options);
}

void BgfxApplication::StopRecording() {
  if (video_recorder_.IsRecording()) {
    video_recorder_.Stop();
  }
}

void BgfxApplication::ReadCaptureSettings() {
  if (os::HasMounts()) return;

  auto resolve_env_path = [&](const char* raw,
                              const char* var_name) -> std::filesystem::path {
    std::filesystem::path path(raw);
    if (auto* scene = dynamic_cast<MapScene*>(game_scene_.get())) {
      if (const auto project = scene->GetProject()) {
        path = project->Resolve(raw);
        if (path.empty()) {
          PDebug::error("{} skipped: path {} escapes the project root",
                        var_name, raw);
        }
      }
    }
    return path;
  };

  if (const char* path = std::getenv("MERCURY_CAPTURE"); path && *path) {
    const std::filesystem::path resolved =
        resolve_env_path(path, "MERCURY_CAPTURE");
    if (!resolved.empty()) capture_path_ = resolved.string();
    capture_after_load_ = !capture_path_.empty();
  }
  if (const char* frame = std::getenv("MERCURY_CAPTURE_FRAME")) {
    capture_frame_ = std::strtoull(frame, nullptr, 10);
  }
  if (const char* quit = std::getenv("MERCURY_CAPTURE_QUIT")) {
    capture_quit_ = std::string(quit) == "1";
  }
  if (const char* record_path = std::getenv("MERCURY_RECORD");
      record_path && *record_path) {
    const std::filesystem::path resolved =
        resolve_env_path(record_path, "MERCURY_RECORD");
    if (!resolved.empty()) {
      VideoRecorderOptions options;
      if (const char* w = std::getenv("MERCURY_RECORD_WIDTH")) {
        options.width = static_cast<uint32_t>(std::strtoul(w, nullptr, 10));
      }
      if (const char* h = std::getenv("MERCURY_RECORD_HEIGHT")) {
        options.height = static_cast<uint32_t>(std::strtoul(h, nullptr, 10));
      }
      if (const char* fps = std::getenv("MERCURY_RECORD_FPS")) {
        options.fps = static_cast<uint32_t>(std::strtoul(fps, nullptr, 10));
      }
      if (const char* frames = std::getenv("MERCURY_RECORD_FRAMES")) {
        options.max_frames = std::strtoull(frames, nullptr, 10);
      }
      if (const char* quit = std::getenv("MERCURY_RECORD_QUIT")) {
        record_quit_ = std::string(quit) == "1";
      }
      video_recorder_.Start(resolved, options);
    }
  }
}

void BgfxApplication::WriteCapture(const std::vector<uint8_t>& pixels,
                                   uint32_t width, uint32_t height) {
  struct StringWriter final : public bx::WriterI {
    std::string out;
    int32_t write(const void* data, int32_t size, bx::Error*) override {
      if (size > 0) {
        out.append(static_cast<const char*>(data), static_cast<size_t>(size));
      }
      return size;
    }
  };
  StringWriter writer;
  bx::Error err;
  const int32_t written =
      bimg::imageWritePng(&writer, width, height, width * 4, pixels.data(),
                          bimg::TextureFormat::RGBA8, /*_yflip=*/false, &err);
  const bool encoded = err.isOk() && written > 0 && !writer.out.empty();
  if (encoded && os::WriteFileAtomic(capture_path_, writer.out)) {
    PDebug::info("Saved capture to {}", capture_path_);
  } else {
    PDebug::error("Could not write capture to {}", capture_path_);
  }
  capture_path_.clear();
  capture_after_load_ = false;
  capture_width_ = 0;
  capture_height_ = 0;
  if (capture_quit_) Quit();
}

}  // namespace Mercury
