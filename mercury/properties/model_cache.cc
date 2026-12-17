// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "model_cache.h"

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <type_traits>
#include <vector>

#include "algorithms/parallel_for.h"
#include "debugger/debugger.h"
#include "os/filesystem.h"

namespace Mercury {

namespace {

namespace fs = std::filesystem;

// Bump when what is written, or how Model::Import builds a model, changes.
constexpr uint32_t kVersion = 12;
constexpr char kMagic[4] = {'M', 'M', 'C', 'F'};

struct Hash {
  uint64_t value = 1469598103934665603ull;
  void Bytes(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) {
      value ^= bytes[i];
      value *= 1099511628211ull;
    }
  }
  template <typename T>
  void Add(const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    Bytes(&v, sizeof(v));
  }
  void Add(const std::string& s) {
    Add(s.size());
    Bytes(s.data(), s.size());
  }
};

// Size and modification time, so an edited file is noticed.
void HashFile(Hash& hash, const fs::path& file) {
  std::error_code ec;
  const auto size = fs::file_size(file, ec);
  hash.Add(ec ? uint64_t{0} : static_cast<uint64_t>(size));
  const auto time = fs::last_write_time(file, ec);
  hash.Add(ec ? int64_t{0}
              : static_cast<int64_t>(time.time_since_epoch().count()));
}

// What the cached model depends on: the file, the .mtl files beside an .obj,
// the import settings and the format.
uint64_t CacheKey(const std::string& path,
                  const ModelImportSettings& settings) {
  Hash hash;
  hash.Add(kVersion);
  hash.Add(sizeof(ModelVertex));
  hash.Add(path);
  HashFile(hash, path);
  const fs::path file(path);
  std::string extension = file.extension().string();
  for (char& c : extension)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (extension == ".obj") {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(file.parent_path(), ec)) {
      std::string other = entry.path().extension().string();
      for (char& c : other)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (other == ".mtl") {
        hash.Add(entry.path().filename().string());
        HashFile(hash, entry.path());
      }
    }
  }
  hash.Add(static_cast<int>(settings.convention));
  hash.Add(settings.scale);
  hash.Add(settings.use_file_scale);
  hash.Add(settings.max_texture_size);
  for (const auto& entry : settings.materials) {
    hash.Add(entry.name);
    hash.Add(entry.color.has_value());
    if (entry.color) hash.Add(*entry.color);
    hash.Add(entry.metallic.value_or(-1.0f));
    hash.Add(entry.smoothness.value_or(-1.0f));
    hash.Add(entry.emission.has_value());
    if (entry.emission) hash.Add(*entry.emission);
    hash.Add(entry.transmission.value_or(-1.0f));
    hash.Add(entry.ior.value_or(-1.0f));
    hash.Add(entry.transmission_color.has_value());
    if (entry.transmission_color) hash.Add(*entry.transmission_color);
    hash.Add(entry.thickness.value_or(-1.0f));
    hash.Add(entry.double_sided.has_value());
    if (entry.double_sided) hash.Add(*entry.double_sided);
  }
  return hash.value;
}

bool Enabled() {
  const char* value = std::getenv("MERCURY_MODEL_CACHE");
  return !value || std::string(value) != "0";
}

fs::path CacheFile(const std::string& path) {
  const fs::path dir = os::CacheDir();
  if (dir.empty()) return {};
  Hash hash;
  hash.Add(fs::absolute(path).lexically_normal().string());
  return dir / "models" /
         std::format("{}-{:016x}.mcache", fs::path(path).stem().string(),
                     hash.value);
}

class Writer {
 public:
  explicit Writer(std::string& out) : out_(out) {}
  bool ok() const { return ok_; }
  void Bytes(const void* data, size_t size) {
    if (ok_ && size > 0) {
      out_.append(static_cast<const char*>(data), size);
    }
  }
  template <typename T>
  void Pod(const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    Bytes(&v, sizeof(v));
  }
  template <typename T>
  void Vector(const std::vector<T>& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    Pod(static_cast<uint64_t>(v.size()));
    Bytes(v.data(), v.size() * sizeof(T));
  }
  void String(const std::string& s) {
    Pod(static_cast<uint64_t>(s.size()));
    Bytes(s.data(), s.size());
  }

 private:
  std::string& out_;
  bool ok_ = true;
};

class Reader {
 public:
  Reader(FILE* file, uint64_t size) : file_(file), left_(size) {}
  bool ok() const { return ok_; }
  void Bytes(void* data, size_t size) {
    if (!ok_ || size == 0) return;
    if (size > left_ || std::fread(data, 1, size, file_) != size) {
      ok_ = false;
      return;
    }
    left_ -= size;
  }
  template <typename T>
  T Pod() {
    static_assert(std::is_trivially_copyable_v<T>);
    T v{};
    Bytes(&v, sizeof(v));
    return v;
  }
  template <typename T>
  void Vector(std::vector<T>& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    const uint64_t count = Pod<uint64_t>();
    // A count past the end of the file is a damaged file.
    if (!ok_ || count > left_ / std::max<size_t>(sizeof(T), 1)) {
      ok_ = false;
      return;
    }
    v.resize(count);
    Bytes(v.data(), count * sizeof(T));
  }
  // An element count for a list of structs. Each element takes at least
  // `min_bytes` in the file, so a count the rest of the file cannot hold is a
  // damaged (or hostile) file, and nothing is allocated for it.
  uint64_t Count(uint64_t min_bytes) {
    const uint64_t count = Pod<uint64_t>();
    if (!ok_ || count > left_ / std::max<uint64_t>(min_bytes, 1)) {
      ok_ = false;
      return 0;
    }
    return count;
  }
  std::string String() {
    const uint64_t size = Pod<uint64_t>();
    if (!ok_ || size > left_) {
      ok_ = false;
      return {};
    }
    std::string s(size, '\0');
    Bytes(s.data(), size);
    return s;
  }

 private:
  FILE* file_;
  uint64_t left_;
  bool ok_ = true;
};

}  // namespace

std::shared_ptr<Model> ModelCache::Read(const std::string& path,
                                        const ModelImportSettings& settings,
                                        std::atomic<float>* progress) {
  if (!Enabled() || os::IsPacked(path)) return nullptr;
  const fs::path cache = CacheFile(path);
  std::error_code ec;
  if (cache.empty() || !fs::exists(cache, ec)) return nullptr;
  const auto start = std::chrono::steady_clock::now();
  FILE* file = std::fopen(cache.string().c_str(), "rb");
  if (!file) return nullptr;
  const uint64_t cache_size = fs::file_size(cache, ec);
  if (ec) {
    std::fclose(file);
    return nullptr;
  }
  Reader in(file, cache_size);
  char magic[4] = {};
  in.Bytes(magic, sizeof(magic));
  const uint64_t key = in.Pod<uint64_t>();
  if (!in.ok() || std::memcmp(magic, kMagic, sizeof(magic)) != 0 ||
      key != CacheKey(path, settings)) {
    std::fclose(file);
    return nullptr;  // stale: imported again and rewritten
  }

  auto model = std::make_shared<Model>();
  model->path_ = path;
  model->root_on_object_ = in.Pod<uint8_t>() != 0;
  // Smallest possible records: a node is 68 bytes, a material 117, a mesh 73,
  // a clip 20 and an animation channel 52.
  model->nodes_.resize(in.Count(68));
  for (auto& node : model->nodes_) {
    if (!in.ok()) break;
    node.name = in.String();
    node.parent = in.Pod<int32_t>();
    in.Vector(node.children);
    in.Vector(node.meshes);
    node.position = in.Pod<glm::vec3>();
    node.rotation = in.Pod<glm::quat>();
    node.scale = in.Pod<glm::vec3>();
  }
  const uint64_t material_count = in.Count(117);
  if (in.ok()) {
    model->materials_.resize(material_count);
    model->material_sources_.resize(material_count);
  }
  for (size_t m = 0; in.ok() && m < material_count; m++) {
    ModelMaterial& material = model->materials_[m];
    material.name = in.String();
    material.color = in.Pod<glm::vec4>();
    material.metallic = in.Pod<float>();
    material.smoothness = in.Pod<float>();
    material.emission = in.Pod<glm::vec3>();
    material.normal_scale = in.Pod<float>();
    material.ao_strength = in.Pod<float>();
    material.transparent = in.Pod<uint8_t>() != 0;
    material.alpha_masked = in.Pod<uint8_t>() != 0;
    material.double_sided = in.Pod<uint8_t>() != 0;
    material.transmission = in.Pod<float>();
    material.ior = in.Pod<float>();
    material.transmission_color = in.Pod<glm::vec3>();
    material.thickness = in.Pod<float>();
    material.reflectance = in.Pod<float>();
    material.layers = in.Pod<SurfaceLayers>();
    Model::MaterialSources& sources = model->material_sources_[m];
    for (Model::TextureSource* source :
         {&sources.texture, &sources.emission, &sources.normal,
          &sources.opacity, &sources.orm}) {
      source->reference = in.String();
      source->use = static_cast<ModelTextureUse>(in.Pod<uint8_t>());
      source->bump_scale = in.Pod<float>();
    }
  }
  const uint64_t mesh_count = in.Count(73);
  if (in.ok()) model->meshes_.resize(mesh_count);
  for (size_t i = 0; in.ok() && i < mesh_count; i++) {
    ModelMesh& mesh = model->meshes_[i];
    mesh.name = in.String();
    mesh.node = in.Pod<int32_t>();
    mesh.material = in.Pod<int32_t>();
    in.Vector(mesh.bones);
    auto geometry = std::make_shared<MeshGeometry>();
    in.Vector(geometry->vertices);
    in.Vector(geometry->indices);
    in.Vector(geometry->clusters);
    geometry->bounds_min = in.Pod<glm::vec3>();
    geometry->bounds_max = in.Pod<glm::vec3>();
    geometry->skinned = in.Pod<uint8_t>() != 0;
    geometry->id = ImageData::NextId();
    mesh.geometry = std::move(geometry);
  }
  const uint64_t clip_count = in.Count(20);
  if (in.ok()) model->clips_.resize(clip_count);
  for (size_t c = 0; in.ok() && c < clip_count; c++) {
    AnimationClip& clip = model->clips_[c];
    clip.name = in.String();
    clip.duration = in.Pod<float>();
    clip.channels.resize(in.Count(52));
    for (auto& channel : clip.channels) {
      if (!in.ok()) break;
      channel.node = in.Pod<int32_t>();
      in.Vector(channel.position_times);
      in.Vector(channel.positions);
      in.Vector(channel.rotation_times);
      in.Vector(channel.rotations);
      in.Vector(channel.scale_times);
      in.Vector(channel.scales);
    }
  }
  std::fclose(file);
  if (!in.ok()) {
    PDebug::warn("{}: damaged model cache {}; importing again", path,
                 cache.string());
    return nullptr;
  }
  // Indices into the arrays must be in range, or the renderer reads past
  // them.
  const int node_count = static_cast<int>(model->nodes_.size());
  for (int i = 0; i < node_count; i++) {
    const auto& node = model->nodes_[i];
    if (node.parent >= node_count) return nullptr;
    // Walking children recurses, so the tree has to be a real one: every
    // child exists and points back at its parent, and no parent chain loops.
    for (int child : node.children) {
      if (child < 0 || child >= node_count || model->nodes_[child].parent != i)
        return nullptr;
    }
    int steps = 0;
    for (int up = node.parent; up >= 0; up = model->nodes_[up].parent) {
      if (++steps > node_count) return nullptr;
    }
    for (int mesh : node.meshes) {
      if (mesh < 0 || mesh >= static_cast<int>(model->meshes_.size()))
        return nullptr;
    }
  }
  for (const auto& mesh : model->meshes_) {
    if (mesh.node < 0 || mesh.node >= node_count || mesh.material < 0 ||
        mesh.material >= static_cast<int>(model->materials_.size())) {
      return nullptr;
    }
    for (const auto& bone : mesh.bones) {
      if (bone.node < 0 || bone.node >= node_count) return nullptr;
    }
    const size_t vertices = mesh.geometry->vertices.size();
    const size_t index_count = mesh.geometry->indices.size();
    for (uint32_t index : mesh.geometry->indices) {
      if (index >= vertices) return nullptr;
    }
    for (const auto& cluster : mesh.geometry->clusters) {
      if (cluster.first_index > index_count ||
          cluster.index_count > index_count - cluster.first_index) {
        return nullptr;
      }
    }
  }
  auto valid_times = [](const std::vector<float>& times, size_t values_size) {
    if (times.size() != values_size) return false;
    for (size_t i = 0; i < times.size(); ++i) {
      if (!std::isfinite(times[i])) return false;
      if (i > 0 && times[i] < times[i - 1]) return false;
    }
    return true;
  };
  for (const auto& clip : model->clips_) {
    for (const auto& channel : clip.channels) {
      if (channel.node < 0 || channel.node >= node_count) return nullptr;
      if (!valid_times(channel.position_times, channel.positions.size()) ||
          !valid_times(channel.rotation_times, channel.rotations.size()) ||
          !valid_times(channel.scale_times, channel.scales.size())) {
        return nullptr;
      }
    }
  }
  const double read_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  if (progress) progress->store(0.5f);

  // The textures, from their files, each once.
  using Key = std::pair<std::string, ModelTextureUse>;
  std::map<Key, std::shared_ptr<ImageData>> textures;
  std::vector<const Model::TextureSource*> wanted;
  for (const auto& sources : model->material_sources_) {
    for (const auto* source :
         {&sources.texture, &sources.emission, &sources.normal,
          &sources.opacity, &sources.orm}) {
      if (!source->reference.empty() &&
          textures.emplace(Key(source->reference, source->use), nullptr)
              .second) {
        wanted.push_back(source);
      }
    }
  }
  std::vector<std::shared_ptr<ImageData>> decoded(wanted.size());
  std::atomic<size_t> done{0};
  ParallelFor(wanted.size(), [&](size_t i) {
    decoded[i] = Model::DecodeTexture(path, *wanted[i], settings);
    if (progress) {
      progress->store(0.5f + 0.5f * static_cast<float>(++done) /
                                 static_cast<float>(wanted.size()));
    }
  });
  for (size_t i = 0; i < wanted.size(); i++) {
    textures[Key(wanted[i]->reference, wanted[i]->use)] = std::move(decoded[i]);
  }
  auto texture =
      [&](const Model::TextureSource& source) -> std::shared_ptr<ImageData> {
    if (source.reference.empty()) return nullptr;
    return textures[Key(source.reference, source.use)];
  };
  for (size_t m = 0; m < model->materials_.size(); m++) {
    const auto& sources = model->material_sources_[m];
    auto base_tex = texture(sources.texture);
    auto opacity_tex = texture(sources.opacity);
    model->materials_[m].texture =
        opacity_tex ? Model::CompositeOpacityMask(base_tex, opacity_tex)
                    : base_tex;
    model->materials_[m].emission_texture = texture(sources.emission);
    model->materials_[m].normal_texture = texture(sources.normal);
    model->materials_[m].orm_texture = texture(sources.orm);
  }
  model->Finish();
  if (progress) progress->store(1.0f);
  PDebug::log(
      "Loaded {} from the cache in {:.2f}s (meshes {:.2f}s)", path,
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count(),
      read_seconds);
  return model;
}

void ModelCache::Write(const Model& model, const std::string& path,
                       const ModelImportSettings& settings) {
  if (!Enabled() || model.embedded_textures_ || os::IsPacked(path)) return;
  const fs::path cache = CacheFile(path);
  if (cache.empty()) return;
  // Serialize in memory, then use the same exclusive, randomly named temp
  // file + rename path as every other save so a planted symlink cannot
  // redirect the write.
  std::string bytes;
  Writer out(bytes);
  out.Bytes(kMagic, sizeof(kMagic));
  out.Pod(CacheKey(path, settings));
  out.Pod<uint8_t>(model.root_on_object_ ? 1 : 0);
  out.Pod(static_cast<uint64_t>(model.nodes_.size()));
  for (const auto& node : model.nodes_) {
    out.String(node.name);
    out.Pod<int32_t>(node.parent);
    out.Vector(node.children);
    out.Vector(node.meshes);
    out.Pod(node.position);
    out.Pod(node.rotation);
    out.Pod(node.scale);
  }
  out.Pod(static_cast<uint64_t>(model.materials_.size()));
  for (size_t m = 0; m < model.materials_.size(); m++) {
    const ModelMaterial& material = model.materials_[m];
    out.String(material.name);
    out.Pod(material.color);
    out.Pod(material.metallic);
    out.Pod(material.smoothness);
    out.Pod(material.emission);
    out.Pod(material.normal_scale);
    out.Pod(material.ao_strength);
    out.Pod<uint8_t>(material.transparent ? 1 : 0);
    out.Pod<uint8_t>(material.alpha_masked ? 1 : 0);
    out.Pod<uint8_t>(material.double_sided ? 1 : 0);
    out.Pod(material.transmission);
    out.Pod(material.ior);
    out.Pod(material.transmission_color);
    out.Pod(material.thickness);
    out.Pod(material.reflectance);
    out.Pod(material.layers);
    const Model::MaterialSources sources = m < model.material_sources_.size()
                                               ? model.material_sources_[m]
                                               : Model::MaterialSources{};
    for (const Model::TextureSource* source :
         {&sources.texture, &sources.emission, &sources.normal,
          &sources.opacity, &sources.orm}) {
      out.String(source->reference);
      out.Pod(static_cast<uint8_t>(source->use));
      out.Pod(source->bump_scale);
    }
  }
  out.Pod(static_cast<uint64_t>(model.meshes_.size()));
  for (const auto& mesh : model.meshes_) {
    out.String(mesh.name);
    out.Pod<int32_t>(mesh.node);
    out.Pod<int32_t>(mesh.material);
    out.Vector(mesh.bones);
    out.Vector(mesh.geometry->vertices);
    out.Vector(mesh.geometry->indices);
    out.Vector(mesh.geometry->clusters);
    out.Pod(mesh.geometry->bounds_min);
    out.Pod(mesh.geometry->bounds_max);
    out.Pod<uint8_t>(mesh.geometry->skinned ? 1 : 0);
  }
  out.Pod(static_cast<uint64_t>(model.clips_.size()));
  for (const auto& clip : model.clips_) {
    out.String(clip.name);
    out.Pod(clip.duration);
    out.Pod(static_cast<uint64_t>(clip.channels.size()));
    for (const auto& channel : clip.channels) {
      out.Pod<int32_t>(channel.node);
      out.Vector(channel.position_times);
      out.Vector(channel.positions);
      out.Vector(channel.rotation_times);
      out.Vector(channel.rotations);
      out.Vector(channel.scale_times);
      out.Vector(channel.scales);
    }
  }
  if (!out.ok() || !os::WriteFileAtomic(cache, bytes)) {
    PDebug::warn("{}: could not write the model cache {}", path,
                 cache.string());
  }
}

}  // namespace Mercury
