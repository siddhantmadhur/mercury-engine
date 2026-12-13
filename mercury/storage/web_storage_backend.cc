// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "storage/web_storage_backend.h"

#include <cstdlib>
#include <utility>

#include "os/filesystem.h"

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

namespace Mercury {

#if defined(__EMSCRIPTEN__)
extern "C" {

// clang-format off
EM_JS(char*, MercuryStorageResolvePreMountedDirJs, (), {
  var dir = (typeof Module !== "undefined" && Module._mercuryDefaultUserDir)
                ? String(Module._mercuryDefaultUserDir)
                : "";
  if (!dir) return 0;
  var len = lengthBytesUTF8(dir) + 1;
  var buf = _malloc(len);
  stringToUTF8(dir, buf, len);
  return buf;
});

EM_JS(void, MercuryStorageEnsureIdbfsMountedJs, (const char* mount_point), {
  var mountPoint = UTF8ToString(mount_point);
  var root = Module._mercuryUserStorage =
      Module._mercuryUserStorage || {mounts : {}};
  if (root.mounts[mountPoint]) return;

  var parts = mountPoint.split("/").filter(Boolean);
  var cur = "";
  for (var i = 0; i < parts.length; i++) {
    cur += "/" + parts[i];
    try {
      FS.mkdir(cur);
    } catch (_) {
    }
  }

  var state = {
    ready : false,
    persistent : false,
    syncing : false,
    resync : false,
    dirty : false,
    syncGen : 0,
    lastError : ""
  };
  root.mounts[mountPoint] = state;

  var runPersistSync = function() {
    if (!state.persistent) {
      state.dirty = false;
      state.syncGen += 1;
      return;
    }
    if (state.syncing) {
      state.resync = true;
      return;
    }
    state.syncing = true;
    state.dirty = false;
    try {
      FS.syncfs(false, finishSync);
    } catch (e) {
      finishSync(e);
    }
  };
  var finishSync = function(err) {
    state.syncing = false;
    state.syncGen += 1;
    state.lastError = err ? String(err) : "";
    if (state.resync) {
      state.resync = false;
      runPersistSync();
    }
  };
  state.runPersistSync = runPersistSync;

  try {
    var idbfs = (typeof IDBFS !== "undefined") ? IDBFS : Module.IDBFS;
    if (idbfs && typeof indexedDB !== "undefined") {
      FS.mount(idbfs, {}, mountPoint);
      state.persistent = true;
      state.syncing = true;
      FS.syncfs(
          true, function(err) {
            state.ready = true;
            state.syncing = false;
            state.syncGen += 1;
            state.lastError = err ? String(err) : "";
            if (state.resync) {
              state.resync = false;
              runPersistSync();
            }
          });
    } else {
      state.ready = true;
    }
  } catch (e) {
    state.persistent = false;
    state.ready = true;
    state.lastError = String(e);
  }

  if (state.persistent && typeof navigator !== "undefined" &&
      navigator.storage && typeof navigator.storage.persist === "function") {
    navigator.storage.persist().catch(function(){});
  }

  if (!state.listenersAttached && typeof window !== "undefined") {
    state.listenersAttached = true;
    var flushIfDirty = function() {
      if (state.dirty) runPersistSync();
    };
    window.addEventListener("pagehide", flushIfDirty);
    if (typeof document !== "undefined") {
      document.addEventListener(
          "visibilitychange", function() {
            if (document.visibilityState === "hidden") flushIfDirty();
          });
    }
  }
});
// clang-format on

EM_JS(int, MercuryStorageIsIdbfsReadyJs, (const char* mount_point), {
  var mountPoint = UTF8ToString(mount_point);
  var root = Module._mercuryUserStorage;
  var state = (root && root.mounts) ? root.mounts[mountPoint] : null;
  return (state && state.ready) ? 1 : 0;
});

EM_JS(int, MercuryStorageIsIdbfsPersistentJs, (const char* mount_point), {
  var mountPoint = UTF8ToString(mount_point);
  var root = Module._mercuryUserStorage;
  var state = (root && root.mounts) ? root.mounts[mountPoint] : null;
  return (state && state.persistent) ? 1 : 0;
});

EM_JS(int, MercuryStorageTriggerIdbfsPersistJs, (const char* mount_point), {
  var mountPoint = UTF8ToString(mount_point);
  var root = Module._mercuryUserStorage;
  var state = (root && root.mounts) ? root.mounts[mountPoint] : null;
  if (!state) return 0;
  state.dirty = true;
  if (state.runPersistSync) state.runPersistSync();
  return state.syncGen + ((state.syncing || state.resync) ? 1 : 0);
});

EM_JS(int, MercuryStorageCurrentSyncGenJs, (const char* mount_point), {
  var mountPoint = UTF8ToString(mount_point);
  var root = Module._mercuryUserStorage;
  var state = (root && root.mounts) ? root.mounts[mountPoint] : null;
  if (!state) return 0;
  return (state.syncing || state.resync) ? -1 : state.syncGen;
});

EM_JS(char*, MercuryStorageLastErrorJs, (const char* mount_point), {
  var mountPoint = UTF8ToString(mount_point);
  var root = Module._mercuryUserStorage;
  var state = (root && root.mounts) ? root.mounts[mountPoint] : null;
  var msg = (state && state.lastError) ? String(state.lastError) : "";
  if (!msg) return 0;
  var len = lengthBytesUTF8(msg) + 1;
  var buf = _malloc(len);
  stringToUTF8(msg, buf, len);
  return buf;
});

}  // extern "C"

namespace {

std::string ResolvePreMountedDirJs() {
  char* ptr = MercuryStorageResolvePreMountedDirJs();
  if (!ptr) return {};
  std::string out(ptr);
  std::free(ptr);
  return out;
}

void EnsureIdbfsMountedJs(const char* mount_point) {
  MercuryStorageEnsureIdbfsMountedJs(mount_point);
}

bool IsIdbfsReadyJs(const char* mount_point) {
  return MercuryStorageIsIdbfsReadyJs(mount_point) != 0;
}

bool IsIdbfsPersistentJs(const char* mount_point) {
  return MercuryStorageIsIdbfsPersistentJs(mount_point) != 0;
}

int TriggerIdbfsPersistJs(const char* mount_point) {
  return MercuryStorageTriggerIdbfsPersistJs(mount_point);
}

int CurrentSyncGenJs(const char* mount_point) {
  return MercuryStorageCurrentSyncGenJs(mount_point);
}

std::string LastSyncErrorJs(const char* mount_point) {
  char* ptr = MercuryStorageLastErrorJs(mount_point);
  if (!ptr) return {};
  std::string out(ptr);
  std::free(ptr);
  return out;
}

}  // namespace
#endif

bool WebUserStorageBackend::Initialize(std::string_view app_scope,
                                       std::string* error) {
  mount_point_.clear();
#if defined(__EMSCRIPTEN__)
  if (const char* custom = std::getenv("MERCURY_USER_DATA_DIR");
      !(custom && *custom)) {
    mount_point_ = ResolvePreMountedDirJs();
  }
  if (mount_point_.empty()) {
    mount_point_ = os::UserDataDir(app_scope).generic_string();
  }
  EnsureIdbfsMountedJs(mount_point_.c_str());
  ready_ = IsIdbfsReadyJs(mount_point_.c_str());
  persistent_ = IsIdbfsPersistentJs(mount_point_.c_str());
#else
  mount_point_ = os::UserDataDir(app_scope).generic_string();
  ready_ = true;
  persistent_ = true;
#endif
  local_ = LocalUserStorageBackend(fs::path(mount_point_));
  return local_.Initialize(app_scope, error);
}

void WebUserStorageBackend::Shutdown() {
  Flush();
  auto queued = std::move(ready_queue_);
  ready_queue_.clear();
  for (auto& task : queued) {
    if (task) task(false);
  }
  auto waiters = std::move(flush_waiters_);
  flush_waiters_.clear();
  for (auto& waiter : waiters) {
    if (waiter.second) {
      waiter.second(StorageStatus::Fail(
          "storage backend shut down before flush finished"));
    }
  }
  local_.Shutdown();
}

void WebUserStorageBackend::Tick() {
#if defined(__EMSCRIPTEN__)
  if (!ready_ && !mount_point_.empty()) {
    ready_ = IsIdbfsReadyJs(mount_point_.c_str());
  }
#endif
  if (ready_) PumpReadyQueue();
  PumpFlushCallbacks();
}

bool WebUserStorageBackend::IsReady() const {
#if defined(__EMSCRIPTEN__)
  if (!ready_ && !mount_point_.empty()) {
    return IsIdbfsReadyJs(mount_point_.c_str());
  }
#endif
  return ready_;
}

std::optional<fs::path> WebUserStorageBackend::GetLocalRoot() const {
  return local_.GetLocalRoot();
}

StorageResult<std::vector<uint8_t>> WebUserStorageBackend::ReadBytes(
    std::string_view key) {
  return local_.ReadBytes(key);
}

StorageStatus WebUserStorageBackend::WriteBytes(std::string_view key,
                                                std::span<const uint8_t> data) {
  StorageStatus status = local_.WriteBytes(key, data);
  if (status) SchedulePersist();
  return status;
}

StorageStatus WebUserStorageBackend::Remove(std::string_view key) {
  StorageStatus status = local_.Remove(key);
  if (status) SchedulePersist();
  return status;
}

bool WebUserStorageBackend::Exists(std::string_view key) {
  return local_.Exists(key);
}

StorageResult<std::vector<std::string>> WebUserStorageBackend::ListFiles(
    std::string_view prefix) {
  return local_.ListFiles(prefix);
}

StorageStatus WebUserStorageBackend::Flush() {
  SchedulePersist();
  return StorageStatus::Ok();
}

void WebUserStorageBackend::SchedulePersist() {
#if defined(__EMSCRIPTEN__)
  if (!mount_point_.empty()) {
    TriggerIdbfsPersistJs(mount_point_.c_str());
  }
#endif
}

void WebUserStorageBackend::PumpReadyQueue() {
  if (ready_queue_.empty()) return;
  auto queued = std::move(ready_queue_);
  ready_queue_.clear();
  for (auto& task : queued) {
    if (task) task(true);
  }
}

void WebUserStorageBackend::PumpFlushCallbacks() {
  if (flush_waiters_.empty()) return;
#if defined(__EMSCRIPTEN__)
  const int gen =
      mount_point_.empty() ? 0 : CurrentSyncGenJs(mount_point_.c_str());
  if (gen < 0) return;
  const std::string last_error = mount_point_.empty()
                                     ? std::string()
                                     : LastSyncErrorJs(mount_point_.c_str());
#else
  const int gen = 0;
  const std::string last_error;
#endif
  auto waiters = std::move(flush_waiters_);
  flush_waiters_.clear();
  std::vector<std::pair<int, std::function<void(StorageStatus)>>> ready;
  for (auto& entry : waiters) {
    if (gen >= entry.first) {
      ready.push_back(std::move(entry));
    } else {
      flush_waiters_.push_back(std::move(entry));
    }
  }
  const StorageStatus status = last_error.empty()
                                   ? StorageStatus::Ok()
                                   : StorageStatus::Fail(last_error);
  for (auto& entry : ready) {
    if (entry.second) entry.second(status);
  }
}

void WebUserStorageBackend::ReadBytesAsync(
    std::string_view key,
    std::function<void(StorageResult<std::vector<uint8_t>>)> callback) {
  if (IsReady()) {
    auto res = ReadBytes(key);
    if (callback) callback(std::move(res));
    return;
  }
  ready_queue_.push_back([this, k = std::string(key),
                          cb = std::move(callback)](bool ready) mutable {
    if (!ready) {
      if (cb) {
        cb(StorageResult<std::vector<uint8_t>>::Fail(
            "storage backend shut down"));
      }
      return;
    }
    auto res = ReadBytes(k);
    if (cb) cb(std::move(res));
  });
}

void WebUserStorageBackend::WriteBytesAsync(
    std::string_view key, std::vector<uint8_t> data,
    std::function<void(StorageStatus)> callback) {
  auto execute = [this, k = std::string(key), bytes = std::move(data),
                  cb = std::move(callback)](bool ready) mutable {
    if (!ready) {
      if (cb) cb(StorageStatus::Fail("storage backend shut down"));
      return;
    }
    StorageStatus status = local_.WriteBytes(k, bytes);
    if (!status) {
      if (cb) cb(std::move(status));
      return;
    }
    FlushAsync(std::move(cb));
  };
  if (IsReady()) {
    execute(true);
  } else {
    ready_queue_.push_back(std::move(execute));
  }
}

void WebUserStorageBackend::RemoveAsync(
    std::string_view key, std::function<void(StorageStatus)> callback) {
  auto execute = [this, k = std::string(key),
                  cb = std::move(callback)](bool ready) mutable {
    if (!ready) {
      if (cb) cb(StorageStatus::Fail("storage backend shut down"));
      return;
    }
    StorageStatus status = local_.Remove(k);
    if (!status) {
      if (cb) cb(std::move(status));
      return;
    }
    FlushAsync(std::move(cb));
  };
  if (IsReady()) {
    execute(true);
  } else {
    ready_queue_.push_back(std::move(execute));
  }
}

void WebUserStorageBackend::ListFilesAsync(
    std::string_view prefix,
    std::function<void(StorageResult<std::vector<std::string>>)> callback) {
  if (IsReady()) {
    auto res = ListFiles(prefix);
    if (callback) callback(std::move(res));
    return;
  }
  ready_queue_.push_back([this, p = std::string(prefix),
                          cb = std::move(callback)](bool ready) mutable {
    if (!ready) {
      if (cb) {
        cb(StorageResult<std::vector<std::string>>::Fail(
            "storage backend shut down"));
      }
      return;
    }
    auto res = ListFiles(p);
    if (cb) cb(std::move(res));
  });
}

void WebUserStorageBackend::FlushAsync(
    std::function<void(StorageStatus)> callback) {
#if defined(__EMSCRIPTEN__)
  if (!mount_point_.empty() && persistent_) {
    const int target_gen = TriggerIdbfsPersistJs(mount_point_.c_str());
    const int current_gen = CurrentSyncGenJs(mount_point_.c_str());
    if (current_gen >= 0 && current_gen >= target_gen) {
      if (callback) callback(StorageStatus::Ok());
      return;
    }
    flush_waiters_.emplace_back(target_gen, std::move(callback));
    return;
  }
#endif
  if (callback) callback(StorageStatus::Ok());
}

}  // namespace Mercury
