// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * project.h
 *
 * A Mercury project is a folder with a .mproj file at its root (like Godot's
 * project.godot). Every path stored in project files is written as
 * "res://relative/path" and resolved against that folder.
 *
 *   [project]
 *   name = "Pong"
 *   main_map = "res://maps/main.mmap"
 *
 *   [window]
 *   title = "Pong"
 *   width = 1280
 *   height = 720
 *
 *   [build]
 *   output = "Builds/Pong"     where the editor's Build Game writes the game
 */
#ifndef MERCURY_PROJECT_PROJECT_H
#define MERCURY_PROJECT_PROJECT_H

#include <filesystem>
#include <glm/glm.hpp>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "project/project_layout.h"
#include "serialization/mtext.h"

namespace Mercury {

namespace fs = std::filesystem;

constexpr std::string_view kResPrefix = "res://";
constexpr std::string_view kUserPrefix = "user://";
constexpr std::string_view kProjectExtension = ".mproj";
constexpr std::string_view kMapExtension = ".mmap";
constexpr std::string_view kAssetExtension = ".masset";
// UI Toolkit documents and style sheets.
constexpr std::string_view kUxmlExtension = ".uxml";
constexpr std::string_view kUssExtension = ".uss";
// Input actions, edited in the Input Actions window (input/input_actions.h).
constexpr std::string_view kInputActionsExtension = ".minput";
constexpr std::string_view kAnimatorExtension = ".manim";
// Generated per-project data (build info, script schema); never committed.
constexpr std::string_view kProjectCacheDir = ".mercury";

/**
 * @brief A Mercury project: the `.mproj` file and its root folder
 *
 * A project is a folder with a `.mproj` at its root, like Godot's
 * `project.godot`. Paths inside project files are written relative to this
 * folder as `res://...`; @ref Resolve turns them into filesystem paths and
 * @ref ToResPath does the reverse. The project also holds the settings every
 * scene needs: the main map, window size, gravity and tick rate, layer and tag
 * names, the input actions asset, import defaults, build output and the
 * optional CMake target that builds C++ gameplay.
 *
 * @par Minimal .mproj
 * @code{.ini}
 * [project]
 * name = "HelloMercury"
 * main_map = "res://maps/main.mmap"
 *
 * [window]
 * title = "Hello Mercury"
 * width = 1280
 * height = 720
 * @endcode
 *
 * `Project::Create` creates the file in memory; call @ref Save to write it.
 * The editor's New Project template uses this, and `RunPlayer` loads a
 * project before building scripts and creating a @ref MapScene.
 *
 * @see Mercury::Map, Mercury::AssetDatabase, Mercury::RunPlayer,
 * @ref getting_started
 */
class Project {
 public:
  /**
   * @brief Load a project from its .mproj file
   * @return nullptr (with `error` filled) if the file is missing or invalid
   */
  static std::shared_ptr<Project> Load(const fs::path& mproj_file,
                                       std::string* error = nullptr);

  /**
   * @brief Zero-copy load of a cooked FlatBuffers CookedProject ("MPRJ") blob
   * @return nullptr (with `error` filled) if the buffer is invalid or corrupted
   */
  static std::shared_ptr<Project> LoadCooked(std::span<const uint8_t> data,
                                             const fs::path& project_root = {},
                                             std::string* error = nullptr);

  /**
   * @brief Create a project file in memory; call Save() to write it
   */
  static std::shared_ptr<Project> Create(
      const fs::path& mproj_file, std::string name,
      int layout_version = kLatestProjectLayoutVersion);

  bool Save() const;

  const fs::path& GetFile() const { return file_; }
  const fs::path& GetRoot() const { return root_; }
  /**
   * @brief The project's .mercury folder, created if missing
   *
   * Refuses (returns empty with `error`) if .mercury is a symlink or any
   * non-directory, so generated files can never be redirected outside the
   * project.
   */
  fs::path EnsureCacheDir(std::string* error = nullptr) const;

  // [project] layout_version: folder structure version (1 = legacy, 2 = new).
  // Projects without the key are treated as layout version 1.
  int GetLayoutVersion() const;
  bool SetLayoutVersion(int version);
  const ProjectLayout& GetLayout() const;
  bool NeedsLayoutMigration() const;

  std::string GetName() const;
  void SetName(std::string name);
  std::string GetMainMap() const;
  // [project] version, Unity's Application.version ("dev" if unset)
  std::string GetVersion() const;
  void SetMainMap(std::string res_path);
  std::string GetWindowTitle() const;
  int GetWindowWidth() const;
  int GetWindowHeight() const;
  // [package] metadata used when packaging distributable builds
  // (macOS/Linux/Web).
  std::string GetPackageTitle() const;
  void SetPackageTitle(std::string title);
  std::string GetPackagePublisher() const;
  void SetPackagePublisher(std::string publisher);
  std::string GetPackageVersion() const;
  void SetPackageVersion(std::string version);
  std::string GetPackageBundleId() const;
  void SetPackageBundleId(std::string bundle_id);
  std::string GetPackageDescription() const;
  void SetPackageDescription(std::string description);
  std::string GetPackageIcon() const;
  void SetPackageIcon(std::string res_path);
  // [crash_reporting] opt-in Sentry crash/error reporting & basic telemetry for
  // games built from this project. Disabled (false) by default; when enabled
  // and sentry_dsn is empty, game crashes report to Mercury's default games
  // Sentry project; setting sentry_dsn routes reports to the developer's own
  // Sentry project instead.
  bool GetCrashReportingEnabled() const;
  void SetCrashReportingEnabled(bool enabled);
  std::string GetCrashReportingSentryDsn() const;
  // Returns false (and leaves the project unchanged) if dsn is non-empty and
  // not a valid Sentry DSN URL.
  bool SetCrashReportingSentryDsn(std::string dsn);
  // [build] output: a folder, absolute or relative to the root; empty if unset
  std::string GetBuildOutput() const;
  void SetBuildOutput(std::string path);
  // [build] target: a CMake target for a C++ script project's executable,
  // e.g. "cpp_hello". Empty for data-only projects, which run the shared
  // mercury_player.
  std::string GetBuildTarget() const;
  // Rejects a name that could inject CMake syntax (validated with
  // IsValidTargetName); returns false and leaves the file unchanged.
  bool SetBuildTarget(std::string target);
  // [build] systems_target: the CMake target that builds the project's editor
  // modules. Defaults to "<build target>_systems"; empty when there is no
  // build target.
  std::string GetBuildSystemsTarget() const;

  /**
   * @brief A safe CMake target name: [A-Za-z0-9_.+-]+, not starting with '-'
   *
   * Targets end up in generated CMakeLists.txt, so a name with quotes,
   * parentheses, newlines or a path separator is rejected instead of being
   * written into a CMake command.
   */
  static bool IsValidTargetName(std::string_view name);

  // [build] defines: preprocessor definitions applied to the game target
  // (and mirrored into .clangd), e.g. ["ENABLE_DEBUG_HUD=1", "DEMO_MODE"].
  std::vector<std::string> GetBuildDefines() const;
  bool SetBuildDefines(const std::vector<std::string>& defines);
  static bool IsValidBuildDefine(std::string_view define);

  // [build] include_dirs: project-relative include directories applied to the
  // game target (and mirrored into .clangd), e.g. ["third_party/enet/include"].
  std::vector<std::string> GetBuildIncludeDirs() const;
  bool SetBuildIncludeDirs(const std::vector<std::string>& dirs);
  static bool IsValidBuildIncludeDir(std::string_view dir);

  // [build] libraries: extra libraries/targets linked privately into the game
  // target, e.g. ["enet", "z"].
  std::vector<std::string> GetBuildLibraries() const;
  bool SetBuildLibraries(const std::vector<std::string>& libs);
  static bool IsValidBuildLibrary(std::string_view lib);
  // [render] renderer: "deferred" (default, desktop only) or "forward_plus"
  // (desktop & WebGL2). Selecting "deferred" disables Web export.
  std::string GetRenderPipeline() const;
  void SetRenderPipeline(std::string pipeline);
  bool IsWebExportSupported() const;
  // [render] anti_aliasing: "none", "fxaa" or "taa" (default). A project that
  // only has the legacy `fxaa` bool maps it to "fxaa"/"none".
  std::string GetRenderAntiAliasing() const;
  void SetRenderAntiAliasing(std::string mode);
  // [render] fsr: AMD FSR 1 upscaling of the window's scene (default off)
  bool GetRenderFsr() const;
  void SetRenderFsr(bool enabled);
  // [render] fsr_quality: "high" or "ultra" (default)
  std::string GetRenderFsrQuality() const;
  void SetRenderFsrQuality(std::string quality);
  // [render] render_scale: fraction of the window size drawn when FSR is on,
  // clamped to 0.5-1 (default 0.75)
  float GetRenderScale() const;
  void SetRenderScale(float scale);
  // [render] fsr_sharpness: RCAS sharpening, clamped to 0-1 (default 0.9)
  float GetRenderFsrSharpness() const;
  void SetRenderFsrSharpness(float sharpness);

  // Project-level lighting switches in [render]. Native-only toggles are
  // ignored on WebGL2 so non-web projects can opt into richer desktop lighting
  // while keeping web builds compatible.
  bool GetRenderAoBentNormals() const;
  void SetRenderAoBentNormals(bool enabled);
  bool GetRenderContactShadows() const;
  void SetRenderContactShadows(bool enabled);
  bool GetRenderSsct() const;
  void SetRenderSsct(bool enabled);
  bool GetRenderHighQualityAo() const;
  void SetRenderHighQualityAo(bool enabled);
  bool GetRenderGiEnabled() const;
  void SetRenderGiEnabled(bool enabled);
  bool GetRenderProceduralSky() const;
  void SetRenderProceduralSky(bool enabled);
  // [physics] gravity, in units per second squared
  glm::vec3 GetGravity() const;
  void SetGravity(glm::vec3 gravity);
  // [physics] tick_rate: fixed ticks (OnTick + physics steps) per second
  int GetTickRate() const;
  // Clamped to 1..1000, like GetTickRate.
  void SetTickRate(int ticks_per_second);
  // [physics] queries_hit_triggers: raycasts hit triggers unless told not to
  bool GetQueriesHitTriggers() const;
  void SetQueriesHitTriggers(bool hit_triggers);
  // [import] model_convention: "native" (default) or "unity"; see
  // properties/model.h
  std::string GetModelConvention() const;
  // [input] actions: res:// path of the project's .minput, or ""
  std::string GetInputActionsPath() const;
  void SetInputActionsPath(std::string res_path);

  /**
   * @brief Layer names from [layers] names = ["Default", ...] (index = layer)
   *
   * Without that section: Unity's built-in layers.
   */
  std::vector<std::string> GetLayerNames() const;
  std::string LayerName(int layer) const;
  int LayerFromName(std::string_view name) const;  // -1 if unknown
  // Replaces [layers] names. At most 32 entries; the index is the layer
  // number, so entries must not be reordered by a caller that only wants to
  // rename one. False for more than 32 or a non-string entry.
  bool SetLayerNames(const std::vector<std::string>& names);
  // Tags from [tags] names = [...], always including Unity's built-ins.
  std::vector<std::string> GetTags() const;
  // Replaces the custom [tags] names (built-ins are always present).
  bool SetTags(const std::vector<std::string>& names);

  /**
   * @brief Turn "res://a/b.mmap" into an absolute path inside the project
   *
   * Relative paths are taken relative to the project root. The result must
   * stay inside the project folder, symlinks followed: absolute paths outside
   * it, `..` escapes and symlinks that lead out all yield an empty path, so
   * a project file cannot make the engine read or write elsewhere. Check for
   * an empty result before using it.
   */
  fs::path Resolve(std::string_view path) const;

  /**
   * @brief Turn a path inside the project into "res://..." form
   * @return An empty string if the path is outside the project folder
   */
  std::string ToResPath(const fs::path& path) const;

  // Every setting, for sections other code (or the user) adds.
  mtext::Document& GetDocument() { return document_; }
  const mtext::Document& GetDocument() const { return document_; }

  // Key specifications for every section recognized in a .mproj file.
  // Shared between Project::Load and introspection::ValidateProject so they
  // stay in sync. Returns nullptr for unrecognized section tags.
  static const mtext::KeySpec* SectionKeySpec(std::string_view tag);

 private:
  mtext::Section& GetOrAddSection(std::string_view tag);

  fs::path file_;
  fs::path root_;
  fs::path canonical_root_;
  mtext::Document document_;
};

bool IsResPath(std::string_view path);
bool IsUserPath(std::string_view path);

}  // namespace Mercury

#endif  // MERCURY_PROJECT_PROJECT_H
