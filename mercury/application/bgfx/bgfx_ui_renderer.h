// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_UI_RENDERER_H
#define MERCURY_APPLICATION_BGFX_UI_RENDERER_H

#include <bgfx/bgfx.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "application/bgfx/bgfx_resource_cache.h"
#include "application/bgfx/bgfx_shader_library.h"
#include "ui/draw_data.h"

namespace Mercury::gfx {

// Renders UI Toolkit draw lists (Mercury::UI::UIDrawData) via BGFX.
// Caches identical frames without re-uploading vertex/index buffers and mirrors
// UITextureRegistry textures with 3-frame deferred garbage collection.
class BgfxUiRenderer {
 public:
  bool Init(BgfxShaderLibrary& shaders, BgfxResourceCache& resources);
  void Shutdown();

  // Advances GC and renders `data` into `fb` on `view`.
  // Safe with empty `data` (prunes released textures and optionally clears).
  void Render(bgfx::ViewId view, bgfx::FrameBufferHandle fb,
              const UI::UIDrawData& data, uint32_t target_w, uint32_t target_h,
              bool clear_bg = false, uint32_t clear_rgba = 0x00000000,
              uint32_t* out_draw_calls = nullptr);

  // Inspection helpers for tests.
  uint64_t UploadCount() const { return upload_count_; }
  size_t CommandCount() const { return cached_commands_.size(); }
  size_t TextureCount() const { return textures_.size(); }

 private:
  struct TextureEntry {
    bgfx::TextureHandle handle = BGFX_INVALID_HANDLE;
    uint64_t version = 0;
    int width = 0;
    int height = 0;
    bool linear = true;
  };
  struct GarbageTex {
    uint64_t retire_frame = 0;
    bgfx::TextureHandle handle = BGFX_INVALID_HANDLE;
  };

  bgfx::TextureHandle SyncTexture(uint32_t id);
  void PruneReleasedTextures();
  void FlushGarbage(bool force_all);
  bool MatchesCachedGeometry(const UI::UIDrawData& data) const;

  BgfxShaderLibrary* shaders_ = nullptr;
  BgfxResourceCache* resources_ = nullptr;

  bgfx::DynamicVertexBufferHandle vb_ = BGFX_INVALID_HANDLE;
  bgfx::DynamicIndexBufferHandle ib_ = BGFX_INVALID_HANDLE;
  uint32_t vb_capacity_ = 0;
  uint32_t ib_capacity_ = 0;

  std::vector<UI::UIVertex> cached_vertices_;
  std::vector<uint32_t> cached_indices_;
  std::vector<UI::UIDrawCommand> cached_commands_;
  bool has_cached_ = false;
  uint64_t upload_count_ = 0;

  std::unordered_map<uint32_t, TextureEntry> textures_;
  std::vector<GarbageTex> garbage_;
  uint64_t last_registry_gen_ = 0;
  uint64_t frame_ = 0;
};

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_UI_RENDERER_H
