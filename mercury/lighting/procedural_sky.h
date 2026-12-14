// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_LIGHTING_PROCEDURAL_SKY_H
#define MERCURY_LIGHTING_PROCEDURAL_SKY_H

#include <cstdint>
#include <glm/glm.hpp>
#include <vector>

namespace Mercury {

struct ProceduralSkyParams {
  // Direction the sunlight travels (same convention as
  // SceneLighting::direction, pointing from the sun toward the ground).
  glm::vec3 sun_direction = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f));
  // Linear sun tint color.
  glm::vec3 sun_color = glm::vec3(1.0f, 0.96f, 0.90f);
  // Atmospheric haziness / turbidity [1.5 = crisp alpine, 2.5 = clear day,
  // 5.0 = hazy/golden hour].
  float turbidity = 2.4f;
  // Ground hemisphere reflectance color (linear).
  glm::vec3 ground_albedo = glm::vec3(0.18f, 0.16f, 0.14f);
  // Render the HDR solar disk + aureole. Keep enabled for the visible skybox
  // dome and disable for IBL prefiltering so the directional sun light is not
  // double-counted as an overly bright specular reflection.
  bool include_sun_disk = true;
  uint32_t width = 512;
  uint32_t height = 256;
};

struct ProceduralSkyImage {
  uint32_t width = 0;
  uint32_t height = 0;
  // Linear HDR RGB floats (width * height * 3), top-to-bottom equirectangular
  // matching Filament's EquirectangularToCubemap convention.
  std::vector<float> rgb;
};

// Generates a physically grounded Rayleigh + Mie single-scattering HDR sky
// panorama aligned directly with `params.sun_direction`. Cross-platform (runs
// identically on Metal, Vulkan, and WebGL2 via Filament's IBL prefilter).
ProceduralSkyImage BuildProceduralSkyEquirect(
    const ProceduralSkyParams& params);

}  // namespace Mercury

#endif  // MERCURY_LIGHTING_PROCEDURAL_SKY_H
