// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project/cooked_asset.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <system_error>

#include "os/filesystem.h"

namespace Mercury::cooked {

namespace {

constexpr int kMaxVariantDepth = 128;

float FiniteOrZero(float v) { return std::isfinite(v) ? v : 0.0f; }

double FiniteOrZeroDouble(double v) { return std::isfinite(v) ? v : 0.0; }

std::filesystem::path AppendMbinExtension(const std::filesystem::path& path) {
  std::filesystem::path out = path;
  out += ".mbin";
  return out;
}

std::filesystem::path AppendKtx2Extension(const std::filesystem::path& path) {
  std::filesystem::path out = path;
  out += ".ktx2";
  return out;
}

constexpr uint8_t kKtx2Magic[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                    0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};

bool HasExtensionIgnoreCase(const std::filesystem::path& p,
                            std::string_view ext) {
  std::string actual = p.extension().string();
  if (actual.size() != ext.size()) return false;
  for (size_t i = 0; i < actual.size(); ++i) {
    char a = actual[i];
    char b = ext[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

std::filesystem::path FindCookedProjectRoot(
    const std::filesystem::path& source_path) {
  std::filesystem::path start = source_path;
  if (start.is_relative()) {
    std::error_code ec;
    const auto abs = std::filesystem::absolute(start, ec);
    if (!ec) start = abs;
  }
  std::filesystem::path cur = start.parent_path();
  for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
    if (os::Exists(cur / ".mercury" / "cooked")) return cur;
    std::filesystem::path parent = cur.parent_path();
    if (parent == cur) break;
    cur = std::move(parent);
  }
  return {};
}

std::filesystem::path CookedCacheCandidate(
    const std::filesystem::path& source_path,
    const std::filesystem::path& project_root, std::string_view profile) {
  if (source_path.empty()) return {};
  const std::filesystem::path effective_root =
      project_root.empty() ? FindCookedProjectRoot(source_path) : project_root;
  if (effective_root.empty()) return {};
  std::error_code ec;
  const std::filesystem::path norm_root = effective_root.lexically_normal();
  const std::filesystem::path norm_src = source_path.lexically_normal();
  std::filesystem::path rel = norm_src.lexically_relative(norm_root);
  if (rel.empty() || *rel.begin() == "..") {
    const std::filesystem::path canon_root =
        std::filesystem::weakly_canonical(effective_root, ec);
    if (!ec) {
      const std::filesystem::path canon_src =
          std::filesystem::weakly_canonical(source_path, ec);
      if (!ec) rel = canon_src.lexically_relative(canon_root);
    }
  }
  if (rel.empty() || *rel.begin() == "..") return {};
  const std::string prof =
      profile.empty() ? DefaultCookedProfile() : std::string(profile);
  return AppendMbinExtension(effective_root / ".mercury" / "cooked" / prof /
                             rel);
}

}  // namespace

uint64_t Fnv1a64(std::string_view text) {
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : text) {
    hash ^= static_cast<uint64_t>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string DefaultCookedProfile() {
  if (const char* env = std::getenv("MERCURY_COOKED_PROFILE");
      env && env[0] != '\0') {
    return std::string(env);
  }
#if defined(__EMSCRIPTEN__) || defined(MERCURY_PLATFORM_WEB)
  return "web";
#else
  return "desktop";
#endif
}

bool HasFlatBufferIdentifier(std::span<const uint8_t> bytes,
                             const char ident[4]) {
  return bytes.size() >= 8 && std::memcmp(bytes.data() + 4, ident, 4) == 0;
}

std::filesystem::path ResolveCookedPath(
    const std::filesystem::path& source_path,
    const std::filesystem::path& project_root, std::string_view profile) {
  if (source_path.empty()) return {};

  {
    const auto cache_candidate =
        CookedCacheCandidate(source_path, project_root, profile);
    if (!cache_candidate.empty() && os::Exists(cache_candidate)) {
      return cache_candidate;
    }
  }

  if (HasExtensionIgnoreCase(source_path, ".mbin") ||
      HasExtensionIgnoreCase(source_path, ".ktx2")) {
    if (os::Exists(source_path)) return source_path;
    return {};
  }

  const auto sidecar = AppendMbinExtension(source_path);
  if (os::Exists(sidecar)) return sidecar;
  return {};
}

std::optional<std::vector<uint8_t>> TryReadCookedBytes(
    const std::filesystem::path& source_path, const char expected_ident[4],
    const std::filesystem::path& project_root, std::string_view profile) {
  if (source_path.empty()) return std::nullopt;

  auto try_path = [&](const std::filesystem::path& candidate)
      -> std::optional<std::vector<uint8_t>> {
    if (candidate.empty() || !os::Exists(candidate)) return std::nullopt;
    auto bytes = os::ReadBytes(candidate);
    if (!bytes || !HasFlatBufferIdentifier(*bytes, expected_ident)) {
      return std::nullopt;
    }
    return bytes;
  };

  {
    const auto cache_candidate =
        CookedCacheCandidate(source_path, project_root, profile);
    if (auto bytes = try_path(cache_candidate)) return bytes;
  }

  if (!HasExtensionIgnoreCase(source_path, ".mbin")) {
    if (auto bytes = try_path(AppendMbinExtension(source_path))) return bytes;
  }

  return try_path(source_path);
}

std::optional<std::vector<uint8_t>> TryReadCookedKtx2Bytes(
    const std::filesystem::path& source_path,
    const std::filesystem::path& project_root, std::string_view profile) {
  if (source_path.empty()) return std::nullopt;

  auto try_path = [&](const std::filesystem::path& candidate)
      -> std::optional<std::vector<uint8_t>> {
    if (candidate.empty() || !os::Exists(candidate)) return std::nullopt;
    auto bytes = os::ReadBytes(candidate);
    if (!bytes || bytes->size() < sizeof(kKtx2Magic) ||
        std::memcmp(bytes->data(), kKtx2Magic, sizeof(kKtx2Magic)) != 0) {
      return std::nullopt;
    }
    return bytes;
  };

  {
    const auto mbin_candidate =
        CookedCacheCandidate(source_path, project_root, profile);
    if (!mbin_candidate.empty()) {
      std::filesystem::path ktx2_candidate = mbin_candidate;
      ktx2_candidate.replace_extension(".ktx2");
      if (auto bytes = try_path(ktx2_candidate)) return bytes;
    }
  }

  if (!HasExtensionIgnoreCase(source_path, ".ktx2")) {
    if (auto bytes = try_path(AppendKtx2Extension(source_path))) return bytes;
  }

  return try_path(source_path);
}

std::string FbsResourcePath(const Mercury::Fbs::ResourceRef* ref) {
  if (!ref || !ref->debug_path()) return {};
  return ref->debug_path()->str();
}

mtext::Variant FbsToVariant(Mercury::Fbs::VariantValue type, const void* value,
                            int depth) {
  using VV = Mercury::Fbs::VariantValue;
  if (!value || depth >= kMaxVariantDepth) return mtext::Variant{};

  switch (type) {
    case VV::NONE:
      return mtext::Variant{};
    case VV::BoolValue: {
      const auto* b = static_cast<const Mercury::Fbs::BoolValue*>(value);
      return mtext::Variant(b->v());
    }
    case VV::IntValue: {
      const auto* i = static_cast<const Mercury::Fbs::IntValue*>(value);
      return mtext::Variant(i->v());
    }
    case VV::FloatValue: {
      const auto* f = static_cast<const Mercury::Fbs::FloatValue*>(value);
      return mtext::Variant(FiniteOrZeroDouble(f->v()));
    }
    case VV::StringValue: {
      const auto* s = static_cast<const Mercury::Fbs::StringValue*>(value);
      return mtext::Variant(s->v() ? s->v()->str() : std::string{});
    }
    case VV::Vec2Value: {
      const auto* v = static_cast<const Mercury::Fbs::Vec2Value*>(value);
      if (!v->v()) return mtext::Variant(glm::vec2(0.0f));
      return mtext::Variant(
          glm::vec2(FiniteOrZero(v->v()->x()), FiniteOrZero(v->v()->y())));
    }
    case VV::Vec3Value: {
      const auto* v = static_cast<const Mercury::Fbs::Vec3Value*>(value);
      if (!v->v()) return mtext::Variant(glm::vec3(0.0f));
      return mtext::Variant(glm::vec3(FiniteOrZero(v->v()->x()),
                                      FiniteOrZero(v->v()->y()),
                                      FiniteOrZero(v->v()->z())));
    }
    case VV::Vec4Value: {
      const auto* v = static_cast<const Mercury::Fbs::Vec4Value*>(value);
      if (!v->v()) return mtext::Variant(mtext::Color{glm::vec4(0.0f)});
      return mtext::Variant(mtext::Color{
          glm::vec4(FiniteOrZero(v->v()->x()), FiniteOrZero(v->v()->y()),
                    FiniteOrZero(v->v()->z()), FiniteOrZero(v->v()->w()))});
    }
    case VV::QuatValue: {
      const auto* q = static_cast<const Mercury::Fbs::QuatValue*>(value);
      if (!q->v())
        return mtext::Variant(mtext::Color{glm::vec4(0.0f, 0.0f, 0.0f, 1.0f)});
      return mtext::Variant(mtext::Color{
          glm::vec4(FiniteOrZero(q->v()->x()), FiniteOrZero(q->v()->y()),
                    FiniteOrZero(q->v()->z()), FiniteOrZero(q->v()->w()))});
    }
    case VV::ColorValue: {
      const auto* c = static_cast<const Mercury::Fbs::ColorValue*>(value);
      if (!c->v()) return mtext::Variant(mtext::Color{});
      return mtext::Variant(mtext::Color{
          glm::vec4(FiniteOrZero(c->v()->r()), FiniteOrZero(c->v()->g()),
                    FiniteOrZero(c->v()->b()), FiniteOrZero(c->v()->a()))});
    }
    case VV::NodePathValue: {
      const auto* np = static_cast<const Mercury::Fbs::NodePathValue*>(value);
      return mtext::Variant(
          mtext::NodePath{np->path() ? np->path()->str() : std::string{}});
    }
    case VV::ExtResourceValue: {
      const auto* er =
          static_cast<const Mercury::Fbs::ExtResourceValue*>(value);
      return mtext::Variant(
          mtext::ExtResource{er->id() ? er->id()->str() : std::string{}});
    }
    case VV::ResourceRef: {
      const auto* rr = static_cast<const Mercury::Fbs::ResourceRef*>(value);
      return mtext::Variant(mtext::Resource{FbsResourcePath(rr)});
    }
    case VV::ArrayValue: {
      const auto* arr = static_cast<const Mercury::Fbs::ArrayValue*>(value);
      mtext::Array out;
      if (const auto* items = arr->items()) {
        out.reserve(items->size());
        for (const auto* box : *items) {
          if (!box) {
            out.emplace_back();
          } else {
            out.push_back(
                FbsToVariant(box->value_type(), box->value(), depth + 1));
          }
        }
      }
      return mtext::Variant(std::move(out));
    }
    case VV::BytesValue: {
      const auto* bv = static_cast<const Mercury::Fbs::BytesValue*>(value);
      if (!bv->data()) return mtext::Variant(std::string{});
      return mtext::Variant(
          std::string(reinterpret_cast<const char*>(bv->data()->data()),
                      bv->data()->size()));
    }
  }
  return mtext::Variant{};
}

mtext::PropertyList FbsToPropertyList(
    const flatbuffers::Vector<flatbuffers::Offset<Mercury::Fbs::PropertyEntry>>*
        entries) {
  mtext::PropertyList out;
  if (!entries) return out;
  for (const auto* entry : *entries) {
    if (!entry || !entry->key()) continue;
    out.Set(entry->key()->string_view(),
            FbsToVariant(entry->value_type(), entry->value(), 0));
  }
  return out;
}

mtext::Section FbsToSection(const Mercury::Fbs::CookedSection* section) {
  mtext::Section out;
  if (!section) return out;
  if (section->tag()) out.tag = section->tag()->str();
  out.attributes = FbsToPropertyList(section->attributes());
  out.properties = FbsToPropertyList(section->properties());
  return out;
}

std::pair<Mercury::Fbs::VariantValue, flatbuffers::Offset<void>> VariantToFbs(
    flatbuffers::FlatBufferBuilder& fbb, const mtext::Variant& v, int depth) {
  using VV = Mercury::Fbs::VariantValue;
  if (depth >= kMaxVariantDepth) return {VV::NONE, 0};

  switch (v.GetType()) {
    case mtext::Variant::Type::kNil:
      return {VV::NONE, 0};
    case mtext::Variant::Type::kBool: {
      const auto off = Mercury::Fbs::CreateBoolValue(fbb, *v.Get<bool>());
      return {VV::BoolValue, off.Union()};
    }
    case mtext::Variant::Type::kInt: {
      const auto off = Mercury::Fbs::CreateIntValue(fbb, *v.Get<int64_t>());
      return {VV::IntValue, off.Union()};
    }
    case mtext::Variant::Type::kFloat: {
      const auto off = Mercury::Fbs::CreateFloatValue(fbb, *v.Get<double>());
      return {VV::FloatValue, off.Union()};
    }
    case mtext::Variant::Type::kString: {
      const auto off = Mercury::Fbs::CreateStringValueDirect(
          fbb, v.Get<std::string>()->c_str());
      return {VV::StringValue, off.Union()};
    }
    case mtext::Variant::Type::kVector2: {
      const auto& vec = *v.Get<glm::vec2>();
      const Mercury::Fbs::Vec2 fv(vec.x, vec.y);
      const auto off = Mercury::Fbs::CreateVec2Value(fbb, &fv);
      return {VV::Vec2Value, off.Union()};
    }
    case mtext::Variant::Type::kVector3: {
      const auto& vec = *v.Get<glm::vec3>();
      const Mercury::Fbs::Vec3 fv(vec.x, vec.y, vec.z);
      const auto off = Mercury::Fbs::CreateVec3Value(fbb, &fv);
      return {VV::Vec3Value, off.Union()};
    }
    case mtext::Variant::Type::kColor: {
      const auto& col = *v.Get<mtext::Color>();
      const Mercury::Fbs::Color fc(col.rgba.r, col.rgba.g, col.rgba.b,
                                   col.rgba.a);
      const auto off = Mercury::Fbs::CreateColorValue(fbb, &fc);
      return {VV::ColorValue, off.Union()};
    }
    case mtext::Variant::Type::kNodePath: {
      const auto off = Mercury::Fbs::CreateNodePathValueDirect(
          fbb, v.Get<mtext::NodePath>()->path.c_str());
      return {VV::NodePathValue, off.Union()};
    }
    case mtext::Variant::Type::kExtResource: {
      const auto off = Mercury::Fbs::CreateExtResourceValueDirect(
          fbb, v.Get<mtext::ExtResource>()->id.c_str());
      return {VV::ExtResourceValue, off.Union()};
    }
    case mtext::Variant::Type::kResource: {
      const auto& path = v.Get<mtext::Resource>()->path;
      const auto off = Mercury::Fbs::CreateResourceRefDirect(fbb, Fnv1a64(path),
                                                             path.c_str());
      return {VV::ResourceRef, off.Union()};
    }
    case mtext::Variant::Type::kArray: {
      const auto& arr = *v.Get<mtext::Array>();
      std::vector<flatbuffers::Offset<Mercury::Fbs::VariantBox>> boxes;
      boxes.reserve(arr.size());
      for (const auto& item : arr) {
        auto [item_type, item_off] = VariantToFbs(fbb, item, depth + 1);
        boxes.push_back(
            Mercury::Fbs::CreateVariantBox(fbb, item_type, item_off));
      }
      const auto off = Mercury::Fbs::CreateArrayValueDirect(fbb, &boxes);
      return {VV::ArrayValue, off.Union()};
    }
  }
  return {VV::NONE, 0};
}

flatbuffers::Offset<
    flatbuffers::Vector<flatbuffers::Offset<Mercury::Fbs::PropertyEntry>>>
PropertyListToFbs(flatbuffers::FlatBufferBuilder& fbb,
                  const mtext::PropertyList& props) {
  std::vector<flatbuffers::Offset<Mercury::Fbs::PropertyEntry>> entries;
  entries.reserve(props.size());
  for (const auto& prop : props) {
    auto [val_type, val_off] = VariantToFbs(fbb, prop.value, 0);
    const auto key_off = fbb.CreateString(prop.key);
    entries.push_back(
        Mercury::Fbs::CreatePropertyEntry(fbb, key_off, val_type, val_off));
  }
  return fbb.CreateVector(entries);
}

flatbuffers::Offset<Mercury::Fbs::CookedSection> SectionToFbs(
    flatbuffers::FlatBufferBuilder& fbb, const mtext::Section& section) {
  const auto tag_off = fbb.CreateString(section.tag);
  const auto attrs_off = PropertyListToFbs(fbb, section.attributes);
  const auto props_off = PropertyListToFbs(fbb, section.properties);
  return Mercury::Fbs::CreateCookedSection(fbb, tag_off, attrs_off, props_off);
}

}  // namespace Mercury::cooked
