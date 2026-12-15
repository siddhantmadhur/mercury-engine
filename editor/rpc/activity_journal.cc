// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc/activity_journal.h"

#include <chrono>
#include <format>
#include <fstream>
#include <system_error>

#include <nlohmann/json.hpp>

namespace Mercury::rpc {

namespace {

std::string IsoNowUtc() {
  const auto now = std::chrono::system_clock::now();
  const auto secs = std::chrono::floor<std::chrono::seconds>(now);
  return std::format("{:%Y-%m-%dT%H:%M:%SZ}", secs);
}

std::string TruncateSingleLine(std::string_view text, size_t max_chars) {
  std::string out;
  out.reserve(std::min(text.size(), max_chars + 3));
  bool prev_space = false;
  for (char c : text) {
    if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    if (c == ' ') {
      if (prev_space || out.empty()) continue;
      prev_space = true;
    } else {
      prev_space = false;
    }
    if (out.size() >= max_chars) {
      out += "...";
      break;
    }
    out.push_back(c);
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

}  // namespace

void ActivityJournal::SetProjectRoot(std::filesystem::path project_root) {
  std::lock_guard<std::mutex> lock(mutex_);
  project_root_ = std::move(project_root);
}

std::filesystem::path ActivityJournal::LogPath() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (project_root_.empty()) return {};
  return project_root_ / ".mercury" / "agent-activity.jsonl";
}

uint64_t ActivityJournal::Record(ActivityEntry entry) {
  if (entry.time.empty()) entry.time = IsoNowUtc();
  if (entry.client.empty()) entry.client = "unknown";

  std::filesystem::path log_path;
  uint64_t assigned_seq = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    assigned_seq = next_seq_++;
    entry.seq = assigned_seq;
    entries_.push_back(entry);
    if (entries_.size() > kMaxInMemoryEntries) {
      entries_.erase(entries_.begin());
    }
    ++revision_;
    if (entry.mutating && entry.client != "human") {
      ++agent_edit_count_;
    }
    if (!project_root_.empty()) {
      log_path = project_root_ / ".mercury" / "agent-activity.jsonl";
    }
  }

  if (!log_path.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(log_path.parent_path(), ec);
    if (!ec) {
      nlohmann::json row{
          {"seq", entry.seq},
          {"time", entry.time},
          {"client", entry.client},
          {"tool", entry.tool},
          {"args", entry.args_summary},
          {"ok", entry.ok},
          {"mutating", entry.mutating},
          {"undo_depth_before", entry.undo_depth_before},
          {"undo_depth_after", entry.undo_depth_after},
      };
      std::ofstream out(log_path, std::ios::app);
      if (out.is_open()) {
        out << row.dump(-1, ' ', false,
                        nlohmann::json::error_handler_t::replace)
            << '\n';
      }
    }
  }
  return assigned_seq;
}

void ActivityJournal::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();
  ++revision_;
}

std::vector<ActivityEntry> ActivityJournal::Entries(size_t limit) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (limit == 0 || limit >= entries_.size()) {
    return entries_;
  }
  return std::vector<ActivityEntry>(
      entries_.end() - static_cast<ptrdiff_t>(limit), entries_.end());
}

uint64_t ActivityJournal::Revision() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return revision_;
}

uint64_t ActivityJournal::AgentEditCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return agent_edit_count_;
}

std::string ActivityJournal::SummarizeArgs(std::string_view tool,
                                           std::string_view args_json) {
  if (args_json.empty()) return {};
  nlohmann::json parsed;
  try {
    parsed = nlohmann::json::parse(args_json);
  } catch (...) {
    return TruncateSingleLine(args_json, 140);
  }
  if (!parsed.is_object() || parsed.empty()) return {};

  if (tool == "apply_scene_operations" && parsed.contains("operations") &&
      parsed["operations"].is_array()) {
    const auto& ops = parsed["operations"];
    std::string summary =
        std::to_string(ops.size()) + (ops.size() == 1 ? " op" : " ops");
    if (parsed.value("dry_run", false)) summary += " (dry_run)";
    if (!ops.empty()) {
      summary += ": ";
      const size_t show = std::min<size_t>(ops.size(), 4);
      for (size_t i = 0; i < show; ++i) {
        if (i > 0) summary += ", ";
        if (ops[i].is_object() && ops[i].contains("op") &&
            ops[i]["op"].is_string()) {
          summary += ops[i]["op"].get<std::string>();
        } else {
          summary += "?";
        }
      }
      if (ops.size() > show) summary += ", ...";
    }
    return TruncateSingleLine(summary, 140);
  }

  return TruncateSingleLine(
      parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
      140);
}

}  // namespace Mercury::rpc
