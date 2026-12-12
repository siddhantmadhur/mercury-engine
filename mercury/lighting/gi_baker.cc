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
// seamlessly with Filament's direct sun and IBL.
constexpr float kSunLuxPerIntensity = 100000.0f;
constexpr float kPointLumensPerIntensity =
    4.0f * glm::pi<float>() * kSunLuxPerIntensity;
constexpr float kLuminancePerIntensity = kSunLuxPerIntensity / glm::pi<float>();
constexpr float kPi = 3.14159265358979323846f;

constexpr char kGIMagic[4] = {'M', 'G', 'I', '1'};
constexpr uint32_t kGIVersion = 3;

uint64_t MixHash(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

uint64_t HashFloat(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, sizeof(u));
  return u;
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

// Trilinearly samples the baked 3D grid at world position `pos` and returns
// indirect bounce irradiance + sky visibility.
void SampleGrid(const GIGridData& grid, const glm::vec3& pos,
                glm::vec3& out_irradiance, float& out_sky_vis) {
  const glm::vec3 size =
      glm::max(grid.bounds_max - grid.bounds_min, glm::vec3(1e-3f));
  const glm::vec3 uvw = glm::clamp((pos - grid.bounds_min) / size,
                                   glm::vec3(0.0f), glm::vec3(1.0f));
  const float fx = uvw.x * static_cast<float>(grid.nx - 1);
  const float fy = uvw.y * static_cast<float>(grid.ny - 1);
  const float fz = uvw.z * static_cast<float>(grid.nz - 1);
  const uint32_t x0 = std::min(grid.nx - 1, static_cast<uint32_t>(fx));
  const uint32_t y0 = std::min(grid.ny - 1, static_cast<uint32_t>(fy));
  const uint32_t z0 = std::min(grid.nz - 1, static_cast<uint32_t>(fz));
  const uint32_t x1 = std::min(grid.nx - 1, x0 + 1);
  const uint32_t y1 = std::min(grid.ny - 1, y0 + 1);
  const uint32_t z1 = std::min(grid.nz - 1, z0 + 1);
  const float tx = fx - static_cast<float>(x0);
  const float ty = fy - static_cast<float>(y0);
  const float tz = fz - static_cast<float>(z0);

  auto idx = [&](uint32_t x, uint32_t y, uint32_t z) {
    return (size_t(z) * grid.ny + y) * grid.nx + x;
  };
  const auto& arr = grid.probes;
  const glm::vec4 c000 = arr[idx(x0, y0, z0)];
  const glm::vec4 c100 = arr[idx(x1, y0, z0)];
  const glm::vec4 c010 = arr[idx(x0, y1, z0)];
  const glm::vec4 c110 = arr[idx(x1, y1, z0)];
  const glm::vec4 c001 = arr[idx(x0, y0, z1)];
  const glm::vec4 c101 = arr[idx(x1, y0, z1)];
  const glm::vec4 c011 = arr[idx(x0, y1, z1)];
  const glm::vec4 c111 = arr[idx(x1, y1, z1)];
  const glm::vec4 c00 = glm::mix(c000, c100, tx);
  const glm::vec4 c10 = glm::mix(c010, c110, tx);
  const glm::vec4 c01 = glm::mix(c001, c101, tx);
  const glm::vec4 c11 = glm::mix(c011, c111, tx);
  const glm::vec4 g =
      glm::mix(glm::mix(c00, c10, ty), glm::mix(c01, c11, ty), tz);
  out_sky_vis = std::clamp(g.a, 0.0f, 1.0f);
  out_irradiance = glm::max(glm::vec3(g), glm::vec3(0.0f));
}

void DilateAndSmooth(GIGridData& grid, std::vector<uint8_t>& valid,
                     int dilate_passes, int smooth_passes) {
  auto idx = [&](int x, int y, int z) {
    return (size_t(z) * grid.ny + y) * grid.nx + x;
  };

  // Fill probes trapped inside walls from nearest valid neighbors.
  for (int pass = 0; pass < dilate_passes; pass++) {
    auto next_valid = valid;
    auto next_probes = grid.probes;
    for (int z = 0; z < static_cast<int>(grid.nz); z++) {
      for (int y = 0; y < static_cast<int>(grid.ny); y++) {
        for (int x = 0; x < static_cast<int>(grid.nx); x++) {
          const size_t i = idx(x, y, z);
          if (valid[i]) continue;
          glm::vec4 sum(0.0f);
          float w_sum = 0.0f;
          for (int dz = -1; dz <= 1; dz++) {
            const int nz = z + dz;
            if (nz < 0 || nz >= static_cast<int>(grid.nz)) continue;
            for (int dy = -1; dy <= 1; dy++) {
              const int ny = y + dy;
              if (ny < 0 || ny >= static_cast<int>(grid.ny)) continue;
              for (int dx = -1; dx <= 1; dx++) {
                const int nx = x + dx;
                if (nx < 0 || nx >= static_cast<int>(grid.nx)) continue;
                const size_t j = idx(nx, ny, nz);
                if (!valid[j]) continue;
                const float w =
                    1.0f / std::sqrt(float(dx * dx + dy * dy + dz * dz));
                sum += grid.probes[j] * w;
                w_sum += w;
              }
            }
          }
          if (w_sum > 0.0f) {
            next_probes[i] = sum / w_sum;
            next_valid[i] = 1;
          }
        }
      }
    }
    grid.probes.swap(next_probes);
    valid.swap(next_valid);
  }

  // Gentle 6-neighbor spatial filter to remove Monte Carlo ray noise while
  // keeping sharp sky-occlusion transitions under awnings and doorways.
  for (int pass = 0; pass < smooth_passes; pass++) {
    auto next_probes = grid.probes;
    static constexpr int kOffsets[6][3] = {
        {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
    };
    for (int z = 0; z < static_cast<int>(grid.nz); z++) {
      for (int y = 0; y < static_cast<int>(grid.ny); y++) {
        for (int x = 0; x < static_cast<int>(grid.nx); x++) {
          const size_t i = idx(x, y, z);
          glm::vec4 sum = grid.probes[i] * 4.0f;
          float w_sum = 4.0f;
          for (const auto& off : kOffsets) {
            const int nx = x + off[0];
            const int ny = y + off[1];
            const int nz = z + off[2];
            if (nx < 0 || nx >= static_cast<int>(grid.nx) || ny < 0 ||
                ny >= static_cast<int>(grid.ny) || nz < 0 ||
                nz >= static_cast<int>(grid.nz)) {
              continue;
            }
            const size_t j = idx(nx, ny, nz);
            if (!valid[j]) continue;
            sum += grid.probes[j];
            w_sum += 1.0f;
          }
          next_probes[i] = sum / w_sum;
        }
      }
    }
    grid.probes.swap(next_probes);
  }
}

}  // namespace

uint64_t ComputeGISceneHash(GameScene& scene) {
  uint64_t h = 1469598103934665603ULL;
  const SceneLighting& l = scene.GetLighting();
  h = MixHash(h, HashFloat(l.direction.x));
  h = MixHash(h, HashFloat(l.direction.y));
  h = MixHash(h, HashFloat(l.direction.z));
  h = MixHash(h, HashFloat(l.color.r));
  h = MixHash(h, HashFloat(l.color.g));
  h = MixHash(h, HashFloat(l.color.b));
  h = MixHash(h, HashFloat(l.ambient.r));
  h = MixHash(h, HashFloat(l.ambient.g));
  h = MixHash(h, HashFloat(l.ambient.b));
  h = MixHash(h, l.point_lights.size());
  h = MixHash(h, l.area_lights.size());
  auto& registry = scene.GetRegistry();
  for (auto [entity, mesh, transform] :
       registry.view<RenderMesh, Transform>().each()) {
    if (!IsStaticForGI(registry, entity, mesh)) continue;
    const glm::vec3 p = transform.GetPosition();
    h = MixHash(h, HashFloat(p.x));
    h = MixHash(h, HashFloat(p.y));
    h = MixHash(h, HashFloat(p.z));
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
  const uint32_t max_p = std::clamp(settings.max_probes_per_axis, 4u, 32u);
  const uint32_t min_p = std::clamp(settings.min_probes_per_axis, 4u, max_p);

  GIGridData grid;
  grid.nx =
      std::clamp(static_cast<uint32_t>(std::lround(extent.x / max_ext * max_p)),
                 min_p, max_p);
  grid.ny = std::clamp(
      static_cast<uint32_t>(std::lround(extent.y / max_ext * max_p * 1.6f)),
      min_p, std::min(max_p, 16u));
  grid.nz =
      std::clamp(static_cast<uint32_t>(std::lround(extent.z / max_ext * max_p)),
                 min_p, max_p);
  grid.bounds_min = bmin;
  grid.bounds_max = bmax;
  grid.scene_hash = ComputeGISceneHash(scene);

  const size_t probe_count = size_t(grid.nx) * grid.ny * grid.nz;
  grid.probes.assign(probe_count, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));

  const SceneLighting& lighting = scene.GetLighting();
  const glm::vec3 sun_dir = glm::length(lighting.direction) < 1e-4f
                                ? glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f))
                                : glm::normalize(lighting.direction);
  const glm::vec3 to_sun = -sun_dir;
  const glm::vec3 sun_lux =
      glm::max(lighting.color, glm::vec3(0.0f)) * kSunLuxPerIntensity;
  const glm::vec3 sky_irradiance = glm::max(
      glm::max(lighting.ambient, glm::vec3(0.05f)) * kSunLuxPerIntensity *
          0.35f,
      glm::vec3(std::max(lighting.environment_intensity, 0.0f) * 0.45f));

  const uint32_t ray_count = std::clamp(settings.rays_per_probe, 32u, 256u);
  const std::vector<glm::vec3> dirs = BuildFibonacciSphere(ray_count);
  const float ray_max = glm::length(extent) * 1.5f;

  auto probe_pos = [&](size_t idx) -> glm::vec3 {
    const uint32_t x = static_cast<uint32_t>(idx % grid.nx);
    const uint32_t y = static_cast<uint32_t>((idx / grid.nx) % grid.ny);
    const uint32_t z = static_cast<uint32_t>(idx / (size_t(grid.nx) * grid.ny));
    const glm::vec3 frac(grid.nx > 1 ? float(x) / float(grid.nx - 1) : 0.5f,
                         grid.ny > 1 ? float(y) / float(grid.ny - 1) : 0.5f,
                         grid.nz > 1 ? float(z) / float(grid.nz - 1) : 0.5f);
    return bmin + frac * extent;
  };

  auto eval_local_lights = [&](const glm::vec3& p,
                               const glm::vec3& n) -> glm::vec3 {
    glm::vec3 irr(0.0f);
    for (const PointLightData& pl : lighting.point_lights) {
      const glm::vec3 to_l = pl.position - p;
      const float d2 = glm::dot(to_l, to_l);
      const float r = std::max(pl.range, 0.1f);
      if (d2 >= r * r || d2 < 1e-5f) continue;
      const float d = std::sqrt(d2);
      const float ndotl = std::max(0.0f, glm::dot(n, to_l / d));
      if (ndotl <= 0.0f) continue;
      const float window = std::max(0.0f, 1.0f - (d2 / (r * r)));
      const float atten =
          (window * window) / (4.0f * kPi * std::max(d2, 0.04f));
      irr += pl.color * (kPointLumensPerIntensity * atten * ndotl);
    }
    return irr;
  };

  // Pass 1: Sky visibility + 1st-bounce direct sunlight + emissive light spill.
  std::vector<uint8_t> valid(probe_count, 1);
  ParallelFor(probe_count, [&](size_t pi) {
    const glm::vec3 origin = probe_pos(pi);
    glm::vec3 irr(0.0f);
    float upper_weight = 0.0f;
    float sky_weight = 0.0f;
    uint32_t backfaces = 0;
    uint32_t valid_rays = 0;

    for (uint32_t ri = 0; ri < ray_count; ri++) {
      const glm::vec3& d = dirs[ri];
      const RayHit hit = rt.Intersect(origin, d, 0.01f, ray_max);
      if (d.y > 0.02f) {
        upper_weight += d.y;
        if (!hit.hit) sky_weight += d.y;
      }
      if (!hit.hit) {
        valid_rays++;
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
      // Local point lights at hit point.
      if (!lighting.point_lights.empty()) {
        hit_radiance += (albedo / kPi) * eval_local_lights(hit_pos, n);
      }

      // Clamp extreme fireflies from emissive/grazing hits.
      hit_radiance =
          glm::min(hit_radiance, glm::vec3(kSunLuxPerIntensity * 2.0f));
      irr += hit_radiance;
    }

    if (backfaces > (ray_count * 25) / 100 || valid_rays < ray_count / 4) {
      valid[pi] = 0;
      return;
    }

    const float inv_n = 1.0f / static_cast<float>(valid_rays);
    const float sky_vis =
        upper_weight > 1e-4f ? std::clamp(sky_weight / upper_weight, 0.0f, 1.0f)
                             : 1.0f;
    grid.probes[pi] = glm::vec4(irr * (kPi * inv_n), sky_vis);
  });

  DilateAndSmooth(grid, valid, 4, 1);

  // Pass 2+: Multi-bounce indirect GI by sampling the previous pass's 3D grid
  // at each hit point.
  const int bounces = std::clamp(settings.bounces, 1, 3);
  if (bounces >= 2) {
    const GIGridData pass1 = grid;
    const uint32_t bounce_rays = std::min(ray_count, 48u);
    const std::vector<glm::vec3> bdirs = BuildFibonacciSphere(bounce_rays);

    ParallelFor(probe_count, [&](size_t pi) {
      if (!valid[pi]) return;
      const glm::vec3 origin = probe_pos(pi);
      glm::vec3 bounce_sum(0.0f);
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
        const glm::vec3 albedo =
            mat.albedo_linear * SampleImageLinear(mat.albedo_tex, uv);

        glm::vec3 prev_irr(0.0f);
        float prev_sky = 0.0f;
        SampleGrid(pass1, hit_pos + n * 0.25f, prev_irr, prev_sky);
        // Second-bounce radiance from both previous bounce and sky-lit
        // surfaces.
        bounce_sum +=
            (albedo / kPi) * (prev_irr + sky_irradiance * prev_sky * 0.5f);
      }
      if (used == 0) return;
      const float inv_n = 1.0f / static_cast<float>(used);
      grid.probes[pi] += glm::vec4(bounce_sum * (kPi * inv_n), 0.0f);
    });

    DilateAndSmooth(grid, valid, 2, 1);
  }

  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  PDebug::info(
      "GI Baker ({}): baked {}x{}x{} ({} probes, {} tris, {} rays/probe, {} "
      "bounces) in {:.0f} ms",
      Raytracer::BackendName(), grid.nx, grid.ny, grid.nz, probe_count,
      bake.triangles.size(), ray_count, bounces, ms);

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
  const size_t header_bytes = sizeof(kGIMagic) + sizeof(uint32_t) * 4 +
                              sizeof(uint64_t) + sizeof(glm::vec3) * 2;
  const size_t payload_bytes = n * sizeof(glm::vec4);
  std::string bytes;
  bytes.resize(header_bytes + payload_bytes);
  char* dst = bytes.data();
  auto put = [&](const void* src, size_t sz) {
    std::memcpy(dst, src, sz);
    dst += sz;
  };
  put(kGIMagic, sizeof(kGIMagic));
  put(&kGIVersion, sizeof(uint32_t));
  put(&grid.nx, sizeof(uint32_t));
  put(&grid.ny, sizeof(uint32_t));
  put(&grid.nz, sizeof(uint32_t));
  put(&grid.scene_hash, sizeof(uint64_t));
  put(&grid.bounds_min, sizeof(glm::vec3));
  put(&grid.bounds_max, sizeof(glm::vec3));
  put(grid.probes.data(), payload_bytes);
  if (!os::WriteFileAtomic(path, bytes)) {
    if (error) *error = "could not write " + path;
    return false;
  }
  return true;
}

bool LoadGIGrid(const std::string& path, GIGridData* out, std::string* error) {
  if (!out) return false;
  auto bytes = os::ReadBytes(path);
  if (!bytes || bytes->size() < 48) {
    if (error) *error = "could not read " + path;
    return false;
  }
  const uint8_t* p = bytes->data();
  const uint8_t* end = p + bytes->size();
  auto get = [&](void* dst, size_t sz) -> bool {
    if (static_cast<size_t>(end - p) < sz) return false;
    std::memcpy(dst, p, sz);
    p += sz;
    return true;
  };
  char magic[4] = {};
  uint32_t version = 0;
  GIGridData g;
  if (!get(magic, 4) || std::memcmp(magic, kGIMagic, 4) != 0 ||
      !get(&version, sizeof(uint32_t)) || version != kGIVersion ||
      !get(&g.nx, sizeof(uint32_t)) || !get(&g.ny, sizeof(uint32_t)) ||
      !get(&g.nz, sizeof(uint32_t)) || !get(&g.scene_hash, sizeof(uint64_t)) ||
      !get(&g.bounds_min, sizeof(glm::vec3)) ||
      !get(&g.bounds_max, sizeof(glm::vec3))) {
    if (error) *error = "invalid .mgi header in " + path;
    return false;
  }
  if (g.nx == 0 || g.ny == 0 || g.nz == 0 || g.nx > 64 || g.ny > 64 ||
      g.nz > 64) {
    if (error) *error = "invalid .mgi grid dimensions in " + path;
    return false;
  }
  const size_t n = size_t(g.nx) * g.ny * g.nz;
  g.probes.resize(n);
  if (!get(g.probes.data(), n * sizeof(glm::vec4))) {
    if (error) *error = "truncated .mgi payload in " + path;
    return false;
  }
  *out = std::move(g);
  return true;
}

}  // namespace Mercury
