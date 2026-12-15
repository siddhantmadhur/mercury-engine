// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * vcs_backend.h
 *
 * Shared version-control abstraction, data models, process runner, security
 * helpers, and backend manager for Mercury Editor's unified Version Control
 * panel (supporting Git + Git LFS and Epic's Lore).
 */
#ifndef MERCURY_EDITOR_VCS_BACKEND_H
#define MERCURY_EDITOR_VCS_BACKEND_H

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "console.h"
#include "editor_settings.h"
#include "os/process.h"
#include "project/project.h"

namespace Mercury {

// Feature flags inspected by VcsPanel to expose only the workflows supported
// by the active VCS backend.
struct VcsCapabilities {
  bool fetch = false;
  bool pull = false;
  bool sync = false;               // Lore-style single Sync action
  bool multi_remote = false;       // Manage multiple remotes (Git)
  bool single_remote_url = false;  // Single remote_url in Options (Lore)
  bool inline_amend = false;       // Amend checkbox in Changes tab (Git)
  bool history_amend_msg = false;  // Amend unpushed message in History (Lore)
  bool conflicts = false;     // Conflict list + Ours/Theirs + Continue/Abort
  bool branches_tab = false;  // Branches + Tags tab (Git)
  bool stashes = false;       // Stashes tab (Git)
  bool lfs = false;           // Git LFS tracking & presets in Locks tab
  bool locks = true;          // File locking (Lore & Git LFS)
  bool force_unlock = false;  // Force unlock stale remote lock (Git LFS)
  bool gitignore = false;     // Add file/pattern to .gitignore
  bool history_ops = false;   // Branch/Tag/Cherry-Pick/Revert/Reset/Checkout
  bool sync_to_revision = false;      // Sync working copy to revision (Lore)
  bool history_all_branches = false;  // All-branches filter in History (Git)
};

enum class VcsSection { kConflicted, kStaged, kUnstaged, kUntracked };

enum class VcsOperationState {
  kNone,
  kMerging,
  kRebasing,
  kCherryPicking,
  kReverting,
};

enum class VcsResetMode { kSoft, kMixed, kHard };

struct VcsChange {
  char code = 'M';          // M, A, D, R, C, V (move), T, U, ?
  std::string status_pair;  // e.g. "UU", "AA" for unmerged conflicts
  std::string path;
  std::string from;  // original path for moves/renames/copies
  VcsSection section = VcsSection::kUnstaged;
};

struct VcsRevision {
  std::string id;        // full commit hash (Git) or signature (Lore)
  std::string short_id;  // short hash (Git) or "rN" (Lore)
  std::string author;    // author name (Git) or signature (Lore)
  std::string date;
  std::string refs;  // branch/tag decorations (Git)
  std::string message;
  int number = 0;  // monotonic revision number (Lore)
};

struct VcsBranch {
  std::string name;
  std::string upstream;
  std::string track_summary;
  std::string short_id;
  bool is_remote = false;
  bool is_current = false;
};

struct VcsTag {
  std::string name;
  std::string short_id;
  std::string date;
  std::string message;
};

struct VcsRemote {
  std::string name;
  std::string fetch_url;
  std::string push_url;
};

struct VcsStash {
  std::string ref;  // e.g. "stash@{0}"
  std::string date;
  std::string message;
};

struct VcsCheckpoint {
  std::string name;  // monotonic id, e.g. "1"
  std::string ref;   // e.g. "refs/mercury/checkpoints/1"
  std::string commit;
  std::string date;
  std::string message;
};

struct VcsCheckpointResult {
  bool ok = false;
  VcsCheckpoint checkpoint;
  std::string error;
};

struct VcsLfsRule {
  std::string pattern;
  bool lfs = false;
  bool lockable = false;
};

struct VcsLock {
  std::string id;
  std::string owner;
  std::string branch;     // Lore branch id (empty for Git LFS)
  std::string locked_at;  // Git LFS timestamp (empty for Lore)
  bool ours = false;

  bool operator==(const VcsLock&) const = default;
};

struct GitInitOptions {
  std::string default_branch = "main";
  std::string remote_name = "origin";
  std::string remote_url;
  bool create_gitignore = true;
  bool setup_lfs = true;
  bool lfs_lockable = true;
  bool lockable_scenes = false;
  bool initial_commit = false;
};

struct LoreInitOptions {
  std::string server_url;
  std::string repo_name;
};

// Shared string & security helpers used by CLI VCS backends.
std::string VcsTrim(std::string_view text);
std::string VcsStripAnsi(const std::string& line);

// Locates a VCS CLI binary safely outside `project_root`. Plain names are
// searched on PATH skipping empty and relative entries; explicit paths must be
// absolute; any binary resolving inside `project_root` is refused.
std::filesystem::path VcsFindSafeExecutable(
    const std::string& configured, const std::string& default_name,
    const std::filesystem::path& project_root);

// Resolves a relative path reported by a VCS tool inside `project_root`.
// Returns empty if absolute, containing "..", or escaping `project_root`.
std::filesystem::path VcsResolveProjectFile(
    const std::filesystem::path& project_root, const std::string& text);

// Rejects empty tokens, leading '-' (flag injection), whitespace, and control
// characters for user-supplied ref/branch/remote/tag names.
bool VcsIsSafeArgToken(std::string_view value);

// Reusable single-process FIFO command queue backed by os::Process.
class VcsProcessRunner {
 public:
  struct Result {
    int exit_code = -1;
    std::vector<std::string> lines;
    std::string error;
    bool cancelled = false;
    bool ok() const { return !cancelled && exit_code == 0 && error.empty(); }
  };

  struct CommandSpec {
    std::filesystem::path executable;
    std::vector<std::string> prefix_args;
    std::vector<std::string> environment;
    std::string display_name;
    std::string missing_error;
  };

  using Callback = std::function<void(const Result&)>;
  using ErrorExtractor =
      std::function<std::string(const std::vector<std::string>&, int)>;
  using ResolveCommandFn =
      std::function<CommandSpec(const std::filesystem::path& project_root)>;

  VcsProcessRunner(Console& console, Console::Source source,
                   ResolveCommandFn resolve_command,
                   std::function<void()> on_state_changed,
                   std::function<void(const std::string&)> on_error_changed);
  ~VcsProcessRunner();

  void SetWorkingDir(const std::filesystem::path& dir);
  void Reset();
  void Run(std::vector<std::string> args, Callback done = {},
           bool quiet = false, std::string op_label = {},
           ErrorExtractor error_extractor = {}, bool suppress_error = false,
           ResolveCommandFn custom_resolve = {});
  void Update();
  void CancelCurrent();
  void CancelAll();

  bool IsBusy() const { return process_ != nullptr || !queue_.empty(); }
  std::string CurrentOperation() const {
    if (!current_.op_label.empty()) return current_.op_label;
    return current_.args.empty() ? "" : current_.args[0];
  }
  const std::string& LastError() const { return last_error_; }
  void ClearError();
  void SetLastError(const std::string& error);

 private:
  struct Job {
    std::vector<std::string> args;
    Callback done;
    bool quiet = false;
    std::string op_label;
    ErrorExtractor error_extractor;
    bool suppress_error = false;
    ResolveCommandFn custom_resolve;
  };

  void StartNext();
  void Finish();

  Console& console_;
  Console::Source source_;
  ResolveCommandFn resolve_command_;
  std::function<void()> on_state_changed_;
  std::function<void(const std::string&)> on_error_changed_;

  std::filesystem::path working_dir_;
  std::deque<Job> queue_;
  std::unique_ptr<os::Process> process_;
  Job current_;
  std::vector<std::string> output_;
  std::string last_error_;
  bool in_batch_ = false;
};

// Abstract base class for version-control backends (Git, Lore, ...).
class VcsBackend {
 public:
  VcsBackend(Console& console, EditorSettings& settings)
      : console_(console), settings_(settings) {}
  virtual ~VcsBackend() = default;

  // Identity & capabilities
  virtual std::string Id() const = 0;
  virtual std::string DisplayName() const = 0;
  virtual std::string LockProviderName() const = 0;
  virtual Console::Source ConsoleSource() const = 0;
  virtual VcsCapabilities Capabilities() const = 0;

  // Lifecycle
  virtual void SetProject(std::shared_ptr<Project> project,
                          bool auto_refresh = true) = 0;
  virtual void Update() = 0;
  virtual bool IsRepository() const = 0;
  // When the project itself is not a repository root, returns the enclosing
  // parent repository root if one exists (e.g. a project inside a monorepo),
  // or empty otherwise. Used to prevent accidentally initializing nested repos.
  virtual std::filesystem::path ParentRepositoryRoot() const { return {}; }
  bool HasProject() const { return project_ != nullptr; }
  std::shared_ptr<Project> GetProject() const { return project_; }

  virtual uint64_t StateRevision() const { return state_revision_; }
  virtual uint64_t LocksRevision() const { return locks_revision_; }
  uint64_t CommitSuccessRevision() const { return commit_success_rev_; }
  uint64_t AmendSuccessRevision() const { return amend_success_rev_; }
  uint64_t StashSuccessRevision() const { return stash_success_rev_; }
  bool WasInitializedInSession() const { return initialized_in_session_; }
  virtual bool IsBusy() const = 0;
  virtual bool IsLoaded() const = 0;
  virtual std::string CurrentOperation() const = 0;
  virtual void CancelCurrent() = 0;
  virtual void CancelPending() { CancelCurrent(); }
  virtual const std::string& LastError() const = 0;
  virtual void ClearError() = 0;
  virtual void Refresh(bool include_network = false) = 0;

  // Common status & data queries
  virtual const std::string& CurrentBranch() const = 0;
  virtual std::string HeadSummary() const = 0;
  virtual std::string SyncSummary() const = 0;
  virtual int AheadCount() const { return 0; }
  virtual int BehindCount() const { return 0; }
  virtual bool CanPush() const = 0;
  virtual bool HasUnpushedCommit() const { return false; }
  virtual VcsOperationState OperationState() const {
    return VcsOperationState::kNone;
  }

  virtual const std::vector<VcsChange>& Changes() const = 0;
  virtual const std::vector<VcsRevision>& History() const = 0;
  virtual const std::vector<VcsBranch>& BranchList() const = 0;
  virtual const std::map<std::string, VcsLock>& Locks() const = 0;

  virtual const std::vector<VcsTag>& Tags() const {
    static const std::vector<VcsTag> kEmpty;
    return kEmpty;
  }
  virtual const std::vector<VcsRemote>& Remotes() const {
    static const std::vector<VcsRemote> kEmpty;
    return kEmpty;
  }
  virtual const std::vector<VcsStash>& Stashes() const {
    static const std::vector<VcsStash> kEmpty;
    return kEmpty;
  }
  virtual const std::vector<VcsLfsRule>& LfsRules() const {
    static const std::vector<VcsLfsRule> kEmpty;
    return kEmpty;
  }

  virtual const std::string& SelectedPath() const = 0;
  virtual const std::vector<std::string>& DiffLines() const = 0;
  virtual const std::string& SelectedRevisionId() const = 0;
  virtual const std::vector<std::string>& RevisionLines() const = 0;
  virtual const std::vector<std::string>& StashDiffLines() const {
    static const std::vector<std::string> kEmpty;
    return kEmpty;
  }

  // Project Browser lock helpers (`path` is absolute inside the project).
  bool IsLocked(const std::filesystem::path& path) const;
  std::string LockOwner(const std::filesystem::path& path) const;
  void Lock(const std::filesystem::path& path);
  void Unlock(const std::filesystem::path& path);
  std::string RelativePath(const std::filesystem::path& path) const;

  EditorSettings& Settings() { return settings_; }
  const EditorSettings& Settings() const { return settings_; }
  Console& ConsoleLog() { return console_; }

  // Core actions implemented by all backends
  virtual void Stage(const std::vector<std::string>& paths) = 0;
  virtual void StageAll() = 0;
  virtual void Unstage(const std::vector<std::string>& paths) = 0;
  virtual void UnstageAll() {}
  virtual void Discard(const VcsChange& change) = 0;
  virtual void Commit(const std::string& message, bool amend,
                      bool then_push) = 0;
  virtual void Push() = 0;
  virtual void SwitchBranch(const std::string& name,
                            bool is_remote = false) = 0;
  virtual void CreateBranch(const std::string& name,
                            const std::string& start_point = {}) = 0;
  virtual void ShowDiff(const VcsChange& change) = 0;
  virtual void ShowRevision(const VcsRevision& revision) = 0;
  virtual void LockPaths(const std::vector<std::string>& paths, bool lock,
                         bool force = false) = 0;

  // Optional capability-gated actions (no-ops by default)
  virtual void InitializeGit(const GitInitOptions&) {}
  virtual void InitializeLore(const LoreInitOptions&) {}

  // Lore-specific optional actions
  virtual void Sync(const std::string& /*revision*/ = {}) {}
  virtual void AmendMessage(const std::string& /*message*/) {}
  virtual std::string ReadRemoteUrl() const { return ""; }
  virtual bool WriteRemoteUrl(const std::string& /*url*/) { return false; }

  // Git-specific optional actions
  virtual void Fetch() {}
  virtual void FetchRemote(const std::string& /*remote*/) {}
  virtual void Pull(bool /*rebase*/) {}
  virtual void AddRemote(const std::string& /*name*/,
                         const std::string& /*url*/) {}
  virtual void SetRemoteUrl(const std::string& /*name*/,
                            const std::string& /*fetch_url*/,
                            const std::string& /*push_url*/ = {}) {}
  virtual void RenameRemote(const std::string& /*old_name*/,
                            const std::string& /*new_name*/) {}
  virtual void RemoveRemote(const std::string& /*name*/) {}
  virtual void SetUpstream(const std::string& /*branch*/,
                           const std::string& /*remote*/,
                           const std::string& /*remote_branch*/) {}

  virtual void DeleteBranch(const std::string& /*name*/,
                            bool /*force*/ = false) {}
  virtual void RenameBranch(const std::string& /*old_name*/,
                            const std::string& /*new_name*/) {}
  virtual void MergeBranch(const std::string& /*name*/) {}
  virtual void RebaseBranch(const std::string& /*onto*/) {}
  virtual void ContinueOperation() {}
  virtual void AbortOperation() {}

  virtual void ResolveConflictOurs(const std::string& /*path*/) {}
  virtual void ResolveConflictTheirs(const std::string& /*path*/) {}
  virtual void MarkResolved(const std::string& /*path*/) {}
  virtual bool AddToGitIgnore(const std::string& /*pattern*/) { return false; }

  virtual bool ShowAllBranches() const { return false; }
  virtual void SetShowAllBranches(bool /*show_all*/) {}
  virtual std::string ReadLastCommitMessage() const { return ""; }
  virtual void CheckoutCommit(const std::string& /*hash*/) {}
  virtual void CreateTag(const std::string& /*name*/,
                         const std::string& /*target*/,
                         const std::string& /*message*/ = {}) {}
  virtual void DeleteTag(const std::string& /*name*/) {}
  virtual void PushTags(const std::string& /*remote*/ = {}) {}
  virtual void CherryPick(const std::string& /*hash*/) {}
  virtual void RevertCommit(const std::string& /*hash*/) {}
  virtual void ResetToCommit(const std::string& /*hash*/,
                             VcsResetMode /*mode*/) {}

  virtual void StashPush(const std::string& /*message*/,
                         bool /*include_untracked*/) {}
  virtual void StashApply(const std::string& /*ref*/) {}
  virtual void StashPop(const std::string& /*ref*/) {}
  virtual void StashDrop(const std::string& /*ref*/) {}
  virtual void ShowStash(const std::string& /*ref*/) {}

  // Agent safety checkpoints (supported by Git; Lore returns not supported).
  virtual bool SupportsCheckpoints() const { return false; }
  virtual VcsCheckpointResult CreateCheckpoint(
      const std::string& /*label*/ = {}) {
    return VcsCheckpointResult{
        false, {}, "Checkpoints are not supported by " + DisplayName() + "."};
  }
  virtual bool ListCheckpoints(std::vector<VcsCheckpoint>& out,
                               std::string* error = nullptr) const {
    out.clear();
    if (error) {
      *error = "Checkpoints are not supported by " + DisplayName() + ".";
    }
    return false;
  }
  virtual bool RestoreCheckpoint(const std::string& /*name_or_ref*/,
                                 std::string* error = nullptr) {
    if (error) {
      *error = "Checkpoints are not supported by " + DisplayName() + ".";
    }
    return false;
  }

  virtual bool IsLfsAvailable() const { return false; }
  virtual std::string LfsVersion() const { return ""; }
  virtual std::string LfsStatusMessage() const { return ""; }
  virtual void InstallLfs() {}
  virtual void ApplyMercuryLfsPresets(bool /*lockable_binaries*/,
                                      bool /*lockable_scenes*/) {}
  virtual void LfsTrack(const std::string& /*pattern*/,
                        bool /*lockable*/ = false) {}
  virtual void LfsUntrack(const std::string& /*pattern*/) {}
  virtual void LfsPull() {}
  virtual void LfsFetch() {}
  virtual void RefreshLocks() {}

  virtual std::string ReadUserName() const { return ""; }
  virtual std::string ReadUserEmail() const { return ""; }
  virtual void WriteUserIdentity(const std::string& /*name*/,
                                 const std::string& /*email*/,
                                 bool /*global*/ = false) {}

 protected:
  void BumpRevision() { state_revision_++; }
  void BumpLocksRevision() { locks_revision_++; }
  void BumpCommitSuccess() {
    commit_success_rev_++;
    state_revision_++;
  }
  void BumpAmendSuccess() {
    amend_success_rev_++;
    state_revision_++;
  }
  void BumpStashSuccess() {
    stash_success_rev_++;
    state_revision_++;
  }

  Console& console_;
  EditorSettings& settings_;
  std::shared_ptr<Project> project_;
  uint64_t state_revision_ = 1;
  uint64_t locks_revision_ = 1;
  uint64_t commit_success_rev_ = 0;
  uint64_t amend_success_rev_ = 0;
  uint64_t stash_success_rev_ = 0;
  bool initialized_in_session_ = false;
};

// Owns registered VCS backends, auto-detects the open project's VCS, and
// forwards active backend queries for VcsPanel and ProjectBrowserPanel.
class VcsManager {
 public:
  VcsManager(Console& console, EditorSettings& settings);
  ~VcsManager();

  void RegisterBackend(std::unique_ptr<VcsBackend> backend);
  void SetProject(std::shared_ptr<Project> project);
  void Update();

  VcsBackend* Active();
  const VcsBackend* Active() const;
  VcsBackend* FindBackend(std::string_view id);
  const VcsBackend* FindBackend(std::string_view id) const;
  const std::vector<std::unique_ptr<VcsBackend>>& Backends() const {
    return backends_;
  }

  // Switches the active backend and refreshes it if the project holds a repo
  // for that backend. When `persist_preference` is true, updates
  // settings_.vcs_backend and saves settings.
  bool SetActiveBackend(std::string_view id, bool persist_preference = true);

  // Strictly monotonic across both backend updates and backend switches.
  uint64_t StateRevision() const;
  // Strictly monotonic counter incremented only when Locks() changes or on
  // project/backend transitions.
  uint64_t LocksRevision() const;

  // Cancels all queued and in-flight VCS subprocesses across all backends.
  void CancelPending();

  // Whether the open project is trusted for automatic/interactive VCS commands
  // (either trusted in EditorSettings or initialized in this session).
  bool IsProjectTrustedForVcs() const;
  // Marks the open project trusted in EditorSettings and refreshes the active
  // repository.
  void TrustProjectAndRefresh();

  // Convenience forwarding for ProjectBrowserPanel.
  bool HasProject() const { return project_ != nullptr; }
  bool IsRepository() const;
  bool IsLocked(const std::filesystem::path& path) const;
  std::string LockOwner(const std::filesystem::path& path) const;
  void Lock(const std::filesystem::path& path);
  void Unlock(const std::filesystem::path& path);
  std::string LockProviderName() const;
  bool SupportsLfs() const;
  void TrackPathInLfs(const std::filesystem::path& path, bool lockable = true);

  EditorSettings& Settings() { return settings_; }
  Console& ConsoleLog() { return console_; }

 private:
  void SelectAutoBackend();

  Console& console_;
  EditorSettings& settings_;
  std::shared_ptr<Project> project_;
  std::vector<std::unique_ptr<VcsBackend>> backends_;
  size_t active_index_ = 0;
  uint64_t revision_offset_ = 0;
  uint64_t locks_revision_offset_ = 0;
  std::string canonical_project_root_;
  bool auto_refreshed_ = false;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_VCS_BACKEND_H
