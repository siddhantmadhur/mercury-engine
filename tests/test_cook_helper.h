// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_TESTS_TEST_COOK_HELPER_H
#define MERCURY_TESTS_TEST_COOK_HELPER_H

#include <atomic>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "os/process.h"

namespace Mercury::test {

// Runs `mercury-cook` on `project_dir` so runtime C++ tests load cooked
// FlatBuffers (.mbin) and KTX2 textures from `.mercury/cooked/desktop/`.
inline bool CookProject(const std::filesystem::path& project_dir,
                        std::string* error = nullptr,
                        bool force = false) {
#if !defined(MERCURY_COOK_BIN)
  if (error) *error = "MERCURY_COOK_BIN is not defined";
  return false;
#else
  std::vector<std::string> args = {
      MERCURY_COOK_BIN,
      "--project",
      project_dir.string(),
      "--profile",
      "desktop",
      "--quiet",
  };
  if (force) args.push_back("--force");
#if defined(MERCURY_MODEL_COOK_BIN)
  args.push_back("--model-cook");
  args.push_back(MERCURY_MODEL_COOK_BIN);
#endif

  os::Process proc;
  std::string start_err;
  if (!proc.Start(args, {}, &start_err, {}, /*close_stdin=*/true)) {
    if (error) *error = "failed to start mercury-cook: " + start_err;
    return false;
  }
  proc.Wait();
  const auto lines = proc.TakeOutput();
  const auto code = proc.GetExitCode();
  if (!code || *code != 0) {
    if (error) {
      std::string out;
      for (const auto& line : lines) {
        if (!out.empty()) out += '\n';
        out += line;
      }
      *error = "mercury-cook exited with " +
               (code ? std::to_string(*code) : std::string("unknown")) +
               (out.empty() ? "" : (":\n" + out));
    }
    return false;
  }
  return true;
#endif
}

inline std::filesystem::path MakeCookTempDir(std::string_view prefix) {
  static std::atomic<uint64_t> counter{0};
  const uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
  const auto dir = std::filesystem::temp_directory_path() /
                   (std::string(prefix) + "_" +
                    std::to_string(std::random_device{}()) + "_" +
                    std::to_string(id));
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

// Writes a minimal format-2 `.mproj` into `dir` if none exists yet, writes
// `rel_path` with `contents`, and cooks `dir`. Returns the full path to the
// written file (which `Load(...)` resolves to `.mercury/cooked/desktop/...`).
inline std::filesystem::path WriteAndCookAsset(
    const std::filesystem::path& dir, const std::filesystem::path& rel_path,
    std::string_view contents, std::string* error = nullptr,
    bool force = true) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  bool has_mproj = false;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.path().extension() == ".mproj") {
      has_mproj = true;
      break;
    }
  }
  if (!has_mproj) {
    std::ofstream mproj(dir / "test.mproj", std::ios::binary);
    mproj << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n";
  }
  const auto full_path = dir / rel_path;
  std::filesystem::create_directories(full_path.parent_path(), ec);
  {
    std::ofstream out(full_path, std::ios::binary);
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  }
  if (!CookProject(dir, error, force)) return {};
  return full_path;
}

// Cooks an inline `.mmap` / `.mprefab` text string in a throwaway directory
// and loads the resulting cooked FlatBuffers `.mbin` into `map`.
template <typename MapT>
inline bool CookAndLoadMap(MapT& map, std::string_view source,
                           std::string* error = nullptr,
                           std::string_view rel_path = "maps/inline.mmap") {
  const auto dir = MakeCookTempDir("mercury_cook_map");
  const auto path = WriteAndCookAsset(dir, rel_path, source, error);
  bool ok = false;
  if (!path.empty()) {
    ok = map.Load(path, error);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return ok;
}

// Cooks an inline `.minput` text string and loads the cooked `.mbin` into
// `asset`.
template <typename InputAssetT>
inline bool CookAndLoadInputActions(InputAssetT& asset, std::string_view source,
                                    std::string* error = nullptr) {
  const auto dir = MakeCookTempDir("mercury_cook_minput");
  const auto path =
      WriteAndCookAsset(dir, "input/actions.minput", source, error);
  bool ok = false;
  if (!path.empty()) {
    ok = asset.Load(path, error);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return ok;
}

// Cooks an inline `.manim` text string and loads the cooked `.mbin` via
// `AnimatorController::Load`.
template <typename ControllerT>
inline auto CookAndLoadAnimator(std::string_view source,
                                std::string* error = nullptr) {
  const auto dir = MakeCookTempDir("mercury_cook_manim");
  const auto path =
      WriteAndCookAsset(dir, "anim/controller.manim", source, error);
  decltype(ControllerT::Load(path, error)) result = nullptr;
  if (!path.empty()) {
    result = ControllerT::Load(path, error);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

}  // namespace Mercury::test

#endif  // MERCURY_TESTS_TEST_COOK_HELPER_H
