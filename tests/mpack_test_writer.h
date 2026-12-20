// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_TESTS_MPACK_TEST_WRITER_H
#define MERCURY_TESTS_MPACK_TEST_WRITER_H

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pack/mpack.h"

namespace Mercury::mpack {

enum class CompressionLevel : uint8_t {
  kNone = 0,      // uncompressed (kStored)
  kFast = 1,      // zstd level 1
  kBalanced = 2,  // zstd level 3
  kMax = 3,       // zstd level 19
};

struct WriteProgress {
  size_t done_files = 0;
  size_t total_files = 0;
  uint64_t done_bytes = 0;
  uint64_t total_bytes = 0;
  std::string_view current_path;
};

using ProgressCallback = std::function<void(const WriteProgress&)>;

struct WriteOptions {
  uint64_t max_archive_bytes = kDefaultMaxArchiveBytes;
  CompressionLevel compression = CompressionLevel::kBalanced;
  bool strip_paths = false;
  std::optional<Key> encryption_key;
  std::optional<NonceSalt> nonce_salt;
  const std::atomic<bool>* cancel = nullptr;
  ProgressCallback progress;
};

// Test-only .mpk archive writer used by mpack_test.cc to exercise Reader.
// Production game packing is handled by the Rust mercury-build crate.
class Writer {
 public:
  void Add(std::string path, std::filesystem::path source);
  void AddBytes(std::string path, std::vector<uint8_t> data);

  size_t GetEntryCount() const { return sources_.size(); }

  bool Write(const std::filesystem::path& dir, std::string_view base_name,
             const WriteOptions& options, std::string* error = nullptr) const;
  bool Write(const std::filesystem::path& dir, std::string_view base_name,
             uint64_t max_archive_bytes = kDefaultMaxArchiveBytes,
             std::string* error = nullptr,
             const std::atomic<bool>* cancel = nullptr,
             const ProgressCallback& progress = {}) const;

 private:
  struct Source {
    std::filesystem::path file;
    std::optional<std::vector<uint8_t>> bytes;
  };
  std::map<std::string, Source> sources_;
};

}  // namespace Mercury::mpack

#endif  // MERCURY_TESTS_MPACK_TEST_WRITER_H
