// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "hot_reload/file_watcher.h"

#include <algorithm>
#include <fstream>
#include <system_error>

namespace Mercury::hot_reload {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

std::string NormalizeKey(const fs::path& path) {
  std::error_code ec;
  fs::path norm = path.lexically_normal();
  if (norm.is_relative()) {
    fs::path abs = fs::absolute(norm, ec);
    if (!ec) norm = abs.lexically_normal();
  }
  return norm.generic_string();
}

}  // namespace

const char* FileChangeKindName(FileChangeKind kind) {
  switch (kind) {
    case FileChangeKind::kCreated:
      return "created";
    case FileChangeKind::kModified:
      return "modified";
    case FileChangeKind::kRemoved:
      return "removed";
  }
  return "modified";
}

FileWatcher::FileWatcher(FileWatcherOptions options)
    : options_(std::move(options)) {}

FileWatcher::~FileWatcher() { Stop(); }

bool FileWatcher::IsTempFileName(std::string_view filename) {
  if (filename.empty()) return true;
  if (filename == ".DS_Store") return true;
  if (filename.ends_with('~')) return true;
  if (filename.starts_with(".#") || filename.starts_with("#")) return true;
  // Common editor / atomic write temp patterns.
  static constexpr std::string_view kSuffixes[] = {
      ".tmp",  ".temp",       ".swp", ".swo", ".swx",
      ".part", ".crdownload", ".bak", ".lock"};
  for (std::string_view suffix : kSuffixes) {
    if (filename.ends_with(suffix)) return true;
  }
  // Mercury's WriteFileAtomic uses ".<name>.tmp.<random>" or similar.
  if (filename.find(".tmp.") != std::string_view::npos) return true;
  return false;
}

bool FileWatcher::HashFile(const fs::path& path, uintmax_t max_bytes,
                           uint64_t* out_hash) {
  if (!out_hash) return false;
  std::error_code ec;
  const uintmax_t size = fs::file_size(path, ec);
  if (ec) return false;
  if (size > max_bytes) return false;

  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  uint64_t hash = kFnvOffsetBasis;
  char buffer[8192];
  while (in) {
    in.read(buffer, sizeof(buffer));
    const std::streamsize count = in.gcount();
    for (std::streamsize i = 0; i < count; ++i) {
      hash ^= static_cast<unsigned char>(buffer[i]);
      hash *= kFnvPrime;
    }
  }
  if (in.bad()) return false;
  *out_hash = hash;
  return true;
}

bool FileWatcher::IsIgnoredPath(const fs::path& rel) const {
  for (const auto& part : rel) {
    const std::string name = part.string();
    for (const auto& ignored : options_.ignored_dirs) {
      if (name == ignored) return true;
    }
  }
  if (options_.ignore_temp_files && IsTempFileName(rel.filename().string())) {
    return true;
  }
  return false;
}

void FileWatcher::AddRoot(const fs::path& path, std::string tag,
                          bool recursive) {
  if (path.empty()) return;
  const std::string key = NormalizeKey(path);
  std::lock_guard lock(mutex_);
  for (const auto& existing : roots_) {
    if (NormalizeKey(existing.path) == key) return;
  }
  roots_.push_back({fs::path(key), std::move(tag), recursive});
  // Force re-baseline on next scan if not yet running, otherwise let next poll
  // discover files cleanly.
  if (!running_.load()) {
    baselined_ = false;
  }
}

void FileWatcher::RemoveRoot(const fs::path& path) {
  const std::string key = NormalizeKey(path);
  std::lock_guard lock(mutex_);
  std::erase_if(roots_, [&](const WatchRoot& root) {
    return NormalizeKey(root.path) == key;
  });
}

void FileWatcher::ClearRoots() {
  std::lock_guard lock(mutex_);
  roots_.clear();
  baseline_.clear();
  pending_.clear();
  baselined_ = false;
}

std::vector<fs::path> FileWatcher::GetRoots() const {
  std::lock_guard lock(mutex_);
  std::vector<fs::path> out;
  out.reserve(roots_.size());
  for (const auto& root : roots_) out.push_back(root.path);
  return out;
}

void FileWatcher::SetCallback(Callback callback) {
  std::lock_guard lock(mutex_);
  callback_ = std::move(callback);
}

void FileWatcher::SnapshotBaseline() {
  std::lock_guard lock(mutex_);
  std::unordered_map<std::string, FileMeta> current;
  std::vector<std::pair<std::string, FileChangeEvent>> unused;
  ScanRootsLocked(current, unused);
  baseline_ = std::move(current);
  pending_.clear();
  baselined_ = true;
}

void FileWatcher::ScanRootsLocked(
    std::unordered_map<std::string, FileMeta>& current,
    std::vector<std::pair<std::string, FileChangeEvent>>& raw) {
  const auto now = std::chrono::steady_clock::now();
  const auto file_now = fs::file_time_type::clock::now();
  const auto record_file = [&](const fs::path& file_path,
                               const std::string& rel_str,
                               const std::string& tag) {
    std::error_code ec;
    const auto mtime = fs::last_write_time(file_path, ec);
    if (ec) return;
    const uintmax_t size = fs::file_size(file_path, ec);
    if (ec) return;

    const std::string key = NormalizeKey(file_path);
    FileMeta meta;
    meta.mtime = mtime;
    meta.size = size;
    meta.relative_path = rel_str;
    meta.tag = tag;

    auto prev_it = baseline_.find(key);
    bool changed = false;
    bool is_new = (prev_it == baseline_.end());

    if (is_new) {
      // On initial baseline, skip reading & hashing old unchanged assets
      // (their mtime will advance on any future edit). Still hash recently
      // written files (<= 3s) so rapid same-tick edits are caught reliably.
      const bool recently_modified =
          (mtime > file_now) || ((file_now - mtime) <= std::chrono::seconds(3));
      if (baselined_ || recently_modified) {
        meta.has_hash =
            HashFile(file_path, options_.max_hash_bytes, &meta.hash);
      }
      changed = baselined_;
    } else {
      const FileMeta& prev = prev_it->second;
      if (prev.mtime != mtime || prev.size != size) {
        meta.has_hash =
            HashFile(file_path, options_.max_hash_bytes, &meta.hash);
        // Only treat as modified if content actually differs when both have
        // hashes, or if size/mtime changed on an unhashed large file.
        if (prev.size != size || !meta.has_hash || !prev.has_hash ||
            meta.hash != prev.hash) {
          changed = true;
        }
      } else if (prev.has_hash) {
        // Carry hash forward without re-reading unchanged files.
        meta.hash = prev.hash;
        meta.has_hash = true;
      }
    }

    current.emplace(key, meta);

    if (changed) {
      FileChangeEvent ev;
      ev.kind = is_new ? FileChangeKind::kCreated : FileChangeKind::kModified;
      ev.path = file_path;
      ev.relative_path = rel_str;
      ev.tag = tag;
      ev.timestamp = now;
      raw.emplace_back(key, std::move(ev));
    }
  };

  for (const WatchRoot& root : roots_) {
    std::error_code ec;
    const fs::file_status st = fs::status(root.path, ec);
    if (ec || !fs::exists(st)) continue;

    if (fs::is_regular_file(st)) {
      record_file(root.path, root.path.filename().generic_string(), root.tag);
      continue;
    }
    if (!fs::is_directory(st)) continue;

    const auto opts = fs::directory_options::skip_permission_denied;
    if (root.recursive) {
      for (fs::recursive_directory_iterator it(root.path, opts, ec), end;
           it != end; it.increment(ec)) {
        if (ec) {
          ec.clear();
          continue;
        }
        const fs::path rel = it->path().lexically_relative(root.path);
        if (it->is_directory(ec)) {
          const std::string dir_name = it->path().filename().string();
          if (std::find(options_.ignored_dirs.begin(),
                        options_.ignored_dirs.end(),
                        dir_name) != options_.ignored_dirs.end()) {
            it.disable_recursion_pending();
          }
          continue;
        }
        if (ec || !it->is_regular_file(ec) || ec) continue;
        if (IsIgnoredPath(rel)) continue;
        record_file(it->path(), rel.generic_string(), root.tag);
      }
    } else {
      for (fs::directory_iterator it(root.path, opts, ec), end; it != end;
           it.increment(ec)) {
        if (ec) {
          ec.clear();
          continue;
        }
        if (!it->is_regular_file(ec) || ec) continue;
        const fs::path rel = it->path().lexically_relative(root.path);
        if (IsIgnoredPath(rel)) continue;
        record_file(it->path(), rel.generic_string(), root.tag);
      }
    }
  }

  if (baselined_) {
    for (const auto& [key, meta] : baseline_) {
      if (!current.contains(key)) {
        FileChangeEvent ev;
        ev.kind = FileChangeKind::kRemoved;
        ev.path = fs::path(key);
        ev.relative_path = meta.relative_path;
        ev.tag = meta.tag;
        ev.timestamp = now;
        raw.emplace_back(key, std::move(ev));
      }
    }
  }
}

void FileWatcher::MergePendingLocked(
    std::vector<std::pair<std::string, FileChangeEvent>>&& raw,
    std::chrono::steady_clock::time_point now) {
  for (auto& [key, ev] : raw) {
    auto it = pending_.find(key);
    if (it == pending_.end()) {
      pending_.emplace(key, PendingEntry{std::move(ev), now});
    } else {
      // Coalesce transitions cleanly:
      // - created + modified => created
      // - created + removed  => cancel (transient temp file)
      // - removed + created  => modified (atomic rename-replace!)
      const FileChangeKind prev = it->second.event.kind;
      const FileChangeKind next = ev.kind;
      if (prev == FileChangeKind::kCreated &&
          next == FileChangeKind::kRemoved) {
        pending_.erase(it);
        continue;
      }
      if (prev == FileChangeKind::kRemoved &&
          next == FileChangeKind::kCreated) {
        ev.kind = FileChangeKind::kModified;
      } else if (prev == FileChangeKind::kCreated &&
                 next == FileChangeKind::kModified) {
        ev.kind = FileChangeKind::kCreated;
      }
      it->second.event = std::move(ev);
      it->second.last_change = now;
    }
  }
}

std::vector<FileChangeEvent> FileWatcher::DrainReadyLocked(
    std::chrono::steady_clock::time_point now, bool ignore_debounce) {
  std::vector<FileChangeEvent> ready;
  for (auto it = pending_.begin(); it != pending_.end();) {
    if (ignore_debounce ||
        (now - it->second.last_change) >= options_.debounce) {
      ready.push_back(std::move(it->second.event));
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
  return ready;
}

std::vector<FileChangeEvent> FileWatcher::PollNow(bool ignore_debounce) {
  std::vector<FileChangeEvent> ready;
  Callback cb;
  {
    std::lock_guard lock(mutex_);
    std::unordered_map<std::string, FileMeta> current;
    std::vector<std::pair<std::string, FileChangeEvent>> raw;
    ScanRootsLocked(current, raw);
    baseline_ = std::move(current);
    baselined_ = true;
    const auto now = std::chrono::steady_clock::now();
    MergePendingLocked(std::move(raw), now);
    ready = DrainReadyLocked(now, ignore_debounce);
    cb = callback_;
  }
  if (!ready.empty() && cb) {
    cb(ready);
  }
  return ready;
}

bool FileWatcher::Start() {
  if (running_.load()) return true;
  {
    std::lock_guard lock(mutex_);
    if (!baselined_) {
      std::unordered_map<std::string, FileMeta> current;
      std::vector<std::pair<std::string, FileChangeEvent>> unused;
      ScanRootsLocked(current, unused);
      baseline_ = std::move(current);
      baselined_ = true;
    }
    stop_requested_.store(false);
    running_.store(true);
  }
  thread_ = std::thread([this] { ThreadMain(); });
  return true;
}

void FileWatcher::Stop() {
  if (!running_.load() && !thread_.joinable()) return;
  {
    std::lock_guard lock(mutex_);
    stop_requested_.store(true);
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
  running_.store(false);
}

void FileWatcher::ThreadMain() {
  const auto idle_step =
      std::max(std::chrono::milliseconds(10), options_.poll_interval);
  const auto active_step =
      std::max(std::chrono::milliseconds(10),
               std::min(options_.poll_interval, options_.debounce.count() > 0
                                                    ? options_.debounce
                                                    : options_.poll_interval));
  while (true) {
    std::vector<FileChangeEvent> ready;
    Callback cb;
    {
      std::unique_lock lock(mutex_);
      const auto sleep_step = pending_.empty() ? idle_step : active_step;
      cv_.wait_for(lock, sleep_step, [this] { return stop_requested_.load(); });
      if (stop_requested_.load()) break;

      std::unordered_map<std::string, FileMeta> current;
      std::vector<std::pair<std::string, FileChangeEvent>> raw;
      ScanRootsLocked(current, raw);
      baseline_ = std::move(current);
      const auto now = std::chrono::steady_clock::now();
      MergePendingLocked(std::move(raw), now);
      ready = DrainReadyLocked(now, false);
      cb = callback_;
    }
    if (!ready.empty() && cb) {
      cb(ready);
    }
  }
}

}  // namespace Mercury::hot_reload
