// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * project_scaffold.h
 *
 * The editor-managed build and LSP files of a project:
 *
 *   .mercury/cmake/CMakeLists.txt  regenerated when missing or changed
 *   .clangd                        regenerated every time the project opens
 *   compile_commands.json          link to
 * .mercury/build/debug/compile_commands.json
 *
 * Game projects do not keep a CMakeLists.txt or CMakePresets.json in their
 * root folder; the editor owns the CMake project so engine build updates apply
 * automatically. Generating these files does not run project code. Call this
 * when a project is created and whenever one is opened or built.
 */
#ifndef MERCURY_EDITOR_PROJECT_SCAFFOLD_H
#define MERCURY_EDITOR_PROJECT_SCAFFOLD_H

#include <filesystem>
#include <string>

namespace Mercury {
class Project;
}

namespace Mercury::EditorUI {

/**
 * @brief Writes/refreshes `.mercury/cmake/CMakeLists.txt` from the project
 *
 * Only rewrites the file on disk when its content changed so CMake configure
 * timestamps stay stable unless the build template or `.mproj` `[build]`
 * settings actually changed. Returns the `.mercury/cmake` directory on
 * success, or an empty path (with `error` populated) on failure.
 */
std::filesystem::path EnsureProjectCmakeLists(const Project& project,
                                              std::string* error = nullptr);

/**
 * @brief True when a legacy user-owned `CMakeLists.txt` exists in `root`
 *
 * The editor always uses `.mercury/cmake/CMakeLists.txt`; callers can warn the
 * user that a leftover root `CMakeLists.txt` is ignored and can be deleted.
 */
bool HasLegacyProjectCMakeLists(const std::filesystem::path& root);

/**
 * @brief Writes/refreshes a project's generated build and LSP files
 *
 * `.mercury/cmake/CMakeLists.txt` is refreshed when missing or changed,
 * `.clangd` is rewritten on every call from the running engine SDK and `.mproj`
 * `[build]` settings, and the compile_commands link is refreshed when a
 * database exists.
 */
void ScaffoldProject(const Project& project);

/**
 * @brief Points the project's compile_commands.json at the debug database
 *
 * A no-op when the database does not exist yet. Called after every project
 * configure (including the ones Play and the systems loader run).
 */
void RefreshProjectCompileCommands(const std::filesystem::path& root);

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_PROJECT_SCAFFOLD_H
