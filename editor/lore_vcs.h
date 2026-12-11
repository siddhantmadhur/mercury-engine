// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * lore_vcs.h
 *
 * Epic Lore backend implementing VcsBackend, driven through the `lore` command
 * line tool run in the open project folder.
 */
#ifndef MERCURY_EDITOR_LORE_VCS_H
#define MERCURY_EDITOR_LORE_VCS_H

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vcs_backend.h"

namespace Mercury {

class LoreVcs : public VcsBackend {
 public:
  static constexpr const char* kWindowName = "Lore";

  using Section = VcsSection;
  using Change = VcsChange;
  using Revision = VcsRevision;
  using LockInfo = VcsLock;

  LoreVcs(Console& console, EditorSettings& settings);
  ~LoreVcs() override;

  // VcsBackend identity & capabilities
  std::string Id() const override { return "lore"; }
  std::string DisplayName() const override { return "Lore"; }
  std::string LockProviderName() const override { return "Lore"; }
  Console::Source ConsoleSource() const override {
    return Console::Source::kLore;
  }
  VcsCapabilities Capabilities() const override;

  // Lifecycle
  void SetProject(std::shared_ptr<Project> project,
                  bool auto_refresh = true) override;
  void Update() override;
  bool IsRepository() const override;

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
  const std::string& Branch() const { return branch_; }
  int LocalRevision() const { return local_revision_; }
  int RemoteRevision() const { return remote_revision_; }
  const std::string& SyncState() const { return sync_state_; }
  std::string HeadSummary() const override;
  std::string SyncSummary() const override { return sync_state_; }
  bool CanPush() const override { return IsAheadOfRemote(); }
  bool IsAheadOfRemote() const;
  bool HasUnpushedCommit() const override;

  const std::vector<VcsChange>& Changes() const override { return changes_; }
  const std::vector<VcsRevision>& History() const override { return history_; }
  const std::vector<VcsBranch>& BranchList() const override {
    return branch_list_;
  }
  const std::vector<std::string>& Branches() const { return branches_; }
  const std::vector<std::string>& RemoteBranches() const {
    return remote_branches_;
  }
  const std::map<std::string, VcsLock>& Locks() const override {
    return locks_;
  }
  const std::string& RepositoryName() const { return repository_name_; }

  const std::string& SelectedPath() const override { return selected_path_; }
  const std::vector<std::string>& DiffLines() const override {
    return diff_lines_;
  }
  const std::string& SelectedRevisionId() const override {
    return selected_revision_id_;
  }
  int SelectedRevision() const { return selected_revision_; }
  const std::vector<std::string>& RevisionLines() const override {
    return revision_lines_;
  }

  // Config helpers (tested by tests/lore_config_test.cc)
  std::string ReadRemoteUrl() const override;
  bool WriteRemoteUrl(const std::string& url) override;

  // Actions
  void InitializeLore(const LoreInitOptions& options) override;
  void Initialize(const std::string& server_url, const std::string& repo_name);
  void Stage(const std::vector<std::string>& paths) override;
  void StageAll() override;
  void Unstage(const std::vector<std::string>& paths) override;
  void Discard(const VcsChange& change) override;
  void Commit(const std::string& message, bool amend, bool then_push) override;
  void Commit(const std::string& message, bool then_push) {
    Commit(message, false, then_push);
  }
  void Push() override;
  void Sync(const std::string& revision = {}) override;
  void SwitchBranch(const std::string& name, bool is_remote = false) override;
  void CreateBranch(const std::string& name,
                    const std::string& start_point = {}) override;
  void AmendMessage(const std::string& message) override;
  void ShowDiff(const VcsChange& change) override;
  void ShowDiff(const std::string& path);
  void ShowRevision(const VcsRevision& revision) override;
  void LockPaths(const std::vector<std::string>& paths, bool lock,
                 bool force = false) override;

 private:
  void Run(std::vector<std::string> args, VcsProcessRunner::Callback done = {},
           bool quiet = false);
  void RebuildBranchList();

  void ParseStatus(const std::vector<std::string>& lines);
  void ParseHistory(const std::vector<std::string>& lines);
  void ParseLocks(const std::vector<std::string>& lines);
  void ParseBranches(const std::vector<std::string>& lines);
  void ParseInfo(const std::vector<std::string>& lines);

  VcsProcessRunner runner_;
  bool refresh_queued_ = false;
  bool refresh_pending_ = false;
  bool loaded_ = false;

  std::string branch_;
  int local_revision_ = -1;
  int remote_revision_ = -1;
  std::string sync_state_;
  std::vector<VcsChange> changes_;
  std::vector<VcsRevision> history_;
  std::map<std::string, VcsLock> locks_;
  std::vector<std::string> branches_;
  std::vector<std::string> remote_branches_;
  std::vector<VcsBranch> branch_list_;
  std::string repository_name_;

  std::string selected_path_;
  std::vector<std::string> diff_lines_;
  int selected_revision_ = -1;
  std::string selected_revision_id_;
  std::vector<std::string> revision_lines_;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_LORE_VCS_H
