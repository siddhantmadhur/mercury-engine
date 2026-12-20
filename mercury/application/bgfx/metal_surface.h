// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_METAL_SURFACE_H
#define MERCURY_APPLICATION_BGFX_METAL_SURFACE_H

#include <cstdint>
#include <memory>

namespace Mercury::gfx {

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)

// Zero-copy GPU-to-GPU viewport surface bridge for macOS GPUI:
//   BGFX renders the scene viewport into ping-pong external RGBA8 MTLTextures
//   (registered via bgfx::createTexture2D(..., _external)), and a lightweight
//   Metal compute shader converts each completed texture into an
//   IOSurface-backed NV12 CVPixelBuffer ring that GPUI paints directly via
//   Window::paint_surface() with zero CPU readback.
class MetalViewportSurface
    : public std::enable_shared_from_this<MetalViewportSurface> {
 public:
  static constexpr int kColorSlots = 2;
  static constexpr int kSurfaceSlots = 3;

  static std::shared_ptr<MetalViewportSurface> Create(
      void* mtl_device = nullptr, void* mtl_queue = nullptr);
  ~MetalViewportSurface();

  MetalViewportSurface(const MetalViewportSurface&) = delete;
  MetalViewportSurface& operator=(const MetalViewportSurface&) = delete;

  bool Resize(uint32_t width, uint32_t height);
  void Reset();

  // Returns the unretained id<MTLTexture> pointer (as uint64_t) for slot in
  // [0, kColorSlots), suitable for bgfx::createTexture2D(..., _external).
  uint64_t ExternalColorTexture(int slot) const;

  uint64_t Generation() const;

  // Schedules an asynchronous GPU-only RGBA8 -> NV12 compute pass reading
  // color_slot and writing the next free CVPixelBuffer in the ring.
  void ConvertFromSlotAsync(int color_slot, uint64_t frame_id,
                            uint64_t generation);

  // Dispatches the GPU-only RGBA8 -> NV12 compute pass on the shared Metal
  // command queue and waits for GPU completion so the target IOSurface slot
  // is immediately safe for cross-process Metal sampling. Zero CPU readback.
  bool ConvertFromSlotAndWait(int color_slot, uint64_t frame_id,
                              uint64_t generation, int& out_surf_slot);

  // Returns a CFRetain'd CVPixelBufferRef for the latest completed frame
  // (caller owns the retain and must CFRelease it), or nullptr if none ready.
  void* AcquireLatest(int& out_w, int& out_h, uint64_t* out_frame_id) const;

  // Export Mach send right for slot in [0, kSurfaceSlots) after Resize().
  // Caller must mach_port_deallocate() after transmitting to the editor.
  uint32_t CreateMachPortForSlot(int slot) const;

  // Non-retaining slot/frame query for IPC FrameReady notification.
  bool LatestReadySlot(int& out_slot, uint64_t& out_frame_id,
                       uint64_t& out_generation) const;

  // Returns a CFRetain'd CVPixelBufferRef for slot in [0, kSurfaceSlots)
  // (caller must CFRelease it), or nullptr if invalid/not allocated.
  void* AcquireSlot(int slot) const;

  // Marks a slot as the latest ready frame for IPC/test-frame producers.
  void MarkSlotReady(int slot, uint64_t frame_id);

  uint64_t LatestFrameId() const;
  bool HasPendingConversion() const;
  uint32_t Width() const;
  uint32_t Height() const;

 private:
  struct Impl;
  explicit MetalViewportSurface(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

#endif  // defined(__APPLE__) && !defined(__EMSCRIPTEN__)

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_METAL_SURFACE_H
