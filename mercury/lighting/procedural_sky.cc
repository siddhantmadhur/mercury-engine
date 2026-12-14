// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "lighting/procedural_sky.h"

#include <algorithm>
#include <cmath>
#include <glm/gtc/constants.hpp>

#include "algorithms/parallel_for.h"

namespace Mercury {

namespace {

constexpr float kPi = 3.14159265358979323846f;

// Rayleigh phase function: (3 / 16pi) * (1 + cos^2(theta))
float RayleighPhase(float cos_theta) {
  return (3.0f / (16.0f * kPi)) * (1.0f + cos_theta * cos_theta);
}

// Cornette-Shanks / Henyey-Greenstein Mie phase function with anisotropy g.
float MiePhase(float cos_theta, float g) {
  const float g2 = g * g;
  const float denom =
      std::pow(std::max(1e-4f, 1.0f + g2 - 2.0f * g * cos_theta), 1.5f);
  return (1.0f / (4.0f * kPi)) * ((1.0f - g2) / denom);
}

// Analytical optical air mass approximation (Kasten & Young 1989) for zenith
// angle cosine `cos_zenith` >= 0.
float AirMass(float cos_zenith) {
  const float cz = std::clamp(cos_zenith, 0.0f, 1.0f);
  const float zenith_deg = std::acos(cz) * (180.0f / kPi);
  return 1.0f /
         (cz + 0.50572f *
                   std::pow(std::max(0.1f, 96.07995f - zenith_deg), -1.6364f));
}

// Evaluates physical Rayleigh + Mie single-scattering sky radiance for view
// direction `dir` (normalized) and direction toward the sun `to_sun`.
glm::vec3 EvalSkyRadiance(const glm::vec3& dir, const glm::vec3& to_sun,
                          const glm::vec3& sun_tint, float turbidity,
                          const glm::vec3& ground_albedo,
                          bool include_sun_disk) {
  // Standard sea-level Rayleigh scattering coefficients (scaled for clean
  // normalized optical depth at zenith) and Mie scattering coefficients.
  const glm::vec3 beta_r(0.055f, 0.130f, 0.285f);
  const float mie_scale =
      std::clamp((turbidity - 1.0f) * 0.025f, 0.008f, 0.25f);
  const glm::vec3 beta_m(mie_scale * 1.15f, mie_scale * 1.05f,
                         mie_scale * 0.95f);

  const float sun_elev = std::max(to_sun.y, -0.15f);
  const float sun_vis = std::clamp((sun_elev + 0.08f) / 0.16f, 0.0f, 1.0f);
  const float m_sun = AirMass(std::max(to_sun.y, 0.01f));

  // Sun transmittance through atmosphere (produces natural golden/orange
  // sunlight at low elevation and crisp white-gold daylight at high elevation).
  const glm::vec3 tau_sun = (beta_r + beta_m * 1.11f) * m_sun;
  const glm::vec3 sun_trans(std::exp(-tau_sun.r), std::exp(-tau_sun.g),
                            std::exp(-tau_sun.b));
  const glm::vec3 sun_irradiance = sun_tint * sun_trans * (12.0f * sun_vis);

  // Above horizon: analytical single scattering along view ray.
  if (dir.y >= 0.0f) {
    const float cos_theta = glm::dot(dir, to_sun);
    const float m_view = AirMass(std::max(dir.y, 0.008f));
    const glm::vec3 tau_view = (beta_r + beta_m * 1.11f) * m_view;
    const glm::vec3 view_trans(std::exp(-tau_view.r), std::exp(-tau_view.g),
                               std::exp(-tau_view.b));

    // In-scattered radiance integrated along the view path.
    const glm::vec3 scatter =
        beta_r * RayleighPhase(cos_theta) + beta_m * MiePhase(cos_theta, 0.78f);
    const glm::vec3 extinction = glm::max(beta_r + beta_m, glm::vec3(1e-4f));
    glm::vec3 sky = (scatter / extinction) * (glm::vec3(1.0f) - view_trans) *
                    sun_irradiance;

    // Subtle multi-scattering ambient fill so zenith and twilight never crush
    // to pure black.
    const float zenith_t = std::pow(std::clamp(dir.y, 0.0f, 1.0f), 0.5f);
    const glm::vec3 multi_scatter =
        glm::mix(glm::vec3(0.45f, 0.55f, 0.72f), glm::vec3(0.14f, 0.28f, 0.62f),
                 zenith_t) *
        (0.35f + 0.65f * sun_vis) * sun_tint;
    sky += multi_scatter * 0.45f;

    // Physical solar disk + tight atmospheric aureole for the visible skybox
    // dome. Omitted when generating the IBL cubemap because the scene's
    // directional sun light already supplies direct sun specular highlights.
    if (include_sun_disk && sun_vis > 0.0f) {
      const float cos_disk = std::cos(glm::radians(0.55f));
      const float cos_halo = std::cos(glm::radians(2.2f));
      if (cos_theta > cos_halo) {
        const float disk_t = std::clamp(
            (cos_theta - cos_halo) / (cos_disk - cos_halo), 0.0f, 1.0f);
        const float disk = disk_t * disk_t * (3.0f - 2.0f * disk_t);
        const float core = cos_theta >= cos_disk ? 1.0f : disk * 0.25f;
        sky += sun_tint * sun_trans * view_trans * (38.0f * core * sun_vis);
      }
    }

    return glm::max(sky, glm::vec3(0.0f));
  }

  // Below horizon: sunlit ground hemisphere smoothly blended into horizon haze.
  const float horizon_blend = std::exp(dir.y * 12.0f);
  const glm::vec3 horizon_dir = glm::normalize(glm::vec3(dir.x, 0.005f, dir.z));
  const glm::vec3 horizon_col =
      EvalSkyRadiance(horizon_dir, to_sun, sun_tint, turbidity, ground_albedo,
                      include_sun_disk);
  const glm::vec3 ground_lit =
      ground_albedo *
      (sun_irradiance * std::max(to_sun.y, 0.05f) * 0.14f +
       glm::vec3(0.18f, 0.22f, 0.28f) * (0.25f + 0.75f * sun_vis));
  return glm::max(glm::mix(ground_lit, horizon_col, horizon_blend),
                  glm::vec3(0.0f));
}

}  // namespace

ProceduralSkyImage BuildProceduralSkyEquirect(
    const ProceduralSkyParams& params) {
  ProceduralSkyImage img;
  img.width = std::clamp(params.width, 64u, 2048u);
  img.height = std::clamp(params.height, 32u, 1024u);
  img.rgb.resize(size_t(img.width) * img.height * 3);

  const glm::vec3 sun_dir = glm::length(params.sun_direction) < 1e-4f
                                ? glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f))
                                : glm::normalize(params.sun_direction);
  const glm::vec3 to_sun = -sun_dir;
  const glm::vec3 sun_tint = glm::max(params.sun_color, glm::vec3(0.01f));
  const float max_c = std::max({sun_tint.r, sun_tint.g, sun_tint.b, 1e-4f});
  const glm::vec3 norm_tint = sun_tint / max_c;

  ParallelFor(img.height, [&](size_t y) {
    // Filament's EquirectangularToCubemap maps v=0 to zenith (+Y), v=1 to
    // nadir (-Y), and u in [0, 1] around azimuth phi in [-pi, +pi].
    const float v =
        (static_cast<float>(y) + 0.5f) / static_cast<float>(img.height);
    const float theta = v * kPi;
    const float sin_theta = std::sin(theta);
    const float cos_theta = std::cos(theta);
    for (uint32_t x = 0; x < img.width; x++) {
      const float u =
          (static_cast<float>(x) + 0.5f) / static_cast<float>(img.width);
      const float phi = (u - 0.5f) * 2.0f * kPi;
      const glm::vec3 dir(sin_theta * std::cos(phi), cos_theta,
                          sin_theta * std::sin(phi));
      const glm::vec3 col =
          EvalSkyRadiance(dir, to_sun, norm_tint, params.turbidity,
                          params.ground_albedo, params.include_sun_disk);
      const size_t idx = (y * img.width + x) * 3;
      img.rgb[idx + 0] = col.r;
      img.rgb[idx + 1] = col.g;
      img.rgb[idx + 2] = col.b;
    }
  });

  return img;
}

}  // namespace Mercury
