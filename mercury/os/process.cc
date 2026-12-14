// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "process.h"

#if defined(_WIN32)
#include <shellapi.h>
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace Mercury::os {

Process::~Process() {
#if !defined(__EMSCRIPTEN__)
  Kill();
  if (reader_.joinable()) reader_.join();
  std::lock_guard lock(state_mutex_);
#if defined(_WIN32)
  if (read_pipe_) {
    CloseHandle(read_pipe_);
    read_pipe_ = nullptr;
  }
  if (write_pipe_) {
    CloseHandle(write_pipe_);
    write_pipe_ = nullptr;
  }
  if (process_) {
    CloseHandle(process_);
    process_ = nullptr;
  }
#else
  if (read_fd_ >= 0) {
    close(read_fd_);
    read_fd_ = -1;
  }
  if (write_fd_ >= 0) {
    close(write_fd_);
    write_fd_ = -1;
  }
#endif
#endif
}

bool Process::WriteStdin(std::string_view text) {
#if defined(__EMSCRIPTEN__)
  (void)text;
  return false;
#else
  std::lock_guard lock(state_mutex_);
  if (!running_.load()) return false;
#if defined(_WIN32)
  if (!write_pipe_) return false;
  size_t offset = 0;
  while (offset < text.size()) {
    const DWORD chunk =
        static_cast<DWORD>(std::min<size_t>(text.size() - offset, 0x40000000u));
    DWORD written = 0;
    if (!WriteFile(write_pipe_, text.data() + offset, chunk, &written,
                   nullptr) ||
        written == 0) {
      return false;
    }
    offset += static_cast<size_t>(written);
  }
  return true;
#else
  if (write_fd_ < 0) return false;
  size_t offset = 0;
  while (offset < text.size()) {
    const ssize_t written =
        write(write_fd_, text.data() + offset, text.size() - offset);
    if (written > 0) {
      offset += static_cast<size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) continue;
    return false;
  }
  return true;
#endif
#endif
}

void Process::CloseStdin() {
#if !defined(__EMSCRIPTEN__)
  std::lock_guard lock(state_mutex_);
#if defined(_WIN32)
  if (write_pipe_) {
    CloseHandle(write_pipe_);
    write_pipe_ = nullptr;
  }
#else
  if (write_fd_ >= 0) {
    close(write_fd_);
    write_fd_ = -1;
  }
#endif
#endif
}

bool Process::Wait(int timeout_ms) {
#if defined(__EMSCRIPTEN__)
  (void)timeout_ms;
  return true;
#else
  if (!running_.load()) return true;
  if (timeout_ms < 0) {
    Reap(true);
    return !running_.load();
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (running_.load()) {
    Reap(false);
    if (!running_.load()) return true;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
#endif
}

void Process::Append(const char* data, size_t size) {
  std::lock_guard lock(mutex_);
  for (size_t i = 0; i < size; i++) {
    // Drop new output once the buffer is full. The cap also bounds a child
    // that writes an endless line without a newline.
    if (buffered_bytes_ >= kMaxBufferedOutputBytes) return;
    char c = data[i];
    if (c == '\n') {
      if (!partial_line_.empty() && partial_line_.back() == '\r') {
        partial_line_.pop_back();
        buffered_bytes_--;
      }
      lines_.push_back(std::move(partial_line_));
      partial_line_.clear();
    } else {
      partial_line_.push_back(c);
      buffered_bytes_++;
    }
  }
}

std::vector<std::string> Process::TakeOutput() {
  std::lock_guard lock(mutex_);
  std::vector<std::string> out;
  out.swap(lines_);
  // Only the unfinished line remains buffered after the swap.
  buffered_bytes_ = partial_line_.size();
  // Once the child is gone, a last line without '\n' is complete too.
  if (!running_.load() && !partial_line_.empty() && !reader_.joinable()) {
    out.push_back(std::move(partial_line_));
    partial_line_.clear();
    buffered_bytes_ = 0;
  }
  return out;
}

std::optional<int> Process::GetExitCode() {
  IsRunning();
  std::lock_guard lock(state_mutex_);
  return exit_code_;
}

#if defined(__EMSCRIPTEN__)

bool Process::Start(const std::vector<std::string>& /*args*/,
                    const std::filesystem::path& /*working_dir*/,
                    std::string* error,
                    const std::vector<std::string>& /*environment*/,
                    bool /*close_stdin*/) {
  if (error) *error = "subprocesses are not supported on WebAssembly";
  return false;
}
void Process::ReadLoop() {}
void Process::Reap(bool /*block*/) {}
bool Process::IsRunning() { return false; }
void Process::Kill() {}
bool LaunchDetached(const std::vector<std::string>& /*args*/,
                    std::string* error,
                    const std::vector<std::string>& /*environment*/) {
  if (error) *error = "subprocesses are not supported on WebAssembly";
  return false;
}
bool OpenWithDefaultApp(const std::filesystem::path& /*path*/) { return false; }

#else  // !__EMSCRIPTEN__

namespace {

std::vector<std::string> MergeEnvironmentEntries(
    const std::vector<std::string>& overrides) {
  std::vector<std::string> keys;
  keys.reserve(overrides.size());
  for (const auto& entry : overrides) {
    const auto equal = entry.find('=');
    if (equal != std::string::npos) {
      keys.push_back(entry.substr(0, equal));
    } else if (!entry.empty()) {
      keys.push_back(entry);
    }
  }
  std::vector<std::string> merged;
#if defined(_WIN32)
  if (LPCH raw = GetEnvironmentStringsA()) {
    for (const char* p = raw; *p; p += std::strlen(p) + 1) {
      const std::string entry(p);
      const std::string key = entry.substr(0, entry.find('='));
      if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
        merged.push_back(entry);
      }
    }
    FreeEnvironmentStringsA(raw);
  }
#else
  for (char** item = environ; *item; ++item) {
    const std::string entry(*item);
    const std::string key = entry.substr(0, entry.find('='));
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      merged.push_back(entry);
    }
  }
#endif
  for (const auto& entry : overrides) {
    if (entry.find('=') != std::string::npos) merged.push_back(entry);
  }
  return merged;
}

#if defined(_WIN32)
std::string BuildWin32EnvironmentBlock(
    const std::vector<std::string>& overrides) {
  std::string block;
  for (const auto& entry : MergeEnvironmentEntries(overrides)) {
    block.append(entry);
    block.push_back('\0');
  }
  block.push_back('\0');
  return block;
}
#else
char** BuildPosixEnvironment(const std::vector<std::string>& overrides,
                             std::vector<std::string>& storage,
                             std::vector<char*>& pointers) {
  if (overrides.empty()) return environ;
  storage = MergeEnvironmentEntries(overrides);
  pointers.reserve(storage.size() + 1);
  for (auto& entry : storage) pointers.push_back(entry.data());
  pointers.push_back(nullptr);
  return pointers.data();
}
#endif

}  // namespace

#if defined(_WIN32)

namespace {
std::string QuoteArgument(const std::string& arg) {
  if (!arg.empty() && arg.find_first_of(" \t\"") == std::string::npos) {
    return arg;
  }
  std::string out = "\"";
  size_t backslashes = 0;
  for (char c : arg) {
    if (c == '\\') {
      backslashes++;
    } else if (c == '"') {
      out.append(backslashes * 2 + 1, '\\');
      backslashes = 0;
    } else {
      backslashes = 0;
    }
    out.push_back(c);
  }
  out.append(backslashes, '\\');
  return out + "\"";
}
}  // namespace

bool Process::Start(const std::vector<std::string>& args,
                    const std::filesystem::path& working_dir,
                    std::string* error,
                    const std::vector<std::string>& environment,
                    bool close_stdin) {
  if (running_.load() || args.empty()) return false;
  if (reader_.joinable()) reader_.join();
  SECURITY_ATTRIBUTES security = {sizeof(security), nullptr, TRUE};
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &security, 0)) {
    if (error) *error = "CreatePipe failed";
    return false;
  }
  SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
  // The child's stdin: either NUL (when non-interactive) or a pipe whose
  // write end is kept by the parent.
  HANDLE stdin_read = nullptr;
  HANDLE stdin_write = nullptr;
  if (close_stdin) {
    stdin_read =
        CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (stdin_read == INVALID_HANDLE_VALUE) {
      CloseHandle(read_pipe);
      CloseHandle(write_pipe);
      if (error) *error = "CreateFileA(NUL) failed";
      return false;
    }
  } else {
    if (!CreatePipe(&stdin_read, &stdin_write, &security, 0)) {
      CloseHandle(read_pipe);
      CloseHandle(write_pipe);
      if (error) *error = "CreatePipe failed";
      return false;
    }
    SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
  }

  std::string command_line;
  for (const auto& arg : args) {
    if (!command_line.empty()) command_line += ' ';
    command_line += QuoteArgument(arg);
  }

  std::string environment_block;
  void* environment_pointer = nullptr;
  if (!environment.empty()) {
    environment_block = BuildWin32EnvironmentBlock(environment);
    environment_pointer = environment_block.data();
  }

  STARTUPINFOA startup = {sizeof(startup)};
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = write_pipe;
  startup.hStdError = write_pipe;
  startup.hStdInput = stdin_read;
  PROCESS_INFORMATION info = {};
  const std::string dir = working_dir.string();
  const BOOL ok =
      CreateProcessA(nullptr, command_line.data(), nullptr, nullptr, TRUE,
                     CREATE_NO_WINDOW, environment_pointer,
                     dir.empty() ? nullptr : dir.c_str(), &startup, &info);
  CloseHandle(write_pipe);
  CloseHandle(stdin_read);
  if (!ok) {
    CloseHandle(read_pipe);
    if (stdin_write) CloseHandle(stdin_write);
    if (error) *error = "could not start " + args[0];
    return false;
  }
  CloseHandle(info.hThread);
  {
    std::lock_guard lock(state_mutex_);
    process_ = info.hProcess;
    read_pipe_ = read_pipe;
    write_pipe_ = stdin_write;
    stop_reading_.store(false);
    reader_done_.store(false);
    running_.store(true);
    exit_code_.reset();
  }
  reader_ = std::thread([this] { ReadLoop(); });
  return true;
}

void Process::ReadLoop() {
  char buffer[4096];
  DWORD read = 0;
  while (true) {
    if (stop_reading_.load()) {
      DWORD avail = 0;
      if (!PeekNamedPipe(read_pipe_, nullptr, 0, nullptr, &avail, nullptr) ||
          avail == 0) {
        break;
      }
    }
    if (!ReadFile(read_pipe_, buffer, sizeof(buffer), &read, nullptr) ||
        read == 0) {
      break;
    }
    Append(buffer, read);
  }
  reader_done_.store(true);
}

void Process::Reap(bool block) {
  void* proc = nullptr;
  void* read_p = nullptr;
  {
    std::lock_guard lock(state_mutex_);
    if (!running_.load() || !process_) return;
    proc = process_;
    read_p = read_pipe_;
  }
  if (WaitForSingleObject(proc, block ? INFINITE : 0) != WAIT_OBJECT_0) {
    return;
  }
  DWORD code = 0;
  GetExitCodeProcess(proc, &code);
  {
    std::lock_guard lock(state_mutex_);
    if (process_ != proc) return;
    exit_code_ = static_cast<int>(code);
    running_.store(false);
    stop_reading_.store(true);
    process_ = nullptr;
  }
  if (reader_.joinable()) {
    // Allow a brief grace period for normal pipe EOF draining; if a background
    // grandchild inherited stdout/stderr, cancel the blocked ReadFile so the
    // UI thread never hangs.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(25);
    while (!reader_done_.load() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!reader_done_.load() && read_p) {
      CancelIoEx(read_p, nullptr);
    }
    reader_.join();
  }
  CloseHandle(proc);
  std::lock_guard lock(state_mutex_);
  if (write_pipe_) {
    CloseHandle(write_pipe_);
    write_pipe_ = nullptr;
  }
  if (read_pipe_) {
    CloseHandle(read_pipe_);
    read_pipe_ = nullptr;
  }
}

bool Process::IsRunning() {
  Reap(false);
  return running_.load();
}

void Process::Kill() {
  void* proc = nullptr;
  {
    std::lock_guard lock(state_mutex_);
    if (!running_.load() || !process_) return;
    proc = process_;
  }
  TerminateProcess(proc, 1);
  Reap(true);
}

bool LaunchDetached(const std::vector<std::string>& args, std::string* error,
                    const std::vector<std::string>& environment) {
  if (args.empty()) return false;
  std::string command_line;
  for (const auto& arg : args) {
    if (!command_line.empty()) command_line += ' ';
    command_line += QuoteArgument(arg);
  }
  std::string env_block;
  void* env_ptr = nullptr;
  if (!environment.empty()) {
    env_block = BuildWin32EnvironmentBlock(environment);
    env_ptr = env_block.data();
  }
  STARTUPINFOA startup = {sizeof(startup)};
  PROCESS_INFORMATION info = {};
  if (!CreateProcessA(nullptr, command_line.data(), nullptr, nullptr, FALSE,
                      DETACHED_PROCESS, env_ptr, nullptr, &startup, &info)) {
    if (error) *error = "could not start " + args[0];
    return false;
  }
  CloseHandle(info.hThread);
  CloseHandle(info.hProcess);
  return true;
}

bool OpenWithDefaultApp(const std::filesystem::path& path) {
  auto result = ShellExecuteW(nullptr, L"open", path.wstring().c_str(), nullptr,
                              nullptr, SW_SHOWNORMAL);
  return reinterpret_cast<intptr_t>(result) > 32;
}

#else  // POSIX

bool Process::Start(const std::vector<std::string>& args,
                    const std::filesystem::path& working_dir,
                    std::string* error,
                    const std::vector<std::string>& environment,
                    bool close_stdin) {
  if (running_.load() || args.empty()) return false;
  if (reader_.joinable()) reader_.join();
  int fds[2];
  if (pipe(fds) != 0) {
    if (error) *error = std::string("pipe: ") + std::strerror(errno);
    return false;
  }
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  int input_fds[2] = {-1, -1};
  if (!close_stdin) {
    if (pipe(input_fds) != 0) {
      close(fds[0]);
      close(fds[1]);
      if (error) *error = std::string("pipe: ") + std::strerror(errno);
      return false;
    }
    // The child keeps the read end as stdin; the parent writes to input_fds[1]
    // and must not leak it into the child. Ignore SIGPIPE in the parent so a
    // child exiting early turns write() into EPIPE instead of killing us.
    fcntl(input_fds[1], F_SETFD, FD_CLOEXEC);
#if defined(F_SETNOSIGPIPE)
    fcntl(input_fds[1], F_SETNOSIGPIPE, 1);
#endif
    static std::once_flag ignore_sigpipe;
    std::call_once(ignore_sigpipe, [] { signal(SIGPIPE, SIG_IGN); });
  }

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
  posix_spawn_file_actions_addclose(&actions, fds[0]);
  posix_spawn_file_actions_addclose(&actions, fds[1]);
  if (close_stdin) {
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                     O_RDONLY, 0);
  } else {
    posix_spawn_file_actions_adddup2(&actions, input_fds[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, input_fds[0]);
    posix_spawn_file_actions_addclose(&actions, input_fds[1]);
  }
#if (defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 29)) || \
    defined(__APPLE__)
  if (!working_dir.empty()) {
    posix_spawn_file_actions_addchdir_np(&actions, working_dir.c_str());
  }
#else
  if (!working_dir.empty()) {
    posix_spawn_file_actions_destroy(&actions);
    close(fds[0]);
    close(fds[1]);
    if (input_fds[0] >= 0) close(input_fds[0]);
    if (input_fds[1] >= 0) close(input_fds[1]);
    if (error) *error = "working_dir is not supported on this platform";
    return false;
  }
#endif

  // Own process group, so Kill() also stops whatever the child starts
  // (a build tool and the programs it starts). Restore default SIGPIPE in the
  // child so it still exits normally on broken pipes.
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  sigset_t default_signals;
  sigemptyset(&default_signals);
  sigaddset(&default_signals, SIGPIPE);
  posix_spawnattr_setsigdefault(&attributes, &default_signals);
  posix_spawnattr_setflags(&attributes,
                           POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
  posix_spawnattr_setpgroup(&attributes, 0);

  std::vector<char*> argv;
  for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  // Merge the inherited environment with the caller's overrides. Nothing in
  // the parent process is modified, so only this child sees them.
  std::vector<std::string> environment_storage;
  std::vector<char*> environment_pointers;
  char** child_environment = BuildPosixEnvironment(
      environment, environment_storage, environment_pointers);

  pid_t pid = -1;
  const int result = posix_spawnp(&pid, argv[0], &actions, &attributes,
                                  argv.data(), child_environment);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  close(fds[1]);
  if (input_fds[0] >= 0) close(input_fds[0]);
  if (result != 0) {
    close(fds[0]);
    if (input_fds[1] >= 0) close(input_fds[1]);
    if (error)
      *error = "could not start " + args[0] + ": " + std::strerror(result);
    return false;
  }

  {
    std::lock_guard lock(state_mutex_);
    pid_ = pid;
    read_fd_ = fds[0];
    write_fd_ = input_fds[1];
    stop_reading_.store(false);
    reader_done_.store(false);
    running_.store(true);
    exit_code_.reset();
  }
  reader_ = std::thread([this] { ReadLoop(); });
  return true;
}

void Process::ReadLoop() {
  char buffer[4096];
  std::optional<std::chrono::steady_clock::time_point> stop_deadline;
  while (true) {
    const bool stopping = stop_reading_.load();
    if (stopping) {
      if (!stop_deadline) {
        stop_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
      } else if (std::chrono::steady_clock::now() >= *stop_deadline) {
        break;
      }
    }
    struct pollfd pfd{};
    pfd.fd = read_fd_;
    pfd.events = POLLIN;
    const int ready = poll(&pfd, 1, stopping ? 0 : 20);
    if (ready > 0) {
      if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = read(read_fd_, buffer, sizeof(buffer));
        if (n > 0) {
          Append(buffer, static_cast<size_t>(n));
          continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
      }
      if (pfd.revents & POLLNVAL) break;
    } else if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    } else if (stopping) {
      // Child exited and no buffered data remains in the pipe (e.g. a
      // background grandchild kept stdout/stderr open). Stop waiting so
      // Reap() never freezes the UI thread.
      break;
    }
  }
  reader_done_.store(true);
}

void Process::Reap(bool block) {
  pid_t pid = -1;
  {
    std::lock_guard lock(state_mutex_);
    if (!running_.load() || pid_ <= 0) return;
    pid = pid_;
  }
  int status = 0;
  pid_t done = waitpid(pid, &status, block ? 0 : WNOHANG);
  if (done != pid) return;
  int code = -1;
  if (WIFEXITED(status)) {
    code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    code = 128 + WTERMSIG(status);
  }
  {
    std::lock_guard lock(state_mutex_);
    if (pid_ != pid) return;
    exit_code_ = code;
    running_.store(false);
    stop_reading_.store(true);
    pid_ = -1;
  }
  // Drain remaining pipe data and join ReadLoop without hanging forever if a
  // detached grandchild kept stdout/stderr inherited.
  if (reader_.joinable()) reader_.join();
  std::lock_guard lock(state_mutex_);
  if (read_fd_ >= 0) {
    close(read_fd_);
    read_fd_ = -1;
  }
  if (write_fd_ >= 0) {
    close(write_fd_);
    write_fd_ = -1;
  }
}

bool Process::IsRunning() {
  Reap(false);
  return running_.load();
}

void Process::Kill() {
  pid_t pid = -1;
  {
    std::lock_guard lock(state_mutex_);
    if (!running_.load() || pid_ <= 0) return;
    pid = pid_;
  }
  kill(-pid, SIGTERM);
  // Give it a moment to exit cleanly, then force it.
  for (int i = 0; i < 50 && running_.load(); i++) {
    Reap(false);
    if (running_.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  if (running_.load()) {
    std::lock_guard lock(state_mutex_);
    pid = pid_;
    if (pid > 0) kill(-pid, SIGKILL);
  }
  if (running_.load()) Reap(true);
}

bool LaunchDetached(const std::vector<std::string>& args, std::string* error,
                    const std::vector<std::string>& environment) {
  if (args.empty()) return false;
  std::vector<char*> argv;
  for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  std::vector<std::string> env_storage;
  std::vector<char*> env_ptrs;
  char** child_env = BuildPosixEnvironment(environment, env_storage, env_ptrs);

  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  // A new session, so closing the editor's terminal does not end it.
#if defined(POSIX_SPAWN_SETSID)
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
#else
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  posix_spawnattr_setpgroup(&attributes, 0);
#endif
  pid_t pid = -1;
  const int result =
      posix_spawnp(&pid, argv[0], nullptr, &attributes, argv.data(), child_env);
  posix_spawnattr_destroy(&attributes);
  if (result != 0) {
    if (error)
      *error = "could not start " + args[0] + ": " + std::strerror(result);
    return false;
  }
  // Reap it whenever it exits so it does not linger as a zombie.
  std::thread([pid] {
    int status = 0;
    waitpid(pid, &status, 0);
  }).detach();
  return true;
}

bool OpenWithDefaultApp(const std::filesystem::path& path) {
  std::error_code ec;
  const std::filesystem::path abs_path = std::filesystem::absolute(path, ec);
  const std::string target = ec ? path.string() : abs_path.string();
#if defined(__APPLE__)
  return LaunchDetached({"open", target});
#else
  return LaunchDetached({"xdg-open", target});
#endif
}

#endif  // _WIN32 / POSIX
#endif  // !__EMSCRIPTEN__

bool IsOnPath(const std::string& program) {
  namespace fs = std::filesystem;
  const char* path = std::getenv("PATH");
  if (!path) return false;
#if defined(_WIN32)
  const char separator = ';';
  const std::string suffix = ".exe";
#else
  const char separator = ':';
  const std::string suffix;
#endif
  std::string_view rest(path);
  while (!rest.empty()) {
    auto end = rest.find(separator);
    fs::path dir(rest.substr(0, end));
    std::error_code ec;
    const fs::path candidate = dir / (program + suffix);
    if (!dir.empty() && fs::is_regular_file(candidate, ec)) {
#if defined(_WIN32)
      return true;
#elif defined(__EMSCRIPTEN__)
      return false;
#else
      if (::access(candidate.c_str(), X_OK) == 0) return true;
#endif
    }
    if (end == std::string_view::npos) break;
    rest.remove_prefix(end + 1);
  }
  return false;
}

}  // namespace Mercury::os
