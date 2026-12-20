// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "host_renderer.h"

#include <bgfx/bgfx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <vector>

#include "application/bgfx_application.h"
#include "components/components.h"
#include "project/asset_database.h"
#include "project/cooked_asset.h"
#include "properties/camera.h"
#include "properties/model.h"
#include "properties/primitives.h"
#include "properties/render_mesh.h"
#include "properties/texture2d.h"
#include "properties/transform.h"
#include "scene/scene.h"

#include "shm_ring.h"

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#endif

namespace Mercury::runtime_host {

class HostBgfxApp final : public BgfxApplication {
 public:
  HostBgfxApp() : BgfxApplication("mercury_runtime_host", 640, 360) {}

  std::unique_ptr<GameScene> TakeGameScene() {
    if (game_scene_) {
      game_scene_->SetRenderHost(nullptr);
    }
    return std::move(game_scene_);
  }
};

namespace {

uint8_t ClampByte(float v) {
  return static_cast<uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

bool ForceSoftwareFallback() {
  const char* sw = std::getenv("MERCURY_RUNTIME_HOST_SOFTWARE");
  if (sw && sw[0] != '\0' && std::strcmp(sw, "0") != 0) return true;
  const char* backend = std::getenv("MERCURY_BGFX_BACKEND");
  if (backend && std::strcmp(backend, "noop") == 0) return true;
  return false;
}

struct SwVertex {
  glm::vec3 clip_ndc{0.0f};
  float inv_w = 1.0f;
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
};

void DrawLine2D(std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, int x0,
                int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b,
                uint8_t a) {
  int dx = std::abs(x1 - x0);
  int sx = x0 < x1 ? 1 : -1;
  int dy = -std::abs(y1 - y0);
  int sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  int steps = 0;
  const int max_steps = static_cast<int>(w + h) * 2 + 4;
  while (steps++ < max_steps) {
    if (x0 >= 0 && y0 >= 0 && x0 < static_cast<int>(w) &&
        y0 < static_cast<int>(h)) {
      uint8_t* p =
          rgba.data() + (static_cast<size_t>(y0) * w + static_cast<size_t>(x0)) * 4u;
      const uint32_t alpha = a;
      const uint32_t inv = 255u - alpha;
      p[0] = static_cast<uint8_t>((r * alpha + p[0] * inv) / 255u);
      p[1] = static_cast<uint8_t>((g * alpha + p[1] * inv) / 255u);
      p[2] = static_cast<uint8_t>((b * alpha + p[2] * inv) / 255u);
      p[3] = 255;
    }
    if (x0 == x1 && y0 == y1) break;
    const int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

void DrawLine3D(std::vector<uint8_t>& rgba, uint32_t w, uint32_t h,
                const glm::mat4& vp, const glm::vec3& a, const glm::vec3& b,
                uint8_t r, uint8_t g, uint8_t bl, uint8_t al) {
  glm::vec4 ca = vp * glm::vec4(a, 1.0f);
  glm::vec4 cb = vp * glm::vec4(b, 1.0f);
  if (ca.w <= 1e-4f && cb.w <= 1e-4f) return;
  if (ca.w <= 1e-4f) {
    const float t = (1e-4f - ca.w) / (cb.w - ca.w);
    ca = glm::mix(ca, cb, t);
  } else if (cb.w <= 1e-4f) {
    const float t = (1e-4f - cb.w) / (ca.w - cb.w);
    cb = glm::mix(cb, ca, t);
  }
  const glm::vec3 na = glm::vec3(ca) / ca.w;
  const glm::vec3 nb = glm::vec3(cb) / cb.w;
  const int x0 = static_cast<int>((na.x * 0.5f + 0.5f) * static_cast<float>(w));
  const int y0 = static_cast<int>((0.5f - na.y * 0.5f) * static_cast<float>(h));
  const int x1 = static_cast<int>((nb.x * 0.5f + 0.5f) * static_cast<float>(w));
  const int y1 = static_cast<int>((0.5f - nb.y * 0.5f) * static_cast<float>(h));
  DrawLine2D(rgba, w, h, x0, y0, x1, y1, r, g, bl, al);
}

void RasterizeTriangle(std::vector<uint8_t>& rgba, std::vector<float>& zbuf,
                       uint32_t w, uint32_t h, const SwVertex& v0,
                       const SwVertex& v1, const SwVertex& v2,
                       const glm::vec3& base_color, const glm::vec3& light_dir,
                       bool lit, bool wireframe) {
  auto to_screen = [&](const SwVertex& v) {
    return glm::vec3((v.clip_ndc.x * 0.5f + 0.5f) * static_cast<float>(w),
                     (0.5f - v.clip_ndc.y * 0.5f) * static_cast<float>(h),
                     v.clip_ndc.z);
  };
  const glm::vec3 p0 = to_screen(v0);
  const glm::vec3 p1 = to_screen(v1);
  const glm::vec3 p2 = to_screen(v2);

  if (wireframe) {
    const uint8_t cr = ClampByte(base_color.r);
    const uint8_t cg = ClampByte(base_color.g);
    const uint8_t cb = ClampByte(base_color.b);
    DrawLine2D(rgba, w, h, static_cast<int>(p0.x), static_cast<int>(p0.y),
               static_cast<int>(p1.x), static_cast<int>(p1.y), cr, cg, cb, 255);
    DrawLine2D(rgba, w, h, static_cast<int>(p1.x), static_cast<int>(p1.y),
               static_cast<int>(p2.x), static_cast<int>(p2.y), cr, cg, cb, 255);
    DrawLine2D(rgba, w, h, static_cast<int>(p2.x), static_cast<int>(p2.y),
               static_cast<int>(p0.x), static_cast<int>(p0.y), cr, cg, cb, 255);
    return;
  }

  auto edge = [](const glm::vec3& a, const glm::vec3& b, float px, float py) {
    return (px - a.x) * (b.y - a.y) - (py - a.y) * (b.x - a.x);
  };
  const float area = edge(p0, p1, p2.x, p2.y);
  if (std::abs(area) < 1e-4f) return;

  const int min_x = std::clamp(
      static_cast<int>(std::floor(std::min({p0.x, p1.x, p2.x}))), 0,
      static_cast<int>(w) - 1);
  const int max_x = std::clamp(
      static_cast<int>(std::ceil(std::max({p0.x, p1.x, p2.x}))), 0,
      static_cast<int>(w) - 1);
  const int min_y = std::clamp(
      static_cast<int>(std::floor(std::min({p0.y, p1.y, p2.y}))), 0,
      static_cast<int>(h) - 1);
  const int max_y = std::clamp(
      static_cast<int>(std::ceil(std::max({p0.y, p1.y, p2.y}))), 0,
      static_cast<int>(h) - 1);

  const float inv_area = 1.0f / area;
  for (int y = min_y; y <= max_y; ++y) {
    const float py = static_cast<float>(y) + 0.5f;
    for (int x = min_x; x <= max_x; ++x) {
      const float px = static_cast<float>(x) + 0.5f;
      const float w0 = edge(p1, p2, px, py) * inv_area;
      const float w1 = edge(p2, p0, px, py) * inv_area;
      const float w2 = edge(p0, p1, px, py) * inv_area;
      if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;

      const float z = w0 * p0.z + w1 * p1.z + w2 * p2.z;
      if (z < 0.0f || z > 1.0f) continue;
      const size_t idx = static_cast<size_t>(y) * w + static_cast<size_t>(x);
      if (z >= zbuf[idx]) continue;
      zbuf[idx] = z;

      glm::vec3 col = base_color;
      if (lit) {
        const glm::vec3 n = glm::normalize(w0 * v0.normal + w1 * v1.normal +
                                           w2 * v2.normal + glm::vec3(1e-6f));
        const float ndl = std::max(glm::dot(n, -light_dir), 0.0f);
        const float hemi = 0.25f + 0.15f * std::max(n.y, -1.0f);
        col = base_color * (hemi + 0.78f * ndl);
      }

      uint8_t* dst = rgba.data() + idx * 4u;
      dst[0] = ClampByte(col.r);
      dst[1] = ClampByte(col.g);
      dst[2] = ClampByte(col.b);
      dst[3] = 255;
    }
  }
}

void RasterizeMeshGeometry(std::vector<uint8_t>& rgba, std::vector<float>& zbuf,
                           uint32_t w, uint32_t h, const glm::mat4& vp,
                           const glm::mat4& world, const MeshGeometry& geom,
                           const glm::vec3& base_color,
                           const glm::vec3& light_dir, bool lit,
                           bool wireframe) {
  const glm::mat4 mvp = vp * world;
  const glm::mat3 norm_mat = glm::transpose(glm::inverse(glm::mat3(world)));
  const auto& verts = geom.vertices;
  const auto& indices = geom.indices;
  const size_t tri_step = indices.size() > 60000u ? (indices.size() / 60000u) * 3u : 3u;

  for (size_t i = 0; i + 2 < indices.size(); i += std::max<size_t>(tri_step, 3u)) {
    const uint32_t i0 = indices[i];
    const uint32_t i1 = indices[i + 1];
    const uint32_t i2 = indices[i + 2];
    if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size()) continue;

    const glm::vec4 c0 = mvp * glm::vec4(verts[i0].position, 1.0f);
    const glm::vec4 c1 = mvp * glm::vec4(verts[i1].position, 1.0f);
    const glm::vec4 c2 = mvp * glm::vec4(verts[i2].position, 1.0f);
    if (c0.w <= 1e-4f || c1.w <= 1e-4f || c2.w <= 1e-4f) continue;

    SwVertex sv0{glm::vec3(c0) / c0.w, 1.0f / c0.w,
                 glm::normalize(norm_mat * verts[i0].normal)};
    SwVertex sv1{glm::vec3(c1) / c1.w, 1.0f / c1.w,
                 glm::normalize(norm_mat * verts[i1].normal)};
    SwVertex sv2{glm::vec3(c2) / c2.w, 1.0f / c2.w,
                 glm::normalize(norm_mat * verts[i2].normal)};
    RasterizeTriangle(rgba, zbuf, w, h, sv0, sv1, sv2, base_color, light_dir,
                      lit, wireframe);
  }
}

class PreviewScene final : public GameScene {
 public:
  void OnStart() override {}
  void OnFrame(double) override {}
  void OnTick(double) override {}
  void OnDestroy() override {}
  RenderSettings GetRenderSettings() const override {
    RenderSettings s;
    s.pipeline = RenderPipelineType::kForwardPlus;
    s.anti_aliasing = RenderSettings::AntiAliasing::kNone;
    s.gi_enabled = false;
    s.ssao_intensity = 0.0f;
    return s;
  }
};

void RenderCheckerboardAndImage(const uint8_t* img_rgba, int img_w, int img_h,
                                uint32_t width, uint32_t height,
                                std::vector<uint8_t>& out_rgba) {
  out_rgba.assign(static_cast<size_t>(width) * height * 4u, 255);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const bool dark = (((x / 16u) + (y / 16u)) & 1u) != 0;
      const uint8_t c = dark ? 34 : 46;
      uint8_t* p =
          out_rgba.data() + (static_cast<size_t>(y) * width + x) * 4u;
      p[0] = c;
      p[1] = c;
      p[2] = c + 4;
      p[3] = 255;
    }
  }
  if (!img_rgba || img_w <= 0 || img_h <= 0) return;

  const float scale =
      std::min(static_cast<float>(width) / static_cast<float>(img_w),
               static_cast<float>(height) / static_cast<float>(img_h));
  const int draw_w = std::max(1, static_cast<int>(std::round(img_w * scale)));
  const int draw_h = std::max(1, static_cast<int>(std::round(img_h * scale)));
  const int off_x = (static_cast<int>(width) - draw_w) / 2;
  const int off_y = (static_cast<int>(height) - draw_h) / 2;

  for (int y = 0; y < draw_h; ++y) {
    const int dst_y = off_y + y;
    if (dst_y < 0 || dst_y >= static_cast<int>(height)) continue;
    const int sy = std::clamp((y * img_h) / draw_h, 0, img_h - 1);
    for (int x = 0; x < draw_w; ++x) {
      const int dst_x = off_x + x;
      if (dst_x < 0 || dst_x >= static_cast<int>(width)) continue;
      const int sx = std::clamp((x * img_w) / draw_w, 0, img_w - 1);
      const uint8_t* s =
          img_rgba + (static_cast<size_t>(sy) * img_w + sx) * 4u;
      uint8_t* d = out_rgba.data() +
                   (static_cast<size_t>(dst_y) * width + dst_x) * 4u;
      const uint32_t a = s[3];
      const uint32_t inv = 255u - a;
      d[0] = static_cast<uint8_t>((s[0] * a + d[0] * inv) / 255u);
      d[1] = static_cast<uint8_t>((s[1] * a + d[1] * inv) / 255u);
      d[2] = static_cast<uint8_t>((s[2] * a + d[2] * inv) / 255u);
      d[3] = 255;
    }
  }
}

}  // namespace

HostRenderer::HostRenderer() {
  owned_scene_ = std::make_unique<HostMapScene>();
  scene_ptr_ = owned_scene_.get();
}

HostRenderer::~HostRenderer() {
  if (bgfx_app_) {
    owned_scene_.reset();
    bgfx_app_.reset();
  }
  owned_scene_.reset();
  scene_ptr_ = nullptr;
}

bool HostRenderer::EnsureBgfxReady() {
  if (bgfx_ready_) return true;
  if (bgfx_attempted_) return false;
  bgfx_attempted_ = true;

  if (ForceSoftwareFallback()) {
    return false;
  }

  auto app = std::make_unique<HostBgfxApp>();
  app->EnableHeadlessMode(true);
  app->SetGameScene(std::move(owned_scene_));

  if (!app->StartHosted() ||
      bgfx::getRendererType() == bgfx::RendererType::Noop) {
    // Reclaim HostMapScene intact before tearing down failed BgfxApplication.
    auto reclaimed = app->TakeGameScene();
    owned_scene_.reset(static_cast<HostMapScene*>(reclaimed.release()));
    scene_ptr_ = owned_scene_.get();
    app.reset();
    bgfx_ready_ = false;
    return false;
  }

  app->EnableSceneTexture(true);
  app->SetEditorFastMode(true);
  bgfx_app_ = std::move(app);
  bgfx_ready_ = true;
  return true;
}

void HostRenderer::RenderSceneSoftware(const RenderCamera& cam,
                                       const ViewportCameraState& style,
                                       uint32_t width, uint32_t height,
                                       std::vector<uint8_t>& out_rgba) const {
  out_rgba.assign(static_cast<size_t>(width) * height * 4u, 255);
  std::vector<float> zbuf(static_cast<size_t>(width) * height, 1.0f);

  const glm::vec4 bg = cam.background;
  for (uint32_t y = 0; y < height; ++y) {
    const float t = static_cast<float>(y) / static_cast<float>(std::max(1u, height));
    const float grad = 0.88f + 0.24f * (1.0f - t);
    const uint8_t br = ClampByte(bg.r * grad);
    const uint8_t bg_c = ClampByte(bg.g * grad);
    const uint8_t bb = ClampByte(bg.b * grad);
    uint8_t* row = out_rgba.data() + static_cast<size_t>(y) * width * 4u;
    for (uint32_t x = 0; x < width; ++x) {
      row[x * 4u + 0u] = br;
      row[x * 4u + 1u] = bg_c;
      row[x * 4u + 2u] = bb;
      row[x * 4u + 3u] = 255;
    }
  }

  const glm::mat4 vp = cam.projection * cam.view;
  if (style.grid_enabled) {
    for (int i = -10; i <= 10; ++i) {
      const float f = static_cast<float>(i);
      const uint8_t a = (i == 0) ? 140 : 48;
      DrawLine3D(out_rgba, width, height, vp, glm::vec3(f, 0.0f, -10.0f),
                 glm::vec3(f, 0.0f, 10.0f), i == 0 ? 100 : 180,
                 i == 0 ? 140 : 185, i == 0 ? 235 : 200, a);
      DrawLine3D(out_rgba, width, height, vp, glm::vec3(-10.0f, 0.0f, f),
                 glm::vec3(10.0f, 0.0f, f), i == 0 ? 235 : 180,
                 i == 0 ? 100 : 185, i == 0 ? 100 : 200, a);
    }
  }

  const glm::vec3 light_dir =
      glm::normalize(scene_ptr_->GetLighting().direction);
  const bool lit = style.lighting_enabled && style.render_mode == "lit";
  const bool wireframe = style.render_mode == "wireframe";
  const uint64_t selected_uid = scene_ptr_->SelectedUid();

  const auto& reg = scene_ptr_->GetRegistry();
  for (auto [entity, rm, tr] : reg.view<RenderMesh, Transform>().each()) {
    if (!rm.visible) continue;
    if (const auto* info = reg.try_get<NodeInfo>(entity)) {
      if (!info->active_in_hierarchy) continue;
    }
    const glm::mat4 entity_world =
        glm::translate(glm::mat4(1.0f), tr.GetPosition()) *
        glm::mat4_cast(tr.GetRotationQuat()) *
        glm::scale(glm::mat4(1.0f), tr.GetScale());
    const auto* pose = rm.pose_entity != entt::null
                           ? reg.try_get<ModelPose>(rm.pose_entity)
                           : nullptr;
    const bool is_selected =
        selected_uid != 0 && scene_ptr_->GetNodeUid(entity) == selected_uid;

    for (const RenderDraw& draw : rm.draws) {
      if (!draw.visible || !draw.geometry) continue;
      glm::vec3 col(0.75f, 0.78f, 0.82f);
      if (draw.material >= 0 &&
          static_cast<size_t>(draw.material) < rm.materials.size()) {
        col = glm::vec3(rm.materials[static_cast<size_t>(draw.material)].color);
      }
      if (is_selected) {
        col = glm::mix(col, glm::vec3(1.0f, 0.62f, 0.16f), 0.35f);
      }
      const glm::mat4 world = entity_world * rm.DrawMatrix(draw, pose);
      RasterizeMeshGeometry(out_rgba, zbuf, width, height, vp, world,
                            *draw.geometry, col, light_dir, lit, wireframe);
    }
  }
}

bool HostRenderer::RenderMainViewport(uint32_t width, uint32_t height,
                                      std::vector<uint8_t>& out_rgba,
                                      std::string& out_backend,
                                      std::string& out_error) {
  if (width == 0 || height == 0) {
    out_error = "invalid viewport dimensions";
    return false;
  }

  scene_ptr_->SyncDefaultCameraEntity();

  if (EnsureBgfxReady()) {
    int w = static_cast<int>(width);
    int h = static_cast<int>(height);
    std::string why;
    if (bgfx_app_->RenderScenePixelsNow(&out_rgba, &w, &h, &why) &&
        out_rgba.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
      ++cpu_readback_frames_;
      out_backend = "bgfx";
      return true;
    }
  }

  const RenderCamera cam = scene_ptr_->BuildRenderCamera(
      scene_ptr_->MainCamera(), static_cast<float>(width),
      static_cast<float>(height));
  RenderSceneSoftware(cam, scene_ptr_->MainCamera(), width, height, out_rgba);
  out_backend = "software";
  return true;
}

bool HostRenderer::RenderCameraPreview(uint32_t width, uint32_t height,
                                       std::vector<uint8_t>& out_rgba,
                                       std::string& out_backend,
                                       std::string& out_error) {
  if (width == 0 || height == 0) {
    out_error = "invalid camera preview dimensions";
    return false;
  }

  const auto& pstate = scene_ptr_->PreviewCameraState();
  auto entity_cam = scene_ptr_->BuildPreviewEntityCamera(
      pstate.camera_entity_uid, static_cast<float>(width),
      static_cast<float>(height));
  const RenderCamera cam =
      entity_cam.has_value()
          ? *entity_cam
          : scene_ptr_->BuildRenderCamera(pstate, static_cast<float>(width),
                                          static_cast<float>(height));

  if (EnsureBgfxReady()) {
    std::string why;
    if (bgfx_app_->RenderPreviewSceneNow(*scene_ptr_, cam,
                                         static_cast<int>(width),
                                         static_cast<int>(height), &out_rgba,
                                         &why) &&
        out_rgba.size() == static_cast<size_t>(width) * height * 4u) {
      out_backend = "bgfx";
      return true;
    }
  }

  RenderSceneSoftware(cam, pstate, width, height, out_rgba);
  out_backend = "software";
  return true;
}

bool HostRenderer::RenderUiBuilder(const HostUi& ui, uint32_t width,
                                   uint32_t height,
                                   std::vector<uint8_t>& out_rgba,
                                   std::string& out_backend,
                                   std::string& out_error) {
  if (width == 0 || height == 0) {
    out_error = "invalid ui_builder dimensions";
    return false;
  }

  if (ui.HasDocument() && ui.DrawData() && EnsureBgfxReady()) {
    std::string why;
    if (bgfx_app_->RenderUIPreviewPixelsNow(
            *ui.DrawData(), static_cast<int>(width), static_cast<int>(height),
            ui.Background(), &out_rgba, &why) &&
        out_rgba.size() == static_cast<size_t>(width) * height * 4u) {
      out_backend = "bgfx";
      return true;
    }
  }

  ui.RenderSoftwareRgba(width, height, out_rgba);
  out_backend = "software";
  return true;
}

bool HostRenderer::RenderAssetPreview(const std::string& res_path,
                                      float yaw_deg, float pitch_deg,
                                      float zoom, uint32_t width,
                                      uint32_t height,
                                      std::vector<uint8_t>& out_rgba,
                                      std::string& out_backend,
                                      std::string& out_error) {
  if (res_path.empty()) {
    out_error = "res_path must not be empty";
    return false;
  }
  if (width == 0 || height == 0 || width > 4096 || height > 4096) {
    out_error = "invalid preview dimensions";
    return false;
  }

  auto project = scene_ptr_->GetProject();
  if (!project) {
    out_error = "no project root configured (call SetProjectRoot first)";
    return false;
  }

  const std::string ext_type = AssetDatabase::TypeFromExtension(res_path);

  // 1. Texture preview (KTX2 or PNG/JPG/TGA/BMP/etc.)
  if (ext_type == "Texture" || res_path.ends_with(".ktx2")) {
    std::shared_ptr<ImageData> img = scene_ptr_->GetImage(res_path, true);
    if (!img) {
      const std::filesystem::path resolved = project->Resolve(res_path);
      if (auto tex = Texture2D::LoadCookedKtx2File(resolved.string(), nullptr,
                                                   project->GetRoot())) {
        const auto mip0 = tex->GetMipData(0);
        if (tex->GetWidth() > 0 && tex->GetHeight() > 0 &&
            mip0.size() >= static_cast<size_t>(tex->GetWidth()) *
                               static_cast<size_t>(tex->GetHeight()) * 4u) {
          std::vector<uint8_t> px(
              mip0.begin(),
              mip0.begin() + static_cast<size_t>(tex->GetWidth()) *
                                 static_cast<size_t>(tex->GetHeight()) * 4u);
          img = ImageData::FromPixels(tex->GetWidth(), tex->GetHeight(),
                                      std::move(px), res_path);
        }
      }
    }
    if (!img || img->pixels.empty()) {
      out_error = "failed to load texture asset: " + res_path;
      return false;
    }
    RenderCheckerboardAndImage(img->pixels.data(), img->width, img->height,
                               width, height, out_rgba);
    out_backend = "software";
    return true;
  }

  // 2. Build an isolated preview scene with either a Material sphere or Model.
  PreviewScene preview;
  preview.SetClearColor(glm::vec4(0.11f, 0.12f, 0.15f, 1.0f));
  preview.GetLighting().direction =
      glm::normalize(glm::vec3(-0.45f, -0.8f, -0.6f));
  preview.GetLighting().color = glm::vec3(1.5f);
  preview.GetLighting().ambient = glm::vec3(0.35f);
  preview.GetLighting().ambient_ground = glm::vec3(0.15f);

  glm::vec3 center(0.0f);
  float radius = 1.0f;

  RenderMesh rm;
  if (res_path.ends_with(".masset")) {
    auto asset = scene_ptr_->Assets().Load(res_path);
    if (!asset) {
      out_error = "failed to load asset: " + res_path;
      return false;
    }
    MaterialAsset mat_asset =
        ReadFields<MaterialAsset>(asset->properties, res_path);
    RenderMaterial rmat =
        scene_ptr_->MakeRenderMaterial(mat_asset, glm::vec4(1.0f));
    auto sphere = scene_ptr_->GetPrimitive(MeshShape::kSphere, glm::vec3(1.0f));
    RenderDraw draw;
    draw.geometry = sphere;
    draw.material = 0;
    rm.draws.push_back(std::move(draw));
    rm.materials.push_back(std::move(rmat));
    rm.ComputeBounds();
    center = (rm.bounds_min + rm.bounds_max) * 0.5f;
    radius = std::max(glm::length(rm.bounds_max - rm.bounds_min) * 0.5f, 0.25f);
  } else if (ext_type == "Model") {
    auto model = scene_ptr_->GetModelAsset(res_path);
    if (!model) {
      out_error = "failed to load model asset: " + res_path;
      return false;
    }
    rm.model = model;
    for (const auto& mat : model->Materials()) {
      RenderMaterial rmat;
      rmat.color = mat.color;
      rmat.texture = mat.texture;
      rmat.metallic = mat.metallic;
      rmat.smoothness = mat.smoothness;
      rmat.emission = mat.emission;
      rmat.double_sided = mat.double_sided;
      rmat.unlit = mat.unlit;
      rm.materials.push_back(std::move(rmat));
    }
    if (rm.materials.empty()) rm.materials.push_back(RenderMaterial{});
    const auto& nodes = model->Nodes();
    for (size_t ni = 0; ni < nodes.size(); ++ni) {
      for (int mi : nodes[ni].meshes) {
        if (mi < 0 || static_cast<size_t>(mi) >= model->Meshes().size()) continue;
        const auto& mm = model->Meshes()[static_cast<size_t>(mi)];
        RenderDraw draw;
        draw.geometry = mm.geometry;
        draw.material = mm.material;
        draw.node = static_cast<int>(ni);
        rm.draws.push_back(std::move(draw));
      }
    }
    rm.ComputeBounds();
    center = (rm.bounds_min + rm.bounds_max) * 0.5f;
    radius = std::max(glm::length(rm.bounds_max - rm.bounds_min) * 0.5f, 0.25f);
  } else {
    // Generic fallback preview orb for other asset types.
    RenderDraw draw;
    draw.geometry = scene_ptr_->GetPrimitive(MeshShape::kCube, glm::vec3(1.0f));
    draw.material = 0;
    RenderMaterial rmat;
    rmat.color = glm::vec4(0.42f, 0.62f, 0.92f, 1.0f);
    rm.draws.push_back(std::move(draw));
    rm.materials.push_back(std::move(rmat));
    rm.ComputeBounds();
    center = glm::vec3(0.0f);
    radius = 0.85f;
  }

  const kEntityId entity = preview.GetRegistry().create();
  Transform tr(-center);
  tr.SnapInterpolation();
  preview.GetRegistry().emplace<Transform>(entity, tr);
  preview.GetRegistry().emplace<RenderMesh>(entity, rm);

  const float clamped_zoom = std::clamp(zoom, 0.25f, 8.0f);
  const float dist = (radius * 2.75f) / clamped_zoom;
  const glm::vec3 fwd =
      Transform::EulerToQuat(glm::vec3(pitch_deg, yaw_deg, 0.0f)) *
      glm::vec3(0.0f, 0.0f, -1.0f);
  const glm::vec3 eye = -fwd * dist;

  Camera cam_obj;
  cam_obj.SetUseObjectRotation(true);
  cam_obj.SetFOV(45.0f);
  cam_obj.SetClipPlanes(std::max(0.01f, dist * 0.01f),
                        std::max(100.0f, dist * 20.0f));
  Transform cam_tr(eye);
  cam_tr.SetRotate(glm::vec3(pitch_deg, yaw_deg, 0.0f));
  cam_tr.SnapInterpolation();

  RenderCamera rc;
  rc.view = cam_obj.GetView(cam_tr);
  rc.projection = cam_obj.GetProjection(static_cast<float>(width),
                                        static_cast<float>(height));
  rc.position = eye;
  rc.near_clip = std::max(0.01f, dist * 0.01f);
  rc.far_clip = std::max(100.0f, dist * 20.0f);
  rc.background = glm::vec4(0.11f, 0.12f, 0.15f, 1.0f);
  rc.clear = static_cast<int>(CameraClear::kColor);
  rc.post_processing = false;

  if (EnsureBgfxReady()) {
    std::string why;
    if (bgfx_app_->RenderPreviewSceneNow(preview, rc, static_cast<int>(width),
                                         static_cast<int>(height), &out_rgba,
                                         &why) &&
        out_rgba.size() == static_cast<size_t>(width) * height * 4u) {
      out_backend = "bgfx";
      return true;
    }
  }

  // Software fallback rasterization of the isolated preview mesh.
  out_rgba.assign(static_cast<size_t>(width) * height * 4u, 255);
  std::vector<float> zbuf(static_cast<size_t>(width) * height, 1.0f);
  for (uint32_t y = 0; y < height; ++y) {
    const float t = static_cast<float>(y) / static_cast<float>(std::max(1u, height));
    const uint8_t bg_r = ClampByte(0.10f + 0.06f * (1.0f - t));
    const uint8_t bg_g = ClampByte(0.11f + 0.06f * (1.0f - t));
    const uint8_t bg_b = ClampByte(0.14f + 0.08f * (1.0f - t));
    uint8_t* row = out_rgba.data() + static_cast<size_t>(y) * width * 4u;
    for (uint32_t x = 0; x < width; ++x) {
      row[x * 4u + 0u] = bg_r;
      row[x * 4u + 1u] = bg_g;
      row[x * 4u + 2u] = bg_b;
      row[x * 4u + 3u] = 255;
    }
  }

  const glm::mat4 vp = rc.projection * rc.view;
  const glm::mat4 entity_world = glm::translate(glm::mat4(1.0f), -center);
  const glm::vec3 ldir = glm::normalize(preview.GetLighting().direction);
  for (const RenderDraw& draw : rm.draws) {
    if (!draw.geometry) continue;
    glm::vec3 col(0.75f, 0.78f, 0.82f);
    if (draw.material >= 0 &&
        static_cast<size_t>(draw.material) < rm.materials.size()) {
      col = glm::vec3(rm.materials[static_cast<size_t>(draw.material)].color);
    }
    const glm::mat4 world = entity_world * rm.DrawMatrix(draw, nullptr);
    RasterizeMeshGeometry(out_rgba, zbuf, width, height, vp, world,
                          *draw.geometry, col, ldir, /*lit=*/true,
                          /*wireframe=*/false);
  }
  out_backend = "software";
  return true;
}

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
bool HostRenderer::ResizeMainViewportMacOS(
    uint32_t width, uint32_t height,
    std::shared_ptr<Mercury::gfx::MetalViewportSurface>& out_surface,
    std::string& out_error) {
  out_surface.reset();
  if (!EnsureBgfxReady() || !bgfx_app_) {
    out_error = "bgfx Metal renderer unavailable";
    return false;
  }
  auto surf = bgfx_app_->SceneSurfaceMacOS();
  if (!surf) {
    out_error = "BgfxApplication has no MetalViewportSurface";
    return false;
  }
  if (!bgfx_app_->ResizeSceneSurfaceMacOS(width, height)) {
    out_error = "BgfxApplication::ResizeSceneSurfaceMacOS failed";
    return false;
  }
  out_surface = std::move(surf);
  return true;
}

bool HostRenderer::RenderMainViewportMacOS(int& out_slot,
                                           uint64_t& out_frame_id,
                                           std::string& out_backend,
                                           std::string& out_error) {
  out_slot = -1;
  out_frame_id = 0;
  if (!bgfx_ready_ || !bgfx_app_) {
    out_error = "bgfx Metal renderer not initialized";
    return false;
  }
  scene_ptr_->SyncDefaultCameraEntity();

  uint64_t gen = 0;
  std::string why;
  if (!bgfx_app_->RenderSceneToMacosSurfaceNow(out_slot, out_frame_id, gen,
                                               &why)) {
    out_error =
        why.empty() ? "RenderSceneToMacosSurfaceNow failed" : std::move(why);
    return false;
  }
  ++zero_copy_macos_frames_;
  out_backend = "bgfx_metal_iosurface";
  return true;
}

bool HostRenderer::ComputeNv12SurfaceChecksum(
    Mercury::gfx::MetalViewportSurface& surface, int slot,
    uint64_t& out_checksum, std::string& out_error) {
  out_checksum = 0;
  void* pb_raw = surface.AcquireSlot(slot);
  if (!pb_raw) {
    out_error = "MetalViewportSurface::AcquireSlot returned nullptr";
    return false;
  }
  CVPixelBufferRef pb = static_cast<CVPixelBufferRef>(pb_raw);
  IOSurfaceRef iosurf = CVPixelBufferGetIOSurface(pb);
  if (!iosurf) {
    CFRelease(pb);
    out_error = "CVPixelBufferGetIOSurface returned nullptr";
    return false;
  }
  if (IOSurfaceLock(iosurf, kIOSurfaceLockReadOnly, nullptr) !=
      kIOReturnSuccess) {
    CFRelease(pb);
    out_error = "IOSurfaceLock(read-only) failed";
    return false;
  }

  uint64_t hash = kFnv1a64OffsetBasis;
  const size_t plane_count = IOSurfaceGetPlaneCount(iosurf);
  if (plane_count >= 2) {
    for (size_t plane = 0; plane < 2; ++plane) {
      const size_t pw = IOSurfaceGetWidthOfPlane(iosurf, plane);
      const size_t ph = IOSurfaceGetHeightOfPlane(iosurf, plane);
      const size_t bpe =
          std::max<size_t>(1u, IOSurfaceGetBytesPerElementOfPlane(iosurf, plane));
      const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(iosurf, plane);
      const uint8_t* base = static_cast<const uint8_t*>(
          IOSurfaceGetBaseAddressOfPlane(iosurf, plane));
      const size_t active_row = pw * bpe;
      if (base && bpr >= active_row && ph > 0 && active_row > 0) {
        for (size_t y = 0; y < ph; ++y) {
          hash = Fnv1a64Update(hash, base + y * bpr, active_row);
        }
      }
    }
  }

  IOSurfaceUnlock(iosurf, kIOSurfaceLockReadOnly, nullptr);
  CFRelease(pb);
  out_checksum = hash;
  return true;
}

bool HostRenderer::WriteRgbaToNv12Surface(
    Mercury::gfx::MetalViewportSurface& surface, int slot, uint64_t frame_id,
    const uint8_t* rgba, uint32_t src_w, uint32_t src_h, uint64_t& out_checksum,
    std::string& out_error, bool compute_checksum) {
  if (!rgba || src_w == 0 || src_h == 0) {
    out_error = "invalid RGBA source buffer";
    return false;
  }
  void* pb_raw = surface.AcquireSlot(slot);
  if (!pb_raw) {
    out_error = "MetalViewportSurface::AcquireSlot returned nullptr";
    return false;
  }
  CVPixelBufferRef pb = static_cast<CVPixelBufferRef>(pb_raw);
  IOSurfaceRef iosurf = CVPixelBufferGetIOSurface(pb);
  if (!iosurf) {
    CFRelease(pb);
    out_error = "CVPixelBufferGetIOSurface returned nullptr";
    return false;
  }

  if (IOSurfaceLock(iosurf, 0, nullptr) != kIOReturnSuccess) {
    CFRelease(pb);
    out_error = "IOSurfaceLock failed";
    return false;
  }

  const uint32_t dst_w = surface.Width();
  const uint32_t dst_h = surface.Height();
  uint8_t* plane0 =
      static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(iosurf, 0));
  const size_t bpr0 = IOSurfaceGetBytesPerRowOfPlane(iosurf, 0);
  uint8_t* plane1 =
      static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(iosurf, 1));
  const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(iosurf, 1);

  if (!plane0 || !plane1) {
    IOSurfaceUnlock(iosurf, 0, nullptr);
    CFRelease(pb);
    out_error = "IOSurface plane base address is null";
    return false;
  }

  uint64_t hash = kFnv1a64OffsetBasis;

  // Plane 0 (Y): BT.601 full-range luma matching metal_surface_darwin.cc and
  // GPUI's surface_fragment shader.
  for (uint32_t y = 0; y < dst_h; ++y) {
    uint8_t* row = plane0 + static_cast<size_t>(y) * bpr0;
    const uint32_t sy = (y * src_h) / dst_h;
    const uint8_t* src_row = rgba + static_cast<size_t>(sy) * src_w * 4u;
    for (uint32_t x = 0; x < dst_w; ++x) {
      const uint32_t sx = (x * src_w) / dst_w;
      const uint8_t r = src_row[sx * 4u + 0u];
      const uint8_t g = src_row[sx * 4u + 1u];
      const uint8_t b = src_row[sx * 4u + 2u];
      const float yf = 0.299000f * r + 0.587000f * g + 0.114000f * b;
      row[x] = static_cast<uint8_t>(std::clamp(yf, 0.0f, 255.0f));
    }
    if (compute_checksum) {
      hash = Fnv1a64Update(hash, row, dst_w);
    }
  }

  // Plane 1 (CbCr interleaved): 2x2 subsampled BT.601 full-range chroma
  const uint32_t uv_h = dst_h / 2u;
  const uint32_t uv_w = dst_w / 2u;
  for (uint32_t y = 0; y < uv_h; ++y) {
    uint8_t* row = plane1 + static_cast<size_t>(y) * bpr1;
    const uint32_t sy = ((y * 2u) * src_h) / dst_h;
    const uint8_t* src_row = rgba + static_cast<size_t>(sy) * src_w * 4u;
    for (uint32_t x = 0; x < uv_w; ++x) {
      const uint32_t sx = ((x * 2u) * src_w) / dst_w;
      const float r = static_cast<float>(src_row[sx * 4u + 0u]);
      const float g = static_cast<float>(src_row[sx * 4u + 1u]);
      const float b = static_cast<float>(src_row[sx * 4u + 2u]);
      const float cb = -0.168736f * r - 0.331264f * g + 0.500000f * b + 128.0f;
      const float cr = 0.500000f * r - 0.418688f * g - 0.081312f * b + 128.0f;
      row[x * 2u + 0u] = static_cast<uint8_t>(std::clamp(cb, 0.0f, 255.0f));
      row[x * 2u + 1u] = static_cast<uint8_t>(std::clamp(cr, 0.0f, 255.0f));
    }
    if (compute_checksum) {
      hash = Fnv1a64Update(hash, row, dst_w);
    }
  }

  std::atomic_thread_fence(std::memory_order_release);
  IOSurfaceUnlock(iosurf, 0, nullptr);
  CFRelease(pb);

  surface.MarkSlotReady(slot, frame_id);
  out_checksum = compute_checksum ? hash : 0u;
  return true;
}
#endif

}  // namespace Mercury::runtime_host
