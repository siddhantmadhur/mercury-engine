// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "release_build.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "cmake_build.h"
#include "mercury/rpc/libmercury_rpc.h"
#include "os/filesystem.h"
#include "pack/mpack.h"
#include "pack_dependencies.h"
#include "play_session.h"
#include "project_scaffold.h"

namespace Mercury {

namespace fs = std::filesystem;

namespace {

// Source code and editor files stay out of game.mpack.
bool IsSourceFile(const fs::path& path) {
  std::string ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  for (const char* skip :
       {".cc", ".cpp", ".cxx", ".c", ".h", ".hh", ".hpp", ".tmp", ".bzl"}) {
    if (ext == skip) return true;
  }
  return false;
}

bool IsSkippedAtRoot(const std::string& name) {
  return name == "CMakeLists.txt" || name == "CMakePresets.json" ||
         name == "CMakeUserPresets.json" || name == "CMakeCache.txt" ||
         name == "CMakeFiles" || name == "Cargo.toml" || name == "Cargo.lock" ||
         name == "build" || name == "target" ||
         name == "compile_commands.json" || name == "imgui.ini" ||
         name == "tests" || name == "system" || name == "Tests" ||
         name == "Extensions" || name.starts_with("cmake-build") ||
         name == "Builds";
}

std::string FormatBytes(uintmax_t bytes) {
  if (bytes < 1024) return std::format("{} B", bytes);
  if (bytes < 1024 * 1024) return std::format("{:.1f} KB", bytes / 1024.0);
  if (bytes < 1024ull * 1024 * 1024) {
    return std::format("{:.1f} MB", bytes / (1024.0 * 1024.0));
  }
  return std::format("{:.2f} GB", bytes / (1024.0 * 1024.0 * 1024.0));
}

// Total size of <dir>/<base>.mpack and its _NNN archives, and how many there
// are.
std::pair<uintmax_t, int> ArchiveSizes(const fs::path& dir,
                                       std::string_view base) {
  uintmax_t total = 0;
  int count = 0;
  std::error_code ec;
  for (;; count++) {
    const auto size = fs::file_size(mpack::ArchivePath(dir, base, count), ec);
    if (ec) break;
    total += size;
  }
  return {total, count};
}

std::string Trim(std::string text) {
  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  text.erase(text.begin(), std::find_if(text.begin(), text.end(), not_space));
  text.erase(std::find_if(text.rbegin(), text.rend(), not_space).base(),
             text.end());
  return text;
}

bool RunSync(const std::vector<std::string>& args, const fs::path& working_dir,
             std::vector<std::string>& log, std::string& error) {
  os::Process proc;
  if (!proc.Start(args, working_dir, &error)) return false;
  while (proc.IsRunning()) {
    for (auto& line : proc.TakeOutput()) log.push_back(std::move(line));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  for (auto& line : proc.TakeOutput()) log.push_back(std::move(line));
  const int code = proc.GetExitCode().value_or(-1);
  if (code != 0) {
    error = args.front() + " exited with code " + std::to_string(code);
    return false;
  }
  return true;
}

std::string ReplacePlaceholders(
    std::string_view text,
    const std::vector<std::pair<std::string_view, std::string>>& replacements) {
  std::string out;
  out.reserve(text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t best_pos = std::string_view::npos;
    size_t best_idx = 0;
    for (size_t i = 0; i < replacements.size(); ++i) {
      if (replacements[i].first.empty()) continue;
      const size_t found = text.find(replacements[i].first, pos);
      if (found != std::string_view::npos &&
          (best_pos == std::string_view::npos || found < best_pos)) {
        best_pos = found;
        best_idx = i;
      }
    }
    if (best_pos == std::string_view::npos) {
      out.append(text.substr(pos));
      break;
    }
    out.append(text.substr(pos, best_pos - pos));
    out.append(replacements[best_idx].second);
    pos = best_pos + replacements[best_idx].first.size();
  }
  return out;
}

// Escapes characters that could break out of an inline HTML <script> block
// (e.g., "</script>", HTML comments, or U+2028/U+2029 JS line terminators).
std::string EscapeForHtmlScript(std::string_view js_or_json) {
  std::string out;
  out.reserve(js_or_json.size());
  for (size_t i = 0; i < js_or_json.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(js_or_json[i]);
    if (c == '<') {
      out += "\\u003c";
    } else if (c == '>') {
      out += "\\u003e";
    } else if (c == '&') {
      out += "\\u0026";
    } else if (c == 0xE2 && i + 2 < js_or_json.size() &&
               static_cast<unsigned char>(js_or_json[i + 1]) == 0x80 &&
               (static_cast<unsigned char>(js_or_json[i + 2]) == 0xA8 ||
                static_cast<unsigned char>(js_or_json[i + 2]) == 0xA9)) {
      out += (static_cast<unsigned char>(js_or_json[i + 2]) == 0xA8)
                 ? "\\u2028"
                 : "\\u2029";
      i += 2;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

std::string StripControlChars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text) {
    if (c >= 0x20 && c != 0x7F) out.push_back(static_cast<char>(c));
  }
  return out;
}

std::string EscapeHtml(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&#39;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::string EscapeJson(std::string_view text) {
  const std::string dumped =
      nlohmann::json(std::string(text))
          .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (dumped.size() >= 2 && dumped.front() == '"' && dumped.back() == '"') {
    return dumped.substr(1, dumped.size() - 2);
  }
  return dumped;
}

std::string TruncateUtf8(std::string_view text, size_t max_bytes) {
  if (text.size() <= max_bytes) return std::string(text);
  size_t len = max_bytes;
  while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80) {
    --len;
  }
  return std::string(text.substr(0, len));
}

std::string EscapeJsSingleQuote(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (c == '\\') {
      out += "\\\\";
    } else if (c == '\'') {
      out += "\\'";
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string JsonStringArray(const std::vector<std::string>& items) {
  return nlohmann::json(items).dump(-1, ' ', false,
                                    nlohmann::json::error_handler_t::replace);
}

std::string BuildPackMetadataJson(const fs::path& output_dir,
                                  const std::vector<std::string>& pack_files) {
  nlohmann::ordered_json out = nlohmann::ordered_json::object();
  std::error_code ec;
  char buf[65536];
  for (const std::string& name : pack_files) {
    uint64_t size = 0;
    std::string hash_hex;
    const fs::path file_path = output_dir / name;
    if (fs::is_regular_file(file_path, ec)) {
      std::ifstream in(file_path, std::ios::binary);
      if (in) {
        uint64_t fnv = 14695981039346656037ULL;
        constexpr uint64_t kFnvPrime = 1099511628211ULL;
        while (in) {
          in.read(buf, sizeof(buf));
          const std::streamsize count = in.gcount();
          if (count <= 0) break;
          size += static_cast<uint64_t>(count);
          for (std::streamsize i = 0; i < count; ++i) {
            fnv ^= static_cast<unsigned char>(buf[i]);
            fnv *= kFnvPrime;
          }
        }
        hash_hex = std::format("{:016x}", fnv);
      }
    }
    nlohmann::ordered_json entry;
    entry["size"] = size;
    entry["hash"] = hash_hex;
    out[name] = std::move(entry);
  }
  return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool ReadTextFile(const fs::path& path, std::string& content,
                  std::string* error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (error) *error = "could not read " + path.string();
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  content = ss.str();
  return true;
}

bool LowerExtEquals(const fs::path& path, std::string_view ext) {
  std::string actual = path.extension().string();
  std::transform(actual.begin(), actual.end(), actual.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return actual == ext;
}

bool ConvertIconToPng(const fs::path& icon_source, const fs::path& dest_png,
                      std::vector<std::string>& log, std::string* error) {
  std::error_code ec;
  if (icon_source.empty() || !fs::is_regular_file(icon_source, ec)) {
    return false;
  }
  if (LowerExtEquals(icon_source, ".png")) {
    if (!os::CopyFileAtomic(icon_source, dest_png, ec)) {
      if (error) *error = "could not copy icon: " + ec.message();
      return false;
    }
    return true;
  }
#if defined(__APPLE__)
  // Stage to a sibling temp file and rename so sips never follows a symlink
  // planted at dest_png.
  const fs::path tmp_png =
      dest_png.parent_path() / (dest_png.filename().string() + ".sips.tmp.png");
  fs::remove(tmp_png, ec);
  std::string run_err;
  if (RunSync({"/usr/bin/sips", "-s", "format", "png", icon_source.string(),
               "--out", tmp_png.string()},
              dest_png.parent_path(), log, run_err) &&
      fs::is_regular_file(tmp_png, ec)) {
    fs::rename(tmp_png, dest_png, ec);
    if (!ec) return true;
    fs::remove(tmp_png, ec);
  }
#endif
  return false;
}

std::vector<std::string> CollectPackNames(const fs::path& dir) {
  std::vector<std::string> names;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const auto ext = entry.path().extension();
    if (ext == mpack::kExtension || ext == mpack::kIndexExtension) {
      names.push_back(entry.path().filename().string());
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

fs::path WebEnginePlayerBuildDir(const fs::path& source_dir) {
  if (source_dir.empty()) return {};
  return source_dir / "build" / "web-release";
}

}  // namespace

ReleaseBuild::~ReleaseBuild() {
  if (pack_progress_) {
    pack_progress_->cancel.store(true, std::memory_order_relaxed);
  }
  if (packing_.valid()) packing_.wait();
}

ReleaseBuild::Target ReleaseBuild::DefaultHostTarget() {
#if defined(__APPLE__)
  return Target::kMacOS;
#else
  return Target::kLinux;
#endif
}

std::string_view ReleaseBuild::TargetSlug(Target target) {
  switch (target) {
    case Target::kMacOS:
      return "macos";
    case Target::kLinux:
      return "linux";
    case Target::kWeb:
      return "web";
  }
  return "web";
}

std::string_view ReleaseBuild::TargetLabel(Target target) {
  switch (target) {
    case Target::kMacOS:
      return "macOS";
    case Target::kLinux:
      return "Linux";
    case Target::kWeb:
      return "Web (WebAssembly)";
  }
  return "Web (WebAssembly)";
}

std::string ReleaseBuild::DefaultOutput(const Project& project, Target target) {
  return "Builds/" + project.GetName() + "-" + std::string(TargetSlug(target));
}

std::string ReleaseBuild::Slugify(std::string_view text) {
  std::string out;
  bool last_dash = true;
  for (unsigned char c : text) {
    if (std::isalnum(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
      last_dash = false;
    } else if (!last_dash) {
      out.push_back('-');
      last_dash = true;
    }
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  return out.empty() ? "game" : out;
}

bool ReleaseBuild::ShouldBuildBeforePacking(bool native, bool from_bundle,
                                            bool has_checkout) {
  return native || (!from_bundle && has_checkout);
}

std::string ReleaseBuild::SanitizeBundleName(std::string_view text) {
  std::string clean;
  for (unsigned char c : text) {
    if (c < 0x20 || c == '/' || c == '\\' || c == ':') {
      clean.push_back('-');
    } else {
      clean.push_back(static_cast<char>(c));
    }
  }
  clean = Trim(clean);
  while (!clean.empty() && (clean.front() == '.' || clean.front() == '-')) {
    clean.erase(clean.begin());
  }
  return clean.empty() ? "Game" : clean;
}

ReleaseBuild::PackageMetadata ReleaseBuild::ResolveMetadata(
    const Project& project, const PackageMetadata& overrides) {
  PackageMetadata meta;
  meta.title =
      !overrides.title.empty() ? overrides.title : project.GetPackageTitle();
  if (meta.title.empty()) meta.title = project.GetName();
  meta.publisher = !overrides.publisher.empty() ? overrides.publisher
                                                : project.GetPackagePublisher();
  meta.version = !overrides.version.empty() ? overrides.version
                                            : project.GetPackageVersion();
  if (meta.version.empty()) meta.version = "1.0.0";
  meta.bundle_id = !overrides.bundle_id.empty() ? overrides.bundle_id
                                                : project.GetPackageBundleId();
  if (meta.bundle_id.empty()) {
    meta.bundle_id = "com.mercury." + Slugify(meta.title);
  }
  meta.description = !overrides.description.empty()
                         ? overrides.description
                         : project.GetPackageDescription();
  const std::string raw_icon = !overrides.icon_path.empty()
                                   ? overrides.icon_path
                                   : project.GetPackageIcon();
  if (!raw_icon.empty()) {
    const fs::path resolved = project.Resolve(raw_icon);
    meta.icon_path = resolved.empty() ? raw_icon : resolved.string();
  }
  return meta;
}

bool ReleaseBuild::RenderWebPackage(const fs::path& template_dir,
                                    const fs::path& output_dir,
                                    const PackageMetadata& metadata,
                                    const std::string& js_filename,
                                    const std::string& wasm_filename,
                                    const std::vector<std::string>& pack_files,
                                    const fs::path& icon_source,
                                    std::string* error) {
  std::error_code ec;
  fs::create_directories(output_dir, ec);
  if (ec) {
    if (error) *error = "could not create " + output_dir.string();
    return false;
  }

  std::string html;
  if (!ReadTextFile(template_dir / "index.html.in", html, error)) return false;

  std::vector<std::string> dummy_log;
  const fs::path favicon = output_dir / "favicon.png";
  const bool has_icon =
      ConvertIconToPng(icon_source, favicon, dummy_log, error);
  const std::string title =
      metadata.title.empty() ? "Mercury Game" : metadata.title;

  const std::string cache_scope =
      metadata.bundle_id.empty() ? Slugify(title) : metadata.bundle_id;
  html = ReplacePlaceholders(
      html,
      {
          {"@TITLE@", EscapeHtml(title)},
          {"@PUBLISHER@", EscapeHtml(metadata.publisher)},
          {"@DESCRIPTION@", EscapeHtml(metadata.description)},
          {"@ICON_LINK@",
           has_icon ? R"(<link rel="icon" type="image/png" href="favicon.png">)"
                    : ""},
          {"@JS_FILE@", EscapeHtml(js_filename)},
          {"@WASM_FILE@",
           EscapeForHtmlScript(EscapeJsSingleQuote(wasm_filename))},
          {"@PACK_FILES@", EscapeForHtmlScript(JsonStringArray(pack_files))},
          {"@PACK_META@",
           EscapeForHtmlScript(BuildPackMetadataJson(output_dir, pack_files))},
          {"@CACHE_SCOPE@", EscapeForHtmlScript(EscapeJson(cache_scope))},
      });

  if (!os::WriteFileAtomic(output_dir / "index.html", html)) {
    if (error) *error = "could not write index.html";
    return false;
  }

  const fs::path manifest_in = template_dir / "manifest.webmanifest.in";
  if (fs::is_regular_file(manifest_in, ec)) {
    std::string manifest;
    if (!ReadTextFile(manifest_in, manifest, error)) return false;
    manifest = ReplacePlaceholders(
        manifest,
        {
            {"@TITLE_JSON@", EscapeJson(title)},
            {"@SHORT_NAME_JSON@", EscapeJson(TruncateUtf8(title, 24))},
            {"@DESCRIPTION_JSON@", EscapeJson(metadata.description)},
            {"@ICONS_JSON@",
             has_icon
                 ? R"([{"src": "favicon.png", "type": "image/png", "sizes": "any"}])"
                 : "[]"},
        });
    if (!os::WriteFileAtomic(output_dir / "manifest.webmanifest", manifest)) {
      if (error) *error = "could not write manifest.webmanifest";
      return false;
    }
  }
  return true;
}

bool ReleaseBuild::StageLinuxBundle(const fs::path& output_dir,
                                    const fs::path& executable_path,
                                    const PackageMetadata& metadata,
                                    const fs::path& icon_source,
                                    std::string* error) {
  std::error_code ec;
  fs::create_directories(output_dir, ec);
  if (ec) {
    if (error) *error = "could not create " + output_dir.string();
    return false;
  }
  const std::string title =
      metadata.title.empty() ? "Mercury Game" : metadata.title;
  const std::string slug = Slugify(title);
  const fs::path target_exe = output_dir / slug;
  if (!executable_path.empty() && fs::is_regular_file(executable_path, ec)) {
    const fs::file_status dst_st = fs::symlink_status(target_exe, ec);
    const bool dst_is_symlink = !ec &&
                                dst_st.type() != fs::file_type::not_found &&
                                fs::is_symlink(dst_st);
    ec.clear();
    if (dst_is_symlink || fs::weakly_canonical(executable_path, ec) !=
                              fs::weakly_canonical(target_exe, ec)) {
      if (!os::CopyFileAtomic(executable_path, target_exe, ec)) {
        if (error) {
          *error = "could not copy Linux executable: " + ec.message();
        }
        return false;
      }
    }
    fs::permissions(target_exe,
                    fs::perms::owner_all | fs::perms::group_read |
                        fs::perms::group_exec | fs::perms::others_read |
                        fs::perms::others_exec,
                    fs::perm_options::replace, ec);
  }

  std::vector<std::string> dummy_log;
  const bool has_icon =
      ConvertIconToPng(icon_source, output_dir / "icon.png", dummy_log, error);

  const std::string launch_script =
      "#!/usr/bin/env sh\n"
      "HERE=\"$(cd \"$(dirname \"$0\")\" && pwd)\"\n"
      "exec \"$HERE/" +
      slug + "\" \"$@\"\n";
  const fs::path launch_path = output_dir / "launch.sh";
  if (!os::WriteFileAtomic(launch_path, launch_script)) {
    if (error) *error = "could not write launch.sh";
    return false;
  }
  fs::permissions(launch_path,
                  fs::perms::owner_all | fs::perms::group_read |
                      fs::perms::group_exec | fs::perms::others_read |
                      fs::perms::others_exec,
                  fs::perm_options::replace, ec);

  std::string desktop =
      "[Desktop Entry]\n"
      "Type=Application\n"
      "Name=" +
      StripControlChars(title) + "\n";
  if (!metadata.description.empty()) {
    desktop += "Comment=" + StripControlChars(metadata.description) + "\n";
  }
  desktop += "Exec=launch.sh\n";
  if (has_icon) {
    desktop += "Icon=icon\n";
  }
  desktop += "Categories=Game;\nTerminal=false\n";
  if (!metadata.publisher.empty()) {
    desktop +=
        "X-Mercury-Publisher=" + StripControlChars(metadata.publisher) + "\n";
  }
  if (!metadata.version.empty()) {
    desktop +=
        "X-Mercury-Version=" + StripControlChars(metadata.version) + "\n";
  }
  if (!metadata.bundle_id.empty()) {
    desktop +=
        "X-Mercury-BundleId=" + StripControlChars(metadata.bundle_id) + "\n";
  }
  if (!os::WriteFileAtomic(output_dir / (slug + ".desktop"), desktop)) {
    if (error) *error = "could not write desktop entry";
    return false;
  }

  nlohmann::ordered_json meta_doc;
  meta_doc["title"] = title;
  meta_doc["publisher"] = metadata.publisher;
  meta_doc["version"] = metadata.version;
  meta_doc["bundle_id"] = metadata.bundle_id;
  meta_doc["description"] = metadata.description;
  meta_doc["target"] = "linux";
  meta_doc["executable"] = slug;
  const std::string meta_json =
      meta_doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) +
      "\n";
  if (!os::WriteFileAtomic(output_dir / "metadata.json", meta_json)) {
    if (error) *error = "could not write metadata.json";
    return false;
  }
  return true;
}

void ReleaseBuild::Start(const Project& project, const fs::path& output_dir,
                         uint64_t max_archive_bytes) {
  Options opts;
  opts.target = DefaultHostTarget();
  opts.max_archive_bytes = max_archive_bytes;
  opts.metadata = ResolveMetadata(project);
  Start(project, output_dir, opts);
}

void ReleaseBuild::Start(const Project& project, const fs::path& output_dir,
                         const Options& options) {
  if (IsBusy()) return;
  options_ = options;
  options_.metadata = ResolveMetadata(project, options.metadata);
  max_archive_bytes_ = options.max_archive_bytes;
  project_root_ = project.GetRoot();
  project_file_ = project.GetFile();
  project_name_ = project.GetName();
  build_target_ = project.GetBuildTarget();
  cmake_dir_.clear();
  build_dir_.clear();
  configuring_ = false;
  last_build_succeeded_ = false;
  last_error_.clear();
  trace_cancelled_ = false;
  trace_span_.reset();
  trace_tx_ = std::make_unique<Sentry::ScopedTransaction>(
      "editor.release.build", "build.release");
  trace_tx_->SetTag("target", TargetSlug(options_.target));
  trace_tx_->SetTag("native_cpp", build_target_.empty() ? "false" : "true");
  trace_tx_->SetData("pack_all_files", options_.pack_all_files);
  trace_tx_->SetData("create_archive", options_.create_archive);

#if !defined(__linux__)
  if (options_.target == Target::kLinux) {
    Finish(
        "Cross-building Linux binaries from this host is not supported. Build "
        "on Linux to compile the Linux player, or package for macOS or Web.",
        true);
    return;
  }
#endif
#if !defined(__APPLE__)
  if (options_.target == Target::kMacOS) {
    Finish(
        "Packaging macOS .app bundles requires macOS. Build on macOS or "
        "select Linux or Web.",
        true);
    return;
  }
#endif

  if (options_.target == Target::kWeb) {
    if (!project.IsWebExportSupported()) {
      Finish(
          "Web (WASM) export is disabled when using the Deferred renderer. "
          "Switch Project Settings -> Rendering -> Renderer to Forward+ to "
          "enable Web builds.",
          true);
      return;
    }
    if (!build_target_.empty()) {
      if (!settings_.IsProjectTrusted(project_root_)) {
        Finish(
            "This project is not trusted, so its C++ WebAssembly build was "
            "not run. Use Project > Trust Editor Systems and accept the prompt "
            "first.",
            true);
        return;
      }
      if (cmake_build::WebSdkCmakeDir().empty()) {
        Finish(
            "This project names a C++ build target, but the editor's Web SDK "
            "was not found (build web-release or bundle sdk-web first).",
            true);
        return;
      }
      if (cmake_build::EmscriptenToolchainFile().empty()) {
        Finish(
            "Emscripten was not found (checked EMSDK, Homebrew, and PATH). "
            "Install emscripten to build C++ WebAssembly games.",
            true);
        return;
      }
      std::string build_error;
      cmake_dir_ = EditorUI::EnsureProjectCmakeLists(project, &build_error);
      if (cmake_dir_.empty()) {
        Finish("Web build: " + build_error, true);
        return;
      }
      build_dir_ =
          os::EnsureProjectBuildDir(project_root_, "web-release", &build_error);
      if (build_dir_.empty()) {
        Finish("Web build: " + build_error, true);
        return;
      }
      if (!cmake_build::TryAcquireProjectBuild(project_root_)) {
        Finish(
            "A project build is already running. Wait for it to finish before "
            "building for Web.",
            true);
        return;
      }
      holds_build_lock_ = true;
    }
  } else if (!build_target_.empty()) {
    // A native build runs the project's CMake code; fail closed unless the
    // workspace was trusted (the UI prompts before calling this).
    if (!settings_.IsProjectTrusted(project_root_)) {
      Finish(
          "This project is not trusted, so its C++ build was not run. Use "
          "Project > Trust Editor Systems and accept the prompt first.",
          true);
      return;
    }
    if (cmake_build::SdkCmakeDir().empty()) {
      Finish(
          "This project names a C++ build target, but the editor's SDK has no "
          "CMake package. A development checkout must be configured once; a "
          "packaged editor should include Contents/Resources/sdk.",
          true);
      return;
    }
    std::string build_error;
    cmake_dir_ = EditorUI::EnsureProjectCmakeLists(project, &build_error);
    if (cmake_dir_.empty()) {
      Finish("Project build: " + build_error, true);
      return;
    }
    build_dir_ =
        os::EnsureProjectBuildDir(project_root_, "release", &build_error);
    if (build_dir_.empty()) {
      Finish("Project build: " + build_error, true);
      return;
    }
    if (!cmake_build::TryAcquireProjectBuild(project_root_)) {
      Finish(
          "A project build is already running. Wait for it to finish before "
          "building the game.",
          true);
      return;
    }
    holds_build_lock_ = true;
  }

  output_dir_ = output_dir;
  cancelled_ = false;
  console_.Add(Console::Level::kInfo, Console::Source::kBuild,
               std::format("Build Game ({}): packaging \"{}\" into {}",
                           TargetLabel(options_.target),
                           options_.metadata.title, output_dir_.string()));

  config_ = MakeConfig();
  if (config_->materials_dir.empty()) {
    Finish(options_.target == Target::kWeb
               ? "Compiled Web materials (materials_web) were not found. "
                 "Build the mercury_materials_web target first."
               : "Compiled materials were not found.",
           true);
    return;
  }
  if (options_.target == Target::kWeb && config_->web_template_dir.empty()) {
    Finish("Web shell templates (mercury/web/index.html.in) were not found.",
           true);
    return;
  }

  std::error_code ec;
  const bool from_bundle = !os::BundleResourcesDir().empty();
  const bool has_checkout =
      fs::exists(fs::path(config_->source_dir) / "CMakeLists.txt", ec);
  if (options_.target == Target::kWeb) {
    LocateExecutable();
    if (!config_->native && !config_->executable.empty()) {
      console_.Add(Console::Level::kInfo, Console::Source::kBuild,
                   "Using the prebuilt WebAssembly player");
      StartPacking();
      return;
    }
    if (!from_bundle && (has_checkout || config_->native)) {
      StartBuild();
      return;
    }
    if (config_->native) {
      StartBuild();
      return;
    }
    Finish(
        "mercury_player.wasm was not found in the editor bundle or "
        "build/web-release. Build web-release or bundle web-player first.",
        true);
    return;
  }

  // A development editor builds a fresh Release executable with CMake. A
  // released editor (running from its .app) always compiles native C++ game
  // targets against the bundled SDK, while engine-only projects reuse the
  // Release player bundled with the editor.
  if (ShouldBuildBeforePacking(config_->native, from_bundle, has_checkout)) {
    StartBuild();
    return;
  }
  LocateExecutable();
  if (config_->executable.empty()) {
    if (has_checkout) {
      StartBuild();
      return;
    }
    Finish(
        config_->native
            ? "The Release build did not produce the C++ game executable."
            : "mercury_player was not found next to the editor, and there is "
              "no engine checkout to build it from. Install the complete "
              "editor release.",
        true);
    return;
  }
  console_.Add(Console::Level::kInfo, Console::Source::kBuild,
               "Using the Release player bundled with the editor");
  StartPacking();
}

ReleaseBuild::Config ReleaseBuild::MakeConfig() const {
  Config config;
  config.target = options_.target;
  config.compression = options_.compression;
  config.pack_all_files = options_.pack_all_files;
  config.create_archive = options_.create_archive;
  config.metadata = options_.metadata;
  config.project_file = project_file_.string();
  config.source_dir = os::EngineSdkDir().root.string();
  config.build_target = build_target_;
  config.build_dir = build_dir_.string();
  config.native = !build_target_.empty();
  // Prefer the copies that ship with the editor; in a development build these
  // resolve to the checkout's UI resources and the build's materials folder.
  config.ui_resources = os::EngineUiResourceDir().string();
  config.materials_dir = (options_.target == Target::kWeb)
                             ? os::EngineWebMaterialDir().string()
                             : os::EngineMaterialDir().string();
  if (options_.target == Target::kWeb) {
    config.web_template_dir = os::EngineWebTemplateDir().string();
  }
  const fs::path bundle = os::BundleResourcesDir();
  if (!bundle.empty()) {
    const fs::path engine = bundle / "engine";
    config.runtime.library_list = (engine / "player-libs.txt").string();
    config.runtime.frameworks_dir =
        (fs::path(os::ExecutableDir()).parent_path() / "Frameworks").string();
    config.runtime.icd_manifest =
        (engine / "icd.d" / "MoltenVK_icd.json").string();
  }
  config.target_name = Slugify(config.metadata.title);
  config.macos = options_.macos;
  return config;
}

void ReleaseBuild::LocateExecutable() {
  std::error_code ec;
  if (config_->target == Target::kWeb) {
    if (config_->native) {
      const fs::path candidate =
          build_dir_ / "bin" / (config_->build_target + ".js");
      fs::path wasm = candidate;
      wasm.replace_extension(".wasm");
      if (fs::is_regular_file(candidate, ec) && fs::is_regular_file(wasm, ec)) {
        config_->executable = candidate.string();
        return;
      }
      console_.Error("the web build did not produce " + candidate.string());
      return;
    }
    const fs::path web_player_dir = os::EngineWebPlayerDir();
    if (!web_player_dir.empty()) {
      const fs::path candidate = web_player_dir / "mercury_player.js";
      const fs::path wasm = web_player_dir / "mercury_player.wasm";
      if (fs::is_regular_file(candidate, ec) && fs::is_regular_file(wasm, ec)) {
        config_->executable = candidate.string();
        return;
      }
    }
    return;
  }

  if (config_->native) {
    // CMake writes every executable to <build>/bin; the target name is the
    // executable name.
    const fs::path candidate =
        cmake_build::ProjectExecutable(build_dir_, config_->build_target);
    if (fs::is_regular_file(candidate, ec)) {
      config_->executable = candidate.string();
      return;
    }
    console_.Error("the build did not produce " + candidate.string());
    return;
  }
  // A packaged editor ships a Release player next to itself, so Build Game can
  // package games without an engine checkout or a compiler.
  const fs::path bundled = PlaySession::PlayerPath();
  if (!bundled.empty() && fs::is_regular_file(bundled, ec)) {
    config_->executable = bundled.string();
    return;
  }
  const fs::path built =
      cmake_build::ProjectExecutable(cmake_build::BuildDir(), "mercury_player");
  if (!built.empty() && fs::is_regular_file(built, ec)) {
    config_->executable = built.string();
    return;
  }
}

bool ReleaseBuild::Launch(const std::vector<std::string>& args) {
  std::string command;
  for (const auto& arg : args) command += (command.empty() ? "" : " ") + arg;
  console_.Add(Console::Level::kInfo, Console::Source::kBuild, "> " + command);

  process_ = std::make_unique<os::Process>();
  std::string error;
  fs::path working_dir =
      config_ ? fs::path(config_->source_dir) : project_root_;
  if (config_ && config_->native && !config_->build_dir.empty()) {
    working_dir = config_->build_dir;
  }
  if (!process_->Start(args, working_dir, &error)) {
    process_.reset();
    Finish(error, true);
    return false;
  }
  return true;
}

bool ReleaseBuild::StartBuild(bool allow_configure) {
  const bool native = config_ && config_->native;
  const bool is_web = config_ && config_->target == Target::kWeb;
  if (allow_configure) {
    console_.Add(
        Console::Level::kInfo, Console::Source::kBuild,
        is_web ? (native ? "Building the C++ game for WebAssembly with "
                           "Emscripten; the first one takes a while."
                         : "Building mercury_player for WebAssembly with "
                           "Emscripten; the first one takes a while.")
               : (native ? "Building the C++ game executable with CMake; the "
                           "first one takes a while."
                         : "Building a Release mercury_player with CMake; the "
                           "first one takes a while."));
  }
  std::vector<std::string> args;
  configuring_ = false;
  if (is_web) {
    if (native) {
      const fs::path web_sdk_cmake = cmake_build::WebSdkCmakeDir();
      if (allow_configure &&
          cmake_build::NeedsConfigure(cmake_dir_, build_dir_, web_sdk_cmake)) {
        cmake_build::CleanStaleConfigure(cmake_dir_, build_dir_, web_sdk_cmake);
        configuring_ = true;
        args = cmake_build::WebConfigureArguments(cmake_dir_, build_dir_,
                                                  web_sdk_cmake, "Release");
        args.push_back("-DMERCURY_BUILD_EDITOR_SYSTEMS=OFF");
      } else {
        args = cmake_build::BuildArguments(build_dir_, config_->build_target);
      }
    } else {
      const fs::path web_build = WebEnginePlayerBuildDir(config_->source_dir);
      if (allow_configure &&
          cmake_build::NeedsConfigure(config_->source_dir, web_build)) {
        cmake_build::CleanIncompleteConfigure(web_build);
        configuring_ = true;
        args = {"cmake",
                "--preset",
                "web-release",
                "-S",
                config_->source_dir,
                "-B",
                web_build.string()};
      } else {
        args = cmake_build::BuildArguments(web_build, "mercury_player");
      }
    }
  } else if (native) {
    const fs::path sdk_cmake = cmake_build::SdkCmakeDir();
    if (allow_configure &&
        cmake_build::NeedsConfigure(cmake_dir_, build_dir_, sdk_cmake)) {
      cmake_build::CleanStaleConfigure(cmake_dir_, build_dir_, sdk_cmake);
      configuring_ = true;
      args = cmake_build::ConfigureArguments(cmake_dir_, build_dir_, sdk_cmake,
                                             "Release");
      // Shipping does not need the editor extension module.
      args.push_back("-DMERCURY_BUILD_EDITOR_SYSTEMS=OFF");
    } else {
      args = cmake_build::BuildArguments(build_dir_, config_->build_target);
    }
  } else {
    args =
        cmake_build::BuildArguments(cmake_build::BuildDir(), "mercury_player");
  }
  if (!Launch(args)) return false;
  if (trace_tx_) {
    if (trace_span_) trace_span_->SetStatus(Sentry::SpanStatus::kOk);
    trace_span_ = std::make_unique<Sentry::ScopedSpan>(trace_tx_->StartChild(
        configuring_ ? "release.cmake_configure" : "release.compile",
        configuring_ ? "CMake configure (Release)" : "Compile player/game"));
  }
  state_ = State::kBuilding;
  return true;
}

void ReleaseBuild::StartPacking() {
  if (trace_tx_) {
    if (trace_span_) trace_span_->SetStatus(Sentry::SpanStatus::kOk);
    trace_span_ = std::make_unique<Sentry::ScopedSpan>(
        trace_tx_->StartChild("release.pack", "Pack .mpack archives"));
  }
  console_.Add(Console::Level::kInfo, Console::Source::kBuild,
               "Packing assets into .mpack files...");
  state_ = State::kPacking;
  pack_progress_ = std::make_shared<PackProgress>();
  packing_ = std::async(std::launch::async, &ReleaseBuild::Pack, *config_,
                        project_root_, output_dir_, max_archive_bytes_,
                        pack_progress_);
}

ReleaseBuild::PackResult ReleaseBuild::Pack(
    Config config, fs::path root, fs::path output_dir,
    uint64_t max_archive_bytes, std::shared_ptr<PackProgress> progress) {
  PackResult result;
  auto fail = [&](std::string message) {
    result.error = std::move(message);
    return result;
  };
  auto is_cancelled = [&]() {
    return progress && progress->cancel.load(std::memory_order_relaxed);
  };
  // Check containment BEFORE creating any directories so a misdirected or
  // symlinked output_dir cannot create folders outside the project.
  std::error_code ec;
  {
    std::error_code root_ec;
    const fs::path real_root = fs::weakly_canonical(root, root_ec);
    const fs::path abs_out = fs::absolute(output_dir, ec).lexically_normal();
    if (ec || root_ec) {
      return fail("the output folder is not inside the project");
    }
    const fs::path real_out = fs::weakly_canonical(abs_out, ec);
    const fs::path relative = real_out.lexically_relative(real_root);
    if (ec || relative.empty() || relative == "." ||
        *relative.begin() == "..") {
      return fail("the output folder is not inside the project");
    }
  }
  fs::create_directories(output_dir, ec);
  if (ec) return fail("could not create " + output_dir.string());
  const fs::path output = fs::weakly_canonical(output_dir, ec);
  // Confirm again after directory creation in case of a concurrent symlink.
  {
    std::error_code root_ec;
    const fs::path real_root = fs::weakly_canonical(root, root_ec);
    const fs::path relative = output.lexically_relative(real_root);
    if (ec || root_ec || relative.empty() || relative == "." ||
        *relative.begin() == "..") {
      return fail("the output folder is not inside the project");
    }
  }

  const fs::path pack_dest = (config.target == Target::kMacOS)
                                 ? (output / ".mercury_packs_staging")
                                 : output;
  if (config.target == Target::kMacOS) {
    fs::remove_all(pack_dest, ec);
    fs::create_directories(pack_dest, ec);
    if (ec) return fail("could not create staging folder: " + ec.message());
  }

  // Archives from an earlier build (or planted symlinks) would shadow or
  // redirect the new ones.
  for (const auto& entry : fs::directory_iterator(pack_dest, ec)) {
    const auto extension = entry.path().extension();
    const fs::file_status st = entry.symlink_status(ec);
    if (!ec && (fs::is_regular_file(st) || fs::is_symlink(st)) &&
        (extension == mpack::kExtension ||
         extension == mpack::kIndexExtension)) {
      fs::remove(entry.path(), ec);
    }
  }

  // game.mpack: referenced project assets (or all non-source files when
  // pack_all_files is enabled).
  mpack::Writer game;
  uintmax_t game_bytes = 0;
  if (config.pack_all_files) {
    auto it = fs::recursive_directory_iterator(
        root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
      return fail("could not read " + root.string() + ": " + ec.message());
    }
    for (; it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (is_cancelled()) return fail("Build Game cancelled");
      if (ec) {
        return fail("could not read " + root.string() + ": " + ec.message());
      }
      const fs::path& path = it->path();
      const std::string name = path.filename().string();
      const bool is_dir = it->is_directory(ec);
      const bool skip = name.starts_with('.') ||
                        (it.depth() == 0 && IsSkippedAtRoot(name)) ||
                        (is_dir && fs::weakly_canonical(path, ec) == output);
      if (skip) {
        if (is_dir) it.disable_recursion_pending();
        continue;
      }
      // A symlink can point anywhere (an SSH key, say); only files that really
      // live in the project go into an archive that gets shipped.
      if (it->is_symlink(ec) || ec) {
        result.log.push_back("Skipped symlink (not packed): " +
                             path.lexically_relative(root).generic_string());
        continue;
      }
      if (!it->is_regular_file(ec) || IsSourceFile(path)) continue;
      game.Add(path.lexically_relative(root).generic_string(), path);
      game_bytes += it->file_size(ec);
    }
  } else {
    const std::atomic<bool>* dep_cancel =
        progress ? &progress->cancel : nullptr;
    const PackDependencyResult deps = CollectReferencedProjectFiles(
        root, config.project_file, config.metadata.icon_path, dep_cancel);
    if (deps.cancelled || is_cancelled()) {
      if (config.target == Target::kMacOS) fs::remove_all(pack_dest, ec);
      return fail("Build Game cancelled");
    }
    constexpr size_t kMaxWarnings = 20;
    for (size_t i = 0; i < deps.warnings.size(); i++) {
      if (i < kMaxWarnings) {
        result.log.push_back("WARNING: " + deps.warnings[i]);
      } else if (i == kMaxWarnings) {
        result.log.push_back(
            std::format("WARNING: ... and {} more missing asset warnings",
                        deps.warnings.size() - kMaxWarnings));
        break;
      }
    }
    for (const fs::path& rel : deps.files) {
      const fs::path full = root / rel;
      std::error_code sz_ec;
      const uintmax_t sz = fs::file_size(full, sz_ec);
      if (sz_ec) continue;
      game.Add(rel.generic_string(), full);
      game_bytes += sz;
    }
    if (progress) {
      progress->Log(std::format("Collected {} referenced files ({})",
                                game.GetEntryCount(), FormatBytes(game_bytes)));
    }
  }
  // engine.mpack: the default UI theme and fonts, and compiled materials.
  mpack::Writer engine;
  uintmax_t engine_bytes = 0;
  const fs::path ui = config.ui_resources;
  if (ui.empty() || !fs::is_directory(ui, ec)) {
    return fail("the engine's UI resources are missing (" + ui.string() + ")");
  }
  for (const auto& entry : fs::recursive_directory_iterator(ui, ec)) {
    if (!entry.is_regular_file(ec) || ec) continue;
    if (entry.path().filename() == "README.md") continue;
    engine.Add(std::string(mpack::kEngineUiFolder) +
                   entry.path().lexically_relative(ui).generic_string(),
               entry.path());
    engine_bytes += entry.file_size(ec);
  }
  const fs::path materials = config.materials_dir;
  int built = 0;
  for (const auto& entry : fs::directory_iterator(materials, ec)) {
    if (!entry.is_regular_file(ec) || ec ||
        entry.path().extension() != ".shbin")
      continue;
    engine.Add(std::string(mpack::kEngineMaterialFolder) +
                   entry.path().filename().generic_string(),
               entry.path());
    engine_bytes += entry.file_size(ec);
    built++;
  }
  if (built == 0) {
    return fail("no compiled materials in " + materials.string());
  }

  std::string error;
  const std::atomic<bool>* cancel_flag = progress ? &progress->cancel : nullptr;
  for (auto [writer, base, bytes] :
       {std::tuple{&game, mpack::kGamePackName, game_bytes},
        std::tuple{&engine, mpack::kEnginePackName, engine_bytes}}) {
    if (is_cancelled()) {
      if (config.target == Target::kMacOS) fs::remove_all(pack_dest, ec);
      return fail("Build Game cancelled");
    }
    if (progress) {
      progress->Log(std::format("Packing {}{}: {} files ({})...", base,
                                mpack::kExtension, writer->GetEntryCount(),
                                FormatBytes(bytes)));
    }
    auto last_report = std::chrono::steady_clock::now();
    mpack::ProgressCallback on_progress;
    if (progress) {
      on_progress = [&](const mpack::WriteProgress& p) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_report < std::chrono::milliseconds(1500)) return;
        last_report = now;
        progress->Log(std::format("Packing {}{}: {}/{} files ({} / {})...",
                                  base, mpack::kExtension, p.done_files,
                                  p.total_files, FormatBytes(p.done_bytes),
                                  FormatBytes(p.total_bytes)));
      };
    }
    mpack::WriteOptions write_opts;
    write_opts.max_archive_bytes = max_archive_bytes;
    write_opts.compression = config.compression;
    write_opts.cancel = cancel_flag;
    write_opts.progress = on_progress;
    if (!writer->Write(pack_dest, base, write_opts, &error)) {
      if (config.target == Target::kMacOS) fs::remove_all(pack_dest, ec);
      return fail(is_cancelled() ? "Build Game cancelled" : error);
    }
    const auto [packed, archives] = ArchiveSizes(pack_dest, base);
    result.log.push_back(std::format(
        "{}{}: {} files, {} -> {}{}", base, mpack::kExtension,
        writer->GetEntryCount(), FormatBytes(bytes), FormatBytes(packed),
        archives > 1 ? std::format(" in {} archives", archives) : ""));
  }

  const fs::path icon_source = config.metadata.icon_path.empty()
                                   ? fs::path()
                                   : fs::path(config.metadata.icon_path);
  const std::string slug = Slugify(config.metadata.title);
  const std::string version = SanitizeBundleName(
      config.metadata.version.empty() ? "1.0.0" : config.metadata.version);

  if (config.target == Target::kWeb) {
    const fs::path js_src = config.executable;
    fs::path wasm_src = js_src;
    wasm_src.replace_extension(".wasm");
    const std::string js_name = slug + ".js";
    const std::string wasm_name = slug + ".wasm";
    if (!os::CopyFileAtomic(js_src, output / js_name, ec)) {
      return fail("could not copy " + js_src.string() + ": " + ec.message());
    }
    if (!os::CopyFileAtomic(wasm_src, output / wasm_name, ec)) {
      return fail("could not copy " + wasm_src.string() + ": " + ec.message());
    }
    const std::vector<std::string> pack_files = CollectPackNames(pack_dest);
    if (!RenderWebPackage(config.web_template_dir, output, config.metadata,
                          js_name, wasm_name, pack_files, icon_source,
                          &error)) {
      return fail(error);
    }
    result.log.push_back("Generated WebAssembly package (" + js_name + ", " +
                         wasm_name + ", index.html, manifest.webmanifest)");
    if (config.create_archive) {
      const fs::path zip_staging = output / ".mercury_zip_staging";
      const fs::path folder = zip_staging / slug;
      fs::remove_all(zip_staging, ec);
      fs::create_directories(folder, ec);
      for (const auto& entry : fs::directory_iterator(output, ec)) {
        const fs::file_status st = entry.symlink_status(ec);
        if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) continue;
        if (LowerExtEquals(entry.path(), ".zip")) continue;
        os::CopyFileAtomic(entry.path(), folder / entry.path().filename(), ec);
      }
      const fs::path zip_out = output / (slug + "-" + version + "-web.zip");
      fs::remove(zip_out, ec);
#if defined(__APPLE__)
      const bool archived =
          RunSync({"/usr/bin/ditto", "-c", "-k", "--sequesterRsrc",
                   "--keepParent", folder.string(), zip_out.string()},
                  output, result.log, error);
#else
      const bool archived = RunSync({"zip", "-r", zip_out.string(), slug},
                                    zip_staging, result.log, error);
#endif
      fs::remove_all(zip_staging, ec);
      if (!archived) return fail("could not create Web zip: " + error);
      result.log.push_back("Created archive " + zip_out.filename().string());
    }
    result.ok = true;
    return result;
  }

  if (config.target == Target::kMacOS) {
#if defined(__APPLE__)
    const std::string bundle_name = SanitizeBundleName(
        config.macos.bundle_name.empty() ? config.metadata.title
                                         : config.macos.bundle_name);
    nlohmann::json req = {
        {"target", "player"},
        {"project_path", config.project_file},
        {"repo_root", config.source_dir},
        {"name", bundle_name},
        {"display_name",
         config.metadata.title.empty() ? bundle_name : config.metadata.title},
        {"bundle_id", config.metadata.bundle_id.empty()
                          ? ("com.mercury." + slug)
                          : config.metadata.bundle_id},
        {"version", version},
        {"min_macos",
         config.macos.min_macos.empty() ? "26.0" : config.macos.min_macos},
        {"output_dir", output.string()},
        {"executable", config.executable},
        {"packs_dir", pack_dest.string()},
        {"identity",
         config.macos.identity.empty() ? "-" : config.macos.identity},
        {"no_sign", config.macos.no_sign},
        {"skip_build", true},
        {"zip", config.create_archive},
        {"verbose", config.macos.verbose},
    };
    const fs::path eng_build = cmake_build::BuildDir();
    if (!eng_build.empty()) req["build_dir"] = eng_build.string();
    if (!config.metadata.publisher.empty()) {
      req["publisher"] = config.metadata.publisher;
    }
    if (!icon_source.empty() && fs::is_regular_file(icon_source, ec)) {
      req["icon_path"] = icon_source.string();
    }
    if (!config.runtime.library_list.empty()) {
      req["runtime"] = {
          {"library_list", config.runtime.library_list},
          {"frameworks_dir", config.runtime.frameworks_dir},
          {"icd_manifest", config.runtime.icd_manifest},
      };
    }

    const std::string req_str = req.dump();
    char* res_json = nullptr;
    char* err_msg = nullptr;
    const int ok = MercuryRpcPackageMacOS(const_cast<char*>(req_str.c_str()),
                                          &res_json, &err_msg);
    const std::string err_str = err_msg ? err_msg : "";
    const std::string res_str = res_json ? res_json : "";
    if (res_json) MercuryRpcFreeString(res_json);
    if (err_msg) MercuryRpcFreeString(err_msg);
    fs::remove_all(pack_dest, ec);
    if (!ok) {
      return fail(err_str.empty() ? "macOS packaging failed" : err_str);
    }
    try {
      const nlohmann::json parsed = nlohmann::json::parse(res_str);
      if (parsed.contains("log") && parsed["log"].is_array()) {
        for (const auto& entry : parsed["log"]) {
          if (entry.is_string()) result.log.push_back(entry.get<std::string>());
        }
      }
    } catch (const nlohmann::json::exception&) {
    }
    result.ok = true;
    return result;
#else
    fs::remove_all(pack_dest, ec);
    return fail("macOS packaging is only supported on macOS");
#endif
  }

  // Target::kLinux
  if (!StageLinuxBundle(output, config.executable, config.metadata, icon_source,
                        &error)) {
    return fail(error);
  }
  result.log.push_back("Staged Linux application folder (" + slug + ")");
  if (config.create_archive) {
    const fs::path tgz_out = output / (slug + "-" + version + "-linux.tar.gz");
    const fs::path tar_staging = output / ".mercury_tar_staging";
    const fs::path folder = tar_staging / slug;
    fs::remove_all(tar_staging, ec);
    fs::create_directories(folder, ec);
    if (ec) {
      return fail("could not create Linux archive staging folder: " +
                  ec.message());
    }
    for (const auto& entry : fs::directory_iterator(output, ec)) {
      if (ec) {
        fs::remove_all(tar_staging, ec);
        return fail("could not enumerate " + output.string() + ": " +
                    ec.message());
      }
      const fs::file_status st = entry.symlink_status(ec);
      if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) continue;
      if (LowerExtEquals(entry.path(), ".gz")) continue;
      const fs::path dst = folder / entry.path().filename();
      if (!os::CopyFileAtomic(entry.path(), dst, ec)) {
        fs::remove_all(tar_staging, ec);
        return fail("could not stage " + entry.path().filename().string() +
                    ": " + ec.message());
      }
    }
    fs::remove(tgz_out, ec);
    const bool archived = RunSync(
        {"tar", "-czf", tgz_out.string(), "-C", tar_staging.string(), slug},
        output, result.log, error);
    fs::remove_all(tar_staging, ec);
    if (!archived) return fail("could not create Linux archive: " + error);
    result.log.push_back("Created archive " + tgz_out.filename().string());
  }
  result.ok = true;
  return result;
}

void ReleaseBuild::EndBuildTrace(Sentry::SpanStatus status,
                                 std::string_view outcome) {
  if (trace_span_) {
    trace_span_->SetStatus(status);
    trace_span_->Finish();
    trace_span_.reset();
  }
  if (trace_tx_) {
    const char* comp = "balanced";
    switch (options_.compression) {
      case mpack::CompressionLevel::kNone:
        comp = "none";
        break;
      case mpack::CompressionLevel::kFast:
        comp = "fast";
        break;
      case mpack::CompressionLevel::kBalanced:
        comp = "balanced";
        break;
      case mpack::CompressionLevel::kMax:
        comp = "max";
        break;
    }
    trace_tx_->SetTag("compression", comp);
    trace_tx_->SetTag("outcome", outcome);
    trace_tx_->SetStatus(status);
    trace_tx_->Finish();
    trace_tx_.reset();
    Sentry::RecordUsageCount(
        "mercury.editor.release.built", 1,
        {{"target", TargetSlug(options_.target)},
         {"compression", comp},
         {"pack_all_files", options_.pack_all_files ? "true" : "false"},
         {"outcome", outcome}});
  }
}

void ReleaseBuild::Finish(const std::string& message, bool error) {
  const Sentry::SpanStatus status =
      trace_cancelled_
          ? Sentry::SpanStatus::kCancelled
          : (error ? Sentry::SpanStatus::kError : Sentry::SpanStatus::kOk);
  const std::string_view outcome =
      trace_cancelled_ ? "cancelled" : (error ? "failed" : "ok");
  trace_cancelled_ = false;
  EndBuildTrace(status, outcome);
  if (holds_build_lock_) {
    cmake_build::ReleaseProjectBuild(project_root_);
    holds_build_lock_ = false;
  }
  last_build_succeeded_ = !error;
  last_error_ = error ? message : "";
  console_.Add(error ? Console::Level::kError : Console::Level::kInfo,
               Console::Source::kBuild, message);
  state_ = State::kIdle;
}

void ReleaseBuild::Cancel() {
  if (trace_tx_) trace_cancelled_ = true;
  if (state_ == State::kPacking) {
    if (pack_progress_) {
      pack_progress_->cancel.store(true, std::memory_order_relaxed);
    }
    if (!cancelled_) {
      console_.Warn("Build Game cancelled; waiting for packing to stop");
    }
    cancelled_ = true;
    if (packing_.valid()) {
      try {
        PackResult result = packing_.get();
        (void)result;
      } catch (const std::exception& e) {
        console_.Error(std::string("Build Game packing failed: ") + e.what());
      }
    }
    if (pack_progress_) {
      for (auto& line : pack_progress_->TakeLines()) {
        console_.Add(Console::Level::kInfo, Console::Source::kBuild, line);
      }
      pack_progress_.reset();
    }
    cancelled_ = false;
    Finish("Build Game cancelled", false);
    return;
  }
  if (!process_) {
    if (holds_build_lock_) {
      cmake_build::ReleaseProjectBuild(project_root_);
      holds_build_lock_ = false;
    }
    state_ = State::kIdle;
    return;
  }
  process_->Kill();
  for (auto& line : process_->TakeOutput()) {
    console_.AddProcessOutput(Console::Source::kBuild, std::move(line));
  }
  process_.reset();
  Finish("Build Game cancelled", false);
}

void ReleaseBuild::Update() {
  if (state_ == State::kPacking) {
    if (pack_progress_) {
      for (auto& line : pack_progress_->TakeLines()) {
        console_.Add(Console::Level::kInfo, Console::Source::kBuild, line);
      }
    }
    if (packing_.wait_for(std::chrono::seconds(0)) !=
        std::future_status::ready) {
      return;
    }
    PackResult result;
    try {
      result = packing_.get();
    } catch (const std::exception& e) {
      result.ok = false;
      result.error = e.what();
    }
    if (pack_progress_) {
      for (auto& line : pack_progress_->TakeLines()) {
        console_.Add(Console::Level::kInfo, Console::Source::kBuild, line);
      }
      pack_progress_.reset();
    }
    if (cancelled_) {
      state_ = State::kIdle;
      return;
    }
    for (auto& line : result.log) {
      console_.Add(Console::Level::kInfo, Console::Source::kBuild, line);
    }
    if (!result.ok) return Finish("Build Game failed: " + result.error, true);
    return Finish("Game built to " + output_dir_.string(), false);
  }

  if (!process_) return;
  for (auto& line : process_->TakeOutput()) {
    console_.AddProcessOutput(Console::Source::kBuild, std::move(line));
  }
  if (process_->IsRunning()) return;
  for (auto& line : process_->TakeOutput()) {
    console_.AddProcessOutput(Console::Source::kBuild, std::move(line));
  }
  const int code = process_->GetExitCode().value_or(-1);
  process_.reset();

  switch (state_) {
    case State::kBuilding:
      if (configuring_) {
        configuring_ = false;
        if (code != 0)
          return Finish("Release build configuration failed", true);
        EditorUI::RefreshProjectCompileCommands(project_root_);
        StartBuild(/*allow_configure=*/false);
        break;
      }
      if (code != 0) return Finish("Release build failed", true);
      LocateExecutable();
      if (config_->executable.empty()) {
        return Finish(config_->native
                          ? "The Release build did not produce the C++ game "
                            "executable"
                          : "The Release build did not produce mercury_player",
                      true);
      }
      if (holds_build_lock_) {
        cmake_build::ReleaseProjectBuild(project_root_);
        holds_build_lock_ = false;
      }
      StartPacking();
      break;
    case State::kPacking:
    case State::kIdle:
      break;
  }
}

}  // namespace Mercury
