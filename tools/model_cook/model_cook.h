// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_MODEL_COOK_MODEL_COOK_H
#define MERCURY_MODEL_COOK_MODEL_COOK_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Mercury::ModelCook {

// Matches Mercury::ModelVertex (96 bytes) and
// Mercury::Fbs::VertexFormat::ModelVertex96.
struct ModelVertex {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 normal = glm::vec3(0.0f, 1.0f, 0.0f);
  glm::vec2 uv = glm::vec2(0.0f);
  glm::vec4 color = glm::vec4(1.0f);
  glm::uvec4 joints = glm::uvec4(0);
  glm::vec4 weights = glm::vec4(0.0f);
  glm::vec4 tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
};
static_assert(
    sizeof(ModelVertex) == 96,
    "ModelVertex must match Mercury::Fbs::VertexFormat::ModelVertex96");

// 64-bit FNV-1a hash matching Mercury::mpack::HashPath and schemas/common.fbs.
uint64_t HashPathFnv1a(std::string_view normalized_path);

// Normalizes path separators to '/' for deterministic ResourceRef hashing.
std::string NormalizeResourcePath(std::string_view path);

struct MaterialOverride {
  std::string name;
  std::optional<glm::vec4> color;
  std::optional<float> metallic;
  std::optional<float> smoothness;
  std::optional<glm::vec3> emission;
  std::optional<float> transmission;
  std::optional<float> ior;
  std::optional<glm::vec3> transmission_color;
  std::optional<float> thickness;
  std::optional<bool> double_sided;
};

struct CookOptions {
  std::string input_path;
  std::string output_path;
  std::string inspect_json_path;  // "-" writes to stdout
  std::string source_ref;         // Optional res://... ResourceRef path
  std::filesystem::path allowed_root;

  bool optimize = false;
  bool unity_convention = false;
  bool cli_set_convention = false;
  float scale = 1.0f;
  bool cli_set_scale = false;
  bool use_file_scale = true;
  bool cli_set_use_file_scale = false;
  int max_texture_size = 8192;
  bool cli_set_max_texture_size = false;
  size_t cluster_triangles = 2048;
  size_t parallel_obj_min_bytes = 32 * 1024 * 1024;
  size_t parallel_obj_pieces = 0;
  bool embed_external_textures = true;
  bool read_mimport = true;
  bool verbose = false;
  std::vector<MaterialOverride> material_overrides;
};

struct CookStats {
  size_t node_count = 0;
  size_t material_count = 0;
  size_t mesh_count = 0;
  size_t clip_count = 0;
  size_t embedded_image_count = 0;
  size_t total_vertices = 0;
  size_t total_indices = 0;
  size_t total_clusters = 0;
  size_t vertex_blob_bytes = 0;
  size_t index_blob_bytes = 0;
  size_t output_bytes = 0;
  double cook_time_ms = 0.0;
};

struct CookResult {
  std::vector<uint8_t> flatbuffer;
  std::string inspect_json;
  CookStats stats;
};

// Imports, optionally optimizes with meshoptimizer, and serializes a source 3D
// model into a verified Mercury.Fbs.CookedModel ("MMDL") FlatBuffers binary.
bool CookModelToBuffer(const CookOptions& options, CookResult* out,
                       std::string* error);

// Runs CookModelToBuffer and writes the .mbin output (and optional
// --inspect-json).
bool CookModelToFile(const CookOptions& options, CookResult* out,
                     std::string* error);

}  // namespace Mercury::ModelCook

#endif  // MERCURY_MODEL_COOK_MODEL_COOK_H
