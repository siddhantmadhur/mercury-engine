// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * activity_journal.h
 *
 * In-memory and JSONL (.mercury/agent-activity.jsonl) activity journal for
 * editor agent RPC calls and manual human edits.
 *
 * Kept plain C++ (no nlohmann/json in this header) because editor_scene.h is
 * installed in the SDK.
 */
#ifndef MERCURY_EDITOR_RPC_ACTIVITY_JOURNAL_H
#define MERCURY_EDITOR_RPC_ACTIVITY_JOURNAL_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace Mercury::rpc {

struct ActivityEntry {
  uint64_t seq = 0;
  std::string time;          // ISO-8601 UTC timestamp
  std::string client;        // "human" or x-mercury-client label
  std::string tool;          // RPC tool name or "scene_edit"
  std::string args_summary;  // compact summary of arguments
  bool ok = true;
  bool mutating = false;
  size_t undo_depth_before = 0;
  size_t undo_depth_after = 0;
};

class ActivityJournal {
 public:
  static constexpr size_t kMaxInMemoryEntries = 1000;

  ActivityJournal() = default;

  // Sets the project root where `.mercury/agent-activity.jsonl` is appended.
  // Pass an empty path when no project is open.
  void SetProjectRoot(std::filesystem::path project_root);
  std::filesystem::path LogPath() const;

  // Records one entry in memory and appends it as a JSONL line if a project is
  // open. Returns the assigned monotonic sequence number.
  uint64_t Record(ActivityEntry entry);

  // Clears the in-memory list (does not truncate the on-disk JSONL file).
  void Clear();

  std::vector<ActivityEntry> Entries(size_t limit = 0) const;
  uint64_t Revision() const;
  // Incremented each time a non-human mutating entry is recorded, so the GPUI
  // Agent Activity tab can show an unread badge without stealing focus.
  uint64_t AgentEditCount() const;

  // Produces a compact single-line summary of raw JSON tool arguments.
  static std::string SummarizeArgs(std::string_view tool,
                                   std::string_view args_json);

 private:
  mutable std::mutex mutex_;
  std::filesystem::path project_root_;
  std::vector<ActivityEntry> entries_;
  uint64_t next_seq_ = 1;
  uint64_t revision_ = 1;
  uint64_t agent_edit_count_ = 0;
};

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_ACTIVITY_JOURNAL_H
