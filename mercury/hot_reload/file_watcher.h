// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * file_watcher.h
 *
 * Cross-platform RAII directory/file watcher with debouncing, coalescing, and
 * atomic-rename support. Detects changes using mtime + size + FNV-1a content
 * fingerprint so rapid back-to-back writes within the same filesystem tick
 * (common on macOS APFS/HFS+ and automated LLM edits) are never missed.
 */
#ifndef MERCURY_HOT_RELOAD_FILE_WATCHER_H
#define MERCURY_HOT_RELOAD_FILE_WATCHER_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Mercury::hot_reload {

enum class FileChangeKind { kCreated, kModified, kRemoved };

const char* FileChangeKindName(FileChangeKind kind);

struct FileChangeEvent {
  FileChangeKind kind = FileChangeKind::kModified;
  std::filesystem::path path;
  // Relative path under the watch root that detected the event, '/'-separated.
  std::string relative_path;
  // Optional prefix tag (e.g. "res://" or "shader://") supplied when the root
  // was registered.
  std::string tag;
  std::chrono::steady_clock::time_point timestamp;
};

struct FileWatcherOptions {
  // Background scan interval when Start() is active.
  std::chrono::milliseconds poll_interval{400};
  // Coalesce burst edits to the same file until it stays quiet for this long.
  std::chrono::milliseconds debounce{80};
  // Directories skipped at any depth below a watched root.
  std::vector<std::string> ignored_dirs{".mercury",    ".git",        ".hg",
                                        ".svn",        "build",       "Builds",
                                        "DerivedData", "node_modules"};
  // Ignore temporary/editor swap files (ending in .tmp, .swp, .part, ~, etc.).
  bool ignore_temp_files = true;
  // Limit maximum file size hashed for content fingerprinting (larger files
  // still trigger on mtime or size change).
  uintmax_t max_hash_bytes = 4 * 1024 * 1024;
};

class FileWatcher {
 public:
  using Callback = std::function<void(const std::vector<FileChangeEvent>&)>;

  explicit FileWatcher(FileWatcherOptions options = {});
  ~FileWatcher();

  FileWatcher(const FileWatcher&) = delete;
  FileWatcher& operator=(const FileWatcher&) = delete;

  // Adds a directory (or single file) to watch. Safe to call before or after
  // Start(). Duplicate paths are ignored. `tag` is copied to emitted events.
  void AddRoot(const std::filesystem::path& path, std::string tag = "",
               bool recursive = true);
  void RemoveRoot(const std::filesystem::path& path);
  void ClearRoots();
  std::vector<std::filesystem::path> GetRoots() const;

  // Registers a callback invoked on flushed batches (from background thread
  // when running, or synchronously from FlushDebounced()).
  void SetCallback(Callback callback);

  // Starts/stops the background watcher thread. Stop() joins cleanly.
  bool Start();
  void Stop();
  bool IsRunning() const { return running_.load(); }

  // Takes an immediate initial baseline snapshot without emitting events.
  void SnapshotBaseline();

  // Scans all roots synchronously and returns debounced events ready now.
  // Passing `ignore_debounce = true` immediately flushes all pending changes
  // (ideal for deterministic unit tests and explicit RPC reload requests).
  std::vector<FileChangeEvent> PollNow(bool ignore_debounce = false);

  // Returns whether a relative filename looks like a transient temp/swap file.
  static bool IsTempFileName(std::string_view filename);

  // Computes a fast 64-bit FNV-1a fingerprint of a file's contents.
  // Returns true on success.
  static bool HashFile(const std::filesystem::path& path, uintmax_t max_bytes,
                       uint64_t* out_hash);

 private:
  struct WatchRoot {
    std::filesystem::path path;
    std::string tag;
    bool recursive = true;
  };

  struct FileMeta {
    std::filesystem::file_time_type mtime{};
    uintmax_t size = 0;
    uint64_t hash = 0;
    bool has_hash = false;
    std::string relative_path;
    std::string tag;
  };

  struct PendingEntry {
    FileChangeEvent event;
    std::chrono::steady_clock::time_point last_change;
  };

  bool IsIgnoredPath(const std::filesystem::path& rel) const;
  void ScanRootsLocked(
      std::unordered_map<std::string, FileMeta>& current,
      std::vector<std::pair<std::string, FileChangeEvent>>& raw);
  void MergePendingLocked(
      std::vector<std::pair<std::string, FileChangeEvent>>&& raw,
      std::chrono::steady_clock::time_point now);
  std::vector<FileChangeEvent> DrainReadyLocked(
      std::chrono::steady_clock::time_point now, bool ignore_debounce);
  void ThreadMain();

  FileWatcherOptions options_;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<WatchRoot> roots_;
  std::unordered_map<std::string, FileMeta> baseline_;
  std::unordered_map<std::string, PendingEntry> pending_;
  Callback callback_;
  bool baselined_ = false;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::thread thread_;
};

}  // namespace Mercury::hot_reload

#endif  // MERCURY_HOT_RELOAD_FILE_WATCHER_H
