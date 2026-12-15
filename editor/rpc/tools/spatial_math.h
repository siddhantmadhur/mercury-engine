// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_EDITOR_RPC_TOOLS_SPATIAL_MATH_H
#define MERCURY_EDITOR_RPC_TOOLS_SPATIAL_MATH_H

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

#include <glm/glm.hpp>

namespace Mercury::rpc {

struct RayBoxHit {
  float t = 0.0f;
  // Local outward face normal at the entry point: one axis set to +/-1.
  glm::vec3 normal = glm::vec3(0.0f);
};

// Slab test in local box space against [min, max].
inline std::optional<RayBoxHit> RayBox(glm::vec3 origin, glm::vec3 direction,
                                       glm::vec3 min, glm::vec3 max) {
  float t_min = -std::numeric_limits<float>::max();
  float t_max = std::numeric_limits<float>::max();
  glm::vec3 normal(0.0f);
  for (int i = 0; i < 3; i++) {
    if (std::abs(direction[i]) < 1e-9f) {
      if (origin[i] < min[i] || origin[i] > max[i]) return std::nullopt;
      continue;
    }
    float t_near = (min[i] - origin[i]) / direction[i];
    float t_far = (max[i] - origin[i]) / direction[i];
    float face = -1.0f;
    if (t_near > t_far) {
      std::swap(t_near, t_far);
      face = 1.0f;
    }
    if (t_near > t_min) {
      t_min = t_near;
      normal = glm::vec3(0.0f);
      normal[i] = face;
    }
    t_max = std::min(t_max, t_far);
    if (t_min > t_max) return std::nullopt;
  }
  return RayBoxHit{std::max(t_min, 0.0f), normal};
}

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_SPATIAL_MATH_H
