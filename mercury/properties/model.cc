// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "model.h"

#include <assimp/ObjMaterial.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <set>
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/matrix_decompose.hpp>

#include "algorithms/parallel_for.h"
#include "debugger/debugger.h"
#include "meshoptimizer/src/meshoptimizer.h"
#include "model_generated.h"
#include "os/filesystem.h"
#include "project/cooked_asset.h"
#include "properties/model_cache.h"
#include "properties/parallel_obj.h"
#include "properties/texture2d.h"
#include "properties/vfs_io_system.h"
#include "serialization/mtext.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb/stb_image_resize2.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

const mtext::KeySpec kMimportKeys{
    "mimport",
    {"format", "editor_version"},
    {"convention", "scale", "use_file_scale", "max_texture_size"}};
const mtext::KeySpec kMimportMaterialKeys{
    "material",
    {"name"},
    {"color", "emission", "metallic", "smoothness", "transmission", "ior",
     "transmission_color", "thickness", "double_sided"}};

}  // namespace

// ------------------------------------------------------------- ImageData ---

uint64_t ImageData::NextId() {
  static std::atomic<uint64_t> next{1};
  return next++;
}

std::shared_ptr<ImageData> ImageData::FromPixels(int width, int height,
                                                 std::vector<uint8_t> pixels,
                                                 std::string source) {
  auto image = std::make_shared<ImageData>();
  image->width = width;
  image->height = height;
  image->pixels = std::move(pixels);
  image->id = NextId();
  image->source = std::move(source);
  return image;
}

std::shared_ptr<ImageData> ImageData::Load(const std::string& path) {
  int width = 0, height = 0, channels = 0;
  stbi_uc* data = LoadImageFile(path, &width, &height, &channels, 4);
  if (!data) return nullptr;
  std::vector<uint8_t> pixels(data, data + size_t(width) * height * 4);
  stbi_image_free(data);
  return FromPixels(width, height, std::move(pixels), path);
}

std::shared_ptr<ImageData> ImageData::FromMemory(const uint8_t* bytes,
                                                 size_t size,
                                                 std::string source) {
  if (!bytes || size == 0 ||
      size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return nullptr;
  }
  int width = 0, height = 0, channels = 0;
  stbi_uc* data = stbi_load_from_memory(bytes, static_cast<int>(size), &width,
                                        &height, &channels, 4);
  if (!data) return nullptr;
  std::vector<uint8_t> pixels(data, data + size_t(width) * height * 4);
  stbi_image_free(data);
  return FromPixels(width, height, std::move(pixels), std::move(source));
}

// ---------------------------------------------------------- MeshGeometry ---

void MeshGeometry::ComputeBounds() {
  if (vertices.empty()) {
    bounds_min = bounds_max = glm::vec3(0.0f);
    return;
  }
  bounds_min = bounds_max = vertices[0].position;
  for (const auto& v : vertices) {
    bounds_min = glm::min(bounds_min, v.position);
    bounds_max = glm::max(bounds_max, v.position);
  }
}

void MeshGeometry::ComputeTangents() {
  // Per vertex: the surface directions of increasing u and of "up" in the
  // image (decreasing v: row 0 is the top), summed over its triangles.
  std::vector<glm::vec3> along_u(vertices.size(), glm::vec3(0.0f));
  std::vector<glm::vec3> up(vertices.size(), glm::vec3(0.0f));
  for (size_t i = 0; i + 2 < indices.size(); i += 3) {
    const uint32_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
    if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size())
      continue;
    const glm::vec3 e1 = vertices[b].position - vertices[a].position;
    const glm::vec3 e2 = vertices[c].position - vertices[a].position;
    const glm::vec2 d1 = vertices[b].uv - vertices[a].uv;
    const glm::vec2 d2 = vertices[c].uv - vertices[a].uv;
    const float det = d1.x * d2.y - d2.x * d1.y;
    if (std::abs(det) < 1e-12f) continue;
    const float r = 1.0f / det;
    const glm::vec3 t = (e1 * d2.y - e2 * d1.y) * r;
    const glm::vec3 bv = (e2 * d1.x - e1 * d2.x) * r;
    for (uint32_t v : {a, b, c}) {
      along_u[v] += t;
      up[v] -= bv;
    }
  }
  for (size_t v = 0; v < vertices.size(); v++) {
    const glm::vec3 n = vertices[v].normal;
    glm::vec3 t = along_u[v] - n * glm::dot(n, along_u[v]);
    if (glm::dot(t, t) < 1e-20f) {
      // No usable UVs: any direction across the surface.
      t = std::abs(n.x) < 0.9f ? glm::cross(n, glm::vec3(1, 0, 0))
                               : glm::cross(n, glm::vec3(0, 1, 0));
    }
    const float t_len2 = glm::dot(t, t);
    t = t_len2 > 1e-20f ? t / std::sqrt(t_len2) : glm::vec3(1.0f, 0.0f, 0.0f);
    const float w = glm::dot(glm::cross(n, t), up[v]) < 0.0f ? -1.0f : 1.0f;
    vertices[v].tangent = glm::vec4(t, w);
  }
}

void MeshGeometry::BuildClusters() {
  // Big enough that draws stay few, small enough that a view of part of a
  // building skips the rest of it.
  constexpr size_t kClusterTriangles = 2048;
  clusters.clear();
  const size_t triangles = indices.size() / 3;
  // Skinned meshes move away from their bind pose's boxes.
  if (skinned || vertices.empty() || triangles < 2 * kClusterTriangles) return;
  for (uint32_t idx : indices) {
    if (idx >= vertices.size()) return;
  }
  std::vector<uint32_t> sorted(indices.size());
  meshopt_spatialSortTriangles(sorted.data(), indices.data(), indices.size(),
                               &vertices[0].position.x, vertices.size(),
                               sizeof(ModelVertex));
  for (size_t first = 0; first < triangles; first += kClusterTriangles) {
    const size_t count = std::min(kClusterTriangles, triangles - first);
    uint32_t* run = sorted.data() + first * 3;
    // Each cluster's triangles in an order the vertex cache likes.
    meshopt_optimizeVertexCache(run, run, count * 3, vertices.size());
    MeshCluster cluster;
    cluster.first_index = static_cast<uint32_t>(first * 3);
    cluster.index_count = static_cast<uint32_t>(count * 3);
    cluster.bounds_min = cluster.bounds_max = vertices[run[0]].position;
    for (size_t i = 0; i < count * 3; i++) {
      cluster.bounds_min =
          glm::min(cluster.bounds_min, vertices[run[i]].position);
      cluster.bounds_max =
          glm::max(cluster.bounds_max, vertices[run[i]].position);
    }
    clusters.push_back(cluster);
  }
  indices = std::move(sorted);
}

std::shared_ptr<MeshGeometry> MeshGeometry::Create(
    std::vector<ModelVertex> vertices, std::vector<uint32_t> indices) {
  auto geometry = std::make_shared<MeshGeometry>();
  geometry->vertices = std::move(vertices);
  geometry->indices = std::move(indices);
  geometry->id = ImageData::NextId();
  geometry->ComputeBounds();
  return geometry;
}

// ------------------------------------------------------------- ModelNode ---

glm::mat4 ModelNode::LocalMatrix() const {
  return glm::translate(glm::mat4(1.0f), position) * glm::mat4_cast(rotation) *
         glm::scale(glm::mat4(1.0f), scale);
}

// --------------------------------------------------------- AnimationClip ---

namespace {

template <typename T, typename Lerp>
T SampleKeys(const std::vector<float>& times, const std::vector<T>& values,
             float t, Lerp lerp) {
  const size_t n = std::min(times.size(), values.size());
  if (n == 0) return T{};
  if (n == 1 || !std::isfinite(t) || t <= times.front()) return values.front();
  if (t >= times[n - 1]) return values[n - 1];
  auto it = std::upper_bound(times.begin(), times.begin() + n, t);
  const size_t next =
      std::clamp<size_t>(static_cast<size_t>(it - times.begin()), 1, n - 1);
  const size_t prev = next - 1;
  const float span = times[next] - times[prev];
  const float f = (std::isfinite(span) && span > 0.0f)
                      ? std::clamp((t - times[prev]) / span, 0.0f, 1.0f)
                      : 0.0f;
  return lerp(values[prev], values[next], f);
}

}  // namespace

void AnimationClip::Sample(const AnimationChannel& channel, float t,
                           glm::vec3& position, glm::quat& rotation,
                           glm::vec3& scale) const {
  auto lerp3 = [](const glm::vec3& a, const glm::vec3& b, float f) {
    return glm::mix(a, b, f);
  };
  if (!channel.positions.empty()) {
    position = SampleKeys(channel.position_times, channel.positions, t, lerp3);
  }
  if (!channel.rotations.empty()) {
    rotation = SampleKeys(channel.rotation_times, channel.rotations, t,
                          [](const glm::quat& a, const glm::quat& b, float f) {
                            return glm::normalize(glm::slerp(a, b, f));
                          });
  }
  if (!channel.scales.empty()) {
    scale = SampleKeys(channel.scale_times, channel.scales, t, lerp3);
  }
}

// --------------------------------------------------- ModelImportSettings ---

ModelImportSettings ModelImportSettings::ForFile(
    const std::string& model_path, const ModelImportSettings& defaults) {
  ModelImportSettings settings = defaults;
  const std::string sidecar = model_path + ".mimport";
  auto text = os::ReadText(sidecar);
  if (!text) return settings;
  mtext::Document document;
  if (!mtext::Parse(*text, document)) {
    PDebug::warn("Could not parse {}", sidecar);
    return settings;
  }
  for (auto& section : document.sections) {
    const mtext::KeySpec* spec = nullptr;
    if (section.tag == "mimport") {
      spec = &kMimportKeys;
    } else if (section.tag == "material") {
      spec = &kMimportMaterialKeys;
    }
    if (!spec) continue;
    for (const mtext::KeyIssue& issue : mtext::CheckKeys(section, *spec)) {
      PDebug::warn("{}: {}", sidecar, issue.Message());
    }
    mtext::AcceptMisplacedKeys(section, *spec);
  }
  if (auto section = document.Find("mimport")) {
    const std::string convention = section->properties.GetString(
        "convention",
        settings.convention == ModelConvention::kUnity ? "unity" : "native");
    settings.convention = convention == "unity" ? ModelConvention::kUnity
                                                : ModelConvention::kNative;
    settings.scale = static_cast<float>(
        section->properties.GetFloat("scale", settings.scale));
    settings.use_file_scale =
        section->properties.GetBool("use_file_scale", settings.use_file_scale);
    settings.max_texture_size = static_cast<int>(section->properties.GetInt(
        "max_texture_size", settings.max_texture_size));
  }
  for (const mtext::Section* section : document.FindAll("material")) {
    ModelMaterialOverride entry;
    entry.name = section->attributes.GetString("name");
    if (entry.name.empty()) {
      PDebug::warn("{}:{}: [material] needs a name", sidecar, section->line);
      continue;
    }
    const mtext::PropertyList& p = section->properties;
    if (auto v = p.Get("color"); v && v->Get<mtext::Color>()) {
      entry.color = v->Get<mtext::Color>()->rgba;
    }
    if (auto v = p.Get("emission"); v && v->Get<mtext::Color>()) {
      entry.emission = glm::vec3(v->Get<mtext::Color>()->rgba);
    }
    if (p.Has("metallic"))
      entry.metallic = static_cast<float>(p.GetFloat("metallic"));
    if (p.Has("smoothness"))
      entry.smoothness = static_cast<float>(p.GetFloat("smoothness"));
    if (p.Has("transmission")) {
      entry.transmission = static_cast<float>(p.GetFloat("transmission"));
    }
    if (p.Has("ior")) entry.ior = static_cast<float>(p.GetFloat("ior"));
    if (auto v = p.Get("transmission_color"); v && v->Get<mtext::Color>()) {
      entry.transmission_color = glm::vec3(v->Get<mtext::Color>()->rgba);
    }
    if (p.Has("thickness"))
      entry.thickness = static_cast<float>(p.GetFloat("thickness"));
    if (p.Has("double_sided"))
      entry.double_sided = p.GetBool("double_sided", false);
    settings.materials.push_back(std::move(entry));
  }
  return settings;
}

// ----------------------------------------------------------------- Model ---

namespace {

// Linear to sRGB, for colors stored the way ModelMaterial::color expects.
float LinearToSrgb(float c) {
  c = std::clamp(c, 0.0f, 1.0f);
  return c <= 0.0031308f ? c * 12.92f
                         : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

glm::mat4 ToGlm(const aiMatrix4x4& m) {
  // assimp is row-major, glm column-major.
  return glm::transpose(glm::make_mat4(&m.a1));
}

void Decompose(const glm::mat4& m, glm::vec3& position, glm::quat& rotation,
               glm::vec3& scale) {
  glm::vec3 skew;
  glm::vec4 perspective;
  glm::decompose(m, scale, rotation, position, skew, perspective);
  rotation = glm::normalize(rotation);
}

// Rotation by 180 degrees about Y: Unity's left-handed space (X flipped from
// the file) seen in Mercury's right-handed one (Z flipped from Unity).
glm::vec3 FlipPosition(glm::vec3 p) { return {-p.x, p.y, -p.z}; }
glm::quat FlipRotation(glm::quat q) { return glm::quat(q.w, -q.x, q.y, -q.z); }
glm::mat4 FlipMatrix(const glm::mat4& m) {
  const glm::mat4 r =
      glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, -1.0f));
  return r * m * r;
}

std::string Lower(std::string text) {
  for (char& c : text)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

// `dir / file`, matching the name without regard to case when the exact one
// is missing (models made on Windows often spell their textures differently).
// Through os:: so that a shipped game finds them in its .mpack.
fs::path FindInDirectory(const fs::path& dir, const fs::path& file) {
  const fs::path exact = dir / file;
  if (os::Exists(exact)) return exact;
  const std::string wanted = Lower(file.string());
  for (const std::string& name : os::ListDirectory(dir)) {
    if (Lower(name) == wanted) return dir / name;
  }
  return {};
}

// Finds a texture a model refers to, the way Unity's importer searches:
// next to the model, in a "Textures" folder, then in the folders above,
// clamped inside `allowed_root` so embedded references cannot traverse out of
// the project.
std::string FindTexture(const fs::path& model_dir, const std::string& reference,
                        const fs::path& allowed_root) {
  const fs::path root = allowed_root.empty() ? model_dir : allowed_root;
  std::string name = reference;
  std::replace(name.begin(), name.end(), '\\', '/');
  const fs::path file = fs::path(name).filename();
  if (file.empty() || file == "." || file == "..") return "";
  // A relative path as written in the file, confined inside `root`.
  if (!fs::path(name).is_absolute()) {
    const fs::path direct = (model_dir / name).lexically_normal();
    if (os::IsPathContainedIn(direct, root)) {
      if (auto found = FindInDirectory(direct.parent_path(), file);
          !found.empty() && os::IsPathContainedIn(found, root)) {
        return found.string();
      }
    }
  }
  fs::path dir = model_dir;
  for (int depth = 0; depth < 6 && !dir.empty(); depth++) {
    if (!os::IsPathContainedIn(dir, root)) break;
    for (const char* sub : {"", "Textures", "textures", "Texture", "texture"}) {
      const fs::path candidate_dir = (dir / sub).lexically_normal();
      if (!os::IsPathContainedIn(candidate_dir, root)) continue;
      if (auto found = FindInDirectory(candidate_dir, file);
          !found.empty() && os::IsPathContainedIn(found, root)) {
        return found.string();
      }
    }
    if (dir == dir.parent_path()) break;
    dir = dir.parent_path();
  }
  return "";
}

// Scales `image` down (keeping its aspect) so neither side exceeds `max_size`.
std::shared_ptr<ImageData> FitTexture(std::shared_ptr<ImageData> image,
                                      int max_size) {
  if (!image || max_size <= 0 ||
      std::max(image->width, image->height) <= max_size) {
    return image;
  }
  const float factor =
      static_cast<float>(max_size) / std::max(image->width, image->height);
  const int width = std::max(1, static_cast<int>(image->width * factor));
  const int height = std::max(1, static_cast<int>(image->height * factor));
  std::vector<uint8_t> pixels(size_t(width) * height * 4);
  if (image->srgb) {
    stbir_resize_uint8_srgb(image->pixels.data(), image->width, image->height,
                            0, pixels.data(), width, height, 0, STBIR_RGBA);
  } else {
    stbir_resize_uint8_linear(image->pixels.data(), image->width, image->height,
                              0, pixels.data(), width, height, 0, STBIR_RGBA);
  }
  PDebug::log("{}: scaled {}x{} down to {}x{}", image->source, image->width,
              image->height, width, height);
  auto result =
      ImageData::FromPixels(width, height, std::move(pixels), image->source);
  result->srgb = image->srgb;
  return result;
}

// True when the image is already a tangent-space normal map (bluish, with
// x and y centered), rather than a height map.
bool LooksLikeNormalMap(const ImageData& image) {
  const size_t count = size_t(image.width) * image.height;
  if (count == 0) return false;
  const size_t step = std::max<size_t>(1, count / 4096);
  double r = 0.0, g = 0.0, b = 0.0;
  size_t samples = 0;
  for (size_t i = 0; i < count; i += step, samples++) {
    r += image.pixels[i * 4 + 0];
    g += image.pixels[i * 4 + 1];
    b += image.pixels[i * 4 + 2];
  }
  r /= samples * 255.0;
  g /= samples * 255.0;
  b /= samples * 255.0;
  return b > 0.7 && std::abs(r - 0.5) < 0.15 && std::abs(g - 0.5) < 0.15;
}

// Turns a height (bump) map, light = raised, into a tangent-space normal map
// with x along +u and y toward the top of the image.
std::shared_ptr<ImageData> HeightToNormalMap(const ImageData& height,
                                             float strength) {
  const int w = height.width, h = height.height;
  if (w <= 0 || h <= 0 || height.pixels.size() < size_t(w) * size_t(h) * 4) {
    return nullptr;
  }
  std::vector<float> lum(size_t(w) * h);
  for (size_t i = 0; i < lum.size(); i++) {
    lum[i] =
        (0.299f * height.pixels[i * 4 + 0] + 0.587f * height.pixels[i * 4 + 1] +
         0.114f * height.pixels[i * 4 + 2]) /
        255.0f;
  }
  // Textures repeat, so the filter wraps around the edges.
  auto at = [&](int x, int y) {
    return lum[size_t((y + h) % h) * w + (x + w) % w];
  };
  std::vector<uint8_t> pixels(size_t(w) * h * 4);
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      // Sobel; rows grow downward, so "up" is y - 1.
      const float dx =
          (at(x + 1, y - 1) + 2.0f * at(x + 1, y) + at(x + 1, y + 1)) -
          (at(x - 1, y - 1) + 2.0f * at(x - 1, y) + at(x - 1, y + 1));
      const float dy =
          (at(x - 1, y - 1) + 2.0f * at(x, y - 1) + at(x + 1, y - 1)) -
          (at(x - 1, y + 1) + 2.0f * at(x, y + 1) + at(x + 1, y + 1));
      const glm::vec3 n =
          glm::normalize(glm::vec3(-dx * strength, -dy * strength, 1.0f));
      uint8_t* out = &pixels[(size_t(y) * w + x) * 4];
      out[0] = static_cast<uint8_t>(std::lround((n.x * 0.5f + 0.5f) * 255.0f));
      out[1] = static_cast<uint8_t>(std::lround((n.y * 0.5f + 0.5f) * 255.0f));
      out[2] = static_cast<uint8_t>(std::lround((n.z * 0.5f + 0.5f) * 255.0f));
      out[3] = 255;
    }
  }
  auto image = ImageData::FromPixels(w, h, std::move(pixels),
                                     height.source + " (normals)");
  image->srgb = false;
  return image;
}

}  // namespace

std::shared_ptr<Model> Model::Load(const std::string& path,
                                   const ModelImportSettings& settings,
                                   std::string* error,
                                   std::atomic<float>* progress,
                                   std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) {
    if (error) *error = "cancelled";
    return nullptr;
  }
  if (auto cooked = cooked::TryReadCookedBytes(path, "MMDL",
                                               settings.allowed_root)) {
    auto model = LoadCooked(*cooked, error);
    if (model) {
      if (progress) progress->store(1.0f);
      return model;
    }
    return nullptr;
  }
  if (auto cached = ModelCache::Read(path, settings, progress)) return cached;
  auto model = Import(path, settings, error, progress, cancel);
  if (model) ModelCache::Write(*model, path, settings);
  return model;
}

std::shared_ptr<Model> Model::LoadCooked(std::span<const uint8_t> data,
                                         std::string* error) {
  auto fail = [&](std::string msg) -> std::shared_ptr<Model> {
    if (error) *error = std::move(msg);
    return nullptr;
  };
  auto finite = [](float v, float fallback = 0.0f) {
    return std::isfinite(v) ? v : fallback;
  };
  auto to_vec3 = [&](const Mercury::Fbs::Vec3* v,
                     glm::vec3 fallback = glm::vec3(0.0f)) {
    if (!v) return fallback;
    return glm::vec3(finite(v->x()), finite(v->y()), finite(v->z()));
  };
  auto to_quat = [&](const Mercury::Fbs::Quat* q) {
    if (!q) return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
    glm::quat out(finite(q->w(), 1.0f), finite(q->x()), finite(q->y()),
                  finite(q->z()));
    const float len = glm::length(out);
    return len > 1e-6f ? out / len : glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
  };
  auto to_mat4 = [&](const Mercury::Fbs::Mat4* m) {
    glm::mat4 out(1.0f);
    if (!m || !m->m()) return out;
    float* dst = glm::value_ptr(out);
    for (uint16_t k = 0; k < 16; ++k) {
      dst[k] = finite(m->m()->Get(k));
    }
    return out;
  };

  if (data.size() < 8 ||
      !Mercury::Fbs::CookedModelBufferHasIdentifier(data.data())) {
    return fail("invalid cooked model buffer identifier");
  }
  flatbuffers::Verifier verifier(data.data(), data.size());
  if (!Mercury::Fbs::VerifyCookedModelBuffer(verifier)) {
    return fail("corrupted cooked model FlatBuffers payload");
  }
  const auto* fbs = Mercury::Fbs::GetCookedModel(data.data());
  if (!fbs) return fail("empty cooked model root table");
  if (fbs->format_version() > 1) {
    return fail("unsupported cooked model format_version");
  }

  auto model = std::make_shared<Model>();
  model->path_ = cooked::FbsResourcePath(fbs->source());
  model->root_on_object_ = fbs->root_on_object();
  model->bounds_min_ = to_vec3(fbs->bounds_min());
  model->bounds_max_ = to_vec3(fbs->bounds_max());

  // 1. Embedded images.
  std::vector<std::shared_ptr<ImageData>> embedded;
  if (const auto* imgs = fbs->embedded_images()) {
    embedded.reserve(imgs->size());
    constexpr uint32_t kMaxImageSide = 16384;
    for (const auto* ei : *imgs) {
      if (!ei || ei->width() == 0 || ei->height() == 0 ||
          ei->width() > kMaxImageSide || ei->height() > kMaxImageSide) {
        return fail("cooked model has invalid embedded image dimensions");
      }
      const uint64_t expected_bytes =
          static_cast<uint64_t>(ei->width()) * ei->height() * 4ULL;
      const auto* px = ei->pixels();
      if (!px || px->size() < expected_bytes) {
        return fail("cooked model embedded image pixel buffer is truncated");
      }
      std::vector<uint8_t> pixels(px->data(), px->data() + expected_bytes);
      auto img = ImageData::FromPixels(
          static_cast<int>(ei->width()), static_cast<int>(ei->height()),
          std::move(pixels), ei->source() ? ei->source()->str() : std::string{});
      img->srgb = ei->srgb();
      embedded.push_back(std::move(img));
    }
    if (!embedded.empty()) model->embedded_textures_ = true;
  }

  // 2. Node hierarchy (pre-order).
  if (const auto* nodes = fbs->nodes()) {
    model->nodes_.reserve(nodes->size());
    for (size_t i = 0; i < nodes->size(); ++i) {
      const auto* cn = nodes->Get(i);
      if (!cn) return fail("cooked model contains null node");
      const int parent = cn->parent();
      if (parent >= static_cast<int>(i) || parent < -1) {
        return fail("cooked model node has invalid pre-order parent index");
      }
      ModelNode node;
      if (cn->name()) node.name = cn->name()->str();
      node.parent = parent;
      if (const auto* ch = cn->children()) {
        node.children.reserve(ch->size());
        for (int32_t c : *ch) {
          if (c < 0 || static_cast<size_t>(c) >= nodes->size()) {
            return fail("cooked model node child index out of bounds");
          }
          node.children.push_back(c);
        }
      }
      if (const auto* ms = cn->meshes()) {
        node.meshes.reserve(ms->size());
        for (int32_t m : *ms) node.meshes.push_back(m);
      }
      node.position = to_vec3(cn->position());
      node.rotation = to_quat(cn->rotation());
      node.scale = to_vec3(cn->scale(), glm::vec3(1.0f));
      model->nodes_.push_back(std::move(node));
    }
  }

  // 3. Materials.
  auto convert_wrap = [](Mercury::Fbs::TextureWrapMode w) -> int {
    switch (w) {
      case Mercury::Fbs::TextureWrapMode::ClampToEdge:
        return 1;
      case Mercury::Fbs::TextureWrapMode::MirroredRepeat:
        return 2;
      case Mercury::Fbs::TextureWrapMode::Repeat:
      default:
        return 0;
    }
  };
  auto convert_tex_use = [](Mercury::Fbs::ModelTextureUse u) {
    switch (u) {
      case Mercury::Fbs::ModelTextureUse::Data:
        return ModelTextureUse::kData;
      case Mercury::Fbs::ModelTextureUse::Height:
        return ModelTextureUse::kHeight;
      case Mercury::Fbs::ModelTextureUse::Color:
      default:
        return ModelTextureUse::kColor;
    }
  };
  auto resolve_slot = [&](const Mercury::Fbs::CookedTextureSlot* slot,
                          TextureSource& out_src,
                          bool& ok) -> std::shared_ptr<ImageData> {
    if (!slot) return nullptr;
    out_src.reference = cooked::FbsResourcePath(slot->reference());
    out_src.use = convert_tex_use(slot->use_kind());
    out_src.bump_scale = finite(slot->bump_scale(), 1.0f);
    const int32_t idx = slot->embedded_image_idx();
    if (idx >= 0) {
      if (static_cast<size_t>(idx) >= embedded.size()) {
        ok = false;
        return nullptr;
      }
      return embedded[static_cast<size_t>(idx)];
    }
    if (!out_src.reference.empty() && os::Exists(out_src.reference)) {
      if (auto img = ImageData::Load(out_src.reference)) {
        img->srgb = (out_src.use == ModelTextureUse::kColor);
        return img;
      }
    }
    return nullptr;
  };

  if (const auto* mats = fbs->materials()) {
    model->materials_.reserve(mats->size());
    model->material_sources_.reserve(mats->size());
    for (const auto* cm : *mats) {
      if (!cm) return fail("cooked model contains null material");
      ModelMaterial mat;
      MaterialSources srcs;
      if (cm->name()) mat.name = cm->name()->str();
      if (const auto* col = cm->color()) {
        mat.color = glm::vec4(finite(col->r(), 1.0f), finite(col->g(), 1.0f),
                              finite(col->b(), 1.0f), finite(col->a(), 1.0f));
      }
      mat.metallic = finite(cm->metallic(), 0.0f);
      mat.smoothness = finite(cm->smoothness(), 0.5f);
      mat.emission = to_vec3(cm->emission());
      mat.normal_scale = finite(cm->normal_scale(), 1.0f);
      mat.ao_strength = finite(cm->ao_strength(), 1.0f);
      mat.transparent = cm->transparent();
      mat.alpha_masked = cm->alpha_masked();
      mat.double_sided = cm->double_sided();
      mat.transmission = finite(cm->transmission(), 0.0f);
      mat.ior = finite(cm->ior(), 1.5f);
      mat.transmission_color = to_vec3(cm->transmission_color(), glm::vec3(1.0f));
      mat.thickness = finite(cm->thickness(), 0.0f);
      mat.reflectance = finite(cm->reflectance(), 0.5f);
      if (const auto* l = cm->layers()) {
        mat.layers.clear_coat = finite(l->clear_coat());
        mat.layers.clear_coat_roughness =
            finite(l->clear_coat_roughness(), 0.1f);
        mat.layers.anisotropy = finite(l->anisotropy());
        mat.layers.anisotropy_rotation = finite(l->anisotropy_rotation());
        mat.layers.sheen = glm::vec3(finite(l->sheen().x()),
                                     finite(l->sheen().y()),
                                     finite(l->sheen().z()));
        mat.layers.translucency = finite(l->translucency());
      }
      mat.wrap_s = convert_wrap(cm->wrap_s());
      mat.wrap_t = convert_wrap(cm->wrap_t());
      mat.unlit = cm->unlit();
      mat.additive = cm->additive();

      bool slot_ok = true;
      mat.texture = resolve_slot(cm->albedo_tex(), srcs.texture, slot_ok);
      mat.emission_texture =
          resolve_slot(cm->emission_tex(), srcs.emission, slot_ok);
      mat.normal_texture = resolve_slot(cm->normal_tex(), srcs.normal, slot_ok);
      auto opacity_img = resolve_slot(cm->opacity_tex(), srcs.opacity, slot_ok);
      mat.orm_texture = resolve_slot(cm->orm_tex(), srcs.orm, slot_ok);
      if (!slot_ok) {
        return fail("cooked model texture slot references invalid embedded image");
      }
      if (opacity_img) {
        mat.texture = CompositeOpacityMask(mat.texture, opacity_img);
      }
      model->materials_.push_back(std::move(mat));
      model->material_sources_.push_back(std::move(srcs));
    }
  }

  // 4. Meshes & aligned vertex/index blobs.
  const uint8_t* vblob =
      fbs->vertex_blob() ? fbs->vertex_blob()->data() : nullptr;
  const size_t vblob_size =
      fbs->vertex_blob() ? fbs->vertex_blob()->size() : 0;
  const uint8_t* iblob =
      fbs->index_blob() ? fbs->index_blob()->data() : nullptr;
  const size_t iblob_size = fbs->index_blob() ? fbs->index_blob()->size() : 0;

  if (const auto* meshes = fbs->meshes()) {
    model->meshes_.reserve(meshes->size());
    for (const auto* cm : *meshes) {
      if (!cm) return fail("cooked model contains null mesh");
      if (cm->vertex_format() != Mercury::Fbs::VertexFormat::ModelVertex96 ||
          cm->vertex_stride() != sizeof(ModelVertex)) {
        return fail("cooked model uses unsupported vertex format or stride");
      }
      if (cm->node() < -1 ||
          (cm->node() >= 0 &&
           static_cast<size_t>(cm->node()) >= model->nodes_.size())) {
        return fail("cooked model mesh node index out of bounds");
      }
      if (!model->materials_.empty() &&
          (cm->material() < 0 ||
           static_cast<size_t>(cm->material()) >= model->materials_.size())) {
        return fail("cooked model mesh material index out of bounds");
      }

      const uint64_t v_bytes =
          static_cast<uint64_t>(cm->vertex_count()) * sizeof(ModelVertex);
      if (cm->vertex_offset() > vblob_size ||
          v_bytes > vblob_size - cm->vertex_offset()) {
        return fail("cooked model mesh vertex slice out of bounds");
      }

      const size_t idx_elem_size =
          cm->index_format() == Mercury::Fbs::IndexFormat::Uint16
              ? sizeof(uint16_t)
              : sizeof(uint32_t);
      const uint64_t i_bytes =
          static_cast<uint64_t>(cm->index_count()) * idx_elem_size;
      if (cm->index_offset() > iblob_size ||
          i_bytes > iblob_size - cm->index_offset()) {
        return fail("cooked model mesh index slice out of bounds");
      }

      auto geo = std::make_shared<MeshGeometry>();
      geo->id = ImageData::NextId();
      geo->vertices.resize(cm->vertex_count());
      if (v_bytes > 0) {
        std::memcpy(geo->vertices.data(), vblob + cm->vertex_offset(),
                    static_cast<size_t>(v_bytes));
      }
      geo->indices.resize(cm->index_count());
      if (cm->index_count() > 0) {
        if (cm->index_format() == Mercury::Fbs::IndexFormat::Uint16) {
          const uint8_t* src = iblob + cm->index_offset();
          for (uint32_t k = 0; k < cm->index_count(); ++k) {
            uint16_t v = 0;
            std::memcpy(&v, src + static_cast<size_t>(k) * 2, 2);
            geo->indices[k] = static_cast<uint32_t>(v);
          }
        } else {
          std::memcpy(geo->indices.data(), iblob + cm->index_offset(),
                      static_cast<size_t>(i_bytes));
        }
      }
      geo->bounds_min = to_vec3(cm->bounds_min());
      geo->bounds_max = to_vec3(cm->bounds_max());
      geo->skinned = cm->skinned();

      if (const auto* clusters = cm->clusters()) {
        geo->clusters.reserve(clusters->size());
        for (const auto* cl : *clusters) {
          if (!cl) continue;
          MeshCluster mc;
          mc.first_index = cl->first_index();
          mc.index_count = cl->index_count();
          mc.bounds_min = glm::vec3(finite(cl->bounds_min().x()),
                                    finite(cl->bounds_min().y()),
                                    finite(cl->bounds_min().z()));
          mc.bounds_max = glm::vec3(finite(cl->bounds_max().x()),
                                    finite(cl->bounds_max().y()),
                                    finite(cl->bounds_max().z()));
          geo->clusters.push_back(mc);
        }
      }

      ModelMesh mesh;
      if (cm->name()) mesh.name = cm->name()->str();
      mesh.node = cm->node();
      mesh.material = cm->material();
      mesh.geometry = std::move(geo);

      if (const auto* bones = cm->bones()) {
        mesh.bones.reserve(bones->size());
        for (const auto* b : *bones) {
          if (!b) continue;
          if (b->node() < -1 ||
              (b->node() >= 0 &&
               static_cast<size_t>(b->node()) >= model->nodes_.size())) {
            return fail("cooked model bone node index out of bounds");
          }
          ModelBone mb;
          mb.node = b->node();
          mb.offset = to_mat4(&b->offset());
          mesh.bones.push_back(mb);
        }
      }
      model->meshes_.push_back(std::move(mesh));
    }
  }

  // Validate node->meshes indices now that meshes_ is populated.
  for (const auto& node : model->nodes_) {
    for (int m : node.meshes) {
      if (m < 0 || static_cast<size_t>(m) >= model->meshes_.size()) {
        return fail("cooked model node mesh index out of bounds");
      }
    }
  }

  // 5. Bind-pose global matrices (directly copied if precomputed, else built).
  if (const auto* bg = fbs->bind_globals();
      bg && bg->size() == model->nodes_.size()) {
    model->bind_globals_.reserve(bg->size());
    for (const auto* mat : *bg) {
      model->bind_globals_.push_back(to_mat4(mat));
    }
  } else {
    std::vector<glm::mat4> locals(model->nodes_.size());
    for (size_t i = 0; i < model->nodes_.size(); ++i) {
      locals[i] = model->nodes_[i].LocalMatrix();
    }
    model->ComputeGlobals(locals, model->bind_globals_);
  }

  // 6. Animation clips.
  if (const auto* clips = fbs->clips()) {
    model->clips_.reserve(clips->size());
    for (const auto* cc : *clips) {
      if (!cc) continue;
      AnimationClip clip;
      if (cc->name()) clip.name = cc->name()->str();
      clip.duration = finite(cc->duration());
      if (const auto* chans = cc->channels()) {
        clip.channels.reserve(chans->size());
        for (const auto* ch : *chans) {
          if (!ch) continue;
          AnimationChannel ac;
          ac.node = ch->node();
          if (const auto* pt = ch->position_times();
              pt && ch->positions() && pt->size() == ch->positions()->size()) {
            ac.position_times.reserve(pt->size());
            ac.positions.reserve(pt->size());
            for (flatbuffers::uoffset_t k = 0; k < pt->size(); ++k) {
              ac.position_times.push_back(finite(pt->Get(k)));
              ac.positions.push_back(to_vec3(ch->positions()->Get(k)));
            }
          }
          if (const auto* rt = ch->rotation_times();
              rt && ch->rotations() && rt->size() == ch->rotations()->size()) {
            ac.rotation_times.reserve(rt->size());
            ac.rotations.reserve(rt->size());
            for (flatbuffers::uoffset_t k = 0; k < rt->size(); ++k) {
              ac.rotation_times.push_back(finite(rt->Get(k)));
              ac.rotations.push_back(to_quat(ch->rotations()->Get(k)));
            }
          }
          if (const auto* st = ch->scale_times();
              st && ch->scales() && st->size() == ch->scales()->size()) {
            ac.scale_times.reserve(st->size());
            ac.scales.reserve(st->size());
            for (flatbuffers::uoffset_t k = 0; k < st->size(); ++k) {
              ac.scale_times.push_back(finite(st->Get(k)));
              ac.scales.push_back(to_vec3(ch->scales()->Get(k), glm::vec3(1.0f)));
            }
          }
          clip.channels.push_back(std::move(ac));
        }
      }
      model->clips_.push_back(std::move(clip));
    }
  }

  return model;
}

std::shared_ptr<ImageData> Model::DecodeTexture(
    const std::string& model_path, const TextureSource& source,
    const ModelImportSettings& settings) {
  const fs::path model_dir = fs::path(model_path).parent_path();
  const fs::path root =
      settings.allowed_root.empty() ? model_dir : settings.allowed_root;
  const std::string file = FindTexture(model_dir, source.reference, root);
  std::shared_ptr<ImageData> image =
      file.empty() ? nullptr : ImageData::Load(file);
  if (!image) {
    PDebug::warn("{}: texture {} not found", model_path, source.reference);
    return nullptr;
  }
  image->srgb = source.use == ModelTextureUse::kColor;
  if (source.use == ModelTextureUse::kHeight && !LooksLikeNormalMap(*image)) {
    image = HeightToNormalMap(*FitTexture(image, settings.max_texture_size),
                              2.0f * source.bump_scale);
  }
  return FitTexture(image, settings.max_texture_size);
}

std::shared_ptr<ImageData> Model::CompositeOpacityMask(
    const std::shared_ptr<ImageData>& base,
    const std::shared_ptr<ImageData>& opacity) {
  if (!opacity || opacity->width <= 0 || opacity->height <= 0 ||
      opacity->pixels.size() <
          size_t(opacity->width) * size_t(opacity->height) * 4) {
    return base;
  }
  const bool use_base_dims = base && base->width > 0 && base->height > 0;
  const int w = use_base_dims ? base->width : opacity->width;
  const int h = use_base_dims ? base->height : opacity->height;
  const size_t pixel_bytes = size_t(w) * size_t(h) * 4;
  std::vector<uint8_t> pixels(pixel_bytes, 255);
  if (base && base->pixels.size() >= pixel_bytes) {
    std::memcpy(pixels.data(), base->pixels.data(), pixel_bytes);
  }
  const int ow = opacity->width;
  const int oh = opacity->height;
  for (int y = 0; y < h; y++) {
    const int oy = std::min(oh - 1, (y * oh) / h);
    for (int x = 0; x < w; x++) {
      const int ox = std::min(ow - 1, (x * ow) / w);
      const size_t oi = (size_t(oy) * ow + ox) * 4;
      // OBJ map_d masks are grayscale (RGB luminance or alpha if LA).
      const uint8_t lum = static_cast<uint8_t>(
          (static_cast<uint32_t>(opacity->pixels[oi + 0]) * 77u +
           static_cast<uint32_t>(opacity->pixels[oi + 1]) * 150u +
           static_cast<uint32_t>(opacity->pixels[oi + 2]) * 29u) >>
          8);
      const uint8_t mask_alpha =
          static_cast<uint8_t>((uint32_t(lum) * opacity->pixels[oi + 3]) / 255);
      const size_t pi = (size_t(y) * w + x) * 4;
      pixels[pi + 3] =
          static_cast<uint8_t>((uint32_t(pixels[pi + 3]) * mask_alpha) / 255);
    }
  }
  std::string src =
      base ? (base->source + "+" + opacity->source) : opacity->source;
  auto out = ImageData::FromPixels(w, h, std::move(pixels), std::move(src));
  out->srgb = true;
  return out;
}

bool Model::HasCutoutAlpha(const ImageData& image) {
  const size_t count = size_t(image.width) * image.height;
  if (count == 0 || image.pixels.size() < count * 4) return false;
  const size_t step = std::max<size_t>(1, count / 8192);
  size_t samples = 0;
  size_t cutout = 0;
  for (size_t i = 0; i < count; i += step, samples++) {
    if (image.pixels[i * 4 + 3] < 128) cutout++;
  }
  return samples > 0 && cutout * 100 >= samples;
}

std::shared_ptr<Model> Model::Import(const std::string& path,
                                     const ModelImportSettings& settings,
                                     std::string* error,
                                     std::atomic<float>* progress,
                                     std::atomic<bool>* cancel) {
  const auto cancelled = [cancel] { return cancel && cancel->load(); };
  const auto cancel_error = [error, &cancelled]() {
    if (!cancelled()) return false;
    if (error) *error = "cancelled";
    return true;
  };
  const auto start_time = std::chrono::steady_clock::now();
  auto seconds_since = [](std::chrono::steady_clock::time_point from) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                         from)
        .count();
  };
  // The load is reported as three stages of the progress bar: the file,
  // its textures, its meshes.
  auto report = [progress](float done) {
    if (progress) progress->store(done);
  };
  constexpr unsigned kImportFlags =
      aiProcess_Triangulate | aiProcess_GenSmoothNormals |
      aiProcess_JoinIdenticalVertices | aiProcess_FlipUVs |
      aiProcess_LimitBoneWeights | aiProcess_SortByPType |
      aiProcess_ValidateDataStructure;
  auto configure = [](Assimp::Importer& importer) {
    importer.SetPropertyBool(AI_CONFIG_IMPORT_FBX_PRESERVE_PIVOTS, false);
    importer.SetPropertyInteger(AI_CONFIG_PP_LBW_MAX_WEIGHTS, 4);
    // Files without normals keep hard edges above 60 degrees (Unity's default
    // smoothing angle), so boxes don't shade like pillows.
    importer.SetPropertyFloat(AI_CONFIG_PP_GSN_MAX_SMOOTHING_ANGLE, 60.0f);
    importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE,
                                aiPrimitiveType_POINT | aiPrimitiveType_LINE);
  };

  // A big .obj is read in pieces on every core; everything else (and small
  // or unsplittable .obj files) by one importer.
  const fs::path effective_root = settings.allowed_root.empty()
                                      ? fs::path(path).parent_path()
                                      : settings.allowed_root;
  const std::string extension = Lower(fs::path(path).extension().string());
  report(0.0f);
  std::unique_ptr<aiScene> pieced_scene;
  if (extension == ".obj") {
    ParallelObjOptions options;
    options.min_bytes = settings.parallel_obj_min_bytes;
    options.max_pieces = settings.parallel_obj_pieces;
    options.flags = kImportFlags;
    options.configure = configure;
    options.progress = [&report](float done) { report(done * 0.5f); };
    options.allowed_root = effective_root;
    if (cancel) options.cancelled = cancelled;
    pieced_scene = ImportObjInParallel(path, options);
  }
  // A cancel during the pieces leaves no scene; do not fall back to reading
  // the whole file, which is the slow path cancellation exists to avoid.
  if (cancel_error()) return nullptr;
  Assimp::Importer importer;
  const aiScene* scene = pieced_scene.get();
  if (!scene) {
    UseVfs(importer, effective_root);
    configure(importer);
    scene = importer.ReadFile(path, kImportFlags);
  }
  const double import_seconds = seconds_since(start_time);
  report(0.5f);
  if (cancel_error()) return nullptr;
  if (!scene || !scene->mRootNode) {
    if (error) *error = importer.GetErrorString();
    return nullptr;
  }

  auto model = std::make_shared<Model>();
  model->path_ = path;
  const bool unity = settings.convention == ModelConvention::kUnity;
  model->root_on_object_ = unity;
  const bool is_fbx = fs::path(path).extension() == ".fbx" ||
                      fs::path(path).extension() == ".FBX";

  // Unity converts the file's units to meters (FBX stores centimeters per
  // unit in UnitScaleFactor).
  float file_scale = 1.0f;
  if (settings.use_file_scale && is_fbx && scene->mMetaData) {
    float unit = 1.0f;
    if (scene->mMetaData->Get("UnitScaleFactor", unit) && unit > 0.0f) {
      file_scale = unit / 100.0f;
    }
  }
  const float scale = file_scale * settings.scale;
  // Unity turns the file's up axis into +Y with a single rotation and,
  // unlike assimp, ignores which way the file says is forward.
  glm::mat4 axis = ToGlm(scene->mRootNode->mTransformation);
  if (unity && is_fbx && scene->mMetaData) {
    int up = 1, up_sign = 1;
    scene->mMetaData->Get("UpAxis", up);
    scene->mMetaData->Get("UpAxisSign", up_sign);
    const float sign = up_sign < 0 ? -1.0f : 1.0f;
    axis = glm::mat4(1.0f);
    if (up == 2) {
      axis = glm::rotate(glm::mat4(1.0f), glm::radians(-90.0f * sign),
                         glm::vec3(1, 0, 0));
    } else if (up == 0) {
      axis = glm::rotate(glm::mat4(1.0f), glm::radians(90.0f * sign),
                         glm::vec3(0, 0, 1));
    } else if (sign < 0.0f) {
      axis = glm::rotate(glm::mat4(1.0f), glm::radians(180.0f),
                         glm::vec3(1, 0, 0));
    }
  }

  // ---- Nodes
  std::map<const aiNode*, int> node_index;
  std::vector<std::pair<const aiNode*, int>> node_order;  // creation order
  std::function<void(const aiNode*, int, bool)> add_node =
      [&](const aiNode* source, int parent, bool top) {
        ModelNode node;
        node.name = source->mName.C_Str();
        node.parent = parent;
        glm::mat4 local = ToGlm(source->mTransformation);
        if (unity && top) local = axis * local;  // Unity's axis conversion
        Decompose(local, node.position, node.rotation, node.scale);
        node.position *= scale;
        if (unity) {
          node.position = FlipPosition(node.position);
          node.rotation = FlipRotation(node.rotation);
        }
        const int index = static_cast<int>(model->nodes_.size());
        node_index[source] = index;
        node_order.emplace_back(source, index);
        model->nodes_.push_back(node);
        if (parent >= 0) model->nodes_[parent].children.push_back(index);
        for (unsigned i = 0; i < source->mNumChildren; i++) {
          add_node(source->mChildren[i], index, false);
        }
      };

  const aiNode* root = scene->mRootNode;
  if (unity) {
    // A single top node becomes the model's root object, as in Unity;
    // otherwise an empty root named after the file holds the top nodes.
    if (root->mNumChildren == 1 && root->mNumMeshes == 0) {
      add_node(root->mChildren[0], -1, true);
    } else {
      ModelNode synthetic;
      synthetic.name = fs::path(path).stem().string();
      model->nodes_.push_back(synthetic);
      node_index[root] = 0;
      for (unsigned i = 0; i < root->mNumChildren; i++) {
        add_node(root->mChildren[i], 0, true);
      }
    }
  } else {
    add_node(root, -1, false);
  }

  // ---- Materials
  const fs::path model_dir = fs::path(path).parent_path();
  const bool is_obj = extension == ".obj";
  const bool is_gltf = extension == ".gltf" || extension == ".glb";
  // MTL's Kd and glTF's base color factor are linear reflectance, as the
  // renderers these files come from use them; ModelMaterial::color is sRGB.
  const bool linear_colors =
      is_obj || extension == ".gltf" || extension == ".glb";
  using TextureUse = ModelTextureUse;
  struct TextureRequest {
    std::string reference;
    TextureUse use;
    float bump_scale;
  };
  using TextureKey = std::pair<std::string, TextureUse>;
  std::map<TextureKey, std::shared_ptr<ImageData>> loaded_textures;
  std::vector<TextureRequest> requests;  // what the materials ask for
  bool collecting = true;
  std::atomic<bool> embedded_any{false};
  // Decodes a texture the file refers to, embedded or next to it. Height
  // maps come back as normal maps. Runs on several threads at once.
  auto decode_texture =
      [&](const TextureRequest& request) -> std::shared_ptr<ImageData> {
    std::shared_ptr<ImageData> image;
    if (const aiTexture* embedded =
            scene->GetEmbeddedTexture(request.reference.c_str())) {
      embedded_any = true;
      if (embedded->mHeight == 0) {
        image = ImageData::FromMemory(
            reinterpret_cast<const uint8_t*>(embedded->pcData),
            embedded->mWidth, path + ":" + request.reference);
      } else {
        std::vector<uint8_t> pixels(size_t(embedded->mWidth) *
                                    embedded->mHeight * 4);
        for (size_t i = 0; i < size_t(embedded->mWidth) * embedded->mHeight;
             i++) {
          pixels[i * 4 + 0] = embedded->pcData[i].r;
          pixels[i * 4 + 1] = embedded->pcData[i].g;
          pixels[i * 4 + 2] = embedded->pcData[i].b;
          pixels[i * 4 + 3] = embedded->pcData[i].a;
        }
        image = ImageData::FromPixels(embedded->mWidth, embedded->mHeight,
                                      std::move(pixels),
                                      path + ":" + request.reference);
      }
    } else {
      return DecodeTexture(
          path, {request.reference, request.use, request.bump_scale}, settings);
    }
    if (!image) {
      PDebug::warn("{}: texture {} not found", path, request.reference);
    } else {
      image->srgb = request.use == TextureUse::kColor;
      if (request.use == TextureUse::kHeight && !LooksLikeNormalMap(*image)) {
        image = HeightToNormalMap(*FitTexture(image, settings.max_texture_size),
                                  2.0f * request.bump_scale);
      }
      image = FitTexture(image, settings.max_texture_size);
    }
    return image;
  };
  // Each texture is decoded once per use. The materials are built twice: the
  // first time only notes which textures they want, so they can all be
  // decoded at the same time before the second time attaches them.
  auto load_texture = [&](const std::string& reference, TextureUse use,
                          float bump_scale) -> std::shared_ptr<ImageData> {
    if (reference.empty()) return nullptr;
    const TextureKey key(reference, use);
    if (collecting) {
      if (loaded_textures.emplace(key, nullptr).second) {
        requests.push_back({reference, use, bump_scale});
      }
      return nullptr;
    }
    auto it = loaded_textures.find(key);
    return it != loaded_textures.end() ? it->second : nullptr;
  };
  auto texture_of = [](const aiMaterial* material, aiTextureType type) {
    aiString texture_path;
    if (material->GetTexture(type, 0, &texture_path) != AI_SUCCESS)
      return std::string();
    return std::string(texture_path.C_Str());
  };
  auto build_materials = [&] {
    for (unsigned m = 0; m < scene->mNumMaterials; m++) {
      const aiMaterial* source = scene->mMaterials[m];
      ModelMaterial material;
      MaterialSources sources;
      aiString name;
      if (source->Get(AI_MATKEY_NAME, name) == AI_SUCCESS)
        material.name = name.C_Str();
      aiColor4D color(1, 1, 1, 1);
      if (source->Get(AI_MATKEY_BASE_COLOR, color) != AI_SUCCESS) {
        source->Get(AI_MATKEY_COLOR_DIFFUSE, color);
      }
      float opacity = 1.0f;
      source->Get(AI_MATKEY_OPACITY, opacity);
      material.color = glm::vec4(color.r, color.g, color.b, color.a * opacity);
      material.transparent = material.color.a < 0.999f;
      bool two_sided = false;
      source->Get(AI_MATKEY_TWOSIDED, two_sided);
      material.double_sided = two_sided;
      float metallic = 0.0f;
      if (source->Get(AI_MATKEY_METALLIC_FACTOR, metallic) == AI_SUCCESS) {
        material.metallic = metallic;
      }
      float roughness = 0.0f;
      if (source->Get(AI_MATKEY_ROUGHNESS_FACTOR, roughness) == AI_SUCCESS) {
        material.smoothness = 1.0f - std::clamp(roughness, 0.0f, 1.0f);
      } else if (is_obj) {
        // The MTL illumination model decides what kind of surface this is;
        // Kd/Ks/Ns/Tf/Ni then fill in its parameters.
        int illum = 2;
        source->Get(AI_MATKEY_OBJ_ILLUM, illum);
        float shininess = 0.0f;
        source->Get(AI_MATKEY_SHININESS, shininess);
        aiColor3D specular(0, 0, 0);
        source->Get(AI_MATKEY_COLOR_SPECULAR, specular);
        const float ks = std::max({specular.r, specular.g, specular.b});
        // Blinn-Phong exponent (Ns) to the GGX alpha the distribution works
        // in: alpha = sqrt(2 / (Ns + 2)). The
        // material's roughness is perceptual and the shaders square it
        // into that alpha, so every path below passes
        // the square root of alpha as the roughness. The old renderer also
        // scaled glossiness by min(1, 4*Ks) (model.ps.hlsl history): with no
        // specular color (Ks 0, common in OBJ exports next to the default Ns)
        // the surface came out matte, while Ks >= 0.25 left it unchanged.
        float alpha = std::sqrt(2.0f / (std::max(shininess, 0.0f) + 2.0f));
        const float gloss = std::min(1.0f, 4.0f * ks);
        material.smoothness = (1.0f - std::sqrt(alpha)) * gloss;
        const bool textured =
            !texture_of(source, aiTextureType_DIFFUSE).empty();
        const float kd_max = std::max({color.r, color.g, color.b});
        aiColor3D filter(1, 1, 1);
        source->Get(AI_MATKEY_COLOR_TRANSPARENT, filter);
        const bool tinted = std::min({filter.r, filter.g, filter.b}) < 0.999f;
        float ni = 1.0f;
        source->Get(AI_MATKEY_REFRACTI, ni);
        // Illumination models 4, 6 and 7 allow refraction, but a file only
        // asks for it with a transmission filter, an index of refraction or
        // a dissolve below 1: Blender writes illum 4 with Tf 1 1 1 and Ni 1
        // on every material, and those are opaque.
        const bool refracts = tinted || ni > 1.0f || opacity < 1.0f;
        if ((illum == 4 || illum == 6 || illum == 7) && refracts &&
            (tinted || !textured)) {
          // Glass. The renderer multiplies what passes through by the base
          // color, so the base is white and the attenuation is carried by
          // the transmission color alone. Tf is the transmittance over the
          // path, not just a hue: its magnitude is what makes Tf 0.1 gray a
          // dim medium rather than perfectly clear glass, so it must not be
          // normalized away (the renderer turns that transmittance into an
          // absorption for the thickness). Without a diffuse texture Kd can
          // supply the hue instead (an amber shell), but the Tf magnitude
          // still scales it; with a texture, Kd is the base map's multiplier
          // and already applied, so only Tf is used.
          const float kd_min = std::min({color.r, color.g, color.b});
          const bool chromatic =
              !textured && kd_max > 0.0f && (kd_max - kd_min) > 0.15f * kd_max;
          const float tf_max = std::max({filter.r, filter.g, filter.b});
          glm::vec3 tint(1.0f);
          if (tinted && !chromatic) {
            tint =
                glm::clamp(glm::vec3(filter.r, filter.g, filter.b), 0.0f, 1.0f);
          } else if (tinted) {
            tint = glm::vec3(color.r, color.g, color.b) / kd_max * tf_max;
          } else if (chromatic) {
            tint = glm::vec3(color.r, color.g, color.b) / kd_max;
          }
          material.transmission = 1.0f;
          material.transmission_color = tint;
          material.color = glm::vec4(1.0f, 1.0f, 1.0f, material.color.a);
          // Glass is polished: a clear sphere refracts a sharp image.
          material.smoothness = 1.0f;
        } else if ((illum == 3 || illum == 5) && ks > 0.25f) {
          // Reflective: a metal. Its color is the diffuse plus the specular
          // (a metal's reflection is what it shows; Kd stands for its
          // body), saturated at 1, and it is never rougher than a polished
          // metal: the exponent only widens the highlight of a dielectric,
          // while a mirror finish keeps the room sharp in it.
          material.color =
              glm::vec4(std::min(color.r + specular.r, 1.0f),
                        std::min(color.g + specular.g, 1.0f),
                        std::min(color.b + specular.b, 1.0f), material.color.a);
          material.metallic = 1.0f;
          // Cap the GGX alpha, not the perceptual roughness, at a polished
          // 0.1, then take its perceptual square root (~0.316).
          alpha = std::min(alpha, 0.1f);
          material.smoothness = 1.0f - std::sqrt(alpha);
        } else if (illum >= 2 && !textured && kd_max < 0.05f && ks > 0.25f) {
          // No diffuse but a strong specular is how exporters write a
          // mirror or chrome: a metal of that specular color.
          material.color =
              glm::vec4(specular.r, specular.g, specular.b, material.color.a);
          material.metallic = 1.0f;
        } else if (illum >= 2 && ks > 0.0f) {
          // A dielectric keeps the 4% F0 the old Vulkan renderer gave every
          // dielectric (model.ps.hlsl: F0 = lerp(0.04, albedo, metallic)).
          // There Ks only scaled the glossiness (see above), never the
          // Fresnel, so it must not become reflectance here.
          // The default reflectance 0.5 is F0 = 0.16 * 0.5^2 = 0.04.
          material.reflectance = 0.5f;
        }
      }
      // glTF's KHR_materials_transmission and _volume: the base color tints
      // what passes through, and so does the volume over its distance.
      float transmission = 0.0f;
      if (source->Get(AI_MATKEY_TRANSMISSION_FACTOR, transmission) ==
              AI_SUCCESS &&
          transmission > 0.0f) {
        material.transmission = std::clamp(transmission, 0.0f, 1.0f);
        material.transmission_color = glm::vec3(color.r, color.g, color.b);
        aiColor3D attenuation(1, 1, 1);
        float distance = 0.0f;
        if (source->Get(AI_MATKEY_VOLUME_ATTENUATION_COLOR, attenuation) ==
                AI_SUCCESS &&
            source->Get(AI_MATKEY_VOLUME_ATTENUATION_DISTANCE, distance) ==
                AI_SUCCESS &&
            std::isfinite(distance) && distance > 0.0f) {
          material.transmission_color *=
              glm::vec3(attenuation.r, attenuation.g, attenuation.b);
          material.thickness = distance;
        }
      }
      if (material.transmission > 0.0f) {
        float ior = 0.0f;
        // OBJ's Ni defaults to 1, which means nothing was said.
        if (source->Get(AI_MATKEY_REFRACTI, ior) == AI_SUCCESS && ior > 1.0f)
          material.ior = ior;
      }
      // glTF's KHR_materials_clearcoat, _sheen and _anisotropy. Other formats
      // fill these in with defaults that say nothing.
      if (is_gltf) {
        SurfaceLayers& layers = material.layers;
        source->Get(AI_MATKEY_CLEARCOAT_FACTOR, layers.clear_coat);
        if (layers.clear_coat > 0.0f) {
          layers.clear_coat_roughness = 0.0f;
          source->Get(AI_MATKEY_CLEARCOAT_ROUGHNESS_FACTOR,
                      layers.clear_coat_roughness);
        }
        aiColor3D sheen(0, 0, 0);
        source->Get(AI_MATKEY_SHEEN_COLOR_FACTOR, sheen);
        layers.sheen = glm::vec3(sheen.r, sheen.g, sheen.b);
        source->Get(AI_MATKEY_ANISOTROPY_FACTOR, layers.anisotropy);
        float turn = 0.0f;
        source->Get(AI_MATKEY_ANISOTROPY_ROTATION, turn);
        layers.anisotropy_rotation = glm::degrees(turn);
      }
      if (linear_colors) {
        material.color = glm::vec4(
            LinearToSrgb(material.color.r), LinearToSrgb(material.color.g),
            LinearToSrgb(material.color.b), material.color.a);
      }
      aiColor3D emissive(0, 0, 0);
      source->Get(AI_MATKEY_COLOR_EMISSIVE, emissive);
      // glTF's KHR_materials_emissive_strength.
      float strength = 1.0f;
      source->Get(AI_MATKEY_EMISSIVE_INTENSITY, strength);
      material.emission = glm::vec3(emissive.r, emissive.g, emissive.b) *
                          std::max(strength, 0.0f);

      std::string reference = texture_of(source, aiTextureType_BASE_COLOR);
      aiTextureType tex_slot = aiTextureType_BASE_COLOR;
      if (reference.empty()) {
        reference = texture_of(source, aiTextureType_DIFFUSE);
        tex_slot = aiTextureType_DIFFUSE;
      }
      material.texture = load_texture(reference, TextureUse::kColor, 1.0f);
      sources.texture = {reference, TextureUse::kColor, 1.0f};
      // Read glTF/Assimp texture wrap modes (repeat=0, clamp=1, mirror=2) and
      // KHR_materials_unlit so N64/glTF tiling and unlit shading import
      // natively.
      auto to_wrap = [](int mode) -> int {
        if (mode == aiTextureMapMode_Clamp) return 1;
        if (mode == aiTextureMapMode_Mirror) return 2;
        return 0;
      };
      int map_u = aiTextureMapMode_Wrap;
      int map_v = aiTextureMapMode_Wrap;
      if (source->Get(AI_MATKEY_MAPPINGMODE_U(tex_slot, 0), map_u) ==
          AI_SUCCESS) {
        material.wrap_s = to_wrap(map_u);
      }
      if (source->Get(AI_MATKEY_MAPPINGMODE_V(tex_slot, 0), map_v) ==
          AI_SUCCESS) {
        material.wrap_t = to_wrap(map_v);
      }
      int shading_model = 0;
      if (source->Get(AI_MATKEY_SHADING_MODEL, shading_model) == AI_SUCCESS &&
          shading_model == aiShadingMode_Unlit) {
        material.unlit = true;
      }
      // OBJ exporters often write Kd 0 next to map_Kd, meaning "the texture
      // alone" rather than black.
      if (is_obj && material.texture &&
          glm::vec3(material.color) == glm::vec3(0.0f)) {
        material.color = glm::vec4(1.0f, 1.0f, 1.0f, material.color.a);
      }

      // Separate opacity mask (e.g., OBJ map_d for foliage, plants, chains)
      // or cutout alpha baked into an RGBA diffuse texture.
      std::string opacity_ref = texture_of(source, aiTextureType_OPACITY);
      std::shared_ptr<ImageData> opacity_tex =
          load_texture(opacity_ref, TextureUse::kData, 1.0f);
      sources.opacity = {opacity_ref, TextureUse::kData, 1.0f};
      if (!collecting) {
        if (opacity_tex) {
          material.texture =
              CompositeOpacityMask(material.texture, opacity_tex);
          if (material.transmission <= 0.0f) {
            material.alpha_masked = true;
            material.double_sided = true;
            if (material.color.a >= 0.999f) material.transparent = false;
          }
        } else if (!material.transparent && material.transmission <= 0.0f &&
                   material.texture && HasCutoutAlpha(*material.texture)) {
          material.alpha_masked = true;
          material.double_sided = true;
        }
        // Cutouts seen from both sides are nearly always leaves.
        if (material.alpha_masked && material.metallic < 0.1f) {
          material.layers.translucency = 0.4f;
        }
      }

      sources.emission = {texture_of(source, aiTextureType_EMISSIVE),
                          TextureUse::kColor, 1.0f};
      material.emission_texture =
          load_texture(sources.emission.reference, TextureUse::kColor, 1.0f);
      if (material.emission_texture && material.emission == glm::vec3(0.0f)) {
        material.emission = glm::vec3(1.0f);
      }

      if (auto normals = texture_of(source, aiTextureType_NORMALS);
          !normals.empty()) {
        material.normal_texture =
            load_texture(normals, TextureUse::kData, 1.0f);
        sources.normal = {normals, TextureUse::kData, 1.0f};
        source->Get(AI_MATKEY_OBJ_BUMPMULT_NORMALS(0), material.normal_scale);
      } else {
        std::string height = texture_of(source, aiTextureType_HEIGHT);
        if (height.empty())
          height = texture_of(source, aiTextureType_DISPLACEMENT);
        float bump = 1.0f;
        source->Get(AI_MATKEY_OBJ_BUMPMULT_HEIGHT(0), bump);
        material.normal_texture =
            load_texture(height, TextureUse::kHeight, bump);
        sources.normal = {height, TextureUse::kHeight, bump};
      }

      // Packed PBR ORM map (R=occlusion, G=roughness, B=metallic):
      // glTF uses aiTextureType_GLTF_METALLIC_ROUGHNESS (or
      // aiTextureType_UNKNOWN / DIFFUSE_ROUGHNESS), and OBJ PBR extensions use
      // map_Pr (DIFFUSE_ROUGHNESS) or map_Pm (METALNESS).
      std::string orm_ref =
          texture_of(source, aiTextureType_GLTF_METALLIC_ROUGHNESS);
      if (orm_ref.empty()) {
        orm_ref = texture_of(source, aiTextureType_DIFFUSE_ROUGHNESS);
      }
      if (orm_ref.empty()) {
        orm_ref = texture_of(source, aiTextureType_METALNESS);
      }
      if (!orm_ref.empty()) {
        sources.orm = {orm_ref, TextureUse::kData, 1.0f};
        material.orm_texture = load_texture(orm_ref, TextureUse::kData, 1.0f);
        if (material.orm_texture) {
          // Per glTF 2.0 / PBR convention, roughness and metallic factors
          // default to 1.0 when multiplied by an ORM map unless explicitly set.
          float dummy = 0.0f;
          if (source->Get(AI_MATKEY_ROUGHNESS_FACTOR, dummy) != AI_SUCCESS) {
            material.smoothness = 0.0f;  // roughness factor = 1.0
          }
          if (source->Get(AI_MATKEY_METALLIC_FACTOR, dummy) != AI_SUCCESS) {
            material.metallic = 1.0f;
          }
          // Many glTF metallicRoughness maps leave the R (occlusion) channel
          // zeroed when occlusion is not packed into it; disable AO sampling
          // in that case so indirect lighting is not blacked out.
          const auto& px = material.orm_texture->pixels;
          uint8_t max_r = 0;
          for (size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i] > max_r) max_r = px[i];
          }
          if (max_r <= 4) {
            material.ao_strength = 0.0f;
          }
        }
      }
      for (const ModelMaterialOverride& entry : settings.materials) {
        if (entry.name != material.name) continue;
        if (entry.color) {
          material.color = *entry.color;
          material.transparent = material.color.a < 0.999f;
        }
        if (entry.metallic)
          material.metallic = std::clamp(*entry.metallic, 0.0f, 1.0f);
        if (entry.smoothness)
          material.smoothness = std::clamp(*entry.smoothness, 0.0f, 1.0f);
        if (entry.emission) material.emission = *entry.emission;
        if (entry.transmission)
          material.transmission = std::clamp(*entry.transmission, 0.0f, 1.0f);
        if (entry.ior) material.ior = std::max(*entry.ior, 1.0f);
        if (entry.transmission_color)
          material.transmission_color = *entry.transmission_color;
        if (entry.thickness)
          material.thickness = std::max(*entry.thickness, 0.0f);
        if (entry.double_sided) material.double_sided = *entry.double_sided;
      }
      model->materials_.push_back(std::move(material));
      if (!collecting) model->material_sources_.push_back(std::move(sources));
    }
  };
  build_materials();
  collecting = false;
  const double materials_seconds = seconds_since(start_time);
  std::vector<std::shared_ptr<ImageData>> decoded(requests.size());
  std::atomic<size_t> decoded_count{0};
  ParallelFor(requests.size(), [&](size_t i) {
    decoded[i] = decode_texture(requests[i]);
    report(0.5f + 0.3f * static_cast<float>(++decoded_count) /
                      static_cast<float>(requests.size()));
  });
  for (size_t i = 0; i < requests.size(); i++) {
    loaded_textures[TextureKey(requests[i].reference, requests[i].use)] =
        std::move(decoded[i]);
  }
  model->materials_.clear();
  build_materials();
  model->embedded_textures_ = embedded_any;
  const double textures_seconds = seconds_since(start_time) - materials_seconds;
  report(0.8f);
  if (cancel_error()) return nullptr;
  if (model->materials_.empty()) {
    model->materials_.push_back(ModelMaterial{});
    model->material_sources_.push_back({});
  }

  // ---- Meshes
  // Converted at the same time, a mesh per thread; kept in file order.
  struct MeshJob {
    const aiMesh* source;
    int node;
  };
  std::vector<MeshJob> mesh_jobs;
  for (const auto& [source_node, index] : node_order) {
    for (unsigned i = 0; i < source_node->mNumMeshes; i++) {
      const aiMesh* source = scene->mMeshes[source_node->mMeshes[i]];
      if (source->mPrimitiveTypes & aiPrimitiveType_TRIANGLE)
        mesh_jobs.push_back({source, index});
    }
  }
  std::vector<ModelMesh> built_meshes(mesh_jobs.size());
  std::atomic<size_t> converted{0};
  ParallelFor(mesh_jobs.size(), [&](size_t job_index) {
    const aiMesh* source = mesh_jobs[job_index].source;
    const int index = mesh_jobs[job_index].node;
    std::vector<ModelVertex> vertices(source->mNumVertices);
    for (unsigned v = 0; v < source->mNumVertices; v++) {
      ModelVertex& vertex = vertices[v];
      const aiVector3D& p = source->mVertices[v];
      vertex.position = glm::vec3(p.x, p.y, p.z) * scale;
      if (source->HasNormals()) {
        vertex.normal = glm::vec3(source->mNormals[v].x, source->mNormals[v].y,
                                  source->mNormals[v].z);
      }
      if (source->HasTextureCoords(0)) {
        vertex.uv = glm::vec2(source->mTextureCoords[0][v].x,
                              source->mTextureCoords[0][v].y);
      }
      if (source->HasVertexColors(0)) {
        const aiColor4D& c = source->mColors[0][v];
        vertex.color = glm::vec4(c.r, c.g, c.b, c.a);
      }
      if (unity) {
        vertex.position = FlipPosition(vertex.position);
        vertex.normal = FlipPosition(vertex.normal);
      }
    }
    std::vector<uint32_t> indices;
    indices.reserve(source->mNumFaces * 3);
    for (unsigned f = 0; f < source->mNumFaces; f++) {
      const aiFace& face = source->mFaces[f];
      if (face.mNumIndices != 3) continue;
      indices.push_back(face.mIndices[0]);
      indices.push_back(face.mIndices[1]);
      indices.push_back(face.mIndices[2]);
    }

    ModelMesh mesh;
    mesh.name = source->mName.C_Str();
    mesh.node = index;
    mesh.material = static_cast<int>(std::min<unsigned>(
        source->mMaterialIndex,
        static_cast<unsigned>(model->materials_.size() - 1)));
    if (source->HasBones()) {
      std::vector<int> counts(vertices.size(), 0);
      for (unsigned b = 0; b < source->mNumBones; b++) {
        const aiBone* bone = source->mBones[b];
        ModelBone model_bone;
        if (const aiNode* bone_node = root->FindNode(bone->mName)) {
          auto it = node_index.find(bone_node);
          if (it != node_index.end()) model_bone.node = it->second;
        }
        glm::mat4 offset = ToGlm(bone->mOffsetMatrix);
        offset[3] = glm::vec4(glm::vec3(offset[3]) * scale, 1.0f);
        if (unity) offset = FlipMatrix(offset);
        model_bone.offset = offset;
        mesh.bones.push_back(model_bone);
        for (unsigned w = 0; w < bone->mNumWeights; w++) {
          const aiVertexWeight& weight = bone->mWeights[w];
          if (weight.mVertexId >= vertices.size()) continue;
          int& slot = counts[weight.mVertexId];
          if (slot >= 4) continue;
          vertices[weight.mVertexId].joints[slot] = b;
          vertices[weight.mVertexId].weights[slot] = weight.mWeight;
          slot++;
        }
      }
      for (auto& vertex : vertices) {
        const float total = vertex.weights.x + vertex.weights.y +
                            vertex.weights.z + vertex.weights.w;
        if (total > 0.0f) vertex.weights /= total;
      }
    }
    mesh.geometry =
        MeshGeometry::Create(std::move(vertices), std::move(indices));
    mesh.geometry->skinned = !mesh.bones.empty();
    if (model->materials_[mesh.material].normal_texture)
      mesh.geometry->ComputeTangents();
    mesh.geometry->BuildClusters();
    built_meshes[job_index] = std::move(mesh);
    report(0.8f + 0.2f * static_cast<float>(++converted) /
                      static_cast<float>(mesh_jobs.size()));
  });
  for (size_t i = 0; i < built_meshes.size(); i++) {
    const int mesh_index = static_cast<int>(model->meshes_.size());
    model->nodes_[mesh_jobs[i].node].meshes.push_back(mesh_index);
    model->meshes_.push_back(std::move(built_meshes[i]));
  }

  report(1.0f);
  if (cancel_error()) return nullptr;
  PDebug::log("Loaded {} in {:.1f}s (file {:.1f}s, textures {:.1f}s)", path,
              seconds_since(start_time), import_seconds, textures_seconds);
  // ---- Animations
  std::map<std::string, int> node_by_name;
  for (size_t i = 0; i < model->nodes_.size(); i++) {
    node_by_name.emplace(model->nodes_[i].name, static_cast<int>(i));
  }
  std::set<int> top_nodes;
  if (unity) {
    for (unsigned i = 0; i < root->mNumChildren; i++) {
      if (auto it = node_index.find(root->mChildren[i]);
          it != node_index.end()) {
        top_nodes.insert(it->second);
      }
    }
  }
  glm::vec3 axis_pos{}, axis_scale{};
  glm::quat axis_rot{1.0f, 0.0f, 0.0f, 0.0f};
  Decompose(axis, axis_pos, axis_rot, axis_scale);
  for (unsigned a = 0; a < scene->mNumAnimations; a++) {
    const aiAnimation* source = scene->mAnimations[a];
    AnimationClip clip;
    clip.name = source->mName.C_Str();
    const double ticks =
        source->mTicksPerSecond > 0.0 ? source->mTicksPerSecond : 25.0;
    clip.duration = static_cast<float>(source->mDuration / ticks);
    for (unsigned c = 0; c < source->mNumChannels; c++) {
      const aiNodeAnim* channel_source = source->mChannels[c];
      auto it = node_by_name.find(channel_source->mNodeName.C_Str());
      if (it == node_by_name.end()) continue;
      AnimationChannel channel;
      channel.node = it->second;
      const bool top = top_nodes.contains(channel.node);
      const ModelNode& rest = model->nodes_[channel.node];
      for (unsigned k = 0; k < channel_source->mNumPositionKeys; k++) {
        const auto& key = channel_source->mPositionKeys[k];
        glm::vec3 p(key.mValue.x, key.mValue.y, key.mValue.z);
        if (top) p = glm::vec3(axis * glm::vec4(p, 1.0f));
        p *= scale;
        if (unity) p = FlipPosition(p);
        channel.position_times.push_back(static_cast<float>(key.mTime / ticks));
        channel.positions.push_back(p);
      }
      for (unsigned k = 0; k < channel_source->mNumRotationKeys; k++) {
        const auto& key = channel_source->mRotationKeys[k];
        glm::quat q(key.mValue.w, key.mValue.x, key.mValue.y, key.mValue.z);
        if (top) {
          q = axis_rot * q;
        }
        if (unity) q = FlipRotation(q);
        channel.rotation_times.push_back(static_cast<float>(key.mTime / ticks));
        channel.rotations.push_back(glm::normalize(q));
      }
      for (unsigned k = 0; k < channel_source->mNumScalingKeys; k++) {
        const auto& key = channel_source->mScalingKeys[k];
        channel.scale_times.push_back(static_cast<float>(key.mTime / ticks));
        channel.scales.push_back(
            glm::vec3(key.mValue.x, key.mValue.y, key.mValue.z));
      }
      (void)rest;
      clip.channels.push_back(std::move(channel));
    }
    model->clips_.push_back(std::move(clip));
  }

  model->Finish();
  return model;
}

void Model::Finish() {
  std::vector<glm::mat4> locals(nodes_.size());
  for (size_t i = 0; i < nodes_.size(); i++)
    locals[i] = nodes_[i].LocalMatrix();
  ComputeGlobals(locals, bind_globals_);
  bool first = true;
  for (const auto& mesh : meshes_) {
    const glm::mat4& m = bind_globals_[mesh.node];
    const glm::vec3 lo = mesh.geometry->bounds_min,
                    hi = mesh.geometry->bounds_max;
    for (int corner = 0; corner < 8; corner++) {
      const glm::vec3 p((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y,
                        (corner & 4) ? hi.z : lo.z);
      const glm::vec3 w = glm::vec3(m * glm::vec4(p, 1.0f));
      bounds_min_ = first ? w : glm::min(bounds_min_, w);
      bounds_max_ = first ? w : glm::max(bounds_max_, w);
      first = false;
    }
  }
}

std::shared_ptr<Model> Model::CreateRuntime(
    std::string path, std::vector<ModelNode> nodes,
    std::vector<ModelMesh> meshes, std::vector<ModelMaterial> materials,
    std::vector<AnimationClip> clips) {
  auto model = std::make_shared<Model>();
  model->path_ = std::move(path);
  model->nodes_ = std::move(nodes);
  model->meshes_ = std::move(meshes);
  model->materials_ = std::move(materials);
  model->clips_ = std::move(clips);
  model->embedded_textures_ = true;
  model->Finish();
  return model;
}

void Model::ComputeGlobals(const std::vector<glm::mat4>& locals,
                           std::vector<glm::mat4>& globals) const {
  globals.resize(nodes_.size());
  for (size_t i = 0; i < nodes_.size(); i++) {
    const int parent = nodes_[i].parent;
    // With the Unity convention the root's own transform belongs to the
    // object that draws the model (it is the Unity GameObject's transform).
    if (parent < 0) {
      globals[i] = root_on_object_ ? glm::mat4(1.0f) : locals[i];
    } else {
      globals[i] = globals[parent] * locals[i];
    }
  }
}

int Model::FindNode(std::string_view name) const {
  for (size_t i = 0; i < nodes_.size(); i++) {
    if (nodes_[i].name == name) return static_cast<int>(i);
  }
  // "Name#3" is the third node called Name, for the many models whose nodes
  // share names (an .obj's groups are often all "Default").
  const size_t hash = name.rfind('#');
  if (hash == std::string_view::npos || hash + 1 >= name.size()) return -1;
  size_t wanted = 0;
  for (char c : name.substr(hash + 1)) {
    if (c < '0' || c > '9') return -1;
    wanted = wanted * 10 + static_cast<size_t>(c - '0');
  }
  const std::string_view base = name.substr(0, hash);
  size_t seen = 0;
  for (size_t i = 0; i < nodes_.size(); i++) {
    if (nodes_[i].name == base && ++seen == wanted) return static_cast<int>(i);
  }
  return -1;
}

const AnimationClip* Model::FindClip(std::string_view name) const {
  for (const auto& clip : clips_) {
    if (clip.name == name) return &clip;
  }
  for (const auto& clip : clips_) {
    const auto bar = clip.name.rfind('|');
    if (bar != std::string::npos &&
        std::string_view(clip.name).substr(bar + 1) == name) {
      return &clip;
    }
  }
  return nullptr;
}

void Model::CollectTriangles(int node, bool include_children,
                             std::vector<glm::vec3>& vertices,
                             std::vector<uint32_t>& indices) const {
  if (node < 0 || node >= static_cast<int>(nodes_.size())) return;
  const glm::mat4 base_inverse = glm::inverse(bind_globals_[node]);
  std::function<void(int)> visit = [&](int index) {
    const glm::mat4 to_node = base_inverse * bind_globals_[index];
    for (int mesh_index : nodes_[index].meshes) {
      const auto& mesh = meshes_[mesh_index];
      const uint32_t base = static_cast<uint32_t>(vertices.size());
      for (const auto& v : mesh.geometry->vertices) {
        vertices.push_back(glm::vec3(to_node * glm::vec4(v.position, 1.0f)));
      }
      for (uint32_t i : mesh.geometry->indices) indices.push_back(base + i);
    }
    if (include_children) {
      for (int child : nodes_[index].children) visit(child);
    }
  };
  visit(node);
}

}  // namespace Mercury
