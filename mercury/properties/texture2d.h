// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by smadhur on 4/25/2026.
//

#ifndef MERCURYENGINE_TEXTURE2D_H
#define MERCURYENGINE_TEXTURE2D_H

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "glm/vec4.hpp"

namespace Mercury {

// Loads an SVG (rasterized via nanosvg) or cooked KTX2 texture into newly
// malloc'd RGBA8 pixels. Free the result with std::free().
uint8_t* LoadImageFile(const std::string& path, int* width, int* height,
                       int* channels, int desired_channels,
                       const std::filesystem::path& project_root = {});

// GPU texture formats supported by cooked KTX2 blobs.
enum class CookedTextureFormat : uint8_t {
  kUnknown = 0,
  kRGBA8,
  kBGRA8,
  kR8,
  kRG8,
  kRGBA16F,
  kBC1,
  kBC3,
  kBC4,
  kBC5,
  kBC6H,
  kBC7,
  kETC2,
  kETC2A1,
  kETC2A,
  kASTC4x4,
  kASTC5x5,
  kASTC6x6,
  kASTC8x8,
};

struct Ktx2MipLevel {
  uint32_t width = 0;
  uint32_t height = 0;
  size_t offset = 0;
  size_t size = 0;
};

class Texture2D {
 public:
  Texture2D();  // Creates a blank white texture
  Texture2D(const std::string& file_path, int depth = 4);
  Texture2D(const Texture2D&) = delete;
  Texture2D& operator=(const Texture2D&) = delete;

  ~Texture2D();

  // Loads a cooked KTX2 GPU texture blob (BC7/ASTC/ETC2/RGBA8 + mipmaps,
  // uncompressed or Zstd/ZLIB supercompressed).
  static std::shared_ptr<Texture2D> LoadCookedKtx2(
      std::span<const uint8_t> data, std::string* error = nullptr);
  static std::shared_ptr<Texture2D> LoadCookedKtx2File(
      const std::string& file_path, std::string* error = nullptr,
      const std::filesystem::path& project_root = {});

  const uint8_t* GetData() const { return raw_data; }
  int GetWidth() const { return x; }
  int GetHeight() const { return y; }

  bool IsCooked() const {
    return cooked_format_ != CookedTextureFormat::kUnknown;
  }
  CookedTextureFormat GetCookedFormat() const { return cooked_format_; }
  bool IsSrgb() const { return srgb_; }
  uint32_t GetMipCount() const {
    return static_cast<uint32_t>(mip_levels_.size());
  }
  const std::vector<Ktx2MipLevel>& GetMipLevels() const { return mip_levels_; }
  std::span<const uint8_t> GetCookedMipData() const { return cooked_mip_data_; }
  std::span<const uint8_t> GetMipData(uint32_t level) const;

  // Uploads cooked KTX2 mip chain (or RGBA8 raw_data) directly into bgfx.
  // Returns bgfx::TextureHandle::idx (or kInvalidBgfxHandle = UINT16_MAX if
  // invalid or bgfx is not initialized).
  static constexpr uint16_t kInvalidBgfxHandle = UINT16_MAX;
  uint16_t CreateBgfxTexture(uint64_t sampler_flags = 0) const;

  std::string GetPath() const;

  void SetAtlasUV(glm::vec4);

  glm::vec4 GetAtlasUV() const { return atlas_uv_; }

  bool IsValid() const {
    return (raw_data && x > 0 && y > 0) ||
           (IsCooked() && x > 0 && y > 0 && !cooked_mip_data_.empty());
  }
  bool IsDirty() const { return dirty_; }
  void ClearDirty() { dirty_ = false; }

 private:
  uint8_t* raw_data = nullptr;
  // Zero until an image loads, so a failed load reads as an empty texture.
  int x = 0, y = 0, channels = 0;
  std::string path_;

  CookedTextureFormat cooked_format_ = CookedTextureFormat::kUnknown;
  bool srgb_ = true;
  std::vector<Ktx2MipLevel> mip_levels_;
  std::vector<uint8_t> cooked_mip_data_;

  glm::vec4 atlas_uv_{0.0f};
  bool dirty_ = true;
};
}  // namespace Mercury

#endif  // MERCURYENGINE_TEXTURE2D_H
