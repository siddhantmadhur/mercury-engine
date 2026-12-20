// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mpack_test_writer.h"

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <system_error>
#include <thread>
#include <unordered_set>

#include "pack/mpack_crypto.h"

namespace Mercury::mpack {

namespace {

constexpr char kMagic[4] = {'M', 'P', 'A', 'K'};
constexpr char kIndexMagic[4] = {'M', 'I', 'D', 'X'};
constexpr size_t kHeaderSize = 32;
constexpr uint32_t kMinBuckets = 16;
constexpr uint64_t kAlignment = 16;
constexpr double kMinCompressionRatio = 0.95;
constexpr uint64_t kMaxSolidEntryBytes = 1ull << 20;
constexpr uint64_t kMaxSolidBlockBytes = 4ull << 20;
constexpr uint64_t kMaxWholeFileSize = 2ull * 1024 * 1024 * 1024;

NonceSalt GenerateRandomSalt() {
  std::random_device rd;
  NonceSalt salt{};
  for (size_t i = 0; i < salt.size(); i += 4) {
    const uint32_t v = rd();
    for (size_t j = 0; j < 4 && i + j < salt.size(); ++j) {
      salt[i + j] = static_cast<uint8_t>((v >> (8 * j)) & 0xFFu);
    }
  }
  return salt;
}

int ZstdLevelFor(CompressionLevel level) {
  switch (level) {
    case CompressionLevel::kNone:
      return 0;
    case CompressionLevel::kFast:
      return 1;
    case CompressionLevel::kBalanced:
      return 3;
    case CompressionLevel::kMax:
      return 19;
  }
  return 3;
}

bool IsAlreadyCompressedExtension(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.rfind('.');
  if (dot == std::string_view::npos ||
      (slash != std::string_view::npos && dot < slash)) {
    return false;
  }
  std::string ext(path.substr(dot));
  for (char& c : ext) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  for (std::string_view compressed_ext :
       {".png",  ".jpg",  ".jpeg", ".webp", ".gif",  ".ktx2",  ".mp3", ".ogg",
        ".opus", ".aac",  ".m4a",  ".mp4",  ".webm", ".mov",   ".zip", ".gz",
        ".tgz",  ".bz2",  ".xz",   ".7z",   ".zst",  ".woff2", ".mpk",
        ".mpack"}) {
    if (ext == compressed_ext) return true;
  }
  return false;
}

struct Header {
  uint32_t version = kVersion;
  uint16_t archive_index = 0;
  uint16_t archive_count = 0;
  uint32_t flags = 0;
  NonceSalt nonce_salt{};
};

class ByteWriter {
 public:
  void U8(uint8_t value) { bytes_.push_back(value); }
  void U16(uint16_t value) { Le(value, 2); }
  void U32(uint32_t value) { Le(value, 4); }
  void U64(uint64_t value) { Le(value, 8); }
  void Raw(const void* data, size_t size) {
    auto* p = static_cast<const uint8_t*>(data);
    bytes_.insert(bytes_.end(), p, p + size);
  }
  const std::vector<uint8_t>& Bytes() const { return bytes_; }

 private:
  void Le(uint64_t value, int size) {
    for (int i = 0; i < size; i++) bytes_.push_back((value >> (8 * i)) & 0xFF);
  }
  std::vector<uint8_t> bytes_;
};

uint32_t BucketCount(size_t entries) {
  uint64_t buckets = kMinBuckets;
  const uint64_t target = static_cast<uint64_t>(entries) * 2;
  while (buckets < target) {
    if (buckets > (1ull << 31)) return 0;
    buckets *= 2;
  }
  return static_cast<uint32_t>(buckets);
}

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

std::vector<uint8_t> EncodeHeaderV2(const Header& header) {
  ByteWriter out;
  out.Raw(kMagic, 4);
  out.U32(kVersion);
  out.U16(header.archive_index);
  out.U16(header.archive_count);
  out.U32(header.flags);
  out.Raw(header.nonce_salt.data(), header.nonce_salt.size());
  const uint32_t crc = Crc32Bytes(out.Bytes().data(), out.Bytes().size());
  out.U32(crc);
  return out.Bytes();
}

std::optional<std::vector<uint8_t>> CompressZstd(ZSTD_CCtx* cctx,
                                                 int zstd_level,
                                                 const uint8_t* data,
                                                 size_t size) {
  if (size == 0 || size > UINT32_MAX || zstd_level <= 0) return std::nullopt;
  const size_t bound = ZSTD_compressBound(size);
  if (ZSTD_isError(bound)) return std::nullopt;
  std::vector<uint8_t> out(bound);
  const size_t written =
      cctx ? ZSTD_compress2(cctx, out.data(), out.size(), data, size)
           : ZSTD_compress(out.data(), out.size(), data, size, zstd_level);
  if (ZSTD_isError(written)) return std::nullopt;
  out.resize(written);
  return out;
}

std::optional<std::vector<uint8_t>> CompressZstd(
    ZSTD_CCtx* cctx, int zstd_level, const std::vector<uint8_t>& data) {
  return CompressZstd(cctx, zstd_level, data.data(), data.size());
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

uint64_t AlignUp(uint64_t value) {
  return (value + kAlignment - 1) / kAlignment * kAlignment;
}

}  // namespace

void Writer::Add(std::string path, std::filesystem::path source) {
  sources_[std::move(path)] = Source{std::move(source), std::nullopt};
}

void Writer::AddBytes(std::string path, std::vector<uint8_t> data) {
  sources_[std::move(path)] = Source{{}, std::move(data)};
}

bool Writer::Write(const std::filesystem::path& dir, std::string_view base_name,
                   uint64_t max_archive_bytes, std::string* error,
                   const std::atomic<bool>* cancel,
                   const ProgressCallback& progress) const {
  WriteOptions options;
  options.max_archive_bytes = max_archive_bytes;
  options.compression = CompressionLevel::kBalanced;
  options.cancel = cancel;
  options.progress = progress;
  return Write(dir, base_name, options, error);
}

bool Writer::Write(const std::filesystem::path& dir, std::string_view base_name,
                   const WriteOptions& options, std::string* error) const {
  const uint64_t max_archive_bytes = options.max_archive_bytes;
  const int zstd_level = ZstdLevelFor(options.compression);
  const std::atomic<bool>* cancel = options.cancel;
  const ProgressCallback& progress = options.progress;
  const bool encrypted = options.encryption_key.has_value();
  const bool strip_paths = options.strip_paths;

  auto fail = [&](std::string message) {
    if (error) *error = std::move(message);
    return false;
  };
  auto cancelled = [&]() {
    return cancel && cancel->load(std::memory_order_relaxed);
  };

  if (strip_paths) {
    std::unordered_set<uint64_t> seen_hashes;
    seen_hashes.reserve(sources_.size());
    for (const auto& [path, source] : sources_) {
      (void)source;
      if (!IsValidEntryPath(path)) {
        return fail("invalid pack path \"" + path + "\"");
      }
      const uint64_t h = HashPath(path);
      if (!seen_hashes.insert(h).second) {
        return fail("path hash collision for \"" + path + "\"");
      }
    }
  }

  uint32_t flags = 0;
  if (encrypted) flags |= kFlagEncrypted;
  if (strip_paths) flags |= kFlagStripPaths;

  NonceSalt nonce_salt{};
  std::array<uint8_t, 16> key_check{};
  if (encrypted) {
    nonce_salt =
        options.nonce_salt ? *options.nonce_salt : GenerateRandomSalt();
    key_check = detail::ComputeKeyCheck(*options.encryption_key, nonce_salt);
  }

  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return fail("could not create " + dir.string() + ": " + ec.message());

  std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> cctx(
      zstd_level > 0 ? ZSTD_createCCtx() : nullptr, ZSTD_freeCCtx);
  if (cctx) {
    (void)ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_compressionLevel,
                                 zstd_level);
    const unsigned hw = std::thread::hardware_concurrency();
    const int workers =
        static_cast<int>(std::clamp<unsigned>(hw == 0 ? 1u : hw, 1u, 4u));
    (void)ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_nbWorkers, workers);
  }

  const size_t total_files = sources_.size();
  uint64_t total_bytes = 0;
  for (const auto& [path, source] : sources_) {
    (void)path;
    if (source.bytes) {
      total_bytes += source.bytes->size();
    } else {
      std::error_code sz_ec;
      const uintmax_t sz = std::filesystem::file_size(source.file, sz_ec);
      if (!sz_ec) total_bytes += sz;
    }
  }

  struct SolidBlock {
    uint16_t archive = 0;
    uint32_t crc32 = 0;
    uint64_t offset = 0;
    uint64_t stored_size = 0;
    uint64_t size = 0;
    Blake3Digest blake3{};
  };
  std::vector<Entry> entries;
  entries.reserve(sources_.size());
  std::vector<SolidBlock> solid_blocks;
  std::ofstream out;
  std::filesystem::path out_path;
  int archive = -1;
  uint64_t pos = 0;
  bool archive_has_data = false;

  auto open_next = [&]() {
    out.close();
    archive++;
    if (archive > UINT16_MAX) return fail("too many archives");
    out_path = ArchivePath(dir, base_name, archive);
    std::error_code st_ec;
    const auto st = std::filesystem::symlink_status(out_path, st_ec);
    if (!st_ec && st.type() != std::filesystem::file_type::not_found &&
        std::filesystem::is_symlink(st)) {
      std::filesystem::remove(out_path, st_ec);
      if (st_ec) {
        return fail("refusing to write archive through symlink " +
                    out_path.string());
      }
    }
    out.open(out_path, std::ios::binary | std::ios::trunc);
    const std::vector<uint8_t> blank(kHeaderSize, 0);
    out.write(reinterpret_cast<const char*>(blank.data()), blank.size());
    if (!out) return fail("could not write " + out_path.string());
    pos = kHeaderSize;
    archive_has_data = false;
    return true;
  };
  auto abort_cancelled = [&]() {
    out.close();
    std::error_code rm_ec;
    for (int i = 0; i <= archive; i++) {
      std::filesystem::remove(ArchivePath(dir, base_name, i), rm_ec);
    }
    std::filesystem::remove(IndexPath(dir, base_name), rm_ec);
    return fail("cancelled");
  };
  if (cancelled()) return abort_cancelled();
  if (!open_next()) return false;

  auto write_blob = [&](const uint8_t* bytes, size_t size,
                        uint16_t& out_archive, uint64_t& out_offset) {
    uint64_t offset = AlignUp(pos);
    if (max_archive_bytes != 0 && archive_has_data &&
        offset + size > max_archive_bytes) {
      if (!open_next()) return false;
      offset = AlignUp(pos);
    }
    const std::vector<char> padding(offset - pos, 0);
    if (!padding.empty()) {
      out.write(padding.data(), padding.size());
    }
    const uint16_t archive_idx = static_cast<uint16_t>(archive);
    if (size > 0) {
      if (encrypted) {
        std::vector<uint8_t> cipher(bytes, bytes + size);
        const auto nonce =
            detail::DeriveBlobNonce(nonce_salt, archive_idx, offset);
        detail::ChaCha20ApplyKeystream(*options.encryption_key, nonce,
                                       cipher.data(), cipher.size());
        out.write(reinterpret_cast<const char*>(cipher.data()), cipher.size());
      } else {
        out.write(reinterpret_cast<const char*>(bytes), size);
      }
    }
    if (!out) return fail("could not write " + out_path.string());
    out_archive = archive_idx;
    out_offset = offset;
    pos = offset + size;
    archive_has_data = true;
    return true;
  };

  struct PendingItem {
    std::string path;
    uint64_t path_hash = 0;
    std::vector<uint8_t> data;
    std::vector<uint8_t> compressed;
    uint32_t crc32 = 0;
    Blake3Digest blake3{};
  };
  std::vector<PendingItem> pending;
  uint64_t pending_raw_bytes = 0;
  uint64_t pending_indiv_bytes = 0;

  auto flush_pending = [&]() -> bool {
    if (pending.empty()) return true;
    if (cancelled()) return abort_cancelled();
    auto write_individual = [&]() {
      for (const PendingItem& item : pending) {
        Entry entry;
        entry.path = item.path;
        entry.path_hash = item.path_hash;
        entry.size = item.data.size();
        entry.crc32 = item.crc32;
        entry.blake3 = item.blake3;
        entry.compression = Compression::kZstd;
        entry.stored_size = item.compressed.size();
        if (!write_blob(item.compressed.data(), item.compressed.size(),
                        entry.archive, entry.offset)) {
          return false;
        }
        entries.push_back(std::move(entry));
      }
      return true;
    };

    bool wrote = false;
    if (pending.size() >= 2 && pending_raw_bytes <= kMaxSolidBlockBytes) {
      std::vector<uint8_t> solid_raw;
      solid_raw.reserve(static_cast<size_t>(pending_raw_bytes));
      for (const PendingItem& item : pending) {
        solid_raw.insert(solid_raw.end(), item.data.begin(), item.data.end());
      }
      auto solid_compressed = CompressZstd(cctx.get(), zstd_level, solid_raw);
      const bool fits_archive =
          max_archive_bytes == 0 ||
          (solid_compressed && solid_compressed->size() <= max_archive_bytes);
      if (solid_compressed && solid_compressed->size() < pending_indiv_bytes &&
          fits_archive) {
        SolidBlock block;
        block.crc32 = Crc32(solid_raw);
        block.blake3 = detail::Blake3Hash(solid_raw.data(), solid_raw.size());
        block.stored_size = solid_compressed->size();
        block.size = solid_raw.size();
        if (!write_blob(solid_compressed->data(), solid_compressed->size(),
                        block.archive, block.offset)) {
          return false;
        }
        const uint32_t block_index = static_cast<uint32_t>(solid_blocks.size());
        solid_blocks.push_back(block);
        uint64_t offset_in_block = 0;
        for (const PendingItem& item : pending) {
          Entry entry;
          entry.path = item.path;
          entry.path_hash = item.path_hash;
          entry.archive = block.archive;
          entry.offset =
              (static_cast<uint64_t>(block_index) << 32) | offset_in_block;
          entry.stored_size = 0;
          entry.size = item.data.size();
          entry.compression = Compression::kZstdSolid;
          entry.crc32 = item.crc32;
          entry.blake3 = item.blake3;
          offset_in_block += item.data.size();
          entries.push_back(std::move(entry));
        }
        wrote = true;
      }
    }
    if (!wrote && !write_individual()) return false;
    pending.clear();
    pending_raw_bytes = 0;
    pending_indiv_bytes = 0;
    return true;
  };

  size_t done_files = 0;
  uint64_t done_bytes = 0;
  for (const auto& [path, source] : sources_) {
    if (cancelled()) return abort_cancelled();
    if (!IsValidEntryPath(path))
      return fail("invalid pack path \"" + path + "\"");
    std::optional<std::vector<uint8_t>> loaded;
    if (!source.bytes) {
      loaded = ReadWholeFile(source.file);
      if (!loaded) return fail("could not read " + source.file.string());
    }
    const std::vector<uint8_t>& data = source.bytes ? *source.bytes : *loaded;

    const uint64_t path_hash = HashPath(path);
    const uint32_t crc = Crc32(data);
    const Blake3Digest blake3 = detail::Blake3Hash(data.data(), data.size());
    std::optional<std::vector<uint8_t>> compressed;
    if (zstd_level > 0 && !IsAlreadyCompressedExtension(path)) {
      compressed = CompressZstd(cctx.get(), zstd_level, data);
    }
    const bool use_compressed =
        compressed && compressed->size() <= data.size() * kMinCompressionRatio;

    if (use_compressed && data.size() <= kMaxSolidEntryBytes) {
      const bool would_exceed_block =
          !pending.empty() &&
          pending_raw_bytes + data.size() > kMaxSolidBlockBytes;
      const bool would_exceed_archive =
          max_archive_bytes != 0 && !pending.empty() &&
          pending_indiv_bytes + compressed->size() > max_archive_bytes;
      if ((would_exceed_block || would_exceed_archive) && !flush_pending()) {
        return false;
      }
      PendingItem item;
      item.path = path;
      item.path_hash = path_hash;
      item.data = data;
      item.compressed = std::move(*compressed);
      item.crc32 = crc;
      item.blake3 = blake3;
      pending_raw_bytes += item.data.size();
      pending_indiv_bytes += item.compressed.size();
      pending.push_back(std::move(item));
    } else {
      if (!flush_pending()) return false;

      Entry entry;
      entry.path = path;
      entry.path_hash = path_hash;
      entry.size = data.size();
      entry.crc32 = crc;
      entry.blake3 = blake3;
      const std::vector<uint8_t>& stored = use_compressed ? *compressed : data;
      entry.compression =
          use_compressed ? Compression::kZstd : Compression::kStored;
      entry.stored_size = stored.size();
      if (!write_blob(stored.data(), stored.size(), entry.archive,
                      entry.offset)) {
        return false;
      }
      entries.push_back(std::move(entry));
    }

    done_files++;
    done_bytes += data.size();
    if (progress) {
      progress(WriteProgress{done_files, total_files, done_bytes, total_bytes,
                             path});
    }
  }
  if (!flush_pending()) return false;
  if (cancelled()) return abort_cancelled();
  out.close();
  const int archive_count = archive + 1;

  if (strip_paths) {
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) {
                return a.path_hash < b.path_hash;
              });
  } else {
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.path < b.path; });
  }

  ByteWriter strings;
  ByteWriter records;
  const uint32_t bucket_count = BucketCount(entries.size());
  if (bucket_count == 0) return fail("too many entries for index");
  std::vector<uint32_t> buckets(bucket_count, 0);
  for (size_t i = 0; i < entries.size(); i++) {
    const Entry& entry = entries[i];
    const uint64_t hash = entry.path_hash;
    for (uint32_t b = hash & (bucket_count - 1);;
         b = (b + 1) & (bucket_count - 1)) {
      if (buckets[b] == 0) {
        buckets[b] = static_cast<uint32_t>(i + 1);
        break;
      }
    }
    records.U64(hash);
    if (strip_paths) {
      records.U32(0);
      records.U16(0);
    } else {
      records.U32(static_cast<uint32_t>(strings.Bytes().size()));
      records.U16(static_cast<uint16_t>(entry.path.size()));
      strings.Raw(entry.path.data(), entry.path.size());
    }
    records.U16(entry.archive);
    records.U64(entry.offset);
    records.U64(entry.stored_size);
    records.U64(entry.size);
    records.U8(static_cast<uint8_t>(entry.compression));
    records.U8(0);
    records.U16(0);
    records.U32(entry.crc32);
    records.Raw(entry.blake3.data(), entry.blake3.size());
  }
  if (strings.Bytes().size() > UINT32_MAX) return fail("too many paths");

  ByteWriter blocks_writer;
  for (const SolidBlock& block : solid_blocks) {
    blocks_writer.U16(block.archive);
    blocks_writer.U16(0);
    blocks_writer.U32(block.crc32);
    blocks_writer.U64(block.offset);
    blocks_writer.U64(block.stored_size);
    blocks_writer.U64(block.size);
    blocks_writer.Raw(block.blake3.data(), block.blake3.size());
  }

  ByteWriter index;
  index.Raw(kIndexMagic, 4);
  index.U32(kVersion);
  index.U32(static_cast<uint32_t>(archive_count));
  index.U32(static_cast<uint32_t>(entries.size()));
  index.U32(bucket_count);
  index.U32(static_cast<uint32_t>(solid_blocks.size()));
  index.U64(strings.Bytes().size());
  index.U32(flags);
  index.Raw(nonce_salt.data(), nonce_salt.size());
  index.Raw(key_check.data(), key_check.size());
  for (const uint32_t bucket : buckets) index.U32(bucket);
  index.Raw(records.Bytes().data(), records.Bytes().size());
  index.Raw(strings.Bytes().data(), strings.Bytes().size());
  index.Raw(blocks_writer.Bytes().data(), blocks_writer.Bytes().size());

  const Blake3Digest index_hash =
      detail::Blake3Hash(index.Bytes().data(), index.Bytes().size());
  index.Raw(index_hash.data(), index_hash.size());

  const auto index_path = IndexPath(dir, base_name);
  {
    std::error_code st_ec;
    const auto st = std::filesystem::symlink_status(index_path, st_ec);
    if (!st_ec && st.type() != std::filesystem::file_type::not_found &&
        std::filesystem::is_symlink(st)) {
      std::filesystem::remove(index_path, st_ec);
      if (st_ec) {
        return fail("refusing to write index through symlink " +
                    index_path.string());
      }
    }
    std::ofstream file(index_path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(index.Bytes().data()),
               index.Bytes().size());
    if (!file) return fail("could not write " + index_path.string());
  }

  for (int i = 0; i < archive_count; i++) {
    Header header;
    header.version = kVersion;
    header.archive_index = static_cast<uint16_t>(i);
    header.archive_count = static_cast<uint16_t>(archive_count);
    header.flags = flags;
    header.nonce_salt = nonce_salt;
    const auto path = ArchivePath(dir, base_name, i);
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    const auto bytes = EncodeHeaderV2(header);
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!file) return fail("could not write " + path.string());
  }
  return true;
}

}  // namespace Mercury::mpack
