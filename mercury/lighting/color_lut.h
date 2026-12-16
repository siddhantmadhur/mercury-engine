// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_LIGHTING_COLOR_LUT_H
#define MERCURY_LIGHTING_COLOR_LUT_H

#include <cstdint>
#include <glm/glm.hpp>
#include <string>
#include <vector>

namespace Mercury {

// Parsed Adobe .cube 3D color grading LUT (size^3 RGB entries in [0, 1]).
// Indexed in Filament's ColorGrading::Builder::customLut order (R varies
// fastest, then G, then B — matching the standard .cube specification).
struct ColorLut3D {
  uint8_t dimension = 0;
  std::vector<glm::vec3> data;

  bool Valid() const {
    const size_t n = size_t(dimension) * dimension * dimension;
    return dimension >= 2 && dimension <= 64 && data.size() == n;
  }
};

// Loads an Adobe .cube 3D LUT from disk. Returns false on invalid/missing file.
bool LoadCubeLut(const std::string& path, ColorLut3D* out,
                 std::string* error = nullptr);

// Parses Adobe .cube text directly (useful for unit tests and in-memory LUTs).
bool ParseCubeLut(const std::string& text, ColorLut3D* out,
                  std::string* error = nullptr);

}  // namespace Mercury

#endif  // MERCURY_LIGHTING_COLOR_LUT_H
