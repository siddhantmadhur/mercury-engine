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

// Automatically discovered room/zone reflection probe from static scene BVH.
struct AutoReflectionProbe {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 bounds_min = glm::vec3(-5.0f);
  glm::vec3 bounds_max = glm::vec3(5.0f);
  float blend_distance = 1.5f;
};

// Baked 3D Directional L1 Spherical Harmonics multi-bounce irradiance +
// sky-visibility + architectural crevice AO + 3D volumetric sun-visibility
// grid + auto-discovered room reflection probes.
//
// Packed on the GPU into:
//   1. One RGBA16F 3D texture of dimensions (nx, ny, nz * 4):
//        slab 0: sh_r = (L0_r, L1x_r, L1y_r, L1z_r) in lux
//        slab 1: sh_g = (L0_g, L1x_g, L1y_g, L1z_g) in lux
//        slab 2: sh_b = (L0_b, L1x_b, L1y_b, L1z_b) in lux
//        slab 3: meta = (sky_vis, sun_vis, crevice_ao, valid)
//   2. One compact R8 3D texture (sun_nx, sun_ny, sun_nz) for 3D volumetric
//      sun light shafts (god rays) through windows and archways.
struct GIGridData {
  uint32_t nx = 0;
  uint32_t ny = 0;
  uint32_t nz = 0;
  glm::vec3 bounds_min = glm::vec3(0.0f);
  glm::vec3 bounds_max = glm::vec3(0.0f);
  uint64_t scene_hash = 0;

  // Flat arrays of size nx * ny * nz (indexed as (z * ny + y) * nx + x).
  std::vector<glm::vec4> sh_r;
  std::vector<glm::vec4> sh_g;
  std::vector<glm::vec4> sh_b;
  std::vector<glm::vec4> meta;  // (sky_vis, sun_vis, crevice_ao, valid)

  // Compact R8 3D direct-sun visibility volume for volumetric shafts.
  uint32_t sun_nx = 0;
  uint32_t sun_ny = 0;
  uint32_t sun_nz = 0;
  std::vector<uint8_t> sun_volume;

  // Automatically placed interior/atrium parallax-corrected reflection probes.
  std::vector<AutoReflectionProbe> auto_probes;

  bool Valid() const {
    const size_t n = size_t(nx) * ny * nz;
    return n > 0 && sh_r.size() == n && sh_g.size() == n && sh_b.size() == n &&
           meta.size() == n;
  }

  bool HasSunVolume() const {
    const size_t n = size_t(sun_nx) * sun_ny * sun_nz;
    return n > 0 && sun_volume.size() == n;
  }

  // Convenience accessor returning L0 irradiance + sky visibility for a probe.
  glm::vec4 ProbeL0Sky(size_t idx) const {
    return glm::vec4(sh_r[idx].x, sh_g[idx].x, sh_b[idx].x, meta[idx].x);
  }
};

struct GIBakeSettings {
  uint32_t max_probes_per_axis = 44;
  uint32_t min_probes_per_axis = 8;
  uint32_t rays_per_probe = 128;
  int bounces = 3;
  uint32_t max_sun_vol_per_axis = 96;
  uint32_t max_auto_probes = 8;
};

// Computes a stable hash of the scene's static geometry and sun/light setup
// so cached .mgi files invalidate automatically when geometry or lights change.
uint64_t ComputeGISceneHash(GameScene& scene);

// Bakes a multi-bounce 3D Directional L1 SH irradiance + sky-visibility +
// architectural crevice AO + volumetric sun-visibility grid + auto-placed
// room reflection probes from the scene's static meshes and lights.
// Uses Intel Embree 4 when available, falling back to JoltPhysics's BVH.
bool BakeSceneGI(GameScene& scene, const GIBakeSettings& settings,
                 GIGridData* out, std::string* error = nullptr);

// Binary .mgi v4 serialization (compact, cross-platform including WebGL2).
bool SaveGIGrid(const std::string& path, const GIGridData& grid,
                std::string* error = nullptr);
bool LoadGIGrid(const std::string& path, GIGridData* out,
                std::string* error = nullptr);

}  // namespace Mercury

#endif  // MERCURY_LIGHTING_GI_BAKER_H
