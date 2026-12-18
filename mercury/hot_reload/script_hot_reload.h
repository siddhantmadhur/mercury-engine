// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * script_hot_reload.h
 *
 * Unity-style live C++ gameplay module reloader (.dylib / .so / .dll).
 *
 * Key safety invariants:
 *   1. Copies each built module to a unique versioned staging path before
 *      dlopen() so macOS dyld loads the new binary instead of returning the
 *      cached handle for the old path.
 *   2. Validates the new binary (dlopen + ABI version check + required symbol
 *      lookup) BEFORE touching live Behaviour instances.
 *   3. Serializes all live Behaviour fields via Reflect(Reflector::Write)
 *      before teardown, unregisters old TypeRegistry closures before dlclose(),
 *      registers new module types, re-instantiates Behaviours on the same
 *      entities, and deserializes state back via Reflect(Reflector::Read).
 *   4. On compile, load, or ABI failure the previous module stays live and
 *      running without losing gameplay state.
 */
#ifndef MERCURY_HOT_RELOAD_SCRIPT_HOT_RELOAD_H
#define MERCURY_HOT_RELOAD_SCRIPT_HOT_RELOAD_H

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "globals.h"
#include "hot_reload/script_module_abi.h"
#include "os/dynamic_library.h"
#include "serialization/mtext.h"

namespace Mercury {

class MapScene;
class TypeRegistry;

namespace hot_reload {

struct ScriptReloadResult {
  bool ok = false;
  uint32_t generation = 0;
  size_t behaviours_restored = 0;
  size_t behaviours_skipped = 0;
  std::vector<std::string> registered_types;
  std::string loaded_path;
  std::string error;
  std::vector<std::string> warnings;
  double duration_ms = 0.0;
};

struct BehaviourSnapshot {
  kEntityId entity = entt::null;
  std::string type_name;
  bool enabled = true;
  bool awoken = false;
  bool started = false;
  bool enable_called = false;
  mtext::PropertyList state;
};

class ScriptHotReloader {
 public:
  explicit ScriptHotReloader(MapScene& scene);
  // IMPORTANT: MapScene must clear/destroy all live Behaviours BEFORE this
  // destructor unloads the module library so Behaviour destructors never run
  // in unmapped code.
  ~ScriptHotReloader();

  ScriptHotReloader(const ScriptHotReloader&) = delete;
  ScriptHotReloader& operator=(const ScriptHotReloader&) = delete;

  // Sets the directory where versioned staging copies of loaded modules are
  // written (defaults to <project>/.mercury/tmp/hot_reload or system temp dir).
  void SetStagingDir(const std::filesystem::path& dir);
  const std::filesystem::path& GetStagingDir() const { return staging_dir_; }

  // Loads (or hot-reloads) a gameplay module shared library into `scene_`.
  // Preserves reflected state of every live Behaviour belonging to the module.
  // Leaves the running module completely untouched if validation fails.
  ScriptReloadResult LoadOrReload(const std::filesystem::path& module_path,
                                  TypeRegistry* registry = nullptr);

  // Rebuilds using `build_command` (argv vector run in `working_dir`) and,
  // only if the build exits 0, invokes LoadOrReload(module_path).
  // Compiler output is returned in `error` on failure.
  ScriptReloadResult RebuildAndReload(
      const std::vector<std::string>& build_command,
      const std::filesystem::path& working_dir,
      const std::filesystem::path& module_path,
      TypeRegistry* registry = nullptr);

  // Unloads the active module (destroying any behaviours it owns first and
  // clearing its TypeRegistry entries).
  void Unload(TypeRegistry* registry = nullptr);

  // Releases the underlying OS dynamic library handle(s) without touching
  // TypeRegistry or MapScene (used during MapScene teardown after behaviours
  // have already been destroyed).
  void ReleaseLibrariesAfterSceneTeardown();

  bool IsLoaded() const { return active_ && active_->library.IsLoaded(); }
  uint32_t Generation() const { return generation_; }
  const std::filesystem::path& SourcePath() const { return source_path_; }
  const std::filesystem::path& ActiveStagedPath() const {
    return active_staged_path_;
  }
  const std::vector<std::string>& RegisteredTypes() const {
    return registered_types_;
  }
  const std::string& LastError() const { return last_error_; }

 private:
  struct LoadedModule {
    os::DynamicLibrary library;
    std::filesystem::path staged_path;
    ModuleRegisterFn register_fn = nullptr;
    ModuleUnregisterFn unregister_fn = nullptr;
    std::vector<std::string> types;
  };

  std::filesystem::path StageCopy(const std::filesystem::path& source,
                                  uint32_t next_gen, std::string* error);
  static bool OpenAndValidate(const std::filesystem::path& staged_path,
                              LoadedModule& out, std::string* error);
  void RegisterModuleTypes(LoadedModule& mod, TypeRegistry& registry);
  void UnregisterModuleTypes(LoadedModule& mod, TypeRegistry& registry);
  void RemoveStagedFile(const std::filesystem::path& path);

  MapScene& scene_;
  std::filesystem::path staging_dir_;
  std::filesystem::path source_path_;
  std::filesystem::path active_staged_path_;
  std::vector<std::string> registered_types_;
  std::string last_error_;
  std::unique_ptr<LoadedModule> active_;
  // Keep retired handles until teardown if the caller asked not to dlclose
  // immediately, or clean staging files on exit.
  std::vector<std::filesystem::path> stale_staged_files_;
  uint32_t generation_ = 0;
  uint64_t staging_seq_ = 0;
};

}  // namespace hot_reload
}  // namespace Mercury

#endif  // MERCURY_HOT_RELOAD_SCRIPT_HOT_RELOAD_H
