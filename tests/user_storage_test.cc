// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "storage/user_storage.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "os/filesystem.h"
#include "project/project.h"
#include "storage/local_storage_backend.h"

namespace Mercury {
namespace {

namespace fs = std::filesystem;

struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() /
           ("mercury_storage_test_" + std::to_string(std::random_device{}()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct StorageResetGuard {
  ~StorageResetGuard() { UserStorage::Shutdown(); }
};

class MockAsyncBackend : public UserStorageBackend {
 public:
  bool SupportsSync() const override { return false; }

  StorageResult<std::vector<uint8_t>> ReadBytes(std::string_view) override {
    return StorageResult<std::vector<uint8_t>>::Fail(
        "sync read not supported by async backend");
  }
  StorageStatus WriteBytes(std::string_view,
                           std::span<const uint8_t>) override {
    return StorageStatus::Fail("sync write not supported by async backend");
  }
  StorageStatus Remove(std::string_view) override {
    return StorageStatus::Fail("sync remove not supported by async backend");
  }
  bool Exists(std::string_view key) override {
    return files_.contains(std::string(key));
  }
  StorageResult<std::vector<std::string>> ListFiles(std::string_view) override {
    return StorageResult<std::vector<std::string>>::Fail(
        "sync list not supported by async backend");
  }

  void ReadBytesAsync(
      std::string_view key,
      std::function<void(StorageResult<std::vector<uint8_t>>)> cb) override {
    std::string k(key);
    pending_.push_back([this, k = std::move(k), cb = std::move(cb)]() mutable {
      auto it = files_.find(k);
      if (it == files_.end()) {
        cb(StorageResult<std::vector<uint8_t>>::Fail("not found"));
      } else {
        cb(StorageResult<std::vector<uint8_t>>::Ok(it->second));
      }
    });
  }

  void WriteBytesAsync(std::string_view key, std::vector<uint8_t> data,
                       std::function<void(StorageStatus)> cb) override {
    std::string k(key);
    pending_.push_back([this, k = std::move(k), d = std::move(data),
                        cb = std::move(cb)]() mutable {
      files_[k] = std::move(d);
      cb(StorageStatus::Ok());
    });
  }

  void RemoveAsync(std::string_view key,
                   std::function<void(StorageStatus)> cb) override {
    std::string k(key);
    pending_.push_back([this, k = std::move(k), cb = std::move(cb)]() mutable {
      files_.erase(k);
      cb(StorageStatus::Ok());
    });
  }

  void ListFilesAsync(
      std::string_view prefix,
      std::function<void(StorageResult<std::vector<std::string>>)> cb)
      override {
    std::string p(prefix);
    pending_.push_back([this, p = std::move(p), cb = std::move(cb)]() mutable {
      std::vector<std::string> out;
      for (const auto& [k, _] : files_) {
        if (p.empty() || k == p || k.starts_with(p + "/")) out.push_back(k);
      }
      std::sort(out.begin(), out.end());
      cb(StorageResult<std::vector<std::string>>::Ok(std::move(out)));
    });
  }

  void Tick() override {
    tick_count_++;
    auto tasks = std::move(pending_);
    pending_.clear();
    for (auto& task : tasks) task();
  }

  void Shutdown() override { shutdown_called_ = true; }

  int tick_count_ = 0;
  bool shutdown_called_ = false;
  std::unordered_map<std::string, std::vector<uint8_t>> files_;
  std::vector<std::function<void()>> pending_;
};

TEST(UserStorageTest, NormalizesKeysAndRejectsTraversal) {
  std::string out;
  std::string error;

  EXPECT_TRUE(NormalizeUserKey("slots/slot1.sav", &out, &error));
  EXPECT_EQ(out, "slots/slot1.sav");

  EXPECT_TRUE(NormalizeUserKey("user://slots\\slot1.sav", &out, &error));
  EXPECT_EQ(out, "slots/slot1.sav");

  EXPECT_FALSE(NormalizeUserKey("", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("user://", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("/abs/path.sav", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("../escape.sav", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("slots/../escape.sav", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("slots/./slot.sav", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("slots//slot.sav", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("slots/", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("C:slot.sav", &out, &error));
  EXPECT_FALSE(NormalizeUserKey("bad:name.sav", &out, &error));

  EXPECT_TRUE(NormalizeUserPrefix("", &out, &error));
  EXPECT_EQ(out, "");
  EXPECT_TRUE(NormalizeUserPrefix("user://slots/", &out, &error));
  EXPECT_EQ(out, "slots");
  EXPECT_FALSE(NormalizeUserPrefix("../slots", &out, &error));
}

TEST(UserStorageTest, SanitizesAppScopeAndResolvesUserDataDir) {
  EXPECT_EQ(os::SanitizeAppScope("com.studio.my-game"), "com.studio.my-game");
  EXPECT_EQ(os::SanitizeAppScope("Neon Pong!"), "Neon-Pong");
  EXPECT_EQ(os::SanitizeAppScope("../.."), "mercury-game");
  EXPECT_EQ(os::SanitizeAppScope("___"), "mercury-game");
  EXPECT_EQ(os::SanitizeAppScope("CON"), "mercury-CON");

  EXPECT_TRUE(IsUserPath("user://save.mtext"));
  EXPECT_FALSE(IsUserPath("res://maps/main.mmap"));

  const fs::path resolved = os::UserDataDir("com.mercury.test");
  EXPECT_FALSE(resolved.empty());
  EXPECT_EQ(resolved.filename(), "com.mercury.test");
}

TEST(UserStorageTest, LocalBackendCrudMTextAndSymlinkSafety) {
  TempDir tmp;
  StorageResetGuard guard;

  auto backend = std::make_shared<LocalUserStorageBackend>(tmp.path / "saves");
  std::string error;
  ASSERT_TRUE(UserStorage::SetBackend(backend, "test-game", &error)) << error;
  ASSERT_TRUE(UserStorage::HasBackend());
  ASSERT_TRUE(UserStorage::IsReady());
  ASSERT_TRUE(UserStorage::GetLocalRoot().has_value());
  EXPECT_EQ(*UserStorage::GetLocalRoot(), tmp.path / "saves");

  // Write and read text + binary
  ASSERT_TRUE(UserStorage::WriteText("user://profiles/p1/name.txt", "Alice"));
  EXPECT_TRUE(UserStorage::Exists("profiles/p1/name.txt"));

  auto read_text = UserStorage::ReadText("profiles/p1/name.txt");
  ASSERT_TRUE(read_text.ok) << read_text.error;
  EXPECT_EQ(read_text.value, "Alice");

  // Overwrite atomically
  ASSERT_TRUE(UserStorage::WriteText("profiles/p1/name.txt", "Bob"));
  read_text = UserStorage::ReadText("user://profiles/p1/name.txt");
  ASSERT_TRUE(read_text.ok);
  EXPECT_EQ(read_text.value, "Bob");

  // Structured FlatBuffers ("MSAV") document + key-value round-trip
  mtext::Document doc;
  auto& section = doc.Add("save");
  section.properties.Set("level", 4);
  section.properties.Set("player", "Bob");
  ASSERT_TRUE(UserStorage::SaveDataDocument("slots/slot1.msav", doc));

  auto loaded = UserStorage::LoadDataDocument("user://slots/slot1.msav");
  ASSERT_TRUE(loaded.ok) << loaded.error;
  const auto* loaded_sec = loaded.value.Find("save");
  ASSERT_NE(loaded_sec, nullptr);
  EXPECT_EQ(loaded_sec->properties.GetInt("level"), 4);
  EXPECT_EQ(loaded_sec->properties.GetString("player"), "Bob");

  UserStorage::ValueMap flat;
  flat.Set("score", int64_t{42});
  flat.Set("name", "Alice");
  ASSERT_TRUE(UserStorage::SaveData("slots/flat.msav", flat));
  auto loaded_flat = UserStorage::LoadData("user://slots/flat.msav");
  ASSERT_TRUE(loaded_flat.ok) << loaded_flat.error;
  EXPECT_EQ(loaded_flat.value.GetInt("score"), 42);
  EXPECT_EQ(loaded_flat.value.GetString("name"), "Alice");
  ASSERT_TRUE(UserStorage::Remove("slots/flat.msav"));

  // Listing with and without prefix
  auto all_files = UserStorage::ListFiles();
  ASSERT_TRUE(all_files.ok);
  ASSERT_EQ(all_files.value.size(), 2u);
  EXPECT_EQ(all_files.value[0], "profiles/p1/name.txt");
  EXPECT_EQ(all_files.value[1], "slots/slot1.msav");

  auto slot_files = UserStorage::ListFiles("user://slots/");
  ASSERT_TRUE(slot_files.ok);
  ASSERT_EQ(slot_files.value.size(), 1u);
  EXPECT_EQ(slot_files.value[0], "slots/slot1.msav");

  // Remove
  ASSERT_TRUE(UserStorage::Remove("slots/slot1.msav"));
  EXPECT_FALSE(UserStorage::Exists("slots/slot1.msav"));
  // Removing a missing file is idempotent
  EXPECT_TRUE(UserStorage::Remove("slots/does_not_exist.msav"));

#if !defined(_WIN32)
  // Symlink inside user folder must be refused
  const fs::path outside = tmp.path / "outside.txt";
  {
    std::ofstream out(outside);
    out << "secret";
  }
  std::error_code ec;
  fs::create_symlink(outside, tmp.path / "saves" / "escape.txt", ec);
  if (!ec) {
    EXPECT_FALSE(UserStorage::ReadText("escape.txt").ok);
    EXPECT_FALSE(UserStorage::WriteText("escape.txt", "overwrite").ok);
    EXPECT_FALSE(UserStorage::Exists("escape.txt"));
  }
#endif
}

TEST(UserStorageTest, AsyncBackendSwappingAndTickDispatch) {
  StorageResetGuard guard;
  auto mock = std::make_shared<MockAsyncBackend>();
  ASSERT_TRUE(UserStorage::SetBackend(mock, "com.example.eos"));
  EXPECT_FALSE(UserStorage::SupportsSync());
  EXPECT_FALSE(UserStorage::GetLocalRoot().has_value());
  EXPECT_FALSE(UserStorage::WriteText("slot1.sav", "data").ok);

  bool write_done = false;
  UserStorage::WriteTextAsync("slots/slot1.sav", "hello-cloud",
                              [&](StorageStatus st) {
                                EXPECT_TRUE(st.ok);
                                write_done = true;
                              });
  EXPECT_FALSE(write_done);
  UserStorage::Tick();
  EXPECT_TRUE(write_done);
  EXPECT_EQ(mock->tick_count_, 1);

  std::string read_val;
  UserStorage::ReadTextAsync("user://slots/slot1.sav",
                             [&](StorageResult<std::string> res) {
                               ASSERT_TRUE(res.ok) << res.error;
                               read_val = res.value;
                             });
  UserStorage::Tick();
  EXPECT_EQ(read_val, "hello-cloud");

  std::vector<std::string> listed;
  UserStorage::ListFilesAsync("slots",
                              [&](StorageResult<std::vector<std::string>> res) {
                                ASSERT_TRUE(res.ok);
                                listed = std::move(res.value);
                              });
  UserStorage::Tick();
  ASSERT_EQ(listed.size(), 1u);
  EXPECT_EQ(listed[0], "slots/slot1.sav");

  UserStorage::Shutdown();
  EXPECT_TRUE(mock->shutdown_called_);
  EXPECT_FALSE(UserStorage::HasBackend());
}

}  // namespace
}  // namespace Mercury
