// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "git_vcs.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <system_error>

#include "os/filesystem.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

constexpr int kHistoryLength = 200;
constexpr size_t kMaxUntrackedPreviewBytes = 64 * 1024;
constexpr size_t kMaxUntrackedPreviewLines = 500;
constexpr char kUnitSep = '\x1f';

std::vector<std::string> SplitChar(std::string_view text, char delim) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    const size_t pos = text.find(delim, start);
    if (pos == std::string_view::npos) {
      parts.emplace_back(text.substr(start));
      break;
    }
    parts.emplace_back(text.substr(start, pos - start));
    start = pos + 1;
  }
  return parts;
}

// Finds the byte offset immediately after the Nth space (1-based) in `line`.
size_t AfterNthSpace(std::string_view line, int count) {
  size_t pos = 0;
  for (int i = 0; i < count; ++i) {
    pos = line.find(' ', pos);
    if (pos == std::string_view::npos) return std::string_view::npos;
    ++pos;
  }
  return pos;
}

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out += '\n';
    out += lines[i];
  }
  return out;
}

bool IsValidRemoteUrl(std::string_view url) {
  const std::string trimmed = VcsTrim(url);
  if (trimmed.empty() || trimmed[0] == '-') return false;
  for (unsigned char c : trimmed) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

bool IsValidPattern(std::string_view pattern) {
  const std::string trimmed = VcsTrim(pattern);
  if (trimmed.empty() || trimmed[0] == '-') return false;
  for (unsigned char c : trimmed) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

const std::vector<std::string>& BinaryLfsExtensions() {
  static const std::vector<std::string> kExts = {
      // Textures & images
      "*.png",
      "*.jpg",
      "*.jpeg",
      "*.tga",
      "*.bmp",
      "*.hdr",
      "*.exr",
      "*.dds",
      "*.ktx",
      "*.ktx2",
      "*.webp",
      "*.psd",
      "*.tif",
      "*.tiff",
      // 3D models & scenes
      "*.fbx",
      "*.glb",
      "*.gltf",
      "*.obj",
      "*.blend",
      "*.dae",
      // Audio
      "*.wav",
      "*.ogg",
      "*.mp3",
      "*.flac",
      "*.aiff",
      // Fonts & video
      "*.ttf",
      "*.otf",
      "*.mp4",
      "*.webm",
  };
  return kExts;
}

const std::vector<std::string>& SceneLockableExtensions() {
  static const std::vector<std::string> kExts = {
      "*.mmap",
      "*.mprefab",
      "*.manim",
  };
  return kExts;
}

std::vector<std::string> BuildGitEnvironment(const fs::path& root) {
  std::vector<std::string> env = {
      "GIT_TERMINAL_PROMPT=0",
      "GIT_PAGER=cat",
      "PAGER=cat",
      "GIT_EDITOR=true",
      "GIT_SEQUENCE_EDITOR=true",
  };
  if (!root.empty()) {
    std::error_code ec;
    const fs::path parent = root.parent_path();
    const fs::path canon_root = fs::weakly_canonical(root, ec);
    const fs::path canon_parent = ec ? fs::path{} : canon_root.parent_path();
    std::string ceiling;
    if (!parent.empty()) ceiling = parent.string();
    if (!canon_parent.empty() && canon_parent != parent) {
      if (!ceiling.empty()) {
#if defined(_WIN32)
        ceiling += ';';
#else
        ceiling += ':';
#endif
      }
      ceiling += canon_parent.string();
    }
    if (!ceiling.empty()) {
      env.push_back("GIT_CEILING_DIRECTORIES=" + ceiling);
    }
  }
  return env;
}

std::vector<std::string> BuildGitPrefixArgs() {
#if defined(_WIN32)
  constexpr const char* kDisabledHooksPath = "core.hooksPath=NUL";
#else
  constexpr const char* kDisabledHooksPath = "core.hooksPath=/dev/null";
#endif
  // Harden against untrusted repo-local .git/config (e.g. core.fsmonitor,
  // hooks, ext:: remotes, external diff drivers, interactive editors, and
  // custom gpg/ssh signing commands).
  return {
      "--no-pager",
      "-c",
      "color.ui=never",
      "-c",
      "core.quotepath=false",
      "-c",
      "core.fsmonitor=false",
      "-c",
      kDisabledHooksPath,
      "-c",
      "protocol.ext.allow=never",
      "-c",
      "diff.external=",
      "-c",
      "core.editor=true",
      "-c",
      "sequence.editor=true",
      "-c",
      "commit.gpgSign=false",
      "-c",
      "tag.gpgSign=false",
      "-c",
      "gpg.program=false",
      "-c",
      "gpg.ssh.program=false",
      "-c",
      "gpg.x509.program=false",
  };
}

}  // namespace

GitVcs::GitVcs(Console& console, EditorSettings& settings)
    : VcsBackend(console, settings),
      runner_(
          console, Console::Source::kGit,
          [this](const fs::path& root) {
            VcsProcessRunner::CommandSpec spec;
            spec.executable =
                VcsFindSafeExecutable(settings_.git_executable, "git", root);
            spec.prefix_args = BuildGitPrefixArgs();
            spec.environment = BuildGitEnvironment(root);
            spec.display_name = "git";
            spec.missing_error =
                "git was not found outside the project; set an absolute path "
                "to the git executable in Options";
            return spec;
          },
          [this]() { BumpRevision(); }, {}) {}

GitVcs::~GitVcs() = default;

VcsCapabilities GitVcs::Capabilities() const {
  VcsCapabilities caps;
  caps.fetch = true;
  caps.pull = true;
  caps.multi_remote = true;
  caps.inline_amend = true;
  caps.conflicts = true;
  caps.branches_tab = true;
  caps.stashes = true;
  caps.lfs = true;
  caps.locks = true;
  caps.force_unlock = true;
  caps.gitignore = true;
  caps.history_ops = true;
  caps.history_all_branches = true;
  return caps;
}

void GitVcs::SetProject(std::shared_ptr<Project> project, bool auto_refresh) {
  runner_.Reset();
  project_ = std::move(project);
  runner_.SetWorkingDir(project_ ? project_->GetRoot() : fs::path{});
  refresh_queued_ = false;
  refresh_pending_ = false;
  refresh_pending_network_ = false;
  initialized_in_session_ = false;
  loaded_ = false;
  head_oid_.clear();
  branch_.clear();
  upstream_.clear();
  detached_ = false;
  ahead_ = behind_ = 0;
  op_state_ = VcsOperationState::kNone;
  changes_.clear();
  history_.clear();
  branches_.clear();
  tags_.clear();
  remotes_.clear();
  stashes_.clear();
  lfs_rules_.clear();
  if (!locks_.empty()) {
    locks_.clear();
    BumpLocksRevision();
  }
  lfs_checked_ = false;
  lfs_available_ = false;
  lfs_version_.clear();
  lfs_status_.clear();
  user_name_.clear();
  user_email_.clear();
  last_commit_message_.clear();
  selected_path_.clear();
  diff_lines_.clear();
  selected_revision_id_.clear();
  revision_lines_.clear();
  selected_stash_ref_.clear();
  stash_diff_lines_.clear();
  BumpRevision();

  if (project_) {
    const bool is_repo = IsRepository();
    if (!is_repo || auto_refresh ||
        settings_.IsProjectTrusted(project_->GetRoot())) {
      CheckLfsAvailability();
    }
    if (auto_refresh && is_repo) {
      Refresh(/*include_network=*/false);
    }
  }
}

bool GitVcs::IsRepository() const {
  if (!project_) return false;
  std::error_code ec;
  const fs::path dot_git = project_->GetRoot() / ".git";
  return fs::is_directory(dot_git, ec) || fs::is_regular_file(dot_git, ec);
}

fs::path GitVcs::ParentRepositoryRoot() const {
  if (!project_ || IsRepository()) return {};
  std::error_code ec;
  fs::path cur = project_->GetRoot().parent_path();
  while (!cur.empty()) {
    const fs::path dot_git = cur / ".git";
    if (fs::is_directory(dot_git, ec) || fs::is_regular_file(dot_git, ec)) {
      return cur;
    }
    const fs::path next = cur.parent_path();
    if (next == cur) break;
    cur = next;
  }
  return {};
}

void GitVcs::Update() { runner_.Update(); }

void GitVcs::CancelPending() {
  refresh_queued_ = false;
  refresh_pending_ = false;
  refresh_pending_network_ = false;
  runner_.CancelAll();
}

void GitVcs::Run(std::vector<std::string> args, VcsProcessRunner::Callback done,
                 bool quiet, std::string op_label, bool suppress_error) {
  if (!project_) return;
  runner_.Run(std::move(args), std::move(done), quiet, std::move(op_label), {},
              suppress_error);
}

void GitVcs::RunLfs(std::vector<std::string> args,
                    VcsProcessRunner::Callback done, bool quiet,
                    std::string op_label, bool suppress_error) {
  if (!project_) return;
  auto resolve_lfs = [this](const fs::path& root) {
    VcsProcessRunner::CommandSpec spec;
    spec.executable = VcsFindSafeExecutable("", "git-lfs", root);
    if (spec.executable.empty() && !settings_.git_executable.empty()) {
      const fs::path git_dir = fs::path(settings_.git_executable).parent_path();
      if (!git_dir.empty()) {
#if defined(_WIN32)
        const fs::path sibling = git_dir / "git-lfs.exe";
#else
        const fs::path sibling = git_dir / "git-lfs";
#endif
        spec.executable =
            VcsFindSafeExecutable(sibling.string(), "git-lfs", root);
      }
    }
    spec.environment = BuildGitEnvironment(root);
    spec.display_name = "git-lfs";
    spec.missing_error = "git-lfs is not installed or not on PATH";
    return spec;
  };
  runner_.Run(std::move(args), std::move(done), quiet, std::move(op_label), {},
              suppress_error, std::move(resolve_lfs));
}

bool GitVcs::HasLfsTrackingRules() const {
  return std::any_of(lfs_rules_.begin(), lfs_rules_.end(),
                     [](const VcsLfsRule& r) { return r.lfs; });
}

std::string GitVcs::PickPushRemote() const {
  if (!upstream_.empty()) {
    for (const auto& r : remotes_) {
      if (upstream_.starts_with(r.name + "/")) return r.name;
    }
    const auto slash = upstream_.find('/');
    if (slash != std::string::npos && slash > 0) {
      return upstream_.substr(0, slash);
    }
  }
  return PickDefaultRemote();
}

fs::path GitVcs::ResolveGitDir() const {
  if (!project_) return {};
  const fs::path root = project_->GetRoot();
  const fs::path dot_git = root / ".git";
  std::error_code ec;
  if (fs::is_directory(dot_git, ec)) return dot_git;
  if (fs::is_regular_file(dot_git, ec)) {
    if (auto text = os::ReadText(dot_git)) {
      const std::string line = VcsTrim(*text);
      if (line.starts_with("gitdir:")) {
        fs::path target = VcsTrim(line.substr(7));
        if (target.is_relative()) target = root / target;
        return target;
      }
    }
  }
  return {};
}

void GitVcs::DetectOperationState() {
  op_state_ = VcsOperationState::kNone;
  const fs::path git_dir = ResolveGitDir();
  if (git_dir.empty()) return;
  std::error_code ec;
  if (fs::exists(git_dir / "rebase-merge", ec) ||
      fs::exists(git_dir / "rebase-apply", ec) ||
      fs::exists(git_dir / "REBASE_HEAD", ec)) {
    op_state_ = VcsOperationState::kRebasing;
  } else if (fs::exists(git_dir / "MERGE_HEAD", ec)) {
    op_state_ = VcsOperationState::kMerging;
  } else if (fs::exists(git_dir / "CHERRY_PICK_HEAD", ec)) {
    op_state_ = VcsOperationState::kCherryPicking;
  } else if (fs::exists(git_dir / "REVERT_HEAD", ec)) {
    op_state_ = VcsOperationState::kReverting;
  }
}

std::string GitVcs::HeadSummary() const {
  if (head_oid_.empty() || head_oid_ == "(initial)") {
    return "unborn";
  }
  return head_oid_.size() > 7 ? head_oid_.substr(0, 7) : head_oid_;
}

std::string GitVcs::SyncSummary() const {
  if (detached_) return "Detached HEAD";
  if (remotes_.empty()) return "No remotes";
  if (upstream_.empty()) return "No upstream";
  if (ahead_ == 0 && behind_ == 0) return "Up to date (" + upstream_ + ")";
  std::string out;
  if (ahead_ > 0) out += "↑" + std::to_string(ahead_);
  if (behind_ > 0) {
    if (!out.empty()) out += " ";
    out += "↓" + std::to_string(behind_);
  }
  out += " (" + upstream_ + ")";
  return out;
}

bool GitVcs::CanPush() const {
  if (detached_ || remotes_.empty()) return false;
  return ahead_ > 0 || (upstream_.empty() && !history_.empty());
}

std::string GitVcs::PickDefaultRemote() const {
  for (const auto& r : remotes_) {
    if (r.name == "origin") return r.name;
  }
  return remotes_.empty() ? "" : remotes_.front().name;
}

void GitVcs::CheckLfsAvailability() {
  if (!project_ || lfs_checked_) return;
  lfs_checked_ = true;
  // Invoke `git-lfs` directly rather than `git lfs` so a malicious repo-local
  // `[alias] lfs = !...` can never execute.
  RunLfs(
      {"version"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok() && !r.lines.empty()) {
          lfs_available_ = true;
          lfs_version_ = VcsTrim(r.lines.front());
        } else {
          lfs_available_ = false;
          lfs_version_.clear();
          lfs_status_ = "git-lfs not detected on PATH";
        }
      },
      true, "lfs version", /*suppress_error=*/true);
}

void GitVcs::RefreshGitAttributes() {
  lfs_rules_.clear();
  if (!project_) return;
  const fs::path attr_path = project_->GetRoot() / ".gitattributes";
  if (auto text = os::ReadText(attr_path)) {
    lfs_rules_ = ParseGitAttributes(*text);
  }
}

void GitVcs::Refresh(bool include_network) {
  if (!IsRepository()) return;
  if (refresh_queued_) {
    refresh_pending_ = true;
    refresh_pending_network_ = refresh_pending_network_ || include_network;
    return;
  }
  refresh_queued_ = true;
  refresh_pending_ = false;
  refresh_pending_network_ = false;
  DetectOperationState();
  RefreshGitAttributes();

  if (!lfs_checked_) CheckLfsAvailability();

  Run(
      {"status", "--porcelain=v2", "--branch", "--untracked-files=all"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          ParsedStatus parsed = ParseStatusPorcelainV2(r.lines);
          head_oid_ = std::move(parsed.head_oid);
          branch_ = std::move(parsed.branch);
          upstream_ = std::move(parsed.upstream);
          detached_ = parsed.detached;
          ahead_ = parsed.ahead;
          behind_ = parsed.behind;
          changes_ = std::move(parsed.changes);
          DetectOperationState();
          if (!selected_path_.empty() &&
              std::none_of(changes_.begin(), changes_.end(),
                           [this](const VcsChange& c) {
                             return c.path == selected_path_;
                           })) {
            selected_path_.clear();
            diff_lines_.clear();
          }
        }
      },
      true, "status");

  Run(
      {"for-each-ref",
       "--format=%(refname:short)%1f%(refname)%1f%(upstream:short)%1f"
       "%(upstream:track)%1f%(HEAD)%1f%(objectname:short)",
       "refs/heads", "refs/remotes"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) branches_ = ParseBranchesOutput(r.lines);
      },
      true, "branches", /*suppress_error=*/true);

  Run(
      {"for-each-ref", "--sort=-creatordate",
       "--format=%(refname:short)%1f%(objectname:short)%1f"
       "%(creatordate:short)%1f%(contents:subject)",
       "refs/tags"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) tags_ = ParseTagsOutput(r.lines);
      },
      true, "tags", /*suppress_error=*/true);

  Run(
      {"remote", "-v"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) remotes_ = ParseRemotesOutput(r.lines);
      },
      true, "remotes", /*suppress_error=*/true);

  std::vector<std::string> log_args = {
      "log",
      "-n",
      std::to_string(kHistoryLength),
      "--date=short",
      "--format=%H%x1f%h%x1f%an%x1f%ad%x1f%D%x1f%s",
  };
  if (show_all_branches_) log_args.push_back("--all");
  Run(
      std::move(log_args),
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          history_ = ParseLogOutput(r.lines);
        } else {
          history_.clear();
        }
      },
      true, "log", /*suppress_error=*/true);

  Run(
      {"log", "-1", "--format=%B"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          last_commit_message_ = VcsTrim(JoinLines(r.lines));
        } else {
          last_commit_message_.clear();
        }
      },
      true, "last commit", /*suppress_error=*/true);

  Run(
      {"stash", "list", "--format=%gd%x1f%as%x1f%gs"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          stashes_ = ParseStashOutput(r.lines);
        } else {
          stashes_.clear();
        }
      },
      true, "stashes", /*suppress_error=*/true);

  Run(
      {"config", "--get", "user.name"},
      [this](const VcsProcessRunner::Result& r) {
        user_name_ =
            (r.ok() && !r.lines.empty()) ? VcsTrim(r.lines.front()) : "";
      },
      true, "user.name", /*suppress_error=*/true);

  Run(
      {"config", "--get", "user.email"},
      [this, include_network](const VcsProcessRunner::Result& r) {
        user_email_ =
            (r.ok() && !r.lines.empty()) ? VcsTrim(r.lines.front()) : "";
        refresh_queued_ = false;
        loaded_ = true;
        if (refresh_pending_) {
          const bool net = refresh_pending_network_ || include_network;
          refresh_pending_ = false;
          refresh_pending_network_ = false;
          Refresh(net);
          return;
        }
        std::error_code ec;
        const fs::path git_dir = ResolveGitDir();
        const bool has_lfs_dir =
            !git_dir.empty() && fs::is_directory(git_dir / "lfs", ec);
        if (include_network && lfs_available_ && !remotes_.empty() &&
            (!lfs_rules_.empty() || has_lfs_dir)) {
          QueryLfsLocks(/*interactive=*/false);
        } else if (lfs_available_ && remotes_.empty()) {
          if (!locks_.empty()) {
            locks_.clear();
            BumpLocksRevision();
          }
          lfs_status_ = "Add a remote to use Git LFS file locking";
        }
      },
      true, "user.email", /*suppress_error=*/true);
}

// ----------------------------------------------------------- Initialization
// ---

std::string GitVcs::DefaultGitIgnoreText() {
  return "# Generated by Mercury Editor and CMake\n"
         ".mercury/\n"
         "build/\n"
         "cmake-build-*/\n"
         "compile_commands.json\n"
         ".clangd\n"
         "Builds/\n"
         "imgui.ini\n"
         "\n"
         "# OS and IDE files\n"
         ".DS_Store\n"
         "Thumbs.db\n"
         ".vs/\n"
         ".idea/\n"
         "*.user\n"
         "*.dmp\n";
}

std::string GitVcs::MercuryLfsAttributesBlock(bool lockable_binaries,
                                              bool lockable_scenes) {
  std::string out = "# Mercury Editor Git LFS game asset rules\n";
  for (const auto& ext : BinaryLfsExtensions()) {
    out += ext + " filter=lfs diff=lfs merge=lfs -text";
    if (lockable_binaries) out += " lockable";
    out += '\n';
  }
  if (lockable_scenes) {
    out += "# Lockable Mercury scene, prefab, and animation assets\n";
    for (const auto& ext : SceneLockableExtensions()) {
      out += ext + " lockable\n";
    }
  }
  return out;
}

bool GitVcs::WriteMergedGitAttributes(bool lockable_binaries,
                                      bool lockable_scenes) {
  if (!project_) return false;
  const fs::path path = project_->GetRoot() / ".gitattributes";
  std::string existing;
  if (auto text = os::ReadText(path)) existing = *text;

  const auto current_rules = ParseGitAttributes(existing);
  std::set<std::string> existing_patterns;
  for (const auto& r : current_rules) existing_patterns.insert(r.pattern);

  std::string additions;
  for (const auto& ext : BinaryLfsExtensions()) {
    if (existing_patterns.contains(ext)) continue;
    additions += ext + " filter=lfs diff=lfs merge=lfs -text";
    if (lockable_binaries) additions += " lockable";
    additions += '\n';
  }
  if (lockable_scenes) {
    for (const auto& ext : SceneLockableExtensions()) {
      if (existing_patterns.contains(ext)) continue;
      additions += ext + " lockable\n";
    }
  }
  if (additions.empty()) return true;

  std::string merged = existing;
  if (!merged.empty() && !merged.ends_with('\n')) merged += '\n';
  if (!merged.empty()) merged += '\n';
  merged += "# Mercury Editor Git LFS game asset rules\n" + additions;
  return os::WriteFileAtomic(path, merged);
}

void GitVcs::InitializeGit(const GitInitOptions& options) {
  if (!project_) return;
  if (const fs::path parent = ParentRepositoryRoot(); !parent.empty()) {
    console_.Add(Console::Level::kWarning, Console::Source::kGit,
                 "Refusing to initialize a nested Git repository: project is "
                 "already inside parent repository " +
                     parent.string());
    return;
  }
  const std::string branch = VcsIsSafeArgToken(VcsTrim(options.default_branch))
                                 ? VcsTrim(options.default_branch)
                                 : "main";
  const std::string remote_name =
      VcsIsSafeArgToken(VcsTrim(options.remote_name))
          ? VcsTrim(options.remote_name)
          : "origin";
  const std::string remote_url = VcsTrim(options.remote_url);

  if (options.create_gitignore) {
    const fs::path ignore_path = project_->GetRoot() / ".gitignore";
    std::error_code ec;
    if (!fs::exists(ignore_path, ec)) {
      os::WriteFileAtomic(ignore_path, DefaultGitIgnoreText());
    }
  }

  Run(
      {"init", "-b", branch},
      [this, options, remote_name,
       remote_url](const VcsProcessRunner::Result& r) {
        if (!r.ok()) return;
        initialized_in_session_ = true;
        BumpRevision();
        console_.Add(Console::Level::kInfo, Console::Source::kGit,
                     "Initialized Git repository.");
        if (!remote_url.empty() && IsValidRemoteUrl(remote_url)) {
          Run({"remote", "add", remote_name, remote_url}, {}, false,
              "remote add");
        }
        if (options.setup_lfs) {
          WriteMergedGitAttributes(options.lfs_lockable,
                                   options.lockable_scenes);
          RefreshGitAttributes();
          if (lfs_available_) {
            RunLfs({"install", "--local", "--skip-repo"}, {}, false,
                   "lfs install");
          }
        }
        if (options.initial_commit) {
          Run(
              {"add", "-A"},
              [this](const VcsProcessRunner::Result& add_r) {
                if (!add_r.ok()) {
                  Refresh();
                  return;
                }
                Run(
                    {"commit", "-m", "Initial commit"},
                    [this](const VcsProcessRunner::Result&) { Refresh(); },
                    false, "commit");
              },
              false, "stage all");
        } else {
          Refresh();
        }
      },
      false, "init");
}

// ------------------------------------------------------------- Working Tree
// ---

void GitVcs::Stage(const std::vector<std::string>& paths) {
  if (paths.empty()) return;
  std::vector<std::string> args = {"add", "--"};
  args.insert(args.end(), paths.begin(), paths.end());
  Run(
      std::move(args), [this](const VcsProcessRunner::Result&) { Refresh(); },
      false, "stage");
}

void GitVcs::StageAll() {
  Run(
      {"add", "-A"}, [this](const VcsProcessRunner::Result&) { Refresh(); },
      false, "stage all");
}

void GitVcs::Unstage(const std::vector<std::string>& paths) {
  if (paths.empty()) return;
  std::vector<std::string> args;
  if (head_oid_.empty() || head_oid_ == "(initial)") {
    args = {"rm", "--cached", "-r", "--"};
  } else {
    args = {"reset", "HEAD", "--"};
  }
  args.insert(args.end(), paths.begin(), paths.end());
  Run(
      std::move(args), [this](const VcsProcessRunner::Result&) { Refresh(); },
      false, "unstage");
}

void GitVcs::UnstageAll() {
  if (head_oid_.empty() || head_oid_ == "(initial)") {
    Run(
        {"rm", "--cached", "-r", "."},
        [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
        "unstage all");
  } else {
    Run(
        {"reset", "HEAD"},
        [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
        "unstage all");
  }
}

void GitVcs::Discard(const VcsChange& change) {
  if (!project_) return;
  if (change.section == VcsSection::kUntracked) {
    const fs::path file =
        VcsResolveProjectFile(project_->GetRoot(), change.path);
    if (file.empty()) {
      console_.Add(Console::Level::kError, Console::Source::kGit,
                   "Refusing to delete \"" + change.path +
                       "\": it is not inside the project");
      return;
    }
    std::error_code ec;
    fs::remove(file, ec);
    if (ec) {
      console_.Add(Console::Level::kError, Console::Source::kGit,
                   "Could not delete " + change.path + ": " + ec.message());
    } else {
      console_.Add(Console::Level::kInfo, Console::Source::kGit,
                   "Deleted untracked file " + change.path);
    }
    if (selected_path_ == change.path) {
      selected_path_.clear();
      diff_lines_.clear();
    }
    Refresh();
    BumpRevision();
    return;
  }

  if (change.section == VcsSection::kStaged) {
    // Unstage first; if the file was newly added, leave it in working tree or
    // restore from HEAD when HEAD exists.
    if (head_oid_.empty() || head_oid_ == "(initial)" || change.code == 'A') {
      Unstage({change.path});
      return;
    }
    if ((change.code == 'R' || change.code == 'C') && !change.from.empty()) {
      const std::string from = change.from;
      const std::string path = change.path;
      Run(
          {"reset", "HEAD", "--", from, path},
          [this, from, path](const VcsProcessRunner::Result& r) {
            if (!r.ok()) {
              Refresh();
              return;
            }
            Run(
                {"checkout", "HEAD", "--", from},
                [this, path](const VcsProcessRunner::Result& restore_r) {
                  if (!restore_r.ok()) {
                    Refresh();
                    return;
                  }
                  // If the destination path also existed in HEAD, restore it;
                  // otherwise remove the newly created renamed/copied file.
                  Run(
                      {"checkout", "HEAD", "--", path},
                      [this, path](const VcsProcessRunner::Result& dst_r) {
                        if (!dst_r.ok() && project_) {
                          const fs::path safe =
                              VcsResolveProjectFile(project_->GetRoot(), path);
                          if (!safe.empty()) {
                            std::error_code ec;
                            fs::remove(safe, ec);
                          }
                        }
                        if (selected_path_ == path) {
                          selected_path_.clear();
                          diff_lines_.clear();
                        }
                        Refresh();
                      },
                      true, "discard", /*suppress_error=*/true);
                },
                false, "discard");
          },
          false, "discard");
      return;
    }
    Run(
        {"checkout", "HEAD", "--", change.path},
        [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
        "discard");
    return;
  }

  Run(
      {"checkout", "--", change.path},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false, "discard");
}

void GitVcs::ResolveConflictOurs(const std::string& path) {
  if (path.empty()) return;
  Run(
      {"checkout", "--ours", "--", path},
      [this, path](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          MarkResolved(path);
        } else {
          Refresh();
        }
      },
      false, "use ours");
}

void GitVcs::ResolveConflictTheirs(const std::string& path) {
  if (path.empty()) return;
  Run(
      {"checkout", "--theirs", "--", path},
      [this, path](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          MarkResolved(path);
        } else {
          Refresh();
        }
      },
      false, "use theirs");
}

void GitVcs::MarkResolved(const std::string& path) {
  if (path.empty()) return;
  Run(
      {"add", "--", path},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "mark resolved");
}

bool GitVcs::AddToGitIgnore(const std::string& raw_pattern) {
  if (!project_) return false;
  const std::string pattern = VcsTrim(raw_pattern);
  if (!IsValidPattern(pattern)) return false;

  const fs::path ignore_path = project_->GetRoot() / ".gitignore";
  std::string content;
  if (auto existing = os::ReadText(ignore_path)) {
    content = *existing;
    std::istringstream in(content);
    std::string line;
    while (std::getline(in, line)) {
      if (VcsTrim(line) == pattern) return true;
    }
  }
  if (!content.empty() && !content.ends_with('\n')) content += '\n';
  content += pattern + '\n';
  if (!os::WriteFileAtomic(ignore_path, content)) return false;
  console_.Add(Console::Level::kInfo, Console::Source::kGit,
               "Added '" + pattern + "' to .gitignore");
  Refresh();
  return true;
}

void GitVcs::PreviewUntrackedFile(const std::string& path) {
  if (!project_) return;
  const fs::path file = VcsResolveProjectFile(project_->GetRoot(), path);
  if (file.empty()) {
    diff_lines_ = {"Cannot preview path outside project"};
    BumpRevision();
    return;
  }
  std::error_code ec;
  const auto size = fs::file_size(file, ec);
  if (ec) {
    diff_lines_ = {"Unable to read untracked file"};
    BumpRevision();
    return;
  }
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    diff_lines_ = {"Unable to open untracked file"};
    BumpRevision();
    return;
  }
  const size_t to_read =
      static_cast<size_t>(std::min<uintmax_t>(size, kMaxUntrackedPreviewBytes));
  std::string buf(to_read, '\0');
  in.read(buf.data(), static_cast<std::streamsize>(to_read));
  buf.resize(static_cast<size_t>(in.gcount()));

  const size_t probe_len = std::min<size_t>(buf.size(), 8192);
  if (buf.find('\0', 0) != std::string::npos && buf.find('\0', 0) < probe_len) {
    diff_lines_ = {std::format("Binary file ({} bytes) — untracked", size)};
    BumpRevision();
    return;
  }

  diff_lines_.clear();
  diff_lines_.push_back("+++ b/" + path + " (untracked)");
  std::istringstream stream(buf);
  std::string line;
  size_t line_count = 0;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    diff_lines_.push_back("+" + line);
    if (++line_count >= kMaxUntrackedPreviewLines) {
      diff_lines_.push_back("... (preview truncated)");
      break;
    }
  }
  if (size > kMaxUntrackedPreviewBytes &&
      line_count < kMaxUntrackedPreviewLines) {
    diff_lines_.push_back("... (preview truncated at 64 KiB)");
  }
  BumpRevision();
}

void GitVcs::ShowDiff(const VcsChange& change) {
  selected_path_ = change.path;
  if (change.section == VcsSection::kUntracked) {
    PreviewUntrackedFile(change.path);
    return;
  }
  diff_lines_ = {"Loading..."};
  BumpRevision();
  std::vector<std::string> args = {"diff", "--no-ext-diff", "--no-textconv"};
  if (change.section == VcsSection::kStaged) args.push_back("--cached");
  args.push_back("--");
  args.push_back(change.path);
  const std::string path = change.path;
  Run(
      std::move(args),
      [this, path](const VcsProcessRunner::Result& r) {
        if (selected_path_ != path) return;
        diff_lines_ = r.ok() ? r.lines : std::vector<std::string>{r.error};
        if (diff_lines_.empty()) diff_lines_ = {"No differences"};
        BumpRevision();
      },
      true, "diff", /*suppress_error=*/true);
}

// --------------------------------------------------------- Commits & History
// ---

void GitVcs::Commit(const std::string& raw_message, bool amend,
                    bool then_push) {
  const std::string message = VcsTrim(raw_message);
  if (message.empty()) return;
  if (amend && (head_oid_.empty() || head_oid_ == "(initial)")) {
    runner_.SetLastError("Cannot amend: repository has no commits yet");
    return;
  }
  std::vector<std::string> args = {"commit"};
  if (amend) args.push_back("--amend");
  args.push_back("-m");
  args.push_back(message);
  Run(
      std::move(args),
      [this, then_push](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          selected_path_.clear();
          diff_lines_.clear();
          BumpCommitSuccess();
          if (then_push) {
            Push();
            return;
          }
        }
        Refresh();
      },
      false, amend ? "amend" : "commit");
}

void GitVcs::SetShowAllBranches(bool show_all) {
  if (show_all_branches_ == show_all) return;
  show_all_branches_ = show_all;
  Refresh();
}

std::string GitVcs::ReadLastCommitMessage() const {
  return last_commit_message_;
}

void GitVcs::ShowRevision(const VcsRevision& revision) {
  if (!VcsIsSafeArgToken(revision.id)) return;
  selected_revision_id_ = revision.id;
  revision_lines_ = {"Loading..."};
  BumpRevision();
  const std::string id = revision.id;
  Run(
      {"show", "--no-ext-diff", "--no-textconv", "--stat", "--patch", id},
      [this, id](const VcsProcessRunner::Result& r) {
        if (selected_revision_id_ != id) return;
        revision_lines_ = r.ok() ? r.lines : std::vector<std::string>{r.error};
        BumpRevision();
      },
      true, "show", /*suppress_error=*/true);
}

void GitVcs::CheckoutCommit(const std::string& hash) {
  if (!VcsIsSafeArgToken(hash)) return;
  Run(
      {"checkout", "--detach", hash},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "checkout");
}

void GitVcs::CreateTag(const std::string& raw_name, const std::string& target,
                       const std::string& raw_message) {
  const std::string name = VcsTrim(raw_name);
  if (!VcsIsSafeArgToken(name)) return;
  std::vector<std::string> args = {"tag"};
  const std::string msg = VcsTrim(raw_message);
  if (!msg.empty()) {
    args.push_back("-a");
    args.push_back(name);
    args.push_back("-m");
    args.push_back(msg);
  } else {
    args.push_back(name);
  }
  if (!target.empty() && VcsIsSafeArgToken(target)) {
    args.push_back(target);
  }
  Run(
      std::move(args), [this](const VcsProcessRunner::Result&) { Refresh(); },
      false, "tag");
}

void GitVcs::DeleteTag(const std::string& name) {
  if (!VcsIsSafeArgToken(name)) return;
  Run(
      {"tag", "-d", name},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "delete tag");
}

void GitVcs::PushTags(const std::string& remote) {
  const std::string target =
      remote.empty() ? PickDefaultRemote() : VcsTrim(remote);
  if (target.empty() || !VcsIsSafeArgToken(target)) {
    runner_.SetLastError("No remote configured to push tags");
    return;
  }
  Run(
      {"push", "--tags", target},
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, "push tags");
}

void GitVcs::CherryPick(const std::string& hash) {
  if (!VcsIsSafeArgToken(hash)) return;
  Run(
      {"cherry-pick", hash},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "cherry-pick");
}

void GitVcs::RevertCommit(const std::string& hash) {
  if (!VcsIsSafeArgToken(hash)) return;
  Run(
      {"revert", "--no-edit", hash},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false, "revert");
}

void GitVcs::ResetToCommit(const std::string& hash, VcsResetMode mode) {
  if (!VcsIsSafeArgToken(hash)) return;
  const char* flag = "--mixed";
  if (mode == VcsResetMode::kSoft) flag = "--soft";
  if (mode == VcsResetMode::kHard) flag = "--hard";
  Run(
      {"reset", flag, hash},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false, "reset");
}

// ------------------------------------------------------ Remotes & Syncing ---

void GitVcs::Fetch() {
  Run(
      {"fetch", "--all", "--prune"},
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, "fetch");
}

void GitVcs::FetchRemote(const std::string& remote) {
  if (!VcsIsSafeArgToken(remote)) return;
  Run(
      {"fetch", "--prune", remote},
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, "fetch");
}

void GitVcs::Pull(bool rebase) {
  std::vector<std::string> args = {"pull"};
  if (rebase) {
    args.push_back("--rebase");
  } else {
    args.push_back("--no-edit");
  }
  Run(
      std::move(args),
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, rebase ? "pull --rebase" : "pull");
}

void GitVcs::Push() {
  if (detached_) {
    runner_.SetLastError(
        "Cannot push from detached HEAD; create a branch first");
    return;
  }
  std::string remote;
  std::vector<std::string> push_args;
  if (upstream_.empty()) {
    remote = PickDefaultRemote();
    if (remote.empty()) {
      runner_.SetLastError("No remote configured; add a remote first");
      return;
    }
    if (!VcsIsSafeArgToken(branch_)) return;
    push_args = {"push", "-u", remote, branch_};
  } else {
    remote = PickPushRemote();
    push_args = {"push"};
  }

  std::error_code ec;
  const fs::path git_dir = ResolveGitDir();
  const bool has_lfs_dir =
      !git_dir.empty() && fs::is_directory(git_dir / "lfs", ec);
  const bool should_lfs_push = lfs_available_ &&
                               (HasLfsTrackingRules() || has_lfs_dir) &&
                               !remote.empty() && VcsIsSafeArgToken(remote) &&
                               !branch_.empty() && VcsIsSafeArgToken(branch_);

  if (should_lfs_push) {
    // Because GitVcs runs git with core.hooksPath=/dev/null (NUL on Windows) to
    // block untrusted repo hooks, git's pre-push LFS hook does not fire; upload
    // LFS binary objects explicitly before running git push.
    RunLfs(
        {"push", remote, branch_},
        [this, push_args = std::move(push_args)](
            const VcsProcessRunner::Result& r) mutable {
          if (!r.ok()) {
            Refresh(/*include_network=*/false);
            return;
          }
          Run(
              std::move(push_args),
              [this](const VcsProcessRunner::Result&) {
                Refresh(/*include_network=*/true);
              },
              false, "push");
        },
        false, "lfs push");
    return;
  }

  Run(
      std::move(push_args),
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, "push");
}

void GitVcs::AddRemote(const std::string& raw_name,
                       const std::string& raw_url) {
  const std::string name = VcsTrim(raw_name);
  const std::string url = VcsTrim(raw_url);
  if (!VcsIsSafeArgToken(name) || !IsValidRemoteUrl(url)) {
    runner_.SetLastError("Invalid remote name or URL");
    return;
  }
  Run(
      {"remote", "add", name, url},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "add remote");
}

void GitVcs::SetRemoteUrl(const std::string& raw_name,
                          const std::string& raw_fetch_url,
                          const std::string& raw_push_url) {
  const std::string name = VcsTrim(raw_name);
  const std::string fetch_url = VcsTrim(raw_fetch_url);
  const std::string push_url = VcsTrim(raw_push_url);
  if (!VcsIsSafeArgToken(name) || !IsValidRemoteUrl(fetch_url)) {
    runner_.SetLastError("Invalid remote name or fetch URL");
    return;
  }
  Run(
      {"remote", "set-url", name, fetch_url},
      [this, name, fetch_url, push_url](const VcsProcessRunner::Result& r) {
        if (r.ok() && !push_url.empty() && push_url != fetch_url &&
            IsValidRemoteUrl(push_url)) {
          Run(
              {"remote", "set-url", "--push", name, push_url},
              [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
              "set push url");
          return;
        }
        Refresh();
      },
      false, "set remote url");
}

void GitVcs::RenameRemote(const std::string& old_name,
                          const std::string& new_name) {
  const std::string old_t = VcsTrim(old_name);
  const std::string new_t = VcsTrim(new_name);
  if (!VcsIsSafeArgToken(old_t) || !VcsIsSafeArgToken(new_t)) {
    runner_.SetLastError("Invalid remote name");
    return;
  }
  Run(
      {"remote", "rename", old_t, new_t},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "rename remote");
}

void GitVcs::RemoveRemote(const std::string& name) {
  const std::string t = VcsTrim(name);
  if (!VcsIsSafeArgToken(t)) return;
  Run(
      {"remote", "remove", t},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "remove remote");
}

void GitVcs::SetUpstream(const std::string& branch, const std::string& remote,
                         const std::string& remote_branch) {
  if (!VcsIsSafeArgToken(branch) || !VcsIsSafeArgToken(remote) ||
      !VcsIsSafeArgToken(remote_branch)) {
    return;
  }
  Run(
      {"branch", "--set-upstream-to=" + remote + "/" + remote_branch, branch},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "set upstream");
}

// ---------------------------------------------- Branches, Merge & Rebase ---

void GitVcs::SwitchBranch(const std::string& raw_name, bool is_remote) {
  const std::string name = VcsTrim(raw_name);
  if (!VcsIsSafeArgToken(name)) return;
  if (is_remote) {
    // e.g. "origin/feature/x" -> create local tracking branch "feature/x".
    const auto slash = name.find('/');
    const std::string local_name =
        slash == std::string::npos ? name : name.substr(slash + 1);
    if (!VcsIsSafeArgToken(local_name)) return;
    Run(
        {"checkout", "-b", local_name, "--track", name},
        [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
        "switch branch");
    return;
  }
  Run(
      {"checkout", name},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "switch branch");
}

void GitVcs::CreateBranch(const std::string& raw_name,
                          const std::string& start_point) {
  const std::string name = VcsTrim(raw_name);
  if (!VcsIsSafeArgToken(name)) {
    runner_.SetLastError("Invalid branch name");
    return;
  }
  std::vector<std::string> args = {"checkout", "-b", name};
  const std::string sp = VcsTrim(start_point);
  if (!sp.empty() && VcsIsSafeArgToken(sp)) {
    args.push_back(sp);
  }
  Run(
      std::move(args), [this](const VcsProcessRunner::Result&) { Refresh(); },
      false, "create branch");
}

void GitVcs::DeleteBranch(const std::string& raw_name, bool force) {
  const std::string name = VcsTrim(raw_name);
  if (!VcsIsSafeArgToken(name)) return;
  Run(
      {"branch", force ? "-D" : "-d", name},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "delete branch");
}

void GitVcs::RenameBranch(const std::string& old_name,
                          const std::string& new_name) {
  const std::string o = VcsTrim(old_name);
  const std::string n = VcsTrim(new_name);
  if (!VcsIsSafeArgToken(o) || !VcsIsSafeArgToken(n)) {
    runner_.SetLastError("Invalid branch name");
    return;
  }
  Run(
      {"branch", "-m", o, n},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "rename branch");
}

void GitVcs::MergeBranch(const std::string& raw_name) {
  const std::string name = VcsTrim(raw_name);
  if (!VcsIsSafeArgToken(name)) return;
  Run(
      {"merge", "--no-edit", name},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false, "merge");
}

void GitVcs::RebaseBranch(const std::string& raw_onto) {
  const std::string onto = VcsTrim(raw_onto);
  if (!VcsIsSafeArgToken(onto)) return;
  Run(
      {"rebase", onto}, [this](const VcsProcessRunner::Result&) { Refresh(); },
      false, "rebase");
}

void GitVcs::ContinueOperation() {
  switch (op_state_) {
    case VcsOperationState::kMerging:
      Run(
          {"commit", "--no-edit"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "merge continue");
      break;
    case VcsOperationState::kRebasing:
      Run(
          {"-c", "core.editor=true", "rebase", "--continue"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "rebase continue");
      break;
    case VcsOperationState::kCherryPicking:
      Run(
          {"-c", "core.editor=true", "cherry-pick", "--continue"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "cherry-pick continue");
      break;
    case VcsOperationState::kReverting:
      Run(
          {"-c", "core.editor=true", "revert", "--continue"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "revert continue");
      break;
    case VcsOperationState::kNone:
      break;
  }
}

void GitVcs::AbortOperation() {
  switch (op_state_) {
    case VcsOperationState::kMerging:
      Run(
          {"merge", "--abort"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "merge abort");
      break;
    case VcsOperationState::kRebasing:
      Run(
          {"rebase", "--abort"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "rebase abort");
      break;
    case VcsOperationState::kCherryPicking:
      Run(
          {"cherry-pick", "--abort"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "cherry-pick abort");
      break;
    case VcsOperationState::kReverting:
      Run(
          {"revert", "--abort"},
          [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
          "revert abort");
      break;
    case VcsOperationState::kNone:
      break;
  }
}

// ----------------------------------------------------------------- Stashes ---

void GitVcs::StashPush(const std::string& raw_message, bool include_untracked) {
  std::vector<std::string> args = {"stash", "push"};
  if (include_untracked) args.push_back("-u");
  const std::string msg = VcsTrim(raw_message);
  if (!msg.empty()) {
    args.push_back("-m");
    args.push_back(msg);
  }
  Run(
      std::move(args),
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) BumpStashSuccess();
        Refresh();
      },
      false, "stash push");
}

void GitVcs::StashApply(const std::string& ref) {
  if (!VcsIsSafeArgToken(ref)) return;
  Run(
      {"stash", "apply", ref},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "stash apply");
}

void GitVcs::StashPop(const std::string& ref) {
  if (!VcsIsSafeArgToken(ref)) return;
  Run(
      {"stash", "pop", ref},
      [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
      "stash pop");
}

void GitVcs::StashDrop(const std::string& ref) {
  if (!VcsIsSafeArgToken(ref)) return;
  Run(
      {"stash", "drop", ref},
      [this](const VcsProcessRunner::Result&) {
        selected_stash_ref_.clear();
        stash_diff_lines_.clear();
        Refresh();
      },
      false, "stash drop");
}

void GitVcs::ShowStash(const std::string& ref) {
  if (!VcsIsSafeArgToken(ref)) return;
  selected_stash_ref_ = ref;
  stash_diff_lines_ = {"Loading..."};
  BumpRevision();
  Run(
      {"stash", "show", "--no-ext-diff", "--no-textconv", "-p", "--stat", ref},
      [this, ref](const VcsProcessRunner::Result& r) {
        if (selected_stash_ref_ != ref) return;
        stash_diff_lines_ =
            r.ok() ? r.lines : std::vector<std::string>{r.error};
        BumpRevision();
      },
      true, "stash show", /*suppress_error=*/true);
}

// ------------------------------------------------------------- Checkpoints ---

bool GitVcs::RunGitSync(const std::vector<std::string>& args,
                        std::vector<std::string>& out_lines,
                        std::string* error) const {
  out_lines.clear();
  if (!project_) {
    if (error) *error = "No project is open.";
    return false;
  }
  const fs::path root = project_->GetRoot();
  const fs::path exe =
      VcsFindSafeExecutable(settings_.git_executable, "git", root);
  if (exe.empty()) {
    if (error) {
      *error =
          "git was not found outside the project; set an absolute path to the "
          "git executable in Options";
    }
    return false;
  }

  std::vector<std::string> full;
  full.push_back(exe.string());
  for (std::string& a : BuildGitPrefixArgs()) full.push_back(std::move(a));
  full.insert(full.end(), args.begin(), args.end());

  os::Process proc;
  std::string start_err;
  if (!proc.Start(full, root, &start_err, BuildGitEnvironment(root))) {
    if (error) *error = start_err.empty() ? "failed to start git" : start_err;
    return false;
  }
  proc.Wait(15000);
  out_lines = proc.TakeOutput();
  const int exit_code = proc.GetExitCode().value_or(-1);
  if (exit_code != 0) {
    if (error) {
      std::string msg = VcsTrim(JoinLines(out_lines));
      if (msg.empty())
        msg = "git exited with code " + std::to_string(exit_code);
      *error = std::move(msg);
    }
    return false;
  }
  return true;
}

VcsCheckpointResult GitVcs::CreateCheckpoint(const std::string& label) {
  VcsCheckpointResult res;
  if (!project_) {
    res.error = "No project is open.";
    return res;
  }
  if (!IsRepository()) {
    res.error = "The open project is not a Git repository.";
    return res;
  }

  std::vector<VcsCheckpoint> existing;
  std::string list_err;
  if (!ListCheckpoints(existing, &list_err)) {
    res.error = list_err;
    return res;
  }
  uint64_t max_id = 0;
  for (const auto& cp : existing) {
    try {
      size_t pos = 0;
      const uint64_t val = std::stoull(cp.name, &pos);
      if (pos == cp.name.size() && val > max_id) max_id = val;
    } catch (...) {
    }
  }
  const std::string name = std::to_string(max_id + 1);
  const std::string ref = "refs/mercury/checkpoints/" + name;
  const std::string trimmed_label = VcsTrim(label);
  const std::string message =
      trimmed_label.empty() ? ("mercury checkpoint " + name) : trimmed_label;

  std::vector<std::string> lines;
  std::string git_err;
  if (!RunGitSync({"stash", "create", message}, lines, &git_err)) {
    res.error = "git stash create failed: " + git_err;
    return res;
  }
  std::string oid = lines.empty() ? std::string() : VcsTrim(lines.front());
  if (oid.empty()) {
    if (!RunGitSync({"rev-parse", "--verify", "HEAD"}, lines, &git_err) ||
        lines.empty()) {
      res.error = "Cannot create checkpoint: repository has no commits yet.";
      return res;
    }
    oid = VcsTrim(lines.front());
  }

  if (!RunGitSync({"update-ref", "-m", message, ref, oid}, lines, &git_err)) {
    res.error = "git update-ref failed: " + git_err;
    return res;
  }

  VcsCheckpoint cp;
  cp.name = name;
  cp.ref = ref;
  cp.commit = oid;
  cp.message = message;

  std::vector<std::string> meta_lines;
  if (RunGitSync({"show", "-s", "--format=%cI", oid}, meta_lines) &&
      !meta_lines.empty()) {
    cp.date = VcsTrim(meta_lines.front());
  }

  console_.Info("Created Git checkpoint " + name + " (" +
                oid.substr(0, std::min<size_t>(8, oid.size())) + ")");
  BumpRevision();
  res.ok = true;
  res.checkpoint = std::move(cp);
  return res;
}

bool GitVcs::ListCheckpoints(std::vector<VcsCheckpoint>& out,
                             std::string* error) const {
  out.clear();
  if (!project_) {
    if (error) *error = "No project is open.";
    return false;
  }
  if (!IsRepository()) {
    if (error) *error = "The open project is not a Git repository.";
    return false;
  }

  std::vector<std::string> lines;
  if (!RunGitSync(
          {"for-each-ref", "--sort=-creatordate",
           "--format=%(refname)%1f%(objectname)%1f%(creatordate:iso-strict)"
           "%1f%(contents:subject)",
           "refs/mercury/checkpoints"},
          lines, error)) {
    return false;
  }

  constexpr std::string_view kPrefix = "refs/mercury/checkpoints/";
  for (const std::string& line : lines) {
    if (line.empty()) continue;
    const auto parts = SplitChar(line, kUnitSep);
    if (parts.size() < 4) continue;
    VcsCheckpoint cp;
    cp.ref = parts[0];
    if (cp.ref.starts_with(kPrefix)) {
      cp.name = cp.ref.substr(kPrefix.size());
    } else {
      cp.name = cp.ref;
    }
    cp.commit = parts[1];
    cp.date = parts[2];
    cp.message = parts[3];
    out.push_back(std::move(cp));
  }

  std::sort(
      out.begin(), out.end(),
      [](const VcsCheckpoint& a, const VcsCheckpoint& b) {
        auto parse_num = [](const std::string& s) -> std::pair<bool, uint64_t> {
          try {
            size_t pos = 0;
            uint64_t v = std::stoull(s, &pos);
            if (pos == s.size()) return {true, v};
          } catch (...) {
          }
          return {false, 0};
        };
        const auto [an, av] = parse_num(a.name);
        const auto [bn, bv] = parse_num(b.name);
        if (an && bn && av != bv) return av > bv;
        if (a.date != b.date) return a.date > b.date;
        return a.name > b.name;
      });
  return true;
}

bool GitVcs::RestoreCheckpoint(const std::string& name_or_ref,
                               std::string* error) {
  if (!project_) {
    if (error) *error = "No project is open.";
    return false;
  }
  if (!IsRepository()) {
    if (error) *error = "The open project is not a Git repository.";
    return false;
  }
  const std::string token = VcsTrim(name_or_ref);
  if (!VcsIsSafeArgToken(token) || token.find("..") != std::string::npos) {
    if (error) *error = "Invalid checkpoint name or ref.";
    return false;
  }
  constexpr std::string_view kPrefix = "refs/mercury/checkpoints/";
  const std::string ref =
      token.starts_with(kPrefix) ? token : (std::string(kPrefix) + token);

  std::vector<std::string> lines;
  std::string git_err;
  if (!RunGitSync({"rev-parse", "--verify", "--quiet", ref + "^{commit}"},
                  lines, &git_err)) {
    if (error) *error = "Checkpoint not found: " + ref;
    return false;
  }
  if (!RunGitSync({"restore", "--source=" + ref, "--worktree", "--", "."},
                  lines, &git_err)) {
    if (error) *error = "git restore failed: " + git_err;
    return false;
  }

  console_.Info("Restored Git checkpoint " + ref);
  Refresh();
  return true;
}

// ----------------------------------------------------- Git LFS & Locking ---

void GitVcs::InstallLfs() {
  if (!lfs_available_) {
    runner_.SetLastError(
        "git-lfs is not installed or not on PATH (install git-lfs first)");
    return;
  }
  RunLfs(
      {"install", "--local", "--skip-repo"},
      [this](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          lfs_status_ = "Git LFS installed locally";
        }
        Refresh();
      },
      false, "lfs install");
}

void GitVcs::ApplyMercuryLfsPresets(bool lockable_binaries,
                                    bool lockable_scenes) {
  if (!project_) return;
  if (!WriteMergedGitAttributes(lockable_binaries, lockable_scenes)) {
    runner_.SetLastError("Could not update .gitattributes");
    return;
  }
  RefreshGitAttributes();
  console_.Add(Console::Level::kInfo, Console::Source::kGit,
               "Updated .gitattributes with Mercury game asset LFS rules");
  if (lfs_available_) {
    RunLfs(
        {"install", "--local", "--skip-repo"},
        [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
        "lfs install");
  } else {
    Refresh();
  }
}

void GitVcs::LfsTrack(const std::string& raw_pattern, bool lockable) {
  const std::string pattern = VcsTrim(raw_pattern);
  if (!IsValidPattern(pattern)) {
    runner_.SetLastError("Invalid LFS pattern");
    return;
  }
  if (!lfs_available_) {
    runner_.SetLastError("git-lfs is not installed or not on PATH");
    return;
  }
  std::vector<std::string> args = {"track"};
  if (lockable) args.push_back("--lockable");
  args.push_back("--");
  args.push_back(pattern);
  RunLfs(
      std::move(args),
      [this](const VcsProcessRunner::Result&) {
        RefreshGitAttributes();
        Refresh();
      },
      false, "lfs track");
}

void GitVcs::LfsUntrack(const std::string& raw_pattern) {
  const std::string pattern = VcsTrim(raw_pattern);
  if (!IsValidPattern(pattern)) return;
  if (!lfs_available_) {
    runner_.SetLastError("git-lfs is not installed or not on PATH");
    return;
  }
  RunLfs(
      {"untrack", "--", pattern},
      [this](const VcsProcessRunner::Result&) {
        RefreshGitAttributes();
        Refresh();
      },
      false, "lfs untrack");
}

void GitVcs::LfsPull() {
  if (!lfs_available_) {
    runner_.SetLastError("git-lfs is not installed or not on PATH");
    return;
  }
  RunLfs(
      {"pull"},
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, "lfs pull");
}

void GitVcs::LfsFetch() {
  if (!lfs_available_) {
    runner_.SetLastError("git-lfs is not installed or not on PATH");
    return;
  }
  RunLfs(
      {"fetch"},
      [this](const VcsProcessRunner::Result&) {
        Refresh(/*include_network=*/true);
      },
      false, "lfs fetch");
}

void GitVcs::QueryLfsLocks(bool interactive) {
  if (!lfs_available_) {
    if (interactive) {
      runner_.SetLastError("git-lfs is not installed or not on PATH");
    }
    return;
  }
  RunLfs(
      {"locks", "--verify", "--json"},
      [this, interactive](const VcsProcessRunner::Result& r) {
        if (r.ok()) {
          std::map<std::string, VcsLock> parsed;
          if (ParseLfsLocksJson(JoinLines(r.lines), &parsed)) {
            if (parsed != locks_) {
              locks_ = std::move(parsed);
              BumpLocksRevision();
            }
            lfs_status_ = "Locks synced with remote";
            return;
          }
        }
        // Fallback to locally cached locks when offline or remote lacks verify.
        RunLfs(
            {"locks", "--cached", "--json"},
            [this, interactive,
             err = r.error](const VcsProcessRunner::Result& cached_r) {
              if (cached_r.ok()) {
                std::map<std::string, VcsLock> parsed;
                if (ParseLfsLocksJson(JoinLines(cached_r.lines), &parsed)) {
                  if (parsed != locks_) {
                    locks_ = std::move(parsed);
                    BumpLocksRevision();
                  }
                  lfs_status_ = err.empty()
                                    ? "Showing cached locks"
                                    : "Offline / cached locks (" + err + ")";
                  return;
                }
              }
              if (interactive && !err.empty()) {
                runner_.SetLastError(err);
              } else if (!err.empty()) {
                lfs_status_ = err;
              }
            },
            true, "lfs locks (cached)", /*suppress_error=*/true);
      },
      !interactive, "lfs locks", /*suppress_error=*/!interactive);
}

void GitVcs::RefreshLocks() { QueryLfsLocks(/*interactive=*/true); }

void GitVcs::LockPaths(const std::vector<std::string>& paths, bool lock,
                       bool force) {
  if (paths.empty() || !project_) return;
  if (!lfs_available_) {
    runner_.SetLastError("git-lfs is not installed or not on PATH");
    return;
  }
  std::vector<std::string> valid_paths;
  valid_paths.reserve(paths.size());
  for (const auto& raw : paths) {
    const std::string trimmed = VcsTrim(raw);
    const fs::path safe = VcsResolveProjectFile(project_->GetRoot(), trimmed);
    if (safe.empty()) {
      runner_.SetLastError("Refusing to lock/unlock path outside project: " +
                           trimmed);
      continue;
    }
    const std::string rel = RelativePath(safe);
    if (!rel.empty()) valid_paths.push_back(rel);
  }
  if (valid_paths.empty()) return;

  for (size_t i = 0; i < valid_paths.size(); ++i) {
    const bool is_last = (i + 1 == valid_paths.size());
    std::vector<std::string> args = {lock ? "lock" : "unlock"};
    if (!lock && force) args.push_back("--force");
    args.push_back("--");
    args.push_back(valid_paths[i]);
    RunLfs(std::move(args),
           is_last ? VcsProcessRunner::Callback(
                         [this](const VcsProcessRunner::Result&) {
                           Refresh(/*include_network=*/true);
                         })
                   : VcsProcessRunner::Callback{},
           false,
           lock ? "lfs lock" : (force ? "lfs force-unlock" : "lfs unlock"));
  }
}

void GitVcs::WriteUserIdentity(const std::string& raw_name,
                               const std::string& raw_email, bool global) {
  const std::string name = VcsTrim(raw_name);
  const std::string email = VcsTrim(raw_email);
  const std::string scope = global ? "--global" : "--local";
  if (!name.empty()) {
    Run({"config", scope, "user.name", name},
        email.empty()
            ? VcsProcessRunner::Callback(
                  [this](const VcsProcessRunner::Result&) { Refresh(); })
            : VcsProcessRunner::Callback{},
        false, "config user.name");
  }
  if (!email.empty()) {
    Run(
        {"config", scope, "user.email", email},
        [this](const VcsProcessRunner::Result&) { Refresh(); }, false,
        "config user.email");
  }
}

// ----------------------------------------------------------------- Parsing ---

std::string GitVcs::UnquoteGitPath(std::string_view raw) {
  if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') {
    return std::string(raw);
  }
  std::string out;
  out.reserve(raw.size() - 2);
  for (size_t i = 1; i + 1 < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 2 < raw.size()) {
      const char next = raw[++i];
      switch (next) {
        case '\\':
          out.push_back('\\');
          break;
        case '"':
          out.push_back('"');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 'a':
          out.push_back('\a');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'v':
          out.push_back('\v');
          break;
        default:
          if (next >= '0' && next <= '7' && i + 2 < raw.size() - 1 &&
              raw[i + 1] >= '0' && raw[i + 1] <= '7' && raw[i + 2] >= '0' &&
              raw[i + 2] <= '7') {
            const int val = ((next - '0') << 6) | ((raw[i + 1] - '0') << 3) |
                            (raw[i + 2] - '0');
            out.push_back(static_cast<char>(val));
            i += 2;
          } else {
            out.push_back(next);
          }
          break;
      }
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}

GitVcs::ParsedStatus GitVcs::ParseStatusPorcelainV2(
    const std::vector<std::string>& lines) {
  ParsedStatus out;
  for (const auto& line : lines) {
    if (line.starts_with("# branch.oid ")) {
      out.head_oid = VcsTrim(line.substr(13));
    } else if (line.starts_with("# branch.head ")) {
      const std::string head = VcsTrim(line.substr(14));
      if (head == "(detached)") {
        out.detached = true;
        out.branch = "(detached)";
      } else {
        out.branch = head;
      }
    } else if (line.starts_with("# branch.upstream ")) {
      out.upstream = VcsTrim(line.substr(18));
    } else if (line.starts_with("# branch.ab ")) {
      const std::string ab = VcsTrim(line.substr(12));
      const auto sp = ab.find(' ');
      if (sp != std::string::npos) {
        out.ahead = std::abs(std::atoi(ab.substr(0, sp).c_str()));
        out.behind = std::abs(std::atoi(ab.substr(sp + 1).c_str()));
      }
    } else if (line.starts_with("1 ") && line.size() > 4) {
      // 1 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <path>
      const char x = line[2];
      const char y = line[3];
      const size_t path_pos = AfterNthSpace(line, 8);
      if (path_pos == std::string_view::npos || path_pos >= line.size())
        continue;
      const std::string path =
          UnquoteGitPath(std::string_view(line).substr(path_pos));
      if (x != '.' && x != ' ') {
        VcsChange c;
        c.code = x;
        c.path = path;
        c.section = VcsSection::kStaged;
        out.changes.push_back(std::move(c));
      }
      if (y != '.' && y != ' ') {
        VcsChange c;
        c.code = y;
        c.path = path;
        c.section = VcsSection::kUnstaged;
        out.changes.push_back(std::move(c));
      }
    } else if (line.starts_with("2 ") && line.size() > 4) {
      // 2 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <X><score> <path>\t<origPath>
      const char x = line[2];
      const char y = line[3];
      const size_t path_pos = AfterNthSpace(line, 9);
      if (path_pos == std::string_view::npos || path_pos >= line.size())
        continue;
      const std::string_view rest = std::string_view(line).substr(path_pos);
      const size_t tab = rest.find('\t');
      const std::string new_path = UnquoteGitPath(rest.substr(0, tab));
      const std::string orig_path = tab == std::string_view::npos
                                        ? ""
                                        : UnquoteGitPath(rest.substr(tab + 1));
      if (x != '.' && x != ' ') {
        VcsChange c;
        c.code = x;
        c.path = new_path;
        c.from = orig_path;
        c.section = VcsSection::kStaged;
        out.changes.push_back(std::move(c));
      }
      if (y != '.' && y != ' ') {
        VcsChange c;
        c.code = y;
        c.path = new_path;
        c.section = VcsSection::kUnstaged;
        out.changes.push_back(std::move(c));
      }
    } else if (line.starts_with("u ") && line.size() > 4) {
      // u <XY> <sub> <m1> <m2> <m3> <mW> <h1> <h2> <h3> <path>
      const size_t path_pos = AfterNthSpace(line, 10);
      if (path_pos == std::string_view::npos || path_pos >= line.size())
        continue;
      VcsChange c;
      c.code = 'U';
      c.status_pair = line.substr(2, 2);
      c.path = UnquoteGitPath(std::string_view(line).substr(path_pos));
      c.section = VcsSection::kConflicted;
      out.changes.push_back(std::move(c));
    } else if (line.starts_with("? ") && line.size() > 2) {
      VcsChange c;
      c.code = '?';
      c.path = UnquoteGitPath(std::string_view(line).substr(2));
      c.section = VcsSection::kUntracked;
      out.changes.push_back(std::move(c));
    }
  }
  return out;
}

std::vector<VcsBranch> GitVcs::ParseBranchesOutput(
    const std::vector<std::string>& lines) {
  std::vector<VcsBranch> result;
  for (const auto& line : lines) {
    if (line.empty()) continue;
    auto fields = SplitChar(line, kUnitSep);
    if (fields.size() < 6) continue;
    const std::string& full_ref = fields[1];
    // Skip symbolic remote HEAD pointers like "refs/remotes/origin/HEAD".
    if (full_ref.ends_with("/HEAD")) continue;
    VcsBranch b;
    b.name = fields[0];
    b.is_remote = full_ref.starts_with("refs/remotes/");
    b.upstream = fields[2];
    b.track_summary = fields[3];
    b.is_current = (fields[4] == "*");
    b.short_id = fields[5];
    result.push_back(std::move(b));
  }
  return result;
}

std::vector<VcsTag> GitVcs::ParseTagsOutput(
    const std::vector<std::string>& lines) {
  std::vector<VcsTag> result;
  for (const auto& line : lines) {
    if (line.empty()) continue;
    auto fields = SplitChar(line, kUnitSep);
    if (fields.size() < 4) continue;
    VcsTag t;
    t.name = fields[0];
    t.short_id = fields[1];
    t.date = fields[2];
    t.message = fields[3];
    result.push_back(std::move(t));
  }
  return result;
}

std::vector<VcsRemote> GitVcs::ParseRemotesOutput(
    const std::vector<std::string>& lines) {
  std::vector<VcsRemote> result;
  auto find_or_add = [&](const std::string& name) -> VcsRemote& {
    for (auto& r : result) {
      if (r.name == name) return r;
    }
    result.push_back({name, "", ""});
    return result.back();
  };

  for (const auto& line : lines) {
    const auto tab = line.find('\t');
    if (tab == std::string::npos) continue;
    const std::string name = VcsTrim(line.substr(0, tab));
    std::string rest = VcsTrim(line.substr(tab + 1));
    if (name.empty() || rest.empty()) continue;

    bool is_push = false;
    bool is_fetch = false;
    if (rest.ends_with(" (push)")) {
      is_push = true;
      rest = VcsTrim(rest.substr(0, rest.size() - 7));
    } else if (rest.ends_with(" (fetch)")) {
      is_fetch = true;
      rest = VcsTrim(rest.substr(0, rest.size() - 8));
    }
    VcsRemote& remote = find_or_add(name);
    if (is_fetch) remote.fetch_url = rest;
    if (is_push) remote.push_url = rest;
    if (!is_fetch && !is_push && remote.fetch_url.empty()) {
      remote.fetch_url = rest;
    }
  }
  for (auto& r : result) {
    if (r.push_url.empty()) r.push_url = r.fetch_url;
    if (r.fetch_url.empty()) r.fetch_url = r.push_url;
  }
  return result;
}

std::vector<VcsRevision> GitVcs::ParseLogOutput(
    const std::vector<std::string>& lines) {
  std::vector<VcsRevision> result;
  for (const auto& line : lines) {
    if (line.empty()) continue;
    auto fields = SplitChar(line, kUnitSep);
    if (fields.size() < 6) continue;
    VcsRevision rev;
    rev.id = fields[0];
    rev.short_id = fields[1];
    rev.author = fields[2];
    rev.date = fields[3];
    rev.refs = fields[4];
    rev.message = fields[5];
    result.push_back(std::move(rev));
  }
  return result;
}

std::vector<VcsStash> GitVcs::ParseStashOutput(
    const std::vector<std::string>& lines) {
  std::vector<VcsStash> result;
  for (const auto& line : lines) {
    if (line.empty()) continue;
    auto fields = SplitChar(line, kUnitSep);
    if (fields.size() < 3) continue;
    result.push_back({fields[0], fields[1], fields[2]});
  }
  return result;
}

std::vector<VcsLfsRule> GitVcs::ParseGitAttributes(std::string_view text) {
  std::vector<VcsLfsRule> result;
  std::istringstream in{std::string(text)};
  std::string line;
  while (std::getline(in, line)) {
    const std::string trimmed = VcsTrim(line);
    if (trimmed.empty() || trimmed[0] == '#') continue;

    // First whitespace-delimited token (handling backslash-escaped spaces) is
    // the pattern; remaining tokens are attributes.
    std::string pattern;
    size_t i = 0;
    while (i < trimmed.size()) {
      if (trimmed[i] == '\\' && i + 1 < trimmed.size()) {
        pattern.push_back(trimmed[i + 1]);
        i += 2;
      } else if (std::isspace(static_cast<unsigned char>(trimmed[i]))) {
        break;
      } else {
        pattern.push_back(trimmed[i++]);
      }
    }
    if (pattern.empty() || i >= trimmed.size()) continue;

    std::istringstream attrs(trimmed.substr(i));
    std::string tok;
    bool is_lfs = false;
    bool is_lockable = false;
    while (attrs >> tok) {
      if (tok == "filter=lfs") is_lfs = true;
      if (tok == "lockable") is_lockable = true;
    }
    if (is_lfs || is_lockable) {
      result.push_back({pattern, is_lfs, is_lockable});
    }
  }
  return result;
}

bool GitVcs::ParseLfsLocksJson(std::string_view json_text,
                               std::map<std::string, VcsLock>* out) {
  if (!out) return false;
  out->clear();
  const std::string trimmed = VcsTrim(json_text);
  if (trimmed.empty()) return true;

  const auto parsed = nlohmann::json::parse(trimmed, nullptr, false);
  if (parsed.is_discarded()) return false;

  auto parse_array = [&](const nlohmann::json& arr, bool ours_flag) {
    if (!arr.is_array()) return;
    for (const auto& item : arr) {
      if (!item.is_object()) continue;
      if (!item.contains("path") || !item["path"].is_string()) continue;
      const std::string path = item["path"].get<std::string>();
      if (path.empty()) continue;
      VcsLock lock;
      if (item.contains("id") && item["id"].is_string()) {
        lock.id = item["id"].get<std::string>();
      }
      if (item.contains("locked_at") && item["locked_at"].is_string()) {
        lock.locked_at = item["locked_at"].get<std::string>();
      }
      lock.ours = ours_flag;
      if (item.contains("owner") && item["owner"].is_object() &&
          item["owner"].contains("name") && item["owner"]["name"].is_string()) {
        lock.owner = item["owner"]["name"].get<std::string>();
      }
      (*out)[path] = std::move(lock);
    }
  };

  if (parsed.is_array()) {
    parse_array(parsed, false);
    return true;
  }
  if (parsed.is_object()) {
    if (parsed.contains("theirs")) parse_array(parsed["theirs"], false);
    if (parsed.contains("ours")) parse_array(parsed["ours"], true);
    return true;
  }
  return false;
}

}  // namespace Mercury
