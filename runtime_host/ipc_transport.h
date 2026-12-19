// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_IPC_TRANSPORT_H
#define MERCURY_RUNTIME_HOST_IPC_TRANSPORT_H

#include <cstdint>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace Mercury::runtime_host {

constexpr uint32_t kMaxIpcPayloadBytes = 64u * 1024u * 1024u;
constexpr uint8_t kIpcFlagHasFd = 0x01u;

enum class RecvStatus {
  kOk,
  kEof,
  kError,
};

struct IpcFrame {
  nlohmann::json payload;
  uint8_t flags = 0;
  int attached_fd = -1;
};

// Cross-platform framed MessagePack IPC client (Unix domain sockets with
// SCM_RIGHTS on POSIX; Named Pipes on Windows).
class IpcClient {
 public:
  IpcClient();
  ~IpcClient();

  IpcClient(const IpcClient&) = delete;
  IpcClient& operator=(const IpcClient&) = delete;

  bool Connect(const std::string& endpoint, std::string& out_error);
  void Close();
  bool IsOpen() const;

  // Sends a MessagePack-encoded JSON object. If `attach_fd >= 0` (POSIX only),
  // sets `flags |= kIpcFlagHasFd` and transmits the FD via SCM_RIGHTS.
  bool Send(const nlohmann::json& message, int attach_fd,
            std::string& out_error);

  bool Send(const nlohmann::json& message, std::string& out_error) {
    return Send(message, -1, out_error);
  }

  // Receives the next framed MessagePack message. On POSIX, if an FD was
  // attached, `out_frame.attached_fd` is set and caller owns closing it.
  RecvStatus Recv(IpcFrame& out_frame, std::string& out_error);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

#if defined(__APPLE__)
// macOS Mach port sender for zero-copy IOSurface transfer to the parent editor.
class MachPortSender {
 public:
  static constexpr uint32_t kSurfacePortsMsgId = 0x4D455243u;  // "MERC"

  MachPortSender();
  ~MachPortSender();

  MachPortSender(const MachPortSender&) = delete;
  MachPortSender& operator=(const MachPortSender&) = delete;

  // Connects to the parent's Mach receive port via bootstrap_look_up when
  // `mach_service_name` is non-empty, falling back to mach_ports_lookup.
  bool Connect(const std::string& mach_service_name, std::string& out_error);
  bool IsConnected() const;

  // Transmits 3 IOSurface Mach send rights in a single complex Mach message.
  // Caller still owns `slot_ports` and must mach_port_deallocate() them after
  // this call (this uses MACH_MSG_TYPE_COPY_SEND).
  bool SendSurfacePorts(const uint32_t slot_ports[3], uint64_t generation,
                        uint32_t surface_id, uint32_t slot_count,
                        std::string& out_error);

  static void DeallocatePort(uint32_t port);

 private:
  uint32_t parent_port_ = 0;
};
#endif

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_IPC_TRANSPORT_H
