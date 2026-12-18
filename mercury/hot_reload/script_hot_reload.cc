// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "hot_reload/script_hot_reload.h"

#include <chrono>
#include <format>
#include <set>
#include <system_error>
#include <thread>

#include "debugger/debugger.h"
#include "os/filesystem.h"
#include "os/process.h"
#include "scene/map_scene.h"
#include "scripting/behaviour.h"
#include "scripting/type_registry.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Mercury::hot_reload {

namespace fs = std::filesystem;

namespace {

uint64_t CurrentPid() {
#if defined(_WIN32)
  return static_cast<uint64_t>(_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

std::set<std::string> ScriptTypeNames(const TypeRegistry& registry) {
  std::set<std::string> names;
  for (const ComponentInfo* info : registry.Components()) {
    if (info && info->is_script) names.insert(info->name);
  }
  return names;
}

double ElapsedMs(std::chrono::steady_clock::time_point start) {
  const auto end = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(end - start).count();
}

}  // namespace

ScriptHotReloader::ScriptHotReloader(MapScene& scene) : scene_(scene) {}

ScriptHotReloader::~ScriptHotReloader() {
  ReleaseLibrariesAfterSceneTeardown();
}

void ScriptHotReloader::SetStagingDir(const fs::path& dir) {
  staging_dir_ = dir;
}

fs::path ScriptHotReloader::StageCopy(const fs::path& source, uint32_t next_gen,
                                      std::string* error) {
  std::error_code ec;
  if (!fs::exists(source, ec) || ec) {
    if (error) {
      *error = std::format("script module not found: {}", source.string());
    }
    return {};
  }
  if (!fs::is_regular_file(source, ec) || ec) {
    if (error) {
      *error = std::format("script module is not a regular file: {}",
                           source.string());
    }
    return {};
  }

  fs::path dir = staging_dir_;
  if (dir.empty()) {
    if (auto project = scene_.GetProject()) {
      std::string cache_err;
      const fs::path cache = project->EnsureCacheDir(&cache_err);
      if (!cache.empty()) {
        const fs::path tmp =
            os::EnsureProjectCacheSubdir(cache, "tmp", &cache_err);
        if (!tmp.empty()) dir = tmp / "hot_reload";
      }
    }
  }
  if (dir.empty()) {
    dir = fs::temp_directory_path(ec) / "mercury_hot_reload";
  }
  fs::create_directories(dir, ec);
  if (ec) {
    if (error) {
      *error = std::format("could not create staging dir {}: {}", dir.string(),
                           ec.message());
    }
    return {};
  }

  const uint64_t seq = ++staging_seq_;
  const std::string ext = source.extension().string();
  const std::string stem = source.stem().string();
  const fs::path staged =
      dir / std::format("{}.v{}.{}.{}.{}", stem, next_gen, CurrentPid(), seq,
                        ext.empty() ? "dylib" : ext.substr(1));

  if (!os::CopyFileAtomic(source, staged, ec)) {
    if (error) {
      *error = std::format("failed to stage copy of {}: {}", source.string(),
                           ec.message());
    }
    return {};
  }
  return staged;
}

bool ScriptHotReloader::OpenAndValidate(const fs::path& staged_path,
                                        LoadedModule& out, std::string* error) {
  std::string load_err;
  if (!out.library.Load(staged_path, &load_err)) {
    if (error) *error = std::format("dlopen failed: {}", load_err);
    return false;
  }

  std::string sym_err;
  auto* version_sym =
      out.library.GetSymbol(kModuleApiVersionSymbol, &sym_err);
  if (!version_sym) {
    if (error) {
      *error = std::format("missing required symbol '{}': {}",
                           kModuleApiVersionSymbol, sym_err);
    }
    out.library.Unload();
    return false;
  }
  const auto version_fn = reinterpret_cast<ModuleApiVersionFn>(version_sym);
  const uint32_t module_api = version_fn();
  if (module_api != kScriptModuleApiVersion) {
    if (error) {
      *error = std::format(
          "script module ABI version mismatch: got {}, expected {}",
          module_api, kScriptModuleApiVersion);
    }
    out.library.Unload();
    return false;
  }

  auto* reg_sym = out.library.GetSymbol(kModuleRegisterSymbol, &sym_err);
  if (!reg_sym) {
    if (error) {
      *error = std::format("missing required symbol '{}': {}",
                           kModuleRegisterSymbol, sym_err);
    }
    out.library.Unload();
    return false;
  }
  out.register_fn = reinterpret_cast<ModuleRegisterFn>(reg_sym);

  // Unregister hook is optional.
  if (void* unreg_sym =
          out.library.GetSymbol(kModuleUnregisterSymbol, nullptr)) {
    out.unregister_fn = reinterpret_cast<ModuleUnregisterFn>(unreg_sym);
  }
  out.staged_path = staged_path;
  return true;
}

void ScriptHotReloader::RegisterModuleTypes(LoadedModule& mod,
                                            TypeRegistry& registry) {
  const auto before = ScriptTypeNames(registry);
  // Capture types that were already registered so re-registration of the same
  // type names is tracked too.
  std::set<std::string> old_names(registered_types_.begin(),
                                  registered_types_.end());
  mod.register_fn(&registry);
  const auto after = ScriptTypeNames(registry);
  mod.types.clear();
  for (const std::string& name : after) {
    if (!before.contains(name) || old_names.contains(name)) {
      mod.types.push_back(name);
    }
  }
}

void ScriptHotReloader::UnregisterModuleTypes(LoadedModule& mod,
                                              TypeRegistry& registry) {
  if (mod.unregister_fn) {
    mod.unregister_fn(&registry);
  }
  for (const std::string& name : mod.types) {
    registry.UnregisterComponent(name);
  }
  mod.types.clear();
}

void ScriptHotReloader::RemoveStagedFile(const fs::path& path) {
  if (path.empty()) return;
  std::error_code ec;
  fs::remove(path, ec);
}

ScriptReloadResult ScriptHotReloader::LoadOrReload(const fs::path& module_path,
                                                   TypeRegistry* registry) {
  const auto start = std::chrono::steady_clock::now();
  ScriptReloadResult result;
  TypeRegistry& reg = registry ? *registry : TypeRegistry::Instance();

  const uint32_t next_gen = generation_ + 1;
  std::string stage_err;
  const fs::path staged = StageCopy(module_path, next_gen, &stage_err);
  if (staged.empty()) {
    result.error = stage_err;
    result.generation = generation_;
    result.duration_ms = ElapsedMs(start);
    last_error_ = result.error;
    return result;
  }

  // Step 1: Load and validate the NEW library BEFORE disturbing any live state.
  auto candidate = std::make_unique<LoadedModule>();
  std::string val_err;
  if (!OpenAndValidate(staged, *candidate, &val_err)) {
    RemoveStagedFile(staged);
    result.error = val_err;
    result.generation = generation_;
    result.duration_ms = ElapsedMs(start);
    last_error_ = result.error;
    PDebug::error("Script hot-reload failed (keeping v{} live): {}",
                  generation_, val_err);
    return result;
  }

  // Step 2: Snapshot & cleanly tear down all live Behaviours belonging to the
  // old module so no old vtable/lifetime pointer survives past dlclose.
  std::vector<BehaviourSnapshot> snapshots;
  if (active_ && !active_->types.empty()) {
    std::set<std::string> old_types(active_->types.begin(),
                                    active_->types.end());
    snapshots = scene_.CaptureAndRemoveBehaviours(old_types);
  }

  // Step 3: Unregister old TypeRegistry closures (they live in the old dylib).
  std::unique_ptr<LoadedModule> previous = std::move(active_);
  if (previous) {
    UnregisterModuleTypes(*previous, reg);
  }

  // Step 4: Activate the new module & register its types.
  RegisterModuleTypes(*candidate, reg);
  if (candidate->types.empty() && !snapshots.empty()) {
    // Rollback defensively if the new module failed to register anything.
    UnregisterModuleTypes(*candidate, reg);
    candidate->library.Unload();
    RemoveStagedFile(staged);
    if (previous) {
      RegisterModuleTypes(*previous, reg);
      scene_.RestoreBehaviours(snapshots, reg, &result.warnings);
      active_ = std::move(previous);
    }
    result.error =
        "new script module registered zero script types; rolled back to "
        "previous version";
    result.generation = generation_;
    result.duration_ms = ElapsedMs(start);
    last_error_ = result.error;
    return result;
  }

  active_ = std::move(candidate);
  source_path_ = module_path;
  active_staged_path_ = staged;
  registered_types_ = active_->types;
  generation_ = next_gen;

  // Step 5: Re-instantiate saved Behaviours & deserialize their live state!
  const size_t restored =
      scene_.RestoreBehaviours(snapshots, reg, &result.warnings);
  result.behaviours_restored = restored;
  result.behaviours_skipped =
      snapshots.size() >= restored ? snapshots.size() - restored : 0;

  // Step 6: Unload the old library now that zero Behaviours and zero
  // TypeRegistry closures point into it.
  if (previous) {
    const fs::path old_staged = previous->staged_path;
    previous->library.Unload();
    previous.reset();
    RemoveStagedFile(old_staged);
  }

  result.ok = true;
  result.generation = generation_;
  result.registered_types = registered_types_;
  result.loaded_path = staged.string();
  result.duration_ms = ElapsedMs(start);
  last_error_.clear();

  PDebug::info(
      "Script hot-reload v{} complete ({} types, {} behaviours restored in "
      "{:.1f} ms)",
      generation_, registered_types_.size(), restored, result.duration_ms);
  return result;
}

ScriptReloadResult ScriptHotReloader::RebuildAndReload(
    const std::vector<std::string>& build_command, const fs::path& working_dir,
    const fs::path& module_path, TypeRegistry* registry) {
  const auto start = std::chrono::steady_clock::now();
  ScriptReloadResult result;
  if (build_command.empty()) {
    result.error = "build command is empty";
    result.generation = generation_;
    result.duration_ms = ElapsedMs(start);
    last_error_ = result.error;
    return result;
  }

  os::Process proc;
  std::string start_err;
  if (!proc.Start(build_command, working_dir, &start_err)) {
    result.error = std::format("failed to start build: {}", start_err);
    result.generation = generation_;
    result.duration_ms = ElapsedMs(start);
    last_error_ = result.error;
    return result;
  }

  std::string output;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(180);
  while (proc.IsRunning()) {
    for (const std::string& line : proc.TakeOutput()) {
      output += line + "\n";
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      proc.Kill();
      result.error = "script rebuild timed out after 180 seconds";
      result.generation = generation_;
      result.duration_ms = ElapsedMs(start);
      last_error_ = result.error;
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  for (const std::string& line : proc.TakeOutput()) {
    output += line + "\n";
  }

  const int exit_code = proc.GetExitCode().value_or(-1);
  if (exit_code != 0) {
    result.error = std::format("script build failed (exit {}):\n{}", exit_code,
                               output);
    result.generation = generation_;
    result.duration_ms = ElapsedMs(start);
    last_error_ = result.error;
    PDebug::error(
        "Script rebuild failed (keeping v{} live); fix compiler errors and "
        "retry",
        generation_);
    return result;
  }

  result = LoadOrReload(module_path, registry);
  result.duration_ms = ElapsedMs(start);
  return result;
}

void ScriptHotReloader::Unload(TypeRegistry* registry) {
  if (!active_) return;
  TypeRegistry& reg = registry ? *registry : TypeRegistry::Instance();
  if (!active_->types.empty()) {
    std::set<std::string> old_types(active_->types.begin(),
                                    active_->types.end());
    (void)scene_.CaptureAndRemoveBehaviours(old_types);
  }
  UnregisterModuleTypes(*active_, reg);
  const fs::path old_staged = active_->staged_path;
  active_->library.Unload();
  active_.reset();
  RemoveStagedFile(old_staged);
  registered_types_.clear();
  active_staged_path_.clear();
}

void ScriptHotReloader::ReleaseLibrariesAfterSceneTeardown() {
  if (active_) {
    // Only clear TypeRegistry entries that still belong to this module so no
    // dangling closures survive past dlclose.
    UnregisterModuleTypes(*active_, TypeRegistry::Instance());
    const fs::path old_staged = active_->staged_path;
    active_->library.Unload();
    active_.reset();
    RemoveStagedFile(old_staged);
  }
  for (const fs::path& stale : stale_staged_files_) {
    RemoveStagedFile(stale);
  }
  stale_staged_files_.clear();
  registered_types_.clear();
  active_staged_path_.clear();
}

}  // namespace Mercury::hot_reload
