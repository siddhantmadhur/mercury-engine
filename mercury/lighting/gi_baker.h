// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_LIGHTING_GI_BAKER_H
#define MERCURY_LIGHTING_GI_BAKER_H

#include <array>
#include <atomic>
#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vector>

namespace Mercury {

class GameScene;
struct SceneLighting;

/**
 * @brief Where a reflection cubemap is captured, and the box its image is
 * projected on
 */
struct GIReflectionProbe {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 box_min = glm::vec3(0.0f);
  glm::vec3 box_max = glm::vec3(0.0f);
  // Brightness of the baked light where the cubemap is captured, for a surface
  // facing +x, -x, +y, -y, +z, -z. Reflections are scaled by how much brighter
  // or darker the shaded point is.
  std::array<float, 6> luminance{};
};

/**
 * @brief Baked light of a scene's still geometry: sky, bounces and emissive
 * surfaces
 *
 * Probes sit in bricks of 4x4x4. Bricks double in size from level to level:
 * small ones fill rooms, large ones the open air. Neighbors share their border
 * probes, so the light is continuous and one trilinear fetch never leaves a
 * brick. An index with one entry per smallest brick finds the brick around a
 * point.
 *
 * Each probe is an ambient cube (McTaggart 2004): the light falling on a
 * surface facing each of the six axes. A probe next to or inside a wall
 * stores, per direction, the light of the room that side of the wall faces, so
 * light does not leak through.
 */
struct GIVolumeData {
  static constexpr int kBrickProbes = 64;  // 4 x 4 x 4
  static constexpr int kNoReflection = 31;

  glm::vec3 origin = glm::vec3(0.0f);  // corner of cell (0, 0, 0)
  float spacing = 1.0f;                // between probes of the smallest bricks
  glm::ivec3 cells = glm::ivec3(0);    // smallest bricks along each axis
  uint32_t brick_count = 0;
  uint64_t scene_hash = 0;

  // Per cell: brick (bits 0-18), level (19-21), the two reflection probes that
  // see it best (22-26, 27-31; kNoReflection for none).
  std::vector<uint32_t> index;
  // brick_count * 64 probes * 6 faces of half floats (rgba). rgb = irradiance
  // over pi, in the renderer's exposed units; a = how much of the sky shows.
  std::vector<uint16_t> texels;
  std::vector<GIReflectionProbe> reflections;

  float CellSize() const { return spacing * 3.0f; }
  bool Valid() const;

  /**
   * @brief Light on a surface at `position` facing `normal`, as the shaders
   * compute it: rgb = irradiance over pi, a = sky visibility
   */
  glm::vec4 Sample(const glm::vec3& position, const glm::vec3& normal) const;
};

/**
 * @brief The light arriving from outside the scene: a panorama, or two colors
 */
struct GISky {
  int width = 0;
  int height = 0;
  // Linear radiance, top to bottom, +X in the middle and +Z to its right. Empty
  // for a sky blended from `ground` to `zenith`.
  std::vector<glm::vec3> panorama;
  float scale = 1.0f;  // to exposed units
  glm::vec3 zenith = glm::vec3(0.0f);
  glm::vec3 ground = glm::vec3(0.0f);

  glm::vec3 Radiance(const glm::vec3& direction) const;
};

struct GIBakeSettings {
  float min_spacing = 0.5f;  // meters between probes in the finest bricks
  uint32_t max_bricks = 10000;
  uint32_t max_cells = 1250000;
  // Each probe gets at least this many rays, and more while the whole bake
  // stays below the budget.
  uint32_t rays_per_probe = 512;
  double ray_budget = 1.6e8;
  int bounces = 4;
  int max_reflections = 16;
  // Probes are fitted to light traced at points on the surfaces: how many per
  // square of the probes' spacing, and how many rays for each.
  float fit_density = 6.0f;
  int fit_rays = 256;
  // Worker threads; 0 uses every core.
  uint32_t threads = 0;
};

/**
 * @brief A scene's triangles, materials and lights, copied out so that they can
 * be baked on another thread while the game runs
 */
class GIBakeScene {
 public:
  GIBakeScene();
  ~GIBakeScene();
  GIBakeScene(GIBakeScene&&) noexcept;
  GIBakeScene& operator=(GIBakeScene&&) noexcept;

  static GIBakeScene Collect(GameScene& scene, GISky sky);

  // Replaces the lights and the sky and keeps the geometry. Not while baking.
  void Relight(const SceneLighting& lights, GISky sky);

  size_t TriangleCount() const;

  /**
   * @brief Traces the light. Uses Intel Embree when the engine is built with
   * it, Jolt's ray caster otherwise. Stops early, returning false, once
   * `cancel` is set
   */
  bool Bake(const GIBakeSettings& settings, GIVolumeData* out,
            std::string* error = nullptr,
            const std::atomic<bool>* cancel = nullptr) const;

  struct Data;

 private:
  std::unique_ptr<Data> data_;
};

// Changes when the still geometry, the lights or the sky do, so cached bakes
// are not reused for a scene they do not fit.
uint64_t ComputeGISceneHash(GameScene& scene);

bool BakeSceneGI(GameScene& scene, const GISky& sky,
                 const GIBakeSettings& settings, GIVolumeData* out,
                 std::string* error = nullptr);

// The .mgi file: compressed, and the same on every platform.
bool SaveGIVolume(const std::string& path, const GIVolumeData& volume,
                  std::string* error = nullptr);
bool LoadGIVolume(const std::string& path, GIVolumeData* out,
                  std::string* error = nullptr);

}  // namespace Mercury

#endif  // MERCURY_LIGHTING_GI_BAKER_H
