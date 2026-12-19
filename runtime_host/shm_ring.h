// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_SHM_RING_H
#define MERCURY_RUNTIME_HOST_SHM_RING_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace Mercury::runtime_host {

constexpr uint64_t kFnv1a64OffsetBasis = 0xcbf29ce484222325ULL;
constexpr uint64_t kFnv1a64Prime = 0x00000100000001b3ULL;

inline uint64_t Fnv1a64Update(uint64_t hash, const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    hash ^= static_cast<uint64_t>(data[i]);
    hash *= kFnv1a64Prime;
  }
  return hash;
}

// 3-slot cross-platform BGRA8 shared-memory pixel ring:
//   - Linux: memfd_create() FD passed via SCM_RIGHTS
//   - macOS/POSIX: shm_open() + immediate shm_unlink() FD passed via SCM_RIGHTS
//   - Windows: CreateFileMappingW() named section
class ShmRing {
 public:
  static constexpr uint32_t kSlotCount = 3;

  ShmRing() = default;
  ~ShmRing();

  ShmRing(const ShmRing&) = delete;
  ShmRing& operator=(const ShmRing&) = delete;

  bool Allocate(uint32_t width, uint32_t height, std::string& out_error);
  void Reset();

  bool IsAllocated() const { return base_ != nullptr; }
  uint32_t Width() const { return width_; }
  uint32_t Height() const { return height_; }
  uint32_t Stride() const { return stride_; }
  size_t SlotBytes() const { return slot_bytes_; }
  size_t TotalBytes() const { return total_bytes_; }

  // POSIX FD for SCM_RIGHTS transfer (-1 on Windows or when unallocated).
  int Fd() const { return fd_; }

  // Named mapping handle (used on Windows; empty on POSIX FD-passed rings).
  const std::string& Name() const { return name_; }

  // Writes a deterministic non-zero BGRA8 test pattern seeded by
  // (generation, frame_seed) into `slot` in [0, kSlotCount) and computes the
  // row-by-row active-pixel FNV-1a 64-bit checksum.
  bool WriteTestFrame(uint32_t slot, uint64_t generation, uint64_t frame_seed,
                      uint64_t& out_checksum);

  // Writes an RGBA8 frame (width * height * 4 bytes, top-down) into `slot` as
  // BGRA8 and computes the row-by-row active-pixel FNV-1a 64-bit checksum.
  bool WriteRgbaFrame(uint32_t slot, const uint8_t* rgba, uint32_t width,
                      uint32_t height, uint64_t& out_checksum);

 private:
  uint8_t* base_ = nullptr;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint32_t stride_ = 0;
  size_t slot_bytes_ = 0;
  size_t total_bytes_ = 0;
  int fd_ = -1;
  void* win_mapping_ = nullptr;
  std::string name_;
};

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_SHM_RING_H
