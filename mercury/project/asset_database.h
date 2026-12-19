// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * asset_database.h
 *
 * Loads .masset files (Godot's .tres, Unity's .mat/.physicMaterial) by their
 * res:// path and caches them. A .masset is one section:
 *
 *   [masset]
 *   format = 2
 *   type = "Material"
 *   [masset.props]
 *   color = { color = [1.0, 1.0, 1.0, 1.0] }
 *
 * Asset types and their fields are registered in TypeRegistry.
 */
#ifndef MERCURY_PROJECT_ASSET_DATABASE_H
#define MERCURY_PROJECT_ASSET_DATABASE_H

#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "project/project.h"
#include "scripting/type_registry.h"
#include "serialization/mtext.h"

namespace Mercury {

struct Asset {
  std::string type;
  std::string path;  // res:// path
  mtext::PropertyList properties;

  // Zero-copy load from a cooked FlatBuffers CookedAsset ("MAST") binary.
  static std::shared_ptr<Asset> LoadCooked(std::span<const uint8_t> data,
                                           std::string* error = nullptr);
};

class AssetDatabase {
 public:
  explicit AssetDatabase(std::shared_ptr<const Project> project);

  /**
   * @brief Load (or return the cached copy of) an asset
   *
   * The file is read again when it changed on disk since the last load. The
   * result is a snapshot: a later reload makes a new Asset and leaves the one
   * returned here untouched, so holding it across loads is safe.
   * @return null if the file is missing or invalid; the error is logged
   */
  std::shared_ptr<const Asset> Load(std::string_view res_path);

  // Zero-copy load from a cooked FlatBuffers CookedAsset ("MAST") binary.
  // Caches the loaded asset under its res:// path when present.
  std::shared_ptr<const Asset> LoadCooked(std::span<const uint8_t> data,
                                          std::string* error = nullptr);

  /**
   * @brief Load an asset into its reflected C++ type, e.g. MaterialAsset
   *
   * Returns a default value when the path is empty or the asset is missing.
   */
  template <typename T>
  T LoadAs(std::string_view res_path) {
    if (res_path.empty()) return T{};
    if (auto asset = Load(res_path)) {
      return ReadFields<T>(asset->properties, asset->path);
    }
    return T{};
  }

  bool Save(const Asset& asset);

  // The type in the file's header, or "" if the file cannot be read.
  std::string TypeOf(std::string_view res_path);
  // The type of a file that is not a .masset, from its extension ("Model",
  // "AudioClip", "Prefab", ...); "" for a .masset or an unknown file.
  static std::string TypeFromExtension(std::string_view res_path);

  void Forget(std::string_view res_path);
  void Clear() {
    cache_.clear();
    overrides_.clear();
  }

  // Hot-reload & live-tuning hooks:
  // In-memory override served ahead of disk without modifying the file.
  void SetOverride(std::string_view res_path,
                   std::shared_ptr<const Asset> asset);
  void ForgetOverride(std::string_view res_path);
  // Replaces a cached asset atomically with an already-parsed snapshot.
  void ReplaceCached(std::string_view res_path,
                     std::shared_ptr<const Asset> asset,
                     const std::filesystem::path& file);
  std::vector<std::string> CachedPaths() const;

  const Project* GetProject() const { return project_.get(); }

 private:
  struct Entry {
    std::shared_ptr<const Asset> asset;
    std::filesystem::file_time_type modified;
  };

  std::shared_ptr<const Project> project_;
  std::map<std::string, Entry, std::less<>> cache_;
  std::map<std::string, std::shared_ptr<const Asset>, std::less<>> overrides_;
};

bool LoadAssetFile(const std::filesystem::path& file, Asset& out,
                   std::string* error = nullptr);
bool LoadCookedAsset(std::span<const uint8_t> data, Asset& out,
                     std::string* error = nullptr);
bool SaveAssetFile(const std::filesystem::path& file, const Asset& asset);

}  // namespace Mercury

#endif  // MERCURY_PROJECT_ASSET_DATABASE_H
