// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "asset_preview_renderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>
#include <unordered_map>

#include "meshoptimizer/src/meshoptimizer.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/project.h"
#include "properties/model.h"
#include "properties/primitives.h"
#include "properties/texture2d.h"

namespace Mercury {

namespace {

namespace fs = std::filesystem;

inline float SrgbToLinearChan(float v) {
  v = std::clamp(v, 0.0f, 1.0f);
  return v <= 0.04045f ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

inline glm::vec3 SrgbToLinear(const glm::vec3& c) {
  return {SrgbToLinearChan(c.r), SrgbToLinearChan(c.g), SrgbToLinearChan(c.b)};
}

inline uint8_t LinearToSrgbByte(float v) {
  v = std::clamp(v, 0.0f, 1.0f);
  const float s = v <= 0.0031308f
                      ? (v * 12.92f)
                      : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
  return static_cast<uint8_t>(std::clamp(s * 255.0f + 0.5f, 0.0f, 255.0f));
}

glm::vec3 AverageImageLinearColor(const ImageData& img) {
  if (img.width <= 0 || img.height <= 0 ||
      img.pixels.size() < static_cast<size_t>(img.width) * img.height * 4u) {
    return glm::vec3(1.0f);
  }
  const int step_x = std::max(1, img.width / 32);
  const int step_y = std::max(1, img.height / 32);
  double sr = 0.0, sg = 0.0, sb = 0.0, sw = 0.0;
  for (int y = 0; y < img.height; y += step_y) {
    for (int x = 0; x < img.width; x += step_x) {
      const uint8_t* p =
          img.pixels.data() + (static_cast<size_t>(y) * img.width + x) * 4u;
      const double a = p[3] / 255.0;
      if (a < 0.05) continue;
      sr += SrgbToLinearChan(p[0] / 255.0f) * a;
      sg += SrgbToLinearChan(p[1] / 255.0f) * a;
      sb += SrgbToLinearChan(p[2] / 255.0f) * a;
      sw += a;
    }
  }
  if (sw <= 1e-6) return glm::vec3(1.0f);
  return glm::vec3(static_cast<float>(sr / sw), static_cast<float>(sg / sw),
                   static_cast<float>(sb / sw));
}

void DownscaleToThumb(const uint8_t* src, int sw, int sh, int max_side,
                      std::vector<uint8_t>& dst, int& dw, int& dh) {
  dw = sw;
  dh = sh;
  if (sw > max_side || sh > max_side) {
    const double s = std::min(static_cast<double>(max_side) / sw,
                              static_cast<double>(max_side) / sh);
    dw = std::max(1, static_cast<int>(std::round(sw * s)));
    dh = std::max(1, static_cast<int>(std::round(sh * s)));
  }
  dst.resize(static_cast<size_t>(dw) * dh * 4u);
  for (int y = 0; y < dh; ++y) {
    const int sy = std::clamp(y * sh / dh, 0, sh - 1);
    for (int x = 0; x < dw; ++x) {
      const int sx = std::clamp(x * sw / dw, 0, sw - 1);
      std::memcpy(dst.data() + (static_cast<size_t>(y) * dw + x) * 4u,
                  src + (static_cast<size_t>(sy) * sw + sx) * 4u, 4u);
    }
  }
}

void NormalizeProxyToUnitSphere(PreviewProxyMesh& proxy) {
  if (proxy.vertices.empty()) return;
  glm::vec3 bmin(std::numeric_limits<float>::infinity());
  glm::vec3 bmax(-std::numeric_limits<float>::infinity());
  for (const auto& v : proxy.vertices) {
    if (!std::isfinite(v.pos.x) || !std::isfinite(v.pos.y) ||
        !std::isfinite(v.pos.z)) {
      continue;
    }
    bmin = glm::min(bmin, v.pos);
    bmax = glm::max(bmax, v.pos);
  }
  if (!std::isfinite(bmin.x)) {
    bmin = glm::vec3(-0.5f);
    bmax = glm::vec3(0.5f);
  }
  const glm::vec3 center = 0.5f * (bmin + bmax);
  float max_r2 = 0.0f;
  for (const auto& v : proxy.vertices) {
    const glm::vec3 d = v.pos - center;
    const float r2 = glm::dot(d, d);
    if (std::isfinite(r2)) max_r2 = std::max(max_r2, r2);
  }
  const float inv_r = max_r2 > 1e-10f ? (1.0f / std::sqrt(max_r2)) : 1.0f;
  for (auto& v : proxy.vertices) {
    v.pos = (v.pos - center) * inv_r;
    const float nl = glm::length(v.normal);
    if (std::isfinite(nl) && nl > 1e-5f) {
      v.normal /= nl;
    } else {
      v.normal = glm::vec3(0.0f, 1.0f, 0.0f);
    }
  }
}

void EnforceTriangleCapAndCompact(PreviewProxyMesh& proxy, size_t max_tris) {
  const size_t cur_tris = proxy.indices.size() / 3u;
  if (cur_tris > max_tris && max_tris > 0) {
    std::vector<uint32_t> thinned;
    thinned.reserve(max_tris * 3u);
    const double stride = static_cast<double>(cur_tris) / max_tris;
    for (size_t i = 0; i < max_tris; ++i) {
      const size_t t =
          std::min(cur_tris - 1, static_cast<size_t>(std::floor(i * stride)));
      thinned.push_back(proxy.indices[t * 3 + 0]);
      thinned.push_back(proxy.indices[t * 3 + 1]);
      thinned.push_back(proxy.indices[t * 3 + 2]);
    }
    proxy.indices = std::move(thinned);
    proxy.stats.simplified = true;
  }

  if (proxy.indices.empty() || proxy.vertices.empty()) return;
  std::vector<uint32_t> remap(proxy.vertices.size(), 0);
  const size_t unique_verts = meshopt_optimizeVertexFetchRemap(
      remap.data(), proxy.indices.data(), proxy.indices.size(),
      proxy.vertices.size());
  std::vector<PreviewProxyVertex> compact_verts(unique_verts);
  meshopt_remapVertexBuffer(compact_verts.data(), proxy.vertices.data(),
                            proxy.vertices.size(), sizeof(PreviewProxyVertex),
                            remap.data());
  meshopt_remapIndexBuffer(proxy.indices.data(), proxy.indices.data(),
                           proxy.indices.size(), remap.data());
  proxy.vertices = std::move(compact_verts);
  proxy.stats.preview_triangles = proxy.indices.size() / 3u;
}

void AppendModelToProxy(const Model& model, const glm::mat4& root_transform,
                        size_t triangle_budget, PreviewProxyMesh& out,
                        std::atomic<bool>* cancel) {
  const uint32_t mat_base = static_cast<uint32_t>(out.materials.size());
  for (const auto& mat : model.Materials()) {
    PreviewProxyMaterial pm;
    glm::vec3 col = SrgbToLinear(glm::vec3(mat.color));
    if (mat.texture) {
      col *= AverageImageLinearColor(*mat.texture);
    }
    pm.base_color = col;
    pm.emission = mat.emission;
    pm.metallic = mat.metallic;
    pm.smoothness = mat.smoothness;
    pm.double_sided = mat.double_sided;
    out.materials.push_back(std::move(pm));
  }
  if (model.Materials().empty()) {
    out.materials.push_back(PreviewProxyMaterial{});
  }

  size_t total_tris = 0;
  for (const auto& mesh : model.Meshes()) {
    if (mesh.geometry) total_tris += mesh.geometry->indices.size() / 3u;
  }
  if (total_tris == 0) return;

  const bool need_simplify = total_tris > triangle_budget;
  if (need_simplify) out.stats.simplified = true;
  const double ratio =
      need_simplify ? (static_cast<double>(triangle_budget) / total_tris) : 1.0;
  const auto& globals = model.BindGlobals();

  for (const auto& mesh : model.Meshes()) {
    if (cancel && cancel->load(std::memory_order_relaxed)) return;
    if (!mesh.geometry || mesh.geometry->vertices.empty() ||
        mesh.geometry->indices.size() < 3) {
      continue;
    }
    const auto& src_v = mesh.geometry->vertices;
    const auto& src_i = mesh.geometry->indices;
    const size_t mesh_tris = src_i.size() / 3u;

    // Validate indices safely before passing to meshoptimizer.
    bool valid_indices = true;
    for (uint32_t idx : src_i) {
      if (idx >= src_v.size()) {
        valid_indices = false;
        break;
      }
    }
    if (!valid_indices) continue;

    std::vector<uint32_t> chosen_indices;
    if (!need_simplify || mesh_tris <= 12) {
      chosen_indices = src_i;
    } else {
      const size_t target_tris = std::max<size_t>(
          4, static_cast<size_t>(std::round(mesh_tris * ratio)));
      const size_t target_idx = target_tris * 3u;
      chosen_indices.resize(src_i.size());
      size_t out_idx_count = 0;
      if (ratio < 0.25) {
        out_idx_count = meshopt_simplifySloppy(
            chosen_indices.data(), src_i.data(), src_i.size(),
            &src_v[0].position.x, src_v.size(), sizeof(ModelVertex), target_idx,
            0.5f, nullptr);
      } else {
        out_idx_count = meshopt_simplify(chosen_indices.data(), src_i.data(),
                                         src_i.size(), &src_v[0].position.x,
                                         src_v.size(), sizeof(ModelVertex),
                                         target_idx, 0.05f, 0, nullptr);
        if (out_idx_count > target_idx * 2u) {
          out_idx_count = meshopt_simplifySloppy(
              chosen_indices.data(), src_i.data(), src_i.size(),
              &src_v[0].position.x, src_v.size(), sizeof(ModelVertex),
              target_idx, 0.5f, nullptr);
        }
      }
      if (out_idx_count >= 3) {
        chosen_indices.resize(out_idx_count);
      } else {
        // Fallback: keep a few strided triangles so the mesh doesn't vanish.
        chosen_indices.clear();
        const size_t keep =
            std::min(mesh_tris, std::max<size_t>(4, target_tris));
        const double step = static_cast<double>(mesh_tris) / keep;
        for (size_t k = 0; k < keep; ++k) {
          const size_t t = std::min(mesh_tris - 1,
                                    static_cast<size_t>(std::floor(k * step)));
          chosen_indices.push_back(src_i[t * 3 + 0]);
          chosen_indices.push_back(src_i[t * 3 + 1]);
          chosen_indices.push_back(src_i[t * 3 + 2]);
        }
      }
    }

    // Compact only the vertices actually referenced by `chosen_indices`.
    std::vector<uint32_t> remap(src_v.size(), 0);
    const size_t used_verts =
        meshopt_optimizeVertexFetchRemap(remap.data(), chosen_indices.data(),
                                         chosen_indices.size(), src_v.size());
    if (used_verts == 0) continue;

    glm::mat4 world = root_transform;
    if (mesh.node >= 0 && static_cast<size_t>(mesh.node) < globals.size()) {
      world = root_transform * globals[static_cast<size_t>(mesh.node)];
    }
    const glm::mat3 normal_mat = glm::transpose(glm::inverse(glm::mat3(world)));
    const uint32_t mat_idx =
        mat_base +
        static_cast<uint32_t>(mesh.material >= 0 &&
                                      static_cast<size_t>(mesh.material) <
                                          model.Materials().size()
                                  ? mesh.material
                                  : 0);

    const uint32_t v_base = static_cast<uint32_t>(out.vertices.size());
    out.vertices.resize(v_base + used_verts);
    for (size_t vi = 0; vi < src_v.size(); ++vi) {
      const uint32_t dst_i = remap[vi];
      if (dst_i == ~0u || dst_i >= used_verts) continue;
      PreviewProxyVertex pv;
      pv.pos = glm::vec3(world * glm::vec4(src_v[vi].position, 1.0f));
      const glm::vec3 wn = normal_mat * src_v[vi].normal;
      const float nl = glm::length(wn);
      pv.normal = (std::isfinite(nl) && nl > 1e-5f)
                      ? (wn / nl)
                      : glm::vec3(0.0f, 1.0f, 0.0f);
      pv.uv = src_v[vi].uv;
      pv.material_idx = mat_idx;
      out.vertices[v_base + dst_i] = pv;
    }

    const size_t i_base = out.indices.size();
    out.indices.resize(i_base + chosen_indices.size());
    for (size_t ii = 0; ii < chosen_indices.size(); ++ii) {
      const uint32_t mapped = remap[chosen_indices[ii]];
      out.indices[i_base + ii] = v_base + mapped;
    }
  }
}

void AppendPrimitiveToProxy(const Mesh& mesh, const glm::mat4& world,
                            uint32_t mat_idx, PreviewProxyMesh& out) {
  if (mesh.vertices_.empty() || mesh.indices_.size() < 3) return;
  const glm::mat3 normal_mat = glm::transpose(glm::inverse(glm::mat3(world)));
  const uint32_t v_base = static_cast<uint32_t>(out.vertices.size());
  out.vertices.reserve(v_base + mesh.vertices_.size());
  for (const auto& v : mesh.vertices_) {
    PreviewProxyVertex pv;
    pv.pos = glm::vec3(world * glm::vec4(v.position, 1.0f));
    const glm::vec3 wn = normal_mat * v.normal;
    const float nl = glm::length(wn);
    pv.normal = (std::isfinite(nl) && nl > 1e-5f) ? (wn / nl)
                                                  : glm::vec3(0.0f, 1.0f, 0.0f);
    pv.uv = v.uv;
    pv.material_idx = mat_idx;
    out.vertices.push_back(pv);
  }
  out.indices.reserve(out.indices.size() + mesh.indices_.size());
  for (uint32_t idx : mesh.indices_) {
    out.indices.push_back(v_base + idx);
  }
}

PreviewProxyMaterial LoadMaterialAssetProps(
    const std::shared_ptr<Project>& project, const Asset& asset,
    bool load_albedo_thumb) {
  PreviewProxyMaterial pm;
  if (const auto* v = asset.properties.Get("color")) {
    if (const auto* c = v->Get<mtext::Color>()) {
      pm.base_color = SrgbToLinear(glm::vec3(c->rgba));
    }
  } else if (const auto* v = asset.properties.Get("albedo")) {
    if (const auto* c = v->Get<mtext::Color>()) {
      pm.base_color = SrgbToLinear(glm::vec3(c->rgba));
    }
  }
  if (const auto* v = asset.properties.Get("emission")) {
    if (const auto* c = v->Get<mtext::Color>()) {
      pm.emission = glm::vec3(c->rgba);
    }
  }
  pm.metallic =
      static_cast<float>(asset.properties.GetFloat("metallic", pm.metallic));
  pm.smoothness = static_cast<float>(
      asset.properties.GetFloat("smoothness", pm.smoothness));
  pm.double_sided = asset.properties.GetBool("double_sided", false);

  if (load_albedo_thumb && project) {
    std::string tex_res;
    if (const auto* v = asset.properties.Get("albedo_texture")) {
      if (const auto* r = v->Get<mtext::Resource>()) tex_res = r->path;
    } else if (const auto* v = asset.properties.Get("texture")) {
      if (const auto* r = v->Get<mtext::Resource>()) tex_res = r->path;
    }
    if (!tex_res.empty()) {
      const fs::path tex_abs = project->Resolve(tex_res);
      int tw = 0, th = 0, ch = 0;
      if (stbi_uc* px = LoadImageFile(tex_abs.string(), &tw, &th, &ch, 4)) {
        if (tw > 0 && th > 0) {
          DownscaleToThumb(px, tw, th, 128, pm.tex_rgba, pm.tex_w, pm.tex_h);
        }
        stbi_image_free(px);
      }
    }
  }
  return pm;
}

std::shared_ptr<PreviewProxyMesh> BuildModelProxy(
    const std::shared_ptr<Project>& project, const fs::path& abs_path,
    std::atomic<float>* progress, std::atomic<bool>* cancel) {
  auto out = std::make_shared<PreviewProxyMesh>();
  ModelImportSettings defaults;
  if (project) defaults.allowed_root = project->GetRoot();
  ModelImportSettings settings =
      ModelImportSettings::ForFile(abs_path.string(), defaults);
  if (project) settings.allowed_root = project->GetRoot();

  std::string merr;
  auto model =
      Model::Load(abs_path.string(), settings, &merr, progress, cancel);
  if (cancel && cancel->load(std::memory_order_relaxed)) return nullptr;
  if (!model) {
    out->error = merr.empty() ? "Failed to load 3D model" : merr;
    return out;
  }

  out->stats.meshes = static_cast<int>(model->Meshes().size());
  out->stats.materials = static_cast<int>(model->Materials().size());
  out->stats.nodes = static_cast<int>(model->Nodes().size());
  out->stats.animations = static_cast<int>(model->Clips().size());
  for (const auto& mesh : model->Meshes()) {
    if (!mesh.geometry) continue;
    out->stats.vertices += mesh.geometry->vertices.size();
    out->stats.triangles += mesh.geometry->indices.size() / 3u;
    if (mesh.geometry->skinned || !mesh.bones.empty()) {
      out->stats.skinned = true;
    }
  }
  out->stats.bounds_min = model->BoundsMin();
  out->stats.bounds_max = model->BoundsMax();
  out->stats.dimensions =
      glm::max(glm::vec3(0.0f), out->stats.bounds_max - out->stats.bounds_min);
  for (size_t i = 0; i < model->Materials().size() && i < 16; ++i) {
    const std::string& mn = model->Materials()[i].name;
    out->stats.material_names.push_back(
        mn.empty() ? ("Material " + std::to_string(i)) : mn);
  }
  for (size_t i = 0; i < model->Clips().size() && i < 16; ++i) {
    out->stats.animation_names.push_back(model->Clips()[i].name);
  }

  AppendModelToProxy(*model, glm::mat4(1.0f), kMaxPreviewTriangles, *out,
                     cancel);
  if (cancel && cancel->load(std::memory_order_relaxed)) return nullptr;
  EnforceTriangleCapAndCompact(*out, kMaxPreviewTriangles);
  NormalizeProxyToUnitSphere(*out);
  return out;
}

std::shared_ptr<PreviewProxyMesh> BuildMaterialProxy(
    const std::shared_ptr<Project>& project, const fs::path& abs_path) {
  auto out = std::make_shared<PreviewProxyMesh>();
  Asset asset;
  std::string err;
  if (!LoadAssetFile(abs_path, asset, &err) || asset.type != "Material") {
    out->error = err;
    return out;
  }
  out->materials.push_back(LoadMaterialAssetProps(project, asset, true));
  const Mesh sphere = Primitives::Sphere(glm::vec4(1.0f), 28, 18);
  AppendPrimitiveToProxy(sphere, glm::mat4(1.0f), 0, *out);
  NormalizeProxyToUnitSphere(*out);
  out->stats.preview_triangles = out->indices.size() / 3u;
  return out;
}

glm::mat4 NodeLocalMatrix(const MapNode& node) {
  glm::vec3 pos(0.0f);
  glm::vec3 rot_deg(0.0f);
  glm::vec3 scl(1.0f);
  if (const auto* tf = node.FindComponent("Transform")) {
    if (const auto* v = tf->properties.Get("position")) {
      if (const auto* g = v->Get<glm::vec3>()) pos = *g;
    }
    if (const auto* v = tf->properties.Get("rotation")) {
      if (const auto* g = v->Get<glm::vec3>()) rot_deg = *g;
    }
    if (const auto* v = tf->properties.Get("scale")) {
      if (const auto* g = v->Get<glm::vec3>()) scl = *g;
    }
  }
  const glm::quat q = glm::quat(glm::radians(rot_deg));
  return glm::translate(glm::mat4(1.0f), pos) * glm::mat4_cast(q) *
         glm::scale(glm::mat4(1.0f), scl);
}

std::shared_ptr<PreviewProxyMesh> BuildPrefabProxy(
    const std::shared_ptr<Project>& project, const fs::path& abs_path,
    std::atomic<bool>* cancel) {
  auto out = std::make_shared<PreviewProxyMesh>();
  Map prefab;
  std::string err;
  if (!prefab.Load(abs_path, &err)) {
    out->error = err;
    return out;
  }

  std::function<void(const MapNode*, const glm::mat4&)> walk =
      [&](const MapNode* node, const glm::mat4& parent_m) {
        if (!node || !node->active) return;
        if (cancel && cancel->load(std::memory_order_relaxed)) return;
        const glm::mat4 world = parent_m * NodeLocalMatrix(*node);
        if (const auto* mr = node->FindComponent("MeshRenderer")) {
          const std::string shape = mr->properties.GetString("mesh", "cube");
          if (shape == "model") {
            std::string mres;
            if (const auto* v = mr->properties.Get("model")) {
              if (const auto* r = v->Get<mtext::Resource>()) mres = r->path;
            }
            if (!mres.empty() && project) {
              const fs::path mabs = project->Resolve(mres);
              ModelImportSettings defaults;
              defaults.allowed_root = project->GetRoot();
              auto settings =
                  ModelImportSettings::ForFile(mabs.string(), defaults);
              settings.allowed_root = project->GetRoot();
              if (auto model = Model::Load(mabs.string(), settings, nullptr,
                                           nullptr, cancel)) {
                AppendModelToProxy(*model, world, kMaxPreviewTriangles / 2,
                                   *out, cancel);
              }
            }
          } else {
            PreviewProxyMaterial pm;
            if (const auto* v = mr->properties.Get("material"); v && project) {
              if (const auto* r = v->Get<mtext::Resource>();
                  r && !r->path.empty()) {
                Asset mat_asset;
                if (LoadAssetFile(project->Resolve(r->path), mat_asset)) {
                  pm = LoadMaterialAssetProps(project, mat_asset, false);
                }
              }
            }
            const uint32_t mi = static_cast<uint32_t>(out->materials.size());
            out->materials.push_back(std::move(pm));
            Mesh prim;
            if (shape == "sphere")
              prim = Primitives::Sphere(glm::vec4(1.0f), 20, 12);
            else if (shape == "capsule")
              prim = Primitives::Capsule(glm::vec4(1.0f), 16, 6);
            else if (shape == "cylinder")
              prim = Primitives::Cylinder(glm::vec4(1.0f), 20);
            else if (shape == "plane")
              prim = Primitives::Plane(glm::vec4(1.0f));
            else if (shape == "quad")
              prim = Primitives::Quad(glm::vec4(1.0f));
            else
              prim = Primitives::Cube(glm::vec4(1.0f));
            AppendPrimitiveToProxy(prim, world, mi, *out);
          }
        }
        for (const auto& ch : node->children) {
          walk(ch.get(), world);
        }
      };

  walk(prefab.GetRoot(), glm::mat4(1.0f));
  if (cancel && cancel->load(std::memory_order_relaxed)) return nullptr;
  EnforceTriangleCapAndCompact(*out, kMaxPreviewTriangles);
  NormalizeProxyToUnitSphere(*out);
  return out;
}

inline glm::vec3 ShadeStudio(const glm::vec3& normal, const glm::vec3& view_dir,
                             const glm::vec3& key_dir, const glm::vec3& rim_dir,
                             const glm::vec3& albedo_lin,
                             const PreviewProxyMaterial& mat) {
  const float ndl = std::max(0.0f, glm::dot(normal, key_dir));
  const float wrap_ndl =
      std::max(0.0f, (glm::dot(normal, key_dir) + 0.25f) / 1.25f);
  const float hemi = normal.y * 0.5f + 0.5f;
  const glm::vec3 ambient = glm::mix(glm::vec3(0.08f, 0.09f, 0.11f),
                                     glm::vec3(0.24f, 0.28f, 0.36f), hemi);
  const glm::vec3 key_col(1.05f, 1.00f, 0.94f);
  const glm::vec3 rim_col(0.32f, 0.42f, 0.58f);
  const float rim_ndl = std::max(0.0f, glm::dot(normal, rim_dir));

  const float metallic = std::clamp(mat.metallic, 0.0f, 1.0f);
  const float smooth = std::clamp(mat.smoothness, 0.0f, 1.0f);
  const glm::vec3 diff_albedo = albedo_lin * (1.0f - metallic * 0.85f);
  const glm::vec3 spec_tint = glm::mix(glm::vec3(0.04f), albedo_lin, metallic);

  const glm::vec3 half_v = glm::normalize(key_dir + view_dir);
  const float ndh = std::max(0.0f, glm::dot(normal, half_v));
  const float shininess = 6.0f + smooth * smooth * 96.0f;
  const float spec = std::pow(ndh, shininess) * (0.25f + smooth * 0.95f);

  const float fresnel =
      std::pow(1.0f - std::max(0.0f, glm::dot(normal, view_dir)), 3.0f);

  glm::vec3 col = diff_albedo * (ambient + key_col * wrap_ndl +
                                 rim_col * (rim_ndl * 0.45f)) +
                  spec_tint * (key_col * (spec * (0.3f + 0.7f * ndl)) +
                               ambient * (fresnel * (0.25f + 0.5f * smooth))) +
                  mat.emission;
  // Soft Reinhard tone curve to prevent harsh clipping on bright speculars.
  col = col / (glm::vec3(1.0f) + col * 0.55f);
  return col;
}

inline glm::vec3 SampleThumbLinear(const PreviewProxyMaterial& mat,
                                   const glm::vec2& uv) {
  if (mat.tex_w <= 0 || mat.tex_h <= 0 || mat.tex_rgba.empty()) {
    return mat.base_color;
  }
  const float u = uv.x - std::floor(uv.x);
  const float v = uv.y - std::floor(uv.y);
  const int x = std::clamp(static_cast<int>(u * mat.tex_w), 0, mat.tex_w - 1);
  const int y = std::clamp(static_cast<int>(v * mat.tex_h), 0, mat.tex_h - 1);
  const uint8_t* p =
      mat.tex_rgba.data() + (static_cast<size_t>(y) * mat.tex_w + x) * 4u;
  return mat.base_color * glm::vec3(SrgbToLinearChan(p[0] / 255.0f),
                                    SrgbToLinearChan(p[1] / 255.0f),
                                    SrgbToLinearChan(p[2] / 255.0f));
}

inline float EdgeFn(float ax, float ay, float bx, float by, float cx,
                    float cy) {
  return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
}

}  // namespace

std::shared_ptr<PreviewProxyMesh> BuildAssetPreviewProxy(
    const std::shared_ptr<Project>& project, const std::string& /*res_path*/,
    const fs::path& abs_path, const std::string& ext,
    std::atomic<float>* progress, std::atomic<bool>* cancel) {
  if (ext == ".masset") {
    return BuildMaterialProxy(project, abs_path);
  }
  if (ext == ".mprefab") {
    return BuildPrefabProxy(project, abs_path, cancel);
  }
  return BuildModelProxy(project, abs_path, progress, cancel);
}

bool RasterizePreviewProxy(const PreviewProxyMesh& proxy, int width, int height,
                           float yaw_deg, float pitch_deg, float zoom,
                           bool swap_rb, std::vector<uint8_t>& out_pixels) {
  if (width <= 0 || height <= 0 || !proxy.HasGeometry()) return false;

  const size_t px_count = static_cast<size_t>(width) * height;
  out_pixels.resize(px_count * 4u);

  // Subtle vertical slate studio gradient (#1E222B -> #13161C).
  for (int y = 0; y < height; ++y) {
    const float t = height > 1
                        ? static_cast<float>(y) / static_cast<float>(height - 1)
                        : 0.0f;
    const uint8_t r = static_cast<uint8_t>(30.0f * (1.0f - t) + 19.0f * t);
    const uint8_t g = static_cast<uint8_t>(34.0f * (1.0f - t) + 22.0f * t);
    const uint8_t b = static_cast<uint8_t>(43.0f * (1.0f - t) + 28.0f * t);
    uint8_t* row = out_pixels.data() + static_cast<size_t>(y) * width * 4u;
    const uint8_t c0 = swap_rb ? b : r;
    const uint8_t c2 = swap_rb ? r : b;
    for (int x = 0; x < width; ++x) {
      row[0] = c0;
      row[1] = g;
      row[2] = c2;
      row[3] = 255;
      row += 4;
    }
  }

  std::vector<float> zbuf(px_count, 1.0f);

  const float fov_deg = 40.0f;
  const float safe_zoom = std::clamp(zoom, 0.35f, 3.5f);
  const float base_dist =
      (1.0f / std::sin(glm::radians(fov_deg * 0.5f))) * 1.12f;
  const float dist = base_dist / safe_zoom;
  const float clamped_pitch = std::clamp(pitch_deg, -85.0f, 85.0f);
  const float yaw = glm::radians(yaw_deg);
  const float pitch = glm::radians(clamped_pitch);
  const glm::vec3 cam_dir(std::cos(pitch) * std::sin(yaw), std::sin(pitch),
                          std::cos(pitch) * std::cos(yaw));
  const glm::vec3 eye = cam_dir * dist;
  const glm::vec3 up(0.0f, 1.0f, 0.0f);
  const glm::mat4 view = glm::lookAt(eye, glm::vec3(0.0f), up);
  const float near_clip = std::max(0.02f, dist * 0.02f);
  const float far_clip = std::max(50.0f, dist * 6.0f);
  const glm::mat4 proj =
      glm::perspective(glm::radians(fov_deg),
                       static_cast<float>(width) / static_cast<float>(height),
                       near_clip, far_clip);
  const glm::mat4 vp = proj * view;

  // Camera-anchored 3-point studio lighting so orbiting reveals every face
  // cleanly while still feeling grounded with hemisphere ambient.
  const glm::vec3 cam_forward = glm::normalize(-eye);
  const glm::vec3 cam_right = glm::normalize(glm::cross(cam_forward, up));
  const glm::vec3 cam_up = glm::cross(cam_right, cam_forward);
  const glm::vec3 key_dir =
      glm::normalize(cam_right * 0.55f + cam_up * 0.72f - cam_forward * 0.42f);
  const glm::vec3 rim_dir =
      glm::normalize(-cam_right * 0.75f + cam_up * 0.35f + cam_forward * 0.55f);

  bool any_textured = false;
  for (const auto& m : proxy.materials) {
    if (m.tex_w > 0 && m.tex_h > 0 && !m.tex_rgba.empty()) {
      any_textured = true;
      break;
    }
  }
  const size_t tri_count = proxy.indices.size() / 3u;
  const bool per_pixel = any_textured || (tri_count <= 2500);

  struct XformVert {
    glm::vec4 clip;
    float sx = 0.0f;
    float sy = 0.0f;
    float ndc_z = 1.0f;
    float inv_w = 1.0f;
    glm::vec3 shaded_lin{0.0f};
    bool behind = false;
  };

  const float half_w = 0.5f * static_cast<float>(width);
  const float half_h = 0.5f * static_cast<float>(height);
  const PreviewProxyMaterial fallback_mat;

  std::vector<XformVert> xv(proxy.vertices.size());
  for (size_t i = 0; i < proxy.vertices.size(); ++i) {
    const auto& v = proxy.vertices[i];
    const glm::vec4 clip = vp * glm::vec4(v.pos, 1.0f);
    XformVert& dst = xv[i];
    dst.clip = clip;
    if (clip.w <= 1e-4f) {
      dst.behind = true;
      continue;
    }
    const float inv_w = 1.0f / clip.w;
    dst.inv_w = inv_w;
    dst.sx = (clip.x * inv_w + 1.0f) * half_w;
    dst.sy = (1.0f - clip.y * inv_w) * half_h;
    dst.ndc_z = clip.z * inv_w;
    if (!per_pixel) {
      const PreviewProxyMaterial& mat = v.material_idx < proxy.materials.size()
                                            ? proxy.materials[v.material_idx]
                                            : fallback_mat;
      const glm::vec3 vdir = glm::normalize(eye - v.pos);
      dst.shaded_lin =
          ShadeStudio(v.normal, vdir, key_dir, rim_dir, mat.base_color, mat);
    }
  }

  for (size_t t = 0; t < tri_count; ++t) {
    const uint32_t i0 = proxy.indices[t * 3 + 0];
    const uint32_t i1 = proxy.indices[t * 3 + 1];
    const uint32_t i2 = proxy.indices[t * 3 + 2];
    if (i0 >= xv.size() || i1 >= xv.size() || i2 >= xv.size()) continue;
    const XformVert& v0 = xv[i0];
    const XformVert& v1 = xv[i1];
    const XformVert& v2 = xv[i2];
    if (v0.behind || v1.behind || v2.behind) continue;

    const auto& pv0 = proxy.vertices[i0];
    const PreviewProxyMaterial& mat = pv0.material_idx < proxy.materials.size()
                                          ? proxy.materials[pv0.material_idx]
                                          : fallback_mat;

    // Screen-space area: positive for CCW front-facing triangles in Y-down
    // viewport coordinates.
    float area = EdgeFn(v0.sx, v0.sy, v1.sx, v1.sy, v2.sx, v2.sy);
    bool flip_n = false;
    if (std::abs(area) < 1e-5f) continue;
    if (area < 0.0f) {
      if (!mat.double_sided) continue;
      flip_n = true;
    }

    const int min_x = std::max(
        0, static_cast<int>(std::floor(std::min({v0.sx, v1.sx, v2.sx}))));
    const int max_x =
        std::min(width - 1,
                 static_cast<int>(std::ceil(std::max({v0.sx, v1.sx, v2.sx}))));
    const int min_y = std::max(
        0, static_cast<int>(std::floor(std::min({v0.sy, v1.sy, v2.sy}))));
    const int max_y =
        std::min(height - 1,
                 static_cast<int>(std::ceil(std::max({v0.sy, v1.sy, v2.sy}))));
    if (min_x > max_x || min_y > max_y) continue;

    const float inv_area = 1.0f / area;
    const float e0_dx = v2.sy - v1.sy;
    const float e0_dy = -(v2.sx - v1.sx);
    const float e1_dx = v0.sy - v2.sy;
    const float e1_dy = -(v0.sx - v2.sx);
    const float e2_dx = v1.sy - v0.sy;
    const float e2_dy = -(v1.sx - v0.sx);

    const float px0 = static_cast<float>(min_x) + 0.5f;
    const float py0 = static_cast<float>(min_y) + 0.5f;
    float w0_row = EdgeFn(v1.sx, v1.sy, v2.sx, v2.sy, px0, py0);
    float w1_row = EdgeFn(v2.sx, v2.sy, v0.sx, v0.sy, px0, py0);
    float w2_row = EdgeFn(v0.sx, v0.sy, v1.sx, v1.sy, px0, py0);

    const auto& pv1 = proxy.vertices[i1];
    const auto& pv2 = proxy.vertices[i2];
    const bool has_tex =
        mat.tex_w > 0 && mat.tex_h > 0 && !mat.tex_rgba.empty();

    for (int y = min_y; y <= max_y; ++y) {
      float w0 = w0_row;
      float w1 = w1_row;
      float w2 = w2_row;
      const size_t row_off = static_cast<size_t>(y) * width;
      for (int x = min_x; x <= max_x; ++x) {
        const bool inside = (area < 0.0f)
                                ? (w0 <= 0.0f && w1 <= 0.0f && w2 <= 0.0f)
                                : (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f);
        if (inside) {
          const float b0 = w0 * inv_area;
          const float b1 = w1 * inv_area;
          const float b2 = w2 * inv_area;
          const float z = b0 * v0.ndc_z + b1 * v1.ndc_z + b2 * v2.ndc_z;
          const size_t idx = row_off + static_cast<size_t>(x);
          if (z >= 0.0f && z < zbuf[idx]) {
            zbuf[idx] = z;
            glm::vec3 col_lin;
            if (!per_pixel) {
              col_lin =
                  b0 * v0.shaded_lin + b1 * v1.shaded_lin + b2 * v2.shaded_lin;
            } else {
              const float pw0 = b0 * v0.inv_w;
              const float pw1 = b1 * v1.inv_w;
              const float pw2 = b2 * v2.inv_w;
              const float inv_pw = 1.0f / std::max(1e-8f, pw0 + pw1 + pw2);
              const float u0 = pw0 * inv_pw;
              const float u1 = pw1 * inv_pw;
              const float u2 = pw2 * inv_pw;
              glm::vec3 n = u0 * pv0.normal + u1 * pv1.normal + u2 * pv2.normal;
              if (flip_n) n = -n;
              const float nl = glm::length(n);
              n = nl > 1e-5f ? (n / nl) : glm::vec3(0.0f, 1.0f, 0.0f);
              const glm::vec3 wpos = u0 * pv0.pos + u1 * pv1.pos + u2 * pv2.pos;
              const glm::vec3 vdir = glm::normalize(eye - wpos);
              glm::vec3 albedo = mat.base_color;
              if (has_tex) {
                const glm::vec2 uv = u0 * pv0.uv + u1 * pv1.uv + u2 * pv2.uv;
                albedo = SampleThumbLinear(mat, uv);
              }
              col_lin = ShadeStudio(n, vdir, key_dir, rim_dir, albedo, mat);
            }
            uint8_t* dst = out_pixels.data() + idx * 4u;
            const uint8_t rb = LinearToSrgbByte(col_lin.r);
            const uint8_t gb = LinearToSrgbByte(col_lin.g);
            const uint8_t bb = LinearToSrgbByte(col_lin.b);
            dst[0] = swap_rb ? bb : rb;
            dst[1] = gb;
            dst[2] = swap_rb ? rb : bb;
            dst[3] = 255;
          }
        }
        w0 += e0_dx;
        w1 += e1_dx;
        w2 += e2_dx;
      }
      w0_row += e0_dy;
      w1_row += e1_dy;
      w2_row += e2_dy;
    }
  }
  return true;
}

// ------------------------------------------------ AssetPreviewManager ---

AssetPreviewManager::AssetPreviewManager() {
  worker_ = std::thread([this]() { WorkerLoop(); });
}

AssetPreviewManager::~AssetPreviewManager() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
    has_pending_ = false;
  }
  cancel_.store(true, std::memory_order_release);
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

std::shared_ptr<const PreviewProxyMesh> AssetPreviewManager::RequestOrGet(
    const std::shared_ptr<Project>& project, const std::string& res_path,
    const fs::path& abs_path, const std::string& ext, int64_t mtime_unix,
    uint64_t rev, bool* out_loading, float* out_progress) {
  if (out_loading) *out_loading = false;
  if (out_progress) *out_progress = 0.0f;

  std::lock_guard<std::mutex> lock(mutex_);
  for (auto it = lru_.begin(); it != lru_.end(); ++it) {
    if (it->res_path == res_path && it->mtime_unix == mtime_unix &&
        it->rev == rev) {
      auto found = it->proxy;
      CacheEntry entry = std::move(*it);
      lru_.erase(it);
      lru_.push_front(std::move(entry));
      return found;
    }
  }

  // Already loading or queued for this exact asset version?
  if ((has_pending_ && pending_job_.res_path == res_path &&
       pending_job_.mtime_unix == mtime_unix && pending_job_.rev == rev) ||
      (!has_pending_ && loading_.load(std::memory_order_acquire) &&
       in_flight_path_ == res_path && in_flight_mtime_ == mtime_unix &&
       in_flight_rev_ == rev)) {
    if (out_loading) *out_loading = true;
    if (out_progress) *out_progress = progress_.load(std::memory_order_relaxed);
    return nullptr;
  }

  // Cancel any stale job and enqueue the new one.
  ++active_token_;
  cancel_.store(true, std::memory_order_release);
  progress_.store(0.0f, std::memory_order_relaxed);
  pending_job_ =
      Job{project, res_path, abs_path, ext, mtime_unix, rev, active_token_};
  has_pending_ = true;
  loading_.store(true, std::memory_order_release);
  cv_.notify_one();
  if (out_loading) *out_loading = true;
  return nullptr;
}

void AssetPreviewManager::Invalidate(const std::string& res_path) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (res_path.empty()) {
    lru_.clear();
    cancel_.store(true, std::memory_order_release);
  } else {
    for (auto it = lru_.begin(); it != lru_.end();) {
      if (it->res_path == res_path) {
        it = lru_.erase(it);
      } else {
        ++it;
      }
    }
    if (in_flight_path_ == res_path) {
      cancel_.store(true, std::memory_order_release);
    }
  }
  ready_rev_.fetch_add(1, std::memory_order_release);
}

void AssetPreviewManager::WorkerLoop() {
  while (true) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this]() { return stop_ || has_pending_; });
      if (stop_) return;
      job = std::move(pending_job_);
      has_pending_ = false;
      in_flight_path_ = job.res_path;
      in_flight_mtime_ = job.mtime_unix;
      in_flight_rev_ = job.rev;
      cancel_.store(false, std::memory_order_release);
      progress_.store(0.0f, std::memory_order_relaxed);
      loading_.store(true, std::memory_order_release);
    }

    std::shared_ptr<PreviewProxyMesh> proxy = BuildAssetPreviewProxy(
        job.project, job.res_path, job.abs_path, job.ext, &progress_, &cancel_);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      const bool superseded = stop_ || job.token != active_token_ ||
                              cancel_.load(std::memory_order_acquire);
      if (!superseded && proxy) {
        for (auto it = lru_.begin(); it != lru_.end();) {
          if (it->res_path == job.res_path) {
            it = lru_.erase(it);
          } else {
            ++it;
          }
        }
        lru_.push_front(CacheEntry{job.res_path, job.mtime_unix, job.rev,
                                   std::move(proxy)});
        while (lru_.size() > kMaxCacheEntries) {
          lru_.pop_back();
        }
        ready_rev_.fetch_add(1, std::memory_order_release);
      }
      if (!has_pending_) {
        in_flight_path_.clear();
        loading_.store(false, std::memory_order_release);
        progress_.store(1.0f, std::memory_order_relaxed);
      }
    }
  }
}

}  // namespace Mercury
