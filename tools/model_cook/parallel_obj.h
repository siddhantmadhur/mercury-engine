// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_MODEL_COOK_PARALLEL_OBJ_H
#define MERCURY_MODEL_COOK_PARALLEL_OBJ_H

#include <assimp/scene.h>

#include <assimp/Importer.hpp>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace Mercury::ModelCook {

// Returns true when `path` resolves inside `root` (or equals `root`),
// preventing relative-path escapes in referenced .mtl / texture files.
bool IsPathContainedIn(const std::filesystem::path& path,
                       const std::filesystem::path& root);

// Installs a confined read-only Assimp IOSystem restricted to `allowed_root`.
void UseConfinedIO(Assimp::Importer& importer,
                   const std::filesystem::path& allowed_root);

struct ParallelObjOptions {
  // Files smaller than this are left to a plain single-threaded import.
  size_t min_bytes = 32 * 1024 * 1024;
  // Post-processing flags for every piece (as for Importer::ReadFile).
  unsigned flags = 0;
  // Sets the importer's properties; called once per piece, on its thread.
  std::function<void(Assimp::Importer&)> configure;
  // The most pieces to cut the file into; 0 picks from the core count.
  size_t max_pieces = 0;
  // Containment root for external references (.mtl); empty falls back to the
  // model file's parent directory.
  std::filesystem::path allowed_root;
};

// Imports `path` in pieces across worker threads, or returns null if it should
// be imported whole (small file, single object, relative/freeform indices, or
// piece failure).
std::unique_ptr<aiScene> ImportObjInParallel(const std::string& path,
                                             const ParallelObjOptions& options);

}  // namespace Mercury::ModelCook

#endif  // MERCURY_MODEL_COOK_PARALLEL_OBJ_H
