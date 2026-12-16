// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "filament_application.h"

#include <backend/CallbackHandler.h>
#include <backend/PixelBufferDescriptor.h>
#include <filament/Color.h>
#include <filament/DebugRegistry.h>
#include <filament/Options.h>
#include <filament/ToneMapper.h>
#include <filament/Viewport.h>
#include <utils/EntityManager.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#include <unordered_set>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

#include "application/render_hooks.h"
#include "components/components.h"
#include "debugger/debugger.h"
#include "debugger/profiler.h"
#include "filament/metal_layer.h"
#include "filament/vulkan_platform_glfw.h"
#include "lighting/color_lut.h"
#include "os/filesystem.h"
#include "properties/camera.h"
#include "properties/transform.h"
#include "scene/map_scene.h"

namespace Mercury {

namespace {

glm::vec3 SrgbToLinear(const glm::vec3& c) {
  const filament::LinearColor linear =
      filament::Color::toLinear(filament::sRGBColor{c.r, c.g, c.b});
  return {linear.r, linear.g, linear.b};
}

filament::math::float4 ToFilament(const glm::vec4& v) {
  return {v.x, v.y, v.z, v.w};
}

// Filament takes column-major matrices, like glm.
// Filament's matrices are column-major like glm's, so the scalar
// constructor takes glm's column order directly.
filament::math::mat4 ToFilament(const glm::mat4& m) {
  return filament::math::mat4(
      m[0][0], m[0][1], m[0][2], m[0][3], m[1][0], m[1][1], m[1][2], m[1][3],
      m[2][0], m[2][1], m[2][2], m[2][3], m[3][0], m[3][1], m[3][2], m[3][3]);
}

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
// Invokes Filament's SwapChain frame-completed callback immediately on Metal's
// completion thread so GPU RGBA->NV12 conversion starts with zero frame delay.
class ImmediateCallbackHandler final
    : public filament::backend::CallbackHandler {
 public:
  static ImmediateCallbackHandler& Instance() {
    static ImmediateCallbackHandler instance;
    return instance;
  }
  void post(void* user, Callback callback) override {
    if (callback) callback(user);
  }
};
#endif

}  // namespace

FilamentApplication::FilamentApplication(const std::string& window_title,
                                         float initial_width,
                                         float initial_height)
    : Application(window_title, initial_width, initial_height) {}

FilamentApplication::~FilamentApplication() {
  if (video_recorder_.IsRecording()) {
    video_recorder_.Stop();
  }
  if (game_scene_) {
    game_scene_->SetRenderHost(nullptr);
  }
  if (engine_) {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
    if (scene_surface_) {
      scene_surface_->Reset();
      scene_surface_.reset();
    }
#endif
    engine_->flushAndWait();
    DestroyOffscreen(scene_target_);
    DestroyOffscreen(preview_target_);
    DestroyOffscreen(ui_preview_target_);
    DestroyOffscreen(capture_target_);
    DestroyOffscreen(record_target_);
    DestroyOffscreen(ae_target_);
    DestroyOffscreen(bench_target_);
    if (scene_view_) scene_view_->setColorGrading(nullptr);
    if (color_grading_) {
      engine_->destroy(color_grading_);
      color_grading_ = nullptr;
    }
    for (auto& [frame, cg] : garbage_color_gradings_) {
      engine_->destroy(cg);
    }
    garbage_color_gradings_.clear();
    engine_->destroy(ui_view_);
    engine_->destroyCameraComponent(ui_camera_entity_);
    utils::EntityManager::get().destroy(ui_camera_entity_);
    ui_camera_entity_ = {};
    engine_->destroy(scene_view_);
    engine_->destroyCameraComponent(scene_camera_entity_);
    utils::EntityManager::get().destroy(scene_camera_entity_);
    scene_camera_entity_ = {};
    scene_renderer_.SetFallbackSkybox(nullptr);
    scene_renderer_.SetRenderTextures({});
    if (auto* scene = scene_renderer_.scene()) scene->setSkybox(nullptr);
    engine_->destroy(scene_sky_);
    if (auto* scene = ui_renderer_.scene()) scene->setSkybox(nullptr);
    if (auto* scene = ui_preview_renderer_.scene()) scene->setSkybox(nullptr);
    engine_->destroy(ui_preview_sky_);
    ui_preview_renderer_.Shutdown(engine_);
    ui_renderer_.Shutdown(engine_);
    scene_renderer_.Shutdown(engine_);
    for (auto& [path, target] : render_texture_targets_) {
      DestroyOffscreen(target);
    }
    render_texture_targets_.clear();
    engine_->destroy(renderer_);
    engine_->destroy(swapchain_);
    engine_->destroy(headless_swap_);
    engine_->flushAndWait();
    filament::Engine::destroy(&engine_);
  }
#if !defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  vulkan_platform_.reset();
#endif
}

bool FilamentApplication::Initialize() {
  if (!Application::Initialize()) return false;

  if (const char* env_perf = std::getenv("MERCURY_PERF_DISABLE")) {
    perf_disable_flags_ |= ParsePerfDisableFlags(env_perf);
  }
  scene_renderer_.SetPerfDisableFlags(perf_disable_flags_);

#if defined(__EMSCRIPTEN__)
  filament::Engine::Config engine_config;
  engine_config.driverHandleArenaSizeMB = 8;
  engine_config.perRenderPassArenaSizeMB = 4;
  engine_config.perFrameCommandsSizeMB = 3;
  engine_config.minCommandBufferSizeMB = 2;
  engine_config.commandBufferSizeMB = 4;
  engine_ = filament::Engine::Builder()
                .backend(filament::Engine::Backend::OPENGL)
                .config(&engine_config)
                .build();
  if (!engine_) {
    PDebug::error("Filament: could not create the WebGL2 backend");
    return false;
  }
  renderer_ = engine_->createRenderer();

  if (!IsHeadless()) {
    swapchain_ = engine_->createSwapChain(nullptr);
  } else {
    headless_swap_ = engine_->createSwapChain(1, 1);
  }
#else
#if !defined(__APPLE__)
  // A bundled app carries its own Vulkan driver; the loader has to be told
  // before Filament looks for one.
  os::UseBundledVulkanDriver();
#endif
  // Size Filament's handle and per-frame arenas for large desktop scenes
  // (multi-submesh OBJs) instead of the mobile defaults.
  filament::Engine::Config engine_config;
  engine_config.driverHandleArenaSizeMB = 64;
  engine_config.perRenderPassArenaSizeMB = 16;
  engine_config.perFrameCommandsSizeMB = 12;
  engine_config.minCommandBufferSizeMB = 4;
  engine_config.commandBufferSizeMB = 12;
#if defined(__APPLE__)
  engine_ = filament::Engine::Builder()
                .backend(filament::Engine::Backend::METAL)
                .config(&engine_config)
                .build();
  if (!engine_) {
    PDebug::error("Filament: could not create the Metal backend");
    return false;
  }
  if (!(perf_disable_flags_ & kPerfDisableShadowAtlas)) {
    engine_->setFeatureFlag("engine.shadows.use_shadow_atlas", true);
  }
#else
  if (!IsHeadless()) {
    vulkan_platform_ = fil::CreateGlfwVulkanPlatform(GetWindow());
  }
  engine_ = filament::Engine::Builder()
                .backend(filament::Engine::Backend::VULKAN)
                .platform(vulkan_platform_.get())
                .config(&engine_config)
                .build();
  if (!engine_) {
    PDebug::error("Filament: could not create the Vulkan backend");
    return false;
  }
  if (!(perf_disable_flags_ & kPerfDisableShadowAtlas)) {
    engine_->setFeatureFlag("engine.shadows.use_shadow_atlas", true);
  }
#endif
  renderer_ = engine_->createRenderer();

  if (!IsHeadless()) {
#if defined(__APPLE__)
    void* native_window = fil::CocoaGetMetalLayer(GetWindow());
    if (!native_window) {
      PDebug::error("Filament: no metal layer for the window");
      return false;
    }
#else
    void* native_window = GetWindow();
    if (!native_window) {
      PDebug::error("Filament: no GLFW window for swapchain");
      return false;
    }
#endif
    swapchain_ = engine_->createSwapChain(native_window);
    if (!swapchain_) {
      PDebug::error("Filament: could not create the swapchain");
      return false;
    }
  } else {
    // No window: a 1x1 headless SwapChain drives the frame lifecycle.
    headless_swap_ = engine_->createSwapChain(1, 1);
  }
#endif
  return true;
}

bool FilamentApplication::OnLoad() {
  if (!game_scene_) {
    PDebug::error("Filament: no game scene set before load");
    return false;
  }
  if (!scene_renderer_.Init(engine_)) {
    PDebug::error("Filament: could not init the scene renderer");
    return false;
  }
  if (!ui_renderer_.Init(engine_)) {
    PDebug::error("Filament: could not init the UI renderer");
    return false;
  }
  if (!ui_preview_renderer_.Init(engine_)) {
    PDebug::error("Filament: could not init the UI preview renderer");
    return false;
  }

  // The window's scene view.
  scene_camera_entity_ = utils::EntityManager::get().create();
  scene_camera_ = engine_->createCamera(scene_camera_entity_);
  scene_view_ = engine_->createView();
  scene_view_->setScene(scene_renderer_.scene());
  scene_view_->setCamera(scene_camera_);
  scene_sky_ = filament::Skybox::Builder()
                   .color({0.1f, 0.1f, 0.1f, 1.0f})
                   .build(*engine_);
  scene_renderer_.SetFallbackSkybox(scene_sky_);

  // The game's UI drawn over the scene.
  ui_camera_entity_ = utils::EntityManager::get().create();
  ui_camera_ = engine_->createCamera(ui_camera_entity_);
  ui_view_ = engine_->createView();
  ui_view_->setScene(ui_renderer_.scene());
  ui_view_->setCamera(ui_camera_);
  ui_view_->setBlendMode(filament::View::BlendMode::TRANSLUCENT);
  ui_view_->setPostProcessingEnabled(false);
  ui_view_->setShadowingEnabled(false);
  // The UI Builder canvas renders its own UI scene on its own, opaque, with
  // the canvas' background color behind it.
  ui_preview_sky_ = filament::Skybox::Builder().build(*engine_);
  ui_preview_renderer_.scene()->setSkybox(ui_preview_sky_);

  ReadCaptureSettings();
  return true;
}

std::vector<RenderCamera> FilamentApplication::FrameCameras(float width,
                                                            float height) {
  std::vector<RenderCamera> cameras =
      game_scene_->GetRenderCameras(width, height);
  if (!cameras.empty()) return cameras;

  // The editor's camera, or a scene built in code: the current camera.
  RenderCamera camera;
  glm::mat4x4 view_proj, sky;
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

void FilamentApplication::SetupCamera(filament::Camera* camera,
                                      const RenderCamera& render,
                                      float adaptation_ev) {
  // Mercury builds projections for Vulkan (NDC z in [0, 1]); Filament's
  // post-processing, SSR and refraction reconstruct depth assuming the GL
  // convention (z in [-1, 1]). Remap only the clip-space z, leaving x/y/w
  // untouched.
  glm::mat4 projection = render.projection;
  glm::mat4 to_gl(1.0f);
  to_gl[2][2] = 2.0f;
  to_gl[3][2] = -1.0f;
  projection = to_gl * projection;
  camera->setCustomProjection(
      ToFilament(projection), std::max(render.near_clip, 1e-4f),
      std::max(render.far_clip, render.near_clip * 2.0f + 1.0f));
  camera->setModelMatrix(ToFilament(glm::inverse(render.view)));
  // Pre-bloom camera exposure: at adaptation_ev == 0 matches Filament's
  // default Sunny-16 exposure (f/16, 1/125s, ISO 100); positive EV boosts ISO
  // smoothly indoors so dark rooms become legible while windows bloom.
  const float iso = std::clamp(100.0f * std::exp2(adaptation_ev), 10.0f,
                               204800.0f);
  camera->setExposure(16.0f, 1.0f / 125.0f, iso);
}

void FilamentApplication::UpdateAutoExposureFromOffscreen(
    const Offscreen& target, const RenderSettings& settings) {
  if (!settings.auto_exposure) return;
  std::vector<uint8_t> copy;
  uint32_t w = 0, h = 0;
  uint64_t fid = 0;
  float captured_ev = 0.0f;
  {
    std::lock_guard<std::mutex> lock(target.mutex);
    if (!target.has_pixels || target.frame_id == last_ae_offscreen_frame_ ||
        target.width == 0 || target.height == 0) {
      return;
    }
    copy = target.pixels;
    w = target.width;
    h = target.height;
    fid = target.frame_id;
    captured_ev = target.captured_ev;
  }
  last_ae_offscreen_frame_ = fid;
  AutoExposureParams params;
  params.enabled = settings.auto_exposure;
  params.min_ev = settings.auto_exposure_min_ev;
  params.max_ev = settings.auto_exposure_max_ev;
  params.speed_up = settings.auto_exposure_speed_up;
  params.speed_down = settings.auto_exposure_speed_down;
  params.key_value = settings.auto_exposure_key_value;
  auto_exposure_.MeasureRgba8(copy.data(), w, h, captured_ev, params);
}

void FilamentApplication::RenderAutoExposureMeteringPass(
    const RenderCamera& main, const RenderSettings& settings,
    float captured_ev) {
#if defined(__EMSCRIPTEN__)
  (void)main;
  (void)settings;
  (void)captured_ev;
  return;
#else
  if (!renderer_ || !engine_) return;
  // Throttle to every 24 frames (~5–7 Hz at 120–168 fps, well above 1–2s eye
  // adaptation) and skip if an async readback is still pending.
  if (frame_counter_ % 24 != 0) return;
  {
    std::lock_guard<std::mutex> lock(ae_target_.mutex);
    if (ae_target_.readback_pending) return;
  }
  MERCURY_PROFILE_SCOPE_CAT("auto_exposure_meter", "render");
  constexpr uint32_t kMeterW = 64;
  constexpr uint32_t kMeterH = 36;
  EnsureOffscreen(ae_target_, kMeterW, kMeterH, scene_renderer_.scene(), false);
  if (!ae_target_.target || !ae_target_.view || !ae_target_.camera) return;

  // Full-FOV low-res luminance pass: uses PCF (16-bit hardware depth, ZERO
  // EVSM Gaussian mipmap passes) so metering preserves indoor/outdoor shadow
  // accuracy without triggering a 2x EVSM spike every metering frame.
  SetupCamera(ae_target_.camera, main, captured_ev);
  ae_target_.view->setShadowingEnabled(
      !(perf_disable_flags_ & kPerfDisableShadows));
  ae_target_.view->setAntiAliasing(filament::View::AntiAliasing::NONE);
  ae_target_.view->setDithering(filament::View::Dithering::NONE);
  filament::TemporalAntiAliasingOptions taa_off;
  taa_off.enabled = false;
  ae_target_.view->setTemporalAntiAliasingOptions(taa_off);
  filament::MotionVectorsOptions mv_off;
  mv_off.enabled = false;
  ae_target_.view->setMotionVectorsOptions(mv_off);
  filament::AmbientOcclusionOptions ao_off;
  ao_off.enabled = false;
  ae_target_.view->setAmbientOcclusionOptions(ao_off);
  filament::ScreenSpaceReflectionsOptions ssr_off;
  ssr_off.enabled = false;
  ae_target_.view->setScreenSpaceReflectionsOptions(ssr_off);
  filament::BloomOptions bloom_off;
  bloom_off.enabled = false;
  ae_target_.view->setBloomOptions(bloom_off);
  filament::VignetteOptions vig_off;
  vig_off.enabled = false;
  ae_target_.view->setVignetteOptions(vig_off);
  ae_target_.view->setShadowType(filament::ShadowType::PCF);
  RebuildColorGradingIfNeeded(settings);
  ae_target_.view->setColorGrading(color_grading_);
  ae_target_.view->setViewport(filament::Viewport(0, 0, kMeterW, kMeterH));
  ae_target_.view->setVisibleLayers(0xff, main.culling_mask & 0xff);
  scene_renderer_.SetSkyboxForClear(main.clear ==
                                    static_cast<int>(CameraClear::kSkybox));
  renderer_->render(ae_target_.view);
  ReadOffscreen(ae_target_, captured_ev);
#endif
}

void FilamentApplication::RebuildColorGradingIfNeeded(
    const RenderSettings& settings) {
  const float contrast = std::clamp(settings.color_contrast, 0.5f, 2.0f);
  const float saturation = std::clamp(settings.color_saturation, 0.0f, 2.0f);
  const float temperature = std::clamp(settings.color_temperature, -1.0f, 1.0f);
  const float tint = std::clamp(settings.color_tint, -1.0f, 1.0f);
  const float vibrance = std::clamp(settings.color_vibrance, 0.0f, 2.0f);
  const bool dirty = !color_grading_ || settings.tonemap != cached_tonemap_ ||
                     settings.exposure != cached_exposure_ ||
                     contrast != cached_contrast_ ||
                     saturation != cached_saturation_ ||
                     temperature != cached_temperature_ ||
                     tint != cached_tint_ || vibrance != cached_vibrance_ ||
                     settings.color_luminance_scaling !=
                         cached_luminance_scaling_ ||
                     settings.color_gamut_mapping != cached_gamut_mapping_ ||
                     settings.color_shadows != cached_shadows_ ||
                     settings.color_midtones != cached_midtones_ ||
                     settings.color_highlights != cached_highlights_ ||
                     settings.color_lut_path != cached_lut_path_;
  if (!dirty) return;

  std::unique_ptr<filament::ToneMapper> tone_mapper;
  if (settings.tonemap == 0) {
    tone_mapper = std::make_unique<filament::LinearToneMapper>();
  } else if (settings.tonemap == 2) {
    tone_mapper = std::make_unique<filament::ACESToneMapper>();
  } else if (settings.tonemap == 3) {
    tone_mapper = std::make_unique<filament::AgxToneMapper>();
  } else if (settings.tonemap == 4) {
    tone_mapper = std::make_unique<filament::AgxToneMapper>(
        filament::AgxToneMapper::AgxLook::PUNCHY);
  } else {
    tone_mapper = std::make_unique<filament::PBRNeutralToneMapper>();
  }

  const float ev = std::log2(std::max(settings.exposure, 1e-4f));
  filament::ColorGrading::Builder builder;
  builder.toneMapper(tone_mapper.get())
      .exposure(ev)
      .contrast(contrast)
      .saturation(saturation)
      .vibrance(vibrance)
      .whiteBalance(temperature, tint)
      .luminanceScaling(settings.color_luminance_scaling)
      .gamutMapping(settings.color_gamut_mapping);

  const bool has_zone_grade =
      settings.color_shadows != glm::vec4(1.0f, 1.0f, 1.0f, 0.0f) ||
      settings.color_midtones != glm::vec4(1.0f, 1.0f, 1.0f, 0.0f) ||
      settings.color_highlights != glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
  if (has_zone_grade) {
    builder.shadowsMidtonesHighlights(
        ToFilament(settings.color_shadows),
        ToFilament(settings.color_midtones),
        ToFilament(settings.color_highlights),
        filament::math::float4{0.0f, 0.333f, 0.55f, 1.0f});
  }

  if (!settings.color_lut_path.empty()) {
    ColorLut3D lut;
    std::string lut_err;
    if (LoadCubeLut(settings.color_lut_path, &lut, &lut_err) && lut.Valid()) {
      utils::FixedCapacityVector<filament::math::float3> lut_vec(
          lut.data.size());
      for (size_t i = 0; i < lut.data.size(); i++) {
        lut_vec[i] = {lut.data[i].r, lut.data[i].g, lut.data[i].b};
      }
      builder.customLut(std::move(lut_vec), lut.dimension);
    } else if (!lut_err.empty()) {
      PDebug::warn("ColorGrading: {}", lut_err);
    }
  }

  filament::ColorGrading* next = builder.build(*engine_);
  if (color_grading_) {
    garbage_color_gradings_.emplace_back(frame_counter_, color_grading_);
  }
  color_grading_ = next;
  cached_tonemap_ = settings.tonemap;
  cached_exposure_ = settings.exposure;
  cached_contrast_ = contrast;
  cached_saturation_ = saturation;
  cached_temperature_ = temperature;
  cached_tint_ = tint;
  cached_vibrance_ = vibrance;
  cached_luminance_scaling_ = settings.color_luminance_scaling;
  cached_gamut_mapping_ = settings.color_gamut_mapping;
  cached_shadows_ = settings.color_shadows;
  cached_midtones_ = settings.color_midtones;
  cached_highlights_ = settings.color_highlights;
  cached_lut_path_ = settings.color_lut_path;
}

void FilamentApplication::ApplyPostProcess(filament::View* view,
                                           const RenderSettings& settings,
                                           const RenderCamera& camera,
                                           bool main_view) {
  if (!view) return;
  // Anti-aliasing is a project option. TAA needs the motion vectors pass and
  // keeps per-view history, so only the main scene views run it; every other
  // view (render textures, previews) falls back to FXAA when the project chose
  // TAA.
  using AA = RenderSettings::AntiAliasing;
  const bool taa = main_view && settings.anti_aliasing == AA::kTaa;
  const bool fxaa = settings.anti_aliasing == AA::kFxaa ||
                    (!main_view && settings.anti_aliasing == AA::kTaa);
  view->setAntiAliasing(fxaa ? filament::View::AntiAliasing::FXAA
                             : filament::View::AntiAliasing::NONE);
  filament::TemporalAntiAliasingOptions taa_options;
  taa_options.enabled = taa;
  if (taa) {
    taa_options.useYCoCg = true;
    taa_options.boxType =
        filament::TemporalAntiAliasingOptions::BoxType::AABB_VARIANCE;
    taa_options.preventFlickering = true;
    taa_options.motionAdaptiveHistory = true;
    taa_options.depthDisocclusion = true;
    taa_options.sharpness = std::clamp(settings.taa_sharpness, 0.0f, 1.0f);
  }
  view->setTemporalAntiAliasingOptions(taa_options);
  filament::MotionVectorsOptions motion_vectors;
  motion_vectors.enabled = taa;
  view->setMotionVectorsOptions(motion_vectors);

  // FSR 1 draws the scene at a fixed fraction of the viewport (min == max, so
  // the dynamic resolution controller never moves it) and upscales it. Only
  // the main scene views; render textures, previews and the UI stay native.
  filament::DynamicResolutionOptions resolution;
  resolution.enabled = main_view && settings.fsr;
  const float scale = std::clamp(settings.render_scale, 0.5f, 1.0f);
  resolution.minScale = {scale, scale};
  resolution.maxScale = {scale, scale};
  resolution.homogeneousScaling = true;
  resolution.sharpness = std::clamp(settings.fsr_sharpness, 0.0f, 1.0f);
  resolution.quality = settings.fsr_quality == RenderSettings::FsrQuality::kHigh
                           ? filament::QualityLevel::HIGH
                           : filament::QualityLevel::ULTRA;
  view->setDynamicResolutionOptions(resolution);

  filament::AmbientOcclusionOptions ao;
  ao.aoType = filament::AmbientOcclusionOptions::AmbientOcclusionType::GTAO;
  ao.enabled = settings.ssao_intensity > 0.0f;
  ao.intensity = std::max(0.0f, settings.ssao_intensity);
  ao.radius = std::max(0.05f, settings.ssao_radius);
  ao.power = std::clamp(settings.ao_power, 0.25f, 4.0f);
  ao.resolution = 0.5f;
  ao.bentNormals = settings.ao_bent_normals;
#if !defined(__EMSCRIPTEN__)
  // Native-only lighting upgrades (desktop Metal/Vulkan, opt-in so games stay
  // fast by default): higher-quality half-res GTAO + SSCT micro-shadows.
  if (settings.high_quality_ao) {
    ao.quality = filament::QualityLevel::HIGH;
    ao.lowPassFilter = filament::QualityLevel::HIGH;
    ao.upsampling = filament::QualityLevel::HIGH;
    ao.gtao.sampleSliceCount = 3;
    ao.gtao.sampleStepsPerSlice = 2;
  } else {
    ao.quality = filament::QualityLevel::LOW;
    ao.lowPassFilter = filament::QualityLevel::MEDIUM;
    ao.upsampling = filament::QualityLevel::LOW;
  }
  if (settings.ssct_enabled && settings.ssct_intensity > 0.0f && game_scene_) {
    const SceneLighting& lighting = game_scene_->GetLighting();
    const glm::vec3 sun_dir =
        glm::length(lighting.direction) < 1e-4f
            ? glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f))
            : glm::normalize(lighting.direction);
    ao.ssct.enabled = true;
    ao.ssct.lightDirection =
        filament::math::float3{sun_dir.x, sun_dir.y, sun_dir.z};
    ao.ssct.lightConeRad = 0.5f;
    ao.ssct.shadowDistance = 0.6f;
    ao.ssct.contactDistanceMax = 1.4f;
    ao.ssct.intensity = std::clamp(settings.ssct_intensity, 0.0f, 2.0f);
    ao.ssct.sampleCount = 4;
    ao.ssct.rayCount = 1;
  }
#else
  ao.quality = filament::QualityLevel::LOW;
  ao.lowPassFilter = filament::QualityLevel::MEDIUM;
  ao.upsampling = filament::QualityLevel::LOW;
#endif
  view->setAmbientOcclusionOptions(ao);

  // Atmospheric height fog (supported on Metal, Vulkan, and WebGL2).
  const bool isolated_debug =
      debug_view_mode_ == DebugViewMode::kShadowsOnly ||
      debug_view_mode_ == DebugViewMode::kDirectOnly ||
      debug_view_mode_ == DebugViewMode::kIndirectGi ||
      debug_view_mode_ == DebugViewMode::kSkyVisibility ||
      debug_view_mode_ == DebugViewMode::kAmbientOcclusion ||
      debug_view_mode_ == DebugViewMode::kNormals ||
      debug_view_mode_ == DebugViewMode::kAlbedo ||
      debug_view_mode_ == DebugViewMode::kRoughnessMetallic;
  const bool unlit_debug =
      debug_view_mode_ == DebugViewMode::kSkyVisibility ||
      debug_view_mode_ == DebugViewMode::kNormals ||
      debug_view_mode_ == DebugViewMode::kAlbedo ||
      debug_view_mode_ == DebugViewMode::kRoughnessMetallic;
  filament::FogOptions fog;
  fog.enabled = settings.fog_enabled && !isolated_debug;
  if (fog.enabled) {
    fog.distance = std::max(0.0f, settings.fog_distance);
    fog.density = std::max(0.0f, settings.fog_density);
    fog.height = settings.fog_height;
    fog.heightFalloff = std::max(0.0f, settings.fog_height_falloff);
    fog.color = {settings.fog_color.r, settings.fog_color.g,
                 settings.fog_color.b};
    fog.fogColorFromIbl = settings.fog_color_from_ibl;
    fog.maximumOpacity = std::clamp(settings.fog_max_opacity, 0.0f, 1.0f);
    if (settings.fog_in_scattering_size > 0.0f) {
      fog.inScatteringStart = std::max(0.0f, settings.fog_in_scattering_start);
      fog.inScatteringSize = settings.fog_in_scattering_size;
    }
    // Exclude the skybox (which sits at ~1e19) from fog extinction.
    fog.cutOffDistance = 1e6f;
  }
  view->setFogOptions(fog);

  const bool pp_active =
      settings.post_processing && camera.post_processing && !unlit_debug;
  view->setShadowingEnabled(!(perf_disable_flags_ & kPerfDisableShadows));
  view->setShadowType(settings.soft_shadows ? filament::ShadowType::PCSS
                                            : filament::ShadowType::PCF);
  filament::VsmShadowOptions vsm;
#if !defined(__EMSCRIPTEN__)
  vsm.highPrecision = settings.vsm_high_precision;
  vsm.anisotropy = 2;
  vsm.mipmapping = true;
#else
  vsm.highPrecision = false;
  vsm.anisotropy = 0;
  vsm.mipmapping = false;
#endif
  vsm.lightBleedReduction =
      std::clamp(settings.vsm_light_bleed_reduction, 0.0f, 0.95f);
  view->setVsmShadowOptions(vsm);

  filament::SoftShadowOptions soft_shadow;
  soft_shadow.penumbraScale =
      std::clamp(settings.shadow_penumbra_scale, 0.0f, 4.0f);
  soft_shadow.penumbraRatioScale =
      std::clamp(settings.shadow_penumbra_ratio_scale, 0.1f, 4.0f);
  soft_shadow.maxPenumbraRatio =
      std::clamp(settings.shadow_max_penumbra_ratio, 1.0f, 16.0f);
  soft_shadow.maxSearchRadius =
      std::clamp(settings.shadow_max_search_radius, 0.05f, 4.0f);
  view->setSoftShadowOptions(soft_shadow);

  filament::ScreenSpaceReflectionsOptions reflections;
#if defined(__EMSCRIPTEN__)
  reflections.enabled = false;
#else
  reflections.enabled = pp_active && settings.screen_space_reflections;
#endif
  reflections.maxDistance = std::max(0.1f, settings.reflection_distance);
  reflections.thickness = std::max(0.001f, settings.reflection_thickness);
  reflections.stride = std::clamp(settings.reflection_stride, 1.0f, 8.0f);
  reflections.bias = std::clamp(settings.reflection_bias, 0.001f, 0.25f);
  view->setScreenSpaceReflectionsOptions(reflections);
  if (!pp_active) {
    filament::BloomOptions bloom;
    bloom.enabled = false;
    view->setBloomOptions(bloom);
    filament::VignetteOptions vignette;
    vignette.enabled = false;
    view->setVignetteOptions(vignette);
    view->setColorGrading(nullptr);
    return;
  }

  RebuildColorGradingIfNeeded(settings);
  view->setColorGrading(color_grading_);

  filament::BloomOptions bloom;
  bloom.enabled = settings.bloom_intensity > 0.0f && !isolated_debug;
  bloom.strength = std::clamp(settings.bloom_intensity, 0.0f, 1.0f);
  // BloomOptions::threshold is a flag, not a cutoff: Filament always
  // subtracts 1.0 from the HDR color. A positive authored threshold only
  // enables it; the number itself has no further effect.
  bloom.threshold = settings.bloom_threshold > 0.0f;
  // The real numeric control is BloomOptions::highlight, the brightest value
  // fed to bloom. Expose it 1:1; the View clamps it to >= 10.
  bloom.highlight = std::max(10.0f, settings.bloom_highlight);
  bloom.levels = static_cast<uint8_t>(std::clamp(
      static_cast<int>(std::lround(3.0f + settings.bloom_scatter * 6.0f)), 3,
      11));
  bloom.quality = settings.bloom_high_quality ? filament::QualityLevel::HIGH
                                              : filament::QualityLevel::MEDIUM;
  bloom.blendMode = settings.bloom_interpolate
                        ? filament::BloomOptions::BlendMode::INTERPOLATE
                        : filament::BloomOptions::BlendMode::ADD;
  bloom.lensFlare = settings.bloom_lens_flare;
  view->setBloomOptions(bloom);

  filament::VignetteOptions vignette;
  vignette.enabled = settings.vignette_intensity > 0.0f && !isolated_debug;
  vignette.midPoint =
      std::clamp(1.0f - settings.vignette_intensity * 0.6f, 0.0f, 1.0f);
  vignette.feather = std::clamp(settings.vignette_smoothness, 0.05f, 1.0f);
  vignette.roundness = 0.5f;
  view->setVignetteOptions(vignette);
}

void FilamentApplication::ApplyEditorFastPostProcess(
    filament::View* view, const RenderSettings& settings,
    const RenderCamera& camera) {
  if (!view) return;
  view->setShadowingEnabled(false);
  view->setAntiAliasing(filament::View::AntiAliasing::NONE);
  view->setDithering(filament::View::Dithering::NONE);

  filament::TemporalAntiAliasingOptions taa_options;
  taa_options.enabled = false;
  view->setTemporalAntiAliasingOptions(taa_options);

  filament::MotionVectorsOptions motion_vectors;
  motion_vectors.enabled = false;
  view->setMotionVectorsOptions(motion_vectors);

  filament::DynamicResolutionOptions resolution;
  resolution.enabled = false;
  view->setDynamicResolutionOptions(resolution);

  filament::AmbientOcclusionOptions ao;
  ao.enabled = false;
  ao.ssct.enabled = false;
  view->setAmbientOcclusionOptions(ao);

  filament::ScreenSpaceReflectionsOptions reflections;
  reflections.enabled = false;
  view->setScreenSpaceReflectionsOptions(reflections);

  filament::BloomOptions bloom;
  bloom.enabled = false;
  view->setBloomOptions(bloom);

  filament::VignetteOptions vignette;
  vignette.enabled = false;
  view->setVignetteOptions(vignette);

  filament::FogOptions fog;
  fog.enabled = settings.fog_enabled;
  if (fog.enabled) {
    fog.distance = std::max(0.0f, settings.fog_distance);
    fog.density = std::max(0.0f, settings.fog_density);
    fog.height = settings.fog_height;
    fog.heightFalloff = std::max(0.0f, settings.fog_height_falloff);
    fog.color = {settings.fog_color.r, settings.fog_color.g,
                 settings.fog_color.b};
    fog.fogColorFromIbl = settings.fog_color_from_ibl;
    fog.maximumOpacity = std::clamp(settings.fog_max_opacity, 0.0f, 1.0f);
    if (settings.fog_in_scattering_size > 0.0f) {
      fog.inScatteringStart = std::max(0.0f, settings.fog_in_scattering_start);
      fog.inScatteringSize = settings.fog_in_scattering_size;
    }
    fog.cutOffDistance = 1e6f;
  }
  view->setFogOptions(fog);

  const bool pp_active = settings.post_processing && camera.post_processing;
  if (!pp_active) {
    view->setColorGrading(nullptr);
    return;
  }
  RebuildColorGradingIfNeeded(settings);
  view->setColorGrading(color_grading_);
}

void FilamentApplication::EnsureOffscreen(Offscreen& target, uint32_t width,
                                          uint32_t height,
                                          filament::Scene* scene, bool is_ui,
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
  if (target.target && target.width == width && target.height == height &&
      target.view->getScene() == scene &&
      target.uses_imported_surface == use_macos_surface) {
    return;
  }
  if (target.target) {
    engine_->flushAndWait();
    DestroyOffscreen(target);
  }
  target.width = width;
  target.height = height;
  target.uses_imported_surface = false;

  const auto depth_format =
      filament::Texture::isTextureFormatSupported(
          *engine_, filament::Texture::InternalFormat::DEPTH32F)
          ? filament::Texture::InternalFormat::DEPTH32F
          : filament::Texture::InternalFormat::DEPTH24;
  target.depth = filament::Texture::Builder()
                     .width(width)
                     .height(height)
                     .levels(1)
                     .usage(filament::Texture::Usage::DEPTH_ATTACHMENT)
                     .sampler(filament::Texture::Sampler::SAMPLER_2D)
                     .format(depth_format)
                     .build(*engine_);

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (use_macos_surface && scene_surface_->Resize(width, height)) {
    const intptr_t h0 = scene_surface_->RetainImportedColorTexture(0);
    const intptr_t h1 = scene_surface_->RetainImportedColorTexture(1);
    if (h0 != 0 && h1 != 0) {
      target.color = filament::Texture::Builder()
                         .width(width)
                         .height(height)
                         .levels(1)
                         .usage(filament::Texture::Usage::COLOR_ATTACHMENT |
                                filament::Texture::Usage::SAMPLEABLE |
                                filament::Texture::Usage::BLIT_SRC)
                         .sampler(filament::Texture::Sampler::SAMPLER_2D)
                         .format(filament::Texture::InternalFormat::RGBA8)
                         .import(h0)
                         .build(*engine_);
      target.alt_color = filament::Texture::Builder()
                             .width(width)
                             .height(height)
                             .levels(1)
                             .usage(filament::Texture::Usage::COLOR_ATTACHMENT |
                                    filament::Texture::Usage::SAMPLEABLE |
                                    filament::Texture::Usage::BLIT_SRC)
                             .sampler(filament::Texture::Sampler::SAMPLER_2D)
                             .format(filament::Texture::InternalFormat::RGBA8)
                             .import(h1)
                             .build(*engine_);
      target.target =
          filament::RenderTarget::Builder()
              .texture(filament::RenderTarget::AttachmentPoint::COLOR0,
                       target.color)
              .texture(filament::RenderTarget::AttachmentPoint::DEPTH,
                       target.depth)
              .build(*engine_);
      target.alt_target =
          filament::RenderTarget::Builder()
              .texture(filament::RenderTarget::AttachmentPoint::COLOR0,
                       target.alt_color)
              .texture(filament::RenderTarget::AttachmentPoint::DEPTH,
                       target.depth)
              .build(*engine_);
      target.uses_imported_surface = true;
    }
  }
#endif

  if (!target.target) {
    target.color = filament::Texture::Builder()
                       .width(width)
                       .height(height)
                       .levels(1)
                       .usage(filament::Texture::Usage::COLOR_ATTACHMENT |
                              filament::Texture::Usage::SAMPLEABLE |
                              filament::Texture::Usage::BLIT_SRC)
                       .sampler(filament::Texture::Sampler::SAMPLER_2D)
                       .format(filament::Texture::InternalFormat::RGBA8)
                       .build(*engine_);
    target.target =
        filament::RenderTarget::Builder()
            .texture(filament::RenderTarget::AttachmentPoint::COLOR0,
                     target.color)
            .texture(filament::RenderTarget::AttachmentPoint::DEPTH,
                     target.depth)
            .build(*engine_);
  }
  target.camera_entity = utils::EntityManager::get().create();
  target.camera = engine_->createCamera(target.camera_entity);
  target.view = engine_->createView();
  target.view->setScene(scene);
  target.view->setCamera(target.camera);
  target.view->setRenderTarget(target.target);
  target.view->setViewport(filament::Viewport(0, 0, width, height));
  if (is_ui) {
    target.view->setBlendMode(filament::View::BlendMode::OPAQUE);
    target.view->setPostProcessingEnabled(false);
    target.view->setShadowingEnabled(false);
  }
}

void FilamentApplication::DestroyOffscreen(Offscreen& target) {
  if (!target.target) return;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (&target == &scene_target_ && target.uses_imported_surface) {
    if (scene_surface_) scene_surface_->Reset();
    if (engine_) engine_->flushAndWait();
  }
#endif
  bool pending = false;
  {
    std::lock_guard<std::mutex> lock(target.mutex);
    pending = target.readback_pending;
  }
  if (pending && engine_) {
    engine_->flushAndWait();
  }
  if (target.view) target.view->setColorGrading(nullptr);
  engine_->destroy(target.view);
  engine_->destroyCameraComponent(target.camera_entity);
  utils::EntityManager::get().destroy(target.camera_entity);
  if (target.alt_target) engine_->destroy(target.alt_target);
  engine_->destroy(target.target);
  if (target.alt_color) engine_->destroy(target.alt_color);
  engine_->destroy(target.color);
  engine_->destroy(target.depth);
  target.target = target.alt_target = nullptr;
  target.color = target.alt_color = target.depth = nullptr;
  target.uses_imported_surface = false;
  target.view = nullptr;
  target.camera = nullptr;
  target.camera_entity = {};
  {
    std::lock_guard<std::mutex> lock(target.mutex);
    target.has_pixels = false;
    target.readback_pending = false;
    target.pending_frame_id = 0;
  }
}

void FilamentApplication::ReadOffscreen(Offscreen& target, float captured_ev) {
  if (!target.target) return;
  const size_t bytes = size_t{target.width} * target.height * 4;
  uint8_t* dst_buf = nullptr;
  {
    std::lock_guard<std::mutex> lock(target.mutex);
    if (target.readback_pending) return;
    if (target.pixels.size() != bytes) target.pixels.resize(bytes);
    if (target.staging_pixels.size() != bytes) {
      target.staging_pixels.resize(bytes);
    }
    target.readback_pending = true;
    target.pending_frame_id = frame_counter_;
    target.pending_ev = captured_ev;
    dst_buf = target.staging_pixels.data();
  }
  renderer_->readPixels(
      target.target, 0, 0, target.width, target.height,
      filament::backend::PixelBufferDescriptor(
          dst_buf, bytes, filament::backend::PixelDataFormat::RGBA,
          filament::backend::PixelDataType::UBYTE, 1, 0, 0, 0,
          [](void* buffer, size_t size, void* user) {
            auto* target = static_cast<Offscreen*>(user);
            std::lock_guard<std::mutex> lock(target->mutex);
            if (target->staging_pixels.data() == buffer &&
                target->staging_pixels.size() == size) {
              target->pixels.swap(target->staging_pixels);
              target->has_pixels = true;
              target->frame_id = target->pending_frame_id;
              target->captured_ev = target->pending_ev;
            }
            target->readback_pending = false;
          },
          &target));
}

bool FilamentApplication::CopyOffscreen(Offscreen& target, int& width,
                                        int& height,
                                        std::vector<uint8_t>& rgba_out,
                                        uint64_t* frame_id) {
  std::lock_guard<std::mutex> lock(target.mutex);
  if (!target.has_pixels) return false;
  rgba_out = target.pixels;
  width = static_cast<int>(target.width);
  height = static_cast<int>(target.height);
  if (frame_id) *frame_id = target.frame_id;
  return true;
}

size_t FilamentApplication::CopyOffscreenDirect(Offscreen& target,
                                                uint64_t last_frame_id,
                                                bool swap_rb, int& width,
                                                int& height, uint64_t* frame_id,
                                                uint8_t* dst, size_t dst_cap) {
  std::lock_guard<std::mutex> lock(target.mutex);
  if (!target.has_pixels || target.width == 0 || target.height == 0) return 0;
  width = static_cast<int>(target.width);
  height = static_cast<int>(target.height);
  if (frame_id) *frame_id = target.frame_id;
  if (last_frame_id != 0 && target.frame_id == last_frame_id) return 0;
  const size_t bytes = target.pixels.size();
  if (!dst || dst_cap < bytes) return bytes;
  if (!swap_rb) {
    std::memcpy(dst, target.pixels.data(), bytes);
  } else {
    const uint8_t* s = target.pixels.data();
    const size_t n = bytes / 4;
    for (size_t i = 0; i < n; ++i) {
      uint32_t px = 0;
      std::memcpy(&px, s + i * 4, 4);
      const uint32_t bgra = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) |
                            ((px & 0x000000FFu) << 16);
      std::memcpy(dst + i * 4, &bgra, 4);
    }
  }
  return bytes;
}

uint64_t FilamentApplication::OffscreenFrameId(const Offscreen& target) const {
  std::lock_guard<std::mutex> lock(target.mutex);
  return target.has_pixels ? target.frame_id : 0;
}

void FilamentApplication::Render() {
  struct PreviewResetGuard {
    kEntityId& camera;
    const UI::UIDrawData*& ui_data;
    ~PreviewResetGuard() {
      camera = entt::null;
      ui_data = nullptr;
    }
  } preview_reset{preview_camera_, ui_preview_data_};

  last_render_skipped_ = false;
  if (!engine_ || !renderer_ || !game_scene_) return;
#if !defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  // Wayland surfaces report an undefined currentExtent, so Filament's
  // swapchain resize check only sees the initial fallback extent; rebuild the
  // swapchain when the framebuffer size changes.
  if (!IsHeadless() && wayland_swapchain_dirty_ && GetWidth() > 0 &&
      GetHeight() > 0) {
    wayland_swapchain_dirty_ = false;
    engine_->flushAndWait();
    engine_->destroy(swapchain_);
    swapchain_ = engine_->createSwapChain(GetWindow());
  }
#endif
  filament::SwapChain* frame_swap = IsHeadless() ? headless_swap_ : swapchain_;
  if (!frame_swap) return;
  const bool capture_pending = !capture_path_.empty();
  const bool capture_due =
      capture_pending && (frame_counter_ + 1 >= capture_frame_);
  const double record_dt =
      (IsHeadless() && !HasInputScript()) ? (1000.0 / 60.0) : GetLastDeltaMs();
  const bool recording_due = video_recorder_.IsRecording() &&
                             video_recorder_.ShouldCaptureFrame(record_dt);
  // Use hasGpuFallenBehind() (GPU fence check) for pre-SyncScene skipping so
  // Filament's BufferStuffingDetector is always serviced by beginFrame() rather
  // than wedging skipFrame() in a permanent skip loop after a slow frame.
  if (renderer_->hasGpuFallenBehind()) {
    // Never skip a frame that has a capture or recording frame due. In headless
    // runs with a pending capture (e.g. MERCURY_CAPTURE_FRAME), also wait for
    // in-flight GPU work instead of spinning skipped frames past quit /
    // --frames before capture_frame_ is reached.
    if (capture_due || recording_due || (IsHeadless() && capture_pending)) {
      MERCURY_PROFILE_SCOPE_CAT("wait_for_gpu", "sync");
      engine_->flushAndWait();
    } else if (IsInRunLoop() || Profiler::BenchActive()) {
      // Standalone desktop loop (and benchmarks) run as fast as the GPU can
      // accept work. Waiting for the oldest in-flight fence instead of calling
      // skipFrame() keeps CPU/GPU pipelined (without draining the full queue)
      // and avoids 90 kHz busy-spinning skipped frames that starve the render
      // thread and distort FPS/benchmark metrics.
      MERCURY_PROFILE_SCOPE_CAT("wait_for_gpu", "sync");
      const auto wait_start = std::chrono::steady_clock::now();
      while (renderer_->hasGpuFallenBehind()) {
        if (std::chrono::steady_clock::now() - wait_start >
            std::chrono::seconds(2)) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
    }
    if (renderer_->hasGpuFallenBehind()) {
      last_render_skipped_ = true;
      renderer_->skipFrame();
      return;
    }
  }
  frame_counter_++;

  // Standalone Player runtime debug view cycling: F9 cycles passes, Shift+F9
  // resets to Lit, F8 cycles shadow atlas layer (0..3) in Shadow Atlas mode.
#if !defined(__EMSCRIPTEN__)
  if (!IsHeadless() && !scene_texture_enabled_ && GetWindow()) {
    const bool f9 = glfwGetKey(GetWindow(), GLFW_KEY_F9) == GLFW_PRESS;
    if (f9 && !debug_f9_was_down_) {
      const bool shift =
          glfwGetKey(GetWindow(), GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS ||
          glfwGetKey(GetWindow(), GLFW_KEY_RIGHT_SHIFT) == GLFW_PRESS;
      if (shift) {
        SetDebugViewMode(DebugViewMode::kLit);
      } else {
        const int next = (static_cast<int>(debug_view_mode_) + 1) %
                         static_cast<int>(DebugViewMode::kCount);
        SetDebugViewMode(static_cast<DebugViewMode>(next));
      }
      PDebug::info("Debug view mode: {} ({})",
                   DebugViewModeLabel(debug_view_mode_),
                   DebugViewModeName(debug_view_mode_));
    }
    debug_f9_was_down_ = f9;
    const bool f8 = glfwGetKey(GetWindow(), GLFW_KEY_F8) == GLFW_PRESS;
    if (f8 && !debug_f8_was_down_ &&
        debug_view_mode_ == DebugViewMode::kShadowAtlas) {
      SetDebugShadowLayer((debug_shadow_layer_ + 1) % 4);
      PDebug::info("Debug shadow atlas layer: {}", debug_shadow_layer_);
    }
    debug_f8_was_down_ = f8;
  }
#endif
  ApplyDebugRegistry();

  const uint32_t window_width = static_cast<uint32_t>(std::max(0, GetWidth()));
  const uint32_t window_height =
      static_cast<uint32_t>(std::max(0, GetHeight()));
  const uint32_t view_width = scene_texture_enabled_ && scene_target_.target
                                  ? scene_target_.width
                                  : window_width;
  const uint32_t view_height = scene_texture_enabled_ && scene_target_.target
                                   ? scene_target_.height
                                   : window_height;
  std::vector<RenderCamera> cameras = FrameCameras(
      static_cast<float>(view_width), static_cast<float>(view_height));

  std::unordered_set<std::string> active_rts;
  std::unordered_map<std::string, filament::Texture*> rt_map;
  for (const RenderCamera& camera : cameras) {
    if (camera.target_texture.empty()) continue;
    active_rts.insert(camera.target_texture);
    Offscreen& rt = render_texture_targets_[camera.target_texture];
    const uint32_t w =
        static_cast<uint32_t>(std::clamp(camera.target_width, 1, 8192));
    const uint32_t h =
        static_cast<uint32_t>(std::clamp(camera.target_height, 1, 8192));
    EnsureOffscreen(rt, w, h, scene_renderer_.scene(), false);
    if (rt.color) rt_map[camera.target_texture] = rt.color;
  }
  scene_renderer_.SetRenderTextures(rt_map);
  bool flushed_for_rt_removal = false;
  std::erase_if(render_texture_targets_, [&](auto& item) {
    if (active_rts.contains(item.first)) return false;
    if (!flushed_for_rt_removal) {
      engine_->flushAndWait();
      flushed_for_rt_removal = true;
    }
    DestroyOffscreen(item.second);
    return true;
  });

  const RenderCamera* main = nullptr;
  for (const RenderCamera& camera : cameras) {
    if (camera.target_texture.empty() && !camera.overlay) {
      main = &camera;
      break;
    }
  }
  if (main) {
    // Column-major view matrix row 2 is the camera's +Z (back) axis in world space.
    const glm::vec3 cam_forward(
        -main->view[0][2], -main->view[1][2], -main->view[2][2]);
    scene_renderer_.SetCameraPose(main->position, cam_forward);
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("sync_scene", "render");
    scene_renderer_.SyncScene(*game_scene_);
  }
  std::erase_if(garbage_color_gradings_, [&](const auto& item) {
    if (item.first + 3 > frame_counter_) return false;
    engine_->destroy(item.second);
    return true;
  });
  const RenderSettings render_settings = ApplyPerfDisableFlags(
      game_scene_->GetRenderSettings(), perf_disable_flags_);

  // Step pre-bloom eye adaptation (ingest latest non-blocking measurement).
  const auto now_ae = std::chrono::steady_clock::now();
  const float ae_dt =
      has_ae_time_
          ? std::chrono::duration<float>(now_ae - last_ae_time_).count()
          : (1.0f / 60.0f);
  last_ae_time_ = now_ae;
  has_ae_time_ = true;
  const bool ae_enabled = !EffectiveEditorFastMode() &&
                          debug_view_mode_ == DebugViewMode::kLit &&
                          render_settings.post_processing &&
                          render_settings.auto_exposure && main &&
                          main->post_processing;
  {
    MERCURY_PROFILE_SCOPE_CAT("auto_exposure_step", "render");
    AutoExposureParams ae_params;
    ae_params.enabled = ae_enabled;
    ae_params.min_ev = render_settings.auto_exposure_min_ev;
    ae_params.max_ev = render_settings.auto_exposure_max_ev;
    ae_params.speed_up = render_settings.auto_exposure_speed_up;
    ae_params.speed_down = render_settings.auto_exposure_speed_down;
    ae_params.key_value = render_settings.auto_exposure_key_value;
    if (ae_enabled) {
      if (ae_target_.target) {
        UpdateAutoExposureFromOffscreen(ae_target_, render_settings);
      } else if (scene_texture_enabled_ && scene_target_.target) {
        UpdateAutoExposureFromOffscreen(scene_target_, render_settings);
      } else if (record_target_.target) {
        UpdateAutoExposureFromOffscreen(record_target_, render_settings);
      } else if (capture_target_.target) {
        UpdateAutoExposureFromOffscreen(capture_target_, render_settings);
      }
    }
    adapted_ev_ = auto_exposure_.Step(ae_dt, ae_params);
  }

  const UI::UIDrawData* game_ui = nullptr;
  if ((!IsHeadless() || recording_due || capture_due) &&
      !scene_texture_enabled_) {
    game_ui = game_scene_->GetUIDrawData();
  }
  {
    MERCURY_PROFILE_SCOPE_CAT("ui_prepare", "ui");
    ui_renderer_.Prepare(engine_, game_ui ? *game_ui : UI::UIDrawData{});
  }
  {
    const RenderStats rs = GetRenderStats();
    Profiler::SetCounter("draw_calls", static_cast<double>(rs.draw_calls));
    Profiler::SetCounter("proxies", static_cast<double>(rs.proxies));
    Profiler::SetCounter("meshes", static_cast<double>(rs.meshes));
    Profiler::SetCounter("textures", static_cast<double>(rs.textures));
    Profiler::SetCounter("ui_renderables",
                         static_cast<double>(rs.ui_renderables));
    Profiler::SetCounter("shadowed_point_lights",
                         static_cast<double>(rs.shadowed_point_lights));
    Profiler::SetCounter("shadow_layers",
                         static_cast<double>(rs.shadow_layers));
    Profiler::SetCounter("ssr_materials",
                         static_cast<double>(rs.ssr_materials));
    Profiler::SetCounter("reflection_probes",
                         static_cast<double>(rs.reflection_probes));
    Profiler::SetCounter("gi_probes", static_cast<double>(rs.gi_probes));
  }

  {
    MERCURY_PROFILE_SCOPE_CAT("begin_frame", "render");
    if (!renderer_->beginFrame(frame_swap)) {
      last_render_skipped_ = true;
      return;
    }
  }

  // The view the frame's render hooks see: the window's scene view, or the
  // editor's offscreen view in a headless application.
  filament::View* hook_view = nullptr;

  for (const RenderCamera& camera : cameras) {
    if (camera.target_texture.empty()) continue;
    auto it = render_texture_targets_.find(camera.target_texture);
    if (it == render_texture_targets_.end() || !it->second.target) continue;
    Offscreen& rt = it->second;
    const glm::vec4 bg = glm::clamp(camera.background, 0.0f, 1.0f);
    scene_sky_->setColor(
        ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
    SetupCamera(rt.camera, camera);
    ApplyPostProcess(rt.view, render_settings, camera);
    scene_renderer_.SetSkyboxForClear(camera.clear ==
                                      static_cast<int>(CameraClear::kSkybox));
    rt.view->setVisibleLayers(0xff, camera.culling_mask & 0xff);
    renderer_->render(rt.view);
  }

  if (main) scene_renderer_.SetProbeBackground(main->background);

  // The window (when there is one) shows the main camera, with the game's
  // UI over it.
  if (!IsHeadless() && main) {
    {
      MERCURY_PROFILE_SCOPE_CAT("apply_post_process", "render");
      const glm::vec4 bg = glm::clamp(main->background, 0.0f, 1.0f);
      scene_sky_->setColor(
          ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
      SetupCamera(scene_camera_, *main, ae_enabled ? adapted_ev_ : 0.0f);
      ApplyPostProcess(scene_view_, render_settings, *main, true);
      scene_view_->setViewport(
          filament::Viewport(0, 0, window_width, window_height));
      scene_renderer_.SetSkyboxForClear(main->clear ==
                                        static_cast<int>(CameraClear::kSkybox));
      scene_view_->setVisibleLayers(0xff, main->culling_mask & 0xff);
      RenderHooks::Instance().InvokePreRender(*engine_, *scene_view_);
      hook_view = scene_view_;
    }
    {
      MERCURY_PROFILE_SCOPE_CAT("render_scene", "render");
      renderer_->render(scene_view_);
      if (ae_enabled) {
        RenderAutoExposureMeteringPass(*main, render_settings, adapted_ev_);
      }
    }
    if (game_ui) {
      MERCURY_PROFILE_SCOPE_CAT("render_ui", "ui");
      // The UI scene's skybox belongs to the UI Builder canvas; over the
      // window the UI must be a pure overlay.
      ui_renderer_.scene()->setSkybox(nullptr);
      ui_view_->setViewport(scene_view_->getViewport());
      renderer_->render(ui_view_);
    }
  } else if (IsHeadless() && Profiler::BenchActive() && main &&
             !scene_texture_enabled_) {
    // Headless GPU benchmark mode: render full-pipeline offscreen frames so
    // --headless + MERCURY_BENCH_FRAMES measures real GPU & backend performance
    // without requiring a desktop window or hitting VSync caps.
    static const uint32_t kBenchW = [] {
      const char* s = std::getenv("MERCURY_BENCH_WIDTH");
      const unsigned long v = s ? std::strtoul(s, nullptr, 10) : 1280ul;
      return static_cast<uint32_t>(std::clamp(v, 64ul, 3840ul));
    }();
    static const uint32_t kBenchH = [] {
      const char* s = std::getenv("MERCURY_BENCH_HEIGHT");
      const unsigned long v = s ? std::strtoul(s, nullptr, 10) : 720ul;
      return static_cast<uint32_t>(std::clamp(v, 64ul, 2160ul));
    }();
    EnsureOffscreen(bench_target_, kBenchW, kBenchH, scene_renderer_.scene(),
                    false);
    if (bench_target_.target) {
      {
        MERCURY_PROFILE_SCOPE_CAT("apply_post_process", "render");
        const glm::vec4 bg = glm::clamp(main->background, 0.0f, 1.0f);
        scene_sky_->setColor(
            ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
        SetupCamera(bench_target_.camera, *main,
                    ae_enabled ? adapted_ev_ : 0.0f);
        ApplyPostProcess(bench_target_.view, render_settings, *main, true);
        scene_renderer_.SetSkyboxForClear(
            main->clear == static_cast<int>(CameraClear::kSkybox));
        bench_target_.view->setVisibleLayers(0xff, main->culling_mask & 0xff);
        hook_view = bench_target_.view;
      }
      {
        MERCURY_PROFILE_SCOPE_CAT("render_scene", "render");
        renderer_->render(bench_target_.view);
        if (ae_enabled) {
          RenderAutoExposureMeteringPass(*main, render_settings, adapted_ev_);
        }
      }
    }
  }

  // Offscreen capture (both headless and windowed Play sessions). Rendering
  // into a dedicated offscreen RenderTarget avoids flaky Vulkan/MoltenVK
  // swapchain readPixels stalls on repeated captures within one session.
  // Warm up the capture view for a few frames prior to `capture_frame_` so
  // temporal effects (SSR, TAA) have valid previous-frame history.
  constexpr uint64_t kCaptureWarmupFrames = 8;
  const bool capture_warming =
      main && !capture_path_.empty() && window_width > 0 && window_height > 0 &&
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
    EnsureOffscreen(capture_target_, w, h, scene_renderer_.scene(), false);
    const glm::vec4 bg = glm::clamp(main->background, 0.0f, 1.0f);
    scene_sky_->setColor(
        ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
    SetupCamera(capture_target_.camera, *main, ae_enabled ? adapted_ev_ : 0.0f);
    ApplyPostProcess(capture_target_.view, render_settings, *main, true);
    scene_renderer_.SetSkyboxForClear(main->clear ==
                                      static_cast<int>(CameraClear::kSkybox));
    capture_target_.view->setVisibleLayers(0xff, main->culling_mask & 0xff);
    renderer_->render(capture_target_.view);
    if (ae_enabled && !offscreen_capturing) {
      ReadOffscreen(capture_target_, adapted_ev_);
    }
    if (offscreen_capturing) {
      if (game_ui) {
        ui_renderer_.scene()->setSkybox(nullptr);
        ui_view_->setRenderTarget(capture_target_.target);
        ui_view_->setViewport(filament::Viewport(0, 0, w, h));
        renderer_->render(ui_view_);
        ui_view_->setRenderTarget(nullptr);
      }
      ReadOffscreen(capture_target_, ae_enabled ? adapted_ev_ : 0.0f);
    }
  }

  // Gameplay clip recording (ffmpeg): render the main camera directly at low
  // resolution into a dedicated offscreen target so both headless and windowed
  // sessions produce small 30 fps clips without CPU downscaling.
  const bool recording_frame = recording_due && main;
  if (recording_frame) {
    const uint32_t w = video_recorder_.Width();
    const uint32_t h = video_recorder_.Height();
    EnsureOffscreen(record_target_, w, h, scene_renderer_.scene(), false);
    const glm::vec4 bg = glm::clamp(main->background, 0.0f, 1.0f);
    scene_sky_->setColor(
        ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
    SetupCamera(record_target_.camera, *main, ae_enabled ? adapted_ev_ : 0.0f);
    ApplyPostProcess(record_target_.view, render_settings, *main, true);
    scene_renderer_.SetSkyboxForClear(main->clear ==
                                      static_cast<int>(CameraClear::kSkybox));
    record_target_.view->setVisibleLayers(0xff, main->culling_mask & 0xff);
    renderer_->render(record_target_.view);
    if (game_ui) {
      ui_renderer_.scene()->setSkybox(nullptr);
      ui_view_->setRenderTarget(record_target_.target);
      ui_view_->setViewport(filament::Viewport(0, 0, w, h));
      renderer_->render(ui_view_);
      ui_view_->setRenderTarget(nullptr);
    }
    ReadOffscreen(record_target_, ae_enabled ? adapted_ev_ : 0.0f);
  }

  // The editor's scene viewport.
  if (scene_texture_enabled_ && scene_target_.target) {
    if (main) {
      const glm::vec4 bg = glm::clamp(main->background, 0.0f, 1.0f);
      scene_sky_->setColor(
          ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
      SetupCamera(scene_target_.camera, *main, ae_enabled ? adapted_ev_ : 0.0f);
      if (EffectiveEditorFastMode()) {
        ApplyEditorFastPostProcess(scene_target_.view, render_settings, *main);
      } else {
        scene_target_.view->setShadowingEnabled(true);
        ApplyPostProcess(scene_target_.view, render_settings, *main, true);
      }
      scene_renderer_.SetSkyboxForClear(main->clear ==
                                        static_cast<int>(CameraClear::kSkybox));
      scene_target_.view->setVisibleLayers(0xff, main->culling_mask & 0xff);
      if (!hook_view) {
        RenderHooks::Instance().InvokePreRender(*engine_, *scene_target_.view);
        hook_view = scene_target_.view;
      }
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      if (scene_target_.uses_imported_surface && scene_surface_ &&
          headless_swap_) {
        if (!surface_callback_installed_) {
          std::weak_ptr<fil::MetalViewportSurface> weak_surf = scene_surface_;
          headless_swap_->setFrameCompletedCallback(
              &ImmediateCallbackHandler::Instance(),
              [weak_surf](filament::SwapChain*) {
                if (auto surf = weak_surf.lock()) {
                  surf->ConvertNextPendingAsync();
                }
              });
          surface_callback_installed_ = true;
        }
        scene_color_slot_ = (scene_color_slot_ + 1) & 1;
        filament::RenderTarget* active_rt = scene_color_slot_ == 0
                                                ? scene_target_.target
                                                : scene_target_.alt_target;
        scene_target_.view->setRenderTarget(active_rt);
        renderer_->render(scene_target_.view);
        scene_surface_->EnqueuePendingFrame(scene_color_slot_, frame_counter_,
                                            scene_surface_->Generation());
      } else
#endif
      {
        renderer_->render(scene_target_.view);
        ReadOffscreen(scene_target_, ae_enabled ? adapted_ev_ : 0.0f);
      }
    }
  }

  // The editor's camera preview.
  if (preview_camera_ != entt::null && preview_target_.target) {
    RenderCamera preview;
    glm::mat4x4 view_proj, sky;
    glm::vec3 position(0.0f);
    auto& registry = game_scene_->GetRegistry();
    auto* cam = registry.try_get<Camera>(preview_camera_);
    auto* transform = registry.try_get<Transform>(preview_camera_);
    const float w = static_cast<float>(preview_target_.width);
    const float h = static_cast<float>(preview_target_.height);
    if (cam && transform &&
        game_scene_->GetCameraMatrices(preview_camera_, w, h, view_proj, sky,
                                       position)) {
      preview.entity = preview_camera_;
      preview.view = cam->GetView(*transform);
      preview.projection = cam->GetProjection(w, h);
      preview.position = position;
      preview.background = game_scene_->GetClearColor();
      if (auto* settings = registry.try_get<CameraComponent>(preview_camera_)) {
        preview.background = settings->background;
        preview.culling_mask = static_cast<uint32_t>(settings->culling_mask);
        preview.near_clip = settings->near_clip;
        preview.far_clip = settings->far_clip;
        preview.clear = static_cast<int>(settings->clear);
      }
      SetupCamera(preview_target_.camera, preview);
      ApplyPostProcess(preview_target_.view, render_settings, preview);
      scene_renderer_.SetSkyboxForClear(preview.clear ==
                                        static_cast<int>(CameraClear::kSkybox));
      preview_target_.view->setVisibleLayers(0xff, preview.culling_mask & 0xff);
      renderer_->render(preview_target_.view);
      ReadOffscreen(preview_target_);
    }
  }

  // The editor's UI Builder canvas.
  if (ui_preview_data_ && ui_preview_target_.target) {
    ui_preview_renderer_.Prepare(engine_, *ui_preview_data_);
    const glm::vec4 bg = glm::clamp(ui_preview_background_, 0.0f, 1.0f);
    ui_preview_sky_->setColor(
        ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), bg.a)));
    renderer_->render(ui_preview_target_.view);
    ReadOffscreen(ui_preview_target_);
  }

  {
    MERCURY_PROFILE_SCOPE_CAT("end_frame", "render");
    renderer_->endFrame();
  }
  // Collect completed GPU & backend-thread timings from Filament's history.
  {
    const auto history = renderer_->getFrameInfoHistory(4);
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
      const auto& fi = *it;
      if (fi.frameId <= last_gpu_frame_id_) continue;
      if (fi.gpuFrameDuration == filament::Renderer::FrameInfo::PENDING) {
        continue;
      }
      last_gpu_frame_id_ = fi.frameId;
      if (fi.gpuFrameDuration > 0) {
        Profiler::AddGpu("gpu_frame",
                         static_cast<double>(fi.gpuFrameDuration) / 1e6);
      }
      if (fi.backendBeginFrame > 0 &&
          fi.backendEndFrame > fi.backendBeginFrame) {
        Profiler::AddCpu(
            "backend_thread",
            static_cast<double>(fi.backendEndFrame - fi.backendBeginFrame) /
                1e6);
      }
    }
  }
#if defined(__EMSCRIPTEN__)
  engine_->execute();
#endif

  if (hook_view) {
    RenderHooks::Instance().InvokePostRender(*engine_, *hook_view);
  }

  if (offscreen_capturing) {
    engine_->flushAndWait();
    if (capture_target_.has_pixels) {
      WriteCapture(capture_target_.pixels, capture_target_.width,
                   capture_target_.height);
      capture_target_.has_pixels = false;
    }
  }
  if (recording_frame) {
    engine_->flushAndWait();
    if (record_target_.has_pixels) {
      video_recorder_.WriteFrame(record_target_.pixels.data(),
                                 record_target_.pixels.size());
      record_target_.has_pixels = false;
      if (record_quit_ && !video_recorder_.IsRecording()) {
        Quit();
      }
    }
  }
}

void FilamentApplication::OnResize(int32_t width, int32_t height) {
  Application::OnResize(width, height);
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (width > 0 && height > 0 && GetWindow()) {
    fil::CocoaResizeMetalLayer(GetWindow(), width, height);
  }
#elif !defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (vulkan_platform_ && width > 0 && height > 0) {
    fil::SetGlfwVulkanPlatformExtent(vulkan_platform_.get(),
                                     static_cast<uint32_t>(width),
                                     static_cast<uint32_t>(height));
    if (swapchain_ && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
      wayland_swapchain_dirty_ = true;
    }
  }
#endif
}

void FilamentApplication::EnableSceneTexture(bool enabled) {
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

void FilamentApplication::SetEditorFastMode(bool enabled) {
  if (editor_fast_mode_ == enabled) return;
  editor_fast_mode_ = enabled;
  scene_renderer_.SetEditorFastMode(EffectiveEditorFastMode());
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (enabled && !scene_surface_) {
    scene_surface_ = fil::MetalViewportSurface::Create();
  }
  if (scene_target_.target) {
    const uint32_t w = scene_target_.width;
    const uint32_t h = scene_target_.height;
    EnsureOffscreen(scene_target_, w, h, scene_renderer_.scene(), false,
                    enabled && scene_surface_ != nullptr);
  }
#endif
}

void FilamentApplication::SetDebugViewMode(DebugViewMode mode) {
  const int raw = static_cast<int>(mode);
  if (raw < 0 || raw >= static_cast<int>(DebugViewMode::kCount)) {
    mode = DebugViewMode::kLit;
  }
  if (debug_view_mode_ == mode) return;
  debug_view_mode_ = mode;
  scene_renderer_.SetDebugViewMode(mode);
  scene_renderer_.SetEditorFastMode(EffectiveEditorFastMode());
  ApplyDebugRegistry();
}

void FilamentApplication::SetDebugShadowLayer(int layer) {
  debug_shadow_layer_ = std::clamp(layer, 0, 63);
  ApplyDebugRegistry();
}

void FilamentApplication::ApplyDebugRegistry() {
  if (!engine_) return;
  auto& dbg = engine_->getDebugRegistry();
  const bool vis_cascades = debug_view_mode_ == DebugViewMode::kShadowCascades;
  const bool vis_atlas = debug_view_mode_ == DebugViewMode::kShadowAtlas;
  const bool vis_taa = debug_view_mode_ == DebugViewMode::kTaaDisocclusion;
  const bool vis_motion = debug_view_mode_ == DebugViewMode::kMotionVectors;
  dbg.setProperty("d.shadowmap.visualize_cascades", vis_cascades);
  dbg.setProperty("d.shadowmap.display_shadow_texture", vis_atlas);
  if (vis_atlas) {
    dbg.setProperty("d.shadowmap.display_shadow_texture_scale", 0.75f);
    dbg.setProperty("d.shadowmap.display_shadow_texture_layer",
                    debug_shadow_layer_);
    dbg.setProperty("d.shadowmap.display_shadow_texture_level", 0);
  }
  dbg.setProperty("d.taa.visualize_disocclusion", vis_taa);
  dbg.setProperty("d.renderer.display_motion_vectors", vis_motion);
}

void* FilamentApplication::AcquireSceneSurfaceMacOS(int& width, int& height,
                                                    uint64_t* frame_id) {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (scene_target_.uses_imported_surface && scene_surface_) {
    return scene_surface_->AcquireLatest(width, height, frame_id);
  }
#endif
  width = 0;
  height = 0;
  if (frame_id) *frame_id = 0;
  return nullptr;
}

void FilamentApplication::SetSceneViewportSize(int width, int height) {
  const uint32_t w = static_cast<uint32_t>(std::max(1, width));
  const uint32_t h = static_cast<uint32_t>(std::max(1, height));
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  const bool use_surface = editor_fast_mode_ && scene_surface_ != nullptr;
#else
  const bool use_surface = false;
#endif
  EnsureOffscreen(scene_target_, w, h, scene_renderer_.scene(), false,
                  use_surface);
  if (scene_texture_enabled_ && game_scene_) {
    game_scene_->SetWidth(static_cast<float>(scene_target_.width));
    game_scene_->SetHeight(static_cast<float>(scene_target_.height));
  }
}

filament::math::float2
FilamentApplication::SceneViewDynamicResolutionScaleForTest() const {
  if (!scene_target_.view) return {1.0f, 1.0f};
  return scene_target_.view->getLastDynamicResolutionScale();
}

bool FilamentApplication::CopyScenePixels(int& width, int& height,
                                          std::vector<uint8_t>& rgba_out,
                                          uint64_t* frame_id) {
  return CopyOffscreen(scene_target_, width, height, rgba_out, frame_id);
}

size_t FilamentApplication::CopyScenePixelsDirect(
    uint64_t last_frame_id, bool swap_rb, int& width, int& height,
    uint64_t* frame_id, uint8_t* dst, size_t dst_cap) {
  return CopyOffscreenDirect(scene_target_, last_frame_id, swap_rb, width,
                             height, frame_id, dst, dst_cap);
}

uint64_t FilamentApplication::SceneFrameId() const {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (scene_target_.uses_imported_surface && scene_surface_) {
    return scene_surface_->LatestFrameId();
  }
#endif
  return OffscreenFrameId(scene_target_);
}

bool FilamentApplication::RenderScenePixelsNow(std::vector<uint8_t>* rgba,
                                               int* width, int* height,
                                               std::string* why) {
  if (why) why->clear();
  const auto fail = [why](const char* reason) {
    if (why) *why = reason;
    return false;
  };
  if (!rgba || !width || !height) return fail("invalid capture arguments");
  if (!engine_ || !renderer_ || !game_scene_ || !scene_renderer_.scene()) {
    return fail("renderer not ready");
  }
  // Drain any in-flight StepFrame() render or offscreen readback before
  // mutating scene_target_ and invoking renderStandaloneView().
  engine_->flushAndWait();

  // The capture tool has already set the editor camera's transform. The target
  // normally exists because SetViewState() calls SetSceneViewportSize(), but a
  // direct caller may not have created it yet.
  if (!scene_target_.target) {
    const uint32_t w = *width > 0 ? static_cast<uint32_t>(*width)
                                  : static_cast<uint32_t>(GetWidth());
    const uint32_t h = *height > 0 ? static_cast<uint32_t>(*height)
                                   : static_cast<uint32_t>(GetHeight());
    EnsureOffscreen(scene_target_, std::clamp(w, 1u, 8192u),
                    std::clamp(h, 1u, 8192u), scene_renderer_.scene(), false);
  }
  if (!scene_target_.target || !scene_target_.view || !scene_target_.camera) {
    return fail("offscreen scene target unavailable");
  }

  // Do the scene-side part of a frame (cameras and mirrored entities), but no
  // game logic, input, UI or swapchain work: a minimized window has no usable
  // framebuffer, and none of that is needed for this one offscreen image.
  scene_renderer_.SyncScene(*game_scene_);
  const uint32_t w = scene_target_.width;
  const uint32_t h = scene_target_.height;
  const std::vector<RenderCamera> cameras =
      FrameCameras(static_cast<float>(w), static_cast<float>(h));
  const RenderCamera* main = nullptr;
  for (const RenderCamera& camera : cameras) {
    if (camera.target_texture.empty() && !camera.overlay) {
      main = &camera;
      break;
    }
  }
  if (!main) return fail("no scene camera available");

  const RenderSettings settings = game_scene_->GetRenderSettings();
  const glm::vec4 bg = glm::clamp(main->background, 0.0f, 1.0f);
  scene_sky_->setColor(
      ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)));
  scene_renderer_.SetProbeBackground(main->background);
  scene_renderer_.SetSkyboxForClear(main->clear ==
                                    static_cast<int>(CameraClear::kSkybox));
  SetupCamera(scene_target_.camera, *main);
  scene_target_.view->setShadowingEnabled(true);
  ApplyPostProcess(scene_target_.view, settings, *main, true);
  scene_target_.view->setViewport(filament::Viewport(0, 0, w, h));
  scene_target_.view->setVisibleLayers(0xff, main->culling_mask & 0xff);

  // renderStandaloneView() requires a RenderTarget and must run outside
  // beginFrame()/endFrame(). EnsureOffscreen normally set one; restore any
  // temporary assignment so other views keep their state.
  filament::RenderTarget* previous_target =
      scene_target_.view->getRenderTarget();
  scene_target_.view->setRenderTarget(scene_target_.target);
  frame_counter_++;

  // Standalone Player runtime debug view cycling: F9 cycles passes, Shift+F9
  // resets to Lit, F8 cycles shadow atlas layer (0..3) in Shadow Atlas mode.
#if !defined(__EMSCRIPTEN__)
  if (!IsHeadless() && !scene_texture_enabled_ && GetWindow()) {
    const bool f9 = glfwGetKey(GetWindow(), GLFW_KEY_F9) == GLFW_PRESS;
    if (f9 && !debug_f9_was_down_) {
      const bool shift =
          glfwGetKey(GetWindow(), GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS ||
          glfwGetKey(GetWindow(), GLFW_KEY_RIGHT_SHIFT) == GLFW_PRESS;
      if (shift) {
        SetDebugViewMode(DebugViewMode::kLit);
      } else {
        const int next = (static_cast<int>(debug_view_mode_) + 1) %
                         static_cast<int>(DebugViewMode::kCount);
        SetDebugViewMode(static_cast<DebugViewMode>(next));
      }
      PDebug::info("Debug view mode: {} ({})",
                   DebugViewModeLabel(debug_view_mode_),
                   DebugViewModeName(debug_view_mode_));
    }
    debug_f9_was_down_ = f9;
    const bool f8 = glfwGetKey(GetWindow(), GLFW_KEY_F8) == GLFW_PRESS;
    if (f8 && !debug_f8_was_down_ &&
        debug_view_mode_ == DebugViewMode::kShadowAtlas) {
      SetDebugShadowLayer((debug_shadow_layer_ + 1) % 4);
      PDebug::info("Debug shadow atlas layer: {}", debug_shadow_layer_);
    }
    debug_f8_was_down_ = f8;
  }
#endif
  ApplyDebugRegistry();
  RenderHooks::Instance().InvokePreRender(*engine_, *scene_target_.view);
  renderer_->renderStandaloneView(scene_target_.view);
  RenderHooks::Instance().InvokePostRender(*engine_, *scene_target_.view);
  if (previous_target != scene_target_.target) {
    scene_target_.view->setRenderTarget(previous_target);
  }

  // readPixels completes asynchronously; flushAndWait both submits the
  // standalone render's readback and runs its callback, so the pixels are
  // ready when we return to the tool.
  bool scene_readback_pending = false;
  {
    std::lock_guard<std::mutex> lock(scene_target_.mutex);
    scene_readback_pending = scene_target_.readback_pending;
  }
  if (scene_readback_pending) engine_->flushAndWait();
  ReadOffscreen(scene_target_);
  engine_->flushAndWait();
  if (!CopyOffscreen(scene_target_, *width, *height, *rgba, nullptr))
    return fail("offscreen readback produced no pixels");
  return true;
}

void FilamentApplication::SetPreviewCamera(kEntityId camera, int width,
                                           int height) {
  preview_camera_ = camera;
  const uint32_t w = static_cast<uint32_t>(std::max(1, width));
  const uint32_t h = static_cast<uint32_t>(std::max(1, height));
  EnsureOffscreen(preview_target_, w, h, scene_renderer_.scene(), false);
}

bool FilamentApplication::CopyPreviewPixels(int& width, int& height,
                                            std::vector<uint8_t>& rgba_out,
                                            uint64_t* frame_id) {
  return CopyOffscreen(preview_target_, width, height, rgba_out, frame_id);
}

size_t FilamentApplication::CopyPreviewPixelsDirect(
    uint64_t last_frame_id, bool swap_rb, int& width, int& height,
    uint64_t* frame_id, uint8_t* dst, size_t dst_cap) {
  return CopyOffscreenDirect(preview_target_, last_frame_id, swap_rb, width,
                             height, frame_id, dst, dst_cap);
}

uint64_t FilamentApplication::PreviewFrameId() const {
  return OffscreenFrameId(preview_target_);
}

void FilamentApplication::SetUIPreview(const UI::UIDrawData* draw_data,
                                       int width, int height,
                                       glm::vec4 background) {
  ui_preview_data_ = draw_data;
  ui_preview_background_ = background;
  if (!draw_data) return;
  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 8192));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 8192));
  EnsureOffscreen(ui_preview_target_, w, h, ui_preview_renderer_.scene(), true);
}

bool FilamentApplication::CopyUIPreviewPixels(int& width, int& height,
                                              std::vector<uint8_t>& rgba_out,
                                              uint64_t* frame_id) {
  return CopyOffscreen(ui_preview_target_, width, height, rgba_out, frame_id);
}

size_t FilamentApplication::CopyUIPreviewPixelsDirect(
    uint64_t last_frame_id, bool swap_rb, int& width, int& height,
    uint64_t* frame_id, uint8_t* dst, size_t dst_cap) {
  return CopyOffscreenDirect(ui_preview_target_, last_frame_id, swap_rb, width,
                             height, frame_id, dst, dst_cap);
}

uint64_t FilamentApplication::UIPreviewFrameId() const {
  return OffscreenFrameId(ui_preview_target_);
}

bool FilamentApplication::HasPendingReadback() const {
  auto target_pending = [](const Offscreen& target, bool require_first_frame) {
    std::lock_guard<std::mutex> lock(target.mutex);
    if (target.readback_pending) return true;
    return require_first_frame && target.target != nullptr &&
           !target.has_pixels;
  };
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (scene_target_.uses_imported_surface && scene_surface_) {
    if (scene_texture_enabled_ && scene_surface_->HasPendingConversion()) {
      return true;
    }
  } else
#endif
      if (target_pending(scene_target_, scene_texture_enabled_))
    return true;
  if (target_pending(preview_target_, preview_camera_ != entt::null)) {
    return true;
  }
  if (target_pending(ui_preview_target_, ui_preview_data_ != nullptr)) {
    return true;
  }
  return false;
}

bool FilamentApplication::RenderUIPreviewPixelsNow(
    const UI::UIDrawData& draw_data, int width, int height,
    glm::vec4 background, std::vector<uint8_t>* rgba, std::string* why) {
  if (why) why->clear();
  const auto fail = [why](const char* reason) {
    if (why) *why = reason;
    return false;
  };
  if (!rgba || width <= 0 || height <= 0) {
    return fail("invalid UI preview arguments");
  }
  if (!engine_ || !renderer_ || !ui_preview_renderer_.scene()) {
    return fail("renderer not ready");
  }
  engine_->flushAndWait();
  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 8192));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 8192));
  EnsureOffscreen(ui_preview_target_, w, h, ui_preview_renderer_.scene(), true);
  if (!ui_preview_target_.target || !ui_preview_target_.view) {
    return fail("offscreen UI preview target unavailable");
  }
  ui_preview_renderer_.Prepare(engine_, draw_data);
  const glm::vec4 bg = glm::clamp(background, 0.0f, 1.0f);
  if (ui_preview_sky_) {
    ui_preview_sky_->setColor(
        ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), bg.a)));
  }
  ui_preview_target_.view->setViewport(filament::Viewport(0, 0, w, h));
  filament::RenderTarget* prev = ui_preview_target_.view->getRenderTarget();
  if (!prev)
    ui_preview_target_.view->setRenderTarget(ui_preview_target_.target);
  renderer_->renderStandaloneView(ui_preview_target_.view);
  if (!prev) ui_preview_target_.view->setRenderTarget(nullptr);

  bool ui_readback_pending = false;
  {
    std::lock_guard<std::mutex> lock(ui_preview_target_.mutex);
    ui_readback_pending = ui_preview_target_.readback_pending;
  }
  if (ui_readback_pending) engine_->flushAndWait();
  ReadOffscreen(ui_preview_target_);
  engine_->flushAndWait();
  int out_w = 0;
  int out_h = 0;
  if (!CopyOffscreen(ui_preview_target_, out_w, out_h, *rgba, nullptr)) {
    return fail("UI preview readback produced no pixels");
  }
  return true;
}

bool FilamentApplication::RenderPreviewSceneNow(GameScene& preview_scene,
                                                const RenderCamera& camera,
                                                int width, int height,
                                                std::vector<uint8_t>* rgba,
                                                std::string* why) {
  if (why) why->clear();
  const auto fail = [why](const char* reason) {
    if (why) *why = reason;
    return false;
  };
  if (!rgba || width <= 0 || height <= 0) {
    return fail("invalid asset preview arguments");
  }
  if (!engine_ || !renderer_) {
    return fail("renderer not ready");
  }
  const uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, 4096));
  const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 4096));

  fil::FilamentRenderer preview_renderer;
  if (!preview_renderer.Init(engine_)) {
    return fail("failed to initialize preview renderer");
  }
  const glm::vec4 bg = glm::clamp(camera.background, 0.0f, 1.0f);
  filament::Skybox* preview_sky =
      filament::Skybox::Builder()
          .color(ToFilament(glm::vec4(SrgbToLinear(glm::vec3(bg)), 1.0f)))
          .build(*engine_);
  preview_renderer.SetFallbackSkybox(preview_sky);
  preview_renderer.SetProbeBackground(camera.background);
  preview_renderer.SyncScene(preview_scene);

  Offscreen target;
  EnsureOffscreen(target, w, h, preview_renderer.scene(), false);
  bool ok = false;
  if (target.target && target.view && target.camera) {
    SetupCamera(target.camera, camera);
    ApplyPostProcess(target.view, preview_scene.GetRenderSettings(), camera,
                     false);
    target.view->setViewport(filament::Viewport(0, 0, w, h));
    target.view->setVisibleLayers(0xff, camera.culling_mask & 0xff);
    renderer_->renderStandaloneView(target.view);
    ReadOffscreen(target);
    engine_->flushAndWait();
    if (target.has_pixels) {
      *rgba = target.pixels;
      ok = true;
    } else if (why) {
      *why = "asset preview readback produced no pixels";
    }
  } else if (why) {
    *why = "failed to allocate offscreen preview target";
  }

  DestroyOffscreen(target);
  preview_renderer.Shutdown(engine_);
  if (preview_sky) engine_->destroy(preview_sky);
  return ok;
}

bool FilamentApplication::BakeLightProbesNow(int override_bounces,
                                             int override_capture_size,
                                             LightProbeBakeResult* out,
                                             std::string* why) {
  if (!engine_ || !game_scene_) {
    if (why) *why = "renderer not ready";
    return false;
  }
  const bool ok = scene_renderer_.BakeProbesNow(
      engine_, *game_scene_, override_bounces, override_capture_size, out, why);
  if (ok) engine_->flushAndWait();
  return ok;
}

bool FilamentApplication::BakeSceneGINow(const std::string& save_path,
                                         GIBakeResult* out, std::string* why) {
  if (!engine_ || !game_scene_) {
    if (why) *why = "renderer not ready";
    return false;
  }
  return scene_renderer_.BakeSceneGINow(engine_, *game_scene_, save_path, out,
                                        why);
}

RenderHost::RenderStats FilamentApplication::GetRenderStats() const {
  RenderStats stats = scene_renderer_.GetStats();
  stats.ui_renderables = static_cast<uint32_t>(ui_renderer_.RenderableCount());
  return stats;
}

void FilamentApplication::RequestCapture(const std::string& file) {
  RequestCaptureSized(file, 0, 0);
}

void FilamentApplication::RequestCaptureSized(const std::string& file,
                                              uint32_t width, uint32_t height) {
  // Like dumps, capture paths belong inside the project root when a project is
  // loaded so an input script cannot write outside it.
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
  if (IsHeadless()) {
    PDebug::info("Headless capture of {} will render offscreen this frame",
                 capture_path_);
  }
}

void FilamentApplication::StartRecording(const std::string& file,
                                         uint64_t max_frames, uint32_t width,
                                         uint32_t height, uint32_t fps) {
  // Like dumps and captures, recording paths belong inside the project root
  // when a project is loaded so an input script cannot write outside it.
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

void FilamentApplication::StopRecording() {
  if (video_recorder_.IsRecording()) {
    video_recorder_.Stop();
  }
}

void FilamentApplication::ReadCaptureSettings() {
  // Disable debug capture/recording environment variables in shipped packed
  // release builds so external env vars cannot write arbitrary files.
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

  if (const char* dbg = std::getenv("MERCURY_DEBUG_VIEW"); dbg && *dbg) {
    DebugViewMode parsed = DebugViewMode::kLit;
    if (ParseDebugViewMode(dbg, &parsed)) {
      SetDebugViewMode(parsed);
      PDebug::info("MERCURY_DEBUG_VIEW enabled: {} ({})",
                   DebugViewModeLabel(parsed), DebugViewModeName(parsed));
    } else {
      PDebug::warn("Unknown MERCURY_DEBUG_VIEW value '{}'", dbg);
    }
  }
  if (const char* layer = std::getenv("MERCURY_DEBUG_SHADOW_LAYER");
      layer && *layer) {
    SetDebugShadowLayer(static_cast<int>(std::strtol(layer, nullptr, 10)));
  }

  if (const char* path = std::getenv("MERCURY_CAPTURE"); path && *path) {
    const std::filesystem::path resolved =
        resolve_env_path(path, "MERCURY_CAPTURE");
    if (!resolved.empty()) capture_path_ = resolved.string();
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

void FilamentApplication::WriteCapture(const std::vector<uint8_t>& pixels,
                                       uint32_t width, uint32_t height) {
  std::string png;
  auto write_chunk = [](void* ctx, void* data, int size) {
    if (size <= 0) return;
    auto* out = static_cast<std::string*>(ctx);
    out->append(static_cast<const char*>(data), static_cast<size_t>(size));
  };
  const bool encoded =
      stbi_write_png_to_func(write_chunk, &png, static_cast<int>(width),
                             static_cast<int>(height), 4, pixels.data(),
                             static_cast<int>(width) * 4) != 0;
  if (encoded && os::WriteFileAtomic(capture_path_, png)) {
    PDebug::info("Saved capture to {}", capture_path_);
  } else {
    PDebug::error("Could not write capture to {}", capture_path_);
  }
  capture_path_.clear();
  capture_width_ = 0;
  capture_height_ = 0;
  if (capture_quit_) Quit();
}

}  // namespace Mercury
