// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project_migration.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <system_error>
#include <unordered_set>

#include "os/filesystem.h"
#include "project/project.h"
#include "serialization/mtext.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

const std::vector<LayoutMigrationStep>& RegisteredSteps() {
  static const std::vector<LayoutMigrationStep> kSteps = {
      LayoutMigrationStep{
          .from_version = 1,
          .to_version = 2,
          .title = "v1 -> v2: Capitalized Unreal/Source 2 project structure",
          .description =
              "Moves code into Source/ (with Source/Generated/) and "
              "Extensions/, game content into Content/{Maps, Assets, "
              "Interface, Input, Animations, Prefabs}, and tests into Tests/.",
          .folder_moves =
              {
                  {"src", "Source"},
                  {"Source/generated", "Source/Generated"},
                  {"system", "Extensions"},
                  {"maps", "Content/Maps"},
                  {"assets", "Content/Assets"},
                  {"ui", "Content/Interface"},
                  {"input", "Content/Input"},
                  {"animations", "Content/Animations"},
                  {"prefabs", "Content/Prefabs"},
                  {"tests", "Tests"},
              },
          .res_prefix_rewrites =
              {
                  {"src/generated", "Source/Generated"},
                  {"src", "Source"},
                  {"system", "Extensions"},
                  {"maps", "Content/Maps"},
                  {"assets", "Content/Assets"},
                  {"ui", "Content/Interface"},
                  {"input", "Content/Input"},
                  {"animations", "Content/Animations"},
                  {"prefabs", "Content/Prefabs"},
                  {"tests", "Tests"},
              },
          .cpp_include_rewrites =
              {
                  {"generated/", "Generated/"},
              },
      },
  };
  return kSteps;
}

std::string ToLower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

bool IsMtextExtension(std::string_view ext) {
  return ext == ".mproj" || ext == ".mmap" || ext == ".mprefab" ||
         ext == ".masset" || ext == ".manim" || ext == ".minput" ||
         ext == ".mimport";
}

bool IsUiTextExtension(std::string_view ext) {
  return ext == ".uxml" || ext == ".uss";
}

bool IsCppExtension(std::string_view ext) {
  return ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c" ||
         ext == ".h" || ext == ".hh" || ext == ".hpp";
}

bool IsSkippedWalkDir(std::string_view name) {
  return name.starts_with(".") || name == "Builds" || name == "build" ||
         name == "target" || name.starts_with("cmake-build");
}

bool MatchesPathPrefix(std::string_view path, std::string_view prefix) {
  if (prefix.empty() || !path.starts_with(prefix)) return false;
  return path.size() == prefix.size() || path[prefix.size()] == '/';
}

std::string ReplacePathPrefix(std::string_view path, std::string_view from,
                              std::string_view to) {
  if (!MatchesPathPrefix(path, from)) return std::string(path);
  std::string out(to);
  out.append(path.substr(from.size()));
  return out;
}

std::string RewriteRelativePathAcrossSteps(
    std::string_view rel,
    const std::vector<const LayoutMigrationStep*>& steps) {
  std::string cur(rel);
  for (const LayoutMigrationStep* step : steps) {
    // Rules within a step are ordered longest-prefix-first; pick the longest
    // matching rule to avoid double-rewriting within the same step.
    const PathPrefixRule* best = nullptr;
    for (const PathPrefixRule& rule : step->res_prefix_rewrites) {
      if (MatchesPathPrefix(cur, rule.from_prefix)) {
        if (!best || rule.from_prefix.size() > best->from_prefix.size()) {
          best = &rule;
        }
      }
    }
    if (best) {
      cur = ReplacePathPrefix(cur, best->from_prefix, best->to_prefix);
    }
  }
  return cur;
}

std::string RewriteResPathAcrossSteps(
    std::string_view res_path,
    const std::vector<const LayoutMigrationStep*>& steps) {
  if (!res_path.starts_with(kResPrefix)) return std::string(res_path);
  const std::string_view rel = res_path.substr(kResPrefix.size());
  const std::string rewritten = RewriteRelativePathAcrossSteps(rel, steps);
  if (rewritten == rel) return std::string(res_path);
  return std::string(kResPrefix) + rewritten;
}

// Finds the exact-case entry in `parent` matching `name`, returning the exact
// on-disk filename if an entry matches either exact or case-insensitively.
struct ExactLookup {
  bool exists_exact = false;
  bool exists_ci = false;
  bool is_symlink = false;
  bool is_directory = false;
  std::string actual_name;
};

ExactLookup LookupEntryInParent(const fs::path& parent, std::string_view name) {
  ExactLookup result;
  std::error_code ec;
  if (!fs::is_directory(parent, ec) || ec) return result;
  const std::string wanted_lower = ToLower(name);
  for (const auto& entry : fs::directory_iterator(parent, ec)) {
    if (ec) break;
    const std::string entry_name = entry.path().filename().string();
    if (entry_name == name) {
      result.exists_exact = true;
      result.exists_ci = true;
      result.actual_name = entry_name;
      const fs::file_status st = fs::symlink_status(entry.path(), ec);
      result.is_symlink = !ec && fs::is_symlink(st);
      result.is_directory = !ec && fs::is_directory(st);
      return result;
    }
    if (!result.exists_ci && ToLower(entry_name) == wanted_lower) {
      result.exists_ci = true;
      result.actual_name = entry_name;
      const fs::file_status st = fs::symlink_status(entry.path(), ec);
      result.is_symlink = !ec && fs::is_symlink(st);
      result.is_directory = !ec && fs::is_directory(st);
    }
  }
  return result;
}

// Verifies every path component of `rel` matches exact case on disk (even on
// case-insensitive APFS/NTFS) and detects symlinks along the path.
bool ExactPathExistsOnDisk(const fs::path& root, std::string_view rel,
                           bool* is_symlink_out = nullptr,
                           bool* is_dir_out = nullptr) {
  fs::path cur = root;
  const fs::path rel_path(rel);
  for (const fs::path& part : rel_path) {
    const std::string part_str = part.string();
    if (part_str.empty() || part_str == ".") continue;
    ExactLookup lookup = LookupEntryInParent(cur, part_str);
    if (!lookup.exists_exact) return false;
    if (is_symlink_out) *is_symlink_out = lookup.is_symlink;
    if (is_dir_out) *is_dir_out = lookup.is_directory;
    if (lookup.is_symlink) return true;
    cur /= part;
  }
  return true;
}

// Maps a post-planned-moves relative path back to where it currently sits on
// disk before any move has executed.
std::string MapBackToDisk(std::string_view rel,
                          const std::vector<PlannedFolderMove>& moves) {
  std::string cur(rel);
  for (auto it = moves.rbegin(); it != moves.rend(); ++it) {
    if (MatchesPathPrefix(cur, it->to_rel)) {
      cur = ReplacePathPrefix(cur, it->to_rel, it->from_rel);
    }
  }
  return cur;
}

// Maps a pre-move relative path forward to where it will sit after all planned
// folder moves execute.
std::string MapForwardAfterMoves(std::string_view rel,
                                 const std::vector<PlannedFolderMove>& moves) {
  std::string cur(rel);
  for (const PlannedFolderMove& move : moves) {
    if (MatchesPathPrefix(cur, move.from_rel)) {
      cur = ReplacePathPrefix(cur, move.from_rel, move.to_rel);
    }
  }
  return cur;
}

void AddSample(std::vector<std::string>& samples, const std::string& before,
               const std::string& after) {
  if (samples.size() < 5) {
    samples.push_back(before + " -> " + after);
  }
}

bool RewriteMtextVariant(mtext::Variant& v,
                         const std::vector<const LayoutMigrationStep*>& steps,
                         int& count, std::vector<std::string>& samples) {
  if (auto* res = v.Get<mtext::Resource>()) {
    const std::string next = RewriteResPathAcrossSteps(res->path, steps);
    if (next != res->path) {
      AddSample(samples, res->path, next);
      res->path = next;
      ++count;
      return true;
    }
    return false;
  }
  if (auto* s = v.Get<std::string>()) {
    const std::string next = RewriteResPathAcrossSteps(*s, steps);
    if (next != *s) {
      AddSample(samples, *s, next);
      *s = next;
      ++count;
      return true;
    }
    return false;
  }
  if (auto* arr = v.Get<mtext::Array>()) {
    bool changed = false;
    for (mtext::Variant& item : *arr) {
      if (RewriteMtextVariant(item, steps, count, samples)) changed = true;
    }
    return changed;
  }
  return false;
}

struct RewriteOutcome {
  bool ok = true;
  bool changed = false;
  int replacement_count = 0;
  std::string new_content;
  std::vector<std::string> samples;
  std::string error;
};

RewriteOutcome ComputeMtextRewrite(
    const fs::path& file, bool is_mproj, int target_version,
    const std::vector<const LayoutMigrationStep*>& steps) {
  RewriteOutcome out;
  mtext::Document doc;
  mtext::ParseError parse_err;
  if (!mtext::LoadFile(file, doc, &parse_err)) {
    out.ok = false;
    out.error = file.string() + ":" + parse_err.ToString();
    return out;
  }

  for (mtext::Section& sec : doc.sections) {
    for (mtext::Property& p : sec.attributes) {
      if (RewriteMtextVariant(p.value, steps, out.replacement_count,
                              out.samples)) {
        out.changed = true;
      }
    }
    for (mtext::Property& p : sec.properties) {
      if (RewriteMtextVariant(p.value, steps, out.replacement_count,
                              out.samples)) {
        out.changed = true;
      }
    }
    // Also rewrite [build] include_dirs in .mproj (project-relative paths).
    if (is_mproj && sec.tag == "build") {
      if (mtext::Variant* dirs = sec.properties.Get("include_dirs")) {
        if (auto* arr = dirs->Get<mtext::Array>()) {
          for (mtext::Variant& item : *arr) {
            if (auto* s = item.Get<std::string>()) {
              const std::string next =
                  RewriteRelativePathAcrossSteps(*s, steps);
              if (next != *s) {
                AddSample(out.samples, *s, next);
                *s = next;
                ++out.replacement_count;
                out.changed = true;
              }
            }
          }
        }
      }
    }
  }

  if (is_mproj) {
    if (mtext::Section* proj = doc.Find("project")) {
      const int64_t prev = proj->properties.GetInt("layout_version",
                                                   kLegacyProjectLayoutVersion);
      if (prev != target_version) {
        proj->properties.Set("layout_version",
                             static_cast<int64_t>(target_version));
        AddSample(out.samples, "layout_version = " + std::to_string(prev),
                  "layout_version = " + std::to_string(target_version));
        ++out.replacement_count;
        out.changed = true;
      }
    }
  }

  if (out.changed) {
    out.new_content = mtext::Write(doc);
  }
  return out;
}

RewriteOutcome ComputeUiTextRewrite(
    const std::string& text,
    const std::vector<const LayoutMigrationStep*>& steps) {
  RewriteOutcome out;
  std::string result;
  result.reserve(text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t hit = text.find(kResPrefix, pos);
    if (hit == std::string::npos) {
      result.append(text.substr(pos));
      break;
    }
    result.append(text.substr(pos, hit - pos));
    size_t end = hit + kResPrefix.size();
    while (end < text.size()) {
      const char c = text[end];
      if (c == '"' || c == '\'' || c == ')' || c == '(' || c == '<' ||
          c == '>' || c == ';' || std::isspace(static_cast<unsigned char>(c))) {
        break;
      }
      ++end;
    }
    const std::string_view token(text.data() + hit, end - hit);
    const std::string next = RewriteResPathAcrossSteps(token, steps);
    if (next != token) {
      AddSample(out.samples, std::string(token), next);
      ++out.replacement_count;
      out.changed = true;
    }
    result.append(next);
    pos = end;
  }
  if (out.changed) out.new_content = std::move(result);
  return out;
}

RewriteOutcome ComputeCppRewrite(
    const std::string& text,
    const std::vector<const LayoutMigrationStep*>& steps) {
  RewriteOutcome out;
  std::string working = text;

  // 1. Rewrite quoted "res://..." string literals.
  {
    std::string pass;
    pass.reserve(working.size());
    size_t pos = 0;
    while (pos < working.size()) {
      const size_t hit = working.find(kResPrefix, pos);
      if (hit == std::string::npos) {
        pass.append(working.substr(pos));
        break;
      }
      // Require an opening quote immediately before res:// so we don't edit
      // comments (like "// Generated by Mercury from res://input/...").
      const bool has_open_quote = (hit > 0 && working[hit - 1] == '"');
      size_t end = hit + kResPrefix.size();
      while (end < working.size()) {
        const char c = working[end];
        if (c == '"' || c == '\'' || c == '\n' || c == '\r' || c == '\\' ||
            c == '<' || c == '>' || c == '*' || c == '?') {
          break;
        }
        ++end;
      }
      const bool has_close_quote =
          (end < working.size() && working[end] == '"');
      pass.append(working.substr(pos, hit - pos));
      const std::string_view token(working.data() + hit, end - hit);
      if (has_open_quote && has_close_quote && end > hit + kResPrefix.size()) {
        const std::string next = RewriteResPathAcrossSteps(token, steps);
        if (next != token) {
          AddSample(out.samples, std::string(token), next);
          ++out.replacement_count;
          out.changed = true;
        }
        pass.append(next);
      } else {
        pass.append(token);
      }
      pos = end;
    }
    working = std::move(pass);
  }

  // 2. Rewrite #include "generated/..." (or <generated/...>) lines.
  {
    std::string pass;
    pass.reserve(working.size());
    size_t line_start = 0;
    while (line_start < working.size()) {
      size_t line_end = working.find('\n', line_start);
      const bool has_newline = (line_end != std::string::npos);
      if (!has_newline) line_end = working.size();
      std::string line = working.substr(line_start, line_end - line_start);

      size_t i = 0;
      while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
      }
      if (i < line.size() && line[i] == '#') {
        ++i;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (std::string_view(line).substr(i).starts_with("include")) {
          i += 7;
          while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
          if (i < line.size() && (line[i] == '"' || line[i] == '<')) {
            const char open = line[i];
            const char close = (open == '"') ? '"' : '>';
            const size_t path_start = i + 1;
            const size_t path_end = line.find(close, path_start);
            if (path_end != std::string::npos) {
              std::string inc = line.substr(path_start, path_end - path_start);
              std::string updated = inc;
              for (const LayoutMigrationStep* step : steps) {
                for (const IncludeRewriteRule& rule :
                     step->cpp_include_rewrites) {
                  if (updated.starts_with(rule.from_prefix)) {
                    updated = std::string(rule.to_prefix) +
                              updated.substr(rule.from_prefix.size());
                    break;
                  }
                }
              }
              if (updated != inc) {
                AddSample(out.samples,
                          std::string("#include ") + open + inc + close,
                          std::string("#include ") + open + updated + close);
                line.replace(path_start, path_end - path_start, updated);
                ++out.replacement_count;
                out.changed = true;
              }
            }
          }
        }
      }

      pass.append(line);
      if (has_newline) pass.push_back('\n');
      line_start = has_newline ? (line_end + 1) : working.size();
    }
    working = std::move(pass);
  }

  if (out.changed) out.new_content = std::move(working);
  return out;
}

bool RenameSafe(const fs::path& src, const fs::path& dst, bool case_only,
                std::string* error) {
  std::error_code ec;
  if (case_only) {
    // Two-step rename handles case-insensitive APFS/HFS+/NTFS cleanly.
    fs::path tmp = src.parent_path() /
                   (src.filename().string() + ".__mercury_migrate_tmp__");
    int suffix = 0;
    while (fs::symlink_status(tmp, ec).type() != fs::file_type::not_found) {
      ++suffix;
      tmp = src.parent_path() /
            (src.filename().string() + ".__mercury_migrate_tmp_" +
             std::to_string(suffix) + "__");
    }
    ec.clear();
    fs::rename(src, tmp, ec);
    if (ec) {
      if (error) {
        *error = "failed to rename " + src.string() +
                 " to temporary path: " + ec.message();
      }
      return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
      std::error_code undo_ec;
      fs::rename(tmp, src, undo_ec);
      if (error) {
        *error = "failed to rename temporary path to " + dst.string() + ": " +
                 ec.message();
      }
      return false;
    }
    return true;
  }

  fs::rename(src, dst, ec);
  if (ec) {
    if (error) {
      *error = "failed to move " + src.string() + " to " + dst.string() + ": " +
               ec.message();
    }
    return false;
  }
  return true;
}

std::string CurrentTimestampSlug() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &tt);
#else
  localtime_r(&tt, &tm);
#endif
  std::ostringstream ss;
  ss << std::put_time(&tm, "%Y%m%d-%H%M%S");
  return ss.str();
}

bool CreateProjectBackup(const fs::path& root, const fs::path& backup_dir,
                         std::string* error) {
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(backup_dir, ec);
  if (st.type() != fs::file_type::not_found) {
    if (error)
      *error = "backup destination already exists: " + backup_dir.string();
    return false;
  }
  fs::create_directories(backup_dir, ec);
  if (ec) {
    if (error) {
      *error = "could not create backup directory " + backup_dir.string() +
               ": " + ec.message();
    }
    return false;
  }

  auto it = fs::recursive_directory_iterator(
      root, fs::directory_options::skip_permission_denied, ec);
  for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
    const fs::path& path = it->path();
    const fs::path rel = path.lexically_relative(root);
    if (rel.empty() || rel == ".") continue;
    const std::string name = path.filename().string();
    const fs::file_status entry_st = fs::symlink_status(path, ec);
    if (ec) {
      if (error) *error = "backup stat failed for " + path.string();
      return false;
    }
    if (fs::is_symlink(entry_st)) {
      if (fs::is_directory(entry_st)) it.disable_recursion_pending();
      continue;
    }
    if (fs::is_directory(entry_st)) {
      if (IsSkippedWalkDir(name)) {
        it.disable_recursion_pending();
        continue;
      }
      fs::create_directories(backup_dir / rel, ec);
      if (ec) {
        if (error) *error = "backup mkdir failed: " + ec.message();
        return false;
      }
      continue;
    }
    if (fs::is_regular_file(entry_st)) {
      if (name == "compile_commands.json" || name == ".clangd") continue;
      fs::create_directories((backup_dir / rel).parent_path(), ec);
      fs::copy_file(path, backup_dir / rel,
                    fs::copy_options::overwrite_existing, ec);
      if (ec) {
        if (error) {
          *error = "backup copy failed for " + rel.generic_string() + ": " +
                   ec.message();
        }
        return false;
      }
    }
  }
  return true;
}

void RemoveIfRealDir(const fs::path& dir) {
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(dir, ec);
  if (!ec && fs::is_directory(st) && !fs::is_symlink(st)) {
    fs::remove_all(dir, ec);
  }
}

}  // namespace

std::vector<const LayoutMigrationStep*> GetLayoutMigrationSteps(
    int from_version, int to_version) {
  std::vector<const LayoutMigrationStep*> chain;
  if (from_version < kLegacyProjectLayoutVersion ||
      to_version > kLatestProjectLayoutVersion || from_version >= to_version) {
    return chain;
  }
  const auto& all = RegisteredSteps();
  int current = from_version;
  while (current < to_version) {
    const LayoutMigrationStep* next_step = nullptr;
    for (const LayoutMigrationStep& step : all) {
      if (step.from_version == current && step.to_version <= to_version) {
        if (!next_step || step.to_version > next_step->to_version) {
          next_step = &step;
        }
      }
    }
    if (!next_step) {
      chain.clear();
      return chain;
    }
    chain.push_back(next_step);
    current = next_step->to_version;
  }
  return chain;
}

std::string RewriteResPathForMigration(std::string_view res_path,
                                       int from_version, int to_version) {
  const auto steps = GetLayoutMigrationSteps(from_version, to_version);
  if (steps.empty()) return std::string(res_path);
  return RewriteResPathAcrossSteps(res_path, steps);
}

ProjectMigrationPlan PlanProjectMigration(
    const fs::path& mproj_file, const ProjectMigrationOptions& options) {
  ProjectMigrationPlan plan;
  plan.to_version = options.target_version;

  std::string load_error;
  auto project = Project::Load(mproj_file, &load_error);
  if (!project) {
    plan.conflicts.push_back("Could not load project: " + load_error);
    return plan;
  }

  plan.mproj_file = project->GetFile();
  plan.project_root = project->GetRoot();
  plan.from_version = project->GetLayoutVersion();

  if (!IsSupportedProjectLayoutVersion(options.target_version)) {
    plan.conflicts.push_back("Unsupported target layout version " +
                             std::to_string(options.target_version));
    return plan;
  }
  if (plan.from_version >= options.target_version) {
    return plan;
  }

  const auto steps =
      GetLayoutMigrationSteps(plan.from_version, options.target_version);
  if (steps.empty()) {
    plan.conflicts.push_back(
        std::format("No migration path registered from layout v{} to v{}",
                    plan.from_version, options.target_version));
    return plan;
  }

  for (const LayoutMigrationStep* step : steps) {
    plan.steps.push_back(std::string(step->title));
  }

  const fs::path root = plan.project_root;

  // 1. Plan folder moves across all chained steps.
  for (const LayoutMigrationStep* step : steps) {
    for (const FolderMoveRule& rule : step->folder_moves) {
      const std::string src_on_disk =
          MapBackToDisk(rule.from_rel, plan.folder_moves);
      bool src_symlink = false;
      bool src_is_dir = false;
      if (!ExactPathExistsOnDisk(root, src_on_disk, &src_symlink,
                                 &src_is_dir)) {
        continue;  // Source folder is absent; nothing to move.
      }
      if (src_symlink) {
        plan.conflicts.push_back("Refusing to migrate symlink: " + src_on_disk);
        continue;
      }
      if (!src_is_dir) {
        plan.conflicts.push_back("Expected folder but found file: " +
                                 src_on_disk);
        continue;
      }

      const std::string dst_on_disk =
          MapBackToDisk(rule.to_rel, plan.folder_moves);
      const fs::path src_abs = root / fs::path(src_on_disk);
      const fs::path dst_abs = root / fs::path(dst_on_disk);

      std::error_code ec;
      const fs::file_status dst_st = fs::symlink_status(dst_abs, ec);
      bool case_only = false;
      if (dst_st.type() != fs::file_type::not_found) {
        if (fs::is_symlink(dst_st)) {
          plan.conflicts.push_back("Destination is a symlink: " +
                                   std::string(rule.to_rel));
          continue;
        }
        std::error_code eq_ec;
        if (fs::equivalent(src_abs, dst_abs, eq_ec) && !eq_ec) {
          // Case-only rename on APFS/NTFS (e.g. tests -> Tests).
          case_only = true;
        } else {
          plan.conflicts.push_back(
              std::format("Destination '{}' already exists (cannot move '{}')",
                          rule.to_rel, rule.from_rel));
          continue;
        }
      } else {
        // Also check parent directory for case-insensitive collisions when
        // creating a new parent folder like Content/.
        const fs::path to_parent = fs::path(rule.to_rel).parent_path();
        if (!to_parent.empty()) {
          const std::string parent_str = to_parent.generic_string();
          const fs::path parent_abs = root / to_parent;
          const fs::file_status pst = fs::symlink_status(parent_abs, ec);
          if (pst.type() != fs::file_type::not_found &&
              (fs::is_symlink(pst) || !fs::is_directory(pst))) {
            plan.conflicts.push_back(
                "Destination parent is not a real directory: " + parent_str);
            continue;
          }
        }
      }

      plan.folder_moves.push_back(PlannedFolderMove{
          .from_rel = std::string(rule.from_rel),
          .to_rel = std::string(rule.to_rel),
          .case_only = case_only,
      });
    }
  }

  // Warn if a legacy scripts/ folder has C++ files.
  {
    bool scripts_symlink = false;
    bool scripts_dir = false;
    if (ExactPathExistsOnDisk(root, "scripts", &scripts_symlink,
                              &scripts_dir) &&
        !scripts_symlink && scripts_dir) {
      std::error_code ec;
      for (const auto& entry :
           fs::recursive_directory_iterator(root / "scripts", ec)) {
        if (ec) break;
        const std::string ext = ToLower(entry.path().extension().string());
        if (ext == ".cc" || ext == ".cpp" || ext == ".cxx") {
          plan.warnings.push_back(
              "Legacy scripts/ folder contains C++ files; move them into " +
              std::string(
                  ProjectLayoutForVersion(options.target_version).source_dir) +
              "/ to compile them.");
          break;
        }
      }
    }
  }

  // 2. Scan project files for reference rewrites.
  std::vector<fs::path> candidate_files;
  {
    std::error_code ec;
    auto it = fs::recursive_directory_iterator(
        root, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      const fs::path& path = it->path();
      const fs::file_status st = fs::symlink_status(path, ec);
      if (ec) continue;
      if (fs::is_symlink(st)) {
        if (fs::is_directory(st)) it.disable_recursion_pending();
        continue;
      }
      if (fs::is_directory(st)) {
        if (IsSkippedWalkDir(path.filename().string())) {
          it.disable_recursion_pending();
        }
        continue;
      }
      if (!fs::is_regular_file(st)) continue;
      const std::string ext = ToLower(path.extension().string());
      if (IsMtextExtension(ext) || IsUiTextExtension(ext) ||
          IsCppExtension(ext)) {
        candidate_files.push_back(path);
      }
    }
  }
  std::sort(candidate_files.begin(), candidate_files.end());

  for (const fs::path& file : candidate_files) {
    const std::string rel_before =
        file.lexically_relative(root).generic_string();
    const std::string rel_after =
        MapForwardAfterMoves(rel_before, plan.folder_moves);
    const std::string ext = ToLower(file.extension().string());
    const bool is_mproj = (file == plan.mproj_file);

    if (IsMtextExtension(ext)) {
      RewriteOutcome rw =
          ComputeMtextRewrite(file, is_mproj, options.target_version, steps);
      if (!rw.ok) {
        plan.warnings.push_back("Skipped unparseable file " + rel_before +
                                ": " + rw.error);
        continue;
      }
      if (rw.changed) {
        plan.file_rewrites.push_back(PlannedFileRewrite{
            .path_before = rel_before,
            .path_after = rel_after,
            .replacement_count = rw.replacement_count,
            .is_cpp_source = false,
            .sample_changes = std::move(rw.samples),
        });
      }
    } else if (IsUiTextExtension(ext)) {
      auto text = os::ReadText(file);
      if (!text) continue;
      RewriteOutcome rw = ComputeUiTextRewrite(*text, steps);
      if (rw.changed) {
        plan.file_rewrites.push_back(PlannedFileRewrite{
            .path_before = rel_before,
            .path_after = rel_after,
            .replacement_count = rw.replacement_count,
            .is_cpp_source = false,
            .sample_changes = std::move(rw.samples),
        });
      }
    } else if (IsCppExtension(ext)) {
      auto text = os::ReadText(file);
      if (!text) continue;
      RewriteOutcome rw = ComputeCppRewrite(*text, steps);
      if (rw.changed) {
        if (options.rewrite_cpp_sources) {
          plan.file_rewrites.push_back(PlannedFileRewrite{
              .path_before = rel_before,
              .path_after = rel_after,
              .replacement_count = rw.replacement_count,
              .is_cpp_source = true,
              .sample_changes = std::move(rw.samples),
          });
        } else {
          plan.warnings.push_back(std::format(
              "{} has {} reference(s) to update manually (e.g. {})", rel_after,
              rw.replacement_count,
              rw.samples.empty() ? "res://..." : rw.samples.front()));
        }
      }
    }
  }

  return plan;
}

ProjectMigrationResult ApplyProjectMigration(
    const fs::path& mproj_file, const ProjectMigrationOptions& options) {
  ProjectMigrationResult result;
  ProjectMigrationPlan plan = PlanProjectMigration(mproj_file, options);
  result.from_version = plan.from_version;
  result.to_version = plan.to_version;
  result.warnings = plan.warnings;

  if (plan.AlreadyUpToDate()) {
    result.ok = true;
    return result;
  }
  if (!plan.CanApply()) {
    std::ostringstream ss;
    for (size_t i = 0; i < plan.conflicts.size(); ++i) {
      if (i > 0) ss << "; ";
      ss << plan.conflicts[i];
    }
    result.error = ss.str().empty() ? "Migration cannot be applied" : ss.str();
    return result;
  }

  const auto steps =
      GetLayoutMigrationSteps(plan.from_version, plan.to_version);
  const fs::path root = plan.project_root;

  // 1. Optional backup before mutating anything.
  if (options.create_backup) {
    fs::path backup_dest = options.backup_dir;
    if (backup_dest.empty()) {
      std::string cache_err;
      const fs::path cache = os::EnsureProjectCacheDir(root, &cache_err);
      if (cache.empty()) {
        result.error = "Could not create backup folder: " + cache_err;
        return result;
      }
      backup_dest = cache / "backups" /
                    std::format("layout-v{}-to-v{}-{}", plan.from_version,
                                plan.to_version, CurrentTimestampSlug());
      int attempt = 0;
      std::error_code ec;
      while (fs::symlink_status(backup_dest, ec).type() !=
             fs::file_type::not_found) {
        ++attempt;
        backup_dest =
            cache / "backups" /
            std::format("layout-v{}-to-v{}-{}-{}", plan.from_version,
                        plan.to_version, CurrentTimestampSlug(), attempt);
      }
    }
    std::string backup_err;
    if (!CreateProjectBackup(root, backup_dest, &backup_err)) {
      result.error = "Backup failed: " + backup_err;
      return result;
    }
    result.backup_path = backup_dest;
  }

  // 2. Precompute all file rewrites while files are still in their original
  // locations, keeping original bytes for rollback.
  struct PendingFileWrite {
    fs::path rel_after;
    std::string original_bytes;
    std::string new_bytes;
    int replacement_count = 0;
  };
  std::vector<PendingFileWrite> pending_writes;
  pending_writes.reserve(plan.file_rewrites.size());

  for (const PlannedFileRewrite& item : plan.file_rewrites) {
    const fs::path before_abs = root / fs::path(item.path_before);
    auto orig = os::ReadText(before_abs);
    if (!orig) {
      result.error = "Could not read " + item.path_before;
      return result;
    }
    const std::string ext = ToLower(before_abs.extension().string());
    RewriteOutcome rw;
    if (IsMtextExtension(ext)) {
      rw = ComputeMtextRewrite(before_abs, before_abs == plan.mproj_file,
                               plan.to_version, steps);
    } else if (IsUiTextExtension(ext)) {
      rw = ComputeUiTextRewrite(*orig, steps);
    } else if (IsCppExtension(ext)) {
      rw = ComputeCppRewrite(*orig, steps);
    }
    if (!rw.ok) {
      result.error =
          "Failed to prepare rewrite for " + item.path_before + ": " + rw.error;
      return result;
    }
    if (rw.changed) {
      pending_writes.push_back(PendingFileWrite{
          .rel_after = fs::path(item.path_after),
          .original_bytes = std::move(*orig),
          .new_bytes = std::move(rw.new_content),
          .replacement_count = rw.replacement_count,
      });
    }
  }

  // Track actions for rollback.
  std::vector<fs::path> created_dirs;
  std::vector<PlannedFolderMove> executed_moves;
  std::vector<const PendingFileWrite*> written_files;

  auto rollback = [&]() {
    result.rolled_back = true;
    for (auto it = written_files.rbegin(); it != written_files.rend(); ++it) {
      const fs::path target = root / (*it)->rel_after;
      os::WriteFileAtomic(target, (*it)->original_bytes);
    }
    for (auto it = executed_moves.rbegin(); it != executed_moves.rend(); ++it) {
      std::string ignore_err;
      RenameSafe(root / fs::path(it->to_rel), root / fs::path(it->from_rel),
                 it->case_only, &ignore_err);
    }
    for (auto it = created_dirs.rbegin(); it != created_dirs.rend(); ++it) {
      std::error_code ec;
      if (fs::is_directory(*it, ec) && fs::is_empty(*it, ec)) {
        fs::remove(*it, ec);
      }
    }
  };

  // 3. Execute folder moves in order.
  for (const PlannedFolderMove& move : plan.folder_moves) {
    const fs::path src = root / fs::path(move.from_rel);
    const fs::path dst = root / fs::path(move.to_rel);
    const fs::path dst_parent = dst.parent_path();

    // Record any newly created parent directories for rollback.
    if (dst_parent != root) {
      std::vector<fs::path> to_create;
      fs::path cur = dst_parent;
      std::error_code ec;
      while (cur != root && !cur.empty() &&
             fs::symlink_status(cur, ec).type() == fs::file_type::not_found) {
        to_create.push_back(cur);
        cur = cur.parent_path();
      }
      for (auto it = to_create.rbegin(); it != to_create.rend(); ++it) {
        fs::create_directory(*it, ec);
        if (ec) {
          result.error = "Could not create directory " + it->string() + ": " +
                         ec.message();
          rollback();
          return result;
        }
        created_dirs.push_back(*it);
      }
    }

    std::string move_err;
    if (!RenameSafe(src, dst, move.case_only, &move_err)) {
      result.error = move_err;
      rollback();
      return result;
    }
    executed_moves.push_back(move);
  }

  // 4. Write all rewritten files in their post-move locations.
  for (const PendingFileWrite& write : pending_writes) {
    const fs::path target = root / write.rel_after;
    if (!os::WriteFileAtomic(target, write.new_bytes)) {
      result.error = "Could not write updated file " + target.string();
      rollback();
      return result;
    }
    written_files.push_back(&write);
    result.references_updated += write.replacement_count;
  }

  // 5. Clear stale generated build/cmake/systems caches under .mercury/ so
  // the next open/build configures cleanly against the new folder structure.
  const fs::path cache_dir = root / std::string(kProjectCacheDir);
  RemoveIfRealDir(cache_dir / "cmake");
  RemoveIfRealDir(cache_dir / "build");
  RemoveIfRealDir(cache_dir / "systems");

  result.ok = true;
  result.folders_moved = static_cast<int>(executed_moves.size());
  result.files_rewritten = static_cast<int>(written_files.size());
  return result;
}

}  // namespace Mercury
