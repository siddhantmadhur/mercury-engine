// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "vcs_backend.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <system_error>

namespace Mercury {

namespace fs = std::filesystem;

std::string VcsTrim(std::string_view text) {
  const auto first = text.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) return "";
  const auto last = text.find_last_not_of(" \t\r\n");
  return std::string(text.substr(first, last - first + 1));
}

std::string VcsStripAnsi(const std::string& line) {
  std::string out;
  out.reserve(line.size());
  for (size_t i = 0; i < line.size(); i++) {
    if (line[i] == '\x1b' && i + 1 < line.size() && line[i + 1] == '[') {
      i += 2;
      while (i < line.size() &&
             !std::isalpha(static_cast<unsigned char>(line[i])))
        i++;
      continue;
    }
    out.push_back(line[i]);
  }
  return out;
}

fs::path VcsFindSafeExecutable(const std::string& configured,
                               const std::string& default_name,
                               const fs::path& project_root) {
  const std::string name = configured.empty() ? default_name : configured;
  if (name.empty()) return {};
  std::error_code ec;
  const fs::path real_root = project_root.empty()
                                 ? fs::path{}
                                 : fs::weakly_canonical(project_root, ec);
  if (!project_root.empty() && (ec || real_root.empty())) return {};

  auto usable = [&](const fs::path& candidate) -> fs::path {
    std::error_code e;
    if (!candidate.is_absolute() || !fs::is_regular_file(candidate, e)) {
      return {};
    }
#ifndef _WIN32
    constexpr auto kExec =
        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    if ((fs::status(candidate, e).permissions() & kExec) == fs::perms::none) {
      return {};
    }
#endif
    const fs::path real = fs::weakly_canonical(candidate, e);
    if (e || real.empty()) return {};
    if (!real_root.empty()) {
      const fs::path relative = real.lexically_relative(real_root);
      const bool inside_project =
          !relative.empty() && relative != "." && *relative.begin() != "..";
      if (inside_project) return {};
    }
    return real;
  };

  if (name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos) {
    return usable(fs::path(name));
  }

#ifdef _WIN32
  constexpr char kPathSeparator = ';';
  const std::string file_name = name.ends_with(".exe") ? name : name + ".exe";
#else
  constexpr char kPathSeparator = ':';
  const std::string& file_name = name;
#endif
  const char* path_env = std::getenv("PATH");
  std::string_view dirs = path_env ? path_env : "";
  while (!dirs.empty()) {
    const size_t separator = dirs.find(kPathSeparator);
    const std::string dir(dirs.substr(0, separator));
    dirs = separator == std::string_view::npos ? std::string_view()
                                               : dirs.substr(separator + 1);
    if (dir.empty() || !fs::path(dir).is_absolute()) continue;
    if (auto found = usable(fs::path(dir) / file_name); !found.empty()) {
      return found;
    }
  }
  return {};
}

fs::path VcsResolveProjectFile(const fs::path& root, const std::string& text) {
  const fs::path relative(text);
  if (text.empty() || relative.is_absolute() || relative.has_root_name() ||
      !relative.has_filename()) {
    return {};
  }
  for (const auto& part : relative) {
    if (part == "..") return {};
  }
  std::error_code ec;
  const fs::path real_root = fs::weakly_canonical(root, ec);
  if (ec || real_root.empty()) return {};
  const fs::path file = root / relative;
  const fs::path real_parent = fs::weakly_canonical(file.parent_path(), ec);
  if (ec) return {};
  const fs::path inside =
      (real_parent / file.filename()).lexically_relative(real_root);
  if (inside.empty() || inside == "." || *inside.begin() == "..") return {};
  return file;
}

bool VcsIsSafeArgToken(std::string_view value) {
  if (value.empty() || value[0] == '-') return false;
  for (unsigned char c : value) {
    if (c <= 0x20 || c == 0x7f) return false;
  }
  return true;
}

// --------------------------------------------------------- VcsProcessRunner
// ---

VcsProcessRunner::VcsProcessRunner(
    Console& console, Console::Source source, ResolveCommandFn resolve_command,
    std::function<void()> on_state_changed,
    std::function<void(const std::string&)> on_error_changed)
    : console_(console),
      source_(source),
      resolve_command_(std::move(resolve_command)),
      on_state_changed_(std::move(on_state_changed)),
      on_error_changed_(std::move(on_error_changed)) {}

VcsProcessRunner::~VcsProcessRunner() = default;

void VcsProcessRunner::SetWorkingDir(const fs::path& dir) {
  working_dir_ = dir;
}

void VcsProcessRunner::Reset() {
  queue_.clear();
  process_.reset();
  current_ = {};
  output_.clear();
  last_error_.clear();
}

void VcsProcessRunner::Run(std::vector<std::string> args, Callback done,
                           bool quiet, std::string op_label,
                           ErrorExtractor error_extractor,
                           bool suppress_error) {
  if (working_dir_.empty()) return;
  queue_.push_back({std::move(args), std::move(done), quiet,
                    std::move(op_label), std::move(error_extractor),
                    suppress_error});
}

void VcsProcessRunner::Update() {
  if (process_) {
    for (auto& line : process_->TakeOutput()) {
      line = VcsStripAnsi(line);
      if (!current_.quiet && !VcsTrim(line).empty()) {
        console_.AddProcessOutput(source_, line);
      }
      output_.push_back(std::move(line));
    }
    if (!process_->IsRunning()) Finish();
  }
  if (!process_ && !queue_.empty()) StartNext();
}

void VcsProcessRunner::CancelCurrent() {
  if (!process_) return;
  process_->Kill();
  process_.reset();
  output_.clear();

  Result result;
  result.cancelled = true;
  result.error = "Command cancelled";
  Job job = std::move(current_);
  current_ = {};
  console_.Add(Console::Level::kWarning, source_, "Cancelled running command");
  if (job.done) job.done(result);
  if (on_state_changed_) on_state_changed_();
}

void VcsProcessRunner::ClearError() {
  last_error_.clear();
  if (on_error_changed_) on_error_changed_(last_error_);
  if (on_state_changed_) on_state_changed_();
}

void VcsProcessRunner::SetLastError(const std::string& error) {
  last_error_ = error;
  if (on_error_changed_) on_error_changed_(last_error_);
  if (on_state_changed_) on_state_changed_();
}

void VcsProcessRunner::StartNext() {
  while (!process_ && !queue_.empty()) {
    current_ = std::move(queue_.front());
    queue_.pop_front();

    const CommandSpec spec = resolve_command_(working_dir_);
    if (spec.executable.empty()) {
      Result result;
      result.error = spec.missing_error;
      if (last_error_ != result.error) {
        console_.Add(Console::Level::kError, source_, result.error);
      }
      last_error_ = result.error;
      if (on_error_changed_) on_error_changed_(last_error_);
      Job job = std::move(current_);
      current_ = {};
      if (job.done) job.done(result);
      if (on_state_changed_) on_state_changed_();
      continue;
    }

    std::vector<std::string> args;
    args.reserve(1 + spec.prefix_args.size() + current_.args.size());
    args.push_back(spec.executable.string());
    args.insert(args.end(), spec.prefix_args.begin(), spec.prefix_args.end());
    args.insert(args.end(), current_.args.begin(), current_.args.end());

    if (!current_.quiet) {
      std::string command = spec.display_name;
      for (const auto& arg : current_.args) {
        command += ' ';
        command += arg.find(' ') == std::string::npos ? arg : '"' + arg + '"';
      }
      console_.Add(Console::Level::kInfo, source_, "> " + command);
    }

    output_.clear();
    process_ = std::make_unique<os::Process>();
    std::string error;
    if (process_->Start(args, working_dir_, &error, spec.environment)) {
      if (on_state_changed_) on_state_changed_();
      return;
    }

    process_.reset();
    Result result;
    result.error =
        error + " (set the " + spec.display_name + " executable in Options)";
    if (last_error_ != result.error) {
      console_.Add(Console::Level::kError, source_, result.error);
    }
    last_error_ = result.error;
    if (on_error_changed_) on_error_changed_(last_error_);
    Job job = std::move(current_);
    current_ = {};
    if (job.done) job.done(result);
    if (on_state_changed_) on_state_changed_();
  }
}

void VcsProcessRunner::Finish() {
  for (auto& line : process_->TakeOutput()) {
    line = VcsStripAnsi(line);
    if (!current_.quiet && !VcsTrim(line).empty()) {
      console_.AddProcessOutput(source_, line);
    }
    output_.push_back(std::move(line));
  }
  Result result;
  result.exit_code = process_->GetExitCode().value_or(-1);
  result.lines = std::move(output_);
  output_.clear();
  process_.reset();

  if (current_.error_extractor) {
    result.error = current_.error_extractor(result.lines, result.exit_code);
  }
  if (result.exit_code != 0 && result.error.empty()) {
    for (auto it = result.lines.rbegin(); it != result.lines.rend(); ++it) {
      const std::string trimmed = VcsTrim(*it);
      if (!trimmed.empty()) {
        result.error = trimmed;
        break;
      }
    }
  }
  if (result.exit_code != 0 && result.error.empty()) {
    result.error = std::format("{} failed (exit code {})", CurrentOperation(),
                               result.exit_code);
  }

  if (!result.error.empty()) {
    if (!current_.suppress_error) {
      if (current_.quiet && last_error_ != result.error) {
        console_.Add(Console::Level::kError, source_,
                     CurrentOperation() + ": " + result.error);
      }
      last_error_ = result.error;
      if (on_error_changed_) on_error_changed_(last_error_);
    }
  } else if (!current_.quiet ||
             (!current_.args.empty() && current_.args[0] == "status")) {
    last_error_.clear();
    if (on_error_changed_) on_error_changed_(last_error_);
  }

  Job job = std::move(current_);
  current_ = {};
  if (job.done) job.done(result);
  if (on_state_changed_) on_state_changed_();
}

// --------------------------------------------------------------- VcsBackend
// ---

std::string VcsBackend::RelativePath(const fs::path& path) const {
  if (!project_) return "";
  return path.lexically_relative(project_->GetRoot()).generic_string();
}

bool VcsBackend::IsLocked(const fs::path& path) const {
  const auto& locks = Locks();
  if (locks.empty() || !project_) return false;
  return locks.contains(RelativePath(path));
}

std::string VcsBackend::LockOwner(const fs::path& path) const {
  const auto& locks = Locks();
  if (locks.empty() || !project_) return "";
  if (auto it = locks.find(RelativePath(path)); it != locks.end()) {
    return it->second.owner;
  }
  return "";
}

void VcsBackend::Lock(const fs::path& path) {
  const std::string rel = RelativePath(path);
  if (!rel.empty()) LockPaths({rel}, true, false);
}

void VcsBackend::Unlock(const fs::path& path) {
  const std::string rel = RelativePath(path);
  if (!rel.empty()) LockPaths({rel}, false, false);
}

// --------------------------------------------------------------- VcsManager
// ---

VcsManager::VcsManager(Console& console, EditorSettings& settings)
    : console_(console), settings_(settings) {}

VcsManager::~VcsManager() = default;

void VcsManager::RegisterBackend(std::unique_ptr<VcsBackend> backend) {
  if (!backend) return;
  backends_.push_back(std::move(backend));
}

void VcsManager::SetProject(std::shared_ptr<Project> project) {
  revision_offset_ = StateRevision();
  project_ = std::move(project);
  for (auto& b : backends_) {
    b->SetProject(project_, /*auto_refresh=*/false);
  }
  SelectAutoBackend();
  if (VcsBackend* active = Active();
      active && project_ && active->IsRepository()) {
    active->Refresh();
  }
}

void VcsManager::SelectAutoBackend() {
  if (backends_.empty()) {
    active_index_ = 0;
    return;
  }

  auto index_of = [&](std::string_view id) -> std::optional<size_t> {
    for (size_t i = 0; i < backends_.size(); ++i) {
      if (backends_[i]->Id() == id) return i;
    }
    return std::nullopt;
  };

  // Detect which backends have a repository in the open project.
  std::vector<size_t> detected;
  for (size_t i = 0; i < backends_.size(); ++i) {
    if (backends_[i]->IsRepository()) detected.push_back(i);
  }

  if (detected.size() == 1) {
    active_index_ = detected.front();
    return;
  }

  if (settings_.vcs_backend != "auto") {
    if (auto idx = index_of(settings_.vcs_backend)) {
      if (detected.empty() ||
          std::find(detected.begin(), detected.end(), *idx) != detected.end()) {
        active_index_ = *idx;
        return;
      }
    }
  }

  // Default preference when both or neither exist: Git first, else first
  // registered backend.
  if (auto git_idx = index_of("git")) {
    active_index_ = *git_idx;
    return;
  }
  active_index_ = detected.empty() ? 0 : detected.front();
}

void VcsManager::Update() {
  if (VcsBackend* active = Active()) {
    active->Update();
  }
}

VcsBackend* VcsManager::Active() {
  if (backends_.empty() || active_index_ >= backends_.size()) return nullptr;
  return backends_[active_index_].get();
}

const VcsBackend* VcsManager::Active() const {
  if (backends_.empty() || active_index_ >= backends_.size()) return nullptr;
  return backends_[active_index_].get();
}

VcsBackend* VcsManager::FindBackend(std::string_view id) {
  for (auto& b : backends_) {
    if (b->Id() == id) return b.get();
  }
  return nullptr;
}

const VcsBackend* VcsManager::FindBackend(std::string_view id) const {
  for (const auto& b : backends_) {
    if (b->Id() == id) return b.get();
  }
  return nullptr;
}

bool VcsManager::SetActiveBackend(std::string_view id,
                                  bool persist_preference) {
  for (size_t i = 0; i < backends_.size(); ++i) {
    if (backends_[i]->Id() == id) {
      if (i != active_index_) {
        revision_offset_ = StateRevision();
        active_index_ = i;
        if (backends_[i]->IsRepository()) {
          backends_[i]->Refresh();
        }
      }
      if (persist_preference && settings_.vcs_backend != id) {
        settings_.vcs_backend = std::string(id);
        settings_.Save();
      }
      return true;
    }
  }
  return false;
}

uint64_t VcsManager::StateRevision() const {
  const VcsBackend* active = Active();
  return revision_offset_ + (active ? active->StateRevision() : 1);
}

bool VcsManager::IsRepository() const {
  const VcsBackend* active = Active();
  return active && active->IsRepository();
}

bool VcsManager::IsLocked(const fs::path& path) const {
  const VcsBackend* active = Active();
  return active && active->IsLocked(path);
}

std::string VcsManager::LockOwner(const fs::path& path) const {
  const VcsBackend* active = Active();
  return active ? active->LockOwner(path) : "";
}

void VcsManager::Lock(const fs::path& path) {
  if (VcsBackend* active = Active()) active->Lock(path);
}

void VcsManager::Unlock(const fs::path& path) {
  if (VcsBackend* active = Active()) active->Unlock(path);
}

std::string VcsManager::LockProviderName() const {
  const VcsBackend* active = Active();
  return active ? active->LockProviderName() : "VCS";
}

bool VcsManager::SupportsLfs() const {
  const VcsBackend* active = Active();
  return active && active->Capabilities().lfs;
}

void VcsManager::TrackPathInLfs(const fs::path& path, bool lockable) {
  VcsBackend* active = Active();
  if (!active || !active->Capabilities().lfs) return;
  const std::string rel = active->RelativePath(path);
  if (!rel.empty()) active->LfsTrack(rel, lockable);
}

}  // namespace Mercury
