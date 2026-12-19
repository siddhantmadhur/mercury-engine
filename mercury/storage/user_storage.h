// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * user_storage.h
 *
 * Cross-platform save and user-data storage abstraction for Mercury games.
 *
 * Gameplay code reads and writes logical keys (such as "slots/slot1.sav" or
 * "user://settings.mtext") through Mercury::UserStorage without hardcoding OS
 * paths or SDK calls. By default, RunPlayer configures:
 *   - Desktop (Windows/macOS/Linux): LocalUserStorageBackend under
 *     Mercury::os::UserDataDir(app_scope)
 *   - Web (Emscripten): WebUserStorageBackend backed by IDBFS / IndexedDB
 *
 * Games integrating Steamworks Cloud (ISteamRemoteStorage), Epic Online
 * Services (EOS_PlayerDataStorage), or custom backends can subclass
 * UserStorageBackend and install it via UserStorage::SetBackend() inside a
 * MERCURY_APP_HOOK::OnInit().
 */
#ifndef MERCURY_STORAGE_USER_STORAGE_H
#define MERCURY_STORAGE_USER_STORAGE_H

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "serialization/mtext.h"

namespace Mercury {

namespace fs = std::filesystem;

/**
 * @brief Status returned by UserStorage write/remove/flush operations.
 */
struct StorageStatus {
  bool ok = false;
  std::string error;

  static StorageStatus Ok() { return {true, {}}; }
  static StorageStatus Fail(std::string message) {
    return {false, std::move(message)};
  }

  explicit operator bool() const { return ok; }
};

/**
 * @brief Value-or-error result returned by UserStorage read/list operations.
 */
template <typename T>
struct StorageResult {
  bool ok = false;
  std::string error;
  T value{};

  static StorageResult Ok(T val) { return {true, {}, std::move(val)}; }
  static StorageResult Fail(std::string message) {
    return {false, std::move(message), {}};
  }

  explicit operator bool() const { return ok; }
};

/**
 * @brief Normalizes and validates a logical save key (e.g. "slots/slot1.sav"
 * or "user://slots/slot1.sav").
 *
 * Rejects empty keys, absolute paths, drive prefixes, '..' traversal, NUL
 * bytes, trailing slashes, and characters illegal on desktop filesystems.
 */
bool NormalizeUserKey(std::string_view key, std::string* out_key,
                      std::string* error = nullptr);

/**
 * @brief Normalizes and validates a prefix for ListFiles (empty means all).
 */
bool NormalizeUserPrefix(std::string_view prefix, std::string* out_prefix,
                         std::string* error = nullptr);

/**
 * @brief Abstract storage backend implemented per platform or online SDK.
 *
 * Keys passed to backend methods are already normalized relative paths using
 * '/' separators (without a "user://" prefix). Synchronous methods are required
 * for local/cached backends; strictly asynchronous backends (such as EOS
 * Player Data Storage) may return SupportsSync() == false and override the
 * *Async() methods directly.
 */
class UserStorageBackend {
 public:
  virtual ~UserStorageBackend() = default;

  virtual bool Initialize(std::string_view app_scope,
                          std::string* error = nullptr) {
    (void)app_scope;
    (void)error;
    return true;
  }
  virtual void Shutdown() {}
  virtual void Tick() {}

  virtual bool IsReady() const { return true; }
  virtual bool SupportsSync() const { return true; }
  virtual std::optional<fs::path> GetLocalRoot() const { return std::nullopt; }

  virtual StorageResult<std::vector<uint8_t>> ReadBytes(
      std::string_view key) = 0;
  virtual StorageStatus WriteBytes(std::string_view key,
                                   std::span<const uint8_t> data) = 0;
  virtual StorageStatus Remove(std::string_view key) = 0;
  virtual bool Exists(std::string_view key) = 0;
  virtual StorageResult<std::vector<std::string>> ListFiles(
      std::string_view prefix) = 0;
  virtual StorageStatus Flush() { return StorageStatus::Ok(); }

  virtual void ReadBytesAsync(
      std::string_view key,
      std::function<void(StorageResult<std::vector<uint8_t>>)> callback);
  virtual void WriteBytesAsync(std::string_view key, std::vector<uint8_t> data,
                               std::function<void(StorageStatus)> callback);
  virtual void RemoveAsync(std::string_view key,
                           std::function<void(StorageStatus)> callback);
  virtual void ListFilesAsync(
      std::string_view prefix,
      std::function<void(StorageResult<std::vector<std::string>>)> callback);
  virtual void FlushAsync(std::function<void(StorageStatus)> callback);
};

/**
 * @brief Process-wide user/save storage facade for games and engine systems.
 */
class UserStorage {
 public:
  /**
   * @brief Installs a storage backend, shutting down any previous backend.
   *
   * If `app_scope` is non-empty, calls `backend->Initialize(app_scope, error)`
   * before installing it; if initialization fails, the previous backend is
   * left untouched and false is returned. When `app_scope` is empty, the
   * backend is assumed to already be configured by the caller.
   */
  static bool SetBackend(std::shared_ptr<UserStorageBackend> backend,
                         std::string_view app_scope = {},
                         std::string* error = nullptr);

  /**
   * @brief Installs the platform default backend (Desktop local or Web IDBFS)
   * if no backend has been installed yet.
   */
  static bool InitializeDefault(std::string_view app_scope,
                                std::string* error = nullptr);

  static std::shared_ptr<UserStorageBackend> GetBackend();
  static bool HasBackend();

  /**
   * @brief Flushes pending writes and shuts down the active backend.
   */
  static void Shutdown();

  /**
   * @brief Advances async backend operations (call once per frame).
   */
  static void Tick();

  static bool IsReady();
  static bool SupportsSync();
  static std::optional<fs::path> GetLocalRoot();

  // --- Synchronous API ----------------------------------------------------

  static StorageResult<std::vector<uint8_t>> ReadBytes(std::string_view key);
  static StorageResult<std::string> ReadText(std::string_view key);
  static StorageStatus WriteBytes(std::string_view key,
                                  std::span<const uint8_t> data);
  static StorageStatus WriteText(std::string_view key, std::string_view text);
  static StorageStatus Remove(std::string_view key);
  static bool Exists(std::string_view key);
  static StorageResult<std::vector<std::string>> ListFiles(
      std::string_view prefix = {});
  static StorageStatus Flush();

  // Flat key -> Variant map backed by FlatBuffers CookedSaveData ("MSAV").
  using ValueMap = mtext::PropertyList;

  static StorageStatus SaveData(std::string_view key, const ValueMap& data);
  static StorageResult<ValueMap> LoadData(std::string_view key);

  // Full document save/load backed by FlatBuffers CookedSaveData ("MSAV").
  static StorageStatus SaveDataDocument(std::string_view key,
                                        const mtext::Document& document);
  static StorageResult<mtext::Document> LoadDataDocument(std::string_view key);

  // Direct FlatBuffers serialization/deserialization helpers for CookedSaveData.
  static std::vector<uint8_t> SerializeSaveData(
      const ValueMap& entries, const mtext::Document* sections = nullptr);
  static StorageResult<ValueMap> DeserializeSaveData(
      std::span<const uint8_t> bytes, mtext::Document* out_sections = nullptr);

  // Human-readable JSON save/load (validates JSON syntax on save and load).
  static StorageStatus SaveJson(std::string_view key,
                                std::string_view json_text);
  static StorageResult<std::string> LoadJson(std::string_view key);

  [[deprecated("Use UserStorage::SaveData/LoadData or SaveJson/LoadJson")]]
  static StorageStatus SaveMText(std::string_view key,
                                 const mtext::Document& document);
  [[deprecated("Use UserStorage::SaveData/LoadData or SaveJson/LoadJson")]]
  static StorageResult<mtext::Document> LoadMText(std::string_view key);

  // --- Asynchronous API ---------------------------------------------------

  static void ReadBytesAsync(
      std::string_view key,
      std::function<void(StorageResult<std::vector<uint8_t>>)> callback);
  static void ReadTextAsync(
      std::string_view key,
      std::function<void(StorageResult<std::string>)> callback);
  static void WriteBytesAsync(std::string_view key, std::vector<uint8_t> data,
                              std::function<void(StorageStatus)> callback);
  static void WriteTextAsync(std::string_view key, std::string text,
                             std::function<void(StorageStatus)> callback);
  static void RemoveAsync(std::string_view key,
                          std::function<void(StorageStatus)> callback);
  static void ListFilesAsync(
      std::string_view prefix,
      std::function<void(StorageResult<std::vector<std::string>>)> callback);
  static void FlushAsync(std::function<void(StorageStatus)> callback);

  static void SaveDataAsync(std::string_view key, const ValueMap& data,
                            std::function<void(StorageStatus)> callback);
  static void LoadDataAsync(
      std::string_view key,
      std::function<void(StorageResult<ValueMap>)> callback);

  static void SaveJsonAsync(std::string_view key, std::string json_text,
                            std::function<void(StorageStatus)> callback);
  static void LoadJsonAsync(
      std::string_view key,
      std::function<void(StorageResult<std::string>)> callback);

  [[deprecated("Use UserStorage::SaveDataAsync/LoadDataAsync or SaveJsonAsync/LoadJsonAsync")]]
  static void SaveMTextAsync(std::string_view key,
                             const mtext::Document& document,
                             std::function<void(StorageStatus)> callback);
  [[deprecated("Use UserStorage::SaveDataAsync/LoadDataAsync or SaveJsonAsync/LoadJsonAsync")]]
  static void LoadMTextAsync(
      std::string_view key,
      std::function<void(StorageResult<mtext::Document>)> callback);
};

}  // namespace Mercury

#endif  // MERCURY_STORAGE_USER_STORAGE_H
