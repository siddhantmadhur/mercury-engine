// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "asset_database.h"

#include <system_error>

#include "asset_generated.h"
#include "debugger/debugger.h"
#include "os/filesystem.h"
#include "project/asset_importer.h"
#include "project/cooked_asset.h"

namespace Mercury {

namespace {

const mtext::KeySpec kMassetKeys{"masset",
                                 {"format", "editor_version", "type"},
                                 {},
                                 /*open_properties=*/true};

}  // namespace

bool LoadCookedAsset(std::span<const uint8_t> data, Asset& out,
                     std::string* error) {
  if (data.size() < 8 ||
      !Mercury::Fbs::CookedAssetBufferHasIdentifier(data.data())) {
    if (error) *error = "invalid cooked asset buffer identifier";
    return false;
  }
  flatbuffers::Verifier verifier(data.data(), data.size());
  if (!Mercury::Fbs::VerifyCookedAssetBuffer(verifier)) {
    if (error) *error = "corrupted cooked asset FlatBuffers payload";
    return false;
  }
  const auto* fbs = Mercury::Fbs::GetCookedAsset(data.data());
  if (!fbs) {
    if (error) *error = "empty cooked asset root table";
    return false;
  }
  out.type = fbs->type_name() ? fbs->type_name()->str() : std::string{};
  out.path = cooked::FbsResourcePath(fbs->resource());
  out.properties = cooked::FbsToPropertyList(fbs->properties());
  return true;
}

std::shared_ptr<Asset> Asset::LoadCooked(std::span<const uint8_t> data,
                                         std::string* error) {
  auto asset = std::make_shared<Asset>();
  if (!LoadCookedAsset(data, *asset, error)) return nullptr;
  return asset;
}

bool LoadAssetFile(const std::filesystem::path& file, Asset& out,
                   std::string* error) {
  if (auto cooked = cooked::TryReadCookedBytes(file, "MAST")) {
    return LoadCookedAsset(*cooked, out, error);
  }
  mtext::Document document;
  mtext::ParseError parse_error;
  if (!mtext::LoadFile(file, document, &parse_error)) {
    if (error) *error = file.string() + ":" + parse_error.ToString();
    return false;
  }
  auto header = document.Find("masset");
  if (!header) {
    if (error)
      *error = file.string() + ": missing [masset] header with format = 2";
    return false;
  }
  for (const mtext::KeyIssue& issue : mtext::CheckKeys(*header, kMassetKeys)) {
    PDebug::warn("{}: {}", file.string(), issue.Message());
  }
  mtext::AcceptMisplacedKeys(*header, kMassetKeys);
  out.type = header->attributes.GetString("type");
  out.properties = header->properties;
  return true;
}

bool SaveAssetFile(const std::filesystem::path& file, const Asset& asset) {
  mtext::Document document;
  auto& header = document.Add("masset");
  header.attributes.Set("type", asset.type);
  header.attributes.Set("format", 2);
  header.properties = asset.properties;
  return mtext::SaveFile(file, document);
}

AssetDatabase::AssetDatabase(std::shared_ptr<const Project> project)
    : project_(std::move(project)) {}

std::shared_ptr<const Asset> AssetDatabase::LoadCooked(
    std::span<const uint8_t> data, std::string* error) {
  auto asset = Asset::LoadCooked(data, error);
  if (!asset) return nullptr;
  if (!asset->type.empty() &&
      !TypeRegistry::Instance().FindAssetType(asset->type)) {
    PDebug::warn("{}: unknown asset type \"{}\"", asset->path, asset->type);
  }
  if (!asset->path.empty()) {
    Entry entry;
    entry.asset = asset;
    cache_.insert_or_assign(asset->path, std::move(entry));
  }
  return asset;
}

std::shared_ptr<const Asset> AssetDatabase::Load(std::string_view res_path) {
  if (res_path.empty() || !project_) return nullptr;
  if (auto ov = overrides_.find(res_path); ov != overrides_.end()) {
    return ov->second;
  }
  const auto file = project_->Resolve(res_path);
  if (file.empty()) {
    cache_.erase(std::string(res_path));
    return nullptr;
  }
  // Check cooked-first (.mercury/cooked/<profile>/..., <file>.mbin, or packed
  // cooked binary).
  const auto cooked_path =
      cooked::ResolveCookedPath(file, project_->GetRoot());
  const auto& target_file = cooked_path.empty() ? file : cooked_path;
  // Packed files never change, so they keep the default time.
  std::error_code ec;
  std::filesystem::file_time_type modified;
  if (!os::IsPacked(target_file))
    modified = std::filesystem::last_write_time(target_file, ec);
  if (ec) {
    PDebug::error("Asset not found: {}", res_path);
    cache_.erase(std::string(res_path));
    return nullptr;
  }

  auto it = cache_.find(res_path);
  if (it != cache_.end() && it->second.modified == modified) {
    return it->second.asset;
  }

  auto asset = std::make_shared<Asset>();
  std::string error;
  if (auto cooked =
          cooked::TryReadCookedBytes(file, "MAST", project_->GetRoot())) {
    if (!LoadCookedAsset(*cooked, *asset, &error)) {
      PDebug::error("Could not load cooked asset: {}", error);
      return nullptr;
    }
  } else if (!LoadAssetFile(file, *asset, &error)) {
    PDebug::error("Could not load asset: {}", error);
    return nullptr;
  }
  asset->path = std::string(res_path);
  if (!TypeRegistry::Instance().FindAssetType(asset->type)) {
    PDebug::warn("{}: unknown asset type \"{}\"", res_path, asset->type);
  }
  Entry entry;
  entry.asset = asset;
  entry.modified = modified;
  cache_.insert_or_assign(std::string(res_path), std::move(entry));
  return asset;
}

bool AssetDatabase::Save(const Asset& asset) {
  if (!project_) return false;
  const std::filesystem::path resolved = project_->Resolve(asset.path);
  if (resolved.empty() || !SaveAssetFile(resolved, asset)) {
    PDebug::error("Could not save asset {}", asset.path);
    return false;
  }
  Forget(asset.path);
  return true;
}

std::string AssetDatabase::TypeFromExtension(std::string_view res_path) {
  // The registry holds the engine's built-ins plus any the game registered.
  return AssetImporterRegistry::Instance().TypeFromExtension(res_path);
}

std::string AssetDatabase::TypeOf(std::string_view res_path) {
  if (!res_path.ends_with(kAssetExtension)) {
    std::string type = TypeFromExtension(res_path);
    return type.empty() ? "Texture" : type;
  }
  if (auto asset = Load(res_path)) return asset->type;
  return "";
}

void AssetDatabase::Forget(std::string_view res_path) {
  auto it = cache_.find(res_path);
  if (it != cache_.end()) cache_.erase(it);
}

void AssetDatabase::SetOverride(std::string_view res_path,
                                std::shared_ptr<const Asset> asset) {
  if (res_path.empty()) return;
  if (!asset) {
    ForgetOverride(res_path);
    return;
  }
  overrides_.insert_or_assign(std::string(res_path), std::move(asset));
}

void AssetDatabase::ForgetOverride(std::string_view res_path) {
  auto it = overrides_.find(res_path);
  if (it != overrides_.end()) overrides_.erase(it);
}

void AssetDatabase::ReplaceCached(std::string_view res_path,
                                  std::shared_ptr<const Asset> asset,
                                  const std::filesystem::path& file) {
  if (res_path.empty() || !asset) return;
  std::error_code ec;
  std::filesystem::file_time_type modified;
  if (!file.empty() && !os::IsPacked(file)) {
    modified = std::filesystem::last_write_time(file, ec);
    if (ec) modified = {};
  }
  Entry entry;
  entry.asset = std::move(asset);
  entry.modified = modified;
  cache_.insert_or_assign(std::string(res_path), std::move(entry));
}

std::vector<std::string> AssetDatabase::CachedPaths() const {
  std::vector<std::string> out;
  out.reserve(cache_.size());
  for (const auto& [path, entry] : cache_) {
    (void)entry;
    out.push_back(path);
  }
  return out;
}

}  // namespace Mercury
