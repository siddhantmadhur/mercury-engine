// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * project_layout.h
 *
 * Versioned folder layout descriptor for Mercury game projects.
 *
 * Layout v1 (legacy, when [project.props] layout_version is omitted or 1):
 *   src/                  C++ gameplay code (src/generated/ for codegen)
 *   system/               C++ editor extensions
 *   assets/               .masset, models, textures, audio
 *   maps/                 .mmap scenes
 *   ui/                   .uxml, .uss
 *   input/                .minput
 *   animations/           .manim
 *   prefabs/              .mprefab
 *   tests/                scripted .input tests
 *   Builds/               packaged game builds
 *
 * Layout v2 (current, [project.props] layout_version = 2):
 *   Source/               C++ gameplay code (Source/Generated/ for codegen)
 *   Extensions/           C++ editor extensions
 *   Content/
 *     Maps/               .mmap scenes
 *     Materials/          default and user materials
 *     Assets/             general .masset, models, textures, audio
 *     Prefabs/            .mprefab
 *     Animations/         .manim
 *     Interface/          .uxml, .uss
 *     Input/              .minput
 *   Tests/                scripted .input tests
 *   Builds/               packaged game builds
 */
#ifndef MERCURY_PROJECT_PROJECT_LAYOUT_H
#define MERCURY_PROJECT_PROJECT_LAYOUT_H

#include <string>
#include <string_view>

namespace Mercury {

constexpr int kLegacyProjectLayoutVersion = 1;
constexpr int kLatestProjectLayoutVersion = 2;

struct ProjectLayout {
  int version = kLatestProjectLayoutVersion;

  // Top-level code and tooling folders (relative to project root).
  std::string_view source_dir;
  std::string_view generated_dir;
  std::string_view extensions_dir;
  std::string_view tests_dir;
  std::string_view builds_dir;

  // Content root and content category folders (relative to project root).
  // content_dir is empty for v1 (flat root folders) and "Content" for v2.
  std::string_view content_dir;
  std::string_view maps_dir;
  std::string_view assets_dir;
  std::string_view materials_dir;
  std::string_view prefabs_dir;
  std::string_view animations_dir;
  std::string_view interface_dir;
  std::string_view input_dir;

  // Canonical default paths.
  std::string_view default_main_map;
  std::string_view default_material_asset;
  std::string_view default_input_actions;
  std::string_view default_input_header;
  // Include path relative to source_dir (e.g. "Generated/game_input.h").
  std::string_view default_input_include;

  // Builds a "res://<dir>" or "res://<dir>/<filename>" path.
  std::string ResPath(std::string_view dir,
                      std::string_view filename = {}) const;

  // True when `res_path` lies inside source_dir or extensions_dir.
  bool IsSourceResPath(std::string_view res_path) const;
  bool IsExtensionsResPath(std::string_view res_path) const;

  // True when a root-level project entry should be excluded from shipped
  // .mpack archives (e.g. build output, editor extensions, test scripts).
  bool IsSkippedFromPackAtRoot(std::string_view root_entry_name) const;
};

// Returns the layout descriptor for `layout_version`. Unsupported versions
// clamp to legacy (for <= 1) or latest (for >= kLatestProjectLayoutVersion);
// check IsSupportedProjectLayoutVersion() when validating untrusted files.
const ProjectLayout& ProjectLayoutForVersion(int layout_version);

// True for [kLegacyProjectLayoutVersion, kLatestProjectLayoutVersion].
bool IsSupportedProjectLayoutVersion(int layout_version);

// Short human-readable label for dialogs and logs.
std::string_view ProjectLayoutVersionSummary(int layout_version);

}  // namespace Mercury

#endif  // MERCURY_PROJECT_PROJECT_LAYOUT_H
