// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_VIEWS_H
#define MERCURY_APPLICATION_BGFX_VIEWS_H

#include <bgfx/bgfx.h>

#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <vector>

namespace Mercury::gfx {

// BGFX ViewId allocation map (0..255). Views execute in ascending ViewId order
// (unless remapped via setViewOrder for RenderHooks pass injection).
namespace Views {
constexpr bgfx::ViewId kLocalShadowBase = 0;    // 0..15  (4x4 shadow tiles)
constexpr bgfx::ViewId kProbeShadowBase = 16;   // 16..19 (4 cascades)
constexpr bgfx::ViewId kProbeCaptureBase = 20;  // 20..25 (6 cubemap faces)
constexpr bgfx::ViewId kProbeSkyBase = 26;      // 26..31 (sky behind each face)
constexpr bgfx::ViewId kIblBase = 32;           // 32..87 (see IblViews)
constexpr bgfx::ViewId kReflectionStore = 88;   // 88 (blit prefilter -> array)
constexpr bgfx::ViewId kFrameBase = 89;      // 89..239, handed out per camera
constexpr bgfx::ViewId kHookViewBase = 240;  // 240..255 (RenderHooks slots)
constexpr uint16_t kMaxHookViews = 16;
}  // namespace Views

// Offsets from the base view of an image-based light build. The WebGL2 path
// renders one cube face per view; the compute path uses the first of each.
namespace IblViews {
constexpr uint16_t kBrdfLut = 0;
constexpr uint16_t kSkyEquirect = 1;
constexpr uint16_t kEquirect = 7;
constexpr uint16_t kSourceMips = 13;
constexpr uint16_t kIrradiance = 14;
constexpr uint16_t kPrefilter = 20;  // kIblPrefilterMips * 6 faces
}  // namespace IblViews

// Roughness levels in a prefiltered cube: mip = roughness * (levels - 1).
// common.sh samples with the same scale (IBL_MAX_LOD).
constexpr uint8_t kIblPrefilterMips = 6;
static_assert(Views::kIblBase + IblViews::kPrefilter + kIblPrefilterMips * 6 <=
              Views::kReflectionStore);

// Converts a Mercury [0, 1] standard-Z projection matrix to either Reverse-Z
// [0, 1] (Metal/Vulkan) or WebGL2 [-1, 1].
inline glm::mat4 MakeRenderProjection(const glm::mat4& proj, bool reverse_z,
                                      bool homogeneous_depth) {
  glm::mat4 out = proj;
  if (homogeneous_depth) {
    // Map [0, 1] -> [-1, 1]: z' = 2*z - w
    for (int col = 0; col < 4; ++col) {
      out[col][2] = 2.0f * proj[col][2] - proj[col][3];
    }
  } else if (reverse_z) {
    // Map [0, 1] -> [1, 0]: z' = w - z
    for (int col = 0; col < 4; ++col) {
      out[col][2] = proj[col][3] - proj[col][2];
    }
  }
  return out;
}

inline glm::vec3 SrgbToLinear(const glm::vec3& c) {
  auto chan = [](float v) {
    v = v < 0.0f ? 0.0f : v;
    return v <= 0.04045f ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
  };
  return {chan(c.r), chan(c.g), chan(c.b)};
}

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_VIEWS_H
