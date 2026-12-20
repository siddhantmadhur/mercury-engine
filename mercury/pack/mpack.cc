// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mpack.h"

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <format>
#include <system_error>

#include "mpack_crypto.h"

namespace Mercury::mpack {

namespace {

constexpr char kMagic[4] = {'M', 'P', 'A', 'K'};
constexpr char kIndexMagic[4] = {'M', 'I', 'D', 'X'};
constexpr size_t kHeaderSize = 32;
constexpr size_t kIndexHeaderSizeV1 = 32;
constexpr size_t kIndexHeaderSizeV2 = 64;
constexpr size_t kIndexEntrySizeV1 = 48;
constexpr size_t kIndexEntrySizeV2 = 80;
constexpr size_t kSolidBlockEntrySizeV1 = 32;
constexpr size_t kSolidBlockEntrySizeV2 = 64;
constexpr size_t kIndexTrailerSizeV2 = 32;
constexpr uint64_t kMaxSolidBlockCap = 16ull << 20;

// Process-wide default encryption key (protected by mutex).
std::mutex g_default_key_mutex;
std::optional<Key> g_default_key;

bool IsAllZero(const uint8_t* data, size_t size) {
  uint8_t acc = 0;
  for (size_t i = 0; i < size; ++i) acc |= data[i];
  return acc == 0;
}

bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t size) {
  uint8_t diff = 0;
  for (size_t i = 0; i < size; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

struct Header {
  uint32_t version = kVersion;
  uint16_t archive_index = 0;
  uint16_t archive_count = 0;
  uint32_t flags = 0;
  NonceSalt nonce_salt{};
  uint32_t header_crc32 = 0;
};

class ByteReader {
 public:
  ByteReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool Ok() const { return ok_; }
  uint8_t U8() { return static_cast<uint8_t>(Le(1)); }
  uint16_t U16() { return static_cast<uint16_t>(Le(2)); }
  uint32_t U32() { return static_cast<uint32_t>(Le(4)); }
  uint64_t U64() { return Le(8); }
  void Raw(uint8_t* dst, size_t size) {
    if (!Need(size)) return;
    if (size > 0) std::memcpy(dst, data_ + pos_, size);
    pos_ += size;
  }
  std::string String(size_t size) {
    if (!Need(size)) return {};
    std::string out(reinterpret_cast<const char*>(data_ + pos_), size);
    pos_ += size;
    return out;
  }
  bool Magic(const char (&magic)[4] = kMagic) {
    if (!Need(4)) return false;
    bool match = std::memcmp(data_ + pos_, magic, 4) == 0;
    pos_ += 4;
    return match;
  }

 private:
  bool Need(size_t size) {
    if (!ok_ || size > size_ - pos_) ok_ = false;
    return ok_;
  }
  uint64_t Le(int size) {
    if (!Need(size)) return 0;
    uint64_t value = 0;
    for (int i = 0; i < size; i++) {
      value |= static_cast<uint64_t>(data_[pos_ + i]) << (8 * i);
    }
    pos_ += size;
    return value;
  }

  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
  bool ok_ = true;
};

// Whole-file reads allocate what the file header reports; refuse sizes large
// enough to make that allocation fail instead of crashing.
constexpr uint64_t kMaxWholeFileSize = 2ull * 1024 * 1024 * 1024;

uint32_t Crc32Bytes(const uint8_t* data, size_t size) {
  uLong crc = crc32(0L, Z_NULL, 0);
  size_t done = 0;
  while (done < size) {
    const auto chunk =
        static_cast<uInt>(std::min<size_t>(size - done, UINT_MAX));
    crc = crc32(crc, data + done, chunk);
    done += chunk;
  }
  return static_cast<uint32_t>(crc);
}

uint32_t Crc32(const std::vector<uint8_t>& data) {
  return Crc32Bytes(data.data(), data.size());
}

bool DecodeHeader(const uint8_t raw[kHeaderSize], Header& out,
                  std::string* error) {
  ByteReader r(raw, kHeaderSize);
  if (!r.Magic(kMagic)) {
    if (error) *error = "not an .mpk archive";
    return false;
  }
  out.version = r.U32();
  out.archive_index = r.U16();
  out.archive_count = r.U16();
  if (out.version == kVersionV1) {
    out.flags = 0;
    out.nonce_salt.fill(0);
    out.header_crc32 = 0;
    return true;
  }
  if (out.version != kVersion) {
    if (error) *error = std::format("unsupported version {}", out.version);
    return false;
  }
  out.flags = r.U32();
  r.Raw(out.nonce_salt.data(), out.nonce_salt.size());
  out.header_crc32 = r.U32();
  if (!r.Ok()) {
    if (error) *error = "corrupt archive header";
    return false;
  }
  const uint32_t expected_crc = Crc32Bytes(raw, 28);
  if (out.header_crc32 != expected_crc) {
    if (error) *error = "archive header checksum mismatch";
    return false;
  }
  if ((out.flags & ~kKnownFlagsMask) != 0) {
    if (error) *error = "unsupported archive flags";
    return false;
  }
  if ((out.flags & kFlagEncrypted) == 0 &&
      !IsAllZero(out.nonce_salt.data(), out.nonce_salt.size())) {
    if (error) *error = "unencrypted archive has non-zero nonce salt";
    return false;
  }
  return true;
}

std::optional<std::vector<uint8_t>> DecompressZlib(
    const std::vector<uint8_t>& stored, uint64_t expected_size) {
  if (expected_size > UINT32_MAX || stored.size() > UINT32_MAX) {
    return std::nullopt;
  }
  // zlib cannot expand data by more than about 1032:1, so a larger claimed
  // size is a lie meant to make us allocate the output buffer.
  if (expected_size / 1032 > stored.size()) {
    return std::nullopt;
  }
  z_stream stream = {};
  if (inflateInit(&stream) != Z_OK) return std::nullopt;
  stream.next_in = const_cast<Bytef*>(stored.data());
  stream.avail_in = static_cast<uInt>(stored.size());
  std::vector<uint8_t> data;
  constexpr size_t kStep = 1 << 20;
  int status = Z_OK;
  while (status == Z_OK) {
    const size_t used = data.size();
    if (used >= expected_size) break;
    data.resize(used + std::min<size_t>(kStep, expected_size - used));
    stream.next_out = data.data() + used;
    stream.avail_out = static_cast<uInt>(data.size() - used);
    status = inflate(&stream, Z_NO_FLUSH);
    data.resize(used + (data.size() - used - stream.avail_out));
  }
  inflateEnd(&stream);
  if (status != Z_STREAM_END || data.size() != expected_size) {
    return std::nullopt;
  }
  return data;
}

std::optional<std::vector<uint8_t>> DecompressZstd(
    const std::vector<uint8_t>& stored, uint64_t expected_size) {
  if (expected_size == 0 || expected_size > kMaxWholeFileSize ||
      stored.empty()) {
    return std::nullopt;
  }
  std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx(ZSTD_createDCtx(),
                                                            ZSTD_freeDCtx);
  if (!dctx) return std::nullopt;

  std::vector<uint8_t> data;
  ZSTD_inBuffer in = {stored.data(), stored.size(), 0};
  constexpr size_t kStep = 1 << 20;
  size_t ret = 1;
  while (ret != 0) {
    const size_t used = data.size();
    if (used >= expected_size) return std::nullopt;
    const size_t step =
        std::min<size_t>(kStep, static_cast<size_t>(expected_size - used));
    data.resize(used + step);
    ZSTD_outBuffer out = {data.data() + used, step, 0};
    ret = ZSTD_decompressStream(dctx.get(), &out, &in);
    data.resize(used + out.pos);
    if (ZSTD_isError(ret)) return std::nullopt;
    if (out.pos == 0 && in.pos == in.size && ret != 0) {
      return std::nullopt;
    }
  }
  if (in.pos != in.size || data.size() != expected_size) return std::nullopt;
  return data;
}

std::optional<std::vector<uint8_t>> ReadWholeFile(
    const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return std::nullopt;
  const auto size = static_cast<std::streamoff>(file.tellg());
  if (size < 0) return std::nullopt;
  if (static_cast<uint64_t>(size) > kMaxWholeFileSize) return std::nullopt;
  std::vector<uint8_t> data;
  try {
    data.resize(static_cast<size_t>(size));
  } catch (const std::bad_alloc&) {
    return std::nullopt;
  }
  file.seekg(0);
  if (size > 0 && !file.read(reinterpret_cast<char*>(data.data()), size)) {
    return std::nullopt;
  }
  return data;
}

}  // namespace

uint64_t HashPath(std::string_view path) {
  uint64_t hash = 14695981039346656037ull;  // FNV-1a
  for (const char c : path) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

std::optional<Key> ParseKeyHex(std::string_view hex) {
  return detail::ParseHexKey(hex);
}

void SetDefaultEncryptionKey(std::optional<Key> key) {
  std::lock_guard lock(g_default_key_mutex);
  g_default_key = key;
}

std::optional<Key> GetDefaultEncryptionKey() {
  {
    std::lock_guard lock(g_default_key_mutex);
    if (g_default_key) return g_default_key;
  }
  const char* env = std::getenv("MERCURY_MPACK_KEY");
  if (env && *env != '\0') {
    return ParseKeyHex(env);
  }
  return std::nullopt;
}

std::filesystem::path IndexPath(const std::filesystem::path& dir,
                                std::string_view base_name) {
  return dir / std::format("{}{}", base_name, kIndexExtension);
}

std::filesystem::path ArchivePath(const std::filesystem::path& dir,
                                  std::string_view base_name, int index) {
  if (index == 0) return dir / std::format("{}{}", base_name, kExtension);
  return dir / std::format("{}_{:03}{}", base_name, index, kExtension);
}

bool IsValidEntryPath(std::string_view path) {
  if (path.empty() || path.front() == '/' || path.back() == '/') return false;
  if (path.find('\0') != std::string_view::npos) return false;
  if (path.find('\\') != std::string_view::npos) return false;
  if (path.find(':') != std::string_view::npos) return false;
  size_t start = 0;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string_view::npos) end = path.size();
    const auto part = path.substr(start, end - start);
    if (part.empty() || part == "." || part == "..") return false;
    start = end + 1;
  }
  return path.size() <= UINT16_MAX;
}

std::shared_ptr<Reader> Reader::Open(const std::filesystem::path& archive0,
                                     std::string* error) {
  return OpenImpl(archive0, nullptr, error);
}

std::shared_ptr<Reader> Reader::Open(const std::filesystem::path& archive0,
                                     const Key& encryption_key,
                                     std::string* error) {
  return OpenImpl(archive0, &encryption_key, error);
}

std::shared_ptr<Reader> Reader::OpenImpl(const std::filesystem::path& archive0,
                                         const Key* explicit_key,
                                         std::string* error) {
  auto fail = [&](std::string message) -> std::shared_ptr<Reader> {
    if (error) *error = archive0.string() + ": " + message;
    return nullptr;
  };
  auto file = std::make_unique<std::ifstream>(archive0, std::ios::binary);
  if (!*file) return fail("could not open");

  uint8_t raw_header[kHeaderSize];
  if (!file->read(reinterpret_cast<char*>(raw_header), kHeaderSize)) {
    return fail("not an .mpk archive");
  }
  Header header;
  std::string header_err;
  if (!DecodeHeader(raw_header, header, &header_err)) {
    return fail(std::move(header_err));
  }
  if (header.archive_index != 0) {
    return fail("is a data archive; open the pack's first .mpk file");
  }

  const auto dir = archive0.parent_path();
  const auto base_name = archive0.stem().string();
  const auto index_path = IndexPath(dir, base_name);
  auto index = ReadWholeFile(index_path);
  if (!index) return fail("could not read " + index_path.filename().string());

  const bool is_v2 = header.version == kVersion;
  const size_t index_header_size =
      is_v2 ? kIndexHeaderSizeV2 : kIndexHeaderSizeV1;
  const size_t index_entry_size = is_v2 ? kIndexEntrySizeV2 : kIndexEntrySizeV1;
  const size_t solid_entry_size =
      is_v2 ? kSolidBlockEntrySizeV2 : kSolidBlockEntrySizeV1;
  const size_t trailer_size = is_v2 ? kIndexTrailerSizeV2 : 0;

  if (index->size() < index_header_size + trailer_size) {
    return fail("index is truncated");
  }

  if (is_v2) {
    const size_t body_len = index->size() - kIndexTrailerSizeV2;
    const Blake3Digest computed = detail::Blake3Hash(index->data(), body_len);
    if (!ConstantTimeEqual(computed.data(), index->data() + body_len,
                           kIndexTrailerSizeV2)) {
      return fail("index integrity checksum mismatch");
    }
  }

  const uint64_t body_size = index->size() - trailer_size;
  ByteReader in(index->data(), static_cast<size_t>(body_size));
  if (!in.Magic(kIndexMagic)) return fail("index is not a .mindex file");
  const uint32_t version = in.U32();
  const uint32_t archive_count = in.U32();
  const uint32_t entry_count = in.U32();
  const uint32_t bucket_count = in.U32();
  const uint32_t solid_block_count = in.U32();
  const uint64_t strings_size = in.U64();

  uint32_t index_flags = 0;
  NonceSalt index_salt{};
  std::array<uint8_t, 16> index_key_check{};
  if (is_v2) {
    index_flags = in.U32();
    in.Raw(index_salt.data(), index_salt.size());
    in.Raw(index_key_check.data(), index_key_check.size());
  }

  if (!in.Ok() || version != header.version) {
    return fail("unsupported index version");
  }
  if (is_v2) {
    if ((index_flags & ~kKnownFlagsMask) != 0 || index_flags != header.flags ||
        index_salt != header.nonce_salt) {
      return fail("index does not match the archive");
    }
    if ((index_flags & kFlagEncrypted) == 0 &&
        (!IsAllZero(index_salt.data(), index_salt.size()) ||
         !IsAllZero(index_key_check.data(), index_key_check.size()))) {
      return fail("unencrypted index has non-zero crypto metadata");
    }
    if ((index_flags & kFlagStripPaths) != 0 && strings_size != 0) {
      return fail("path-stripped index has non-empty string table");
    }
  }
  if (archive_count == 0 || archive_count != header.archive_count ||
      bucket_count == 0 || (bucket_count & (bucket_count - 1)) != 0 ||
      bucket_count <= entry_count) {
    return fail("index does not match the archive");
  }

  const uint64_t table_size = uint64_t{bucket_count} * 4;
  const uint64_t records_size = uint64_t{entry_count} * index_entry_size;
  const uint64_t solid_table_size =
      uint64_t{solid_block_count} * solid_entry_size;
  if (body_size < index_header_size ||
      table_size > body_size - index_header_size ||
      records_size > body_size - index_header_size - table_size ||
      solid_table_size >
          body_size - index_header_size - table_size - records_size ||
      strings_size != body_size - index_header_size - table_size -
                          records_size - solid_table_size) {
    return fail("index is truncated");
  }

  std::shared_ptr<Reader> reader(new Reader());
  reader->dir_ = dir;
  reader->base_name_ = base_name;
  reader->archive_ext_ = archive0.extension().string();
  if (reader->archive_ext_.empty()) reader->archive_ext_ = kExtension;
  reader->version_ = header.version;
  reader->archive_count_ = archive_count;
  reader->flags_ = index_flags;
  reader->nonce_salt_ = index_salt;
  reader->key_check_ = index_key_check;

  if (reader->IsEncrypted()) {
    if (explicit_key) {
      std::string key_err;
      if (!reader->SetEncryptionKey(*explicit_key, &key_err)) {
        return fail(std::move(key_err));
      }
    } else if (auto def_key = GetDefaultEncryptionKey()) {
      std::string key_err;
      if (!reader->SetEncryptionKey(*def_key, &key_err)) {
        return fail(std::move(key_err));
      }
    }
  }

  reader->buckets_.resize(bucket_count);
  for (auto& bucket : reader->buckets_) bucket = in.U32();

  if (solid_block_count > 0) {
    const size_t solid_offset = static_cast<size_t>(
        index_header_size + table_size + records_size + strings_size);
    ByteReader block_reader(index->data() + solid_offset,
                            static_cast<size_t>(solid_table_size));
    reader->solid_blocks_.reserve(solid_block_count);
    for (uint32_t i = 0; i < solid_block_count; i++) {
      SolidBlock block;
      block.archive = block_reader.U16();
      const uint16_t bflags = block_reader.U16();
      block.crc32 = block_reader.U32();
      block.offset = block_reader.U64();
      block.stored_size = block_reader.U64();
      block.size = block_reader.U64();
      if (is_v2) {
        block_reader.Raw(block.blake3.data(), block.blake3.size());
      }
      if (!block_reader.Ok() || bflags != 0 || block.archive >= archive_count ||
          block.offset < kHeaderSize || block.size == 0 ||
          block.size > kMaxSolidBlockCap || block.stored_size == 0 ||
          block.stored_size > kMaxWholeFileSize) {
        return fail("index solid block is corrupt");
      }
      reader->solid_blocks_.push_back(block);
    }
  }

  const uint8_t* strings =
      index->data() + index_header_size + table_size + records_size;
  const bool strip_paths = reader->ArePathsStripped();
  reader->entries_.reserve(entry_count);
  for (uint32_t i = 0; i < entry_count; i++) {
    Entry entry;
    const uint64_t hash = in.U64();
    const uint32_t path_offset = in.U32();
    const uint16_t path_length = in.U16();
    entry.archive = in.U16();
    entry.offset = in.U64();
    entry.stored_size = in.U64();
    entry.size = in.U64();
    const uint8_t compression = in.U8();
    const uint8_t r0 = in.U8();
    const uint16_t r1 = in.U16();
    entry.crc32 = in.U32();
    if (is_v2) {
      in.Raw(entry.blake3.data(), entry.blake3.size());
      if (r0 != 0 || r1 != 0) return fail("index is corrupt");
    }
    entry.path_hash = hash;

    if (!in.Ok()) return fail("index is corrupt");
    if (strip_paths) {
      if (path_offset != 0 || path_length != 0) {
        return fail("path-stripped index entry has non-zero path metadata");
      }
    } else {
      if (path_offset > strings_size ||
          path_length > strings_size - path_offset) {
        return fail("index is corrupt");
      }
      entry.path.assign(reinterpret_cast<const char*>(strings) + path_offset,
                        path_length);
      if (!IsValidEntryPath(entry.path) || HashPath(entry.path) != hash) {
        return fail("index entry \"" + entry.path + "\" is corrupt");
      }
    }

    if (compression > static_cast<uint8_t>(Compression::kZstdSolid) ||
        entry.archive >= archive_count) {
      return fail("index entry is corrupt");
    }
    entry.compression = static_cast<Compression>(compression);
    if (entry.compression == Compression::kZstdSolid) {
      const uint64_t block_index = entry.offset >> 32;
      const uint64_t offset_in_block = entry.offset & 0xFFFFFFFFull;
      if (block_index >= reader->solid_blocks_.size()) {
        return fail("index entry is corrupt");
      }
      const SolidBlock& block = reader->solid_blocks_[block_index];
      if (entry.archive != block.archive || entry.size > block.size ||
          offset_in_block > block.size - entry.size) {
        return fail("index entry is corrupt");
      }
    }
    reader->entries_.push_back(std::move(entry));
  }

  // Every entry sits in exactly one bucket; Find relies on at least one
  // bucket being empty to know a path is absent.
  uint32_t used_buckets = 0;
  for (const uint32_t bucket : reader->buckets_) {
    if (bucket > entry_count) return fail("index is corrupt");
    if (bucket != 0) used_buckets++;
  }
  if (used_buckets != entry_count) return fail("index is corrupt");

  reader->archives_.resize(archive_count);
  reader->archives_[0] = std::move(file);
  return reader;
}

bool Reader::SetEncryptionKey(const Key& key, std::string* error) {
  if (!IsEncrypted()) {
    std::lock_guard lock(key_mutex_);
    encryption_key_ = key;
    has_key_ = true;
    return true;
  }
  const auto check = detail::ComputeKeyCheck(key, nonce_salt_);
  if (!ConstantTimeEqual(check.data(), key_check_.data(), check.size())) {
    if (error) *error = "invalid encryption key";
    return false;
  }
  {
    std::lock_guard lock(key_mutex_);
    encryption_key_ = key;
    has_key_ = true;
  }
  {
    std::lock_guard cache_lock(cache_mutex_);
    cached_block_index_ = UINT32_MAX;
    cached_block_.clear();
  }
  return true;
}

bool Reader::HasEncryptionKey() const {
  std::lock_guard lock(key_mutex_);
  return has_key_;
}

const Entry* Reader::FindByHash(uint64_t path_hash) const {
  const uint64_t mask = buckets_.size() - 1;
  uint64_t b = path_hash & mask;
  for (size_t probes = 0; probes < buckets_.size();
       probes++, b = (b + 1) & mask) {
    const uint32_t slot = buckets_[b];
    if (slot == 0) return nullptr;
    if (entries_[slot - 1].path_hash == path_hash) return &entries_[slot - 1];
  }
  return nullptr;
}

const Entry* Reader::Find(std::string_view path) const {
  const uint64_t hash = HashPath(path);
  if (ArePathsStripped()) return FindByHash(hash);
  const uint64_t mask = buckets_.size() - 1;
  uint64_t b = hash & mask;
  for (size_t probes = 0; probes < buckets_.size();
       probes++, b = (b + 1) & mask) {
    const uint32_t slot = buckets_[b];
    if (slot == 0) return nullptr;
    if (entries_[slot - 1].path == path) return &entries_[slot - 1];
  }
  return nullptr;
}

bool Reader::Contains(std::string_view path) const {
  return Find(path) != nullptr;
}

bool Reader::ContainsHash(uint64_t path_hash) const {
  return FindByHash(path_hash) != nullptr;
}

std::filesystem::path Reader::VolumePath(uint16_t archive_index) const {
  if (archive_index == 0) {
    return dir_ / std::format("{}{}", base_name_, archive_ext_);
  }
  return dir_ /
         std::format("{}_{:03}{}", base_name_, archive_index, archive_ext_);
}

bool Reader::ValidateVolumeHeader(std::ifstream& stream,
                                  uint16_t expected_index,
                                  std::string* error) const {
  stream.seekg(0);
  uint8_t raw[kHeaderSize];
  if (!stream.read(reinterpret_cast<char*>(raw), kHeaderSize)) {
    if (error) {
      *error = std::format("could not read header of {}",
                           VolumePath(expected_index).filename().string());
    }
    return false;
  }
  Header hdr;
  std::string hdr_err;
  if (!DecodeHeader(raw, hdr, &hdr_err)) {
    if (error) *error = std::move(hdr_err);
    return false;
  }
  if (hdr.version != version_ || hdr.archive_index != expected_index ||
      hdr.archive_count != archive_count_ || hdr.flags != flags_ ||
      hdr.nonce_salt != nonce_salt_) {
    if (error) {
      *error = std::format("volume header mismatch in {}",
                           VolumePath(expected_index).filename().string());
    }
    return false;
  }
  return true;
}

std::optional<std::vector<uint8_t>> Reader::ReadArchiveSlice(
    uint16_t archive_index, uint64_t offset, uint64_t size,
    const char* outside_error, std::string* error) const {
  std::vector<uint8_t> stored;
  std::lock_guard lock(mutex_);
  auto& archive = archives_[archive_index];
  if (!archive) {
    auto opened = std::make_unique<std::ifstream>(VolumePath(archive_index),
                                                  std::ios::binary);
    if (!opened->is_open()) {
      if (error) {
        *error = std::format("could not read {}",
                             VolumePath(archive_index).filename().string());
      }
      return std::nullopt;
    }
    if (!ValidateVolumeHeader(*opened, archive_index, error)) {
      return std::nullopt;
    }
    archive = std::move(opened);
  }
  archive->clear();
  if (!archive->is_open()) {
    archive.reset();
    if (error) {
      *error = std::format("could not read {}",
                           VolumePath(archive_index).filename().string());
    }
    return std::nullopt;
  }
  // The index is untrusted: the slice has to lie inside the archive data area
  // before a buffer is sized from it.
  archive->seekg(0, std::ios::end);
  const auto archive_size = static_cast<int64_t>(archive->tellg());
  archive->clear();
  if (archive_size < 0 || offset < kHeaderSize ||
      offset > static_cast<uint64_t>(archive_size) ||
      size > static_cast<uint64_t>(archive_size) - offset) {
    if (error) *error = outside_error;
    return std::nullopt;
  }
  stored.resize(size);
  archive->seekg(static_cast<std::streamoff>(offset));
  if (!stored.empty() &&
      !archive->read(reinterpret_cast<char*>(stored.data()), stored.size())) {
    archive->clear();
    if (error) {
      *error = std::format("could not read {}",
                           VolumePath(archive_index).filename().string());
    }
    return std::nullopt;
  }
  return stored;
}

std::optional<std::vector<uint8_t>> Reader::ReadSolidBlock(
    uint32_t block_index, std::string* error) const {
  auto fail = [&](std::string message) -> std::optional<std::vector<uint8_t>> {
    if (error) *error = std::move(message);
    return std::nullopt;
  };
  if (block_index >= solid_blocks_.size()) return fail("solid block missing");
  const SolidBlock& block = solid_blocks_[block_index];

  Key key{};
  if (IsEncrypted()) {
    std::lock_guard lock(key_mutex_);
    if (!has_key_) return fail("pack is encrypted; no decryption key set");
    key = encryption_key_;
  }

  std::string slice_error;
  auto stored =
      ReadArchiveSlice(block.archive, block.offset, block.stored_size,
                       "solid block lies outside its archive", &slice_error);
  if (!stored) return fail(std::move(slice_error));

  if (IsEncrypted() && !stored->empty()) {
    const auto nonce =
        detail::DeriveBlobNonce(nonce_salt_, block.archive, block.offset);
    detail::ChaCha20ApplyKeystream(key, nonce, stored->data(), stored->size());
  }

  auto decompressed = DecompressZstd(*stored, block.size);
  if (!decompressed) return fail("data is corrupt");
  if (Crc32(*decompressed) != block.crc32) return fail("checksum mismatch");
  if (version_ >= kVersion) {
    const Blake3Digest digest =
        detail::Blake3Hash(decompressed->data(), decompressed->size());
    if (!ConstantTimeEqual(digest.data(), block.blake3.data(), digest.size())) {
      return fail("integrity checksum mismatch");
    }
  }
  return decompressed;
}

std::optional<std::vector<uint8_t>> Reader::ReadEntry(const Entry& entry,
                                                      std::string_view label,
                                                      std::string* error) const {
  auto fail = [&](std::string message) -> std::optional<std::vector<uint8_t>> {
    if (error) *error = std::string(label) + ": " + message;
    return std::nullopt;
  };
  if (entry.stored_size > kMaxWholeFileSize ||
      entry.size > kMaxWholeFileSize) {
    return fail("entry is too large to read");
  }

  Key key{};
  if (IsEncrypted()) {
    std::lock_guard lock(key_mutex_);
    if (!has_key_) return fail("pack is encrypted; no decryption key set");
    key = encryption_key_;
  }

  if (entry.compression == Compression::kZstdSolid) {
    const auto block_index = static_cast<uint32_t>(entry.offset >> 32);
    const size_t offset_in_block =
        static_cast<size_t>(entry.offset & 0xFFFFFFFFull);
    const size_t entry_size = static_cast<size_t>(entry.size);

    std::vector<uint8_t> data;
    bool hit = false;
    {
      std::lock_guard cache_lock(cache_mutex_);
      if (cached_block_index_ == block_index &&
          offset_in_block <= cached_block_.size() &&
          entry_size <= cached_block_.size() - offset_in_block) {
        data.assign(cached_block_.begin() + offset_in_block,
                    cached_block_.begin() + offset_in_block + entry_size);
        hit = true;
      }
    }
    if (!hit) {
      std::string block_error;
      auto block_data = ReadSolidBlock(block_index, &block_error);
      if (!block_data) return fail(std::move(block_error));
      if (offset_in_block > block_data->size() ||
          entry_size > block_data->size() - offset_in_block) {
        return fail("entry lies outside its solid block");
      }
      data.assign(block_data->begin() + offset_in_block,
                  block_data->begin() + offset_in_block + entry_size);
      std::lock_guard cache_lock(cache_mutex_);
      cached_block_index_ = block_index;
      cached_block_ = std::move(*block_data);
    }
    if (Crc32(data) != entry.crc32) return fail("checksum mismatch");
    if (version_ >= kVersion) {
      const Blake3Digest digest = detail::Blake3Hash(data.data(), data.size());
      if (!ConstantTimeEqual(digest.data(), entry.blake3.data(),
                             digest.size())) {
        return fail("integrity checksum mismatch");
      }
    }
    return data;
  }

  // zlib cannot expand data by more than about 1032:1, so a larger claimed
  // size is a lie meant to make us allocate the output buffer.
  if (entry.compression == Compression::kZlib &&
      entry.size / 1032 > entry.stored_size) {
    return fail("entry is corrupt");
  }

  std::string slice_error;
  auto stored =
      ReadArchiveSlice(entry.archive, entry.offset, entry.stored_size,
                       "entry lies outside its archive", &slice_error);
  if (!stored) return fail(std::move(slice_error));

  if (IsEncrypted() && !stored->empty()) {
    const auto nonce =
        detail::DeriveBlobNonce(nonce_salt_, entry.archive, entry.offset);
    detail::ChaCha20ApplyKeystream(key, nonce, stored->data(), stored->size());
  }

  std::vector<uint8_t> data;
  if (entry.compression == Compression::kZlib) {
    auto decoded = DecompressZlib(*stored, entry.size);
    if (!decoded) return fail("data is corrupt");
    data = std::move(*decoded);
  } else if (entry.compression == Compression::kZstd) {
    auto decoded = DecompressZstd(*stored, entry.size);
    if (!decoded) return fail("data is corrupt");
    data = std::move(*decoded);
  } else {
    if (stored->size() != entry.size) return fail("data is corrupt");
    data = std::move(*stored);
  }
  if (Crc32(data) != entry.crc32) return fail("checksum mismatch");
  if (version_ >= kVersion) {
    const Blake3Digest digest = detail::Blake3Hash(data.data(), data.size());
    if (!ConstantTimeEqual(digest.data(), entry.blake3.data(), digest.size())) {
      return fail("integrity checksum mismatch");
    }
  }
  return data;
}

std::optional<std::vector<uint8_t>> Reader::Read(std::string_view path,
                                                 std::string* error) const {
  const Entry* entry = Find(path);
  if (!entry) {
    if (error) *error = std::string(path) + ": not in the pack";
    return std::nullopt;
  }
  return ReadEntry(*entry, path, error);
}

std::optional<std::vector<uint8_t>> Reader::ReadByHash(
    uint64_t path_hash, std::string* error) const {
  const Entry* entry = FindByHash(path_hash);
  if (!entry) {
    if (error) *error = std::format("{:#018x}: not in the pack", path_hash);
    return std::nullopt;
  }
  const std::string label = entry->path.empty()
                                ? std::format("{:#018x}", path_hash)
                                : entry->path;
  return ReadEntry(*entry, label, error);
}

bool Reader::VerifyAll(std::string* error) const {
  for (uint32_t i = 0; i < solid_blocks_.size(); ++i) {
    if (!ReadSolidBlock(i, error)) return false;
  }
  for (const Entry& entry : entries_) {
    const std::string label = entry.path.empty()
                                  ? std::format("{:#018x}", entry.path_hash)
                                  : entry.path;
    if (!ReadEntry(entry, label, error)) return false;
  }
  return true;
}

}  // namespace Mercury::mpack
