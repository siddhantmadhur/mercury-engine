// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "lighting/color_lut.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <string_view>

#include "os/filesystem.h"

namespace Mercury {

namespace {

std::string Trim(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) b++;
  size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) e--;
  return std::string(sv.substr(b, e - b));
}

}  // namespace

bool ParseCubeLut(const std::string& text, ColorLut3D* out,
                  std::string* error) {
  if (!out) return false;
  std::istringstream iss(text);
  std::string line;
  uint32_t dim = 0;
  glm::vec3 domain_min(0.0f);
  glm::vec3 domain_max(1.0f);
  std::vector<glm::vec3> values;

  while (std::getline(iss, line)) {
    const size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    const std::string trimmed = Trim(line);
    if (trimmed.empty()) continue;

    std::istringstream ls(trimmed);
    std::string token;
    ls >> token;
    if (token == "TITLE" || token == "LUT_1D_SIZE") {
      if (token == "LUT_1D_SIZE") {
        if (error) *error = "1D .cube LUTs are not supported; use LUT_3D_SIZE";
        return false;
      }
      continue;
    }
    if (token == "LUT_3D_SIZE") {
      int parsed_dim = 0;
      if (!(ls >> parsed_dim) || parsed_dim < 2 || parsed_dim > 64) {
        if (error) *error = "invalid LUT_3D_SIZE (must be 2..64)";
        return false;
      }
      dim = static_cast<uint32_t>(parsed_dim);
      values.reserve(size_t(dim) * dim * dim);
      continue;
    }
    if (token == "DOMAIN_MIN") {
      ls >> domain_min.r >> domain_min.g >> domain_min.b;
      continue;
    }
    if (token == "DOMAIN_MAX") {
      ls >> domain_max.r >> domain_max.g >> domain_max.b;
      continue;
    }

    // Otherwise expect an RGB float triple.
    std::istringstream rgb_stream(trimmed);
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (rgb_stream >> r >> g >> b) {
      if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
        if (error) *error = "non-finite RGB entry in .cube LUT";
        return false;
      }
      values.emplace_back(std::clamp(r, 0.0f, 1.0f), std::clamp(g, 0.0f, 1.0f),
                          std::clamp(b, 0.0f, 1.0f));
    }
  }

  if (dim < 2 || dim > 64) {
    if (error) *error = "missing or invalid LUT_3D_SIZE";
    return false;
  }
  const size_t expected = size_t(dim) * dim * dim;
  if (values.size() != expected) {
    if (error) {
      *error = "LUT_3D_SIZE entry count mismatch (expected " +
               std::to_string(expected) + ", got " +
               std::to_string(values.size()) + ")";
    }
    return false;
  }
  (void)domain_min;
  (void)domain_max;

  out->dimension = static_cast<uint8_t>(dim);
  out->data = std::move(values);
  return true;
}

bool LoadCubeLut(const std::string& path, ColorLut3D* out, std::string* error) {
  if (!out || path.empty()) return false;
  const auto bytes = os::ReadBytes(path);
  if (!bytes || bytes->empty()) {
    if (error) *error = "could not read LUT file: " + path;
    return false;
  }
  std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  return ParseCubeLut(text, out, error);
}

}  // namespace Mercury
