// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/deferred_pipeline.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "application/bgfx/bgfx_views.h"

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

void ExtractFrustumPlanes(const glm::mat4& vp, bool homogeneous_depth,
                          float out_planes[6][4]) {
  const auto row = [&](int r) {
    return glm::vec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]);
  };
  const glm::vec4 r0 = row(0);
  const glm::vec4 r1 = row(1);
  const glm::vec4 r2 = row(2);
  const glm::vec4 r3 = row(3);

  glm::vec4 planes[6] = {
      r3 + r0,                             // Left
      r3 - r0,                             // Right
      r3 + r1,                             // Bottom
      r3 - r1,                             // Top
      homogeneous_depth ? (r3 + r2) : r2,  // Near
      r3 - r2,                             // Far
  };
  for (int i = 0; i < 6; ++i) {
    const float len = glm::length(glm::vec3(planes[i]));
    if (len > 1e-6f) planes[i] /= len;
    out_planes[i][0] = planes[i].x;
    out_planes[i][1] = planes[i].y;
    out_planes[i][2] = planes[i].z;
    out_planes[i][3] = planes[i].w;
  }
}

}  // namespace

bool DeferredPipeline::Init(BgfxShaderLibrary& /*shaders*/,
                            BgfxResourceCache& /*resources*/) {
  cull_item_layout_.begin()
      .add(bgfx::Attrib::Position, 4, bgfx::AttribType::Float)
      .end();
  return true;
}

void DeferredPipeline::Shutdown() {
  DestroyDeferredTargets();
  shared_.Destroy();
  if (bgfx::isValid(cull_items_buf_)) {
    bgfx::destroy(cull_items_buf_);
    cull_items_buf_ = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(indirect_buf_)) {
    bgfx::destroy(indirect_buf_);
    indirect_buf_ = BGFX_INVALID_HANDLE;
    indirect_capacity_ = 0;
  }
}

void DeferredPipeline::EnsureDeferredTargets(uint32_t w, uint32_t h,
                                             bool need_ao, bool need_contact,
                                             bool need_ssr, bool need_ssgi,
                                             bool need_volumetric,
                                             bool need_hiz) {
  w = std::max(1u, w);
  h = std::max(1u, h);
  if (bgfx::isValid(gbuffer_fb_) && width_ == w && height_ == h &&
      has_ao_ == need_ao && has_contact_ == need_contact &&
      has_ssr_ == need_ssr && has_ssgi_ == need_ssgi &&
      has_volumetric_ == need_volumetric && has_hiz_ == need_hiz) {
    return;
  }
  DestroyDeferredTargets();
  if (bgfx::getRendererType() == bgfx::RendererType::Noop) return;

  width_ = w;
  height_ = h;
  has_ao_ = need_ao;
  has_contact_ = need_contact;
  has_ssr_ = need_ssr;
  has_ssgi_ = need_ssgi;
  has_history_ = false;
  has_volumetric_ = need_volumetric;
  has_hiz_ = need_hiz;
  has_prev_hdr_ = false;

  const uint16_t uw = static_cast<uint16_t>(w);
  const uint16_t uh = static_cast<uint16_t>(h);
  const uint16_t hw = static_cast<uint16_t>(std::max(1u, w / 2));
  const uint16_t hh = static_cast<uint16_t>(std::max(1u, h / 2));
  const uint64_t rt_clamp =
      BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;
  const uint64_t cs_clamp =
      BGFX_TEXTURE_COMPUTE_WRITE | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;

  // Compact 4-RT G-Buffer (24 bytes/px + shared hardware depth)
  gb0_ = bgfx::createTexture2D(uw, uh, false, 1, bgfx::TextureFormat::RGBA8,
                               rt_clamp);
  gb1_ = bgfx::createTexture2D(uw, uh, false, 1, bgfx::TextureFormat::RGBA16F,
                               rt_clamp);
  gb2_ = bgfx::createTexture2D(uw, uh, false, 1, bgfx::TextureFormat::RGBA16F,
                               rt_clamp);
  gb3_ = bgfx::createTexture2D(uw, uh, false, 1, bgfx::TextureFormat::RGBA8,
                               rt_clamp);
  bgfx::TextureHandle atts[5] = {gb0_, gb1_, gb2_, gb3_, shared_.depth};
  gbuffer_fb_ = bgfx::createFrameBuffer(5, atts, false);

  const uint64_t supported = bgfx::getCaps()->supported;
  const bool has_compute = (supported & BGFX_CAPS_COMPUTE) != 0;

  if (need_contact) {
    contact_tex_ = bgfx::createTexture2D(hw, hh, false, 1,
                                         bgfx::TextureFormat::R8, rt_clamp);
    contact_fb_ = bgfx::createFrameBuffer(1, &contact_tex_, false);
  }
  const auto half_buffer = [&] {
    return bgfx::createTexture2D(hw, hh, false, 1, bgfx::TextureFormat::RGBA16F,
                                 cs_clamp);
  };
  if (need_ssgi) {
    guide_ = half_buffer();
    for (bgfx::TextureHandle& tex : ssgi_) tex = half_buffer();
    for (bgfx::TextureHandle& tex : ssgi_history_) tex = half_buffer();
  }
  if (need_ssr || need_ssgi) {
    pipeline_helpers::CreateMippedCopyTarget(w, h, prev_hdr_color_,
                                             prev_hdr_fb_);
  }
  if (need_ssr) {
    ssr_tex_ = bgfx::createTexture2D(hw, hh, false, 1,
                                     bgfx::TextureFormat::RGBA16F, rt_clamp);
    ssr_fb_ = bgfx::createFrameBuffer(1, &ssr_tex_, false);
    for (bgfx::TextureHandle& tex : ssr_history_) tex = half_buffer();
  }
  if (need_volumetric && has_compute) {
    const uint64_t cs_clamp_3d = cs_clamp | BGFX_SAMPLER_W_CLAMP;
    for (bgfx::TextureHandle& tex : froxel_inject_) {
      tex = bgfx::createTexture3D(160, 90, 64, false,
                                  bgfx::TextureFormat::RGBA16F, cs_clamp_3d);
    }
    has_froxel_history_ = false;
    froxel_accum_ = bgfx::createTexture3D(
        160, 90, 64, false, bgfx::TextureFormat::RGBA16F, cs_clamp_3d);
  }
  if (need_hiz && has_compute && w >= 16 && h >= 16) {
    uint32_t mw = hw;
    uint32_t mh = hh;
    for (uint32_t i = 0; i < kHiZMips; ++i) {
      hiz_mips_[i] = bgfx::createTexture2D(
          static_cast<uint16_t>(mw), static_cast<uint16_t>(mh), false, 1,
          bgfx::TextureFormat::R32F,
          cs_clamp | BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT);
      mw = std::max(1u, mw / 2);
      mh = std::max(1u, mh / 2);
    }
    hiz_pyramid_ = bgfx::createTexture2D(
        hw, hh, true, 1, bgfx::TextureFormat::R32F,
        BGFX_TEXTURE_BLIT_DST | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP |
            BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT |
            BGFX_SAMPLER_MIP_POINT);
  }
}

void DeferredPipeline::DestroyDeferredTargets() {
  SafeDestroy(gbuffer_fb_);
  SafeDestroy(gb0_);
  SafeDestroy(gb1_);
  SafeDestroy(gb2_);
  SafeDestroy(gb3_);
  SafeDestroy(contact_fb_);
  SafeDestroy(contact_tex_);
  SafeDestroy(ssr_fb_);
  SafeDestroy(ssr_tex_);
  for (auto& tex : ssr_history_) SafeDestroy(tex);
  for (auto& tex : ssgi_) SafeDestroy(tex);
  SafeDestroy(guide_);
  for (auto& tex : ssgi_history_) SafeDestroy(tex);
  SafeDestroy(prev_hdr_fb_);
  SafeDestroy(prev_hdr_color_);
  for (auto& tex : froxel_inject_) SafeDestroy(tex);
  SafeDestroy(froxel_accum_);
  for (auto& m : hiz_mips_) SafeDestroy(m);
  SafeDestroy(hiz_pyramid_);
  width_ = height_ = 0;
  has_ao_ = has_contact_ = has_ssr_ = has_volumetric_ = has_hiz_ = false;
  has_prev_hdr_ = false;
}

bgfx::TextureHandle DeferredPipeline::Accumulate(
    bgfx::ViewId view, const char* name, const PipelineFrameInput& input,
    const glm::mat4& api_proj, bgfx::TextureHandle noisy,
    std::array<bgfx::TextureHandle, 2>& history, float keep, float stray) {
  bgfx::ProgramHandle prog = input.shaders.GetComputeProgram("cs_accumulate");
  if (!bgfx::isValid(prog) || !bgfx::isValid(history[latest_])) return noisy;
  const ShaderUniforms& u = input.shaders.Uniforms();
  bgfx::setViewName(view, name);
  bgfx::setViewTransform(view, &input.camera.view[0][0], &api_proj[0][0]);
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, false, input.camera.far_clip,
      BgfxSceneRenderer::UniformTier::kCameraOnly);
  const float params[4] = {has_history_ ? keep : 0.0f, stray, 0.0f, 0.0f};
  bgfx::setUniform(u.gtao_params, params);
  bgfx::setTexture(0, u.s_ssgi, noisy);
  bgfx::setTexture(1, u.s_history, history[1 - latest_]);
  bgfx::setTexture(2, u.s_depth, shared_.depth);
  bgfx::setImage(3, history[latest_], 0, bgfx::Access::Write,
                 bgfx::TextureFormat::RGBA16F);
  bgfx::dispatch(view, prog, (std::max(1u, input.width / 2) + 7) / 8,
                 (std::max(1u, input.height / 2) + 7) / 8, 1);
  return history[latest_];
}

void DeferredPipeline::DispatchSsgi(const PipelineFrameInput& input,
                                    const glm::mat4& api_proj) {
  bgfx::ProgramHandle p_trace = input.shaders.GetComputeProgram("cs_ssgi");
  bgfx::ProgramHandle p_blur = input.shaders.GetComputeProgram("cs_ssgi_blur");
  bgfx::ProgramHandle p_guide = input.shaders.GetComputeProgram("cs_guide");
  if (!bgfx::isValid(p_trace) || !bgfx::isValid(p_guide) ||
      !bgfx::isValid(p_blur))
    return;
  const ShaderUniforms& u = input.shaders.Uniforms();
  const uint32_t gx = (std::max(1u, input.width / 2) + 7) / 8;
  const uint32_t gy = (std::max(1u, input.height / 2) + 7) / 8;
  const bool high = input.settings.high_quality_ao;

  const bgfx::ViewId trace =
      static_cast<bgfx::ViewId>(input.base_view + kOcclusion);
  bgfx::setViewName(trace, "SSGI");
  bgfx::setViewTransform(trace, &input.camera.view[0][0], &api_proj[0][0]);
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, false, input.camera.far_clip,
      BgfxSceneRenderer::UniformTier::kCameraOnly);
  // Dispatches of one view run in order, so the trace can read this.
  bgfx::setTexture(0, u.s_depth, shared_.depth);
  bgfx::setTexture(1, u.s_gbuffer1, gb1_);
  bgfx::setImage(2, guide_, 0, bgfx::Access::Write,
                 bgfx::TextureFormat::RGBA16F);
  bgfx::dispatch(trace, p_guide, gx, gy, 1);
  const float params[4] = {high ? 3.0f : 2.0f, high ? 10.0f : 7.0f,
                           std::max(input.settings.ssao_radius * 4.0f, 0.2f),
                           input.enable_taa_velocity
                               ? static_cast<float>(input.frame_index % 64)
                               : 0.0f};
  bgfx::setUniform(u.gtao_params, params);
  bgfx::setTexture(0, u.s_guide, guide_);
  bgfx::setTexture(2, u.s_color, prev_hdr_color_);
  bgfx::setImage(3, ssgi_[0], 0, bgfx::Access::Write,
                 bgfx::TextureFormat::RGBA16F);
  bgfx::dispatch(trace, p_trace, gx, gy, 1);

  // Two small blurs, the second with wider gaps, reach as far as a large one.
  const uint16_t views[2] = {kOcclusionBlur, kGiBlurWide};
  for (int pass = 0; pass < 2; ++pass) {
    const bgfx::ViewId v =
        static_cast<bgfx::ViewId>(input.base_view + views[pass]);
    bgfx::setViewName(v, "SSGI Blur");
    bgfx::setViewTransform(v, &input.camera.view[0][0], &api_proj[0][0]);
    const float stride[4] = {pass == 0 ? 1.0f : 3.0f, 0.0f, 0.0f, 0.0f};
    bgfx::setUniform(u.gtao_params, stride);
    bgfx::setTexture(0, u.s_ssgi, ssgi_[pass]);
    bgfx::setTexture(1, u.s_guide, guide_);
    bgfx::setImage(2, ssgi_[1 - pass], 0, bgfx::Access::Write,
                   bgfx::TextureFormat::RGBA16F);
    bgfx::dispatch(v, p_blur, gx, gy, 1);
  }
  Accumulate(static_cast<bgfx::ViewId>(input.base_view + kGiAccumulate),
             "SSGI Accumulate", input, api_proj, ssgi_[0], ssgi_history_, 0.93f,
             1.25f);
}

PipelineOutput DeferredPipeline::Execute(const PipelineFrameInput& input) {
  PipelineOutput out;
  if (input.width == 0 || input.height == 0) return out;

  const bgfx::Caps* caps = bgfx::getCaps();
  const bool has_compute = (caps->supported & BGFX_CAPS_COMPUTE) != 0;
  const bool has_indirect = (caps->supported & BGFX_CAPS_DRAW_INDIRECT) != 0;
  const bool reverse_z = !caps->homogeneousDepth;

  const bool fast = input.editor_fast_mode;
  const bool need_ao = pipeline_helpers::WantsAmbientOcclusion(input);
  const bool need_contact = !fast && input.settings.contact_shadows &&
                            input.settings.ssct_intensity > 0.001f;
  const bool need_ssr = !fast && input.settings.screen_space_reflections;
  const bool need_ssgi = need_ao && has_compute &&
                         input.settings.screen_space_gi &&
                         input.settings.screen_space_gi_intensity > 0.001f;
  const bool need_volumetric = !fast && input.settings.fog_enabled &&
                               input.settings.volumetric_fog && has_compute;
  const bool want_gpu_cull = !fast && input.settings.gpu_occlusion_culling &&
                             has_compute && has_indirect && input.width >= 16 &&
                             input.height >= 16;

  shared_.Ensure(input.width, input.height, input.enable_taa_velocity,
                 has_compute, need_ao, input.settings.high_quality_ao);
  input.scene.SetTemporal(
      -input.taa_jitter_ndc,  // the projection divides by -z

      input.enable_taa_velocity ? static_cast<float>(input.frame_index % 64)
                                : 0.0f);
  EnsureDeferredTargets(input.width, input.height, need_ao, need_contact,
                        need_ssr, need_ssgi, need_volumetric, want_gpu_cull);
  // Light on screen is known from the second frame on.
  const bool ssgi_ready = need_ssgi && has_prev_hdr_;
  input.scene.SetScreenLight(
      ssgi_ready ? input.settings.screen_space_gi_intensity : 0.0f);

  glm::mat4 base_proj = MakeRenderProjection(input.camera.projection, reverse_z,
                                             caps->homogeneousDepth);
  if (input.enable_taa_velocity) {
    base_proj[2][0] += input.taa_jitter_ndc.x;
    base_proj[2][1] += input.taa_jitter_ndc.y;
  }

  // Broad-phase CPU frustum + MeshCluster culling & auto-instancing (reused)
  input.scene.BuildRenderListsInto(lists_, input.camera,
                                   input.camera.culling_mask, false, true);
  out.culled_draws = lists_.culled_count;
  out.instanced_batches = static_cast<uint32_t>(lists_.opaque_batches.size());

  const bgfx::ViewId base = input.base_view;
  const ShaderUniforms& u = input.shaders.Uniforms();

  // Bind common per-frame uniforms up front for compute & depth passes.
  const bool has_point_lights =
      !input.scene.CurrentLighting().point_lights.empty();
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, has_point_lights && bgfx::isValid(shared_.cluster_grid),
      std::min(input.camera.far_clip, 250.0f));

  // 1. Reverse-Z Early Z-Prepass (+ Motion Vectors) with material-agnostic
  // instanced depth batches.
  input.scene.BuildDepthBatches(lists_);
  pipeline_helpers::RenderPrepass(base + kPrepass, input, lists_, shared_,
                                  base_proj, out.draw_calls);

  // 2. Hi-Z Depth Pyramid + GPU Occlusion/Frustum Culling -> IndirectBuffer
  indirect_entries_.clear();
  bool use_gpu_indirect = false;

  if (want_gpu_cull && bgfx::isValid(hiz_pyramid_)) {
    bgfx::ProgramHandle cs_hiz =
        input.shaders.GetComputeProgram("cs_hiz_downsample");
    bgfx::ProgramHandle cs_cull =
        input.shaders.GetComputeProgram("cs_cull_instances");

    if (bgfx::isValid(cs_hiz) && bgfx::isValid(cs_cull)) {
      for (const InstancedBatch& b : lists_.opaque_batches) {
        if (b.mat && !b.mat->unlit && !b.mat->alpha_masked && b.mesh &&
            b.instance_count > 0) {
          indirect_entries_.push_back({&b, nullptr});
        }
      }
      for (const DrawCommand& dc : lists_.opaque_single) {
        if (dc.mat && !dc.mat->unlit && !dc.mat->alpha_masked && !dc.bones &&
            dc.mesh) {
          indirect_entries_.push_back({nullptr, &dc});
        }
      }

      if (!indirect_entries_.empty()) {
        const uint32_t count = static_cast<uint32_t>(indirect_entries_.size());
        if (count > indirect_capacity_ || !bgfx::isValid(indirect_buf_)) {
          if (bgfx::isValid(indirect_buf_)) bgfx::destroy(indirect_buf_);
          indirect_capacity_ = std::max(count, 256u);
          indirect_buf_ = bgfx::createIndirectBuffer(indirect_capacity_);
        }

        // Pack 4 vec4s per entry for cs_cull_instances (reuse buffer).
        cull_data_.resize(count * 4u);
        for (uint32_t i = 0; i < count; ++i) {
          const IndirectStaticEntry& e = indirect_entries_[i];
          const glm::vec3 bmin =
              e.batch ? e.batch->bounds_min : e.single->world_min;
          const glm::vec3 bmax =
              e.batch ? e.batch->bounds_max : e.single->world_max;
          const uint32_t idx_count =
              e.batch ? e.batch->index_count : e.single->index_count;
          const uint32_t start_idx =
              e.batch ? e.batch->start_index : e.single->start_index;
          const uint32_t inst_count = e.batch ? e.batch->instance_count : 1u;

          cull_data_[i * 4u + 0u] =
              glm::vec4(bmin, static_cast<float>(idx_count));
          cull_data_[i * 4u + 1u] =
              glm::vec4(bmax, static_cast<float>(start_idx));
          cull_data_[i * 4u + 2u] =
              glm::vec4(static_cast<float>(inst_count), 0.0f, 0.0f,
                        static_cast<float>(kHiZMips));
          cull_data_[i * 4u + 3u] = glm::vec4(0.0f);
        }

        const bgfx::Memory* mem = bgfx::copy(
            cull_data_.data(), static_cast<uint32_t>(cull_data_.size() * 16));
        if (!bgfx::isValid(cull_items_buf_)) {
          cull_items_buf_ = bgfx::createDynamicVertexBuffer(
              mem, cull_item_layout_,
              BGFX_BUFFER_COMPUTE_READ | BGFX_BUFFER_ALLOW_RESIZE);
        } else {
          bgfx::update(cull_items_buf_, 0, mem);
        }

        // Build 4-level Hi-Z mip pyramid across views base+1 .. base+4
        uint32_t mw = std::max(1u, input.width / 2);
        uint32_t mh = std::max(1u, input.height / 2);
        for (uint32_t m = 0; m < kHiZMips; ++m) {
          const bgfx::ViewId hv = static_cast<bgfx::ViewId>(base + kHiZ + m);
          bgfx::setViewName(hv, "Hi-Z Mip");
          if (m > 0) {
            bgfx::blit(
                hv,
                bgfx::TextureRegion{hiz_pyramid_, static_cast<uint8_t>(m - 1)},
                bgfx::TextureRegion{hiz_mips_[m - 1]});
          }
          input.scene.BindClipParamsOnly(input.camera.far_clip);
          bgfx::setTexture(0, u.s_src_depth,
                           m == 0 ? shared_.depth : hiz_mips_[m - 1]);
          bgfx::setImage(1, hiz_mips_[m], 0, bgfx::Access::Write,
                         bgfx::TextureFormat::R32F);
          bgfx::dispatch(hv, cs_hiz, (mw + 7) / 8, (mh + 7) / 8, 1);
          mw = std::max(1u, mw / 2);
          mh = std::max(1u, mh / 2);
        }

        // Final mip blit + GPU Frustum/Hi-Z occlusion culling into
        // indirect_buf_
        const bgfx::ViewId cv = static_cast<bgfx::ViewId>(base + kCull);
        bgfx::setViewName(cv, "GPU Hi-Z Cull");
        bgfx::blit(cv,
                   bgfx::TextureRegion{hiz_pyramid_,
                                       static_cast<uint8_t>(kHiZMips - 1)},
                   bgfx::TextureRegion{hiz_mips_[kHiZMips - 1]});
        bgfx::setViewTransform(cv, &input.camera.view[0][0], &base_proj[0][0]);
        input.scene.BindFrameAndLightingUniforms(
            input.camera, input.settings, input.prev_view_proj, input.width,
            input.height, false, input.camera.far_clip,
            BgfxSceneRenderer::UniformTier::kCameraOnly);

        const glm::mat4 vp = base_proj * input.camera.view;
        float planes[6][4];
        ExtractFrustumPlanes(vp, caps->homogeneousDepth, planes);
        bgfx::setUniform(u.cull_planes, planes, 6);
        const float cfg[4] = {
            static_cast<float>(count),
            static_cast<float>(std::max(1u, input.width / 2)),
            static_cast<float>(std::max(1u, input.height / 2)),
            1.0f,
        };
        bgfx::setUniform(u.cull_config, cfg);
        bgfx::setBuffer(0, cull_items_buf_, bgfx::Access::Read);
        bgfx::setTexture(1, u.s_hiz_pyramid, hiz_pyramid_);
        bgfx::setBuffer(2, indirect_buf_, bgfx::Access::Write);
        bgfx::dispatch(cv, cs_cull, (count + 63) / 64, 1, 1);
        use_gpu_indirect = true;
      }
    }
  }

  // 3. Compact 3-RT G-Buffer Pass
  const bgfx::ViewId gbuf_view = static_cast<bgfx::ViewId>(base + kGBuffer);
  bgfx::setViewName(gbuf_view, "G-Buffer");
  bgfx::setViewFrameBuffer(gbuf_view, gbuffer_fb_);
  bgfx::setViewRect(gbuf_view, 0, 0, static_cast<uint16_t>(input.width),
                    static_cast<uint16_t>(input.height));
  bgfx::setViewClear(gbuf_view, BGFX_CLEAR_COLOR, 0x00000000,
                     reverse_z ? 0.0f : 1.0f, 0);
  bgfx::setViewTransform(gbuf_view, &input.camera.view[0][0], &base_proj[0][0]);
  const uint32_t gbuf_start_draws = out.draw_calls;
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, false, input.camera.far_clip,
      BgfxSceneRenderer::UniformTier::kCameraOnly);

  bgfx::ProgramHandle p_gb_static =
      input.shaders.GetProgram("vs_gbuffer", "fs_gbuffer");
  bgfx::ProgramHandle p_gb_skinned =
      input.shaders.GetProgram("vs_gbuffer_skinned", "fs_gbuffer");
  bgfx::ProgramHandle p_gb_inst =
      input.shaders.GetProgram("vs_gbuffer_instanced", "fs_gbuffer");
  bgfx::ProgramHandle p_gb_masked =
      input.shaders.GetProgram("vs_gbuffer", "fs_gbuffer_masked");

  // Prepass already wrote depth; use >= / <= without writing depth to avoid
  // overdraw while remaining resilient to 1-ULP invariance differences.
  const uint64_t gbuf_state = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                              (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                                         : BGFX_STATE_DEPTH_TEST_LEQUAL) |
                              BGFX_STATE_FRONT_CCW;

  if (use_gpu_indirect) {
    for (uint32_t i = 0; i < static_cast<uint32_t>(indirect_entries_.size());
         ++i) {
      const IndirectStaticEntry& e = indirect_entries_[i];
      if (e.batch && e.batch->mat && bgfx::isValid(p_gb_inst)) {
        uint64_t st = gbuf_state;
        if (!e.batch->mat->double_sided) st |= BGFX_STATE_CULL_CCW;
        // The culled draw covers the whole batch, so all of it has to fit.
        if (bgfx::getAvailInstanceDataBuffer(
                e.batch->instance_count,
                sizeof(glm::mat4) + sizeof(glm::vec4)) ==
                e.batch->instance_count &&
            BgfxSceneRenderer::BindInstances(lists_, *e.batch, 0) > 0) {
          input.scene.BindMaterial(*e.batch->mat);
          bgfx::setVertexBuffer(0, e.batch->mesh->vb);
          bgfx::setIndexBuffer(e.batch->mesh->ib, e.batch->start_index,
                               e.batch->index_count);
          bgfx::setState(st);
          bgfx::submit(gbuf_view, p_gb_inst, indirect_buf_, i, 1);
        } else {
          input.scene.SubmitInstancedBatch(gbuf_view, p_gb_inst, lists_,
                                           *e.batch, st);
        }
        ++out.draw_calls;
        continue;
      }
      if (e.single && e.single->mat && e.single->world &&
          bgfx::isValid(p_gb_static)) {
        bgfx::setTransform(&(*e.single->world)[0][0]);
        input.scene.BindMaterial(*e.single->mat);
        bgfx::setVertexBuffer(0, e.single->mesh->vb);
        bgfx::setIndexBuffer(e.single->mesh->ib, e.single->start_index,
                             e.single->index_count);
        uint64_t st = gbuf_state;
        if (!e.single->mat->double_sided) st |= BGFX_STATE_CULL_CCW;
        if (e.single->is_mirrored) st ^= BGFX_STATE_FRONT_CCW;
        bgfx::setState(st);
        bgfx::submit(gbuf_view, p_gb_static, indirect_buf_, i, 1);
        ++out.draw_calls;
      }
    }
    // Alpha-masked and skinned draws (handled without GPU culling)
    for (const InstancedBatch& b : lists_.opaque_batches) {
      if (!b.mat || b.mat->unlit || !b.mat->alpha_masked) continue;
      uint64_t st = gbuf_state;
      if (!b.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      for (uint32_t k = 0; k < b.instance_count; ++k) {
        const glm::mat4& w = lists_.batch_worlds[b.instance_offset + k];
        input.scene.SubmitRawDraw(gbuf_view, p_gb_masked, b.mesh, b.start_index,
                                  b.index_count, w, nullptr, *b.mat, st);
        ++out.draw_calls;
      }
    }
    for (const DrawCommand& dc : lists_.opaque_single) {
      if (!dc.mat || dc.mat->unlit || (!dc.mat->alpha_masked && !dc.bones))
        continue;
      bgfx::ProgramHandle prog =
          dc.bones && bgfx::isValid(p_gb_skinned)
              ? p_gb_skinned
              : (dc.mat->alpha_masked ? p_gb_masked : p_gb_static);
      uint64_t st = gbuf_state;
      if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      input.scene.SubmitDraw(gbuf_view, prog, dc, st);
      ++out.draw_calls;
    }
  } else {
    for (const InstancedBatch& b : lists_.opaque_batches) {
      if (!b.mat || b.mat->unlit) continue;
      uint64_t st = gbuf_state;
      if (!b.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      if (b.mat->alpha_masked || !bgfx::isValid(p_gb_inst)) {
        const bgfx::ProgramHandle prog =
            b.mat->alpha_masked && bgfx::isValid(p_gb_masked) ? p_gb_masked
                                                              : p_gb_static;
        for (uint32_t k = 0; k < b.instance_count; ++k) {
          const glm::mat4& w = lists_.batch_worlds[b.instance_offset + k];
          input.scene.SubmitRawDraw(gbuf_view, prog, b.mesh, b.start_index,
                                    b.index_count, w, nullptr, *b.mat, st);
          ++out.draw_calls;
        }
      } else {
        input.scene.SubmitInstancedBatch(gbuf_view, p_gb_inst, lists_, b, st);
        ++out.draw_calls;
      }
    }
    for (const DrawCommand& dc : lists_.opaque_single) {
      if (!dc.mat || dc.mat->unlit) continue;
      bgfx::ProgramHandle prog =
          dc.bones && bgfx::isValid(p_gb_skinned)
              ? p_gb_skinned
              : (dc.mat->alpha_masked && bgfx::isValid(p_gb_masked)
                     ? p_gb_masked
                     : p_gb_static);
      uint64_t st = gbuf_state;
      if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      input.scene.SubmitDraw(gbuf_view, prog, dc, st);
      ++out.draw_calls;
    }
  }
  if (out.draw_calls == gbuf_start_draws) {
    bgfx::touch(gbuf_view);
  }

  if (input.is_main_view && input.invoke_hooks) {
    RenderContext ctx{
        input.settings,    input.camera,    input.settings.pipeline,
        input.width,       input.height,    gb0_.idx,
        shared_.depth.idx, gbuffer_fb_.idx, nullptr};
    input.invoke_hooks(RenderPassEvent::kAfterGBuffer, ctx);
  }

  // 4. Clustered Light Culling + Screen-Space Passes (GTAO, Contact Shadows,
  // SSR)
  pipeline_helpers::DispatchClusteredLightCulling(
      static_cast<bgfx::ViewId>(base + kLightCull), input, shared_);

  const uint16_t hw = static_cast<uint16_t>(std::max(1u, input.width / 2));
  const uint16_t hh = static_cast<uint16_t>(std::max(1u, input.height / 2));

  if (ssgi_ready) {
    DispatchSsgi(input, base_proj);
  } else if (need_ao) {
    pipeline_helpers::DispatchGtao(
        static_cast<bgfx::ViewId>(base + kOcclusion),
        static_cast<bgfx::ViewId>(base + kOcclusionBlur), input, shared_,
        base_proj, gb1_);
  }

  if (need_contact && bgfx::isValid(contact_fb_)) {
    bgfx::ProgramHandle p_cs =
        input.shaders.GetProgram("vs_fullscreen", "fs_contact_shadows");
    if (bgfx::isValid(p_cs)) {
      const bgfx::ViewId v = static_cast<bgfx::ViewId>(base + kContactShadows);
      bgfx::setViewName(v, "Contact Shadows");
      bgfx::setViewFrameBuffer(v, contact_fb_);
      bgfx::setViewRect(v, 0, 0, hw, hh);
      bgfx::setViewTransform(v, &input.camera.view[0][0], &base_proj[0][0]);
      input.scene.BindFrameAndLightingUniforms(
          input.camera, input.settings, input.prev_view_proj, input.width,
          input.height, false, input.camera.far_clip);
      bgfx::setTexture(0, u.s_depth, shared_.depth);
      bgfx::setTexture(1, u.s_gbuffer1, gb1_);
      bgfx::setVertexBuffer(0, input.resources.FullscreenVb());
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(v, p_cs);
      ++out.draw_calls;
    }
  }

  const bool ssr_ready = need_ssr && has_prev_hdr_ && bgfx::isValid(ssr_fb_);
  if (ssr_ready) {
    bgfx::ProgramHandle p_ssr =
        input.shaders.GetProgram("vs_fullscreen", "fs_ssr");
    if (bgfx::isValid(p_ssr)) {
      const bgfx::ViewId v = static_cast<bgfx::ViewId>(base + kReflections);
      bgfx::setViewName(v, "Hi-Z SSR");
      bgfx::setViewFrameBuffer(v, ssr_fb_);
      bgfx::setViewRect(v, 0, 0, hw, hh);
      bgfx::setViewTransform(v, &input.camera.view[0][0], &base_proj[0][0]);
      input.scene.BindFrameAndLightingUniforms(
          input.camera, input.settings, input.prev_view_proj, input.width,
          input.height, false, input.camera.far_clip);
      bgfx::setTexture(0, u.s_color, prev_hdr_color_);
      bgfx::setTexture(1, u.s_depth, shared_.depth);
      bgfx::setTexture(2, u.s_gbuffer1, gb1_);
      bgfx::setVertexBuffer(0, input.resources.FullscreenVb());
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(v, p_ssr);
      ++out.draw_calls;
    }
  }

  bgfx::TextureHandle reflections = input.resources.BlackTexture();
  if (ssr_ready) {
    reflections = Accumulate(
        static_cast<bgfx::ViewId>(base + kReflectionsAccumulate),
        "SSR Accumulate", input, base_proj, ssr_tex_, ssr_history_, 0.9f, 1.5f);
  }

  // 5. Froxel Volumetric Fog (160 x 90 x 64)
  if (need_volumetric && bgfx::isValid(froxel_accum_)) {
    bgfx::ProgramHandle cs_inj =
        input.shaders.GetComputeProgram("cs_volumetric_fog_inject");
    bgfx::ProgramHandle cs_int =
        input.shaders.GetComputeProgram("cs_volumetric_fog_integrate");
    if (bgfx::isValid(cs_inj) && bgfx::isValid(cs_int)) {
      const bgfx::ViewId vi = static_cast<bgfx::ViewId>(base + kFogInject);
      bgfx::setViewName(vi, "Volumetric Fog Inject");
      bgfx::setViewTransform(vi, &input.camera.view[0][0], &base_proj[0][0]);
      input.scene.BindFrameAndLightingUniforms(
          input.camera, input.settings, input.prev_view_proj, input.width,
          input.height, false, input.camera.far_clip);
      bgfx::setTexture(0, u.s_tex_shadow_atlas,
                       input.scene.ShadowAtlasTexture());
      froxel_latest_ = 1 - froxel_latest_;
      // Without TAA nothing varies from frame to frame, so nothing is kept.
      const float keep[4] = {
          has_froxel_history_ && input.enable_taa_velocity ? 0.92f : 0.0f, 0.0f,
          0.0f, 0.0f};
      const glm::vec4 was(froxel_camera_, 0.0f);
      bgfx::setUniform(u.gtao_params, keep);
      bgfx::setUniform(u.fog_camera, &was.x);
      bgfx::setTexture(6, u.s_froxel_in, froxel_inject_[1 - froxel_latest_]);
      froxel_camera_ = input.camera.position;
      has_froxel_history_ = true;
      bgfx::setImage(1, froxel_inject_[froxel_latest_], 0, bgfx::Access::Write,
                     bgfx::TextureFormat::RGBA16F);
      bgfx::setTexture(2, u.s_tex_ibl_prefilter,
                       bgfx::isValid(input.scene.ActiveIbl().prefilter)
                           ? input.scene.ActiveIbl().prefilter
                           : input.resources.BlackCubeTexture());
      bgfx::setTexture(3, u.s_light_data, input.scene.LightDataTexture());
      bgfx::setTexture(4, u.s_tex_gi_grid, input.resources.GiTexture());
      bgfx::setTexture(5, u.s_tex_local_shadow,
                       input.scene.LocalShadowTexture());
      bgfx::dispatch(vi, cs_inj, 20, 12, 64);

      const bgfx::ViewId va = static_cast<bgfx::ViewId>(base + kFogIntegrate);
      bgfx::setViewName(va, "Volumetric Fog Integrate");
      bgfx::setViewTransform(va, &input.camera.view[0][0], &base_proj[0][0]);
      input.scene.BindFrameAndLightingUniforms(
          input.camera, input.settings, input.prev_view_proj, input.width,
          input.height, false, input.camera.far_clip,
          BgfxSceneRenderer::UniformTier::kCameraOnly);
      bgfx::setTexture(0, u.s_froxel_in, froxel_inject_[froxel_latest_]);
      bgfx::setImage(1, froxel_accum_, 0, bgfx::Access::Write,
                     bgfx::TextureFormat::RGBA16F);
      bgfx::dispatch(va, cs_int, 20, 12, 1);
    }
  }

  // 6. Deferred PBR Lighting + Unlit Opaques -> Linear HDR Color
  const bgfx::ViewId light_view = static_cast<bgfx::ViewId>(base + kLighting);
  bgfx::setViewName(light_view, "Deferred Lighting");
  bgfx::setViewFrameBuffer(light_view, shared_.hdr_fb);
  bgfx::setViewRect(light_view, 0, 0, static_cast<uint16_t>(input.width),
                    static_cast<uint16_t>(input.height));
  bgfx::setViewClear(
      light_view, BGFX_CLEAR_COLOR,
      pipeline_helpers::PackLinearClearColor(input.camera.background),
      reverse_z ? 0.0f : 1.0f, 0);
  bgfx::setViewTransform(light_view, &input.camera.view[0][0],
                         &base_proj[0][0]);

  const bool use_clustered = has_point_lights &&
                             bgfx::isValid(shared_.cluster_grid) &&
                             bgfx::isValid(shared_.cluster_indices);
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, use_clustered, std::min(input.camera.far_clip, 250.0f));

  const auto or_white = [&](bgfx::TextureHandle h) {
    return bgfx::isValid(h) ? h : input.resources.WhiteTexture();
  };
  bgfx::ProgramHandle p_light =
      input.shaders.GetProgram("vs_fullscreen", "fs_deferred_lighting");
  if (bgfx::isValid(p_light)) {
    bgfx::setTexture(0, u.s_gbuffer0, gb0_);
    bgfx::setTexture(1, u.s_gbuffer1, gb1_);
    bgfx::setTexture(2, u.s_gbuffer2, gb2_);
    bgfx::setTexture(8, u.s_gbuffer3, gb3_);
    bgfx::setTexture(3, u.s_depth, shared_.depth);
    bgfx::setTexture(
        5, u.s_contact_shadow,
        or_white(need_contact ? contact_tex_
                              : bgfx::TextureHandle(BGFX_INVALID_HANDLE)));
    // The shadow maps bound again, as plain depths for the search for blockers.
    constexpr uint32_t kPlain =
        BGFX_SAMPLER_POINT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;
    bgfx::setTexture(4, u.s_local_shadow_depth,
                     input.scene.LocalShadowTexture(), kPlain);
    bgfx::setTexture(7, u.s_sun_shadow_depth, input.scene.ShadowAtlasTexture(),
                     kPlain);
    bgfx::setTexture(6, u.s_tex_shadow_atlas, input.scene.ShadowAtlasTexture());
    if (use_clustered) {
      bgfx::setTexture(12, u.s_cluster_grid, shared_.cluster_grid);
      bgfx::setTexture(13, u.s_cluster_indices, shared_.cluster_indices);
      bgfx::setTexture(14, u.s_light_data, input.scene.LightDataTexture());
    } else {
      bgfx::setTexture(12, u.s_cluster_grid, input.resources.BlackTexture());
      bgfx::setTexture(13, u.s_cluster_indices, input.resources.BlackTexture());
      bgfx::setTexture(14, u.s_light_data, input.resources.BlackTexture());
    }
    bgfx::setTexture(15, u.s_tex_local_shadow,
                     input.scene.LocalShadowTexture());
    bgfx::setVertexBuffer(0, input.resources.FullscreenVb());
    bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
    bgfx::submit(light_view, p_light);
    ++out.draw_calls;
  }

  // Indirect light on top: baked GI, reflections and the fog over all of it.
  bgfx::ProgramHandle p_indirect =
      input.shaders.GetProgram("vs_fullscreen", "fs_deferred_indirect");
  if (bgfx::isValid(p_indirect)) {
    const IblEnvironment& ibl = input.scene.ActiveIbl();
    const auto or_black_cube = [&](bgfx::TextureHandle h) {
      return bgfx::isValid(h) ? h : input.resources.BlackCubeTexture();
    };
    bgfx::setTexture(0, u.s_gbuffer0, gb0_);
    bgfx::setTexture(1, u.s_gbuffer1, gb1_);
    bgfx::setTexture(2, u.s_gbuffer2, gb2_);
    bgfx::setTexture(3, u.s_depth, shared_.depth);
    bgfx::setTexture(12, u.s_gbuffer3, gb3_);
    bgfx::setTexture(
        4, u.s_gtao,
        ssgi_ready ? ssgi_history_[latest_] : or_white(shared_.gtao));
    bgfx::setTexture(5, u.s_tex_gi_grid, input.resources.GiTexture());
    bgfx::setTexture(6, u.s_tex_reflections,
                     input.resources.ReflectionTexture());
    bgfx::setTexture(7, u.s_tex_ibl_irradiance, or_black_cube(ibl.irradiance));
    bgfx::setTexture(8, u.s_tex_ibl_prefilter, or_black_cube(ibl.prefilter));
    bgfx::setTexture(9, u.s_tex_brdf_lut, input.resources.BrdfLutTexture());
    bgfx::setTexture(10, u.s_ssr, reflections);
    bgfx::setTexture(11, u.s_volumetric_fog,
                     need_volumetric && bgfx::isValid(froxel_accum_)
                         ? froxel_accum_
                         : input.resources.Dummy3dTexture());
    bgfx::setVertexBuffer(0, input.resources.FullscreenVb());
    bgfx::setState(BGFX_STATE_WRITE_RGB |
                   BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE,
                                         BGFX_STATE_BLEND_SRC_ALPHA));
    bgfx::submit(light_view, p_indirect);
    ++out.draw_calls;
  }

  // Render unlit opaques directly on top of HDR + Z-Prepass depth
  bgfx::ProgramHandle p_unlit =
      input.shaders.GetProgram("vs_forward", "fs_unlit");
  if (bgfx::isValid(p_unlit)) {
    const uint64_t depth_test =
        reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL : BGFX_STATE_DEPTH_TEST_LEQUAL;
    for (const InstancedBatch& b : lists_.opaque_batches) {
      if (!b.mat || !b.mat->unlit) continue;
      uint64_t st = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | depth_test |
                    BGFX_STATE_FRONT_CCW;
      if (!b.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      for (uint32_t k = 0; k < b.instance_count; ++k) {
        const glm::mat4& w = lists_.batch_worlds[b.instance_offset + k];
        input.scene.SubmitRawDraw(light_view, p_unlit, b.mesh, b.start_index,
                                  b.index_count, w, nullptr, *b.mat, st);
        ++out.draw_calls;
      }
    }
    for (const DrawCommand& dc : lists_.opaque_single) {
      if (!dc.mat || !dc.mat->unlit) continue;
      uint64_t st = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | depth_test |
                    BGFX_STATE_FRONT_CCW;
      if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      input.scene.SubmitDraw(light_view, p_unlit, dc, st);
      ++out.draw_calls;
    }
  }

  if (input.is_main_view && input.invoke_hooks) {
    RenderContext ctx{
        input.settings,    input.camera,       input.settings.pipeline,
        input.width,       input.height,       shared_.hdr_color.idx,
        shared_.depth.idx, shared_.hdr_fb.idx, nullptr};
    input.invoke_hooks(RenderPassEvent::kAfterOpaque, ctx);
  }

  // 7. Skybox + Refraction Copy (+ SSR Prev HDR Copy) + Forward Transparents +
  // Outlines
  const bgfx::ViewId copy_view =
      static_cast<bgfx::ViewId>(base + kRefractionCopy);
  pipeline_helpers::RenderSkyboxAndTransparents(
      static_cast<bgfx::ViewId>(base + kSkybox), copy_view,
      static_cast<bgfx::ViewId>(base + kTransparents),
      static_cast<bgfx::ViewId>(base + kOutlines), input, lists_, shared_,
      base_proj, out.draw_calls,
      need_volumetric ? froxel_accum_
                      : bgfx::TextureHandle(BGFX_INVALID_HANDLE));

  if ((need_ssr || need_ssgi) && bgfx::isValid(prev_hdr_color_)) {
    pipeline_helpers::CopyWithMips(
        static_cast<bgfx::ViewId>(base + kHistoryCopy), "Color History", input,
        prev_hdr_fb_, shared_.hdr_color);
    has_prev_hdr_ = true;
    has_history_ = ssgi_ready || ssr_ready;
    latest_ = 1 - latest_;
  }

  out.hdr_color = shared_.hdr_color;
  out.depth = shared_.depth;
  out.velocity = shared_.velocity;
  out.hdr_fb = shared_.hdr_fb;
  return out;
}

}  // namespace Mercury::gfx
