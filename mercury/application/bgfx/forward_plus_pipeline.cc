// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/forward_plus_pipeline.h"

#include <algorithm>

#include "application/bgfx/bgfx_views.h"

namespace Mercury::gfx {

bool ForwardPlusPipeline::Init(BgfxShaderLibrary& /*shaders*/,
                               BgfxResourceCache& /*resources*/) {
  return true;
}

void ForwardPlusPipeline::Shutdown() { shared_.Destroy(); }

PipelineOutput ForwardPlusPipeline::Execute(const PipelineFrameInput& input) {
  PipelineOutput out;
  if (input.width == 0 || input.height == 0) return out;

  const bgfx::Caps* caps = bgfx::getCaps();
  const bool reverse_z = !caps->homogeneousDepth;
  const bool is_webgl = input.shaders.IsWebGlBackend();
  const bool has_compute =
      !is_webgl && ((caps->supported & BGFX_CAPS_COMPUTE) != 0);

  const bool need_ao = pipeline_helpers::WantsAmbientOcclusion(input);
  shared_.Ensure(input.width, input.height, input.enable_taa_velocity,
                 has_compute, need_ao, input.settings.high_quality_ao);
  input.scene.SetScreenLight(0.0f);
  input.scene.SetTemporal(
      -input.taa_jitter_ndc,  // the projection divides by -z

      input.enable_taa_velocity ? static_cast<float>(input.frame_index % 64)
                                : 0.0f);

  glm::mat4 base_proj = MakeRenderProjection(input.camera.projection, reverse_z,
                                             caps->homogeneousDepth);
  if (input.enable_taa_velocity) {
    base_proj[2][0] += input.taa_jitter_ndc.x;
    base_proj[2][1] += input.taa_jitter_ndc.y;
  }

  CulledRenderLists lists = input.scene.BuildRenderLists(
      input.camera, input.camera.culling_mask, false, !is_webgl);
  out.culled_draws = lists.culled_count;
  out.instanced_batches = static_cast<uint32_t>(lists.opaque_batches.size());

  const bgfx::ViewId base = input.base_view;
  const bool run_prepass =
      input.enable_taa_velocity || (!is_webgl && !input.editor_fast_mode);

  // 1. Optional Reverse-Z Z-Prepass (+ Velocity when TAA is enabled)
  if (run_prepass) {
    input.scene.BindFrameAndLightingUniforms(
        input.camera, input.settings, input.prev_view_proj, input.width,
        input.height, false, input.camera.far_clip);
    pipeline_helpers::RenderPrepass(base + 0, input, lists, shared_, base_proj,
                                    out.draw_calls);
  }

  if (need_ao && run_prepass) {
    pipeline_helpers::DispatchGtao(static_cast<bgfx::ViewId>(base + 1),
                                   static_cast<bgfx::ViewId>(base + 2), input,
                                   shared_, base_proj, BGFX_INVALID_HANDLE);
  }

  // 2. Compute 3D Clustered Light Culling (desktop)
  const bool has_point_lights =
      !input.scene.CurrentLighting().point_lights.empty();
  const bool use_clustered = has_compute && has_point_lights &&
                             bgfx::isValid(shared_.cluster_grid) &&
                             bgfx::isValid(shared_.cluster_indices);
  if (use_clustered) {
    pipeline_helpers::DispatchClusteredLightCulling(
        static_cast<bgfx::ViewId>(base + 3), input, shared_);
  }

  // 3. Single-Pass Forward+ Opaque & Alpha-Masked PBR + Unlit Opaques
  const bgfx::ViewId fwd_view = static_cast<bgfx::ViewId>(base + 4);
  bgfx::setViewName(fwd_view, "Forward+ Opaque");
  bgfx::setViewFrameBuffer(fwd_view, shared_.hdr_fb);
  bgfx::setViewRect(fwd_view, 0, 0, static_cast<uint16_t>(input.width),
                    static_cast<uint16_t>(input.height));
  const uint16_t clear_flags =
      run_prepass ? BGFX_CLEAR_COLOR : (BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH);
  bgfx::setViewClear(
      fwd_view, clear_flags,
      pipeline_helpers::PackLinearClearColor(input.camera.background),
      reverse_z ? 0.0f : 1.0f, 0);
  bgfx::setViewTransform(fwd_view, &input.camera.view[0][0], &base_proj[0][0]);
  const uint32_t fwd_start_draws = out.draw_calls;

  input.scene.BindFrameAndLightingUniforms(
      input.camera, input.settings, input.prev_view_proj, input.width,
      input.height, use_clustered, std::min(input.camera.far_clip, 250.0f));

  const ShaderUniforms& u = input.shaders.Uniforms();
  bgfx::ProgramHandle p_fwd =
      input.shaders.GetProgram("vs_forward", "fs_forward_pbr");
  bgfx::ProgramHandle p_fwd_sk =
      input.shaders.GetProgram("vs_forward_skinned", "fs_forward_pbr");
  bgfx::ProgramHandle p_fwd_inst =
      input.shaders.GetProgram("vs_forward_instanced", "fs_forward_pbr");
  bgfx::ProgramHandle p_fwd_masked =
      input.shaders.GetProgram("vs_forward", "fs_forward_masked");
  bgfx::ProgramHandle p_unlit =
      input.shaders.GetProgram("vs_forward", "fs_unlit");

  const uint64_t depth_test =
      reverse_z ? BGFX_STATE_DEPTH_TEST_GEQUAL : BGFX_STATE_DEPTH_TEST_LEQUAL;
  const uint64_t opaque_state = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                                BGFX_STATE_WRITE_Z | depth_test |
                                BGFX_STATE_FRONT_CCW;

  auto bind_clusters = [&]() {
    if (!is_webgl) {
      bgfx::setTexture(15, u.s_gtao,
                       bgfx::isValid(shared_.gtao)
                           ? shared_.gtao
                           : input.resources.WhiteTexture());
    }
    if (use_clustered) {
      bgfx::setTexture(11, u.s_cluster_grid, shared_.cluster_grid);
      bgfx::setTexture(12, u.s_cluster_indices, shared_.cluster_indices);
      bgfx::setTexture(13, u.s_light_data, input.scene.LightDataTexture());
    } else if (!is_webgl) {
      bgfx::setTexture(11, u.s_cluster_grid, input.resources.BlackTexture());
      bgfx::setTexture(12, u.s_cluster_indices, input.resources.BlackTexture());
      bgfx::setTexture(13, u.s_light_data, input.resources.BlackTexture());
    }
  };

  for (const InstancedBatch& b : lists.opaque_batches) {
    if (!b.mat) continue;
    uint64_t st = opaque_state;
    if (!b.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
    if (b.mat->unlit) {
      for (uint32_t k = 0; k < b.instance_count; ++k) {
        const glm::mat4& w = lists.batch_worlds[b.instance_offset + k];
        input.scene.SubmitRawDraw(fwd_view, p_unlit, b.mesh, b.start_index,
                                  b.index_count, w, nullptr, *b.mat, st);
        ++out.draw_calls;
      }
      continue;
    }
    if (b.mat->alpha_masked || !bgfx::isValid(p_fwd_inst)) {
      const bgfx::ProgramHandle prog =
          b.mat->alpha_masked && bgfx::isValid(p_fwd_masked) ? p_fwd_masked
                                                             : p_fwd;
      for (uint32_t k = 0; k < b.instance_count; ++k) {
        const glm::mat4& w = lists.batch_worlds[b.instance_offset + k];
        bind_clusters();
        input.scene.SubmitRawDraw(fwd_view, prog, b.mesh, b.start_index,
                                  b.index_count, w, nullptr, *b.mat, st);
        ++out.draw_calls;
      }
    } else {
      bind_clusters();
      input.scene.SubmitInstancedBatch(fwd_view, p_fwd_inst, lists, b, st);
      ++out.draw_calls;
    }
  }

  for (const DrawCommand& dc : lists.opaque_single) {
    if (!dc.mat) continue;
    uint64_t st = opaque_state;
    if (!dc.mat->double_sided) st |= BGFX_STATE_CULL_CCW;
    if (dc.mat->unlit) {
      input.scene.SubmitDraw(fwd_view, p_unlit, dc, st);
      ++out.draw_calls;
      continue;
    }
    bgfx::ProgramHandle prog =
        dc.bones && bgfx::isValid(p_fwd_sk)
            ? p_fwd_sk
            : (dc.mat->alpha_masked && bgfx::isValid(p_fwd_masked)
                   ? p_fwd_masked
                   : p_fwd);
    bind_clusters();
    input.scene.SubmitDraw(fwd_view, prog, dc, st);
    ++out.draw_calls;
  }
  if (out.draw_calls == fwd_start_draws) {
    bgfx::touch(fwd_view);
  }

  if (input.is_main_view && input.invoke_hooks) {
    RenderContext ctx{
        input.settings,    input.camera,       input.settings.pipeline,
        input.width,       input.height,       shared_.hdr_color.idx,
        shared_.depth.idx, shared_.hdr_fb.idx, nullptr};
    input.invoke_hooks(RenderPassEvent::kAfterOpaque, ctx);
  }

  // 4. Skybox + Refraction Copy + Forward Transparents + Outlines
  pipeline_helpers::RenderSkyboxAndTransparents(
      static_cast<bgfx::ViewId>(base + 5), static_cast<bgfx::ViewId>(base + 6),
      static_cast<bgfx::ViewId>(base + 7), static_cast<bgfx::ViewId>(base + 8),
      input, lists, shared_, base_proj, out.draw_calls);

  out.hdr_color = shared_.hdr_color;
  out.depth = shared_.depth;
  out.velocity = shared_.velocity;
  out.hdr_fb = shared_.hdr_fb;
  return out;
}

}  // namespace Mercury::gfx
