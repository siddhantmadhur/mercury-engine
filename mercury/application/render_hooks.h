// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * render_hooks.h
 *
 * Process-wide Scriptable Render Pass callbacks around the renderer's frame.
 * Passes attach to a Mercury::RenderPassEvent stage and receive a
 * Mercury::RenderContext containing mutable per-frame RenderSettings, active
 * camera info, render target handles (bgfx::TextureHandle/FrameBufferHandle
 * indices), and a view allocator for submitting custom BGFX draw calls.
 */
#ifndef MERCURY_APPLICATION_RENDER_HOOKS_H
#define MERCURY_APPLICATION_RENDER_HOOKS_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "scene/scene.h"

namespace Mercury {

enum class RenderPassEvent : uint8_t {
  kBeforeShadows = 0,
  kAfterGBuffer,
  kAfterOpaque,
  kAfterSkybox,
  kAfterTransparents,
  kBeforePostProcess,
  kAfterPostProcess,
  kAfterUI,
};

struct RenderContext {
  RenderSettings& settings;
  const RenderCamera& camera;
  RenderPipelineType pipeline = RenderPipelineType::kDeferred;
  uint32_t viewport_width = 0;
  uint32_t viewport_height = 0;
  uint16_t color_texture_handle = UINT16_MAX;  // bgfx::TextureHandle::idx
  uint16_t depth_texture_handle = UINT16_MAX;  // bgfx::TextureHandle::idx
  uint16_t frame_buffer_handle = UINT16_MAX;   // bgfx::FrameBufferHandle::idx
  // Allocates an ordered BGFX ViewId injected at this RenderPassEvent stage.
  std::function<uint16_t()> allocate_view;
};

/**
 * @brief Registry of Scriptable Render Pass callbacks around the frame
 */
class RenderHooks {
 public:
  using Callback = std::function<void(RenderContext&)>;

  static RenderHooks& Instance();

  // Registers a pass at a specific RenderPassEvent stage and returns its id.
  // Passes run in registration order.
  int AddPass(RenderPassEvent event, Callback callback);

  // Convenience aliases matching pre/post lifecycle points.
  int AddPreRender(Callback callback);
  int AddPostRender(Callback callback);

  // Removes a hook by id. Unknown ids are ignored.
  void Remove(int id);

  // Called by BgfxApplication / render pipelines. Safe to add/remove hooks
  // from inside a hook.
  void Invoke(RenderPassEvent event, RenderContext& ctx) const;

  size_t GetPassCount(RenderPassEvent event) const;
  size_t GetPreRenderCount() const {
    return GetPassCount(RenderPassEvent::kBeforePostProcess);
  }
  size_t GetPostRenderCount() const {
    return GetPassCount(RenderPassEvent::kAfterUI);
  }

  // Removes every hook (tests, and hosts that replace the renderer).
  void Clear();

 private:
  RenderHooks() = default;

  struct Entry {
    int id = 0;
    RenderPassEvent event = RenderPassEvent::kBeforePostProcess;
    Callback callback;
  };

  std::vector<Entry> entries_;
  int next_id_ = 1;
};

}  // namespace Mercury

#endif  // MERCURY_APPLICATION_RENDER_HOOKS_H
