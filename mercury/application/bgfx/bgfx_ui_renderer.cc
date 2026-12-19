// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/bgfx_ui_renderer.h"

#include <algorithm>
#include <cstring>

#include "ui/ui_texture.h"

namespace Mercury::gfx {

bool BgfxUiRenderer::Init(BgfxShaderLibrary& shaders,
                          BgfxResourceCache& resources) {
  shaders_ = &shaders;
  resources_ = &resources;
  frame_ = 0;
  upload_count_ = 0;
  last_registry_gen_ = UI::UITextureRegistry::Instance().generation();
  return true;
}

void BgfxUiRenderer::Shutdown() {
  FlushGarbage(true);
  for (auto& [id, entry] : textures_) {
    if (bgfx::isValid(entry.handle)) {
      bgfx::destroy(entry.handle);
    }
  }
  textures_.clear();
  if (bgfx::isValid(vb_)) {
    bgfx::destroy(vb_);
    vb_ = BGFX_INVALID_HANDLE;
  }
  if (bgfx::isValid(ib_)) {
    bgfx::destroy(ib_);
    ib_ = BGFX_INVALID_HANDLE;
  }
  vb_capacity_ = ib_capacity_ = 0;
  cached_vertices_.clear();
  cached_indices_.clear();
  cached_commands_.clear();
  has_cached_ = false;
  shaders_ = nullptr;
  resources_ = nullptr;
}

void BgfxUiRenderer::FlushGarbage(bool force_all) {
  size_t write = 0;
  for (size_t i = 0; i < garbage_.size(); ++i) {
    if (force_all || frame_ >= garbage_[i].retire_frame + 3) {
      if (bgfx::isValid(garbage_[i].handle)) {
        bgfx::destroy(garbage_[i].handle);
      }
    } else {
      garbage_[write++] = garbage_[i];
    }
  }
  garbage_.resize(write);
}

void BgfxUiRenderer::PruneReleasedTextures() {
  auto& reg = UI::UITextureRegistry::Instance();
  const uint64_t gen = reg.generation();
  if (gen == last_registry_gen_) return;
  last_registry_gen_ = gen;
  for (auto it = textures_.begin(); it != textures_.end();) {
    if (!reg.Find(it->first)) {
      if (bgfx::isValid(it->second.handle)) {
        garbage_.push_back({frame_, it->second.handle});
      }
      it = textures_.erase(it);
    } else {
      ++it;
    }
  }
}

bgfx::TextureHandle BgfxUiRenderer::SyncTexture(uint32_t id) {
  if (id == 0) {
    return resources_->WhiteTexture();
  }
  auto tex = UI::UITextureRegistry::Instance().Find(id);
  if (!tex || tex->width <= 0 || tex->height <= 0 ||
      tex->rgba.size() < static_cast<size_t>(tex->width) *
                             static_cast<size_t>(tex->height) * 4u) {
    return resources_->WhiteTexture();
  }

  auto it = textures_.find(id);
  if (it != textures_.end() && bgfx::isValid(it->second.handle) &&
      it->second.version == tex->version && it->second.width == tex->width &&
      it->second.height == tex->height &&
      it->second.linear == tex->linear_filter) {
    return it->second.handle;
  }

  if (it != textures_.end() && bgfx::isValid(it->second.handle)) {
    garbage_.push_back({frame_, it->second.handle});
  }

  uint64_t flags =
      BGFX_TEXTURE_SRGB | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;
  if (!tex->linear_filter) {
    flags |= BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT;
  }

  const uint32_t byte_size = static_cast<uint32_t>(
      static_cast<size_t>(tex->width) * static_cast<size_t>(tex->height) * 4u);
  const bgfx::Memory* mem = bgfx::copy(tex->rgba.data(), byte_size);
  bgfx::TextureHandle h = bgfx::createTexture2D(
      static_cast<uint16_t>(tex->width), static_cast<uint16_t>(tex->height),
      false, 1, bgfx::TextureFormat::RGBA8, flags, mem);

  TextureEntry entry;
  entry.handle = h;
  entry.version = tex->version;
  entry.width = tex->width;
  entry.height = tex->height;
  entry.linear = tex->linear_filter;
  textures_[id] = entry;
  return h;
}

bool BgfxUiRenderer::MatchesCachedGeometry(const UI::UIDrawData& data) const {
  if (!has_cached_) return false;
  if (cached_vertices_.size() != data.vertices.size() ||
      cached_indices_.size() != data.indices.size() ||
      cached_commands_.size() != data.commands.size()) {
    return false;
  }
  if (!data.vertices.empty() &&
      std::memcmp(cached_vertices_.data(), data.vertices.data(),
                  data.vertices.size() * sizeof(UI::UIVertex)) != 0) {
    return false;
  }
  if (!data.indices.empty() &&
      std::memcmp(cached_indices_.data(), data.indices.data(),
                  data.indices.size() * sizeof(uint32_t)) != 0) {
    return false;
  }
  if (!data.commands.empty() &&
      std::memcmp(cached_commands_.data(), data.commands.data(),
                  data.commands.size() * sizeof(UI::UIDrawCommand)) != 0) {
    return false;
  }
  return true;
}

void BgfxUiRenderer::Render(bgfx::ViewId view, bgfx::FrameBufferHandle fb,
                            const UI::UIDrawData& data, uint32_t target_w,
                            uint32_t target_h, bool clear_bg,
                            uint32_t clear_rgba, uint32_t* out_draw_calls) {
  if (!shaders_ || !resources_ || target_w == 0 || target_h == 0) return;

  ++frame_;
  FlushGarbage(false);
  PruneReleasedTextures();

  if (clear_bg) {
    bgfx::setViewName(view, "UI Pass");
    bgfx::setViewMode(view, bgfx::ViewMode::Sequential);
    bgfx::setViewFrameBuffer(view, fb);
    bgfx::setViewRect(view, 0, 0, static_cast<uint16_t>(target_w),
                      static_cast<uint16_t>(target_h));
    bgfx::setViewClear(view, BGFX_CLEAR_COLOR, clear_rgba, 1.0f, 0);
    bgfx::touch(view);
  }

  if (data.empty() || data.vertices.empty() || data.indices.empty()) {
    cached_vertices_.clear();
    cached_indices_.clear();
    cached_commands_.clear();
    has_cached_ = true;
    return;
  }

  if (!MatchesCachedGeometry(data)) {
    const uint32_t vcount = static_cast<uint32_t>(data.vertices.size());
    const uint32_t icount = static_cast<uint32_t>(data.indices.size());
    const bgfx::Memory* vmem =
        bgfx::copy(data.vertices.data(),
                   vcount * static_cast<uint32_t>(sizeof(UI::UIVertex)));
    const bgfx::Memory* imem = bgfx::copy(
        data.indices.data(), icount * static_cast<uint32_t>(sizeof(uint32_t)));

    if (!bgfx::isValid(vb_)) {
      vb_ = bgfx::createDynamicVertexBuffer(vmem, resources_->UiLayout(),
                                            BGFX_BUFFER_ALLOW_RESIZE);
      vb_capacity_ = vcount;
    } else {
      bgfx::update(vb_, 0, vmem);
      vb_capacity_ = std::max(vb_capacity_, vcount);
    }

    if (!bgfx::isValid(ib_)) {
      ib_ = bgfx::createDynamicIndexBuffer(
          imem, BGFX_BUFFER_INDEX32 | BGFX_BUFFER_ALLOW_RESIZE);
      ib_capacity_ = icount;
    } else {
      bgfx::update(ib_, 0, imem);
      ib_capacity_ = std::max(ib_capacity_, icount);
    }

    cached_vertices_ = data.vertices;
    cached_indices_ = data.indices;
    cached_commands_ = data.commands;
    has_cached_ = true;
    ++upload_count_;
  }

  bgfx::ProgramHandle p_ui = shaders_->GetProgram("vs_ui", "fs_ui");
  if (!bgfx::isValid(p_ui) || !bgfx::isValid(vb_) || !bgfx::isValid(ib_)) {
    return;
  }

  bgfx::setViewName(view, "UI Pass");
  bgfx::setViewMode(view, bgfx::ViewMode::Sequential);
  bgfx::setViewFrameBuffer(view, fb);
  bgfx::setViewRect(view, 0, 0, static_cast<uint16_t>(target_w),
                    static_cast<uint16_t>(target_h));

  const float ui_w = data.target_size.x > 0
                         ? static_cast<float>(data.target_size.x)
                         : static_cast<float>(target_w);
  const float ui_h = data.target_size.y > 0
                         ? static_cast<float>(data.target_size.y)
                         : static_cast<float>(target_h);
  const float scr[4] = {ui_w, ui_h, 1.0f / std::max(1.0f, ui_w),
                        1.0f / std::max(1.0f, ui_h)};
  const ShaderUniforms& u = shaders_->Uniforms();

  const uint64_t ui_state =
      BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
      BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE,
                            BGFX_STATE_BLEND_INV_SRC_ALPHA);
  const uint32_t vcount = static_cast<uint32_t>(cached_vertices_.size());

  for (const UI::UIDrawCommand& cmd : cached_commands_) {
    if (cmd.index_count == 0) continue;
    bgfx::TextureHandle tex = SyncTexture(cmd.texture_id);

    if (cmd.clip.z > 0 && cmd.clip.w > 0) {
      const int32_t x0 =
          std::clamp(cmd.clip.x, 0, static_cast<int32_t>(target_w));
      const int32_t y0 =
          std::clamp(cmd.clip.y, 0, static_cast<int32_t>(target_h));
      const int32_t x1 = std::clamp(cmd.clip.x + cmd.clip.z, 0,
                                    static_cast<int32_t>(target_w));
      const int32_t y1 = std::clamp(cmd.clip.y + cmd.clip.w, 0,
                                    static_cast<int32_t>(target_h));
      if (x1 <= x0 || y1 <= y0) continue;
      bgfx::setScissor(static_cast<uint16_t>(x0), static_cast<uint16_t>(y0),
                       static_cast<uint16_t>(x1 - x0),
                       static_cast<uint16_t>(y1 - y0));
    } else {
      bgfx::setScissor();
    }

    bgfx::setUniform(u.screen_params, scr);
    bgfx::setTexture(0, u.s_tex_base_color, tex);
    bgfx::setVertexBuffer(0, vb_, 0, vcount);
    bgfx::setIndexBuffer(ib_, cmd.index_offset, cmd.index_count);
    bgfx::setState(ui_state);
    bgfx::submit(view, p_ui);
    if (out_draw_calls) ++(*out_draw_calls);
  }
}

}  // namespace Mercury::gfx
