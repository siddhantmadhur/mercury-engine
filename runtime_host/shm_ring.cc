// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "shm_ring.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Mercury::runtime_host {

namespace {

std::atomic<uint64_t> g_shm_seq{1};

}  // namespace

ShmRing::~ShmRing() { Reset(); }

void ShmRing::Reset() {
#if defined(_WIN32)
  if (base_) {
    UnmapViewOfFile(base_);
    base_ = nullptr;
  }
  if (win_mapping_) {
    CloseHandle(static_cast<HANDLE>(win_mapping_));
    win_mapping_ = nullptr;
  }
#else
  if (base_ && total_bytes_ > 0) {
    munmap(base_, total_bytes_);
  }
  base_ = nullptr;
  if (fd_ >= 0) {
    close(fd_);
    fd_ = -1;
  }
#endif
  width_ = 0;
  height_ = 0;
  stride_ = 0;
  slot_bytes_ = 0;
  total_bytes_ = 0;
  name_.clear();
}

bool ShmRing::Allocate(uint32_t width, uint32_t height,
                       std::string& out_error) {
  Reset();

  if (width == 0 || height == 0 || width > 16384 || height > 16384) {
    out_error = "invalid SHM surface dimensions";
    return false;
  }

  const uint32_t stride = width * 4u;
  const size_t slot_bytes = static_cast<size_t>(stride) * height;
  const size_t total_bytes = slot_bytes * kSlotCount;

#if defined(_WIN32)
  const uint64_t seq = g_shm_seq.fetch_add(1, std::memory_order_relaxed);
  char name_buf[64];
  std::snprintf(name_buf, sizeof(name_buf), "Local\\mercury_shm_%lu_%llu",
                static_cast<unsigned long>(GetCurrentProcessId()),
                static_cast<unsigned long long>(seq));
  std::wstring wide_name(name_buf, name_buf + std::strlen(name_buf));

  const DWORD size_high =
      static_cast<DWORD>((static_cast<uint64_t>(total_bytes) >> 32) & 0xFFFFFFFFu);
  const DWORD size_low =
      static_cast<DWORD>(static_cast<uint64_t>(total_bytes) & 0xFFFFFFFFu);
  HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                      PAGE_READWRITE, size_high, size_low,
                                      wide_name.c_str());
  if (!mapping) {
    out_error = "CreateFileMappingW failed (error " +
                std::to_string(GetLastError()) + ")";
    return false;
  }
  void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, total_bytes);
  if (!view) {
    out_error = "MapViewOfFile failed (error " +
                std::to_string(GetLastError()) + ")";
    CloseHandle(mapping);
    return false;
  }

  win_mapping_ = mapping;
  base_ = static_cast<uint8_t*>(view);
  name_ = name_buf;
#elif defined(__linux__)
  int fd = memfd_create("mercury_shm_ring", MFD_CLOEXEC);
  if (fd < 0) {
    out_error = std::string("memfd_create failed: ") + std::strerror(errno);
    return false;
  }
  if (ftruncate(fd, static_cast<off_t>(total_bytes)) != 0) {
    out_error = std::string("ftruncate(memfd) failed: ") + std::strerror(errno);
    close(fd);
    return false;
  }
  void* view =
      mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (view == MAP_FAILED) {
    out_error = std::string("mmap(memfd) failed: ") + std::strerror(errno);
    close(fd);
    return false;
  }
  fd_ = fd;
  base_ = static_cast<uint8_t*>(view);
#else
  // macOS / BSD POSIX: short name (<31 chars for PSHMNAMLEN), ftruncate then
  // immediately shm_unlink so no named SHM object leaks even on SIGKILL.
  int fd = -1;
  char name_buf[32] = {};
  const unsigned pid = static_cast<unsigned>(getpid());
  for (int attempt = 0; attempt < 32; ++attempt) {
    const uint64_t seq = g_shm_seq.fetch_add(1, std::memory_order_relaxed);
    std::snprintf(name_buf, sizeof(name_buf), "/mrh_%u_%llu", pid,
                  static_cast<unsigned long long>(seq));
    fd = shm_open(name_buf, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) break;
    if (errno != EEXIST) {
      out_error = std::string("shm_open failed: ") + std::strerror(errno);
      return false;
    }
  }
  if (fd < 0) {
    out_error = "shm_open exhausted retries";
    return false;
  }

  if (ftruncate(fd, static_cast<off_t>(total_bytes)) != 0) {
    out_error = std::string("ftruncate(shm) failed: ") + std::strerror(errno);
    shm_unlink(name_buf);
    close(fd);
    return false;
  }
  shm_unlink(name_buf);

  void* view =
      mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (view == MAP_FAILED) {
    out_error = std::string("mmap(shm) failed: ") + std::strerror(errno);
    close(fd);
    return false;
  }

  fd_ = fd;
  base_ = static_cast<uint8_t*>(view);
#endif

  width_ = width;
  height_ = height;
  stride_ = stride;
  slot_bytes_ = slot_bytes;
  total_bytes_ = total_bytes;
  return true;
}

bool ShmRing::WriteTestFrame(uint32_t slot, uint64_t generation,
                             uint64_t frame_seed, uint64_t& out_checksum) {
  if (!base_ || slot >= kSlotCount) return false;

  uint8_t* slot_ptr = base_ + static_cast<size_t>(slot) * slot_bytes_;
  const uint32_t s0 = static_cast<uint32_t>(
      (generation * 2654435761ULL) ^ (frame_seed * 11400714819323198485ULL));
  const uint32_t s1 = static_cast<uint32_t>(
      (generation >> 16) ^ (frame_seed >> 32) ^ 0x9E3779B9u);

  uint64_t hash = kFnv1a64OffsetBasis;
  const size_t active_row_bytes = static_cast<size_t>(width_) * 4u;

  for (uint32_t y = 0; y < height_; ++y) {
    uint8_t* row = slot_ptr + static_cast<size_t>(y) * stride_;
    for (uint32_t x = 0; x < width_; ++x) {
      const uint8_t b =
          static_cast<uint8_t>(((x * 3u + y + s0) & 0xFEu) | 1u);
      const uint8_t g =
          static_cast<uint8_t>(((x + y * 5u + (s0 >> 8)) & 0xFEu) | 1u);
      const uint8_t r =
          static_cast<uint8_t>(((x * 7u + y * 3u + s1) & 0xFEu) | 1u);
      row[x * 4u + 0u] = b;
      row[x * 4u + 1u] = g;
      row[x * 4u + 2u] = r;
      row[x * 4u + 3u] = 0xFFu;
    }
    hash = Fnv1a64Update(hash, row, active_row_bytes);
  }

  std::atomic_thread_fence(std::memory_order_release);
  out_checksum = hash;
  return true;
}

bool ShmRing::WriteRgbaFrame(uint32_t slot, const uint8_t* rgba, uint32_t width,
                             uint32_t height, uint64_t& out_checksum) {
  if (!base_ || !rgba || slot >= kSlotCount) return false;
  if (width == 0 || height == 0) return false;

  uint8_t* slot_ptr = base_ + static_cast<size_t>(slot) * slot_bytes_;
  uint64_t hash = kFnv1a64OffsetBasis;
  const size_t active_row_bytes = static_cast<size_t>(width_) * 4u;

  for (uint32_t y = 0; y < height_; ++y) {
    uint8_t* dst = slot_ptr + static_cast<size_t>(y) * stride_;
    const uint32_t sy = (y * height) / height_;
    const uint8_t* src_row = rgba + static_cast<size_t>(sy) * width * 4u;
    if (width == width_) {
      for (uint32_t x = 0; x < width_; ++x) {
        dst[x * 4u + 0u] = src_row[x * 4u + 2u];  // B
        dst[x * 4u + 1u] = src_row[x * 4u + 1u];  // G
        dst[x * 4u + 2u] = src_row[x * 4u + 0u];  // R
        dst[x * 4u + 3u] = src_row[x * 4u + 3u];  // A
      }
    } else {
      for (uint32_t x = 0; x < width_; ++x) {
        const uint32_t sx = (x * width) / width_;
        dst[x * 4u + 0u] = src_row[sx * 4u + 2u];
        dst[x * 4u + 1u] = src_row[sx * 4u + 1u];
        dst[x * 4u + 2u] = src_row[sx * 4u + 0u];
        dst[x * 4u + 3u] = src_row[sx * 4u + 3u];
      }
    }
    hash = Fnv1a64Update(hash, dst, active_row_bytes);
  }

  std::atomic_thread_fence(std::memory_order_release);
  out_checksum = hash;
  return true;
}

}  // namespace Mercury::runtime_host
