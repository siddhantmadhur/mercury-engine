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
 * editor-managed CMakeLists.txt lives in <project>/.mercury/cmake and is
 * written by project_scaffold.h.
 */
#ifndef MERCURY_EDITOR_CMAKE_BUILD_H
#define MERCURY_EDITOR_CMAKE_BUILD_H

#include <cstdlib>
#include <filesystem>
#include <fstream>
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
  if (const char* c_launcher = std::getenv("CMAKE_C_COMPILER_LAUNCHER");
      c_launcher && *c_launcher) {
    args.push_back("-DCMAKE_C_COMPILER_LAUNCHER=" + std::string(c_launcher));
  }
  if (const char* cxx_launcher = std::getenv("CMAKE_CXX_COMPILER_LAUNCHER");
      cxx_launcher && *cxx_launcher) {
    args.push_back("-DCMAKE_CXX_COMPILER_LAUNCHER=" +
                   std::string(cxx_launcher));
  }
  return args;
}

inline std::filesystem::path ProjectCmakeDir(
    const std::filesystem::path& project_root) {
  return project_root / ".mercury" / "cmake";
}

inline std::string ReadCMakeCacheValue(const std::filesystem::path& cache_file,
                                       std::string_view key) {
  std::ifstream in(cache_file);
  if (!in) return {};
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#' || line[0] == '/') continue;
    const size_t colon = line.find(':');
    const size_t eq = line.find('=');
    if (colon == std::string::npos || eq == std::string::npos || eq < colon) {
      continue;
    }
    if (std::string_view(line).substr(0, colon) != key) continue;
    std::string val = line.substr(eq + 1);
    while (!val.empty() && (val.back() == '\r' || val.back() == '\n')) {
      val.pop_back();
    }
    return val;
  }
  return {};
}

inline bool SameNormalizedPath(const std::filesystem::path& a,
                               const std::filesystem::path& b) {
  std::error_code ec_a;
  std::error_code ec_b;
  const auto ca = std::filesystem::weakly_canonical(a, ec_a);
  const auto cb = std::filesystem::weakly_canonical(b, ec_b);
  if (!ec_a && !ec_b) return ca == cb;
  return a.lexically_normal() == b.lexically_normal();
}

// True when CMakeCache.txt was generated from a different source directory
// (e.g. migrating from a legacy root CMakeLists.txt to .mercury/cmake) or a
// different Mercury SDK directory (e.g. upgrading/switching the editor).
inline bool CacheSourceOrSdkChanged(
    const std::filesystem::path& source_dir,
    const std::filesystem::path& build_dir,
    const std::filesystem::path& sdk_cmake_dir = {}) {
  const std::filesystem::path cache = build_dir / "CMakeCache.txt";
  const std::string cached_home =
      ReadCMakeCacheValue(cache, "CMAKE_HOME_DIRECTORY");
  if (!cached_home.empty() &&
      !SameNormalizedPath(std::filesystem::path(cached_home), source_dir)) {
    return true;
  }
  if (!sdk_cmake_dir.empty()) {
    const std::string cached_sdk = ReadCMakeCacheValue(cache, "Mercury_DIR");
    if (!cached_sdk.empty() &&
        !SameNormalizedPath(std::filesystem::path(cached_sdk), sdk_cmake_dir)) {
      return true;
    }
  }
  return false;
}

// True when there is no completed Ninja cache yet, CMakeLists.txt/SDK files
// changed since the last configure, or the source/SDK paths moved.
inline bool NeedsConfigure(const std::filesystem::path& source_dir,
                           const std::filesystem::path& build_dir,
                           const std::filesystem::path& sdk_cmake_dir = {}) {
  std::error_code ec;
  const std::filesystem::path cache = build_dir / "CMakeCache.txt";
  const std::filesystem::path ninja = build_dir / "build.ninja";
  if (!std::filesystem::exists(cache, ec) ||
      !std::filesystem::exists(ninja, ec)) {
    return true;
  }
  if (CacheSourceOrSdkChanged(source_dir, build_dir, sdk_cmake_dir)) {
    return true;
  }
  // Compare against build.ninja rather than CMakeCache.txt: CMake writes
  // CMakeCache.txt with copy-if-different, so an in-place reconfigure after
  // editing CMakeLists.txt or SDK files updates build.ninja without changing
  // CMakeCache.txt's mtime. build.ninja is also only written after generate
  // succeeds, so a failed reconfigure leaves it stale.
  const auto stamp_time = std::filesystem::last_write_time(ninja, ec);
  if (ec) return true;
  for (const char* name : {"CMakeLists.txt", "CMakePresets.json"}) {
    const std::filesystem::path file = source_dir / name;
    if (!std::filesystem::exists(file, ec)) continue;
    const auto file_time = std::filesystem::last_write_time(file, ec);
    if (!ec && file_time > stamp_time) return true;
  }
  if (!sdk_cmake_dir.empty()) {
    for (const char* name : {"MercuryConfig.cmake", "MercuryGame.cmake"}) {
      const std::filesystem::path file = sdk_cmake_dir / name;
      if (!std::filesystem::exists(file, ec)) continue;
      const auto file_time = std::filesystem::last_write_time(file, ec);
      if (!ec && file_time > stamp_time) return true;
    }
  }
  return false;
}

// Removes a partial CMakeCache.txt / CMakeFiles left by an interrupted or
// failed configure (when build.ninja was never generated) so retries start
// clean instead of reusing stale *-NOTFOUND cache entries.
inline void CleanIncompleteConfigure(const std::filesystem::path& build_dir) {
  std::error_code ec;
  if (std::filesystem::exists(build_dir / "build.ninja", ec)) return;
  std::filesystem::remove(build_dir / "CMakeCache.txt", ec);
  std::filesystem::remove_all(build_dir / "CMakeFiles", ec);
}

// Removes an incomplete configure OR a cache whose source dir / SDK dir no
// longer matches (CMake refuses in-place reconfigures when CMAKE_HOME_DIRECTORY
// changes).
inline void CleanStaleConfigure(
    const std::filesystem::path& source_dir,
    const std::filesystem::path& build_dir,
    const std::filesystem::path& sdk_cmake_dir = {}) {
  CleanIncompleteConfigure(build_dir);
  if (CacheSourceOrSdkChanged(source_dir, build_dir, sdk_cmake_dir)) {
    std::error_code ec;
    std::filesystem::remove(build_dir / "CMakeCache.txt", ec);
    std::filesystem::remove(build_dir / "build.ninja", ec);
    std::filesystem::remove_all(build_dir / "CMakeFiles", ec);
  }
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

// Inserts missing existing directories from `extra_dirs` before standard
// system directories (/usr/bin, /bin, /usr/sbin, /sbin) while preserving the
// caller's existing PATH order and deduplicating entries. Placing Homebrew and
// user bin directories ahead of /usr/bin ensures Finder/LaunchServices GUI
// launches find modern tools instead of Apple's /usr/bin stubs (e.g. python3).
inline std::string BuildAugmentedToolPath(
    std::string_view current_path,
    const std::vector<std::filesystem::path>& extra_dirs) {
#ifdef _WIN32
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  std::vector<std::string> entries;
  auto contains = [](const std::vector<std::string>& list,
                     std::string_view item) {
    for (const std::string& existing : list) {
      if (existing == item) return true;
    }
    return false;
  };
  auto add_unique = [&](std::string_view item) {
    if (item.empty() || contains(entries, item)) return;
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

  std::vector<std::string> to_insert;
  std::error_code ec;
  for (const std::filesystem::path& dir : extra_dirs) {
    if (dir.empty()) continue;
    const std::string dir_str = dir.string();
    if (contains(entries, dir_str) || contains(to_insert, dir_str)) continue;
    if (std::filesystem::is_directory(dir, ec) && !ec) {
      to_insert.push_back(dir_str);
    }
  }

  auto insert_pos = entries.end();
#if !defined(_WIN32)
  for (auto it = entries.begin(); it != entries.end(); ++it) {
    if (*it == "/usr/bin" || *it == "/bin" || *it == "/usr/sbin" ||
        *it == "/sbin") {
      insert_pos = it;
      break;
    }
  }
#endif
  entries.insert(insert_pos, to_insert.begin(), to_insert.end());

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
