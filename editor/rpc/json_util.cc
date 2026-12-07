// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc/json_util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <format>
#include <fstream>
#include <random>
#include <sstream>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Mercury::rpc {

namespace fs = std::filesystem;

namespace {

constexpr uintmax_t kMaxJsonFileBytes = 16 * 1024 * 1024;

bool WritePrivateFileAtomic(const fs::path& path, std::string_view data,
                            std::string* error) {
  std::error_code ec;
  if (path.has_parent_path()) {
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
      if (error) *error = "could not create directory: " + ec.message();
      return false;
    }
  }
  static std::atomic<uint64_t> counter{0};
  std::random_device random;
  const uint64_t nonce = (static_cast<uint64_t>(random()) << 32) ^ random();
  fs::path temp;
  int fd = -1;
  for (int attempt = 0; attempt < 16 && fd < 0; attempt++) {
    temp = path;
    temp += std::format(".{}.{}.tmp", nonce, counter.fetch_add(1));
#if defined(_WIN32)
    fd = ::_wopen(temp.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                  _S_IREAD | _S_IWRITE);
#else
    fd = ::open(temp.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
#endif
  }
  if (fd < 0) {
    if (error) *error = "could not write " + temp.string();
    return false;
  }
  size_t written = 0;
  bool ok = true;
  while (written < data.size()) {
#if defined(_WIN32)
    const int n = ::_write(fd, data.data() + written,
                           static_cast<unsigned int>(std::min<size_t>(
                               data.size() - written, 1u << 30)));
    if (n <= 0) {
      ok = false;
      break;
    }
#else
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (n == 0) {
      ok = false;
      break;
    }
#endif
    written += static_cast<size_t>(n);
  }
#if defined(_WIN32)
  const bool closed = ::_close(fd) == 0;
#else
  const bool closed = ::close(fd) == 0;
#endif
  if (!ok || !closed) {
    if (error) *error = "could not write " + temp.string();
    fs::remove(temp, ec);
    return false;
  }
  fs::rename(temp, path, ec);
#if defined(_WIN32)
  if (ec) {
    fs::remove(path, ec);
    fs::rename(temp, path, ec);
  }
#endif
  if (ec) {
    if (error) {
      *error = "could not replace " + path.string() + ": " + ec.message();
    }
    fs::remove(temp, ec);
    return false;
  }
  return true;
}

}  // namespace

bool ParseJson(std::string_view text, nlohmann::json& out) {
  try {
    out = nlohmann::json::parse(text);
    return true;
  } catch (const nlohmann::json::parse_error&) {
    return false;
  }
}

bool ReadJsonFile(const fs::path& path, nlohmann::json& out,
                  std::string* error) {
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(path, ec);
  if (st.type() == fs::file_type::not_found) {
    out = nlohmann::json::object();
    return true;
  }
  if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) {
    if (error) *error = path.string() + " is a symlink or not a regular file";
    return false;
  }
  const uintmax_t size = fs::file_size(path, ec);
  if (ec || size > kMaxJsonFileBytes) {
    if (error) *error = "could not read " + path.string();
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (error) *error = "could not open " + path.string();
    return false;
  }
  std::stringstream buffer;
  buffer << in.rdbuf();
  if (!ParseJson(buffer.str(), out)) {
    if (error) *error = path.string() + " is not valid JSON";
    return false;
  }
  return true;
}

bool WriteJsonFile(const fs::path& path, const nlohmann::json& value,
                   std::string* error) {
  std::string dumped;
  try {
    dumped = value.dump(2) + "\n";
  } catch (const nlohmann::json::exception& e) {
    if (error) *error = e.what();
    return false;
  }
  return WritePrivateFileAtomic(path, dumped, error);
}

bool WritePrivateJsonFile(const fs::path& path, const nlohmann::json& value,
                          std::string* error) {
  return WriteJsonFile(path, value, error);
}

}  // namespace Mercury::rpc
