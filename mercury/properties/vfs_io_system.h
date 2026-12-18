// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * vfs_io_system.h
 *
 * Lets Assimp read models (and the files they reference, like a glTF's .bin
 * or an OBJ's .mtl) through os::ReadBytes, so they can come from a mounted
 * .mpack.
 */
#ifndef MERCURY_PROPERTIES_VFS_IO_SYSTEM_H
#define MERCURY_PROPERTIES_VFS_IO_SYSTEM_H

#include <algorithm>
#include <cstring>
#include <vector>

#include "assimp/IOStream.hpp"
#include "assimp/IOSystem.hpp"
#include "assimp/Importer.hpp"
#include "os/filesystem.h"

namespace Mercury {

class VfsIOStream : public Assimp::IOStream {
 public:
  explicit VfsIOStream(std::vector<uint8_t> data) : data_(std::move(data)) {}

  size_t Read(void* buffer, size_t size, size_t count) override {
    if (!buffer || size == 0 || count == 0 || pos_ >= data_.size()) return 0;
    const size_t items = std::min(count, (data_.size() - pos_) / size);
    if (items == 0) return 0;
    std::memcpy(buffer, data_.data() + pos_, items * size);
    pos_ += items * size;
    return items;
  }
  size_t Write(const void*, size_t, size_t) override { return 0; }
  aiReturn Seek(size_t offset, aiOrigin origin) override {
    size_t target = 0;
    switch (origin) {
      case aiOrigin_SET:
        target = offset;
        break;
      case aiOrigin_CUR:
        // Check before adding so a large offset cannot wrap size_t.
        if (offset > data_.size() - pos_) return aiReturn_FAILURE;
        target = pos_ + offset;
        break;
      case aiOrigin_END:
        if (offset > data_.size()) return aiReturn_FAILURE;
        target = data_.size() - offset;
        break;
      default:
        return aiReturn_FAILURE;
    }
    if (target > data_.size()) return aiReturn_FAILURE;
    pos_ = target;
    return aiReturn_SUCCESS;
  }
  size_t Tell() const override { return pos_; }
  size_t FileSize() const override { return data_.size(); }
  void Flush() override {}

 private:
  std::vector<uint8_t> data_;
  size_t pos_ = 0;
};

class VfsIOSystem : public Assimp::IOSystem {
 public:
  explicit VfsIOSystem(fs::path allowed_root = {})
      : allowed_root_(std::move(allowed_root)) {}

  bool Exists(const char* file) const override {
    if (!file || !IsAllowed(file)) return false;
    return os::Exists(file);
  }
  char getOsSeparator() const override { return '/'; }
  Assimp::IOStream* Open(const char* file, const char* mode) override {
    if (!file || !mode) return nullptr;
    // Assimp documents "rb", "r", and "rt" as the supported read modes.
    // This adapter is read-only, so reject anything else instead of
    // silently ignoring unknown mode characters.
    const bool read_only = std::strcmp(mode, "r") == 0 ||
                           std::strcmp(mode, "rb") == 0 ||
                           std::strcmp(mode, "rt") == 0;
    if (!read_only || !IsAllowed(file)) return nullptr;
    auto data = os::ReadBytes(file);
    return data ? new VfsIOStream(std::move(*data)) : nullptr;
  }
  void Close(Assimp::IOStream* file) override { delete file; }

 private:
  bool IsAllowed(const char* file) const {
    if (allowed_root_.empty()) return true;
    return os::IsPathContainedIn(fs::path(file), allowed_root_);
  }

  fs::path allowed_root_;
};

// Makes `importer` read through the VFS when a pack is mounted or when reads
// must be confined inside `allowed_root` (the project root or model folder).
inline void UseVfs(Assimp::Importer& importer,
                   const fs::path& allowed_root = {}) {
  if (!allowed_root.empty() || os::HasMounts()) {
    importer.SetIOHandler(new VfsIOSystem(allowed_root));
  }
}

}  // namespace Mercury

#endif  // MERCURY_PROPERTIES_VFS_IO_SYSTEM_H
