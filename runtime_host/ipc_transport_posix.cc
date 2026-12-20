// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#if !defined(_WIN32)

#include "ipc_transport.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <vector>

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <servers/bootstrap.h>
#endif

namespace Mercury::runtime_host {

namespace {

int SendFlags() {
#if defined(MSG_NOSIGNAL)
  return MSG_NOSIGNAL;
#else
  return 0;
#endif
}

std::string ErrnoString(const char* prefix, int err) {
  return std::string(prefix) + ": " + std::strerror(err);
}

void ExtractFirstFd(const msghdr& msg, int& out_fd) {
  for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
       cmsg = CMSG_NXTHDR(const_cast<msghdr*>(&msg), cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
      const size_t data_len =
          cmsg->cmsg_len >= CMSG_LEN(0) ? (cmsg->cmsg_len - CMSG_LEN(0)) : 0;
      const size_t fd_count = data_len / sizeof(int);
      const unsigned char* data = CMSG_DATA(cmsg);
      for (size_t i = 0; i < fd_count; ++i) {
        int fd = -1;
        std::memcpy(&fd, data + i * sizeof(int), sizeof(int));
        if (fd >= 0) {
          if (out_fd < 0) {
            out_fd = fd;
          } else {
            close(fd);
          }
        }
      }
    }
  }
}

RecvStatus RecvExact(int sock_fd, uint8_t* dst, size_t len, bool allow_eof_at_0,
                     int& out_attached_fd, std::string& out_error) {
  size_t total = 0;
  union {
    char buf[CMSG_SPACE(sizeof(int) * 4)];
    cmsghdr align;
  } cmsg_buf{};

  while (total < len) {
    iovec iov{};
    iov.iov_base = dst + total;
    iov.iov_len = len - total;

    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);

    ssize_t n = -1;
    do {
      n = recvmsg(sock_fd, &msg, 0);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
      out_error = ErrnoString("recvmsg failed", errno);
      return RecvStatus::kError;
    }
    if (n == 0) {
      if (allow_eof_at_0 && total == 0) {
        return RecvStatus::kEof;
      }
      out_error = "unexpected EOF while reading IPC frame";
      return RecvStatus::kError;
    }

    ExtractFirstFd(msg, out_attached_fd);
    total += static_cast<size_t>(n);
  }
  return RecvStatus::kOk;
}

bool SendAllPlain(int sock_fd, const uint8_t* data, size_t len,
                  std::string& out_error) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = -1;
    do {
      n = send(sock_fd, data + sent, len - sent, SendFlags());
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
      out_error = ErrnoString("send failed", errno);
      return false;
    }
    if (n == 0) {
      out_error = "send returned 0";
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

}  // namespace

struct IpcClient::Impl {
  int fd = -1;
};

IpcClient::IpcClient() : impl_(std::make_unique<Impl>()) {}

IpcClient::~IpcClient() { Close(); }

bool IpcClient::Connect(const std::string& endpoint, std::string& out_error) {
  Close();

  if (endpoint.empty()) {
    out_error = "IPC endpoint path is empty";
    return false;
  }

  sockaddr_un addr{};
  if (endpoint.size() >= sizeof(addr.sun_path)) {
    out_error = "IPC Unix socket path exceeds sun_path limit";
    return false;
  }

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    out_error = ErrnoString("socket(AF_UNIX) failed", errno);
    return false;
  }

#if defined(SO_NOSIGPIPE)
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, endpoint.data(), endpoint.size());
  addr.sun_path[endpoint.size()] = '\0';

  int rc = -1;
  do {
    rc = connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  } while (rc < 0 && errno == EINTR);

  if (rc < 0) {
    out_error = ErrnoString("connect(AF_UNIX) failed", errno);
    close(fd);
    return false;
  }

  impl_->fd = fd;
  return true;
}

void IpcClient::Close() {
  if (impl_ && impl_->fd >= 0) {
    close(impl_->fd);
    impl_->fd = -1;
  }
}

bool IpcClient::IsOpen() const { return impl_ && impl_->fd >= 0; }

bool IpcClient::Send(const nlohmann::json& message, int attach_fd,
                     std::string& out_error) {
  if (!IsOpen()) {
    out_error = "IPC socket is not connected";
    return false;
  }

  std::vector<uint8_t> payload = nlohmann::json::to_msgpack(message);
  if (payload.size() > kMaxIpcPayloadBytes) {
    out_error = "IPC payload exceeds 64 MiB limit";
    return false;
  }

  const uint32_t payload_len = static_cast<uint32_t>(payload.size());
  uint8_t header[5];
  header[0] = static_cast<uint8_t>(payload_len & 0xFFu);
  header[1] = static_cast<uint8_t>((payload_len >> 8) & 0xFFu);
  header[2] = static_cast<uint8_t>((payload_len >> 16) & 0xFFu);
  header[3] = static_cast<uint8_t>((payload_len >> 24) & 0xFFu);
  header[4] = attach_fd >= 0 ? kIpcFlagHasFd : 0u;

  if (attach_fd < 0) {
    if (!SendAllPlain(impl_->fd, header, sizeof(header), out_error)) {
      return false;
    }
    return SendAllPlain(impl_->fd, payload.data(), payload.size(), out_error);
  }

  // Send the 5-byte header (and as much payload as fits) together with the
  // SCM_RIGHTS control message on the first sendmsg call.
  iovec iovs[2];
  iovs[0].iov_base = header;
  iovs[0].iov_len = sizeof(header);
  iovs[1].iov_base = payload.empty() ? nullptr : payload.data();
  iovs[1].iov_len = payload.size();

  union {
    char buf[CMSG_SPACE(sizeof(int))];
    cmsghdr align;
  } cmsg_buf{};

  msghdr msg{};
  msg.msg_iov = iovs;
  msg.msg_iovlen = payload.empty() ? 1 : 2;
  msg.msg_control = cmsg_buf.buf;
  msg.msg_controllen = sizeof(cmsg_buf.buf);

  cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  std::memcpy(CMSG_DATA(cmsg), &attach_fd, sizeof(int));

  ssize_t first = -1;
  do {
    first = sendmsg(impl_->fd, &msg, SendFlags());
  } while (first < 0 && errno == EINTR);

  if (first < 0) {
    out_error = ErrnoString("sendmsg(SCM_RIGHTS) failed", errno);
    return false;
  }
  if (first == 0) {
    out_error = "sendmsg(SCM_RIGHTS) returned 0";
    return false;
  }

  size_t sent = static_cast<size_t>(first);
  if (sent < sizeof(header)) {
    if (!SendAllPlain(impl_->fd, header + sent, sizeof(header) - sent,
                      out_error)) {
      return false;
    }
    sent = sizeof(header);
  }

  const size_t payload_sent = sent - sizeof(header);
  if (payload_sent < payload.size()) {
    if (!SendAllPlain(impl_->fd, payload.data() + payload_sent,
                      payload.size() - payload_sent, out_error)) {
      return false;
    }
  }
  return true;
}

RecvStatus IpcClient::Recv(IpcFrame& out_frame, std::string& out_error) {
  out_frame = IpcFrame{};
  if (!IsOpen()) {
    out_error = "IPC socket is not connected";
    return RecvStatus::kError;
  }

  uint8_t header[5] = {};
  int attached_fd = -1;
  const RecvStatus hdr_status = RecvExact(impl_->fd, header, sizeof(header),
                                          true, attached_fd, out_error);
  if (hdr_status != RecvStatus::kOk) {
    if (attached_fd >= 0) close(attached_fd);
    return hdr_status;
  }

  const uint32_t payload_len = static_cast<uint32_t>(header[0]) |
                               (static_cast<uint32_t>(header[1]) << 8) |
                               (static_cast<uint32_t>(header[2]) << 16) |
                               (static_cast<uint32_t>(header[3]) << 24);
  const uint8_t flags = header[4];

  if (payload_len > kMaxIpcPayloadBytes) {
    if (attached_fd >= 0) close(attached_fd);
    out_error = "IPC frame payload exceeds 64 MiB limit";
    return RecvStatus::kError;
  }

  std::vector<uint8_t> payload(payload_len);
  if (payload_len > 0) {
    const RecvStatus body_status = RecvExact(
        impl_->fd, payload.data(), payload_len, false, attached_fd, out_error);
    if (body_status != RecvStatus::kOk) {
      if (attached_fd >= 0) close(attached_fd);
      return body_status;
    }
  }

  nlohmann::json parsed =
      nlohmann::json::from_msgpack(payload, /*strict=*/true,
                                   /*allow_exceptions=*/false);
  if (parsed.is_discarded()) {
    if (attached_fd >= 0) close(attached_fd);
    out_error = "failed to decode MessagePack IPC payload";
    return RecvStatus::kError;
  }

  out_frame.payload = std::move(parsed);
  out_frame.flags = flags;
  out_frame.attached_fd = attached_fd;
  return RecvStatus::kOk;
}

#if defined(__APPLE__)

namespace {

struct MachSurfacePortsMsg {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t ports[3];
  uint64_t generation;
  uint32_t surface_id;
  uint32_t slot_count;
};

static_assert(sizeof(MachSurfacePortsMsg) == 80,
              "MachSurfacePortsMsg must be exactly 80 bytes");
static_assert(offsetof(MachSurfacePortsMsg, body) == 24,
              "MachSurfacePortsMsg body offset mismatch");
static_assert(offsetof(MachSurfacePortsMsg, ports) == 28,
              "MachSurfacePortsMsg ports offset mismatch");
static_assert(offsetof(MachSurfacePortsMsg, generation) == 64,
              "MachSurfacePortsMsg generation offset mismatch");
static_assert(offsetof(MachSurfacePortsMsg, surface_id) == 72,
              "MachSurfacePortsMsg surface_id offset mismatch");
static_assert(offsetof(MachSurfacePortsMsg, slot_count) == 76,
              "MachSurfacePortsMsg slot_count offset mismatch");

}  // namespace

MachPortSender::MachPortSender() = default;

MachPortSender::~MachPortSender() {
  if (parent_port_ != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), parent_port_);
    parent_port_ = MACH_PORT_NULL;
  }
}

bool MachPortSender::Connect(const std::string& mach_service_name,
                             std::string& out_error) {
  if (parent_port_ != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), parent_port_);
    parent_port_ = MACH_PORT_NULL;
  }

  if (!mach_service_name.empty()) {
    mach_port_t looked_up = MACH_PORT_NULL;
    const kern_return_t kr = bootstrap_look_up(
        bootstrap_port, mach_service_name.c_str(), &looked_up);
    if (kr == KERN_SUCCESS && looked_up != MACH_PORT_NULL) {
      parent_port_ = looked_up;
      return true;
    }
  }

  // Fallback: inherited parent Mach port registered via mach_ports_register().
  mach_port_array_t ports = nullptr;
  mach_msg_type_number_t count = 0;
  const kern_return_t kr = mach_ports_lookup(mach_task_self(), &ports, &count);
  if (kr == KERN_SUCCESS && ports != nullptr) {
    if (count > 0 && ports[0] != MACH_PORT_NULL) {
      parent_port_ = ports[0];
    }
    for (mach_msg_type_number_t i = 1; i < count; ++i) {
      if (ports[i] != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), ports[i]);
      }
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(ports),
                  count * sizeof(mach_port_t));
  }

  if (parent_port_ == MACH_PORT_NULL) {
    out_error =
        "no parent Mach port available (bootstrap_look_up and "
        "mach_ports_lookup both returned MACH_PORT_NULL)";
    return false;
  }
  return true;
}

bool MachPortSender::IsConnected() const {
  return parent_port_ != MACH_PORT_NULL;
}

bool MachPortSender::SendSurfacePorts(const uint32_t slot_ports[3],
                                      uint64_t generation, uint32_t surface_id,
                                      uint32_t slot_count,
                                      std::string& out_error) {
  if (parent_port_ == MACH_PORT_NULL) {
    out_error = "MachPortSender is not connected";
    return false;
  }

  MachSurfacePortsMsg msg{};
  msg.header.msgh_bits =
      MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  msg.header.msgh_size = sizeof(msg);
  msg.header.msgh_remote_port = parent_port_;
  msg.header.msgh_local_port = MACH_PORT_NULL;
  msg.header.msgh_voucher_port = MACH_PORT_NULL;
  msg.header.msgh_id = static_cast<mach_msg_id_t>(kSurfacePortsMsgId);

  msg.body.msgh_descriptor_count = 3;
  for (int i = 0; i < 3; ++i) {
    msg.ports[i].name = static_cast<mach_port_t>(slot_ports[i]);
    msg.ports[i].disposition = MACH_MSG_TYPE_COPY_SEND;
    msg.ports[i].type = MACH_MSG_PORT_DESCRIPTOR;
  }

  msg.generation = generation;
  msg.surface_id = surface_id;
  msg.slot_count = slot_count;

  const kern_return_t kr =
      mach_msg(&msg.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg), 0,
               MACH_PORT_NULL, 5000, MACH_PORT_NULL);
  if (kr != KERN_SUCCESS) {
    out_error = "mach_msg send failed with kern_return_t=" + std::to_string(kr);
    return false;
  }
  return true;
}

void MachPortSender::DeallocatePort(uint32_t port) {
  if (port != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), static_cast<mach_port_t>(port));
  }
}

#endif  // defined(__APPLE__)

}  // namespace Mercury::runtime_host

#endif  // !defined(_WIN32)
