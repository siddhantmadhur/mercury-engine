// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "pack/mpack.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

#include "os/filesystem.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/project.h"
#include "properties/model.h"
#include "stb/stb_image_write.h"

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

class MPackTest : public testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("mpack_test_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir_);
    // Project::Load canonicalizes, so mount at the same spelling.
    dir_ = std::filesystem::canonical(dir_);
  }
  void TearDown() override {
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

  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
  ASSERT_TRUE(reader) << error;
  ASSERT_EQ(reader->GetEntries().size(), 3u);
  EXPECT_EQ(reader->Find("maps/main.mmap")->compression,
            mpack::Compression::kZstd);
  EXPECT_EQ(reader->Find("assets/noise.bin")->compression,
            mpack::Compression::kStored);

  EXPECT_EQ(reader->Read("maps/main.mmap"), Bytes(text));
  EXPECT_EQ(reader->Read("assets/noise.bin"), noise);
  EXPECT_EQ(reader->Read("empty.txt"), std::vector<uint8_t>{});
  EXPECT_FALSE(reader->Read("missing.txt"));
  // The small, compressible text makes the pack smaller than its contents.
  EXPECT_LT(std::filesystem::file_size(dir_ / "game.mpack"), 2 * 4096u);
}

TEST_F(MPackTest, RollsOverIntoNumberedArchives) {
  mpack::Writer writer;
  for (int i = 0; i < 5; i++) {
    writer.AddBytes("file" + std::to_string(i), Noise(1000, i));
  }
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "game", 2500, &error)) << error;
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game.mpack"));
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game_001.mpack"));
  EXPECT_TRUE(std::filesystem::exists(dir_ / "game_002.mpack"));
  EXPECT_FALSE(std::filesystem::exists(dir_ / "game_003.mpack"));

  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
  ASSERT_TRUE(reader) << error;
  for (int i = 0; i < 5; i++) {
    EXPECT_EQ(reader->Read("file" + std::to_string(i)), Noise(1000, i)) << i;
  }
  // Only archive 0 can be opened as a pack.
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game_001.mpack"));
}

TEST_F(MPackTest, ZeroMaxSizeKeepsOneArchive) {
  mpack::Writer writer;
  for (int i = 0; i < 5; i++) {
    writer.AddBytes("file" + std::to_string(i), Noise(1000, i));
  }
  std::string error;
  ASSERT_TRUE(writer.Write(dir_, "game", mpack::kUnlimitedArchiveBytes, &error))
      << error;
  EXPECT_FALSE(std::filesystem::exists(dir_ / "game_001.mpack"));
  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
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

  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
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
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpack"));
}

TEST_F(MPackTest, DetectsCorruptData) {
  mpack::Writer writer;
  writer.AddBytes("noise.bin", Noise(256, 7));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  auto reader = mpack::Reader::Open(dir_ / "game.mpack");
  ASSERT_TRUE(reader);
  const uint64_t offset = reader->Find("noise.bin")->offset;
  reader.reset();

  {
    std::fstream file(dir_ / "game.mpack",
                      std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(offset + 10));
    file.put(static_cast<char>(Noise(256, 7)[10] ^ 0x5a));
  }
  reader = mpack::Reader::Open(dir_ / "game.mpack");
  ASSERT_TRUE(reader);
  std::string error;
  EXPECT_FALSE(reader->Read("noise.bin", &error));
  EXPECT_NE(error.find("checksum"), std::string::npos) << error;
}

namespace {

// Overwrites bytes of a file in place (index layout: see mpack.cc).
void Patch(const std::filesystem::path& file, std::streamoff offset,
           const void* bytes, size_t size) {
  std::fstream out(file, std::ios::binary | std::ios::in | std::ios::out);
  out.seekp(offset);
  out.write(static_cast<const char*>(bytes),
            static_cast<std::streamsize>(size));
}

}  // namespace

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
  for (uint32_t i = 0; i < bucket_count; i++) Patch(index, 32 + i * 4, &one, 4);
  std::string error;
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpack", &error));
}

// strings_size is read from the file; adding it to the other sizes must not be
// able to wrap around to the real file size and slip a huge bucket table past
// the check (which then tried to allocate it).
TEST_F(MPackTest, IndexSizeArithmeticDoesNotWrap) {
  mpack::Writer writer;
  writer.AddBytes("a", Noise(8, 1));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  const auto index = dir_ / "game.mindex";
  const uint64_t file_size = std::filesystem::file_size(index);
  const uint32_t bucket_count = 1u << 31;
  const uint32_t entry_count = 1;
  const uint64_t records = uint64_t{entry_count} * 48;
  const uint64_t table = uint64_t{bucket_count} * 4;
  const uint64_t wrapped = file_size - 32 - table - records;  // wraps mod 2^64
  Patch(index, 16, &bucket_count, 4);
  Patch(index, 24, &wrapped, 8);
  std::string error;
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpack", &error));
  // Rejected by the size check, before a table that large is allocated.
  EXPECT_NE(error.find("truncated"), std::string::npos) << error;
}

// The index is untrusted: an entry that claims more bytes than its archive
// holds must fail the read instead of sizing a buffer from the claim.
TEST_F(MPackTest, EntryOutsideItsArchiveFailsToRead) {
  mpack::Writer writer;
  writer.AddBytes("noise.bin", Noise(256, 7));
  ASSERT_TRUE(writer.Write(dir_, "game"));
  auto reader = mpack::Reader::Open(dir_ / "game.mpack");
  ASSERT_TRUE(reader);
  reader.reset();
  const auto index = dir_ / "game.mindex";
  uint32_t bucket_count = 0;
  {
    std::ifstream in(index, std::ios::binary);
    in.seekg(16);
    in.read(reinterpret_cast<char*>(&bucket_count), 4);
  }
  // First (only) record: stored_size is at +24 and size at +32.
  const std::streamoff record = 32 + std::streamoff{bucket_count} * 4;
  const uint64_t huge = 1ull << 30;
  Patch(index, record + 24, &huge, 8);
  Patch(index, record + 32, &huge, 8);
  reader = mpack::Reader::Open(dir_ / "game.mpack");
  ASSERT_TRUE(reader);
  std::string error;
  EXPECT_FALSE(reader->Read("noise.bin", &error));
  EXPECT_NE(error.find("outside"), std::string::npos) << error;
}

// A compressed entry may not claim more than zlib can produce from its stored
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
  const std::streamoff record = 32 + std::streamoff{bucket_count} * 4;
  for (uint64_t claimed : {uint64_t{1} << 31, uint64_t{4096 + 1}}) {
    Patch(index, record + 32, &claimed, 8);
    auto reader = mpack::Reader::Open(dir_ / "game.mpack");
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
    writer.AddBytes("materials/mat_" + std::to_string(i) + ".filamat",
                    Bytes(shared + "variant=" + std::to_string(i)));
  }
  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "engine", mpack::kDefaultMaxArchiveBytes, &error))
      << error;

  // Solid compression deduplicates the shared 8 KB payload across all 6 files.
  EXPECT_LT(std::filesystem::file_size(dir_ / "engine.mpack"), 4096u);

  auto reader = mpack::Reader::Open(dir_ / "engine.mpack", &error);
  ASSERT_TRUE(reader) << error;
  for (int i = 0; i < 6; i++) {
    const std::string path = "materials/mat_" + std::to_string(i) + ".filamat";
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
  // The solid block table is appended at the end (32 bytes per block);
  // its uncompressed size field sits at the last 8 bytes of the record.
  const uint64_t huge = 1ull << 30;
  Patch(index, static_cast<std::streamoff>(index_size - 8), &huge, 8);
  std::string error;
  EXPECT_FALSE(mpack::Reader::Open(dir_ / "game.mpack", &error));
}

TEST_F(MPackTest, MissingDataArchiveFailsToRead) {
  mpack::Writer writer;
  for (int i = 0; i < 8; i++) {
    writer.AddBytes("file" + std::to_string(i), Noise(2048, i));
  }
  ASSERT_TRUE(writer.Write(dir_, "game", 4096));
  auto reader = mpack::Reader::Open(dir_ / "game.mpack");
  ASSERT_TRUE(reader);
  std::filesystem::remove(dir_ / "game_001.mpack");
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
  auto reader = mpack::Reader::Open(dir_ / "game.mpack");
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
  mpack::Writer writer;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(source)) {
    const auto rel = entry.path().lexically_relative(source);
    if (!entry.is_regular_file() || rel.begin()->string().starts_with('.') ||
        *rel.begin() == "scripts") {
      continue;
    }
    writer.Add(rel.generic_string(), entry.path());
  }
  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;
  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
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

// A shipped game has no loose files: a model's textures, spelled with
// Windows separators and the wrong case as OBJ files often are, must still be
// found in the pack.
TEST_F(MPackTest, ModelFindsItsTexturesInAPack) {
  const uint8_t pixels[4 * 4 * 4] = {};
  ASSERT_TRUE(stbi_write_png((dir_ / "stone.png").string().c_str(), 4, 4, 4,
                             pixels, 16));
  mpack::Writer writer;
  writer.AddBytes(
      "models/box/box.obj",
      Bytes("mtllib box.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\n"
            "vt 0 1\nusemtl Stone\nf 1/1 2/2 3/3\nusemtl Brick\nf 1/1 2/2 "
            "3/3\n"));
  writer.AddBytes("models/box/box.mtl",
                  Bytes("newmtl Stone\nKd 1 1 1\nmap_Kd textures\\Stone.PNG\n"
                        "newmtl Brick\nKd 1 1 1\nmap_Kd textures/stone.png\n"));
  writer.Add("models/box/textures/stone.png", dir_ / "stone.png");
  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;
  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
  ASSERT_TRUE(reader) << error;

  const std::filesystem::path root = dir_ / "shipped";
  os::Mount(root, reader);
  EXPECT_EQ(os::ListDirectory(root / "models/box/textures"),
            std::vector<std::string>{"stone.png"});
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
  mpack::Writer writer;
  writer.AddBytes("models/box/box.obj",
                  Bytes("v 0 0 0\nv 100 0 0\nv 0 100 0\nf 1 2 3\n"));
  writer.AddBytes("models/box/box.obj.mimport",
                  Bytes("[mimport]\nformat = 2\n[mimport.props]\n"
                        "scale = 0.01\nuse_file_scale = false\n"));
  std::string error;
  ASSERT_TRUE(
      writer.Write(dir_, "game", mpack::kDefaultMaxArchiveBytes, &error))
      << error;
  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
  ASSERT_TRUE(reader) << error;

  const std::filesystem::path root = dir_ / "shipped";
  os::Mount(root, reader);
  const std::string model_path = (root / "models/box/box.obj").string();
  const ModelImportSettings settings =
      ModelImportSettings::ForFile(model_path, ModelImportSettings{});
  EXPECT_FLOAT_EQ(settings.scale, 0.01f);
  EXPECT_FALSE(settings.use_file_scale);

  auto model = Model::Load(model_path, settings, &error);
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
  put_u32(archive, 4, mpack::kVersion);
  put_u16(archive, 8, 0);   // archive_index
  put_u16(archive, 10, 0);  // archive_count = 0 (invalid)

  std::vector<uint8_t> index(32 + 16 * 4, 0);
  index[0] = 'M';
  index[1] = 'I';
  index[2] = 'D';
  index[3] = 'X';
  put_u32(index, 4, mpack::kVersion);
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

  auto reader = mpack::Reader::Open(dir_ / "game.mpack", &error);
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
