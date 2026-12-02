// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * play_session.h
 *
 * Drives Build and Play from the editor. AngelScript projects use the
 * mercury_player build from the same checkout (next to the editor, or in
 * <build>/bin):
 *
 *   mercury_player <project.mproj> --build-scripts     (AngelScript compile)
 *     -> mercury_player <project.mproj> --dump-schema .mercury/scripts.mschema
 *     -> mercury_player <project.mproj> --map <current map>      (Play only)
 *
 * A project with C++ scripts names a CMake target in `[build] target`. Play
 * configures and builds the project's own CMake tree in
 * <project>/.mercury/build/debug against the SDK the editor is running from,
 * then executes <build>/bin/<target>. The configure and build run as child
 * processes whose output streams to the Console, so the editor stays
 * responsive. (See project_scaffold.h for the generated CMakeLists.txt.)
 */
#ifndef MERCURY_EDITOR_PLAY_SESSION_H
#define MERCURY_EDITOR_PLAY_SESSION_H

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "console.h"
#include "os/process.h"
#include "project/project.h"

namespace Mercury {

struct EditorSettings;

class PlaySession {
 public:
  enum class State { kIdle, kBuilding, kRunning };

  PlaySession(Console& console, const EditorSettings& settings)
      : console_(console), settings_(settings) {}

  void Play(const Project& project, const std::string& map_res_path);
  void Build(const Project& project);
  void Stop();

  // Call every frame: forwards process output and moves to the next step.
  void Update();

  State GetState() const { return state_; }
  bool IsBusy() const { return state_ != State::kIdle; }
  bool IsRunning() const { return state_ == State::kRunning; }

  // Sends one live input command line to the running game (MCP play_input).
  // The game must have been launched with MERCURY_INPUT_STDIN=1, which
  // StartGame does. False when no game is running or the write fails.
  bool WriteInput(const std::string& line) {
    if (state_ != State::kRunning || !process_) return false;
    return process_->WriteStdin(line + "\n");
  }

  // Whether the most recent Build/Play's build step (the player's
  // --build-scripts, or the CMake configure and build) exited 0. False until
  // that build finishes, and after a failure, a refusal or a Stop. It says
  // nothing about the schema dump that follows (see TakeSchemaUpdated).
  bool LastBuildSucceeded() const { return last_build_succeeded_; }

  // True once after a build refreshed .mercury/scripts.mschema.
  bool TakeSchemaUpdated();

  static std::filesystem::path SchemaPath(const Project& project);

  // The player executable that ships with the editor, or the one the CMake
  // build put in <build>/bin. Empty if there is none.
  static std::filesystem::path PlayerPath();

  // Where the running game writes its liveness JSON (play_status reads it).
  const std::filesystem::path& StatusPath() const { return status_path_; }

 private:
  void Begin(const Project& project, bool run);
  bool StartBuild();
  bool StartGame();
  bool DumpSchema();
  bool Launch(const std::vector<std::string>& args, Console::Source source,
              const std::vector<std::string>& environment = {});
  void Finish(const std::string& message, bool error);

  Console& console_;
  const EditorSettings& settings_;
  std::unique_ptr<os::Process> process_;
  Console::Source source_ = Console::Source::kBuild;
  State state_ = State::kIdle;
  bool run_after_build_ = false;
  bool schema_updated_ = false;
  bool last_build_succeeded_ = false;

  std::filesystem::path project_root_;
  std::filesystem::path project_file_;
  std::filesystem::path schema_path_;
  std::filesystem::path working_dir_;
  std::filesystem::path build_dir_;
  std::filesystem::path status_path_;
  std::string map_;
  std::string build_target_;
  bool native_ = false;
  // Set when this session's configure+build succeeded, so a pre-existing
  // bin/<target> is never executed.
  bool built_this_session_ = false;
  // The next process is `cmake -S ... -B ...` rather than `cmake --build`.
  bool configuring_ = false;
  bool holds_build_lock_ = false;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_PLAY_SESSION_H
