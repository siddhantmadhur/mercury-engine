// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "mpack.h"

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <format>
#include <random>
#include <system_error>
#include <thread>
#include <unordered_set>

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
// Load factor of the index's hash table is at most 1/2.
constexpr uint32_t kMinBuckets = 16;
constexpr uint64_t kAlignment = 16;
// Compressed bytes are only kept when they save at least this much, so
// incompressible blobs are stored verbatim.
constexpr double kMinCompressionRatio = 0.95;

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

// Small/medium compressible files are batched into solid zstd blocks so
// similar assets (like compiled .shbin shaders) share a dictionary.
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
  uint32_t header_crc32 = 0;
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

uint64_t AlignUp(uint64_t value) {
  return (value + kAlignment - 1) / kAlignment * kAlignment;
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

  // Validate all paths up front and check for FNV-1a collisions when stripping.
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

  // Deterministic ordering: by hash when paths are stripped, by path otherwise.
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
