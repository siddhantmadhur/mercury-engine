// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "storage/local_storage_backend.h"

#include <algorithm>
#include <cctype>
#include <system_error>

#include "os/filesystem.h"

namespace Mercury {

namespace {

bool IsAtomicTempFilename(std::string_view name) {
  if (!name.ends_with(".tmp")) return false;
  const std::string_view stem = name.substr(0, name.size() - 4);
  const size_t second_dot = stem.rfind('.');
  if (second_dot == std::string_view::npos || second_dot == 0) return false;
  const std::string_view counter = stem.substr(second_dot + 1);
  const size_t first_dot = stem.rfind('.', second_dot - 1);
  if (first_dot == std::string_view::npos) return false;
  const std::string_view nonce =
      stem.substr(first_dot + 1, second_dot - first_dot - 1);
  if (counter.empty() || nonce.empty()) return false;
  auto all_digits = [](std::string_view s) {
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return std::isdigit(c) != 0; });
  };
  return all_digits(counter) && all_digits(nonce);
}

bool IsUnderCanonicalRoot(const fs::path& real_root,
                          const fs::path& candidate) {
  const fs::path rel = candidate.lexically_relative(real_root);
  if (rel.empty()) return false;
  if (rel == ".") return true;
  return *rel.begin() != "..";
}

}  // namespace

bool LocalUserStorageBackend::Initialize(std::string_view app_scope,
                                         std::string* error) {
  fs::path root =
      explicit_root_.empty() ? os::UserDataDir(app_scope) : explicit_root_;
  if (root.empty()) {
    if (error) *error = "could not determine platform user data directory";
    return false;
  }
  std::error_code ec;
  fs::create_directories(root, ec);
  if (ec) {
    if (error) {
      *error = "could not create user data directory " + root.string() + ": " +
               ec.message();
    }
    return false;
  }
  const fs::file_status status = fs::symlink_status(root, ec);
  if (ec || fs::is_symlink(status) || !fs::is_directory(status)) {
    if (error) {
      *error =
          "user data directory " + root.string() + " is not a real directory";
    }
    return false;
  }
  const fs::path canonical = fs::weakly_canonical(root, ec);
  if (ec || canonical.empty()) {
    if (error) {
      *error = "could not resolve user data directory " + root.string();
    }
    return false;
  }
  root_ = std::move(root);
  real_root_ = canonical;
  initialized_ = true;
  return true;
}

std::optional<fs::path> LocalUserStorageBackend::GetLocalRoot() const {
  if (!initialized_) return std::nullopt;
  return root_;
}

fs::path LocalUserStorageBackend::ResolveSafePath(
    std::string_view normalized_key, bool create_parents,
    std::string* error) const {
  if (!initialized_) {
    if (error) *error = "local storage backend is not initialized";
    return {};
  }
  std::string clean_key;
  if (!NormalizeUserKey(normalized_key, &clean_key, error)) return {};

  fs::path current = root_;
  size_t pos = 0;
  while (true) {
    const size_t slash = clean_key.find('/', pos);
    if (slash == std::string::npos) break;
    const std::string segment = clean_key.substr(pos, slash - pos);
    current /= segment;

    std::error_code ec;
    const fs::file_status st = fs::symlink_status(current, ec);
    if (st.type() == fs::file_type::not_found) {
      if (!create_parents) {
        if (error) *error = "save path not found";
        return {};
      }
      ec.clear();
      if (!fs::create_directory(current, ec) && ec) {
        if (error) {
          *error = "could not create directory " + current.string() + ": " +
                   ec.message();
        }
        return {};
      }
    } else if (ec || fs::is_symlink(st) || !fs::is_directory(st)) {
      if (error) {
        *error = current.string() + " is a symlink or not a directory";
      }
      return {};
    }
    pos = slash + 1;
  }

  const fs::path target = current / clean_key.substr(pos);
  std::error_code ec;
  const fs::file_status target_status = fs::symlink_status(target, ec);
  if (target_status.type() != fs::file_type::not_found &&
      fs::is_symlink(target_status)) {
    if (error) *error = target.string() + " is a symlink";
    return {};
  }

  const fs::path canonical_parent =
      fs::weakly_canonical(target.parent_path(), ec);
  if (ec || !IsUnderCanonicalRoot(real_root_, canonical_parent)) {
    if (error) *error = "save path resolves outside user data directory";
    return {};
  }
  return target;
}

StorageResult<std::vector<uint8_t>> LocalUserStorageBackend::ReadBytes(
    std::string_view key) {
  std::string error;
  const fs::path target = ResolveSafePath(key, false, &error);
  if (target.empty()) {
    return StorageResult<std::vector<uint8_t>>::Fail(std::move(error));
  }
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(target, ec);
  if (ec || !fs::is_regular_file(st)) {
    return StorageResult<std::vector<uint8_t>>::Fail("save file not found");
  }
  auto bytes = os::ReadBytes(target);
  if (!bytes) {
    return StorageResult<std::vector<uint8_t>>::Fail(
        "could not read save file");
  }
  return StorageResult<std::vector<uint8_t>>::Ok(std::move(*bytes));
}

StorageStatus LocalUserStorageBackend::WriteBytes(
    std::string_view key, std::span<const uint8_t> data) {
  std::string error;
  const fs::path target = ResolveSafePath(key, true, &error);
  if (target.empty()) return StorageStatus::Fail(std::move(error));

  std::error_code ec;
  const fs::file_status st = fs::symlink_status(target, ec);
  if (st.type() != fs::file_type::not_found && !fs::is_regular_file(st)) {
    return StorageStatus::Fail("save target exists and is not a regular file");
  }

  const std::string_view view(reinterpret_cast<const char*>(data.data()),
                              data.size());
  if (!os::WriteFileAtomic(target, view)) {
    return StorageStatus::Fail("could not write save file");
  }
  return StorageStatus::Ok();
}

StorageStatus LocalUserStorageBackend::Remove(std::string_view key) {
  if (!initialized_) {
    return StorageStatus::Fail("local storage backend is not initialized");
  }
  std::string clean_key;
  std::string error;
  if (!NormalizeUserKey(key, &clean_key, &error)) {
    return StorageStatus::Fail(std::move(error));
  }
  // Check without failing if parent directories do not exist.
  std::error_code ec;
  fs::path current = root_;
  size_t pos = 0;
  while (true) {
    const size_t slash = clean_key.find('/', pos);
    if (slash == std::string::npos) break;
    current /= clean_key.substr(pos, slash - pos);
    const fs::file_status st = fs::symlink_status(current, ec);
    if (st.type() == fs::file_type::not_found) return StorageStatus::Ok();
    if (ec || fs::is_symlink(st) || !fs::is_directory(st)) {
      return StorageStatus::Fail("save path parent is invalid");
    }
    pos = slash + 1;
  }
  const fs::path target = current / clean_key.substr(pos);
  const fs::file_status st = fs::symlink_status(target, ec);
  if (st.type() == fs::file_type::not_found) return StorageStatus::Ok();
  if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) {
    return StorageStatus::Fail("save target is not a regular file");
  }
  if (!fs::remove(target, ec) && ec) {
    return StorageStatus::Fail("could not remove save file: " + ec.message());
  }
  return StorageStatus::Ok();
}

bool LocalUserStorageBackend::Exists(std::string_view key) {
  std::string error;
  const fs::path target = ResolveSafePath(key, false, &error);
  if (target.empty()) return false;
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(target, ec);
  return !ec && fs::is_regular_file(st);
}

StorageResult<std::vector<std::string>> LocalUserStorageBackend::ListFiles(
    std::string_view prefix) {
  if (!initialized_) {
    return StorageResult<std::vector<std::string>>::Fail(
        "local storage backend is not initialized");
  }
  std::string clean_prefix;
  std::string error;
  if (!NormalizeUserPrefix(prefix, &clean_prefix, &error)) {
    return StorageResult<std::vector<std::string>>::Fail(std::move(error));
  }

  std::vector<std::string> out;
  std::error_code ec;
  for (auto it = fs::recursive_directory_iterator(
           root_, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) break;
    const fs::file_status st = it->symlink_status(ec);
    if (ec || fs::is_symlink(st)) {
      if (it->is_directory(ec)) it.disable_recursion_pending();
      continue;
    }
    if (!fs::is_regular_file(st)) continue;
    const fs::path rel_path = it->path().lexically_relative(root_);
    if (rel_path.empty()) continue;
    const std::string filename = rel_path.filename().string();
    if (IsAtomicTempFilename(filename)) continue;

    const std::string key = rel_path.generic_string();
    if (!clean_prefix.empty() && key != clean_prefix &&
        !key.starts_with(clean_prefix + "/")) {
      continue;
    }
    out.push_back(key);
  }
  std::sort(out.begin(), out.end());
  return StorageResult<std::vector<std::string>>::Ok(std::move(out));
}

}  // namespace Mercury
