// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/render_pipeline.h"

#include <algorithm>

#include "application/bgfx/bgfx_views.h"

namespace Mercury::gfx {

namespace {

bgfx::TextureFormat::Enum PickDepthFormat() {
  if (bgfx::isTextureValid(0, false, 1, bgfx::TextureFormat::D32F,
                           BGFX_TEXTURE_RT)) {
    return bgfx::TextureFormat::D32F;
  }
  if (bgfx::isTextureValid(0, false, 1, bgfx::TextureFormat::D24S8,
                           BGFX_TEXTURE_RT)) {
    return bgfx::TextureFormat::D24S8;
  }
  return bgfx::TextureFormat::D16;
}

void SafeDestroy(bgfx::FrameBufferHandle& h) {
  if (bgfx::isValid(h)) {
    bgfx::destroy(h);
    h = BGFX_INVALID_HANDLE;
  }
}

void SafeDestroy(bgfx::TextureHandle& h) {
  if (bgfx::isValid(h)) {
    bgfx::destroy(h);
    h = BGFX_INVALID_HANDLE;
  }
}

}  // namespace

void SharedPipelineTargets::Ensure(uint32_t w, uint32_t h, bool need_velocity,
                                   bool need_clustered, bool need_ao,
                                   bool ao_at_full_res) {
  w = std::max(1u, w);
  h = std::max(1u, h);
  if (bgfx::isValid(hdr_fb) && width == w && height == h &&
      has_velocity == need_velocity && has_clustered == need_clustered &&
      has_ao == need_ao && ao_full_res == ao_at_full_res) {
    return;
  }
  Destroy();
  if (bgfx::getRendererType() == bgfx::RendererType::Noop) return;

  width = w;
  height = h;
  has_velocity = need_velocity;
  has_clustered = need_clustered;
  has_ao = need_ao;
  ao_full_res = ao_at_full_res;

  const uint16_t uw = static_cast<uint16_t>(w);
  const uint16_t uh = static_cast<uint16_t>(h);
  const uint64_t rt_clamp =
      BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;

  hdr_color =
      bgfx::createTexture2D(uw, uh, false, 1, bgfx::TextureFormat::RGBA16F,
                            rt_clamp | BGFX_TEXTURE_BLIT_DST);
  depth = bgfx::createTexture2D(uw, uh, false, 1, PickDepthFormat(),
                                rt_clamp | BGFX_SAMPLER_POINT);
  if (need_ao) {
    const uint32_t shift = ao_at_full_res ? 0 : 1;
    const uint16_t aw = static_cast<uint16_t>(std::max(1u, w >> shift));
    const uint16_t ah = static_cast<uint16_t>(std::max(1u, h >> shift));
    for (bgfx::TextureHandle* tex : {&gtao_raw, &gtao}) {
      *tex = bgfx::createTexture2D(aw, ah, false, 1, bgfx::TextureFormat::R16F,
                                   BGFX_TEXTURE_COMPUTE_WRITE |
                                       BGFX_SAMPLER_U_CLAMP |
                                       BGFX_SAMPLER_V_CLAMP);
    }
  }

  bgfx::TextureHandle hdr_atts[2] = {hdr_color, depth};
  hdr_fb = bgfx::createFrameBuffer(2, hdr_atts, false);

  if (need_velocity) {
    velocity = bgfx::createTexture2D(uw, uh, false, 1,
                                     bgfx::TextureFormat::RG16F, rt_clamp);
    bgfx::TextureHandle pre_atts[2] = {velocity, depth};
    depth_vel_fb = bgfx::createFrameBuffer(2, pre_atts, false);
  } else {
    depth_vel_fb = bgfx::createFrameBuffer(1, &depth, false);
  }

  if (need_clustered && (bgfx::getCaps()->supported & BGFX_CAPS_COMPUTE) != 0) {
    cluster_grid = bgfx::createTexture2D(
        16, 9 * 24, false, 1, bgfx::TextureFormat::RGBA16F,
        BGFX_TEXTURE_COMPUTE_WRITE | BGFX_SAMPLER_MIN_POINT |
            BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_U_CLAMP |
            BGFX_SAMPLER_V_CLAMP);
    cluster_indices = bgfx::createTexture2D(
        256, 256, false, 1, bgfx::TextureFormat::R16F,
        BGFX_TEXTURE_COMPUTE_WRITE | BGFX_SAMPLER_MIN_POINT |
            BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_U_CLAMP |
            BGFX_SAMPLER_V_CLAMP);
  }
}

void SharedPipelineTargets::Destroy() {
  SafeDestroy(hdr_fb);
  SafeDestroy(depth_vel_fb);
  SafeDestroy(hdr_color);
  SafeDestroy(depth);
  SafeDestroy(velocity);
  SafeDestroy(refraction_fb);
  SafeDestroy(refraction_copy);
  SafeDestroy(gtao_raw);
  SafeDestroy(gtao);
  SafeDestroy(cluster_grid);
  SafeDestroy(cluster_indices);
  width = height = 0;
  has_velocity = false;
  has_clustered = false;
  has_ao = false;
  ao_full_res = false;
}

namespace pipeline_helpers {

uint32_t PackLinearClearColor(const glm::vec4& srgb_bg) {
  const glm::vec3 lin =
      SrgbToLinear(glm::clamp(glm::vec3(srgb_bg), 0.0f, 1.0f));
  const auto b = [](float f) {
    return static_cast<uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
  };
  return (b(lin.r) << 24) | (b(lin.g) << 16) | (b(lin.b) << 8) | b(srgb_bg.a);
}

bool WantsAmbientOcclusion(const PipelineFrameInput& input) {
  return !input.editor_fast_mode && input.settings.ssao_intensity > 0.001f &&
         !input.shaders.IsWebGlBackend() &&
         (bgfx::getCaps()->supported & BGFX_CAPS_COMPUTE) != 0;
}

void DispatchGtao(bgfx::ViewId trace_view, bgfx::ViewId denoise_view,
                  const PipelineFrameInput& input,
                  SharedPipelineTargets& targets, const glm::mat4& api_proj,
                  bgfx::TextureHandle normals) {
  bgfx::ProgramHandle p_trace = input.shaders.GetComputeProgram("cs_gtao");
  bgfx::ProgramHandle p_denoise =
      input.shaders.GetComputeProgram("cs_gtao_denoise");
  if (!bgfx::isValid(targets.gtao) || !bgfx::isValid(p_trace) ||
      !bgfx::isValid(p_denoise)) {
    return;
  }
  const ShaderUniforms& u = input.shaders.Uniforms();
  const uint32_t shift = targets.ao_full_res ? 0 : 1;
  const uint32_t gx = (std::max(1u, input.width >> shift) + 7) / 8;
  const uint32_t gy = (std::max(1u, input.height >> shift) + 7) / 8;
  const bool accumulates = input.enable_taa_velocity;
  const bool high = input.settings.high_quality_ao;

  bgfx::setViewName(trace_view, "GTAO");
  bgfx::setViewTransform(trace_view, &input.camera.view[0][0], &api_proj[0][0]);
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, false, input.camera.far_clip,
      BgfxSceneRenderer::UniformTier::kCameraOnly);
  const float params[4] = {
      high ? 3.0f : 2.0f, high ? 6.0f : 4.0f,
      bgfx::isValid(normals) ? 1.0f : 0.0f,
      accumulates ? static_cast<float>(input.frame_index % 64) : 0.0f};
  bgfx::setUniform(u.gtao_params, params);
  bgfx::setTexture(0, u.s_depth, targets.depth);
  bgfx::setTexture(
      1, u.s_gbuffer1,
      bgfx::isValid(normals) ? normals : input.resources.BlackTexture());
  bgfx::setImage(2, targets.gtao_raw, 0, bgfx::Access::Write,
                 bgfx::TextureFormat::R16F);
  bgfx::dispatch(trace_view, p_trace, gx, gy, 1);

  bgfx::setViewName(denoise_view, "GTAO Denoise");
  bgfx::setViewTransform(denoise_view, &input.camera.view[0][0],
                         &api_proj[0][0]);
  bgfx::setTexture(0, u.s_gtao_raw, targets.gtao_raw);
  bgfx::setTexture(1, u.s_depth, targets.depth);
  bgfx::setImage(2, targets.gtao, 0, bgfx::Access::Write,
                 bgfx::TextureFormat::R16F);
  bgfx::dispatch(denoise_view, p_denoise, gx, gy, 1);
}

void CreateMippedCopyTarget(uint32_t w, uint32_t h, bgfx::TextureHandle& tex,
                            bgfx::FrameBufferHandle& fb) {
  tex = bgfx::createTexture2D(
      static_cast<uint16_t>(w), static_cast<uint16_t>(h), true, 1,
      bgfx::TextureFormat::RGBA16F,
      BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
  bgfx::Attachment att;
  att.init(tex, bgfx::Access::Write, 0, 1, 0, BGFX_ATTACHMENT_AUTO_GEN_MIPS);
  fb = bgfx::createFrameBuffer(1, &att, false);
}

void CopyWithMips(bgfx::ViewId view, const char* name,
                  const PipelineFrameInput& input, bgfx::FrameBufferHandle dst,
                  bgfx::TextureHandle src) {
  bgfx::ProgramHandle prog =
      input.shaders.GetProgram("vs_fullscreen", "fs_copy");
  if (!bgfx::isValid(prog) || !bgfx::isValid(dst)) return;
  const bgfx::Caps* caps = bgfx::getCaps();
  const float clip[4] = {caps->homogeneousDepth ? 1.0f : 0.0f,
                         caps->homogeneousDepth ? 0.0f : 1.0f,
                         caps->originBottomLeft ? 1.0f : 0.0f, 1.0f};
  bgfx::setViewName(view, name);
  bgfx::setViewFrameBuffer(view, dst);
  bgfx::setViewRect(view, 0, 0, static_cast<uint16_t>(input.width),
                    static_cast<uint16_t>(input.height));
  bgfx::setUniform(input.shaders.Uniforms().clip_params, clip);
  bgfx::setTexture(0, input.shaders.Uniforms().s_color, src);
  bgfx::setVertexBuffer(0, input.resources.FullscreenVb());
  bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
  bgfx::submit(view, prog);
}

void DispatchClusteredLightCulling(bgfx::ViewId view,
                                   const PipelineFrameInput& input,
                                   SharedPipelineTargets& targets) {
  if (!bgfx::isValid(targets.cluster_grid) ||
      !bgfx::isValid(targets.cluster_indices)) {
    return;
  }
  if (input.scene.CurrentLighting().point_lights.empty()) {
    return;
  }
  bgfx::ProgramHandle cs = input.shaders.GetComputeProgram("cs_light_cull");
  if (!bgfx::isValid(cs)) return;

  input.scene.EnsureLightDataTexture();
  bgfx::TextureHandle ltex = input.scene.LightDataTexture();
  if (!bgfx::isValid(ltex)) return;

  const ShaderUniforms& u = input.shaders.Uniforms();
  bgfx::setViewName(view, "Clustered Light Cull");
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;
  const glm::mat4 api_proj = MakeRenderProjection(
      input.camera.projection, reverse_z, caps->homogeneousDepth);
  bgfx::setViewTransform(view, &input.camera.view[0][0], &api_proj[0][0]);
  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, true, std::min(input.camera.far_clip, 250.0f),
      BgfxSceneRenderer::UniformTier::kCameraOnly);
  bgfx::setTexture(0, u.s_light_data, ltex);
  bgfx::setImage(1, targets.cluster_grid, 0, bgfx::Access::Write,
                 bgfx::TextureFormat::RGBA16F);
  bgfx::setImage(2, targets.cluster_indices, 0, bgfx::Access::Write,
                 bgfx::TextureFormat::R16F);
  bgfx::dispatch(view, cs, 1, 1, 24);
}

void RenderPrepass(bgfx::ViewId view, const PipelineFrameInput& input,
                   const CulledRenderLists& lists,
                   SharedPipelineTargets& targets, const glm::mat4& api_proj,
                   uint32_t& draw_calls) {
  using Use = BgfxSceneRenderer::MaterialUse;
  if (!bgfx::isValid(targets.depth_vel_fb)) return;
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;

  bgfx::setViewName(view, "Z-Prepass");
  bgfx::setViewFrameBuffer(view, targets.depth_vel_fb);
  bgfx::setViewRect(view, 0, 0, static_cast<uint16_t>(input.width),
                    static_cast<uint16_t>(input.height));
  const uint16_t clear_flags = bgfx::isValid(targets.velocity)
                                   ? (BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH)
                                   : BGFX_CLEAR_DEPTH;
  bgfx::setViewClear(view, clear_flags, 0x00000000, reverse_z ? 0.0f : 1.0f, 0);
  bgfx::setViewTransform(view, &input.camera.view[0][0], &api_proj[0][0]);
  const uint32_t start_draws = draw_calls;

  bgfx::ProgramHandle p_static =
      input.shaders.GetProgram("vs_depth", "fs_depth");
  bgfx::ProgramHandle p_skinned =
      input.shaders.GetProgram("vs_depth_skinned", "fs_depth");
  bgfx::ProgramHandle p_inst =
      input.shaders.GetProgram("vs_depth_instanced", "fs_depth");
  bgfx::ProgramHandle p_masked =
      input.shaders.GetProgram("vs_depth", "fs_depth_masked");

  uint64_t base_state = BGFX_STATE_WRITE_Z |
                        (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                                   : BGFX_STATE_DEPTH_TEST_LEQUAL) |
                        BGFX_STATE_FRONT_CCW;
  if (bgfx::isValid(targets.velocity)) {
    base_state |= BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
  }

  if (!lists.depth_batches.empty() && bgfx::isValid(p_inst)) {
    for (const InstancedBatch& db : lists.depth_batches) {
      if (!db.mat) continue;
      uint64_t st = base_state;
      if (!db.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      input.scene.SubmitDepthBatch(view, p_inst, lists, db, st);
      ++draw_calls;
    }
    // Alpha-masked, skinned, and mirrored draws run individually.
    for (const InstancedBatch& batch : lists.opaque_batches) {
      if (!batch.mat || !batch.mat->alpha_masked) continue;
      uint64_t st = base_state;
      if (!batch.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      const bgfx::ProgramHandle prog =
          bgfx::isValid(p_masked) ? p_masked : p_static;
      for (uint32_t i = 0; i < batch.instance_count; ++i) {
        const glm::mat4& w = lists.batch_worlds[batch.instance_offset + i];
        glm::mat4 prev_w = w;
        prev_w[3] -= lists.batch_motions[batch.instance_offset + i];
        const glm::mat4 motion =
            (prev_w == w) ? glm::mat4(1.0f) : prev_w * glm::inverse(w);
        input.scene.SubmitRawDraw(view, prog, batch.mesh, batch.start_index,
                                  batch.index_count, w, &motion, *batch.mat, st,
                                  Use::kDepth);
        ++draw_calls;
      }
    }
    for (const DrawCommand& dc : lists.opaque_single) {
      if (!dc.mat) continue;
      bgfx::ProgramHandle prog =
          dc.bones && bgfx::isValid(p_skinned)
              ? p_skinned
              : (dc.mat->alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                                 : p_static);
      uint64_t st = base_state;
      if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      input.scene.SubmitDraw(view, prog, dc, st, BGFX_INVALID_HANDLE,
                             Use::kDepth);
      ++draw_calls;
    }
    if (draw_calls == start_draws) {
      bgfx::touch(view);
    }
    return;
  }

  for (const InstancedBatch& batch : lists.opaque_batches) {
    if (!batch.mat) continue;
    uint64_t st = base_state;
    if (!batch.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
    if (batch.mat->alpha_masked || !bgfx::isValid(p_inst)) {
      const bgfx::ProgramHandle prog =
          batch.mat->alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                             : p_static;
      for (uint32_t i = 0; i < batch.instance_count; ++i) {
        const glm::mat4& w = lists.batch_worlds[batch.instance_offset + i];
        glm::mat4 prev_w = w;
        prev_w[3] -= lists.batch_motions[batch.instance_offset + i];
        const glm::mat4 motion =
            (prev_w == w) ? glm::mat4(1.0f) : prev_w * glm::inverse(w);
        input.scene.SubmitRawDraw(view, prog, batch.mesh, batch.start_index,
                                  batch.index_count, w, &motion, *batch.mat, st,
                                  Use::kDepth);
        ++draw_calls;
      }
    } else {
      input.scene.SubmitInstancedBatch(view, p_inst, lists, batch, st,
                                       Use::kDepth);
      ++draw_calls;
    }
  }
  for (const DrawCommand& dc : lists.opaque_single) {
    if (!dc.mat) continue;
    bgfx::ProgramHandle prog =
        dc.bones && bgfx::isValid(p_skinned)
            ? p_skinned
            : (dc.mat->alpha_masked && bgfx::isValid(p_masked) ? p_masked
                                                               : p_static);
    uint64_t st = base_state;
    if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
    input.scene.SubmitDraw(view, prog, dc, st, BGFX_INVALID_HANDLE,
                           Use::kDepth);
    ++draw_calls;
  }
  if (draw_calls == start_draws) {
    bgfx::touch(view);
  }
}

void RenderSkyboxAndTransparents(
    bgfx::ViewId sky_view, bgfx::ViewId copy_view, bgfx::ViewId trans_view,
    bgfx::ViewId outline_view, const PipelineFrameInput& input,
    const CulledRenderLists& lists, SharedPipelineTargets& targets,
    const glm::mat4& api_proj, uint32_t& draw_calls,
    bgfx::TextureHandle sky_fog) {
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;
  const ShaderUniforms& u = input.shaders.Uniforms();

  // 1. Skybox pass (depth == far)
  if (input.camera.clear == 0 || input.camera.clear == 1) {
    bgfx::ProgramHandle p_sky =
        input.shaders.GetProgram("vs_skybox", "fs_skybox");
    if (bgfx::isValid(p_sky)) {
      bgfx::setViewName(sky_view, "Skybox");
      bgfx::setViewFrameBuffer(sky_view, targets.hdr_fb);
      bgfx::setViewRect(sky_view, 0, 0, static_cast<uint16_t>(input.width),
                        static_cast<uint16_t>(input.height));
      const glm::mat4 rot_view = glm::mat4(glm::mat3(input.camera.view));
      bgfx::setViewTransform(sky_view, &rot_view[0][0], &api_proj[0][0]);
      input.scene.SubmitSky(sky_view, p_sky, input.camera.background,
                            input.scene.HasSkyPanorama());
      ++draw_calls;
      bgfx::ProgramHandle p_fog =
          bgfx::isValid(sky_fog)
              ? input.shaders.GetProgram("vs_skybox", "fs_deferred_sky_fog")
              : bgfx::ProgramHandle(BGFX_INVALID_HANDLE);
      if (bgfx::isValid(p_fog)) {
        const float limits[4] = {
            std::clamp(input.settings.fog_max_opacity, 0.0f, 1.0f), 0.0f, 0.0f,
            0.0f};
        bgfx::setUniform(u.fog_limits, limits);
        bgfx::setTexture(0, u.s_volumetric_fog, sky_fog);
        bgfx::setVertexBuffer(0, input.resources.FullscreenVb());
        bgfx::setState(BGFX_STATE_WRITE_RGB |
                       (reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                                  : BGFX_STATE_DEPTH_TEST_LEQUAL) |
                       BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE,
                                             BGFX_STATE_BLEND_SRC_ALPHA));
        bgfx::submit(sky_view, p_fog);
        ++draw_calls;
      }
    }
  }

  if (input.is_main_view && input.invoke_hooks) {
    RenderContext ctx{
        input.settings,    input.camera,       input.settings.pipeline,
        input.width,       input.height,       targets.hdr_color.idx,
        targets.depth.idx, targets.hdr_fb.idx, nullptr};
    input.invoke_hooks(RenderPassEvent::kAfterSkybox, ctx);
  }

  // 2. Opaque color copy for screen-space refraction when transmissive draws
  // exist
  if (!lists.transmissive_draws.empty()) {
    if (!bgfx::isValid(targets.refraction_fb)) {
      CreateMippedCopyTarget(input.width, input.height, targets.refraction_copy,
                             targets.refraction_fb);
    }
    CopyWithMips(copy_view, "Refraction Copy", input, targets.refraction_fb,
                 targets.hdr_color);
  }

  // 3. Forward Transmissive, Transparent, Unlit-Transparent, Additive, 3D SDF
  // Text
  if (!lists.transmissive_draws.empty() || !lists.transparent_draws.empty() ||
      input.scene.HasFlames()) {
    bgfx::setViewName(trans_view, "Forward Transparents");
    bgfx::setViewFrameBuffer(trans_view, targets.hdr_fb);
    bgfx::setViewRect(trans_view, 0, 0, static_cast<uint16_t>(input.width),
                      static_cast<uint16_t>(input.height));
    bgfx::setViewTransform(trans_view, &input.camera.view[0][0],
                           &api_proj[0][0]);

    const bool use_clustered =
        !input.scene.CurrentLighting().point_lights.empty() &&
        bgfx::isValid(targets.cluster_grid) &&
        bgfx::isValid(targets.cluster_indices) &&
        !input.shaders.IsWebGlBackend();
    input.scene.BindFrameAndLightingUniforms(
        input.camera, input.settings, input.prev_view_proj, input.width,
        input.height, use_clustered, std::min(input.camera.far_clip, 250.0f));

    bgfx::ProgramHandle p_transmissive =
        input.shaders.GetProgram("vs_forward", "fs_forward_transmissive");
    bgfx::ProgramHandle p_transmissive_sk = input.shaders.GetProgram(
        "vs_forward_skinned", "fs_forward_transmissive");
    bgfx::ProgramHandle p_lit_trans =
        input.shaders.GetProgram("vs_forward", "fs_forward_transparent");
    bgfx::ProgramHandle p_lit_trans_sk = input.shaders.GetProgram(
        "vs_forward_skinned", "fs_forward_transparent");
    bgfx::ProgramHandle p_unlit_trans =
        input.shaders.GetProgram("vs_forward", "fs_unlit_transparent");
    bgfx::ProgramHandle p_unlit_add =
        input.shaders.GetProgram("vs_forward", "fs_unlit_additive");
    bgfx::ProgramHandle p_sdf =
        input.shaders.GetProgram("vs_forward", "fs_text_sdf");

    const uint64_t depth_test =
        reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL : BGFX_STATE_DEPTH_TEST_LEQUAL;

    auto bind_clusters = [&]() {
      if (use_clustered) {
        bgfx::setTexture(11, u.s_cluster_grid, targets.cluster_grid);
        bgfx::setTexture(12, u.s_cluster_indices, targets.cluster_indices);
        bgfx::setTexture(13, u.s_light_data, input.scene.LightDataTexture());
      }
    };

    for (const DrawCommand& dc : lists.transmissive_draws) {
      if (!dc.mat) continue;
      bgfx::ProgramHandle prog = dc.bones && bgfx::isValid(p_transmissive_sk)
                                     ? p_transmissive_sk
                                     : p_transmissive;
      uint64_t st = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                    BGFX_STATE_WRITE_Z | depth_test | BGFX_STATE_FRONT_CCW;
      if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      bind_clusters();
      input.scene.SubmitDraw(trans_view, prog, dc, st, targets.refraction_copy);
      ++draw_calls;
    }

    for (const DrawCommand& dc : lists.transparent_draws) {
      if (!dc.mat) continue;
      bgfx::ProgramHandle prog = BGFX_INVALID_HANDLE;
      uint64_t blend = BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE,
                                             BGFX_STATE_BLEND_INV_SRC_ALPHA);
      if (dc.mat->sdf_text) {
        prog = p_sdf;
      } else if (dc.mat->additive) {
        prog = p_unlit_add;
        blend =
            BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_ONE);
      } else if (dc.mat->unlit) {
        prog = p_unlit_trans;
      } else {
        prog = dc.bones && bgfx::isValid(p_lit_trans_sk) ? p_lit_trans_sk
                                                         : p_lit_trans;
        bind_clusters();
      }
      uint64_t st = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | depth_test |
                    blend | BGFX_STATE_FRONT_CCW;
      if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
      input.scene.SubmitDraw(trans_view, prog, dc, st);
      ++draw_calls;
    }
    draw_calls += input.scene.SubmitFlames(trans_view, input.camera);
  }

  // 4. Rendering-layer outline pass
  if (input.settings.outline_layers != 0 && !lists.outline_draws.empty()) {
    bgfx::ProgramHandle p_out =
        input.shaders.GetProgram("vs_forward", "fs_outline");
    bgfx::ProgramHandle p_out_sk =
        input.shaders.GetProgram("vs_forward_skinned", "fs_outline");
    if (bgfx::isValid(p_out)) {
      bgfx::setViewName(outline_view, "Outlines");
      bgfx::setViewFrameBuffer(outline_view, targets.hdr_fb);
      bgfx::setViewRect(outline_view, 0, 0, static_cast<uint16_t>(input.width),
                        static_cast<uint16_t>(input.height));
      bgfx::setViewTransform(outline_view, &input.camera.view[0][0],
                             &api_proj[0][0]);
      const float ocol[4] = {
          input.settings.outline_color.r, input.settings.outline_color.g,
          input.settings.outline_color.b, input.settings.outline_color.a};
      const uint64_t depth_test = reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL
                                            : BGFX_STATE_DEPTH_TEST_LEQUAL;
      for (const DrawCommand& dc : lists.outline_draws) {
        if (!dc.world || !dc.mat) continue;
        bgfx::ProgramHandle prog =
            dc.bones && bgfx::isValid(p_out_sk) ? p_out_sk : p_out;
        const float inflate =
            1.0f +
            std::clamp(input.settings.outline_width, 1.0f, 16.0f) * 0.008f;
        const glm::mat4 inflated_world =
            (*dc.world) * glm::scale(glm::mat4(1.0f), glm::vec3(inflate));
        DrawCommand inflated = dc;
        inflated.world = &inflated_world;
        bgfx::setUniform(u.outline_color, ocol);
        input.scene.SubmitDraw(outline_view, prog, inflated,
                               BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                                   depth_test | BGFX_STATE_CULL_CW |
                                   BGFX_STATE_FRONT_CCW);
        ++draw_calls;
      }
    }
  }

  if (input.is_main_view && input.invoke_hooks) {
    RenderContext ctx{
        input.settings,    input.camera,       input.settings.pipeline,
        input.width,       input.height,       targets.hdr_color.idx,
        targets.depth.idx, targets.hdr_fb.idx, nullptr};
    input.invoke_hooks(RenderPassEvent::kAfterTransparents, ctx);
  }
}

}  // namespace pipeline_helpers

}  // namespace Mercury::gfx
