// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * git_vcs.h
 *
 * Git + Git LFS backend implementing VcsBackend, driven through the system
 * `git` (and optional `git-lfs`) CLI run in the open project folder.
 *
 * Covers game-development Git workflows: repository initialization with
 * Mercury .gitignore and Git LFS .gitattributes presets, remote management,
 * fetch/pull/push, staging/diffing/committing/amending, binary conflict
 * resolution (ours/theirs), branches/merges/rebases/tags, stashes, history
 * inspection (cherry-pick/revert/reset/checkout), and Git LFS file locking.
 */
#ifndef MERCURY_EDITOR_GIT_VCS_H
#define MERCURY_EDITOR_GIT_VCS_H

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "vcs_backend.h"

namespace Mercury {

class GitVcs : public VcsBackend {
 public:
  GitVcs(Console& console, EditorSettings& settings);
  ~GitVcs() override;

  // VcsBackend identity & capabilities
  std::string Id() const override { return "git"; }
  std::string DisplayName() const override { return "Git"; }
  std::string LockProviderName() const override { return "Git LFS"; }
  Console::Source ConsoleSource() const override {
    return Console::Source::kGit;
  }
  VcsCapabilities Capabilities() const override;

  // Lifecycle
  void SetProject(std::shared_ptr<Project> project,
                  bool auto_refresh = true) override;
  void Update() override;
  bool IsRepository() const override;
  std::filesystem::path ParentRepositoryRoot() const override;

  bool IsBusy() const override { return runner_.IsBusy(); }
  bool IsLoaded() const override { return loaded_; }
  std::string CurrentOperation() const override {
    return runner_.CurrentOperation();
  }
  void CancelCurrent() override { runner_.CancelCurrent(); }
  void CancelPending() override;
  const std::string& LastError() const override { return runner_.LastError(); }
  void ClearError() override { runner_.ClearError(); }
  void Refresh(bool include_network = false) override;

  // Status & queries
  const std::string& CurrentBranch() const override { return branch_; }
  bool IsDetachedHead() const { return detached_; }
  const std::string& HeadOid() const { return head_oid_; }
  const std::string& Upstream() const { return upstream_; }
  std::string HeadSummary() const override;
  std::string SyncSummary() const override;
  int AheadCount() const override { return ahead_; }
  int BehindCount() const override { return behind_; }
  bool CanPush() const override;
  bool HasUnpushedCommit() const override {
    return ahead_ > 0 || (upstream_.empty() && !history_.empty());
  }
  VcsOperationState OperationState() const override { return op_state_; }

  const std::vector<VcsChange>& Changes() const override { return changes_; }
  const std::vector<VcsRevision>& History() const override { return history_; }
  const std::vector<VcsBranch>& BranchList() const override {
    return branches_;
  }
  const std::vector<VcsTag>& Tags() const override { return tags_; }
  const std::vector<VcsRemote>& Remotes() const override { return remotes_; }
  const std::vector<VcsStash>& Stashes() const override { return stashes_; }
  const std::vector<VcsLfsRule>& LfsRules() const override {
    return lfs_rules_;
  }
  const std::map<std::string, VcsLock>& Locks() const override {
    return locks_;
  }

  const std::string& SelectedPath() const override { return selected_path_; }
  const std::vector<std::string>& DiffLines() const override {
    return diff_lines_;
  }
  const std::string& SelectedRevisionId() const override {
    return selected_revision_id_;
  }
  const std::vector<std::string>& RevisionLines() const override {
    return revision_lines_;
  }
  const std::vector<std::string>& StashDiffLines() const override {
    return stash_diff_lines_;
  }

  // Initialization
  void InitializeGit(const GitInitOptions& options) override;

  // Core actions
  void Stage(const std::vector<std::string>& paths) override;
  void StageAll() override;
  void Unstage(const std::vector<std::string>& paths) override;
  void UnstageAll() override;
  void Discard(const VcsChange& change) override;
  void Commit(const std::string& message, bool amend, bool then_push) override;
  void Push() override;
  void SwitchBranch(const std::string& name, bool is_remote = false) override;
  void CreateBranch(const std::string& name,
                    const std::string& start_point = {}) override;
  void ShowDiff(const VcsChange& change) override;
  void ShowRevision(const VcsRevision& revision) override;
  void LockPaths(const std::vector<std::string>& paths, bool lock,
                 bool force = false) override;

  // Remotes & sync
  void Fetch() override;
  void FetchRemote(const std::string& remote) override;
  void Pull(bool rebase) override;
  void AddRemote(const std::string& name, const std::string& url) override;
  void SetRemoteUrl(const std::string& name, const std::string& fetch_url,
                    const std::string& push_url = {}) override;
  void RenameRemote(const std::string& old_name,
                    const std::string& new_name) override;
  void RemoveRemote(const std::string& name) override;
  void SetUpstream(const std::string& branch, const std::string& remote,
                   const std::string& remote_branch) override;

  // Branches, merging & rebasing
  void DeleteBranch(const std::string& name, bool force = false) override;
  void RenameBranch(const std::string& old_name,
                    const std::string& new_name) override;
  void MergeBranch(const std::string& name) override;
  void RebaseBranch(const std::string& onto) override;
  void ContinueOperation() override;
  void AbortOperation() override;

  // Conflicts & ignore
  void ResolveConflictOurs(const std::string& path) override;
  void ResolveConflictTheirs(const std::string& path) override;
  void MarkResolved(const std::string& path) override;
  bool AddToGitIgnore(const std::string& pattern) override;

  // History & tags
  bool ShowAllBranches() const override { return show_all_branches_; }
  void SetShowAllBranches(bool show_all) override;
  std::string ReadLastCommitMessage() const override;
  void CheckoutCommit(const std::string& hash) override;
  void CreateTag(const std::string& name, const std::string& target,
                 const std::string& message = {}) override;
  void DeleteTag(const std::string& name) override;
  void PushTags(const std::string& remote = {}) override;
  void CherryPick(const std::string& hash) override;
  void RevertCommit(const std::string& hash) override;
  void ResetToCommit(const std::string& hash, VcsResetMode mode) override;

  // Stashes
  void StashPush(const std::string& message, bool include_untracked) override;
  void StashApply(const std::string& ref) override;
  void StashPop(const std::string& ref) override;
  void StashDrop(const std::string& ref) override;
  void ShowStash(const std::string& ref) override;

  // Checkpoints (refs/mercury/checkpoints/<n>)
  bool SupportsCheckpoints() const override { return true; }
  VcsCheckpointResult CreateCheckpoint(const std::string& label = {}) override;
  bool ListCheckpoints(std::vector<VcsCheckpoint>& out,
                       std::string* error = nullptr) const override;
  bool RestoreCheckpoint(const std::string& name_or_ref,
                         std::string* error = nullptr) override;

  // Git LFS & file locking
  bool IsLfsAvailable() const override { return lfs_available_; }
  std::string LfsVersion() const override { return lfs_version_; }
  std::string LfsStatusMessage() const override { return lfs_status_; }
  void InstallLfs() override;
  void ApplyMercuryLfsPresets(bool lockable_binaries,
                              bool lockable_scenes) override;
  void LfsTrack(const std::string& pattern, bool lockable = false) override;
  void LfsUntrack(const std::string& pattern) override;
  void LfsPull() override;
  void LfsFetch() override;
  void RefreshLocks() override;

  // User identity
  std::string ReadUserName() const override { return user_name_; }
  std::string ReadUserEmail() const override { return user_email_; }
  void WriteUserIdentity(const std::string& name, const std::string& email,
                         bool global = false) override;

  // Pure parsing helpers exposed for unit testing
  struct ParsedStatus {
    std::string head_oid;
    std::string branch;
    std::string upstream;
    bool detached = false;
    int ahead = 0;
    int behind = 0;
    std::vector<VcsChange> changes;
  };
  static std::string UnquoteGitPath(std::string_view raw);
  static ParsedStatus ParseStatusPorcelainV2(
      const std::vector<std::string>& lines);
  static std::vector<VcsBranch> ParseBranchesOutput(
      const std::vector<std::string>& lines);
  static std::vector<VcsTag> ParseTagsOutput(
      const std::vector<std::string>& lines);
  static std::vector<VcsRemote> ParseRemotesOutput(
      const std::vector<std::string>& lines);
  static std::vector<VcsRevision> ParseLogOutput(
      const std::vector<std::string>& lines);
  static std::vector<VcsStash> ParseStashOutput(
      const std::vector<std::string>& lines);
  static std::vector<VcsLfsRule> ParseGitAttributes(std::string_view text);
  static bool ParseLfsLocksJson(std::string_view json_text,
                                std::map<std::string, VcsLock>* out);
  static std::string DefaultGitIgnoreText();
  static std::string MercuryLfsAttributesBlock(bool lockable_binaries,
                                               bool lockable_scenes);

 private:
  void Run(std::vector<std::string> args, VcsProcessRunner::Callback done = {},
           bool quiet = false, std::string op_label = {},
           bool suppress_error = false);
  void RunLfs(std::vector<std::string> args,
              VcsProcessRunner::Callback done = {}, bool quiet = false,
              std::string op_label = {}, bool suppress_error = false);
  bool RunGitSync(const std::vector<std::string>& args,
                  std::vector<std::string>& out_lines,
                  std::string* error = nullptr) const;
  bool HasLfsTrackingRules() const;
  std::string PickPushRemote() const;
  void CheckLfsAvailability();
  void RefreshGitAttributes();
  void QueryLfsLocks(bool interactive);
  std::filesystem::path ResolveGitDir() const;
  void DetectOperationState();
  std::string PickDefaultRemote() const;
  bool WriteMergedGitAttributes(bool lockable_binaries, bool lockable_scenes);
  void PreviewUntrackedFile(const std::string& path);

  VcsProcessRunner runner_;
  bool refresh_queued_ = false;
  bool refresh_pending_ = false;
  bool refresh_pending_network_ = false;
  bool loaded_ = false;
  bool show_all_branches_ = false;

  std::string head_oid_;
  std::string branch_;
  std::string upstream_;
  bool detached_ = false;
  int ahead_ = 0;
  int behind_ = 0;
  VcsOperationState op_state_ = VcsOperationState::kNone;

  std::vector<VcsChange> changes_;
  std::vector<VcsRevision> history_;
  std::vector<VcsBranch> branches_;
  std::vector<VcsTag> tags_;
  std::vector<VcsRemote> remotes_;
  std::vector<VcsStash> stashes_;
  std::vector<VcsLfsRule> lfs_rules_;
  std::map<std::string, VcsLock> locks_;

  bool lfs_checked_ = false;
  bool lfs_available_ = false;
  std::string lfs_version_;
  std::string lfs_status_;

  std::string user_name_;
  std::string user_email_;
  std::string last_commit_message_;

  std::string selected_path_;
  std::vector<std::string> diff_lines_;
  std::string selected_revision_id_;
  std::vector<std::string> revision_lines_;
  std::string selected_stash_ref_;
  std::vector<std::string> stash_diff_lines_;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_GIT_VCS_H
