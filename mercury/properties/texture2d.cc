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
#include <limits>

#include <bgfx/bgfx.h>
#include <zlib.h>
#include <zstd.h>

#include "debugger/debugger.h"
#include "os/filesystem.h"
#include "project/cooked_asset.h"
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/src/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include <cstdlib>
#include <string>

#include "nanosvg/src/nanosvgrast.h"

namespace Mercury {

namespace {

bool IsSvg(const std::string& path) {
  if (path.size() < 4) return false;
  std::string ext = path.substr(path.size() - 4);
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return ext == ".svg";
}

// Rasterizes an SVG so its longer side has at least kSvgSize pixels (icons
// are small; this keeps them sharp when scaled up).
uint8_t* RasterizeSvg(std::vector<uint8_t> text, int* width, int* height,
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
  auto* pixels =
      static_cast<uint8_t*>(std::malloc(static_cast<size_t>(w) * h * 4));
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

uint8_t* LoadImageFile(const std::string& path, int* width, int* height,
                       int* channels, int /*desired_channels*/,
                       const std::filesystem::path& project_root) {
  if (IsSvg(path)) {
    auto data = os::ReadBytes(path);
    if (!data || data->empty() || data->size() > INT32_MAX) return nullptr;
    return RasterizeSvg(std::move(*data), width, height, channels);
  }
  auto tex = Texture2D::LoadCookedKtx2File(path, nullptr, project_root);
  if (!tex || !tex->GetData() || tex->GetWidth() <= 0 ||
      tex->GetHeight() <= 0) {
    return nullptr;
  }
  const size_t nbytes =
      static_cast<size_t>(tex->GetWidth()) * tex->GetHeight() * 4;
  auto* pixels = static_cast<uint8_t*>(std::malloc(nbytes));
  if (!pixels) return nullptr;
  std::memcpy(pixels, tex->GetData(), nbytes);
  if (width) *width = tex->GetWidth();
  if (height) *height = tex->GetHeight();
  if (channels) *channels = 4;
  return pixels;
}

Texture2D::Texture2D() {
  x = 1;
  y = 1;
  channels = 4;
  raw_data = static_cast<uint8_t*>(std::malloc(4));
  if (raw_data) std::memset(raw_data, 255, 4);
}

Texture2D::Texture2D(const std::string& file_path, int depth) {
  this->path_ = file_path;
  if (IsSvg(file_path)) {
    raw_data = LoadImageFile(file_path, &x, &y, &channels, depth);
  } else if (auto cooked = LoadCookedKtx2File(file_path)) {
    x = cooked->x;
    y = cooked->y;
    channels = cooked->channels;
    cooked_format_ = cooked->cooked_format_;
    srgb_ = cooked->srgb_;
    mip_levels_ = std::move(cooked->mip_levels_);
    cooked_mip_data_ = std::move(cooked->cooked_mip_data_);
    raw_data = cooked->raw_data;
    cooked->raw_data = nullptr;
    dirty_ = true;
  }
  if (IsValid()) {
    PDebug::log("Loaded image: {} [{}x{} - {}]", file_path, x, y, channels);
  } else {
    PDebug::error("Could not load cooked texture: {}", file_path);
  }
}

std::string Texture2D::GetPath() const { return this->path_; }
void Texture2D::SetAtlasUV(glm::vec4 atlas_uv) {
  this->atlas_uv_ = atlas_uv;
  dirty_ = true;
}

Texture2D::~Texture2D() {
  if (raw_data) {
    std::free(raw_data);
    raw_data = nullptr;
  }
}

namespace {

constexpr uint8_t kKtx2Magic[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                    0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};

struct Ktx2FormatInfo {
  CookedTextureFormat format = CookedTextureFormat::kUnknown;
  bgfx::TextureFormat::Enum bgfx_format = bgfx::TextureFormat::Unknown;
  bool srgb = false;
  uint32_t block_width = 1;
  uint32_t block_height = 1;
  uint32_t block_bytes = 0;
};

// Maps Khronos Vulkan VkFormat values from a KTX2 header to Mercury/bgfx format
// metadata.
Ktx2FormatInfo LookupVkFormat(uint32_t vk_format) {
  using F = CookedTextureFormat;
  using B = bgfx::TextureFormat;
  switch (vk_format) {
    case 9:  // VK_FORMAT_R8_UNORM
      return {F::kR8, B::R8, false, 1, 1, 1};
    case 16:  // VK_FORMAT_R8G8_UNORM
      return {F::kRG8, B::RG8, false, 1, 1, 2};
    case 37:  // VK_FORMAT_R8G8B8A8_UNORM
      return {F::kRGBA8, B::RGBA8, false, 1, 1, 4};
    case 43:  // VK_FORMAT_R8G8B8A8_SRGB
      return {F::kRGBA8, B::RGBA8, true, 1, 1, 4};
    case 44:  // VK_FORMAT_B8G8R8A8_UNORM
      return {F::kBGRA8, B::BGRA8, false, 1, 1, 4};
    case 50:  // VK_FORMAT_B8G8R8A8_SRGB
      return {F::kBGRA8, B::BGRA8, true, 1, 1, 4};
    case 97:  // VK_FORMAT_R16G16B16A16_SFLOAT
      return {F::kRGBA16F, B::RGBA16F, false, 1, 1, 8};
    case 131:  // VK_FORMAT_BC1_RGB_UNORM_BLOCK
    case 133:  // VK_FORMAT_BC1_RGBA_UNORM_BLOCK
      return {F::kBC1, B::BC1, false, 4, 4, 8};
    case 132:  // VK_FORMAT_BC1_RGB_SRGB_BLOCK
    case 134:  // VK_FORMAT_BC1_RGBA_SRGB_BLOCK
      return {F::kBC1, B::BC1, true, 4, 4, 8};
    case 137:  // VK_FORMAT_BC3_UNORM_BLOCK
      return {F::kBC3, B::BC3, false, 4, 4, 16};
    case 138:  // VK_FORMAT_BC3_SRGB_BLOCK
      return {F::kBC3, B::BC3, true, 4, 4, 16};
    case 139:  // VK_FORMAT_BC4_UNORM_BLOCK
      return {F::kBC4, B::BC4, false, 4, 4, 8};
    case 141:  // VK_FORMAT_BC5_UNORM_BLOCK
      return {F::kBC5, B::BC5, false, 4, 4, 16};
    case 143:  // VK_FORMAT_BC6H_UFLOAT_BLOCK
      return {F::kBC6H, B::BC6H, false, 4, 4, 16};
    case 145:  // VK_FORMAT_BC7_UNORM_BLOCK
      return {F::kBC7, B::BC7, false, 4, 4, 16};
    case 146:  // VK_FORMAT_BC7_SRGB_BLOCK
      return {F::kBC7, B::BC7, true, 4, 4, 16};
    case 147:  // VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK
      return {F::kETC2, B::ETC2, false, 4, 4, 8};
    case 148:  // VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK
      return {F::kETC2, B::ETC2, true, 4, 4, 8};
    case 149:  // VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK
      return {F::kETC2A1, B::ETC2A1, false, 4, 4, 8};
    case 150:  // VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK
      return {F::kETC2A1, B::ETC2A1, true, 4, 4, 8};
    case 151:  // VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK
      return {F::kETC2A, B::ETC2A, false, 4, 4, 16};
    case 152:  // VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK
      return {F::kETC2A, B::ETC2A, true, 4, 4, 16};
    case 157:  // VK_FORMAT_ASTC_4x4_UNORM_BLOCK
      return {F::kASTC4x4, B::ASTC4x4, false, 4, 4, 16};
    case 158:  // VK_FORMAT_ASTC_4x4_SRGB_BLOCK
      return {F::kASTC4x4, B::ASTC4x4, true, 4, 4, 16};
    case 161:  // VK_FORMAT_ASTC_5x5_UNORM_BLOCK
      return {F::kASTC5x5, B::ASTC5x5, false, 5, 5, 16};
    case 162:  // VK_FORMAT_ASTC_5x5_SRGB_BLOCK
      return {F::kASTC5x5, B::ASTC5x5, true, 5, 5, 16};
    case 165:  // VK_FORMAT_ASTC_6x6_UNORM_BLOCK
      return {F::kASTC6x6, B::ASTC6x6, false, 6, 6, 16};
    case 166:  // VK_FORMAT_ASTC_6x6_SRGB_BLOCK
      return {F::kASTC6x6, B::ASTC6x6, true, 6, 6, 16};
    case 171:  // VK_FORMAT_ASTC_8x8_UNORM_BLOCK
      return {F::kASTC8x8, B::ASTC8x8, false, 8, 8, 16};
    case 172:  // VK_FORMAT_ASTC_8x8_SRGB_BLOCK
      return {F::kASTC8x8, B::ASTC8x8, true, 8, 8, 16};
    default:
      return {};
  }
}

bgfx::TextureFormat::Enum ToBgfxFormat(CookedTextureFormat fmt) {
  switch (fmt) {
    case CookedTextureFormat::kR8:
      return bgfx::TextureFormat::R8;
    case CookedTextureFormat::kRG8:
      return bgfx::TextureFormat::RG8;
    case CookedTextureFormat::kRGBA8:
      return bgfx::TextureFormat::RGBA8;
    case CookedTextureFormat::kBGRA8:
      return bgfx::TextureFormat::BGRA8;
    case CookedTextureFormat::kRGBA16F:
      return bgfx::TextureFormat::RGBA16F;
    case CookedTextureFormat::kBC1:
      return bgfx::TextureFormat::BC1;
    case CookedTextureFormat::kBC3:
      return bgfx::TextureFormat::BC3;
    case CookedTextureFormat::kBC4:
      return bgfx::TextureFormat::BC4;
    case CookedTextureFormat::kBC5:
      return bgfx::TextureFormat::BC5;
    case CookedTextureFormat::kBC6H:
      return bgfx::TextureFormat::BC6H;
    case CookedTextureFormat::kBC7:
      return bgfx::TextureFormat::BC7;
    case CookedTextureFormat::kETC2:
      return bgfx::TextureFormat::ETC2;
    case CookedTextureFormat::kETC2A1:
      return bgfx::TextureFormat::ETC2A1;
    case CookedTextureFormat::kETC2A:
      return bgfx::TextureFormat::ETC2A;
    case CookedTextureFormat::kASTC4x4:
      return bgfx::TextureFormat::ASTC4x4;
    case CookedTextureFormat::kASTC5x5:
      return bgfx::TextureFormat::ASTC5x5;
    case CookedTextureFormat::kASTC6x6:
      return bgfx::TextureFormat::ASTC6x6;
    case CookedTextureFormat::kASTC8x8:
      return bgfx::TextureFormat::ASTC8x8;
    case CookedTextureFormat::kUnknown:
      return bgfx::TextureFormat::Unknown;
  }
  return bgfx::TextureFormat::Unknown;
}

uint32_t ReadLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadLe64(const uint8_t* p) {
  return static_cast<uint64_t>(ReadLe32(p)) |
         (static_cast<uint64_t>(ReadLe32(p + 4)) << 32);
}

uint64_t ExpectedMipByteSize(uint32_t w, uint32_t h,
                             const Ktx2FormatInfo& info) {
  const uint64_t bx =
      (static_cast<uint64_t>(w) + info.block_width - 1) / info.block_width;
  const uint64_t by =
      (static_cast<uint64_t>(h) + info.block_height - 1) / info.block_height;
  return bx * by * info.block_bytes;
}

}  // namespace

std::shared_ptr<Texture2D> Texture2D::LoadCookedKtx2(
    std::span<const uint8_t> data, std::string* error) {
  auto fail = [&](std::string msg) -> std::shared_ptr<Texture2D> {
    if (error) *error = std::move(msg);
    return nullptr;
  };

  constexpr size_t kKtx2HeaderSize = 80;
  constexpr size_t kLevelIndexEntrySize = 24;
  constexpr uint32_t kMaxSide = 16384;
  constexpr uint64_t kMaxTotalDecodedBytes = 256ULL * 1024ULL * 1024ULL;

  if (data.size() < kKtx2HeaderSize) {
    return fail("KTX2 buffer too small for header");
  }
  if (std::memcmp(data.data(), kKtx2Magic, sizeof(kKtx2Magic)) != 0) {
    return fail("invalid KTX2 magic identifier");
  }

  const uint32_t vk_format = ReadLe32(data.data() + 12);
  const uint32_t pixel_width = ReadLe32(data.data() + 20);
  const uint32_t pixel_height = ReadLe32(data.data() + 24);
  const uint32_t pixel_depth = ReadLe32(data.data() + 28);
  const uint32_t layer_count = ReadLe32(data.data() + 32);
  const uint32_t face_count = ReadLe32(data.data() + 36);
  const uint32_t raw_level_count = ReadLe32(data.data() + 40);
  const uint32_t supercompression = ReadLe32(data.data() + 44);

  if (pixel_width == 0 || pixel_height == 0 || pixel_width > kMaxSide ||
      pixel_height > kMaxSide) {
    return fail("KTX2 dimensions out of supported range");
  }
  if (pixel_depth > 1 || layer_count > 1 || face_count != 1) {
    return fail("KTX2 Texture2D only supports single-layer 2D textures");
  }

  const Ktx2FormatInfo fmt = LookupVkFormat(vk_format);
  if (fmt.format == CookedTextureFormat::kUnknown) {
    return fail("unsupported KTX2 vkFormat: " + std::to_string(vk_format));
  }

  // Supercompression schemes: 0 = None, 2 = Zstd, 3 = ZLIB.
  if (supercompression != 0 && supercompression != 2 && supercompression != 3) {
    return fail("unsupported KTX2 supercompression scheme: " +
                std::to_string(supercompression));
  }

  const uint32_t level_count = std::max<uint32_t>(1, raw_level_count);
  if (level_count > 16) {
    return fail("KTX2 mip level count exceeds maximum");
  }

  const size_t level_index_end =
      kKtx2HeaderSize + static_cast<size_t>(level_count) * kLevelIndexEntrySize;
  if (level_index_end > data.size()) {
    return fail("KTX2 buffer truncated in level index");
  }

  std::vector<Ktx2MipLevel> levels;
  levels.reserve(level_count);
  uint64_t total_decoded = 0;

  struct RawLevel {
    uint32_t w, h;
    uint64_t src_offset, src_length, uncompressed_length;
  };
  std::vector<RawLevel> raw_levels;
  raw_levels.reserve(level_count);

  for (uint32_t mip = 0; mip < level_count; ++mip) {
    const uint8_t* entry =
        data.data() + kKtx2HeaderSize + mip * kLevelIndexEntrySize;
    const uint64_t byte_offset = ReadLe64(entry);
    const uint64_t byte_length = ReadLe64(entry + 8);
    const uint64_t uncompressed_length = ReadLe64(entry + 16);

    const uint32_t mw = std::max<uint32_t>(1, pixel_width >> mip);
    const uint32_t mh = std::max<uint32_t>(1, pixel_height >> mip);
    const uint64_t expected_size = ExpectedMipByteSize(mw, mh, fmt);

    if (byte_offset > data.size() || byte_length > data.size() - byte_offset) {
      return fail("KTX2 mip level byte range out of bounds");
    }
    if (uncompressed_length != expected_size) {
      return fail("KTX2 mip level uncompressed length mismatch");
    }
    if (supercompression == 0 && byte_length != uncompressed_length) {
      return fail("KTX2 uncompressed mip byteLength != uncompressedByteLength");
    }
    if (total_decoded > kMaxTotalDecodedBytes - uncompressed_length) {
      return fail("KTX2 total decoded texture size exceeds limit");
    }

    levels.push_back(Ktx2MipLevel{mw, mh, static_cast<size_t>(total_decoded),
                                  static_cast<size_t>(uncompressed_length)});
    raw_levels.push_back(
        RawLevel{mw, mh, byte_offset, byte_length, uncompressed_length});
    total_decoded += uncompressed_length;
  }

  std::vector<uint8_t> decoded(static_cast<size_t>(total_decoded));
  for (uint32_t mip = 0; mip < level_count; ++mip) {
    const RawLevel& rl = raw_levels[mip];
    const Ktx2MipLevel& ml = levels[mip];
    const uint8_t* src = data.data() + rl.src_offset;
    uint8_t* dst = decoded.data() + ml.offset;

    if (supercompression == 0) {
      if (rl.src_length > 0) {
        std::memcpy(dst, src, static_cast<size_t>(rl.src_length));
      }
    } else if (supercompression == 2) {
      const size_t res = ZSTD_decompress(dst, ml.size, src,
                                         static_cast<size_t>(rl.src_length));
      if (ZSTD_isError(res) || res != ml.size) {
        return fail("KTX2 Zstd decompression failed for mip level " +
                    std::to_string(mip));
      }
    } else if (supercompression == 3) {
      uLongf dest_len = static_cast<uLongf>(ml.size);
      const int zres =
          uncompress(dst, &dest_len, src, static_cast<uLong>(rl.src_length));
      if (zres != Z_OK || dest_len != ml.size) {
        return fail("KTX2 ZLIB decompression failed for mip level " +
                    std::to_string(mip));
      }
    }
  }

  auto tex = std::make_shared<Texture2D>();
  if (tex->raw_data) {
    std::free(tex->raw_data);
    tex->raw_data = nullptr;
  }
  tex->x = static_cast<int>(pixel_width);
  tex->y = static_cast<int>(pixel_height);
  tex->channels = (fmt.format == CookedTextureFormat::kRGBA8 ||
                   fmt.format == CookedTextureFormat::kBGRA8)
                      ? 4
                      : 0;
  tex->cooked_format_ = fmt.format;
  tex->srgb_ = fmt.srgb;
  tex->mip_levels_ = std::move(levels);
  tex->cooked_mip_data_ = std::move(decoded);
  tex->dirty_ = true;

  // Populate CPU-accessible mip 0 for uncompressed RGBA8/BGRA8 so legacy
  // callers reading GetData() continue to work seamlessly.
  if ((fmt.format == CookedTextureFormat::kRGBA8 ||
       fmt.format == CookedTextureFormat::kBGRA8) &&
      !tex->mip_levels_.empty()) {
    const Ktx2MipLevel& mip0 = tex->mip_levels_[0];
    tex->raw_data = static_cast<uint8_t*>(std::malloc(mip0.size));
    if (tex->raw_data) {
      std::memcpy(tex->raw_data, tex->cooked_mip_data_.data() + mip0.offset,
                  mip0.size);
      if (fmt.format == CookedTextureFormat::kBGRA8) {
        for (size_t i = 0; i + 3 < mip0.size; i += 4) {
          std::swap(tex->raw_data[i], tex->raw_data[i + 2]);
        }
      }
    }
  }

  return tex;
}

std::shared_ptr<Texture2D> Texture2D::LoadCookedKtx2File(
    const std::string& file_path, std::string* error,
    const std::filesystem::path& project_root) {
  auto bytes = cooked::TryReadCookedKtx2Bytes(file_path, project_root);
  if (!bytes) bytes = os::ReadBytes(file_path);
  if (!bytes) {
    if (error) *error = "could not open KTX2 texture: " + file_path;
    return nullptr;
  }
  auto tex = LoadCookedKtx2(*bytes, error);
  if (tex) tex->path_ = file_path;
  return tex;
}

std::span<const uint8_t> Texture2D::GetMipData(uint32_t level) const {
  if (level >= mip_levels_.size()) return {};
  const Ktx2MipLevel& ml = mip_levels_[level];
  if (ml.offset > cooked_mip_data_.size() ||
      ml.size > cooked_mip_data_.size() - ml.offset) {
    return {};
  }
  return std::span<const uint8_t>(cooked_mip_data_.data() + ml.offset, ml.size);
}

uint16_t Texture2D::CreateBgfxTexture(uint64_t sampler_flags) const {
  static_assert(bgfx::kInvalidHandle == Texture2D::kInvalidBgfxHandle);
  if (!IsValid() || x <= 0 || y <= 0 || x > UINT16_MAX || y > UINT16_MAX) {
    return kInvalidBgfxHandle;
  }
  if (bgfx::getRendererType() == bgfx::RendererType::Count) {
    return kInvalidBgfxHandle;
  }

  uint64_t flags = sampler_flags;
  if (IsCooked()) {
    const bgfx::TextureFormat::Enum fmt = ToBgfxFormat(cooked_format_);
    if (fmt == bgfx::TextureFormat::Unknown || cooked_mip_data_.empty() ||
        cooked_mip_data_.size() > std::numeric_limits<uint32_t>::max()) {
      return kInvalidBgfxHandle;
    }
    if (srgb_) flags |= BGFX_TEXTURE_SRGB;
    const bool has_mips = mip_levels_.size() > 1;
    const bgfx::Memory* mem =
        bgfx::copy(cooked_mip_data_.data(),
                   static_cast<uint32_t>(cooked_mip_data_.size()));
    return bgfx::createTexture2D(static_cast<uint16_t>(x),
                                 static_cast<uint16_t>(y), has_mips, 1, fmt,
                                 flags, mem)
        .idx;
  }

  if (!raw_data) return kInvalidBgfxHandle;
  const size_t bytes = static_cast<size_t>(x) * static_cast<size_t>(y) * 4;
  if (bytes > std::numeric_limits<uint32_t>::max()) return kInvalidBgfxHandle;
  const bgfx::Memory* mem = bgfx::copy(raw_data, static_cast<uint32_t>(bytes));
  return bgfx::createTexture2D(static_cast<uint16_t>(x),
                               static_cast<uint16_t>(y), false, 1,
                               bgfx::TextureFormat::RGBA8, flags, mem)
      .idx;
}
}  // namespace Mercury
