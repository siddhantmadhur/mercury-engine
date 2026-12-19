// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_EDITOR_ASSET_PREVIEW_RENDERER_H
#define MERCURY_EDITOR_ASSET_PREVIEW_RENDERER_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <glm/glm.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Mercury {

class Project;

struct PreviewProxyVertex {
  glm::vec3 pos{0.0f};
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
  glm::vec2 uv{0.0f};
  uint32_t material_idx = 0;
};

struct PreviewProxyMaterial {
  glm::vec3 base_color{0.76f, 0.78f, 0.82f};  // linear RGB
  glm::vec3 emission{0.0f};                   // linear RGB
  float metallic = 0.0f;
  float smoothness = 0.45f;
  bool double_sided = false;
  // Optional small albedo thumbnail (e.g. <= 128x128 RGBA8) for Material
  // spheres.
  int tex_w = 0;
  int tex_h = 0;
  std::vector<uint8_t> tex_rgba;
};

struct PreviewModelStats {
  int meshes = 0;
  uint64_t vertices = 0;
  uint64_t triangles = 0;
  int materials = 0;
  int nodes = 0;
  int animations = 0;
  bool skinned = false;
  glm::vec3 bounds_min{0.0f};
  glm::vec3 bounds_max{0.0f};
  glm::vec3 dimensions{0.0f};
  std::vector<std::string> material_names;
  std::vector<std::string> animation_names;
  uint64_t preview_triangles = 0;
  bool simplified = false;
};

struct PreviewProxyMesh {
  std::vector<PreviewProxyVertex> vertices;
  std::vector<uint32_t> indices;
  std::vector<PreviewProxyMaterial> materials;
  PreviewModelStats stats;
  std::string error;

  bool HasGeometry() const { return !vertices.empty() && indices.size() >= 3; }
};

// Maximum triangles kept in a 3D preview proxy mesh. Guarantees sub-millisecond
// CPU rasterization even for multi-million-triangle .obj assets.
inline constexpr size_t kMaxPreviewTriangles = 16000;

// Builds a normalized, triangle-capped PreviewProxyMesh from a 3D model file,
// prefab (.mprefab), or Material (.masset). Safe to invoke on a worker thread.
std::shared_ptr<PreviewProxyMesh> BuildAssetPreviewProxy(
    const std::shared_ptr<Project>& project, const std::string& res_path,
    const std::filesystem::path& abs_path, const std::string& ext,
    std::atomic<float>* progress = nullptr,
    std::atomic<bool>* cancel = nullptr);

// Fast basic C++ software rasterizer: zero GPU/BGFX calls, zero physics/scene
// overhead. Renders `proxy` into `out_pixels` (RGBA8, or BGRA8 when `swap_rb`).
bool RasterizePreviewProxy(const PreviewProxyMesh& proxy, int width, int height,
                           float yaw_deg, float pitch_deg, float zoom,
                           bool swap_rb, std::vector<uint8_t>& out_pixels);

// Single-worker cancellable background loader + 8-entry LRU cache for 3D
// Inspector preview proxies.
class AssetPreviewManager {
 public:
  AssetPreviewManager();
  ~AssetPreviewManager();

  AssetPreviewManager(const AssetPreviewManager&) = delete;
  AssetPreviewManager& operator=(const AssetPreviewManager&) = delete;

  // Looks up a ready proxy in the LRU cache. On miss, enqueues an async load on
  // the background worker (canceling any stale in-flight job) and sets
  // `*out_loading = true`.
  std::shared_ptr<const PreviewProxyMesh> RequestOrGet(
      const std::shared_ptr<Project>& project, const std::string& res_path,
      const std::filesystem::path& abs_path, const std::string& ext,
      int64_t mtime_unix, uint64_t rev, bool* out_loading = nullptr,
      float* out_progress = nullptr);

  // Invalidates cached entries (e.g. when a Material .masset is edited or a
  // file is deleted) and bumps `ReadyRevision()`.
  void Invalidate(const std::string& res_path = {});

  uint64_t ReadyRevision() const {
    return ready_rev_.load(std::memory_order_acquire);
  }

  float ActiveProgress() const {
    return progress_.load(std::memory_order_relaxed);
  }

  bool IsLoading() const { return loading_.load(std::memory_order_acquire); }

 private:
  struct CacheEntry {
    std::string res_path;
    int64_t mtime_unix = 0;
    uint64_t rev = 0;
    std::shared_ptr<const PreviewProxyMesh> proxy;
  };

  struct Job {
    std::shared_ptr<Project> project;
    std::string res_path;
    std::filesystem::path abs_path;
    std::string ext;
    int64_t mtime_unix = 0;
    uint64_t rev = 0;
    uint64_t token = 0;
  };

  void WorkerLoop();

  static constexpr size_t kMaxCacheEntries = 8;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<CacheEntry> lru_;
  Job pending_job_;
  bool has_pending_ = false;
  uint64_t active_token_ = 0;
  std::string in_flight_path_;
  int64_t in_flight_mtime_ = 0;
  uint64_t in_flight_rev_ = 0;
  bool stop_ = false;

  std::atomic<bool> cancel_{false};
  std::atomic<float> progress_{0.0f};
  std::atomic<bool> loading_{false};
  std::atomic<uint64_t> ready_rev_{1};
  std::thread worker_;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_ASSET_PREVIEW_RENDERER_H
