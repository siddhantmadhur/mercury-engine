// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "lighting/gi_baker.h"

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <limits>
#include <queue>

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
#include "scene/map_scene.h"
#include "scene/scene.h"

namespace Mercury {

namespace {

constexpr float kPi = glm::pi<float>();

// The renderer's units (see bgfx_scene_renderer.cc): an intensity-1 light gives
// 100000 lux, seen at an exposure of 1/38400.
constexpr float kLightScale = 100000.0f / 38400.0f;
constexpr float kRadianceScale = kLightScale / kPi;

constexpr char kGIMagic[4] = {'M', 'G', 'I', '1'};
constexpr uint32_t kGIVersion = 16;

constexpr int kMaxLevels = 6;
constexpr uint32_t kBrickBits = 19;

// The six directions an ambient cube stores.
const glm::vec3 kAxes[6] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                            {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};

uint64_t MixHash(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

uint64_t HashFloat(uint64_t h, float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, sizeof(u));
  return MixHash(h, u);
}

uint64_t HashVec(uint64_t h, const glm::vec3& v) {
  return HashFloat(HashFloat(HashFloat(h, v.x), v.y), v.z);
}

float Luminance(const glm::vec3& c) {
  return glm::dot(c, glm::vec3(0.2126f, 0.7152f, 0.0722f));
}

glm::vec3 SrgbToLinear(const glm::vec3& c) {
  auto ch = [](float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
  };
  return glm::vec3(ch(c.r), ch(c.g), ch(c.b));
}

// Nearest texel, wrapped, as linear RGB and alpha.
glm::vec4 SampleImage(const ImageData* img, const glm::vec2& uv) {
  if (!img || img->width <= 0 || img->height <= 0) return glm::vec4(1.0f);
  const float u = uv.x - std::floor(uv.x);
  const float v = uv.y - std::floor(uv.y);
  const int x = std::clamp(static_cast<int>(u * img->width), 0, img->width - 1);
  const int y =
      std::clamp(static_cast<int>(v * img->height), 0, img->height - 1);
  const size_t at = (size_t(y) * img->width + x) * 4;
  if (at + 3 >= img->pixels.size()) return glm::vec4(1.0f);
  const uint8_t* p = &img->pixels[at];
  static const std::array<float, 256> kLinear = [] {
    std::array<float, 256> t{};
    for (int i = 0; i < 256; ++i) t[i] = SrgbToLinear(glm::vec3(i / 255.0f)).r;
    return t;
  }();
  if (img->srgb) {
    return {kLinear[p[0]], kLinear[p[1]], kLinear[p[2]], p[3] / 255.0f};
  }
  return glm::vec4(p[0], p[1], p[2], p[3]) / 255.0f;
}

struct BakeMaterial {
  glm::vec3 albedo = glm::vec3(0.5f);
  float alpha = 1.0f;
  glm::vec3 emission = glm::vec3(0.0f);
  float metallic = 0.0f;
  glm::vec2 tiling = glm::vec2(1.0f);
  glm::vec2 offset = glm::vec2(0.0f);
  std::shared_ptr<const ImageData> albedo_tex;
  std::shared_ptr<const ImageData> emission_tex;
  std::shared_ptr<const ImageData> orm_tex;
  bool double_sided = false;
  bool masked = false;
};

// PCG32, seeded per probe so that a bake always gives the same result.
struct Random {
  uint64_t state;
  explicit Random(uint64_t seed)
      : state(seed * 6364136223846793005ULL + 1442695040888963407ULL) {
    Next();
  }
  uint32_t Next() {
    const uint64_t old = state;
    state = old * 6364136223846793005ULL + 1442695040888963407ULL;
    const auto x = static_cast<uint32_t>(((old >> 18u) ^ old) >> 27u);
    const auto r = static_cast<uint32_t>(old >> 59u);
    return (x >> r) | (x << ((32u - r) & 31u));
  }
  float Unit() { return static_cast<float>(Next() >> 8) * 0x1p-24f; }
};

struct RayHit {
  float t = -1.0f;  // negative for a miss
  uint32_t tri = 0;
  float u = 0.0f;
  float v = 0.0f;
  bool Hit() const { return t >= 0.0f; }
};

#if defined(MERCURY_HAS_EMBREE) && MERCURY_HAS_EMBREE

class Raytracer {
 public:
  // `positions` has three vertices per triangle and one spare at the end.
  bool Build(const std::vector<glm::vec3>& positions, size_t triangles) {
    device_ = rtcNewDevice(nullptr);
    if (!device_) return false;
    scene_ = rtcNewScene(device_);
    rtcSetSceneBuildQuality(scene_, RTC_BUILD_QUALITY_MEDIUM);
    RTCGeometry geom = rtcNewGeometry(device_, RTC_GEOMETRY_TYPE_TRIANGLE);
    rtcSetSharedGeometryBuffer(geom, RTC_BUFFER_TYPE_VERTEX, 0,
                               RTC_FORMAT_FLOAT3, positions.data(), 0,
                               sizeof(glm::vec3), triangles * 3);
    auto* ib = static_cast<uint32_t*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3, 3 * sizeof(uint32_t),
        triangles));
    if (!ib) {
      rtcReleaseGeometry(geom);
      return false;
    }
    for (size_t i = 0; i < triangles * 3; ++i) ib[i] = static_cast<uint32_t>(i);
    rtcCommitGeometry(geom);
    rtcAttachGeometry(scene_, geom);
    rtcReleaseGeometry(geom);
    rtcCommitScene(scene_);
    return rtcGetDeviceError(device_) == RTC_ERROR_NONE;
  }

  ~Raytracer() {
    if (scene_) rtcReleaseScene(scene_);
    if (device_) rtcReleaseDevice(device_);
  }

  RayHit Intersect(const glm::vec3& o, const glm::vec3& d, float t_near,
                   float t_far) const {
    RTCRayHit rh;
    Fill(rh.ray, o, d, t_near, t_far);
    rh.hit.geomID = RTC_INVALID_GEOMETRY_ID;
    rh.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;
    rtcIntersect1(scene_, &rh);
    RayHit out;
    if (rh.hit.geomID != RTC_INVALID_GEOMETRY_ID) {
      out.t = rh.ray.tfar;
      out.tri = rh.hit.primID;
      out.u = rh.hit.u;
      out.v = rh.hit.v;
    }
    return out;
  }

  bool Occluded(const glm::vec3& o, const glm::vec3& d, float t_near,
                float t_far) const {
    RTCRay r;
    Fill(r, o, d, t_near, t_far);
    rtcOccluded1(scene_, &r);
    return r.tfar < 0.0f;
  }

  static const char* BackendName() { return "Intel Embree 4"; }

 private:
  static void Fill(RTCRay& r, const glm::vec3& o, const glm::vec3& d,
                   float t_near, float t_far) {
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
  }

  RTCDevice device_ = nullptr;
  RTCScene scene_ = nullptr;
};

#else

class Raytracer {
 public:
  bool Build(const std::vector<glm::vec3>& positions, size_t triangles) {
    positions_ = &positions;
    auto f3 = [](const glm::vec3& v) { return JPH::Float3(v.x, v.y, v.z); };
    JPH::TriangleList list;
    list.reserve(triangles);
    for (size_t i = 0; i < triangles; ++i) {
      list.emplace_back(f3(positions[i * 3]), f3(positions[i * 3 + 1]),
                        f3(positions[i * 3 + 2]), 0u,
                        static_cast<JPH::uint32>(i));
    }
    JPH::MeshShapeSettings settings(list);
    settings.mPerTriangleUserData = true;
    auto result = settings.Create();
    if (result.HasError()) return false;
    shape_ref_ = result.Get();
    shape_ = static_cast<const JPH::MeshShape*>(shape_ref_.GetPtr());
    return shape_ != nullptr;
  }

  RayHit Intersect(const glm::vec3& o, const glm::vec3& d, float t_near,
                   float t_far) const {
    const glm::vec3 start = o + d * t_near;
    const glm::vec3 delta = d * (t_far - t_near);
    const JPH::RayCast ray(JPH::Vec3(start.x, start.y, start.z),
                           JPH::Vec3(delta.x, delta.y, delta.z));
    JPH::RayCastResult hit;
    RayHit out;
    if (shape_ && shape_->CastRay(ray, JPH::SubShapeIDCreator(), hit)) {
      out.t = t_near + hit.mFraction * (t_far - t_near);
      out.tri = shape_->GetTriangleUserData(hit.mSubShapeID2);
      // Where on the triangle, which Jolt does not say.
      const glm::vec3 a = (*positions_)[out.tri * 3];
      const glm::vec3 e1 = (*positions_)[out.tri * 3 + 1] - a;
      const glm::vec3 e2 = (*positions_)[out.tri * 3 + 2] - a;
      const glm::vec3 p = o + d * out.t - a;
      const float d11 = glm::dot(e1, e1), d12 = glm::dot(e1, e2);
      const float d22 = glm::dot(e2, e2);
      const float p1 = glm::dot(p, e1), p2 = glm::dot(p, e2);
      const float det = d11 * d22 - d12 * d12;
      if (std::abs(det) > 1e-20f) {
        out.u = std::clamp((d22 * p1 - d12 * p2) / det, 0.0f, 1.0f);
        out.v = std::clamp((d11 * p2 - d12 * p1) / det, 0.0f, 1.0f - out.u);
      }
    }
    return out;
  }

  bool Occluded(const glm::vec3& o, const glm::vec3& d, float t_near,
                float t_far) const {
    return Intersect(o, d, t_near, t_far).Hit();
  }

  static const char* BackendName() { return "JoltPhysics BVH"; }

 private:
  const std::vector<glm::vec3>* positions_ = nullptr;
  JPH::ShapeRefC shape_ref_;
  const JPH::MeshShape* shape_ = nullptr;
};

#endif

// Scripts, animation and physics move things, so what they are attached to, or
// to a parent of, does not belong in a bake.
bool IsStaticForGI(GameScene& game, entt::entity entity,
                   const RenderMesh& mesh) {
  const entt::registry& registry = game.GetRegistry();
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
  if (const auto* map = dynamic_cast<const MapScene*>(&game)) {
    entt::entity at = entity;
    for (int depth = 0; depth < 64 && registry.valid(at); ++depth) {
      if (!map->GetBehaviours(at).empty()) return false;
      const NodeInfo* info = registry.try_get<NodeInfo>(at);
      if (!info) break;
      at = info->parent;
    }
  }
  return true;
}

// What blocks and reflects light. Glass lets it through, and unlit surfaces
// (skydomes, signs, labels) are not part of the lighting.
bool IsSolidForGI(const RenderMaterial& m) {
  return !m.unlit && !m.additive && !m.sdf_text && m.transmission <= 0.0f &&
         (!m.transparent || m.alpha_masked);
}

glm::mat4 WorldMatrix(const Transform& t) {
  return glm::translate(glm::mat4(1.0f), t.GetPosition()) *
         t.GetRotationMatrix() * glm::scale(glm::mat4(1.0f), t.GetScale());
}

// Whether a triangle touches a box given by its center and half size
// (Akenine-Moller 2001).
bool TriangleInBox(const glm::vec3& center, const glm::vec3& half, glm::vec3 a,
                   glm::vec3 b, glm::vec3 c) {
  a -= center;
  b -= center;
  c -= center;
  const glm::vec3 edges[3] = {b - a, c - b, a - c};
  for (const glm::vec3& e : edges) {
    for (int k = 0; k < 3; ++k) {
      glm::vec3 axis(0.0f);
      axis[(k + 1) % 3] = -e[(k + 2) % 3];
      axis[(k + 2) % 3] = e[(k + 1) % 3];
      const float p0 = glm::dot(a, axis), p1 = glm::dot(b, axis);
      const float p2 = glm::dot(c, axis);
      const float r = glm::dot(half, glm::abs(axis));
      if (std::min({p0, p1, p2}) > r || std::max({p0, p1, p2}) < -r) {
        return false;
      }
    }
  }
  const glm::vec3 n = glm::cross(edges[0], edges[1]);
  return std::abs(glm::dot(n, a)) <= glm::dot(half, glm::abs(n));
}

// Points spread evenly over a sphere.
std::vector<glm::vec3> FibonacciSphere(uint32_t count) {
  std::vector<glm::vec3> dirs(count);
  const float golden_angle = kPi * (3.0f - std::sqrt(5.0f));
  for (uint32_t i = 0; i < count; ++i) {
    const float y = 1.0f - 2.0f * (static_cast<float>(i) + 0.5f) / count;
    const float r = std::sqrt(std::max(0.0f, 1.0f - y * y));
    const float a = golden_angle * static_cast<float>(i);
    dirs[i] = glm::vec3(std::cos(a) * r, y, std::sin(a) * r);
  }
  return dirs;
}

glm::mat3 RandomRotation(Random& rng) {
  const float u = rng.Unit(), v = rng.Unit() * 2.0f * kPi;
  const float w = rng.Unit() * 2.0f * kPi;
  const glm::quat q(std::sqrt(u) * std::cos(w), std::sqrt(1 - u) * std::sin(v),
                    std::sqrt(1 - u) * std::cos(v), std::sqrt(u) * std::sin(w));
  return glm::mat3_cast(glm::normalize(q));
}

uint32_t PackCell(uint32_t brick, uint32_t level, uint32_t r0, uint32_t r1) {
  return brick | (level << kBrickBits) | (r0 << 22) | (r1 << 27);
}
uint32_t CellBrick(uint32_t cell) { return cell & ((1u << kBrickBits) - 1u); }
int CellLevel(uint32_t cell) { return int((cell >> kBrickBits) & 7u); }

// A point's brick and where in it the point lies (0 to 3 probes).
struct BrickSample {
  uint32_t brick = 0;
  glm::vec3 at = glm::vec3(0.0f);
};
BrickSample LocateBrick(const GIVolumeData& v, const glm::vec3& position) {
  const glm::vec3 f = glm::clamp((position - v.origin) / v.CellSize(),
                                 glm::vec3(0.0f), glm::vec3(v.cells) - 1e-3f);
  const glm::ivec3 c(f);
  const uint32_t cell =
      v.index[(size_t(c.z) * v.cells.y + c.y) * v.cells.x + c.x];
  const int size = 1 << CellLevel(cell);
  const glm::vec3 base((c / size) * size);
  return {CellBrick(cell), (f - base) * (3.0f / size)};
}

// Calls fn(probe within the brick, weight) for the eight probes around a point.
template <typename Fn>
void ForCorners(const glm::vec3& at, Fn&& fn) {
  const glm::ivec3 lo = glm::clamp(glm::ivec3(at), 0, 2);
  const glm::vec3 f = glm::clamp(at - glm::vec3(lo), 0.0f, 1.0f);
  for (int i = 0; i < 8; ++i) {
    const glm::ivec3 o(i & 1, (i >> 1) & 1, i >> 2);
    const glm::vec3 w = glm::mix(1.0f - f, f, glm::vec3(o));
    const glm::ivec3 p = lo + o;
    fn((p.z * 4 + p.y) * 4 + p.x, w.x * w.y * w.z);
  }
}

using ProbeLight = std::array<glm::vec4, 6>;

}  // namespace

// ---------------------------------------------------------------------------
// GIVolumeData / GISky
// ---------------------------------------------------------------------------

bool GIVolumeData::Valid() const {
  if (cells.x <= 0 || cells.y <= 0 || cells.z <= 0 || brick_count == 0 ||
      spacing <= 0.0f || brick_count >= (1u << kBrickBits)) {
    return false;
  }
  return index.size() == size_t(cells.x) * cells.y * cells.z &&
         texels.size() == size_t(brick_count) * kBrickProbes * 6 * 4;
}

glm::vec4 GIVolumeData::Sample(const glm::vec3& position,
                               const glm::vec3& normal) const {
  const BrickSample s = LocateBrick(*this, position);
  glm::vec4 sum(0.0f);
  ForCorners(s.at, [&](int probe, float w) {
    for (int axis = 0; axis < 3; ++axis) {
      const int face = axis * 2 + (normal[axis] < 0.0f ? 1 : 0);
      const uint16_t* t =
          &texels[((size_t(s.brick) * kBrickProbes + probe) * 6 + face) * 4];
      sum += (w * normal[axis] * normal[axis]) *
             glm::vec4(glm::unpackHalf1x16(t[0]), glm::unpackHalf1x16(t[1]),
                       glm::unpackHalf1x16(t[2]), glm::unpackHalf1x16(t[3]));
    }
  });
  return sum;
}

glm::vec3 GISky::Radiance(const glm::vec3& d) const {
  if (panorama.empty()) {
    return glm::mix(ground, zenith, d.y * 0.5f + 0.5f) * scale;
  }
  const float u = std::atan2(d.z, d.x) / (2.0f * kPi) + 0.5f;
  const float v = std::acos(std::clamp(d.y, -1.0f, 1.0f)) / kPi;
  const float x = u * width - 0.5f;
  const float y = std::clamp(v * height - 0.5f, 0.0f, height - 1.0f);
  const int x0 = static_cast<int>(std::floor(x));
  const int y0 = static_cast<int>(y);
  const int y1 = std::min(y0 + 1, height - 1);
  const float fx = x - x0, fy = y - y0;
  auto at = [&](int px, int py) {
    return panorama[size_t(py) * width + (px % width + width) % width];
  };
  return glm::mix(glm::mix(at(x0, y0), at(x0 + 1, y0), fx),
                  glm::mix(at(x0, y1), at(x0 + 1, y1), fx), fy) *
         scale;
}

// ---------------------------------------------------------------------------
// GIBakeScene
// ---------------------------------------------------------------------------

struct GIBakeScene::Data {
  std::vector<BakeMaterial> materials;
  std::vector<glm::vec3> positions;  // 3 per triangle, and one spare
  std::vector<glm::vec2> uvs;        // 3 per triangle
  std::vector<uint32_t> triangle_materials;
  glm::vec3 bounds_min = glm::vec3(std::numeric_limits<float>::max());
  glm::vec3 bounds_max = glm::vec3(std::numeric_limits<float>::lowest());
  bool any_masked = false;
  SceneLighting lighting;
  GISky sky;
  uint64_t hash = 0;

  size_t Triangles() const { return triangle_materials.size(); }
};

GIBakeScene::GIBakeScene() : data_(std::make_unique<Data>()) {}
GIBakeScene::~GIBakeScene() = default;
GIBakeScene::GIBakeScene(GIBakeScene&&) noexcept = default;
GIBakeScene& GIBakeScene::operator=(GIBakeScene&&) noexcept = default;

size_t GIBakeScene::TriangleCount() const { return data_->Triangles(); }

void GIBakeScene::Relight(const SceneLighting& lights, GISky sky) {
  data_->lighting = lights;
  data_->sky = std::move(sky);
}

GIBakeScene GIBakeScene::Collect(GameScene& game, GISky sky) {
  GIBakeScene scene;
  Data& out = *scene.data_;
  out.lighting = game.GetLighting();
  out.sky = std::move(sky);
  out.hash = ComputeGISceneHash(game);
  auto& registry = game.GetRegistry();
  for (auto [entity, mesh, transform] :
       registry.view<RenderMesh, Transform>().each()) {
    if (!IsStaticForGI(game, entity, mesh)) continue;
    const glm::mat4 world = WorldMatrix(transform);
    const auto base_mat = static_cast<uint32_t>(out.materials.size());
    for (const RenderMaterial& m : mesh.materials) {
      BakeMaterial bm;
      bm.albedo = SrgbToLinear(glm::vec3(m.color));
      bm.alpha = m.color.a;
      bm.emission = glm::max(m.emission, glm::vec3(0.0f)) * kRadianceScale;
      bm.metallic = std::clamp(m.metallic, 0.0f, 1.0f);
      bm.tiling = m.tiling;
      bm.offset = m.offset;
      bm.albedo_tex = m.texture;
      bm.emission_tex = m.emission_texture;
      bm.orm_tex = m.orm_texture;
      bm.double_sided = m.double_sided;
      bm.masked = m.alpha_masked && m.texture;
      out.any_masked |= bm.masked;
      out.materials.push_back(std::move(bm));
    }

    for (const RenderDraw& draw : mesh.draws) {
      if (!draw.visible || !draw.geometry || draw.material < 0 ||
          static_cast<size_t>(draw.material) >= mesh.materials.size() ||
          !IsSolidForGI(mesh.materials[draw.material])) {
        continue;
      }
      const glm::mat4 xform = world * mesh.DrawMatrix(draw, nullptr);
      // A mirrored triangle winds the other way around.
      const bool mirrored = glm::determinant(glm::mat3(xform)) < 0.0f;
      const auto& verts = draw.geometry->vertices;
      const auto& idxs = draw.geometry->indices;
      for (size_t i = 0; i + 2 < idxs.size(); i += 3) {
        uint32_t tri[3] = {idxs[i], idxs[i + 1], idxs[i + 2]};
        if (std::max({tri[0], tri[1], tri[2]}) >= verts.size()) continue;
        if (mirrored) std::swap(tri[1], tri[2]);
        glm::vec3 p[3];
        for (int k = 0; k < 3; ++k) {
          p[k] = glm::vec3(xform * glm::vec4(verts[tri[k]].position, 1.0f));
        }
        const glm::vec3 n = glm::cross(p[1] - p[0], p[2] - p[0]);
        if (!(glm::dot(n, n) > 1e-16f)) continue;
        for (int k = 0; k < 3; ++k) {
          out.positions.push_back(p[k]);
          out.uvs.push_back(verts[tri[k]].uv);
          out.bounds_min = glm::min(out.bounds_min, p[k]);
          out.bounds_max = glm::max(out.bounds_max, p[k]);
        }
        out.triangle_materials.push_back(base_mat +
                                         static_cast<uint32_t>(draw.material));
      }
    }
  }
  out.positions.emplace_back(0.0f);  // ray tracers may read past the last one
  return scene;
}

namespace {

// One bake: rays, probes and the light gathered so far.
class Baker {
 public:
  using Data = GIBakeScene::Data;

  Baker(const Data& scene, const GIBakeSettings& settings,
        const std::atomic<bool>* cancel)
      : s_(scene), cfg_(settings), cancel_(cancel) {}

  bool Run(GIVolumeData& out, std::string* error);

 private:
  struct Surface {
    glm::vec3 position{0.0f};
    glm::vec3 normal{0.0f};  // toward the ray's origin
    glm::vec3 albedo{0.0f};
    glm::vec3 emission{0.0f};
    float t = -1.0f;  // negative for a miss
  };
  struct Probe {
    glm::ivec3 grid{0};    // position in units of the finest spacing
    float reach = 1.0f;    // distance to the next probe, in meters
    bool hanging = false;  // on a larger brick's face, between its probes
    bool solid = false;    // inside something
  };
  struct Node {
    glm::ivec3 cell{0};
    int level = 0;
  };

  bool Cancelled() const { return cancel_ && cancel_->load(); }
  template <typename Fn>
  void Parallel(size_t count, Fn&& fn) {
    // Hand out runs of probes: one at a time costs more than it balances.
    constexpr size_t kRun = 16;
    ParallelFor((count + kRun - 1) / kRun,
                [&](size_t run) {
                  if (Cancelled()) return;
                  const size_t end = std::min(count, (run + 1) * kRun);
                  for (size_t i = run * kRun; i < end; ++i) fn(i);
                },
                cfg_.threads);
  }

  glm::vec3 Normal(uint32_t tri) const {
    const glm::vec3* p = &s_.positions[size_t(tri) * 3];
    return glm::normalize(glm::cross(p[1] - p[0], p[2] - p[0]));
  }
  glm::vec2 Uv(const RayHit& h) const {
    const glm::vec2* uv = &s_.uvs[size_t(h.tri) * 3];
    const BakeMaterial& m = s_.materials[s_.triangle_materials[h.tri]];
    return (uv[0] * (1.0f - h.u - h.v) + uv[1] * h.u + uv[2] * h.v) * m.tiling +
           m.offset;
  }
  const BakeMaterial& Material(uint32_t tri) const {
    return s_.materials[s_.triangle_materials[tri]];
  }
  // Whether a ray came upon the back of a surface that has only a front. Leaves
  // do not count: those are seen from all sides.
  bool ShowsBack(const RayHit& h, const glm::vec3& d) const {
    const BakeMaterial& m = Material(h.tri);
    return !m.double_sided && !m.masked && glm::dot(Normal(h.tri), d) > 0.0f;
  }
  bool SeeThrough(const RayHit& h) const {
    const BakeMaterial& m = Material(h.tri);
    return m.masked &&
           SampleImage(m.albedo_tex.get(), Uv(h)).a * m.alpha < 0.5f;
  }

  // The nearest hit, looking through the holes of cut-out textures.
  RayHit Cast(const glm::vec3& o, const glm::vec3& d, float t_near,
              float t_far) const {
    for (int layer = 0; layer < 12; ++layer) {
      const RayHit h = rt_.Intersect(o, d, t_near, t_far);
      if (!h.Hit() || !s_.any_masked || !SeeThrough(h)) return h;
      t_near = h.t + 1e-3f + h.t * 1e-5f;
    }
    return {};
  }
  bool Visible(const glm::vec3& a, const glm::vec3& b) const {
    const glm::vec3 d = b - a;
    const float len = glm::length(d);
    if (len < 2e-3f) return true;
    if (!s_.any_masked) return !rt_.Occluded(a, d / len, 1e-3f, len - 1e-3f);
    return !Cast(a, d / len, 1e-3f, len - 1e-3f).Hit();
  }

  Surface Trace(const glm::vec3& o, const glm::vec3& d) const;
  glm::vec3 DirectLight(const glm::vec3& p, const glm::vec3& n,
                        Random& rng) const;
  glm::vec4 Field(const glm::vec3& p, const glm::vec3& n) const;
  // Light arriving along one ray; `sky` is 1 if it comes from outside.
  enum class Part { kDirect, kBounces, kAll };
  glm::vec3 Incoming(const glm::vec3& o, const glm::vec3& d, Part part,
                     Random& rng, float* sky) const;

  void ChooseGrid();
  void MarkGeometry();
  float SkyShare(const Node& node) const;
  void SplitBricks();
  void IndexProbes();
  bool BehindWalls(const glm::vec3& p) const;
  void PlaceFaces(size_t i);
  void GatherProbe(size_t i, bool bounce_only, uint32_t rays,
                   const std::vector<glm::vec3>& dirs, ProbeLight& out) const;
  void FillSolid();
  void Spread(std::vector<uint8_t>& known, int passes);
  void Smooth(std::vector<ProbeLight>& light) const;
  void FillHanging(std::vector<ProbeLight>& light) const;
  void FitSurfaces();
  void PlaceReflections(GIVolumeData& out);

  size_t CellIndex(const glm::ivec3& c) const {
    return (size_t(c.z) * vol_.cells.y + c.y) * vol_.cells.x + c.x;
  }
  glm::vec3 Position(const glm::ivec3& grid) const {
    return vol_.origin + glm::vec3(grid) * vol_.spacing;
  }
  uint64_t Key(const glm::ivec3& g) const {
    return (uint64_t(g.z) << 42) | (uint64_t(g.y) << 21) | uint64_t(g.x);
  }
  int FindProbe(const glm::ivec3& g) const {
    if (g.x < 0 || g.y < 0 || g.z < 0) return -1;
    const uint64_t key = Key(g);
    const auto it = std::lower_bound(keys_.begin(), keys_.end(), key);
    return it != keys_.end() && *it == key ? int(it - keys_.begin()) : -1;
  }
  // The neighbor along an axis, as far away as this probe's spacing.
  int Neighbor(size_t i, int face) const {
    const int step =
        std::max(1, int(std::lround(probes_[i].reach / vol_.spacing)));
    return FindProbe(probes_[i].grid + glm::ivec3(kAxes[face]) * step);
  }

  const Data& s_;
  GIBakeSettings cfg_;
  const std::atomic<bool>* cancel_;
  Raytracer rt_;
  float ray_max_ = 1.0f;
  float eps_ = 1e-3f;
  glm::vec3 sun_{0.0f};
  glm::vec3 to_sun_{0.0f, 1.0f, 0.0f};

  GIVolumeData vol_;  // its index is what Field() looks points up in
  int top_level_ = 0;
  std::array<std::vector<uint8_t>, kMaxLevels> occupied_;  // per level
  std::array<glm::ivec3, kMaxLevels> level_cells_{};
  std::vector<Node> bricks_;
  std::vector<uint64_t> keys_;
  std::vector<Probe> probes_;
  std::vector<uint32_t> brick_probes_;  // kBrickProbes per brick
  // Where each probe's faces gather light from.
  std::vector<std::array<glm::vec3, 6>> face_origins_;
  std::vector<uint8_t> face_moved_;  // bit per face: not at the probe itself
  // Bit per face of a buried probe that looks out from a room next to it; bit 7
  // if there is another room, at `other_room_`.
  std::vector<uint8_t> face_borrowed_;
  std::vector<glm::vec3> other_room_;
  std::vector<uint8_t> links_;  // bit per axis: the way is clear
  std::vector<ProbeLight> light_;
};

Baker::Surface Baker::Trace(const glm::vec3& o, const glm::vec3& d) const {
  Surface out;
  const RayHit h = Cast(o, d, eps_, ray_max_);
  if (!h.Hit()) return out;
  const BakeMaterial& m = Material(h.tri);
  out.t = h.t;
  out.position = o + d * h.t;
  // One-sided surfaces still block light from behind, so shade that side too
  // rather than leave a black patch.
  out.normal = Normal(h.tri);
  if (glm::dot(out.normal, d) > 0.0f) out.normal = -out.normal;
  const glm::vec2 uv = Uv(h);
  const glm::vec3 base =
      m.albedo * glm::vec3(SampleImage(m.albedo_tex.get(), uv));
  // Metal scatters no light, but most of what it reflects off its rough or
  // curved surface ends up spread over the room all the same.
  const float metal =
      m.metallic * (m.orm_tex ? SampleImage(m.orm_tex.get(), uv).b : 1.0f);
  out.albedo = glm::min(base * (1.0f - 0.4f * metal), glm::vec3(0.95f));
  if (m.emission != glm::vec3(0.0f)) {
    out.emission =
        m.emission * glm::vec3(SampleImage(m.emission_tex.get(), uv));
  }
  return out;
}

// Irradiance at a surface from every light, each tested for shadow.
glm::vec3 Baker::DirectLight(const glm::vec3& p, const glm::vec3& n,
                             Random& rng) const {
  glm::vec3 sum(0.0f);
  const float sun_cos = glm::dot(n, to_sun_);
  if (sun_cos > 0.0f && sun_ != glm::vec3(0.0f) &&
      Visible(p, p + to_sun_ * ray_max_)) {
    sum += sun_ * sun_cos;
  }

  // With many lights in reach, trace one picked by its brightness and let it
  // stand for all of them.
  struct Candidate {
    glm::vec3 light;
    glm::vec3 position;
  };
  Candidate picked{};
  float total = 0.0f;
  auto offer = [&](const glm::vec3& light, const glm::vec3& position) {
    const float w = Luminance(light);
    if (!(w > 0.0f)) return;
    total += w;
    if (rng.Unit() * total <= w) picked = {light / w, position};
  };
  for (const PointLightData& l : s_.lighting.point_lights) {
    const glm::vec3 to = l.position - p;
    const float d2 = glm::dot(to, to);
    const float range = std::max(l.range, 0.01f);
    if (d2 >= range * range) continue;
    const float cos = glm::dot(n, to) / std::sqrt(std::max(d2, 1e-6f));
    if (cos <= 0.0f) continue;
    const float f = d2 / (range * range);
    const float window = (1.0f - f * f) * (1.0f - f * f);
    // Right next to a lamp a surface gets brighter without end, and the one ray
    // in a thousand that finds it would leave a blotch.
    offer(l.color * (kLightScale * window * cos / std::max(d2, 0.35f)),
          l.position);
  }
  for (const AreaLightData& l : s_.lighting.area_lights) {
    const glm::vec3 at = l.position + l.right * (rng.Unit() * 2.0f - 1.0f) +
                         l.up * (rng.Unit() * 2.0f - 1.0f);
    const glm::vec3 to = at - p;
    const float d2 = std::max(glm::dot(to, to), 1e-4f);
    const float range = std::max(l.range, 0.01f);
    if (d2 >= range * range) continue;
    const glm::vec3 dir = to / std::sqrt(d2);
    const float cos = glm::dot(n, dir);
    float facing = -glm::dot(l.Normal(), dir);
    if (l.two_sided) facing = std::abs(facing);
    if (cos <= 0.0f || facing <= 0.0f) continue;
    const float area = 4.0f * glm::length(l.right) * glm::length(l.up);
    const float f = d2 / (range * range);
    const float window = (1.0f - f * f) * (1.0f - f * f);
    offer(l.color * (kRadianceScale * window * cos * facing * area /
                     (d2 + area * 0.1f)),
          at);
  }
  if (total > 0.0f && Visible(p, picked.position)) sum += picked.light * total;
  return sum;
}

glm::vec4 Baker::Field(const glm::vec3& p, const glm::vec3& n) const {
  const BrickSample s = LocateBrick(vol_, p);
  glm::vec4 sum(0.0f);
  ForCorners(s.at, [&](int probe, float w) {
    const ProbeLight& l =
        light_[brick_probes_[size_t(s.brick) * GIVolumeData::kBrickProbes +
                             probe]];
    for (int axis = 0; axis < 3; ++axis) {
      sum += l[axis * 2 + (n[axis] < 0.0f ? 1 : 0)] * (w * n[axis] * n[axis]);
    }
  });
  return sum;
}

glm::vec3 Baker::Incoming(const glm::vec3& o, const glm::vec3& d, Part part,
                          Random& rng, float* sky) const {
  const Surface hit = Trace(o, d);
  *sky = hit.t < 0.0f ? 1.0f : 0.0f;
  if (hit.t < 0.0f) {
    return part == Part::kBounces ? glm::vec3(0.0f) : s_.sky.Radiance(d);
  }
  const glm::vec3 p = hit.position + hit.normal * (eps_ * 2.0f + hit.t * 1e-4f);
  glm::vec3 out(0.0f);
  if (part != Part::kDirect) {
    out = hit.albedo *
          glm::vec3(Field(p + hit.normal * (vol_.spacing * 0.25f), hit.normal));
  }
  if (part != Part::kBounces) {
    out += hit.emission + hit.albedo * DirectLight(p, hit.normal, rng) / kPi;
  }
  constexpr float kBrightest = 12.0f;
  return out * std::min(1.0f, kBrightest / std::max(Luminance(out), 1e-4f));
}

// The finest probe spacing the budget allows, and the box it fills.
void Baker::ChooseGrid() {
  const glm::vec3 size = s_.bounds_max - s_.bounds_min;
  const float longest = std::max({size.x, size.y, size.z, 0.1f});
  float spacing = std::clamp(longest / 40.0f, 0.06f, cfg_.min_spacing);
  for (;; spacing *= 1.06f) {
    const float cell = spacing * 3.0f;
    const glm::ivec3 cells =
        glm::ivec3(glm::ceil((size + spacing * 4.0f) / cell));
    const int most = std::max({cells.x, cells.y, cells.z});
    top_level_ = 0;
    while (top_level_ + 1 < kMaxLevels && (4 << top_level_) < most) {
      ++top_level_;
    }
    const int step = 1 << top_level_;
    vol_.cells = (cells + step - 1) / step * step;
    const double count = double(vol_.cells.x) * vol_.cells.y * vol_.cells.z;
    const int widest = std::max({vol_.cells.x, vol_.cells.y, vol_.cells.z});
    if (count <= cfg_.max_cells && widest <= 256) break;
  }
  vol_.spacing = spacing;
  // Centered, then nudged so that probes do not line up with walls and floors
  // placed at round numbers.
  const glm::vec3 spare = glm::vec3(vol_.cells) * (spacing * 3.0f) - size;
  vol_.origin = s_.bounds_min - spare * glm::vec3(0.5f, 0.25f, 0.5f) +
                glm::vec3(0.137f, 0.211f, 0.173f) * spacing;
  eps_ = std::clamp(longest * 1e-5f, 1e-4f, 2e-3f);
  ray_max_ = glm::length(size) * 1.5f + 1.0f;
}

// Which cells hold surfaces, for every level.
void Baker::MarkGeometry() {
  const float cell = vol_.CellSize();
  level_cells_[0] = vol_.cells;
  std::vector<std::atomic<uint8_t>> marks(size_t(vol_.cells.x) * vol_.cells.y *
                                          vol_.cells.z);
  // Surfaces look their light up a little in front of themselves.
  const glm::vec3 half(cell * 0.5f + vol_.spacing * 0.35f);
  Parallel(s_.Triangles(), [&](size_t i) {
    const glm::vec3* p = &s_.positions[i * 3];
    const glm::vec3 lo = glm::min(p[0], glm::min(p[1], p[2]));
    const glm::vec3 hi = glm::max(p[0], glm::max(p[1], p[2]));
    const glm::vec3 pad(vol_.spacing * 0.35f);
    const glm::ivec3 c0 =
        glm::clamp(glm::ivec3(glm::floor((lo - pad - vol_.origin) / cell)),
                   glm::ivec3(0), vol_.cells - 1);
    const glm::ivec3 c1 =
        glm::clamp(glm::ivec3(glm::floor((hi + pad - vol_.origin) / cell)),
                   glm::ivec3(0), vol_.cells - 1);
    const bool small = glm::all(glm::lessThanEqual(c1 - c0, glm::ivec3(1)));
    for (int z = c0.z; z <= c1.z; ++z) {
      for (int y = c0.y; y <= c1.y; ++y) {
        for (int x = c0.x; x <= c1.x; ++x) {
          std::atomic<uint8_t>& mark = marks[CellIndex({x, y, z})];
          if (mark.load(std::memory_order_relaxed)) continue;
          const glm::vec3 center =
              vol_.origin + (glm::vec3(x, y, z) + 0.5f) * cell;
          if (small || TriangleInBox(center, half, p[0], p[1], p[2])) {
            mark.store(1, std::memory_order_relaxed);
          }
        }
      }
    }
  });
  occupied_[0].resize(marks.size());
  for (size_t i = 0; i < marks.size(); ++i) occupied_[0][i] = marks[i].load();
  for (int l = 1; l <= top_level_; ++l) {
    const glm::ivec3 from = level_cells_[l - 1];
    const glm::ivec3 to = from / 2;
    level_cells_[l] = to;
    occupied_[l].assign(size_t(to.x) * to.y * to.z, 0);
    for (int z = 0; z < from.z; ++z) {
      for (int y = 0; y < from.y; ++y) {
        for (int x = 0; x < from.x; ++x) {
          if (occupied_[l - 1][(size_t(z) * from.y + y) * from.x + x]) {
            occupied_[l][(size_t(z / 2) * to.y + y / 2) * to.x + x / 2] = 1;
          }
        }
      }
    }
  }
}

// How much of the sky the surfaces in a brick see, from a few sample points.
float Baker::SkyShare(const Node& node) const {
  static const std::vector<glm::vec3> kDirs = FibonacciSphere(32);
  Random rng(Key(node.cell) * 8 + node.level);
  const int size = 1 << node.level;
  float open = 0.0f;
  float weight = 0.0f;
  int found = 0;
  for (int attempt = 0; attempt < 64 && found < 6; ++attempt) {
    const glm::ivec3 c =
        node.cell +
        glm::ivec3(rng.Unit() * size, rng.Unit() * size, rng.Unit() * size);
    if (!occupied_[0][CellIndex(glm::min(c, vol_.cells - 1))]) continue;
    const glm::vec3 p =
        vol_.origin +
        (glm::vec3(c) + glm::vec3(rng.Unit(), rng.Unit(), rng.Unit())) *
            vol_.CellSize();
    int back = 0;
    float sky = 0.0f, up = 0.0f;
    for (const glm::vec3& d : kDirs) {
      const RayHit h = Cast(p, d, eps_, ray_max_);
      if (h.Hit() && glm::dot(Normal(h.tri), d) > 0.0f &&
          !Material(h.tri).double_sided) {
        ++back;
      }
      if (d.y > 0.0f) {
        up += d.y;
        if (!h.Hit()) sky += d.y;
      }
    }
    if (back > 8) continue;  // inside something
    ++found;
    open += sky / up;
    weight += 1.0f;
  }
  return weight > 0.0f ? open / weight : 1.0f;
}

// Starts from the largest bricks and splits, again and again, the one where
// more detail helps most: enclosed places, whose light varies over meters.
void Baker::SplitBricks() {
  struct Ranked {
    float score;
    Node node;
    bool operator<(const Ranked& o) const { return score < o.score; }
  };
  auto rank = [&](std::vector<Node>& nodes) {
    std::vector<Ranked> out(nodes.size());
    Parallel(nodes.size(), [&](size_t i) {
      const Node& n = nodes[i];
      const glm::ivec3 c = n.cell >> n.level;
      const glm::ivec3 dims = level_cells_[n.level];
      const bool surface =
          occupied_[n.level][(size_t(c.z) * dims.y + c.y) * dims.x + c.x];
      float score = 0.0f;
      if (surface && n.level > 0) {
        const float shut = 1.0f - SkyShare(n);
        score = (0.02f + shut * shut) * float(1 << n.level);
        // Lamps stand where people go, and light changes fast around them.
        const float size = float(1 << n.level) * vol_.CellSize();
        const glm::vec3 center =
            vol_.origin + glm::vec3(n.cell) * vol_.CellSize() + size * 0.5f;
        for (const PointLightData& l : s_.lighting.point_lights) {
          if (glm::distance(center, l.position) < l.range * 0.6f + size) {
            score *= 2.0f;
            break;
          }
        }
      }
      out[i] = {score, n};
    });
    return out;
  };

  std::vector<Node> start;
  const int step = 1 << top_level_;
  for (int z = 0; z < vol_.cells.z; z += step) {
    for (int y = 0; y < vol_.cells.y; y += step) {
      for (int x = 0; x < vol_.cells.x; x += step) {
        start.push_back({{x, y, z}, top_level_});
      }
    }
  }
  std::priority_queue<Ranked> queue;
  for (const Ranked& r : rank(start)) {
    if (r.score > 0.0f) {
      queue.push(r);
    } else {
      bricks_.push_back(r.node);
    }
  }
  while (!queue.empty() && !Cancelled()) {
    // A batch at a time, so that the rays can run on every core.
    const size_t used = bricks_.size() + queue.size();
    if (used + 7 > cfg_.max_bricks) break;
    const size_t batch = std::min({queue.size(), (cfg_.max_bricks - used) / 7,
                                   std::max<size_t>(8, queue.size() / 4)});
    std::vector<Node> children;
    for (size_t i = 0; i < batch; ++i) {
      const Node n = queue.top().node;
      queue.pop();
      const int half = 1 << (n.level - 1);
      for (int k = 0; k < 8; ++k) {
        children.push_back(
            {n.cell + glm::ivec3(k & 1, (k >> 1) & 1, k >> 2) * half,
             n.level - 1});
      }
    }
    for (const Ranked& r : rank(children)) {
      if (r.score > 0.0f) {
        queue.push(r);
      } else {
        bricks_.push_back(r.node);
      }
    }
  }
  for (; !queue.empty(); queue.pop()) bricks_.push_back(queue.top().node);
}

void Baker::IndexProbes() {
  vol_.brick_count = static_cast<uint32_t>(bricks_.size());
  vol_.index.assign(size_t(vol_.cells.x) * vol_.cells.y * vol_.cells.z, 0);
  std::vector<uint64_t> all;
  all.reserve(bricks_.size() * GIVolumeData::kBrickProbes);
  for (uint32_t b = 0; b < bricks_.size(); ++b) {
    const Node& n = bricks_[b];
    const int size = 1 << n.level;
    const uint32_t cell = PackCell(b, n.level, GIVolumeData::kNoReflection,
                                   GIVolumeData::kNoReflection);
    for (int z = 0; z < size; ++z) {
      for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
          vol_.index[CellIndex(n.cell + glm::ivec3(x, y, z))] = cell;
        }
      }
    }
    for (int i = 0; i < GIVolumeData::kBrickProbes; ++i) {
      all.push_back(
          Key(n.cell * 3 + glm::ivec3(i & 3, (i >> 2) & 3, i >> 4) * size));
    }
  }
  keys_ = all;
  std::sort(keys_.begin(), keys_.end());
  keys_.erase(std::unique(keys_.begin(), keys_.end()), keys_.end());

  brick_probes_.resize(all.size());
  Parallel(all.size(), [&](size_t i) {
    brick_probes_[i] = static_cast<uint32_t>(
        std::lower_bound(keys_.begin(), keys_.end(), all[i]) - keys_.begin());
  });

  probes_.resize(keys_.size());
  Parallel(keys_.size(), [&](size_t i) {
    Probe& p = probes_[i];
    const uint64_t k = keys_[i];
    constexpr uint64_t kMask = (1u << 21) - 1u;
    p.grid = glm::ivec3(k & kMask, (k >> 21) & kMask, (k >> 42) & kMask);
    // The bricks that meet here.
    int low = kMaxLevels, high = 0;
    for (int c = 0; c < 8; ++c) {
      const glm::ivec3 o(c & 1, (c >> 1) & 1, c >> 2);
      glm::ivec3 cell = p.grid / 3;
      bool real = true;
      for (int a = 0; a < 3; ++a) {
        if (o[a]) {
          real &= p.grid[a] % 3 == 0;
          cell[a] -= 1;
        }
        real &= cell[a] >= 0 && cell[a] < vol_.cells[a];
      }
      if (!real) continue;
      const int level = CellLevel(vol_.index[CellIndex(cell)]);
      low = std::min(low, level);
      high = std::max(high, level);
    }
    const int lattice = 1 << high;
    p.hanging = p.grid.x % lattice || p.grid.y % lattice || p.grid.z % lattice;
    p.reach = vol_.spacing * float(1 << low);
  });
}

// Whether a point is somewhere nobody can be: inside a wall, or in the void
// around a building made of its inner walls alone. The tell is seeing the backs
// of surfaces.
bool Baker::BehindWalls(const glm::vec3& p) const {
  static const std::vector<glm::vec3> kDirs = FibonacciSphere(48);
  int back = 0;
  for (const glm::vec3& d : kDirs) {
    const RayHit h = Cast(p, d, eps_, ray_max_);
    back += h.Hit() && ShowsBack(h, d);
  }
  return back > 2;
}

// Decides where each face of a probe gathers its light. A face is used by
// surfaces with that normal within `reach`; when the nearest one lies ahead, on
// the far side of a wall, the face has to look out from there.
void Baker::PlaceFaces(size_t i) {
  Probe& probe = probes_[i];
  const glm::vec3 p = Position(probe.grid);
  face_origins_[i].fill(p);
  face_moved_[i] = 0;
  links_[i] = 0;
  if (probe.hanging) return;

  probe.solid = BehindWalls(p);
  for (int f = 0; f < 6 && !probe.solid; ++f) {
    const RayHit h = Cast(p, kAxes[f], eps_, probe.reach * 1.05f);
    probe.solid = h.Hit() && !Material(h.tri).double_sided &&
                  glm::dot(Normal(h.tri), kAxes[f]) > 0.3f;
  }

  const float reach = probe.reach * (probe.solid ? 1.8f : 1.05f);
  float ahead[6], first[6];  // surface facing along the axis; any surface
  for (int f = 0; f < 6; ++f) {
    ahead[f] = first[f] = std::numeric_limits<float>::max();
    float t = eps_;
    for (int layer = 0; layer < 6; ++layer) {
      const RayHit h = Cast(p, kAxes[f], t, reach);
      if (!h.Hit()) break;
      if (layer == 0) first[f] = h.t;
      const float facing = glm::dot(Normal(h.tri), kAxes[f]);
      if (facing > 0.5f || (facing < -0.5f && Material(h.tri).double_sided)) {
        ahead[f] = h.t;
        break;
      }
      t = h.t + eps_;
    }
    if (first[f] > reach && !probe.solid) links_[i] |= 1u << f;
  }
  int nearest = -1, second = -1;
  glm::vec3 far_room(0.0f);
  bool has_far_room = false;
  for (int f = 0; f < 6; ++f) {
    const float behind =
        probe.solid ? std::numeric_limits<float>::max() : first[f ^ 1];
    if (ahead[f] >= behind) continue;
    const glm::vec3 from = p + kAxes[f] * (ahead[f] + eps_ * 4.0f);
    // Two walls back to back: there may be no room on the far side.
    if (BehindWalls(from)) continue;
    if (ahead[f] > probe.reach * 1.05f) {
      // Too far for surfaces there to ask this probe, but a room all the same.
      if (nearest < 0 || ahead[f] < ahead[nearest]) {
        far_room = from + kAxes[f] * (probe.reach * 0.1f);
        has_far_room = nearest < 0;
      }
      continue;
    }
    face_origins_[i][f] = from;
    face_moved_[i] |= 1u << f;
    if (nearest < 0 || ahead[f] < ahead[nearest]) {
      second = nearest;
      nearest = f;
    } else if (second < 0 || ahead[f] < ahead[second]) {
      second = f;
    }
  }
  if (probe.solid && nearest < 0 && has_far_room) {
    face_origins_[i].fill(far_room);
    face_borrowed_[i] = 0x3f;
    face_moved_[i] = 0x3f;
    return;
  }
  if (!probe.solid || nearest < 0) return;
  // The other faces of a buried probe look out from the room next to it, since
  // that is where the surfaces are that ask. Between two rooms, or a room and
  // the open air, both get a say: see GatherProbe.
  const auto beside = [&](int f) {
    const glm::vec3 wall = face_origins_[i][f];
    const RayHit h = Cast(wall, kAxes[f], eps_, probe.reach);
    const float room = h.Hit() ? h.t * 0.4f : probe.reach * 0.35f;
    return wall + kAxes[f] * std::min(room, probe.reach * 0.35f);
  };
  const glm::vec3 near_room = beside(nearest);
  for (int f = 0; f < 6; ++f) {
    if (!(face_moved_[i] & (1u << f))) face_origins_[i][f] = near_room;
  }
  face_borrowed_[i] = static_cast<uint8_t>(~face_moved_[i] & 0x3f);
  if (second >= 0) {
    other_room_[i] = beside(second);
    face_borrowed_[i] |= 0x80;
  }
  face_moved_[i] = 0x3f;
}

void Baker::GatherProbe(size_t i, bool bounce_only, uint32_t rays,
                        const std::vector<glm::vec3>& dirs,
                        ProbeLight& out) const {
  out.fill(glm::vec4(0.0f));
  const Probe& probe = probes_[i];
  if (probe.hanging) return;
  const Part part = bounce_only ? Part::kBounces : Part::kDirect;
  // Every probe throws the same rays and dice. What error is left then changes
  // slowly from probe to probe, where random errors would blotch the walls.
  const glm::mat3 turn = [] {
    Random rng(7);
    return RandomRotation(rng);
  }();
  float sky = 0.0f;

  if (!probe.solid && face_moved_[i] != 0x3f) {
    const glm::vec3 p = Position(probe.grid);
    for (uint32_t r = 0; r < rays; ++r) {
      const glm::vec3 d = turn * dirs[r];
      Random rng(r + 1);
      const glm::vec4 l(Incoming(p, d, part, rng, &sky), sky);
      for (int a = 0; a < 3; ++a) {
        out[a * 2 + (d[a] < 0.0f ? 1 : 0)] += l * std::abs(d[a]);
      }
    }
    // Over pi: 4 pi / rays is the solid angle of one ray.
    for (glm::vec4& face : out) face *= 4.0f / float(rays);
  }
  const uint32_t face_rays = std::max(32u, rays / 4u);
  const auto look = [&](const glm::vec3& from, int f) {
    const glm::vec3 n = kAxes[f];
    const glm::vec3 t = kAxes[(f + 2) % 6], b = kAxes[(f + 4) % 6];
    glm::vec4 sum(0.0f);
    for (uint32_t r = 0; r < face_rays; ++r) {
      // Cosine-weighted, so every ray counts the same.
      const float u = (r + 0.5f) / face_rays;
      const float a = 2.0f * kPi * r * 0.61803399f;
      Random rng(r + 1);
      const float s = std::sqrt(u);
      const glm::vec3 d = t * (s * std::cos(a)) + b * (s * std::sin(a)) +
                          n * std::sqrt(std::max(1.0f - u, 0.0f));
      sum += glm::vec4(Incoming(from, d, part, rng, &sky), sky);
    }
    return sum / float(face_rays);
  };
  for (int f = 0; f < 6; ++f) {
    if (!(face_moved_[i] & (1u << f))) continue;
    out[f] = look(face_origins_[i][f], f);
    // Ledges on both sides of a wall share this face. Let them go with the
    // darker side: a missing gleam goes unnoticed, while a glowing one looks
    // like a crack in the wall.
    if ((face_borrowed_[i] & 0x80) && (face_borrowed_[i] & (1u << f))) {
      const glm::vec4 other = look(other_room_[i], f);
      if (Luminance(glm::vec3(other)) < Luminance(glm::vec3(out[f]))) {
        out[f] = other;
      }
    }
  }
}

// Evens out the noise of neighboring probes that see each other.
void Baker::Smooth(std::vector<ProbeLight>& light) const {
  std::vector<ProbeLight> out = light;
  auto* self = const_cast<Baker*>(this);
  self->Parallel(probes_.size(), [&](size_t i) {
    if (probes_[i].hanging || probes_[i].solid) return;
    int around[6];
    for (int f = 0; f < 6; ++f) {
      around[f] = links_[i] & (1u << f) ? Neighbor(i, f) : -1;
      if (around[f] >= 0 &&
          (probes_[around[f]].hanging || probes_[around[f]].solid)) {
        around[f] = -1;
      }
    }
    for (int f = 0; f < 6; ++f) {
      if (face_moved_[i] & (1u << f)) continue;
      glm::vec4 sum = light[i][f] * 3.0f;
      float weight = 3.0f;
      for (int k = 0; k < 6; ++k) {
        if (around[k] < 0 || (face_moved_[around[k]] & (1u << f))) continue;
        sum += light[around[k]][f];
        weight += 1.0f;
      }
      out[i][f] = sum / weight;
    }
  });
  light.swap(out);
}

// Gives the probes inside walls their light.
void Baker::FillSolid() {
  // Faces deeper inside take the light of the nearest probe that has some.
  std::vector<uint8_t> known(probes_.size());
  for (size_t i = 0; i < probes_.size(); ++i) {
    known[i] = probes_[i].hanging ? 0
               : probes_[i].solid ? face_moved_[i]
                                  : uint8_t{0x3f};
  }
  Spread(known, 4);
}

// Gives faces not `known` the average of the neighbors that are, pass by pass.
void Baker::Spread(std::vector<uint8_t>& known, int passes) {
  for (int pass = 0; pass < passes; ++pass) {
    std::vector<uint8_t> next = known;
    std::vector<ProbeLight> out = light_;
    Parallel(probes_.size(), [&](size_t i) {
      if (probes_[i].hanging || known[i] == 0x3f) return;
      for (int f = 0; f < 6; ++f) {
        if (known[i] & (1u << f)) continue;
        glm::vec4 sum(0.0f);
        float weight = 0.0f;
        for (int k = 0; k < 6; ++k) {
          const int j = Neighbor(i, k);
          if (j < 0 || !(known[j] & (1u << f))) continue;
          sum += light_[j][f];
          weight += 1.0f;
        }
        if (weight > 0.0f) {
          out[i][f] = sum / weight;
          next[i] |= 1u << f;
        }
      }
    });
    light_.swap(out);
    known.swap(next);
  }
}

// Probes on the face of a larger brick get what that brick says there, so that
// the light does not jump at the border.
void Baker::FillHanging(std::vector<ProbeLight>& light) const {
  // A larger brick's own border may hang on a still larger one: those first.
  for (int level = top_level_; level > 0; --level) {
    for (size_t i = 0; i < probes_.size(); ++i) {
      if (!probes_[i].hanging) continue;
      const glm::ivec3 g = probes_[i].grid;
      for (int c = 0; c < 8; ++c) {
        glm::ivec3 cell = g / 3;
        bool real = true;
        for (int a = 0; a < 3; ++a) {
          if ((c >> a) & 1) {
            real &= g[a] % 3 == 0;
            cell[a] -= 1;
          }
          real &= cell[a] >= 0 && cell[a] < vol_.cells[a];
        }
        if (!real) continue;
        const uint32_t packed = vol_.index[CellIndex(cell)];
        if (CellLevel(packed) != level) continue;
        const glm::ivec3 base = (cell >> level) << level;
        const glm::vec3 at = glm::vec3(g - base * 3) / float(1 << level);
        ProbeLight sum;
        sum.fill(glm::vec4(0.0f));
        bool self = false;
        ForCorners(at, [&](int probe, float w) {
          if (w <= 0.0f) return;
          const uint32_t j = brick_probes_[size_t(CellBrick(packed)) *
                                               GIVolumeData::kBrickProbes +
                                           probe];
          self |= j == i;
          for (int f = 0; f < 6; ++f) sum[f] += light[j][f] * w;
        });
        if (!self) light[i] = sum;
        break;
      }
    }
  }
}

// Adjusts the probes until what the shaders read from them agrees with the
// light that really falls on the scene's surfaces, traced at many points.
// Blending probes knows nothing of the walls between them; this is where it
// learns. The two sides of a wall face opposite ways, so they do not fight over
// a probe.
void Baker::FitSurfaces() {
  struct Spot {
    glm::vec3 position;  // where the shaders look the light up
    glm::vec3 normal;
    glm::vec3 up;    // the surface's own normal
    glm::vec3 from;  // where the light is gathered
    glm::vec4 light{0.0f};
    float weight = 1.0f;
    int level = 0;  // of the brick it lies in
    bool tilted = false;
    bool use = false;
  };
  // A few spots per probe spacing, so fewer where bricks are large.
  constexpr size_t kMostSpots = 900000;
  std::vector<Spot> spots;
  Random rng(11);
  const float finest = cfg_.fit_density / (vol_.spacing * vol_.spacing);
  for (size_t t = 0; t < s_.Triangles() && spots.size() < kMostSpots; ++t) {
    const glm::vec3* p = &s_.positions[t * 3];
    const glm::vec3 e1 = p[1] - p[0], e2 = p[2] - p[0];
    const glm::vec3 cross = glm::cross(e1, e2);
    const float twice = glm::length(cross);
    if (!(twice > 0.0f)) continue;
    const glm::vec3 n = cross / twice;
    const float want = 0.5f * twice * finest + rng.Unit();
    const int count = static_cast<int>(std::min(want, 20000.0f));
    for (int k = 0; k < count; ++k) {
      float u = rng.Unit(), v = rng.Unit();
      if (u + v > 1.0f) {
        u = 1.0f - u;
        v = 1.0f - v;
      }
      const glm::vec3 at = p[0] + e1 * u + e2 * v;
      const int level = bricks_[LocateBrick(vol_, at).brick].level;
      if (rng.Unit() * float(1 << (2 * level)) > 1.0f) continue;
      const int sides = Material(static_cast<uint32_t>(t)).double_sided ? 2 : 1;
      for (int side = 0; side < sides; ++side) {
        Spot spot;
        const glm::vec3 up = side ? -n : n;
        // Normal maps tilt what is flat here. Some spots ask for that, if only
        // to say roughly how bright the faces are that a flat wall never reads.
        const glm::vec3 t = glm::normalize(
            glm::cross(up, std::abs(up.y) < 0.9f ? kAxes[2] : kAxes[0]));
        const float turn = rng.Unit() * 2.0f * kPi;
        const float tilt = rng.Unit() < 0.5f ? 0.0f : rng.Unit() * 1.2f;
        spot.normal = glm::normalize(
            up +
            (t * std::cos(turn) + glm::cross(up, t) * std::sin(turn)) * tilt);
        spot.up = up;
        spot.tilted = tilt > 0.0f;
        spot.level = level;
        spot.from = at + up * (eps_ * 8.0f);
        spot.position = at + spot.normal * (vol_.spacing * 0.25f);
        spots.push_back(spot);
      }
    }
  }

  // Small scenes can afford more rays. Every spot turns them its own way: what
  // its few rays miss, those of its neighbors find.
  const double afford =
      0.75 * cfg_.ray_budget / double(std::max<size_t>(spots.size(), 1));
  const std::vector<glm::vec3> dirs = FibonacciSphere(static_cast<uint32_t>(
      std::clamp(afford, double(cfg_.fit_rays), cfg_.fit_rays * 6.0)));
  const uint32_t rays = static_cast<uint32_t>(dirs.size());
  Parallel(spots.size(), [&](size_t i) {
    Spot& spot = spots[i];
    // Gather a little off the surface. Joints and moldings have their own small
    // shade, which the probes are too coarse for and screen-space occlusion
    // adds.
    const float off = vol_.spacing * 0.3f;
    const RayHit roof = Cast(spot.from, spot.up, eps_, off * 2.0f);
    spot.from += spot.up * (roof.Hit() ? roof.t * 0.5f : off);
    glm::vec4 sum(0.0f);
    int back = 0;
    Random own(static_cast<uint32_t>(i) * 2654435761u + 1u);
    const float q1 = own.Unit(), q2 = own.Unit() * 2.0f * kPi,
                q3 = own.Unit() * 2.0f * kPi;
    const glm::mat3 spin = glm::mat3_cast(
        glm::quat(std::sqrt(q1) * std::cos(q3), std::sqrt(1.0f - q1) * std::sin(q2),
                  std::sqrt(1.0f - q1) * std::cos(q2), std::sqrt(q1) * std::sin(q3)));
    for (uint32_t r = 0; r < rays; ++r) {
      // Points of a sphere resting on the surface are cosine-weighted.
      const glm::vec3 toward = spot.normal + spin * dirs[r] * 0.999f;
      const glm::vec3 d = glm::normalize(toward);
      const RayHit h = Cast(spot.from, d, eps_, ray_max_);
      if (h.Hit() && ShowsBack(h, d)) {
        ++back;
        continue;
      }
      Random dice(r + 1);
      float sky = 0.0f;
      sum += glm::vec4(Incoming(spot.from, d, Part::kAll, dice, &sky), sky);
    }
    // Seeing the backs of walls means that nobody sees this side.
    spot.use = back * 32 < static_cast<int>(rays);
    spot.light = sum / float(std::max(1, static_cast<int>(rays) - back));
  });
  const size_t tried = spots.size();
  std::erase_if(spots, [](const Spot& spot) { return !spot.use; });

  // What is left of the noise goes by averaging spots next to each other that
  // face the same way and see each other. Probes are too coarse for anything
  // that this blurs.
  {
    constexpr float kReach = 1.5f;  // in probe spacings
    const auto cell_of = [&](const Spot& spot, const glm::ivec3& step) {
      const float size = vol_.spacing * kReach * float(1 << spot.level);
      const glm::ivec3 c =
          glm::ivec3(glm::floor((spot.from - vol_.origin) / size)) + step;
      uint64_t h = uint64_t(uint32_t(c.x)) * 73856093u;
      h ^= uint64_t(uint32_t(c.y)) * 19349663u;
      h ^= uint64_t(uint32_t(c.z)) * 83492791u;
      return (h ^ (uint64_t(spot.level) << 40)) % (spots.size() + 1);
    };
    std::vector<uint32_t> first(spots.size() + 2), order(spots.size());
    for (const Spot& spot : spots) ++first[cell_of(spot, {}) + 1];
    for (size_t i = 1; i < first.size(); ++i) first[i] += first[i - 1];
    std::vector<uint32_t> next = first;
    for (size_t i = 0; i < spots.size(); ++i) {
      order[next[cell_of(spots[i], {})]++] = static_cast<uint32_t>(i);
    }
    std::vector<glm::vec4> smooth(spots.size());
    Parallel(spots.size(), [&](size_t i) {
      const Spot& spot = spots[i];
      const float reach = vol_.spacing * kReach * float(1 << spot.level);
      glm::vec4 sum = spot.light;
      float total = 1.0f;
      // Different cells may share a bucket; visit each bucket once.
      std::array<size_t, 27> seen;
      size_t seen_count = 0;
      for (int n = 0; n < 27; ++n) {
        const size_t bucket =
            cell_of(spot, glm::ivec3(n % 3, n / 3 % 3, n / 9) - 1);
        if (std::find(seen.begin(), seen.begin() + seen_count, bucket) !=
            seen.begin() + seen_count) {
          continue;
        }
        seen[seen_count++] = bucket;
        for (uint32_t k = first[bucket]; k < first[bucket + 1]; ++k) {
          const Spot& other = spots[order[k]];
          if (order[k] == i || other.level != spot.level) continue;
          const glm::vec3 off = other.from - spot.from;
          const float dist = glm::length(off);
          const float same = glm::dot(other.normal, spot.normal);
          if (dist >= reach || same < 0.9f ||
              std::abs(glm::dot(off, spot.up)) > 0.3f * reach) {
            continue;
          }
          if (dist > eps_ * 4.0f &&
              Cast(spot.from, off / dist, eps_, dist - eps_).Hit()) {
            continue;
          }
          const float near = 1.0f - dist * dist / (reach * reach);
          const float w = near * near * (same - 0.9f) * 10.0f;
          sum += other.light * w;
          total += w;
        }
      }
      smooth[i] = sum / total;
    });
    for (size_t i = 0; i < spots.size(); ++i) {
      Spot& spot = spots[i];
      spot.light = smooth[i];
      // Eyes judge by ratios: what goes unseen in daylight glows in a dark
      // corner. So where a bright and a dim surface share a probe, the dim one
      // wins.
      const float ratio = 0.15f / (Luminance(glm::vec3(spot.light)) + 0.015f);
      spot.weight = std::clamp(ratio * ratio, 0.002f, 8.0f);
    }
  }
  PDebug::info("GI Baker: fitting to {} of {} points", spots.size(), tried);
  // Calls fn(probe, face, weight) for all that the shaders blend for a spot.
  const auto visit = [&](const Spot& spot, auto&& fn) {
    const BrickSample b = LocateBrick(vol_, spot.position);
    const uint32_t* probes =
        &brick_probes_[size_t(b.brick) * GIVolumeData::kBrickProbes];
    const glm::vec3 n2 = spot.normal * spot.normal;
    ForCorners(b.at, [&](int probe, float w) {
      for (int a = 0; a < 3; ++a) {
        fn(probes[probe], a * 2 + (spot.normal[a] < 0.0f ? 1 : 0), w * n2[a]);
      }
    });
  };
  struct Sum {
    glm::vec4 value{0.0f};
    float weight = 0.0f;
  };
  struct Range {
    glm::vec4 low{1e9f};
    glm::vec4 high{0.0f};
  };
  std::vector<std::array<Range, 6>> ranges(light_.size());
  std::vector<std::array<Sum, 6>> sums(light_.size());
  for (const Spot& spot : spots) {
    visit(spot, [&](uint32_t probe, int face, float w) {
      w *= spot.weight;
      sums[probe][face].value += spot.light * w;
      sums[probe][face].weight += w;
      if (w < 0.02f) return;
      Range& range = ranges[probe][face];
      range.low = glm::min(range.low, spot.light);
      range.high = glm::max(range.high, spot.light);
    });
  }
  // Start buried probes from the average of what reads them, and give those
  // that nothing reads the light of their neighbors.
  constexpr float kRead = 0.02f;
  std::vector<uint8_t> known(light_.size());
  for (size_t i = 0; i < light_.size(); ++i) {
    for (int f = 0; f < 6; ++f) {
      const Sum& sum = sums[i][f];
      if (probes_[i].solid && sum.weight > kRead) {
        light_[i][f] = sum.value / sum.weight;
      }
      if (!probes_[i].hanging && (!probes_[i].solid || sum.weight > kRead)) {
        known[i] |= 1u << f;
      }
    }
  }
  Spread(known, 3);

  // Then, over and over, move every face of every probe by the average of what
  // the spots that read it are off by (SIRT). It settles smoothly. `kTrust`
  // keeps faces that hardly matter to any spot near where they started, and
  // none may leave the range of what its spots ask for, or it would ring.
  std::erase_if(spots, [](const Spot& spot) { return spot.tilted; });
  constexpr int kRounds = 16;
  constexpr float kTrust = 0.05f;
  const std::vector<ProbeLight> start = light_;
  for (int round = 0; round < kRounds && !Cancelled(); ++round) {
    for (auto& probe : sums) probe.fill(Sum{});
    for (const Spot& spot : spots) {
      glm::vec4 read(0.0f);
      visit(spot, [&](uint32_t probe, int face, float w) {
        read += light_[probe][face] * w;
      });
      const glm::vec4 off = spot.light - read;
      visit(spot, [&](uint32_t probe, int face, float w) {
        sums[probe][face].value += off * (w * spot.weight);
        sums[probe][face].weight += w * spot.weight;
      });
    }
    Parallel(light_.size(), [&](size_t i) {
      for (int f = 0; f < 6; ++f) {
        const Sum& sum = sums[i][f];
        if (sum.weight <= 0.0f) continue;
        const glm::vec4 pull = (start[i][f] - light_[i][f]) * kTrust;
        const glm::vec4 next =
            light_[i][f] + (sum.value * 1.4f + pull) / (sum.weight + kTrust);
        const Range& range = ranges[i][f];
        light_[i][f] = glm::clamp(next, glm::min(range.low, start[i][f]),
                                  glm::max(range.high, start[i][f]));
      }
    });
    if (round % 8 == 7) FillHanging(light_);
  }
  for (ProbeLight& probe : light_) {
    for (glm::vec4& face : probe) face.a = std::min(face.a, 1.0f);
  }
  FillHanging(light_);
}

// Spreads reflection probes over the enclosed parts of the scene: each new one
// goes where it shows the most of what the others do not.
void Baker::PlaceReflections(GIVolumeData& out) {
  if (cfg_.max_reflections <= 0) return;
  struct Spot {
    glm::vec3 position;
    float weight;
  };
  // Probes in the open with some room around them.
  std::vector<uint32_t> open;
  for (size_t i = 0; i < probes_.size(); ++i) {
    if (!probes_[i].hanging && !probes_[i].solid && face_moved_[i] == 0) {
      open.push_back(static_cast<uint32_t>(i));
    }
  }
  if (open.size() < 8) return;
  Random rng(out.scene_hash | 1);
  std::vector<float> chance(open.size());
  float total = 0.0f;
  for (size_t k = 0; k < open.size(); ++k) {
    const size_t i = open[k];
    const float sky = light_[i][2].a;
    const float volume = probes_[i].reach / vol_.spacing;
    total += std::max(0.0f, 1.0f - sky - 0.1f) * volume * volume * volume;
    chance[k] = total;
  }
  if (total <= 0.0f) return;
  auto draw = [&](size_t count) {
    std::vector<uint32_t> picks;
    for (size_t k = 0; k < count; ++k) {
      const auto it =
          std::lower_bound(chance.begin(), chance.end(), rng.Unit() * total);
      picks.push_back(
          open[std::min<size_t>(it - chance.begin(), open.size() - 1)]);
    }
    return picks;
  };
  std::vector<Spot> targets;
  for (uint32_t i : draw(1500)) {
    targets.push_back({Position(probes_[i].grid), 1.0f - light_[i][2].a});
  }
  const glm::vec3 extent = s_.bounds_max - s_.bounds_min;
  // How far a capture still says something about its surroundings.
  const float range =
      std::clamp(std::max({extent.x, extent.y, extent.z}) * 0.15f, 2.0f, 9.0f);
  const std::vector<uint32_t> picks = draw(400);
  std::vector<Spot> spots(picks.size());
  std::vector<float> seen(picks.size() * targets.size(), 0.0f);
  Parallel(picks.size(), [&](size_t c) {
    const glm::vec3 p = Position(probes_[picks[c]].grid);
    float room = std::numeric_limits<float>::max();
    for (const glm::vec3& a : kAxes) {
      const RayHit h = Cast(p, a, eps_, range);
      room = std::min(room, h.Hit() ? h.t : range);
    }
    spots[c] = {p, std::min(1.0f, 0.25f + room / (range * 0.25f))};
    for (size_t t = 0; t < targets.size(); ++t) {
      const float d = glm::distance(p, targets[t].position);
      if (d < range * 4.0f && Visible(p, targets[t].position)) {
        seen[c * targets.size() + t] =
            std::exp(-d / range) * targets[t].weight * spots[c].weight;
      }
    }
  });
  std::vector<float> best(targets.size(), 0.0f);
  float first_gain = 0.0f;
  const int limit =
      std::min(cfg_.max_reflections, int(GIVolumeData::kNoReflection));
  while (int(out.reflections.size()) < limit && !Cancelled()) {
    float top = 0.0f;
    size_t pick = 0;
    for (size_t c = 0; c < spots.size(); ++c) {
      float gain = 0.0f;
      for (size_t t = 0; t < targets.size(); ++t) {
        gain += std::max(0.0f, seen[c * targets.size() + t] - best[t]);
      }
      if (gain > top) {
        top = gain;
        pick = c;
      }
    }
    if (out.reflections.empty()) first_gain = top;
    if (top <= 0.0f || top < first_gain * 0.04f) break;
    for (size_t t = 0; t < targets.size(); ++t) {
      best[t] = std::max(best[t], seen[pick * targets.size() + t]);
    }
    GIReflectionProbe probe;
    probe.position = spots[pick].position;
    // The box's sides go where most of what that way shows is.
    for (int f = 0; f < 6; ++f) {
      const int axis = f / 2;
      std::vector<float> hits;
      for (int k = 0; k < 96; ++k) {
        const float s = std::sqrt(rng.Unit()) * 0.6f;
        const float a = rng.Unit() * 2.0f * kPi;
        const glm::vec3 d =
            glm::normalize(kAxes[f] + kAxes[(f + 2) % 6] * (s * std::cos(a)) +
                           kAxes[(f + 4) % 6] * (s * std::sin(a)));
        const RayHit h = Cast(probe.position, d, eps_, ray_max_);
        hits.push_back(h.Hit() ? h.t * std::abs(d[axis]) : 60.0f);
      }
      std::nth_element(hits.begin(), hits.begin() + 58, hits.end());
      const float side = std::clamp(hits[58], 0.1f, 60.0f);
      (f & 1 ? probe.box_min : probe.box_max)[axis] =
          probe.position[axis] + (f & 1 ? -side : side);
    }
    for (int f = 0; f < 6; ++f) {
      probe.luminance[f] =
          Luminance(glm::vec3(Field(probe.position, kAxes[f])));
    }
    out.reflections.push_back(probe);
  }

  // Each brick remembers the two that are nearest among those it can see.
  std::vector<uint32_t> choice(bricks_.size());
  Parallel(bricks_.size(), [&](size_t b) {
    std::vector<glm::vec3> points;
    for (int k = 0; k < GIVolumeData::kBrickProbes && points.size() < 12;
         k += 5) {
      const uint32_t i = brick_probes_[b * GIVolumeData::kBrickProbes + k];
      if (probes_[i].hanging) continue;
      if (!probes_[i].solid) {
        points.push_back(Position(probes_[i].grid));
      } else if (face_moved_[i]) {
        for (int f = 0; f < 6; ++f) {
          if (face_moved_[i] & (1u << f)) {
            points.push_back(face_origins_[i][f]);
            break;
          }
        }
      }
    }
    uint32_t ids[2] = {GIVolumeData::kNoReflection,
                       GIVolumeData::kNoReflection};
    float scores[2] = {1e-4f, 1e-4f};
    for (uint32_t r = 0; r < out.reflections.size(); ++r) {
      float score = 0.0f;
      for (const glm::vec3& p : points) {
        const float d = glm::distance(p, out.reflections[r].position);
        if (d < range * 6.0f && Visible(p, out.reflections[r].position)) {
          score += std::exp(-d / range);
        }
      }
      if (score > scores[0]) {
        scores[1] = scores[0];
        ids[1] = ids[0];
        scores[0] = score;
        ids[0] = r;
      } else if (score > scores[1]) {
        scores[1] = score;
        ids[1] = r;
      }
    }
    choice[b] = PackCell(0, 0, ids[0], ids[1]);
  });
  constexpr uint32_t kKeep = (1u << 22) - 1u;
  for (uint32_t& cell : out.index) {
    cell = (cell & kKeep) | choice[CellBrick(cell)];
  }
}

bool Baker::Run(GIVolumeData& out, std::string* error) {
  const auto t0 = std::chrono::steady_clock::now();
  auto seconds = [&t0] {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
        .count();
  };
  if (s_.Triangles() == 0) {
    if (error) *error = "scene has no static lit triangles to bake";
    return false;
  }
  if (!rt_.Build(s_.positions, s_.Triangles())) {
    if (error) *error = "could not build GI raytracing BVH";
    return false;
  }
  const SceneLighting& l = s_.lighting;
  to_sun_ = glm::length(l.direction) < 1e-4f
                ? glm::normalize(glm::vec3(0.4f, 1.0f, 0.6f))
                : -glm::normalize(l.direction);
  sun_ = glm::max(l.color, glm::vec3(0.0f)) * kLightScale;

  ChooseGrid();
  MarkGeometry();
  SplitBricks();
  IndexProbes();
  vol_.scene_hash = s_.hash;
  face_origins_.resize(probes_.size());
  face_moved_.resize(probes_.size());
  face_borrowed_.resize(probes_.size());
  other_room_.resize(probes_.size());
  links_.resize(probes_.size());
  Parallel(probes_.size(), [&](size_t i) { PlaceFaces(i); });
  const double setup = seconds();

  // Everything the probes see lit directly, then bounce after bounce of it.
  // Small scenes have few probes, and can afford more rays for each.
  const double share =
      cfg_.ray_budget / double(std::max<size_t>(probes_.size(), 1));
  const uint32_t rays =
      std::clamp(static_cast<uint32_t>(std::min(share, 4096.0)),
                 cfg_.rays_per_probe, 8192u);
  const std::vector<glm::vec3> dirs = FibonacciSphere(rays);
  light_.resize(probes_.size());
  Parallel(probes_.size(),
           [&](size_t i) { GatherProbe(i, false, rays, dirs, light_[i]); });
  Smooth(light_);
  const std::vector<ProbeLight> direct = light_;
  FillSolid();
  FillHanging(light_);
  const uint32_t bounce_rays = std::max(32u, rays / 3u);
  const std::vector<glm::vec3> bounce_dirs = FibonacciSphere(bounce_rays);
  for (int b = 1; b < cfg_.bounces && !Cancelled(); ++b) {
    std::vector<ProbeLight> next(probes_.size());
    Parallel(probes_.size(), [&](size_t i) {
      GatherProbe(i, true, bounce_rays, bounce_dirs, next[i]);
    });
    Smooth(next);
    Parallel(probes_.size(), [&](size_t i) {
      for (int f = 0; f < 6; ++f) {
        next[i][f] = glm::vec4(glm::vec3(next[i][f]) + glm::vec3(direct[i][f]),
                               direct[i][f].a);
      }
    });
    light_.swap(next);
    FillSolid();
    FillHanging(light_);
  }
  const double gathered = seconds();
  FitSurfaces();
  const double fitted = seconds();
  if (Cancelled()) {
    if (error) *error = "cancelled";
    return false;
  }

  vol_.texels.resize(size_t(vol_.brick_count) * GIVolumeData::kBrickProbes * 6 *
                     4);
  Parallel(brick_probes_.size(), [&](size_t i) {
    const ProbeLight& probe = light_[brick_probes_[i]];
    for (int f = 0; f < 6; ++f) {
      for (int c = 0; c < 4; ++c) {
        vol_.texels[(i * 6 + f) * 4 + c] =
            glm::packHalf1x16(std::clamp(probe[f][c], 0.0f, 60000.0f));
      }
    }
  });
  out = vol_;
  PlaceReflections(out);

  size_t finest = 0;
  for (const Node& n : bricks_) finest += n.level == 0;
  PDebug::info(
      "GI Baker ({}): {} probes {:.2f} m apart or more in {} bricks ({} "
      "finest), {} reflection probes, {} triangles, {} rays, {} bounces in "
      "{:.2f} s (setup {:.2f} s, fit {:.2f} s)",
      Raytracer::BackendName(), probes_.size(), vol_.spacing, bricks_.size(),
      finest, out.reflections.size(), s_.Triangles(), rays, cfg_.bounces,
      seconds(), setup, fitted - gathered);
  return !Cancelled();
}

}  // namespace

bool GIBakeScene::Bake(const GIBakeSettings& settings, GIVolumeData* out,
                       std::string* error,
                       const std::atomic<bool>* cancel) const {
  if (!out) return false;
  Baker baker(*data_, settings, cancel);
  GIVolumeData volume;
  if (!baker.Run(volume, error)) return false;
  *out = std::move(volume);
  return true;
}

uint64_t ComputeGISceneHash(GameScene& scene) {
  uint64_t h = MixHash(1469598103934665603ULL, kGIVersion);
  const SceneLighting& l = scene.GetLighting();
  h = HashVec(h, l.direction);
  h = HashVec(h, l.color);
  h = HashVec(h, l.ambient);
  h = HashVec(h, l.ambient_ground);
  h = HashFloat(h, l.environment_intensity);
  for (const PointLightData& p : l.point_lights) {
    h = HashFloat(HashVec(HashVec(h, p.position), p.color), p.range);
  }
  for (const AreaLightData& a : l.area_lights) {
    h = HashVec(HashVec(HashVec(HashVec(h, a.position), a.right), a.up),
                a.color);
  }
  const RenderSettings settings = scene.GetRenderSettings();
  h = HashFloat(h, settings.skybox_rotation);
  h = MixHash(h, settings.procedural_sky);
  for (const char c : scene.GetSkyboxPath()) h = MixHash(h, uint8_t(c));

  // The registry's order depends on how the map was loaded, so entities are
  // summed rather than chained.
  uint64_t geometry = 0;
  for (auto [entity, mesh, transform] :
       scene.GetRegistry().view<RenderMesh, Transform>().each()) {
    if (!IsStaticForGI(scene, entity, mesh)) continue;
    uint64_t e = 0;
    const glm::mat4 world = WorldMatrix(transform);
    for (int c = 0; c < 4; ++c) e = HashVec(e, glm::vec3(world[c]));
    for (const RenderDraw& d : mesh.draws) {
      if (!d.geometry) continue;
      e = MixHash(e, d.geometry->vertices.size());
      e = MixHash(e, d.geometry->indices.size());
      e = MixHash(e, uint64_t(d.material));
    }
    for (const RenderMaterial& m : mesh.materials) {
      e = HashFloat(HashVec(e, glm::vec3(m.color)), m.color.a);
      e = HashFloat(HashVec(e, m.emission), m.metallic);
      e = MixHash(e, (m.texture ? 1 : 0) | (m.double_sided ? 2 : 0) |
                         (m.alpha_masked ? 4 : 0) | (IsSolidForGI(m) ? 8 : 0));
    }
    geometry += MixHash(e, 0x51ed270b);
  }
  return MixHash(h, geometry);
}

bool BakeSceneGI(GameScene& scene, const GISky& sky,
                 const GIBakeSettings& settings, GIVolumeData* out,
                 std::string* error) {
  return GIBakeScene::Collect(scene, sky).Bake(settings, out, error);
}

// ---------------------------------------------------------------------------
// .mgi files
// ---------------------------------------------------------------------------

namespace {

struct MgiHeader {
  char magic[4];
  uint32_t version;
  uint64_t scene_hash;
  float origin[3];
  float spacing;
  int32_t cells[3];
  uint32_t brick_count;
  uint32_t reflection_count;
  uint32_t reserved;
};
static_assert(sizeof(MgiHeader) == 56);
static_assert(sizeof(GIReflectionProbe) == 60);

constexpr uint64_t kMaxGIBytes = 1ull << 30;

}  // namespace

bool SaveGIVolume(const std::string& path, const GIVolumeData& v,
                  std::string* error) {
  if (!v.Valid()) {
    if (error) *error = "GI volume is empty";
    return false;
  }
  MgiHeader header{};
  std::memcpy(header.magic, kGIMagic, 4);
  header.version = kGIVersion;
  header.scene_hash = v.scene_hash;
  for (int a = 0; a < 3; ++a) {
    header.origin[a] = v.origin[a];
    header.cells[a] = v.cells[a];
  }
  header.spacing = v.spacing;
  header.brick_count = v.brick_count;
  header.reflection_count = static_cast<uint32_t>(v.reflections.size());

  const size_t index_bytes = v.index.size() * sizeof(uint32_t);
  const size_t probe_bytes = v.reflections.size() * sizeof(GIReflectionProbe);
  std::string raw(index_bytes + probe_bytes + v.texels.size() * 2, '\0');
  std::memcpy(raw.data(), v.index.data(), index_bytes);
  if (probe_bytes > 0) {
    std::memcpy(raw.data() + index_bytes, v.reflections.data(), probe_bytes);
  }
  // Channel by channel, low bytes apart from high ones: alike values end up
  // together, which packs far better.
  const size_t count = v.texels.size() / 4;
  char* to = raw.data() + index_bytes + probe_bytes;
  for (int c = 0; c < 4; ++c) {
    for (int byte = 0; byte < 2; ++byte) {
      for (size_t i = 0; i < count; ++i) {
        *to++ = static_cast<char>(v.texels[i * 4 + c] >> (byte * 8));
      }
    }
  }
  std::string file(sizeof(header) + ZSTD_compressBound(raw.size()), '\0');
  std::memcpy(file.data(), &header, sizeof(header));
  const size_t packed =
      ZSTD_compress(file.data() + sizeof(header), file.size() - sizeof(header),
                    raw.data(), raw.size(), 3);
  if (ZSTD_isError(packed)) {
    if (error) *error = "could not compress the GI volume";
    return false;
  }
  file.resize(sizeof(header) + packed);
  if (!os::WriteFileAtomic(path, file)) {
    if (error) *error = "could not write " + path;
    return false;
  }
  return true;
}

bool LoadGIVolume(const std::string& path, GIVolumeData* out,
                  std::string* error) {
  if (!out) return false;
  auto fail = [&](const char* why) {
    if (error) *error = std::string(why) + " in " + path;
    return false;
  };
  const auto bytes = os::ReadBytes(path);
  if (!bytes) {
    if (error) *error = "could not read " + path;
    return false;
  }
  MgiHeader header{};
  if (bytes->size() < sizeof(header)) return fail("no .mgi header");
  std::memcpy(&header, bytes->data(), sizeof(header));
  if (std::memcmp(header.magic, kGIMagic, 4) != 0) {
    return fail("no .mgi header");
  }
  if (header.version != kGIVersion) {
    return fail("GI baked by another engine version");
  }
  GIVolumeData v;
  for (int a = 0; a < 3; ++a) {
    if (header.cells[a] <= 0 || header.cells[a] > 1024) {
      return fail("invalid .mgi dimensions");
    }
    v.origin[a] = header.origin[a];
    v.cells[a] = header.cells[a];
  }
  v.spacing = header.spacing;
  v.brick_count = header.brick_count;
  v.scene_hash = header.scene_hash;
  const uint64_t cells = uint64_t(v.cells.x) * v.cells.y * v.cells.z;
  const uint64_t texels =
      uint64_t(v.brick_count) * GIVolumeData::kBrickProbes * 6 * 4;
  const uint64_t index_bytes = cells * sizeof(uint32_t);
  const uint64_t probe_bytes =
      uint64_t(header.reflection_count) * sizeof(GIReflectionProbe);
  const uint64_t total = index_bytes + probe_bytes + texels * 2;
  if (v.brick_count == 0 || v.brick_count >= (1u << kBrickBits) ||
      header.reflection_count > uint32_t(GIVolumeData::kNoReflection) ||
      !(v.spacing > 0.0f) || total > kMaxGIBytes) {
    return fail("invalid .mgi dimensions");
  }
  std::string raw(total, '\0');
  const size_t got =
      ZSTD_decompress(raw.data(), raw.size(), bytes->data() + sizeof(header),
                      bytes->size() - sizeof(header));
  if (ZSTD_isError(got) || got != total) return fail("damaged .mgi data");

  v.index.resize(cells);
  std::memcpy(v.index.data(), raw.data(), index_bytes);
  for (const uint32_t cell : v.index) {
    if (CellBrick(cell) >= v.brick_count || CellLevel(cell) >= kMaxLevels) {
      return fail("damaged .mgi data");
    }
  }
  v.reflections.resize(header.reflection_count);
  if (probe_bytes > 0) {
    std::memcpy(v.reflections.data(), raw.data() + index_bytes, probe_bytes);
  }
  v.texels.assign(texels, 0);
  const char* from = raw.data() + index_bytes + probe_bytes;
  for (int c = 0; c < 4; ++c) {
    for (int byte = 0; byte < 2; ++byte) {
      for (size_t i = 0; i < texels / 4; ++i) {
        v.texels[i * 4 + c] |= static_cast<uint16_t>(
            uint16_t(static_cast<uint8_t>(*from++)) << (byte * 8));
      }
    }
  }
  *out = std::move(v);
  return true;
}

}  // namespace Mercury
