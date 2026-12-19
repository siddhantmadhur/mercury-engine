// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_HOST_RENDERER_H
#define MERCURY_RUNTIME_HOST_HOST_RENDERER_H

#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vector>

#include "host_scene.h"
#include "host_ui.h"

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include "application/bgfx/metal_surface.h"
#endif

namespace Mercury::runtime_host {

class HostBgfxApp;

// Owns the HostMapScene and lazily initializes headless BGFX (with graceful
// deterministic CPU software fallback when GPU init is unavailable in CI).
class HostRenderer {
 public:
  HostRenderer();
  ~HostRenderer();

  HostRenderer(const HostRenderer&) = delete;
  HostRenderer& operator=(const HostRenderer&) = delete;

  HostMapScene& Scene() { return *scene_ptr_; }
  const HostMapScene& Scene() const { return *scene_ptr_; }

  // Renders main viewport (using Scene().MainCamera()) to RGBA8 top-down pixels.
  bool RenderMainViewport(uint32_t width, uint32_t height,
                          std::vector<uint8_t>& out_rgba,
                          std::string& out_backend, std::string& out_error);

  // Renders camera preview (using Scene().PreviewCameraState() or a scene
  // CameraComponent entity) to RGBA8 top-down pixels.
  bool RenderCameraPreview(uint32_t width, uint32_t height,
                           std::vector<uint8_t>& out_rgba,
                           std::string& out_backend, std::string& out_error);

  // Renders UI Builder live preview from `ui` to RGBA8 top-down pixels.
  bool RenderUiBuilder(const HostUi& ui, uint32_t width, uint32_t height,
                       std::vector<uint8_t>& out_rgba, std::string& out_backend,
                       std::string& out_error);

  // Renders an isolated asset preview (material orb, 3D model, or texture)
  // to RGBA8 top-down pixels.
  bool RenderAssetPreview(const std::string& res_path, float yaw_deg,
                          float pitch_deg, float zoom, uint32_t width,
                          uint32_t height, std::vector<uint8_t>& out_rgba,
                          std::string& out_backend, std::string& out_error);

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  // Converts top-down RGBA8 pixels into an IOSurface-backed NV12 slot and
  // computes the exact active-plane FNV-1a checksum matching surface_macos.rs.
  static bool WriteRgbaToNv12Surface(Mercury::gfx::MetalViewportSurface& surface,
                                     int slot, uint64_t frame_id,
                                     const uint8_t* rgba, uint32_t src_w,
                                     uint32_t src_h, uint64_t& out_checksum,
                                     std::string& out_error);
#endif

 private:
  bool EnsureBgfxReady();
  void RenderSceneSoftware(const RenderCamera& cam,
                           const ViewportCameraState& style, uint32_t width,
                           uint32_t height,
                           std::vector<uint8_t>& out_rgba) const;

  std::unique_ptr<HostMapScene> owned_scene_;
  HostMapScene* scene_ptr_ = nullptr;
  std::unique_ptr<HostBgfxApp> bgfx_app_;
  bool bgfx_attempted_ = false;
  bool bgfx_ready_ = false;
};

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_HOST_RENDERER_H
