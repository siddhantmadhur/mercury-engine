// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_FORWARD_PLUS_PIPELINE_H
#define MERCURY_APPLICATION_BGFX_FORWARD_PLUS_PIPELINE_H

#include <cstdint>

#include "application/bgfx/render_pipeline.h"

namespace Mercury::gfx {

// Cross-platform Unity URP Forward+ pipeline.
// Uses compute 3D clustered light culling (+ optional Reverse-Z Z-Prepass)
// on desktop (Metal/Vulkan/D3D11/D3D12/GL4.3) and automatically compiles
// down to UBO direct light lists on WebGL2 (ESSL 3.00).
class ForwardPlusPipeline final : public IRenderPipeline {
 public:
  static constexpr uint16_t kViewCount = 9;

  RenderPipelineType Type() const override {
    return RenderPipelineType::kForwardPlus;
  }
  bool Init(BgfxShaderLibrary& shaders, BgfxResourceCache& resources) override;
  void Shutdown() override;
  PipelineOutput Execute(const PipelineFrameInput& input) override;

 private:
  SharedPipelineTargets shared_;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_FORWARD_PLUS_PIPELINE_H
