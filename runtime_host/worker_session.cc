// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "worker_session.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_set>
#include <vector>

#include "debugger/crash_reporter.h"
#include "debugger/sentry_reporting.h"
#include "ipc_codec.h"
#include "project/cooked_asset.h"
#include "ui/style_sheet.h"
#include "ui/uxml.h"
#include "version.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#endif

namespace Mercury::runtime_host {

namespace {

using nlohmann::json;

uint32_t CurrentPid() {
#if defined(_WIN32)
  return static_cast<uint32_t>(GetCurrentProcessId());
#else
  return static_cast<uint32_t>(getpid());
#endif
}

uint32_t SurfaceIdForName(const std::string& surface) {
  if (surface == "main_viewport") return 0;
  if (surface == "camera_preview") return 1;
  if (surface == "ui_builder") return 2;
  return 0;
}

bool IsValidSurfaceName(const std::string& surface) {
  return surface == "main_viewport" || surface == "camera_preview" ||
         surface == "ui_builder";
}

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
bool WriteNv12TestFrame(Mercury::gfx::MetalViewportSurface& surface, int slot,
                        uint64_t generation, uint64_t frame_seed,
                        uint64_t frame_id, uint64_t& out_checksum,
                        std::string& out_error) {
  void* pb_raw = surface.AcquireSlot(slot);
  if (!pb_raw) {
    out_error = "MetalViewportSurface::AcquireSlot returned nullptr";
    return false;
  }
  CVPixelBufferRef pb = static_cast<CVPixelBufferRef>(pb_raw);
  IOSurfaceRef iosurf = CVPixelBufferGetIOSurface(pb);
  if (!iosurf) {
    CFRelease(pb);
    out_error = "CVPixelBufferGetIOSurface returned nullptr";
    return false;
  }

  const kern_return_t lock_kr = IOSurfaceLock(iosurf, 0, nullptr);
  if (lock_kr != kIOReturnSuccess) {
    CFRelease(pb);
    out_error = "IOSurfaceLock failed";
    return false;
  }

  const uint32_t w = surface.Width();
  const uint32_t h = surface.Height();
  const uint32_t s0 = static_cast<uint32_t>(
      (generation * 2654435761ULL) ^ (frame_seed * 11400714819323198485ULL));
  const uint32_t s1 = static_cast<uint32_t>((generation >> 16) ^
                                            (frame_seed >> 32) ^ 0x9E3779B9u);

  uint8_t* plane0 =
      static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(iosurf, 0));
  const size_t bpr0 = IOSurfaceGetBytesPerRowOfPlane(iosurf, 0);
  uint8_t* plane1 =
      static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(iosurf, 1));
  const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(iosurf, 1);

  if (!plane0 || !plane1) {
    IOSurfaceUnlock(iosurf, 0, nullptr);
    CFRelease(pb);
    out_error = "IOSurface plane base address is null";
    return false;
  }

  uint64_t hash = kFnv1a64OffsetBasis;

  for (uint32_t y = 0; y < h; ++y) {
    uint8_t* row = plane0 + static_cast<size_t>(y) * bpr0;
    for (uint32_t x = 0; x < w; ++x) {
      row[x] = static_cast<uint8_t>(((x * 3u + y * 5u + s0) & 0xFEu) | 1u);
    }
    hash = Fnv1a64Update(hash, row, w);
  }

  const uint32_t uv_h = h / 2u;
  for (uint32_t y = 0; y < uv_h; ++y) {
    uint8_t* row = plane1 + static_cast<size_t>(y) * bpr1;
    for (uint32_t x = 0; x < w; ++x) {
      row[x] = static_cast<uint8_t>(((x * 7u + y * 3u + s1) & 0xFEu) | 1u);
    }
    hash = Fnv1a64Update(hash, row, w);
  }

  std::atomic_thread_fence(std::memory_order_release);
  IOSurfaceUnlock(iosurf, 0, nullptr);
  CFRelease(pb);

  surface.MarkSlotReady(slot, frame_id);
  out_checksum = hash;
  return true;
}
#endif

}  // namespace

WorkerSession::WorkerSession(SendFn send_fn
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
                             ,
                             MachPortSender* mach_sender
#endif
                             )
    : send_fn_(std::move(send_fn))
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      ,
      mach_sender_(mach_sender)
#endif
{
}

bool WorkerSession::SendMsg(const json& msg, int attach_fd,
                            std::string& out_error) {
  return send_fn_(msg, attach_fd, out_error);
}

bool WorkerSession::SendEvent(const std::string& event_name, json data,
                              int attach_fd, std::string& out_error) {
  return SendMsg(MakeEvent(event_name, std::move(data)), attach_fd, out_error);
}

bool WorkerSession::HandleRequest(const json& msg, bool& out_should_exit,
                                  std::string& out_error) {
  out_should_exit = false;
  if (!msg.is_object() || msg.value("kind", "") != "req") {
    return true;
  }

  const uint64_t req_id = msg.value("id", uint64_t{0});
  const std::string method = msg.value("method", std::string{});
  const json params = msg.contains("params") && msg["params"].is_object()
                          ? msg["params"]
                          : json::object();

  // Phase 0 methods (preserved 100% intact)
  if (method == "Handshake") return HandleHandshake(req_id, params, out_error);
  if (method == "Ping") return HandlePing(req_id, params, out_error);
  if (method == "ResizeSurface")
    return HandleResizeSurface(req_id, params, out_error);
  if (method == "RenderTestFrame")
    return HandleRenderTestFrame(req_id, params, out_error);
  if (method == "Shutdown") {
    if (!SendMsg(MakeOkResponse(req_id, json::object()), out_error)) {
      return false;
    }
    out_should_exit = true;
    return true;
  }

  // Phase 6 methods
  if (method == "SetProjectRoot")
    return HandleSetProjectRoot(req_id, params, out_error);
  if (method == "LoadCookedMap")
    return HandleLoadCookedMap(req_id, params, out_error);
  if (method == "ApplySceneDelta")
    return HandleApplySceneDelta(req_id, params, out_error);
  if (method == "SetSelectedUid")
    return HandleSetSelectedUid(req_id, params, out_error);
  if (method == "ReloadCookedAsset")
    return HandleReloadCookedAsset(req_id, params, out_error);
  if (method == "SetCamera") return HandleSetCamera(req_id, params, out_error);
  if (method == "RenderFrame")
    return HandleRenderFrame(req_id, params, out_error);
  if (method == "CaptureViewport")
    return HandleCaptureViewport(req_id, params, out_error);
  if (method == "RenderAssetPreview")
    return HandleRenderAssetPreview(req_id, params, out_error);
  if (method == "LoadCookedUi")
    return HandleLoadCookedUi(req_id, params, out_error);
  if (method == "UiPreviewPointer")
    return HandleUiPreviewPointer(req_id, params, out_error);
  if (method == "UiPreviewKey")
    return HandleUiPreviewKey(req_id, params, out_error);
  if (method == "PickAt") return HandlePickAt(req_id, params, out_error);
  if (method == "Raycast") return HandleRaycast(req_id, params, out_error);
  if (method == "GetNodeBounds")
    return HandleGetNodeBounds(req_id, params, out_error);
  if (method == "InspectAsset")
    return HandleInspectAsset(req_id, params, out_error);
  if (method == "BakeLightProbes")
    return HandleBakeLightProbes(req_id, params, out_error);
  if (method == "PreviewAudioClip")
    return HandlePreviewAudioClip(req_id, params, out_error);
  if (method == "StopAudioPreview")
    return HandleStopAudioPreview(req_id, params, out_error);
  if (method == "SetTelemetry")
    return HandleSetTelemetry(req_id, params, out_error);

  return SendMsg(MakeErrorResponse(req_id, "unknown method: " + method),
                 out_error);
}

bool WorkerSession::HandleHandshake(uint64_t req_id, const json& params,
                                    std::string& out_error) {
  const uint64_t proto_version = params.value("protocol_version", uint64_t{0});
  if (proto_version != 1) {
    return SendMsg(MakeErrorResponse(req_id, "unsupported protocol_version"),
                   out_error);
  }

  const std::string requested = params.value("transport", std::string{"shm"});
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (requested == "iosurface" && mach_sender_ && mach_sender_->IsConnected()) {
    active_transport_ = "iosurface";
  } else {
    active_transport_ = "shm";
  }
#else
  (void)requested;
  active_transport_ = "shm";
#endif

  skip_frame_checksum_ = params.value("skip_frame_checksum", false);
  SyncTelemetryRenderTags();

  json result{
      {"protocol_version", uint64_t{1}},
      {"engine_version", std::string(MERCURY_VERSION_STRING)},
      {"worker_pid", CurrentPid()},
      {"transport", active_transport_},
      {"skip_frame_checksum", skip_frame_checksum_},
      {"render_backend", CurrentRenderBackend()},
      {"render_pipeline", CurrentRenderPipeline()},
      {"surface_path", CurrentSurfacePath()},
  };
  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandlePing(uint64_t req_id, const json& params,
                               std::string& out_error) {
  const json nonce = params.contains("nonce") ? params["nonce"] : json(0);
  return SendMsg(MakeOkResponse(req_id, json{{"nonce", nonce}}), out_error);
}

bool WorkerSession::HandleResizeSurface(uint64_t req_id, const json& params,
                                        std::string& out_error) {
  const std::string surface_name =
      params.value("surface", std::string{"main_viewport"});
  if (!IsValidSurfaceName(surface_name)) {
    return SendMsg(
        MakeErrorResponse(req_id, "unknown surface: " + surface_name),
        out_error);
  }

  const uint32_t req_width = params.value("width", uint32_t{0});
  const uint32_t req_height = params.value("height", uint32_t{0});
  const double scale_factor = params.value("scale_factor", 1.0);

  if (req_width == 0 || req_height == 0 || req_width > 16384 ||
      req_height > 16384) {
    return SendMsg(MakeErrorResponse(req_id, "invalid surface dimensions"),
                   out_error);
  }

  SurfaceState& state = surfaces_[surface_name];
  state.surface_id = SurfaceIdForName(surface_name);
  state.generation += 1;
  state.scale_factor = scale_factor > 0.0 ? scale_factor : 1.0;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (active_transport_ == "iosurface" && mach_sender_ &&
      mach_sender_->IsConnected()) {
    state.uses_gpu_metal_surface = false;
    if (surface_name == "main_viewport") {
      std::shared_ptr<Mercury::gfx::MetalViewportSurface> gpu_surf;
      std::string gpu_err;
      if (renderer_.ResizeMainViewportMacOS(req_width, req_height, gpu_surf,
                                            gpu_err) &&
          gpu_surf) {
        state.metal_surface = std::move(gpu_surf);
        state.uses_gpu_metal_surface = true;
      }
    }

    if (!state.uses_gpu_metal_surface) {
      if (!state.metal_surface) {
        state.metal_surface = Mercury::gfx::MetalViewportSurface::Create();
        if (!state.metal_surface) {
          return SendMsg(MakeErrorResponse(
                             req_id, "failed to create MetalViewportSurface"),
                         out_error);
        }
      }

      state.metal_surface->Reset();
      if (!state.metal_surface->Resize(req_width, req_height)) {
        return SendMsg(
            MakeErrorResponse(req_id, "MetalViewportSurface::Resize failed"),
            out_error);
      }
    }

    const uint32_t actual_w = state.metal_surface->Width();
    const uint32_t actual_h = state.metal_surface->Height();
    state.width = actual_w;
    state.height = actual_h;
    state.stride = actual_w;

    uint32_t slot_ports[3] = {0, 0, 0};
    bool ports_ok = true;
    for (int s = 0; s < 3; ++s) {
      slot_ports[s] = state.metal_surface->CreateMachPortForSlot(s);
      if (slot_ports[s] == 0) ports_ok = false;
    }

    std::string mach_send_err;
    if (ports_ok) {
      ports_ok = mach_sender_->SendSurfacePorts(
          slot_ports, state.generation, state.surface_id, 3, mach_send_err);
    } else {
      mach_send_err = "CreateMachPortForSlot returned MACH_PORT_NULL";
    }

    for (int s = 0; s < 3; ++s) {
      MachPortSender::DeallocatePort(slot_ports[s]);
    }

    if (!ports_ok) {
      Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kError,
                                  "runtime_host.surface", mach_send_err);
      return SendMsg(MakeErrorResponse(req_id, mach_send_err), out_error);
    }
    if (surface_name == "main_viewport") {
      SyncTelemetryRenderTags();
    }

    if (!SendEvent("SurfaceAllocated",
                   json{
                       {"surface", surface_name},
                       {"generation", state.generation},
                       {"width", actual_w},
                       {"height", actual_h},
                       {"stride", actual_w},
                       {"slot_count", uint32_t{3}},
                       {"pixel_format", "nv12_iosurface"},
                       {"mach_slot_count", uint32_t{3}},
                   },
                   out_error)) {
      return false;
    }

    return SendMsg(MakeOkResponse(req_id,
                                  json{
                                      {"generation", state.generation},
                                      {"width", actual_w},
                                      {"height", actual_h},
                                      {"stride", actual_w},
                                      {"pixel_format", "nv12_iosurface"},
                                      {"slot_count", uint32_t{3}},
                                  }),
                   out_error);
  }
#endif

  std::string alloc_err;
  if (!state.shm_ring.Allocate(req_width, req_height, alloc_err)) {
    Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kError,
                                "runtime_host.surface", alloc_err);
    return SendMsg(MakeErrorResponse(req_id, alloc_err), out_error);
  }
  if (surface_name == "main_viewport") {
    SyncTelemetryRenderTags();
  }

  state.width = state.shm_ring.Width();
  state.height = state.shm_ring.Height();
  state.stride = state.shm_ring.Stride();

  json alloc_data{
      {"surface", surface_name},     {"generation", state.generation},
      {"width", state.width},        {"height", state.height},
      {"stride", state.stride},      {"slot_count", ShmRing::kSlotCount},
      {"pixel_format", "bgra8_shm"},
  };
  if (!state.shm_ring.Name().empty()) {
    alloc_data["shm_name"] = state.shm_ring.Name();
  }

  if (!SendEvent("SurfaceAllocated", std::move(alloc_data), state.shm_ring.Fd(),
                 out_error)) {
    return false;
  }

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"generation", state.generation},
                                    {"width", state.width},
                                    {"height", state.height},
                                    {"stride", state.stride},
                                    {"pixel_format", "bgra8_shm"},
                                    {"slot_count", ShmRing::kSlotCount},
                                }),
                 out_error);
}

bool WorkerSession::HandleRenderTestFrame(uint64_t req_id, const json& params,
                                          std::string& out_error) {
  const std::string surface_name =
      params.value("surface", std::string{"main_viewport"});
  const uint64_t frame_seed = params.value("frame_seed", uint64_t{0});

  auto it = surfaces_.find(surface_name);
  if (it == surfaces_.end() || it->second.generation == 0) {
    return SendMsg(MakeErrorResponse(req_id, "surface not allocated"),
                   out_error);
  }

  SurfaceState& state = it->second;
  const uint32_t slot = static_cast<uint32_t>(state.frame_counter % 3u);
  const uint64_t frame_id = ++state.frame_counter;
  uint64_t checksum = 0;

  bool rendered = false;
  std::string render_err;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (active_transport_ == "iosurface") {
    if (!state.metal_surface) {
      render_err = "MetalViewportSurface not initialized";
    } else {
      rendered = WriteNv12TestFrame(*state.metal_surface,
                                    static_cast<int>(slot), state.generation,
                                    frame_seed, frame_id, checksum, render_err);
    }
  } else
#endif
  {
    rendered = state.shm_ring.WriteTestFrame(slot, state.generation, frame_seed,
                                             checksum);
    if (!rendered) render_err = "ShmRing::WriteTestFrame failed";
  }

  if (!rendered) {
    return SendMsg(MakeErrorResponse(req_id, render_err), out_error);
  }

  if (!SendEvent("FrameReady",
                 json{
                     {"surface", surface_name},
                     {"generation", state.generation},
                     {"slot", slot},
                     {"frame_id", frame_id},
                     {"width", state.width},
                     {"height", state.height},
                     {"checksum", checksum},
                 },
                 out_error)) {
    return false;
  }

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"frame_id", frame_id},
                                    {"generation", state.generation},
                                    {"slot", slot},
                                    {"checksum", checksum},
                                }),
                 out_error);
}

bool WorkerSession::RenderAndPublishSurface(const std::string& surface_name,
                                            json& out_frame_meta,
                                            std::string& out_render_error,
                                            bool& out_send_ok,
                                            std::string& out_send_error,
                                            bool skip_checksum) {
  out_send_ok = true;
  auto it = surfaces_.find(surface_name);
  if (it == surfaces_.end() || it->second.generation == 0) {
    out_render_error = "surface not allocated: " + surface_name;
    return false;
  }

  // Emit BoundsUpdated event if any async model preloads completed.
  json updated_bounds = renderer_.Scene().PollAsyncModelBounds();
  if (updated_bounds.is_array() && !updated_bounds.empty()) {
    if (!SendEvent("BoundsUpdated", json{{"bounds", std::move(updated_bounds)}},
                   out_send_error)) {
      out_send_ok = false;
      return false;
    }
  }

  SurfaceState& state = it->second;
  const bool effective_skip_checksum = skip_checksum || skip_frame_checksum_;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (active_transport_ == "iosurface" && surface_name == "main_viewport" &&
      state.uses_gpu_metal_surface && state.metal_surface) {
    int gpu_slot = -1;
    uint64_t gpu_frame_id = 0;
    std::string backend;
    if (!renderer_.RenderMainViewportMacOS(gpu_slot, gpu_frame_id, backend,
                                           out_render_error)) {
      return false;
    }
    const uint32_t slot = static_cast<uint32_t>(gpu_slot);
    const uint64_t frame_id = ++state.frame_counter;
    uint64_t checksum = 0;
    if (!effective_skip_checksum) {
      if (!HostRenderer::ComputeNv12SurfaceChecksum(
              *state.metal_surface, gpu_slot, checksum, out_render_error)) {
        return false;
      }
    }

    if (!SendEvent("FrameReady",
                   json{
                       {"surface", surface_name},
                       {"generation", state.generation},
                       {"slot", slot},
                       {"frame_id", frame_id},
                       {"width", state.width},
                       {"height", state.height},
                       {"checksum", checksum},
                   },
                   out_send_error)) {
      out_send_ok = false;
      return false;
    }

    out_frame_meta = json{
        {"frame_id", frame_id},   {"generation", state.generation},
        {"slot", slot},           {"width", state.width},
        {"height", state.height}, {"checksum", checksum},
        {"backend", backend},     {"zero_copy", true},
    };
    return true;
  }
#endif

  std::vector<uint8_t> rgba;
  std::string backend;
  bool ok = false;

  if (surface_name == "main_viewport") {
    ok = renderer_.RenderMainViewport(state.width, state.height, rgba, backend,
                                      out_render_error);
  } else if (surface_name == "camera_preview") {
    ok = renderer_.RenderCameraPreview(state.width, state.height, rgba, backend,
                                       out_render_error);
  } else if (surface_name == "ui_builder") {
    ok = renderer_.RenderUiBuilder(ui_, state.width, state.height, rgba,
                                   backend, out_render_error);
  } else {
    out_render_error = "unknown surface: " + surface_name;
    return false;
  }

  if (!ok) return false;

  const uint32_t slot = static_cast<uint32_t>(state.frame_counter % 3u);
  const uint64_t frame_id = ++state.frame_counter;
  uint64_t checksum = 0;
  bool written = false;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (active_transport_ == "iosurface") {
    if (!state.metal_surface) {
      out_render_error = "MetalViewportSurface not initialized";
      return false;
    }
    written = HostRenderer::WriteRgbaToNv12Surface(
        *state.metal_surface, static_cast<int>(slot), frame_id, rgba.data(),
        state.width, state.height, checksum, out_render_error,
        !effective_skip_checksum);
  } else
#endif
  {
    written = state.shm_ring.WriteRgbaFrame(slot, rgba.data(), state.width,
                                            state.height, checksum);
    if (!written) out_render_error = "ShmRing::WriteRgbaFrame failed";
  }

  if (!written) return false;

  if (!SendEvent("FrameReady",
                 json{
                     {"surface", surface_name},
                     {"generation", state.generation},
                     {"slot", slot},
                     {"frame_id", frame_id},
                     {"width", state.width},
                     {"height", state.height},
                     {"checksum", checksum},
                 },
                 out_send_error)) {
    out_send_ok = false;
    return false;
  }

  out_frame_meta = json{
      {"frame_id", frame_id},   {"generation", state.generation},
      {"slot", slot},           {"width", state.width},
      {"height", state.height}, {"checksum", checksum},
      {"backend", backend},     {"zero_copy", false},
  };
  return true;
}

bool WorkerSession::HandleSetProjectRoot(uint64_t req_id, const json& params,
                                         std::string& out_error) {
  const std::string project_root = params.value("project_root", std::string{});
  const std::string cooked_profile =
      params.value("cooked_profile", std::string{});

  std::string proj_name;
  bool has_mproj = false;
  std::string err;
  if (!renderer_.Scene().SetProjectRoot(project_root, cooked_profile, proj_name,
                                        has_mproj, err)) {
    Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kWarn,
                                "runtime_host.scene",
                                "SetProjectRoot failed: " + err);
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  auto proj = renderer_.Scene().GetProject();
  ui_.SetProject(proj);
  audio_.SetProject(proj);

  crash_project_name_ = proj_name;
  Mercury::CrashReporter::SetContext(crash_project_name_, crash_map_path_);
  Mercury::CrashReporter::RecordBreadcrumb("Runtime host set project root");
  SyncTelemetryRenderTags();

  return SendMsg(
      MakeOkResponse(
          req_id,
          json{
              {"project_root", renderer_.Scene().ProjectRootPath().string()},
              {"project_name", proj_name},
              {"cooked_profile", renderer_.Scene().CookedProfile()},
              {"has_mproj", has_mproj},
          }),
      out_error);
}

bool WorkerSession::HandleLoadCookedMap(uint64_t req_id, const json& params,
                                        std::string& out_error) {
  if (!params.contains("flatbuf_bytes")) {
    return SendMsg(MakeErrorResponse(req_id, "missing flatbuf_bytes"),
                   out_error);
  }

  std::vector<uint8_t> bytes;
  std::string err;
  if (!ExtractBinary(params["flatbuf_bytes"], bytes, &err)) {
    return SendMsg(MakeErrorResponse(req_id, "invalid flatbuf_bytes: " + err),
                   out_error);
  }

  const std::string map_path = params.value("map_path", std::string{});
  uint64_t node_count = 0;
  uint64_t root_uid = 0;
  if (!renderer_.Scene().LoadCookedMap(bytes, map_path, node_count, root_uid,
                                       err)) {
    Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kWarn,
                                "runtime_host.scene",
                                "LoadCookedMap failed: " + err);
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  crash_map_path_ = map_path;
  Mercury::CrashReporter::SetContext(crash_project_name_, crash_map_path_);
  Mercury::CrashReporter::RecordBreadcrumb("Runtime host loaded cooked map");

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"node_count", node_count},
                                    {"root_uid", root_uid},
                                    {"map_path", map_path},
                                }),
                 out_error);
}

bool WorkerSession::HandleApplySceneDelta(uint64_t req_id, const json& params,
                                          std::string& out_error) {
  DeltaSummary summary;
  std::string err;
  if (!renderer_.Scene().ApplySceneDelta(params, summary, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"applied_added", summary.added},
                                    {"applied_updated", summary.updated},
                                    {"applied_removed", summary.removed},
                                    {"applied_transforms", summary.transforms},
                                    {"node_count", summary.node_count},
                                    {"fast_path", summary.fast_path},
                                }),
                 out_error);
}

bool WorkerSession::HandleSetSelectedUid(uint64_t req_id, const json& params,
                                         std::string& out_error) {
  uint64_t uid = 0;
  if (params.contains("uid") && !params["uid"].is_null()) {
    if (!params["uid"].is_number_unsigned() &&
        !params["uid"].is_number_integer()) {
      return SendMsg(MakeErrorResponse(req_id, "uid must be an integer"),
                     out_error);
    }
    uid = params["uid"].get<uint64_t>();
  }

  const bool found = renderer_.Scene().SetSelectedUid(uid);
  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"selected_uid", uid},
                                    {"found", found},
                                }),
                 out_error);
}

bool WorkerSession::HandleReloadCookedAsset(uint64_t req_id, const json& params,
                                            std::string& out_error) {
  const std::string res_path = params.value("res_path", std::string{});
  if (res_path.empty()) {
    return SendMsg(MakeErrorResponse(req_id, "missing res_path"), out_error);
  }
  if (!params.contains("data")) {
    return SendMsg(MakeErrorResponse(req_id, "missing data"), out_error);
  }

  std::vector<uint8_t> bytes;
  std::string err;
  if (!ExtractBinary(params["data"], bytes, &err)) {
    return SendMsg(MakeErrorResponse(req_id, "invalid data: " + err),
                   out_error);
  }

  std::string kind;
  uint64_t reloaded_count = 0;
  if (!renderer_.Scene().ReloadCookedAsset(res_path, bytes, kind,
                                           reloaded_count, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  // Also propagate cooked UI updates into the live UI Builder preview.
  if (kind == "StyleSheet") {
    std::string ui_err;
    if (auto sheet = UI::StyleSheet::LoadCooked(bytes, &ui_err)) {
      sheet->path = res_path;
      ui_.ReloadStyleSheet(res_path, std::move(sheet));
    }
  } else if (kind == "VisualTreeAsset") {
    std::string ui_err;
    if (auto tree = UI::VisualTreeAsset::LoadCooked(bytes, &ui_err)) {
      tree->path = res_path;
      ui_.ReloadUxml(res_path, std::move(tree));
    }
  }

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"res_path", res_path},
                                    {"kind", kind},
                                    {"reloaded_count", reloaded_count},
                                }),
                 out_error);
}

bool WorkerSession::HandleSetCamera(uint64_t req_id, const json& params,
                                    std::string& out_error) {
  const std::string surface_name =
      params.value("surface", std::string{"main_viewport"});
  const bool render_immediately = params.value("render_immediately", true);
  const bool skip_checksum = params.value("skip_checksum", false);

  if (surface_name == "camera_preview") {
    renderer_.Scene().ApplyCameraParams(params,
                                        renderer_.Scene().PreviewCameraState());
  } else {
    renderer_.Scene().ApplyCameraParams(params, renderer_.Scene().MainCamera());
    renderer_.Scene().SyncDefaultCameraEntity();
  }

  json result{
      {"surface", surface_name},
      {"rendered", false},
  };

  auto it = surfaces_.find(surface_name);
  if (render_immediately && it != surfaces_.end() &&
      it->second.generation > 0) {
    json meta;
    std::string render_err;
    bool send_ok = true;
    if (RenderAndPublishSurface(surface_name, meta, render_err, send_ok,
                                out_error, skip_checksum)) {
      result["rendered"] = true;
      result["frame_id"] = meta["frame_id"];
      result["generation"] = meta["generation"];
      result["slot"] = meta["slot"];
      result["checksum"] = meta["checksum"];
      result["backend"] = meta["backend"];
      if (meta.contains("zero_copy")) result["zero_copy"] = meta["zero_copy"];
    } else if (!send_ok) {
      return false;
    } else {
      return SendMsg(MakeErrorResponse(req_id, render_err), out_error);
    }
  }

  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandleRenderFrame(uint64_t req_id, const json& params,
                                      std::string& out_error) {
  const std::string surface_name =
      params.value("surface", std::string{"main_viewport"});
  const bool skip_checksum = params.value("skip_checksum", false);

  json meta;
  std::string render_err;
  bool send_ok = true;
  if (!RenderAndPublishSurface(surface_name, meta, render_err, send_ok,
                               out_error, skip_checksum)) {
    if (!send_ok) return false;
    Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kWarn,
                                "runtime_host.render",
                                "RenderFrame failed: " + render_err);
    return SendMsg(MakeErrorResponse(req_id, render_err), out_error);
  }

  return SendMsg(MakeOkResponse(req_id, std::move(meta)), out_error);
}

bool WorkerSession::HandleCaptureViewport(uint64_t req_id, const json& params,
                                          std::string& out_error) {
  uint32_t width = params.value("width", uint32_t{0});
  uint32_t height = params.value("height", uint32_t{0});
  if (width == 0 || height == 0) {
    auto it = surfaces_.find("main_viewport");
    if (it != surfaces_.end() && it->second.width > 0 &&
        it->second.height > 0) {
      if (width == 0) width = it->second.width;
      if (height == 0) height = it->second.height;
    } else {
      if (width == 0) width = 640;
      if (height == 0) height = 360;
    }
  }
  if (width > 8192 || height > 8192) {
    return SendMsg(MakeErrorResponse(req_id, "capture dimensions exceed 8192"),
                   out_error);
  }

  const std::string format = params.value("format", std::string{"png"});
  if (format != "png") {
    return SendMsg(
        MakeErrorResponse(req_id, "unsupported capture format: " + format),
        out_error);
  }

  // Save/restore camera state via RAII guard when camera_override is provided.
  const ViewportCameraState saved_cam = renderer_.Scene().MainCamera();
  struct CamGuard {
    HostMapScene& scene;
    ViewportCameraState saved;
    bool active = false;
    ~CamGuard() {
      if (active) scene.SetMainCamera(saved);
    }
  } guard{renderer_.Scene(), saved_cam, false};

  if (params.contains("camera_override") &&
      params["camera_override"].is_object()) {
    ViewportCameraState overridden = saved_cam;
    renderer_.Scene().ApplyCameraParams(params["camera_override"], overridden);
    renderer_.Scene().SetMainCamera(overridden);
    guard.active = true;
  }

  std::vector<uint8_t> rgba;
  std::string backend;
  std::string err;
  if (!renderer_.RenderMainViewport(width, height, rgba, backend, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  std::vector<uint8_t> png_bytes;
  if (!EncodeRgbaToPng(rgba.data(), static_cast<int>(width),
                       static_cast<int>(height), png_bytes)) {
    return SendMsg(MakeErrorResponse(req_id, "PNG encoding failed"), out_error);
  }

  return SendMsg(
      MakeOkResponse(req_id,
                     json{
                         {"png_bytes", MakeBinary(std::move(png_bytes))},
                         {"width", width},
                         {"height", height},
                         {"format", "png"},
                         {"backend", backend},
                     }),
      out_error);
}

bool WorkerSession::HandleRenderAssetPreview(uint64_t req_id,
                                             const json& params,
                                             std::string& out_error) {
  const std::string res_path = params.value("res_path", std::string{});
  const float yaw = params.value("yaw", 30.0f);
  const float pitch = params.value("pitch", -20.0f);
  const float zoom = params.value("zoom", 1.0f);
  const uint32_t width = params.value("width", uint32_t{256});
  const uint32_t height = params.value("height", uint32_t{256});

  std::vector<uint8_t> rgba;
  std::string backend;
  std::string err;
  if (!renderer_.RenderAssetPreview(res_path, yaw, pitch, zoom, width, height,
                                    rgba, backend, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  std::vector<uint8_t> png_bytes;
  if (!EncodeRgbaToPng(rgba.data(), static_cast<int>(width),
                       static_cast<int>(height), png_bytes)) {
    return SendMsg(MakeErrorResponse(req_id, "PNG encoding failed"), out_error);
  }

  return SendMsg(
      MakeOkResponse(req_id,
                     json{
                         {"png_bytes", MakeBinary(std::move(png_bytes))},
                         {"width", width},
                         {"height", height},
                         {"format", "png"},
                         {"backend", backend},
                     }),
      out_error);
}

bool WorkerSession::HandleLoadCookedUi(uint64_t req_id, const json& params,
                                       std::string& out_error) {
  if (!params.contains("uxml_fb")) {
    return SendMsg(MakeErrorResponse(req_id, "missing uxml_fb"), out_error);
  }

  std::vector<uint8_t> uxml_bytes;
  std::string err;
  if (!ExtractBinary(params["uxml_fb"], uxml_bytes, &err)) {
    return SendMsg(MakeErrorResponse(req_id, "invalid uxml_fb: " + err),
                   out_error);
  }

  std::vector<std::vector<uint8_t>> uss_list;
  if (params.contains("uss_fbs") && params["uss_fbs"].is_array()) {
    uss_list.reserve(params["uss_fbs"].size());
    for (size_t i = 0; i < params["uss_fbs"].size(); ++i) {
      std::vector<uint8_t> sheet_bytes;
      if (!ExtractBinary(params["uss_fbs"][i], sheet_bytes, &err)) {
        return SendMsg(
            MakeErrorResponse(
                req_id, "invalid uss_fbs[" + std::to_string(i) + "]: " + err),
            out_error);
      }
      uss_list.push_back(std::move(sheet_bytes));
    }
  }

  const uint32_t canvas_w = params.value("canvas_w", uint32_t{1280});
  const uint32_t canvas_h = params.value("canvas_h", uint32_t{720});
  const std::string theme = params.value("theme", std::string{});
  glm::vec4 bg(0.12f, 0.12f, 0.14f, 1.0f);
  if (params.contains("background")) {
    ParseVec4(params["background"], bg);
  }

  std::vector<UiLayoutRect> rects;
  if (!ui_.LoadCookedUi(uxml_bytes, uss_list, canvas_w, canvas_h, theme, bg,
                        rects, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  json result{
      {"layout_rects", HostUi::LayoutRectsToJson(rects)},
      {"canvas_w", static_cast<uint32_t>(ui_.CanvasSize().x)},
      {"canvas_h", static_cast<uint32_t>(ui_.CanvasSize().y)},
      {"rendered", false},
  };

  auto it = surfaces_.find("ui_builder");
  if (it != surfaces_.end() && it->second.generation > 0) {
    json meta;
    std::string render_err;
    bool send_ok = true;
    if (RenderAndPublishSurface("ui_builder", meta, render_err, send_ok,
                                out_error)) {
      result["rendered"] = true;
      result["frame_id"] = meta["frame_id"];
      result["generation"] = meta["generation"];
      result["slot"] = meta["slot"];
      result["checksum"] = meta["checksum"];
    } else if (!send_ok) {
      return false;
    }
  }

  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandleUiPreviewPointer(uint64_t req_id, const json& params,
                                           std::string& out_error) {
  const std::string kind = params.value("kind", std::string{"move"});
  const float x = params.value("x", 0.0f);
  const float y = params.value("y", 0.0f);
  const int button = params.value("button", 0);
  const float wheel_x = params.value("wheel_x", 0.0f);
  const float wheel_y = params.value("wheel_y", 0.0f);
  const int mods = params.value("mods", 0);

  std::string err;
  if (!ui_.DispatchPointer(kind, x, y, button, wheel_x, wheel_y, mods, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  json result{
      {"rendered", false},
      {"hovered_name", ui_.HoveredElementName()},
      {"focused_name", ui_.FocusedElementName()},
      {"layout_rects", HostUi::LayoutRectsToJson(ui_.CollectLayoutRects())},
  };

  auto it = surfaces_.find("ui_builder");
  if (it != surfaces_.end() && it->second.generation > 0) {
    json meta;
    std::string render_err;
    bool send_ok = true;
    if (RenderAndPublishSurface("ui_builder", meta, render_err, send_ok,
                                out_error)) {
      result["rendered"] = true;
      result["frame_id"] = meta["frame_id"];
      result["checksum"] = meta["checksum"];
    } else if (!send_ok) {
      return false;
    }
  }

  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandleUiPreviewKey(uint64_t req_id, const json& params,
                                       std::string& out_error) {
  const int key = params.value("key", -1);
  const int mods = params.value("mods", 0);
  const bool pressed = params.value("pressed", true);
  const uint32_t character = params.value("character", uint32_t{0});

  std::string err;
  if (!ui_.DispatchKey(key, mods, pressed, character, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  json result{
      {"rendered", false},
      {"focused_name", ui_.FocusedElementName()},
  };

  auto it = surfaces_.find("ui_builder");
  if (it != surfaces_.end() && it->second.generation > 0) {
    json meta;
    std::string render_err;
    bool send_ok = true;
    if (RenderAndPublishSurface("ui_builder", meta, render_err, send_ok,
                                out_error)) {
      result["rendered"] = true;
      result["frame_id"] = meta["frame_id"];
      result["checksum"] = meta["checksum"];
    } else if (!send_ok) {
      return false;
    }
  }

  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandlePickAt(uint64_t req_id, const json& params,
                                 std::string& out_error) {
  if (!params.contains("x") || !params.contains("y") ||
      !params["x"].is_number() || !params["y"].is_number()) {
    return SendMsg(MakeErrorResponse(req_id, "PickAt requires numeric x and y"),
                   out_error);
  }
  const float x = params["x"].get<float>();
  const float y = params["y"].get<float>();

  float w = params.value("viewport_width", 0.0f);
  float h = params.value("viewport_height", 0.0f);
  if (w <= 0.0f || h <= 0.0f) {
    auto it = surfaces_.find("main_viewport");
    if (it != surfaces_.end() && it->second.width > 0 &&
        it->second.height > 0) {
      if (w <= 0.0f) w = static_cast<float>(it->second.width);
      if (h <= 0.0f) h = static_cast<float>(it->second.height);
    } else {
      if (w <= 0.0f) w = 1280.0f;
      if (h <= 0.0f) h = 720.0f;
    }
  }

  const PickResult pick = renderer_.Scene().PickAt(x, y, w, h);
  json result;
  if (pick.uid.has_value()) {
    result["uid"] = *pick.uid;
    result["distance"] = pick.distance;
    result["point"] = Vec3ToJson(pick.point);
  } else {
    result["uid"] = nullptr;
  }
  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandleRaycast(uint64_t req_id, const json& params,
                                  std::string& out_error) {
  glm::vec3 origin(0.0f);
  glm::vec3 dir(0.0f);
  if (!params.contains("origin") || !ParseVec3(params["origin"], origin)) {
    return SendMsg(
        MakeErrorResponse(req_id, "Raycast requires origin: [x,y,z]"),
        out_error);
  }
  const char* dir_key = params.contains("dir") ? "dir" : "direction";
  if (!params.contains(dir_key) || !ParseVec3(params[dir_key], dir)) {
    return SendMsg(MakeErrorResponse(req_id, "Raycast requires dir: [x,y,z]"),
                   out_error);
  }
  if (glm::length(dir) < 1e-6f) {
    return SendMsg(MakeErrorResponse(req_id, "Raycast dir must be non-zero"),
                   out_error);
  }

  const float max_distance = params.value("max_distance", 10000.0f);
  if (!std::isfinite(max_distance) || max_distance < 0.0f) {
    return SendMsg(
        MakeErrorResponse(req_id,
                          "max_distance must be a non-negative finite number"),
        out_error);
  }

  std::unordered_set<uint64_t> exclude_uids;
  if (params.contains("exclude_uids") && params["exclude_uids"].is_array()) {
    for (const auto& u : params["exclude_uids"]) {
      if (u.is_number_unsigned() || u.is_number_integer()) {
        exclude_uids.insert(u.get<uint64_t>());
      }
    }
  }

  const auto hit =
      renderer_.Scene().Raycast(origin, dir, max_distance, exclude_uids);
  json result;
  if (hit.has_value()) {
    result["hit"] = json{
        {"uid", hit->uid},
        {"point", Vec3ToJson(hit->point)},
        {"normal", Vec3ToJson(hit->normal)},
        {"distance", hit->distance},
    };
  } else {
    result["hit"] = nullptr;
  }
  return SendMsg(MakeOkResponse(req_id, std::move(result)), out_error);
}

bool WorkerSession::HandleGetNodeBounds(uint64_t req_id, const json& params,
                                        std::string& out_error) {
  // Poll any async model completions and emit BoundsUpdated if ready.
  json async_bounds = renderer_.Scene().PollAsyncModelBounds();
  if (async_bounds.is_array() && !async_bounds.empty()) {
    if (!SendEvent("BoundsUpdated", json{{"bounds", std::move(async_bounds)}},
                   out_error)) {
      return false;
    }
  }

  std::vector<uint64_t> uids;
  if (params.contains("uids") && params["uids"].is_array()) {
    uids.reserve(params["uids"].size());
    for (const auto& u : params["uids"]) {
      if (u.is_number_unsigned() || u.is_number_integer()) {
        uids.push_back(u.get<uint64_t>());
      }
    }
  }

  json bounds = renderer_.Scene().QueryNodeBounds(uids);
  return SendMsg(MakeOkResponse(req_id, json{{"bounds", std::move(bounds)}}),
                 out_error);
}

bool WorkerSession::HandleInspectAsset(uint64_t req_id, const json& params,
                                       std::string& out_error) {
  const std::string res_path = params.value("res_path", std::string{});
  if (res_path.empty()) {
    return SendMsg(MakeErrorResponse(req_id, "InspectAsset requires res_path"),
                   out_error);
  }

  json metadata;
  std::string err;
  if (!renderer_.Scene().InspectAsset(res_path, metadata, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"res_path", res_path},
                                    {"metadata", std::move(metadata)},
                                }),
                 out_error);
}

bool WorkerSession::HandleBakeLightProbes(uint64_t req_id, const json& params,
                                          std::string& out_error) {
  bool send_failed = false;
  auto progress_cb = [&](const std::string& stage, float progress,
                         uint64_t probes_count) {
    if (send_failed) return;
    json evt{
        {"stage", stage},
        {"progress", progress},
        {"probes_count", probes_count},
    };
    if (!SendEvent("BakeProgress", std::move(evt), out_error)) {
      send_failed = true;
    }
  };

  BakeProbesSummary summary;
  std::string err;
  if (!renderer_.Scene().BakeLightProbes(params, progress_cb, summary, err)) {
    if (send_failed) return false;
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }
  if (send_failed) return false;

  return SendMsg(
      MakeOkResponse(
          req_id,
          json{
              {"probes_count", summary.probes_count},
              {"brick_count", summary.brick_count},
              {"cells", json::array({summary.cells.x, summary.cells.y,
                                     summary.cells.z})},
              {"cooked_bytes", MakeBinary(std::move(summary.cooked_bytes))},
          }),
      out_error);
}

bool WorkerSession::HandlePreviewAudioClip(uint64_t req_id, const json& params,
                                           std::string& out_error) {
  const std::string res_path = params.value("res_path", std::string{});
  const float volume = params.value("volume", 1.0f);
  const bool loop = params.value("loop", false);

  AudioPreviewStatus status;
  std::string err;
  if (!audio_.PreviewAudioClip(res_path, volume, loop, status, err)) {
    return SendMsg(MakeErrorResponse(req_id, err), out_error);
  }

  return SendMsg(MakeOkResponse(req_id,
                                json{
                                    {"res_path", res_path},
                                    {"playing", status.playing},
                                    {"duration", status.duration},
                                    {"backend", status.backend},
                                }),
                 out_error);
}

bool WorkerSession::HandleStopAudioPreview(uint64_t req_id, const json&,
                                           std::string& out_error) {
  const bool stopped = audio_.StopAudioPreview();
  return SendMsg(MakeOkResponse(req_id, json{{"stopped", stopped}}), out_error);
}

bool WorkerSession::HandleSetTelemetry(uint64_t req_id, const json& params,
                                       std::string& out_error) {
  const bool crash_reports = params.value("crash_reports", false);
  Mercury::Sentry::TelemetryPreferences prefs{};
  prefs.crash_reports = crash_reports;
  Mercury::Sentry::SetPreferences(prefs);
  SyncTelemetryRenderTags();
  return SendMsg(
      MakeOkResponse(req_id, json{{"ok", true},
                                  {"crash_reports",
                                   Mercury::Sentry::CrashReportsEnabled()}}),
      out_error);
}

std::string WorkerSession::CurrentRenderBackend() const {
  if (const char* sw = std::getenv("MERCURY_RUNTIME_HOST_SOFTWARE");
      sw && sw[0] != '\0' && std::strcmp(sw, "0") != 0) {
    return "software";
  }
  if (const char* env_backend = std::getenv("MERCURY_BGFX_BACKEND");
      env_backend && env_backend[0] != '\0') {
    std::string b(env_backend);
    std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    if (b == "metal") return "metal";
    if (b == "vulkan" || b == "vk") return "vulkan";
    if (b == "dx12" || b == "d3d12" || b == "direct3d12") return "dx12";
    if (b == "dx11" || b == "d3d11" || b == "direct3d11") return "dx11";
    if (b == "opengl" || b == "gl") return "opengl";
    if (b == "noop" || b == "software") return "software";
  }
#if defined(__APPLE__)
  return "metal";
#elif defined(_WIN32)
  return "dx12";
#elif defined(__linux__)
  return "vulkan";
#else
  return "unknown";
#endif
}

std::string WorkerSession::CurrentRenderPipeline() const {
  const RenderSettings settings = renderer_.Scene().GetRenderSettings();
  return settings.pipeline == RenderPipelineType::kForwardPlus ? "forward_plus"
                                                               : "deferred";
}

std::string WorkerSession::CurrentSurfacePath() const {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  auto it = surfaces_.find("main_viewport");
  if (it != surfaces_.end() && it->second.generation > 0) {
    return (active_transport_ == "iosurface" &&
            it->second.uses_gpu_metal_surface)
               ? "iosurface_zero_copy"
               : "cpu_readback";
  }
  if (active_transport_ == "iosurface") {
    return "iosurface_zero_copy";
  }
#endif
  return "cpu_readback";
}

void WorkerSession::SyncTelemetryRenderTags() const {
  Mercury::Sentry::SetTag("render_backend", CurrentRenderBackend());
  Mercury::Sentry::SetTag("render_pipeline", CurrentRenderPipeline());
  Mercury::Sentry::SetTag("surface_path", CurrentSurfacePath());
}

}  // namespace Mercury::runtime_host
