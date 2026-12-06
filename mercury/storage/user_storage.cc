// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "storage/user_storage.h"

#include <cctype>
#include <mutex>
#include <utility>

#include "project/project.h"
#include "storage/local_storage_backend.h"
#include "storage/web_storage_backend.h"

namespace Mercury {

namespace {

std::mutex g_storage_mutex;
std::shared_ptr<UserStorageBackend> g_storage_backend;

bool IsValidKeyChar(unsigned char ch) {
  if (ch < 0x20 || ch == 0x7F) return false;
  switch (ch) {
    case '<':
    case '>':
    case ':':
    case '"':
    case '|':
    case '?':
    case '*':
      return false;
    default:
      return true;
  }
}

bool NormalizeRelativePath(std::string_view input, bool allow_empty,
                           std::string* out, std::string* error) {
  if (input.starts_with(kUserPrefix)) {
    input.remove_prefix(kUserPrefix.size());
  }
  if (input.empty()) {
    if (allow_empty) {
      out->clear();
      return true;
    }
    if (error) *error = "storage key must not be empty";
    return false;
  }
  if (input.front() == '/' || input.front() == '\\') {
    if (error) *error = "storage key must be relative";
    return false;
  }
  if (input.size() >= 2 && std::isalpha(static_cast<unsigned char>(input[0])) &&
      input[1] == ':') {
    if (error) *error = "storage key must not contain a drive prefix";
    return false;
  }
  if (!allow_empty && (input.back() == '/' || input.back() == '\\')) {
    if (error) *error = "storage key must name a file, not a directory";
    return false;
  }
  if (allow_empty) {
    while (!input.empty() && (input.back() == '/' || input.back() == '\\')) {
      input.remove_suffix(1);
    }
    if (input.empty()) {
      out->clear();
      return true;
    }
  }

  std::string normalized;
  normalized.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    const size_t sep = input.find_first_of("/\\", i);
    const std::string_view segment = (sep == std::string_view::npos)
                                         ? input.substr(i)
                                         : input.substr(i, sep - i);
    if (segment.empty()) {
      if (error) *error = "storage key must not contain empty path segments";
      return false;
    }
    if (segment == "." || segment == "..") {
      if (error) *error = "storage key must not contain '.' or '..'";
      return false;
    }
    for (unsigned char ch : segment) {
      if (!IsValidKeyChar(ch)) {
        if (error) *error = "storage key contains an invalid character";
        return false;
      }
    }
    if (!normalized.empty()) normalized.push_back('/');
    normalized.append(segment);
    if (sep == std::string_view::npos) break;
    i = sep + 1;
  }

  *out = std::move(normalized);
  return true;
}

std::shared_ptr<UserStorageBackend> CurrentBackend() {
  std::lock_guard lock(g_storage_mutex);
  return g_storage_backend;
}

}  // namespace

bool NormalizeUserKey(std::string_view key, std::string* out_key,
                      std::string* error) {
  return NormalizeRelativePath(key, false, out_key, error);
}

bool NormalizeUserPrefix(std::string_view prefix, std::string* out_prefix,
                         std::string* error) {
  return NormalizeRelativePath(prefix, true, out_prefix, error);
}

void UserStorageBackend::ReadBytesAsync(
    std::string_view key,
    std::function<void(StorageResult<std::vector<uint8_t>>)> callback) {
  auto result = ReadBytes(key);
  if (callback) callback(std::move(result));
}

void UserStorageBackend::WriteBytesAsync(
    std::string_view key, std::vector<uint8_t> data,
    std::function<void(StorageStatus)> callback) {
  auto status = WriteBytes(key, data);
  if (callback) callback(std::move(status));
}

void UserStorageBackend::RemoveAsync(
    std::string_view key, std::function<void(StorageStatus)> callback) {
  auto status = Remove(key);
  if (callback) callback(std::move(status));
}

void UserStorageBackend::ListFilesAsync(
    std::string_view prefix,
    std::function<void(StorageResult<std::vector<std::string>>)> callback) {
  auto result = ListFiles(prefix);
  if (callback) callback(std::move(result));
}

void UserStorageBackend::FlushAsync(
    std::function<void(StorageStatus)> callback) {
  auto status = Flush();
  if (callback) callback(std::move(status));
}

bool UserStorage::SetBackend(std::shared_ptr<UserStorageBackend> backend,
                             std::string_view app_scope, std::string* error) {
  if (backend && !app_scope.empty()) {
    if (!backend->Initialize(app_scope, error)) return false;
  }
  std::shared_ptr<UserStorageBackend> previous;
  {
    std::lock_guard lock(g_storage_mutex);
    previous = std::move(g_storage_backend);
    g_storage_backend = std::move(backend);
  }
  if (previous) {
    previous->Flush();
    previous->Shutdown();
  }
  return true;
}

bool UserStorage::InitializeDefault(std::string_view app_scope,
                                    std::string* error) {
  if (HasBackend()) return true;
#if defined(__EMSCRIPTEN__)
  auto backend = std::make_shared<WebUserStorageBackend>();
#else
  auto backend = std::make_shared<LocalUserStorageBackend>();
#endif
  if (!backend->Initialize(app_scope, error)) return false;

  std::lock_guard lock(g_storage_mutex);
  if (g_storage_backend) {
    // Another thread/hook installed a backend concurrently; discard ours.
    backend->Shutdown();
    return true;
  }
  g_storage_backend = std::move(backend);
  return true;
}

std::shared_ptr<UserStorageBackend> UserStorage::GetBackend() {
  return CurrentBackend();
}

bool UserStorage::HasBackend() { return CurrentBackend() != nullptr; }

void UserStorage::Shutdown() {
  std::shared_ptr<UserStorageBackend> previous;
  {
    std::lock_guard lock(g_storage_mutex);
    previous = std::move(g_storage_backend);
  }
  if (previous) {
    previous->Flush();
    previous->Shutdown();
  }
}

void UserStorage::Tick() {
  if (auto backend = CurrentBackend()) backend->Tick();
}

bool UserStorage::IsReady() {
  auto backend = CurrentBackend();
  return backend && backend->IsReady();
}

bool UserStorage::SupportsSync() {
  auto backend = CurrentBackend();
  return backend && backend->SupportsSync();
}

std::optional<fs::path> UserStorage::GetLocalRoot() {
  auto backend = CurrentBackend();
  return backend ? backend->GetLocalRoot() : std::nullopt;
}

StorageResult<std::vector<uint8_t>> UserStorage::ReadBytes(
    std::string_view key) {
  auto backend = CurrentBackend();
  if (!backend) {
    return StorageResult<std::vector<uint8_t>>::Fail(
        "no user storage backend configured");
  }
  std::string normalized;
  std::string error;
  if (!NormalizeUserKey(key, &normalized, &error)) {
    return StorageResult<std::vector<uint8_t>>::Fail(std::move(error));
  }
  return backend->ReadBytes(normalized);
}

StorageResult<std::string> UserStorage::ReadText(std::string_view key) {
  auto bytes = ReadBytes(key);
  if (!bytes) {
    return StorageResult<std::string>::Fail(std::move(bytes.error));
  }
  std::string text(bytes.value.begin(), bytes.value.end());
  return StorageResult<std::string>::Ok(std::move(text));
}

StorageStatus UserStorage::WriteBytes(std::string_view key,
                                      std::span<const uint8_t> data) {
  auto backend = CurrentBackend();
  if (!backend)
    return StorageStatus::Fail("no user storage backend configured");
  std::string normalized;
  std::string error;
  if (!NormalizeUserKey(key, &normalized, &error)) {
    return StorageStatus::Fail(std::move(error));
  }
  return backend->WriteBytes(normalized, data);
}

StorageStatus UserStorage::WriteText(std::string_view key,
                                     std::string_view text) {
  return WriteBytes(
      key, std::span<const uint8_t>(
               reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

StorageStatus UserStorage::Remove(std::string_view key) {
  auto backend = CurrentBackend();
  if (!backend)
    return StorageStatus::Fail("no user storage backend configured");
  std::string normalized;
  std::string error;
  if (!NormalizeUserKey(key, &normalized, &error)) {
    return StorageStatus::Fail(std::move(error));
  }
  return backend->Remove(normalized);
}

bool UserStorage::Exists(std::string_view key) {
  auto backend = CurrentBackend();
  if (!backend) return false;
  std::string normalized;
  if (!NormalizeUserKey(key, &normalized)) return false;
  return backend->Exists(normalized);
}

StorageResult<std::vector<std::string>> UserStorage::ListFiles(
    std::string_view prefix) {
  auto backend = CurrentBackend();
  if (!backend) {
    return StorageResult<std::vector<std::string>>::Fail(
        "no user storage backend configured");
  }
  std::string normalized;
  std::string error;
  if (!NormalizeUserPrefix(prefix, &normalized, &error)) {
    return StorageResult<std::vector<std::string>>::Fail(std::move(error));
  }
  return backend->ListFiles(normalized);
}

StorageStatus UserStorage::Flush() {
  auto backend = CurrentBackend();
  if (!backend)
    return StorageStatus::Fail("no user storage backend configured");
  return backend->Flush();
}

StorageStatus UserStorage::SaveMText(std::string_view key,
                                     const mtext::Document& document) {
  return WriteText(key, mtext::Write(document));
}

StorageResult<mtext::Document> UserStorage::LoadMText(std::string_view key) {
  auto text = ReadText(key);
  if (!text) {
    return StorageResult<mtext::Document>::Fail(std::move(text.error));
  }
  mtext::Document doc;
  mtext::ParseError parse_error;
  if (!mtext::Parse(text.value, doc, &parse_error)) {
    return StorageResult<mtext::Document>::Fail(
        parse_error.message.empty() ? "could not parse mtext save file"
                                    : std::move(parse_error.message));
  }
  return StorageResult<mtext::Document>::Ok(std::move(doc));
}

void UserStorage::ReadBytesAsync(
    std::string_view key,
    std::function<void(StorageResult<std::vector<uint8_t>>)> callback) {
  auto backend = CurrentBackend();
  if (!backend) {
    if (callback) {
      callback(StorageResult<std::vector<uint8_t>>::Fail(
          "no user storage backend configured"));
    }
    return;
  }
  std::string normalized;
  std::string error;
  if (!NormalizeUserKey(key, &normalized, &error)) {
    if (callback) {
      callback(StorageResult<std::vector<uint8_t>>::Fail(std::move(error)));
    }
    return;
  }
  backend->ReadBytesAsync(normalized, std::move(callback));
}

void UserStorage::ReadTextAsync(
    std::string_view key,
    std::function<void(StorageResult<std::string>)> callback) {
  ReadBytesAsync(key, [cb = std::move(callback)](
                          StorageResult<std::vector<uint8_t>> result) mutable {
    if (!cb) return;
    if (!result) {
      cb(StorageResult<std::string>::Fail(std::move(result.error)));
      return;
    }
    std::string text(result.value.begin(), result.value.end());
    cb(StorageResult<std::string>::Ok(std::move(text)));
  });
}

void UserStorage::WriteBytesAsync(std::string_view key,
                                  std::vector<uint8_t> data,
                                  std::function<void(StorageStatus)> callback) {
  auto backend = CurrentBackend();
  if (!backend) {
    if (callback) {
      callback(StorageStatus::Fail("no user storage backend configured"));
    }
    return;
  }
  std::string normalized;
  std::string error;
  if (!NormalizeUserKey(key, &normalized, &error)) {
    if (callback) callback(StorageStatus::Fail(std::move(error)));
    return;
  }
  backend->WriteBytesAsync(normalized, std::move(data), std::move(callback));
}

void UserStorage::WriteTextAsync(std::string_view key, std::string text,
                                 std::function<void(StorageStatus)> callback) {
  std::vector<uint8_t> bytes(text.begin(), text.end());
  WriteBytesAsync(key, std::move(bytes), std::move(callback));
}

void UserStorage::RemoveAsync(std::string_view key,
                              std::function<void(StorageStatus)> callback) {
  auto backend = CurrentBackend();
  if (!backend) {
    if (callback) {
      callback(StorageStatus::Fail("no user storage backend configured"));
    }
    return;
  }
  std::string normalized;
  std::string error;
  if (!NormalizeUserKey(key, &normalized, &error)) {
    if (callback) callback(StorageStatus::Fail(std::move(error)));
    return;
  }
  backend->RemoveAsync(normalized, std::move(callback));
}

void UserStorage::ListFilesAsync(
    std::string_view prefix,
    std::function<void(StorageResult<std::vector<std::string>>)> callback) {
  auto backend = CurrentBackend();
  if (!backend) {
    if (callback) {
      callback(StorageResult<std::vector<std::string>>::Fail(
          "no user storage backend configured"));
    }
    return;
  }
  std::string normalized;
  std::string error;
  if (!NormalizeUserPrefix(prefix, &normalized, &error)) {
    if (callback) {
      callback(StorageResult<std::vector<std::string>>::Fail(std::move(error)));
    }
    return;
  }
  backend->ListFilesAsync(normalized, std::move(callback));
}

void UserStorage::FlushAsync(std::function<void(StorageStatus)> callback) {
  auto backend = CurrentBackend();
  if (!backend) {
    if (callback) {
      callback(StorageStatus::Fail("no user storage backend configured"));
    }
    return;
  }
  backend->FlushAsync(std::move(callback));
}

void UserStorage::SaveMTextAsync(std::string_view key,
                                 const mtext::Document& document,
                                 std::function<void(StorageStatus)> callback) {
  WriteTextAsync(key, mtext::Write(document), std::move(callback));
}

void UserStorage::LoadMTextAsync(
    std::string_view key,
    std::function<void(StorageResult<mtext::Document>)> callback) {
  ReadTextAsync(key, [cb = std::move(callback)](
                         StorageResult<std::string> result) mutable {
    if (!cb) return;
    if (!result) {
      cb(StorageResult<mtext::Document>::Fail(std::move(result.error)));
      return;
    }
    mtext::Document doc;
    mtext::ParseError parse_error;
    if (!mtext::Parse(result.value, doc, &parse_error)) {
      cb(StorageResult<mtext::Document>::Fail(
          parse_error.message.empty() ? "could not parse mtext save file"
                                      : std::move(parse_error.message)));
      return;
    }
    cb(StorageResult<mtext::Document>::Ok(std::move(doc)));
  });
}

}  // namespace Mercury
