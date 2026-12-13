// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project_migration.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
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
                  {"src/generated/", "Source/Generated/"},
                  {"src/", "Source/"},
                  {"system/", "Extensions/"},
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
    const fs::path& file, std::string_view source, bool is_mproj,
    int target_version, const std::vector<const LayoutMigrationStep*>& steps) {
  RewriteOutcome out;
  mtext::Document doc;
  mtext::ParseError parse_err;
  if (!mtext::Parse(source, doc, &parse_err)) {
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
    // Also rewrite [build] include_dirs and project-relative libraries in
    // .mproj.
    if (is_mproj && sec.tag == "build") {
      for (const char* key : {"include_dirs", "libraries"}) {
        if (mtext::Variant* vals = sec.properties.Get(key)) {
          if (auto* arr = vals->Get<mtext::Array>()) {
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

std::vector<std::string> SplitSlashPath(std::string_view p) {
  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos < p.size()) {
    size_t slash = p.find('/', pos);
    if (slash == std::string_view::npos) slash = p.size();
    const std::string_view seg = p.substr(pos, slash - pos);
    if (!seg.empty() && seg != ".") {
      parts.emplace_back(seg);
    }
    pos = (slash < p.size()) ? (slash + 1) : p.size();
  }
  return parts;
}

std::string JoinSlashPath(const std::vector<std::string>& parts) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) out.push_back('/');
    out.append(parts[i]);
  }
  return out;
}

std::string ParentDirRel(std::string_view rel_file) {
  const size_t slash = rel_file.rfind('/');
  if (slash == std::string_view::npos) return {};
  return std::string(rel_file.substr(0, slash));
}

std::optional<std::string> ResolveRelativeToProject(std::string_view base_dir,
                                                    std::string_view rel) {
  std::vector<std::string> parts = SplitSlashPath(base_dir);
  for (const std::string& seg : SplitSlashPath(rel)) {
    if (seg == "..") {
      if (parts.empty()) return std::nullopt;
      parts.pop_back();
    } else {
      parts.push_back(seg);
    }
  }
  return JoinSlashPath(parts);
}

std::string RelativePathBetweenDirs(std::string_view from_dir,
                                    std::string_view target_rel) {
  const std::vector<std::string> from_parts = SplitSlashPath(from_dir);
  const std::vector<std::string> target_parts = SplitSlashPath(target_rel);
  size_t common = 0;
  while (common < from_parts.size() && common < target_parts.size() &&
         from_parts[common] == target_parts[common]) {
    ++common;
  }
  std::vector<std::string> out;
  for (size_t i = common; i < from_parts.size(); ++i) {
    out.emplace_back("..");
  }
  for (size_t i = common; i < target_parts.size(); ++i) {
    out.push_back(target_parts[i]);
  }
  return JoinSlashPath(out);
}

RewriteOutcome ComputeUiTextRewrite(
    const std::string& text, std::string_view rel_before,
    std::string_view rel_after,
    const std::vector<const LayoutMigrationStep*>& steps) {
  RewriteOutcome out;
  std::string working;
  working.reserve(text.size());

  // Pass 1: Rewrite res://... references.
  {
    size_t pos = 0;
    while (pos < text.size()) {
      const size_t hit = text.find(kResPrefix, pos);
      if (hit == std::string::npos) {
        working.append(text.substr(pos));
        break;
      }
      working.append(text.substr(pos, hit - pos));
      size_t end = hit + kResPrefix.size();
      while (end < text.size()) {
        const char c = text[end];
        if (c == '"' || c == '\'' || c == ')' || c == '(' || c == '<' ||
            c == '>' || c == ';' ||
            std::isspace(static_cast<unsigned char>(c))) {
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
      working.append(next);
      pos = end;
    }
  }

  // Pass 2: Rewrite relative ../... paths in quoted attributes and url(...).
  {
    const std::string dir_before = ParentDirRel(rel_before);
    const std::string dir_after = ParentDirRel(rel_after);
    std::string pass;
    pass.reserve(working.size());
    size_t pos = 0;
    while (pos < working.size()) {
      const size_t hit = working.find("../", pos);
      if (hit == std::string::npos) {
        pass.append(working.substr(pos));
        break;
      }
      char quote_char = '\0';
      bool eligible = false;
      if (hit > 0 && (working[hit - 1] == '"' || working[hit - 1] == '\'')) {
        quote_char = working[hit - 1];
        eligible = true;
      } else {
        size_t j = hit;
        while (j > 0 && (working[j - 1] == ' ' || working[j - 1] == '\t')) {
          --j;
        }
        if (j > 0 && working[j - 1] == '(') {
          eligible = true;
        }
      }
      size_t end = hit + 3;
      while (end < working.size()) {
        const char c = working[end];
        if (c == '"' || c == '\'' || c == ')' || c == '(' || c == '<' ||
            c == '>' || c == ';' ||
            std::isspace(static_cast<unsigned char>(c))) {
          break;
        }
        ++end;
      }
      if (quote_char != '\0' &&
          (end >= working.size() || working[end] != quote_char)) {
        eligible = false;
      }
      pass.append(working.substr(pos, hit - pos));
      const std::string_view token(working.data() + hit, end - hit);
      if (eligible && token.find("://") == std::string_view::npos) {
        if (auto resolved_before =
                ResolveRelativeToProject(dir_before, token)) {
          const std::string resolved_after =
              RewriteRelativePathAcrossSteps(*resolved_before, steps);
          if (resolved_after != *resolved_before) {
            const std::string next =
                RelativePathBetweenDirs(dir_after, resolved_after);
            if (!next.empty() && next != token) {
              AddSample(out.samples, std::string(token), next);
              ++out.replacement_count;
              out.changed = true;
              pass.append(next);
              pos = end;
              continue;
            }
          }
        }
      }
      pass.append(token);
      pos = end;
    }
    working = std::move(pass);
  }

  if (out.changed) out.new_content = std::move(working);
  return out;
}

std::string RewriteCppIncludeAcrossSteps(
    std::string_view inc, std::string_view rel_before,
    const std::vector<const LayoutMigrationStep*>& steps) {
  size_t ups = 0;
  size_t offset = 0;
  while (inc.substr(offset).starts_with("../")) {
    ++ups;
    offset += 3;
  }
  const std::string_view up_prefix = inc.substr(0, offset);
  std::string rest(inc.substr(offset));

  // Determine whether traversing `ups` parent directories from `rel_before`
  // lands at project root (e.g. from system/ext.cc -> "..") vs inside src/.
  const std::vector<std::string> dir_parts =
      SplitSlashPath(ParentDirRel(rel_before));
  const bool lands_at_project_root = (ups > 0 && ups == dir_parts.size());

  for (const LayoutMigrationStep* step : steps) {
    if (lands_at_project_root && step->from_version == 1 &&
        step->to_version == 2 && rest.starts_with("generated/")) {
      rest = "Source/Generated/" +
             rest.substr(std::string_view("generated/").size());
      continue;
    }
    const IncludeRewriteRule* best = nullptr;
    for (const IncludeRewriteRule& rule : step->cpp_include_rewrites) {
      if (rest.starts_with(rule.from_prefix)) {
        if (!best || rule.from_prefix.size() > best->from_prefix.size()) {
          best = &rule;
        }
      }
    }
    if (best) {
      rest =
          std::string(best->to_prefix) + rest.substr(best->from_prefix.size());
    }
  }
  return std::string(up_prefix) + rest;
}

RewriteOutcome ComputeCppRewrite(
    const std::string& text, std::string_view rel_before,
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

  // 2. Rewrite #include "generated/...", "../generated/...", "../src/...",
  // "src/...", etc.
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
              std::string updated =
                  RewriteCppIncludeAcrossSteps(inc, rel_before, steps);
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
    while (true) {
      ec.clear();
      const fs::file_status st = fs::symlink_status(tmp, ec);
      if (ec == std::errc::no_such_file_or_directory ||
          (!ec && st.type() == fs::file_type::not_found)) {
        break;
      }
      if (ec) {
        if (error) {
          *error = "failed to inspect temporary path " + tmp.string() + ": " +
                   ec.message();
        }
        return false;
      }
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

constexpr uintmax_t kMaxUntouchedBackupFileBytes = 1024ull * 1024ull;

struct PendingFileWrite {
  fs::path rel_after;
  std::string original_bytes;
  std::string new_bytes;
  fs::perms orig_perms = fs::perms::none;
  bool has_orig_perms = false;
  int replacement_count = 0;
};

bool WriteFileAtomicPreservingMode(const fs::path& path, std::string_view data,
                                   fs::perms orig_perms, bool has_orig_perms,
                                   std::string* error) {
  std::error_code ec;
  const bool was_readonly =
      has_orig_perms &&
      (orig_perms & fs::perms::owner_write) == fs::perms::none;
  if (was_readonly) {
    fs::permissions(path, orig_perms | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    if (ec) {
      if (error) {
        *error = "could not make read-only file writable (" + path.string() +
                 "): " + ec.message();
      }
      return false;
    }
  }
  if (!os::WriteFileAtomic(path, data)) {
    if (was_readonly) {
      std::error_code restore_ec;
      fs::permissions(path, orig_perms, fs::perm_options::replace, restore_ec);
    }
    if (error) *error = "could not write updated file " + path.string();
    return false;
  }
  if (has_orig_perms) {
    fs::permissions(path, orig_perms, fs::perm_options::replace, ec);
    if (ec) {
      if (error) {
        *error = "could not restore file permissions on " + path.string() +
                 ": " + ec.message();
      }
      return false;
    }
  }
  return true;
}

fs::path StripTrailingSlash(fs::path p) {
  p = p.lexically_normal();
  if (p.filename().empty() && p.parent_path() != p) {
    p = p.parent_path();
  }
  return p;
}

bool CreateProjectBackup(
    const fs::path& root, const fs::path& backup_dir_in,
    const std::unordered_set<std::string>& rewritten_rel_paths,
    int* skipped_large_out, std::string* error) {
  if (skipped_large_out) *skipped_large_out = 0;
  std::error_code ec;
  const fs::path backup_dir = StripTrailingSlash(backup_dir_in);
  const fs::file_status st = fs::symlink_status(backup_dir, ec);
  if (st.type() != fs::file_type::not_found) {
    if (error)
      *error = "backup destination already exists: " + backup_dir.string();
    return false;
  }

  const fs::path root_abs = StripTrailingSlash(fs::absolute(root, ec));
  const fs::path backup_abs = StripTrailingSlash(fs::absolute(backup_dir, ec));

  // Check if backup_dir lies inside project_root; if so, reject any symlink
  // component below project_root (including .mercury or .mercury/backups) and
  // record the highest newly-created directory so the walk never recurses into
  // the backup directory.
  fs::path first_created_in_root;
  {
    std::vector<fs::path> tail;
    fs::path cur = backup_abs;
    while (true) {
      fs::path parent = cur.parent_path();
      if (parent == cur || parent.empty()) break;
      tail.push_back(cur.filename());
      std::error_code eq_ec;
      if (fs::equivalent(parent, root_abs, eq_ec) && !eq_ec) {
        fs::path check = parent;
        for (size_t idx = tail.size(); idx > 0; --idx) {
          check /= tail[idx - 1];
          std::error_code st_ec;
          const fs::file_status cst = fs::symlink_status(check, st_ec);
          if (cst.type() != fs::file_type::not_found) {
            if (st_ec || fs::is_symlink(cst)) {
              if (error) {
                *error = "refusing to write backup through symlink: " +
                         check.string();
              }
              return false;
            }
            if (idx > 1 && !fs::is_directory(cst)) {
              if (error) {
                *error = "backup parent is not a directory: " + check.string();
              }
              return false;
            }
          } else if (first_created_in_root.empty()) {
            first_created_in_root = check;
          }
        }
        break;
      }
      cur = parent;
    }
  }

  fs::create_directories(backup_dir, ec);
  if (ec) {
    if (error) {
      *error = "could not create backup directory " + backup_dir.string() +
               ": " + ec.message();
    }
    return false;
  }

  std::error_code canon_ec;
  const fs::path backup_canon = fs::weakly_canonical(backup_dir, canon_ec);
  const std::string backup_canon_str =
      canon_ec ? std::string{} : backup_canon.generic_string();

  auto is_backup_path = [&](const fs::path& candidate) -> bool {
    std::error_code eq_ec;
    if (fs::equivalent(candidate, backup_dir, eq_ec) && !eq_ec) return true;
    if (!first_created_in_root.empty() &&
        fs::equivalent(candidate, first_created_in_root, eq_ec) && !eq_ec) {
      return true;
    }
    if (!backup_canon_str.empty()) {
      std::error_code c_ec;
      const fs::path cand_canon = fs::weakly_canonical(candidate, c_ec);
      if (!c_ec &&
          MatchesPathPrefix(cand_canon.generic_string(), backup_canon_str)) {
        return true;
      }
    }
    return false;
  };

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
      if (IsSkippedWalkDir(name) || is_backup_path(path)) {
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
      const std::string rel_generic = rel.generic_string();
      if (rewritten_rel_paths.find(rel_generic) == rewritten_rel_paths.end()) {
        std::error_code sz_ec;
        const uintmax_t sz = fs::file_size(path, sz_ec);
        if (!sz_ec && sz > kMaxUntouchedBackupFileBytes) {
          if (skipped_large_out) ++(*skipped_large_out);
          continue;
        }
      }
      fs::create_directories((backup_dir / rel).parent_path(), ec);
      fs::copy_file(path, backup_dir / rel,
                    fs::copy_options::overwrite_existing, ec);
      if (ec) {
        if (error) {
          *error =
              "backup copy failed for " + rel_generic + ": " + ec.message();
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

ProjectMigrationPlan PlanProjectMigrationInternal(
    const fs::path& mproj_file, const ProjectMigrationOptions& options,
    std::vector<PendingFileWrite>* pending_out) {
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
  if (plan.from_version > options.target_version) {
    plan.conflicts.push_back(std::format(
        "Cannot downgrade project layout from v{} to v{} (only upgrades are "
        "supported)",
        plan.from_version, options.target_version));
    return plan;
  }
  if (plan.from_version == options.target_version) {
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

      // Check destination parent directories (e.g. Content/ for Content/Maps)
      // for symlinks, non-directories, and APFS/NTFS case-insensitive
      // collisions (e.g. existing lowercase content/ colliding with Content/).
      bool parent_blocked = false;
      const std::vector<std::string> dst_parts = SplitSlashPath(rule.to_rel);
      std::string ancestor_rel;
      for (size_t pi = 0; pi + 1 < dst_parts.size(); ++pi) {
        const std::string parent_of_ancestor = ancestor_rel;
        if (!ancestor_rel.empty()) ancestor_rel.push_back('/');
        ancestor_rel.append(dst_parts[pi]);

        // If an earlier planned move already produces this ancestor (e.g.
        // src -> Source or content -> Content), skip re-checking it on disk.
        if (MapBackToDisk(ancestor_rel, plan.folder_moves) != ancestor_rel) {
          continue;
        }

        const fs::path search_dir =
            parent_of_ancestor.empty()
                ? root
                : (root / fs::path(MapBackToDisk(parent_of_ancestor,
                                                 plan.folder_moves)));
        const ExactLookup lookup =
            LookupEntryInParent(search_dir, dst_parts[pi]);
        if (lookup.exists_exact) {
          if (lookup.is_symlink || !lookup.is_directory) {
            plan.conflicts.push_back(
                "Destination parent is not a real directory: " + ancestor_rel);
            parent_blocked = true;
            break;
          }
        } else if (lookup.exists_ci) {
          const std::string actual_rel =
              parent_of_ancestor.empty()
                  ? lookup.actual_name
                  : (parent_of_ancestor + "/" + lookup.actual_name);
          std::error_code ec;
          const fs::file_status pst =
              fs::symlink_status(search_dir / dst_parts[pi], ec);
          if (pst.type() != fs::file_type::not_found) {
            // Case-insensitive filesystem collision (APFS/NTFS).
            if (lookup.is_symlink || !lookup.is_directory) {
              plan.conflicts.push_back(std::format(
                  "Destination parent '{}' collides with existing entry '{}'",
                  ancestor_rel, actual_rel));
              parent_blocked = true;
              break;
            }
            plan.folder_moves.push_back(PlannedFolderMove{
                .from_rel = actual_rel,
                .to_rel = ancestor_rel,
                .case_only = true,
            });
            plan.warnings.push_back(
                std::format("Normalizing existing directory case '{}' -> '{}'",
                            actual_rel, ancestor_rel));
          } else {
            plan.warnings.push_back(std::format(
                "Directory '{}' differs only in case from target '{}'",
                actual_rel, ancestor_rel));
          }
        }
      }
      if (parent_blocked) continue;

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

  // 2. Scan project files for reference rewrites (single read + parse per
  // file).
  std::vector<fs::path> candidate_files;
  {
    std::error_code ec;
    auto it = fs::recursive_directory_iterator(
        root, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      const fs::path& path = it->path();
      const fs::file_status st = fs::symlink_status(path, ec);
      if (ec) {
        ec.clear();
        continue;
      }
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

    auto text = os::ReadText(file);
    if (!text) continue;

    RewriteOutcome rw;
    bool is_cpp = false;
    if (IsMtextExtension(ext)) {
      rw = ComputeMtextRewrite(file, *text, is_mproj, options.target_version,
                               steps);
      if (!rw.ok) {
        plan.warnings.push_back("Skipped unparseable file " + rel_before +
                                ": " + rw.error);
        continue;
      }
    } else if (IsUiTextExtension(ext)) {
      rw = ComputeUiTextRewrite(*text, rel_before, rel_after, steps);
    } else if (IsCppExtension(ext)) {
      is_cpp = true;
      rw = ComputeCppRewrite(*text, rel_before, steps);
    }

    if (!rw.changed) continue;
    if (is_cpp && !options.rewrite_cpp_sources) {
      plan.warnings.push_back(
          std::format("{} has {} reference(s) to update manually (e.g. {})",
                      rel_after, rw.replacement_count,
                      rw.samples.empty() ? "res://..." : rw.samples.front()));
      continue;
    }

    plan.file_rewrites.push_back(PlannedFileRewrite{
        .path_before = rel_before,
        .path_after = rel_after,
        .replacement_count = rw.replacement_count,
        .is_cpp_source = is_cpp,
        .sample_changes = std::move(rw.samples),
    });

    if (pending_out != nullptr) {
      std::error_code perm_ec;
      const fs::file_status fst = fs::symlink_status(file, perm_ec);
      pending_out->push_back(PendingFileWrite{
          .rel_after = fs::path(rel_after),
          .original_bytes = std::move(*text),
          .new_bytes = std::move(rw.new_content),
          .orig_perms = perm_ec ? fs::perms::none : fst.permissions(),
          .has_orig_perms = !perm_ec,
          .replacement_count = rw.replacement_count,
      });
    }
  }

  return plan;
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
  return PlanProjectMigrationInternal(mproj_file, options, nullptr);
}

ProjectMigrationResult ApplyProjectMigration(
    const fs::path& mproj_file, const ProjectMigrationOptions& options) {
  ProjectMigrationResult result;
  std::vector<PendingFileWrite> pending_writes;
  ProjectMigrationPlan plan =
      PlanProjectMigrationInternal(mproj_file, options, &pending_writes);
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

  const fs::path root = plan.project_root;

  // 1. Optional backup before mutating anything.
  if (options.create_backup || !options.backup_dir.empty()) {
    fs::path backup_dest = options.backup_dir;
    if (backup_dest.empty()) {
      std::string cache_err;
      const fs::path cache = os::EnsureProjectCacheDir(root, &cache_err);
      if (cache.empty()) {
        result.error = "Could not create backup folder: " + cache_err;
        return result;
      }
      const fs::path backups_root =
          os::EnsureProjectCacheSubdir(cache, "backups", &cache_err);
      if (backups_root.empty()) {
        result.error = "Could not create backup folder: " + cache_err;
        return result;
      }
      backup_dest =
          backups_root / std::format("layout-v{}-to-v{}-{}", plan.from_version,
                                     plan.to_version, CurrentTimestampSlug());
      int attempt = 0;
      std::error_code ec;
      while (true) {
        ec.clear();
        const fs::file_status st = fs::symlink_status(backup_dest, ec);
        if (ec == std::errc::no_such_file_or_directory ||
            (!ec && st.type() == fs::file_type::not_found)) {
          break;
        }
        if (ec) {
          result.error = "Could not inspect backup folder: " + ec.message();
          return result;
        }
        ++attempt;
        backup_dest =
            backups_root / std::format("layout-v{}-to-v{}-{}-{}",
                                       plan.from_version, plan.to_version,
                                       CurrentTimestampSlug(), attempt);
      }
    }
    std::unordered_set<std::string> rewritten_rel_paths;
    rewritten_rel_paths.reserve(plan.file_rewrites.size());
    for (const PlannedFileRewrite& item : plan.file_rewrites) {
      rewritten_rel_paths.insert(item.path_before);
    }
    int skipped_large = 0;
    std::string backup_err;
    if (!CreateProjectBackup(root, backup_dest, rewritten_rel_paths,
                             &skipped_large, &backup_err)) {
      result.error = "Backup failed: " + backup_err;
      return result;
    }
    if (skipped_large > 0) {
      result.warnings.push_back(std::format(
          "Skipped {} unchanged binary file(s) larger than 1 MB in backup "
          "(migration does not modify their contents).",
          skipped_large));
    }
    result.backup_path = backup_dest;
  }

  // Track actions for rollback.
  std::vector<fs::path> created_dirs;
  std::vector<PlannedFolderMove> executed_moves;
  std::vector<const PendingFileWrite*> written_files;

  auto rollback = [&]() {
    bool all_ok = true;
    std::vector<std::string> rollback_errors;
    for (auto it = written_files.rbegin(); it != written_files.rend(); ++it) {
      const fs::path target = root / (*it)->rel_after;
      auto current = os::ReadText(target);
      std::error_code perm_ec;
      const fs::file_status cur_st = fs::symlink_status(target, perm_ec);
      const bool perms_match =
          !(*it)->has_orig_perms ||
          (!perm_ec && cur_st.permissions() == (*it)->orig_perms);
      if (current && *current == (*it)->original_bytes && perms_match) {
        continue;
      }
      std::string werr;
      if (!WriteFileAtomicPreservingMode(target, (*it)->original_bytes,
                                         (*it)->orig_perms,
                                         (*it)->has_orig_perms, &werr)) {
        all_ok = false;
        rollback_errors.push_back(
            "restore " + (*it)->rel_after.generic_string() + ": " + werr);
      }
    }
    for (auto it = executed_moves.rbegin(); it != executed_moves.rend(); ++it) {
      std::string rerr;
      if (!RenameSafe(root / fs::path(it->to_rel),
                      root / fs::path(it->from_rel), it->case_only, &rerr)) {
        all_ok = false;
        rollback_errors.push_back("revert move " + it->to_rel + " -> " +
                                  it->from_rel + ": " + rerr);
      }
    }
    for (auto it = created_dirs.rbegin(); it != created_dirs.rend(); ++it) {
      std::error_code ec;
      if (fs::is_directory(*it, ec) && !ec) {
        const bool empty = fs::is_empty(*it, ec);
        if (!ec && empty) {
          fs::remove(*it, ec);
          if (ec) {
            all_ok = false;
            rollback_errors.push_back("remove created dir " + it->string() +
                                      ": " + ec.message());
          }
        }
      }
    }
    result.rolled_back = all_ok;
    if (!all_ok) {
      std::ostringstream rs;
      rs << result.error << " (rollback incomplete: ";
      for (size_t i = 0; i < rollback_errors.size(); ++i) {
        if (i > 0) rs << "; ";
        rs << rollback_errors[i];
      }
      rs << ")";
      result.error = rs.str();
    }
  };

  // 2. Execute folder moves in order.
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

  // 3. Write all rewritten files in their post-move locations, preserving
  // original permissions (including read-only Git LFS lockable assets).
  for (const PendingFileWrite& write : pending_writes) {
    const fs::path target = root / write.rel_after;
    written_files.push_back(&write);
    std::string write_err;
    if (!WriteFileAtomicPreservingMode(target, write.new_bytes,
                                       write.orig_perms, write.has_orig_perms,
                                       &write_err)) {
      result.error = write_err;
      rollback();
      return result;
    }
    result.references_updated += write.replacement_count;
  }

  // 4. Clear stale generated build/cmake/systems caches under .mercury/ so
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
