// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * web_storage_backend.h
 *
 * Emscripten/WebAssembly UserStorageBackend backed by IDBFS (IndexedDB)
 * mounted at /user/<app_scope>, with automatic MEMFS fallback when IndexedDB
 * is unavailable (e.g. strict private browsing).
 */
#ifndef MERCURY_STORAGE_WEB_STORAGE_BACKEND_H
#define MERCURY_STORAGE_WEB_STORAGE_BACKEND_H

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/local_storage_backend.h"
#include "storage/user_storage.h"

namespace Mercury {

class WebUserStorageBackend : public UserStorageBackend {
 public:
  bool Initialize(std::string_view app_scope,
                  std::string* error = nullptr) override;
  void Shutdown() override;
  void Tick() override;

  bool IsReady() const override;
  std::optional<fs::path> GetLocalRoot() const override;

  StorageResult<std::vector<uint8_t>> ReadBytes(std::string_view key) override;
  StorageStatus WriteBytes(std::string_view key,
                           std::span<const uint8_t> data) override;
  StorageStatus Remove(std::string_view key) override;
  bool Exists(std::string_view key) override;
  StorageResult<std::vector<std::string>> ListFiles(
      std::string_view prefix) override;
  StorageStatus Flush() override;

  void ReadBytesAsync(std::string_view key,
                      std::function<void(StorageResult<std::vector<uint8_t>>)>
                          callback) override;
  void WriteBytesAsync(std::string_view key, std::vector<uint8_t> data,
                       std::function<void(StorageStatus)> callback) override;
  void RemoveAsync(std::string_view key,
                   std::function<void(StorageStatus)> callback) override;
  void ListFilesAsync(
      std::string_view prefix,
      std::function<void(StorageResult<std::vector<std::string>>)> callback)
      override;
  void FlushAsync(std::function<void(StorageStatus)> callback) override;

 private:
  void PumpReadyQueue();
  void PumpFlushCallbacks();
  void SchedulePersist();

  LocalUserStorageBackend local_;
  std::string mount_point_;
  bool ready_ = false;
  bool persistent_ = false;
  std::vector<std::function<void(bool)>> ready_queue_;
  std::vector<std::pair<int, std::function<void(StorageStatus)>>>
      flush_waiters_;
};

}  // namespace Mercury

#endif  // MERCURY_STORAGE_WEB_STORAGE_BACKEND_H
