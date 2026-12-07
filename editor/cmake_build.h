// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * cmake_build.h
 *
 * Helpers for the two CMake trees the editor drives:
 *
 *  - the project's own build, <project>/.mercury/build/<config>, configured
 *    against the SDK the editor is running from (-DMercury_DIR=...), and
 *  - the engine checkout's build, which a development editor uses for its
 *    mercury_player (and for Build Game's Release player).
 *
 * Play and the extension loader always use the project tree. A project's
 * CMakeLists.txt and CMakePresets.json are written by project_scaffold.h.
 */
#ifndef MERCURY_EDITOR_CMAKE_BUILD_H
#define MERCURY_EDITOR_CMAKE_BUILD_H

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "os/filesystem.h"

namespace Mercury::cmake_build {

// The build directory CMake configured this checkout into. A development
// editor finds it through the engine SDK resolver; a packaged editor has no
// build tree and returns an empty path.
inline std::filesystem::path BuildDir() { return os::EngineSdkDir().build_dir; }

// True for the Debug configuration.
inline bool IsDebugBuild() {
#if defined(NDEBUG)
  return false;
#else
  return true;
#endif
}

// The CMake package the editor's SDK exposes, or empty when it has none (an
// old development checkout that was not reconfigured yet).
inline std::filesystem::path SdkCmakeDir() {
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  if (sdk.cmake_dir.empty()) return {};
  std::error_code ec;
  if (!std::filesystem::exists(sdk.cmake_dir / "MercuryConfig.cmake", ec)) {
    return {};
  }
  return sdk.cmake_dir;
}

inline std::filesystem::path WebSdkCmakeDir() {
  return os::EngineWebSdkCmakeDir();
}

inline std::filesystem::path EmscriptenToolchainFile() {
  std::error_code ec;
  if (const char* emsdk = std::getenv("EMSDK"); emsdk && *emsdk) {
    const std::filesystem::path tc = std::filesystem::path(emsdk) / "upstream" /
                                     "emscripten" / "cmake" / "Modules" /
                                     "Platform" / "Emscripten.cmake";
    if (std::filesystem::is_regular_file(tc, ec)) return tc;
  }
  for (const char* candidate : {
           "/opt/homebrew/opt/emscripten/libexec/cmake/Modules/Platform/"
           "Emscripten.cmake",
           "/usr/local/opt/emscripten/libexec/cmake/Modules/Platform/"
           "Emscripten.cmake",
           "/usr/share/emscripten/cmake/Modules/Platform/Emscripten.cmake",
       }) {
    const std::filesystem::path tc(candidate);
    if (std::filesystem::is_regular_file(tc, ec)) return tc;
  }
  const os::EngineSdkPaths sdk = os::EngineSdkDir();
  if (!sdk.root.empty()) {
    const std::filesystem::path wrapper =
        sdk.root / "cmake" / "EmscriptenToolchain.cmake";
    if (std::filesystem::is_regular_file(wrapper, ec)) return wrapper;
  }
  return {};
}

inline std::vector<std::string> WebConfigureArguments(
    const std::filesystem::path& source_dir,
    const std::filesystem::path& build_dir,
    const std::filesystem::path& web_sdk_cmake_dir,
    std::string_view build_type = "Release") {
  std::vector<std::string> args = {
      "cmake",
      "-S",
      source_dir.string(),
      "-B",
      build_dir.string(),
      "-G",
      "Ninja",
      "-DCMAKE_BUILD_TYPE=" + std::string(build_type),
      "-DMercury_DIR=" + web_sdk_cmake_dir.string()};
  const std::filesystem::path toolchain = EmscriptenToolchainFile();
  if (!toolchain.empty()) {
    args.push_back("-DCMAKE_TOOLCHAIN_FILE=" + toolchain.string());
  }
  return args;
}

inline std::filesystem::path ProjectExecutable(
    const std::filesystem::path& build_dir, const std::string& target) {
  if (build_dir.empty()) return {};
#ifdef _WIN32
  return build_dir / "bin" / (target + ".exe");
#else
  return build_dir / "bin" / target;
#endif
}

// Configure arguments for a project tree. The editor passes the SDK it is
// running from, so the same project builds from any editor location.
inline std::vector<std::string> ConfigureArguments(
    const std::filesystem::path& source_dir,
    const std::filesystem::path& build_dir,
    const std::filesystem::path& sdk_cmake_dir,
    std::string_view build_type = "Debug") {
  std::vector<std::string> args = {
      "cmake",
      "-S",
      source_dir.string(),
      "-B",
      build_dir.string(),
      "-G",
      "Ninja",
      "-DCMAKE_BUILD_TYPE=" + std::string(build_type),
      "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
      "-DMercury_DIR=" + sdk_cmake_dir.string()};
#if defined(__APPLE__)
  args.push_back("-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0");
#endif
  return args;
}

// True when there is no cache yet, or CMakeLists.txt/CMakePresets.json changed
// since the last configure.
inline bool NeedsConfigure(const std::filesystem::path& source_dir,
                           const std::filesystem::path& build_dir) {
  std::error_code ec;
  const std::filesystem::path cache = build_dir / "CMakeCache.txt";
  if (!std::filesystem::exists(cache, ec)) return true;
  const auto cache_time = std::filesystem::last_write_time(cache, ec);
  if (ec) return true;
  for (const char* name : {"CMakeLists.txt", "CMakePresets.json"}) {
    const std::filesystem::path file = source_dir / name;
    if (!std::filesystem::exists(file, ec)) continue;
    const auto file_time = std::filesystem::last_write_time(file, ec);
    if (!ec && file_time > cache_time) return true;
  }
  return false;
}

// `cmake --build <build-dir> --target <target>`.
inline std::vector<std::string> BuildArguments(
    const std::filesystem::path& build_dir, const std::string& target) {
  return {"cmake", "--build", build_dir.string(), "--target", target};
}

// One project build at a time: Play, Build Game and the systems loader all
// configure/build the same .mercury/build/<config> tree, and two concurrent
// CMake processes would race in it. The editor drives all of them from its UI
// thread, so a plain flag is enough; a stale holder is released by the code
// that acquired it (including cancel/teardown).
inline std::filesystem::path& ActiveProjectBuild() {
  static std::filesystem::path active;
  return active;
}

inline bool TryAcquireProjectBuild(const std::filesystem::path& root) {
  std::filesystem::path& active = ActiveProjectBuild();
  if (!active.empty()) return false;
  active = root;
  return true;
}

inline void ReleaseProjectBuild(const std::filesystem::path& root) {
  std::filesystem::path& active = ActiveProjectBuild();
  if (active == root) active.clear();
}

inline bool IsProjectBuildBusy() { return !ActiveProjectBuild().empty(); }

// Preserves existing PATH entries in order (deduplicated) and appends any
// existing directories from `extra_dirs` not already present.
inline std::string BuildAugmentedToolPath(
    std::string_view current_path,
    const std::vector<std::filesystem::path>& extra_dirs) {
#ifdef _WIN32
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  std::vector<std::string> entries;
  auto add_unique = [&](std::string_view item) {
    if (item.empty()) return;
    for (const std::string& existing : entries) {
      if (existing == item) return;
    }
    entries.emplace_back(item);
  };

  size_t pos = 0;
  while (pos <= current_path.size()) {
    const size_t next = current_path.find(kSep, pos);
    const std::string_view token = (next == std::string_view::npos)
                                       ? current_path.substr(pos)
                                       : current_path.substr(pos, next - pos);
    add_unique(token);
    if (next == std::string_view::npos) break;
    pos = next + 1;
  }

  std::error_code ec;
  for (const std::filesystem::path& dir : extra_dirs) {
    if (dir.empty()) continue;
    if (std::filesystem::is_directory(dir, ec) && !ec) {
      add_unique(dir.string());
    }
  }

  std::string out;
  for (size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) out.push_back(kSep);
    out += entries[i];
  }
  return out;
}

// Apps launched from Finder / LaunchServices on macOS start with a minimal PATH
// (/usr/bin:/bin:/usr/sbin:/sbin), so cmake, ninja, ccache, cargo, cxxbridge,
// and go would not be found by Play or Build Game unless common tool
// directories are appended.
inline void EnsureMacOSGuiToolPath() {
#if defined(__APPLE__)
  std::vector<std::filesystem::path> extra;
  if (const char* home_env = std::getenv("HOME"); home_env && *home_env) {
    const std::filesystem::path home(home_env);
    extra.push_back(home / ".local" / "bin");
    extra.push_back(home / ".cargo" / "bin");
  }
  extra.emplace_back("/opt/homebrew/bin");
  extra.emplace_back("/opt/homebrew/sbin");
  extra.emplace_back("/usr/local/bin");
  extra.emplace_back("/usr/local/go/bin");
  extra.emplace_back("/Applications/CMake.app/Contents/bin");
  if (const char* vulkan_sdk = std::getenv("VULKAN_SDK");
      vulkan_sdk && *vulkan_sdk) {
    extra.push_back(std::filesystem::path(vulkan_sdk) / "bin");
  }
  const char* raw_path = std::getenv("PATH");
  const std::string updated =
      BuildAugmentedToolPath(raw_path ? raw_path : "", extra);
  if (!updated.empty()) {
    ::setenv("PATH", updated.c_str(), 1);
  }
#endif
}

}  // namespace Mercury::cmake_build

#endif  // MERCURY_EDITOR_CMAKE_BUILD_H
