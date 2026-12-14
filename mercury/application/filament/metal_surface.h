// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_ENGINE_FILAMENT_METAL_SURFACE_H
#define MERCURY_ENGINE_FILAMENT_METAL_SURFACE_H

#include <cstdint>
#include <memory>

namespace Mercury::fil {

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)

// Zero-copy GPU-to-GPU viewport surface bridge for macOS GPUI:
//   Filament renders into one of two ping-pong private RGBA8 MTLTextures
//   (imported via filament::Texture::Builder::import), and when Filament's
//   Metal command buffer completes, a lightweight Metal compute shader
//   converts that texture into an IOSurface-backed NV12 CVPixelBuffer ring
//   that GPUI paints directly via Window::paint_surface() with zero CPU
//   readback, zero CPU copy, and zero MetalAtlas texture churn.
class MetalViewportSurface
    : public std::enable_shared_from_this<MetalViewportSurface> {
 public:
  static constexpr int kColorSlots = 2;
  static constexpr int kSurfaceSlots = 3;

  static std::shared_ptr<MetalViewportSurface> Create();
  ~MetalViewportSurface();

  MetalViewportSurface(const MetalViewportSurface&) = delete;
  MetalViewportSurface& operator=(const MetalViewportSurface&) = delete;

  // (Re)allocates ping-pong RGBA8 Metal color textures and triple-buffered
  // IOSurface-backed NV12 CVPixelBuffers for the given even dimensions.
  bool Resize(uint32_t width, uint32_t height);

  // Releases all GPU textures and CVPixelBuffers and invalidates in-flight
  // conversions.
  void Reset();

  // Returns a CFBridgingRetain'd id<MTLTexture> handle suitable for
  // filament::Texture::Builder::import(intptr_t) for slot in [0, kColorSlots).
  // Filament takes ownership of the transferred retain via CFBridgingRelease.
  intptr_t RetainImportedColorTexture(int slot) const;

  // Current generation counter (bumped on every Resize/Reset) so stale GPU
  // completion callbacks are ignored.
  uint64_t Generation() const;

  // Enqueues a rendered color slot to be converted to NV12 when Filament's
  // next frame-completed callback fires (FIFO on Metal's command queue).
  void EnqueuePendingFrame(int color_slot, uint64_t frame_id,
                           uint64_t generation);

  // Pops the next enqueued frame (if any) and schedules an asynchronous
  // GPU-only RGBA8 -> NV12 compute pass. Safe to call from Filament's Metal
  // frame-completed callback thread; no-op if no frame was enqueued.
  void ConvertNextPendingAsync();

  // Schedules an asynchronous GPU-only RGBA8 -> NV12 compute pass reading
  // color_slot and writing the next free CVPixelBuffer in the ring. Safe to
  // call from Filament's Metal frame-completed callback thread.
  void ConvertFromSlotAsync(int color_slot, uint64_t frame_id,
                            uint64_t generation);

  // Returns a CFRetain'd CVPixelBufferRef for the latest completed frame
  // (caller owns the retain and must CFRelease it), or nullptr if none ready.
  void* AcquireLatest(int& out_w, int& out_h, uint64_t* out_frame_id) const;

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

}  // namespace Mercury::fil

#endif  // MERCURY_ENGINE_FILAMENT_METAL_SURFACE_H
