// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mpack.h"

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <format>
#include <system_error>
#include <thread>

namespace Mercury::mpack {

namespace {

constexpr char kMagic[4] = {'M', 'P', 'A', 'K'};
constexpr char kIndexMagic[4] = {'M', 'I', 'D', 'X'};
constexpr size_t kHeaderSize = 32;
constexpr size_t kIndexHeaderSize = 32;
constexpr size_t kIndexEntrySize = 48;
constexpr size_t kSolidBlockEntrySize = 32;
// Load factor of the index's hash table is at most 1/2.
constexpr uint32_t kMinBuckets = 16;
constexpr uint64_t kAlignment = 16;
// Compressed bytes are only kept when they save at least this much, so
// incompressible blobs are stored verbatim.
constexpr double kMinCompressionRatio = 0.95;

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
// Small/medium compressible files are batched into solid zstd blocks so
// similar assets (like compiled .filamat shader variants) share a dictionary.
constexpr uint64_t kMaxSolidEntryBytes = 1ull << 20;
constexpr uint64_t kMaxSolidBlockBytes = 4ull << 20;
constexpr uint64_t kMaxSolidBlockCap = 16ull << 20;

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
       {".png",  ".jpg", ".jpeg", ".webp", ".gif",  ".ktx2",  ".mp3",  ".ogg",
        ".opus", ".aac", ".m4a",  ".mp4",  ".webm", ".mov",   ".zip",  ".gz",
        ".tgz",  ".bz2", ".xz",   ".7z",   ".zst",  ".woff2", ".mpack"}) {
    if (ext == compressed_ext) return true;
  }
  return false;
}

struct Header {
  uint32_t version = kVersion;
  uint16_t archive_index = 0;
  uint16_t archive_count = 0;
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

class ByteReader {
 public:
  ByteReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool Ok() const { return ok_; }
  uint8_t U8() { return static_cast<uint8_t>(Le(1)); }
  uint16_t U16() { return static_cast<uint16_t>(Le(2)); }
  uint32_t U32() { return static_cast<uint32_t>(Le(4)); }
  uint64_t U64() { return Le(8); }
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

std::vector<uint8_t> EncodeHeader(const Header& header) {
  ByteWriter out;
  out.Raw(kMagic, 4);
  out.U32(header.version);
  out.U16(header.archive_index);
  out.U16(header.archive_count);
  for (int i = 0; i < 16; i++) out.U8(0);
  return out.Bytes();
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

namespace {

// Whole-file reads allocate what the file header reports; refuse sizes large
// enough to make that allocation fail instead of crashing.
constexpr uint64_t kMaxWholeFileSize = 2ull * 1024 * 1024 * 1024;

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
  // Inflate in steps instead of allocating the claimed size up front: a
  // tiny stream that claims gigabytes only costs what it really produces.
  z_stream stream = {};
  if (inflateInit(&stream) != Z_OK) return std::nullopt;
  stream.next_in = const_cast<Bytef*>(stored.data());
  stream.avail_in = static_cast<uInt>(stored.size());
  std::vector<uint8_t> data;
  constexpr size_t kStep = 1 << 20;
  int status = Z_OK;
  while (status == Z_OK) {
    const size_t used = data.size();
    if (used >= expected_size) break;  // more output than the index claims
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
  // The size comes from the file itself; a corrupt or hostile one should not
  // be able to ask for an unbounded allocation.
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

  auto fail = [&](std::string message) {
    if (error) *error = std::move(message);
    return false;
  };
  auto cancelled = [&]() {
    return cancel && cancel->load(std::memory_order_relaxed);
  };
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
    out.write(padding.data(), padding.size());
    if (size > 0) {
      out.write(reinterpret_cast<const char*>(bytes), size);
    }
    if (!out) return fail("could not write " + out_path.string());
    out_archive = static_cast<uint16_t>(archive);
    out_offset = offset;
    pos = offset + size;
    archive_has_data = true;
    return true;
  };

  struct PendingItem {
    std::string path;
    std::vector<uint8_t> data;
    std::vector<uint8_t> compressed;
    uint32_t crc32 = 0;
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
        entry.size = item.data.size();
        entry.crc32 = item.crc32;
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
          entry.archive = block.archive;
          entry.offset =
              (static_cast<uint64_t>(block_index) << 32) | offset_in_block;
          entry.stored_size = 0;
          entry.size = item.data.size();
          entry.compression = Compression::kZstdSolid;
          entry.crc32 = item.crc32;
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

    const uint32_t crc = Crc32(data);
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
      item.data = data;
      item.compressed = std::move(*compressed);
      item.crc32 = crc;
      pending_raw_bytes += item.data.size();
      pending_indiv_bytes += item.compressed.size();
      pending.push_back(std::move(item));
    } else {
      if (!flush_pending()) return false;

      Entry entry;
      entry.path = path;
      entry.size = data.size();
      entry.crc32 = crc;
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

  // Entries may have been deferred through pending solid batches, so keep
  // entries sorted by path for reproducible indexes.
  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.path < b.path; });

  // The index is its own file: a hash table of path hashes, then the
  // entries, then their paths, and any solid block records.
  ByteWriter strings;
  ByteWriter records;
  const uint32_t bucket_count = BucketCount(entries.size());
  if (bucket_count == 0) return fail("too many entries for index");
  std::vector<uint32_t> buckets(bucket_count, 0);
  for (size_t i = 0; i < entries.size(); i++) {
    const Entry& entry = entries[i];
    const uint64_t hash = HashPath(entry.path);
    for (uint32_t b = hash & (bucket_count - 1);;
         b = (b + 1) & (bucket_count - 1)) {
      if (buckets[b] == 0) {
        buckets[b] = static_cast<uint32_t>(i + 1);
        break;
      }
    }
    records.U64(hash);
    records.U32(static_cast<uint32_t>(strings.Bytes().size()));
    records.U16(static_cast<uint16_t>(entry.path.size()));
    records.U16(entry.archive);
    records.U64(entry.offset);
    records.U64(entry.stored_size);
    records.U64(entry.size);
    records.U8(static_cast<uint8_t>(entry.compression));
    records.U8(0);
    records.U16(0);
    records.U32(entry.crc32);
    strings.Raw(entry.path.data(), entry.path.size());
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
  }
  ByteWriter index;
  index.Raw(kIndexMagic, 4);
  index.U32(kVersion);
  index.U32(static_cast<uint32_t>(archive_count));
  index.U32(static_cast<uint32_t>(entries.size()));
  index.U32(bucket_count);
  index.U32(static_cast<uint32_t>(solid_blocks.size()));
  index.U64(strings.Bytes().size());
  for (const uint32_t bucket : buckets) index.U32(bucket);
  index.Raw(records.Bytes().data(), records.Bytes().size());
  index.Raw(strings.Bytes().data(), strings.Bytes().size());
  index.Raw(blocks_writer.Bytes().data(), blocks_writer.Bytes().size());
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
    header.archive_index = static_cast<uint16_t>(i);
    header.archive_count = static_cast<uint16_t>(archive_count);
    const auto path = ArchivePath(dir, base_name, i);
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    const auto bytes = EncodeHeader(header);
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!file) return fail("could not write " + path.string());
  }
  return true;
}

std::shared_ptr<Reader> Reader::Open(const std::filesystem::path& archive0,
                                     std::string* error) {
  auto fail = [&](std::string message) -> std::shared_ptr<Reader> {
    if (error) *error = archive0.string() + ": " + message;
    return nullptr;
  };
  auto file = std::make_unique<std::ifstream>(archive0, std::ios::binary);
  if (!*file) return fail("could not open");

  uint8_t raw_header[kHeaderSize];
  if (!file->read(reinterpret_cast<char*>(raw_header), kHeaderSize)) {
    return fail("not an .mpack archive");
  }
  ByteReader header_reader(raw_header, kHeaderSize);
  if (!header_reader.Magic()) return fail("not an .mpack archive");
  Header header;
  header.version = header_reader.U32();
  header.archive_index = header_reader.U16();
  header.archive_count = header_reader.U16();
  if (header.version != kVersion) {
    return fail(std::format("unsupported version {}", header.version));
  }
  if (header.archive_index != 0) {
    return fail("is a data archive; open the pack's first .mpack file");
  }

  const auto dir = archive0.parent_path();
  const auto base_name = archive0.stem().string();
  const auto index_path = IndexPath(dir, base_name);
  auto index = ReadWholeFile(index_path);
  if (!index) return fail("could not read " + index_path.filename().string());
  ByteReader in(index->data(), index->size());
  if (!in.Magic(kIndexMagic)) return fail("index is not a .mindex file");
  const uint32_t version = in.U32();
  const uint32_t archive_count = in.U32();
  const uint32_t entry_count = in.U32();
  const uint32_t bucket_count = in.U32();
  const uint32_t solid_block_count = in.U32();
  const uint64_t strings_size = in.U64();
  if (!in.Ok() || version != kVersion) return fail("unsupported index version");
  if (archive_count == 0 || archive_count != header.archive_count ||
      bucket_count == 0 || (bucket_count & (bucket_count - 1)) != 0 ||
      bucket_count <= entry_count) {
    return fail("index does not match the archive");
  }
  const uint64_t table_size = uint64_t{bucket_count} * 4;
  const uint64_t records_size = uint64_t{entry_count} * kIndexEntrySize;
  const uint64_t solid_table_size =
      uint64_t{solid_block_count} * kSolidBlockEntrySize;
  // strings_size comes straight from the file, so compare by subtraction: a
  // sum could wrap around and match the real size. table_size, records_size
  // and solid_table_size cannot overflow uint64_t and requiring them to fit in
  // the file bounds the counts before anything is allocated from them.
  const uint64_t index_size = index->size();
  if (index_size < kIndexHeaderSize ||
      table_size > index_size - kIndexHeaderSize ||
      records_size > index_size - kIndexHeaderSize - table_size ||
      solid_table_size >
          index_size - kIndexHeaderSize - table_size - records_size ||
      strings_size != index_size - kIndexHeaderSize - table_size -
                          records_size - solid_table_size) {
    return fail("index is truncated");
  }

  std::shared_ptr<Reader> reader(new Reader());
  reader->dir_ = dir;
  reader->base_name_ = base_name;
  reader->buckets_.resize(bucket_count);
  for (auto& bucket : reader->buckets_) bucket = in.U32();

  if (solid_block_count > 0) {
    const size_t solid_offset = static_cast<size_t>(
        kIndexHeaderSize + table_size + records_size + strings_size);
    ByteReader block_reader(index->data() + solid_offset,
                            static_cast<size_t>(solid_table_size));
    reader->solid_blocks_.reserve(solid_block_count);
    for (uint32_t i = 0; i < solid_block_count; i++) {
      SolidBlock block;
      block.archive = block_reader.U16();
      const uint16_t flags = block_reader.U16();
      block.crc32 = block_reader.U32();
      block.offset = block_reader.U64();
      block.stored_size = block_reader.U64();
      block.size = block_reader.U64();
      if (!block_reader.Ok() || flags != 0 || block.archive >= archive_count ||
          block.size == 0 || block.size > kMaxSolidBlockCap ||
          block.stored_size == 0 || block.stored_size > kMaxWholeFileSize) {
        return fail("index solid block is corrupt");
      }
      reader->solid_blocks_.push_back(block);
    }
  }

  const uint8_t* strings =
      index->data() + kIndexHeaderSize + table_size + records_size;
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
    in.U8();
    in.U16();
    entry.crc32 = in.U32();
    if (!in.Ok() || path_offset > strings_size ||
        path_length > strings_size - path_offset) {
      return fail("index is corrupt");
    }
    entry.path.assign(reinterpret_cast<const char*>(strings) + path_offset,
                      path_length);
    if (compression > static_cast<uint8_t>(Compression::kZstdSolid) ||
        entry.archive >= archive_count || !IsValidEntryPath(entry.path) ||
        HashPath(entry.path) != hash) {
      return fail("index entry \"" + entry.path + "\" is corrupt");
    }
    entry.compression = static_cast<Compression>(compression);
    if (entry.compression == Compression::kZstdSolid) {
      const uint64_t block_index = entry.offset >> 32;
      const uint64_t offset_in_block = entry.offset & 0xFFFFFFFFull;
      if (block_index >= reader->solid_blocks_.size()) {
        return fail("index entry \"" + entry.path + "\" is corrupt");
      }
      const SolidBlock& block = reader->solid_blocks_[block_index];
      if (entry.archive != block.archive || entry.size > block.size ||
          offset_in_block > block.size - entry.size) {
        return fail("index entry \"" + entry.path + "\" is corrupt");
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

const Entry* Reader::Find(std::string_view path) const {
  const uint64_t mask = buckets_.size() - 1;
  uint64_t b = HashPath(path) & mask;
  // Open() guarantees an empty bucket; the bound keeps a bad table from ever
  // spinning forever.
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

std::optional<std::vector<uint8_t>> Reader::ReadArchiveSlice(
    uint16_t archive_index, uint64_t offset, uint64_t size,
    const char* outside_error, std::string* error) const {
  std::vector<uint8_t> stored;
  std::lock_guard lock(mutex_);
  auto& archive = archives_[archive_index];
  if (!archive) {
    archive = std::make_unique<std::ifstream>(
        ArchivePath(dir_, base_name_, archive_index), std::ios::binary);
  }
  archive->clear();
  if (!archive->is_open()) {
    archive.reset();  // try again next time instead of caching a dead stream
    if (error) {
      *error = std::format(
          "could not read {}",
          ArchivePath(dir_, base_name_, archive_index).filename().string());
    }
    return std::nullopt;
  }
  // The index is untrusted: the slice has to lie inside the archive before
  // a buffer is sized from it.
  archive->seekg(0, std::ios::end);
  const auto archive_size = static_cast<int64_t>(archive->tellg());
  archive->clear();
  if (archive_size < 0 || offset > static_cast<uint64_t>(archive_size) ||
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
      *error = std::format(
          "could not read {}",
          ArchivePath(dir_, base_name_, archive_index).filename().string());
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

  std::string slice_error;
  auto stored =
      ReadArchiveSlice(block.archive, block.offset, block.stored_size,
                       "solid block lies outside its archive", &slice_error);
  if (!stored) return fail(std::move(slice_error));

  auto decompressed = DecompressZstd(*stored, block.size);
  if (!decompressed) return fail("data is corrupt");
  if (Crc32(*decompressed) != block.crc32) return fail("checksum mismatch");
  return decompressed;
}

std::optional<std::vector<uint8_t>> Reader::Read(std::string_view path,
                                                 std::string* error) const {
  auto fail = [&](std::string message) -> std::optional<std::vector<uint8_t>> {
    if (error) *error = std::string(path) + ": " + message;
    return std::nullopt;
  };
  const Entry* entry = Find(path);
  if (!entry) return fail("not in the pack");
  if (entry->stored_size > kMaxWholeFileSize ||
      entry->size > kMaxWholeFileSize) {
    return fail("entry is too large to read");
  }

  if (entry->compression == Compression::kZstdSolid) {
    const auto block_index = static_cast<uint32_t>(entry->offset >> 32);
    const size_t offset_in_block =
        static_cast<size_t>(entry->offset & 0xFFFFFFFFull);
    const size_t entry_size = static_cast<size_t>(entry->size);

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
    if (Crc32(data) != entry->crc32) return fail("checksum mismatch");
    return data;
  }

  // zlib cannot expand data by more than about 1032:1, so a larger claimed
  // size is a lie meant to make us allocate the output buffer.
  if (entry->compression == Compression::kZlib &&
      entry->size / 1032 > entry->stored_size) {
    return fail("entry is corrupt");
  }

  std::string slice_error;
  auto stored =
      ReadArchiveSlice(entry->archive, entry->offset, entry->stored_size,
                       "entry lies outside its archive", &slice_error);
  if (!stored) return fail(std::move(slice_error));

  std::vector<uint8_t> data;
  if (entry->compression == Compression::kZlib) {
    auto decoded = DecompressZlib(*stored, entry->size);
    if (!decoded) return fail("data is corrupt");
    data = std::move(*decoded);
  } else if (entry->compression == Compression::kZstd) {
    auto decoded = DecompressZstd(*stored, entry->size);
    if (!decoded) return fail("data is corrupt");
    data = std::move(*decoded);
  } else {
    data = std::move(*stored);
  }
  if (Crc32(data) != entry->crc32) return fail("checksum mismatch");
  return data;
}

}  // namespace Mercury::mpack
