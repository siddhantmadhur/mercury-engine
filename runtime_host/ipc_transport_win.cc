// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#if defined(_WIN32)

#include "ipc_transport.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <vector>

namespace Mercury::runtime_host {

namespace {

std::wstring Utf8ToWide(const std::string& input) {
  if (input.empty()) return {};
  const int needed = MultiByteToWideChar(
      CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
                      out.data(), needed);
  return out;
}

bool WriteAll(HANDLE pipe, const uint8_t* data, size_t len,
              std::string& out_error) {
  size_t written_total = 0;
  while (written_total < len) {
    DWORD chunk = 0;
    const DWORD to_write = static_cast<DWORD>(len - written_total);
    if (!WriteFile(pipe, data + written_total, to_write, &chunk, nullptr)) {
      out_error = "WriteFile on named pipe failed (error " +
                  std::to_string(GetLastError()) + ")";
      return false;
    }
    if (chunk == 0) {
      out_error = "WriteFile on named pipe wrote 0 bytes";
      return false;
    }
    written_total += chunk;
  }
  return true;
}

RecvStatus ReadExact(HANDLE pipe, uint8_t* dst, size_t len, bool allow_eof_at_0,
                     std::string& out_error) {
  size_t read_total = 0;
  while (read_total < len) {
    DWORD chunk = 0;
    const DWORD to_read = static_cast<DWORD>(len - read_total);
    if (!ReadFile(pipe, dst + read_total, to_read, &chunk, nullptr)) {
      const DWORD err = GetLastError();
      if ((err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) &&
          allow_eof_at_0 && read_total == 0) {
        return RecvStatus::kEof;
      }
      out_error =
          "ReadFile on named pipe failed (error " + std::to_string(err) + ")";
      return RecvStatus::kError;
    }
    if (chunk == 0) {
      if (allow_eof_at_0 && read_total == 0) {
        return RecvStatus::kEof;
      }
      out_error = "unexpected EOF on named pipe";
      return RecvStatus::kError;
    }
    read_total += chunk;
  }
  return RecvStatus::kOk;
}

}  // namespace

struct IpcClient::Impl {
  HANDLE pipe = INVALID_HANDLE_VALUE;
};

IpcClient::IpcClient() : impl_(std::make_unique<Impl>()) {}

IpcClient::~IpcClient() { Close(); }

bool IpcClient::Connect(const std::string& endpoint, std::string& out_error) {
  Close();
  if (endpoint.empty()) {
    out_error = "IPC named pipe endpoint is empty";
    return false;
  }

  const std::wstring wide = Utf8ToWide(endpoint);
  for (int attempt = 0; attempt < 5; ++attempt) {
    HANDLE handle = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      impl_->pipe = handle;
      return true;
    }
    if (GetLastError() == ERROR_PIPE_BUSY) {
      WaitNamedPipeW(wide.c_str(), 1000);
      continue;
    }
    break;
  }

  out_error = "CreateFileW on named pipe failed (error " +
              std::to_string(GetLastError()) + ")";
  return false;
}

void IpcClient::Close() {
  if (impl_ && impl_->pipe != INVALID_HANDLE_VALUE) {
    CloseHandle(impl_->pipe);
    impl_->pipe = INVALID_HANDLE_VALUE;
  }
}

bool IpcClient::IsOpen() const {
  return impl_ && impl_->pipe != INVALID_HANDLE_VALUE;
}

bool IpcClient::Send(const nlohmann::json& message, int /*attach_fd*/,
                     std::string& out_error) {
  if (!IsOpen()) {
    out_error = "IPC named pipe is not connected";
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
  header[4] = 0u;

  if (!WriteAll(impl_->pipe, header, sizeof(header), out_error)) {
    return false;
  }
  return WriteAll(impl_->pipe, payload.data(), payload.size(), out_error);
}

RecvStatus IpcClient::Recv(IpcFrame& out_frame, std::string& out_error) {
  out_frame = IpcFrame{};
  if (!IsOpen()) {
    out_error = "IPC named pipe is not connected";
    return RecvStatus::kError;
  }

  uint8_t header[5] = {};
  const RecvStatus hdr_status =
      ReadExact(impl_->pipe, header, sizeof(header), true, out_error);
  if (hdr_status != RecvStatus::kOk) {
    return hdr_status;
  }

  const uint32_t payload_len = static_cast<uint32_t>(header[0]) |
                               (static_cast<uint32_t>(header[1]) << 8) |
                               (static_cast<uint32_t>(header[2]) << 16) |
                               (static_cast<uint32_t>(header[3]) << 24);
  if (payload_len > kMaxIpcPayloadBytes) {
    out_error = "IPC frame payload exceeds 64 MiB limit";
    return RecvStatus::kError;
  }

  std::vector<uint8_t> payload(payload_len);
  if (payload_len > 0) {
    const RecvStatus body_status =
        ReadExact(impl_->pipe, payload.data(), payload_len, false, out_error);
    if (body_status != RecvStatus::kOk) {
      return body_status;
    }
  }

  nlohmann::json parsed =
      nlohmann::json::from_msgpack(payload, /*strict=*/true,
                                   /*allow_exceptions=*/false);
  if (parsed.is_discarded()) {
    out_error = "failed to decode MessagePack IPC payload";
    return RecvStatus::kError;
  }

  out_frame.payload = std::move(parsed);
  out_frame.flags = header[4];
  out_frame.attached_fd = -1;
  return RecvStatus::kOk;
}

}  // namespace Mercury::runtime_host

#endif  // defined(_WIN32)
