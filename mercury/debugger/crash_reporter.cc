// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "crash_reporter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "debugger/profiler.h"
#include "debugger/sentry_reporting.h"
#include "os/filesystem.h"

#if defined(_WIN32)
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace Mercury::CrashReporter {

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxBreadcrumbs = 32;
constexpr size_t kBreadcrumbLen = 256;
constexpr size_t kMaxStackFrames = 64;

// Pre-allocated static state read by the async-signal-safe crash handler.
struct StaticCrashState {
  std::atomic<bool> installed{false};
  std::atomic<bool> handling{false};
  std::array<char, 64> app_name{};
  std::array<char, 64> version{};
  std::array<char, 256> project{};
  std::array<char, 256> map{};
  std::array<char, 512> crash_dir{};

  std::mutex crumb_mutex;
  std::array<std::array<char, kBreadcrumbLen>, kMaxBreadcrumbs> crumbs{};
  std::atomic<uint32_t> crumb_count{0};
};

StaticCrashState& GetCrashState() {
  static StaticCrashState s;
  return s;
}

void CopyFixed(char* dst, size_t cap, std::string_view src) {
  if (cap == 0) return;
  const size_t n = std::min(src.size(), cap - 1);
  if (n > 0) std::memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

const char* PlatformName() {
#if defined(__APPLE__)
  return "macOS";
#elif defined(_WIN32)
  return "Windows";
#elif defined(__linux__)
  return "Linux";
#else
  return "Unknown";
#endif
}

const char* ArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#else
  return "unknown";
#endif
}

std::string CurrentTimestampSlug() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#if defined(_WIN32)
  localtime_s(&tm_buf, &tt);
#else
  localtime_r(&tt, &tm_buf);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm_buf);
  return buf;
}

std::string CurrentIsoTimestamp() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#if defined(_WIN32)
  localtime_s(&tm_buf, &tt);
#else
  localtime_r(&tt, &tm_buf);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
  return buf;
}

fs::path ResolveCrashDir() {
  fs::path base;
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA"); appdata && appdata[0]) {
    base = fs::path(appdata) / "Mercury";
  } else {
    base = fs::temp_directory_path() / "Mercury";
  }
#else
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0]) {
    base = fs::path(xdg) / "mercury";
  } else if (const char* home = std::getenv("HOME"); home && home[0]) {
    base = fs::path(home) / ".config" / "mercury";
  } else {
    base = fs::temp_directory_path() / "mercury";
  }
#endif
  return base / "crashes";
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)

void WriteStrFd(int fd, const char* s) {
  if (fd < 0 || !s) return;
  size_t len = 0;
  while (s[len] != '\0') ++len;
  if (len > 0) {
    (void)::write(fd, s, len);
  }
}

void WriteHexFd(int fd, uintptr_t val) {
  char buf[20];
  buf[0] = '0';
  buf[1] = 'x';
  static constexpr char kHex[] = "0123456789abcdef";
  for (int i = 0; i < 16; ++i) {
    buf[2 + i] = kHex[(val >> ((15 - i) * 4)) & 0xF];
  }
  buf[18] = '\0';
  WriteStrFd(fd, buf);
}

void WriteUIntFd(int fd, uint64_t val) {
  char buf[24];
  int i = 23;
  buf[i] = '\0';
  if (val == 0) {
    buf[--i] = '0';
  } else {
    while (val > 0 && i > 0) {
      buf[--i] = static_cast<char>('0' + (val % 10));
      val /= 10;
    }
  }
  WriteStrFd(fd, buf + i);
}

const char* SignalName(int sig) {
  switch (sig) {
    case SIGSEGV:
      return "SIGSEGV (Segmentation fault)";
    case SIGABRT:
      return "SIGABRT (Abort)";
    case SIGBUS:
      return "SIGBUS (Bus error)";
    case SIGFPE:
      return "SIGFPE (Floating-point exception)";
    case SIGILL:
      return "SIGILL (Illegal instruction)";
    default:
      return "Unknown signal";
  }
}

void PosixSignalHandler(int sig, siginfo_t* info, void* /*ucontext*/) {
  auto& s = GetCrashState();
  if (s.handling.exchange(true)) {
    _exit(128 + sig);
  }

  // Build filename into stack buffer: <crash_dir>/crash_<pid>_<sig>.txt
  char path_buf[640];
  size_t pos = 0;
  auto append = [&](const char* str) {
    while (*str && pos + 1 < sizeof(path_buf)) path_buf[pos++] = *str++;
    path_buf[pos] = '\0';
  };
  append(s.crash_dir.data());
  append("/crash_");
  char pid_buf[24];
  {
    uint64_t v = static_cast<uint64_t>(::getpid());
    int i = 23;
    pid_buf[i] = '\0';
    do {
      pid_buf[--i] = static_cast<char>('0' + (v % 10));
      v /= 10;
    } while (v > 0 && i > 0);
    append(pid_buf + i);
  }
  append("_sig");
  {
    int v = sig > 0 ? sig : 0;
    char sbuf[16];
    int i = 15;
    sbuf[i] = '\0';
    do {
      sbuf[--i] = static_cast<char>('0' + (v % 10));
      v /= 10;
    } while (v > 0 && i > 0);
    append(sbuf + i);
  }
  append(".txt");

  const int fd = ::open(path_buf, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    WriteStrFd(fd, "Mercury Crash Report\n");
    WriteStrFd(fd, "====================\n");
    WriteStrFd(fd, "Application: ");
    WriteStrFd(fd, s.app_name.data());
    WriteStrFd(fd, " ");
    WriteStrFd(fd, s.version.data());
    WriteStrFd(fd, "\nPlatform: ");
    WriteStrFd(fd, PlatformName());
    WriteStrFd(fd, " (");
    WriteStrFd(fd, ArchName());
    WriteStrFd(fd, ")\nReason: ");
    WriteStrFd(fd, SignalName(sig));
    WriteStrFd(fd, "\nSignal: ");
    WriteUIntFd(fd, static_cast<uint64_t>(sig));
    if (info && info->si_addr) {
      WriteStrFd(fd, "  FaultAddress: ");
      WriteHexFd(fd, reinterpret_cast<uintptr_t>(info->si_addr));
    }
    WriteStrFd(fd, "\nProject: ");
    WriteStrFd(fd, s.project[0] ? s.project.data() : "(none)");
    WriteStrFd(fd, "\nMap: ");
    WriteStrFd(fd, s.map[0] ? s.map.data() : "(none)");
    WriteStrFd(fd, "\nProfilerScope: ");
    const char* bc = Profiler::CurrentBreadcrumb();
    WriteStrFd(fd, (bc && bc[0]) ? bc : "(idle)");
    WriteStrFd(fd, "\n\nRecent Breadcrumbs:\n");
    const uint32_t total = s.crumb_count.load(std::memory_order_relaxed);
    const uint32_t count = std::min<uint32_t>(total, kMaxBreadcrumbs);
    const uint32_t start =
        total > kMaxBreadcrumbs ? (total - kMaxBreadcrumbs) : 0;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& line = s.crumbs[(start + i) % kMaxBreadcrumbs];
      if (line[0]) {
        WriteStrFd(fd, "  - ");
        WriteStrFd(fd, line.data());
        WriteStrFd(fd, "\n");
      }
    }
    WriteStrFd(fd, "\nStack Trace:\n");
    void* frames[kMaxStackFrames];
    const int nframes = ::backtrace(frames, static_cast<int>(kMaxStackFrames));
    if (nframes > 0) {
      ::backtrace_symbols_fd(frames, nframes, fd);
    }
    ::close(fd);
  }

  // Unblock and re-raise with default handler so OS / debugger sees the real
  // signal.
  sigset_t unblock;
  sigemptyset(&unblock);
  sigaddset(&unblock, sig);
  ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
  std::signal(sig, SIG_DFL);
  std::raise(sig);
  _exit(128 + sig);
}

#endif

void TerminateHandler() {
  // Prevent PosixSignalHandler(SIGABRT) from writing a duplicate local crash
  // report when std::abort() runs below.
  GetCrashState().handling.store(true, std::memory_order_release);

  std::string detail = "unhandled C++ exception or std::terminate()";
  if (auto ex = std::current_exception()) {
    try {
      std::rethrow_exception(ex);
    } catch (const std::exception& e) {
      detail = std::string("std::exception: ") + e.what();
    } catch (...) {
      detail = "unknown non-std::exception";
    }
  }
  WriteReport("std::terminate", detail);
  if (Sentry::CaptureError("std::terminate", detail)) {
    Sentry::EndSessionCrashed();
    Sentry::Flush(Sentry::kDefaultFlushTimeoutMs);
    // Avoid duplicate SIGABRT crash event from Sentry's inproc signal handler.
    Sentry::SuppressNextSignalCrash();
  }
  std::abort();
}

}  // namespace

fs::path CrashDirectory() { return ResolveCrashDir(); }

void Install(std::string_view app_name, std::string_view version) {
  auto& s = GetCrashState();
  CopyFixed(s.app_name.data(), s.app_name.size(), app_name);
  CopyFixed(s.version.data(), s.version.size(), version);

  const fs::path dir = ResolveCrashDir();
  std::error_code ec;
  fs::create_directories(dir, ec);
  CopyFixed(s.crash_dir.data(), s.crash_dir.size(), dir.string());

  if (s.installed.exchange(true)) return;

  std::set_terminate(&TerminateHandler);

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
  static std::vector<char> alt_stack(64 * 1024);
  stack_t ss{};
  ss.ss_sp = alt_stack.data();
  ss.ss_size = alt_stack.size();
  ss.ss_flags = 0;
  (void)::sigaltstack(&ss, nullptr);

  struct sigaction sa{};
  sa.sa_sigaction = &PosixSignalHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
  for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) {
    ::sigaction(sig, &sa, nullptr);
  }
#endif
}

void SetContext(std::string_view project_name, std::string_view map_path) {
  auto& s = GetCrashState();
  CopyFixed(s.project.data(), s.project.size(), project_name);
  CopyFixed(s.map.data(), s.map.size(), map_path);
  Sentry::SetTag("project", project_name.empty() ? "(none)" : project_name);
  // Only report res:// paths or bare filenames to Sentry (never full OS paths).
  std::string safe_map = "(none)";
  if (!map_path.empty()) {
    if (map_path.starts_with("res://")) {
      safe_map = std::string(map_path);
    } else {
      safe_map = fs::path(map_path).filename().string();
      if (safe_map.empty()) safe_map = "(local)";
    }
  }
  Sentry::SetTag("map", safe_map);
}

void RecordBreadcrumb(std::string_view message) {
  auto& s = GetCrashState();
  {
    std::lock_guard lock(s.crumb_mutex);
    const uint32_t idx = s.crumb_count.fetch_add(1, std::memory_order_relaxed);
    auto& slot = s.crumbs[idx % kMaxBreadcrumbs];
    CopyFixed(slot.data(), slot.size(), message);
  }
  if (Sentry::IsInitialized() && Sentry::CrashReportsEnabled()) {
    Sentry::AddBreadcrumb("mercury", message);
  }
}

fs::path WriteReport(std::string_view reason, std::string_view detail) {
  auto& s = GetCrashState();
  const fs::path dir = ResolveCrashDir();
  std::error_code ec;
  fs::create_directories(dir, ec);

  static std::atomic<uint32_t> seq{0};
  const fs::path path =
      dir / std::format("crash_{}_{}.txt", CurrentTimestampSlug(), ++seq);

  std::ostringstream out;
  out << "Mercury Crash Report\n";
  out << "====================\n";
  out << "Timestamp: " << CurrentIsoTimestamp() << "\n";
  out << "Application: " << (s.app_name[0] ? s.app_name.data() : "mercury")
      << " " << (s.version[0] ? s.version.data() : "") << "\n";
  out << "Platform: " << PlatformName() << " (" << ArchName() << ")\n";
  out << "Reason: " << reason << "\n";
  if (!detail.empty()) out << "Detail: " << detail << "\n";
  out << "Project: " << (s.project[0] ? s.project.data() : "(none)") << "\n";
  out << "Map: " << (s.map[0] ? s.map.data() : "(none)") << "\n";
  const char* bc = Profiler::CurrentBreadcrumb();
  out << "ProfilerScope: " << ((bc && bc[0]) ? bc : "(idle)") << "\n";

  out << "\nRecent Breadcrumbs:\n";
  {
    std::lock_guard lock(s.crumb_mutex);
    const uint32_t total = s.crumb_count.load(std::memory_order_relaxed);
    const uint32_t count = std::min<uint32_t>(total, kMaxBreadcrumbs);
    const uint32_t start =
        total > kMaxBreadcrumbs ? (total - kMaxBreadcrumbs) : 0;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& line = s.crumbs[(start + i) % kMaxBreadcrumbs];
      if (line[0]) out << "  - " << line.data() << "\n";
    }
  }

  out << "\nStack Trace:\n";
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
  void* frames[kMaxStackFrames];
  const int nframes = ::backtrace(frames, static_cast<int>(kMaxStackFrames));
  if (nframes > 0) {
    char** syms = ::backtrace_symbols(frames, nframes);
    if (syms) {
      for (int i = 0; i < nframes; ++i) out << "  " << syms[i] << "\n";
      std::free(syms);
    }
  }
#elif defined(_WIN32)
  void* frames[kMaxStackFrames];
  USHORT nframes = CaptureStackBackTrace(0, kMaxStackFrames, frames, nullptr);
  for (USHORT i = 0; i < nframes; ++i) {
    out << "  frame[" << i << "] = " << frames[i] << "\n";
  }
#endif

  os::WriteFileAtomic(path, out.str());
  return path;
}

std::vector<ReportInfo> ListReports(size_t max_count) {
  std::vector<ReportInfo> result;
  const fs::path dir = ResolveCrashDir();
  std::error_code ec;
  if (!fs::exists(dir, ec)) return result;

  const fs::path marker = dir / ".last_seen";
  fs::file_time_type last_seen{};
  bool has_marker = false;
  if (fs::exists(marker, ec)) {
    last_seen = fs::last_write_time(marker, ec);
    has_marker = !ec;
  }

  struct Entry {
    fs::path path;
    fs::file_time_type mtime;
  };
  std::vector<Entry> entries;
  for (const auto& de : fs::directory_iterator(dir, ec)) {
    if (!de.is_regular_file(ec)) continue;
    const auto name = de.path().filename().string();
    if (!name.starts_with("crash_") || !name.ends_with(".txt")) continue;
    entries.push_back({de.path(), de.last_write_time(ec)});
  }
  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.mtime > b.mtime; });

  for (size_t i = 0; i < entries.size() && i < max_count; ++i) {
    ReportInfo info;
    info.path = entries[i].path;
    info.filename = entries[i].path.filename().string();
    info.unread = !has_marker || (entries[i].mtime > last_seen);
    if (auto txt = os::ReadText(entries[i].path)) {
      info.full_text = std::move(*txt);
      std::istringstream iss(info.full_text);
      std::string line;
      while (std::getline(iss, line)) {
        if (line.starts_with("Timestamp: ")) {
          info.timestamp = line.substr(11);
        } else if (line.starts_with("Reason: ")) {
          info.reason = line.substr(8);
        }
      }
    }
    result.push_back(std::move(info));
  }
  return result;
}

bool HasUnreadReports() {
  const fs::path dir = ResolveCrashDir();
  std::error_code ec;
  if (!fs::exists(dir, ec)) return false;

  const fs::path marker = dir / ".last_seen";
  fs::file_time_type last_seen{};
  bool has_marker = false;
  if (fs::exists(marker, ec)) {
    last_seen = fs::last_write_time(marker, ec);
    has_marker = !ec;
  }

  for (const auto& de : fs::directory_iterator(dir, ec)) {
    std::error_code item_ec;
    if (!de.is_regular_file(item_ec) || item_ec) continue;
    const auto name = de.path().filename().string();
    if (!name.starts_with("crash_") || !name.ends_with(".txt")) continue;
    if (!has_marker) return true;
    const auto mtime = de.last_write_time(item_ec);
    if (!item_ec && mtime > last_seen) return true;
  }
  return false;
}

void MarkAllRead() {
  const fs::path dir = ResolveCrashDir();
  std::error_code ec;
  fs::create_directories(dir, ec);
  os::WriteFileAtomic(dir / ".last_seen", CurrentIsoTimestamp() + "\n");
}

void ClearReports() {
  const fs::path dir = ResolveCrashDir();
  std::error_code ec;
  if (!fs::exists(dir, ec)) return;
  for (const auto& de : fs::directory_iterator(dir, ec)) {
    const auto name = de.path().filename().string();
    if (name.starts_with("crash_") && name.ends_with(".txt")) {
      fs::remove(de.path(), ec);
    }
  }
}

}  // namespace Mercury::CrashReporter
