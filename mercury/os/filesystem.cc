// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "filesystem.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <mutex>
#include <new>
#include <random>
#include <set>
#include <shared_mutex>
#include <system_error>

#include "pack/mpack.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace Mercury::os {

namespace {

struct MountPoint {
  std::string prefix;  // normalized, generic, ends with '/'
  std::shared_ptr<const mpack::Reader> pack;
  std::string entry_prefix;
};

std::shared_mutex g_mounts_mutex;
std::vector<MountPoint> g_mounts;

// A whole-file read turns the size in the file header into one allocation, so
// refuse absurd sizes instead of letting them reach std::bad_alloc.
constexpr uint64_t kMaxWholeFileSize = 2ull * 1024 * 1024 * 1024;

std::string Normalize(const fs::path& path) {
  return path.lexically_normal().generic_string();
}

// The pack and entry serving `path`, if any.
struct Packed {
  std::shared_ptr<const mpack::Reader> pack;
  std::string entry;
};

std::optional<Packed> FindPacked(const fs::path& path) {
  std::shared_lock lock(g_mounts_mutex);
  if (g_mounts.empty()) return std::nullopt;
  const std::string key = Normalize(path);
  for (auto it = g_mounts.rbegin(); it != g_mounts.rend(); ++it) {
    if (!key.starts_with(it->prefix)) continue;
    std::string entry = it->entry_prefix + key.substr(it->prefix.size());
    if (it->pack->Contains(entry)) return Packed{it->pack, std::move(entry)};
  }
  return std::nullopt;
}

}  // namespace

void Mount(const fs::path& prefix, std::shared_ptr<const mpack::Reader> pack,
           std::string entry_prefix) {
  std::string normalized = Normalize(prefix);
  if (!normalized.ends_with('/')) normalized += '/';
  std::unique_lock lock(g_mounts_mutex);
  g_mounts.push_back(
      {std::move(normalized), std::move(pack), std::move(entry_prefix)});
}

void UnmountAll() {
  std::unique_lock lock(g_mounts_mutex);
  g_mounts.clear();
}

bool HasMounts() {
  std::shared_lock lock(g_mounts_mutex);
  return !g_mounts.empty();
}

std::optional<std::vector<uint8_t>> ReadBytes(const fs::path& path) {
  if (auto packed = FindPacked(path)) return packed->pack->Read(packed->entry);
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return std::nullopt;
  const auto size = static_cast<std::streamoff>(file.tellg());
  if (size < 0) return std::nullopt;
  if (static_cast<uint64_t>(size) > kMaxWholeFileSize) return std::nullopt;
  // Callers include FFI boundaries that must not see an exception, and a big
  // file on a small machine is an ordinary failure to read.
  try {
    std::vector<uint8_t> data(static_cast<size_t>(size));
    file.seekg(0);
    if (size > 0 && !file.read(reinterpret_cast<char*>(data.data()), size)) {
      return std::nullopt;
    }
    return data;
  } catch (const std::bad_alloc&) {
    return std::nullopt;
  }
}

std::optional<std::string> ReadText(const fs::path& path) {
  auto bytes = ReadBytes(path);
  if (!bytes) return std::nullopt;
  return std::string(bytes->begin(), bytes->end());
}

namespace {

#if defined(_WIN32)
using FileHandle = int;
constexpr FileHandle kInvalidFile = -1;

FileHandle OpenExclusive(const fs::path& path) {
  return _wopen(path.c_str(),
                _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                _S_IREAD | _S_IWRITE);
}
bool WriteAll(FileHandle file, std::string_view data) {
  size_t written = 0;
  while (written < data.size()) {
    const auto chunk = static_cast<unsigned>(
        std::min<size_t>(data.size() - written, UINT_MAX));
    const int result = _write(file, data.data() + written, chunk);
    if (result <= 0) return false;
    written += static_cast<size_t>(result);
  }
  return true;
}
bool CloseFile(FileHandle file) { return _close(file) == 0; }
#else
using FileHandle = int;
constexpr FileHandle kInvalidFile = -1;

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

FileHandle OpenExclusive(const fs::path& path) {
  // 0666 is reduced by the process umask, matching the permissions a normal
  // save produced before writes were made atomic.
  return ::open(path.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
}
bool WriteAll(FileHandle file, std::string_view data) {
  size_t written = 0;
  while (written < data.size()) {
    const ssize_t result =
        ::write(file, data.data() + written, data.size() - written);
    if (result < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (result == 0) return false;
    written += static_cast<size_t>(result);
  }
  return true;
}
bool CloseFile(FileHandle file) { return ::close(file) == 0; }
#endif

}  // namespace

bool WriteFileAtomic(const fs::path& path, std::string_view data) {
  // An empty path is what Project::Resolve returns for a path that leaves the
  // project; never turn it into a file in the working directory.
  if (path.empty() || !path.has_filename()) return false;
  std::error_code ec;
  if (path.has_parent_path()) {
    fs::create_directories(path.parent_path(), ec);
  }
  // A predictable "<path>.tmp" let a symlink planted in the project redirect
  // the write. Use a random name and O_EXCL|O_NOFOLLOW so nothing that exists
  // can be opened.
  static std::atomic<uint64_t> counter{0};
  std::random_device random;
  const uint64_t nonce = (static_cast<uint64_t>(random()) << 32) ^ random();
  fs::path temp;
  FileHandle file = kInvalidFile;
  for (int attempt = 0; attempt < 16 && file == kInvalidFile; attempt++) {
    temp = path;
    temp += std::format(".{}.{}.tmp", nonce, counter.fetch_add(1));
    file = OpenExclusive(temp);
  }
  if (file == kInvalidFile) return false;
  const bool written = WriteAll(file, data);
  const bool closed = CloseFile(file);
  if (!written || !closed) {
    fs::remove(temp, ec);
    return false;
  }
  fs::rename(temp, path, ec);
  if (ec) {
    fs::remove(temp, ec);
    return false;
  }
  return true;
}

bool CopyFileAtomic(const fs::path& source, const fs::path& dest,
                    std::error_code& ec) {
  ec.clear();
  if (source.empty() || dest.empty() || !dest.has_filename()) {
    ec = std::make_error_code(std::errc::invalid_argument);
    return false;
  }
  const fs::file_status src_st = fs::symlink_status(source, ec);
  if (ec || !fs::is_regular_file(src_st)) {
    if (!ec) ec = std::make_error_code(std::errc::invalid_argument);
    return false;
  }
  if (dest.has_parent_path()) {
    fs::create_directories(dest.parent_path(), ec);
    if (ec) return false;
  }
  std::ifstream in(source, std::ios::binary);
  if (!in) {
    ec = std::make_error_code(std::errc::no_such_file_or_directory);
    return false;
  }
  static std::atomic<uint64_t> counter{0};
  std::random_device random;
  const uint64_t nonce = (static_cast<uint64_t>(random()) << 32) ^ random();
  fs::path temp;
  FileHandle out = kInvalidFile;
  for (int attempt = 0; attempt < 16 && out == kInvalidFile; attempt++) {
    temp = dest;
    temp += std::format(".{}.{}.tmp", nonce, counter.fetch_add(1));
    out = OpenExclusive(temp);
  }
  if (out == kInvalidFile) {
    ec = std::make_error_code(std::errc::permission_denied);
    return false;
  }
  std::vector<char> buffer(64 * 1024);
  bool ok = true;
  while (ok && in) {
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize got = in.gcount();
    if (got > 0 && !WriteAll(out, std::string_view(buffer.data(),
                                                   static_cast<size_t>(got)))) {
      ok = false;
    }
  }
  if (!in.eof() && in.fail()) ok = false;
  const bool closed = CloseFile(out);
  if (!ok || !closed) {
    std::error_code rm_ec;
    fs::remove(temp, rm_ec);
    ec = std::make_error_code(std::errc::io_error);
    return false;
  }
  // Preserve source permissions (e.g. executable bits) on the temp file before
  // moving it into place, never touching any pre-existing symlink target.
  std::error_code perm_ec;
  fs::permissions(temp, src_st.permissions(), fs::perm_options::replace,
                  perm_ec);
  fs::rename(temp, dest, ec);
  if (ec) {
    std::error_code rm_ec;
    fs::remove(temp, rm_ec);
    return false;
  }
  return true;
}

bool IsPathContainedIn(const fs::path& candidate, const fs::path& root) {
  if (candidate.empty() || root.empty()) return false;
  const std::string cand_str = candidate.string();
  if (cand_str.find('\0') != std::string::npos) return false;

  const fs::path norm_root = root.lexically_normal();
  fs::path norm_cand = candidate;
  if (!norm_cand.is_absolute()) norm_cand = norm_root / norm_cand;
  norm_cand = norm_cand.lexically_normal();

  // For packed virtual entries (which may not exist on disk), check lexical
  // containment directly against the normalized root.
  if (IsPacked(norm_cand)) {
    const fs::path rel = norm_cand.lexically_relative(norm_root);
    return !rel.empty() && *rel.begin() != "..";
  }

  std::error_code ec;
  const fs::path real_root = fs::weakly_canonical(norm_root, ec);
  if (ec) return false;
  const fs::path real_cand = fs::weakly_canonical(norm_cand, ec);
  if (ec) return false;
  const fs::path rel_real = real_cand.lexically_relative(real_root);
  if (rel_real.empty() || *rel_real.begin() == "..") return false;

  fs::path rel_from_root = norm_cand.lexically_relative(norm_root);
  if (rel_from_root.empty() || *rel_from_root.begin() == "..") {
    rel_from_root = norm_cand.lexically_relative(real_root);
  }
  if (rel_from_root.empty() || *rel_from_root.begin() == "..") return false;

  fs::path cur = real_root;
  for (const fs::path& part : rel_from_root) {
    if (part.empty() || part == ".") continue;
    cur /= part;
    const fs::file_status st = fs::symlink_status(cur, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return false;
    if (st.type() != fs::file_type::not_found && fs::is_symlink(st)) {
      return false;
    }
  }
  return true;
}

bool Exists(const fs::path& path) {
  if (FindPacked(path)) return true;
  std::error_code ec;
  return fs::exists(path, ec);
}

bool IsPacked(const fs::path& path) { return FindPacked(path).has_value(); }

std::vector<std::string> ListDirectory(const fs::path& dir) {
  std::vector<std::string> names;
  std::set<std::string> seen;
  auto add = [&](std::string name) {
    if (seen.insert(name).second) names.push_back(std::move(name));
  };
  std::string key = Normalize(dir);
  if (key == ".") key.clear();
  if (!key.empty() && !key.ends_with('/')) key += '/';
  {
    std::shared_lock lock(g_mounts_mutex);
    for (auto it = g_mounts.rbegin(); it != g_mounts.rend(); ++it) {
      if (!key.starts_with(it->prefix)) continue;
      const std::string folder =
          it->entry_prefix + key.substr(it->prefix.size());
      for (const mpack::Entry& entry : it->pack->GetEntries()) {
        if (!entry.path.starts_with(folder)) continue;
        std::string rest = entry.path.substr(folder.size());
        if (!rest.empty() && rest.find('/') == std::string::npos)
          add(std::move(rest));
      }
    }
  }
  std::error_code ec;
  for (const auto& entry :
       fs::directory_iterator(dir.empty() ? fs::path(".") : dir, ec)) {
    if (entry.is_regular_file(ec)) add(entry.path().filename().string());
  }
  return names;
}

std::vector<std::string> ListFilesRecursive(const fs::path& dir) {
  std::set<std::string> files;
  std::string key = Normalize(dir);
  if (key == ".") key.clear();
  if (!key.empty() && !key.ends_with('/')) key += '/';
  {
    std::shared_lock lock(g_mounts_mutex);
    for (auto it = g_mounts.rbegin(); it != g_mounts.rend(); ++it) {
      if (!key.starts_with(it->prefix)) continue;
      const std::string folder =
          it->entry_prefix + key.substr(it->prefix.size());
      for (const mpack::Entry& entry : it->pack->GetEntries()) {
        if (entry.path.starts_with(folder))
          files.insert(entry.path.substr(folder.size()));
      }
    }
  }
  std::error_code ec;
  const fs::path root = dir.empty() ? fs::path(".") : dir;
  for (auto it = fs::recursive_directory_iterator(
           root, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) break;
    if (it->is_regular_file(ec))
      files.insert(it->path().lexically_relative(root).generic_string());
  }
  return {files.begin(), files.end()};
}

fs::path CacheDir() {
#if defined(__EMSCRIPTEN__)
  return {};
#else
  const fs::path dir = [] {
    fs::path base;
    if (const char* custom = std::getenv("MERCURY_CACHE_DIR");
        custom && *custom) {
      return fs::path(custom);
    }
#if defined(_WIN32)
    if (const char* local = std::getenv("LOCALAPPDATA"))
      base = fs::path(local) / "Mercury";
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"))
      base = fs::path(home) / "Library" / "Caches";
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
      base = xdg;
    } else if (const char* home = std::getenv("HOME")) {
      base = fs::path(home) / ".cache";
    }
#endif
    return base.empty() ? base : base / "mercury";
  }();
  if (!dir.empty()) {
    std::error_code ec;
    fs::create_directories(dir, ec);
  }
  return dir;
#endif
}

std::string SanitizeAppScope(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char ch : raw) {
    const bool allowed = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                         (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' ||
                         ch == '_';
    if (allowed) {
      out.push_back(static_cast<char>(ch));
    } else if (ch == ' ') {
      if (!out.empty() && out.back() != '-' && out.back() != '_') {
        out.push_back('-');
      }
    } else {
      out.push_back('_');
    }
  }
  while (!out.empty() &&
         (out.front() == '.' || out.front() == '-' || out.front() == '_')) {
    out.erase(out.begin());
  }
  while (!out.empty() && (out.back() == '.' || out.back() == '-' ||
                          out.back() == '_' || out.back() == ' ')) {
    out.pop_back();
  }
  if (out.empty() || out == "." || out == "..") return "mercury-game";

  // Avoid Windows reserved device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9).
  std::string upper;
  for (unsigned char ch : out) {
    if (ch == '.') break;
    upper.push_back(static_cast<char>(std::toupper(ch)));
  }
  const bool is_com_or_lpt =
      upper.size() == 4 &&
      (upper.starts_with("COM") || upper.starts_with("LPT")) &&
      upper[3] >= '1' && upper[3] <= '9';
  if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL" ||
      is_com_or_lpt) {
    return "mercury-" + out;
  }
  return out;
}

fs::path UserDataDir(std::string_view app_scope) {
  if (const char* custom = std::getenv("MERCURY_USER_DATA_DIR");
      custom && *custom) {
    return fs::path(custom);
  }
  const std::string scope = SanitizeAppScope(app_scope);
#if defined(__EMSCRIPTEN__)
  return fs::path("/user") / scope;
#else
  fs::path base;
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata) {
    base = fs::path(appdata);
  } else if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
    base = fs::path(local);
  }
#elif defined(__APPLE__)
  if (const char* home = std::getenv("HOME"); home && *home) {
    base = fs::path(home) / "Library" / "Application Support";
  }
#else
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
    base = fs::path(xdg);
  } else if (const char* home = std::getenv("HOME"); home && *home) {
    base = fs::path(home) / ".local" / "share";
  }
#endif
  return base.empty() ? fs::path() : base / scope;
#endif
}

fs::path UserPath(const fs::path& path) { return path; }

fs::path ExecutableDir() {
  std::error_code ec;
#if defined(__EMSCRIPTEN__)
  return fs::path("/");
#elif defined(_WIN32)
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(),
                                          static_cast<DWORD>(buffer.size()));
    if (size == 0) return fs::current_path(ec);
    if (size < buffer.size()) {
      buffer.resize(size);
      break;
    }
    buffer.resize(buffer.size() * 2);
  }
  return fs::path(buffer).parent_path();
#elif defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
    return fs::current_path(ec);
  }
  return fs::weakly_canonical(fs::path(buffer.c_str()), ec).parent_path();
#else
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  if (ec) return fs::current_path(ec);
  return exe.parent_path();
#endif
}

fs::path BundleResourcesDir() {
#if !defined(__APPLE__)
  return {};
#else
  const fs::path exe_dir = ExecutableDir();
  if (exe_dir.filename() != "MacOS" ||
      exe_dir.parent_path().filename() != "Contents") {
    return {};
  }
  const fs::path app = exe_dir.parent_path().parent_path();
  if (app.extension() != ".app") return {};
  const fs::path resources = app / "Contents" / "Resources";
  std::error_code ec;
  return fs::is_directory(resources, ec) ? resources : fs::path();
#endif
}

namespace {

// The first candidate that exists; the last one is returned even when it does
// not, so a development build keeps using its compile-time path.
fs::path FirstExistingDir(const std::vector<fs::path>& candidates) {
  std::error_code ec;
  for (const fs::path& path : candidates) {
    if (!path.empty() && fs::is_directory(path, ec)) return path;
  }
  return candidates.empty() ? fs::path() : candidates.back();
}

// Candidates in preference order: a packaged editor keeps its own copy of the
// engine resources so it works without the checkout, so prefer them to a
// compile-time path that may not exist on the player's machine.
std::vector<fs::path> ResourceCandidates(const char* folder,
                                         const fs::path& compiled) {
  std::vector<fs::path> candidates;
  if (!HasMounts()) {
    if (std::string_view(folder) == "materials") {
      if (const char* env = std::getenv("MERCURY_MATERIAL_PATH"); env && *env) {
        candidates.push_back(fs::path(env));
      }
    } else if (std::string_view(folder) == "ui") {
      if (const char* env = std::getenv("MERCURY_UI_RESOURCE_PATH");
          env && *env) {
        candidates.push_back(fs::path(env));
      }
    }
    if (const char* sdk = std::getenv("MERCURY_SDK"); sdk && *sdk) {
      candidates.push_back(fs::path(sdk) / folder);
      candidates.push_back(fs::path(sdk).parent_path() / folder);
    }
  }
  const fs::path resources = BundleResourcesDir();
  if (!resources.empty()) candidates.push_back(resources / folder);
  const fs::path exe_dir = ExecutableDir();
  if (!exe_dir.empty()) {
    candidates.push_back(exe_dir / folder);
    candidates.push_back(exe_dir / "Resources" / folder);
  }
  candidates.push_back(compiled);
  return candidates;
}

}  // namespace

fs::path EngineUiResourceDir() {
#ifdef MERCURY_UI_RESOURCE_PATH
  const fs::path compiled(MERCURY_UI_RESOURCE_PATH);
#else
  const fs::path compiled("mercury/ui/resources");
#endif
  return FirstExistingDir(ResourceCandidates("ui", compiled));
}

fs::path EngineMaterialDir() {
#ifdef MERCURY_MATERIAL_PATH
  const fs::path compiled(MERCURY_MATERIAL_PATH);
#else
  const fs::path compiled("materials");
#endif
  return FirstExistingDir(ResourceCandidates("materials", compiled));
}

namespace {

std::vector<fs::path> WebBuildRoots() {
  std::vector<fs::path> roots;
  std::error_code ec;
#ifdef MERCURY_BUILD_DIR
  const fs::path build_dir(MERCURY_BUILD_DIR);
  if (!build_dir.empty()) {
    const fs::path parent = build_dir.parent_path();
    roots.push_back(parent / "web-release");
    roots.push_back(parent / "web-debug");
  }
#endif
#ifdef MERCURY_ENGINE_DIR
  const fs::path engine_dir(MERCURY_ENGINE_DIR);
  if (!engine_dir.empty()) {
    roots.push_back(engine_dir / "build" / "web-release");
    roots.push_back(engine_dir / "build" / "web-debug");
  }
#endif
  return roots;
}

}  // namespace

fs::path EngineWebMaterialDir() {
#ifdef MERCURY_BUILD_DIR
  const fs::path compiled = fs::path(MERCURY_BUILD_DIR) / "materials_web";
#else
  const fs::path compiled("materials_web");
#endif
  std::vector<fs::path> candidates =
      ResourceCandidates("materials_web", compiled);
  for (const fs::path& root : WebBuildRoots()) {
    candidates.push_back(root / "materials");
  }
  return FirstExistingDir(candidates);
}

fs::path EngineWebTemplateDir() {
#ifdef MERCURY_ENGINE_DIR
  const fs::path compiled = fs::path(MERCURY_ENGINE_DIR) / "mercury" / "web";
#else
  const fs::path compiled("mercury/web");
#endif
  return FirstExistingDir(ResourceCandidates("web", compiled));
}

fs::path EngineWebPlayerDir() {
  std::error_code ec;
  const fs::path resources = BundleResourcesDir();
  if (!resources.empty() &&
      fs::is_regular_file(resources / "web-player" / "mercury_player.wasm",
                          ec)) {
    return resources / "web-player";
  }
  const fs::path exe_dir = ExecutableDir();
  if (!exe_dir.empty() &&
      fs::is_regular_file(exe_dir / "web-player" / "mercury_player.wasm", ec)) {
    return exe_dir / "web-player";
  }
  for (const fs::path& root : WebBuildRoots()) {
    const fs::path bin = root / "bin";
    if (fs::is_regular_file(bin / "mercury_player.js", ec) &&
        fs::is_regular_file(bin / "mercury_player.wasm", ec)) {
      return bin;
    }
  }
  return {};
}

fs::path EngineWebSdkCmakeDir() {
  std::error_code ec;
  const fs::path resources = BundleResourcesDir();
  if (!resources.empty() &&
      fs::is_regular_file(
          resources / "sdk-web" / "cmake" / "MercuryConfig.cmake", ec)) {
    return resources / "sdk-web" / "cmake";
  }
  const fs::path exe_dir = ExecutableDir();
  if (!exe_dir.empty() &&
      fs::is_regular_file(exe_dir / "sdk-web" / "cmake" / "MercuryConfig.cmake",
                          ec)) {
    return exe_dir / "sdk-web" / "cmake";
  }
  for (const fs::path& root : WebBuildRoots()) {
    const fs::path installed = root / "sdk-install" / "sdk" / "cmake";
    if (fs::is_regular_file(installed / "MercuryConfig.cmake", ec)) {
      return installed;
    }
    const fs::path dev_sdk = root / "dev-sdk";
    if (fs::is_regular_file(dev_sdk / "MercuryConfig.cmake", ec)) {
      return dev_sdk;
    }
  }
  return {};
}

namespace {

bool IsSdkRoot(const fs::path& root) {
  std::error_code ec;
  return fs::is_directory(root / "include" / "mercury", ec) &&
         fs::is_directory(root / "cmake", ec);
}

// An SDK found outside the .app is used to compile project code, so it must
// not be something another account can change: accept only a directory owned
// by this user (or root) with no group/other write permission. The check is
// on the directory entries themselves, so a symlink planted at either path is
// refused rather than followed.
bool IsTrustedSdkPath(const fs::path& path) {
#if defined(_WIN32)
  // Windows has no uid/mode in stat; the packaged SDK lives under Program
  // Files, and checks there need ACL inspection.
  std::error_code ec;
  return fs::is_directory(path, ec);
#else
  struct stat info{};
  if (lstat(path.c_str(), &info) != 0) return false;
  if (!S_ISDIR(info.st_mode)) return false;
  if (info.st_uid != getuid() && info.st_uid != 0) return false;
  if ((info.st_mode & (S_IWGRP | S_IWOTH)) != 0) return false;
  return true;
#endif
}

bool IsTrustedSdkRoot(const fs::path& root) {
  return IsTrustedSdkPath(root) && IsTrustedSdkPath(root / "cmake");
}

EngineSdkPaths InstalledSdkPaths(const fs::path& root) {
  EngineSdkPaths paths;
  paths.root = root;
  paths.include_dirs = {root / "include" / "mercury",
                        root / "include" / "editor", root / "include"};
  std::error_code ec;
  if (fs::is_directory(root / "include-glfw", ec) && !ec) {
    paths.include_dirs.push_back(root / "include-glfw");
  }
  paths.cmake_dir = root / "cmake";
  paths.lib_dir = root / "lib";
  return paths;
}

EngineSdkPaths DevelopmentSdkPaths(const fs::path& engine_dir,
                                   const fs::path& build_dir) {
  EngineSdkPaths paths;
  if (engine_dir.empty()) return paths;
  paths.root = engine_dir;
  paths.include_dirs = {engine_dir / "mercury", engine_dir / "editor",
                        engine_dir / "third_party"};
  if (!build_dir.empty()) {
    paths.include_dirs.push_back(build_dir / "generated");
    paths.include_dirs.push_back(build_dir / "generated" / "mercury");
  }
  paths.cmake_dir = engine_dir / "cmake";
  if (!build_dir.empty()) {
    // A configured development tree writes a package for project builds.
    std::error_code ec;
    const fs::path dev_cmake = build_dir / "dev-sdk";
    if (fs::is_regular_file(dev_cmake / "MercuryConfig.cmake", ec)) {
      paths.cmake_dir = dev_cmake;
    }
  }
  paths.lib_dir = build_dir.empty() ? fs::path() : build_dir / "lib";
  paths.build_dir = build_dir;
  paths.development = true;
  return paths;
}

}  // namespace

EngineSdkPaths MakeEngineSdkPaths(const fs::path& exe_dir,
                                  const fs::path& bundle_resources,
                                  const fs::path& engine_dir,
                                  const fs::path& build_dir) {
  std::vector<fs::path> candidates;
  if (!bundle_resources.empty()) candidates.push_back(bundle_resources / "sdk");
  if (!exe_dir.empty()) {
    candidates.push_back(exe_dir / "sdk");
    candidates.push_back(exe_dir.parent_path() / "sdk");
  }
  for (const fs::path& candidate : candidates) {
    if (!IsSdkRoot(candidate) || !IsTrustedSdkRoot(candidate)) continue;
    EngineSdkPaths paths = InstalledSdkPaths(candidate);
    // An SDK tree staged next to a development editor must not hide the build
    // tree the editor itself was built in; Play and Build Game still need it.
    if (!build_dir.empty() && fs::is_directory(build_dir)) {
      paths.build_dir = build_dir;
    }
    return paths;
  }
  return DevelopmentSdkPaths(engine_dir, build_dir);
}

EngineSdkPaths EngineSdkDir() {
  fs::path engine_dir;
  fs::path build_dir;
#ifdef MERCURY_ENGINE_DIR
  engine_dir = MERCURY_ENGINE_DIR;
#endif
#ifdef MERCURY_BUILD_DIR
  build_dir = MERCURY_BUILD_DIR;
#endif
  return MakeEngineSdkPaths(ExecutableDir(), BundleResourcesDir(), engine_dir,
                            build_dir);
}

void UseBundledVulkanDriver() {
#if defined(__APPLE__)
  if (std::getenv("VK_DRIVER_FILES") || std::getenv("VK_ICD_FILENAMES")) return;
  const fs::path resources = BundleResourcesDir();
  std::error_code ec;
  // Inside a .app the manifest is in Resources; a game folder written by the
  // editor's Build Game has one next to the executable.
  fs::path icd = resources.empty()
                     ? fs::path()
                     : resources / "vulkan" / "icd.d" / "MoltenVK_icd.json";
  if (icd.empty() || !fs::exists(icd, ec)) {
    icd = ExecutableDir() / "vulkan" / "icd.d" / "MoltenVK_icd.json";
  }
  if (!fs::exists(icd, ec)) return;
  // Both are read by the loader: newer versions prefer VK_DRIVER_FILES,
  // older ones only know VK_ICD_FILENAMES.
  setenv("VK_DRIVER_FILES", icd.c_str(), 1);
  setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
#endif
}

namespace {

bool FilesHaveSameBytes(const fs::path& a, const fs::path& b) {
  std::ifstream fa(a, std::ios::binary);
  std::ifstream fb(b, std::ios::binary);
  if (!fa || !fb) return false;
  constexpr size_t kChunk = 64 * 1024;
  std::vector<char> buf_a(kChunk);
  std::vector<char> buf_b(kChunk);
  while (fa && fb) {
    fa.read(buf_a.data(), static_cast<std::streamsize>(buf_a.size()));
    fb.read(buf_b.data(), static_cast<std::streamsize>(buf_b.size()));
    const std::streamsize got_a = fa.gcount();
    const std::streamsize got_b = fb.gcount();
    if (got_a != got_b) return false;
    if (got_a > 0 && std::memcmp(buf_a.data(), buf_b.data(),
                                 static_cast<size_t>(got_a)) != 0) {
      return false;
    }
  }
  return fa.eof() && fb.eof() && !fa.bad() && !fb.bad();
}

}  // namespace

fs::path CopyFileWithoutOverwriting(const fs::path& source,
                                    const fs::path& dest_dir,
                                    std::error_code& ec) {
  ec.clear();
  const fs::path name = source.filename();
  if (name.empty() || name == "." || name == "..") {
    ec = std::make_error_code(std::errc::invalid_argument);
    return {};
  }
  const fs::file_status src_st = fs::symlink_status(source, ec);
  if (ec || !fs::is_regular_file(src_st)) {
    if (!ec) ec = std::make_error_code(std::errc::invalid_argument);
    return {};
  }
  const std::uintmax_t source_size = fs::file_size(source, ec);
  if (ec) return {};
  std::ifstream in(source, std::ios::binary);
  if (!in) {
    ec = std::make_error_code(std::errc::no_such_file_or_directory);
    return {};
  }
  std::vector<char> buffer(64 * 1024);
  constexpr int kMaxAttempts = 1000;
  for (int attempt = 0; attempt < kMaxAttempts; attempt++) {
    // Built with path operations: a name that is not ANSI-representable (CJK on
    // Windows) would throw if it went through std::string.
    fs::path candidate = dest_dir / name;
    if (attempt > 0) {
      fs::path renamed = name.stem();
      renamed += " (" + std::to_string(attempt) + ")";
      renamed += name.extension();
      candidate = dest_dir / renamed;
    }
    // symlink_status looks at the entry itself, so a dangling link counts.
    std::error_code status_ec;
    const auto status = fs::symlink_status(candidate, status_ec);
    if (status.type() == fs::file_type::regular) {
      // The same file dropped again: keep using the copy that is there.
      std::error_code size_ec;
      if (fs::file_size(candidate, size_ec) == source_size && !size_ec &&
          FilesHaveSameBytes(candidate, source)) {
        return candidate;
      }
      continue;
    }
    if (status.type() != fs::file_type::not_found) continue;
    // O_EXCL | O_NOFOLLOW: fails if anything, including a link that appeared
    // since the check above, is already there. (copy_file does not promise
    // that: libc++ opens the destination without O_EXCL.)
    const FileHandle file = OpenExclusive(candidate);
    if (file == kInvalidFile) {
      if (errno == EEXIST || errno == ELOOP) continue;
      ec = std::error_code(errno, std::generic_category());
      return {};
    }
    in.clear();
    in.seekg(0, std::ios::beg);
    bool written = !in.fail();
    while (written && in) {
      in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const std::streamsize got = in.gcount();
      if (got > 0 &&
          !WriteAll(file, std::string_view(buffer.data(),
                                           static_cast<size_t>(got)))) {
        written = false;
      }
    }
    if (!in.eof() && in.fail()) written = false;
    const bool closed = CloseFile(file);
    if (!written || !closed) {
      std::error_code remove_ec;
      fs::remove(candidate, remove_ec);
      ec = std::make_error_code(std::errc::io_error);
      return {};
    }
    return candidate;
  }
  ec = std::make_error_code(std::errc::file_exists);
  return {};
}

namespace {

constexpr std::string_view kEditorBuildMarker = ".mercury-build";

fs::path EnsureRealDirectory(const fs::path& dir, const char* what,
                             std::string* error) {
  std::error_code ec;
  fs::file_status status = fs::symlink_status(dir, ec);
  if (status.type() == fs::file_type::not_found) {
    ec.clear();
    fs::create_directories(dir, ec);
    if (ec) {
      if (error) {
        *error = "could not create " + dir.string() + ": " + ec.message();
      }
      return {};
    }
    status = fs::symlink_status(dir, ec);
  }
  if (ec || fs::is_symlink(status) || !fs::is_directory(status)) {
    if (error) {
      *error = dir.string() + " is not a real " + what +
               " (it is a symlink or not a directory)";
    }
    return {};
  }
  return dir;
}

}  // namespace

fs::path EnsureProjectCacheDir(const fs::path& project_root,
                               std::string* error) {
  if (project_root.empty()) {
    if (error) *error = "the project has no root folder";
    return {};
  }
  return EnsureRealDirectory(project_root / ".mercury", "project cache folder",
                             error);
}

fs::path EnsureProjectCacheSubdir(const fs::path& cache_dir,
                                  std::string_view name, std::string* error) {
  if (name.empty() || name == "." || name == ".." ||
      name.find('/') != std::string_view::npos ||
      name.find('\\') != std::string_view::npos) {
    if (error) *error = "invalid cache folder name";
    return {};
  }
  if (cache_dir.empty()) {
    if (error) *error = "the project cache folder is unavailable";
    return {};
  }
  return EnsureRealDirectory(cache_dir / std::string(name), "cache folder",
                             error);
}

bool IsEditorProjectBuildDir(const fs::path& dir) {
  std::error_code ec;
  const fs::file_status status =
      fs::symlink_status(dir / kEditorBuildMarker, ec);
  return !ec && fs::is_regular_file(status);
}

fs::path EnsureProjectContentDir(const fs::path& project_root,
                                 std::string_view name, std::string* error) {
  if (name.empty() || name == "." || name == ".." ||
      name.find('/') != std::string_view::npos ||
      name.find('\\') != std::string_view::npos) {
    if (error) *error = "invalid project folder name";
    return {};
  }
  const fs::path dir = EnsureRealDirectory(project_root / std::string(name),
                                           "content folder", error);
  if (dir.empty()) return {};

  // The folder itself is not a symlink; also prove the resolved path is
  // under the project root (a symlinked root is fine, escaping is not).
  std::error_code ec;
  const fs::path real_root = fs::weakly_canonical(project_root, ec);
  if (ec) {
    if (error) *error = "could not resolve " + project_root.string();
    return {};
  }
  const fs::path real_dir = fs::weakly_canonical(dir, ec);
  if (ec) {
    if (error) *error = "could not resolve " + dir.string();
    return {};
  }
  const fs::path relative = real_dir.lexically_relative(real_root);
  if (relative.empty() || relative == "." ||
      (!relative.empty() && *relative.begin() == "..")) {
    if (error) {
      *error = dir.string() + " resolves outside the project folder";
    }
    return {};
  }
  return dir;
}

fs::path EnsureProjectBuildDir(const fs::path& project_root,
                               std::string_view config, std::string* error) {
  if (config.empty() || config == "." || config == ".." ||
      config.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
          std::string_view::npos) {
    if (error) *error = "invalid build configuration";
    return {};
  }
  const fs::path cache = EnsureProjectCacheDir(project_root, error);
  if (cache.empty()) return {};
  const fs::path build = EnsureProjectCacheSubdir(cache, "build", error);
  if (build.empty()) return {};

  const fs::path dir = build / std::string(config);
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(dir, ec);
  if (status.type() != fs::file_type::not_found) {
    if (ec || fs::is_symlink(status) || !fs::is_directory(status)) {
      if (error) {
        *error = dir.string() + " is a symlink or not a directory; remove it";
      }
      return {};
    }
    if (!IsEditorProjectBuildDir(dir)) {
      if (error) {
        *error = dir.string() +
                 " contains build output that this editor did not create; "
                 "remove it before building";
      }
      return {};
    }
    return dir;
  }

  fs::create_directories(dir, ec);
  if (ec) {
    if (error) {
      *error = "could not create " + dir.string() + ": " + ec.message();
    }
    return {};
  }
  const fs::path marker = dir / kEditorBuildMarker;
  if (!WriteFileAtomic(
          marker,
          "Generated by the Mercury Editor. This folder may be deleted.\n")) {
    if (error) *error = "could not write " + marker.string();
    return {};
  }
  return dir;
}

fs::path EnsureProjectCmakeDir(const fs::path& project_root,
                               std::string* error) {
  const fs::path cache = EnsureProjectCacheDir(project_root, error);
  if (cache.empty()) return {};
  return EnsureProjectCacheSubdir(cache, "cmake", error);
}

}  // namespace Mercury::os
