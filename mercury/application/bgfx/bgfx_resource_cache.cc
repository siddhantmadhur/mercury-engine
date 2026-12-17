// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/bgfx_resource_cache.h"

#include <bx/math.h>
#include <stb/stb_image.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "application/bgfx/bgfx_views.h"
#include "debugger/debugger.h"
#include "os/filesystem.h"

namespace Mercury::gfx {

namespace {

struct FullscreenVertex {
  float x, y, z;
  float u, v;
};

uint16_t ToHalfClamped(float v) {
  if (!std::isfinite(v)) v = 0.0f;
  return bx::halfFromFloat(std::clamp(v, -65000.0f, 65000.0f));
}

int16_t FloatToSnorm16(float v) {
  v = std::clamp(v, -1.0f, 1.0f);
  return static_cast<int16_t>(std::lround(v * 32767.0f));
}

uint16_t FloatToUnorm16(float v) {
  v = std::clamp(v, 0.0f, 1.0f);
  return static_cast<uint16_t>(std::lround(v * 65535.0f));
}

uint8_t FloatToUnorm8(float v) {
  v = std::clamp(v, 0.0f, 1.0f);
  return static_cast<uint8_t>(std::lround(v * 255.0f));
}

uint64_t WrapFlags(int wrap_s, int wrap_t) {
  uint64_t flags = 0;
  if (wrap_s == 1)
    flags |= BGFX_SAMPLER_U_CLAMP;
  else if (wrap_s == 2)
    flags |= BGFX_SAMPLER_U_MIRROR;
  if (wrap_t == 1)
    flags |= BGFX_SAMPLER_V_CLAMP;
  else if (wrap_t == 2)
    flags |= BGFX_SAMPLER_V_MIRROR;
  return flags;
}

uint8_t CountMips(uint16_t w, uint16_t h) {
  uint8_t mips = 1;
  uint16_t s = std::max(w, h);
  while (s > 1) {
    s >>= 1;
    ++mips;
  }
  return mips;
}

// Generates a full RGBA8 mipmap pyramid in one contiguous allocation for
// bgfx::copy.
std::vector<uint8_t> BuildRgba8MipChain(const uint8_t* src, uint16_t w,
                                        uint16_t h, uint8_t* out_mip_count) {
  const uint8_t mips = CountMips(w, h);
  if (out_mip_count) *out_mip_count = mips;

  size_t total_bytes = 0;
  {
    uint16_t mw = w;
    uint16_t mh = h;
    for (uint8_t m = 0; m < mips; ++m) {
      total_bytes += size_t(mw) * mh * 4;
      mw = std::max<uint16_t>(1, mw >> 1);
      mh = std::max<uint16_t>(1, mh >> 1);
    }
  }

  std::vector<uint8_t> buf(total_bytes);
  const size_t base_bytes = size_t(w) * h * 4;
  std::memcpy(buf.data(), src, base_bytes);

  size_t prev_off = 0;
  uint16_t pw = w;
  uint16_t ph = h;
  size_t cur_off = base_bytes;
  for (uint8_t m = 1; m < mips; ++m) {
    const uint16_t cw = std::max<uint16_t>(1, pw >> 1);
    const uint16_t ch = std::max<uint16_t>(1, ph >> 1);
    const uint8_t* prev = buf.data() + prev_off;
    uint8_t* cur = buf.data() + cur_off;
    for (uint16_t y = 0; y < ch; ++y) {
      const uint16_t y0 = std::min<uint16_t>(y * 2, ph - 1);
      const uint16_t y1 = std::min<uint16_t>(y0 + 1, ph - 1);
      for (uint16_t x = 0; x < cw; ++x) {
        const uint16_t x0 = std::min<uint16_t>(x * 2, pw - 1);
        const uint16_t x1 = std::min<uint16_t>(x0 + 1, pw - 1);
        const uint8_t* p00 = prev + (size_t(y0) * pw + x0) * 4;
        const uint8_t* p10 = prev + (size_t(y0) * pw + x1) * 4;
        const uint8_t* p01 = prev + (size_t(y1) * pw + x0) * 4;
        const uint8_t* p11 = prev + (size_t(y1) * pw + x1) * 4;
        uint8_t* dst = cur + (size_t(y) * cw + x) * 4;
        for (int c = 0; c < 4; ++c) {
          dst[c] = static_cast<uint8_t>(
              (int(p00[c]) + int(p10[c]) + int(p01[c]) + int(p11[c]) + 2) >> 2);
        }
      }
    }
    prev_off = cur_off;
    cur_off += size_t(cw) * ch * 4;
    pw = cw;
    ph = ch;
  }
  return buf;
}

}  // namespace

BgfxResourceCache::~BgfxResourceCache() { Shutdown(); }

bool BgfxResourceCache::Init() {
  use_half_uv_ = true;

  static_layout_.begin()
      .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
      .add(bgfx::Attrib::Normal, 4, bgfx::AttribType::Int16, true)
      .add(bgfx::Attrib::Tangent, 4, bgfx::AttribType::Int16, true)
      .add(bgfx::Attrib::TexCoord0, 2,
           use_half_uv_ ? bgfx::AttribType::Half : bgfx::AttribType::Float)
      .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
      .end();

  skinned_layout_.begin()
      .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
      .add(bgfx::Attrib::Normal, 4, bgfx::AttribType::Int16, true)
      .add(bgfx::Attrib::Tangent, 4, bgfx::AttribType::Int16, true)
      .add(bgfx::Attrib::TexCoord0, 2,
           use_half_uv_ ? bgfx::AttribType::Half : bgfx::AttribType::Float)
      .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
      .add(bgfx::Attrib::Indices, 4, bgfx::AttribType::Uint8, false)
      .add(bgfx::Attrib::Weight, 4, bgfx::AttribType::Uint16, true)
      .end();

  fullscreen_layout_.begin()
      .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
      .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
      .end();

  ui_layout_.begin()
      .add(bgfx::Attrib::Position, 2, bgfx::AttribType::Float)
      .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
      .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
      .add(bgfx::Attrib::Color1, 4, bgfx::AttribType::Uint8, true)
      .add(bgfx::Attrib::TexCoord1, 4, bgfx::AttribType::Float)
      .end();

  static const FullscreenVertex kFullscreenTri[3] = {
      {-1.0f, -1.0f, 0.0f, 0.0f, 1.0f},
      {-1.0f, 3.0f, 0.0f, 0.0f, -1.0f},
      {3.0f, -1.0f, 0.0f, 2.0f, 1.0f},
  };
  fullscreen_vb_ = bgfx::createVertexBuffer(
      bgfx::copy(kFullscreenTri, sizeof(kFullscreenTri)), fullscreen_layout_);

  const uint8_t white_px[4] = {255, 255, 255, 255};
  white_ = bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA8,
                                 BGFX_TEXTURE_NONE, bgfx::copy(white_px, 4));
  const uint8_t black_px[4] = {0, 0, 0, 255};
  black_ = bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA8,
                                 BGFX_TEXTURE_NONE, bgfx::copy(black_px, 4));
  const uint8_t norm_px[4] = {128, 128, 255, 255};
  flat_normal_ =
      bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA8,
                            BGFX_TEXTURE_NONE, bgfx::copy(norm_px, 4));

  const uint16_t gi_px[4] = {0, 0, 0, bx::halfFromFloat(1.0f)};
  gi_dummy_3d_ = bgfx::createTexture3D(
      1, 1, 1, false, bgfx::TextureFormat::RGBA16F,
      BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP,
      bgfx::copy(gi_px, sizeof(gi_px)));

  const uint16_t black_cube_px[6 * 4] = {};
  black_cube_ = bgfx::createTextureCube(
      1, false, 1, bgfx::TextureFormat::RGBA16F,
      BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP,
      bgfx::copy(black_cube_px, sizeof(black_cube_px)));

  return bgfx::isValid(fullscreen_vb_) && bgfx::isValid(white_);
}

void BgfxResourceCache::Shutdown() {
  Tick(current_frame_, true);
  for (auto& [id, mesh] : meshes_) {
    if (bgfx::isValid(mesh.vb)) bgfx::destroy(mesh.vb);
    if (bgfx::isValid(mesh.ib)) bgfx::destroy(mesh.ib);
  }
  meshes_.clear();
  for (auto& [id, tex] : textures_) {
    if (bgfx::isValid(tex.handle)) bgfx::destroy(tex.handle);
  }
  textures_.clear();

  auto destroy_tex = [](bgfx::TextureHandle& h) {
    if (bgfx::isValid(h)) {
      bgfx::destroy(h);
      h = BGFX_INVALID_HANDLE;
    }
  };
  destroy_tex(white_);
  destroy_tex(black_);
  destroy_tex(flat_normal_);
  destroy_tex(gi_dummy_3d_);
  destroy_tex(black_cube_);
  destroy_tex(brdf_lut_);
  destroy_tex(gi_tex_);
  brdf_lut_ready_ = false;

  if (bgfx::isValid(fullscreen_vb_)) {
    bgfx::destroy(fullscreen_vb_);
    fullscreen_vb_ = BGFX_INVALID_HANDLE;
  }
}

void BgfxResourceCache::Tick(uint64_t frame, bool force_all) {
  current_frame_ = frame;
  std::erase_if(meshes_, [&](auto& kv) {
    if (!force_all && !kv.second.source.expired()) return false;
    DeferDestroy(kv.second.vb);
    DeferDestroy(kv.second.ib);
    return true;
  });
  std::erase_if(textures_, [&](auto& kv) {
    if (!force_all && !kv.second.source.expired()) return false;
    DeferDestroy(kv.second.handle);
    return true;
  });

  std::erase_if(garbage_, [&](const Garbage& g) {
    if (!force_all && g.frame + 3 > frame) return false;
    switch (g.type) {
      case Garbage::kTex:
        if (g.idx != UINT16_MAX) bgfx::destroy(bgfx::TextureHandle{g.idx});
        break;
      case Garbage::kFb:
        if (g.idx != UINT16_MAX) bgfx::destroy(bgfx::FrameBufferHandle{g.idx});
        break;
      case Garbage::kVb:
        if (g.idx != UINT16_MAX) bgfx::destroy(bgfx::VertexBufferHandle{g.idx});
        break;
      case Garbage::kIb:
        if (g.idx != UINT16_MAX) bgfx::destroy(bgfx::IndexBufferHandle{g.idx});
        break;
    }
    return true;
  });
}

void BgfxResourceCache::DeferDestroy(bgfx::TextureHandle h) {
  if (bgfx::isValid(h))
    garbage_.push_back({current_frame_, Garbage::kTex, h.idx});
}
void BgfxResourceCache::DeferDestroy(bgfx::FrameBufferHandle h) {
  if (bgfx::isValid(h))
    garbage_.push_back({current_frame_, Garbage::kFb, h.idx});
}
void BgfxResourceCache::DeferDestroy(bgfx::VertexBufferHandle h) {
  if (bgfx::isValid(h))
    garbage_.push_back({current_frame_, Garbage::kVb, h.idx});
}
void BgfxResourceCache::DeferDestroy(bgfx::IndexBufferHandle h) {
  if (bgfx::isValid(h))
    garbage_.push_back({current_frame_, Garbage::kIb, h.idx});
}

const GpuMesh* BgfxResourceCache::GetOrUploadMesh(
    const std::shared_ptr<const MeshGeometry>& geo) {
  if (!geo || geo->vertices.empty() || geo->indices.empty()) return nullptr;
  auto it = meshes_.find(geo->id);
  if (it != meshes_.end() && !it->second.source.expired()) {
    return &it->second;
  }
  if (it != meshes_.end()) {
    DeferDestroy(it->second.vb);
    DeferDestroy(it->second.ib);
    meshes_.erase(it);
  }

  const size_t vcount = geo->vertices.size();
  const bgfx::VertexLayout& layout =
      geo->skinned ? skinned_layout_ : static_layout_;
  const uint16_t stride = layout.getStride();
  const bgfx::Memory* vb_mem =
      bgfx::alloc(static_cast<uint32_t>(vcount * stride));
  uint8_t* dst = vb_mem->data;

  for (size_t i = 0; i < vcount; ++i) {
    const ModelVertex& v = geo->vertices[i];
    uint8_t* p = dst + i * stride;
    std::memcpy(p, &v.position, 12);
    p += 12;

    const int16_t norm[4] = {FloatToSnorm16(v.normal.x),
                             FloatToSnorm16(v.normal.y),
                             FloatToSnorm16(v.normal.z), 0};
    std::memcpy(p, norm, 8);
    p += 8;

    const int16_t tang[4] = {
        FloatToSnorm16(v.tangent.x), FloatToSnorm16(v.tangent.y),
        FloatToSnorm16(v.tangent.z), FloatToSnorm16(v.tangent.w)};
    std::memcpy(p, tang, 8);
    p += 8;

    if (use_half_uv_) {
      const uint16_t uv[2] = {bx::halfFromFloat(v.uv.x),
                              bx::halfFromFloat(v.uv.y)};
      std::memcpy(p, uv, 4);
      p += 4;
    } else {
      std::memcpy(p, &v.uv, 8);
      p += 8;
    }

    const uint8_t col[4] = {FloatToUnorm8(v.color.r), FloatToUnorm8(v.color.g),
                            FloatToUnorm8(v.color.b), FloatToUnorm8(v.color.a)};
    std::memcpy(p, col, 4);
    p += 4;

    if (geo->skinned) {
      const uint8_t idx[4] = {static_cast<uint8_t>(std::min(v.joints.x, 255u)),
                              static_cast<uint8_t>(std::min(v.joints.y, 255u)),
                              static_cast<uint8_t>(std::min(v.joints.z, 255u)),
                              static_cast<uint8_t>(std::min(v.joints.w, 255u))};
      std::memcpy(p, idx, 4);
      p += 4;

      const uint16_t wgt[4] = {
          FloatToUnorm16(v.weights.x), FloatToUnorm16(v.weights.y),
          FloatToUnorm16(v.weights.z), FloatToUnorm16(v.weights.w)};
      std::memcpy(p, wgt, 8);
    }
  }

  const bgfx::Memory* ib_mem =
      bgfx::copy(geo->indices.data(),
                 static_cast<uint32_t>(geo->indices.size() * sizeof(uint32_t)));

  GpuMesh entry;
  entry.vb = bgfx::createVertexBuffer(vb_mem, layout);
  entry.ib = bgfx::createIndexBuffer(ib_mem, BGFX_BUFFER_INDEX32);
  entry.vertex_count = static_cast<uint32_t>(vcount);
  entry.index_count = static_cast<uint32_t>(geo->indices.size());
  entry.skinned = geo->skinned;
  entry.bounds_min = geo->bounds_min;
  entry.bounds_max = geo->bounds_max;
  entry.clusters = geo->clusters;
  entry.source = geo;

  auto [inserted, _] = meshes_.emplace(geo->id, std::move(entry));
  return &inserted->second;
}

bgfx::TextureHandle BgfxResourceCache::GetOrUploadTexture(
    const std::shared_ptr<ImageData>& image, int wrap_s, int wrap_t,
    bool srgb_override, bool force_srgb_flag) {
  if (!image || image->width <= 0 || image->height <= 0 ||
      image->pixels.size() < size_t(image->width) * image->height * 4) {
    return BGFX_INVALID_HANDLE;
  }

  const bool use_srgb = force_srgb_flag ? srgb_override : image->srgb;
  const uint64_t key = (image->id << 6) | (uint64_t(wrap_s & 3)) |
                       (uint64_t(wrap_t & 3) << 2) |
                       (use_srgb ? (1ull << 4) : 0ull);

  auto it = textures_.find(key);
  if (it != textures_.end() && !it->second.source.expired()) {
    return it->second.handle;
  }
  if (it != textures_.end()) {
    DeferDestroy(it->second.handle);
    textures_.erase(it);
  }

  const uint16_t w = static_cast<uint16_t>(image->width);
  const uint16_t h = static_cast<uint16_t>(image->height);
  uint8_t mips = 1;
  std::vector<uint8_t> mip_bytes =
      BuildRgba8MipChain(image->pixels.data(), w, h, &mips);

  uint64_t flags = WrapFlags(wrap_s, wrap_t) | BGFX_SAMPLER_MIN_ANISOTROPIC |
                   BGFX_SAMPLER_MAG_ANISOTROPIC;
  if (use_srgb) flags |= BGFX_TEXTURE_SRGB;

  bgfx::TextureHandle tex = bgfx::createTexture2D(
      w, h, mips > 1, 1, bgfx::TextureFormat::RGBA8, flags,
      bgfx::copy(mip_bytes.data(), static_cast<uint32_t>(mip_bytes.size())));
  if (!bgfx::isValid(tex)) return BGFX_INVALID_HANDLE;

  GpuTexture entry;
  entry.handle = tex;
  entry.width = w;
  entry.height = h;
  entry.source = image;
  textures_.emplace(key, std::move(entry));
  return tex;
}

bool BgfxResourceCache::UploadGIGrid(const GIGridData& grid) {
  ClearGIGrid();
  if (!grid.Valid()) return false;

  const size_t n = size_t(grid.nx) * grid.ny * grid.nz;
  std::vector<uint16_t> halfs(n * 4);
  for (size_t i = 0; i < n; ++i) {
    const glm::vec4& v = grid.probes[i];
    halfs[i * 4 + 0] = bx::halfFromFloat(v.r);
    halfs[i * 4 + 1] = bx::halfFromFloat(v.g);
    halfs[i * 4 + 2] = bx::halfFromFloat(v.b);
    halfs[i * 4 + 3] = bx::halfFromFloat(v.a);
  }
  gi_tex_ = bgfx::createTexture3D(
      static_cast<uint16_t>(grid.nx), static_cast<uint16_t>(grid.ny),
      static_cast<uint16_t>(grid.nz), false, bgfx::TextureFormat::RGBA16F,
      BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP,
      bgfx::copy(halfs.data(), static_cast<uint32_t>(halfs.size() * 2)));
  return bgfx::isValid(gi_tex_);
}

void BgfxResourceCache::ClearGIGrid() {
  if (bgfx::isValid(gi_tex_)) {
    DeferDestroy(gi_tex_);
    gi_tex_ = BGFX_INVALID_HANDLE;
  }
}

void BgfxResourceCache::EnsureBrdfLut(BgfxShaderLibrary& shaders,
                                      bgfx::ViewId view_id) {
  if (brdf_lut_ready_ && bgfx::isValid(brdf_lut_)) return;

  constexpr uint16_t kSize = 128;
  const bool compute = (bgfx::getCaps()->supported & BGFX_CAPS_COMPUTE) != 0;
  if (compute) {
    bgfx::ProgramHandle cs = shaders.GetComputeProgram("cs_brdf_lut");
    if (bgfx::isValid(cs)) {
      brdf_lut_ = bgfx::createTexture2D(
          kSize, kSize, false, 1, bgfx::TextureFormat::RG16F,
          BGFX_TEXTURE_COMPUTE_WRITE | BGFX_SAMPLER_U_CLAMP |
              BGFX_SAMPLER_V_CLAMP);
      bgfx::setViewName(view_id, "IBL BRDF LUT");
      bgfx::setImage(0, brdf_lut_, 0, bgfx::Access::Write,
                     bgfx::TextureFormat::RG16F);
      bgfx::dispatch(view_id, cs, kSize / 8, kSize / 8, 1);
      brdf_lut_ready_ = true;
      return;
    }
  }

  bgfx::ProgramHandle prog = shaders.GetProgram("vs_fullscreen", "fs_brdf_lut");
  if (!bgfx::isValid(prog)) {
    // Fallback neutral LUT
    const uint16_t px[4] = {bx::halfFromFloat(1.0f), bx::halfFromFloat(0.0f), 0,
                            bx::halfFromFloat(1.0f)};
    brdf_lut_ =
        bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA16F,
                              BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP,
                              bgfx::copy(px, sizeof(px)));
    brdf_lut_ready_ = true;
    return;
  }

  brdf_lut_ = bgfx::createTexture2D(
      kSize, kSize, false, 1, bgfx::TextureFormat::RGBA16F,
      BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
  bgfx::FrameBufferHandle fb = bgfx::createFrameBuffer(1, &brdf_lut_, false);
  bgfx::setViewName(view_id, "IBL BRDF LUT");
  bgfx::setViewFrameBuffer(view_id, fb);
  bgfx::setViewRect(view_id, 0, 0, kSize, kSize);
  const bgfx::Caps* caps = bgfx::getCaps();
  const float clip[4] = {caps->homogeneousDepth ? 1.0f : 0.0f, 0.0f,
                         caps->originBottomLeft ? 1.0f : 0.0f, 1000.0f};
  bgfx::setUniform(shaders.Uniforms().clip_params, clip);
  bgfx::setVertexBuffer(0, fullscreen_vb_);
  bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
  bgfx::submit(view_id, prog);
  DeferDestroy(fb);
  brdf_lut_ready_ = true;
}

void BgfxResourceCache::RetireIbl(IblEnvironment& env) {
  DeferDestroy(env.sky_cube);
  DeferDestroy(env.irradiance);
  DeferDestroy(env.prefilter);
  env = {};
}

bgfx::TextureHandle BgfxResourceCache::EquirectToCube(
    uint16_t w, uint16_t h, const uint16_t* rgba16f, size_t byte_size,
    float u_offset, BgfxShaderLibrary& shaders, bgfx::ViewId first_view,
    uint16_t* out_size) {
  bgfx::TextureHandle equirect = bgfx::createTexture2D(
      w, h, false, 1, bgfx::TextureFormat::RGBA16F, BGFX_SAMPLER_V_CLAMP,
      bgfx::copy(rgba16f, static_cast<uint32_t>(byte_size)));
  if (!bgfx::isValid(equirect)) return BGFX_INVALID_HANDLE;

  const uint16_t cube_size = static_cast<uint16_t>(
      std::bit_floor(static_cast<uint32_t>(std::clamp<int>(h / 2, 64, 1024))));
  const bgfx::Caps* caps = bgfx::getCaps();
  const bool compute = (caps->supported & BGFX_CAPS_COMPUTE) != 0;
  const float clip[4] = {caps->homogeneousDepth ? 1.0f : 0.0f, 0.0f,
                         caps->originBottomLeft ? 1.0f : 0.0f, 1000.0f};

  bgfx::TextureHandle cube = bgfx::createTextureCube(
      cube_size, !compute, 1, bgfx::TextureFormat::RGBA16F,
      (compute ? BGFX_TEXTURE_COMPUTE_WRITE : BGFX_TEXTURE_RT) |
          BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP);

  const ShaderUniforms& u = shaders.Uniforms();
  bgfx::ProgramHandle prog =
      compute ? shaders.GetComputeProgram("cs_equirect_to_cube")
              : shaders.GetProgram("vs_fullscreen", "fs_equirect_to_cube");
  if (!bgfx::isValid(cube) || !bgfx::isValid(prog)) {
    DeferDestroy(equirect);
    DeferDestroy(cube);
    return BGFX_INVALID_HANDLE;
  }

  if (compute) {
    const float ao[4] = {0.0f, u_offset, 0.0f, 0.0f};
    bgfx::setViewName(first_view, "IBL Equirect->Cube");
    bgfx::setUniform(u.clip_params, clip);
    bgfx::setUniform(u.ao_params, ao);
    bgfx::setTexture(0, u.s_color, equirect);
    bgfx::setImage(1, cube, 0, bgfx::Access::Write,
                   bgfx::TextureFormat::RGBA16F);
    bgfx::dispatch(first_view, prog, cube_size / 8, cube_size / 8, 6);
  } else {
    for (uint16_t face = 0; face < 6; ++face) {
      // Only the last face builds the mip chain: the mips are generated for
      // the whole cube at once.
      bgfx::Attachment att;
      att.init(
          cube, bgfx::Access::Write, face, 1, 0,
          face == 5 ? BGFX_ATTACHMENT_AUTO_GEN_MIPS : BGFX_ATTACHMENT_NONE);
      bgfx::FrameBufferHandle fb = bgfx::createFrameBuffer(1, &att, false);
      const bgfx::ViewId fv = static_cast<bgfx::ViewId>(first_view + face);
      bgfx::setViewName(fv, "IBL Equirect->Cube");
      bgfx::setViewFrameBuffer(fv, fb);
      bgfx::setViewRect(fv, 0, 0, cube_size, cube_size);
      const float ao[4] = {static_cast<float>(face), u_offset, 0.0f, 0.0f};
      bgfx::setUniform(u.clip_params, clip);
      bgfx::setUniform(u.ao_params, ao);
      bgfx::setTexture(0, u.s_color, equirect);
      bgfx::setVertexBuffer(0, fullscreen_vb_);
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(fv, prog);
      DeferDestroy(fb);
    }
  }

  DeferDestroy(equirect);
  if (out_size) *out_size = cube_size;
  return cube;
}

bool BgfxResourceCache::BuildIblFromEquirectRgba16f(
    uint16_t w, uint16_t h, const uint16_t* rgba16f, size_t byte_size,
    float u_offset, BgfxShaderLibrary& shaders, bgfx::ViewId base_view,
    IblEnvironment& out) {
  RetireIbl(out);
  uint16_t cube_size = 0;
  bgfx::TextureHandle cube = EquirectToCube(
      w, h, rgba16f, byte_size, u_offset, shaders,
      static_cast<bgfx::ViewId>(base_view + IblViews::kEquirect), &cube_size);
  return FilterCubemapToIbl(cube, cube_size, shaders, base_view, out, true);
}

bool BgfxResourceCache::FilterCubemapToIbl(
    bgfx::TextureHandle src_cube, uint16_t size, BgfxShaderLibrary& shaders,
    bgfx::ViewId base_view, IblEnvironment& out, bool take_src_ownership) {
  if (!bgfx::isValid(src_cube)) return false;
  EnsureBrdfLut(shaders, base_view + IblViews::kBrdfLut);

  const bgfx::Caps* caps = bgfx::getCaps();
  const bool compute = (caps->supported & BGFX_CAPS_COMPUTE) != 0;
  const float clip[4] = {caps->homogeneousDepth ? 1.0f : 0.0f, 0.0f,
                         caps->originBottomLeft ? 1.0f : 0.0f, 1000.0f};
  const ShaderUniforms& u = shaders.Uniforms();

  constexpr uint16_t kIrrSize = 32;
  constexpr uint8_t kMaxSourceMips = 7;
  const uint16_t pref_size = std::min<uint16_t>(size, 256);
  const uint8_t pref_mips =
      std::min<uint8_t>(kIblPrefilterMips, CountMips(pref_size, pref_size));
  const uint8_t src_mips =
      std::min<uint8_t>(kMaxSourceMips, CountMips(size, size));
  const float max_src_lod = static_cast<float>(src_mips - 1);
  const float irradiance_lod = std::min(
      max_src_lod, std::log2(std::max(1.0f, static_cast<float>(size) / 16.0f)));

  const uint64_t flags =
      (compute ? BGFX_TEXTURE_COMPUTE_WRITE : BGFX_TEXTURE_RT) |
      BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP;
  bgfx::TextureHandle irr = bgfx::createTextureCube(
      kIrrSize, false, 1, bgfx::TextureFormat::RGBA16F, flags);
  bgfx::TextureHandle pref = bgfx::createTextureCube(
      pref_size, true, 1, bgfx::TextureFormat::RGBA16F, flags);

  bgfx::ProgramHandle p_irr =
      compute ? shaders.GetComputeProgram("cs_ibl_irradiance")
              : shaders.GetProgram("vs_fullscreen", "fs_ibl_irradiance");
  bgfx::ProgramHandle p_pref =
      compute ? shaders.GetComputeProgram("cs_ibl_prefilter")
              : shaders.GetProgram("vs_fullscreen", "fs_ibl_prefilter");
  bgfx::ProgramHandle p_mips = compute
                                   ? shaders.GetComputeProgram("cs_cube_mips")
                                   : bgfx::ProgramHandle(BGFX_INVALID_HANDLE);
  if (!bgfx::isValid(irr) || !bgfx::isValid(pref) || !bgfx::isValid(p_irr) ||
      !bgfx::isValid(p_pref) || (compute && !bgfx::isValid(p_mips))) {
    DeferDestroy(irr);
    DeferDestroy(pref);
    if (take_src_ownership) DeferDestroy(src_cube);
    return false;
  }

  // A captured room holds pinpoint highlights that would spray bright specks
  // over rough reflections. A sky keeps its sun.
  const float max_radiance = take_src_ownership ? 65000.0f : 24.0f;

  const auto mip_roughness = [&](uint8_t m) {
    return static_cast<float>(m) / static_cast<float>(kIblPrefilterMips - 1);
  };

  const float source_size[4] = {static_cast<float>(size),
                                static_cast<float>(size), 1.0f / size,
                                1.0f / size};

  if (compute) {
    const auto groups = [](uint32_t texels) { return (texels + 7) / 8; };

    // The filters take their samples from a blurred mip of the source, which
    // keeps small bright features from turning into fireflies. The source has
    // no mips of its own here, so build them in a scratch cube.
    bgfx::TextureHandle mipped = bgfx::createTextureCube(
        size, true, 1, bgfx::TextureFormat::RGBA16F, flags);
    const bgfx::ViewId mv = base_view + IblViews::kSourceMips;
    bgfx::setViewName(mv, "IBL Source Mips");
    for (uint8_t m = 0; m < src_mips; ++m) {
      const uint16_t ms = std::max<uint16_t>(1, size >> m);
      const float ao[4] = {static_cast<float>(std::clamp((1 << m) / 2, 1, 16)),
                           max_radiance, 0.0f, 0.0f};
      bgfx::setUniform(u.ao_params, ao);
      bgfx::setTexture(0, u.s_tex_ibl_prefilter, src_cube);
      bgfx::setImage(1, mipped, m, bgfx::Access::Write,
                     bgfx::TextureFormat::RGBA16F);
      bgfx::dispatch(mv, p_mips, groups(ms), groups(ms), 6);
    }

    const bgfx::ViewId iv = base_view + IblViews::kIrradiance;
    bgfx::setViewName(iv, "IBL Irradiance");
    const float irr_ao[4] = {0.0f, 0.0f, irradiance_lod, 0.0f};
    bgfx::setUniform(u.ao_params, irr_ao);
    bgfx::setTexture(0, u.s_tex_ibl_prefilter, mipped);
    bgfx::setImage(1, irr, 0, bgfx::Access::Write,
                   bgfx::TextureFormat::RGBA16F);
    bgfx::dispatch(iv, p_irr, groups(kIrrSize), groups(kIrrSize), 6);

    const bgfx::ViewId pv = base_view + IblViews::kPrefilter;
    bgfx::setViewName(pv, "IBL Prefilter");
    for (uint8_t m = 0; m < pref_mips; ++m) {
      const uint16_t ms = std::max<uint16_t>(1, pref_size >> m);
      bgfx::setUniform(u.screen_params, source_size);
      const float ao[4] = {0.0f, mip_roughness(m), max_src_lod, 0.0f};
      bgfx::setUniform(u.ao_params, ao);
      bgfx::setTexture(0, u.s_tex_ibl_prefilter, mipped);
      bgfx::setImage(1, pref, m, bgfx::Access::Write,
                     bgfx::TextureFormat::RGBA16F);
      bgfx::dispatch(pv, p_pref, groups(ms), groups(ms), 6);
    }
    DeferDestroy(mipped);
  } else {
    const auto draw_face = [&](bgfx::ViewId v, const char* name,
                               bgfx::TextureHandle dst, uint16_t face,
                               uint8_t mip, uint16_t dst_size, float roughness,
                               float lod, bgfx::ProgramHandle prog) {
      bgfx::Attachment att;
      att.init(dst, bgfx::Access::Write, face, 1, mip, BGFX_ATTACHMENT_NONE);
      bgfx::FrameBufferHandle fb = bgfx::createFrameBuffer(1, &att, false);
      bgfx::setViewName(v, name);
      bgfx::setViewFrameBuffer(v, fb);
      bgfx::setViewRect(v, 0, 0, dst_size, dst_size);
      const float ao[4] = {static_cast<float>(face), roughness, lod,
                           max_radiance};
      bgfx::setUniform(u.screen_params, source_size);
      bgfx::setUniform(u.clip_params, clip);
      bgfx::setUniform(u.ao_params, ao);
      bgfx::setTexture(0, u.s_tex_ibl_prefilter, src_cube);
      bgfx::setVertexBuffer(0, fullscreen_vb_);
      bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
      bgfx::submit(v, prog);
      DeferDestroy(fb);
    };
    bgfx::ViewId v = base_view + IblViews::kIrradiance;
    for (uint16_t face = 0; face < 6; ++face) {
      draw_face(v++, "IBL Irradiance", irr, face, 0, kIrrSize, 0.0f,
                irradiance_lod, p_irr);
    }
    v = base_view + IblViews::kPrefilter;
    for (uint8_t m = 0; m < pref_mips; ++m) {
      const uint16_t ms = std::max<uint16_t>(1, pref_size >> m);
      for (uint16_t face = 0; face < 6; ++face) {
        draw_face(v++, "IBL Prefilter", pref, face, m, ms, mip_roughness(m),
                  max_src_lod, p_pref);
      }
    }
  }

  out.sky_cube =
      take_src_ownership ? src_cube : bgfx::TextureHandle(BGFX_INVALID_HANDLE);
  out.irradiance = irr;
  out.prefilter = pref;
  out.valid = true;
  return true;
}

bool BgfxResourceCache::BuildIblFromEquirectFile(const std::string& path,
                                                 BgfxShaderLibrary& shaders,
                                                 bgfx::ViewId base_view,
                                                 IblEnvironment& out) {
  if (path.empty()) return false;
  const auto bytes = os::ReadBytes(path);
  if (!bytes || bytes->empty()) {
    PDebug::warn("BgfxResourceCache: could not read skybox {}", path);
    return false;
  }

  int w = 0;
  int h = 0;
  int comp = 0;
  std::vector<uint16_t> halfs;
  if (stbi_is_hdr_from_memory(bytes->data(), static_cast<int>(bytes->size()))) {
    float* hdr = stbi_loadf_from_memory(
        bytes->data(), static_cast<int>(bytes->size()), &w, &h, &comp, 4);
    if (!hdr) return false;
    const size_t n = size_t(w) * h;
    halfs.resize(n * 4);
    for (size_t i = 0; i < n; ++i) {
      halfs[i * 4 + 0] = ToHalfClamped(hdr[i * 4 + 0]);
      halfs[i * 4 + 1] = ToHalfClamped(hdr[i * 4 + 1]);
      halfs[i * 4 + 2] = ToHalfClamped(hdr[i * 4 + 2]);
      halfs[i * 4 + 3] = bx::halfFromFloat(1.0f);
    }
    stbi_image_free(hdr);
  } else {
    stbi_uc* ldr = stbi_load_from_memory(
        bytes->data(), static_cast<int>(bytes->size()), &w, &h, &comp, 4);
    if (!ldr) return false;
    const size_t n = size_t(w) * h;
    halfs.resize(n * 4);
    auto srgb_to_lin = [](uint8_t c) {
      const float v = static_cast<float>(c) / 255.0f;
      return v <= 0.04045f ? (v / 12.92f)
                           : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    for (size_t i = 0; i < n; ++i) {
      halfs[i * 4 + 0] = bx::halfFromFloat(srgb_to_lin(ldr[i * 4 + 0]));
      halfs[i * 4 + 1] = bx::halfFromFloat(srgb_to_lin(ldr[i * 4 + 1]));
      halfs[i * 4 + 2] = bx::halfFromFloat(srgb_to_lin(ldr[i * 4 + 2]));
      halfs[i * 4 + 3] = bx::halfFromFloat(1.0f);
    }
    stbi_image_free(ldr);
  }

  // Panorama files put +Z in the middle of the image with +X to its left;
  // EquirectUvFromDir puts +X there.
  constexpr float kPanoramaTurn = -0.25f;
  return BuildIblFromEquirectRgba16f(
      static_cast<uint16_t>(w), static_cast<uint16_t>(h), halfs.data(),
      halfs.size() * sizeof(uint16_t), kPanoramaTurn, shaders, base_view, out);
}

bool BgfxResourceCache::BuildIblFromProceduralSky(
    const ProceduralSkyParams& params, BgfxShaderLibrary& shaders,
    bgfx::ViewId base_view, IblEnvironment& out) {
  const auto to_halfs = [](const ProceduralSkyImage& img) {
    const size_t n = size_t(img.width) * img.height;
    std::vector<uint16_t> halfs(n * 4);
    for (size_t i = 0; i < n; ++i) {
      for (int c = 0; c < 3; ++c) {
        halfs[i * 4 + c] = ToHalfClamped(img.rgb[i * 3 + c]);
      }
      halfs[i * 4 + 3] = bx::halfFromFloat(1.0f);
    }
    return halfs;
  };

  // The light comes from a sky without the sun's disk: the directional light
  // already stands for it, and would count twice on rough surfaces.
  ProceduralSkyParams ibl_params = params;
  ibl_params.include_sun_disk = false;
  ibl_params.width = 256;
  ibl_params.height = 128;
  const ProceduralSkyImage ibl = BuildProceduralSkyEquirect(ibl_params);
  const ProceduralSkyImage sky = BuildProceduralSkyEquirect(params);
  if (ibl.rgb.empty() || sky.rgb.empty()) return false;

  const std::vector<uint16_t> ibl_halfs = to_halfs(ibl);
  if (!BuildIblFromEquirectRgba16f(
          static_cast<uint16_t>(ibl.width), static_cast<uint16_t>(ibl.height),
          ibl_halfs.data(), ibl_halfs.size() * sizeof(uint16_t), 0.0f, shaders,
          base_view, out)) {
    return false;
  }
  const std::vector<uint16_t> sky_halfs = to_halfs(sky);
  bgfx::TextureHandle visible = EquirectToCube(
      static_cast<uint16_t>(sky.width), static_cast<uint16_t>(sky.height),
      sky_halfs.data(), sky_halfs.size() * sizeof(uint16_t), 0.0f, shaders,
      static_cast<bgfx::ViewId>(base_view + IblViews::kSkyEquirect), nullptr);
  if (bgfx::isValid(visible)) {
    DeferDestroy(out.sky_cube);
    out.sky_cube = visible;
  }
  return true;
}

}  // namespace Mercury::gfx
