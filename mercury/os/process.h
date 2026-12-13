// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * process.h
 *
 * Runs a child process with its stdout and stderr captured line by line. The
 * editor uses it to build the game scripts and to run the player.
 */
#ifndef MERCURY_OS_PROCESS_H
#define MERCURY_OS_PROCESS_H

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Mercury::os {

class Process {
 public:
  Process() = default;
  ~Process();  // kills the child if it is still running
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  /**
   * @brief Start `args[0]` (searched on PATH) with the remaining arguments
   * @param environment "NAME=VALUE" entries added to (or overriding) the
   *        inherited environment for this child only; "NAME" (without '=')
   *        unsets NAME in the child
   * @return false with `error` filled if it could not be started
   */
  bool Start(const std::vector<std::string>& args,
             const std::filesystem::path& working_dir = {},
             std::string* error = nullptr,
             const std::vector<std::string>& environment = {},
             bool close_stdin = false);

  // Checks (without blocking) whether the child has exited.
  bool IsRunning();
  // Exit code once the child has exited.
  std::optional<int> GetExitCode();

  // Ends the child and everything it started.
  void Kill();

  // Output lines (stdout and stderr interleaved) received since the last
  // call. Safe to call every frame.
  std::vector<std::string> TakeOutput();

  // Writes to the child's stdin (the player reads one live input command per
  // line when started with MERCURY_INPUT_STDIN=1). False when the child has
  // no stdin pipe or has exited.
  bool WriteStdin(std::string_view text);

  // Closes the child's stdin pipe so filter processes (such as ffmpeg) see EOF
  // and finish flushing their output cleanly.
  void CloseStdin();

  // Waits up to `timeout_ms` milliseconds for the child to exit cleanly
  // (negative waits indefinitely). Returns true if the child has exited.
  bool Wait(int timeout_ms = -1);

 private:
  // Keeps a runaway child from growing the editor's heap without bound.
  static constexpr size_t kMaxBufferedOutputBytes = 1024 * 1024;

  void ReadLoop();
  void Append(const char* data, size_t size);
  void Reap(bool block);

#if defined(_WIN32)
  void* process_ = nullptr;  // HANDLE
  void* read_pipe_ = nullptr;
  void* write_pipe_ = nullptr;  // child stdin
#else
  int pid_ = -1;
  int read_fd_ = -1;
  int write_fd_ = -1;
#endif
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_reading_{false};
  std::atomic<bool> reader_done_{false};
  std::optional<int> exit_code_;

  std::thread reader_;
  std::mutex state_mutex_;
  std::mutex mutex_;
  std::string partial_line_;
  std::vector<std::string> lines_;
  size_t buffered_bytes_ = 0;
};

// Starts a program that outlives this process (no output capture), e.g. the
// user's IDE. Optional `environment` entries ("NAME=VALUE") override or extend
// the inherited environment for the launched process only.
bool LaunchDetached(const std::vector<std::string>& args,
                    std::string* error = nullptr,
                    const std::vector<std::string>& environment = {});

// True if `program` (without .exe) is found in one of the PATH folders.
bool IsOnPath(const std::string& program);

// Opens a file or folder with the desktop's default application.
bool OpenWithDefaultApp(const std::filesystem::path& path);

}  // namespace Mercury::os

#endif  // MERCURY_OS_PROCESS_H
