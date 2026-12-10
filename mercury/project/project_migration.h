// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * project_migration.h
 *
 * Multi-version game project folder structure migration engine.
 *
 * Migrations are composed from sequential versioned steps (v1 -> v2, and
 * future v2 -> v3, ...) so a project from any older layout version can be
 * upgraded cleanly in one operation. Call PlanProjectMigration() to preview
 * folder moves, file rewrites, conflicts and warnings without touching disk,
 * then ApplyProjectMigration() to execute with automatic rollback on failure
 * and optional pre-migration backup.
 */
#ifndef MERCURY_PROJECT_PROJECT_MIGRATION_H
#define MERCURY_PROJECT_PROJECT_MIGRATION_H

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "project/project_layout.h"

namespace Mercury {

struct FolderMoveRule {
  std::string_view from_rel;
  std::string_view to_rel;
};

struct PathPrefixRule {
  std::string_view from_prefix;
  std::string_view to_prefix;
};

struct IncludeRewriteRule {
  std::string_view from_prefix;
  std::string_view to_prefix;
};

struct LayoutMigrationStep {
  int from_version = 0;
  int to_version = 0;
  std::string_view title;
  std::string_view description;
  std::vector<FolderMoveRule> folder_moves;
  std::vector<PathPrefixRule> res_prefix_rewrites;
  std::vector<IncludeRewriteRule> cpp_include_rewrites;
};

// Returns the ordered chain of migration steps from `from_version` to
// `to_version`, or empty if no upgrade is needed or the range is unsupported.
std::vector<const LayoutMigrationStep*> GetLayoutMigrationSteps(
    int from_version, int to_version = kLatestProjectLayoutVersion);

// Applies all res:// path prefix rewrites across [from_version, to_version].
std::string RewriteResPathForMigration(
    std::string_view res_path, int from_version,
    int to_version = kLatestProjectLayoutVersion);

struct PlannedFolderMove {
  std::string from_rel;
  std::string to_rel;
  bool case_only = false;
};

struct PlannedFileRewrite {
  std::string path_before;  // project-relative generic path before moves
  std::string path_after;   // project-relative generic path after moves
  int replacement_count = 0;
  bool is_cpp_source = false;
  std::vector<std::string> sample_changes;
};

struct ProjectMigrationOptions {
  int target_version = kLatestProjectLayoutVersion;
  bool rewrite_cpp_sources = true;
  bool create_backup = false;
  // Optional explicit destination directory for the backup. When empty and
  // create_backup is true, writes to
  // <project_root>/.mercury/backups/layout-v<from>-to-v<to>-<timestamp>.
  std::filesystem::path backup_dir;
};

struct ProjectMigrationPlan {
  std::filesystem::path mproj_file;
  std::filesystem::path project_root;
  int from_version = 0;
  int to_version = 0;
  std::vector<std::string> steps;
  std::vector<PlannedFolderMove> folder_moves;
  std::vector<PlannedFileRewrite> file_rewrites;
  std::vector<std::string> conflicts;
  std::vector<std::string> warnings;

  bool AlreadyUpToDate() const {
    return conflicts.empty() && from_version >= to_version && from_version > 0;
  }
  bool CanApply() const {
    return conflicts.empty() && from_version > 0 && from_version < to_version;
  }
};

struct ProjectMigrationResult {
  bool ok = false;
  bool rolled_back = false;
  int from_version = 0;
  int to_version = 0;
  int folders_moved = 0;
  int files_rewritten = 0;
  int references_updated = 0;
  std::filesystem::path backup_path;
  std::vector<std::string> warnings;
  std::string error;
};

// Inspects a project on disk without modifying anything and produces a
// complete migration preview, including conflicts and warnings.
ProjectMigrationPlan PlanProjectMigration(
    const std::filesystem::path& mproj_file,
    const ProjectMigrationOptions& options = {});

// Executes the planned migration, updating folder names, file references, and
// [project.props] layout_version. Rolls back cleanly on error.
ProjectMigrationResult ApplyProjectMigration(
    const std::filesystem::path& mproj_file,
    const ProjectMigrationOptions& options = {});

}  // namespace Mercury

#endif  // MERCURY_PROJECT_PROJECT_MIGRATION_H
