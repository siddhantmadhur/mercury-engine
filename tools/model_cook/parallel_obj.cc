// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "parallel_obj.h"

#include <assimp/DefaultIOSystem.h>
#include <assimp/IOStream.hpp>
#include <assimp/IOSystem.hpp>
#include <assimp/MemoryIOWrapper.h>
#include <assimp/material.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "parallel_for.h"

namespace Mercury::ModelCook {

namespace fs = std::filesystem;

namespace {

constexpr size_t kMinPieceBytes = 4 * 1024 * 1024;

std::optional<std::vector<uint8_t>> ReadFileBytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return std::nullopt;
  const std::streamoff size = in.tellg();
  if (size < 0) return std::nullopt;
  std::vector<uint8_t> data(static_cast<size_t>(size));
  in.seekg(0, std::ios::beg);
  if (size > 0 &&
      !in.read(reinterpret_cast<char*>(data.data()), size)) {
    return std::nullopt;
  }
  return data;
}

class MemoryReadStream : public Assimp::IOStream {
 public:
  explicit MemoryReadStream(std::vector<uint8_t> data)
      : data_(std::move(data)) {}

  size_t Read(void* buffer, size_t size, size_t count) override {
    if (!buffer || size == 0 || count == 0 || pos_ >= data_.size()) return 0;
    const size_t items = std::min(count, (data_.size() - pos_) / size);
    if (items == 0) return 0;
    std::memcpy(buffer, data_.data() + pos_, items * size);
    pos_ += items * size;
    return items;
  }
  size_t Write(const void*, size_t, size_t) override { return 0; }
  aiReturn Seek(size_t offset, aiOrigin origin) override {
    size_t target = 0;
    switch (origin) {
      case aiOrigin_SET:
        target = offset;
        break;
      case aiOrigin_CUR:
        if (offset > data_.size() - pos_) return aiReturn_FAILURE;
        target = pos_ + offset;
        break;
      case aiOrigin_END:
        if (offset > data_.size()) return aiReturn_FAILURE;
        target = data_.size() - offset;
        break;
      default:
        return aiReturn_FAILURE;
    }
    if (target > data_.size()) return aiReturn_FAILURE;
    pos_ = target;
    return aiReturn_SUCCESS;
  }
  size_t Tell() const override { return pos_; }
  size_t FileSize() const override { return data_.size(); }
  void Flush() override {}

 private:
  std::vector<uint8_t> data_;
  size_t pos_ = 0;
};

class ConfinedIOSystem : public Assimp::IOSystem {
 public:
  explicit ConfinedIOSystem(fs::path allowed_root)
      : allowed_root_(std::move(allowed_root)) {}

  bool Exists(const char* file) const override {
    if (!file || !IsAllowed(file)) return false;
    std::error_code ec;
    return fs::exists(fs::path(file), ec);
  }
  char getOsSeparator() const override { return '/'; }
  Assimp::IOStream* Open(const char* file, const char* mode) override {
    if (!file || !mode) return nullptr;
    const bool read_only = std::strcmp(mode, "r") == 0 ||
                           std::strcmp(mode, "rb") == 0 ||
                           std::strcmp(mode, "rt") == 0;
    if (!read_only || !IsAllowed(file)) return nullptr;
    auto data = ReadFileBytes(fs::path(file));
    return data ? new MemoryReadStream(std::move(*data)) : nullptr;
  }
  void Close(Assimp::IOStream* file) override { delete file; }

 private:
  bool IsAllowed(const char* file) const {
    if (allowed_root_.empty()) return true;
    return IsPathContainedIn(fs::path(file), allowed_root_);
  }

  fs::path allowed_root_;
};

bool IsBlank(char c) { return c == ' ' || c == '\t'; }
bool IsSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' ||
         c == '\f';
}

enum class Line {
  kOther,
  kVertex,
  kTexCoord,
  kNormal,
  kIndexed,
  kObject,
  kUseMaterial,
  kMaterialLib,
  kUnsupported,
};

const char* LineEnd(const char* start, const char* end) {
  const char* p = start;
  while (p < end) {
    const char* newline =
        static_cast<const char*>(std::memchr(p, '\n', end - p));
    if (!newline) return end;
    const char* last = newline;
    if (last > start && last[-1] == '\r') last--;
    if (last > start && last[-1] == '\\') {
      p = newline + 1;
      continue;
    }
    return newline;
  }
  return end;
}

bool StartsWith(const char* p, const char* end, std::string_view word) {
  return static_cast<size_t>(end - p) > word.size() &&
         std::memcmp(p, word.data(), word.size()) == 0 &&
         IsBlank(p[word.size()]);
}

Line Classify(const char* p, const char* end, const char*& after) {
  while (p < end && IsBlank(*p)) p++;
  after = p;
  if (p >= end) return Line::kOther;
  const char c = *p;
  const bool next_blank = p + 1 < end && IsBlank(p[1]);
  switch (c) {
    case 'v':
      if (next_blank) {
        after = p + 1;
        return Line::kVertex;
      }
      if (p + 2 < end && IsBlank(p[2])) {
        if (p[1] == 't') {
          after = p + 2;
          return Line::kTexCoord;
        }
        if (p[1] == 'n') {
          after = p + 2;
          return Line::kNormal;
        }
      }
      return Line::kOther;
    case 'f':
    case 'l':
    case 'p':
      if (!next_blank) return Line::kOther;
      after = p + 1;
      return Line::kIndexed;
    case 'o':
    case 'g':
      if (!next_blank) return Line::kOther;
      after = p + 1;
      return Line::kObject;
    case 'u':
      if (!StartsWith(p, end, "usemtl")) return Line::kOther;
      after = p + 6;
      return Line::kUseMaterial;
    case 'm':
      if (!StartsWith(p, end, "mtllib")) return Line::kOther;
      after = p + 6;
      return Line::kMaterialLib;
    case 'c':
      return StartsWith(p, end, "cstype") || StartsWith(p, end, "curv")
                 ? Line::kUnsupported
                 : Line::kOther;
    case 's':
      return StartsWith(p, end, "surf") ? Line::kUnsupported : Line::kOther;
    default:
      return Line::kOther;
  }
}

std::string Trimmed(const char* p, const char* end) {
  while (p < end && IsSpace(*p)) p++;
  while (end > p && IsSpace(end[-1])) end--;
  return std::string(p, end);
}

std::string FirstWord(const char* p, const char* end) {
  while (p < end && IsSpace(*p)) p++;
  const char* word = p;
  while (p < end && !IsSpace(*p)) p++;
  return std::string(word, p);
}

struct RefRange {
  uint32_t lo[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
  uint32_t hi[3] = {0, 0, 0};
  void Merge(const RefRange& other) {
    for (int k = 0; k < 3; k++) {
      lo[k] = std::min(lo[k], other.lo[k]);
      hi[k] = std::max(hi[k], other.hi[k]);
    }
  }
};

bool NoteIndices(const char* p, const char* end, RefRange& range) {
  int position = 0;
  while (p < end && *p != '#') {
    const char c = *p;
    if (c == '/') {
      position++;
      p++;
    } else if (IsSpace(c)) {
      position = 0;
      p++;
    } else if (c == '-') {
      return false;
    } else if (c >= '0' && c <= '9') {
      uint64_t value = 0;
      while (p < end && *p >= '0' && *p <= '9') {
        value = std::min<uint64_t>(value * 10 + static_cast<uint64_t>(*p - '0'),
                                   UINT32_MAX);
        p++;
      }
      if (position <= 2 && value > 0) {
        range.lo[position] =
            std::min(range.lo[position], static_cast<uint32_t>(value));
        range.hi[position] =
            std::max(range.hi[position], static_cast<uint32_t>(value));
      }
    } else {
      p++;
    }
  }
  return true;
}

struct Event {
  Line kind;
  size_t offset;
  std::string text;
  uint32_t seen[3];
  bool faces_before = false;
  bool group = false;
  RefRange refs;
};

struct RangeScan {
  std::vector<Event> events;
  uint32_t counts[3] = {0, 0, 0};
  bool faces_since_object = false;
  bool has_object = false;
  RefRange head;
  bool unsupported = false;
};

void ScanRange(const char* base, size_t begin, size_t end, RangeScan& scan) {
  const char* p = base + begin;
  const char* stop = base + end;
  if (begin == 0 && end >= 3 && static_cast<uint8_t>(p[0]) == 0xEF &&
      static_cast<uint8_t>(p[1]) == 0xBB &&
      static_cast<uint8_t>(p[2]) == 0xBF) {
    p += 3;
  }
  size_t last_object = 0;
  while (p < stop) {
    const char* line_end = LineEnd(p, stop);
    const char* after = p;
    const Line kind = Classify(p, line_end, after);
    switch (kind) {
      case Line::kVertex:
        scan.counts[0]++;
        break;
      case Line::kTexCoord:
        scan.counts[1]++;
        break;
      case Line::kNormal:
        scan.counts[2]++;
        break;
      case Line::kIndexed: {
        scan.faces_since_object = true;
        RefRange& refs =
            scan.has_object ? scan.events[last_object].refs : scan.head;
        if (!NoteIndices(after, line_end, refs)) {
          scan.unsupported = true;
          return;
        }
        break;
      }
      case Line::kUnsupported:
        scan.unsupported = true;
        return;
      case Line::kObject:
      case Line::kUseMaterial:
      case Line::kMaterialLib: {
        std::string text = kind == Line::kObject ? FirstWord(after, line_end)
                                                 : Trimmed(after, line_end);
        if (text.empty()) break;
        Event event{kind,
                    static_cast<size_t>(p - base),
                    std::move(text),
                    {scan.counts[0], scan.counts[1], scan.counts[2]},
                    false,
                    false,
                    RefRange{}};
        if (kind == Line::kObject) {
          event.group = after[-1] == 'g';
          event.faces_before = scan.faces_since_object;
          scan.faces_since_object = false;
          scan.has_object = true;
          last_object = scan.events.size();
        }
        scan.events.push_back(std::move(event));
        break;
      }
      case Line::kOther:
        break;
    }
    p = line_end + 1;
  }
}

struct Piece {
  size_t begin = 0, end = 0;
  uint32_t first[3] = {0, 0, 0};
  uint32_t total[3] = {0, 0, 0};
  std::string material;
  std::vector<std::string> libraries;
};

bool RewriteIndexLine(const char* p, const char* end, const Piece& piece,
                      const uint32_t seen[3], std::string& out) {
  const bool global_quirk =
      piece.first[1] + seen[1] == 0 && piece.first[2] + seen[2] > 0;
  const bool local_quirk = seen[1] == 0 && seen[2] > 0;
  int position = 0;
  while (p < end) {
    const char c = *p;
    if (c == '#') {
      out.append(p, end - p);
      return true;
    }
    if (c == '/') {
      position++;
      out.push_back(c);
      p++;
    } else if (IsSpace(c)) {
      position = 0;
      out.push_back(c);
      p++;
    } else if (c == '-') {
      return false;
    } else if (c >= '0' && c <= '9') {
      uint64_t value = 0;
      while (p < end && *p >= '0' && *p <= '9') {
        value = value * 10 + static_cast<uint64_t>(*p - '0');
        p++;
        if (value > UINT32_MAX) return false;
      }
      int kind = position;
      if (position == 1 && piece.first[1] + seen[1] == 0 &&
          piece.first[2] + seen[2] > 0) {
        if (global_quirk != local_quirk) return false;
        kind = 2;
        position = 2;
      }
      if (kind > 2 || value == 0) return false;
      if (value <= piece.first[kind] ||
          value - piece.first[kind] > piece.total[kind]) {
        return false;
      }
      char digits[16];
      const auto result =
          std::to_chars(digits, digits + sizeof(digits),
                        static_cast<uint32_t>(value - piece.first[kind]));
      out.append(digits, result.ptr - digits);
    } else {
      out.push_back(c);
      p++;
    }
  }
  return true;
}

bool BuildPiece(const char* base, const Piece& piece, bool first,
                std::string& out) {
  out.reserve(piece.end - piece.begin + 4096);
  for (const std::string& library : piece.libraries) {
    out += "mtllib " + library + "\n";
  }
  const char* p = base + piece.begin;
  const char* stop = base + piece.end;
  uint32_t seen[3] = {0, 0, 0};
  if (!first) {
    const char* line_end = LineEnd(p, stop);
    out.append(p, std::min(line_end + 1, stop) - p);
    if (!piece.material.empty()) out += "usemtl " + piece.material + "\n";
    p = std::min(line_end + 1, stop);
  }
  while (p < stop) {
    const char* line_end = LineEnd(p, stop);
    const char* after = p;
    switch (Classify(p, line_end, after)) {
      case Line::kVertex:
        seen[0]++;
        break;
      case Line::kTexCoord:
        seen[1]++;
        break;
      case Line::kNormal:
        seen[2]++;
        break;
      case Line::kIndexed:
        out.append(p, after - p);
        if (!RewriteIndexLine(after, line_end, piece, seen, out)) return false;
        if (line_end < stop) out.push_back('\n');
        p = line_end + 1;
        continue;
      case Line::kUnsupported:
        return false;
      default:
        break;
    }
    out.append(p, std::min(line_end + 1, stop) - p);
    p = line_end + 1;
  }
  return true;
}

class PieceIOSystem : public Assimp::IOSystem {
 public:
  PieceIOSystem(std::string name, const std::string* text,
                const fs::path& allowed_root)
      : name_(std::move(name)), text_(text) {
    if (!allowed_root.empty()) {
      base_ = std::make_unique<ConfinedIOSystem>(allowed_root);
    } else {
      base_ = std::make_unique<Assimp::DefaultIOSystem>();
    }
  }

  bool Exists(const char* file) const override {
    return name_ == file || base_->Exists(file);
  }
  char getOsSeparator() const override { return base_->getOsSeparator(); }
  Assimp::IOStream* Open(const char* file, const char* mode) override {
    if (!file || !mode) return nullptr;
    if (name_ == file) {
      return new Assimp::MemoryIOStream(
          reinterpret_cast<const uint8_t*>(text_->data()), text_->size(),
          false);
    }
    return base_->Open(file, mode);
  }
  void Close(Assimp::IOStream* stream) override {
    if (dynamic_cast<Assimp::MemoryIOStream*>(stream)) {
      delete stream;
    } else {
      base_->Close(stream);
    }
  }

 private:
  std::string name_;
  const std::string* text_;
  std::unique_ptr<Assimp::IOSystem> base_;
};

std::string MaterialName(const aiMaterial* material) {
  aiString name;
  if (material && material->Get(AI_MATKEY_NAME, name) == AI_SUCCESS)
    return name.C_Str();
  return std::string();
}

void OffsetMeshIndices(aiNode* node, unsigned offset) {
  for (unsigned i = 0; i < node->mNumMeshes; i++) node->mMeshes[i] += offset;
  for (unsigned i = 0; i < node->mNumChildren; i++)
    OffsetMeshIndices(node->mChildren[i], offset);
}

void AppendMeshes(aiNode& into, const aiNode& from) {
  if (from.mNumMeshes == 0 || !from.mMeshes) return;
  if (into.mNumMeshes >
      std::numeric_limits<unsigned>::max() - from.mNumMeshes) {
    return;
  }
  const unsigned total = into.mNumMeshes + from.mNumMeshes;
  auto* meshes = new unsigned[total];
  if (into.mNumMeshes > 0 && into.mMeshes) {
    std::copy(into.mMeshes, into.mMeshes + into.mNumMeshes, meshes);
  }
  std::copy(from.mMeshes, from.mMeshes + from.mNumMeshes,
            meshes + into.mNumMeshes);
  delete[] into.mMeshes;
  into.mMeshes = meshes;
  into.mNumMeshes = total;
}

std::unique_ptr<aiScene> JoinScenes(
    std::vector<std::unique_ptr<aiScene>>& scenes,
    std::vector<std::unordered_set<std::string>>& named,
    const std::string& file_name) {
  auto joined = std::make_unique<aiScene>();
  joined->mRootNode = new aiNode;
  joined->mRootNode->mName.Set(file_name);
  if (!scenes.empty() && scenes[0]) joined->mFlags = scenes[0]->mFlags;

  std::vector<std::unique_ptr<aiNode>> children;
  std::vector<std::unique_ptr<aiMesh>> meshes;
  std::vector<std::unique_ptr<aiMaterial>> materials;
  std::unordered_map<std::string, unsigned> material_index;
  std::unordered_map<std::string, aiNode*> node_by_name;

  for (size_t piece = 0; piece < scenes.size(); piece++) {
    auto& scene = scenes[piece];
    if (!scene || !scene->mRootNode) return nullptr;
    std::vector<unsigned> remap(scene->mNumMaterials, 0);
    for (unsigned m = 0; m < scene->mNumMaterials; m++) {
      const std::string name = MaterialName(scene->mMaterials[m]);
      auto [it, added] = material_index.try_emplace(
          name, static_cast<unsigned>(materials.size()));
      if (added) {
        materials.emplace_back(scene->mMaterials[m]);
        scene->mMaterials[m] = nullptr;
      }
      remap[m] = it->second;
    }
    const unsigned mesh_base = static_cast<unsigned>(meshes.size());
    for (unsigned i = 0; i < scene->mNumMeshes; i++) {
      aiMesh* mesh = scene->mMeshes[i];
      if (!mesh || mesh->mMaterialIndex >= remap.size()) return nullptr;
      mesh->mMaterialIndex = remap[mesh->mMaterialIndex];
      meshes.emplace_back(mesh);
      scene->mMeshes[i] = nullptr;
    }
    aiNode* root = scene->mRootNode;
    if (root->mNumMeshes != 0) return nullptr;
    for (unsigned i = 0; i < root->mNumChildren; i++) {
      std::unique_ptr<aiNode> child(root->mChildren[i]);
      root->mChildren[i] = nullptr;
      if (!child) continue;
      OffsetMeshIndices(child.get(), mesh_base);
      if (auto name = named[piece].find(child->mName.C_Str());
          name != named[piece].end()) {
        named[piece].erase(name);
        if (auto it = node_by_name.find(child->mName.C_Str());
            it != node_by_name.end()) {
          AppendMeshes(*it->second, *child);
          continue;
        }
      }
      node_by_name.try_emplace(child->mName.C_Str(), child.get());
      child->mParent = joined->mRootNode;
      children.push_back(std::move(child));
    }
  }

  {
    std::vector<std::unique_ptr<aiMesh>> ordered;
    ordered.reserve(meshes.size());
    for (const auto& child : children) {
      for (unsigned i = 0; i < child->mNumMeshes; i++) {
        const unsigned old_index = child->mMeshes[i];
        if (old_index >= meshes.size()) return nullptr;
        child->mMeshes[i] = static_cast<unsigned>(ordered.size());
        ordered.push_back(std::move(meshes[old_index]));
      }
    }
    for (auto& mesh : meshes) {
      if (mesh) ordered.push_back(std::move(mesh));
    }
    meshes = std::move(ordered);
  }

  aiNode* root = joined->mRootNode;
  root->mNumChildren = static_cast<unsigned>(children.size());
  if (!children.empty()) {
    root->mChildren = new aiNode*[children.size()];
    for (size_t i = 0; i < children.size(); i++) {
      root->mChildren[i] = children[i].release();
    }
  }
  joined->mNumMeshes = static_cast<unsigned>(meshes.size());
  if (!meshes.empty()) {
    joined->mMeshes = new aiMesh*[meshes.size()];
    for (size_t i = 0; i < meshes.size(); i++) {
      joined->mMeshes[i] = meshes[i].release();
    }
  }
  joined->mNumMaterials = static_cast<unsigned>(materials.size());
  if (!materials.empty()) {
    joined->mMaterials = new aiMaterial*[materials.size()];
    for (size_t i = 0; i < materials.size(); i++) {
      joined->mMaterials[i] = materials[i].release();
    }
  }
  return joined;
}

}  // namespace

bool IsPathContainedIn(const fs::path& path, const fs::path& root) {
  if (root.empty()) return true;
  std::error_code ec1, ec2;
  fs::path norm_root = fs::weakly_canonical(fs::absolute(root, ec1), ec1);
  if (ec1) norm_root = fs::absolute(root).lexically_normal();
  fs::path norm_path = fs::weakly_canonical(fs::absolute(path, ec2), ec2);
  if (ec2) norm_path = fs::absolute(path).lexically_normal();

  auto r_it = norm_root.begin();
  auto p_it = norm_path.begin();
  for (; r_it != norm_root.end(); ++r_it, ++p_it) {
    if (*r_it == "" || *r_it == ".") continue;
    if (p_it == norm_path.end() || *p_it != *r_it) return false;
  }
  return true;
}

void UseConfinedIO(Assimp::Importer& importer, const fs::path& allowed_root) {
  if (!allowed_root.empty()) {
    importer.SetIOHandler(new ConfinedIOSystem(allowed_root));
  }
}

std::unique_ptr<aiScene> ImportObjInParallel(
    const std::string& path, const ParallelObjOptions& options) {
  if (WorkerThreadCount() < 2) return nullptr;
  std::error_code ec;
  const auto disk_size = fs::file_size(path, ec);
  if (!ec && disk_size < options.min_bytes) return nullptr;
  auto file = ReadFileBytes(fs::path(path));
  if (!file || file->size() < std::max<size_t>(options.min_bytes, 1))
    return nullptr;
  const char* base = reinterpret_cast<const char*>(file->data());
  const size_t size = file->size();

  const size_t range_count =
      std::clamp<size_t>(size / (1024 * 1024), 1, WorkerThreadCount() * 4);
  std::vector<size_t> bounds{0};
  for (size_t i = 1; i < range_count; i++) {
    size_t at =
        static_cast<size_t>(static_cast<uint64_t>(size) * i / range_count);
    at = std::max(bounds.back(), at);
    if (at >= size) break;
    while (at < size) {
      const char* newline =
          static_cast<const char*>(std::memchr(base + at, '\n', size - at));
      if (!newline) {
        at = size;
        break;
      }
      const char* last = newline;
      if (last > base && last[-1] == '\r') last--;
      at = static_cast<size_t>(newline - base) + 1;
      if (at > size) at = size;
      if (!(last > base && last[-1] == '\\')) break;
    }
    if (at > bounds.back() && at < size) bounds.push_back(at);
  }
  bounds.push_back(size);
  std::vector<RangeScan> scans(bounds.size() - 1);
  ParallelFor(scans.size(), [&](size_t i) {
    ScanRange(base, bounds[i], bounds[i + 1], scans[i]);
  });

  struct Object {
    size_t offset;
    std::string name;
    uint32_t seen[3];
    bool faces_before;
    bool group;
    RefRange refs;
  };
  std::vector<Object> objects;
  RefRange before_objects;
  std::vector<Event> others;
  uint32_t running[3] = {0, 0, 0};
  bool faces_carried = false;
  for (const RangeScan& scan : scans) {
    if (scan.unsupported) return nullptr;
    (objects.empty() ? before_objects : objects.back().refs).Merge(scan.head);
    bool first_object = true;
    for (const Event& event : scan.events) {
      Event absolute = event;
      for (int k = 0; k < 3; k++) absolute.seen[k] += running[k];
      if (event.kind == Line::kObject) {
        bool faces = event.faces_before;
        if (first_object) faces = faces || faces_carried;
        first_object = false;
        objects.push_back(
            {absolute.offset,
             absolute.text,
             {absolute.seen[0], absolute.seen[1], absolute.seen[2]},
             faces,
             event.group,
             event.refs});
      } else {
        others.push_back(std::move(absolute));
      }
    }
    faces_carried = scan.has_object ? scan.faces_since_object
                                    : faces_carried || scan.faces_since_object;
    for (int k = 0; k < 3; k++) running[k] += scan.counts[k];
  }
  const uint32_t totals[3] = {running[0], running[1], running[2]};
  if (objects.size() < 2) return nullptr;

  std::vector<std::string> previous_group(objects.size());
  std::vector<std::string> next_group(objects.size() + 1);
  {
    std::string last;
    for (size_t i = 0; i < objects.size(); i++) {
      previous_group[i] = last;
      if (objects[i].group) last = objects[i].name;
    }
    std::string next;
    for (size_t i = objects.size(); i-- > 0;) {
      if (objects[i].group) next = objects[i].name;
      next_group[i] = next;
    }
  }
  std::vector<RefRange> before_cut(objects.size() + 1);
  std::vector<RefRange> after_cut(objects.size() + 1);
  before_cut[0] = before_objects;
  for (size_t i = 0; i < objects.size(); i++) {
    before_cut[i + 1] = before_cut[i];
    before_cut[i + 1].Merge(objects[i].refs);
  }
  for (size_t i = objects.size(); i-- > 0;) {
    after_cut[i] = after_cut[i + 1];
    after_cut[i].Merge(objects[i].refs);
  }
  auto faces_stay_apart = [&](size_t i) {
    for (int k = 0; k < 3; k++) {
      if (before_cut[i].hi[k] > objects[i].seen[k]) return false;
      if (after_cut[i].lo[k] != UINT32_MAX &&
          after_cut[i].lo[k] <= objects[i].seen[k]) {
        return false;
      }
    }
    return true;
  };
  const size_t pieces_wanted =
      options.max_pieces ? options.max_pieces
                         : std::clamp<size_t>(size / kMinPieceBytes, 2,
                                              WorkerThreadCount() * 2);
  const size_t target = size / pieces_wanted;
  std::vector<size_t> cuts{0};
  size_t piece_start = 0;
  for (size_t i = 1; i < objects.size(); i++) {
    if (!objects[i].faces_before) continue;
    if (!previous_group[i].empty() && next_group[i] == previous_group[i])
      continue;
    if (!faces_stay_apart(i)) continue;
    if (objects[i].offset - piece_start >= target) {
      cuts.push_back(i);
      piece_start = objects[i].offset;
    }
  }
  if (cuts.size() < 2) return nullptr;

  std::vector<Piece> pieces(cuts.size());
  size_t other = 0;
  std::vector<std::string> libraries;
  std::string material;
  for (size_t i = 0; i < cuts.size(); i++) {
    Piece& piece = pieces[i];
    piece.begin = i == 0 ? 0 : objects[cuts[i]].offset;
    piece.end = i + 1 < cuts.size() ? objects[cuts[i + 1]].offset : size;
    for (int k = 0; k < 3; k++) {
      piece.first[k] = i == 0 ? 0 : objects[cuts[i]].seen[k];
      const uint32_t after =
          i + 1 < cuts.size() ? objects[cuts[i + 1]].seen[k] : totals[k];
      piece.total[k] = after - piece.first[k];
    }
    while (other < others.size() && others[other].offset < piece.begin) {
      if (others[other].kind == Line::kMaterialLib) {
        libraries.push_back(others[other].text);
      } else {
        material = others[other].text;
      }
      other++;
    }
    if (i > 0) {
      piece.libraries = libraries;
      piece.material = material;
    }
  }

  std::vector<std::unordered_set<std::string>> named(pieces.size());
  std::unordered_set<std::string> seen_in_piece;
  for (size_t i = 0, piece = 0; i < objects.size(); i++) {
    if (piece + 1 < cuts.size() && i >= cuts[piece + 1]) {
      piece++;
      seen_in_piece.clear();
    }
    if (seen_in_piece.insert(objects[i].name).second && !objects[i].group) {
      named[piece].insert(objects[i].name);
    }
  }

  const fs::path file_path(path);
  const std::string stem = file_path.stem().string();
  std::vector<std::unique_ptr<aiScene>> scenes(pieces.size());
  std::atomic<bool> failed{false};
  ParallelFor(pieces.size(), [&](size_t i) {
    if (failed) return;
    std::string text;
    if (!BuildPiece(base, pieces[i], i == 0, text)) {
      failed = true;
      return;
    }
    const std::string name = (file_path.parent_path() /
                              (stem + ".__piece" + std::to_string(i) + ".obj"))
                                 .string();
    Assimp::Importer importer;
    const fs::path effective_root = options.allowed_root.empty()
                                        ? file_path.parent_path()
                                        : options.allowed_root;
    importer.SetIOHandler(new PieceIOSystem(name, &text, effective_root));
    if (options.configure) options.configure(importer);
    const aiScene* scene = importer.ReadFile(name, options.flags);
    if (!scene || !scene->mRootNode) {
      failed = true;
      return;
    }
    scenes[i].reset(importer.GetOrphanedScene());
  });
  if (failed) return nullptr;
  return JoinScenes(scenes, named, file_path.filename().string());
}

}  // namespace Mercury::ModelCook
