// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <atomic>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "introspection/introspection.h"
#include "ipc_transport.h"
#include "shm_ring.h"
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

#include "application/bgfx/metal_surface.h"
#endif

namespace {

using Mercury::runtime_host::Fnv1a64Update;
using Mercury::runtime_host::IpcClient;
using Mercury::runtime_host::IpcFrame;
using Mercury::runtime_host::kFnv1a64OffsetBasis;
using Mercury::runtime_host::RecvStatus;
using Mercury::runtime_host::ShmRing;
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

json MakeOkResponse(uint64_t id, json result) {
  return json{
      {"kind", "resp"},
      {"id", id},
      {"ok", true},
      {"result", std::move(result)},
  };
}

json MakeErrorResponse(uint64_t id, const std::string& error) {
  return json{
      {"kind", "resp"},
      {"id", id},
      {"ok", false},
      {"error", error},
  };
}

json MakeEvent(const std::string& event_name, json data) {
  return json{
      {"kind", "event"},
      {"event", event_name},
      {"data", std::move(data)},
  };
}

struct SurfaceState {
  uint32_t surface_id = 0;
  uint64_t generation = 0;
  uint64_t frame_counter = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
  ShmRing shm_ring;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  std::shared_ptr<Mercury::gfx::MetalViewportSurface> metal_surface;
#endif
};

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
  const uint32_t s1 = static_cast<uint32_t>(
      (generation >> 16) ^ (frame_seed >> 32) ^ 0x9E3779B9u);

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

  // Plane 0 (Y): h rows, w active bytes per row.
  for (uint32_t y = 0; y < h; ++y) {
    uint8_t* row = plane0 + static_cast<size_t>(y) * bpr0;
    for (uint32_t x = 0; x < w; ++x) {
      row[x] = static_cast<uint8_t>(((x * 3u + y * 5u + s0) & 0xFEu) | 1u);
    }
    hash = Fnv1a64Update(hash, row, w);
  }

  // Plane 1 (CbCr interleaved): h/2 rows, w active bytes per row (w/2 pairs).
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

void PrintUsage(const char* argv0) {
  std::cerr << "Usage:\n"
            << "  " << argv0 << " --dump-engine-schema\n"
            << "  " << argv0
            << " --ipc-endpoint <socket_or_pipe> [--mach-service <name>]\n";
}

}  // namespace

int main(int argc, char** argv) {
  bool dump_schema = false;
  std::string ipc_endpoint;
  std::string mach_service;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--dump-engine-schema") {
      dump_schema = true;
    } else if (arg == "--ipc-endpoint" && i + 1 < argc) {
      ipc_endpoint = argv[++i];
    } else if (arg == "--mach-service" && i + 1 < argc) {
      mach_service = argv[++i];
    } else if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else {
      std::cerr << "mercury_runtime_host: unknown argument: " << arg << "\n";
      PrintUsage(argv[0]);
      return 2;
    }
  }

  if (dump_schema) {
    // Headless fast path: zero bgfx/GPU init, exits in <20ms.
    std::cout << Mercury::introspection::EngineSchemaJson() << "\n";
    std::cout.flush();
    return 0;
  }

  if (ipc_endpoint.empty()) {
    std::cerr << "mercury_runtime_host: missing --ipc-endpoint\n";
    PrintUsage(argv[0]);
    return 2;
  }

#if !defined(_WIN32)
  std::signal(SIGPIPE, SIG_IGN);
#endif

  IpcClient client;
  std::string error;
  if (!client.Connect(ipc_endpoint, error)) {
    std::cerr << "mercury_runtime_host: failed to connect to IPC endpoint '"
              << ipc_endpoint << "': " << error << "\n";
    return 1;
  }

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  Mercury::runtime_host::MachPortSender mach_sender;
  std::string mach_err;
  mach_sender.Connect(mach_service, mach_err);
#endif

  std::string active_transport = "shm";
  std::unordered_map<std::string, SurfaceState> surfaces;

  while (true) {
    IpcFrame frame;
    const RecvStatus status = client.Recv(frame, error);
    if (status == RecvStatus::kEof) {
      return 0;
    }
    if (status == RecvStatus::kError) {
      std::cerr << "mercury_runtime_host: IPC recv error: " << error << "\n";
      return 1;
    }
#if !defined(_WIN32)
    if (frame.attached_fd >= 0) {
      close(frame.attached_fd);
      frame.attached_fd = -1;
    }
#endif

    const json& msg = frame.payload;
    if (!msg.is_object() || msg.value("kind", "") != "req") {
      continue;
    }

    const uint64_t req_id = msg.value("id", uint64_t{0});
    const std::string method = msg.value("method", std::string{});
    const json params =
        msg.contains("params") && msg["params"].is_object()
            ? msg["params"]
            : json::object();

    if (method == "Handshake") {
      const uint64_t proto_version = params.value("protocol_version", uint64_t{0});
      if (proto_version != 1) {
        if (!client.Send(
                MakeErrorResponse(req_id, "unsupported protocol_version"),
                error)) {
          std::cerr << "mercury_runtime_host: send error: " << error << "\n";
          return 1;
        }
        continue;
      }

      const std::string requested = params.value("transport", std::string{"shm"});
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      if (requested == "iosurface" && mach_sender.IsConnected()) {
        active_transport = "iosurface";
      } else {
        active_transport = "shm";
      }
#else
      (void)requested;
      active_transport = "shm";
#endif

      json result{
          {"protocol_version", uint64_t{1}},
          {"engine_version", std::string(MERCURY_VERSION_STRING)},
          {"worker_pid", CurrentPid()},
          {"transport", active_transport},
      };
      if (!client.Send(MakeOkResponse(req_id, std::move(result)), error)) {
        std::cerr << "mercury_runtime_host: send error: " << error << "\n";
        return 1;
      }
    } else if (method == "Ping") {
      const json nonce = params.contains("nonce") ? params["nonce"] : json(0);
      if (!client.Send(MakeOkResponse(req_id, json{{"nonce", nonce}}), error)) {
        std::cerr << "mercury_runtime_host: send error: " << error << "\n";
        return 1;
      }
    } else if (method == "ResizeSurface") {
      const std::string surface_name =
          params.value("surface", std::string{"main_viewport"});
      const uint32_t req_width = params.value("width", uint32_t{0});
      const uint32_t req_height = params.value("height", uint32_t{0});

      if (req_width == 0 || req_height == 0 || req_width > 16384 ||
          req_height > 16384) {
        if (!client.Send(MakeErrorResponse(req_id, "invalid surface dimensions"),
                         error)) {
          std::cerr << "mercury_runtime_host: send error: " << error << "\n";
          return 1;
        }
        continue;
      }

      SurfaceState& state = surfaces[surface_name];
      state.surface_id = SurfaceIdForName(surface_name);
      state.generation += 1;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      if (active_transport == "iosurface") {
        if (!state.metal_surface) {
          state.metal_surface = Mercury::gfx::MetalViewportSurface::Create();
          if (!state.metal_surface) {
            if (!client.Send(
                    MakeErrorResponse(
                        req_id, "failed to create MetalViewportSurface"),
                    error)) {
              return 1;
            }
            continue;
          }
        }

        // Force fresh IOSurface allocation per resize generation.
        state.metal_surface->Reset();
        if (!state.metal_surface->Resize(req_width, req_height)) {
          if (!client.Send(
                  MakeErrorResponse(req_id, "MetalViewportSurface::Resize failed"),
                  error)) {
            return 1;
          }
          continue;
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
          if (slot_ports[s] == 0) {
            ports_ok = false;
          }
        }

        std::string mach_send_err;
        if (ports_ok) {
          ports_ok = mach_sender.SendSurfacePorts(slot_ports, state.generation,
                                                  state.surface_id, 3,
                                                  mach_send_err);
        } else {
          mach_send_err = "CreateMachPortForSlot returned MACH_PORT_NULL";
        }

        for (int s = 0; s < 3; ++s) {
          Mercury::runtime_host::MachPortSender::DeallocatePort(slot_ports[s]);
        }

        if (!ports_ok) {
          if (!client.Send(MakeErrorResponse(req_id, mach_send_err), error)) {
            return 1;
          }
          continue;
        }

        json alloc_evt = MakeEvent(
            "SurfaceAllocated",
            json{
                {"surface", surface_name},
                {"generation", state.generation},
                {"width", actual_w},
                {"height", actual_h},
                {"stride", actual_w},
                {"slot_count", uint32_t{3}},
                {"pixel_format", "nv12_iosurface"},
                {"mach_slot_count", uint32_t{3}},
            });
        if (!client.Send(alloc_evt, error)) {
          std::cerr << "mercury_runtime_host: send event error: " << error
                    << "\n";
          return 1;
        }

        json resp_result{
            {"generation", state.generation},
            {"width", actual_w},
            {"height", actual_h},
            {"stride", actual_w},
            {"pixel_format", "nv12_iosurface"},
            {"slot_count", uint32_t{3}},
        };
        if (!client.Send(MakeOkResponse(req_id, std::move(resp_result)),
                         error)) {
          std::cerr << "mercury_runtime_host: send resp error: " << error
                    << "\n";
          return 1;
        }
        continue;
      }
#endif

      std::string alloc_err;
      if (!state.shm_ring.Allocate(req_width, req_height, alloc_err)) {
        if (!client.Send(MakeErrorResponse(req_id, alloc_err), error)) {
          return 1;
        }
        continue;
      }

      state.width = state.shm_ring.Width();
      state.height = state.shm_ring.Height();
      state.stride = state.shm_ring.Stride();

      json alloc_data{
          {"surface", surface_name},
          {"generation", state.generation},
          {"width", state.width},
          {"height", state.height},
          {"stride", state.stride},
          {"slot_count", ShmRing::kSlotCount},
          {"pixel_format", "bgra8_shm"},
      };
      if (!state.shm_ring.Name().empty()) {
        alloc_data["shm_name"] = state.shm_ring.Name();
      }

      json alloc_evt = MakeEvent("SurfaceAllocated", std::move(alloc_data));
      if (!client.Send(alloc_evt, state.shm_ring.Fd(), error)) {
        std::cerr << "mercury_runtime_host: send SurfaceAllocated error: "
                  << error << "\n";
        return 1;
      }

      json resp_result{
          {"generation", state.generation},
          {"width", state.width},
          {"height", state.height},
          {"stride", state.stride},
          {"pixel_format", "bgra8_shm"},
          {"slot_count", ShmRing::kSlotCount},
      };
      if (!client.Send(MakeOkResponse(req_id, std::move(resp_result)), error)) {
        std::cerr << "mercury_runtime_host: send resp error: " << error << "\n";
        return 1;
      }
    } else if (method == "RenderTestFrame") {
      const std::string surface_name =
          params.value("surface", std::string{"main_viewport"});
      const uint64_t frame_seed = params.value("frame_seed", uint64_t{0});

      auto it = surfaces.find(surface_name);
      if (it == surfaces.end() || it->second.generation == 0) {
        if (!client.Send(MakeErrorResponse(req_id, "surface not allocated"),
                         error)) {
          return 1;
        }
        continue;
      }

      SurfaceState& state = it->second;
      const uint32_t slot = static_cast<uint32_t>(state.frame_counter % 3u);
      const uint64_t frame_id = ++state.frame_counter;
      uint64_t checksum = 0;

      bool rendered = false;
      std::string render_err;

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      if (active_transport == "iosurface") {
        if (!state.metal_surface) {
          render_err = "MetalViewportSurface not initialized";
        } else {
          rendered = WriteNv12TestFrame(*state.metal_surface,
                                        static_cast<int>(slot),
                                        state.generation, frame_seed, frame_id,
                                        checksum, render_err);
        }
      } else
#endif
      {
        rendered = state.shm_ring.WriteTestFrame(slot, state.generation,
                                                 frame_seed, checksum);
        if (!rendered) {
          render_err = "ShmRing::WriteTestFrame failed";
        }
      }

      if (!rendered) {
        if (!client.Send(MakeErrorResponse(req_id, render_err), error)) {
          return 1;
        }
        continue;
      }

      json ready_evt = MakeEvent(
          "FrameReady",
          json{
              {"surface", surface_name},
              {"generation", state.generation},
              {"slot", slot},
              {"frame_id", frame_id},
              {"width", state.width},
              {"height", state.height},
              {"checksum", checksum},
          });
      if (!client.Send(ready_evt, error)) {
        std::cerr << "mercury_runtime_host: send FrameReady error: " << error
                  << "\n";
        return 1;
      }

      json resp_result{
          {"frame_id", frame_id},
          {"generation", state.generation},
          {"slot", slot},
          {"checksum", checksum},
      };
      if (!client.Send(MakeOkResponse(req_id, std::move(resp_result)), error)) {
        std::cerr << "mercury_runtime_host: send resp error: " << error << "\n";
        return 1;
      }
    } else if (method == "Shutdown") {
      if (!client.Send(MakeOkResponse(req_id, json::object()), error)) {
        std::cerr << "mercury_runtime_host: send Shutdown resp error: " << error
                  << "\n";
        return 1;
      }
      client.Close();
      return 0;
    } else {
      if (!client.Send(MakeErrorResponse(req_id, "unknown method: " + method),
                       error)) {
        std::cerr << "mercury_runtime_host: send error: " << error << "\n";
        return 1;
      }
    }
  }

  return 0;
}
