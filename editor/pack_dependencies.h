// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * pack_dependencies.h
 *
 * Walks referenced assets starting from a project's .mproj and C++ source
 * literals so ReleaseBuild packs only files the game actually uses.
 */
#ifndef MERCURY_EDITOR_PACK_DEPENDENCIES_H
#define MERCURY_EDITOR_PACK_DEPENDENCIES_H

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace Mercury {

struct PackDependencyResult {
  // Project-relative generic paths (sorted, deduplicated) to pack into
  // game.mpack.
  std::vector<std::filesystem::path> files;
  std::vector<std::string> warnings;
  bool cancelled = false;
};

// Collects project files reachable from `project_file` (plus literal res://
// asset references in `src/` and `extra_icon`). Missing referenced files are
// recorded in `warnings` rather than aborting collection.
PackDependencyResult CollectReferencedProjectFiles(
    const std::filesystem::path& project_root,
    const std::filesystem::path& project_file,
    const std::filesystem::path& extra_icon = {},
    const std::atomic<bool>* cancel = nullptr);

}  // namespace Mercury

#endif  // MERCURY_EDITOR_PACK_DEPENDENCIES_H
