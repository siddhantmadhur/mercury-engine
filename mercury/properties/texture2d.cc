// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/25/2026.
//

#include "texture2d.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "debugger/debugger.h"
#include "os/filesystem.h"
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/src/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>

#include "nanosvg/src/nanosvgrast.h"

namespace Mercury {

namespace {

bool IsSvg(const std::string& path) {
  if (path.size() < 4) return false;
  std::string ext = path.substr(path.size() - 4);
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext == ".svg";
}

// Rasterizes an SVG so its longer side has at least kSvgSize pixels (icons
// are small; this keeps them sharp when scaled up).
stbi_uc* RasterizeSvg(std::vector<uint8_t> text, int* width, int* height,
                      int* channels) {
  constexpr float kSvgSize = 128.0f;
  text.push_back(0);
  NSVGimage* image =
      nsvgParse(reinterpret_cast<char*>(text.data()), "px", 96.0f);
  if (!image) return nullptr;
  if (image->width <= 0 || image->height <= 0) {
    nsvgDelete(image);
    return nullptr;
  }
  // The file chooses its own size ("width=60000", "1e10", "inf", "1e-39"),
  // so bound both the scale and the output dimensions safely in double before
  // converting to int.
  constexpr double kMaxSvgSide = 8192.0;
  constexpr double kMaxSvgScale = 1024.0;
  constexpr double kMinSvgSide = 1e-3;
  const double img_w = static_cast<double>(image->width);
  const double img_h = static_cast<double>(image->height);
  const double longest = std::max(img_w, img_h);
  if (!std::isfinite(img_w) || !std::isfinite(img_h) ||
      !std::isfinite(longest) || longest < kMinSvgSide) {
    nsvgDelete(image);
    return nullptr;
  }
  const double scale_d =
      std::min({std::max(1.0, static_cast<double>(kSvgSize) / longest),
                kMaxSvgSide / longest, kMaxSvgScale});
  const double wf = std::ceil(img_w * scale_d);
  const double hf = std::ceil(img_h * scale_d);
  if (!std::isfinite(scale_d) || scale_d <= 0.0 || !std::isfinite(wf) ||
      !std::isfinite(hf)) {
    nsvgDelete(image);
    return nullptr;
  }
  const float scale = static_cast<float>(scale_d);
  const int w = static_cast<int>(std::clamp(wf, 1.0, kMaxSvgSide));
  const int h = static_cast<int>(std::clamp(hf, 1.0, kMaxSvgSide));
  // stbi_image_free() is free(), so allocate with malloc.
  auto* pixels =
      static_cast<stbi_uc*>(std::malloc(static_cast<size_t>(w) * h * 4));
  if (!pixels) {
    nsvgDelete(image);
    return nullptr;
  }
  NSVGrasterizer* rasterizer = nsvgCreateRasterizer();
  if (!rasterizer) {
    std::free(pixels);
    nsvgDelete(image);
    return nullptr;
  }
  nsvgRasterize(rasterizer, image, 0, 0, scale, pixels, w, h, w * 4);
  nsvgDeleteRasterizer(rasterizer);
  nsvgDelete(image);
  *width = w;
  *height = h;
  if (channels) *channels = 4;
  return pixels;
}

}  // namespace

stbi_uc* LoadImageFile(const std::string& path, int* width, int* height,
                       int* channels, int desired_channels) {
  auto data = os::ReadBytes(path);
  if (!data || data->empty() || data->size() > INT32_MAX) return nullptr;
  if (IsSvg(path)) {
    // Always RGBA; callers here ask for 4 channels.
    return RasterizeSvg(std::move(*data), width, height, channels);
  }
  return stbi_load_from_memory(data->data(), static_cast<int>(data->size()),
                               width, height, channels, desired_channels);
}

Texture2D::Texture2D() {
  x = 1;
  y = 1;
  channels = 4;
  raw_data = (stbi_uc*)malloc(4);
  if (raw_data) memset(raw_data, 255, 4);
}

Texture2D::Texture2D(const std::string& file_path, int depth) {
  this->path_ = file_path;
  raw_data = LoadImageFile(file_path, &x, &y, &channels, depth);
  if (raw_data) {
    PDebug::log("Loaded image: {} [{}x{} - {}]", file_path, x, y, channels);
  } else {
    PDebug::error("Could not load image: {}", file_path);
  }
}

std::string Texture2D::GetPath() const { return this->path_; }
void Texture2D::SetAtlasUV(glm::vec4 atlas_uv) {
  this->atlas_uv_ = atlas_uv;
  dirty_ = true;
}

Texture2D::~Texture2D() {
  if (raw_data) {
    stbi_image_free(raw_data);
    raw_data = nullptr;
  }
}
}  // namespace Mercury
