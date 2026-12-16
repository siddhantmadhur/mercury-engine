// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "player.h"

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "application/default_application.h"
#include "debugger/crash_reporter.h"
#include "debugger/debugger.h"
#include "debugger/sentry_reporting.h"
#include "version.h"
#include "introspection/introspection.h"
#include "os/filesystem.h"
#include "pack/mpack.h"
#include "project/map.h"
#include "project/project.h"
#include "scene/map_scene.h"
#include "scripting/app_hook.h"
#include "scripting/type_registry.h"
#include "storage/local_storage_backend.h"
#include "storage/user_storage.h"
#include "ui/resources.h"

namespace Mercury {

namespace {

void PrintUsage(const char* program) {
  PDebug::info(
      "usage: {} [project.mproj] [--map res://maps/name.mmap] "
      "[--user-dir dir] [--dump-schema file] "
      "[--dump-engine-schema [file|-]] [--validate [--json]] "
      "[--inspect-asset res://asset] [--debug-view mode] "
      "[--debug-shadow-layer N] [--headless] [--frames N] "
      "[--metal-hud] [--no-crash-reporting]",
      program);
}

// A game made by the editor's Build Game keeps its assets in .mpack files
// next to the executable. If there are any, mounts them and sets
// `project_path` to the project inside. False if the packs are unusable.
bool MountShippedPacks(std::string& project_path) {
  fs::path dir = os::ExecutableDir();
  // A .app bundle keeps the packs in Contents/Resources instead of next to the
  // executable.
  const fs::path resources = os::BundleResourcesDir();
  std::error_code ec;
  if (!resources.empty() &&
      fs::exists(mpack::ArchivePath(resources, mpack::kGamePackName, 0), ec)) {
    dir = resources;
  }
  const fs::path game_file = mpack::ArchivePath(dir, mpack::kGamePackName, 0);
  if (!fs::exists(game_file, ec)) return true;

  std::string error;
  auto game = mpack::Reader::Open(game_file, &error);
  if (!game) {
    PDebug::error("Could not open {}", error);
    return false;
  }
  const fs::path engine_file =
      mpack::ArchivePath(dir, mpack::kEnginePackName, 0);
  auto engine = mpack::Reader::Open(engine_file, &error);
  if (!engine) {
    PDebug::error("Could not open {}", error);
    return false;
  }
  std::string mproj;
  for (const auto& entry : game->GetEntries()) {
    if (entry.path.find('/') == std::string::npos &&
        entry.path.ends_with(".mproj")) {
      mproj = entry.path;
      break;
    }
  }
  if (mproj.empty()) {
    PDebug::error("{} has no .mproj", game_file.string());
    return false;
  }

  os::Mount(dir, game);
  os::Mount(UI::UIResources::EngineResourceDir(), engine,
            std::string(mpack::kEngineUiFolder));
  os::Mount(os::EngineMaterialDir(), engine,
            std::string(mpack::kEngineMaterialFolder));
  project_path = (dir / mproj).string();
  PDebug::info("Running from {}", game_file.string());
  return true;
}

}  // namespace

PlayerArgs ParsePlayerArgs(int argc, char** argv, bool allow_unknown) {
  PlayerArgs args;
  // Set after an option the player does not know: the tokens that follow are
  // that option's values, not the project path.
  bool after_unknown = false;
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    auto next = [&]() -> const char* {
      return i + 1 < argc ? argv[++i] : nullptr;
    };
    if (arg == "--map") {
      if (auto value = next()) {
        args.map_path = value;
      } else {
        args.option_error = "--map needs a res:// map path";
      }
    } else if (arg == "--user-dir") {
      if (auto value = next()) {
        args.user_dir = os::UserPath(value).string();
      } else {
        args.option_error = "--user-dir needs a directory path";
      }
    } else if (arg == "--dump-schema") {
      if (auto value = next()) {
        args.schema_path = value;
      } else {
        args.option_error = "--dump-schema needs a file path";
      }
    } else if (arg == "--dump-engine-schema") {
      // A file name has to be a bare token that is not another option;
      // "-", nothing at all or a following --option all mean stdout. The
      // token is consumed only when it is taken, unlike next().
      if (i + 1 < argc && !std::string_view(argv[i + 1]).starts_with("--")) {
        args.engine_schema_path = argv[++i];
      } else {
        args.engine_schema_path = "-";
      }
    } else if (arg == "--inspect-asset") {
      if (auto value = next()) {
        args.inspect_asset = value;
      } else {
        args.option_error = "--inspect-asset needs a res:// asset path";
      }
    } else if (arg == "--frames") {
      const char* value = next();
      if (value == nullptr) {
        args.option_error = "--frames needs a frame count";
      } else {
        const std::string_view text = value;
        int frames = 0;
        const auto [end, ec] =
            std::from_chars(text.data(), text.data() + text.size(), frames);
        if (ec != std::errc{} || end != text.data() + text.size() ||
            frames < 0) {
          args.option_error =
              "--frames needs a frame count (got " + std::string(text) + ")";
        } else {
          args.frames = frames;
        }
      }
    } else if (arg == "--debug-view") {
      if (auto value = next()) {
        args.debug_view = value;
      } else {
        args.option_error =
            "--debug-view needs a mode name (e.g. shadows, cascades, gi, ao)";
      }
    } else if (arg == "--debug-shadow-layer") {
      const char* value = next();
      if (value == nullptr) {
        args.option_error = "--debug-shadow-layer needs a layer index (0..63)";
      } else {
        const std::string_view text = value;
        int layer = 0;
        const auto [end, ec] =
            std::from_chars(text.data(), text.data() + text.size(), layer);
        if (ec != std::errc{} || end != text.data() + text.size() ||
            layer < 0 || layer > 63) {
          args.option_error =
              "--debug-shadow-layer needs a layer index 0..63 (got " +
              std::string(text) + ")";
        } else {
          args.debug_shadow_layer = layer;
        }
      }
    } else if (arg == "--perf-disable") {
      if (auto value = next()) {
        args.perf_disable = value;
      } else {
        args.option_error =
            "--perf-disable needs a comma-separated feature list (e.g. ssr,soft_shadows)";
      }
    } else if (arg == "--validate") {
      args.validate = true;
    } else if (arg == "--json") {
      args.json = true;
    } else if (arg == "--headless") {
      args.headless = true;
    } else if (arg == "--metal-hud") {
      args.metal_hud = true;
    } else if (arg == "--no-crash-reporting") {
      args.no_crash_reporting = true;
    } else if (arg == "--version" || arg == "-V") {
      args.version = true;
    } else if (arg == "--help" || arg == "-h") {
      args.help = true;
    } else if (!arg.starts_with("--")) {
      if (after_unknown) continue;
      args.project_path = os::UserPath(std::string(arg)).string();
      args.project_given = true;
    } else if (!allow_unknown) {
      args.unknown_option = std::string(arg);
      return args;
    } else {
      after_unknown = true;
    }
  }
  return args;
}

int RunPlayer(int argc, char** argv, const char* default_project) {
  CrashReporter::Install("mercury_player", MERCURY_VERSION_STRING);
  const char* program =
      (argc > 0 && argv && argv[0]) ? argv[0] : "mercury_player";
  // A game with an app hook owns the options the player does not know; the
  // hook sees them in OnPreInit.
  const bool has_app_hooks = !AppHookRegistry::Instance().Hooks().empty();
  const PlayerArgs parsed = ParsePlayerArgs(argc, argv, has_app_hooks);
  if (!parsed.unknown_option.empty()) {
    PDebug::error("Unknown option {}", parsed.unknown_option);
    PrintUsage(program);
    return 2;
  }
  if (!parsed.option_error.empty()) {
    PDebug::error("{}", parsed.option_error);
    PrintUsage(program);
    return 2;
  }
  if (parsed.json && !parsed.validate) {
    PDebug::error("--json only applies to --validate");
    PrintUsage(program);
    return 2;
  }
  if (parsed.help) {
    PrintUsage(program);
    return 0;
  }
  if (parsed.version) {
    std::cout << "mercury_player " << MERCURY_VERSION_STRING << " ("
              << MERCURY_GIT_COMMIT << ")\n";
    return 0;
  }
#if defined(__APPLE__)
  if (parsed.metal_hud) {
    setenv("MTL_HUD_ENABLED", "1", 1);
  }
#endif
  std::string project_path = parsed.project_given
                                 ? parsed.project_path
                                 : (default_project ? default_project : "");
  std::string map_path = parsed.map_path;
  std::string schema_path = parsed.schema_path;
  std::string engine_schema_path = parsed.engine_schema_path;
  std::string inspect_asset = parsed.inspect_asset;
  const int frames = parsed.frames;
  const bool project_given = parsed.project_given;
  const bool validate = parsed.validate;
  const bool json = parsed.json;
  const bool headless = parsed.headless;

  RegisterBuiltinTypes();

  // The engine's own component types as JSON, for RPC clients and tooling.
  // They do not depend on the project, so this works without one.
  if (!engine_schema_path.empty()) {
    const std::string schema = introspection::EngineSchemaJson();
    if (engine_schema_path == "-") {
      std::cout << schema << "\n";
    } else if (!os::WriteFileAtomic(engine_schema_path, schema)) {
      PDebug::error("Could not write engine schema to {}", engine_schema_path);
      return 1;
    }
    return 0;
  }

  if (!project_given && !MountShippedPacks(project_path)) return 1;
  if (project_path.empty()) {
    PDebug::error("No project given");
    PrintUsage(program);
    return 2;
  }

  std::string error;
  auto project = Project::Load(project_path, &error);
  if (!project) {
    PDebug::error("Could not open project: {}", error);
    return 1;
  }

  if (!schema_path.empty()) {
    if (!TypeRegistry::Instance().SaveSchema(schema_path)) {
      PDebug::error("Could not write schema to {}", schema_path);
      return 1;
    }
    return 0;
  }

  if (validate) {
    const introspection::ValidationReport report =
        introspection::ValidateProject(*project);
    std::cout << (json ? report.ToJson() : report.ToText()) << "\n";
    return report.HasErrors() ? 1 : 0;
  }
  if (!inspect_asset.empty()) {
    std::string asset_json;
    std::string error;
    if (!introspection::InspectAsset(*project, inspect_asset, &asset_json,
                                     &error)) {
      PDebug::error("{}", error);
      return 1;
    }
    std::cout << asset_json << "\n";
    return 0;
  }

  // Process-wide game hooks. They are created only for a real run: the
  // script-build and schema-dump paths above must not start a game's
  // subsystems.
  Sentry::ScopedSession sentry_guard;
  if (!headless && !parsed.no_crash_reporting) {
    const std::string custom_dsn = project->GetCrashReportingSentryDsn();
    const std::string effective_dsn =
        Sentry::ResolveGameDsn(project->GetCrashReportingEnabled(), custom_dsn);
    if (!effective_dsn.empty()) {
      Sentry::Config sentry_cfg;
      sentry_cfg.dsn = effective_dsn;
      const std::string game_name = project->GetName();
      const std::string game_ver = project->GetVersion();
      sentry_cfg.release =
          game_name.empty()
              ? (std::string("mercury-player@") + MERCURY_VERSION_STRING)
              : (game_name + "@" + game_ver);
      const std::string env_version =
          game_ver.empty() ? std::string(MERCURY_VERSION_STRING) : game_ver;
      sentry_cfg.environment = Sentry::ResolveEnvironment({}, env_version);
      sentry_cfg.app_name = "mercury_player";
      sentry_cfg.component = "player";
      std::string game_id = project->GetPackageBundleId();
      if (game_id.empty()) game_id = game_name;
      sentry_cfg.database_path = Sentry::GameDatabasePath(
          CrashReporter::CrashDirectory().parent_path() / "sentry" / "player",
          game_id, effective_dsn);
      sentry_cfg.consent_given = true;
      if (Sentry::Init(sentry_cfg)) {
        Sentry::SetTag("game_name", game_name);
        Sentry::SetTag("game_version", game_ver);
        Sentry::SetTag("engine_version", MERCURY_VERSION_STRING);
        Sentry::SetTag("report_target",
                       custom_dsn.empty() ? "mercury" : "developer");
      }
    }
  }

  std::vector<std::string_view> hook_args;
  hook_args.reserve(static_cast<size_t>(argc > 1 ? argc - 1 : 0));
  for (int i = 1; i < argc; i++) hook_args.emplace_back(argv[i]);
  std::vector<std::unique_ptr<AppHook>> app_hooks =
      AppHookRegistry::Instance().CreateAll();
  // Every created hook gets OnShutdown, including when a later hook or the
  // game setup fails.
  struct AppHookGuard {
    std::vector<std::unique_ptr<AppHook>>* hooks;
    bool active = true;
    ~AppHookGuard() {
      if (!active) return;
      UserStorage::Shutdown();
      for (auto it = hooks->rbegin(); it != hooks->rend(); ++it) {
        (*it)->OnShutdown();
      }
    }
  } hook_guard{&app_hooks};
  for (auto& hook : app_hooks) {
    if (!hook->OnPreInit(hook_args)) {
      PDebug::error("A game app hook rejected the command line");
      return 1;
    }
  }
  for (auto& hook : app_hooks) {
    if (!hook->OnInit()) {
      PDebug::error("A game app hook failed to initialize");
      return 1;
    }
  }

  if (!UserStorage::HasBackend()) {
    std::string storage_error;
    bool storage_ok = false;
    if (!parsed.user_dir.empty()) {
      storage_ok = UserStorage::SetBackend(
          std::make_shared<LocalUserStorageBackend>(parsed.user_dir), "custom",
          &storage_error);
    } else {
      std::string app_scope = project->GetPackageBundleId();
      if (app_scope.empty()) app_scope = project->GetName();
      storage_ok = UserStorage::InitializeDefault(app_scope, &storage_error);
    }
    if (!storage_ok) {
      PDebug::warn("UserStorage unavailable: {}", storage_error);
    }
  }

  if (map_path.empty()) map_path = project->GetMainMap();
  if (map_path.empty()) {
    PDebug::error("{} has no main_map and no --map was given",
                  project->GetFile().string());
    return 1;
  }

  auto application = std::make_unique<DefaultApplication>(
      project->GetWindowTitle(), static_cast<float>(project->GetWindowWidth()),
      static_cast<float>(project->GetWindowHeight()));
  // Offscreen rendering: no window or swapchain, frames still render (RPC
  // clients and tests read screenshots back through the editor's hosted API).
  if (headless) application->EnableHeadlessMode(true);
  if (!parsed.debug_view.empty()) {
    DebugViewMode dbg_mode = DebugViewMode::kLit;
    if (ParseDebugViewMode(parsed.debug_view, &dbg_mode)) {
      application->SetDebugViewMode(dbg_mode);
      PDebug::info("Debug view mode: {} ({})", DebugViewModeLabel(dbg_mode),
                   DebugViewModeName(dbg_mode));
    } else {
      PDebug::warn("Unknown --debug-view '{}'", parsed.debug_view);
    }
  }
  if (parsed.debug_shadow_layer >= 0) {
    application->SetDebugShadowLayer(parsed.debug_shadow_layer);
  }
  if (!parsed.perf_disable.empty()) {
    application->SetPerfDisableFlags(ParsePerfDisableFlags(parsed.perf_disable));
  }
  auto scene = std::make_unique<MapScene>(project, MapScene::Mode::kPlay);

  Map map;
  if (!map.Load(project->Resolve(map_path), &error,
                scene->GetPrefabCache().Loader())) {
    PDebug::error("Could not load map: {}", error);
    return 1;
  }
  // Models load on background threads while the window shows black.
  scene->BeginInstantiate(std::move(map), false, map_path);
  application->SetGameScene(std::move(scene));
  if (frames > 0) {
    // The same machinery the benchmark and scripted input drive Run() with:
    // StartHosted() is Run()'s setup and StepFrame() its loop body, without
    // the window-close check, so the run ends after exactly N frames.
    if (!application->StartHosted()) {
      PDebug::error("Could not initialize application");
      return 1;
    }
    // Frames count from "map ready". A map whose models import on a worker
    // thread must not burn the whole budget before it exists. The cap keeps
    // a failed import (or a map that never finishes loading) from hanging
    // the run forever.
    int simulated = 0;
    const auto wait_started = std::chrono::steady_clock::now();
    while (simulated < frames && !application->ShouldQuit()) {
      const bool loading = application->IsMapLoading();
      application->StepFrame();
      if (!loading) simulated++;
      if (std::chrono::steady_clock::now() - wait_started >
          std::chrono::seconds(120)) {
        PDebug::error("Timed out waiting for the map to load");
        break;
      }
    }
    application.reset();
    return 0;
  }
#if defined(__EMSCRIPTEN__)
  // Browser frames run via emscripten_set_main_loop_arg (simulate_infinite_loop
  // = 0) after RunPlayer() returns; keep the application and app hooks alive
  // across frames instead of destroying them on return.
  if (frames == 0) {
    auto persistent_hooks =
        std::make_unique<std::vector<std::unique_ptr<AppHook>>>(
            std::move(app_hooks));
    DefaultApplication* raw_app = application.release();
    const int result = raw_app->Run();
    if (result != 0) {
      delete raw_app;
      hook_guard.active = false;
      UserStorage::Shutdown();
      for (auto it = persistent_hooks->rbegin(); it != persistent_hooks->rend();
           ++it) {
        (*it)->OnShutdown();
      }
      return result;
    }
    hook_guard.active = false;
    (void)persistent_hooks.release();
    return 0;
  }
#endif
  const int result = application->Run();
  // The scene (and so every script) goes before the script engine does.
  application.reset();
  return result;
}

}  // namespace Mercury
