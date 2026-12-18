// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * hot_reload_manager.h
 *
 * Central coordinator for Mercury's live hot-reload system:
 *   - Background FileWatcher with debounced change detection
 *   - Thread-safe reload queue flushed at safe MapScene::OnFrame boundaries
 *   - Atomic parse-before-swap asset reloaders (materials, textures, models,
 *     shaders, audio/mixers, UXML, USS, input actions, prefabs, animations,
 *     and reloadable C++ script modules)
 *   - Play-mode live property tuning (LivePropertyEditor) with keep/revert
 *   - Bounded event ring buffer + status summary for Editor, CLI, and LLMs
 */
#ifndef MERCURY_HOT_RELOAD_HOT_RELOAD_MANAGER_H
#define MERCURY_HOT_RELOAD_HOT_RELOAD_MANAGER_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "hot_reload/file_watcher.h"
#include "hot_reload/live_tuning.h"
#include "hot_reload/script_hot_reload.h"

namespace Mercury {

class MapScene;

namespace hot_reload {

enum class HotReloadAssetKind {
  kUnknown,
  kMaterial,      // .masset (Material or generic DataAsset)
  kTexture,       // .png, .jpg, .jpeg, .tga, .bmp, .hdr, .exr
  kModel,         // .obj, .gltf, .glb, .fbx
  kShader,        // .shbin
  kAudio,         // .wav, .ogg, .mp3, .flac, .maudio
  kUxml,          // .uxml
  kUss,           // .uss
  kInputActions,  // .minput
  kPrefab,        // .mprefab
  kAnimation,     // .manim
  kScriptModule,  // .dylib, .so, .dll
};

const char* HotReloadAssetKindName(HotReloadAssetKind kind);
HotReloadAssetKind ClassifyAssetPath(std::string_view path);

struct HotReloadEvent {
  uint64_t seq = 0;
  int64_t timestamp_ms = 0;
  HotReloadAssetKind kind = HotReloadAssetKind::kUnknown;
  std::string path;  // res:// path when under project root, else file path
  bool success = false;
  double duration_ms = 0.0;
  std::string message;
};

struct HotReloadStats {
  bool enabled = false;
  bool watching = false;
  uint64_t total_reloads = 0;
  uint64_t total_failures = 0;
  uint64_t pending_count = 0;
  uint32_t script_generation = 0;
  size_t active_overrides = 0;
  std::vector<std::string> watched_roots;
};

class HotReloadManager {
 public:
  using ShaderReloadFn = std::function<bool(std::string_view shader_name)>;
  using DataAssetReloadFn =
      std::function<void(std::string_view res_path, std::string_view type)>;
  using ReloadListenerFn = std::function<void(const HotReloadEvent&)>;

  explicit HotReloadManager(MapScene& scene);
  ~HotReloadManager();

  HotReloadManager(const HotReloadManager&) = delete;
  HotReloadManager& operator=(const HotReloadManager&) = delete;

  // Starts watching the scene's project directory (and optional extra roots
  // like loose compiled shaders). Safe to call multiple times.
  bool Enable(bool start_watcher = true,
              FileWatcherOptions options = FileWatcherOptions{});
  void Disable();
  bool IsEnabled() const { return enabled_.load(); }
  bool IsWatching() const { return watcher_ && watcher_->IsRunning(); }

  // Adds an extra directory/file to watch (e.g. compiled shader dir or script
  // .dylib output path).
  void WatchPath(const std::filesystem::path& path, std::string tag = "",
                 bool recursive = true);

  // Registers a callback invoked by BgfxApplication when a .shbin changes.
  void SetShaderReloadCallback(ShaderReloadFn fn);
  // Registers a listener notified whenever a DataAsset (.masset) reloads.
  void AddDataAssetReloadListener(DataAssetReloadFn fn);
  // Registers a listener notified for every completed reload event.
  void AddReloadListener(ReloadListenerFn fn);

  // Thread-safe: enqueues a file change for processing on the next safe
  // FlushPending() frame boundary.
  void EnqueueChange(const FileChangeEvent& event);

  // Synchronously polls the watcher (optionally ignoring debounce) and
  // processes all queued reloads on the calling (game/main) thread.
  // Returns the number of reload events processed.
  size_t PollAndFlush(bool ignore_debounce = false);

  // Processes all queued reloads on the calling (game/main) thread.
  // Safe to call at the start of MapScene::OnFrame.
  size_t FlushPending();

  // Immediately reloads one asset by `res://` path (or filesystem path).
  // Atomic: malformed/invalid files fail gracefully leaving the live asset
  // intact.
  HotReloadEvent ReloadAsset(std::string_view path);

  // Reloads all currently cached/loaded reloadable assets in the scene.
  std::vector<HotReloadEvent> ReloadAllAssets();

  // Access live property/material tuning (Unity Play-mode editing).
  LivePropertyEditor& LiveTuning() { return live_tuning_; }
  const LivePropertyEditor& LiveTuning() const { return live_tuning_; }

  // Access C++ script module hot-reloader (Unity assembly reload for C++).
  ScriptHotReloader& Scripts() { return scripts_; }
  const ScriptHotReloader& Scripts() const { return scripts_; }

  // Returns recent reload events (oldest first), up to `limit` newest entries
  // when `limit > 0`, or events with `seq > since_seq`.
  std::vector<HotReloadEvent> GetEvents(uint64_t since_seq = 0,
                                        size_t limit = 64) const;
  HotReloadStats GetStats() const;

  // Compact JSON summary suitable for play_status / RPC / CLI tools.
  std::string StatusJson(uint64_t since_seq = 0, size_t max_events = 32) const;

  // Handles one JSON request from RPC/CLI (`hot_reload_req` stdin protocol)
  // and returns a JSON response string.
  std::string HandleRequestJson(std::string_view request_json);

 private:
  static constexpr size_t kMaxEventHistory = 128;

  HotReloadEvent ReloadOne(const std::string& path,
                           const std::filesystem::path& abs_path,
                           HotReloadAssetKind kind);
  HotReloadEvent ReloadMaterialOrDataAsset(std::string_view res_path,
                                           const std::filesystem::path& abs);
  HotReloadEvent ReloadTexture(std::string_view res_path,
                               const std::filesystem::path& abs);
  HotReloadEvent ReloadModel(std::string_view res_path,
                             const std::filesystem::path& abs);
  HotReloadEvent ReloadShader(std::string_view name,
                              const std::filesystem::path& abs);
  HotReloadEvent ReloadAudio(std::string_view res_path,
                             const std::filesystem::path& abs);
  HotReloadEvent ReloadUxml(std::string_view res_path,
                            const std::filesystem::path& abs);
  HotReloadEvent ReloadUss(std::string_view res_path,
                           const std::filesystem::path& abs);
  HotReloadEvent ReloadInputActions(std::string_view res_path,
                                    const std::filesystem::path& abs);
  HotReloadEvent ReloadPrefab(std::string_view res_path,
                              const std::filesystem::path& abs);
  HotReloadEvent ReloadAnimation(std::string_view res_path,
                                 const std::filesystem::path& abs);
  HotReloadEvent ReloadScriptModule(const std::filesystem::path& abs);

  void RecordEvent(HotReloadEvent ev);
  std::string ToResPath(const std::filesystem::path& abs_path) const;

  MapScene& scene_;
  LivePropertyEditor live_tuning_;
  ScriptHotReloader scripts_;
  std::unique_ptr<FileWatcher> watcher_;
  std::atomic<bool> enabled_{false};

  mutable std::mutex queue_mutex_;
  std::deque<FileChangeEvent> pending_;

  mutable std::mutex events_mutex_;
  std::deque<HotReloadEvent> events_;
  uint64_t next_seq_ = 1;
  uint64_t total_reloads_ = 0;
  uint64_t total_failures_ = 0;

  ShaderReloadFn shader_reload_fn_;
  std::vector<DataAssetReloadFn> data_asset_listeners_;
  std::vector<ReloadListenerFn> reload_listeners_;
};

}  // namespace hot_reload
}  // namespace Mercury

#endif  // MERCURY_HOT_RELOAD_HOT_RELOAD_MANAGER_H
