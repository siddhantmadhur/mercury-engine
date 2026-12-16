// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "lighting/gi_baker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <memory>

#if defined(MERCURY_HAS_EMBREE) && MERCURY_HAS_EMBREE
#include <embree4/rtcore.h>
#else
#include <Jolt/Jolt.h>
#include <Jolt/Geometry/Triangle.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#endif

#include "algorithms/parallel_for.h"
#include "components/components.h"
#include "debugger/debugger.h"
#include "os/filesystem.h"
#include "properties/render_mesh.h"
#include "properties/transform.h"
#include "scene/scene.h"

namespace Mercury {

namespace {

// Must match FilamentRenderer's photometric anchors so baked GI blends
// seamlessly with Filament's direct sun, punctual lights, and IBL.
constexpr float kSunLuxPerIntensity = 100000.0f;
constexpr float kPointLumensPerIntensity =
    4.0f * glm::pi<float>() * kSunLuxPerIntensity;
constexpr float kLuminancePerIntensity = kSunLuxPerIntensity / glm::pi<float>();
constexpr float kPi = 3.14159265358979323846f;

constexpr char kGIMagic[4] = {'M', 'G', 'I', '1'};
constexpr uint32_t kGIVersion = 4;

uint64_t MixHash(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

uint64_t HashFloat(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, sizeof(u));
  return u;
}

uint64_t HashVec3(uint64_t h, const glm::vec3& v) {
  h = MixHash(h, HashFloat(v.x));
  h = MixHash(h, HashFloat(v.y));
  h = MixHash(h, HashFloat(v.z));
  return h;
}

glm::vec3 SrgbToLinear(const glm::vec3& c) {
  auto ch = [](float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
  };
  return glm::vec3(ch(c.r), ch(c.g), ch(c.b));
}

glm::vec3 SampleImageLinear(const ImageData* img, const glm::vec2& uv) {
  if (!img || img->pixels.empty() || img->width <= 0 || img->height <= 0) {
    return glm::vec3(1.0f);
  }
  float u = uv.x - std::floor(uv.x);
  float v = uv.y - std::floor(uv.y);
  int x = std::clamp(static_cast<int>(u * img->width), 0, img->width - 1);
  int y = std::clamp(static_cast<int>(v * img->height), 0, img->height - 1);
  const size_t idx = (size_t(y) * img->width + x) * 4;
  if (idx + 2 >= img->pixels.size()) return glm::vec3(1.0f);
  glm::vec3 c(img->pixels[idx + 0] / 255.0f, img->pixels[idx + 1] / 255.0f,
              img->pixels[idx + 2] / 255.0f);
  return img->srgb ? SrgbToLinear(c) : c;
}

struct BakeMaterial {
  glm::vec3 albedo_linear = glm::vec3(0.5f);
  glm::vec3 emission_nits = glm::vec3(0.0f);
  glm::vec2 tiling = glm::vec2(1.0f);
  glm::vec2 offset = glm::vec2(0.0f);
  const ImageData* albedo_tex = nullptr;
  const ImageData* emission_tex = nullptr;
  bool double_sided = false;
};

struct BakeTriangle {
  glm::vec3 v0, v1, v2;
  glm::vec3 n;  // geometric face normal
  glm::vec2 uv0, uv1, uv2;
  uint32_t material = 0;
};

struct BakeScene {
  std::vector<BakeMaterial> materials;
  std::vector<BakeTriangle> triangles;
  glm::vec3 bounds_min = glm::vec3(std::numeric_limits<float>::max());
  glm::vec3 bounds_max = glm::vec3(std::numeric_limits<float>::lowest());
};

bool IsStaticForGI(const entt::registry& registry, entt::entity entity,
                   const RenderMesh& mesh) {
  if (!mesh.visible || mesh.draws.empty() ||
      registry.all_of<InactiveTag>(entity)) {
    return false;
  }
  if (mesh.pose_entity != entt::null) return false;
  if (const Rigidbody* body = registry.try_get<Rigidbody>(entity)) {
    if (body->motion_type != MotionType::kStatic) return false;
  }
  for (const RenderDraw& d : mesh.draws) {
    if (d.skin >= 0) return false;
  }
  return true;
}

void CollectBakeScene(GameScene& game, BakeScene& out) {
  auto& registry = game.GetRegistry();
  for (auto [entity, mesh, transform] :
       registry.view<RenderMesh, Transform>().each()) {
    if (!IsStaticForGI(registry, entity, mesh)) continue;
    const glm::mat4 world =
        glm::translate(glm::mat4(1.0f), transform.GetPosition()) *
        transform.GetRotationMatrix() *
        glm::scale(glm::mat4(1.0f), transform.GetScale());
    const uint32_t base_mat = static_cast<uint32_t>(out.materials.size());
    out.materials.reserve(out.materials.size() + mesh.materials.size());
    for (const RenderMaterial& m : mesh.materials) {
      BakeMaterial bm;
      bm.albedo_linear = SrgbToLinear(glm::vec3(m.color));
      bm.emission_nits =
          glm::max(m.emission, glm::vec3(0.0f)) * kLuminancePerIntensity;
      bm.tiling = m.tiling;
      bm.offset = m.offset;
      bm.albedo_tex = m.texture.get();
      bm.emission_tex = m.emission_texture.get();
      bm.double_sided = m.double_sided;
      out.materials.push_back(bm);
    }

    for (const RenderDraw& draw : mesh.draws) {
      if (!draw.geometry || draw.geometry->vertices.empty() ||
          draw.geometry->indices.size() < 3) {
        continue;
      }
      if (draw.material < 0 ||
          static_cast<size_t>(draw.material) >= mesh.materials.size()) {
        continue;
      }
      const RenderMaterial& m = mesh.materials[draw.material];
      // Skip transparent/transmissive glass and text decals so daylight and
      // sky visibility enter rooms through windows cleanly.
      if (m.transparent || m.transmission > 0.0f || m.sdf_text) continue;

      const glm::mat4 xform = world * mesh.DrawMatrix(draw, nullptr);
      const auto& verts = draw.geometry->vertices;
      const auto& idxs = draw.geometry->indices;
      const uint32_t mat_id = base_mat + static_cast<uint32_t>(draw.material);

      for (size_t i = 0; i + 2 < idxs.size(); i += 3) {
        const uint32_t i0 = idxs[i + 0];
        const uint32_t i1 = idxs[i + 1];
        const uint32_t i2 = idxs[i + 2];
        if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size()) {
          continue;
        }
        const glm::vec3 p0 =
            glm::vec3(xform * glm::vec4(verts[i0].position, 1.0f));
        const glm::vec3 p1 =
            glm::vec3(xform * glm::vec4(verts[i1].position, 1.0f));
        const glm::vec3 p2 =
            glm::vec3(xform * glm::vec4(verts[i2].position, 1.0f));
        const glm::vec3 cross_n = glm::cross(p1 - p0, p2 - p0);
        const float len2 = glm::dot(cross_n, cross_n);
        if (len2 < 1e-12f) continue;

        BakeTriangle tri;
        tri.v0 = p0;
        tri.v1 = p1;
        tri.v2 = p2;
        tri.n = cross_n / std::sqrt(len2);
        tri.uv0 = verts[i0].uv;
        tri.uv1 = verts[i1].uv;
        tri.uv2 = verts[i2].uv;
        tri.material = mat_id;
        out.triangles.push_back(tri);

        out.bounds_min =
            glm::min(out.bounds_min, glm::min(p0, glm::min(p1, p2)));
        out.bounds_max =
            glm::max(out.bounds_max, glm::max(p0, glm::max(p1, p2)));
      }
    }
  }
}

struct RayHit {
  bool hit = false;
  float t = 0.0f;
  uint32_t tri_id = 0;
  float u = 0.0f;
  float v = 0.0f;
};

#if defined(MERCURY_HAS_EMBREE) && MERCURY_HAS_EMBREE

class Raytracer {
 public:
  bool Build(const std::vector<BakeTriangle>& tris) {
    device_ = rtcNewDevice(nullptr);
    if (!device_) return false;
    scene_ = rtcNewScene(device_);
    rtcSetSceneBuildQuality(scene_, RTC_BUILD_QUALITY_LOW);
    RTCGeometry geom = rtcNewGeometry(device_, RTC_GEOMETRY_TYPE_TRIANGLE);
    auto* vb = static_cast<float*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3, 3 * sizeof(float),
        tris.size() * 3));
    auto* ib = static_cast<uint32_t*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3, 3 * sizeof(uint32_t),
        tris.size()));
    for (size_t i = 0; i < tris.size(); i++) {
      const BakeTriangle& t = tris[i];
      const size_t vo = i * 9;
      vb[vo + 0] = t.v0.x;
      vb[vo + 1] = t.v0.y;
      vb[vo + 2] = t.v0.z;
      vb[vo + 3] = t.v1.x;
      vb[vo + 4] = t.v1.y;
      vb[vo + 5] = t.v1.z;
      vb[vo + 6] = t.v2.x;
      vb[vo + 7] = t.v2.y;
      vb[vo + 8] = t.v2.z;
      ib[i * 3 + 0] = static_cast<uint32_t>(i * 3 + 0);
      ib[i * 3 + 1] = static_cast<uint32_t>(i * 3 + 1);
      ib[i * 3 + 2] = static_cast<uint32_t>(i * 3 + 2);
    }
    rtcCommitGeometry(geom);
    rtcAttachGeometry(scene_, geom);
    rtcReleaseGeometry(geom);
    rtcCommitScene(scene_);
    return true;
  }

  ~Raytracer() {
    if (scene_) rtcReleaseScene(scene_);
    if (device_) rtcReleaseDevice(device_);
  }

  RayHit Intersect(const glm::vec3& o, const glm::vec3& d, float t_near,
                   float t_far) const {
    RTCRayHit rh;
    rh.ray.org_x = o.x;
    rh.ray.org_y = o.y;
    rh.ray.org_z = o.z;
    rh.ray.tnear = t_near;
    rh.ray.dir_x = d.x;
    rh.ray.dir_y = d.y;
    rh.ray.dir_z = d.z;
    rh.ray.time = 0.0f;
    rh.ray.tfar = t_far;
    rh.ray.mask = 0xffffffffu;
    rh.ray.id = 0;
    rh.ray.flags = 0;
    rh.hit.geomID = RTC_INVALID_GEOMETRY_ID;
    rh.hit.primID = RTC_INVALID_GEOMETRY_ID;
    rtcIntersect1(scene_, &rh);
    RayHit out;
    if (rh.hit.geomID != RTC_INVALID_GEOMETRY_ID) {
      out.hit = true;
      out.t = rh.ray.tfar;
      out.tri_id = rh.hit.primID;
      out.u = rh.hit.u;
      out.v = rh.hit.v;
    }
    return out;
  }

  bool Occluded(const glm::vec3& o, const glm::vec3& d, float t_near,
                float t_far) const {
    RTCRay r;
    r.org_x = o.x;
    r.org_y = o.y;
    r.org_z = o.z;
    r.tnear = t_near;
    r.dir_x = d.x;
    r.dir_y = d.y;
    r.dir_z = d.z;
    r.time = 0.0f;
    r.tfar = t_far;
    r.mask = 0xffffffffu;
    r.id = 0;
    r.flags = 0;
    rtcOccluded1(scene_, &r);
    return r.tfar < 0.0f;
  }

  static const char* BackendName() { return "Intel Embree 4"; }

 private:
  RTCDevice device_ = nullptr;
  RTCScene scene_ = nullptr;
};

#else

class Raytracer {
 public:
  bool Build(const std::vector<BakeTriangle>& tris) {
    tris_ = &tris;
    JPH::TriangleList jolt_tris;
    jolt_tris.reserve(tris.size());
    for (size_t i = 0; i < tris.size(); i++) {
      const BakeTriangle& t = tris[i];
      jolt_tris.emplace_back(JPH::Float3(t.v0.x, t.v0.y, t.v0.z),
                             JPH::Float3(t.v1.x, t.v1.y, t.v1.z),
                             JPH::Float3(t.v2.x, t.v2.y, t.v2.z), 0u,
                             static_cast<JPH::uint32>(i));
    }
    JPH::MeshShapeSettings settings(jolt_tris);
    settings.mPerTriangleUserData = true;
    auto result = settings.Create();
    if (result.HasError()) return false;
    shape_ = static_cast<const JPH::MeshShape*>(result.Get().GetPtr());
    shape_ref_ = result.Get();
    return shape_ != nullptr;
  }

  RayHit Intersect(const glm::vec3& o, const glm::vec3& d, float t_near,
                   float t_far) const {
    const glm::vec3 start = o + d * t_near;
    const glm::vec3 delta = d * (t_far - t_near);
    JPH::RayCast ray(JPH::Vec3(start.x, start.y, start.z),
                     JPH::Vec3(delta.x, delta.y, delta.z));
    JPH::RayCastResult hit;
    RayHit out;
    if (shape_ && shape_->CastRay(ray, JPH::SubShapeIDCreator(), hit)) {
      out.hit = true;
      out.t = t_near + hit.mFraction * (t_far - t_near);
      out.tri_id = shape_->GetTriangleUserData(hit.mSubShapeID2);
      out.u = 1.0f / 3.0f;
      out.v = 1.0f / 3.0f;
    }
    return out;
  }

  bool Occluded(const glm::vec3& o, const glm::vec3& d, float t_near,
                float t_far) const {
    return Intersect(o, d, t_near, t_far).hit;
  }

  static const char* BackendName() { return "JoltPhysics BVH"; }

 private:
  const std::vector<BakeTriangle>* tris_ = nullptr;
  JPH::ShapeRefC shape_ref_;
  const JPH::MeshShape* shape_ = nullptr;
};

#endif

std::vector<glm::vec3> BuildFibonacciSphere(uint32_t count) {
  std::vector<glm::vec3> dirs(count);
  const float golden_angle = kPi * (3.0f - std::sqrt(5.0f));
  for (uint32_t i = 0; i < count; i++) {
    const float y = 1.0f - (2.0f * (static_cast<float>(i) + 0.5f) / count);
    const float r = std::sqrt(std::max(0.0f, 1.0f - y * y));
    const float theta = golden_angle * static_cast<float>(i);
    dirs[i] = glm::vec3(std::cos(theta) * r, y, std::sin(theta) * r);
  }
  return dirs;
}

// Geomerics non-negative L1 spherical harmonics irradiance evaluation.
// Eliminates negative ringing on high-contrast directional bounces while
// preserving strong directional color bleed from sunlit floors and windows.
float EvalL1SH(const glm::vec4& sh, const glm::vec3& n) {
  const float l0 = std::max(sh.x, 0.0f);
  if (l0 <= 1e-5f) return 0.0f;
  const glm::vec3 l1(sh.y, sh.z, sh.w);
  const float len_l1 = glm::length(l1);
  if (len_l1 <= 1e-5f) return l0;
  const float q = 0.5f * (1.0f + glm::dot(n, l1 / len_l1));
  const float r = std::clamp(len_l1 / l0, 0.0f, 1.0f);
  const float p = 1.0f + 2.0f * r;
  const float a = (1.0f - r) / (1.0f + r);
  return l0 * (a + (1.0f - a) * (p + 1.0f) * std::pow(std::max(q, 0.0f), p));
}

glm::vec4 TrilinearSample(const std::vector<glm::vec4>& arr, uint32_t nx,
                          uint32_t ny, uint32_t nz, const glm::vec3& bmin,
                          const glm::vec3& inv_size, const glm::vec3& pos) {
  const glm::vec3 uvw =
      glm::clamp((pos - bmin) * inv_size, glm::vec3(0.0f), glm::vec3(1.0f));
  const float fx = uvw.x * static_cast<float>(nx - 1);
  const float fy = uvw.y * static_cast<float>(ny - 1);
  const float fz = uvw.z * static_cast<float>(nz - 1);
  const uint32_t x0 = std::min(nx - 1, static_cast<uint32_t>(fx));
  const uint32_t y0 = std::min(ny - 1, static_cast<uint32_t>(fy));
  const uint32_t z0 = std::min(nz - 1, static_cast<uint32_t>(fz));
  const uint32_t x1 = std::min(nx - 1, x0 + 1);
  const uint32_t y1 = std::min(ny - 1, y0 + 1);
  const uint32_t z1 = std::min(nz - 1, z0 + 1);
  const float tx = fx - static_cast<float>(x0);
  const float ty = fy - static_cast<float>(y0);
  const float tz = fz - static_cast<float>(z0);

  auto idx = [&](uint32_t x, uint32_t y, uint32_t z) {
    return (size_t(z) * ny + y) * nx + x;
  };
  const glm::vec4 c00 = glm::mix(arr[idx(x0, y0, z0)], arr[idx(x1, y0, z0)], tx);
  const glm::vec4 c10 = glm::mix(arr[idx(x0, y1, z0)], arr[idx(x1, y1, z0)], tx);
  const glm::vec4 c01 = glm::mix(arr[idx(x0, y0, z1)], arr[idx(x1, y0, z1)], tx);
  const glm::vec4 c11 = glm::mix(arr[idx(x0, y1, z1)], arr[idx(x1, y1, z1)], tx);
  return glm::mix(glm::mix(c00, c10, ty), glm::mix(c01, c11, ty), tz);
}

void SampleGridDirectional(const GIGridData& grid, const glm::vec3& pos,
                           const glm::vec3& normal, glm::vec3& out_irradiance,
                           float& out_sky_vis) {
  const glm::vec3 ext =
      glm::max(grid.bounds_max - grid.bounds_min, glm::vec3(1e-3f));
  const glm::vec3 inv_size = glm::vec3(1.0f) / ext;
  const glm::vec4 sr = TrilinearSample(grid.sh_r, grid.nx, grid.ny, grid.nz,
                                       grid.bounds_min, inv_size, pos);
  const glm::vec4 sg = TrilinearSample(grid.sh_g, grid.nx, grid.ny, grid.nz,
                                       grid.bounds_min, inv_size, pos);
  const glm::vec4 sb = TrilinearSample(grid.sh_b, grid.nx, grid.ny, grid.nz,
                                       grid.bounds_min, inv_size, pos);
  const glm::vec4 mt = TrilinearSample(grid.meta, grid.nx, grid.ny, grid.nz,
                                       grid.bounds_min, inv_size, pos);
  out_irradiance = glm::vec3(EvalL1SH(sr, normal), EvalL1SH(sg, normal),
                             EvalL1SH(sb, normal));
  out_sky_vis = std::clamp(mt.x, 0.0f, 1.0f);
}

// Visibility-checked dilation and gentle smoothing: never averages probes
// across solid walls, preventing outdoor sky/sun from bleeding indoors.
void WallSafeDilateAndSmooth(GIGridData& grid, const Raytracer& rt,
                             const std::vector<glm::vec3>& probe_positions,
                             std::vector<uint8_t>& valid, int dilate_passes,
                             int smooth_passes) {
  auto idx = [&](int x, int y, int z) {
    return (size_t(z) * grid.ny + y) * grid.nx + x;
  };
  const int nx = static_cast<int>(grid.nx);
  const int ny = static_cast<int>(grid.ny);
  const int nz = static_cast<int>(grid.nz);

  // Fill invalid probes trapped inside walls from nearest valid neighbors.
  // First try visible neighbors; fall back to closest valid neighbors if
  // completely enclosed inside solid geometry so trilinear borders stay clean.
  for (int pass = 0; pass < dilate_passes; pass++) {
    auto next_valid = valid;
    auto next_r = grid.sh_r;
    auto next_g = grid.sh_g;
    auto next_b = grid.sh_b;
    auto next_m = grid.meta;

    ParallelFor(grid.sh_r.size(), [&](size_t i) {
      if (valid[i]) return;
      const int x = static_cast<int>(i % grid.nx);
      const int y = static_cast<int>((i / grid.nx) % grid.ny);
      const int z = static_cast<int>(i / (size_t(grid.nx) * grid.ny));
      const glm::vec3 p_i = probe_positions[i];

      glm::vec4 vis_r(0.0f), vis_g(0.0f), vis_b(0.0f), vis_m(0.0f);
      float vis_w = 0.0f;
      glm::vec4 any_r(0.0f), any_g(0.0f), any_b(0.0f), any_m(0.0f);
      float any_w = 0.0f;

      for (int dz = -1; dz <= 1; dz++) {
        const int zz = z + dz;
        if (zz < 0 || zz >= nz) continue;
        for (int dy = -1; dy <= 1; dy++) {
          const int yy = y + dy;
          if (yy < 0 || yy >= ny) continue;
          for (int dx = -1; dx <= 1; dx++) {
            const int xx = x + dx;
            if (xx < 0 || xx >= nx) continue;
            const size_t j = idx(xx, yy, zz);
            if (!valid[j]) continue;
            const float w =
                1.0f / std::sqrt(float(dx * dx + dy * dy + dz * dz));
            // Prefer darker indoor-side neighbors when a probe is embedded
            // inside an exterior wall, avoiding bright outdoor leaks.
            const float indoor_bias = 1.0f + (1.0f - grid.meta[j].x) * 1.5f;
            const float aw = w * indoor_bias;
            any_r += grid.sh_r[j] * aw;
            any_g += grid.sh_g[j] * aw;
            any_b += grid.sh_b[j] * aw;
            any_m += grid.meta[j] * aw;
            any_w += aw;

            const glm::vec3 delta = probe_positions[j] - p_i;
            const float dist = glm::length(delta);
            if (dist < 1e-4f ||
                !rt.Occluded(p_i, delta / dist, 0.02f, dist - 0.02f)) {
              vis_r += grid.sh_r[j] * w;
              vis_g += grid.sh_g[j] * w;
              vis_b += grid.sh_b[j] * w;
              vis_m += grid.meta[j] * w;
              vis_w += w;
            }
          }
        }
      }

      if (vis_w > 0.0f) {
        next_r[i] = vis_r / vis_w;
        next_g[i] = vis_g / vis_w;
        next_b[i] = vis_b / vis_w;
        next_m[i] = vis_m / vis_w;
        next_valid[i] = 1;
      } else if (any_w > 0.0f) {
        next_r[i] = any_r / any_w;
        next_g[i] = any_g / any_w;
        next_b[i] = any_b / any_w;
        next_m[i] = any_m / any_w;
        next_valid[i] = 1;
      }
    });

    grid.sh_r.swap(next_r);
    grid.sh_g.swap(next_g);
    grid.sh_b.swap(next_b);
    grid.meta.swap(next_m);
    valid.swap(next_valid);
  }

  // Gentle 6-neighbor line-of-sight filter removes Monte Carlo noise while
  // keeping razor-sharp sky-occlusion & bounce transitions across walls.
  static constexpr int kOffsets[6][3] = {
      {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
  };
  for (int pass = 0; pass < smooth_passes; pass++) {
    auto next_r = grid.sh_r;
    auto next_g = grid.sh_g;
    auto next_b = grid.sh_b;
    auto next_m = grid.meta;

    ParallelFor(grid.sh_r.size(), [&](size_t i) {
      if (!valid[i]) return;
      const int x = static_cast<int>(i % grid.nx);
      const int y = static_cast<int>((i / grid.nx) % grid.ny);
      const int z = static_cast<int>(i / (size_t(grid.nx) * grid.ny));
      const glm::vec3 p_i = probe_positions[i];

      glm::vec4 sr = grid.sh_r[i] * 5.0f;
      glm::vec4 sg = grid.sh_g[i] * 5.0f;
      glm::vec4 sb = grid.sh_b[i] * 5.0f;
      glm::vec4 sm = grid.meta[i] * 5.0f;
      float w_sum = 5.0f;

      for (const auto& off : kOffsets) {
        const int xx = x + off[0];
        const int yy = y + off[1];
        const int zz = z + off[2];
        if (xx < 0 || xx >= nx || yy < 0 || yy >= ny || zz < 0 || zz >= nz) {
          continue;
        }
        const size_t j = idx(xx, yy, zz);
        if (!valid[j]) continue;
        const glm::vec3 delta = probe_positions[j] - p_i;
        const float dist = glm::length(delta);
        if (dist > 1e-4f &&
            rt.Occluded(p_i, delta / dist, 0.02f, dist - 0.02f)) {
          continue;
        }
        sr += grid.sh_r[j];
        sg += grid.sh_g[j];
        sb += grid.sh_b[j];
        sm += grid.meta[j];
        w_sum += 1.0f;
      }
      next_r[i] = sr / w_sum;
      next_g[i] = sg / w_sum;
      next_b[i] = sb / w_sum;
      next_m[i] = sm / w_sum;
    });

    grid.sh_r.swap(next_r);
    grid.sh_g.swap(next_g);
    grid.sh_b.swap(next_b);
    grid.meta.swap(next_m);
  }
}

// Discovers well-separated interior/atrium reflection probe centers and fits
// 6-axis raycast parallax-corrected room bounding boxes around each probe.
void DiscoverAutoReflectionProbes(
    const BakeScene& bake, const SceneLighting& lighting,
    const GIGridData& grid, const Raytracer& rt,
    const std::vector<glm::vec3>& probe_positions,
    const std::vector<uint8_t>& orig_valid,
    const std::vector<float>& probe_clearance, uint32_t max_probes,
    std::vector<AutoReflectionProbe>& out) {
  out.clear();
  if (max_probes == 0 || probe_positions.empty()) return;

  const glm::vec3 extent =
      glm::max(grid.bounds_max - grid.bounds_min, glm::vec3(1.0f));
  const float max_ext = std::max({extent.x, extent.y, extent.z});
  const float min_sep = std::clamp(max_ext * 0.08f, 3.5f, 8.5f);

  auto is_backface_hit = [&](const RayHit& h, const glm::vec3& dir) -> bool {
    if (!h.hit || h.tri_id >= bake.triangles.size()) return false;
    const BakeTriangle& tri = bake.triangles[h.tri_id];
    const BakeMaterial& mat = bake.materials[tri.material];
    return !mat.double_sided && glm::dot(dir, tri.n) > 0.0f;
  };

  auto hit_normal = [&](const RayHit& h, const glm::vec3& dir) -> glm::vec3 {
    const BakeTriangle& tri = bake.triangles[h.tri_id];
    glm::vec3 n = tri.n;
    if (glm::dot(dir, n) > 0.0f) n = -n;
    return n;
  };

  // Validate that a point sits inside a real habitable architectural space
  // (above a front-facing floor and NOT inside a hollow wall or underneath
  // single-sided terrain/cliffs).
  static constexpr glm::vec3 kHoriz[4] = {
      {1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1},
  };
  auto validate_room_point = [&](const glm::vec3& p, float* out_floor_t,
                                 float* out_ceil_t,
                                 float* out_min_horiz) -> bool {
    const RayHit floor_hit = rt.Intersect(p, glm::vec3(0, -1, 0), 0.05f, 12.0f);
    if (!floor_hit.hit || floor_hit.tri_id >= bake.triangles.size()) {
      return false;
    }
    if (is_backface_hit(floor_hit, glm::vec3(0, -1, 0))) return false;
    if (floor_hit.t < 0.35f) return false;
    if (hit_normal(floor_hit, glm::vec3(0, -1, 0)).y < 0.45f) return false;

    const RayHit ceil_hit = rt.Intersect(p, glm::vec3(0, 1, 0), 0.05f, 40.0f);
    if (is_backface_hit(ceil_hit, glm::vec3(0, 1, 0))) return false;

    int horiz_backfaces = 0;
    int horiz_hits = 0;
    float min_h = 26.0f;
    for (int k = 0; k < 4; k++) {
      const RayHit hh = rt.Intersect(p, kHoriz[k], 0.05f, 32.0f);
      if (!hh.hit) continue;
      if (is_backface_hit(hh, kHoriz[k])) {
        horiz_backfaces++;
        if (hh.t < 8.0f) return false;
      } else {
        horiz_hits++;
        min_h = std::min(min_h, hh.t);
      }
    }
    if (horiz_backfaces >= 2) return false;
    // Require at least two surrounding walls/structures within 32m so outdoor
    // cliff ledges facing open sky/ocean don't steal interior probe slots.
    if (horiz_hits < 2) return false;
    if (out_floor_t) *out_floor_t = floor_hit.t;
    if (out_ceil_t) *out_ceil_t = ceil_hit.hit ? ceil_hit.t : 16.0f;
    if (out_min_horiz) *out_min_horiz = min_h;
    return true;
  };

  struct Candidate {
    glm::vec3 pos;
    float score;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(probe_positions.size() / 4 + lighting.point_lights.size());

  // 1) GI grid interior voxels above valid front-facing floors.
  for (size_t i = 0; i < probe_positions.size(); i++) {
    if (!orig_valid[i]) continue;
    const float sky_vis = grid.meta[i].x;
    const float clearance = probe_clearance[i];
    if (sky_vis > 0.78f || clearance < 0.70f) continue;

    float floor_t = 0.0f, ceil_t = 16.0f, min_h = 0.0f;
    if (!validate_room_point(probe_positions[i], &floor_t, &ceil_t, &min_h)) {
      continue;
    }
    if (min_h < 0.65f) continue;

    const float gi_lum =
        0.2126f * std::max(0.0f, grid.sh_r[i].x) +
        0.7152f * std::max(0.0f, grid.sh_g[i].x) +
        0.0722f * std::max(0.0f, grid.sh_b[i].x);
    const float lit_factor =
        gi_lum > 1.0f ? (1.0f + 0.45f * std::log2(1.0f + gi_lum / 80.0f))
                      : 0.15f;
    const float enclosure = 0.25f + 0.75f * (1.0f - sky_vis);
    const float height_w =
        std::clamp(1.0f - std::abs(floor_t - 2.6f) / 8.0f, 0.35f, 1.0f);
    const float score =
        enclosure * std::min(clearance, 4.5f) * lit_factor * height_w;
    candidates.push_back({probe_positions[i], score});
  }

  // 2) Interior point-light rooms: even when a large outdoor backdrop (cliffs,
  // ocean, skyline) makes the GI grid spacing coarse relative to corridors,
  // rooms with local lights are guaranteed playable interior spaces.
  for (const PointLightData& pl : lighting.point_lights) {
    glm::vec3 seed = pl.position + glm::vec3(0.0f, 0.85f, 0.0f);
    float floor_t = 0.0f, ceil_t = 16.0f, min_h = 0.0f;
    if (!validate_room_point(seed, &floor_t, &ceil_t, &min_h)) {
      seed = pl.position + glm::vec3(0.0f, 0.25f, 0.0f);
      if (!validate_room_point(seed, &floor_t, &ceil_t, &min_h)) continue;
    }
    if (min_h < 0.65f) continue;
    // Estimate upper-hemisphere sky occlusion at this room seed so purely
    // outdoor streetlamps don't crowd out indoor halls.
    static constexpr glm::vec3 kUpDirs[5] = {
        {0.0f, 1.0f, 0.0f},
        {0.55f, 0.835f, 0.0f},
        {-0.55f, 0.835f, 0.0f},
        {0.0f, 0.835f, 0.55f},
        {0.0f, 0.835f, -0.55f},
    };
    int sky_hits = 0;
    for (int k = 0; k < 5; k++) {
      if (!rt.Occluded(seed, kUpDirs[k], 0.05f, 60.0f)) sky_hits++;
    }
    const float sky_vis = static_cast<float>(sky_hits) / 5.0f;
    if (sky_vis > 0.80f) continue;
    const float enclosure = 0.30f + 0.70f * (1.0f - sky_vis);
    const float score = enclosure * std::min(min_h, 4.5f) * 3.8f;
    candidates.push_back({seed, score});
  }

  if (candidates.empty()) return;

  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) {
              return a.score > b.score;
            });

  // Greedy farthest-point + highest-enclosure selection.
  std::vector<glm::vec3> chosen;
  chosen.reserve(max_probes);
  for (const Candidate& c : candidates) {
    if (chosen.size() >= max_probes) break;
    const glm::vec3 p = c.pos;
    bool too_close = false;
    for (const glm::vec3& other : chosen) {
      if (glm::distance(p, other) < min_sep) {
        too_close = true;
        break;
      }
    }
    if (too_close) continue;
    chosen.push_back(p);
  }

  static constexpr glm::vec3 kAxes[6] = {
      {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
  };
  for (glm::vec3 center : chosen) {
    // Snap probe vertically to a clean architectural eye/mid-room height above
    // the floor when unobstructed so reflections match eye-level perspective.
    const RayHit fh = rt.Intersect(center, glm::vec3(0, -1, 0), 0.05f, 12.0f);
    const RayHit ch = rt.Intersect(center, glm::vec3(0, 1, 0), 0.05f, 26.0f);
    if (fh.hit) {
      const float floor_y = center.y - fh.t;
      const float ceil_y = ch.hit ? (center.y + ch.t) : (floor_y + 10.0f);
      const float room_h = std::max(ceil_y - floor_y, 2.0f);
      const float target_y = std::clamp(
          floor_y + std::min(room_h * 0.42f, 2.8f),
          floor_y + 1.35f, ceil_y - 0.65f);
      if (std::abs(target_y - center.y) > 0.1f) {
        const glm::vec3 snapped(center.x, target_y, center.z);
        const glm::vec3 step_dir =
            target_y > center.y ? glm::vec3(0, 1, 0) : glm::vec3(0, -1, 0);
        if (!rt.Occluded(center, step_dir, 0.05f,
                         std::abs(target_y - center.y) + 0.25f)) {
          center = snapped;
        }
      }
    }

    float dists[6];
    for (int a = 0; a < 6; a++) {
      const RayHit h = rt.Intersect(center, kAxes[a], 0.05f, 26.0f);
      dists[a] = h.hit ? std::clamp(h.t + 1.5f, 2.5f, 26.0f) : 16.0f;
    }
    glm::vec3 box_min(center.x - dists[1], center.y - dists[3],
                      center.z - dists[5]);
    glm::vec3 box_max(center.x + dists[0], center.y + dists[2],
                      center.z + dists[4]);
    const glm::vec3 box_size = box_max - box_min;
    const float min_dim = std::min({box_size.x, box_size.y, box_size.z});

    AutoReflectionProbe arp;
    arp.position = center;
    arp.bounds_min = box_min;
    arp.bounds_max = box_max;
    arp.blend_distance = std::clamp(min_dim * 0.22f, 1.0f, 4.5f);
    out.push_back(arp);
  }
}

}  // namespace

uint64_t ComputeGISceneHash(GameScene& scene) {
  uint64_t h = 1469598103934665603ULL;
  h = MixHash(h, kGIVersion);
  h = MixHash(h, 10u);  // auto-probe layout v10 (enclosed room probes)
  const SceneLighting& l = scene.GetLighting();
  h = HashVec3(h, l.direction);
  h = HashVec3(h, l.color);
  h = HashVec3(h, l.ambient);
  h = HashVec3(h, l.ambient_ground);
  h = MixHash(h, HashFloat(l.environment_intensity));
  h = MixHash(h, l.point_lights.size());
  for (const PointLightData& pl : l.point_lights) {
    h = HashVec3(h, pl.position);
    h = HashVec3(h, pl.color);
    h = MixHash(h, HashFloat(pl.range));
  }
  h = MixHash(h, l.area_lights.size());
  for (const AreaLightData& al : l.area_lights) {
    h = HashVec3(h, al.position);
    h = HashVec3(h, al.color);
    h = MixHash(h, HashFloat(al.range));
  }
  auto& registry = scene.GetRegistry();
  for (auto [entity, mesh, transform] :
       registry.view<RenderMesh, Transform>().each()) {
    if (!IsStaticForGI(registry, entity, mesh)) continue;
    h = HashVec3(h, transform.GetPosition());
    h = MixHash(h, mesh.draws.size());
    for (const RenderDraw& d : mesh.draws) {
      if (d.geometry) {
        h = MixHash(h, d.geometry->vertices.size());
        h = MixHash(h, d.geometry->indices.size());
      }
    }
  }
  return h;
}

bool BakeSceneGI(GameScene& scene, const GIBakeSettings& settings,
                 GIGridData* out, std::string* error) {
  if (!out) return false;
  const auto t0 = std::chrono::steady_clock::now();

  BakeScene bake;
  CollectBakeScene(scene, bake);
  if (bake.triangles.empty()) {
    if (error) *error = "scene has no static lit triangles to bake";
    return false;
  }

  Raytracer rt;
  if (!rt.Build(bake.triangles)) {
    if (error) *error = "could not build GI raytracing BVH";
    return false;
  }

  const glm::vec3 pad =
      glm::max((bake.bounds_max - bake.bounds_min) * 0.03f, glm::vec3(0.5f));
  const glm::vec3 bmin = bake.bounds_min - pad;
  const glm::vec3 bmax = bake.bounds_max + pad;
  const glm::vec3 extent = glm::max(bmax - bmin, glm::vec3(1.0f));
  const float max_ext = std::max({extent.x, extent.y, extent.z});
  // Keep nz <= 48 so 4 * nz <= 192 <= WebGL2's guaranteed 256 3D depth limit.
  const uint32_t max_p = std::clamp(settings.max_probes_per_axis, 4u, 48u);
  const uint32_t min_p = std::clamp(settings.min_probes_per_axis, 4u, max_p);

  GIGridData grid;
  grid.nx =
      std::clamp(static_cast<uint32_t>(std::lround(extent.x / max_ext * max_p)),
                 min_p, max_p);
  grid.ny = std::clamp(
      static_cast<uint32_t>(std::lround(extent.y / max_ext * max_p * 1.5f)),
      min_p, std::min(max_p, 24u));
  grid.nz =
      std::clamp(static_cast<uint32_t>(std::lround(extent.z / max_ext * max_p)),
                 min_p, max_p);
  grid.bounds_min = bmin;
  grid.bounds_max = bmax;
  grid.scene_hash = ComputeGISceneHash(scene);

  const size_t probe_count = size_t(grid.nx) * grid.ny * grid.nz;
  grid.sh_r.assign(probe_count, glm::vec4(0.0f));
  grid.sh_g.assign(probe_count, glm::vec4(0.0f));
  grid.sh_b.assign(probe_count, glm::vec4(0.0f));
  grid.meta.assign(probe_count, glm::vec4(1.0f, 1.0f, 1.0f, 0.0f));

  const SceneLighting& lighting = scene.GetLighting();
  const glm::vec3 sun_dir = glm::length(lighting.direction) < 1e-4f
                                ? glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f))
                                : glm::normalize(lighting.direction);
  const glm::vec3 to_sun = -sun_dir;
  const glm::vec3 sun_lux =
      glm::max(lighting.color, glm::vec3(0.0f)) * kSunLuxPerIntensity;

  // Sky portal radiance: cool blue-teal zenith + softly tinted horizon so
  // windows and archways cast natural cool fill contrasting with warm sun
  // bounce inside enclosed rooms, without double-counting Filament's open IBL.
  const float sun_lum =
      glm::dot(sun_lux, glm::vec3(0.2126f, 0.7152f, 0.0722f));
  const float env_scale = std::clamp(
      std::max(lighting.environment_intensity * 0.45f,
               glm::length(lighting.ambient) * kSunLuxPerIntensity * 0.35f),
      std::max(sun_lum * 0.06f, 1500.0f),
      std::max(sun_lum * 0.24f, 40000.0f));
  const glm::vec3 sky_zenith =
      glm::vec3(0.45f, 0.68f, 1.0f) * (env_scale / kPi);
  const glm::vec3 sky_horizon =
      glm::mix(glm::vec3(0.76f, 0.83f, 0.94f),
               glm::clamp(lighting.color, 0.2f, 1.2f), 0.25f) *
      (env_scale / kPi);

  const uint32_t ray_count = std::clamp(settings.rays_per_probe, 32u, 256u);
  const std::vector<glm::vec3> dirs = BuildFibonacciSphere(ray_count);
  const float ray_max = glm::length(extent) * 1.5f;

  // Precompute nominal probe positions (with slight backface escape nudging
  // recorded per probe for subsequent bounces and visibility checks).
  std::vector<glm::vec3> probe_positions(probe_count);
  for (size_t idx = 0; idx < probe_count; idx++) {
    const uint32_t x = static_cast<uint32_t>(idx % grid.nx);
    const uint32_t y = static_cast<uint32_t>((idx / grid.nx) % grid.ny);
    const uint32_t z = static_cast<uint32_t>(idx / (size_t(grid.nx) * grid.ny));
    const glm::vec3 frac(grid.nx > 1 ? float(x) / float(grid.nx - 1) : 0.5f,
                         grid.ny > 1 ? float(y) / float(grid.ny - 1) : 0.5f,
                         grid.nz > 1 ? float(z) / float(grid.nz - 1) : 0.5f);
    probe_positions[idx] = bmin + frac * extent;
  }

  // Shadow-ray tested local point & area light irradiance at a surface point.
  auto eval_local_lights = [&](const glm::vec3& p,
                               const glm::vec3& n) -> glm::vec3 {
    glm::vec3 irr(0.0f);
    const glm::vec3 shadow_origin = p + n * 0.03f;
    for (const PointLightData& pl : lighting.point_lights) {
      const glm::vec3 to_l = pl.position - p;
      const float d2 = glm::dot(to_l, to_l);
      const float r = std::max(pl.range, 0.1f);
      if (d2 >= r * r || d2 < 1e-5f) continue;
      const float d = std::sqrt(d2);
      const glm::vec3 l_dir = to_l / d;
      const float ndotl = std::max(0.0f, glm::dot(n, l_dir));
      if (ndotl <= 0.0f) continue;
      // Always ray-test occlusion in GI so point light bounce never bleeds
      // through walls or opaque brazier bowls.
      if (d > 0.08f && rt.Occluded(shadow_origin, l_dir, 0.01f, d - 0.05f)) {
        continue;
      }
      const float window = std::max(0.0f, 1.0f - (d2 / (r * r)));
      const float atten =
          (window * window) / (4.0f * kPi * std::max(d2, 0.08f));
      irr += pl.color * (kPointLumensPerIntensity * atten * ndotl * 0.55f);
    }
    for (const AreaLightData& al : lighting.area_lights) {
      const glm::vec3 to_l = al.position - p;
      const float d2 = glm::dot(to_l, to_l);
      const float r = std::max(al.range, 0.1f);
      if (d2 >= r * r || d2 < 1e-5f) continue;
      const float d = std::sqrt(d2);
      const glm::vec3 l_dir = to_l / d;
      const float ndotl = std::max(0.0f, glm::dot(n, l_dir));
      if (ndotl <= 0.0f) continue;
      const glm::vec3 al_n = al.Normal();
      const float light_facing = glm::dot(al_n, -l_dir);
      const float emit_cos =
          al.two_sided ? std::abs(light_facing) : std::max(0.0f, light_facing);
      if (emit_cos <= 0.0f) continue;
      if (d > 0.08f && rt.Occluded(shadow_origin, l_dir, 0.01f, d - 0.05f)) {
        continue;
      }
      const float area = 4.0f * glm::length(al.right) * glm::length(al.up);
      const float window = std::max(0.0f, 1.0f - (d2 / (r * r)));
      const float atten = (window * window) / std::max(d2, 0.08f);
      irr += al.color *
             (kSunLuxPerIntensity * area * emit_cos * atten * ndotl / kPi);
    }
    return irr;
  };

  // Pass 1: Sky visibility + crevice AO + direct sun + 1st-bounce L1 SH.
  std::vector<uint8_t> orig_valid(probe_count, 1);
  std::vector<float> probe_clearance(probe_count, 0.0f);

  // Cosine-convolved L1 SH normalization for uniform sphere samples:
  //   E(n) = integral L(w) max(0, dot(n, w)) dw
  //        = L0_irr + dot(n, L1_irr)
  //   L0_irr = pi * avg(L(w))        (since integral max(0, cos) dw = pi)
  //   L1_irr = 2*pi * avg(L(w) * w)  (since A1 = 2*pi/3 and 3*L1_proj = 2*pi)
  ParallelFor(probe_count, [&](size_t pi) {
    const glm::vec3 origin = probe_positions[pi];
    glm::vec4 acc_r(0.0f), acc_g(0.0f), acc_b(0.0f);
    glm::vec4 sky_acc_r(0.0f), sky_acc_g(0.0f), sky_acc_b(0.0f);
    float upper_weight = 0.0f;
    float sky_weight = 0.0f;
    float ao_occ_sum = 0.0f;
    float min_hit_dist = 10.0f;
    uint32_t backfaces = 0;
    uint32_t valid_rays = 0;

    constexpr float kCreviceRange = 2.6f;

    for (uint32_t ri = 0; ri < ray_count; ri++) {
      const glm::vec3& d = dirs[ri];
      const RayHit hit = rt.Intersect(origin, d, 0.01f, ray_max);
      if (d.y > 0.02f) {
        upper_weight += d.y;
        if (!hit.hit) sky_weight += d.y;
      }
      if (!hit.hit) {
        valid_rays++;
        // Accumulate directional sky-portal radiance separately so it can be
        // weighted by (1 - sky_vis): zero double-counting outdoors while
        // windows and arches cast real directional cool fill indoors.
        if (d.y > -0.10f) {
          const float sky_t = std::clamp(d.y, 0.0f, 1.0f);
          const glm::vec3 sky_rad =
              glm::mix(sky_horizon, sky_zenith, std::sqrt(sky_t));
          sky_acc_r += glm::vec4(sky_rad.r, sky_rad.r * d);
          sky_acc_g += glm::vec4(sky_rad.g, sky_rad.g * d);
          sky_acc_b += glm::vec4(sky_rad.b, sky_rad.b * d);
        }
        continue;
      }
      if (hit.tri_id >= bake.triangles.size()) continue;
      const BakeTriangle& tri = bake.triangles[hit.tri_id];
      const BakeMaterial& mat = bake.materials[tri.material];
      glm::vec3 n = tri.n;
      const bool backface = glm::dot(d, n) > 0.0f;
      if (backface) {
        if (!mat.double_sided) {
          backfaces++;
          continue;
        }
        n = -n;
      }
      valid_rays++;
      min_hit_dist = std::min(min_hit_dist, hit.t);

      // Large-scale architectural crevice occlusion within 2.6 meters.
      if (hit.t < kCreviceRange) {
        const float u = 1.0f - (hit.t / kCreviceRange);
        ao_occ_sum += u * u;
      }

      const glm::vec3 hit_pos = origin + d * hit.t;
      const float w0 = std::max(0.0f, 1.0f - hit.u - hit.v);
      const glm::vec2 uv =
          (tri.uv0 * w0 + tri.uv1 * hit.u + tri.uv2 * hit.v) * mat.tiling +
          mat.offset;
      const glm::vec3 albedo =
          mat.albedo_linear * SampleImageLinear(mat.albedo_tex, uv);

      glm::vec3 hit_radiance =
          mat.emission_nits * SampleImageLinear(mat.emission_tex, uv);

      // Direct sunlight at hit point (shadow-ray tested).
      const float ndotl = std::max(0.0f, glm::dot(n, to_sun));
      if (ndotl > 0.0f) {
        if (!rt.Occluded(hit_pos + n * 0.03f, to_sun, 0.01f, ray_max)) {
          hit_radiance += (albedo / kPi) * sun_lux * ndotl;
        }
      }
      // Shadow-ray tested local point & area lights at hit point.
      if (!lighting.point_lights.empty() || !lighting.area_lights.empty()) {
        hit_radiance += (albedo / kPi) * eval_local_lights(hit_pos, n);
      }

      // Clamp extreme fireflies from grazing emissives.
      hit_radiance =
          glm::min(hit_radiance, glm::vec3(kSunLuxPerIntensity * 2.5f));

      acc_r += glm::vec4(hit_radiance.r, hit_radiance.r * d);
      acc_g += glm::vec4(hit_radiance.g, hit_radiance.g * d);
      acc_b += glm::vec4(hit_radiance.b, hit_radiance.b * d);
    }

    if (backfaces > (ray_count * 25) / 100 || valid_rays < ray_count / 4) {
      orig_valid[pi] = 0;
      probe_clearance[pi] = 0.0f;
      grid.meta[pi] = glm::vec4(0.0f, 0.0f, 0.5f, 0.0f);
      return;
    }

    const float inv_n = 1.0f / static_cast<float>(valid_rays);
    const float sky_vis =
        upper_weight > 1e-4f ? std::clamp(sky_weight / upper_weight, 0.0f, 1.0f)
                             : 1.0f;
    const float sun_vis =
        rt.Occluded(origin, to_sun, 0.02f, ray_max) ? 0.0f : 1.0f;
    const float crevice_ao =
        std::clamp(1.0f - (ao_occ_sum * inv_n) * 1.35f, 0.15f, 1.0f);

    // Weight directional sky-portal fill by (1 - sky_vis) so open outdoor
    // probes don't double-count Filament's global skybox IBL, while arcades,
    // doorways, and rooms near windows receive cool directional sky light.
    const float portal_w = (1.0f - sky_vis) * 0.42f;
    acc_r += sky_acc_r * portal_w;
    acc_g += sky_acc_g * portal_w;
    acc_b += sky_acc_b * portal_w;

    const float scale_l0 = kPi * inv_n;
    const float scale_l1 = (2.0f * kPi) * inv_n;
    grid.sh_r[pi] = glm::vec4(acc_r.x * scale_l0, acc_r.y * scale_l1,
                              acc_r.z * scale_l1, acc_r.w * scale_l1);
    grid.sh_g[pi] = glm::vec4(acc_g.x * scale_l0, acc_g.y * scale_l1,
                              acc_g.z * scale_l1, acc_g.w * scale_l1);
    grid.sh_b[pi] = glm::vec4(acc_b.x * scale_l0, acc_b.y * scale_l1,
                              acc_b.z * scale_l1, acc_b.w * scale_l1);
    grid.meta[pi] = glm::vec4(sky_vis, sun_vis, crevice_ao, 1.0f);
    probe_clearance[pi] = min_hit_dist;
  });

  std::vector<uint8_t> valid = orig_valid;
  WallSafeDilateAndSmooth(grid, rt, probe_positions, valid, 3, 1);

  // Pass 2+: Multi-bounce indirect GI by propagating each bounce's incremental
  // Directional L1 SH irradiance to surrounding surfaces (energy-conserving, no
  // double-counting across bounces).
  const int bounces = std::clamp(settings.bounces, 1, 3);
  const uint32_t bounce_rays = std::min(ray_count, 64u);
  const std::vector<glm::vec3> bdirs = BuildFibonacciSphere(bounce_rays);
  const glm::vec3 bounce_sky_irr =
      glm::mix(sky_horizon, sky_zenith, 0.5f) * kPi;

  GIGridData bounce_src = grid;
  for (int b = 2; b <= bounces; b++) {
    GIGridData bounce_out = bounce_src;
    bounce_out.sh_r.assign(probe_count, glm::vec4(0.0f));
    bounce_out.sh_g.assign(probe_count, glm::vec4(0.0f));
    bounce_out.sh_b.assign(probe_count, glm::vec4(0.0f));

    ParallelFor(probe_count, [&](size_t pi) {
      if (!orig_valid[pi]) return;
      const glm::vec3 origin = probe_positions[pi];
      glm::vec4 br(0.0f), bg(0.0f), bb(0.0f);
      uint32_t used = 0;

      for (uint32_t ri = 0; ri < bounce_rays; ri++) {
        const glm::vec3& d = bdirs[ri];
        const RayHit hit = rt.Intersect(origin, d, 0.01f, ray_max);
        if (!hit.hit || hit.tri_id >= bake.triangles.size()) {
          used++;
          continue;
        }
        const BakeTriangle& tri = bake.triangles[hit.tri_id];
        const BakeMaterial& mat = bake.materials[tri.material];
        glm::vec3 n = tri.n;
        if (glm::dot(d, n) > 0.0f) {
          if (!mat.double_sided) continue;
          n = -n;
        }
        used++;
        const glm::vec3 hit_pos = origin + d * hit.t;
        const float w0 = std::max(0.0f, 1.0f - hit.u - hit.v);
        const glm::vec2 uv =
            (tri.uv0 * w0 + tri.uv1 * hit.u + tri.uv2 * hit.v) * mat.tiling +
            mat.offset;
        const glm::vec3 albedo = glm::min(
            mat.albedo_linear * SampleImageLinear(mat.albedo_tex, uv) * 1.15f,
            glm::vec3(0.88f));

        glm::vec3 prev_irr(0.0f);
        float prev_sky = 0.0f;
        SampleGridDirectional(bounce_src, hit_pos + n * 0.2f, n, prev_irr,
                              prev_sky);
        // On bounce 2 include sky-lit bounce from open surfaces (e.g. sunlit
        // courtyards and streets bouncing soft sky fill into shadowed arcades
        // and under awnings); on bounce 3 propagate only incremental bounce.
        const glm::vec3 sky_term =
            (b == 2) ? (bounce_sky_irr * prev_sky * 0.80f) : glm::vec3(0.0f);
        const glm::vec3 rad = (albedo / kPi) * (prev_irr + sky_term);

        br += glm::vec4(rad.r, rad.r * d);
        bg += glm::vec4(rad.g, rad.g * d);
        bb += glm::vec4(rad.b, rad.b * d);
      }
      if (used == 0) return;
      const float inv_n = 1.0f / static_cast<float>(used);
      const float scale_l0 = kPi * inv_n;
      const float scale_l1 = (2.0f * kPi) * inv_n;
      bounce_out.sh_r[pi] = glm::vec4(br.x * scale_l0, br.y * scale_l1,
                                      br.z * scale_l1, br.w * scale_l1);
      bounce_out.sh_g[pi] = glm::vec4(bg.x * scale_l0, bg.y * scale_l1,
                                      bg.z * scale_l1, bg.w * scale_l1);
      bounce_out.sh_b[pi] = glm::vec4(bb.x * scale_l0, bb.y * scale_l1,
                                      bb.z * scale_l1, bb.w * scale_l1);
    });

    valid = orig_valid;
    WallSafeDilateAndSmooth(bounce_out, rt, probe_positions, valid, 2, 1);

    for (size_t pi = 0; pi < probe_count; pi++) {
      grid.sh_r[pi] += bounce_out.sh_r[pi];
      grid.sh_g[pi] += bounce_out.sh_g[pi];
      grid.sh_b[pi] += bounce_out.sh_b[pi];
    }
    bounce_src = std::move(bounce_out);
  }

  // Bake compact R8 3D direct-sun air visibility volume for volumetric shafts.
  const uint32_t sun_max =
      std::clamp(settings.max_sun_vol_per_axis, 16u, 128u);
  grid.sun_nx = std::clamp(
      static_cast<uint32_t>(std::lround(extent.x / max_ext * sun_max)), 12u,
      sun_max);
  grid.sun_ny = std::clamp(
      static_cast<uint32_t>(std::lround(extent.y / max_ext * sun_max * 1.4f)),
      12u, std::min(sun_max, 48u));
  grid.sun_nz = std::clamp(
      static_cast<uint32_t>(std::lround(extent.z / max_ext * sun_max)), 12u,
      sun_max);
  const size_t sun_count =
      size_t(grid.sun_nx) * grid.sun_ny * grid.sun_nz;
  grid.sun_volume.assign(sun_count, 255u);
  const glm::vec3 sun_step(
      extent.x / static_cast<float>(std::max(grid.sun_nx, 1u)),
      extent.y / static_cast<float>(std::max(grid.sun_ny, 1u)),
      extent.z / static_cast<float>(std::max(grid.sun_nz, 1u)));

  // 2x2x2 sub-voxel super-sampling produces smooth, anti-aliased shafts
  // through narrow temple windows and colonnade arches.
  ParallelFor(sun_count, [&](size_t si) {
    const uint32_t x = static_cast<uint32_t>(si % grid.sun_nx);
    const uint32_t y = static_cast<uint32_t>((si / grid.sun_nx) % grid.sun_ny);
    const uint32_t z =
        static_cast<uint32_t>(si / (size_t(grid.sun_nx) * grid.sun_ny));
    const glm::vec3 base =
        bmin + glm::vec3(float(x), float(y), float(z)) * sun_step;
    int lit_samples = 0;
    for (int sz = 0; sz < 2; sz++) {
      for (int sy = 0; sy < 2; sy++) {
        for (int sx = 0; sx < 2; sx++) {
          const glm::vec3 sp =
              base + glm::vec3(0.25f + 0.5f * sx, 0.25f + 0.5f * sy,
                               0.25f + 0.5f * sz) *
                         sun_step;
          if (!rt.Occluded(sp, to_sun, 0.02f, ray_max)) {
            lit_samples++;
          }
        }
      }
    }
    grid.sun_volume[si] =
        static_cast<uint8_t>((lit_samples * 255 + 4) / 8);
  });

  // Auto-discover parallax-corrected room reflection probes from the BVH.
  DiscoverAutoReflectionProbes(bake, lighting, grid, rt, probe_positions,
                               orig_valid, probe_clearance,
                               settings.max_auto_probes, grid.auto_probes);

  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  PDebug::info(
      "GI Baker ({}): baked L1 SH {}x{}x{} ({} probes, {} tris, {} rays, {} "
      "bounces) + sunVol {}x{}x{} + {} auto-probes in {:.0f} ms",
      Raytracer::BackendName(), grid.nx, grid.ny, grid.nz, probe_count,
      bake.triangles.size(), ray_count, bounces, grid.sun_nx, grid.sun_ny,
      grid.sun_nz, grid.auto_probes.size(), ms);

  *out = std::move(grid);
  return true;
}

bool SaveGIGrid(const std::string& path, const GIGridData& grid,
                std::string* error) {
  if (!grid.Valid()) {
    if (error) *error = "GI grid is empty";
    return false;
  }
  const size_t n = size_t(grid.nx) * grid.ny * grid.nz;
  const size_t sun_n =
      grid.HasSunVolume() ? grid.sun_volume.size() : size_t(0);
  const uint32_t auto_n = static_cast<uint32_t>(grid.auto_probes.size());
  const size_t header_bytes = sizeof(kGIMagic) + sizeof(uint32_t) * 8 +
                              sizeof(uint64_t) + sizeof(glm::vec3) * 2;
  const size_t sh_bytes = n * sizeof(glm::vec4) * 4;
  const size_t probe_bytes =
      size_t(auto_n) * (sizeof(glm::vec3) * 3 + sizeof(float));

  std::string bytes;
  bytes.resize(header_bytes + sh_bytes + sun_n + probe_bytes);
  char* dst = bytes.data();
  auto put = [&](const void* src, size_t sz) {
    if (sz == 0) return;
    std::memcpy(dst, src, sz);
    dst += sz;
  };
  const uint32_t sun_nx = grid.HasSunVolume() ? grid.sun_nx : 0u;
  const uint32_t sun_ny = grid.HasSunVolume() ? grid.sun_ny : 0u;
  const uint32_t sun_nz = grid.HasSunVolume() ? grid.sun_nz : 0u;
  put(kGIMagic, sizeof(kGIMagic));
  put(&kGIVersion, sizeof(uint32_t));
  put(&grid.nx, sizeof(uint32_t));
  put(&grid.ny, sizeof(uint32_t));
  put(&grid.nz, sizeof(uint32_t));
  put(&sun_nx, sizeof(uint32_t));
  put(&sun_ny, sizeof(uint32_t));
  put(&sun_nz, sizeof(uint32_t));
  put(&auto_n, sizeof(uint32_t));
  put(&grid.scene_hash, sizeof(uint64_t));
  put(&grid.bounds_min, sizeof(glm::vec3));
  put(&grid.bounds_max, sizeof(glm::vec3));
  put(grid.sh_r.data(), n * sizeof(glm::vec4));
  put(grid.sh_g.data(), n * sizeof(glm::vec4));
  put(grid.sh_b.data(), n * sizeof(glm::vec4));
  put(grid.meta.data(), n * sizeof(glm::vec4));
  put(grid.sun_volume.data(), sun_n);
  for (const AutoReflectionProbe& p : grid.auto_probes) {
    put(&p.position, sizeof(glm::vec3));
    put(&p.bounds_min, sizeof(glm::vec3));
    put(&p.bounds_max, sizeof(glm::vec3));
    put(&p.blend_distance, sizeof(float));
  }
  if (!os::WriteFileAtomic(path, bytes)) {
    if (error) *error = "could not write " + path;
    return false;
  }
  return true;
}

bool LoadGIGrid(const std::string& path, GIGridData* out, std::string* error) {
  if (!out) return false;
  const auto bytes = os::ReadBytes(path);
  if (!bytes) {
    if (error) *error = "could not read " + path;
    return false;
  }
  const size_t header_bytes = sizeof(kGIMagic) + sizeof(uint32_t) * 8 +
                              sizeof(uint64_t) + sizeof(glm::vec3) * 2;
  if (bytes->size() < header_bytes) {
    if (error) *error = "GI file truncated";
    return false;
  }
  const uint8_t* src = bytes->data();
  if (std::memcmp(src, kGIMagic, sizeof(kGIMagic)) != 0) {
    if (error) *error = "invalid GI magic";
    return false;
  }
  src += sizeof(kGIMagic);
  auto get = [&](void* dst, size_t sz) {
    if (sz == 0) return;
    std::memcpy(dst, src, sz);
    src += sz;
  };
  uint32_t version = 0;
  get(&version, sizeof(uint32_t));
  if (version != kGIVersion) {
    if (error) *error = "unsupported GI version";
    return false;
  }
  GIGridData g;
  uint32_t auto_n = 0;
  get(&g.nx, sizeof(uint32_t));
  get(&g.ny, sizeof(uint32_t));
  get(&g.nz, sizeof(uint32_t));
  get(&g.sun_nx, sizeof(uint32_t));
  get(&g.sun_ny, sizeof(uint32_t));
  get(&g.sun_nz, sizeof(uint32_t));
  get(&auto_n, sizeof(uint32_t));
  get(&g.scene_hash, sizeof(uint64_t));
  get(&g.bounds_min, sizeof(glm::vec3));
  get(&g.bounds_max, sizeof(glm::vec3));
  if (g.nx == 0 || g.ny == 0 || g.nz == 0 || g.nx > 64 || g.ny > 64 ||
      g.nz > 64 || g.sun_nx > 128 || g.sun_ny > 128 || g.sun_nz > 128 ||
      auto_n > 32) {
    if (error) *error = "invalid GI grid dimensions";
    return false;
  }
  const size_t n = size_t(g.nx) * g.ny * g.nz;
  const size_t sun_n = size_t(g.sun_nx) * g.sun_ny * g.sun_nz;
  const size_t sh_bytes = n * sizeof(glm::vec4) * 4;
  const size_t probe_bytes =
      size_t(auto_n) * (sizeof(glm::vec3) * 3 + sizeof(float));
  if (bytes->size() != header_bytes + sh_bytes + sun_n + probe_bytes) {
    if (error) *error = "GI payload size mismatch";
    return false;
  }
  g.sh_r.resize(n);
  g.sh_g.resize(n);
  g.sh_b.resize(n);
  g.meta.resize(n);
  get(g.sh_r.data(), n * sizeof(glm::vec4));
  get(g.sh_g.data(), n * sizeof(glm::vec4));
  get(g.sh_b.data(), n * sizeof(glm::vec4));
  get(g.meta.data(), n * sizeof(glm::vec4));
  if (sun_n > 0) {
    g.sun_volume.resize(sun_n);
    get(g.sun_volume.data(), sun_n);
  }
  g.auto_probes.resize(auto_n);
  for (uint32_t i = 0; i < auto_n; i++) {
    get(&g.auto_probes[i].position, sizeof(glm::vec3));
    get(&g.auto_probes[i].bounds_min, sizeof(glm::vec3));
    get(&g.auto_probes[i].bounds_max, sizeof(glm::vec3));
    get(&g.auto_probes[i].blend_distance, sizeof(float));
  }
  *out = std::move(g);
  return true;
}

}  // namespace Mercury
