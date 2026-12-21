// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_WORKER_SESSION_H
#define MERCURY_RUNTIME_HOST_WORKER_SESSION_H

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>

#include "host_audio.h"
#include "host_renderer.h"
#include "host_ui.h"
#include "ipc_transport.h"
#include "shm_ring.h"

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include "application/bgfx/metal_surface.h"
#endif

namespace Mercury::runtime_host {

struct SurfaceState {
  uint32_t surface_id = 0;
  uint64_t generation = 0;
  uint64_t frame_counter = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
  double scale_factor = 1.0;
  ShmRing shm_ring;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  std::shared_ptr<Mercury::gfx::MetalViewportSurface> metal_surface;
  bool uses_gpu_metal_surface = false;
#endif
};

// Stateful IPC request/event session for mercury_runtime_host.
// Handles all Phase 0 and Phase 6 methods over the length-prefixed MessagePack
// transport.
class WorkerSession {
 public:
  // Callback to transmit a JSON/MessagePack envelope (with optional POSIX FD).
  using SendFn = std::function<bool(const nlohmann::json& message,
                                    int attach_fd, std::string& out_error)>;

  WorkerSession(SendFn send_fn
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
                ,
                MachPortSender* mach_sender = nullptr
#endif
  );
  ~WorkerSession() = default;

  WorkerSession(const WorkerSession&) = delete;
  WorkerSession& operator=(const WorkerSession&) = delete;

  // Dispatches one incoming IPC frame. Returns false on fatal send error; sets
  // `out_should_exit = true` on `Shutdown`.
  bool HandleRequest(const nlohmann::json& msg, bool& out_should_exit,
                     std::string& out_error);

  HostRenderer& Renderer() { return renderer_; }
  HostUi& Ui() { return ui_; }
  HostAudio& Audio() { return audio_; }

 private:
  bool SendMsg(const nlohmann::json& msg, int attach_fd,
               std::string& out_error);
  bool SendMsg(const nlohmann::json& msg, std::string& out_error) {
    return SendMsg(msg, -1, out_error);
  }
  bool SendEvent(const std::string& event_name, nlohmann::json data,
                 int attach_fd, std::string& out_error);
  bool SendEvent(const std::string& event_name, nlohmann::json data,
                 std::string& out_error) {
    return SendEvent(event_name, std::move(data), -1, out_error);
  }

  // Renders the named surface into its 3-slot ring and emits FrameReady.
  bool RenderAndPublishSurface(const std::string& surface_name,
                               nlohmann::json& out_frame_meta,
                               std::string& out_render_error, bool& out_send_ok,
                               std::string& out_send_error,
                               bool skip_checksum = false);

  bool HandleHandshake(uint64_t req_id, const nlohmann::json& params,
                       std::string& out_error);
  bool HandlePing(uint64_t req_id, const nlohmann::json& params,
                  std::string& out_error);
  bool HandleResizeSurface(uint64_t req_id, const nlohmann::json& params,
                           std::string& out_error);
  bool HandleRenderTestFrame(uint64_t req_id, const nlohmann::json& params,
                             std::string& out_error);
  bool HandleSetProjectRoot(uint64_t req_id, const nlohmann::json& params,
                            std::string& out_error);
  bool HandleLoadCookedMap(uint64_t req_id, const nlohmann::json& params,
                           std::string& out_error);
  bool HandleApplySceneDelta(uint64_t req_id, const nlohmann::json& params,
                             std::string& out_error);
  bool HandleSetSelectedUid(uint64_t req_id, const nlohmann::json& params,
                            std::string& out_error);
  bool HandleReloadCookedAsset(uint64_t req_id, const nlohmann::json& params,
                               std::string& out_error);
  bool HandleSetCamera(uint64_t req_id, const nlohmann::json& params,
                       std::string& out_error);
  bool HandleRenderFrame(uint64_t req_id, const nlohmann::json& params,
                         std::string& out_error);
  bool HandleCaptureViewport(uint64_t req_id, const nlohmann::json& params,
                             std::string& out_error);
  bool HandleRenderAssetPreview(uint64_t req_id, const nlohmann::json& params,
                                std::string& out_error);
  bool HandleLoadCookedUi(uint64_t req_id, const nlohmann::json& params,
                          std::string& out_error);
  bool HandleUiPreviewPointer(uint64_t req_id, const nlohmann::json& params,
                              std::string& out_error);
  bool HandleUiPreviewKey(uint64_t req_id, const nlohmann::json& params,
                          std::string& out_error);
  bool HandlePickAt(uint64_t req_id, const nlohmann::json& params,
                    std::string& out_error);
  bool HandleRaycast(uint64_t req_id, const nlohmann::json& params,
                     std::string& out_error);
  bool HandleGetNodeBounds(uint64_t req_id, const nlohmann::json& params,
                           std::string& out_error);
  bool HandleInspectAsset(uint64_t req_id, const nlohmann::json& params,
                          std::string& out_error);
  bool HandleBakeLightProbes(uint64_t req_id, const nlohmann::json& params,
                             std::string& out_error);
  bool HandlePreviewAudioClip(uint64_t req_id, const nlohmann::json& params,
                              std::string& out_error);
  bool HandleStopAudioPreview(uint64_t req_id, const nlohmann::json& params,
                              std::string& out_error);
  bool HandleSetTelemetry(uint64_t req_id, const nlohmann::json& params,
                          std::string& out_error);

  std::string CurrentRenderBackend() const;
  std::string CurrentRenderPipeline() const;
  std::string CurrentSurfacePath() const;
  void SyncTelemetryRenderTags() const;

  SendFn send_fn_;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  MachPortSender* mach_sender_ = nullptr;
#endif
  std::string active_transport_ = "shm";
  bool skip_frame_checksum_ = false;
  std::string crash_project_name_;
  std::string crash_map_path_;
  std::unordered_map<std::string, SurfaceState> surfaces_;

  HostRenderer renderer_;
  HostUi ui_;
  HostAudio audio_;
};

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_WORKER_SESSION_H
