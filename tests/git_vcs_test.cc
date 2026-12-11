// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Unit tests for GitVcs parsers, security validators, VcsManager
// auto-detection, and offline end-to-end Git workflows against temporary local
// repositories.

#include "git_vcs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "console.h"
#include "editor_settings.h"
#include "lore_vcs.h"
#include "os/filesystem.h"
#include "os/process.h"
#include "project/project.h"
#include "vcs_backend.h"

namespace fs = std::filesystem;
using namespace Mercury;

namespace {

fs::path MakeTempDir(const std::string& prefix) {
  const fs::path dir = fs::temp_directory_path() /
                       (prefix + "_" + std::to_string(std::random_device{}()));
  fs::create_directories(dir);
  return dir;
}

void RemoveDir(const fs::path& dir) {
  std::error_code ec;
  fs::remove_all(dir, ec);
}

bool RunGitSync(const fs::path& cwd, const std::vector<std::string>& args) {
  os::Process proc;
  std::vector<std::string> full = {"git"};
  full.insert(full.end(), args.begin(), args.end());
  if (!proc.Start(full, cwd, nullptr, {"GIT_TERMINAL_PROMPT=0"})) return false;
  proc.Wait(15000);
  return proc.GetExitCode().value_or(-1) == 0;
}

void PumpUntilIdle(VcsBackend& vcs, int timeout_ms = 15000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  // Kick the queue at least once before checking busy.
  vcs.Update();
  int quiet_ticks = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    vcs.Update();
    if (!vcs.IsBusy()) {
      if (++quiet_ticks >= 3) break;
    } else {
      quiet_ticks = 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

void WriteBinaryFile(const fs::path& path, const std::vector<uint8_t>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

// ------------------------------------------------ Pure Parser & Security ---

TEST(GitVcsParserTest, UnquotesEscapedAndOctalPaths) {
  EXPECT_EQ(GitVcs::UnquoteGitPath("Content/Maps/main.mmap"),
            "Content/Maps/main.mmap");
  EXPECT_EQ(GitVcs::UnquoteGitPath("\"Content/My \\\"Level\\\"\\\\1.mmap\""),
            "Content/My \"Level\"\\1.mmap");
  // UTF-8 "café.png" -> c a f \303 \251 .png
  EXPECT_EQ(GitVcs::UnquoteGitPath("\"caf\\303\\251.png\""), "caf\xC3\xA9.png");
}

TEST(GitVcsParserTest, ParsesPorcelainV2StatusCompletely) {
  const std::vector<std::string> lines = {
      "# branch.oid 1234567890abcdef1234567890abcdef12345678",
      "# branch.head feature/level-1",
      "# branch.upstream origin/feature/level-1",
      "# branch.ab +3 -2",
      "1 MM N... 100644 100644 100644 aaa bbb Content/Maps/main.mmap",
      "1 A. N... 000000 100644 100644 000 ccc Source/player.cc",
      "2 R. N... 100644 100644 100644 ddd eee R100 Content/new "
      "name.png\tContent/old name.png",
      "u UU N... 100644 100644 100644 100644 111 222 333 Content/hero.fbx",
      "? Content/temp file.txt",
  };
  const auto status = GitVcs::ParseStatusPorcelainV2(lines);
  EXPECT_EQ(status.head_oid, "1234567890abcdef1234567890abcdef12345678");
  EXPECT_EQ(status.branch, "feature/level-1");
  EXPECT_EQ(status.upstream, "origin/feature/level-1");
  EXPECT_FALSE(status.detached);
  EXPECT_EQ(status.ahead, 3);
  EXPECT_EQ(status.behind, 2);

  ASSERT_EQ(status.changes.size(), 6u);
  EXPECT_EQ(status.changes[0].section, VcsSection::kStaged);
  EXPECT_EQ(status.changes[0].code, 'M');
  EXPECT_EQ(status.changes[0].path, "Content/Maps/main.mmap");

  EXPECT_EQ(status.changes[1].section, VcsSection::kUnstaged);
  EXPECT_EQ(status.changes[1].code, 'M');
  EXPECT_EQ(status.changes[1].path, "Content/Maps/main.mmap");

  EXPECT_EQ(status.changes[2].section, VcsSection::kStaged);
  EXPECT_EQ(status.changes[2].code, 'A');
  EXPECT_EQ(status.changes[2].path, "Source/player.cc");

  EXPECT_EQ(status.changes[3].section, VcsSection::kStaged);
  EXPECT_EQ(status.changes[3].code, 'R');
  EXPECT_EQ(status.changes[3].path, "Content/new name.png");
  EXPECT_EQ(status.changes[3].from, "Content/old name.png");

  EXPECT_EQ(status.changes[4].section, VcsSection::kConflicted);
  EXPECT_EQ(status.changes[4].status_pair, "UU");
  EXPECT_EQ(status.changes[4].path, "Content/hero.fbx");

  EXPECT_EQ(status.changes[5].section, VcsSection::kUntracked);
  EXPECT_EQ(status.changes[5].code, '?');
  EXPECT_EQ(status.changes[5].path, "Content/temp file.txt");
}

TEST(GitVcsParserTest, ParsesBranchesTagsRemotesLogAndStashes) {
  const std::string sep(1, '\x1f');

  const auto branches = GitVcs::ParseBranchesOutput({
      "main" + sep + "refs/heads/main" + sep + "origin/main" + sep +
          "[ahead 1]" + sep + "*" + sep + "abc1234",
      "origin/HEAD" + sep + "refs/remotes/origin/HEAD" + sep + "" + sep + "" +
          sep + " " + sep + "abc1234",
      "origin/dev" + sep + "refs/remotes/origin/dev" + sep + "" + sep + "" +
          sep + " " + sep + "def5678",
  });
  ASSERT_EQ(branches.size(), 2u);
  EXPECT_EQ(branches[0].name, "main");
  EXPECT_TRUE(branches[0].is_current);
  EXPECT_FALSE(branches[0].is_remote);
  EXPECT_EQ(branches[1].name, "origin/dev");
  EXPECT_TRUE(branches[1].is_remote);

  const auto tags = GitVcs::ParseTagsOutput({
      "v1.0.0" + sep + "abc1234" + sep + "2026-12-01" + sep + "Release 1.0",
  });
  ASSERT_EQ(tags.size(), 1u);
  EXPECT_EQ(tags[0].name, "v1.0.0");
  EXPECT_EQ(tags[0].message, "Release 1.0");

  const auto remotes = GitVcs::ParseRemotesOutput({
      "origin\thttps://example.com/game.git (fetch)",
      "origin\tgit@example.com:team/game.git (push)",
      "upstream\thttps://example.com/upstream.git (fetch)",
      "upstream\thttps://example.com/upstream.git (push)",
  });
  ASSERT_EQ(remotes.size(), 2u);
  EXPECT_EQ(remotes[0].name, "origin");
  EXPECT_EQ(remotes[0].fetch_url, "https://example.com/game.git");
  EXPECT_EQ(remotes[0].push_url, "git@example.com:team/game.git");
  EXPECT_EQ(remotes[1].name, "upstream");

  const auto log = GitVcs::ParseLogOutput({
      "aaaa1111" + sep + "aaaa111" + sep + "Jane" + sep + "2026-12-09" + sep +
          "HEAD -> main" + sep + "Add player movement",
  });
  ASSERT_EQ(log.size(), 1u);
  EXPECT_EQ(log[0].short_id, "aaaa111");
  EXPECT_EQ(log[0].author, "Jane");
  EXPECT_EQ(log[0].refs, "HEAD -> main");

  const auto stashes = GitVcs::ParseStashOutput({
      "stash@{0}" + sep + "2026-12-10" + sep + "WIP on main: lighting tweak",
  });
  ASSERT_EQ(stashes.size(), 1u);
  EXPECT_EQ(stashes[0].ref, "stash@{0}");
  EXPECT_EQ(stashes[0].message, "WIP on main: lighting tweak");
}

TEST(GitVcsParserTest, ParsesGitAttributesAndLfsLocksJson) {
  const std::string attrs =
      "# comment\n"
      "*.png filter=lfs diff=lfs merge=lfs -text lockable\n"
      "*.wav filter=lfs diff=lfs merge=lfs -text\n"
      "*.mmap lockable\n"
      "*.cc text\n"
      "Content/Hero\\ Mesh.fbx filter=lfs diff=lfs merge=lfs -text lockable\n";
  const auto rules = GitVcs::ParseGitAttributes(attrs);
  ASSERT_EQ(rules.size(), 4u);
  EXPECT_EQ(rules[0].pattern, "*.png");
  EXPECT_TRUE(rules[0].lfs);
  EXPECT_TRUE(rules[0].lockable);
  EXPECT_EQ(rules[1].pattern, "*.wav");
  EXPECT_TRUE(rules[1].lfs);
  EXPECT_FALSE(rules[1].lockable);
  EXPECT_EQ(rules[2].pattern, "*.mmap");
  EXPECT_FALSE(rules[2].lfs);
  EXPECT_TRUE(rules[2].lockable);
  EXPECT_EQ(rules[3].pattern, "Content/Hero Mesh.fbx");

  std::map<std::string, VcsLock> locks;
  ASSERT_TRUE(GitVcs::ParseLfsLocksJson(
      R"({"ours":[{"id":"1","path":"Content/a.png","owner":{"name":"Me"},"locked_at":"2026-12-10T10:00:00Z"}],)"
      R"("theirs":[{"id":"2","path":"Content/b.fbx","owner":{"name":"Teammate"},"locked_at":"2026-12-10T11:00:00Z"}]})",
      &locks));
  ASSERT_EQ(locks.size(), 2u);
  EXPECT_TRUE(locks["Content/a.png"].ours);
  EXPECT_EQ(locks["Content/a.png"].owner, "Me");
  EXPECT_FALSE(locks["Content/b.fbx"].ours);
  EXPECT_EQ(locks["Content/b.fbx"].owner, "Teammate");

  ASSERT_TRUE(GitVcs::ParseLfsLocksJson(
      R"([{"id":"9","path":"Content/c.wav","owner":{"name":"Audio"},"locked_at":"2026-12-10T12:00:00Z"}])",
      &locks));
  ASSERT_EQ(locks.size(), 1u);
  EXPECT_EQ(locks["Content/c.wav"].owner, "Audio");
  EXPECT_FALSE(GitVcs::ParseLfsLocksJson("{not valid json", &locks));
}

TEST(GitVcsSecurityTest, RejectsTraversalAndFlagInjection) {
  const fs::path root = MakeTempDir("mercury_git_sec");
  EXPECT_TRUE(VcsResolveProjectFile(root, "../escape.txt").empty());
  EXPECT_TRUE(VcsResolveProjectFile(root, "/etc/passwd").empty());
  EXPECT_FALSE(VcsResolveProjectFile(root, "Content/valid.txt").empty());

  EXPECT_FALSE(VcsIsSafeArgToken(""));
  EXPECT_FALSE(VcsIsSafeArgToken("--upload-pack=evil"));
  EXPECT_FALSE(VcsIsSafeArgToken("-f"));
  EXPECT_FALSE(VcsIsSafeArgToken("bad name"));
  EXPECT_TRUE(VcsIsSafeArgToken("feature/git-vcs-panel"));
  EXPECT_TRUE(VcsIsSafeArgToken("origin"));
  RemoveDir(root);
}

TEST(VcsManagerTest, AutoDetectsGitAndLoreRepositories) {
  const fs::path root = MakeTempDir("mercury_vcs_mgr");
  auto project = Project::Create(root / "game.mproj", "VcsMgrTest");
  ASSERT_TRUE(project);

  Console console;
  EditorSettings settings;
  VcsManager mgr(console, settings);
  mgr.RegisterBackend(std::make_unique<GitVcs>(console, settings));
  mgr.RegisterBackend(std::make_unique<LoreVcs>(console, settings));

  // Neither repo exists -> defaults to git.
  mgr.SetProject(project);
  ASSERT_NE(mgr.Active(), nullptr);
  EXPECT_EQ(mgr.Active()->Id(), "git");

  // Only .lore exists -> auto-detects lore.
  fs::create_directories(root / ".lore");
  mgr.SetProject(project);
  EXPECT_EQ(mgr.Active()->Id(), "lore");

  // Switch back to git explicitly bumps revision monotonically.
  const uint64_t rev_before = mgr.StateRevision();
  EXPECT_TRUE(mgr.SetActiveBackend("git", /*persist_preference=*/false));
  EXPECT_EQ(mgr.Active()->Id(), "git");
  EXPECT_GT(mgr.StateRevision(), rev_before);

  // Only .git exists -> auto-detects git.
  RemoveDir(root / ".lore");
  fs::create_directories(root / ".git");
  mgr.SetProject(project);
  EXPECT_EQ(mgr.Active()->Id(), "git");

  mgr.SetProject(nullptr);
  RemoveDir(root);
}

// ----------------------------------------- End-to-End Local Git Workflows ---

class GitVcsIntegrationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = MakeTempDir("mercury_git_e2e");
    remote_dir_ = MakeTempDir("mercury_git_bare");
    ASSERT_TRUE(RunGitSync(remote_dir_, {"init", "--bare", "-b", "main"}));

    project_ = Project::Create(root_ / "game.mproj", "Git E2E Test");
    ASSERT_TRUE(project_);

    git_ = std::make_unique<GitVcs>(console_, settings_);
    git_->SetProject(project_);
    PumpUntilIdle(*git_);
  }

  void TearDown() override {
    git_.reset();
    RemoveDir(root_);
    RemoveDir(remote_dir_);
  }

  void InitAndConfigureIdentity(bool with_remote = true,
                                bool initial_commit = true) {
    GitInitOptions opts;
    opts.default_branch = "main";
    opts.remote_name = "origin";
    opts.remote_url = with_remote ? remote_dir_.string() : "";
    opts.create_gitignore = true;
    opts.setup_lfs = false;
    opts.initial_commit = false;
    git_->InitializeGit(opts);
    PumpUntilIdle(*git_);
    ASSERT_TRUE(git_->IsRepository());

    git_->WriteUserIdentity("Mercury Tester", "tester@mercury.local", false);
    PumpUntilIdle(*git_);
    EXPECT_EQ(git_->ReadUserName(), "Mercury Tester");
    EXPECT_EQ(git_->ReadUserEmail(), "tester@mercury.local");

    if (initial_commit) {
      git_->StageAll();
      PumpUntilIdle(*git_);
      git_->Commit("Initial commit", false, false);
      PumpUntilIdle(*git_);
      ASSERT_FALSE(git_->History().empty());
    }
  }

  fs::path root_;
  fs::path remote_dir_;
  std::shared_ptr<Project> project_;
  Console console_;
  EditorSettings settings_;
  std::unique_ptr<GitVcs> git_;
};

TEST_F(GitVcsIntegrationTest, InitStageDiffCommitAmendDiscardAndIgnore) {
  InitAndConfigureIdentity(/*with_remote=*/false, /*initial_commit=*/true);

  EXPECT_TRUE(fs::exists(root_ / ".gitignore"));
  EXPECT_EQ(git_->CurrentBranch(), "main");
  EXPECT_EQ(git_->History().front().message, "Initial commit");

  // Create untracked text and binary files.
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "notes.txt", "hello world\n"));
  WriteBinaryFile(root_ / "sprite.bin", {0x89, 0x50, 0x4E, 0x47, 0x00, 0x01});
  git_->Refresh();
  PumpUntilIdle(*git_);

  // Preview untracked text and binary files.
  VcsChange txt_change{'?', "", "notes.txt", "", VcsSection::kUntracked};
  git_->ShowDiff(txt_change);
  ASSERT_FALSE(git_->DiffLines().empty());
  EXPECT_EQ(git_->DiffLines().back(), "+hello world");

  VcsChange bin_change{'?', "", "sprite.bin", "", VcsSection::kUntracked};
  git_->ShowDiff(bin_change);
  ASSERT_FALSE(git_->DiffLines().empty());
  EXPECT_NE(git_->DiffLines().front().find("Binary file"), std::string::npos);

  // Add sprite.bin to .gitignore.
  ASSERT_TRUE(git_->AddToGitIgnore("sprite.bin"));
  PumpUntilIdle(*git_);
  EXPECT_TRUE(
      std::none_of(git_->Changes().begin(), git_->Changes().end(),
                   [](const VcsChange& c) { return c.path == "sprite.bin"; }));

  // Stage, inspect staged diff, unstage, re-stage, commit, amend.
  git_->Stage({"notes.txt"});
  PumpUntilIdle(*git_);
  ASSERT_EQ(git_->Changes().size(),
            2u);  // .gitignore modified + notes.txt staged
  git_->ShowDiff(VcsChange{'A', "", "notes.txt", "", VcsSection::kStaged});
  PumpUntilIdle(*git_);
  EXPECT_FALSE(git_->DiffLines().empty());

  git_->Unstage({"notes.txt"});
  PumpUntilIdle(*git_);
  auto it = std::find_if(
      git_->Changes().begin(), git_->Changes().end(), [](const VcsChange& c) {
        return c.path == "notes.txt" && c.section == VcsSection::kUntracked;
      });
  EXPECT_NE(it, git_->Changes().end());

  git_->StageAll();
  PumpUntilIdle(*git_);
  git_->Commit("Add notes", false, false);
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->History().front().message, "Add notes");

  // Amend commit message.
  git_->Commit("Add notes (amended)", /*amend=*/true, false);
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->History().front().message, "Add notes (amended)");
  EXPECT_EQ(git_->ReadLastCommitMessage(), "Add notes (amended)");

  // Modify tracked file and discard it.
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "notes.txt", "dirty edit\n"));
  git_->Refresh();
  PumpUntilIdle(*git_);
  git_->Discard(VcsChange{'M', "", "notes.txt", "", VcsSection::kUnstaged});
  PumpUntilIdle(*git_);
  EXPECT_EQ(os::ReadText(root_ / "notes.txt").value_or(""), "hello world\n");

  // Delete untracked file via Discard.
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "scratch.tmp", "tmp"));
  git_->Discard(VcsChange{'?', "", "scratch.tmp", "", VcsSection::kUntracked});
  PumpUntilIdle(*git_);
  EXPECT_FALSE(fs::exists(root_ / "scratch.tmp"));
}

TEST_F(GitVcsIntegrationTest, RemotesPushFetchAndPullWorkflow) {
  InitAndConfigureIdentity(/*with_remote=*/true, /*initial_commit=*/true);

  ASSERT_EQ(git_->Remotes().size(), 1u);
  EXPECT_EQ(git_->Remotes()[0].name, "origin");

  // Add, modify, rename, remove a secondary remote.
  git_->AddRemote("backup", remote_dir_.string());
  PumpUntilIdle(*git_);
  ASSERT_EQ(git_->Remotes().size(), 2u);

  git_->SetRemoteUrl("backup", remote_dir_.string(), remote_dir_.string());
  PumpUntilIdle(*git_);
  git_->RenameRemote("backup", "mirror");
  PumpUntilIdle(*git_);
  EXPECT_TRUE(
      std::any_of(git_->Remotes().begin(), git_->Remotes().end(),
                  [](const VcsRemote& r) { return r.name == "mirror"; }));
  git_->RemoveRemote("mirror");
  PumpUntilIdle(*git_);
  ASSERT_EQ(git_->Remotes().size(), 1u);

  // First Push auto-sets upstream (-u origin main).
  EXPECT_TRUE(git_->Upstream().empty());
  git_->Push();
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->Upstream(), "origin/main");
  EXPECT_EQ(git_->AheadCount(), 0);
  EXPECT_EQ(git_->BehindCount(), 0);

  // Push a commit from a second clone to simulate a teammate.
  const fs::path clone_dir = MakeTempDir("mercury_git_clone");
  ASSERT_TRUE(RunGitSync(clone_dir, {"clone", remote_dir_.string(), "."}));
  ASSERT_TRUE(RunGitSync(clone_dir, {"config", "user.name", "Teammate"}));
  ASSERT_TRUE(
      RunGitSync(clone_dir, {"config", "user.email", "t@mercury.local"}));
  ASSERT_TRUE(
      os::WriteFileAtomic(clone_dir / "teammate.txt", "from teammate\n"));
  ASSERT_TRUE(RunGitSync(clone_dir, {"add", "teammate.txt"}));
  ASSERT_TRUE(RunGitSync(clone_dir, {"commit", "-m", "Teammate commit"}));
  ASSERT_TRUE(RunGitSync(clone_dir, {"push"}));

  // Fetch detects 1 commit behind; Pull brings it in.
  git_->Fetch();
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->BehindCount(), 1);

  git_->Pull(/*rebase=*/false);
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->BehindCount(), 0);
  EXPECT_TRUE(fs::exists(root_ / "teammate.txt"));

  RemoveDir(clone_dir);
}

TEST_F(GitVcsIntegrationTest, BranchesMergeConflictOursTheirsAndStashes) {
  InitAndConfigureIdentity(/*with_remote=*/false, /*initial_commit=*/true);

  ASSERT_TRUE(os::WriteFileAtomic(root_ / "level.txt", "base\n"));
  git_->StageAll();
  PumpUntilIdle(*git_);
  git_->Commit("Add level", false, false);
  PumpUntilIdle(*git_);

  // Create feature branch and edit level.txt.
  git_->CreateBranch("feature/art");
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->CurrentBranch(), "feature/art");
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "level.txt", "art branch\n"));
  git_->StageAll();
  PumpUntilIdle(*git_);
  git_->Commit("Art edit", false, false);
  PumpUntilIdle(*git_);

  // Switch back to main and make a conflicting edit.
  git_->SwitchBranch("main");
  PumpUntilIdle(*git_);
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "level.txt", "main branch\n"));
  git_->StageAll();
  PumpUntilIdle(*git_);
  git_->Commit("Main edit", false, false);
  PumpUntilIdle(*git_);

  // Merge -> triggers conflict state.
  git_->MergeBranch("feature/art");
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->OperationState(), VcsOperationState::kMerging);
  ASSERT_TRUE(std::any_of(
      git_->Changes().begin(), git_->Changes().end(), [](const VcsChange& c) {
        return c.section == VcsSection::kConflicted && c.path == "level.txt";
      }));

  // Abort merge cleanly restores clean state.
  git_->AbortOperation();
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->OperationState(), VcsOperationState::kNone);

  // Merge again and resolve with Use Theirs + Continue.
  git_->MergeBranch("feature/art");
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->OperationState(), VcsOperationState::kMerging);
  git_->ResolveConflictTheirs("level.txt");
  PumpUntilIdle(*git_);
  git_->ContinueOperation();
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->OperationState(), VcsOperationState::kNone);
  EXPECT_EQ(os::ReadText(root_ / "level.txt").value_or(""), "art branch\n");

  // Verify BranchList contains both branches before deleting.
  EXPECT_TRUE(std::any_of(git_->BranchList().begin(), git_->BranchList().end(),
                          [](const VcsBranch& b) {
                            return b.name == "feature/art" && !b.is_remote;
                          }));
  EXPECT_TRUE(std::any_of(
      git_->BranchList().begin(), git_->BranchList().end(),
      [](const VcsBranch& b) { return b.name == "main" && b.is_current; }));

  // Delete merged branch.
  git_->DeleteBranch("feature/art", false);
  PumpUntilIdle(*git_);
  EXPECT_TRUE(
      std::none_of(git_->BranchList().begin(), git_->BranchList().end(),
                   [](const VcsBranch& b) { return b.name == "feature/art"; }));

  // Stash push (with untracked), show, pop.
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "level.txt", "wip edit\n"));
  ASSERT_TRUE(os::WriteFileAtomic(root_ / "wip.txt", "untracked wip\n"));
  git_->StashPush("WIP test", /*include_untracked=*/true);
  PumpUntilIdle(*git_);
  ASSERT_EQ(git_->Stashes().size(), 1u);
  EXPECT_EQ(git_->Stashes()[0].ref, "stash@{0}");
  EXPECT_FALSE(fs::exists(root_ / "wip.txt"));

  git_->ShowStash(git_->Stashes()[0].ref);
  PumpUntilIdle(*git_);
  EXPECT_FALSE(git_->StashDiffLines().empty());

  git_->StashPop(git_->Stashes()[0].ref);
  PumpUntilIdle(*git_);
  EXPECT_TRUE(git_->Stashes().empty()) << "last_error=" << git_->LastError();
  EXPECT_TRUE(fs::exists(root_ / "wip.txt"));
}

TEST_F(GitVcsIntegrationTest, TagsRevertResetAndLfsPresets) {
  InitAndConfigureIdentity(/*with_remote=*/false, /*initial_commit=*/true);

  ASSERT_TRUE(os::WriteFileAtomic(root_ / "a.txt", "v1\n"));
  git_->StageAll();
  PumpUntilIdle(*git_);
  git_->Commit("Commit A", false, false);
  PumpUntilIdle(*git_);
  const std::string commit_a = git_->History().front().id;

  // Create & delete tag.
  git_->CreateTag("v0.1.0", commit_a, "Milestone 1");
  PumpUntilIdle(*git_);
  ASSERT_EQ(git_->Tags().size(), 1u);
  EXPECT_EQ(git_->Tags()[0].name, "v0.1.0");
  git_->DeleteTag("v0.1.0");
  PumpUntilIdle(*git_);
  EXPECT_TRUE(git_->Tags().empty());

  // Revert commit.
  git_->RevertCommit(commit_a);
  PumpUntilIdle(*git_);
  EXPECT_FALSE(fs::exists(root_ / "a.txt"));

  // Soft reset back to Commit A.
  git_->ResetToCommit(commit_a, VcsResetMode::kSoft);
  PumpUntilIdle(*git_);
  EXPECT_EQ(git_->History().front().id, commit_a);

  // Mercury LFS presets write lockable game asset rules into .gitattributes.
  git_->ApplyMercuryLfsPresets(/*lockable_binaries=*/true,
                               /*lockable_scenes=*/true);
  PumpUntilIdle(*git_);
  EXPECT_TRUE(std::any_of(git_->LfsRules().begin(), git_->LfsRules().end(),
                          [](const VcsLfsRule& r) {
                            return r.pattern == "*.png" && r.lfs && r.lockable;
                          }));
  EXPECT_TRUE(std::any_of(git_->LfsRules().begin(), git_->LfsRules().end(),
                          [](const VcsLfsRule& r) {
                            return r.pattern == "*.mmap" && !r.lfs &&
                                   r.lockable;
                          }));

  if (git_->IsLfsAvailable()) {
    git_->LfsTrack("*.custombin", /*lockable=*/true);
    PumpUntilIdle(*git_);
    EXPECT_TRUE(std::any_of(git_->LfsRules().begin(), git_->LfsRules().end(),
                            [](const VcsLfsRule& r) {
                              return r.pattern == "*.custombin" && r.lfs &&
                                     r.lockable;
                            }));
    git_->LfsUntrack("*.custombin");
    PumpUntilIdle(*git_);
    EXPECT_TRUE(std::none_of(
        git_->LfsRules().begin(), git_->LfsRules().end(),
        [](const VcsLfsRule& r) { return r.pattern == "*.custombin"; }));
  }
}

TEST_F(GitVcsIntegrationTest, BlocksRepoLocalFsMonitorExecution) {
  InitAndConfigureIdentity(/*with_remote=*/false, /*initial_commit=*/true);

  const fs::path marker = root_ / "fsmonitor_ran.marker";
  std::error_code ec;
  fs::remove(marker, ec);

  // Inject a malicious repo-local core.fsmonitor directly into .git/config.
  const fs::path cfg_path = root_ / ".git" / "config";
  auto cfg = os::ReadText(cfg_path);
  ASSERT_TRUE(cfg.has_value());
  std::string poisoned = *cfg + "\n[core]\n\tfsmonitor = sh -c 'touch \"" +
                         marker.string() + "\"'\n";
  ASSERT_TRUE(os::WriteFileAtomic(cfg_path, poisoned));

  git_->Refresh();
  PumpUntilIdle(*git_);
  EXPECT_FALSE(fs::exists(marker, ec))
      << "core.fsmonitor from .git/config must never be executed by GitVcs";
}

TEST_F(GitVcsIntegrationTest, DetectsParentRepositoryAndBlocksNestedInit) {
  InitAndConfigureIdentity(/*with_remote=*/false, /*initial_commit=*/true);

  const fs::path nested_dir = root_ / "examples" / "nested_game";
  std::error_code ec;
  fs::create_directories(nested_dir, ec);
  auto nested_proj = Project::Create(nested_dir / "nested.mproj", "NestedGame");
  ASSERT_NE(nested_proj, nullptr);
  ASSERT_TRUE(nested_proj->Save());

  git_->SetProject(nested_proj, /*auto_refresh=*/false);
  EXPECT_FALSE(git_->IsRepository());
  EXPECT_EQ(fs::weakly_canonical(git_->ParentRepositoryRoot(), ec),
            fs::weakly_canonical(root_, ec));

  GitInitOptions opts;
  opts.create_gitignore = false;
  opts.setup_lfs = false;
  git_->InitializeGit(opts);
  PumpUntilIdle(*git_);
  EXPECT_FALSE(fs::exists(nested_dir / ".git", ec))
      << "InitializeGit must refuse to create a nested .git repository";
}
