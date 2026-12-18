// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Repeatable headless Metal/bgfx deferred renderer benchmark.
// Measures wall frame latency (avg/p50/p95/p99), FPS, draw calls, culled
// draws, instanced batches, per-frame C++ heap allocations, and captures a
// deterministic pixel checksum + optional PPM dump to verify visual parity.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#include "application/bgfx_application.h"
#include "application/default_application.h"
#include "components/components.h"
#include "debugger/profiler.h"
#include "properties/camera.h"
#include "properties/model.h"
#include "properties/render_mesh.h"
#include "properties/transform.h"
#include "scene/scene.h"

using namespace Mercury;

namespace {

// Lightweight global allocation counter (enabled only during measured frames).
std::atomic<bool> g_count_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};
std::atomic<uint64_t> g_alloc_bytes{0};

}  // namespace

void* operator new(std::size_t size) {
  if (g_count_allocs.load(std::memory_order_relaxed)) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
  }
  if (size == 0) size = 1;
  void* p = std::malloc(size);
  if (!p) throw std::bad_alloc();
  return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void* operator new[](std::size_t size) {
  if (g_count_allocs.load(std::memory_order_relaxed)) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
  }
  if (size == 0) size = 1;
  void* p = std::malloc(size);
  if (!p) throw std::bad_alloc();
  return p;
}
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

struct BenchConfig {
  std::string scenario = "dense";
  int width = 1280;
  int height = 720;
  int warmup = 20;
  int frames = 120;
  bool gpu_sync = false;
  bool orbit = true;
  bool moving = true;
  std::string dump_ppm;
};

std::shared_ptr<MeshGeometry> MakeBoxGeometry(float half = 0.5f) {
  struct Face {
    glm::vec3 n;
    glm::vec3 u;
    glm::vec3 v;
  };
  const Face faces[6] = {
      {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},   {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}},
      {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}},  {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
      {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}},  {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
  };
  std::vector<ModelVertex> verts;
  std::vector<uint32_t> indices;
  verts.reserve(24);
  indices.reserve(36);
  for (int f = 0; f < 6; ++f) {
    const uint32_t base = static_cast<uint32_t>(verts.size());
    const Face& fc = faces[f];
    const glm::vec2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const glm::vec2 offs[4] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    for (int i = 0; i < 4; ++i) {
      ModelVertex v;
      v.position = (fc.n + fc.u * offs[i].x + fc.v * offs[i].y) * half;
      v.normal = fc.n;
      v.tangent = glm::vec4(fc.u, 1.0f);
      v.uv = uvs[i];
      v.color = glm::vec4(1.0f);
      verts.push_back(v);
    }
    indices.insert(indices.end(),
                   {base + 0, base + 1, base + 2, base + 0, base + 2, base + 3});
  }
  return MeshGeometry::Create(std::move(verts), std::move(indices));
}

std::shared_ptr<MeshGeometry> MakeSphereGeometry(int rings = 12,
                                                 int sectors = 20,
                                                 float radius = 0.55f) {
  std::vector<ModelVertex> verts;
  std::vector<uint32_t> indices;
  for (int r = 0; r <= rings; ++r) {
    const float v = static_cast<float>(r) / rings;
    const float phi = v * glm::pi<float>();
    for (int s = 0; s <= sectors; ++s) {
      const float u = static_cast<float>(s) / sectors;
      const float theta = u * glm::two_pi<float>();
      glm::vec3 n(std::sin(phi) * std::cos(theta), std::cos(phi),
                  std::sin(phi) * std::sin(theta));
      ModelVertex mv;
      mv.position = n * radius;
      mv.normal = n;
      mv.tangent = glm::vec4(-std::sin(theta), 0.0f, std::cos(theta), 1.0f);
      mv.uv = glm::vec2(u, v);
      mv.color = glm::vec4(1.0f);
      verts.push_back(mv);
    }
  }
  const int stride = sectors + 1;
  for (int r = 0; r < rings; ++r) {
    for (int s = 0; s < sectors; ++s) {
      const uint32_t a = r * stride + s;
      const uint32_t b = a + 1;
      const uint32_t c = (r + 1) * stride + s;
      const uint32_t d = c + 1;
      indices.insert(indices.end(), {a, b, c, b, d, c});
    }
  }
  return MeshGeometry::Create(std::move(verts), std::move(indices));
}

std::shared_ptr<ImageData> MakeCheckerTexture(int size, uint8_t r0, uint8_t g0,
                                              uint8_t b0, uint8_t r1,
                                              uint8_t g1, uint8_t b1) {
  static uint64_t next_id = 1000;
  auto img = std::make_shared<ImageData>();
  img->id = next_id++;
  img->width = size;
  img->height = size;
  img->srgb = true;
  img->pixels.resize(static_cast<size_t>(size) * size * 4);
  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      const bool hi = (((x / 16) + (y / 16)) & 1) != 0;
      const size_t i = (static_cast<size_t>(y) * size + x) * 4;
      img->pixels[i + 0] = hi ? r0 : r1;
      img->pixels[i + 1] = hi ? g0 : g1;
      img->pixels[i + 2] = hi ? b0 : b1;
      img->pixels[i + 3] = 255;
    }
  }
  return img;
}

class DeferredBenchScene : public GameScene {
 public:
  explicit DeferredBenchScene(const BenchConfig& cfg) : cfg_(cfg) {}

  RenderSettings GetRenderSettings() const override { return settings_; }

  void OnStart() override {
    SetClearColor(glm::vec4(0.08f, 0.10f, 0.14f, 1.0f));
    settings_.pipeline = RenderPipelineType::kDeferred;
    settings_.post_processing = true;
    settings_.anti_aliasing = RenderSettings::AntiAliasing::kTaa;
    settings_.bloom_intensity = 0.25f;
    settings_.soft_shadows = true;
    settings_.ssao_intensity = 0.8f;
    settings_.contact_shadows = true;
    settings_.screen_space_reflections = (cfg_.scenario == "lighting");
    settings_.screen_space_gi = (cfg_.scenario == "lighting");
    settings_.fog_enabled = true;
    settings_.volumetric_fog = true;
    settings_.gpu_occlusion_culling = true;
    settings_.gi_enabled = false;
    settings_.gi_auto_bake = false;

    auto& lighting = GetLighting();
    lighting.direction = glm::normalize(glm::vec3(-0.35f, -0.85f, -0.45f));
    lighting.color = glm::vec3(2.2f, 2.0f, 1.8f);
    lighting.ambient = glm::vec3(0.25f, 0.30f, 0.42f);
    lighting.ambient_ground = glm::vec3(0.08f, 0.07f, 0.06f);
    lighting.cast_shadows = true;
    lighting.shadow_distance = 80.0f;

    auto box = MakeBoxGeometry(0.5f);
    auto sphere = MakeSphereGeometry(12, 20, 0.55f);
    auto tex_a = MakeCheckerTexture(128, 220, 180, 140, 110, 90, 75);
    auto tex_b = MakeCheckerTexture(128, 120, 175, 225, 65, 95, 130);
    auto tex_n = MakeCheckerTexture(64, 128, 128, 255, 118, 138, 255);
    tex_n->srgb = false;
    auto tex_orm = MakeCheckerTexture(64, 240, 140, 40, 180, 80, 210);
    tex_orm->srgb = false;

    // Base palette of materials
    std::vector<RenderMaterial> palette(8);
    for (int i = 0; i < 8; ++i) {
      RenderMaterial& m = palette[i];
      const float t = static_cast<float>(i) / 7.0f;
      m.color = glm::vec4(0.2f + 0.7f * t, 0.25f + 0.55f * (1.0f - t),
                          0.3f + 0.5f * std::sin(t * 3.14159f), 1.0f);
      m.metallic = (i % 3 == 0) ? 0.85f : 0.1f;
      m.smoothness = 0.25f + 0.65f * ((i * 3) % 8) / 7.0f;
      if (i % 2 == 0) {
        m.texture = (i % 4 == 0) ? tex_a : tex_b;
        m.normal_texture = tex_n;
        m.orm_texture = tex_orm;
      }
      if (i == 5) {
        m.layers.clear_coat = 0.8f;
        m.layers.clear_coat_roughness = 0.1f;
      }
      if (i == 6) {
        m.emission = glm::vec3(1.8f, 0.9f, 0.25f);
      }
    }

    auto spawn = [&](std::shared_ptr<MeshGeometry> geom,
                     const RenderMaterial& mat, glm::vec3 pos, glm::vec3 scale,
                     bool move = false, bool transparent = false) {
      RenderMesh rm;
      RenderDraw d;
      d.geometry = std::move(geom);
      rm.draws.push_back(std::move(d));
      rm.materials.push_back(mat);
      rm.materials[0].transparent = transparent;
      rm.ComputeBounds();
      rm.cast_shadows = !transparent;
      const kEntityId e = object_manager_->NewObject();
      Transform tr(pos);
      tr.SetScale(scale);
      tr.SnapInterpolation();
      object_manager_->AddProperty(e, std::move(tr));
      object_manager_->AddProperty(e, std::move(rm));
      if (move) {
        movers_.push_back({e, pos});
      }
    };

    // Ground plane
    spawn(box, palette[1], glm::vec3(0.0f, -0.6f, 0.0f),
          glm::vec3(100.0f, 0.2f, 100.0f));

    // Large occluder walls to exercise Hi-Z occlusion culling
    spawn(box, palette[2], glm::vec3(-8.0f, 2.5f, -4.0f),
          glm::vec3(10.0f, 6.0f, 1.0f));
    spawn(box, palette[2], glm::vec3(8.0f, 2.5f, -6.0f),
          glm::vec3(10.0f, 6.0f, 1.0f));

    if (cfg_.scenario == "dense") {
      // 1,600 meshes across 8 materials (heavy instancing + culling + movers)
      int idx = 0;
      for (int y = 0; y < 8; ++y) {
        for (int z = 0; z < 20; ++z) {
          for (int x = 0; x < 10; ++x) {
            const float px = (x - 4.5f) * 3.0f;
            const float py = 0.6f + y * 1.4f;
            const float pz = (z - 10.0f) * 3.0f;
            const bool is_sphere = ((idx & 3) == 0);
            const bool is_mover = cfg_.moving && ((idx % 16) == 0);
            const bool is_trans = (idx % 64 == 63);
            spawn(is_sphere ? sphere : box, palette[idx & 7], {px, py, pz},
                  {1.0f, 1.0f, 1.0f}, is_mover, is_trans);
            ++idx;
          }
        }
      }
      AddPointLights(lighting, 64, 4);
      AddAreaLights(lighting, 4);
    } else if (cfg_.scenario == "unique") {
      // 720 unique-material meshes (worst case for CPU state/uniform/draw
      // submission & BuildRenderLists sorting)
      for (int i = 0; i < 720; ++i) {
        const int x = i % 24;
        const int z = i / 24;
        RenderMaterial m = palette[i & 7];
        const float f = static_cast<float>(i) / 720.0f;
        m.color = glm::vec4(std::fmod(f * 3.7f, 1.0f),
                            std::fmod(f * 5.3f, 1.0f),
                            std::fmod(f * 7.1f, 1.0f), 1.0f);
        m.smoothness = 0.1f + 0.85f * f;
        m.metallic = std::fmod(f * 11.0f, 1.0f);
        const bool is_mover = cfg_.moving && ((i % 12) == 0);
        spawn((i & 1) ? sphere : box, m,
              {(x - 11.5f) * 2.1f, 0.7f + (i % 5) * 1.1f, (z - 15.0f) * 2.1f},
              {0.9f, 0.9f, 0.9f}, is_mover);
      }
      AddPointLights(lighting, 128, 6);
      AddAreaLights(lighting, 6);
    } else {
      // "lighting": 240 meshes + 200 dynamic point lights + 8 area lights +
      // volumetric fog + SSR + SSGI
      for (int i = 0; i < 240; ++i) {
        const int x = i % 16;
        const int z = i / 16;
        spawn((i & 1) ? sphere : box, palette[i & 7],
              {(x - 7.5f) * 2.4f, 0.6f + (i % 4) * 1.2f, (z - 7.5f) * 2.4f},
              {1.1f, 1.1f, 1.1f}, cfg_.moving && (i % 10 == 0));
      }
      AddPointLights(lighting, 200, 6);
      AddAreaLights(lighting, 8);
    }

    // Place camera
    if (auto* cam = object_manager_->GetProperty<Camera>(GetPlayerCamera())) {
      cam->SetUseObjectRotation(true);
      cam->SetClipPlanes(0.1f, 250.0f);
    }
    UpdateCamera(0.0f);
  }

  void AdvanceFrame(int frame_idx) {
    const float t = static_cast<float>(frame_idx) * (1.0f / 60.0f);
    if (cfg_.orbit) UpdateCamera(t);
    if (cfg_.moving) {
      auto& reg = GetRegistry();
      for (size_t i = 0; i < movers_.size(); ++i) {
        if (auto* tr = reg.try_get<Transform>(movers_[i].entity)) {
          glm::vec3 p = movers_[i].base_pos;
          p.y += 0.45f * std::sin(t * 2.0f + static_cast<float>(i) * 0.37f);
          tr->SetPosition(p);
          tr->SnapInterpolation();
        }
      }
    }
  }

  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}

 private:
  void AddPointLights(SceneLighting& lighting, int count, int shadow_count) {
    lighting.point_lights.reserve(count);
    for (int i = 0; i < count; ++i) {
      const float a = static_cast<float>(i) * 2.399963f;
      const float r = 4.0f + std::sqrt(static_cast<float>(i) / count) * 22.0f;
      PointLightData pl;
      pl.position = glm::vec3(std::cos(a) * r, 2.2f + (i % 4) * 1.4f,
                              std::sin(a) * r);
      pl.color = glm::vec3(0.4f + 0.6f * std::abs(std::sin(a)),
                           0.4f + 0.6f * std::abs(std::cos(a * 1.3f)),
                           0.4f + 0.6f * std::abs(std::sin(a * 0.7f))) *
                 1.6f;
      pl.range = 9.0f + (i % 5) * 1.8f;
      pl.shadows = (i < shadow_count) ? 1 : 0;
      lighting.point_lights.push_back(pl);
    }
  }

  void AddAreaLights(SceneLighting& lighting, int count) {
    lighting.area_lights.reserve(count);
    for (int i = 0; i < count; ++i) {
      const float a = static_cast<float>(i) * glm::two_pi<float>() / count;
      AreaLightData al;
      al.position = glm::vec3(std::cos(a) * 12.0f, 5.5f, std::sin(a) * 12.0f);
      al.right = glm::vec3(-std::sin(a), 0.0f, std::cos(a)) * 1.5f;
      al.up = glm::vec3(0.0f, 1.0f, 0.0f) * 1.0f;
      al.color = glm::vec3(1.5f, 1.2f, 0.9f);
      al.range = 18.0f;
      al.two_sided = true;
      al.shadows = (i < 2) ? 1 : 0;
      lighting.area_lights.push_back(al);
    }
  }

  void UpdateCamera(float t) {
    auto* tr = object_manager_->GetProperty<Transform>(GetPlayerCamera());
    if (!tr) return;
    const float angle = 0.45f + t * 0.35f;
    const glm::vec3 eye(std::cos(angle) * 28.0f, 12.5f, std::sin(angle) * 28.0f);
    const glm::vec3 target(0.0f, 2.5f, 0.0f);
    const glm::mat4 look = glm::lookAtRH(eye, target, glm::vec3(0, 1, 0));
    tr->SetPosition(eye);
    tr->SetRotate(Transform::QuatToEuler(glm::conjugate(glm::quat_cast(look))));
    tr->SnapInterpolation();
  }

  struct Mover {
    kEntityId entity = entt::null;
    glm::vec3 base_pos{0.0f};
  };

  BenchConfig cfg_;
  RenderSettings settings_;
  std::vector<Mover> movers_;
};

uint64_t Fnv1aPixels(const std::vector<uint8_t>& rgba) {
  uint64_t h = 14695981039346656037ull;
  for (uint8_t b : rgba) {
    h ^= b;
    h *= 1099511628211ull;
  }
  return h;
}

void WritePpm(const std::string& path, int w, int h,
              const std::vector<uint8_t>& rgba) {
  std::ofstream out(path, std::ios::binary);
  out << "P6\n" << w << " " << h << "\n255\n";
  for (int i = 0; i < w * h; ++i) {
    out.write(reinterpret_cast<const char*>(&rgba[i * 4]), 3);
  }
}

BenchConfig ParseArgs(int argc, char** argv) {
  BenchConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      return (i + 1 < argc) ? std::string(argv[++i]) : std::string();
    };
    if (a == "--scenario") {
      cfg.scenario = next();
    } else if (a == "--width") {
      cfg.width = std::atoi(next().c_str());
    } else if (a == "--height") {
      cfg.height = std::atoi(next().c_str());
    } else if (a == "--warmup") {
      cfg.warmup = std::atoi(next().c_str());
    } else if (a == "--frames") {
      cfg.frames = std::atoi(next().c_str());
    } else if (a == "--gpu-sync") {
      cfg.gpu_sync = true;
    } else if (a == "--static-camera") {
      cfg.orbit = false;
    } else if (a == "--no-movers") {
      cfg.moving = false;
    } else if (a == "--dump-ppm") {
      cfg.dump_ppm = next();
    }
  }
  return cfg;
}

}  // namespace

int main(int argc, char** argv) {
  const BenchConfig cfg = ParseArgs(argc, argv);

  DefaultApplication app("Deferred Benchmark", cfg.width, cfg.height);
  app.EnableHeadlessMode(true);
  auto scene_owned = std::make_unique<DeferredBenchScene>(cfg);
  DeferredBenchScene* scene = scene_owned.get();
  app.SetGameScene(std::move(scene_owned));
  if (!app.StartHosted()) {
    std::cerr << "Failed to start hosted headless app\n";
    return 1;
  }
  app.EnableSceneTexture(true);
  app.SetSceneViewportSize(cfg.width, cfg.height);

  Profiler::SetRecording(true);

  // Warmup
  for (int i = 0; i < cfg.warmup; ++i) {
    scene->AdvanceFrame(i);
    app.StepFrame();
    if (cfg.gpu_sync) app.FlushAndWait();
  }
  app.FlushAndWait();
  Profiler::ClearHistory();

  // Measured run
  std::vector<double> frame_ms;
  frame_ms.reserve(cfg.frames);

  struct ViewAgg {
    double gpu_us = 0.0;
    double cpu_us = 0.0;
    uint64_t calls = 0;
    uint64_t views = 0;
  };
  std::map<std::string, ViewAgg> view_agg;
  uint64_t view_samples = 0;
  uint64_t sum_bgfx_draw = 0, sum_bgfx_compute = 0, sum_bgfx_blit = 0;
  uint64_t bgfx_stat_samples = 0;
  double sum_bgfx_gpu_ms = 0.0;

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  const auto t_start = std::chrono::steady_clock::now();
  for (int i = 0; i < cfg.frames; ++i) {
    scene->AdvanceFrame(cfg.warmup + i);
    const auto f0 = std::chrono::steady_clock::now();
    g_count_allocs.store(true, std::memory_order_relaxed);
    app.StepFrame();
    g_count_allocs.store(false, std::memory_order_relaxed);
    if (cfg.gpu_sync) app.FlushAndWait();
    const auto f1 = std::chrono::steady_clock::now();
    frame_ms.push_back(
        std::chrono::duration<double, std::milli>(f1 - f0).count());
    if (const bgfx::Stats* st = bgfx::getStats()) {
      sum_bgfx_draw += st->numDraw;
      sum_bgfx_compute += st->numCompute;
      sum_bgfx_blit += st->numBlit;
      if (st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {
        sum_bgfx_gpu_ms +=
            double(st->gpuTimeEnd - st->gpuTimeBegin) * 1e3 / st->gpuTimerFreq;
      }
      bgfx_stat_samples++;
      if (st->numViewStats > 0 && st->gpuTimerFreq > 0) {
        bool any = false;
        for (uint16_t vi = 0; vi < st->numViewStats; ++vi) {
          const bgfx::ViewStats& vs = st->viewStats[vi];
          if (vs.name[0] == '\0') continue;
          any = true;
          ViewAgg& a = view_agg[vs.name];
          if (vs.gpuTimeEnd > vs.gpuTimeBegin) {
            a.gpu_us +=
                double(vs.gpuTimeEnd - vs.gpuTimeBegin) * 1e6 / st->gpuTimerFreq;
          }
          if (vs.cpuTimeEnd > vs.cpuTimeBegin) {
            a.cpu_us +=
                double(vs.cpuTimeEnd - vs.cpuTimeBegin) * 1e6 / st->cpuTimerFreq;
          }
          a.calls += vs.numCalls;
          a.views++;
        }
        if (any) view_samples++;
      }
    }
  }
  const auto t_end = std::chrono::steady_clock::now();
  app.FlushAndWait();

  const uint64_t total_allocs = g_alloc_count.load(std::memory_order_relaxed);
  const uint64_t total_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  const double wall_ms =
      std::chrono::duration<double, std::milli>(t_end - t_start).count();

  std::vector<double> sorted = frame_ms;
  std::sort(sorted.begin(), sorted.end());
  const double avg =
      std::accumulate(frame_ms.begin(), frame_ms.end(), 0.0) / frame_ms.size();
  const auto pct = [&](double p) {
    const size_t idx =
        std::min(sorted.size() - 1,
                 static_cast<size_t>(std::floor(p * sorted.size())));
    return sorted[idx];
  };

  const auto ext = app.GetExtendedRenderStats();
  const auto stats = app.GetRenderStats();

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "=== deferred_bench ===\n";
  std::cout << "scenario:          " << cfg.scenario << "\n";
  std::cout << "resolution:        " << cfg.width << "x" << cfg.height << "\n";
  std::cout << "gpu_sync:          " << (cfg.gpu_sync ? "yes" : "no") << "\n";
  std::cout << "frames:            " << cfg.frames << " (warmup " << cfg.warmup
            << ")\n";
  std::cout << "wall_ms:           " << wall_ms << "\n";
  std::cout << "avg_frame_ms:      " << avg << " (" << (1000.0 / avg)
            << " FPS)\n";
  std::cout << "p50_frame_ms:      " << pct(0.50) << "\n";
  std::cout << "p95_frame_ms:      " << pct(0.95) << "\n";
  std::cout << "p99_frame_ms:      " << pct(0.99) << "\n";
  std::cout << "min_frame_ms:      " << sorted.front() << "\n";
  std::cout << "max_frame_ms:      " << sorted.back() << "\n";
  std::cout << "draw_calls:        " << ext.draw_calls << "\n";
  std::cout << "culled_draws:      " << ext.culled_draws << "\n";
  std::cout << "instanced_batches: " << ext.instanced_batches << "\n";
  std::cout << "proxies:           " << stats.proxies << "\n";
  std::cout << "allocs_per_frame:  "
            << (static_cast<double>(total_allocs) / cfg.frames) << "\n";
  std::cout << "bytes_per_frame:   "
            << (static_cast<double>(total_bytes) / cfg.frames) << "\n";

  // Dump deterministic final frame capture for visual parity checks
  if (!cfg.dump_ppm.empty()) {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    std::string why;
    if (app.RenderScenePixelsNow(&rgba, &w, &h, &why)) {
      WritePpm(cfg.dump_ppm, w, h, rgba);
      std::cout << "pixel_hash:        0x" << std::hex << Fnv1aPixels(rgba)
                << std::dec << " (" << cfg.dump_ppm << ")\n";
    } else {
      std::cerr << "capture failed: " << why << "\n";
    }
  }

  // Summarize recorded profiler spans across frames
  const auto hist = Profiler::GetHistory();
  if (!hist.empty()) {
    std::map<std::string, double> sum_us;
    std::map<std::string, uint64_t> cnt;
    for (const auto& fr : hist) {
      for (const auto& sp : fr.spans) {
        sum_us[sp.name] += sp.duration_us;
        cnt[sp.name]++;
      }
    }
    std::vector<std::pair<double, std::string>> rows;
    for (const auto& [k, v] : sum_us) {
      rows.push_back({v / static_cast<double>(hist.size()), k});
    }
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::cout << "--- profiler spans (avg us/frame over " << hist.size()
              << " frames) ---\n";
    for (size_t i = 0; i < std::min<size_t>(rows.size(), 15); ++i) {
      std::cout << "  " << std::setw(28) << std::left << rows[i].second
                << std::right << std::setw(10) << rows[i].first << " us\n";
    }
  }
  if (bgfx_stat_samples > 0) {
    std::cout << "bgfx_numDraw_avg:  "
              << (double(sum_bgfx_draw) / bgfx_stat_samples) << "\n";
    std::cout << "bgfx_numCompute:   "
              << (double(sum_bgfx_compute) / bgfx_stat_samples) << "\n";
    std::cout << "bgfx_numBlit:      "
              << (double(sum_bgfx_blit) / bgfx_stat_samples) << "\n";
    std::cout << "bgfx_gpu_ms_avg:   "
              << (sum_bgfx_gpu_ms / bgfx_stat_samples) << "\n";
  }
  if (view_samples > 0) {
    std::vector<std::pair<double, std::string>> rows;
    for (const auto& [k, v] : view_agg) {
      rows.push_back({v.gpu_us / view_samples, k});
    }
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::cout << "--- bgfx per-pass timings (avg over " << view_samples
              << " frames) ---\n";
    for (const auto& [_, name] : rows) {
      const ViewAgg& a = view_agg[name];
      std::cout << "  " << std::setw(28) << std::left << name << std::right
                << std::setw(9) << (a.gpu_us / view_samples) << " us gpu | "
                << std::setw(8) << (a.cpu_us / view_samples) << " us cpu | "
                << std::setw(5) << (double(a.calls) / view_samples)
                << " calls\n";
    }
  }
  return 0;
}
