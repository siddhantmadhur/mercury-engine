// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "model.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "debugger/debugger.h"
#include "meshoptimizer/src/meshoptimizer.h"
#include "model_generated.h"
#include "os/filesystem.h"
#include "project/cooked_asset.h"
#include "properties/texture2d.h"

namespace Mercury {

namespace fs = std::filesystem;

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

std::shared_ptr<ImageData> ImageData::Load(
    const std::string& path, const std::filesystem::path& project_root) {
  int width = 0, height = 0, channels = 0;
  uint8_t* data =
      LoadImageFile(path, &width, &height, &channels, 4, project_root);
  if (!data || width <= 0 || height <= 0) {
    if (data) std::free(data);
    return nullptr;
  }
  std::vector<uint8_t> pixels(data, data + size_t(width) * height * 4);
  std::free(data);
  return FromPixels(width, height, std::move(pixels), path);
}

std::shared_ptr<ImageData> ImageData::FromMemory(const uint8_t* bytes,
                                                 size_t size,
                                                 std::string source) {
  if (!bytes || size == 0) return nullptr;
  auto tex = Texture2D::LoadCookedKtx2(std::span<const uint8_t>(bytes, size));
  if (!tex || !tex->GetData() || tex->GetWidth() <= 0 ||
      tex->GetHeight() <= 0) {
    return nullptr;
  }
  const size_t nbytes =
      static_cast<size_t>(tex->GetWidth()) * tex->GetHeight() * 4;
  std::vector<uint8_t> pixels(tex->GetData(), tex->GetData() + nbytes);
  auto img = FromPixels(tex->GetWidth(), tex->GetHeight(), std::move(pixels),
                        std::move(source));
  img->srgb = tex->IsSrgb();
  return img;
}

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
    const std::string& /*model_path*/, const ModelImportSettings& defaults) {
  return defaults;
}

std::shared_ptr<Model> Model::Load(const std::string& path,
                                   const ModelImportSettings& settings,
                                   std::string* error,
                                   std::atomic<float>* progress,
                                   std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) {
    if (error) *error = "cancelled";
    return nullptr;
  }
  if (auto cooked =
          cooked::TryReadCookedBytes(path, "MMDL", settings.allowed_root)) {
    auto model =
        LoadCooked(*cooked, error, settings.allowed_root, fs::path(path));
    if (model) {
      if (progress) progress->store(1.0f);
      return model;
    }
    return nullptr;
  }
  if (error) {
    *error = path + ": cooked model (.mbin) not found; run mercury-cook";
  }
  return nullptr;
}

std::shared_ptr<Model> Model::LoadCooked(std::span<const uint8_t> data,
                                         std::string* error,
                                         const fs::path& project_root,
                                         const fs::path& model_path) {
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

  if (data.size() > static_cast<size_t>(FLATBUFFERS_MAX_BUFFER_SIZE)) {
    return fail(
        "cooked model exceeds FlatBuffers 2 GiB buffer size limit; re-cook "
        "with deduplicated meshes or split the source model");
  }
  if (data.size() < 8 ||
      !Mercury::Fbs::CookedModelBufferHasIdentifier(data.data())) {
    return fail("invalid cooked model buffer identifier");
  }
  flatbuffers::Verifier::Options verify_opts;
  verify_opts.max_tables = 10000000;
  flatbuffers::Verifier verifier(data.data(), data.size(), verify_opts);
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
          std::move(pixels),
          ei->source() ? ei->source()->str() : std::string{});
      img->srgb = ei->srgb();
      embedded.push_back(std::move(img));
    }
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
  auto convert_filter =
      [](Mercury::Fbs::TextureFilterMode f) -> TextureFilterMode {
    return f == Mercury::Fbs::TextureFilterMode::Nearest
               ? TextureFilterMode::kNearest
               : TextureFilterMode::kLinear;
  };
  std::unordered_map<std::string, std::shared_ptr<ImageData>> external_cache;
  auto resolve_slot = [&](const Mercury::Fbs::CookedTextureSlot* slot,
                          bool& ok) -> std::shared_ptr<ImageData> {
    if (!slot) return nullptr;
    const std::string reference = cooked::FbsResourcePath(slot->reference());
    const bool is_color =
        slot->use_kind() == Mercury::Fbs::ModelTextureUse::Color;
    const int32_t idx = slot->embedded_image_idx();
    if (idx >= 0) {
      if (static_cast<size_t>(idx) >= embedded.size()) {
        ok = false;
        return nullptr;
      }
      return embedded[static_cast<size_t>(idx)];
    }
    if (!reference.empty()) {
      const std::string cache_key = (is_color ? "s:" : "l:") + reference;
      if (auto it = external_cache.find(cache_key);
          it != external_cache.end()) {
        return it->second;
      }
      auto try_load_ext =
          [&](const fs::path& candidate) -> std::shared_ptr<ImageData> {
        if (candidate.empty()) return nullptr;
        if (!project_root.empty() &&
            !os::IsPathContainedIn(candidate, project_root)) {
          return nullptr;
        }
        if (auto img = ImageData::Load(candidate.string(), project_root)) {
          img->srgb = is_color;
          external_cache.emplace(cache_key, img);
          return img;
        }
        return nullptr;
      };

      constexpr std::string_view kResPrefix = "res://";
      if (reference.starts_with(kResPrefix)) {
        const fs::path rel(reference.substr(kResPrefix.size()));
        if (!project_root.empty()) {
          if (auto img =
                  try_load_ext((project_root / rel).lexically_normal())) {
            return img;
          }
        } else if (!model_path.empty()) {
          // When Model::Load is called without an explicit allowed_root (e.g.
          // standalone assets or mounted .mpk archives), walk ancestors of
          // model_path so `<root>/models/box/box.obj` resolves
          // `res://models/box/textures/stone.png`.
          fs::path dir = model_path.parent_path();
          for (int depth = 0; depth < 16 && !dir.empty(); ++depth) {
            if (auto img = try_load_ext((dir / rel).lexically_normal())) {
              return img;
            }
            const fs::path parent = dir.parent_path();
            if (parent == dir) break;
            dir = parent;
          }
        }
      } else {
        const fs::path ref_path(reference);
        if (!ref_path.is_absolute()) {
          if (!model_path.empty()) {
            const fs::path by_model =
                (model_path.parent_path() / ref_path).lexically_normal();
            if (auto img = try_load_ext(by_model)) return img;
          }
          if (!project_root.empty()) {
            const fs::path by_root =
                (project_root / ref_path).lexically_normal();
            if (auto img = try_load_ext(by_root)) return img;
          }
        }
        if (auto img = try_load_ext(ref_path)) return img;
      }
    }
    return nullptr;
  };

  if (const auto* mats = fbs->materials()) {
    model->materials_.reserve(mats->size());
    for (const auto* cm : *mats) {
      if (!cm) return fail("cooked model contains null material");
      ModelMaterial mat;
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
      mat.transmission_color =
          to_vec3(cm->transmission_color(), glm::vec3(1.0f));
      mat.thickness = finite(cm->thickness(), 0.0f);
      mat.reflectance = finite(cm->reflectance(), 0.5f);
      if (const auto* l = cm->layers()) {
        mat.layers.clear_coat = finite(l->clear_coat());
        mat.layers.clear_coat_roughness =
            finite(l->clear_coat_roughness(), 0.1f);
        mat.layers.anisotropy = finite(l->anisotropy());
        mat.layers.anisotropy_rotation = finite(l->anisotropy_rotation());
        mat.layers.sheen =
            glm::vec3(finite(l->sheen().x()), finite(l->sheen().y()),
                      finite(l->sheen().z()));
        mat.layers.translucency = finite(l->translucency());
      }
      mat.wrap_s = convert_wrap(cm->wrap_s());
      mat.wrap_t = convert_wrap(cm->wrap_t());
      mat.texture_filter = convert_filter(cm->texture_filter());
      mat.unlit = cm->unlit();
      mat.additive = cm->additive();

      bool slot_ok = true;
      mat.texture = resolve_slot(cm->albedo_tex(), slot_ok);
      mat.emission_texture = resolve_slot(cm->emission_tex(), slot_ok);
      mat.normal_texture = resolve_slot(cm->normal_tex(), slot_ok);
      (void)resolve_slot(cm->opacity_tex(), slot_ok);
      mat.orm_texture = resolve_slot(cm->orm_tex(), slot_ok);
      if (!slot_ok) {
        return fail(
            "cooked model texture slot references invalid embedded image");
      }
      model->materials_.push_back(std::move(mat));
    }
  }

  // 4. Meshes & aligned vertex/index blobs.
  const uint8_t* vblob =
      fbs->vertex_blob() ? fbs->vertex_blob()->data() : nullptr;
  const size_t vblob_size = fbs->vertex_blob() ? fbs->vertex_blob()->size() : 0;
  const uint8_t* iblob =
      fbs->index_blob() ? fbs->index_blob()->data() : nullptr;
  const size_t iblob_size = fbs->index_blob() ? fbs->index_blob()->size() : 0;

  if (const auto* meshes = fbs->meshes()) {
    struct SharedGeometryKey {
      uint64_t vertex_offset = 0;
      uint32_t vertex_count = 0;
      uint64_t index_offset = 0;
      uint32_t index_count = 0;
      uint8_t index_format = 0;
      bool skinned = false;

      bool operator==(const SharedGeometryKey&) const = default;
    };
    struct SharedGeometryKeyHash {
      size_t operator()(const SharedGeometryKey& k) const noexcept {
        size_t h = std::hash<uint64_t>{}(k.vertex_offset);
        h ^= std::hash<uint32_t>{}(k.vertex_count) + 0x9e3779b9u + (h << 6) +
             (h >> 2);
        h ^= std::hash<uint64_t>{}(k.index_offset) + 0x9e3779b9u + (h << 6) +
             (h >> 2);
        h ^= std::hash<uint32_t>{}(k.index_count) + 0x9e3779b9u + (h << 6) +
             (h >> 2);
        h ^= std::hash<uint8_t>{}(k.index_format) + 0x9e3779b9u + (h << 6) +
             (h >> 2);
        h ^= std::hash<bool>{}(k.skinned) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
      }
    };
    std::unordered_map<SharedGeometryKey,
                       std::vector<std::shared_ptr<MeshGeometry>>,
                       SharedGeometryKeyHash>
        geometry_cache;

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

      const glm::vec3 bmin = to_vec3(cm->bounds_min());
      const glm::vec3 bmax = to_vec3(cm->bounds_max());
      std::vector<MeshCluster> parsed_clusters;
      if (const auto* clusters = cm->clusters()) {
        parsed_clusters.reserve(clusters->size());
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
          parsed_clusters.push_back(mc);
        }
      }

      const SharedGeometryKey geo_key{
          cm->vertex_offset(),
          cm->vertex_count(),
          cm->index_offset(),
          cm->index_count(),
          static_cast<uint8_t>(cm->index_format()),
          cm->skinned(),
      };
      std::shared_ptr<MeshGeometry> geo;
      if (auto cache_it = geometry_cache.find(geo_key);
          cache_it != geometry_cache.end()) {
        for (const auto& candidate : cache_it->second) {
          if (candidate->bounds_min != bmin || candidate->bounds_max != bmax ||
              candidate->clusters.size() != parsed_clusters.size()) {
            continue;
          }
          bool clusters_match = true;
          for (size_t ci = 0; ci < parsed_clusters.size(); ++ci) {
            const auto& a = candidate->clusters[ci];
            const auto& b = parsed_clusters[ci];
            if (a.first_index != b.first_index ||
                a.index_count != b.index_count ||
                a.bounds_min != b.bounds_min || a.bounds_max != b.bounds_max) {
              clusters_match = false;
              break;
            }
          }
          if (clusters_match) {
            geo = candidate;
            break;
          }
        }
      }

      if (!geo) {
        geo = std::make_shared<MeshGeometry>();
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
        geo->bounds_min = bmin;
        geo->bounds_max = bmax;
        geo->skinned = cm->skinned();
        geo->clusters = std::move(parsed_clusters);
        geometry_cache[geo_key].push_back(geo);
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
              ac.scales.push_back(
                  to_vec3(ch->scales()->Get(k), glm::vec3(1.0f)));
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
