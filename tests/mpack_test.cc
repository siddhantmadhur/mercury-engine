// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "pack/mpack.h"

#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

#include "mpack_test_writer.h"
#include "os/filesystem.h"
#include "pack/mpack_crypto.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/project.h"
#include "properties/model.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"
#undef STB_IMAGE_WRITE_IMPLEMENTATION
#include "test_cook_helper.h"

using namespace Mercury;

namespace {

std::vector<uint8_t> Bytes(std::string_view text) {
  return {text.begin(), text.end()};
}

std::vector<uint8_t> Noise(size_t size, unsigned seed) {
  std::mt19937 random(seed);
  std::vector<uint8_t> out(size);
  for (auto& byte : out) byte = static_cast<uint8_t>(random());
  return out;
}

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool ContainsBytes(const std::vector<uint8_t>& haystack,
                   std::string_view needle) {
  if (needle.empty() || needle.size() > haystack.size()) return false;
  return std::search(haystack.begin(), haystack.end(), needle.begin(),
                     needle.end()) != haystack.end();
}

// Overwrites bytes of a file in place.
void Patch(const std::filesystem::path& file, std::streamoff offset,
           const void* bytes, size_t size) {
  std::fstream out(file, std::ios::binary | std::ios::in | std::ios::out);
  out.seekp(offset);
  out.write(static_cast<const char*>(bytes),
            static_cast<std::streamsize>(size));
}

// Recomputes the trailing 32-byte BLAKE3 trailer on a v2 .mindex file so
// structural/bounds-checking tests can exercise logic past the trailer check.
void RecomputeIndexTrailer(const std::filesystem::path& index_path) {
  auto bytes = ReadFileBytes(index_path);
  ASSERT_GE(bytes.size(), 32u);
  const auto hash = mpack::detail::Blake3Hash(bytes.data(), bytes.size() - 32);
  Patch(index_path, static_cast<std::streamoff>(bytes.size() - 32), hash.data(),
        hash.size());
}

void FlipByte(const std::filesystem::path& file, std::streamoff offset) {
  std::fstream f(file, std::ios::binary | std::ios::in | std::ios::out);
  f.seekg(offset);
  char ch = 0;
  ASSERT_TRUE(f.get(ch));
  ch = static_cast<char>(static_cast<uint8_t>(ch) ^ 0x01u);
  f.seekp(offset);
  f.put(ch);
}

class MPackTest : public testing::Test {
 protected:
  void SetUp() override {
    mpack::SetDefaultEncryptionKey(std::nullopt);
    dir_ = std::filesystem::temp_directory_path() /
           ("mpack_test_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir_);
    // Project::Load canonicalizes, so mount at the same spelling.
    dir_ = std::filesystem::canonical(dir_);
  }
  void TearDown() override {
    mpack::SetDefaultEncryptionKey(std::nullopt);
    os::UnmountAll();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  std::filesystem::path dir_;
};

}  // namespace

TEST_F(MPackTest, RoundTripsStoredAndCompressedEntries) {
  const std::string text(4096, 'a');
  const auto noise = Noise(4096, 1);
  mpack::Writer writer;
  writer.AddBytes("maps/main.mmap", Bytes(text));
  writer.AddBytes("assets/noise.bin", noise);
  writer.AddBytes("empty.txt", {});
  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;

  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;
  EXPECT_EQ(reader->Version(), mpack::kVersion);
  ASSERT_EQ(reader->GetEntries().size(), 3u);
  EXPECT_EQ(reader->Find("maps/main.mmap")->compression,
            mpack::Compression::kZstd);
  EXPECT_EQ(reader->Find("assets/noise.bin")->compression,
            mpack::Compression::kStored);

  EXPECT_EQ(reader->Read("maps/main.mmap"), Bytes(text));
  EXPECT_EQ(reader->Read("assets/noise.bin"), noise);
  EXPECT_EQ(reader->Read("empty.txt"), std::vector<uint8_t>{});
  EXPECT_FALSE(reader->Read("missing.txt"));
  EXPECT_TRUE(reader->VerifyAll(&error)) << error;
  // The small, compressible text makes the pack smaller than its contents.
  EXPECT_LT(std::filesystem::file_size(dir_ / "game.mpk"), 2 * 4096u);
}

TEST_F(MPackTest, RollsOverIntoNumberedArchives) {
  mpack::Writer writer;
  for (int i = 0; i < 5; i++) {
    writer.AddBytes("file" + std::to_string(i), Noise(1000, i));
  }
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "game", 2500, &error)) << error;
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game.mpk"));
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game_001.mpk"));
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game_002.mpk"));
  EXPECT_FALSE(std::filesystem::exists(dir_ / "game_003.mpk"));

  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;
  for (int i = 0; i < 5; i++) {
    EXPECT_EQ(reader->Read("file" + std::to_string(i)), Noise(1000, i)) << i;
  }
  // Only archive 0 can be opened as a pack.
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game_001.mpk"));
}

TEST_F(MPackTest, ZeroMaxSizeKeepsOneArchive) {
  mpack::Writer writer;
  for (int i = 0; i < 5; i++) {
    writer.AddBytes("file" + std::to_string(i), Noise(1000, i));
  }
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "game", mpack::kUnlimitedArchiveBytes, &error))
      << error;
  EXPECT_FALSE(std::filesystem::exists(dir_ / "game_001.mpk"));
  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;
  EXPECT_EQ(reader->Read("file4"), Noise(1000, 4));
}

TEST_F(MPackTest, IndexFileLooksUpManyPaths) {
  mpack::Writer writer;
  for (int i = 0; i < 500; i++) {
    writer.AddBytes("dir/file" + std::to_string(i), Noise(8, i));
  }
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "game", 1024, &error)) << error;
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game.mindex"));

  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;
  ASSERT_EQ(reader->GetEntries().size(), 500u);
  for (int i = 0; i < 500; i++) {
    EXPECT_EQ(reader->Read("dir/file" + std::to_string(i)), Noise(8, i)) << i;
  }
  EXPECT_FALSE(reader->Contains("dir/file500"));
  EXPECT_FALSE(reader->Contains("dir"));
}

TEST_F(MPackTest, MissingIndexFailsToOpen) {
  mpack::Writer writer;
  writer.AddBytes("a", Noise(8, 1));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  std::filesystem::remove(dir_ / "game.mindex");
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpk"));
}

TEST_F(MPackTest, DetectsCorruptData) {
  mpack::Writer writer;
  writer.AddBytes("noise.bin", Noise(256, 7));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  auto reader = mpack::Reader::Open(dir_ / "game.mpk");
  ASSERT_TRUE(reader);
  const uint64_t offset = reader->Find("noise.bin")->offset;
  reader.reset();

  {
    std::fstream file(dir_ / "game.mpk",
                      std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(offset + 10));
    file.put(static_cast<char>(Noise(256, 7)[10] ^ 0x5a));
  }
  reader = mpack::Reader::Open(dir_ / "game.mpk");
  ASSERT_TRUE(reader);
  std::string error;
  EXPECT_FALSE(reader->Read("noise.bin", &error));
  EXPECT_NE(error.find("checksum"), std::string::npos) << error;
}

// A hostile index whose buckets are all occupied used to make Find spin
// forever on any path it did not hold.
TEST_F(MPackTest, IndexWithNoEmptyBucketIsRejected) {
  mpack::Writer writer;
  writer.AddBytes("a", Noise(8, 1));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  const auto index = dir_ / "game.mindex";
  uint32_t bucket_count = 0;
  {
    std::ifstream in(index, std::ios::binary);
    in.seekg(16);
    in.read(reinterpret_cast<char*>(&bucket_count), 4);
  }
  ASSERT_GT(bucket_count, 1u);
  const uint32_t one = 1;
  // v2 index header is 64 bytes.
  for (uint32_t i = 0; i < bucket_count; i++) Patch(index, 64 + i * 4, &one, 4);
  RecomputeIndexTrailer(index);
  std::string error;
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpk", &error));
}

// strings_size is read from the file; adding it to the other sizes must not be
// able to wrap around to the real file size and slip a huge bucket table past
// the check (which then tried to allocate it).
TEST_F(MPackTest, IndexSizeArithmeticDoesNotWrap) {
  mpack::Writer writer;
  writer.AddBytes("a", Noise(8, 1));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  const auto index = dir_ / "game.mindex";
  const uint64_t body_size = std::filesystem::file_size(index) - 32;
  const uint32_t bucket_count = 1u << 31;
  const uint32_t entry_count = 1;
  const uint64_t records = uint64_t{entry_count} * 80;
  const uint64_t table = uint64_t{bucket_count} * 4;
  const uint64_t wrapped = body_size - 64 - table - records;  // wraps mod 2^64
  Patch(index, 16, &bucket_count, 4);
  Patch(index, 24, &wrapped, 8);
  RecomputeIndexTrailer(index);
  std::string error;
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpk", &error));
  // Rejected by the size check, before a table that large is allocated.
  EXPECT_NE(error.find("truncated"), std::string::npos) << error;
}

// The index is untrusted: an entry that claims more bytes than its archive
// holds must fail the read instead of sizing a buffer from the claim.
TEST_F(MPackTest, EntryOutsideItsArchiveFailsToRead) {
  mpack::Writer writer;
  writer.AddBytes("noise.bin", Noise(256, 7));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  auto reader = mpack::Reader::Open(dir_ / "game.mpk");
  ASSERT_TRUE(reader);
  reader.reset();
  const auto index = dir_ / "game.mindex";
  uint32_t bucket_count = 0;
  {
    std::ifstream in(index, std::ios::binary);
    in.seekg(16);
    in.read(reinterpret_cast<char*>(&bucket_count), 4);
  }
  // v2 header is 64 bytes; first record has stored_size at +24 and size at +32.
  const std::streamoff record = 64 + std::streamoff{bucket_count} * 4;
  const uint64_t huge = 1ull << 30;
  Patch(index, record + 24, &huge, 8);
  Patch(index, record + 32, &huge, 8);
  RecomputeIndexTrailer(index);
  reader = mpack::Reader::Open(dir_ / "game.mpk");
  ASSERT_TRUE(reader);
  std::string error;
  EXPECT_FALSE(reader->Read("noise.bin", &error));
  EXPECT_NE(error.find("outside"), std::string::npos) << error;
}

// A compressed entry may not claim more than zstd can produce from its stored
// bytes, nor more than its stream really holds.
TEST_F(MPackTest, CompressedEntryWithAFalseSizeFailsToRead) {
  mpack::Writer writer;
  writer.AddBytes("text.txt", Bytes(std::string(4096, 'a')));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  const auto index = dir_ / "game.mindex";
  uint32_t bucket_count = 0;
  {
    std::ifstream in(index, std::ios::binary);
    in.seekg(16);
    in.read(reinterpret_cast<char*>(&bucket_count), 4);
  }
  const std::streamoff record = 64 + std::streamoff{bucket_count} * 4;
  for (uint64_t claimed : {uint64_t{1} << 31, uint64_t{4096 + 1}}) {
    Patch(index, record + 32, &claimed, 8);
    RecomputeIndexTrailer(index);
    auto reader = mpack::Reader::Open(dir_ / "game.mpk");
    ASSERT_TRUE(reader);
    std::string error;
    EXPECT_FALSE(reader->Read("text.txt", &error)) << claimed;
    EXPECT_FALSE(error.empty());
  }
}

TEST_F(MPackTest, SolidCompressesSimilarFilesAcrossEntries) {
  std::string shared(8192, '\0');
  for (size_t i = 0; i < shared.size(); i++) {
    shared[i] = static_cast<char>('A' + (i * 7 + (i >> 3)) % 26);
  }
  mpack::Writer writer;
  for (int i = 0; i < 6; i++) {
    writer.AddBytes("materials/mat_" + std::to_string(i) + ".shbin",
                    Bytes(shared + "variant=" + std::to_string(i)));
  }
  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "engine", mpack::kDefaultMaxArchiveBytes, &error))
      << error;

  // Solid compression deduplicates the shared 8 KB payload across all 6 files.
  EXPECT_LT(std::filesystem::file_size(dir_ / "engine.mpk"), 4096u);

  auto reader = mpack::Reader::Open(dir_ / "engine.mpk", &error);
  ASSERT_TRUE(reader) << error;
  for (int i = 0; i < 6; i++) {
    const std::string path = "materials/mat_" + std::to_string(i) + ".shbin";
    const mpack::Entry* entry = reader->Find(path);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->compression, mpack::Compression::kZstdSolid);
    EXPECT_EQ(reader->Read(path, &error),
              Bytes(shared + "variant=" + std::to_string(i)))
        << error;
  }
}

TEST_F(MPackTest, RejectsOutOfBoundsSolidBlockClaim) {
  std::string shared(4096, 'x');
  mpack::Writer writer;
  writer.AddBytes("a.txt", Bytes(shared + "1"));
  writer.AddBytes("b.txt", Bytes(shared + "2"));
  ASSERT_TRUE(writer.Write(dir_, "game"));

  const auto index = dir_ / "game.mindex";
  const uint64_t index_size = std::filesystem::file_size(index);
  // v2 solid block record is 64 bytes before the 32-byte BLAKE3 trailer;
  // its uncompressed size sits at offset +24 inside the record (40 bytes before
  // the trailer, i.e. index_size - 32 - 40).
  const uint64_t huge = 1ull << 30;
  Patch(index, static_cast<std::streamoff>(index_size - 32 - 40), &huge, 8);
  RecomputeIndexTrailer(index);
  std::string error;
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpk", &error));
}

TEST_F(MPackTest, MissingDataArchiveFailsToRead) {
  mpack::Writer writer;
  for (int i = 0; i < 8; i++) {
    writer.AddBytes("file" + std::to_string(i), Noise(2048, i));
  }
  ASSERT_TRUE(writer.Write(dir_, "game", 4096));
  auto reader = mpack::Reader::Open(dir_ / "game.mpk");
  ASSERT_TRUE(reader);
  std::filesystem::remove(dir_ / "game_001.mpk");
  std::string error;
  bool failed = false;
  for (int i = 0; i < 8; i++) {
    if (!reader->Read("file" + std::to_string(i), &error)) failed = true;
  }
  EXPECT_TRUE(failed);
  EXPECT_NE(error.find("could not read"), std::string::npos) << error;
}

TEST_F(MPackTest, RejectsUnsafePaths) {
  EXPECT_TRUE(mpack::IsValidEntryPath("maps/main.mmap"));
  EXPECT_FALSE(mpack::IsValidEntryPath(""));
  EXPECT_FALSE(mpack::IsValidEntryPath("/etc/passwd"));
  EXPECT_FALSE(mpack::IsValidEntryPath("../secret"));
  EXPECT_FALSE(mpack::IsValidEntryPath("a//b"));
  EXPECT_FALSE(mpack::IsValidEntryPath("a\\b"));
  EXPECT_FALSE(mpack::IsValidEntryPath("C:/x"));

  mpack::Writer writer;
  writer.AddBytes("../escape", Bytes("x"));
  std::string error;
  EXPECT_FALSE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error));
}

TEST_F(MPackTest, MountServesPathsUnderItsPrefixAndFallsBackToDisk) {
  mpack::Writer writer;
  writer.AddBytes("a.txt", Bytes("packed"));
  writer.AddBytes("ui/fonts/f.ttf", Bytes("font"));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  {
    std::ofstream(dir_ / "loose.txt") << "on disk";
  }
  auto reader = mpack::Reader::Open(dir_ / "game.mpk");
  ASSERT_TRUE(reader);

  // The prefix doesn't have to exist on disk.
  const std::filesystem::path root = "/nowhere/game";
  os::Mount(root, reader);
  os::Mount("/nowhere/engine/resources", reader, "ui/");

  EXPECT_EQ(os::ReadText(root / "a.txt"), "packed");
  EXPECT_EQ(os::ReadText(root / "sub/../a.txt"), "packed");
  EXPECT_TRUE(os::IsPacked(root / "a.txt"));
  EXPECT_EQ(os::ReadText("/nowhere/engine/resources/fonts/f.ttf"), "font");
  EXPECT_FALSE(os::ReadText(root / "missing.txt"));
  EXPECT_FALSE(os::IsPacked("/nowhere/gameplay/a.txt"));

  EXPECT_EQ(os::ReadText(dir_ / "loose.txt"), "on disk");
  EXPECT_FALSE(os::IsPacked(dir_ / "loose.txt"));
}

TEST_F(MPackTest, LoadsAProjectFromAPack) {
  const auto source =
      std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/monkey_ball";
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(source, &error)) << error;
  const auto cooked_root = source / ".mercury/cooked/desktop";
  mpack::Writer writer;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(cooked_root)) {
    if (!entry.is_regular_file()) continue;
    const auto rel = entry.path().lexically_relative(cooked_root);
    writer.Add(rel.generic_string(), entry.path());
  }
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;
  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;

  const std::filesystem::path root = dir_ / "shipped";
  os::Mount(root, reader);
  auto project = Project::Load(root / "monkey_ball.mproj", &error);
  ASSERT_TRUE(project) << error;
  EXPECT_EQ(project->GetRoot(), root);

  Map map;
  ASSERT_TRUE(map.Load(project->Resolve(project->GetMainMap()), &error))
      << error;
  EXPECT_TRUE(map.GetRoot());

  AssetDatabase assets(project);
  EXPECT_TRUE(assets.Load("res://Content/Assets/player.masset"));
}

// A shipped game has no loose files: cooked models and their textures load
// cleanly from a mounted .mpk archive.
TEST_F(MPackTest, ModelFindsItsTexturesInAPack) {
  const auto src_proj = dir_ / "src_model_proj";
  std::filesystem::create_directories(src_proj / "models/box/textures");
  {
    std::ofstream mproj(src_proj / "test.mproj");
    mproj << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n";
  }
  const uint8_t pixels[4 * 4 * 4] = {};
  ASSERT_TRUE(stbi_write_png(
      (src_proj / "models/box/textures/stone.png").string().c_str(), 4, 4, 4,
      pixels, 16));
  {
    std::ofstream obj(src_proj / "models/box/box.obj");
    obj << "mtllib box.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\n"
           "vt 0 1\nusemtl Stone\nf 1/1 2/2 3/3\nusemtl Brick\nf 1/1 2/2 "
           "3/3\n";
  }
  {
    std::ofstream mtl(src_proj / "models/box/box.mtl");
    mtl << "newmtl Stone\nKd 1 1 1\nmap_Kd textures\\Stone.PNG\n"
           "newmtl Brick\nKd 1 1 1\nmap_Kd textures/stone.png\n";
  }
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(src_proj, &error, true)) << error;

  const auto cooked_root = src_proj / ".mercury/cooked/desktop";
  mpack::Writer writer;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(cooked_root)) {
    if (!entry.is_regular_file()) continue;
    writer.Add(entry.path().lexically_relative(cooked_root).generic_string(),
               entry.path());
  }
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;
  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;

  const std::filesystem::path root = dir_ / "shipped";
  os::Mount(root, reader);
  auto model = Model::Load((root / "models/box/box.obj").string(),
                           ModelImportSettings{}, &error);
  ASSERT_TRUE(model) << error;
  int textured = 0;
  for (const auto& material : model->Materials()) {
    if (material.name != "Stone" && material.name != "Brick") continue;
    ASSERT_TRUE(material.texture) << material.name;
    EXPECT_EQ(material.texture->width, 4);
    textured++;
  }
  EXPECT_EQ(textured, 2);
}

TEST_F(MPackTest, ModelAppliesImportSettingsFromAPack) {
  const auto src_proj = dir_ / "src_scale_proj";
  std::filesystem::create_directories(src_proj / "models/box");
  {
    std::ofstream mproj(src_proj / "test.mproj");
    mproj << "[project]\nformat = 2\n\n[project.props]\nname = \"Test\"\n";
  }
  {
    std::ofstream obj(src_proj / "models/box/box.obj");
    obj << "v 0 0 0\nv 100 0 0\nv 0 100 0\nf 1 2 3\n";
  }
  {
    std::ofstream mimp(src_proj / "models/box/box.obj.mimport");
    mimp << "[mimport]\nformat = 2\n[mimport.props]\n"
            "scale = 0.01\nuse_file_scale = false\n";
  }
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(src_proj, &error, true)) << error;

  const auto cooked_root = src_proj / ".mercury/cooked/desktop";
  mpack::Writer writer;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(cooked_root)) {
    if (!entry.is_regular_file()) continue;
    writer.Add(entry.path().lexically_relative(cooked_root).generic_string(),
               entry.path());
  }
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;
  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;

  const std::filesystem::path root = dir_ / "shipped";
  os::Mount(root, reader);
  const std::string model_path = (root / "models/box/box.obj").string();
  auto model = Model::Load(model_path, ModelImportSettings{}, &error);
  ASSERT_TRUE(model) << error;
  EXPECT_NEAR(model->BoundsMax().x, 1.0f, 1e-4f);
  EXPECT_NEAR(model->BoundsMax().y, 1.0f, 1e-4f);
}

// Dropping a file into the project must not replace what is there nor write
// through a symlink to somewhere else.
TEST_F(MPackTest, CopyIntoProjectNeverOverwritesOrFollowsLinks) {
  const auto source_dir = dir_ / "outside";
  const auto dest_dir = dir_ / "assets";
  std::filesystem::create_directories(source_dir);
  std::filesystem::create_directories(dest_dir);
  const auto write = [](const std::filesystem::path& file, const char* text) {
    std::ofstream(file) << text;
  };
  const auto read = [](const std::filesystem::path& file) {
    std::ifstream in(file);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    return text;
  };
  write(source_dir / "hero.png", "new");
  write(dest_dir / "hero.png", "old");

  std::error_code ec;
  auto copy =
      os::CopyFileWithoutOverwriting(source_dir / "hero.png", dest_dir, ec);
  ASSERT_FALSE(ec) << ec.message();
  EXPECT_EQ(copy.filename(), "hero (1).png");
  EXPECT_EQ(read(dest_dir / "hero.png"), "old");
  EXPECT_EQ(read(copy), "new");

  // A symlink (even a dangling one) in the way is left alone too.
  const auto victim = dir_ / "victim.txt";
  write(source_dir / "link.txt", "payload");
  std::filesystem::create_symlink(victim, dest_dir / "link.txt", ec);
  ASSERT_FALSE(ec) << ec.message();
  copy = os::CopyFileWithoutOverwriting(source_dir / "link.txt", dest_dir, ec);
  ASSERT_FALSE(ec) << ec.message();
  EXPECT_EQ(copy.filename(), "link (1).txt");
  EXPECT_FALSE(std::filesystem::exists(victim));

  // The same file dropped twice reuses the copy already there.
  copy = os::CopyFileWithoutOverwriting(source_dir / "hero.png", dest_dir, ec);
  ASSERT_FALSE(ec);
  EXPECT_EQ(copy.filename(), "hero (1).png");

  // No clash: the name is kept.
  write(source_dir / "fresh.txt", "x");
  copy = os::CopyFileWithoutOverwriting(source_dir / "fresh.txt", dest_dir, ec);
  ASSERT_FALSE(ec);
  EXPECT_EQ(copy.filename(), "fresh.txt");
}

TEST_F(MPackTest, RejectsZeroArchiveCountInIndex) {
  auto put_u16 = [](std::vector<uint8_t>& buf, size_t at, uint16_t v) {
    buf[at] = static_cast<uint8_t>(v & 0xff);
    buf[at + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
  };
  auto put_u32 = [](std::vector<uint8_t>& buf, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      buf[at + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
  };
  std::vector<uint8_t> archive(32, 0);
  archive[0] = 'M';
  archive[1] = 'P';
  archive[2] = 'A';
  archive[3] = 'K';
  put_u32(archive, 4, mpack::kVersionV1);
  put_u16(archive, 8, 0);   // archive_index
  put_u16(archive, 10, 0);  // archive_count = 0 (invalid)

  std::vector<uint8_t> index(32 + 16 * 4, 0);
  index[0] = 'M';
  index[1] = 'I';
  index[2] = 'D';
  index[3] = 'X';
  put_u32(index, 4, mpack::kVersionV1);
  put_u32(index, 8, 0);    // archive_count = 0
  put_u32(index, 12, 0);   // entry_count = 0
  put_u32(index, 16, 16);  // bucket_count = 16
  put_u32(index, 20, 0);   // solid_block_count = 0

  const auto pack_path = mpack::ArchivePath(dir_, "bad", 0);
  const auto idx_path = mpack::IndexPath(dir_, "bad");
  {
    std::ofstream out(pack_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(archive.data()), archive.size());
  }
  {
    std::ofstream out(idx_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(index.data()), index.size());
  }

  std::string error;
  EXPECT_EQ(mpack::Reader::Open(pack_path, &error), nullptr);
  EXPECT_FALSE(error.empty());
}

TEST_F(MPackTest, SkipsCompressionForAlreadyCompressedExtensions) {
  const std::string repetitive(8192, 'a');
  mpack::Writer writer;
  writer.AddBytes("textures/hero.PNG", Bytes(repetitive));
  writer.AddBytes("raw/archive.zip", Bytes(repetitive));
  writer.AddBytes("maps/main.mmap", Bytes(repetitive));

  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;

  auto reader = mpack::Reader::Open(dir_ / "game.mpk", &error);
  ASSERT_TRUE(reader) << error;
  EXPECT_EQ(reader->Find("textures/hero.PNG")->compression,
            mpack::Compression::kStored);
  EXPECT_EQ(reader->Find("raw/archive.zip")->compression,
            mpack::Compression::kStored);
  EXPECT_EQ(reader->Find("maps/main.mmap")->compression,
            mpack::Compression::kZstd);
  EXPECT_EQ(reader->Read("textures/hero.PNG", &error), Bytes(repetitive));
  EXPECT_EQ(reader->Read("raw/archive.zip", &error), Bytes(repetitive));
  EXPECT_EQ(reader->Read("maps/main.mmap", &error), Bytes(repetitive));
}

TEST_F(MPackTest, WriteReportsProgressAndHonorsCancellation) {
  mpack::Writer writer;
  const std::vector<uint8_t> payload(4096, 42);
  for (int i = 0; i < 4; i++) {
    writer.AddBytes("assets/blob_" + std::to_string(i) + ".bin", payload);
  }

  std::vector<size_t> done_files;
  uint64_t last_bytes = 0;
  std::atomic<bool> cancel{false};
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "prog", mpack::kDefaultMaxArchiveBytes, &error,
                           &cancel,
                           [&](const mpack::WriteProgress& p) {
                             EXPECT_EQ(p.total_files, 4u);
                             EXPECT_EQ(p.total_bytes, 4u * payload.size());
                             EXPECT_GE(p.done_bytes, last_bytes);
                             last_bytes = p.done_bytes;
                             done_files.push_back(p.done_files);
                           }))
      << error;
  EXPECT_EQ(done_files, (std::vector<size_t>{1u, 2u, 3u, 4u}));
  EXPECT_EQ(last_bytes, 4u * payload.size());

  std::atomic<bool> cancel_early{false};
  std::string cancel_error;
  EXPECT_FALSE(writer.Write(dir_, "aborted", mpack::kDefaultMaxArchiveBytes,
                            &cancel_error, &cancel_early,
                            [&](const mpack::WriteProgress& p) {
                              if (p.done_files >= 2) {
                                cancel_early.store(true);
                              }
                            }));
  EXPECT_FALSE(cancel_error.empty());
  EXPECT_FALSE(std::filesystem::exists(mpack::ArchivePath(dir_, "aborted", 0)));
  EXPECT_FALSE(std::filesystem::exists(mpack::IndexPath(dir_, "aborted")));
}

TEST_F(MPackTest, SupportsAllCompressionLevels) {
  const std::string payload(16384, 'm');
  struct Case {
    const char* name;
    mpack::CompressionLevel level;
    mpack::Compression expected_compression;
  };
  for (const Case& c : {
           Case{"lvl_none", mpack::CompressionLevel::kNone,
                mpack::Compression::kStored},
           Case{"lvl_fast", mpack::CompressionLevel::kFast,
                mpack::Compression::kZstd},
           Case{"lvl_bal", mpack::CompressionLevel::kBalanced,
                mpack::Compression::kZstd},
           Case{"lvl_max", mpack::CompressionLevel::kMax,
                mpack::Compression::kZstd},
       }) {
    mpack::Writer writer;
    writer.AddBytes("maps/main.mmap", Bytes(payload));
    mpack::WriteOptions opts;
    opts.compression = c.level;
    std::string error;
    ASSERT_TRUE(writer.Write(dir_, c.name, opts, &error))
        << c.name << ": " << error;

    auto reader =
        mpack::Reader::Open(mpack::ArchivePath(dir_, c.name, 0), &error);
    ASSERT_TRUE(reader) << c.name << ": " << error;
    const mpack::Entry* entry = reader->Find("maps/main.mmap");
    ASSERT_NE(entry, nullptr) << c.name;
    EXPECT_EQ(entry->compression, c.expected_compression) << c.name;
    EXPECT_EQ(reader->Read("maps/main.mmap", &error), Bytes(payload)) << c.name;
  }
}

// ============================================================================
// .mpk v2 Tests: Crypto primitives, path stripping, ChaCha20, tamper checks
// ============================================================================

TEST_F(MPackTest, Blake3AndChaCha20MatchStandardTestVectors) {
  // Official BLAKE3 test vector for empty input (0 bytes).
  const auto empty_hash = mpack::detail::Blake3Hash(nullptr, 0);
  const auto expected_empty = mpack::ParseKeyHex(
      "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
  ASSERT_TRUE(expected_empty.has_value());
  EXPECT_EQ(empty_hash, *expected_empty);

  // Official BLAKE3 test vector for 3 bytes (0x00, 0x01, 0x02).
  const uint8_t seq3[3] = {0, 1, 2};
  const auto expected_3 = mpack::ParseKeyHex(
      "e1be4d7a8ab5560aa4199eea339849ba8e293d55ca0a81006726d184519e647f");
  ASSERT_TRUE(expected_3.has_value());
  EXPECT_EQ(mpack::detail::Blake3Hash(seq3, sizeof(seq3)), *expected_3);

  // Official BLAKE3 multi-chunk test vectors (input[i] = i % 251).
  auto check_b3 = [](size_t len, std::string_view expected_hex) {
    std::vector<uint8_t> data(len);
    for (size_t i = 0; i < len; ++i) data[i] = static_cast<uint8_t>(i % 251);
    const auto expected = mpack::ParseKeyHex(expected_hex);
    ASSERT_TRUE(expected.has_value());
    EXPECT_EQ(mpack::detail::Blake3Hash(data.data(), data.size()), *expected)
        << "len=" << len;
  };
  check_b3(1024,
           "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7");
  check_b3(1025,
           "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444");
  check_b3(2049,
           "5f4d72f40d7a5f82b15ca2b2e44b1de3c2ef86c426c95c1af0b6879522563030");
  check_b3(10000,
           "5f81f9e4ab67627b6b036d5d4e3bc40d9d3daa6fcc2b6dd07ab2bbf0a877da54");

  // RFC 8439 Section 2.4.2 ChaCha20 encryption test vector (counter = 1).
  mpack::Key rfc_key{};
  for (size_t i = 0; i < 32; ++i) rfc_key[i] = static_cast<uint8_t>(i);
  const mpack::NonceSalt rfc_nonce = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0x00, 0x4a, 0x00, 0x00, 0x00, 0x00};
  const std::string plaintext =
      "Ladies and Gentlemen of the class of '99: If I could offer you only one "
      "tip for the future, sunscreen would be it.";
  std::vector<uint8_t> buf(plaintext.begin(), plaintext.end());
  mpack::detail::ChaCha20ApplyKeystream(rfc_key, rfc_nonce, buf.data(),
                                        buf.size(), /*initial_counter=*/1);
  const std::vector<uint8_t> expected_ct = {
      0x6e, 0x2e, 0x35, 0x9a, 0x25, 0x68, 0xf9, 0x80, 0x41, 0xba, 0x07, 0x28,
      0xdd, 0x0d, 0x69, 0x81, 0xe9, 0x7e, 0x7a, 0xec, 0x1d, 0x43, 0x60, 0xc2,
      0x0a, 0x27, 0xaf, 0xcc, 0xfd, 0x9f, 0xae, 0x0b, 0xf9, 0x1b, 0x65, 0xc5,
      0x52, 0x47, 0x33, 0xab, 0x8f, 0x59, 0x3d, 0xab, 0xcd, 0x62, 0xb3, 0x57,
      0x16, 0x39, 0xd6, 0x24, 0xe6, 0x51, 0x52, 0xab, 0x8f, 0x53, 0x0c, 0x35,
      0x9f, 0x08, 0x61, 0xd8, 0x07, 0xca, 0x0d, 0xbf, 0x50, 0x0d, 0x6a, 0x61,
      0x56, 0xa3, 0x8e, 0x08, 0x8a, 0x22, 0xb6, 0x5e, 0x52, 0xbc, 0x51, 0x4d,
      0x16, 0xcc, 0xf8, 0x06, 0x81, 0x8c, 0xe9, 0x1a, 0xb7, 0x79, 0x37, 0x36,
      0x5a, 0xf9, 0x0b, 0xbf, 0x74, 0xa3, 0x5b, 0xe6, 0xb4, 0x0b, 0x8e, 0xed,
      0xf2, 0x78, 0x5e, 0x42, 0x87, 0x4d,
  };
  EXPECT_EQ(buf, expected_ct);
}

TEST_F(MPackTest, PathStrippedHashOnlyLookupHasNoCleartextPaths) {
  std::string shared(4096, 'z');
  const auto noise = Noise(1024, 99);
  mpack::Writer writer;
  writer.AddBytes("maps/secret_boss_arena.mmap", Bytes(shared + "_boss"));
  writer.AddBytes("maps/secret_credits.mmap", Bytes(shared + "_credits"));
  writer.AddBytes("assets/incompressible_secret.bin", noise);

  mpack::WriteOptions opts;
  opts.strip_paths = true;
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "stripped", opts, &error)) << error;

  // Verify zero cleartext paths appear anywhere in .mindex or .mpk.
  const auto idx_bytes = ReadFileBytes(dir_ / "stripped.mindex");
  const auto mpk_bytes = ReadFileBytes(dir_ / "stripped.mpk");
  for (std::string_view needle :
       {"secret_boss_arena", "secret_credits", "incompressible_secret", "maps/",
        "assets/"}) {
    EXPECT_FALSE(ContainsBytes(idx_bytes, needle)) << needle;
    EXPECT_FALSE(ContainsBytes(mpk_bytes, needle)) << needle;
  }

  auto reader = mpack::Reader::Open(dir_ / "stripped.mpk", &error);
  ASSERT_TRUE(reader) << error;
  EXPECT_TRUE(reader->ArePathsStripped());
  EXPECT_FALSE(reader->IsEncrypted());
  for (const auto& e : reader->GetEntries()) {
    EXPECT_TRUE(e.path.empty());
    EXPECT_NE(e.path_hash, 0u);
  }

  const uint64_t h_boss = mpack::HashPath("maps/secret_boss_arena.mmap");
  const uint64_t h_credits = mpack::HashPath("maps/secret_credits.mmap");
  const uint64_t h_noise = mpack::HashPath("assets/incompressible_secret.bin");

  EXPECT_TRUE(reader->ContainsHash(h_boss));
  EXPECT_TRUE(reader->Contains("maps/secret_boss_arena.mmap"));
  EXPECT_FALSE(reader->ContainsHash(mpack::HashPath("maps/missing.mmap")));

  EXPECT_EQ(reader->ReadByHash(h_boss, &error), Bytes(shared + "_boss"))
      << error;
  EXPECT_EQ(reader->ReadByHash(h_credits, &error), Bytes(shared + "_credits"))
      << error;
  EXPECT_EQ(reader->ReadByHash(h_noise, &error), noise) << error;
  // Path-based Read still works via HashPath lookup when paths are stripped.
  EXPECT_EQ(reader->Read("maps/secret_boss_arena.mmap", &error),
            Bytes(shared + "_boss"))
      << error;
  EXPECT_TRUE(reader->VerifyAll(&error)) << error;
}

TEST_F(MPackTest, ChaCha20EncryptionDecryptsAndRejectsWrongKey) {
  const auto good_key = mpack::ParseKeyHex(
      "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  const auto wrong_key = mpack::ParseKeyHex(
      "ff0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  ASSERT_TRUE(good_key.has_value());
  ASSERT_TRUE(wrong_key.has_value());

  const std::string secret_marker = "TOP_SECRET_UNCOMPRESSED_PAYLOAD_MARKER";
  std::vector<uint8_t> raw_secret = Noise(2048, 42);
  std::memcpy(raw_secret.data() + 128, secret_marker.data(),
              secret_marker.size());
  const std::string solid_shared(4096, 'S');

  mpack::Writer writer;
  writer.AddBytes("assets/raw_secret.png",
                  raw_secret);  // stored (uncompressed)
  writer.AddBytes("maps/level1.mmap", Bytes(solid_shared + "L1"));  // solid
  writer.AddBytes("maps/level2.mmap", Bytes(solid_shared + "L2"));  // solid
  writer.AddBytes("assets/empty.bin", {});

  mpack::WriteOptions opts;
  opts.max_archive_bytes = 2000;  // Force multi-volume split while encrypted!
  opts.encryption_key = *good_key;
  opts.nonce_salt = mpack::NonceSalt{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "enc", opts, &error)) << error;
  ASSERT_TRUE(std::filesystem::exists(dir_ / "enc.mpk"));
  ASSERT_TRUE(std::filesystem::exists(dir_ / "enc_001.mpk"));

  // Cleartext marker must NOT appear anywhere on disk.
  EXPECT_FALSE(ContainsBytes(ReadFileBytes(dir_ / "enc.mpk"), secret_marker));
  EXPECT_FALSE(
      ContainsBytes(ReadFileBytes(dir_ / "enc_001.mpk"), secret_marker));
  EXPECT_FALSE(
      ContainsBytes(ReadFileBytes(dir_ / "enc.mindex"), secret_marker));

  // Direct open with wrong key must fail immediately.
  EXPECT_EQ(mpack::Reader::Open(dir_ / "enc.mpk", *wrong_key, &error), nullptr);
  EXPECT_FALSE(error.empty());

  // Open without key: reads fail until SetEncryptionKey with valid key.
  auto reader = mpack::Reader::Open(dir_ / "enc.mpk", &error);
  ASSERT_TRUE(reader) << error;
  EXPECT_TRUE(reader->IsEncrypted());
  EXPECT_FALSE(reader->HasEncryptionKey());
  EXPECT_FALSE(reader->Read("assets/raw_secret.png", &error));
  EXPECT_FALSE(reader->Read("assets/empty.bin", &error));

  EXPECT_FALSE(reader->SetEncryptionKey(*wrong_key, &error));
  EXPECT_FALSE(reader->HasEncryptionKey());
  EXPECT_FALSE(reader->Read("assets/raw_secret.png", &error));

  ASSERT_TRUE(reader->SetEncryptionKey(*good_key, &error)) << error;
  EXPECT_TRUE(reader->HasEncryptionKey());
  EXPECT_EQ(reader->Read("assets/raw_secret.png", &error), raw_secret) << error;
  EXPECT_EQ(reader->Read("maps/level1.mmap", &error),
            Bytes(solid_shared + "L1"))
      << error;
  EXPECT_EQ(reader->Read("maps/level2.mmap", &error),
            Bytes(solid_shared + "L2"))
      << error;
  EXPECT_EQ(reader->Read("assets/empty.bin", &error), std::vector<uint8_t>{})
      << error;
  EXPECT_TRUE(reader->VerifyAll(&error)) << error;

  // Direct open with explicit good key succeeds immediately.
  auto direct = mpack::Reader::Open(dir_ / "enc.mpk", *good_key, &error);
  ASSERT_TRUE(direct) << error;
  EXPECT_EQ(direct->Read("assets/raw_secret.png", &error), raw_secret) << error;

  // Process-wide default encryption key hook unlocks Open(path) automatically.
  mpack::SetDefaultEncryptionKey(*good_key);
  auto hooked = mpack::Reader::Open(dir_ / "enc.mpk", &error);
  ASSERT_TRUE(hooked) << error;
  EXPECT_EQ(hooked->Read("maps/level2.mmap", &error),
            Bytes(solid_shared + "L2"))
      << error;
  mpack::SetDefaultEncryptionKey(std::nullopt);
}

TEST_F(MPackTest, OneByteBitFlipInHeaderIndexOrPayloadFailsIntegrity) {
  const auto key = mpack::ParseKeyHex(
      "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff");
  ASSERT_TRUE(key.has_value());

  const std::string solid_shared(4096, 'Q');
  const auto noise = Noise(1600, 123);

  auto make_pack = [&](const std::string& name, bool encrypt) {
    mpack::Writer writer;
    writer.AddBytes("solid/a.txt", Bytes(solid_shared + "A"));
    writer.AddBytes("solid/b.txt", Bytes(solid_shared + "B"));
    writer.AddBytes("raw/noise.bin", noise);
    mpack::WriteOptions opts;
    opts.max_archive_bytes = 1500;
    if (encrypt) {
      opts.encryption_key = *key;
      opts.strip_paths = true;
    }
    std::string err;
    ASSERT_TRUE(writer.Write(dir_, name, opts, &err)) << err;
  };

  // 1. 1-byte flip in MPAK archive 0 header -> Open fails.
  make_pack("flip_hdr0", false);
  FlipByte(dir_ / "flip_hdr0.mpk", 14);
  std::string error;
  EXPECT_EQ(mpack::Reader::Open(dir_ / "flip_hdr0.mpk", &error), nullptr);

  // 2. 1-byte flip in MPAK archive 1 (_001.mpk) header -> reading volume 1
  // entry fails.
  make_pack("flip_hdr1", false);
  ASSERT_TRUE(std::filesystem::exists(dir_ / "flip_hdr1_001.mpk"));
  FlipByte(dir_ / "flip_hdr1_001.mpk", 14);
  {
    auto r = mpack::Reader::Open(dir_ / "flip_hdr1.mpk", &error);
    ASSERT_TRUE(r) << error;
    EXPECT_FALSE(r->VerifyAll(&error));
  }

  // 3. 1-byte flip in .mindex (header, middle, and trailer) -> Open fails.
  make_pack("flip_idx_hdr", false);
  FlipByte(dir_ / "flip_idx_hdr.mindex", 20);
  EXPECT_EQ(mpack::Reader::Open(dir_ / "flip_idx_hdr.mpk", &error), nullptr);

  make_pack("flip_idx_trailer", false);
  const auto idx_sz =
      std::filesystem::file_size(dir_ / "flip_idx_trailer.mindex");
  FlipByte(dir_ / "flip_idx_trailer.mindex",
           static_cast<std::streamoff>(idx_sz - 1));
  EXPECT_EQ(mpack::Reader::Open(dir_ / "flip_idx_trailer.mpk", &error),
            nullptr);

  // 4. 1-byte flip in encrypted solid block & encrypted raw entry payload ->
  // Read fails.
  make_pack("flip_enc_payload", true);
  {
    auto r = mpack::Reader::Open(dir_ / "flip_enc_payload.mpk", *key, &error);
    ASSERT_TRUE(r) << error;
    const auto* raw_entry = r->FindByHash(mpack::HashPath("raw/noise.bin"));
    ASSERT_NE(raw_entry, nullptr);
    const auto vol_path =
        mpack::ArchivePath(dir_, "flip_enc_payload", raw_entry->archive);
    const auto off = static_cast<std::streamoff>(raw_entry->offset + 5);
    r.reset();

    FlipByte(vol_path, off);
    r = mpack::Reader::Open(dir_ / "flip_enc_payload.mpk", *key, &error);
    ASSERT_TRUE(r) << error;
    EXPECT_FALSE(r->ReadByHash(mpack::HashPath("raw/noise.bin"), &error));
    // Solid block entries in the other volume remain readable and valid.
    EXPECT_EQ(r->ReadByHash(mpack::HashPath("solid/a.txt"), &error),
              Bytes(solid_shared + "A"))
        << error;
  }

  // 5. 1-byte flip in solid block compressed bytes -> Read fails.
  make_pack("flip_solid", true);
  {
    auto r = mpack::Reader::Open(dir_ / "flip_solid.mpk", *key, &error);
    ASSERT_TRUE(r) << error;
    const auto* solid_entry = r->FindByHash(mpack::HashPath("solid/a.txt"));
    ASSERT_NE(solid_entry, nullptr);
    ASSERT_EQ(solid_entry->compression, mpack::Compression::kZstdSolid);
    const auto solid_vol =
        mpack::ArchivePath(dir_, "flip_solid", solid_entry->archive);
    r.reset();

    // Flip a byte inside the encrypted solid block payload (immediately after
    // the 32-byte MPAK header in its volume).
    FlipByte(solid_vol, 36);
    r = mpack::Reader::Open(dir_ / "flip_solid.mpk", *key, &error);
    ASSERT_TRUE(r) << error;
    EXPECT_FALSE(r->ReadByHash(mpack::HashPath("solid/a.txt"), &error));
  }
}

TEST_F(MPackTest, ReadsLegacyV1Archive) {
  auto push_u16 = [](std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xff));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
  };
  auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff));
  };
  auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i)
      b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff));
  };

  const std::string path = "hello.txt";
  const std::string payload = "hello from v1";
  const uint32_t payload_crc = 0x5b61724au;  // CRC32("hello from v1")
  // Compute CRC32 dynamically using zlib to avoid magic-number mismatch.
  const uLong actual_crc = crc32(crc32(0L, Z_NULL, 0),
                                 reinterpret_cast<const Bytef*>(payload.data()),
                                 static_cast<uInt>(payload.size()));
  (void)payload_crc;

  std::vector<uint8_t> archive;
  archive.insert(archive.end(), {'M', 'P', 'A', 'K'});
  push_u32(archive, 1);  // version 1
  push_u16(archive, 0);  // archive_index
  push_u16(archive, 1);  // archive_count
  archive.resize(32, 0);
  archive.insert(archive.end(), payload.begin(), payload.end());

  constexpr uint32_t kBuckets = 16;
  const uint64_t h = mpack::HashPath(path);
  std::vector<uint32_t> buckets(kBuckets, 0);
  buckets[h & (kBuckets - 1)] = 1;

  std::vector<uint8_t> index;
  index.insert(index.end(), {'M', 'I', 'D', 'X'});
  push_u32(index, 1);         // version 1
  push_u32(index, 1);         // archive_count
  push_u32(index, 1);         // entry_count
  push_u32(index, kBuckets);  // bucket_count
  push_u32(index, 0);         // solid_block_count
  push_u64(index, path.size());
  for (uint32_t b : buckets) push_u32(index, b);
  push_u64(index, h);
  push_u32(index, 0);
  push_u16(index, static_cast<uint16_t>(path.size()));
  push_u16(index, 0);
  push_u64(index, 32);
  push_u64(index, payload.size());
  push_u64(index, payload.size());
  index.push_back(0);  // kStored
  index.push_back(0);
  push_u16(index, 0);
  push_u32(index, static_cast<uint32_t>(actual_crc));
  index.insert(index.end(), path.begin(), path.end());

  {
    std::ofstream out(dir_ / "legacy.mpack", std::ios::binary);
    out.write(reinterpret_cast<const char*>(archive.data()), archive.size());
  }
  {
    std::ofstream out(dir_ / "legacy.mindex", std::ios::binary);
    out.write(reinterpret_cast<const char*>(index.data()), index.size());
  }

  std::string error;
  auto reader = mpack::Reader::Open(dir_ / "legacy.mpack", &error);
  ASSERT_TRUE(reader) << error;
  EXPECT_EQ(reader->Version(), mpack::kVersionV1);
  EXPECT_EQ(reader->Read("hello.txt", &error), Bytes(payload)) << error;
}

TEST_F(MPackTest, MatchesRustMpackInteropVector) {
  auto parse_hex = [](std::string_view hex) -> std::vector<uint8_t> {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> uint8_t {
      if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
      if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
      return static_cast<uint8_t>(c - 'A' + 10);
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
      out.push_back(static_cast<uint8_t>((nib(hex[i]) << 4) | nib(hex[i + 1])));
    }
    return out;
  };

  mpack::Key key{};
  for (size_t i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(i);
  mpack::NonceSalt salt{};
  for (size_t i = 0; i < 12; ++i) salt[i] = static_cast<uint8_t>(0xa0 + i);
  const std::string payload = "Hello Mercury v2!";

  EXPECT_EQ(mpack::HashPath("hello.txt"), 0x009ad276dc23282dull);

  const auto key_check = mpack::detail::ComputeKeyCheck(key, salt);
  EXPECT_EQ(std::vector<uint8_t>(key_check.begin(), key_check.end()),
            parse_hex("28570ca563c042369ef65f4418c432cf"));

  const auto nonce = mpack::detail::DeriveBlobNonce(salt, 0, 32);
  EXPECT_EQ(std::vector<uint8_t>(nonce.begin(), nonce.end()),
            parse_hex("7d5899fc8abe466aaa7bda81"));

  const auto b3 = mpack::detail::Blake3Hash(
      reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  EXPECT_EQ(
      std::vector<uint8_t>(b3.begin(), b3.end()),
      parse_hex(
          "cf2a575e4f328cf6479b12841e89319ad58785b2053a53cb98b31b3aaadd2488"));

  std::vector<uint8_t> ct(payload.begin(), payload.end());
  mpack::detail::ChaCha20ApplyKeystream(key, nonce, ct.data(), ct.size());
  EXPECT_EQ(ct, parse_hex("619a1551b1d79bf0a05227238b9f2cdb16"));

  mpack::Writer writer;
  writer.AddBytes("hello.txt", Bytes(payload));
  mpack::WriteOptions opts;
  opts.compression = mpack::CompressionLevel::kNone;
  opts.strip_paths = true;
  opts.encryption_key = key;
  opts.nonce_salt = salt;
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "interop", opts, &error)) << error;

  const auto mpk = ReadFileBytes(dir_ / "interop.mpk");
  ASSERT_EQ(mpk.size(), 32u + payload.size());
  EXPECT_EQ(
      std::vector<uint8_t>(mpk.begin(), mpk.begin() + 32),
      parse_hex(
          "4d50414b020000000000010003000000a0a1a2a3a4a5a6a7a8a9aaab440875c0"));
  EXPECT_EQ(std::vector<uint8_t>(mpk.begin() + 32, mpk.end()),
            parse_hex("619a1551b1d79bf0a05227238b9f2cdb16"));

  const auto midx = ReadFileBytes(dir_ / "interop.mindex");
  ASSERT_GE(midx.size(), 64u);
  EXPECT_EQ(std::vector<uint8_t>(midx.begin() + 48, midx.begin() + 64),
            parse_hex("28570ca563c042369ef65f4418c432cf"));

  auto reader = mpack::Reader::Open(dir_ / "interop.mpk", key, &error);
  ASSERT_TRUE(reader) << error;
  const auto* entry = reader->FindByHash(0x009ad276dc23282dull);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->crc32, 0x56fc540au);
  EXPECT_EQ(reader->ReadByHash(0x009ad276dc23282dull, &error), Bytes(payload))
      << error;
}
