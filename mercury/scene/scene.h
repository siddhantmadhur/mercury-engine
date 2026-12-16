// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * scene.h
 *
 * Responsible for:
 * - handling objects
 * - handling properties
 * - creating vertex buffers
 * - handling models
 *
 */

#ifndef MERCURYENGINE_SCENE_H
#define MERCURYENGINE_SCENE_H
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "input/input_manager.h"
#include "physics_engine/physics_engine.h"
#include "pobject/manager.h"
#include "scripting/event_bus.h"

namespace Mercury {

class RenderHooks;

namespace UI {
struct UIDrawData;
}

// Diagnostic visualization passes available in the Editor viewport, Player
// runtime (F9 / --debug-view / MERCURY_DEBUG_VIEW), and RPC capture_viewport.
enum class DebugViewMode : int {
  kLit = 0,
  kShadowsOnly = 1,
  kShadowCascades = 2,
  kShadowAtlas = 3,
  kDirectOnly = 4,
  kIndirectGi = 5,
  kSkyVisibility = 6,
  kAmbientOcclusion = 7,
  kReflections = 8,
  kNormals = 9,
  kAlbedo = 10,
  kRoughnessMetallic = 11,
  kTaaDisocclusion = 12,
  kMotionVectors = 13,
  kCount = 14,
};

inline const char* DebugViewModeName(DebugViewMode mode) {
  switch (mode) {
    case DebugViewMode::kLit: return "lit";
    case DebugViewMode::kShadowsOnly: return "shadows";
    case DebugViewMode::kShadowCascades: return "cascades";
    case DebugViewMode::kShadowAtlas: return "shadow_atlas";
    case DebugViewMode::kDirectOnly: return "direct";
    case DebugViewMode::kIndirectGi: return "gi";
    case DebugViewMode::kSkyVisibility: return "sky_vis";
    case DebugViewMode::kAmbientOcclusion: return "ao";
    case DebugViewMode::kReflections: return "reflections";
    case DebugViewMode::kNormals: return "normals";
    case DebugViewMode::kAlbedo: return "albedo";
    case DebugViewMode::kRoughnessMetallic: return "orm";
    case DebugViewMode::kTaaDisocclusion: return "taa_disocclusion";
    case DebugViewMode::kMotionVectors: return "motion_vectors";
    case DebugViewMode::kCount: break;
  }
  return "lit";
}

inline const char* DebugViewModeLabel(DebugViewMode mode) {
  switch (mode) {
    case DebugViewMode::kLit: return "Lit";
    case DebugViewMode::kShadowsOnly: return "Shadows Only";
    case DebugViewMode::kShadowCascades: return "Shadow Cascades";
    case DebugViewMode::kShadowAtlas: return "Shadow Atlas";
    case DebugViewMode::kDirectOnly: return "Direct Light";
    case DebugViewMode::kIndirectGi: return "Indirect GI";
    case DebugViewMode::kSkyVisibility: return "Sky Visibility";
    case DebugViewMode::kAmbientOcclusion: return "Ambient Occlusion";
    case DebugViewMode::kReflections: return "Reflections";
    case DebugViewMode::kNormals: return "World Normals";
    case DebugViewMode::kAlbedo: return "Albedo";
    case DebugViewMode::kRoughnessMetallic: return "Roughness / Metallic";
    case DebugViewMode::kTaaDisocclusion: return "TAA Disocclusion";
    case DebugViewMode::kMotionVectors: return "Motion Vectors";
    case DebugViewMode::kCount: break;
  }
  return "Lit";
}

inline bool ParseDebugViewMode(std::string_view text, DebugViewMode* out) {
  if (!out) return false;
  std::string norm;
  norm.reserve(text.size());
  for (unsigned char c : text) {
    if (c == '-' || c == ' ') {
      norm.push_back('_');
    } else {
      norm.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  if (norm == "lit" || norm == "default" || norm == "none" || norm == "0") {
    *out = DebugViewMode::kLit;
    return true;
  }
  if (norm == "shadows" || norm == "shadows_only" || norm == "shadow") {
    *out = DebugViewMode::kShadowsOnly;
    return true;
  }
  if (norm == "cascades" || norm == "shadow_cascades" || norm == "csm") {
    *out = DebugViewMode::kShadowCascades;
    return true;
  }
  if (norm == "shadow_atlas" || norm == "shadow_map" || norm == "shadowmap" ||
      norm == "atlas") {
    *out = DebugViewMode::kShadowAtlas;
    return true;
  }
  if (norm == "direct" || norm == "direct_only" || norm == "direct_light") {
    *out = DebugViewMode::kDirectOnly;
    return true;
  }
  if (norm == "gi" || norm == "indirect" || norm == "indirect_gi") {
    *out = DebugViewMode::kIndirectGi;
    return true;
  }
  if (norm == "sky_vis" || norm == "sky_visibility" || norm == "sky") {
    *out = DebugViewMode::kSkyVisibility;
    return true;
  }
  if (norm == "ao" || norm == "ambient_occlusion" || norm == "ssao" ||
      norm == "gtao") {
    *out = DebugViewMode::kAmbientOcclusion;
    return true;
  }
  if (norm == "reflections" || norm == "specular" || norm == "probes" ||
      norm == "ssr") {
    *out = DebugViewMode::kReflections;
    return true;
  }
  if (norm == "normals" || norm == "world_normals" || norm == "normal") {
    *out = DebugViewMode::kNormals;
    return true;
  }
  if (norm == "albedo" || norm == "base_color" || norm == "unlit") {
    *out = DebugViewMode::kAlbedo;
    return true;
  }
  if (norm == "orm" || norm == "roughness_metallic" || norm == "roughness") {
    *out = DebugViewMode::kRoughnessMetallic;
    return true;
  }
  if (norm == "taa" || norm == "taa_disocclusion" || norm == "disocclusion") {
    *out = DebugViewMode::kTaaDisocclusion;
    return true;
  }
  if (norm == "motion" || norm == "motion_vectors" || norm == "velocity") {
    *out = DebugViewMode::kMotionVectors;
    return true;
  }
  return false;
}

inline bool DebugViewNeedsFullPipeline(DebugViewMode mode) {
  switch (mode) {
    case DebugViewMode::kShadowsOnly:
    case DebugViewMode::kShadowCascades:
    case DebugViewMode::kShadowAtlas:
    case DebugViewMode::kDirectOnly:
    case DebugViewMode::kIndirectGi:
    case DebugViewMode::kSkyVisibility:
    case DebugViewMode::kAmbientOcclusion:
    case DebugViewMode::kReflections:
    case DebugViewMode::kTaaDisocclusion:
    case DebugViewMode::kMotionVectors:
      return true;
    default:
      return false;
  }
}

/**
 * @brief What a scene may ask of the application that renders it
 *
 * The editor uses this to draw the scene into offscreen render targets and
 * copy RGBA pixels into native editor viewports instead of straight to a
 * window.
 */
class RenderHost {
 public:
  virtual ~RenderHost() = default;

  // Render the scene into an offscreen target instead of the window.
  virtual void EnableSceneTexture(bool enabled) {}
  // Opt-in editor performance mode: disables expensive interactive viewport
  // passes (TAA, GTAO, SSR, bloom, dynamic shadows, live probe recapture) and
  // uses zero-copy GPU surface presentation on macOS while keeping full-quality
  // RenderScenePixelsNow() and Play-mode rendering intact.
  virtual void SetEditorFastMode(bool enabled) {}
  // Diagnostic view mode (Shadows Only, Shadow Cascades, Shadow Atlas, GI, AO,
  // Reflections, Normals, etc.) shared by the Editor viewport, Player, and RPC.
  virtual void SetDebugViewMode(DebugViewMode mode) {}
  virtual DebugViewMode GetDebugViewMode() const { return DebugViewMode::kLit; }
  virtual void SetDebugShadowLayer(int layer) {}
  virtual int GetDebugShadowLayer() const { return 0; }
  // Runtime subsystem-isolation bitmask (MERCURY_PERF_DISABLE / --perf-disable)
  // for A/B GPU/CPU bottleneck ablation without modifying maps.
  virtual void SetPerfDisableFlags(uint32_t flags) {}
  virtual uint32_t GetPerfDisableFlags() const { return 0; }
  // Returns a CFRetain'd CVPixelBufferRef for the latest zero-copy macOS scene
  // viewport frame (caller owns the retain), or nullptr when unavailable.
  virtual void* AcquireSceneSurfaceMacOS(int& width, int& height,
                                         uint64_t* frame_id) {
    return nullptr;
  }
  // True when the most recent Render() skipped GPU submission because the
  // backend frame queue was already full.
  virtual bool LastRenderSkipped() const { return false; }
  // Size of the offscreen target; takes effect on the rendered frame.
  virtual void SetSceneViewportSize(int width, int height) {}
  // Copy the latest rendered offscreen scene as RGBA8 pixels (width * height *
  // 4).
  virtual bool CopyScenePixels(int& width, int& height,
                               std::vector<uint8_t>& rgba_out,
                               uint64_t* frame_id = nullptr) {
    return false;
  }
  // Single-pass copy directly into a caller-provided buffer (optionally
  // swapping R/B for BGRA8 upload). Returns 0 when no pixels are ready or when
  // `last_frame_id` already matches the latest frame; returns required byte
  // count if `dst` is null or smaller than needed.
  virtual size_t CopyScenePixelsDirect(uint64_t last_frame_id, bool swap_rb,
                                       int& width, int& height,
                                       uint64_t* frame_id, uint8_t* dst,
                                       size_t dst_cap) {
    return 0;
  }
  virtual uint64_t SceneFrameId() const { return 0; }
  // Render the current scene view into the offscreen target right now and copy
  // its top-down RGBA8 pixels, without waiting for a presented frame (e.g.
  // while the editor window is minimized). Hosts that cannot do this leave
  // `why` with the reason and return false.
  virtual bool RenderScenePixelsNow(std::vector<uint8_t>* rgba, int* width,
                                    int* height, std::string* why) {
    if (why) *why = "offscreen rendering not supported";
    return false;
  }
  // Also render this frame from `camera` (an entity with a Camera and a
  // Transform) into a separate width x height target; entt::null skips it.
  // Call every frame the preview is shown.
  virtual void SetPreviewCamera(kEntityId camera, int width, int height) {}
  // Copy the latest rendered camera preview as RGBA8 pixels.
  virtual bool CopyPreviewPixels(int& width, int& height,
                                 std::vector<uint8_t>& rgba_out,
                                 uint64_t* frame_id = nullptr) {
    return false;
  }
  virtual size_t CopyPreviewPixelsDirect(uint64_t last_frame_id, bool swap_rb,
                                         int& width, int& height,
                                         uint64_t* frame_id, uint8_t* dst,
                                         size_t dst_cap) {
    return 0;
  }
  virtual uint64_t PreviewFrameId() const { return 0; }
  // Also render a UI draw list into a separate width x height target over
  // `background` (the editor's UI Builder canvas). Call every frame it is
  // shown; the draw data must stay alive until the frame is rendered.
  virtual void SetUIPreview(const UI::UIDrawData* draw_data, int width,
                            int height, glm::vec4 background) {}
  // Copy the latest rendered UI Builder canvas as RGBA8 pixels.
  virtual bool CopyUIPreviewPixels(int& width, int& height,
                                   std::vector<uint8_t>& rgba_out,
                                   uint64_t* frame_id = nullptr) {
    return false;
  }
  virtual size_t CopyUIPreviewPixelsDirect(uint64_t last_frame_id, bool swap_rb,
                                           int& width, int& height,
                                           uint64_t* frame_id, uint8_t* dst,
                                           size_t dst_cap) {
    return 0;
  }
  virtual uint64_t UIPreviewFrameId() const { return 0; }
  // True while an offscreen render target has an in-flight async readPixels
  // callback or has not yet produced its first frame.
  virtual bool HasPendingReadback() const { return false; }
  // Synchronously render a UI draw list into an offscreen target and copy its
  // top-down RGBA8 pixels without waiting for a presented frame.
  virtual bool RenderUIPreviewPixelsNow(const UI::UIDrawData& draw_data,
                                        int width, int height,
                                        glm::vec4 background,
                                        std::vector<uint8_t>* rgba,
                                        std::string* why) {
    if (why) *why = "offscreen UI preview rendering not supported";
    return false;
  }
  // Synchronously render an isolated preview scene from `camera` into an
  // offscreen target and copy its top-down RGBA8 pixels without touching the
  // active scene.
  virtual bool RenderPreviewSceneNow(class GameScene& preview_scene,
                                     const struct RenderCamera& camera,
                                     int width, int height,
                                     std::vector<uint8_t>* rgba,
                                     std::string* why) {
    if (why) *why = "offscreen asset preview rendering not supported";
    return false;
  }
  struct LightProbeBakeResult {
    bool baked = false;
    uint32_t capture_count = 0;
    int bounces = 0;
    int capture_size = 0;
    glm::vec3 center = glm::vec3(0.0f);
    double elapsed_ms = 0.0;
  };
  struct GIBakeResult {
    bool baked = false;
    uint32_t nx = 0;
    uint32_t ny = 0;
    uint32_t nz = 0;
    std::string path;
    double elapsed_ms = 0.0;
  };
  // Trigger an immediate multi-bounce cubemap capture on the active scene's
  // LightProbeVolume, bypassing frame quiet/interval delays. Pass <= 0 for
  // override_bounces or override_capture_size to use the volume's own settings.
  virtual bool BakeLightProbesNow(int override_bounces,
                                  int override_capture_size,
                                  LightProbeBakeResult* out, std::string* why) {
    if (why) *why = "light probe baking not supported";
    return false;
  }
  // Bake the 3D multi-bounce SH irradiance + sky-visibility GI probe grid for
  // the active scene and optionally save it to `save_path` (.mgi) for instant
  // runtime loading on native and WebGL2 builds.
  virtual bool BakeSceneGINow(const std::string& save_path, GIBakeResult* out,
                              std::string* why) {
    if (why) *why = "GI probe grid baking not supported";
    return false;
  }
  struct RenderStats {
    uint32_t draw_calls = 0;
    uint32_t proxies = 0;
    uint32_t meshes = 0;
    uint32_t textures = 0;
    uint32_t ui_renderables = 0;
    uint32_t probe_captures = 0;
    uint32_t shadowed_point_lights = 0;
    uint32_t shadow_layers = 0;
    uint32_t ssr_materials = 0;
    uint32_t reflection_probes = 0;
    uint32_t gi_probes = 0;
    bool has_probe = false;
  };
  virtual RenderStats GetRenderStats() const { return {}; }
  // The FPS overlay / telemetry toggle.
  virtual void SetShowRenderStats(bool show) {}
  virtual int GetAverageFps() const { return 0; }
  virtual void SetWindowTitle(const std::string& title) {}
};

/**
 * @brief A point light as the renderer sees it (world space)
 */
struct PointLightData {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 color = glm::vec3(1.0f);  // linear color * intensity
  float range = 10.0f;
  int shadows = 0;            // 0 none, 1 hard, 2 soft (PCSS edge)
  float radius = 0.05f;       // PCSS softness scales with it
  float shadow_bias = 0.02f;  // PCF only
  float flicker_intensity = 0.0f;  // [0..1] firelight modulation amplitude
  float flicker_speed = 6.0f;      // Hz-like animation speed
  float flicker_seed = 0.0f;       // deterministic per-light phase offset
};

/**
 * @brief A local parallax-corrected reflection probe (room / zone capture)
 */
struct ReflectionProbeData {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 bounds_min = glm::vec3(-5.0f);
  glm::vec3 bounds_max = glm::vec3(5.0f);
  float blend_distance = 1.5f;
  float intensity = 1.0f;
  int capture_size = 128;
  bool box_projection = true;
  int priority = 0;
  bool enabled = true;
};

/**
 * @brief A procedural HDR fire / flame billboard or crossed-quad emitter
 */
struct FlameEffectData {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 size = glm::vec3(0.65f, 1.1f, 0.65f);
  float intensity = 6.0f;
  glm::vec3 color_core = glm::vec3(1.0f, 0.92f, 0.62f);
  glm::vec3 color_edge = glm::vec3(1.0f, 0.28f, 0.04f);
  float speed = 1.0f;
  float ember_density = 0.6f;
  float seed = 0.0f;
  bool billboard = false;
};

/**
 * @brief A rectangular light as the renderer sees it (world space)
 */
struct AreaLightData {
  glm::vec3 position = glm::vec3(0.0f);           // center
  glm::vec3 right = glm::vec3(0.5f, 0.0f, 0.0f);  // half the width
  glm::vec3 up = glm::vec3(0.0f, 0.5f, 0.0f);     // half the height
  glm::vec3 color = glm::vec3(1.0f);              // linear radiance
  float range = 10.0f;
  bool two_sided = false;
  int shadows = 2;            // 0 none, 1 hard, 2 soft (PCSS edge)
  float shadow_bias = 0.02f;  // PCF only
  // The way it shines (right x up when single-sided).
  glm::vec3 Normal() const { return glm::normalize(glm::cross(right, up)); }
};

/**
 * @brief The map's LightProbeVolume, if it has one
 */
struct ProbeVolumeData {
  bool enabled = false;
  // A LightProbeVolume is in the map (the renderer captures a probe only for
  // these; without one, `enabled` and `automatic` are the defaults).
  bool placed = false;
  // The renderer fits the grid around the scene's still geometry (min, max
  // and counts are then ignored).
  bool automatic = false;
  glm::vec3 min = glm::vec3(0.0f);
  glm::vec3 max = glm::vec3(0.0f);
  glm::ivec3 counts = glm::ivec3(0);
  float intensity = 1.0f;
  int bounces = 2;
  int capture_size = 256;
  bool include_emission = true;
  int probes_per_frame = 0;
};

/**
 * @brief One directional light, point lights and ambient light, used by lit
 * meshes
 */
struct SceneLighting {
  glm::vec3 direction = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f));
  glm::vec3 color = glm::vec3(1.0f);            // color * intensity
  glm::vec3 ambient = glm::vec3(0.2f);          // from above
  glm::vec3 ambient_ground = glm::vec3(0.07f);  // from below
  // Filament IndirectLight intensity for the skybox, in lux.
  float environment_intensity = 30000.0f;
  bool cast_shadows = true;
  float shadow_bias = 0.0015f;        // PCF only
  float shadow_normal_bias = 0.035f;  // PCF only
  float shadow_distance = 120.0f;
  // Physical/artistic sun angular radius in degrees (drives PCSS penumbra).
  float sun_angular_radius = 1.25f;
  std::vector<PointLightData> point_lights;  // distance-prioritized in renderer
  std::vector<AreaLightData> area_lights;    // the renderer uses the first 4
  std::vector<ReflectionProbeData> reflection_probes;  // up to 8 local probes
  std::vector<FlameEffectData> flames;
  ProbeVolumeData probes;
};

/**
 * @brief Post-processing and renderer features for the frame (a URP volume
 * profile plus the renderer's features)
 */
struct RenderSettings {
  // Off: the scene renders as before post-processing existed (tonemapped in
  // the lit shader).
  bool post_processing = false;
  int tonemap = 2;  // 0 none, 1 neutral, 2 ACES, 3 AgX, 4 AgX Punchy
  float exposure = 1.0f;
  float color_contrast = 1.05f;
  float color_saturation = 1.0f;
  float color_temperature = 0.0f;
  float color_tint = 0.0f;
  float color_vibrance = 1.06f;
  // Filmic luminance-preserving roll-off & gamut mapping (prevents yellow/white
  // highlight clipping).
  bool color_luminance_scaling = true;
  bool color_gamut_mapping = true;
  // Subtle filmic cool-shadow / warm-highlight 3-zone grading.
  glm::vec4 color_shadows = glm::vec4(0.96f, 0.985f, 1.03f, 0.0f);
  glm::vec4 color_midtones = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
  glm::vec4 color_highlights = glm::vec4(1.03f, 1.00f, 0.96f, 0.0f);
  std::string color_lut_path;
  // Pre-bloom eye adaptation (histogram auto-exposure via Camera::setExposure).
  bool auto_exposure = true;
  float auto_exposure_min_ev = -1.5f;
  float auto_exposure_max_ev = 1.0f;
  float auto_exposure_speed_up = 1.0f;
  float auto_exposure_speed_down = 1.8f;
  float auto_exposure_key_value = 0.155f;
  float bloom_intensity = 0.0f;
  // > 0 enables Filament's threshold, which is fixed at 1.0; the number
  // itself has no further effect.
  float bloom_threshold = 1.0f;
  // Filament's BloomOptions::highlight: the brightest value fed to bloom.
  // The View clamps it to >= 10; lower values compress highlights and
  // reduce bloom.
  float bloom_highlight = 1000.0f;
  float bloom_scatter = 0.72f;
  bool bloom_high_quality = true;
  bool bloom_interpolate = true;
  bool bloom_lens_flare = false;
  float vignette_intensity = 0.0f;
  float vignette_smoothness = 0.2f;
  glm::vec2 vignette_center = glm::vec2(0.5f);
  // Ambient occlusion (on indirect light only) and anti-aliasing run with or
  // without post_processing.
  float ssao_intensity = 0.85f;
  float ssao_radius = 0.55f;
  float ao_power = 1.15f;
  int ssao_samples = 12;
  bool ao_bent_normals = true;
  // Native-only lighting upgrades (macOS Metal / desktop Vulkan; skipped
  // automatically on WebGL2 and in editor fast mode).
  bool contact_shadows = true;
  bool ssct_enabled = true;
  float ssct_intensity = 0.65f;
  bool high_quality_ao = true;
  // Atmospheric height fog (cross-platform via Filament FogOptions).
  // Gentle distant defaults keep interiors crisp while adding aerial haze.
  bool fog_enabled = true;
  float fog_distance = 35.0f;
  float fog_density = 0.0045f;
  float fog_height = 0.0f;
  float fog_height_falloff = 0.08f;
  glm::vec4 fog_color = glm::vec4(0.76f, 0.82f, 0.90f, 1.0f);
  bool fog_color_from_ibl = true;
  float fog_in_scattering_start = 18.0f;
  float fog_in_scattering_size = 24.0f;
  float fog_max_opacity = 0.65f;
  // 3D volumetric sun light shafts (god rays) raymarched from baked sun volume.
  bool light_shafts_enabled = true;
  float light_shafts_intensity = 0.28f;
  float light_shafts_density = 0.25f;
  float light_shafts_anisotropy = 0.68f;
  float light_shafts_max_distance = 45.0f;
  glm::vec4 light_shafts_color = glm::vec4(1.0f, 0.90f, 0.72f, 1.0f);
  // Multi-bounce 3D Directional L1 SH GI probe grid + raytraced sky visibility
  // + baked crevice AO. Pre-baked .mgi grids work on Metal, Vulkan, and WebGL2.
  bool gi_enabled = true;
  bool gi_auto_bake = true;
  float gi_intensity = 1.30f;
  float gi_sky_occlusion = 0.95f;
  // Auto-place parallax-corrected room reflection probes from the GI BVH when
  // a map has no manual ReflectionProbe / LightProbeVolume.
  bool auto_reflection_probes = true;
  // Physical Rayleigh+Mie procedural sky (opt-in) when a camera clears with
  // skybox and no panorama texture is set, plus Y-axis IBL rotation in degrees.
  bool procedural_sky = false;
  float skybox_rotation = 0.0f;
  // Chosen per project ([render] anti_aliasing); not part of a post-process
  // profile.
  enum class AntiAliasing { kNone, kFxaa, kTaa };
  AntiAliasing anti_aliasing = AntiAliasing::kTaa;
  float taa_sharpness = 0.15f;
  // AMD FSR 1 (Filament's EASU + RCAS): the window's scene is rendered at
  // render_scale of its size and upscaled. Works best with TAA.
  enum class FsrQuality { kHigh, kUltra };
  bool fsr = false;
  FsrQuality fsr_quality = FsrQuality::kUltra;
  float render_scale = 0.75f;  // 0.5 to 1
  float fsr_sharpness = 0.9f;  // RCAS, 0 to 1
  // Filament screen-space reflections for mirrors and glossy surfaces.
  bool screen_space_reflections = true;
  float reflection_distance = 12.0f;
  float reflection_thickness = 0.18f;
  float reflection_stride = 2.0f;
  float reflection_bias = 0.015f;
  // Filament's PCSS/EVSM soft shadows and shadow budget controls.
  bool soft_shadows = true;
  bool vsm_high_precision = true;
  float vsm_light_bleed_reduction = 0.35f;
  float shadow_penumbra_scale = 1.0f;
  float shadow_penumbra_ratio_scale = 1.15f;
  float shadow_max_penumbra_ratio = 6.0f;
  float shadow_max_search_radius = 0.85f;
  int max_shadowed_point_lights = 10;
  // Automatically promote bright/wide point lights (even when authored with
  // shadows="none") to cast soft shadows within the shadow budget so indoor
  // point lights do not bleed through walls or opaque fixtures.
  bool auto_point_light_shadows = true;
  // Linework's wide outline around objects on these rendering layers.
  uint32_t outline_layers = 0;
  glm::vec4 outline_color = glm::vec4(1.0f);
  float outline_width = 3.0f;
};

// Runtime subsystem-isolation flags (MERCURY_PERF_DISABLE / --perf-disable)
// allowing objective A/B profiling of individual render features on unmodified
// maps.
enum PerfDisableBit : uint32_t {
  kPerfDisableNone = 0,
  kPerfDisableShadows = 1u << 0,
  kPerfDisablePointShadows = 1u << 1,
  kPerfDisableSoftShadows = 1u << 2,
  kPerfDisableVsmHighPrecision = 1u << 3,
  kPerfDisableShadowAtlas = 1u << 4,
  kPerfDisableSsr = 1u << 5,
  kPerfDisableAo = 1u << 6,
  kPerfDisableSsct = 1u << 7,
  kPerfDisableTaa = 1u << 8,
  kPerfDisableBloom = 1u << 9,
  kPerfDisableFog = 1u << 10,
  kPerfDisableLightShafts = 1u << 11,
  kPerfDisableAutoExposure = 1u << 12,
  kPerfDisableGi = 1u << 13,
  kPerfDisableProbes = 1u << 14,
};

inline uint32_t ParsePerfDisableFlags(std::string_view csv) {
  uint32_t flags = kPerfDisableNone;
  size_t pos = 0;
  while (pos < csv.size()) {
    size_t comma = csv.find(',', pos);
    if (comma == std::string_view::npos) comma = csv.size();
    std::string tok;
    tok.reserve(comma - pos);
    for (size_t i = pos; i < comma; ++i) {
      char c = csv[i];
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      if (c == '-') c = '_';
      if (c != ' ' && c != '\t') tok.push_back(c);
    }
    if (tok == "shadows") flags |= kPerfDisableShadows;
    else if (tok == "point_shadows" || tok == "point") flags |= kPerfDisablePointShadows;
    else if (tok == "soft_shadows" || tok == "pcss") flags |= kPerfDisableSoftShadows;
    else if (tok == "vsm_high_precision" || tok == "vsm32") flags |= kPerfDisableVsmHighPrecision;
    else if (tok == "shadow_atlas" || tok == "atlas") flags |= kPerfDisableShadowAtlas;
    else if (tok == "ssr") flags |= kPerfDisableSsr;
    else if (tok == "ao" || tok == "ssao" || tok == "gtao") flags |= kPerfDisableAo;
    else if (tok == "ssct") flags |= kPerfDisableSsct;
    else if (tok == "taa") flags |= kPerfDisableTaa;
    else if (tok == "bloom") flags |= kPerfDisableBloom;
    else if (tok == "fog") flags |= kPerfDisableFog;
    else if (tok == "light_shafts" || tok == "shafts" || tok == "volumetrics") flags |= kPerfDisableLightShafts;
    else if (tok == "auto_exposure" || tok == "ae") flags |= kPerfDisableAutoExposure;
    else if (tok == "gi") flags |= kPerfDisableGi;
    else if (tok == "probes" || tok == "reflection_probes") flags |= kPerfDisableProbes;
    pos = comma + 1;
  }
  return flags;
}

inline RenderSettings ApplyPerfDisableFlags(RenderSettings s, uint32_t flags) {
  if (flags == kPerfDisableNone) return s;
  if (flags & kPerfDisablePointShadows) {
    s.max_shadowed_point_lights = 0;
    s.auto_point_light_shadows = false;
  }
  if (flags & kPerfDisableSoftShadows) s.soft_shadows = false;
  if (flags & kPerfDisableVsmHighPrecision) s.vsm_high_precision = false;
  if (flags & kPerfDisableSsr) s.screen_space_reflections = false;
  if (flags & kPerfDisableAo) {
    s.ssao_intensity = 0.0f;
    s.ssct_enabled = false;
  }
  if (flags & kPerfDisableSsct) s.ssct_enabled = false;
  if (flags & kPerfDisableTaa) {
    if (s.anti_aliasing == RenderSettings::AntiAliasing::kTaa) {
      s.anti_aliasing = RenderSettings::AntiAliasing::kFxaa;
    }
  }
  if (flags & kPerfDisableBloom) s.bloom_intensity = 0.0f;
  if (flags & kPerfDisableFog) s.fog_enabled = false;
  if (flags & kPerfDisableLightShafts) s.light_shafts_enabled = false;
  if (flags & kPerfDisableAutoExposure) s.auto_exposure = false;
  if (flags & kPerfDisableGi) s.gi_enabled = false;
  if (flags & kPerfDisableProbes) s.auto_reflection_probes = false;
  return s;
}

/**
 * @brief A camera the renderer draws this frame, in drawing order
 */
struct RenderCamera {
  kEntityId entity = entt::null;
  glm::mat4 view = glm::mat4(1.0f);
  glm::mat4 projection = glm::mat4(1.0f);
  glm::vec3 position = glm::vec3(0.0f);
  float near_clip = 0.1f;
  float far_clip = 1000.0f;
  uint32_t culling_mask = 0xffffffffu;
  int clear = 0;  // CameraClear: 0 skybox, 1 color, 2 depth only, 3 nothing
  glm::vec4 background = glm::vec4(0.1f, 0.1f, 0.1f, 1.0f);
  bool overlay = false;
  std::string target_texture;  // res:// RenderTexture; "" = the screen
  int target_width = 0;
  int target_height = 0;
  bool post_processing = true;
};

/**
 * @brief Universal abstraction around how worlds are created and modified
 *
 * Game scenes contain everything a renderer can need to draw to the screen.
 * There is no platform specific code and instead what it does is generate
 * different types of primitives that are specific. For example, for simple
 * shapes like cubes the primitives are only triangle vertices with color and it
 * can be generated by the application. Then the application can render it
 * however it likes(one by one or batched) and create the shaders required for
 * each primitive type
 *
 * @details
 * The application drives a scene in this order every frame:
 *
 * 1. `OnFrame(delta_time)` -- input, animation and non-simulation work.
 * 2. `OnTickBegin()`, then zero or more `OnTick(fixed_dt)` calls, each followed
 *    by one physics step. A long frame runs several ticks (capped at five) so
 *    simulation catches up without a stall snowballing.
 * 3. `ProcessOnFrame(alpha)` -- interpolation between the last two ticks.
 * 4. The application's `Render()` reads the cameras, lights and draw data the
 *    scene exposes.
 *
 * A scene therefore never calls Vulkan or GLFW itself. @ref Mercury::MapScene
 * is the production implementation: it builds the world from a `.mmap`, runs
 * its @ref Mercury::Behaviour objects and owns physics, assets and UI. Derive
 * from GameScene when making a custom world without a map file, or when
 * testing engine pieces in isolation.
 *
 * @par Example
 * @code{.cpp}
 * class MyScene : public Mercury::GameScene {
 *  public:
 *   void OnStart() override {}
 *   void OnFrame(double dt) override {}
 *   void OnTick(double dt) override {}
 *   void OnDestroy() override {}
 * };
 * @endcode
 *
 * @see Mercury::Application, Mercury::MapScene, Mercury::RenderHost
 */
class GameScene {
 public:
  virtual ~GameScene() = default;
  GameScene();

  virtual void OnStart() = 0;
  // Fixed ticks per second the application runs OnTick (and physics) at.
  virtual int GetTicksPerSecond() const { return 60; }
  virtual void OnFrame(double delta_t) = 0;  // delta time in ms
  virtual void OnTick(double delta_t) = 0;   // delta time in ms
  virtual void OnDestroy() = 0;

  /**
   * @brief Called when the user tries to close the window
   * @return false to keep the window open (e.g. to ask about unsaved work);
   * call QuitScene() later to close it
   */
  virtual bool OnCloseRequested() { return true; }

  bool GetCameraProj(glm::mat4x4&);
  bool GetCameraPosition(glm::vec3&);
  // Inverse of the camera's projection * rotation-only view: maps an NDC
  // point to a world-space view direction, for drawing the skybox.
  bool GetSkyboxMatrix(glm::mat4x4&);
  // Matrices for rendering from any camera entity at the given size: its
  // projection * view, the skybox matrix (as above), and its position.
  bool GetCameraMatrices(kEntityId camera, float width, float height,
                         glm::mat4x4& view_proj, glm::mat4x4& skybox,
                         glm::vec3& position);

  SceneLighting& GetLighting() { return lighting_; }
  // The entity the game is rendered from (it has a Camera and a Transform).
  kEntityId GetPlayerCamera() const { return player_camera_; }
  glm::vec4 GetClearColor() const { return clear_color_; }
  void SetClearColor(glm::vec4 color) { clear_color_ = color; }
  // Absolute path of the skybox panorama, or "" to use the clear color.
  const std::string& GetSkyboxPath() const { return skybox_path_; }
  void SetSkyboxPath(std::string path) { skybox_path_ = std::move(path); }

  // The game's UI Toolkit triangles for this frame (drawn over the scene), or
  // null when there is none.
  virtual const UI::UIDrawData* GetUIDrawData() const { return nullptr; }

  // Post-processing for the frame.
  virtual RenderSettings GetRenderSettings() const { return RenderSettings{}; }
  // Every camera to draw this frame at the given output size, in order:
  // RenderTexture cameras, then the main camera, then overlays. Empty means
  // only the current camera (GetCameraProj).
  virtual std::vector<RenderCamera> GetRenderCameras(float width,
                                                     float height) {
    return {};
  }

  float GetWidth() const;
  float GetHeight() const;
  void SetWidth(float);
  void SetHeight(float);

  entt::registry& GetRegistry() { return object_manager_->GetRegistry(); }
  const entt::registry& GetRegistry() const {
    return object_manager_->GetRegistry();
  }

  // Typed publish/subscribe bus shared by this scene's behaviours and
  // systems (see scripting/event_bus.h).
  EventBus& GetEventBus() { return event_bus_; }
  const EventBus& GetEventBus() const { return event_bus_; }
  // Callbacks around the renderer's main frame, reachable from game code
  // without the scene depending on the renderer (application/render_hooks.h).
  RenderHooks& GetRenderHooks();

  void SetInputManager(InputManager*);
  void SetRenderHost(RenderHost* host) { render_host_ = host; }

  void QuitScene();
  bool ShouldQuit() const;

  // Steps the physics world. MapScene overrides it to run kPostPhysics systems
  // after the step.
  virtual void SimulatePhysics(int steps);

  virtual void ProcessOnFrame(float alpha);
  void OnTickBegin();

 protected:
  std::shared_ptr<PObjectManager> object_manager_ = nullptr;
  std::shared_ptr<PhysicsEngine> physics_engine_ = nullptr;
  kEntityId player_camera_ = entt::null;
  InputManager* input_manager_ = nullptr;
  RenderHost* render_host_ = nullptr;
  SceneLighting lighting_;
  glm::vec4 clear_color_ = glm::vec4(0.1f, 0.1f, 0.1f, 1.0f);
  std::string skybox_path_;
  EventBus event_bus_;

 private:
  float width_ = 0.0;
  float height_ = 0.0;
  bool should_close = false;
};

}  // namespace Mercury

#endif  // MERCURYENGINE_SCENE_H
