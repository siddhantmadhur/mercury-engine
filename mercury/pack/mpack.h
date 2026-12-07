// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * mpack.h
 *
 * .mpack archives hold a shipped game's assets in a few large files instead
 * of thousands of loose ones, like Source 2's .vpk files. Only the editor's
 * Build Game writes them; development builds read loose files.
 *
 * A pack named "game" is an index file and a set of data archives:
 *
 *   game.mindex      the index: path -> archive, offset and size
 *   game.mpack       header and file data
 *   game_001.mpack   header and more file data, once game.mpack is full
 *   game_002.mpack   ...
 *
 * Every data archive starts with the same 32-byte little-endian header:
 *
 *   char[4] magic "MPAK"   u32 version   u16 archive_index   u16 archive_count
 *   16 reserved bytes
 *
 * The index file is read whole when the pack is opened:
 *
 *   header (32 bytes)
 *     char[4] magic "MIDX"   u32 version   u32 archive_count
 *     u32 entry_count        u32 bucket_count (a power of two, >= entry_count)
 *     u32 reserved (solid_block_count)   u64 strings_size
 *   u32 buckets[bucket_count]   open-addressed hash table (linear probing)
 *                               of entry number + 1, 0 when empty; a path
 *                               starts at HashPath(path) & (bucket_count - 1)
 *   entries[entry_count], 48 bytes each, sorted by path
 *     u64 hash (HashPath)   u32 path_offset   u16 path_length   u16 archive
 *     u64 offset   u64 stored_size   u64 size
 *     u8 compression (0 stored, 1 zlib, 2 zstd, 3 zstd solid)
 *     3 reserved bytes   u32 crc32 (of the uncompressed bytes)
 *   path strings (UTF-8, '/'-separated, relative to the pack root)
 *   solid_blocks[solid_block_count], 32 bytes each (when solid_block_count > 0)
 *     u16 archive   u16 flags (0)   u32 crc32   u64 offset
 *     u64 stored_size   u64 size
 *     (for compression == 3, entry.offset encodes (block_index << 32) |
 * offset_in_block)
 */
#ifndef MERCURY_PACK_MPACK_H
#define MERCURY_PACK_MPACK_H

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Mercury::mpack {

inline constexpr std::string_view kExtension = ".mpack";
inline constexpr std::string_view kIndexExtension = ".mindex";
inline constexpr uint32_t kVersion = 1;
// Archives roll over to the next _NNN file past this size, as .vpk does.
// 0 never rolls over.
inline constexpr uint64_t kDefaultMaxArchiveBytes = 256ull << 20;
inline constexpr uint64_t kUnlimitedArchiveBytes = 0;

// What Build Game writes next to the executable, and RunPlayer mounts.
inline constexpr std::string_view kGamePackName = "game";
inline constexpr std::string_view kEnginePackName = "engine";
// Folders inside engine.mpack.
inline constexpr std::string_view kEngineUiFolder = "ui/";
inline constexpr std::string_view kEngineMaterialFolder = "materials/";

enum class Compression : uint8_t {
  kStored = 0,
  kZlib = 1,
  kZstd = 2,
  kZstdSolid = 3,
};

struct Entry {
  std::string path;
  uint16_t archive = 0;
  uint64_t offset = 0;
  uint64_t stored_size = 0;
  uint64_t size = 0;
  Compression compression = Compression::kStored;
  uint32_t crc32 = 0;
};

// <dir>/<base>.mpack for archive 0, <dir>/<base>_NNN.mpack after that.
std::filesystem::path ArchivePath(const std::filesystem::path& dir,
                                  std::string_view base_name, int index);

// <dir>/<base>.mindex
std::filesystem::path IndexPath(const std::filesystem::path& dir,
                                std::string_view base_name);

// 64-bit FNV-1a of an entry path, the key of the index's hash table.
uint64_t HashPath(std::string_view path);

// False for paths a pack can't hold: empty, absolute, or with "." or "..".
bool IsValidEntryPath(std::string_view path);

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
  const std::atomic<bool>* cancel = nullptr;
  ProgressCallback progress;
};

class Writer {
 public:
  // The file is read when Write() runs, one at a time.
  void Add(std::string path, std::filesystem::path source);
  void AddBytes(std::string path, std::vector<uint8_t> data);

  size_t GetEntryCount() const { return sources_.size(); }

  /**
   * @brief Writes `<dir>/<base_name>.mindex`, `<base_name>.mpack` and any _NNN
   * archives it needs; max_archive_bytes 0 keeps everything in one archive
   * @return false with `error` filled if a source could not be read, an
   * archive could not be written, or `cancel` was signalled
   */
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

class Reader {
 public:
  // Opens archive 0 (e.g. game.mpack) and the game.mindex next to it. The
  // _NNN archives are opened when first needed.
  static std::shared_ptr<Reader> Open(const std::filesystem::path& archive0,
                                      std::string* error = nullptr);

  bool Contains(std::string_view path) const;
  const Entry* Find(std::string_view path) const;
  const std::vector<Entry>& GetEntries() const { return entries_; }

  // The entry's bytes, or nullopt if it is missing, unreadable or corrupt.
  // Safe to call from several threads.
  std::optional<std::vector<uint8_t>> Read(std::string_view path,
                                           std::string* error = nullptr) const;

 private:
  struct SolidBlock {
    uint16_t archive = 0;
    uint32_t crc32 = 0;
    uint64_t offset = 0;
    uint64_t stored_size = 0;
    uint64_t size = 0;
  };

  Reader() = default;

  std::optional<std::vector<uint8_t>> ReadArchiveSlice(
      uint16_t archive_index, uint64_t offset, uint64_t size,
      const char* outside_error, std::string* error) const;
  std::optional<std::vector<uint8_t>> ReadSolidBlock(uint32_t block_index,
                                                     std::string* error) const;

  std::filesystem::path dir_;
  std::string base_name_;
  std::vector<Entry> entries_;
  std::vector<uint32_t> buckets_;  // entry number + 1, 0 when empty
  std::vector<SolidBlock> solid_blocks_;

  mutable std::mutex mutex_;
  mutable std::vector<std::unique_ptr<std::ifstream>> archives_;

  mutable std::mutex cache_mutex_;
  mutable uint32_t cached_block_index_ = UINT32_MAX;
  mutable std::vector<uint8_t> cached_block_;
};

}  // namespace Mercury::mpack

#endif  // MERCURY_PACK_MPACK_H
