// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc/tools/package.h"

#include <wx/app.h>
#include <wx/timer.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "console.h"
#include "editor_scene.h"
#include "project/project.h"
#include "release_build.h"
#include "rpc/tool_registry.h"

namespace Mercury::rpc {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr auto kPackageDeadline = std::chrono::seconds(600);
constexpr auto kPollInterval = std::chrono::milliseconds(50);
constexpr size_t kLogTailLines = 80;

ToolResult Error(const std::string& message,
                 const std::string& suggestion = {}) {
  json body{{"error", message}};
  if (!suggestion.empty()) body["suggestion"] = suggestion;
  return ToolResult{false, std::move(body), {}};
}

bool OptionalString(const json& args, const char* key, std::string* out,
                    std::string* error) {
  if (!args.contains(key) || args[key].is_null()) return true;
  if (!args[key].is_string()) {
    *error = std::string("\"") + key + "\" must be a string";
    return false;
  }
  *out = args[key].get<std::string>();
  return true;
}

bool OptionalBool(const json& args, const char* key, bool* out,
                  std::string* error) {
  if (!args.contains(key) || args[key].is_null()) return true;
  if (!args[key].is_boolean()) {
    *error = std::string("\"") + key + "\" must be a boolean";
    return false;
  }
  *out = args[key].get<bool>();
  return true;
}

bool ParseTarget(const json& args, ReleaseBuild::Target* out,
                 std::string* error) {
  if (!args.contains("target") || args["target"].is_null()) {
    *out = ReleaseBuild::DefaultHostTarget();
    return true;
  }
  if (!args["target"].is_string()) {
    *error = "\"target\" must be one of macos, player, linux, web";
    return false;
  }
  const std::string t = args["target"].get<std::string>();
  if (t == "macos" || t == "player") {
    *out = ReleaseBuild::Target::kMacOS;
    return true;
  }
  if (t == "linux") {
    *out = ReleaseBuild::Target::kLinux;
    return true;
  }
  if (t == "web") {
    *out = ReleaseBuild::Target::kWeb;
    return true;
  }
  *error =
      "unknown package target \"" + t + "\" (expected macos, linux, or web)";
  return false;
}

bool ResolveOutputInsideProject(const Project& project,
                                ReleaseBuild::Target target,
                                const std::string& requested, fs::path* out,
                                std::string* error) {
  std::error_code ec;
  const fs::path real_root = fs::weakly_canonical(project.GetRoot(), ec);
  if (ec || real_root.empty()) {
    *error = "could not resolve project root";
    return false;
  }

  fs::path candidate;
  if (requested.empty()) {
    candidate = real_root / ReleaseBuild::DefaultOutput(project, target);
  } else if (requested.rfind("res://", 0) == 0) {
    candidate = project.Resolve(requested);
    if (candidate.empty()) {
      *error = "output path escapes project root";
      return false;
    }
  } else {
    fs::path p(requested);
    if (p.is_relative()) {
      candidate = real_root / p;
    } else {
      candidate = p;
    }
  }

  const fs::path abs_out = fs::weakly_canonical(candidate, ec);
  if (ec) {
    *error = "invalid output path: " + ec.message();
    return false;
  }
  const fs::path rel = abs_out.lexically_relative(real_root);
  if (rel.empty() || rel == "." || *rel.begin() == "..") {
    *error = "output folder must be a subdirectory inside the project root";
    return false;
  }
  *out = abs_out;
  return true;
}

class PackagePollTimer : public wxTimer {
 public:
  void Notify() override { TickPackageProject(); }
};

struct PackageJob {
  EditorScene* scene = nullptr;
  std::weak_ptr<const void> lifetime;
  ToolDone done;
  uint64_t console_cursor = 0;
  std::string target_slug;
  fs::path output_dir;
  std::chrono::steady_clock::time_point deadline;
  std::unique_ptr<PackagePollTimer> timer;
};

std::unique_ptr<PackageJob>& ActiveJob() {
  static std::unique_ptr<PackageJob> job;
  return job;
}

std::vector<std::string> BuildLogSince(Console& console, uint64_t cursor) {
  const Console::Page page = console.ReadFrom(
      cursor, Console::Level::kInfo, std::numeric_limits<size_t>::max());
  std::vector<std::string> lines;
  lines.reserve(page.entries.size());
  for (const Console::Entry& entry : page.entries) {
    if (entry.line.source == Console::Source::kBuild ||
        entry.line.source == Console::Source::kEditor) {
      lines.push_back(entry.line.text);
    }
  }
  return lines;
}

void StopPolling(PackageJob& job) {
  if (!job.timer) return;
  job.timer->Stop();
  if (wxTheApp) {
    wxTheApp->CallAfter(
        [timer = std::shared_ptr<PackagePollTimer>(std::move(job.timer))] {});
  }
}

void FinishJob(std::unique_ptr<PackageJob> job,
               const std::string& forced_error) {
  const std::shared_ptr<const void> token = job->lifetime.lock();
  if (!token) {
    StopPolling(*job);
    json result = {{"ok", false},
                   {"message", "editor shutting down"},
                   {"error", "editor shutting down"},
                   {"log_tail", json::array()}};
    ToolDone done = std::move(job->done);
    done(ToolResult{false, std::move(result), {}});
    return;
  }

  EditorScene& scene = *job->scene;
  const std::vector<std::string> lines =
      BuildLogSince(scene.ConsoleRef(), job->console_cursor);

  const bool ok =
      forced_error.empty() && scene.ReleaseRef().LastBuildSucceeded();
  std::string message = forced_error;
  if (message.empty()) {
    message = ok ? ("Packaged " + job->target_slug + " build to " +
                    job->output_dir.string())
                 : (scene.ReleaseRef().LastError().empty()
                        ? "packaging failed"
                        : scene.ReleaseRef().LastError());
  }

  const size_t first_tail =
      lines.size() > kLogTailLines ? lines.size() - kLogTailLines : 0;
  json log_tail = json::array();
  for (size_t i = first_tail; i < lines.size(); ++i) {
    log_tail.push_back(lines[i]);
  }

  json result = {{"ok", ok},
                 {"target", job->target_slug},
                 {"output", job->output_dir.string()},
                 {"message", message},
                 {"log_tail", std::move(log_tail)}};
  if (!ok) result["error"] = message;

  StopPolling(*job);
  ToolDone done = std::move(job->done);
  done(ToolResult{ok, std::move(result), {}});
}

void PackageProjectTool(EditorScene& scene, const json& args, ToolDone done) {
  auto project = scene.GetProject();
  if (!project) {
    done(Error("no project is open"));
    return;
  }
  if (ActiveJob() || scene.ReleaseRef().IsBusy()) {
    done(Error("a package_project build is already running"));
    return;
  }

  std::string err;
  ReleaseBuild::Target target = ReleaseBuild::DefaultHostTarget();
  if (!ParseTarget(args, &target, &err)) {
    done(Error(err));
    return;
  }

  std::string requested_output;
  if (!OptionalString(args, "output", &requested_output, &err)) {
    done(Error(err));
    return;
  }
  fs::path output_dir;
  if (!ResolveOutputInsideProject(*project, target, requested_output,
                                  &output_dir, &err)) {
    done(Error(err));
    return;
  }

  int64_t pack_size_mb = scene.Settings().pack_size_mb;
  if (args.contains("pack_size_mb") && !args["pack_size_mb"].is_null()) {
    if (!args["pack_size_mb"].is_number_integer()) {
      done(Error("\"pack_size_mb\" must be a non-negative integer"));
      return;
    }
    pack_size_mb = args["pack_size_mb"].get<int64_t>();
    if (pack_size_mb < 0) {
      done(Error("\"pack_size_mb\" must be a non-negative integer"));
      return;
    }
  }

  ReleaseBuild::Options opts;
  opts.target = target;
  opts.max_archive_bytes = static_cast<uint64_t>(pack_size_mb) << 20;
  std::string compression = scene.Settings().pack_compression;
  if (!OptionalString(args, "compression", &compression, &err)) {
    done(Error(err));
    return;
  }
  if (compression != "none" && compression != "fast" &&
      compression != "balanced" && compression != "max") {
    done(
        Error("\"compression\" must be \"none\", \"fast\", \"balanced\", or "
              "\"max\""));
    return;
  }
  opts.compression = EditorScene::PackCompressionFromName(compression);
  opts.pack_all_files = scene.Settings().pack_all_files;
  if (!OptionalBool(args, "pack_all_files", &opts.pack_all_files, &err)) {
    done(Error(err));
    return;
  }
  if (!OptionalBool(args, "zip", &opts.create_archive, &err)) {
    done(Error(err));
    return;
  }
  if (!OptionalBool(args, "create_archive", &opts.create_archive, &err)) {
    done(Error(err));
    return;
  }

  ReleaseBuild::PackageMetadata overrides;
  if (!OptionalString(args, "display_name", &overrides.title, &err) ||
      !OptionalString(args, "publisher", &overrides.publisher, &err) ||
      !OptionalString(args, "bundle_id", &overrides.bundle_id, &err) ||
      !OptionalString(args, "version", &overrides.version, &err) ||
      !OptionalString(args, "description", &overrides.description, &err) ||
      !OptionalString(args, "icon", &overrides.icon_path, &err) ||
      !OptionalString(args, "name", &opts.macos.bundle_name, &err) ||
      !OptionalString(args, "min_macos", &opts.macos.min_macos, &err) ||
      !OptionalString(args, "identity", &opts.macos.identity, &err) ||
      !OptionalBool(args, "no_sign", &opts.macos.no_sign, &err) ||
      !OptionalBool(args, "verbose", &opts.macos.verbose, &err)) {
    done(Error(err));
    return;
  }
  if (overrides.title.empty() && !opts.macos.bundle_name.empty()) {
    overrides.title = opts.macos.bundle_name;
  }
  opts.metadata = ReleaseBuild::ResolveMetadata(*project, overrides);

  auto job = std::make_unique<PackageJob>();
  job->scene = &scene;
  job->lifetime = scene.LifetimeToken();
  job->done = std::move(done);
  job->console_cursor = scene.ConsoleRef().LatestCursor();
  job->target_slug = std::string(ReleaseBuild::TargetSlug(target));
  job->output_dir = output_dir;
  job->deadline = std::chrono::steady_clock::now() + kPackageDeadline;

  scene.ReleaseRef().Start(*project, output_dir, opts);
  if (!scene.ReleaseRef().IsBusy()) {
    FinishJob(std::move(job), {});
    return;
  }

  if (wxTheApp) {
    job->timer = std::make_unique<PackagePollTimer>();
    job->timer->Start(static_cast<int>(kPollInterval.count()));
  }
  ActiveJob() = std::move(job);
}

}  // namespace

void TickPackageProject() {
  std::unique_ptr<PackageJob>& job = ActiveJob();
  if (!job) return;
  const std::shared_ptr<const void> token = job->lifetime.lock();
  if (!token) {
    FinishJob(std::move(job), "editor shutting down");
    return;
  }
  job->scene->ReleaseRef().Update();
  if (!job->scene->ReleaseRef().IsBusy()) {
    FinishJob(std::move(job), {});
    return;
  }
  if (std::chrono::steady_clock::now() >= job->deadline) {
    job->scene->ReleaseRef().Cancel();
    FinishJob(std::move(job), "package_project timed out after 600s");
  }
}

MERCURY_RPC_TOOL_ASYNC("package_project", kExec, &PackageProjectTool);

}  // namespace Mercury::rpc
