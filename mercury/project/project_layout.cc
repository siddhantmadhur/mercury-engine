// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project_layout.h"

#include "project.h"

namespace Mercury {

namespace {

constexpr ProjectLayout kLayoutV1{
    .version = 1,
    .source_dir = "src",
    .generated_dir = "src/generated",
    .extensions_dir = "system",
    .tests_dir = "tests",
    .builds_dir = "Builds",
    .content_dir = "",
    .maps_dir = "maps",
    .assets_dir = "assets",
    .materials_dir = "assets",
    .prefabs_dir = "prefabs",
    .animations_dir = "animations",
    .interface_dir = "ui",
    .input_dir = "input",
    .default_main_map = "res://maps/main.mmap",
    .default_material_asset = "res://assets/default.masset",
    .default_input_actions = "res://input/actions.minput",
    .default_input_header = "res://src/generated/game_input.h",
    .default_input_include = "generated/game_input.h",
};

constexpr ProjectLayout kLayoutV2{
    .version = 2,
    .source_dir = "Source",
    .generated_dir = "Source/Generated",
    .extensions_dir = "Extensions",
    .tests_dir = "Tests",
    .builds_dir = "Builds",
    .content_dir = "Content",
    .maps_dir = "Content/Maps",
    .assets_dir = "Content/Assets",
    .materials_dir = "Content/Materials",
    .prefabs_dir = "Content/Prefabs",
    .animations_dir = "Content/Animations",
    .interface_dir = "Content/Interface",
    .input_dir = "Content/Input",
    .default_main_map = "res://Content/Maps/main.mmap",
    .default_material_asset = "res://Content/Materials/default.masset",
    .default_input_actions = "res://Content/Input/actions.minput",
    .default_input_header = "res://Source/Generated/game_input.h",
    .default_input_include = "Generated/game_input.h",
};

bool MatchesResDir(std::string_view res_path, std::string_view dir) {
  if (!res_path.starts_with(kResPrefix) || dir.empty()) return false;
  res_path.remove_prefix(kResPrefix.size());
  if (!res_path.starts_with(dir)) return false;
  return res_path.size() == dir.size() || res_path[dir.size()] == '/';
}

}  // namespace

std::string ProjectLayout::ResPath(std::string_view dir,
                                   std::string_view filename) const {
  std::string out(kResPrefix);
  out += dir;
  if (!filename.empty()) {
    if (!dir.empty() && dir.back() != '/') out.push_back('/');
    out += filename;
  }
  return out;
}

bool ProjectLayout::IsSourceResPath(std::string_view res_path) const {
  return MatchesResDir(res_path, source_dir);
}

bool ProjectLayout::IsExtensionsResPath(std::string_view res_path) const {
  return MatchesResDir(res_path, extensions_dir);
}

bool ProjectLayout::IsSkippedFromPackAtRoot(
    std::string_view root_entry_name) const {
  if (root_entry_name == "CMakeLists.txt" ||
      root_entry_name == "CMakePresets.json" ||
      root_entry_name == "CMakeUserPresets.json" ||
      root_entry_name == "CMakeCache.txt" || root_entry_name == "CMakeFiles" ||
      root_entry_name == "Cargo.toml" || root_entry_name == "Cargo.lock" ||
      root_entry_name == "build" || root_entry_name == "target" ||
      root_entry_name == "compile_commands.json" ||
      root_entry_name == "imgui.ini" ||
      root_entry_name.starts_with("cmake-build")) {
    return true;
  }
  return root_entry_name == tests_dir || root_entry_name == extensions_dir ||
         root_entry_name == builds_dir || root_entry_name == "tests" ||
         root_entry_name == "system" || root_entry_name == "Tests" ||
         root_entry_name == "Extensions" || root_entry_name == "Builds";
}

const ProjectLayout& ProjectLayoutForVersion(int layout_version) {
  if (layout_version <= kLegacyProjectLayoutVersion) return kLayoutV1;
  return kLayoutV2;
}

bool IsSupportedProjectLayoutVersion(int layout_version) {
  return layout_version >= kLegacyProjectLayoutVersion &&
         layout_version <= kLatestProjectLayoutVersion;
}

std::string_view ProjectLayoutVersionSummary(int layout_version) {
  switch (layout_version) {
    case 1:
      return "v1 (legacy lowercase: src/, system/, assets/, maps/, ui/, "
             "input/)";
    case 2:
      return "v2 (structured: Source/, Extensions/, "
             "Content/"
             "{Maps,Materials,Assets,Interface,Input,Animations,Prefabs}, "
             "Tests/, Builds/)";
    default:
      return "unknown layout version";
  }
}

}  // namespace Mercury
