// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_RESOURCE_CACHE_H
#define MERCURY_APPLICATION_BGFX_RESOURCE_CACHE_H

#include <bgfx/bgfx.h>

#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "application/bgfx/bgfx_shader_library.h"
#include "lighting/gi_baker.h"
#include "lighting/procedural_sky.h"
#include "properties/model.h"

namespace Mercury::gfx {

struct GpuMesh {
  bgfx::VertexBufferHandle vb = BGFX_INVALID_HANDLE;
  bgfx::IndexBufferHandle ib = BGFX_INVALID_HANDLE;
  uint32_t vertex_count = 0;
  uint32_t index_count = 0;
  bool skinned = false;
  glm::vec3 bounds_min{0.0f};
  glm::vec3 bounds_max{0.0f};
  std::vector<MeshCluster> clusters;
  std::weak_ptr<const MeshGeometry> source;
};

struct GpuTexture {
  bgfx::TextureHandle handle = BGFX_INVALID_HANDLE;
  uint16_t width = 0;
  uint16_t height = 0;
  std::weak_ptr<const ImageData> source;
};

struct IblEnvironment {
  // What the skybox shows (invalid for a captured probe).
  bgfx::TextureHandle sky_cube = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle irradiance = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle prefilter = BGFX_INVALID_HANDLE;
  bool valid = false;
};

// Manages GPU vertex/index buffers, 2D/3D textures, IBL prefiltering, BRDF LUT,
// and deferred frame-safe destruction of retired BGFX handles.
class BgfxResourceCache {
 public:
  BgfxResourceCache() = default;
  ~BgfxResourceCache();

  bool Init();
  void Shutdown();

  // Advances GC frame counter and frees handles retired >= 3 frames ago.
  void Tick(uint64_t frame, bool force_all = false);

  const GpuMesh* GetOrUploadMesh(
      const std::shared_ptr<const MeshGeometry>& geo);
  static uint64_t MakeTextureCacheKey(
      uint64_t image_id, int wrap_s, int wrap_t, bool use_srgb,
      TextureFilterMode filter_mode = TextureFilterMode::kLinear);
  static uint64_t TextureSamplerFlags(
      int wrap_s, int wrap_t, bool use_srgb,
      TextureFilterMode filter_mode = TextureFilterMode::kLinear);

  bgfx::TextureHandle GetOrUploadTexture(
      const std::shared_ptr<ImageData>& image, int wrap_s = 0, int wrap_t = 0,
      bool srgb_override = false, bool force_srgb_flag = false,
      TextureFilterMode filter_mode = TextureFilterMode::kLinear);

  // Fullscreen triangle & layouts
  const bgfx::VertexLayout& StaticLayout() const { return static_layout_; }
  const bgfx::VertexLayout& SkinnedLayout() const { return skinned_layout_; }
  const bgfx::VertexLayout& FullscreenLayout() const {
    return fullscreen_layout_;
  }
  const bgfx::VertexLayout& UiLayout() const { return ui_layout_; }
  bgfx::VertexBufferHandle FullscreenVb() const { return fullscreen_vb_; }

  // Fallback textures
  bgfx::TextureHandle WhiteTexture() const { return white_; }
  bgfx::TextureHandle BlackTexture() const { return black_; }
  bgfx::TextureHandle FlatNormalTexture() const { return flat_normal_; }
  bgfx::TextureHandle Dummy3dTexture() const { return dummy_3d_; }
  bgfx::TextureHandle BlackCubeTexture() const { return black_cube_; }
  // Built along with the first environment map; nothing reads it before that.
  bgfx::TextureHandle BrdfLutTexture() const {
    return bgfx::isValid(brdf_lut_) ? brdf_lut_ : black_;
  }

  // Baked GI: the bricks of probes, six faces stacked along z, with the index
  // behind them (indirect.sh reads both).
  bool UploadGIVolume(const GIVolumeData& volume);
  void ClearGIVolume();
  bgfx::TextureHandle GiTexture() const {
    return bgfx::isValid(gi_tex_) ? gi_tex_ : dummy_3d_;
  }
  struct GiLayout {
    glm::vec3 inv_size{1.0f};
    float face_depth = 0.0f;   // texels from one face to the next
    float index_slice = 0.0f;  // where the index starts
  };
  const GiLayout& GetGiLayout() const { return gi_layout_; }

  // Local reflection cubemaps, prefiltered, one layer each.
  bool EnsureReflections(uint16_t count);
  void StoreReflection(bgfx::ViewId view, uint16_t layer,
                       bgfx::TextureHandle prefiltered);
  bgfx::TextureHandle ReflectionTexture() const {
    return bgfx::isValid(reflections_) ? reflections_ : black_cube_array_;
  }
  static constexpr uint16_t kReflectionSize = 128;

  // IBL generation (skybox equirectangular HDR/LDR or captured cubemap).
  // Uses the views at base_view + IblViews::*.
  bool BuildIblFromEquirectFile(const std::string& path,
                                BgfxShaderLibrary& shaders,
                                bgfx::ViewId base_view, IblEnvironment& out);
  bool BuildIblFromProceduralSky(const ProceduralSkyParams& params,
                                 BgfxShaderLibrary& shaders,
                                 bgfx::ViewId base_view, IblEnvironment& out);
  // The sky a GI bake sees: a small copy of a panorama file or of the
  // procedural sky, turned by `rotation` radians as the shaders turn it.
  static GISky LoadBakeSky(const std::string& path, float rotation);
  static GISky ProceduralBakeSky(const ProceduralSkyParams& params,
                                 float rotation);
  bool FilterCubemapToIbl(bgfx::TextureHandle src_cube, uint16_t size,
                          BgfxShaderLibrary& shaders, bgfx::ViewId base_view,
                          IblEnvironment& out, bool take_src_ownership = false);
  void RetireIbl(IblEnvironment& env);

  // Deferred destruction helpers
  void DeferDestroy(bgfx::TextureHandle h);
  void DeferDestroy(bgfx::FrameBufferHandle h);
  void DeferDestroy(bgfx::VertexBufferHandle h);
  void DeferDestroy(bgfx::IndexBufferHandle h);

  uint32_t MeshCount() const { return static_cast<uint32_t>(meshes_.size()); }
  uint32_t TextureCount() const {
    return static_cast<uint32_t>(textures_.size());
  }

 private:
  void EnsureBrdfLut(BgfxShaderLibrary& shaders, bgfx::ViewId view_id);
  bool BuildIblFromEquirectRgba16f(uint16_t w, uint16_t h,
                                   const uint16_t* rgba16f, size_t byte_size,
                                   float u_offset, BgfxShaderLibrary& shaders,
                                   bgfx::ViewId base_view, IblEnvironment& out);
  // Renders an equirect panorama into a new cubemap. `u_offset` turns it about
  // the up axis, in fractions of a turn.
  bgfx::TextureHandle EquirectToCube(uint16_t w, uint16_t h,
                                     const uint16_t* rgba16f, size_t byte_size,
                                     float u_offset, BgfxShaderLibrary& shaders,
                                     bgfx::ViewId first_view,
                                     uint16_t* cube_size);

  bgfx::VertexLayout static_layout_;
  bgfx::VertexLayout skinned_layout_;
  bgfx::VertexLayout fullscreen_layout_;
  bgfx::VertexLayout ui_layout_;
  bgfx::VertexBufferHandle fullscreen_vb_ = BGFX_INVALID_HANDLE;
  bool out_of_buffers_ = false;  // said so once

  bgfx::TextureHandle white_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle black_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle flat_normal_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle dummy_3d_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle black_cube_array_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle black_cube_ = BGFX_INVALID_HANDLE;
  bgfx::TextureHandle brdf_lut_ = BGFX_INVALID_HANDLE;
  bool brdf_lut_ready_ = false;

  bgfx::TextureHandle gi_tex_ = BGFX_INVALID_HANDLE;
  GiLayout gi_layout_;
  bgfx::TextureHandle reflections_ = BGFX_INVALID_HANDLE;
  uint16_t reflection_count_ = 0;

  std::unordered_map<uint64_t, GpuMesh> meshes_;
  std::unordered_map<uint64_t, GpuTexture> textures_;

  struct Garbage {
    uint64_t frame = 0;
    enum Type { kTex, kFb, kVb, kIb } type = kTex;
    uint16_t idx = UINT16_MAX;
  };
  std::vector<Garbage> garbage_;
  uint64_t current_frame_ = 0;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_RESOURCE_CACHE_H
