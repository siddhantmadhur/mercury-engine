// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "play_session.h"

#include <chrono>
#include <format>
#include <thread>

#include "cmake_build.h"
#include "editor_settings.h"
#include "os/filesystem.h"
#include "project_scaffold.h"
#include "scripting/type_registry.h"
#include "version.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

bool CheckPlayerVersion(const fs::path& player_path, std::string* error) {
  std::error_code ec;
  const auto mtime = fs::last_write_time(player_path, ec);
  if (ec) return true;

  static fs::path cached_path;
  static fs::file_time_type cached_mtime{};
  static bool cached_ok = false;
  static std::string cached_error;
  if (cached_path == player_path && cached_mtime == mtime) {
    if (!cached_ok && error) *error = cached_error;
    return cached_ok;
  }

  os::Process proc;
  std::string start_err;
  if (!proc.Start({player_path.string(), "--version"}, {}, &start_err)) {
    return true;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (proc.IsRunning() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (proc.IsRunning()) {
    proc.Kill();
    return true;
  }
  std::string output;
  for (const auto& line : proc.TakeOutput()) {
    if (!line.empty()) {
      output = line;
      break;
    }
  }
  const int code = proc.GetExitCode().value_or(1);
  const std::string expected = std::format(
      "mercury_player {} ({})", MERCURY_VERSION_STRING, MERCURY_GIT_COMMIT);

  cached_path = player_path;
  cached_mtime = mtime;
  if (code != 0 || output != expected) {
    cached_ok = false;
    cached_error = std::format(
        "mercury_player ({}) does not match this editor (found \"{}\", "
        "expected \"{}\"); rebuild mercury_player or reinstall the editor",
        player_path.string(), output.empty() ? "no --version output" : output,
        expected);
    if (error) *error = cached_error;
    return false;
  }
  cached_ok = true;
  cached_error.clear();
  return true;
}

}  // namespace

fs::path PlaySession::SchemaPath(const Project& project) {
  const fs::path cache = project.EnsureCacheDir();
  if (cache.empty()) return {};
  return cache / "scripts.mschema";
}

void PlaySession::Play(const Project& project, const std::string& map_res_path,
                       bool start_paused, bool ignore_user_input,
                       std::vector<std::string> extra_env) {
  map_ = map_res_path;
  start_paused_ = start_paused;
  ignore_user_input_ = ignore_user_input;
  extra_env_ = std::move(extra_env);
  Begin(project, true);
}

void PlaySession::Build(const Project& project) { Begin(project, false); }

fs::path PlaySession::PlayerPath() {
#if defined(_WIN32)
  const char* file = "mercury_player.exe";
#else
  const char* file = "mercury_player";
#endif
  const fs::path dir = os::ExecutableDir();
  std::error_code ec;
  // A packaged editor puts the player next to itself. A development build
  // puts both in <build>/bin.
  std::vector<fs::path> candidates = {dir / file};
  const fs::path build_dir = cmake_build::BuildDir();
  if (!build_dir.empty()) candidates.push_back(build_dir / "bin" / file);
  for (const fs::path& candidate : candidates) {
    if (fs::exists(candidate, ec)) return candidate;
  }
  return {};
}

void PlaySession::Begin(const Project& project, bool run) {
  if (IsBusy()) return;
  project_root_ = project.GetRoot();
  project_file_ = project.GetFile();
  working_dir_ = project_root_;
  build_target_ = project.GetBuildTarget();
  native_ = !build_target_.empty();
  built_this_session_ = false;
  last_build_succeeded_ = false;
  run_after_build_ = run;
  status_path_.clear();
  trace_span_.reset();
  trace_tx_ = std::make_unique<Sentry::ScopedTransaction>(
      run ? "editor.play.launch" : "editor.play.build", "play.session");
  trace_tx_->SetTag("mode", run ? "play" : "build_only");
  trace_tx_->SetTag("native_cpp", native_ ? "true" : "false");
  if (native_) {
    // Building the project's CMake tree runs project code at configure time.
    // The UI asks for trust first; this gate makes a caller that skipped the
    // prompt fail closed.
    if (!settings_.IsProjectTrusted(project_root_)) {
      Finish(
          "This project is not trusted, so its C++ build was not run. Use "
          "Project > Trust Editor Systems and accept the prompt first.",
          true);
      return;
    }
  }

  // The schema and script build output live under .mercury. Refuse a symlink
  // there so nothing is written outside the project.
  std::string cache_error;
  const fs::path cache = project.EnsureCacheDir(&cache_error);
  if (cache.empty()) {
    Finish("Project cache: " + cache_error, true);
    return;
  }
  schema_path_ = cache / "scripts.mschema";
  std::error_code cache_ec;
  if (fs::is_symlink(fs::symlink_status(schema_path_, cache_ec))) {
    fs::remove(schema_path_, cache_ec);
    console_.Warn("Removed a symlink at " + schema_path_.string());
  }

  status_path_.clear();
  if (native_) {
    const fs::path sdk_cmake = cmake_build::SdkCmakeDir();
    if (sdk_cmake.empty()) {
      Finish(
          "This project names a C++ build target, but the editor's SDK has no "
          "CMake package. A development checkout must be configured (and "
          "built) once; a packaged editor should include Contents/Resources/"
          "sdk.",
          true);
      return;
    }
    std::string build_error;
    cmake_dir_ = EditorUI::EnsureProjectCmakeLists(project, &build_error);
    if (cmake_dir_.empty()) {
      Finish("Project build: " + build_error, true);
      return;
    }
    build_dir_ =
        os::EnsureProjectBuildDir(project_root_, "debug", &build_error);
    if (build_dir_.empty()) {
      Finish("Project build: " + build_error, true);
      return;
    }
    working_dir_ = build_dir_;
    if (!cmake_build::TryAcquireProjectBuild(project_root_)) {
      Finish(
          "A project build is already running. Wait for it to finish before "
          "pressing Play.",
          true);
      return;
    }
    holds_build_lock_ = true;
    if (cmake_build::NeedsConfigure(cmake_dir_, build_dir_, sdk_cmake)) {
      console_.Info("Configuring the project build in " + build_dir_.string());
    }
  } else if (PlayerPath().empty()) {
    Finish(
        "mercury_player was not found next to the editor. Install the complete "
        "editor release, or build the mercury_player target in the engine "
        "checkout.",
        true);
    return;
  } else {
    std::string version_error;
    if (!CheckPlayerVersion(PlayerPath(), &version_error)) {
      Finish(version_error, true);
      return;
    }
    built_this_session_ = true;
    StartSchemaDump();
    return;
  }
  StartBuild();
}

bool PlaySession::Launch(const std::vector<std::string>& args,
                         Console::Source source,
                         const std::vector<std::string>& environment) {
  std::string command;
  for (const auto& arg : args) command += (command.empty() ? "" : " ") + arg;
  console_.Add(Console::Level::kInfo, source, "> " + command);

  process_ = std::make_unique<os::Process>();
  source_ = source;
  std::string error;
  if (!process_->Start(args, working_dir_, &error, environment)) {
    process_.reset();
    Finish(error, true);
    return false;
  }
  return true;
}

bool PlaySession::StartBuild(bool allow_configure) {
  std::vector<std::string> args;
  configuring_ = false;
  const fs::path sdk_cmake = cmake_build::SdkCmakeDir();
  if (allow_configure &&
      cmake_build::NeedsConfigure(cmake_dir_, build_dir_, sdk_cmake)) {
    cmake_build::CleanStaleConfigure(cmake_dir_, build_dir_, sdk_cmake);
    configuring_ = true;
    args = cmake_build::ConfigureArguments(cmake_dir_, build_dir_, sdk_cmake);
  } else {
    args = cmake_build::BuildArguments(build_dir_, build_target_);
  }
  if (!Launch(args, Console::Source::kBuild)) return false;
  if (trace_tx_) {
    if (trace_span_) trace_span_->SetStatus(Sentry::SpanStatus::kOk);
    trace_span_ = std::make_unique<Sentry::ScopedSpan>(trace_tx_->StartChild(
        configuring_ ? "play.cmake_configure" : "play.cmake_build",
        configuring_ ? "CMake configure" : "CMake build"));
  }
  state_ = State::kBuilding;
  return true;
}

bool PlaySession::StartSchemaDump() {
  if (native_ && !built_this_session_) {
    Finish(
        "Refusing to run a game executable that this Play session did not "
        "build.",
        true);
    return false;
  }
  std::vector<std::string> args;
  status_path_.clear();
  if (native_) {
    args = {cmake_build::ProjectExecutable(build_dir_, build_target_).string(),
            project_file_.string(), "--dump-schema", schema_path_.string()};
  } else {
    args = {PlayerPath().string(), project_file_.string(), "--dump-schema",
            schema_path_.string()};
  }
  if (!Launch(args, Console::Source::kBuild)) return false;
  if (trace_tx_) {
    if (trace_span_) trace_span_->SetStatus(Sentry::SpanStatus::kOk);
    trace_span_ = std::make_unique<Sentry::ScopedSpan>(
        trace_tx_->StartChild("play.schema_dump", "Dump script schema"));
  }
  state_ = State::kDumpingSchema;
  schema_deadline_ =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  return true;
}

bool PlaySession::StartGame() {
  if (native_ && !built_this_session_) {
    console_.Error(
        "Refusing to run a game executable that this Play session did not "
        "build.");
    return false;
  }
  std::vector<std::string> args;
  status_path_.clear();
  if (native_) {
    args = {cmake_build::ProjectExecutable(build_dir_, build_target_).string(),
            project_file_.string()};
  } else {
    args = {PlayerPath().string(), project_file_.string()};
  }
  if (!map_.empty()) {
    args.push_back("--map");
    args.push_back(map_);
  }
  std::vector<std::string> environment;
  // Lets the RPC play_input tool write commands to the game's stdin.
  environment.emplace_back("MERCURY_INPUT_STDIN=1");
  // Enable live asset hot-reload & tuning in editor Play sessions.
  environment.emplace_back("MERCURY_HOT_RELOAD=1");
  if (start_paused_) {
    environment.emplace_back("MERCURY_START_PAUSED=1");
  }
  if (ignore_user_input_) {
    environment.emplace_back("MERCURY_IGNORE_USER_INPUT=1");
  }
  for (const std::string& kv : extra_env_) {
    const size_t eq = kv.find('=');
    if (eq == std::string::npos || eq == 0) continue;
    const std::string_view key(kv.data(), eq);
    if (key == "MERCURY_INPUT_STDIN" || key == "MERCURY_STATUS_FILE") continue;
    environment.push_back(kv);
  }
  // The game's liveness snapshot for play_status.
  std::string cache_err;
  const fs::path cache = os::EnsureProjectCacheDir(project_root_, &cache_err);
  const fs::path tmp =
      cache.empty() ? fs::path()
                    : os::EnsureProjectCacheSubdir(cache, "tmp", &cache_err);
  if (tmp.empty()) {
    console_.Error("Play status: " + cache_err);
    return false;
  }
  status_path_ = tmp / "play_status.json";
  {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(status_path_, ec);
    if (st.type() != fs::file_type::not_found &&
        (fs::is_symlink(st) || fs::is_regular_file(st))) {
      fs::remove(status_path_, ec);
    }
  }
  environment.emplace_back("MERCURY_STATUS_FILE=" + status_path_.string());
#if defined(__APPLE__)
  if (settings_.show_metal_hud) {
    environment.emplace_back("MTL_HUD_ENABLED=1");
  } else {
    // Explicitly unset in the game child process so an inherited environment
    // cannot leak the HUD when the editor toggle is off.
    environment.emplace_back("MTL_HUD_ENABLED");
  }
#endif
  // Keep Play-in-editor sessions separated from shipped production builds.
  environment.emplace_back("MERCURY_SENTRY_ENVIRONMENT=editor-play");
  if (!settings_.EffectiveTelemetryPreferences().crash_reports) {
    // Block fallback to Mercury's default games DSN when Editor crash
    // reporting is off, while still letting developers test their own custom
    // sentry_dsn.
    environment.emplace_back("MERCURY_NO_DEFAULT_SENTRY=1");
  }
  if (!Launch(args, Console::Source::kGame, environment)) return false;
  if (trace_tx_) {
    if (trace_span_) trace_span_->SetStatus(Sentry::SpanStatus::kOk);
    auto launch_span =
        trace_tx_->StartChild("play.launch_process", "Launch game");
    launch_span.SetStatus(Sentry::SpanStatus::kOk);
    launch_span.Finish();
    EndPlayTrace(Sentry::SpanStatus::kOk, "ok");
  }
  state_ = State::kRunning;
  return true;
}

void PlaySession::EndPlayTrace(Sentry::SpanStatus status,
                               std::string_view outcome) {
  if (trace_span_) {
    trace_span_->SetStatus(status);
    trace_span_->Finish();
    trace_span_.reset();
  }
  if (trace_tx_) {
    trace_tx_->SetTag("outcome", outcome);
    trace_tx_->SetStatus(status);
    trace_tx_->Finish();
    trace_tx_.reset();
    Sentry::RecordUsageCount(
        "mercury.editor.play.invoked", 1,
        {{"mode", run_after_build_ ? "play" : "build_only"},
         {"native_cpp", native_ ? "true" : "false"},
         {"outcome", outcome}});
  }
}

void PlaySession::Finish(const std::string& message, bool error) {
  EndPlayTrace(error ? Sentry::SpanStatus::kError : Sentry::SpanStatus::kOk,
               error ? "failed" : "ok");
  if (holds_build_lock_) {
    cmake_build::ReleaseProjectBuild(project_root_);
    holds_build_lock_ = false;
  }
  if (!message.empty()) {
    if (error) {
      console_.Error(message);
    } else {
      console_.Info(message);
    }
  }
  state_ = State::kIdle;
}

void PlaySession::Stop() {
  EndPlayTrace(Sentry::SpanStatus::kCancelled, "cancelled");
  if (!process_) {
    if (holds_build_lock_) {
      cmake_build::ReleaseProjectBuild(project_root_);
      holds_build_lock_ = false;
    }
    state_ = State::kIdle;
    return;
  }
  process_->Kill();
  for (auto& line : process_->TakeOutput()) {
    console_.AddProcessOutput(source_, std::move(line));
  }
  process_.reset();
  Finish(state_ == State::kRunning ? "Game stopped" : "Build cancelled", false);
}

void PlaySession::Update() {
  if (!process_) return;
  for (auto& line : process_->TakeOutput()) {
    console_.AddProcessOutput(source_, std::move(line));
  }
  if (process_->IsRunning()) {
    if (state_ == State::kDumpingSchema &&
        std::chrono::steady_clock::now() >= schema_deadline_) {
      process_->Kill();
      for (auto& line : process_->TakeOutput()) {
        console_.AddProcessOutput(source_, std::move(line));
      }
      process_.reset();
      last_build_succeeded_ = false;
      Finish("Timed out while reading the game's script list", true);
    }
    return;
  }
  for (auto& line : process_->TakeOutput()) {
    console_.AddProcessOutput(source_, std::move(line));
  }
  const int code = process_->GetExitCode().value_or(-1);
  process_.reset();

  switch (state_) {
    case State::kBuilding:
      if (configuring_) {
        if (code != 0) {
          return Finish("Build configuration failed: fix the errors above",
                        true);
        }
        configuring_ = false;
        EditorUI::RefreshProjectCompileCommands(project_root_);
        // The project's CMakeLists and presets are current now; the build
        // step follows as its own child process.
        StartBuild(/*allow_configure=*/false);
        break;
      }
      if (code != 0) return Finish("Build failed: fix the errors above", true);
      if (holds_build_lock_) {
        cmake_build::ReleaseProjectBuild(project_root_);
        holds_build_lock_ = false;
      }
      built_this_session_ = true;
      StartSchemaDump();
      break;
    case State::kDumpingSchema:
      if (code != 0) {
        last_build_succeeded_ = false;
        Finish("The game could not write its script list", true);
        break;
      }
      schema_updated_ = true;
      last_build_succeeded_ = true;
      if (run_after_build_) {
        console_.Info(native_ ? "Build succeeded; starting the game"
                              : "Starting the game");
        StartGame();
      } else {
        Finish(native_ ? "Build succeeded"
                       : "No C++ [build] target configured; schema updated",
               false);
      }
      break;
    case State::kRunning:
      Finish(std::format("Game exited with code {}", code), code != 0);
      break;
    case State::kIdle:
      break;
  }
}

bool PlaySession::TakeSchemaUpdated() {
  bool updated = schema_updated_;
  schema_updated_ = false;
  return updated;
}

}  // namespace Mercury
