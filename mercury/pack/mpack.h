// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * mpack.h
 *
 * .mpk archives hold a shipped game's assets in a few large files instead
 * of thousands of loose ones, like Source 2's .vpk files.
 *
 * A pack named "game" is an index file and a set of data archives:
 *
 *   game.mindex      the index: path/hash -> archive, offset, size & hashes
 *   game.mpk         header and file data
 *   game_001.mpk     header and more file data, once game.mpk is full
 *   game_002.mpk     ...
 *
 * Every data archive starts with a 32-byte little-endian header (v2):
 *
 *   [0..4]   char[4] magic "MPAK"
 *   [4..8]   u32 version (2; v1 archives are also readable)
 *   [8..10]  u16 archive_index
 *   [10..12] u16 archive_count
 *   [12..16] u32 flags (bit 0 = ENCRYPTED, bit 1 = STRIP_PATHS)
 *   [16..28] u8[12] nonce_salt (zeros when unencrypted)
 *   [28..32] u32 header_crc32 (CRC32 of bytes [0..28])
 *
 * The v2 index file (.mindex) is read whole and integrity-checked on open:
 *
 *   header (64 bytes)
 *     [0..4]   char[4] magic "MIDX"
 *     [4..8]   u32 version (2)
 *     [8..12]  u32 archive_count
 *     [12..16] u32 entry_count
 *     [16..20] u32 bucket_count (power of two, >= max(16, entry_count * 2))
 *     [20..24] u32 solid_block_count
 *     [24..32] u64 strings_size (0 when STRIP_PATHS is set)
 *     [32..36] u32 flags (must match MPAK header)
 *     [36..48] u8[12] nonce_salt (must match MPAK header)
 *     [48..64] u8[16] key_check =
 *                blake3(key[32] || nonce_salt[12] ||
 *                       "mercury-mpk-v2-key-check")[0..16]
 *                when ENCRYPTED, else 16 zero bytes
 *   u32 buckets[bucket_count]   open-addressed hash table (linear probing)
 *                               of entry number + 1, 0 when empty; a path
 *                               starts at HashPath(path) & (bucket_count - 1)
 *   entries[entry_count], 80 bytes each (sorted by path, or by hash when
 *   STRIP_PATHS is set)
 *     u64 hash (FNV-1a 64)   u32 path_offset   u16 path_length   u16 archive
 *     u64 offset   u64 stored_size   u64 size
 *     u8 compression (0 stored, 1 zlib, 2 zstd, 3 zstd solid)
 *     3 reserved bytes (0)   u32 crc32 (of uncompressed bytes)
 *     u8[32] blake3 (of uncompressed bytes)
 *   path strings (UTF-8, '/'-separated, relative to pack root; empty if
 *   STRIP_PATHS is set)
 *   solid_blocks[solid_block_count], 64 bytes each
 *     u16 archive   u16 flags (0)   u32 crc32   u64 offset
 *     u64 stored_size   u64 size   u8[32] blake3 (of uncompressed block)
 *     (for compression == 3, entry.offset encodes (block_index << 32) |
 *      offset_in_block)
 *   trailer (32 bytes)
 *     u8[32] index_blake3 (BLAKE3 of all preceding bytes of .mindex)
 *
 * When ENCRYPTED is set, every on-disk blob (non-solid entry or solid block
 * with stored_size > 0) is encrypted with IETF ChaCha20 (RFC 8439, counter 0)
 * using nonce = blake3(nonce_salt[12] || archive_le16 || offset_le64)[0..12].
 */
#ifndef MERCURY_PACK_MPACK_H
#define MERCURY_PACK_MPACK_H

#include <array>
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

inline constexpr std::string_view kExtension = ".mpk";
inline constexpr std::string_view kIndexExtension = ".mindex";
inline constexpr uint32_t kVersionV1 = 1;
inline constexpr uint32_t kVersion = 2;

inline constexpr uint32_t kFlagEncrypted = 1u << 0;
inline constexpr uint32_t kFlagStripPaths = 1u << 1;
inline constexpr uint32_t kKnownFlagsMask = kFlagEncrypted | kFlagStripPaths;

using Key = std::array<uint8_t, 32>;
using Blake3Digest = std::array<uint8_t, 32>;
using NonceSalt = std::array<uint8_t, 12>;

// Archives roll over to the next _NNN file past this size, as .vpk does.
// 0 never rolls over.
inline constexpr uint64_t kDefaultMaxArchiveBytes = 256ull << 20;
inline constexpr uint64_t kUnlimitedArchiveBytes = 0;

// What Build Game writes next to the executable, and RunPlayer mounts.
inline constexpr std::string_view kGamePackName = "game";
inline constexpr std::string_view kEnginePackName = "engine";
// Folders inside engine.mpk.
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
  uint64_t path_hash = 0;
  uint16_t archive = 0;
  uint64_t offset = 0;
  uint64_t stored_size = 0;
  uint64_t size = 0;
  Compression compression = Compression::kStored;
  uint32_t crc32 = 0;
  Blake3Digest blake3{};
};

// <dir>/<base>.mpk for archive 0, <dir>/<base>_NNN.mpk after that.
std::filesystem::path ArchivePath(const std::filesystem::path& dir,
                                  std::string_view base_name, int index);

// <dir>/<base>.mindex
std::filesystem::path IndexPath(const std::filesystem::path& dir,
                                std::string_view base_name);

// 64-bit FNV-1a of an entry path, the key of the index's hash table.
uint64_t HashPath(std::string_view path);

// False for paths a pack can't hold: empty, absolute, or with "." or "..".
bool IsValidEntryPath(std::string_view path);

// Parses a 64-character hex string into a 32-byte encryption key.
std::optional<Key> ParseKeyHex(std::string_view hex);

// Process-wide default decryption key hook (used by Reader::Open when no
// explicit key is passed). If unset, Reader::Open checks MERCURY_MPACK_KEY.
void SetDefaultEncryptionKey(std::optional<Key> key);
std::optional<Key> GetDefaultEncryptionKey();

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
  // Optional 12-byte salt when encryption_key is set; random if omitted.
  std::optional<NonceSalt> nonce_salt;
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
   * @brief Writes `<dir>/<base_name>.mindex`, `<base_name>.mpk` and any _NNN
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
  // Opens archive 0 (e.g. game.mpk) and the game.mindex next to it. The
  // _NNN archives are opened when first needed.
  static std::shared_ptr<Reader> Open(const std::filesystem::path& archive0,
                                      std::string* error = nullptr);
  static std::shared_ptr<Reader> Open(const std::filesystem::path& archive0,
                                      const Key& encryption_key,
                                      std::string* error = nullptr);

  // Sets (and validates against the v2 index key_check) the decryption key
  // for an encrypted pack. Returns false if the key does not match.
  bool SetEncryptionKey(const Key& key, std::string* error = nullptr);

  uint32_t Version() const { return version_; }
  uint32_t Flags() const { return flags_; }
  bool IsEncrypted() const { return (flags_ & kFlagEncrypted) != 0; }
  bool ArePathsStripped() const { return (flags_ & kFlagStripPaths) != 0; }
  bool HasEncryptionKey() const;

  bool Contains(std::string_view path) const;
  bool ContainsHash(uint64_t path_hash) const;
  const Entry* Find(std::string_view path) const;
  const Entry* FindByHash(uint64_t path_hash) const;
  const std::vector<Entry>& GetEntries() const { return entries_; }

  // The entry's bytes, or nullopt if it is missing, unreadable or corrupt.
  // Safe to call from several threads.
  std::optional<std::vector<uint8_t>> Read(std::string_view path,
                                           std::string* error = nullptr) const;
  std::optional<std::vector<uint8_t>> ReadByHash(
      uint64_t path_hash, std::string* error = nullptr) const;

  // Reads and verifies every solid block and entry in the pack.
  bool VerifyAll(std::string* error = nullptr) const;

 private:
  struct SolidBlock {
    uint16_t archive = 0;
    uint32_t crc32 = 0;
    uint64_t offset = 0;
    uint64_t stored_size = 0;
    uint64_t size = 0;
    Blake3Digest blake3{};
  };

  Reader() = default;

  static std::shared_ptr<Reader> OpenImpl(const std::filesystem::path& archive0,
                                          const Key* explicit_key,
                                          std::string* error);

  std::filesystem::path VolumePath(uint16_t archive_index) const;
  bool ValidateVolumeHeader(std::ifstream& stream, uint16_t expected_index,
                            std::string* error) const;
  std::optional<std::vector<uint8_t>> ReadArchiveSlice(
      uint16_t archive_index, uint64_t offset, uint64_t size,
      const char* outside_error, std::string* error) const;
  std::optional<std::vector<uint8_t>> ReadSolidBlock(uint32_t block_index,
                                                     std::string* error) const;
  std::optional<std::vector<uint8_t>> ReadEntry(const Entry& entry,
                                                std::string_view label,
                                                std::string* error) const;

  std::filesystem::path dir_;
  std::string base_name_;
  std::string archive_ext_;
  uint32_t version_ = kVersion;
  uint32_t archive_count_ = 0;
  uint32_t flags_ = 0;
  NonceSalt nonce_salt_{};
  std::array<uint8_t, 16> key_check_{};

  std::vector<Entry> entries_;
  std::vector<uint32_t> buckets_;  // entry number + 1, 0 when empty
  std::vector<SolidBlock> solid_blocks_;

  mutable std::mutex key_mutex_;
  bool has_key_ = false;
  Key encryption_key_{};

  mutable std::mutex mutex_;
  mutable std::vector<std::unique_ptr<std::ifstream>> archives_;

  mutable std::mutex cache_mutex_;
  mutable uint32_t cached_block_index_ = UINT32_MAX;
  mutable std::vector<uint8_t> cached_block_;
};

}  // namespace Mercury::mpack

#endif  // MERCURY_PACK_MPACK_H
