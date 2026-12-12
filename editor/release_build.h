// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * release_build.h
 *
 * Project > Build Game: makes a folder you can ship, like Source 2's release
 * builds with their .vpk files:
 *
 *   <output>/<game>(.exe)
 *   <output>/engine.mindex    index of engine.mpack
 *   <output>/engine.mpack     compiled materials, default UI theme and fonts
 *   <output>/game.mindex      index of game.mpack and its game_NNN.mpack
 *   <output>/game.mpack       the project's maps, assets and UI
 *                             (game_001.mpack, ... once game.mpack is full;
 *                             the size is chosen in the Build Game dialog)
 *
 * Steps, each started from Update():
 *
 *   development editor (an engine checkout is present)
 *     -> cmake --build <build-dir> --target mercury_player
 *     -> or, for C++ projects, cmake --build <build-dir> --target <project
 * target> released editor (no checkout: the player and engine resources ship in
 * the .app)
 *     -> use Contents/MacOS/mercury_player and
 * Contents/Resources/{ui,materials} then: on a worker thread pack the files,
 * copy the executable and the runtime libraries it needs
 *
 * The executable finds game.mpack next to itself and runs from it (see
 * RunPlayer). Build and Play are unchanged and keep using loose files.
 */
#ifndef MERCURY_EDITOR_RELEASE_BUILD_H
#define MERCURY_EDITOR_RELEASE_BUILD_H

#include <atomic>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "console.h"
#include "debugger/sentry_reporting.h"
#include "editor_settings.h"
#include "os/process.h"
#include "pack/mpack.h"
#include "project/project.h"

namespace Mercury {

class ReleaseBuild {
 public:
  enum class State { kIdle, kBuilding, kPacking };
  enum class Target { kMacOS, kLinux, kWeb };

  struct PackageMetadata {
    std::string title;
    std::string publisher;
    std::string version;
    std::string bundle_id;
    std::string description;
    std::string icon_path;
  };

  struct MacOSOptions {
    std::string bundle_name;
    std::string min_macos = "26.0";
    std::string identity = "-";
    bool no_sign = false;
    bool verbose = false;
  };

  struct Options {
    Target target = DefaultHostTarget();
    uint64_t max_archive_bytes = 0;
    mpack::CompressionLevel compression = mpack::CompressionLevel::kBalanced;
    bool pack_all_files = false;
    bool create_archive = false;
    PackageMetadata metadata;
    MacOSOptions macos;
  };

  explicit ReleaseBuild(Console& console, const EditorSettings& settings)
      : console_(console), settings_(settings) {}
  ~ReleaseBuild();

  // max_archive_bytes: size at which game.mpack rolls over into game_001.mpack
  // and so on, 0 for a single archive.
  void Start(const Project& project, const std::filesystem::path& output_dir,
             uint64_t max_archive_bytes);
  void Start(const Project& project, const std::filesystem::path& output_dir,
             const Options& options);
  // Stops the configure or build. Packing finishes, but its result is
  // dropped.
  void Cancel();

  // Call every frame: forwards process output and moves to the next step.
  void Update();

  State GetState() const { return state_; }
  bool IsBusy() const { return state_ != State::kIdle; }
  bool LastBuildSucceeded() const { return last_build_succeeded_; }
  const std::string& LastError() const { return last_error_; }
  const std::filesystem::path& LastOutputDir() const { return output_dir_; }

  static Target DefaultHostTarget();
  static std::string_view TargetSlug(Target target);
  static std::string_view TargetLabel(Target target);

  // "Builds/<project name>-<target>", relative to the project root.
  static std::string DefaultOutput(const Project& project,
                                   Target target = DefaultHostTarget());

  static PackageMetadata ResolveMetadata(const Project& project,
                                         const PackageMetadata& overrides = {});
  static bool ShouldBuildBeforePacking(bool native, bool from_bundle,
                                       bool has_checkout);
  static std::string Slugify(std::string_view text);
  static std::string SanitizeBundleName(std::string_view text);

  // Renders the Web shell (index.html, manifest.webmanifest, favicon.png) into
  // `output_dir` from `template_dir`.
  static bool RenderWebPackage(const std::filesystem::path& template_dir,
                               const std::filesystem::path& output_dir,
                               const PackageMetadata& metadata,
                               const std::string& js_filename,
                               const std::string& wasm_filename,
                               const std::vector<std::string>& pack_files,
                               const std::filesystem::path& icon_source,
                               std::string* error = nullptr);

  // Stages a standalone Linux bundle folder containing `launch.sh`,
  // `<slug>.desktop`, `metadata.json`, `icon.png` (when PNG icon provided),
  // and executable permissions.
  static bool StageLinuxBundle(const std::filesystem::path& output_dir,
                               const std::filesystem::path& executable_path,
                               const PackageMetadata& metadata,
                               const std::filesystem::path& icon_source,
                               std::string* error = nullptr);

  // The runtime support a packaged editor carries for its player: the list of
  // dylibs it needs and the Vulkan ICD manifest for a plain game folder.
  struct Runtime {
    std::string
        library_list;  // one dylib file name per line, relative to Frameworks
    std::string frameworks_dir;  // the editor bundle's Contents/Frameworks
    std::string icd_manifest;    // MoltenVK_icd.json written for a game folder
  };

 private:
  struct Config {
    Target target = DefaultHostTarget();
    mpack::CompressionLevel compression = mpack::CompressionLevel::kBalanced;
    bool pack_all_files = false;
    bool create_archive = false;
    PackageMetadata metadata;
    std::string project_file;
    std::string executable;   // the Release mercury_player, or the game exe
    std::string source_dir;   // the engine checkout
    std::string target_name;  // what the shipped executable is called
    std::string materials_dir;
    std::string ui_resources;
    std::string web_template_dir;
    // C++ script projects: a CMake target and the build directory that holds
    // it.
    std::string build_target;
    std::string build_dir;
    bool native = false;
    Runtime runtime;
    MacOSOptions macos;
  };
  struct PackResult {
    bool ok = false;
    std::vector<std::string> log;
    std::string error;
  };
  struct PackProgress {
    std::mutex mutex;
    std::vector<std::string> lines;
    std::atomic<bool> cancel{false};

    void Log(std::string line) {
      std::lock_guard lock(mutex);
      lines.push_back(std::move(line));
    }

    std::vector<std::string> TakeLines() {
      std::lock_guard lock(mutex);
      std::vector<std::string> out;
      out.swap(lines);
      return out;
    }
  };

  // Where the Release player will be, from the engine checkout this editor was
  // built from.
  Config MakeConfig() const;
  // Finds the built player.
  void LocateExecutable();
  bool StartBuild(bool allow_configure = true);
  void StartPacking();
  static PackResult Pack(Config config, std::filesystem::path project_root,
                         std::filesystem::path output_dir,
                         uint64_t max_archive_bytes,
                         std::shared_ptr<PackProgress> progress = {});
  bool Launch(const std::vector<std::string>& args);
  void Finish(const std::string& message, bool error);

  Console& console_;
  const EditorSettings& settings_;
  std::unique_ptr<os::Process> process_;
  std::future<PackResult> packing_;
  std::shared_ptr<PackProgress> pack_progress_;
  State state_ = State::kIdle;
  bool cancelled_ = false;
  // The native project build starts with a configure step when its cache is
  // missing or stale.
  bool configuring_ = false;
  bool holds_build_lock_ = false;
  bool last_build_succeeded_ = false;
  std::string last_error_;

  std::filesystem::path project_root_;
  std::filesystem::path project_file_;
  std::string project_name_;
  std::filesystem::path output_dir_;
  Options options_;
  uint64_t max_archive_bytes_ = 0;
  std::string build_target_;
  std::filesystem::path cmake_dir_;
  std::filesystem::path build_dir_;
  std::optional<Config> config_;
  std::unique_ptr<Sentry::ScopedTransaction> trace_tx_;
  std::unique_ptr<Sentry::ScopedSpan> trace_span_;
  bool trace_cancelled_ = false;
  void EndBuildTrace(Sentry::SpanStatus status, std::string_view outcome);
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_RELEASE_BUILD_H
