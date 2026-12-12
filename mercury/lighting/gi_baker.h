// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_LIGHTING_GI_BAKER_H
#define MERCURY_LIGHTING_GI_BAKER_H

#include <cstdint>
#include <glm/glm.hpp>
#include <string>
#include <vector>

namespace Mercury {

class GameScene;

// Baked 3D indirect-bounce irradiance + sky-visibility probe grid.
// Stored in physical Filament irradiance units (lux) in a single RGBA16F 3D
// texture (rgb = multi-bounce irradiance, a = raytraced sky visibility [0..1])
// so lit_*.mat pays only one 3D texture lookup per pixel on Metal, Vulkan,
// and WebGL2.
struct GIGridData {
  uint32_t nx = 0;
  uint32_t ny = 0;
  uint32_t nz = 0;
  glm::vec3 bounds_min = glm::vec3(0.0f);
  glm::vec3 bounds_max = glm::vec3(0.0f);
  uint64_t scene_hash = 0;

  // Flat array of size nx * ny * nz (indexed as (z * ny + y) * nx + x).
  // rgb = multi-bounce indirect irradiance (lux), a = sky visibility [0..1].
  std::vector<glm::vec4> probes;

  bool Valid() const {
    const size_t n = size_t(nx) * ny * nz;
    return n > 0 && probes.size() == n;
  }
};

struct GIBakeSettings {
  uint32_t max_probes_per_axis = 24;
  uint32_t min_probes_per_axis = 6;
  uint32_t rays_per_probe = 64;
  int bounces = 2;
};

// Computes a stable hash of the scene's static geometry and sun/light setup
// so cached .mgi files invalidate automatically when geometry or sun changes.
uint64_t ComputeGISceneHash(GameScene& scene);

// Bakes a multi-bounce 3D SH irradiance + sky-visibility probe grid from the
// scene's static meshes and lights. Uses Intel Embree 4 when available,
// falling back to JoltPhysics's BVH raytracer otherwise.
bool BakeSceneGI(GameScene& scene, const GIBakeSettings& settings,
                 GIGridData* out, std::string* error = nullptr);

// Binary .mgi serialization (compact, cross-platform including WebGL2).
bool SaveGIGrid(const std::string& path, const GIGridData& grid,
                std::string* error = nullptr);
bool LoadGIGrid(const std::string& path, GIGridData* out,
                std::string* error = nullptr);

}  // namespace Mercury

#endif  // MERCURY_LIGHTING_GI_BAKER_H
