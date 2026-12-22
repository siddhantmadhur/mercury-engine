// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "model_cook.h"

#include <assimp/Importer.hpp>
#include <assimp/ObjMaterial.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/matrix_decompose.hpp>

#include <nlohmann/json.hpp>

#include "meshoptimizer/src/meshoptimizer.h"
#include "model_generated.h"
#include "parallel_for.h"
#include "parallel_obj.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb/stb_image_resize2.h"

namespace Mercury::ModelCook {

namespace fs = std::filesystem;

uint64_t HashPathFnv1a(std::string_view normalized_path) {
  if (normalized_path.empty()) return 0;
  uint64_t hash = 14695981039346656037ull;
  for (const char c : normalized_path) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string NormalizeResourcePath(std::string_view path) {
  std::string out(path);
  std::replace(out.begin(), out.end(), '\\', '/');
  return out;
}

namespace {

enum class TextureUse : uint8_t { kColor = 0, kData = 1, kHeight = 2 };

struct ImageData {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> pixels;  // RGBA8, width * height * 4
  bool srgb = true;
  bool from_embedded_or_synthesized = false;
  std::string source;
};

struct MeshCluster {
  uint32_t first_index = 0;
  uint32_t index_count = 0;
  glm::vec3 bounds_min = glm::vec3(0.0f);
  glm::vec3 bounds_max = glm::vec3(0.0f);
};

struct SurfaceLayers {
  float clear_coat = 0.0f;
  float clear_coat_roughness = 0.1f;
  float anisotropy = 0.0f;
  float anisotropy_rotation = 0.0f;
  glm::vec3 sheen = glm::vec3(0.0f);
  float translucency = 0.0f;
};

struct TextureSlotData {
  std::string reference;
  TextureUse use = TextureUse::kColor;
  float bump_scale = 1.0f;
  std::shared_ptr<ImageData> image;
  bool suppress_embed = false;
};

struct MaterialData {
  std::string name;
  glm::vec4 color = glm::vec4(1.0f);
  float metallic = 0.0f;
  float smoothness = 0.5f;
  glm::vec3 emission = glm::vec3(0.0f);
  float normal_scale = 1.0f;
  float ao_strength = 1.0f;
  bool transparent = false;
  bool alpha_masked = false;
  bool double_sided = false;
  float transmission = 0.0f;
  float ior = 1.5f;
  glm::vec3 transmission_color = glm::vec3(1.0f);
  float thickness = 0.0f;
  float reflectance = 0.5f;
  SurfaceLayers layers;
  int wrap_s = 0;
  int wrap_t = 0;
  bool unlit = false;
  bool additive = false;
  TextureSlotData albedo_tex;
  TextureSlotData emission_tex;
  TextureSlotData normal_tex;
  TextureSlotData opacity_tex;
  TextureSlotData orm_tex;
};

struct BoneData {
  int32_t node = -1;
  glm::mat4 offset = glm::mat4(1.0f);
};

struct MeshData {
  std::string name;
  int32_t node = -1;
  int32_t material = 0;
  std::vector<ModelVertex> vertices;
  std::vector<uint32_t> indices;
  glm::vec3 bounds_min = glm::vec3(0.0f);
  glm::vec3 bounds_max = glm::vec3(0.0f);
  bool skinned = false;
  std::vector<MeshCluster> clusters;
  std::vector<BoneData> bones;
};

struct NodeData {
  std::string name;
  int32_t parent = -1;
  std::vector<int32_t> children;
  std::vector<int32_t> meshes;
  glm::vec3 position = glm::vec3(0.0f);
  glm::quat rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
  glm::vec3 scale = glm::vec3(1.0f);

  glm::mat4 LocalMatrix() const {
    return glm::translate(glm::mat4(1.0f), position) *
           glm::mat4_cast(rotation) * glm::scale(glm::mat4(1.0f), scale);
  }
};

struct ChannelData {
  int32_t node = -1;
  std::vector<float> position_times;
  std::vector<glm::vec3> positions;
  std::vector<float> rotation_times;
  std::vector<glm::quat> rotations;
  std::vector<float> scale_times;
  std::vector<glm::vec3> scales;
};

struct ClipData {
  std::string name;
  float duration = 0.0f;
  std::vector<ChannelData> channels;
};

std::string Lower(std::string text) {
  for (char& c : text) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}

std::string Trim(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) b++;
  size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) e--;
  return std::string(sv.substr(b, e - b));
}

std::string Unquote(std::string_view sv) {
  std::string s = Trim(sv);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

std::optional<glm::vec4> ParseColorValue(std::string_view sv) {
  std::string s = Trim(sv);
  // Accepts Color(r, g, b, a) or Color(r, g, b) or [r, g, b, a]
  auto open = s.find('(');
  auto close = s.rfind(')');
  if (open == std::string::npos || close == std::string::npos ||
      close <= open) {
    open = s.find('[');
    close = s.rfind(']');
  }
  if (open == std::string::npos || close == std::string::npos ||
      close <= open) {
    return std::nullopt;
  }
  std::string inner = s.substr(open + 1, close - open - 1);
  std::vector<float> vals;
  std::stringstream ss(inner);
  std::string item;
  while (std::getline(ss, item, ',')) {
    std::string t = Trim(item);
    if (t.empty()) continue;
    char* end = nullptr;
    float v = std::strtof(t.c_str(), &end);
    if (end == t.c_str()) return std::nullopt;
    vals.push_back(v);
  }
  if (vals.size() == 3) return glm::vec4(vals[0], vals[1], vals[2], 1.0f);
  if (vals.size() == 4) return glm::vec4(vals[0], vals[1], vals[2], vals[3]);
  return std::nullopt;
}

// Lightweight sidecar parser for "<model>.mimport" matching
// Mercury::ModelImportSettings::ForFile (mtext format).
void ApplyMimportSidecar(const std::string& model_path, CookOptions& opts) {
  if (!opts.read_mimport) return;
  const std::string sidecar = model_path + ".mimport";
  std::ifstream in(sidecar);
  if (!in) return;

  enum class SectionKind { kNone, kMimport, kMaterial };
  SectionKind section = SectionKind::kNone;
  MaterialOverride current_mat;
  auto flush_mat = [&] {
    if (section == SectionKind::kMaterial && !current_mat.name.empty()) {
      opts.material_overrides.push_back(std::move(current_mat));
      current_mat = MaterialOverride{};
    }
  };

  std::string line;
  while (std::getline(in, line)) {
    // Strip ';' or '#' comments outside quotes.
    bool in_quotes = false;
    for (size_t i = 0; i < line.size(); i++) {
      if (line[i] == '"') {
        in_quotes = !in_quotes;
      } else if (!in_quotes && (line[i] == ';' || line[i] == '#')) {
        line.resize(i);
        break;
      }
    }
    std::string trimmed = Trim(line);
    if (trimmed.empty()) continue;

    if (trimmed.front() == '[' && trimmed.back() == ']') {
      std::string header = Trim(trimmed.substr(1, trimmed.size() - 2));
      bool is_array_table = false;
      if (header.size() >= 2 && header.front() == '[' && header.back() == ']') {
        is_array_table = true;
        header = Trim(header.substr(1, header.size() - 2));
      }
      if (header == "mimport.props") {
        section = SectionKind::kMimport;
      } else if (header == "material.props") {
        // Keep accumulating properties into the active [[material]] entry.
      } else {
        flush_mat();
        if (header == "mimport" || header.rfind("mimport ", 0) == 0) {
          section = SectionKind::kMimport;
        } else if (header == "material" || header.rfind("material ", 0) == 0) {
          section = SectionKind::kMaterial;
          current_mat = MaterialOverride{};
          if (!is_array_table) {
            auto name_pos = header.find("name");
            if (name_pos != std::string::npos) {
              auto eq = header.find('=', name_pos);
              if (eq != std::string::npos) {
                current_mat.name = Unquote(header.substr(eq + 1));
              }
            }
          }
        } else {
          section = SectionKind::kNone;
        }
      }
      continue;
    }

    auto eq = trimmed.find('=');
    if (eq == std::string::npos) continue;
    std::string key = Trim(trimmed.substr(0, eq));
    std::string val = Trim(trimmed.substr(eq + 1));

    if (section == SectionKind::kMimport) {
      if (key == "convention" && !opts.cli_set_convention) {
        opts.unity_convention = (Lower(Unquote(val)) == "unity");
      } else if (key == "scale" && !opts.cli_set_scale) {
        opts.scale = std::strtof(val.c_str(), nullptr);
      } else if (key == "use_file_scale" && !opts.cli_set_use_file_scale) {
        opts.use_file_scale = (Lower(val) == "true" || val == "1");
      } else if (key == "max_texture_size" && !opts.cli_set_max_texture_size) {
        opts.max_texture_size = std::atoi(val.c_str());
      }
    } else if (section == SectionKind::kMaterial) {
      if (key == "name") {
        current_mat.name = Unquote(val);
      } else if (key == "color") {
        if (auto c = ParseColorValue(val)) current_mat.color = *c;
      } else if (key == "emission") {
        if (auto c = ParseColorValue(val)) current_mat.emission = glm::vec3(*c);
      } else if (key == "metallic") {
        current_mat.metallic = std::strtof(val.c_str(), nullptr);
      } else if (key == "smoothness") {
        current_mat.smoothness = std::strtof(val.c_str(), nullptr);
      } else if (key == "transmission") {
        current_mat.transmission = std::strtof(val.c_str(), nullptr);
      } else if (key == "ior") {
        current_mat.ior = std::strtof(val.c_str(), nullptr);
      } else if (key == "transmission_color") {
        if (auto c = ParseColorValue(val))
          current_mat.transmission_color = glm::vec3(*c);
      } else if (key == "thickness") {
        current_mat.thickness = std::strtof(val.c_str(), nullptr);
      } else if (key == "double_sided") {
        current_mat.double_sided = (Lower(val) == "true" || val == "1");
      }
    }
  }
  flush_mat();
}

float LinearToSrgb(float c) {
  c = std::clamp(c, 0.0f, 1.0f);
  return c <= 0.0031308f ? c * 12.92f
                         : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

glm::mat4 ToGlm(const aiMatrix4x4& m) {
  return glm::transpose(glm::make_mat4(&m.a1));
}

void Decompose(const glm::mat4& m, glm::vec3& position, glm::quat& rotation,
               glm::vec3& scale) {
  glm::vec3 skew;
  glm::vec4 perspective;
  if (!glm::decompose(m, scale, rotation, position, skew, perspective)) {
    position = glm::vec3(m[3]);
    rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
    scale = glm::vec3(1.0f);
    return;
  }
  const float len = glm::length(rotation);
  if (!std::isfinite(len) || len < 1e-6f) {
    rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
  } else {
    rotation /= len;
  }
}

glm::vec3 FlipPosition(glm::vec3 p) { return {-p.x, p.y, -p.z}; }
glm::quat FlipRotation(glm::quat q) { return glm::quat(q.w, -q.x, q.y, -q.z); }
glm::mat4 FlipMatrix(const glm::mat4& m) {
  const glm::mat4 r =
      glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, -1.0f));
  return r * m * r;
}

std::shared_ptr<ImageData> ImageFromPixels(int width, int height,
                                           std::vector<uint8_t> pixels,
                                           std::string source, bool srgb,
                                           bool from_embedded_or_synthesized) {
  auto img = std::make_shared<ImageData>();
  img->width = width;
  img->height = height;
  img->pixels = std::move(pixels);
  img->srgb = srgb;
  img->from_embedded_or_synthesized = from_embedded_or_synthesized;
  img->source = std::move(source);
  return img;
}

std::shared_ptr<ImageData> ImageFromMemory(const uint8_t* bytes, size_t size,
                                           std::string source) {
  if (!bytes || size == 0 ||
      size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return nullptr;
  }
  int w = 0, h = 0, ch = 0;
  stbi_uc* data =
      stbi_load_from_memory(bytes, static_cast<int>(size), &w, &h, &ch, 4);
  if (!data || w <= 0 || h <= 0) {
    if (data) stbi_image_free(data);
    return nullptr;
  }
  std::vector<uint8_t> pixels(data, data + size_t(w) * size_t(h) * 4);
  stbi_image_free(data);
  return ImageFromPixels(w, h, std::move(pixels), std::move(source), true,
                         true);
}

std::shared_ptr<ImageData> ImageFromFile(const std::string& path) {
  int w = 0, h = 0, ch = 0;
  stbi_uc* data = stbi_load(path.c_str(), &w, &h, &ch, 4);
  if (!data || w <= 0 || h <= 0) {
    if (data) stbi_image_free(data);
    return nullptr;
  }
  std::vector<uint8_t> pixels(data, data + size_t(w) * size_t(h) * 4);
  stbi_image_free(data);
  return ImageFromPixels(w, h, std::move(pixels), path, true, false);
}

fs::path FindInDirectory(const fs::path& dir, const fs::path& file) {
  std::error_code ec;
  const fs::path exact = dir / file;
  if (fs::exists(exact, ec)) return exact;
  if (!fs::is_directory(dir, ec)) return {};
  const std::string wanted = Lower(file.string());
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) break;
    if (Lower(entry.path().filename().string()) == wanted) {
      return entry.path();
    }
  }
  return {};
}

std::string FindTexture(const fs::path& model_dir, const std::string& reference,
                        const fs::path& allowed_root) {
  const fs::path root = allowed_root.empty() ? model_dir : allowed_root;
  std::string name = reference;
  std::replace(name.begin(), name.end(), '\\', '/');
  const fs::path file = fs::path(name).filename();
  if (file.empty() || file == "." || file == "..") return "";
  if (!fs::path(name).is_absolute()) {
    const fs::path direct = (model_dir / name).lexically_normal();
    if (IsPathContainedIn(direct, root)) {
      if (auto found = FindInDirectory(direct.parent_path(), file);
          !found.empty() && IsPathContainedIn(found, root)) {
        return found.string();
      }
    }
  }
  fs::path dir = model_dir;
  for (int depth = 0; depth < 6 && !dir.empty(); depth++) {
    if (!IsPathContainedIn(dir, root)) break;
    for (const char* sub : {"", "Textures", "textures", "Texture", "texture"}) {
      const fs::path candidate_dir = (dir / sub).lexically_normal();
      if (!IsPathContainedIn(candidate_dir, root)) continue;
      if (auto found = FindInDirectory(candidate_dir, file);
          !found.empty() && IsPathContainedIn(found, root)) {
        return found.string();
      }
    }
    if (dir == dir.parent_path()) break;
    dir = dir.parent_path();
  }
  return "";
}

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
  std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4);
  if (image->srgb) {
    stbir_resize_uint8_srgb(image->pixels.data(), image->width, image->height,
                            0, pixels.data(), width, height, 0, STBIR_RGBA);
  } else {
    stbir_resize_uint8_linear(image->pixels.data(), image->width, image->height,
                              0, pixels.data(), width, height, 0, STBIR_RGBA);
  }
  // A texture resized to honor a model's max_texture_size is model-specific,
  // so mark it synthesized/embedded even when --external-textures is active.
  return ImageFromPixels(width, height, std::move(pixels), image->source,
                         image->srgb, true);
}

bool LooksLikeNormalMap(const ImageData& image) {
  const size_t count = size_t(image.width) * size_t(image.height);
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

std::shared_ptr<ImageData> HeightToNormalMap(const ImageData& height,
                                             float strength) {
  const int w = height.width, h = height.height;
  if (w <= 0 || h <= 0 || height.pixels.size() < size_t(w) * size_t(h) * 4) {
    return nullptr;
  }
  std::vector<float> lum(size_t(w) * size_t(h));
  for (size_t i = 0; i < lum.size(); i++) {
    lum[i] =
        (0.299f * height.pixels[i * 4 + 0] + 0.587f * height.pixels[i * 4 + 1] +
         0.114f * height.pixels[i * 4 + 2]) /
        255.0f;
  }
  auto at = [&](int x, int y) {
    return lum[size_t((y + h) % h) * size_t(w) + size_t((x + w) % w)];
  };
  std::vector<uint8_t> pixels(size_t(w) * size_t(h) * 4);
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      const float dx =
          (at(x + 1, y - 1) + 2.0f * at(x + 1, y) + at(x + 1, y + 1)) -
          (at(x - 1, y - 1) + 2.0f * at(x - 1, y) + at(x - 1, y + 1));
      const float dy =
          (at(x - 1, y - 1) + 2.0f * at(x, y - 1) + at(x + 1, y - 1)) -
          (at(x - 1, y + 1) + 2.0f * at(x, y + 1) + at(x + 1, y + 1));
      const glm::vec3 n =
          glm::normalize(glm::vec3(-dx * strength, -dy * strength, 1.0f));
      uint8_t* out = &pixels[(size_t(y) * size_t(w) + size_t(x)) * 4];
      out[0] = static_cast<uint8_t>(std::lround((n.x * 0.5f + 0.5f) * 255.0f));
      out[1] = static_cast<uint8_t>(std::lround((n.y * 0.5f + 0.5f) * 255.0f));
      out[2] = static_cast<uint8_t>(std::lround((n.z * 0.5f + 0.5f) * 255.0f));
      out[3] = 255;
    }
  }
  return ImageFromPixels(w, h, std::move(pixels), height.source + " (normals)",
                         false, true);
}

std::shared_ptr<ImageData> CompositeOpacityMask(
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
      const size_t oi = (size_t(oy) * size_t(ow) + size_t(ox)) * 4;
      const uint8_t lum = static_cast<uint8_t>(
          (static_cast<uint32_t>(opacity->pixels[oi + 0]) * 77u +
           static_cast<uint32_t>(opacity->pixels[oi + 1]) * 150u +
           static_cast<uint32_t>(opacity->pixels[oi + 2]) * 29u) >>
          8);
      const uint8_t mask_alpha =
          static_cast<uint8_t>((uint32_t(lum) * opacity->pixels[oi + 3]) / 255);
      const size_t pi = (size_t(y) * size_t(w) + size_t(x)) * 4;
      pixels[pi + 3] =
          static_cast<uint8_t>((uint32_t(pixels[pi + 3]) * mask_alpha) / 255);
    }
  }
  std::string src =
      base ? (base->source + "+" + opacity->source) : opacity->source;
  return ImageFromPixels(w, h, std::move(pixels), std::move(src), true, true);
}

bool HasCutoutAlpha(const ImageData& image) {
  const size_t count = size_t(image.width) * size_t(image.height);
  if (count == 0 || image.pixels.size() < count * 4) return false;
  const size_t step = std::max<size_t>(1, count / 8192);
  size_t samples = 0;
  size_t cutout = 0;
  for (size_t i = 0; i < count; i += step, samples++) {
    if (image.pixels[i * 4 + 3] < 128) cutout++;
  }
  return samples > 0 && cutout * 100 >= samples;
}

void ComputeMeshBounds(MeshData& mesh) {
  if (mesh.vertices.empty()) {
    mesh.bounds_min = mesh.bounds_max = glm::vec3(0.0f);
    return;
  }
  mesh.bounds_min = mesh.bounds_max = mesh.vertices[0].position;
  for (const auto& v : mesh.vertices) {
    mesh.bounds_min = glm::min(mesh.bounds_min, v.position);
    mesh.bounds_max = glm::max(mesh.bounds_max, v.position);
  }
}

void ComputeTangents(MeshData& mesh) {
  std::vector<glm::vec3> along_u(mesh.vertices.size(), glm::vec3(0.0f));
  std::vector<glm::vec3> up(mesh.vertices.size(), glm::vec3(0.0f));
  for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
    const uint32_t a = mesh.indices[i];
    const uint32_t b = mesh.indices[i + 1];
    const uint32_t c = mesh.indices[i + 2];
    if (a >= mesh.vertices.size() || b >= mesh.vertices.size() ||
        c >= mesh.vertices.size()) {
      continue;
    }
    const glm::vec3 e1 = mesh.vertices[b].position - mesh.vertices[a].position;
    const glm::vec3 e2 = mesh.vertices[c].position - mesh.vertices[a].position;
    const glm::vec2 d1 = mesh.vertices[b].uv - mesh.vertices[a].uv;
    const glm::vec2 d2 = mesh.vertices[c].uv - mesh.vertices[a].uv;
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
  for (size_t v = 0; v < mesh.vertices.size(); v++) {
    const glm::vec3 n = mesh.vertices[v].normal;
    glm::vec3 t = along_u[v] - n * glm::dot(n, along_u[v]);
    if (glm::dot(t, t) < 1e-20f) {
      t = std::abs(n.x) < 0.9f ? glm::cross(n, glm::vec3(1, 0, 0))
                               : glm::cross(n, glm::vec3(0, 1, 0));
    }
    const float t_len2 = glm::dot(t, t);
    t = t_len2 > 1e-20f ? t / std::sqrt(t_len2) : glm::vec3(1.0f, 0.0f, 0.0f);
    const float w = glm::dot(glm::cross(n, t), up[v]) < 0.0f ? -1.0f : 1.0f;
    mesh.vertices[v].tangent = glm::vec4(t, w);
  }
}

void OptimizeAndClusterMesh(MeshData& mesh, bool optimize,
                            size_t cluster_triangles) {
  mesh.clusters.clear();
  if (mesh.vertices.empty() || mesh.indices.empty()) {
    ComputeMeshBounds(mesh);
    return;
  }
  for (uint32_t idx : mesh.indices) {
    if (idx >= mesh.vertices.size()) {
      ComputeMeshBounds(mesh);
      return;
    }
  }

  // 1. Optional lossless vertex deduplication via meshoptimizer remap.
  if (optimize) {
    std::vector<uint32_t> remap(mesh.vertices.size());
    const size_t unique_vertices = meshopt_generateVertexRemap(
        remap.data(), mesh.indices.data(), mesh.indices.size(),
        mesh.vertices.data(), mesh.vertices.size(), sizeof(ModelVertex));
    if (unique_vertices > 0 && unique_vertices <= mesh.vertices.size()) {
      std::vector<uint32_t> remapped_indices(mesh.indices.size());
      std::vector<ModelVertex> remapped_vertices(unique_vertices);
      meshopt_remapIndexBuffer(remapped_indices.data(), mesh.indices.data(),
                               mesh.indices.size(), remap.data());
      meshopt_remapVertexBuffer(remapped_vertices.data(), mesh.vertices.data(),
                                mesh.vertices.size(), sizeof(ModelVertex),
                                remap.data());
      mesh.indices = std::move(remapped_indices);
      mesh.vertices = std::move(remapped_vertices);
    }
  }

  // 2. Spatial clustering for large static meshes + vertex-cache / overdraw
  //    optimization per cluster (or whole mesh when unclustered).
  const size_t triangles = mesh.indices.size() / 3;
  const size_t kClusterTris =
      std::max<size_t>(1, cluster_triangles > 0 ? cluster_triangles : 2048);
  if (!mesh.skinned && triangles >= 2 * kClusterTris) {
    std::vector<uint32_t> sorted(mesh.indices.size());
    meshopt_spatialSortTriangles(sorted.data(), mesh.indices.data(),
                                 mesh.indices.size(),
                                 &mesh.vertices[0].position.x,
                                 mesh.vertices.size(), sizeof(ModelVertex));
    for (size_t first = 0; first < triangles; first += kClusterTris) {
      const size_t count = std::min(kClusterTris, triangles - first);
      uint32_t* run = sorted.data() + first * 3;
      meshopt_optimizeVertexCache(run, run, count * 3, mesh.vertices.size());
      if (optimize) {
        meshopt_optimizeOverdraw(
            run, run, count * 3, &mesh.vertices[0].position.x,
            mesh.vertices.size(), sizeof(ModelVertex), 1.05f);
      }
      MeshCluster cluster;
      cluster.first_index = static_cast<uint32_t>(first * 3);
      cluster.index_count = static_cast<uint32_t>(count * 3);
      cluster.bounds_min = cluster.bounds_max = mesh.vertices[run[0]].position;
      for (size_t i = 0; i < count * 3; i++) {
        cluster.bounds_min =
            glm::min(cluster.bounds_min, mesh.vertices[run[i]].position);
        cluster.bounds_max =
            glm::max(cluster.bounds_max, mesh.vertices[run[i]].position);
      }
      mesh.clusters.push_back(cluster);
    }
    mesh.indices = std::move(sorted);
  } else if (optimize) {
    meshopt_optimizeVertexCache(mesh.indices.data(), mesh.indices.data(),
                                mesh.indices.size(), mesh.vertices.size());
    meshopt_optimizeOverdraw(mesh.indices.data(), mesh.indices.data(),
                             mesh.indices.size(), &mesh.vertices[0].position.x,
                             mesh.vertices.size(), sizeof(ModelVertex), 1.05f);
  }

  // 3. Vertex fetch optimization after final index ordering so sequential GPU
  //    vertex reads match triangle order while preserving cluster index runs.
  if (optimize) {
    std::vector<ModelVertex> fetched(mesh.vertices.size());
    const size_t unique_fetched = meshopt_optimizeVertexFetch(
        fetched.data(), mesh.indices.data(), mesh.indices.size(),
        mesh.vertices.data(), mesh.vertices.size(), sizeof(ModelVertex));
    fetched.resize(unique_fetched);
    mesh.vertices = std::move(fetched);
  }

  ComputeMeshBounds(mesh);
}

Mercury::Fbs::Vec3 ToFbsVec3(const glm::vec3& v) {
  return Mercury::Fbs::Vec3(v.x, v.y, v.z);
}

Mercury::Fbs::Quat ToFbsQuat(const glm::quat& q) {
  return Mercury::Fbs::Quat(q.x, q.y, q.z, q.w);
}

Mercury::Fbs::Color ToFbsColor(const glm::vec4& c) {
  return Mercury::Fbs::Color(c.r, c.g, c.b, c.a);
}

Mercury::Fbs::Mat4 ToFbsMat4(const glm::mat4& m) {
  const float* ptr = glm::value_ptr(m);
  return Mercury::Fbs::Mat4(::flatbuffers::span<const float, 16>(ptr, 16));
}

Mercury::Fbs::ModelTextureUse ToFbsTexUse(TextureUse use) {
  switch (use) {
    case TextureUse::kColor:
      return Mercury::Fbs::ModelTextureUse::Color;
    case TextureUse::kData:
      return Mercury::Fbs::ModelTextureUse::Data;
    case TextureUse::kHeight:
      return Mercury::Fbs::ModelTextureUse::Height;
  }
  return Mercury::Fbs::ModelTextureUse::Color;
}

Mercury::Fbs::TextureWrapMode ToFbsWrap(int mode) {
  if (mode == 1) return Mercury::Fbs::TextureWrapMode::ClampToEdge;
  if (mode == 2) return Mercury::Fbs::TextureWrapMode::MirroredRepeat;
  return Mercury::Fbs::TextureWrapMode::Repeat;
}

void AlignPad(std::vector<uint8_t>& blob, size_t alignment) {
  const size_t rem = blob.size() % alignment;
  if (rem != 0) blob.resize(blob.size() + (alignment - rem), 0);
}

}  // namespace

bool CookModelToBuffer(const CookOptions& raw_options, CookResult* out,
                       std::string* error) {
  if (!out) {
    if (error) *error = "CookResult output pointer is null";
    return false;
  }
  if (raw_options.input_path.empty()) {
    if (error) *error = "input_path is empty";
    return false;
  }

  const auto start_time = std::chrono::steady_clock::now();

  CookOptions options = raw_options;
  ApplyMimportSidecar(options.input_path, options);

  const std::string& path = options.input_path;
  std::error_code fs_ec;
  if (!fs::exists(path, fs_ec)) {
    if (error) *error = "Input model file not found: " + path;
    return false;
  }

  constexpr unsigned kImportFlags =
      aiProcess_Triangulate | aiProcess_GenSmoothNormals |
      aiProcess_JoinIdenticalVertices | aiProcess_FlipUVs |
      aiProcess_LimitBoneWeights | aiProcess_SortByPType |
      aiProcess_ValidateDataStructure;
  auto configure = [](Assimp::Importer& importer) {
    importer.SetPropertyBool(AI_CONFIG_IMPORT_FBX_PRESERVE_PIVOTS, false);
    importer.SetPropertyInteger(AI_CONFIG_PP_LBW_MAX_WEIGHTS, 4);
    importer.SetPropertyFloat(AI_CONFIG_PP_GSN_MAX_SMOOTHING_ANGLE, 60.0f);
    importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE,
                                aiPrimitiveType_POINT | aiPrimitiveType_LINE);
  };

  const fs::path effective_root = options.allowed_root.empty()
                                      ? fs::path(path).parent_path()
                                      : options.allowed_root;
  const std::string extension = Lower(fs::path(path).extension().string());

  std::unique_ptr<aiScene> pieced_scene;
  if (extension == ".obj") {
    ParallelObjOptions obj_opts;
    obj_opts.min_bytes = options.parallel_obj_min_bytes;
    obj_opts.max_pieces = options.parallel_obj_pieces;
    obj_opts.flags = kImportFlags;
    obj_opts.configure = configure;
    obj_opts.allowed_root = effective_root;
    pieced_scene = ImportObjInParallel(path, obj_opts);
  }

  Assimp::Importer importer;
  const aiScene* scene = pieced_scene.get();
  if (!scene) {
    UseConfinedIO(importer, effective_root);
    configure(importer);
    scene = importer.ReadFile(path, kImportFlags);
  }
  if (!scene || !scene->mRootNode) {
    if (error) {
      const char* msg = importer.GetErrorString();
      *error = (msg && *msg) ? std::string(msg)
                             : ("Failed to import model: " + path);
    }
    return false;
  }

  const bool unity = options.unity_convention;
  const bool root_on_object = unity;
  const bool is_fbx = extension == ".fbx";
  const bool is_obj = extension == ".obj";
  const bool is_gltf = extension == ".gltf" || extension == ".glb";
  const bool linear_colors = is_obj || is_gltf;

  float file_scale = 1.0f;
  if (options.use_file_scale && is_fbx && scene->mMetaData) {
    float unit = 1.0f;
    if (scene->mMetaData->Get("UnitScaleFactor", unit) && unit > 0.0f) {
      file_scale = unit / 100.0f;
    }
  }
  const float scale = file_scale * options.scale;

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

  // ---- Nodes (parents before children; index 0 is root)
  std::vector<NodeData> nodes;
  std::map<const aiNode*, int32_t> node_index;
  std::vector<std::pair<const aiNode*, int32_t>> node_order;
  std::function<void(const aiNode*, int32_t, bool)> add_node =
      [&](const aiNode* source, int32_t parent, bool top) {
        NodeData node;
        node.name = source->mName.C_Str();
        node.parent = parent;
        glm::mat4 local = ToGlm(source->mTransformation);
        if (unity && top) local = axis * local;
        Decompose(local, node.position, node.rotation, node.scale);
        node.position *= scale;
        if (unity) {
          node.position = FlipPosition(node.position);
          node.rotation = FlipRotation(node.rotation);
        }
        const int32_t index = static_cast<int32_t>(nodes.size());
        node_index[source] = index;
        node_order.emplace_back(source, index);
        nodes.push_back(std::move(node));
        if (parent >= 0) nodes[parent].children.push_back(index);
        for (unsigned i = 0; i < source->mNumChildren; i++) {
          add_node(source->mChildren[i], index, false);
        }
      };

  const aiNode* root = scene->mRootNode;
  if (unity) {
    if (root->mNumChildren == 1 && root->mNumMeshes == 0) {
      add_node(root->mChildren[0], -1, true);
    } else {
      NodeData synthetic;
      synthetic.name = fs::path(path).stem().string();
      nodes.push_back(std::move(synthetic));
      node_index[root] = 0;
      for (unsigned i = 0; i < root->mNumChildren; i++) {
        add_node(root->mChildren[i], 0, true);
      }
    }
  } else {
    add_node(root, -1, false);
  }

  // ---- Materials & Textures
  const fs::path model_dir = fs::path(path).parent_path();
  struct TextureRequest {
    std::string reference;
    TextureUse use;
    float bump_scale;
  };
  using TextureKey = std::pair<std::string, TextureUse>;
  std::map<TextureKey, std::shared_ptr<ImageData>> loaded_textures;
  std::vector<TextureRequest> requests;
  bool collecting = true;

  auto decode_texture =
      [&](const TextureRequest& request) -> std::shared_ptr<ImageData> {
    std::shared_ptr<ImageData> image;
    if (const aiTexture* embedded =
            scene->GetEmbeddedTexture(request.reference.c_str())) {
      if (embedded->mHeight == 0) {
        image =
            ImageFromMemory(reinterpret_cast<const uint8_t*>(embedded->pcData),
                            embedded->mWidth, path + ":" + request.reference);
      } else {
        std::vector<uint8_t> pixels(size_t(embedded->mWidth) *
                                    size_t(embedded->mHeight) * 4);
        for (size_t i = 0;
             i < size_t(embedded->mWidth) * size_t(embedded->mHeight); i++) {
          pixels[i * 4 + 0] = embedded->pcData[i].r;
          pixels[i * 4 + 1] = embedded->pcData[i].g;
          pixels[i * 4 + 2] = embedded->pcData[i].b;
          pixels[i * 4 + 3] = embedded->pcData[i].a;
        }
        image = ImageFromPixels(static_cast<int>(embedded->mWidth),
                                static_cast<int>(embedded->mHeight),
                                std::move(pixels),
                                path + ":" + request.reference, true, true);
      }
    } else {
      const std::string file =
          FindTexture(model_dir, request.reference, effective_root);
      if (!file.empty()) {
        image = ImageFromFile(file);
      }
    }
    if (!image) {
      if (options.verbose) {
        std::fprintf(stderr, "[model_cook] warn: %s: texture %s not found\n",
                     path.c_str(), request.reference.c_str());
      }
      return nullptr;
    }
    image->srgb = request.use == TextureUse::kColor;
    if (request.use == TextureUse::kHeight && !LooksLikeNormalMap(*image)) {
      image = HeightToNormalMap(*FitTexture(image, options.max_texture_size),
                                2.0f * request.bump_scale);
    }
    return FitTexture(image, options.max_texture_size);
  };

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
    if (material->GetTexture(type, 0, &texture_path) != AI_SUCCESS) {
      return std::string();
    }
    return std::string(texture_path.C_Str());
  };

  std::vector<MaterialData> materials;
  auto build_materials = [&] {
    for (unsigned m = 0; m < scene->mNumMaterials; m++) {
      const aiMaterial* source = scene->mMaterials[m];
      MaterialData material;
      aiString name;
      if (source->Get(AI_MATKEY_NAME, name) == AI_SUCCESS) {
        material.name = name.C_Str();
      }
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
        int illum = 2;
        source->Get(AI_MATKEY_OBJ_ILLUM, illum);
        float shininess = 0.0f;
        source->Get(AI_MATKEY_SHININESS, shininess);
        aiColor3D specular(0, 0, 0);
        source->Get(AI_MATKEY_COLOR_SPECULAR, specular);
        const float ks = std::max({specular.r, specular.g, specular.b});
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
        const bool refracts = tinted || ni > 1.0f || opacity < 1.0f;
        if ((illum == 4 || illum == 6 || illum == 7) && refracts &&
            (tinted || !textured)) {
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
          material.smoothness = 1.0f;
        } else if ((illum == 3 || illum == 5) && ks > 0.25f) {
          material.color =
              glm::vec4(std::min(color.r + specular.r, 1.0f),
                        std::min(color.g + specular.g, 1.0f),
                        std::min(color.b + specular.b, 1.0f), material.color.a);
          material.metallic = 1.0f;
          alpha = std::min(alpha, 0.1f);
          material.smoothness = 1.0f - std::sqrt(alpha);
        } else if (illum >= 2 && !textured && kd_max < 0.05f && ks > 0.25f) {
          material.color =
              glm::vec4(specular.r, specular.g, specular.b, material.color.a);
          material.metallic = 1.0f;
        } else if (illum >= 2 && ks > 0.0f) {
          material.reflectance = 0.5f;
        }
      }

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
        if (source->Get(AI_MATKEY_REFRACTI, ior) == AI_SUCCESS && ior > 1.0f) {
          material.ior = ior;
        }
      }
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
      material.albedo_tex = {reference, TextureUse::kColor, 1.0f,
                             load_texture(reference, TextureUse::kColor, 1.0f),
                             false};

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
      if (is_obj && material.albedo_tex.image &&
          glm::vec3(material.color) == glm::vec3(0.0f)) {
        material.color = glm::vec4(1.0f, 1.0f, 1.0f, material.color.a);
      }

      std::string opacity_ref = texture_of(source, aiTextureType_OPACITY);
      std::shared_ptr<ImageData> opacity_img =
          load_texture(opacity_ref, TextureUse::kData, 1.0f);
      material.opacity_tex = {opacity_ref, TextureUse::kData, 1.0f, opacity_img,
                              false};
      if (!collecting) {
        if (opacity_img) {
          material.albedo_tex.image =
              CompositeOpacityMask(material.albedo_tex.image, opacity_img);
          if (material.albedo_tex.reference.empty()) {
            material.albedo_tex.reference = opacity_ref;
          }
          // Opacity is baked into albedo_tex's RGBA alpha; avoid duplicating
          // the raw grayscale mask in embedded_images.
          material.opacity_tex.suppress_embed = true;
          if (material.transmission <= 0.0f) {
            material.alpha_masked = true;
            material.double_sided = true;
            if (material.color.a >= 0.999f) material.transparent = false;
          }
        } else if (!material.transparent && material.transmission <= 0.0f &&
                   material.albedo_tex.image &&
                   HasCutoutAlpha(*material.albedo_tex.image)) {
          material.alpha_masked = true;
          material.double_sided = true;
        }
        if (material.alpha_masked && material.metallic < 0.1f) {
          material.layers.translucency = 0.4f;
        }
      }

      std::string em_ref = texture_of(source, aiTextureType_EMISSIVE);
      material.emission_tex = {em_ref, TextureUse::kColor, 1.0f,
                               load_texture(em_ref, TextureUse::kColor, 1.0f),
                               false};
      if (material.emission_tex.image && material.emission == glm::vec3(0.0f)) {
        material.emission = glm::vec3(1.0f);
      }

      if (auto normals = texture_of(source, aiTextureType_NORMALS);
          !normals.empty()) {
        material.normal_tex = {normals, TextureUse::kData, 1.0f,
                               load_texture(normals, TextureUse::kData, 1.0f),
                               false};
        source->Get(AI_MATKEY_OBJ_BUMPMULT_NORMALS(0), material.normal_scale);
      } else {
        std::string height = texture_of(source, aiTextureType_HEIGHT);
        if (height.empty()) {
          height = texture_of(source, aiTextureType_DISPLACEMENT);
        }
        float bump = 1.0f;
        source->Get(AI_MATKEY_OBJ_BUMPMULT_HEIGHT(0), bump);
        material.normal_tex = {height, TextureUse::kHeight, bump,
                               load_texture(height, TextureUse::kHeight, bump),
                               false};
      }

      std::string orm_ref =
          texture_of(source, aiTextureType_GLTF_METALLIC_ROUGHNESS);
      if (orm_ref.empty()) {
        orm_ref = texture_of(source, aiTextureType_DIFFUSE_ROUGHNESS);
      }
      if (orm_ref.empty()) {
        orm_ref = texture_of(source, aiTextureType_METALNESS);
      }
      if (!orm_ref.empty()) {
        auto orm_img = load_texture(orm_ref, TextureUse::kData, 1.0f);
        material.orm_tex = {orm_ref, TextureUse::kData, 1.0f, orm_img, false};
        if (orm_img) {
          float dummy = 0.0f;
          if (source->Get(AI_MATKEY_ROUGHNESS_FACTOR, dummy) != AI_SUCCESS) {
            material.smoothness = 0.0f;
          }
          if (source->Get(AI_MATKEY_METALLIC_FACTOR, dummy) != AI_SUCCESS) {
            material.metallic = 1.0f;
          }
          const auto& px = orm_img->pixels;
          uint8_t max_r = 0;
          for (size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i] > max_r) max_r = px[i];
          }
          if (max_r <= 4) material.ao_strength = 0.0f;
        }
      }

      for (const MaterialOverride& entry : options.material_overrides) {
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

      materials.push_back(std::move(material));
    }
  };

  build_materials();
  collecting = false;
  std::vector<std::shared_ptr<ImageData>> decoded(requests.size());
  ParallelFor(requests.size(),
              [&](size_t i) { decoded[i] = decode_texture(requests[i]); });
  for (size_t i = 0; i < requests.size(); i++) {
    loaded_textures[TextureKey(requests[i].reference, requests[i].use)] =
        std::move(decoded[i]);
  }
  materials.clear();
  build_materials();
  if (materials.empty()) {
    materials.push_back(MaterialData{});
  }

  // ---- Meshes (deduplicated per unique aiMesh*, converted, tangent-computed,
  // optimized, and clustered in parallel)
  struct MeshInstance {
    size_t unique_mesh = 0;
    int32_t node = -1;
  };
  std::vector<const aiMesh*> unique_sources;
  std::unordered_map<const aiMesh*, size_t> source_to_unique;
  std::vector<MeshInstance> mesh_instances;
  for (const auto& [source_node, index] : node_order) {
    for (unsigned i = 0; i < source_node->mNumMeshes; i++) {
      const aiMesh* source = scene->mMeshes[source_node->mMeshes[i]];
      if (source->mPrimitiveTypes & aiPrimitiveType_TRIANGLE) {
        auto [it, inserted] =
            source_to_unique.emplace(source, unique_sources.size());
        if (inserted) {
          unique_sources.push_back(source);
        }
        mesh_instances.push_back({it->second, index});
      }
    }
  }

  std::vector<MeshData> unique_meshes(unique_sources.size());
  ParallelFor(unique_sources.size(), [&](size_t unique_idx) {
    const aiMesh* source = unique_sources[unique_idx];

    MeshData mesh;
    mesh.name = source->mName.C_Str();
    mesh.material = static_cast<int32_t>(std::min<unsigned>(
        source->mMaterialIndex, static_cast<unsigned>(materials.size() - 1)));

    mesh.vertices.resize(source->mNumVertices);
    for (unsigned v = 0; v < source->mNumVertices; v++) {
      ModelVertex& vertex = mesh.vertices[v];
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

    mesh.indices.reserve(source->mNumFaces * 3);
    for (unsigned f = 0; f < source->mNumFaces; f++) {
      const aiFace& face = source->mFaces[f];
      if (face.mNumIndices != 3) continue;
      mesh.indices.push_back(face.mIndices[0]);
      mesh.indices.push_back(face.mIndices[1]);
      mesh.indices.push_back(face.mIndices[2]);
    }

    if (source->HasBones()) {
      std::vector<int> counts(mesh.vertices.size(), 0);
      for (unsigned b = 0; b < source->mNumBones; b++) {
        const aiBone* bone = source->mBones[b];
        BoneData model_bone;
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
          if (weight.mVertexId >= mesh.vertices.size()) continue;
          int& slot = counts[weight.mVertexId];
          if (slot >= 4) continue;
          mesh.vertices[weight.mVertexId].joints[slot] = b;
          mesh.vertices[weight.mVertexId].weights[slot] = weight.mWeight;
          slot++;
        }
      }
      for (auto& vertex : mesh.vertices) {
        const float total = vertex.weights.x + vertex.weights.y +
                            vertex.weights.z + vertex.weights.w;
        if (total > 0.0f) vertex.weights /= total;
      }
    }
    mesh.skinned = !mesh.bones.empty();

    if (materials[mesh.material].normal_tex.image ||
        !materials[mesh.material].normal_tex.reference.empty()) {
      ComputeTangents(mesh);
    }
    OptimizeAndClusterMesh(mesh, options.optimize, options.cluster_triangles);
    unique_meshes[unique_idx] = std::move(mesh);
  });

  for (size_t i = 0; i < mesh_instances.size(); i++) {
    nodes[mesh_instances[i].node].meshes.push_back(static_cast<int32_t>(i));
  }

  // ---- Animations
  std::map<std::string, int32_t> node_by_name;
  for (size_t i = 0; i < nodes.size(); i++) {
    node_by_name.emplace(nodes[i].name, static_cast<int32_t>(i));
  }
  std::set<int32_t> top_nodes;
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

  std::vector<ClipData> clips;
  for (unsigned a = 0; a < scene->mNumAnimations; a++) {
    const aiAnimation* source = scene->mAnimations[a];
    ClipData clip;
    clip.name = source->mName.C_Str();
    const double ticks =
        source->mTicksPerSecond > 0.0 ? source->mTicksPerSecond : 25.0;
    clip.duration = static_cast<float>(source->mDuration / ticks);
    for (unsigned c = 0; c < source->mNumChannels; c++) {
      const aiNodeAnim* channel_source = source->mChannels[c];
      auto it = node_by_name.find(channel_source->mNodeName.C_Str());
      if (it == node_by_name.end()) continue;
      ChannelData channel;
      channel.node = it->second;
      const bool top = top_nodes.contains(channel.node);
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
        if (top) q = axis_rot * q;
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
      clip.channels.push_back(std::move(channel));
    }
    clips.push_back(std::move(clip));
  }

  // ---- Bind globals & whole-model bounds (mirrors Model::Finish)
  std::vector<glm::mat4> bind_globals(nodes.size(), glm::mat4(1.0f));
  for (size_t i = 0; i < nodes.size(); i++) {
    const glm::mat4 local = nodes[i].LocalMatrix();
    const int32_t parent = nodes[i].parent;
    if (parent < 0) {
      bind_globals[i] = root_on_object ? glm::mat4(1.0f) : local;
    } else {
      bind_globals[i] = bind_globals[parent] * local;
    }
  }
  glm::vec3 model_bounds_min(0.0f);
  glm::vec3 model_bounds_max(0.0f);
  bool first_bound = true;
  for (const auto& inst : mesh_instances) {
    const auto& mesh = unique_meshes[inst.unique_mesh];
    if (mesh.vertices.empty() || inst.node < 0 ||
        static_cast<size_t>(inst.node) >= bind_globals.size()) {
      continue;
    }
    const glm::mat4& m = bind_globals[inst.node];
    const glm::vec3 lo = mesh.bounds_min;
    const glm::vec3 hi = mesh.bounds_max;
    for (int corner = 0; corner < 8; corner++) {
      const glm::vec3 p((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y,
                        (corner & 4) ? hi.z : lo.z);
      const glm::vec3 w = glm::vec3(m * glm::vec4(p, 1.0f));
      model_bounds_min = first_bound ? w : glm::min(model_bounds_min, w);
      model_bounds_max = first_bound ? w : glm::max(model_bounds_max, w);
      first_bound = false;
    }
  }

  // ---- Deduplicate embedded images & pack 16-byte aligned vertex/index blobs
  // Each unique aiMesh* is packed once into vertex_blob/index_blob and shared
  // by every CookedModelMesh node instance that references it.
  std::vector<std::shared_ptr<ImageData>> embedded_images;
  std::unordered_map<const ImageData*, int32_t> image_to_index;
  auto register_image = [&](const TextureSlotData& slot) -> int32_t {
    if (!slot.image || slot.suppress_embed) return -1;
    if (!options.embed_external_textures &&
        !slot.image->from_embedded_or_synthesized) {
      return -1;
    }
    auto it = image_to_index.find(slot.image.get());
    if (it != image_to_index.end()) return it->second;
    const int32_t idx = static_cast<int32_t>(embedded_images.size());
    image_to_index.emplace(slot.image.get(), idx);
    embedded_images.push_back(slot.image);
    return idx;
  };

  struct PackedMeshRange {
    uint64_t vertex_offset = 0;
    uint64_t index_offset = 0;
  };
  std::vector<uint8_t> vertex_blob;
  std::vector<uint8_t> index_blob;
  std::vector<PackedMeshRange> unique_ranges(unique_meshes.size());
  size_t total_vertices = 0;
  size_t total_indices = 0;
  size_t total_clusters = 0;

  for (size_t u = 0; u < unique_meshes.size(); u++) {
    const auto& mesh = unique_meshes[u];
    AlignPad(vertex_blob, 16);
    AlignPad(index_blob, 16);
    unique_ranges[u].vertex_offset = static_cast<uint64_t>(vertex_blob.size());
    unique_ranges[u].index_offset = static_cast<uint64_t>(index_blob.size());

    const size_t v_bytes = mesh.vertices.size() * sizeof(ModelVertex);
    if (v_bytes > 0) {
      const size_t pos = vertex_blob.size();
      vertex_blob.resize(pos + v_bytes);
      std::memcpy(vertex_blob.data() + pos, mesh.vertices.data(), v_bytes);
    }
    const size_t i_bytes = mesh.indices.size() * sizeof(uint32_t);
    if (i_bytes > 0) {
      const size_t pos = index_blob.size();
      index_blob.resize(pos + i_bytes);
      std::memcpy(index_blob.data() + pos, mesh.indices.data(), i_bytes);
    }
    total_vertices += mesh.vertices.size();
    total_indices += mesh.indices.size();
    total_clusters += mesh.clusters.size();
  }

  // ---- FlatBuffers Serialization (Mercury.Fbs.CookedModel, "MMDL")
  // FlatBuffers uses 32-bit signed offsets (FLATBUFFERS_MAX_BUFFER_SIZE = 2 GiB
  // - 1). Reject oversized geometry before building so Release builds never
  // wrap uoffset_t or emit an unloadable .mbin.
  constexpr uint64_t kFlatBufferLimit =
      static_cast<uint64_t>(FLATBUFFERS_MAX_BUFFER_SIZE);
  constexpr uint64_t kFlatBufferHeadroom = 4ULL * 1024ULL * 1024ULL;
  const uint64_t geometry_bytes = static_cast<uint64_t>(vertex_blob.size()) +
                                  static_cast<uint64_t>(index_blob.size());
  if (geometry_bytes > kFlatBufferLimit - kFlatBufferHeadroom) {
    if (error) {
      *error = "cooked model geometry (" + std::to_string(geometry_bytes) +
               " bytes) exceeds the FlatBuffers 2 GiB buffer limit; split the "
               "source model into smaller assets or reduce mesh complexity";
    }
    return false;
  }

  const size_t initial_cap = std::min<size_t>(
      static_cast<size_t>(kFlatBufferLimit),
      std::max<size_t>(4096, vertex_blob.size() + index_blob.size() + 65536));
  flatbuffers::FlatBufferBuilder fbb(initial_cap);

  auto make_res_ref = [&](std::string_view raw_ref) {
    const std::string norm = NormalizeResourcePath(raw_ref);
    const uint64_t hash = HashPathFnv1a(norm);
    return Mercury::Fbs::CreateResourceRefDirect(fbb, hash, norm.c_str());
  };

  auto make_tex_slot = [&](const TextureSlotData& slot)
      -> flatbuffers::Offset<Mercury::Fbs::CookedTextureSlot> {
    const int32_t emb_idx = register_image(slot);
    std::string ref = slot.reference;
    if (slot.image && !slot.image->from_embedded_or_synthesized &&
        !slot.image->source.empty() && !options.allowed_root.empty()) {
      std::error_code ec;
      const fs::path src = fs::weakly_canonical(slot.image->source, ec);
      const fs::path root = fs::weakly_canonical(options.allowed_root, ec);
      if (!ec) {
        const fs::path rel = src.lexically_relative(root);
        if (!rel.empty() && *rel.begin() != "..") {
          ref = "res://" + NormalizeResourcePath(rel.generic_string());
        }
      }
    }
    if (ref.empty() && emb_idx < 0) return 0;
    const auto ref_off = ref.empty() ? 0 : make_res_ref(ref);
    return Mercury::Fbs::CreateCookedTextureSlot(
        fbb, ref_off, ToFbsTexUse(slot.use), slot.bump_scale, emb_idx);
  };

  // Materials
  std::vector<flatbuffers::Offset<Mercury::Fbs::CookedModelMaterial>>
      fb_materials;
  fb_materials.reserve(materials.size());
  for (const auto& mat : materials) {
    const auto name_off = fbb.CreateString(mat.name);
    const auto albedo_off = make_tex_slot(mat.albedo_tex);
    const auto emission_off = make_tex_slot(mat.emission_tex);
    const auto normal_off = make_tex_slot(mat.normal_tex);
    const auto opacity_off = make_tex_slot(mat.opacity_tex);
    const auto orm_off = make_tex_slot(mat.orm_tex);

    const Mercury::Fbs::Color color = ToFbsColor(mat.color);
    const Mercury::Fbs::Vec3 emission = ToFbsVec3(mat.emission);
    const Mercury::Fbs::Vec3 trans_color = ToFbsVec3(mat.transmission_color);
    const Mercury::Fbs::CookedSurfaceLayers layers(
        mat.layers.clear_coat, mat.layers.clear_coat_roughness,
        mat.layers.anisotropy, mat.layers.anisotropy_rotation,
        ToFbsVec3(mat.layers.sheen), mat.layers.translucency);

    fb_materials.push_back(Mercury::Fbs::CreateCookedModelMaterial(
        fbb, name_off, &color, mat.metallic, mat.smoothness, &emission,
        mat.normal_scale, mat.ao_strength, mat.transparent, mat.alpha_masked,
        mat.double_sided, mat.transmission, mat.ior, &trans_color,
        mat.thickness, mat.reflectance, &layers, ToFbsWrap(mat.wrap_s),
        ToFbsWrap(mat.wrap_t), mat.unlit, mat.additive, albedo_off,
        emission_off, normal_off, opacity_off, orm_off));
  }

  // Embedded images (collected during make_tex_slot above)
  std::vector<flatbuffers::Offset<Mercury::Fbs::CookedEmbeddedImage>> fb_images;
  fb_images.reserve(embedded_images.size());
  for (const auto& img : embedded_images) {
    fb_images.push_back(Mercury::Fbs::CreateCookedEmbeddedImageDirect(
        fbb, static_cast<uint32_t>(img->width),
        static_cast<uint32_t>(img->height), img->srgb, img->source.c_str(),
        &img->pixels));
  }

  // Nodes
  std::vector<flatbuffers::Offset<Mercury::Fbs::CookedModelNode>> fb_nodes;
  fb_nodes.reserve(nodes.size());
  for (const auto& node : nodes) {
    const Mercury::Fbs::Vec3 pos = ToFbsVec3(node.position);
    const Mercury::Fbs::Quat rot = ToFbsQuat(node.rotation);
    const Mercury::Fbs::Vec3 scl = ToFbsVec3(node.scale);
    fb_nodes.push_back(Mercury::Fbs::CreateCookedModelNodeDirect(
        fbb, node.name.c_str(), node.parent, &node.children, &node.meshes, &pos,
        &rot, &scl));
  }

  // Bind globals
  std::vector<Mercury::Fbs::Mat4> fb_bind_globals;
  fb_bind_globals.reserve(bind_globals.size());
  for (const auto& m : bind_globals) {
    fb_bind_globals.push_back(ToFbsMat4(m));
  }

  // Meshes
  std::vector<flatbuffers::Offset<Mercury::Fbs::CookedModelMesh>> fb_meshes;
  fb_meshes.reserve(mesh_instances.size());
  for (size_t i = 0; i < mesh_instances.size(); i++) {
    const auto& inst = mesh_instances[i];
    const auto& mesh = unique_meshes[inst.unique_mesh];
    const auto& range = unique_ranges[inst.unique_mesh];
    std::vector<Mercury::Fbs::CookedMeshCluster> fb_clusters;
    fb_clusters.reserve(mesh.clusters.size());
    for (const auto& c : mesh.clusters) {
      fb_clusters.emplace_back(c.first_index, c.index_count,
                               ToFbsVec3(c.bounds_min),
                               ToFbsVec3(c.bounds_max));
    }
    std::vector<Mercury::Fbs::CookedModelBone> fb_bones;
    fb_bones.reserve(mesh.bones.size());
    for (const auto& b : mesh.bones) {
      fb_bones.emplace_back(b.node, ToFbsMat4(b.offset));
    }
    const Mercury::Fbs::Vec3 bmin = ToFbsVec3(mesh.bounds_min);
    const Mercury::Fbs::Vec3 bmax = ToFbsVec3(mesh.bounds_max);
    fb_meshes.push_back(Mercury::Fbs::CreateCookedModelMeshDirect(
        fbb, mesh.name.c_str(), inst.node, mesh.material,
        Mercury::Fbs::VertexFormat::ModelVertex96,
        static_cast<uint32_t>(sizeof(ModelVertex)), range.vertex_offset,
        static_cast<uint32_t>(mesh.vertices.size()),
        Mercury::Fbs::IndexFormat::Uint32, range.index_offset,
        static_cast<uint32_t>(mesh.indices.size()), &bmin, &bmax, mesh.skinned,
        &fb_clusters, &fb_bones));
  }

  // Animation clips
  std::vector<flatbuffers::Offset<Mercury::Fbs::CookedAnimationClip>> fb_clips;
  fb_clips.reserve(clips.size());
  for (const auto& clip : clips) {
    std::vector<flatbuffers::Offset<Mercury::Fbs::CookedAnimationChannel>>
        fb_channels;
    fb_channels.reserve(clip.channels.size());
    for (const auto& ch : clip.channels) {
      std::vector<Mercury::Fbs::Vec3> pos;
      pos.reserve(ch.positions.size());
      for (const auto& p : ch.positions) pos.push_back(ToFbsVec3(p));

      std::vector<Mercury::Fbs::Quat> rot;
      rot.reserve(ch.rotations.size());
      for (const auto& r : ch.rotations) rot.push_back(ToFbsQuat(r));

      std::vector<Mercury::Fbs::Vec3> scl;
      scl.reserve(ch.scales.size());
      for (const auto& s : ch.scales) scl.push_back(ToFbsVec3(s));

      fb_channels.push_back(Mercury::Fbs::CreateCookedAnimationChannelDirect(
          fbb, ch.node, &ch.position_times, &pos, &ch.rotation_times, &rot,
          &ch.scale_times, &scl));
    }
    fb_clips.push_back(Mercury::Fbs::CreateCookedAnimationClipDirect(
        fbb, clip.name.c_str(), clip.duration, &fb_channels));
  }

  const std::string effective_source_ref = NormalizeResourcePath(
      options.source_ref.empty() ? options.input_path : options.source_ref);
  const auto source_off = make_res_ref(effective_source_ref);
  const Mercury::Fbs::Vec3 fb_bounds_min = ToFbsVec3(model_bounds_min);
  const Mercury::Fbs::Vec3 fb_bounds_max = ToFbsVec3(model_bounds_max);

  const uint64_t estimated_total_bytes =
      static_cast<uint64_t>(fbb.GetSize()) + geometry_bytes + 65536ULL;
  if (estimated_total_bytes > kFlatBufferLimit) {
    if (error) {
      *error = "cooked model (" + std::to_string(estimated_total_bytes) +
               " bytes) exceeds the FlatBuffers 2 GiB buffer limit; split the "
               "source model or externalize embedded textures";
    }
    return false;
  }

  // CreateCookedModelDirect forces 16-byte vector alignment on vertex_blob and
  // index_blob via fbb.ForceVectorAlignment(..., 16).
  const auto root_off = Mercury::Fbs::CreateCookedModelDirect(
      fbb, /*format_version=*/1, source_off, root_on_object, &fb_bounds_min,
      &fb_bounds_max, &fb_nodes, &fb_bind_globals, &fb_materials, &fb_meshes,
      &fb_clips, &fb_images, &vertex_blob, &index_blob);
  Mercury::Fbs::FinishCookedModelBuffer(fbb, root_off);

  const uint8_t* buf_ptr = fbb.GetBufferPointer();
  const size_t buf_size = static_cast<size_t>(fbb.GetSize());
  if (buf_size > kFlatBufferLimit) {
    if (error) {
      *error = "cooked model (" + std::to_string(buf_size) +
               " bytes) exceeds the FlatBuffers 2 GiB buffer limit";
    }
    return false;
  }

  // Self-verify the emitted buffer before returning.
  flatbuffers::Verifier::Options verify_opts;
  verify_opts.max_tables = 10000000;
  flatbuffers::Verifier verifier(buf_ptr, buf_size, verify_opts);
  if (!Mercury::Fbs::CookedModelBufferHasIdentifier(buf_ptr) ||
      !Mercury::Fbs::VerifyCookedModelBuffer(verifier)) {
    if (error) *error = "Internal error: generated CookedModel failed Verify";
    return false;
  }

  out->flatbuffer.assign(buf_ptr, buf_ptr + buf_size);

  const double elapsed_ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start_time)
                                .count();

  out->stats = CookStats{
      .node_count = nodes.size(),
      .material_count = materials.size(),
      .mesh_count = mesh_instances.size(),
      .clip_count = clips.size(),
      .embedded_image_count = embedded_images.size(),
      .total_vertices = total_vertices,
      .total_indices = total_indices,
      .total_clusters = total_clusters,
      .vertex_blob_bytes = vertex_blob.size(),
      .index_blob_bytes = index_blob.size(),
      .output_bytes = buf_size,
      .cook_time_ms = elapsed_ms,
  };

  if (!options.inspect_json_path.empty()) {
    nlohmann::json j_nodes = nlohmann::json::array();
    for (const auto& n : nodes) {
      j_nodes.push_back({
          {"name", n.name},
          {"parent", n.parent},
          {"children", n.children},
          {"meshes", n.meshes},
          {"position", {n.position.x, n.position.y, n.position.z}},
          {"rotation",
           {n.rotation.x, n.rotation.y, n.rotation.z, n.rotation.w}},
          {"scale", {n.scale.x, n.scale.y, n.scale.z}},
      });
    }

    nlohmann::json j_materials = nlohmann::json::array();
    for (const auto& m : materials) {
      j_materials.push_back({
          {"name", m.name},
          {"color", {m.color.r, m.color.g, m.color.b, m.color.a}},
          {"metallic", m.metallic},
          {"smoothness", m.smoothness},
          {"emission", {m.emission.x, m.emission.y, m.emission.z}},
          {"transparent", m.transparent},
          {"alpha_masked", m.alpha_masked},
          {"double_sided", m.double_sided},
          {"transmission", m.transmission},
          {"ior", m.ior},
          {"unlit", m.unlit},
          {"textures",
           {{"albedo", m.albedo_tex.reference},
            {"emission", m.emission_tex.reference},
            {"normal", m.normal_tex.reference},
            {"opacity", m.opacity_tex.reference},
            {"orm", m.orm_tex.reference}}},
      });
    }

    nlohmann::json j_meshes = nlohmann::json::array();
    for (size_t i = 0; i < mesh_instances.size(); i++) {
      const auto& inst = mesh_instances[i];
      const auto& m = unique_meshes[inst.unique_mesh];
      const auto& range = unique_ranges[inst.unique_mesh];
      j_meshes.push_back({
          {"name", m.name},
          {"node", inst.node},
          {"material", m.material},
          {"vertex_count", m.vertices.size()},
          {"index_count", m.indices.size()},
          {"triangles", m.indices.size() / 3},
          {"skinned", m.skinned},
          {"bone_count", m.bones.size()},
          {"cluster_count", m.clusters.size()},
          {"vertex_offset", range.vertex_offset},
          {"index_offset", range.index_offset},
          {"bounds_min", {m.bounds_min.x, m.bounds_min.y, m.bounds_min.z}},
          {"bounds_max", {m.bounds_max.x, m.bounds_max.y, m.bounds_max.z}},
      });
    }

    nlohmann::json j_clips = nlohmann::json::array();
    for (const auto& c : clips) {
      j_clips.push_back({
          {"name", c.name},
          {"duration", c.duration},
          {"channel_count", c.channels.size()},
      });
    }

    nlohmann::json report = {
        {"format_version", 1},
        {"file_identifier", Mercury::Fbs::CookedModelIdentifier()},
        {"input", options.input_path},
        {"output", options.output_path},
        {"source_ref", effective_source_ref},
        {"source_path_hash", HashPathFnv1a(effective_source_ref)},
        {"optimized", options.optimize},
        {"root_on_object", root_on_object},
        {"bounds_min",
         {model_bounds_min.x, model_bounds_min.y, model_bounds_min.z}},
        {"bounds_max",
         {model_bounds_max.x, model_bounds_max.y, model_bounds_max.z}},
        {"stats",
         {{"node_count", out->stats.node_count},
          {"material_count", out->stats.material_count},
          {"mesh_count", out->stats.mesh_count},
          {"clip_count", out->stats.clip_count},
          {"embedded_image_count", out->stats.embedded_image_count},
          {"total_vertices", out->stats.total_vertices},
          {"total_indices", out->stats.total_indices},
          {"total_triangles", out->stats.total_indices / 3},
          {"total_clusters", out->stats.total_clusters},
          {"vertex_blob_bytes", out->stats.vertex_blob_bytes},
          {"index_blob_bytes", out->stats.index_blob_bytes},
          {"output_bytes", out->stats.output_bytes},
          {"cook_time_ms", out->stats.cook_time_ms}}},
        {"nodes", std::move(j_nodes)},
        {"materials", std::move(j_materials)},
        {"meshes", std::move(j_meshes)},
        {"clips", std::move(j_clips)},
    };
    out->inspect_json =
        report.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
  }

  return true;
}

bool CookModelToFile(const CookOptions& options, CookResult* out,
                     std::string* error) {
  if (options.output_path.empty()) {
    if (error) *error = "output_path is empty";
    return false;
  }
  CookResult local;
  CookResult* target = out ? out : &local;
  if (!CookModelToBuffer(options, target, error)) return false;

  const fs::path out_path(options.output_path);
  std::error_code ec;
  if (out_path.has_parent_path()) {
    fs::create_directories(out_path.parent_path(), ec);
  }
  {
    std::ofstream file(out_path, std::ios::binary | std::ios::trunc);
    if (!file) {
      if (error) *error = "Failed to open output file: " + options.output_path;
      return false;
    }
    if (!target->flatbuffer.empty()) {
      file.write(reinterpret_cast<const char*>(target->flatbuffer.data()),
                 static_cast<std::streamsize>(target->flatbuffer.size()));
    }
    if (!file.good()) {
      if (error) *error = "Failed to write output file: " + options.output_path;
      return false;
    }
  }

  if (!options.inspect_json_path.empty()) {
    if (options.inspect_json_path == "-") {
      std::fwrite(target->inspect_json.data(), 1, target->inspect_json.size(),
                  stdout);
      std::fputc('\n', stdout);
    } else {
      const fs::path json_path(options.inspect_json_path);
      if (json_path.has_parent_path()) {
        fs::create_directories(json_path.parent_path(), ec);
      }
      std::ofstream jf(json_path, std::ios::binary | std::ios::trunc);
      if (!jf) {
        if (error) {
          *error =
              "Failed to open inspect JSON file: " + options.inspect_json_path;
        }
        return false;
      }
      jf.write(target->inspect_json.data(),
               static_cast<std::streamsize>(target->inspect_json.size()));
      jf.put('\n');
      if (!jf.good()) {
        if (error) {
          *error =
              "Failed to write inspect JSON file: " + options.inspect_json_path;
        }
        return false;
      }
    }
  }

  return true;
}

}  // namespace Mercury::ModelCook
