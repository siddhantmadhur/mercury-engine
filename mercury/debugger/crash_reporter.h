// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * crash_reporter.h
 *
 * Cross-platform crash handler (POSIX signals + std::set_terminate / Windows
 * SEH) that captures a stack trace, active Mercury::Profiler scope breadcrumb,
 * open project/map context, and recent log lines into persistent crash report
 * files under <config>/mercury/crashes/.
 */
#ifndef MERCURY_DEBUGGER_CRASH_REPORTER_H
#define MERCURY_DEBUGGER_CRASH_REPORTER_H

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Mercury::CrashReporter {

struct ReportInfo {
  std::string filename;
  std::filesystem::path path;
  std::string timestamp;
  std::string reason;
  std::string full_text;
  bool unread = false;
};

// Installs signal handlers (SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL) with an
// alternate signal stack and std::set_terminate. Safe to call once at startup.
void Install(std::string_view app_name, std::string_view version);

// Updates pre-allocated crash context strings (safe to call from main thread).
void SetContext(std::string_view project_name, std::string_view map_path);

// Appends a short breadcrumb (e.g. console warning/error or major action) into
// the fixed-size ring buffer included in crash reports.
void RecordBreadcrumb(std::string_view message);

// Writes a structured crash report immediately (used by the terminate hook,
// manual diagnostics, and unit tests) and returns the written file path.
std::filesystem::path WriteReport(std::string_view reason,
                                  std::string_view detail = {});

// Directory where crash reports are stored (~/.config/mercury/crashes or
// $XDG_CONFIG_HOME/mercury/crashes).
std::filesystem::path CrashDirectory();

// Lists stored crash reports, newest first.
std::vector<ReportInfo> ListReports(size_t max_count = 30);

// True if at least one crash report is newer than the last MarkAllRead() call.
bool HasUnreadReports();

// Marks all currently stored reports as seen so the startup prompt is not
// repeated for old crashes.
void MarkAllRead();

// Removes all stored crash report files.
void ClearReports();

}  // namespace Mercury::CrashReporter

#endif  // MERCURY_DEBUGGER_CRASH_REPORTER_H
