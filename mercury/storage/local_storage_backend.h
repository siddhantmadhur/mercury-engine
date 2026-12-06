// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * local_storage_backend.h
 *
 * Filesystem-backed UserStorageBackend for desktop platforms (Windows, macOS,
 * Linux) and Emscripten POSIX filesystems (used by WebUserStorageBackend).
 */
#ifndef MERCURY_STORAGE_LOCAL_STORAGE_BACKEND_H
#define MERCURY_STORAGE_LOCAL_STORAGE_BACKEND_H

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "storage/user_storage.h"

namespace Mercury {

class LocalUserStorageBackend : public UserStorageBackend {
 public:
  LocalUserStorageBackend() = default;
  explicit LocalUserStorageBackend(fs::path explicit_root)
      : explicit_root_(std::move(explicit_root)) {}

  bool Initialize(std::string_view app_scope,
                  std::string* error = nullptr) override;
  std::optional<fs::path> GetLocalRoot() const override;

  StorageResult<std::vector<uint8_t>> ReadBytes(std::string_view key) override;
  StorageStatus WriteBytes(std::string_view key,
                           std::span<const uint8_t> data) override;
  StorageStatus Remove(std::string_view key) override;
  bool Exists(std::string_view key) override;
  StorageResult<std::vector<std::string>> ListFiles(
      std::string_view prefix) override;

 private:
  fs::path ResolveSafePath(std::string_view normalized_key, bool create_parents,
                           std::string* error) const;

  fs::path explicit_root_;
  fs::path root_;
  fs::path real_root_;
  bool initialized_ = false;
};

}  // namespace Mercury

#endif  // MERCURY_STORAGE_LOCAL_STORAGE_BACKEND_H
