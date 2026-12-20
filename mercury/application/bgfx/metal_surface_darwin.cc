// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/metal_surface.h"

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)

#import <CoreFoundation/CoreFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <mutex>

#include "debugger/debugger.h"

namespace Mercury::gfx {

namespace {

// Exact inverse of GPUI's BT.601 full-range YCbCr -> RGB matrix in
// gpui/src/platform/mac/shaders.metal (surface_fragment).
constexpr const char* kRgbaToNv12MetalSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

kernel void rgba_to_nv12(
    texture2d<float, access::read>  src      [[texture(0)]],
    texture2d<float, access::write> dst_y    [[texture(1)]],
    texture2d<float, access::write> dst_cbcr [[texture(2)]],
    uint2 gid [[thread_position_in_grid]]) {
  const uint w = dst_y.get_width();
  const uint h = dst_y.get_height();
  const uint x0 = gid.x * 2u;
  const uint y0 = gid.y * 2u;
  if (x0 >= w || y0 >= h) return;

  const uint x1 = min(x0 + 1u, w - 1u);
  const uint y1 = min(y0 + 1u, h - 1u);

  const float3 c00 = src.read(uint2(x0, y0)).rgb;
  const float3 c10 = src.read(uint2(x1, y0)).rgb;
  const float3 c01 = src.read(uint2(x0, y1)).rgb;
  const float3 c11 = src.read(uint2(x1, y1)).rgb;

  const float3 y_coeff = float3(0.299000f, 0.587000f, 0.114000f);
  dst_y.write(float4(saturate(dot(c00, y_coeff)), 0.0f, 0.0f, 1.0f), uint2(x0, y0));
  if (x0 + 1u < w) {
    dst_y.write(float4(saturate(dot(c10, y_coeff)), 0.0f, 0.0f, 1.0f), uint2(x1, y0));
  }
  if (y0 + 1u < h) {
    dst_y.write(float4(saturate(dot(c01, y_coeff)), 0.0f, 0.0f, 1.0f), uint2(x0, y1));
  }
  if (x0 + 1u < w && y0 + 1u < h) {
    dst_y.write(float4(saturate(dot(c11, y_coeff)), 0.0f, 0.0f, 1.0f), uint2(x1, y1));
  }

  const float3 avg = 0.25f * (c00 + c10 + c01 + c11);
  const float cb = saturate(-0.168736f * avg.r - 0.331264f * avg.g + 0.500000f * avg.b + 0.5f);
  const float cr = saturate( 0.500000f * avg.r - 0.418688f * avg.g - 0.081312f * avg.b + 0.5f);
  dst_cbcr.write(float4(cb, cr, 0.0f, 1.0f), gid);
}
)MSL";

}  // namespace

struct MetalViewportSurface::Impl {
  id<MTLDevice> device = nil;
  id<MTLCommandQueue> queue = nil;
  id<MTLComputePipelineState> pipeline = nil;
  CVMetalTextureCacheRef tex_cache = nullptr;

  mutable std::mutex mutex;
  uint32_t width = 0;
  uint32_t height = 0;
  uint64_t generation = 0;
  id<MTLTexture> color_textures[kColorSlots] = {nil, nil};
  CVPixelBufferRef pixel_buffers[kSurfaceSlots] = {nullptr, nullptr, nullptr};
  CVMetalTextureRef y_cv_textures[kSurfaceSlots] = {nullptr, nullptr, nullptr};
  CVMetalTextureRef cbcr_cv_textures[kSurfaceSlots] = {nullptr, nullptr,
                                                       nullptr};
  id<MTLTexture> y_textures[kSurfaceSlots] = {nil, nil, nil};
  id<MTLTexture> cbcr_textures[kSurfaceSlots] = {nil, nil, nil};

  int latest_ready_slot = -1;
  uint64_t latest_frame_id = 0;
  int next_write_slot = 0;
  int pending_conversions = 0;

  void ReleaseBuffersLocked() {
    ++generation;
    width = 0;
    height = 0;
    latest_ready_slot = -1;
    latest_frame_id = 0;
    next_write_slot = 0;
    pending_conversions = 0;
    for (int i = 0; i < kColorSlots; ++i) {
      color_textures[i] = nil;
    }
    for (int i = 0; i < kSurfaceSlots; ++i) {
      y_textures[i] = nil;
      cbcr_textures[i] = nil;
      if (y_cv_textures[i]) {
        CFRelease(y_cv_textures[i]);
        y_cv_textures[i] = nullptr;
      }
      if (cbcr_cv_textures[i]) {
        CFRelease(cbcr_cv_textures[i]);
        cbcr_cv_textures[i] = nullptr;
      }
      if (pixel_buffers[i]) {
        CFRelease(pixel_buffers[i]);
        pixel_buffers[i] = nullptr;
      }
    }
    if (tex_cache) {
      CVMetalTextureCacheFlush(tex_cache, 0);
    }
  }

  ~Impl() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      ReleaseBuffersLocked();
    }
    if (tex_cache) {
      CFRelease(tex_cache);
      tex_cache = nullptr;
    }
    pipeline = nil;
    queue = nil;
    device = nil;
  }
};

MetalViewportSurface::MetalViewportSurface(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

MetalViewportSurface::~MetalViewportSurface() = default;

std::shared_ptr<MetalViewportSurface> MetalViewportSurface::Create(
    void* mtl_device, void* mtl_queue) {
  @autoreleasepool {
    id<MTLDevice> device = mtl_device ? (__bridge id<MTLDevice>)mtl_device
                                      : MTLCreateSystemDefaultDevice();
    if (!device) return nullptr;
    id<MTLCommandQueue> queue = mtl_queue
                                    ? (__bridge id<MTLCommandQueue>)mtl_queue
                                    : [device newCommandQueue];
    if (!queue) return nullptr;

    NSError* err = nil;
    NSString* src = [NSString stringWithUTF8String:kRgbaToNv12MetalSource];
    id<MTLLibrary> lib =
        [device newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
      PDebug::warn("MetalViewportSurface: shader compile failed: {}",
                   err ? err.localizedDescription.UTF8String : "unknown");
      return nullptr;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"rgba_to_nv12"];
    if (!fn) return nullptr;
    id<MTLComputePipelineState> pipeline =
        [device newComputePipelineStateWithFunction:fn error:&err];
    if (!pipeline) {
      PDebug::warn("MetalViewportSurface: pipeline creation failed: {}",
                   err ? err.localizedDescription.UTF8String : "unknown");
      return nullptr;
    }

    CVMetalTextureCacheRef cache = nullptr;
    const CVReturn cv_rc = CVMetalTextureCacheCreate(
        kCFAllocatorDefault, nullptr, device, nullptr, &cache);
    if (cv_rc != kCVReturnSuccess || !cache) {
      PDebug::warn("MetalViewportSurface: CVMetalTextureCacheCreate failed: {}",
                   static_cast<int>(cv_rc));
      return nullptr;
    }

    auto impl = std::make_unique<Impl>();
    impl->device = device;
    impl->queue = queue;
    impl->pipeline = pipeline;
    impl->tex_cache = cache;
    return std::shared_ptr<MetalViewportSurface>(
        new MetalViewportSurface(std::move(impl)));
  }
}

bool MetalViewportSurface::Resize(uint32_t width, uint32_t height) {
  @autoreleasepool {
    const uint32_t w = std::max(2u, (width + 1u) & ~1u);
    const uint32_t h = std::max(2u, (height + 1u) & ~1u);

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->width == w && impl_->height == h &&
        impl_->color_textures[0] != nil && impl_->pixel_buffers[0] != nullptr) {
      return true;
    }
    impl_->ReleaseBuffersLocked();

    MTLTextureDescriptor* desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                     width:w
                                    height:h
                                 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    for (int i = 0; i < kColorSlots; ++i) {
      impl_->color_textures[i] = [impl_->device newTextureWithDescriptor:desc];
      if (!impl_->color_textures[i]) {
        impl_->ReleaseBuffersLocked();
        return false;
      }
    }

    NSDictionary* attrs = @{
      (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
      (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    NSDictionary* tex_attrs = @{
      (__bridge NSString*)kCVMetalTextureUsage :
          @(MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead),
    };

    for (int i = 0; i < kSurfaceSlots; ++i) {
      CVPixelBufferRef pb = nullptr;
      const CVReturn rc =
          CVPixelBufferCreate(kCFAllocatorDefault, w, h,
                              kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                              (__bridge CFDictionaryRef)attrs, &pb);
      if (rc != kCVReturnSuccess || !pb) {
        impl_->ReleaseBuffersLocked();
        return false;
      }
      impl_->pixel_buffers[i] = pb;

      CVMetalTextureRef y_cv = nullptr;
      const CVReturn y_rc = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, impl_->tex_cache, pb,
          (__bridge CFDictionaryRef)tex_attrs, MTLPixelFormatR8Unorm, w, h, 0,
          &y_cv);
      if (y_rc != kCVReturnSuccess || !y_cv) {
        impl_->ReleaseBuffersLocked();
        return false;
      }
      impl_->y_cv_textures[i] = y_cv;
      impl_->y_textures[i] = CVMetalTextureGetTexture(y_cv);

      CVMetalTextureRef cbcr_cv = nullptr;
      const CVReturn cbcr_rc = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, impl_->tex_cache, pb,
          (__bridge CFDictionaryRef)tex_attrs, MTLPixelFormatRG8Unorm, w / 2,
          h / 2, 1, &cbcr_cv);
      if (cbcr_rc != kCVReturnSuccess || !cbcr_cv) {
        impl_->ReleaseBuffersLocked();
        return false;
      }
      impl_->cbcr_cv_textures[i] = cbcr_cv;
      impl_->cbcr_textures[i] = CVMetalTextureGetTexture(cbcr_cv);
    }

    impl_->width = w;
    impl_->height = h;
    return true;
  }
}

void MetalViewportSurface::Reset() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->ReleaseBuffersLocked();
}

uint64_t MetalViewportSurface::ExternalColorTexture(int slot) const {
  if (slot < 0 || slot >= kColorSlots) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  id<MTLTexture> tex = impl_->color_textures[slot];
  if (!tex) return 0;
  return reinterpret_cast<uint64_t>((__bridge void*)tex);
}

uint64_t MetalViewportSurface::Generation() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->generation;
}

void MetalViewportSurface::ConvertFromSlotAsync(int color_slot,
                                                uint64_t frame_id,
                                                uint64_t generation) {
  if (color_slot < 0 || color_slot >= kColorSlots) return;
  @autoreleasepool {
    id<MTLTexture> src_tex = nil;
    id<MTLTexture> y_tex = nil;
    id<MTLTexture> cbcr_tex = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> pipeline = nil;
    uint32_t w = 0;
    uint32_t h = 0;
    int surf_slot = 0;

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (generation != impl_->generation || impl_->width < 2 ||
          impl_->height < 2) {
        return;
      }
      src_tex = impl_->color_textures[color_slot];
      if (!src_tex) return;
      surf_slot = impl_->next_write_slot;
      if (surf_slot == impl_->latest_ready_slot) {
        surf_slot = (surf_slot + 1) % kSurfaceSlots;
      }
      impl_->next_write_slot = (surf_slot + 1) % kSurfaceSlots;
      y_tex = impl_->y_textures[surf_slot];
      cbcr_tex = impl_->cbcr_textures[surf_slot];
      if (!y_tex || !cbcr_tex) return;
      queue = impl_->queue;
      pipeline = impl_->pipeline;
      w = impl_->width;
      h = impl_->height;
      ++impl_->pending_conversions;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (!cmd) {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (generation == impl_->generation && impl_->pending_conversions > 0) {
        --impl_->pending_conversions;
      }
      return;
    }
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setTexture:src_tex atIndex:0];
    [enc setTexture:y_tex atIndex:1];
    [enc setTexture:cbcr_tex atIndex:2];

    const NSUInteger gw = (w + 1u) / 2u;
    const NSUInteger gh = (h + 1u) / 2u;
    const MTLSize threads_per_group = MTLSizeMake(16, 16, 1);
    const MTLSize grid_size = MTLSizeMake(gw, gh, 1);
    [enc dispatchThreads:grid_size threadsPerThreadgroup:threads_per_group];
    [enc endEncoding];

    std::shared_ptr<MetalViewportSurface> self = shared_from_this();
    [cmd addCompletedHandler:^(id<MTLCommandBuffer> /*cb*/) {
      std::lock_guard<std::mutex> lock(self->impl_->mutex);
      if (generation == self->impl_->generation) {
        if (frame_id >= self->impl_->latest_frame_id) {
          self->impl_->latest_ready_slot = surf_slot;
          self->impl_->latest_frame_id = frame_id;
        }
        if (self->impl_->pending_conversions > 0) {
          --self->impl_->pending_conversions;
        }
      }
    }];
    [cmd commit];
  }
}

bool MetalViewportSurface::ConvertFromSlotAndWait(int color_slot,
                                                  uint64_t frame_id,
                                                  uint64_t generation,
                                                  int& out_surf_slot) {
  out_surf_slot = -1;
  if (color_slot < 0 || color_slot >= kColorSlots) return false;
  @autoreleasepool {
    id<MTLTexture> src_tex = nil;
    id<MTLTexture> y_tex = nil;
    id<MTLTexture> cbcr_tex = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> pipeline = nil;
    uint32_t w = 0;
    uint32_t h = 0;
    int surf_slot = 0;

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (generation != impl_->generation || impl_->width < 2 ||
          impl_->height < 2) {
        return false;
      }
      src_tex = impl_->color_textures[color_slot];
      if (!src_tex) return false;
      surf_slot = impl_->next_write_slot;
      if (surf_slot == impl_->latest_ready_slot) {
        surf_slot = (surf_slot + 1) % kSurfaceSlots;
      }
      impl_->next_write_slot = (surf_slot + 1) % kSurfaceSlots;
      y_tex = impl_->y_textures[surf_slot];
      cbcr_tex = impl_->cbcr_textures[surf_slot];
      if (!y_tex || !cbcr_tex) return false;
      queue = impl_->queue;
      pipeline = impl_->pipeline;
      w = impl_->width;
      h = impl_->height;
      ++impl_->pending_conversions;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (!cmd) {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (generation == impl_->generation && impl_->pending_conversions > 0) {
        --impl_->pending_conversions;
      }
      return false;
    }
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setTexture:src_tex atIndex:0];
    [enc setTexture:y_tex atIndex:1];
    [enc setTexture:cbcr_tex atIndex:2];

    const NSUInteger gw = (w + 1u) / 2u;
    const NSUInteger gh = (h + 1u) / 2u;
    const MTLSize threads_per_group = MTLSizeMake(16, 16, 1);
    const MTLSize grid_size = MTLSizeMake(gw, gh, 1);
    [enc dispatchThreads:grid_size threadsPerThreadgroup:threads_per_group];
    [enc endEncoding];

    [cmd commit];
    [cmd waitUntilCompleted];

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (generation == impl_->generation) {
        if (frame_id >= impl_->latest_frame_id) {
          impl_->latest_ready_slot = surf_slot;
          impl_->latest_frame_id = frame_id;
        }
        if (impl_->pending_conversions > 0) {
          --impl_->pending_conversions;
        }
      }
    }
    out_surf_slot = surf_slot;
    return [cmd status] == MTLCommandBufferStatusCompleted;
  }
}

void* MetalViewportSurface::AcquireLatest(int& out_w, int& out_h,
                                          uint64_t* out_frame_id) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->latest_ready_slot < 0 ||
      impl_->latest_ready_slot >= kSurfaceSlots) {
    return nullptr;
  }
  CVPixelBufferRef pb = impl_->pixel_buffers[impl_->latest_ready_slot];
  if (!pb) return nullptr;
  out_w = static_cast<int>(impl_->width);
  out_h = static_cast<int>(impl_->height);
  if (out_frame_id) *out_frame_id = impl_->latest_frame_id;
  return const_cast<void*>(CFRetain(pb));
}

uint32_t MetalViewportSurface::CreateMachPortForSlot(int slot) const {
  if (slot < 0 || slot >= kSurfaceSlots) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  CVPixelBufferRef pb = impl_->pixel_buffers[slot];
  if (!pb) return 0;
  IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
  if (!surf) return 0;
  return static_cast<uint32_t>(IOSurfaceCreateMachPort(surf));
}

bool MetalViewportSurface::LatestReadySlot(int& out_slot,
                                           uint64_t& out_frame_id,
                                           uint64_t& out_generation) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->latest_ready_slot < 0 ||
      impl_->latest_ready_slot >= kSurfaceSlots ||
      !impl_->pixel_buffers[impl_->latest_ready_slot]) {
    return false;
  }
  out_slot = impl_->latest_ready_slot;
  out_frame_id = impl_->latest_frame_id;
  out_generation = impl_->generation;
  return true;
}

void* MetalViewportSurface::AcquireSlot(int slot) const {
  if (slot < 0 || slot >= kSurfaceSlots) return nullptr;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  CVPixelBufferRef pb = impl_->pixel_buffers[slot];
  if (!pb) return nullptr;
  return const_cast<void*>(CFRetain(pb));
}

void MetalViewportSurface::MarkSlotReady(int slot, uint64_t frame_id) {
  if (slot < 0 || slot >= kSurfaceSlots) return;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!impl_->pixel_buffers[slot]) return;
  impl_->latest_ready_slot = slot;
  impl_->latest_frame_id = frame_id;
}

uint64_t MetalViewportSurface::LatestFrameId() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->latest_ready_slot >= 0 ? impl_->latest_frame_id : 0;
}

bool MetalViewportSurface::HasPendingConversion() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->pending_conversions > 0;
}

uint32_t MetalViewportSurface::Width() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->width;
}

uint32_t MetalViewportSurface::Height() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->height;
}

}  // namespace Mercury::gfx

#endif  // defined(__APPLE__) && !defined(__EMSCRIPTEN__)
