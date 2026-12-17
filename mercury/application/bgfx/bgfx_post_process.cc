// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/bgfx_post_process.h"

#include <algorithm>
#include <cmath>

#include "debugger/debugger.h"
#include "lighting/color_lut.h"

namespace Mercury::gfx {

namespace {

void SafeDestroy(bgfx::TextureHandle& h) {
  if (bgfx::isValid(h)) {
    bgfx::destroy(h);
    h = BGFX_INVALID_HANDLE;
  }
}

void SafeDestroy(bgfx::FrameBufferHandle& h) {
  if (bgfx::isValid(h)) {
    bgfx::destroy(h);
    h = BGFX_INVALID_HANDLE;
  }
}

float Halton(uint64_t index, uint32_t base) {
  float f = 1.0f;
  float r = 0.0f;
  uint64_t i = index;
  while (i > 0) {
    f /= static_cast<float>(base);
    r += f * static_cast<float>(i % base);
    i /= base;
  }
  return r;
}

}  // namespace

bool BgfxPostProcess::Init(BgfxShaderLibrary& shaders,
                           BgfxResourceCache& resources) {
  shaders_ = &shaders;
  resources_ = &resources;
  return true;
}

void BgfxPostProcess::Shutdown() {
  DestroyTargets();
  for (size_t i = 0; i < 2; ++i) {
    SafeDestroy(exposure_fb_[i]);
    SafeDestroy(exposure_[i]);
  }
  exposure_valid_ = false;
  SafeDestroy(lut_);
  lut_path_.clear();
  shaders_ = nullptr;
  resources_ = nullptr;
}

glm::uvec2 BgfxPostProcess::ComputeRenderSize(uint32_t out_w, uint32_t out_h,
                                              const RenderSettings& settings,
                                              bool editor_fast_mode,
                                              glm::vec2* out_scale) {
  out_w = std::max(1u, out_w);
  out_h = std::max(1u, out_h);
  float scale = 1.0f;
  if (!editor_fast_mode && settings.post_processing && settings.fsr) {
    scale = std::clamp(settings.render_scale, 0.5f, 1.0f);
  }
  const uint32_t rw =
      std::max(1u, static_cast<uint32_t>(std::lround(out_w * scale)));
  const uint32_t rh =
      std::max(1u, static_cast<uint32_t>(std::lround(out_h * scale)));
  if (out_scale) {
    *out_scale = glm::vec2(static_cast<float>(rw) / static_cast<float>(out_w),
                           static_cast<float>(rh) / static_cast<float>(out_h));
  }
  return {rw, rh};
}

glm::vec2 BgfxPostProcess::ComputeTaaJitterNdc(uint64_t frame_index,
                                               uint32_t render_w,
                                               uint32_t render_h) {
  const uint64_t idx = (frame_index % 16u) + 1u;
  const float jx = (Halton(idx, 2) - 0.5f) * (2.0f / std::max(1u, render_w));
  const float jy = (Halton(idx, 3) - 0.5f) * (2.0f / std::max(1u, render_h));
  return {jx, jy};
}

void BgfxPostProcess::EnsureTargets(uint32_t src_w, uint32_t src_h,
                                    uint32_t out_w, uint32_t out_h,
                                    bool need_taa, bool need_fsr,
                                    bool need_bloom, bool need_fxaa,
                                    bool need_lens) {
  if (src_w_ == src_w && src_h_ == src_h && out_w_ == out_w &&
      out_h_ == out_h && has_taa_ == need_taa && has_fsr_ == need_fsr &&
      has_bloom_ == need_bloom && has_fxaa_ == need_fxaa &&
      has_lens_ == need_lens &&
      ((!need_taa && !need_fsr && !need_bloom && !need_fxaa && !need_lens) ||
       bgfx::isValid(lens_fb_[0]) || bgfx::isValid(sdr_temp_fb_) ||
       bgfx::isValid(taa_fb_) || bgfx::isValid(fsr_rcas_fb_) ||
       bgfx::isValid(bloom_[0].down_fb))) {
    return;
  }
  DestroyTargets();
  if (bgfx::getRendererType() == bgfx::RendererType::Noop) return;

  src_w_ = src_w;
  src_h_ = src_h;
  out_w_ = out_w;
  out_h_ = out_h;
  has_taa_ = need_taa;
  has_fsr_ = need_fsr;
  has_bloom_ = need_bloom;
  has_fxaa_ = need_fxaa;
  has_lens_ = need_lens;
  taa_frames_ = 0;

  const uint64_t rt_clamp =
      BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;

  if (need_taa) {
    taa_out_ = bgfx::createTexture2D(static_cast<uint16_t>(src_w),
                                     static_cast<uint16_t>(src_h), false, 1,
                                     bgfx::TextureFormat::RGBA16F, rt_clamp);
    taa_history_ = bgfx::createTexture2D(
        static_cast<uint16_t>(src_w), static_cast<uint16_t>(src_h), false, 1,
        bgfx::TextureFormat::RGBA16F,
        BGFX_TEXTURE_BLIT_DST | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    taa_fb_ = bgfx::createFrameBuffer(1, &taa_out_, false);
  }

  if (need_fsr) {
    fsr_easu_ = bgfx::createTexture2D(static_cast<uint16_t>(out_w),
                                      static_cast<uint16_t>(out_h), false, 1,
                                      bgfx::TextureFormat::RGBA16F, rt_clamp);
    fsr_easu_fb_ = bgfx::createFrameBuffer(1, &fsr_easu_, false);
    fsr_rcas_ = bgfx::createTexture2D(static_cast<uint16_t>(out_w),
                                      static_cast<uint16_t>(out_h), false, 1,
                                      bgfx::TextureFormat::RGBA16F, rt_clamp);
    fsr_rcas_fb_ = bgfx::createFrameBuffer(1, &fsr_rcas_, false);
  }

  if (need_bloom) {
    // Half the memory traffic of RGBA16F, and a glow needs no more precision.
    const bgfx::TextureFormat::Enum bloom_format =
        bgfx::isTextureValid(0, false, 1, bgfx::TextureFormat::RG11B10F,
                             rt_clamp)
            ? bgfx::TextureFormat::RG11B10F
            : bgfx::TextureFormat::RGBA16F;
    uint32_t bw = out_w;
    uint32_t bh = out_h;
    for (uint32_t i = 0; i < kBloomLevels; ++i) {
      bw = std::max(1u, bw / 2);
      bh = std::max(1u, bh / 2);
      bloom_[i].down = bgfx::createTexture2D(static_cast<uint16_t>(bw),
                                             static_cast<uint16_t>(bh), false,
                                             1, bloom_format, rt_clamp);
      bloom_[i].down_fb = bgfx::createFrameBuffer(1, &bloom_[i].down, false);
    }
    bw = out_w;
    bh = out_h;
    for (uint32_t i = 0; i < kBloomLevels - 1; ++i) {
      bw = std::max(1u, bw / 2);
      bh = std::max(1u, bh / 2);
      bloom_[i].up = bgfx::createTexture2D(static_cast<uint16_t>(bw),
                                           static_cast<uint16_t>(bh), false, 1,
                                           bloom_format, rt_clamp);
      bloom_[i].up_fb = bgfx::createFrameBuffer(1, &bloom_[i].up, false);
    }
  }

  if (need_lens) {
    for (size_t i = 0; i < 2; ++i) {
      lens_[i] = bgfx::createTexture2D(static_cast<uint16_t>(src_w),
                                       static_cast<uint16_t>(src_h), false, 1,
                                       bgfx::TextureFormat::RGBA16F, rt_clamp);
      lens_fb_[i] = bgfx::createFrameBuffer(1, &lens_[i], false);
    }
  }

  if (need_fxaa) {
    sdr_temp_ = bgfx::createTexture2D(static_cast<uint16_t>(out_w),
                                      static_cast<uint16_t>(out_h), false, 1,
                                      bgfx::TextureFormat::RGBA8, rt_clamp);
    sdr_temp_fb_ = bgfx::createFrameBuffer(1, &sdr_temp_, false);
  }
}

void BgfxPostProcess::DestroyTargets() {
  SafeDestroy(taa_fb_);
  SafeDestroy(taa_out_);
  SafeDestroy(taa_history_);
  SafeDestroy(fsr_easu_fb_);
  SafeDestroy(fsr_easu_);
  SafeDestroy(fsr_rcas_fb_);
  SafeDestroy(fsr_rcas_);
  for (BloomLevel& level : bloom_) {
    SafeDestroy(level.down_fb);
    SafeDestroy(level.down);
    SafeDestroy(level.up_fb);
    SafeDestroy(level.up);
  }
  for (size_t i = 0; i < 2; ++i) {
    SafeDestroy(lens_fb_[i]);
    SafeDestroy(lens_[i]);
  }
  has_lens_ = false;
  SafeDestroy(sdr_temp_fb_);
  SafeDestroy(sdr_temp_);
  src_w_ = src_h_ = out_w_ = out_h_ = 0;
  has_taa_ = has_fsr_ = has_bloom_ = has_fxaa_ = false;
  taa_frames_ = 0;
}

void BgfxPostProcess::SyncLut(const RenderSettings& settings) {
  const std::string& path =
      settings.post_processing ? settings.color_lut_path : std::string();
  if (path == lut_path_) return;
  lut_path_ = path;
  resources_->DeferDestroy(lut_);
  lut_ = BGFX_INVALID_HANDLE;
  if (path.empty()) return;
  ColorLut3D table;
  std::string error;
  if (!LoadCubeLut(path, &table, &error) || !table.Valid()) {
    PDebug::warn("Color look-up table not used: {}", error);
    return;
  }
  const bgfx::Memory* mem =
      bgfx::alloc(static_cast<uint32_t>(table.data.size() * 4));
  for (size_t i = 0; i < table.data.size(); ++i) {
    for (int c = 0; c < 3; ++c) {
      mem->data[i * 4 + c] = static_cast<uint8_t>(
          std::lround(std::clamp(table.data[i][c], 0.0f, 1.0f) * 255.0f));
    }
    mem->data[i * 4 + 3] = 255;
  }
  const uint16_t n = table.dimension;
  lut_ = bgfx::createTexture3D(
      n, n, n, false, bgfx::TextureFormat::RGBA8,
      BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP, mem);
  lut_size_ = static_cast<float>(n);
}

bgfx::TextureHandle BgfxPostProcess::MeterExposure(
    bgfx::ViewId view, bgfx::TextureHandle hdr_color,
    const RenderSettings& settings) {
  bgfx::ProgramHandle prog =
      shaders_->GetProgram("vs_fullscreen", "fs_exposure");
  if (!bgfx::isValid(prog)) return resources_->WhiteTexture();
  if (!bgfx::isValid(exposure_fb_[0])) {
    for (size_t i = 0; i < 2; ++i) {
      exposure_[i] = bgfx::createTexture2D(
          1, 1, false, 1, bgfx::TextureFormat::RGBA16F,
          BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
      exposure_fb_[i] = bgfx::createFrameBuffer(1, &exposure_[i], false);
    }
    exposure_valid_ = false;
  }
  const ShaderUniforms& u = shaders_->Uniforms();
  const bool snap = exposure_snap_ || !exposure_valid_;
  const float p0[4] = {
      std::clamp(settings.auto_exposure_strength, 0.0f, 1.0f),
      settings.auto_exposure_min_ev,
      std::max(settings.auto_exposure_max_ev, settings.auto_exposure_min_ev),
      snap ? 1.0f : 0.0f};
  const float dt = std::clamp(exposure_seconds_, 0.0f, 0.25f);
  const float p1[4] = {std::max(settings.auto_exposure_speed_up, 0.0f) * dt,
                       std::max(settings.auto_exposure_speed_down, 0.0f) * dt,
                       0.0f, 0.0f};
  const size_t next = 1 - exposure_latest_;
  bgfx::setViewName(view, "Auto Exposure");
  bgfx::setViewFrameBuffer(view, exposure_fb_[next]);
  bgfx::setViewRect(view, 0, 0, 1, 1);
  bgfx::setUniform(u.exposure_params0, p0);
  bgfx::setUniform(u.exposure_params1, p1);
  bgfx::setTexture(0, u.s_color, hdr_color);
  bgfx::setTexture(
      1, u.s_history,
      snap ? resources_->WhiteTexture() : exposure_[exposure_latest_]);
  bgfx::setVertexBuffer(0, resources_->FullscreenVb());
  bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
  bgfx::submit(view, prog);
  exposure_latest_ = next;
  exposure_valid_ = true;
  return exposure_[next];
}

void BgfxPostProcess::Execute(
    bgfx::ViewId base_view, bgfx::TextureHandle hdr_color,
    bgfx::TextureHandle velocity, bgfx::FrameBufferHandle hdr_fb,
    bgfx::TextureHandle depth, uint32_t src_w, uint32_t src_h,
    bgfx::FrameBufferHandle out_fb, uint32_t out_w, uint32_t out_h,
    const RenderCamera& camera, RenderSettings& settings,
    const glm::mat4& api_proj, const glm::mat4& prev_view_proj,
    const glm::vec2& jitter_ndc, bool editor_fast_mode, bool is_main_view,
    const std::function<void(RenderPassEvent, RenderContext&)>& invoke_hooks,
    uint32_t& draw_calls) {
  if (!shaders_ || !resources_ || !bgfx::isValid(hdr_color) || out_w == 0 ||
      out_h == 0) {
    return;
  }

  if (is_main_view && invoke_hooks) {
    RenderContext ctx{settings,  camera,     settings.pipeline,
                      out_w,     out_h,      hdr_color.idx,
                      depth.idx, hdr_fb.idx, nullptr};
    invoke_hooks(RenderPassEvent::kBeforePostProcess, ctx);
  }

  const bool fast = editor_fast_mode;
  const bool want_taa =
      !fast && is_main_view &&
      settings.anti_aliasing == RenderSettings::AntiAliasing::kTaa &&
      bgfx::isValid(velocity);
  const bool want_fxaa =
      !fast && (settings.anti_aliasing == RenderSettings::AntiAliasing::kFxaa ||
                (!is_main_view &&
                 settings.anti_aliasing == RenderSettings::AntiAliasing::kTaa));
  const bool want_fsr =
      !fast && settings.post_processing && settings.fsr &&
      (src_w < out_w || src_h < out_h || settings.render_scale < 0.999f);
  const bool want_bloom =
      !fast && settings.post_processing && settings.bloom_intensity > 0.001f;

  // Forward+ is for speed, so it goes without these.
  const bool desktop = !fast && is_main_view && settings.post_processing &&
                       settings.pipeline == RenderPipelineType::kDeferred &&
                       !shaders_->IsWebGlBackend();
  const bool want_dof = desktop && settings.depth_of_field;
  const bool want_motion_blur =
      desktop && settings.motion_blur > 0.001f && bgfx::isValid(velocity);

  EnsureTargets(src_w, src_h, out_w, out_h, want_taa, want_fsr, want_bloom,
                want_fxaa, want_dof || want_motion_blur);
  ++frame_;
  SyncLut(settings);

  const bgfx::Caps* caps = bgfx::getCaps();
  const ShaderUniforms& u = shaders_->Uniforms();
  const float clip_params[4] = {caps->homogeneousDepth ? 1.0f : 0.0f,
                                caps->homogeneousDepth ? 0.0f : 1.0f,
                                caps->originBottomLeft ? 1.0f : 0.0f, 1.0f};
  bgfx::TextureHandle current_hdr = hdr_color;

  // 1. Temporal Anti-Aliasing (at scene render resolution)
  if (want_taa && bgfx::isValid(taa_fb_)) {
    bgfx::ProgramHandle p_taa = shaders_->GetProgram("vs_fullscreen", "fs_taa");
    if (bgfx::isValid(p_taa)) {
      const bgfx::ViewId v = static_cast<bgfx::ViewId>(base_view + 0);
      bgfx::setViewName(v, "TAA");
      bgfx::setViewFrameBuffer(v, taa_fb_);
      bgfx::setViewRect(v, 0, 0, static_cast<uint16_t>(src_w),
                        static_cast<uint16_t>(src_h));
      const float scr[4] = {
          static_cast<float>(src_w), static_cast<float>(src_h),
          1.0f / static_cast<float>(src_w), 1.0f / static_cast<float>(src_h)};
      // u_taaParams: xy = jitter, z = how much history to keep: a plain
      // average at first, so that a new view settles quickly.
      const float n = static_cast<float>(taa_frames_);
      const float taa[4] = {-jitter_ndc.x, -jitter_ndc.y,
                            std::min(0.93f, n / (n + 1.0f)), 0.0f};
      const float cam_pos[4] = {camera.position.x, camera.position.y,
                                camera.position.z, camera.near_clip};
      bgfx::setViewTransform(v, &camera.view[0][0], &api_proj[0][0]);
      bgfx::setUniform(u.prev_view_proj, &prev_view_proj[0][0]);
      bgfx::setUniform(u.camera_pos, cam_pos);
      bgfx::setTexture(3, u.s_depth, depth);
      bgfx::setUniform(u.clip_params, clip_params);
      bgfx::setUniform(u.screen_params, scr);
      bgfx::setUniform(u.taa_params, taa);
      bgfx::setTexture(0, u.s_color, current_hdr);
      bgfx::setTexture(1, u.s_history,
                       taa_frames_ > 0 ? taa_history_ : current_hdr);
      bgfx::setTexture(2, u.s_velocity, velocity);
      bgfx::setVertexBuffer(0, resources_->FullscreenVb());
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(v, p_taa);
      ++draw_calls;

      const bgfx::ViewId vb = static_cast<bgfx::ViewId>(base_view + 1);
      bgfx::setViewName(vb, "TAA History Copy");
      bgfx::blit(vb, bgfx::TextureRegion{taa_history_},
                 bgfx::TextureRegion{taa_out_});
      taa_frames_ = std::min(taa_frames_ + 1, 64u);
      current_hdr = taa_out_;
    }
  }

  // Lens: depth of field, then motion blur (at scene render resolution)
  const float src_scr[4] = {
      static_cast<float>(src_w), static_cast<float>(src_h),
      1.0f / static_cast<float>(src_w), 1.0f / static_cast<float>(src_h)};
  const float seed = static_cast<float>(frame_ % 64);
  size_t lens_next = 0;
  const auto lens_pass = [&](uint16_t view, const char* name,
                             bgfx::ProgramHandle prog, const float* params) {
    const bgfx::ViewId v = static_cast<bgfx::ViewId>(base_view + view);
    bgfx::setViewName(v, name);
    bgfx::setViewFrameBuffer(v, lens_fb_[lens_next]);
    bgfx::setViewRect(v, 0, 0, static_cast<uint16_t>(src_w),
                      static_cast<uint16_t>(src_h));
    bgfx::setViewTransform(v, &camera.view[0][0], &api_proj[0][0]);
    bgfx::setUniform(u.clip_params, clip_params);
    bgfx::setUniform(u.screen_params, src_scr);
    bgfx::setUniform(u.lens_params0, params);
    bgfx::setTexture(0, u.s_color, current_hdr);
    bgfx::setVertexBuffer(0, resources_->FullscreenVb());
    bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    bgfx::submit(v, prog);
    current_hdr = lens_[lens_next];
    lens_next = 1 - lens_next;
    ++draw_calls;
  };
  if (want_dof && bgfx::isValid(lens_fb_[0])) {
    bgfx::ProgramHandle prog =
        shaders_->GetProgram("vs_fullscreen", "fs_depth_of_field");
    if (bgfx::isValid(prog)) {
      // A full-frame camera with this field of view: the blur circle on its
      // 24 mm tall sensor, as a share of the picture's height.
      constexpr float kSensor = 0.024f;
      const float focal = 0.5f * kSensor * std::abs(camera.projection[1][1]);
      const float focus =
          std::max(settings.focus_distance, focal * 2.0f + 0.05f);
      const float circle =
          focal * focal / (std::max(settings.aperture, 0.5f) * (focus - focal));
      const float height = static_cast<float>(src_h);
      const float params[4] = {0.5f * circle / kSensor * height, focus,
                               height * 0.012f, seed};
      bgfx::setTexture(1, u.s_depth, depth);
      lens_pass(2, "Depth of Field", prog, params);
    }
  }
  if (want_motion_blur && bgfx::isValid(lens_fb_[0])) {
    bgfx::ProgramHandle prog =
        shaders_->GetProgram("vs_fullscreen", "fs_motion_blur");
    if (bgfx::isValid(prog)) {
      const float params[4] = {std::clamp(settings.motion_blur, 0.0f, 1.0f),
                               0.06f, 0.0f, seed};
      const float taa[4] = {-jitter_ndc.x, -jitter_ndc.y, 0.0f, 0.0f};
      const float cam_pos[4] = {camera.position.x, camera.position.y,
                                camera.position.z, camera.near_clip};
      bgfx::setUniform(u.taa_params, taa);
      bgfx::setUniform(u.camera_pos, cam_pos);
      bgfx::setUniform(u.prev_view_proj, &prev_view_proj[0][0]);
      bgfx::setTexture(1, u.s_velocity, velocity);
      bgfx::setTexture(2, u.s_depth, depth);
      lens_pass(3, "Motion Blur", prog, params);
    }
  }

  // 2. AMD FSR 1 Upscaling (EASU + RCAS)
  if (want_fsr && bgfx::isValid(fsr_easu_fb_) && bgfx::isValid(fsr_rcas_fb_)) {
    bgfx::ProgramHandle p_easu =
        shaders_->GetProgram("vs_fullscreen", "fs_fsr_easu");
    bgfx::ProgramHandle p_rcas =
        shaders_->GetProgram("vs_fullscreen", "fs_fsr_rcas");
    if (bgfx::isValid(p_easu) && bgfx::isValid(p_rcas)) {
      const float out_scr[4] = {
          static_cast<float>(out_w), static_cast<float>(out_h),
          1.0f / static_cast<float>(out_w), 1.0f / static_cast<float>(out_h)};
      const bgfx::ViewId ve = static_cast<bgfx::ViewId>(base_view + 4);
      bgfx::setViewName(ve, "FSR1 EASU");
      bgfx::setViewFrameBuffer(ve, fsr_easu_fb_);
      bgfx::setViewRect(ve, 0, 0, static_cast<uint16_t>(out_w),
                        static_cast<uint16_t>(out_h));
      const float ao_easu[4] = {static_cast<float>(src_w),
                                static_cast<float>(src_h), 0.0f, 0.0f};
      bgfx::setUniform(u.clip_params, clip_params);
      bgfx::setUniform(u.screen_params, out_scr);
      bgfx::setUniform(u.ao_params, ao_easu);
      bgfx::setTexture(0, u.s_color, current_hdr);
      bgfx::setVertexBuffer(0, resources_->FullscreenVb());
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(ve, p_easu);
      ++draw_calls;

      const bgfx::ViewId vr = static_cast<bgfx::ViewId>(base_view + 5);
      bgfx::setViewName(vr, "FSR1 RCAS");
      bgfx::setViewFrameBuffer(vr, fsr_rcas_fb_);
      bgfx::setViewRect(vr, 0, 0, static_cast<uint16_t>(out_w),
                        static_cast<uint16_t>(out_h));
      const float ao_rcas[4] = {
          0.0f, 0.0f, std::clamp(settings.fsr_sharpness, 0.0f, 1.0f), 0.0f};
      bgfx::setUniform(u.clip_params, clip_params);
      bgfx::setUniform(u.screen_params, out_scr);
      bgfx::setUniform(u.ao_params, ao_rcas);
      bgfx::setTexture(0, u.s_color, fsr_easu_);
      bgfx::setVertexBuffer(0, resources_->FullscreenVb());
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(vr, p_rcas);
      ++draw_calls;
      current_hdr = fsr_rcas_;
    }
  }

  // 3. Auto exposure
  bgfx::TextureHandle exposure = resources_->WhiteTexture();
  if (settings.post_processing && settings.auto_exposure) {
    exposure = MeterExposure(static_cast<bgfx::ViewId>(base_view + 6),
                             current_hdr, settings);
    ++draw_calls;
  }

  // 4. Dual-Filter Kawase Bloom
  bgfx::TextureHandle bloom_tex = resources_->BlackTexture();
  if (want_bloom && bgfx::isValid(bloom_[0].down_fb)) {
    bgfx::ProgramHandle p_down =
        shaders_->GetProgram("vs_fullscreen", "fs_bloom_downsample");
    bgfx::ProgramHandle p_up =
        shaders_->GetProgram("vs_fullscreen", "fs_bloom_upsample");
    if (bgfx::isValid(p_down) && bgfx::isValid(p_up)) {
      uint32_t sw = out_w;
      uint32_t sh = out_h;
      bgfx::TextureHandle src_tex = current_hdr;
      for (uint32_t i = 0; i < kBloomLevels; ++i) {
        const uint32_t dw = std::max(1u, sw / 2);
        const uint32_t dh = std::max(1u, sh / 2);
        const bgfx::ViewId v = static_cast<bgfx::ViewId>(base_view + 7 + i);
        bgfx::setViewName(v, "Bloom Downsample");
        bgfx::setViewFrameBuffer(v, bloom_[i].down_fb);
        bgfx::setViewRect(v, 0, 0, static_cast<uint16_t>(dw),
                          static_cast<uint16_t>(dh));
        const float src_scr[4] = {
            static_cast<float>(sw), static_cast<float>(sh),
            1.0f / static_cast<float>(sw), 1.0f / static_cast<float>(sh)};
        const float p1[4] = {static_cast<float>(settings.tonemap),
                             settings.bloom_intensity,
                             std::max(settings.bloom_threshold, 0.0f),
                             std::max(settings.bloom_highlight, 10.0f)};
        const float first[4] = {i == 0 ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
        bgfx::setUniform(u.ao_params, first);
        bgfx::setUniform(u.clip_params, clip_params);
        bgfx::setUniform(u.screen_params, src_scr);
        bgfx::setUniform(u.post_params1, p1);
        bgfx::setTexture(0, u.s_color, src_tex);
        bgfx::setTexture(1, u.s_exposure, exposure);
        bgfx::setVertexBuffer(0, resources_->FullscreenVb());
        bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
        bgfx::submit(v, p_down);
        ++draw_calls;
        src_tex = bloom_[i].down;
        sw = dw;
        sh = dh;
      }

      // Compute level widths/heights cleanly for the upsample chain
      std::array<uint32_t, kBloomLevels> lw{};
      std::array<uint32_t, kBloomLevels> lh{};
      uint32_t tmpw = out_w;
      uint32_t tmph = out_h;
      for (uint32_t i = 0; i < kBloomLevels; ++i) {
        tmpw = std::max(1u, tmpw / 2);
        tmph = std::max(1u, tmph / 2);
        lw[i] = tmpw;
        lh[i] = tmph;
      }

      bgfx::TextureHandle up_src = bloom_[kBloomLevels - 1].down;
      const float scatter = std::clamp(settings.bloom_scatter, 0.0f, 1.0f);
      for (int idx = static_cast<int>(kBloomLevels) - 2; idx >= 0; --idx) {
        const uint32_t u_idx = static_cast<uint32_t>(idx);
        const uint32_t uw = lw[u_idx];
        const uint32_t uh = lh[u_idx];
        const uint32_t pw = lw[u_idx + 1];
        const uint32_t ph = lh[u_idx + 1];
        const bgfx::ViewId v = static_cast<bgfx::ViewId>(
            base_view + 7 + kBloomLevels + (kBloomLevels - 2 - u_idx));
        bgfx::setViewName(v, "Bloom Upsample");
        bgfx::setViewFrameBuffer(v, bloom_[u_idx].up_fb);
        bgfx::setViewRect(v, 0, 0, static_cast<uint16_t>(uw),
                          static_cast<uint16_t>(uh));
        const float p_scr[4] = {static_cast<float>(pw), static_cast<float>(ph),
                                1.0f / static_cast<float>(pw),
                                1.0f / static_cast<float>(ph)};
        const float ao_scatter[4] = {scatter, 0.0f, 0.0f, 0.0f};
        bgfx::setUniform(u.clip_params, clip_params);
        bgfx::setUniform(u.screen_params, p_scr);
        bgfx::setUniform(u.ao_params, ao_scatter);
        bgfx::setTexture(0, u.s_color, up_src);
        bgfx::setTexture(1, u.s_bloom_prev, bloom_[u_idx].down);
        bgfx::setVertexBuffer(0, resources_->FullscreenVb());
        bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
        bgfx::submit(v, p_up);
        ++draw_calls;
        up_src = bloom_[u_idx].up;
      }
      bloom_tex = bloom_[0].up;
    }
  }

  // 5. Uber Color Grading, Tonemapping, Vignette & sRGB Encode
  const bool run_fxaa = want_fxaa && bgfx::isValid(sdr_temp_fb_);
  const bgfx::FrameBufferHandle uber_fb = run_fxaa ? sdr_temp_fb_ : out_fb;
  bgfx::ProgramHandle p_uber =
      shaders_->GetProgram("vs_fullscreen", "fs_uber_post");
  if (bgfx::isValid(p_uber)) {
    const bgfx::ViewId v =
        static_cast<bgfx::ViewId>(base_view + kViewCount - 2);
    bgfx::setViewName(v, "Uber Post-Process");
    bgfx::setViewFrameBuffer(v, uber_fb);
    bgfx::setViewRect(v, 0, 0, static_cast<uint16_t>(out_w),
                      static_cast<uint16_t>(out_h));
    const float scr[4] = {static_cast<float>(out_w), static_cast<float>(out_h),
                          1.0f / static_cast<float>(out_w),
                          1.0f / static_cast<float>(out_h)};
    const bool pp = settings.post_processing;
    constexpr int kTonemapWithoutPost = 5;  // see ApplyTonemap in common.sh
    const float p0[4] = {
        pp ? settings.exposure : 1.0f,
        pp ? std::clamp(settings.color_contrast, 0.5f, 2.0f) : 1.0f,
        pp ? std::clamp(settings.color_saturation, 0.0f, 2.0f) : 1.0f,
        pp ? std::clamp(settings.color_temperature, -1.0f, 1.0f) : 0.0f};
    const float p1[4] = {
        static_cast<float>(pp ? settings.tonemap : kTonemapWithoutPost),
        want_bloom ? settings.bloom_intensity : 0.0f, settings.bloom_threshold,
        settings.bloom_highlight};
    const float p2[4] = {
        pp ? settings.vignette_intensity : 0.0f, settings.vignette_smoothness,
        settings.vignette_center.x, settings.vignette_center.y};
    bgfx::setUniform(u.clip_params, clip_params);
    bgfx::setUniform(u.screen_params, scr);
    bgfx::setUniform(u.post_params0, p0);
    bgfx::setUniform(u.post_params1, p1);
    bgfx::setUniform(u.post_params2, p2);
    bgfx::setTexture(0, u.s_color, current_hdr);
    bgfx::setTexture(1, u.s_bloom, bloom_tex);
    bgfx::setTexture(2, u.s_exposure, exposure);
    const float lens[4] = {
        pp ? std::clamp(settings.chromatic_aberration, 0.0f, 1.0f) : 0.0f,
        pp ? std::clamp(settings.film_grain, 0.0f, 1.0f) : 0.0f,
        pp && want_bloom ? std::max(settings.lens_flare, 0.0f) : 0.0f, seed};
    const float lut[4] = {
        pp && bgfx::isValid(lut_)
            ? std::clamp(settings.color_lut_strength, 0.0f, 1.0f)
            : 0.0f,
        lut_size_, 0.0f, 0.0f};
    const glm::vec4 neutral(1.0f, 1.0f, 1.0f, 0.0f);
    bgfx::setUniform(u.lens_params1, lens);
    bgfx::setUniform(u.lut_params, lut);
    bgfx::setUniform(u.grade_shadows,
                     pp ? &settings.color_shadows.x : &neutral.x);
    bgfx::setUniform(u.grade_midtones,
                     pp ? &settings.color_midtones.x : &neutral.x);
    bgfx::setUniform(u.grade_highlights,
                     pp ? &settings.color_highlights.x : &neutral.x);
    bgfx::setTexture(3, u.s_lut,
                     bgfx::isValid(lut_) ? lut_ : resources_->Dummy3dTexture());
    bgfx::setVertexBuffer(0, resources_->FullscreenVb());
    bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    bgfx::submit(v, p_uber);
    ++draw_calls;
  }

  // 6. Optional FXAA 3.11 in SDR space
  if (run_fxaa) {
    bgfx::ProgramHandle p_fxaa =
        shaders_->GetProgram("vs_fullscreen", "fs_fxaa");
    if (bgfx::isValid(p_fxaa)) {
      const bgfx::ViewId v =
          static_cast<bgfx::ViewId>(base_view + kViewCount - 1);
      bgfx::setViewName(v, "FXAA");
      bgfx::setViewFrameBuffer(v, out_fb);
      bgfx::setViewRect(v, 0, 0, static_cast<uint16_t>(out_w),
                        static_cast<uint16_t>(out_h));
      const float scr[4] = {
          static_cast<float>(out_w), static_cast<float>(out_h),
          1.0f / static_cast<float>(out_w), 1.0f / static_cast<float>(out_h)};
      bgfx::setUniform(u.clip_params, clip_params);
      bgfx::setUniform(u.screen_params, scr);
      bgfx::setTexture(0, u.s_color, sdr_temp_);
      bgfx::setVertexBuffer(0, resources_->FullscreenVb());
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(v, p_fxaa);
      ++draw_calls;
    }
  }

  if (is_main_view && invoke_hooks) {
    RenderContext ctx{settings,  camera,     settings.pipeline,
                      out_w,     out_h,      sdr_temp_.idx,
                      depth.idx, out_fb.idx, nullptr};
    invoke_hooks(RenderPassEvent::kAfterPostProcess, ctx);
  }
}

}  // namespace Mercury::gfx
