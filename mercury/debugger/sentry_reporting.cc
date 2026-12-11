// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "debugger/sentry_reporting.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>

#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
#include <sentry.h>
#endif

namespace Mercury::Sentry {

namespace fs = std::filesystem;

namespace {

std::mutex& StateMutex() {
  static std::mutex mu;
  return mu;
}

std::atomic<bool>& InitializedFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& ConsentFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& SessionActiveFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& SuppressNextCrashFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

struct StoredState {
  bool has_config = false;
  Config config;
  std::unordered_map<std::string, std::string> pending_tags;
};

StoredState& State() {
  static StoredState s;
  return s;
}

// Lock-free readable home directory cache so hot breadcrumb paths and
// crash-time BeforeSend hooks never call std::getenv or acquire a mutex.
struct HomeDirCache {
  std::mutex write_mutex;
  std::array<char, 512> buf{};
  std::atomic<size_t> len{0};
  std::atomic<bool> initialized{false};
};

HomeDirCache& GetHomeCache() {
  static HomeDirCache cache;
  return cache;
}

void UpdateHomeCache() {
  auto& cache = GetHomeCache();
  std::lock_guard lock(cache.write_mutex);
#if defined(_WIN32)
  const char* home = std::getenv("USERPROFILE");
#else
  const char* home = std::getenv("HOME");
#endif
  std::string h = (home && *home) ? std::string(home) : std::string();
  while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) {
    h.pop_back();
  }
  const size_t n = std::min(h.size(), cache.buf.size() - 1);
  if (n > 0) {
    std::memcpy(cache.buf.data(), h.data(), n);
  }
  cache.buf[n] = '\0';
  cache.len.store(n, std::memory_order_release);
  cache.initialized.store(true, std::memory_order_release);
}

std::string_view CachedHomeDir() {
  auto& cache = GetHomeCache();
  if (!cache.initialized.load(std::memory_order_acquire)) {
    UpdateHomeCache();
  }
  const size_t n = cache.len.load(std::memory_order_acquire);
  return std::string_view(cache.buf.data(), n);
}

bool IsPathBoundary(char c) {
  return c == '/' || c == '\\' || std::isspace(static_cast<unsigned char>(c)) ||
         c == ':' || c == '"' || c == '\'' || c == ')' || c == ']' ||
         c == ',' || c == ';';
}

bool IsWindowsStyleHome(std::string_view h) {
#if defined(_WIN32)
  (void)h;
  return true;
#else
  if (h.size() >= 3 && std::isalpha(static_cast<unsigned char>(h[0])) &&
      h[1] == ':' && (h[2] == '\\' || h[2] == '/')) {
    return true;
  }
  return h.find('\\') != std::string_view::npos;
#endif
}

bool MatchAt(std::string_view input, size_t pos, std::string_view home,
             bool windows_style) {
  if (pos + home.size() > input.size()) return false;
  if (!windows_style) {
    return input.compare(pos, home.size(), home) == 0;
  }
  for (size_t i = 0; i < home.size(); ++i) {
    const char a = input[pos + i];
    const char b = home[i];
    if ((a == '/' || a == '\\') && (b == '/' || b == '\\')) continue;
    if (std::tolower(static_cast<unsigned char>(a)) !=
        std::tolower(static_cast<unsigned char>(b))) {
      return false;
    }
  }
  return true;
}

std::string Trim(std::string_view text) {
  size_t start = 0;
  while (start < text.size() &&
         std::isspace(static_cast<unsigned char>(text[start]))) {
    ++start;
  }
  size_t end = text.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(start, end - start));
}

std::string ToLower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

bool IsTruthyEnv(const char* key) {
  const char* raw = std::getenv(key);
  if (!raw) return false;
  const std::string val = ToLower(Trim(raw));
  return val == "1" || val == "true" || val == "yes" || val == "on";
}

uint64_t Fnv1a64(std::string_view text) {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (unsigned char c : text) {
    hash ^= static_cast<uint64_t>(c);
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY

const char* PlatformName() {
#if defined(__APPLE__)
  return "macOS";
#elif defined(_WIN32)
  return "Windows";
#elif defined(__linux__)
  return "Linux";
#else
  return "Unknown";
#endif
}

const char* ArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#else
  return "unknown";
#endif
}

void ScrubStringField(sentry_value_t obj, const char* key) {
  if (sentry_value_get_type(obj) != SENTRY_VALUE_TYPE_OBJECT ||
      sentry_value_is_frozen(obj)) {
    return;
  }
  sentry_value_t val = sentry_value_get_by_key(obj, key);
  if (sentry_value_get_type(val) != SENTRY_VALUE_TYPE_STRING) return;
  const char* raw = sentry_value_as_string(val);
  if (!raw || !*raw) return;
  const std::string scrubbed = ScrubHomePath(raw);
  if (scrubbed != raw) {
    sentry_value_set_by_key(
        obj, key, sentry_value_new_string_n(scrubbed.data(), scrubbed.size()));
  }
}

struct CloneObjectCtx {
  sentry_value_t dst;
  const char* skip_key1 = nullptr;
  const char* skip_key2 = nullptr;
};

int CopyKeyValueCallback(const char* key, sentry_value_t value, void* ud) {
  auto* ctx = static_cast<CloneObjectCtx*>(ud);
  if (ctx->skip_key1 && std::strcmp(key, ctx->skip_key1) == 0) return 0;
  if (ctx->skip_key2 && std::strcmp(key, ctx->skip_key2) == 0) return 0;
  sentry_value_set_by_key(ctx->dst, key, sentry_value_incref(value));
  return 0;
}

void ScrubDebugMetaImages(sentry_value_t event) {
  sentry_value_t debug_meta = sentry_value_get_by_key(event, "debug_meta");
  if (sentry_value_get_type(debug_meta) != SENTRY_VALUE_TYPE_OBJECT) return;
  sentry_value_t images = sentry_value_get_by_key(debug_meta, "images");
  if (sentry_value_get_type(images) != SENTRY_VALUE_TYPE_LIST) return;

  const size_t count = sentry_value_get_length(images);
  bool any_changed = false;
  for (size_t i = 0; i < count; ++i) {
    sentry_value_t img = sentry_value_get_by_index(images, i);
    if (sentry_value_get_type(img) != SENTRY_VALUE_TYPE_OBJECT) continue;
    for (const char* field : {"code_file", "debug_file"}) {
      sentry_value_t v = sentry_value_get_by_key(img, field);
      if (sentry_value_get_type(v) == SENTRY_VALUE_TYPE_STRING) {
        const char* raw = sentry_value_as_string(v);
        if (raw && *raw && ScrubModulePath(raw) != raw) {
          any_changed = true;
          break;
        }
      }
    }
    if (any_changed) break;
  }
  if (!any_changed) return;

  // sentry-native freezes its shared module list, so build a fresh scrubbed
  // copy rather than mutating frozen objects in place.
  sentry_value_t new_images = sentry_value_new_list();
  for (size_t i = 0; i < count; ++i) {
    sentry_value_t img = sentry_value_get_by_index(images, i);
    if (sentry_value_get_type(img) != SENTRY_VALUE_TYPE_OBJECT) {
      sentry_value_append(new_images, sentry_value_incref(img));
      continue;
    }
    std::string new_code_file;
    std::string new_debug_file;
    bool replace_code = false;
    bool replace_debug = false;

    sentry_value_t cf = sentry_value_get_by_key(img, "code_file");
    if (sentry_value_get_type(cf) == SENTRY_VALUE_TYPE_STRING) {
      const char* raw = sentry_value_as_string(cf);
      if (raw && *raw) {
        new_code_file = ScrubModulePath(raw);
        replace_code = (new_code_file != raw);
      }
    }
    sentry_value_t df = sentry_value_get_by_key(img, "debug_file");
    if (sentry_value_get_type(df) == SENTRY_VALUE_TYPE_STRING) {
      const char* raw = sentry_value_as_string(df);
      if (raw && *raw) {
        new_debug_file = ScrubModulePath(raw);
        replace_debug = (new_debug_file != raw);
      }
    }

    if (!replace_code && !replace_debug) {
      sentry_value_append(new_images, sentry_value_incref(img));
      continue;
    }

    sentry_value_t cloned = sentry_value_new_object();
    CloneObjectCtx ctx{cloned, replace_code ? "code_file" : nullptr,
                       replace_debug ? "debug_file" : nullptr};
    sentry_value_foreach_key_value(img, &CopyKeyValueCallback, &ctx);
    if (replace_code) {
      sentry_value_set_by_key(cloned, "code_file",
                              sentry_value_new_string_n(new_code_file.data(),
                                                        new_code_file.size()));
    }
    if (replace_debug) {
      sentry_value_set_by_key(cloned, "debug_file",
                              sentry_value_new_string_n(new_debug_file.data(),
                                                        new_debug_file.size()));
    }
    sentry_value_append(new_images, cloned);
  }

  if (sentry_value_is_frozen(debug_meta)) {
    sentry_value_t new_debug_meta = sentry_value_new_object();
    CloneObjectCtx ctx{new_debug_meta, "images", nullptr};
    sentry_value_foreach_key_value(debug_meta, &CopyKeyValueCallback, &ctx);
    sentry_value_set_by_key(new_debug_meta, "images", new_images);
    sentry_value_set_by_key(event, "debug_meta", new_debug_meta);
  } else {
    sentry_value_set_by_key(debug_meta, "images", new_images);
  }
}

sentry_value_t BeforeSendHook(sentry_value_t event, sentry_hint_t* /*hint*/,
                              void* /*user_data*/) {
  if (sentry_value_get_type(event) != SENTRY_VALUE_TYPE_OBJECT) return event;

  if (SuppressNextCrashFlag().load(std::memory_order_acquire)) {
    sentry_value_t lvl = sentry_value_get_by_key(event, "level");
    const char* lvl_str = sentry_value_as_string(lvl);
    if (lvl_str && std::strcmp(lvl_str, "fatal") == 0 &&
        SuppressNextCrashFlag().exchange(false, std::memory_order_acq_rel)) {
      sentry_value_decref(event);
      return sentry_value_new_null();
    }
  }

  sentry_value_t msg = sentry_value_get_by_key(event, "message");
  if (sentry_value_get_type(msg) == SENTRY_VALUE_TYPE_OBJECT) {
    ScrubStringField(msg, "formatted");
    ScrubStringField(msg, "message");
  } else if (sentry_value_get_type(msg) == SENTRY_VALUE_TYPE_STRING) {
    ScrubStringField(event, "message");
  }

  sentry_value_t logentry = sentry_value_get_by_key(event, "logentry");
  if (sentry_value_get_type(logentry) == SENTRY_VALUE_TYPE_OBJECT) {
    ScrubStringField(logentry, "formatted");
    ScrubStringField(logentry, "message");
  }

  sentry_value_t exc = sentry_value_get_by_key(event, "exception");
  if (sentry_value_get_type(exc) == SENTRY_VALUE_TYPE_OBJECT) {
    sentry_value_t values = sentry_value_get_by_key(exc, "values");
    if (sentry_value_get_type(values) == SENTRY_VALUE_TYPE_LIST) {
      const size_t n = sentry_value_get_length(values);
      for (size_t i = 0; i < n; ++i) {
        ScrubStringField(sentry_value_get_by_index(values, i), "value");
      }
    }
  }

  ScrubDebugMetaImages(event);
  return event;
}

bool StartSdkLocked() {
  if (InitializedFlag().load(std::memory_order_acquire)) {
    return true;
  }
  auto& st = State();
  if (!st.has_config || IsDisabledByEnv()) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  std::string effective_dsn = Trim(st.config.dsn);
  if (const char* env_dsn = std::getenv("MERCURY_SENTRY_DSN")) {
    const std::string trimmed = Trim(env_dsn);
    if (!trimmed.empty()) effective_dsn = trimmed;
  }
  if (effective_dsn.empty() || !IsValidDsn(effective_dsn)) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  UpdateHomeCache();

  sentry_options_t* options = sentry_options_new();
  if (!options) return false;

  sentry_options_set_dsn(options, effective_dsn.c_str());
  if (!st.config.release.empty()) {
    sentry_options_set_release(options, st.config.release.c_str());
  }
  const std::string env =
      ResolveEnvironment(st.config.environment, st.config.release);
  sentry_options_set_environment(options, env.c_str());

  if (!st.config.database_path.empty()) {
    std::error_code ec;
    fs::create_directories(st.config.database_path, ec);
    sentry_options_set_database_path(options,
                                     st.config.database_path.string().c_str());
  }

  // Strictly opt-in error reporting and basic anonymous telemetry:
  // - Require explicit user consent (never call sentry_init until consent is
  //   granted, preventing background threads and pre-revocation uploads).
  // - Keep performance tracing disabled.
  // - Register BeforeSendHook without OnCrashHook so sentry-native's inproc
  //   backend invokes BeforeSendHook on ALL native crashes.
  sentry_options_set_require_user_consent(options, 1);
  sentry_options_set_auto_session_tracking(options, 0);
  sentry_options_set_traces_sample_rate(options, 0.0);
  sentry_options_set_attach_stacktrace(options, 1);
  sentry_options_set_shutdown_timeout(options, kShutdownTimeoutMs);
  sentry_options_set_before_send(options, &BeforeSendHook, nullptr);
  SuppressNextCrashFlag().store(false, std::memory_order_release);

  const bool debug = st.config.debug || IsTruthyEnv("MERCURY_SENTRY_DEBUG");
  sentry_options_set_debug(options, debug ? 1 : 0);

  if (sentry_init(options) != 0) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  // Clear sentry-native's default empty user object so events do not attach
  // a persistent installation_id as user.id.
  sentry_set_user(sentry_value_new_null());

  InitializedFlag().store(true, std::memory_order_release);
  sentry_user_consent_give();
  ConsentFlag().store(true, std::memory_order_release);
  if (!SessionActiveFlag().exchange(true, std::memory_order_acq_rel)) {
    sentry_start_session();
  }

  if (!st.config.component.empty()) {
    sentry_set_tag("component", st.config.component.c_str());
  }
  if (!st.config.app_name.empty()) {
    sentry_set_tag("app_name", st.config.app_name.c_str());
  }
  sentry_set_tag("os_name", PlatformName());
  sentry_set_tag("arch", ArchName());

  for (const auto& [k, v] : st.pending_tags) {
    sentry_set_tag_n(k.data(), k.size(), v.data(), v.size());
  }
  return true;
}

void ShutdownSdkLocked(bool end_session) {
  if (!InitializedFlag().exchange(false, std::memory_order_acq_rel)) return;
  if (SessionActiveFlag().exchange(false, std::memory_order_acq_rel) &&
      end_session) {
    sentry_end_session();
  }
  ConsentFlag().store(false, std::memory_order_release);
  sentry_close();
}

#endif  // MERCURY_HAS_SENTRY

}  // namespace

bool IsValidDsn(std::string_view dsn) {
  if (dsn.empty()) return true;
  for (unsigned char c : dsn) {
    if (std::isspace(c) || std::iscntrl(c)) return false;
  }

  std::string_view rest;
  if (dsn.starts_with("https://")) {
    rest = dsn.substr(8);
  } else if (dsn.starts_with("http://")) {
    rest = dsn.substr(7);
  } else {
    return false;
  }

  // Reject query strings, fragments, and backslashes anywhere in a DSN.
  if (rest.find_first_of("?#\\") != std::string_view::npos) return false;

  const size_t first_slash = rest.find('/');
  if (first_slash == std::string_view::npos || first_slash == 0) return false;

  const std::string_view authority = rest.substr(0, first_slash);
  std::string_view path = rest.substr(first_slash);

  // authority = public_key[:secret_key]@host[:port]
  const size_t at_pos = authority.find('@');
  if (at_pos == std::string_view::npos || at_pos == 0) return false;
  if (authority.find('@', at_pos + 1) != std::string_view::npos) return false;

  const std::string_view userinfo = authority.substr(0, at_pos);
  const std::string_view hostport = authority.substr(at_pos + 1);
  if (hostport.empty()) return false;

  const size_t user_colon = userinfo.find(':');
  const std::string_view public_key = (user_colon == std::string_view::npos)
                                          ? userinfo
                                          : userinfo.substr(0, user_colon);
  if (public_key.empty()) return false;
  if (user_colon != std::string_view::npos) {
    if (userinfo.find(':', user_colon + 1) != std::string_view::npos) {
      return false;
    }
    if (user_colon + 1 >= userinfo.size()) return false;
  }

  // Validate host and optional port.
  std::string_view host;
  std::string_view port;
  if (hostport.front() == '[') {
    const size_t close_bracket = hostport.find(']');
    if (close_bracket == std::string_view::npos || close_bracket <= 1) {
      return false;
    }
    host = hostport.substr(1, close_bracket - 1);
    if (close_bracket + 1 < hostport.size()) {
      if (hostport[close_bracket + 1] != ':') return false;
      port = hostport.substr(close_bracket + 2);
      if (port.empty()) return false;
    }
  } else {
    const size_t port_colon = hostport.find(':');
    if (port_colon == std::string_view::npos) {
      host = hostport;
    } else {
      host = hostport.substr(0, port_colon);
      port = hostport.substr(port_colon + 1);
      if (port.empty()) return false;
    }
  }
  if (host.empty()) return false;
  if (!port.empty()) {
    uint32_t port_num = 0;
    for (char c : port) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return false;
      port_num = port_num * 10 + static_cast<uint32_t>(c - '0');
      if (port_num > 65535) return false;
    }
    if (port_num == 0) return false;
  }

  // Validate path: optional prefix segments followed by a numeric project ID.
  while (!path.empty() && path.back() == '/') {
    path.remove_suffix(1);
  }
  if (path.empty()) return false;
  if (path.find("//") != std::string_view::npos) return false;

  const size_t last_slash = path.rfind('/');
  if (last_slash == std::string_view::npos) return false;
  const std::string_view project_id = path.substr(last_slash + 1);
  if (project_id.empty()) return false;
  for (char c : project_id) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

bool IsDisabledByEnv() {
  if (IsTruthyEnv("MERCURY_DISABLE_SENTRY") || IsTruthyEnv("DO_NOT_TRACK")) {
    return true;
  }
  if (const char* env_dsn = std::getenv("MERCURY_SENTRY_DSN")) {
    if (Trim(env_dsn).empty()) return true;
  }
  return false;
}

std::string ResolveEnvironment(std::string_view explicit_env,
                               std::string_view version) {
  const std::string trimmed_explicit = Trim(explicit_env);
  if (!trimmed_explicit.empty()) return trimmed_explicit;

  if (const char* env = std::getenv("MERCURY_SENTRY_ENVIRONMENT")) {
    const std::string trimmed = Trim(env);
    if (!trimmed.empty()) return trimmed;
  }

  const std::string lower_ver = ToLower(Trim(version));
  if (lower_ver.empty() || lower_ver == "dev" ||
      lower_ver.find("-dev") != std::string::npos) {
    return "development";
  }
  return "production";
}

void RefreshHomeDirCache() { UpdateHomeCache(); }

std::string ScrubHomePath(std::string_view input,
                          std::string_view home_override) {
  if (input.empty() || home_override.empty()) return std::string(input);
  while (home_override.size() > 1 &&
         (home_override.back() == '/' || home_override.back() == '\\')) {
    home_override.remove_suffix(1);
  }
  // Ignore root-only home paths ("/", "\\", or bare Windows drive "C:").
  if (home_override.size() <= 1) return std::string(input);
  if (home_override.size() == 2 && home_override[1] == ':') {
    return std::string(input);
  }

  const bool windows_style = IsWindowsStyleHome(home_override);
  std::string out;
  out.reserve(input.size());
  size_t pos = 0;
  while (pos < input.size()) {
    if (MatchAt(input, pos, home_override, windows_style)) {
      const size_t end = pos + home_override.size();
      if (end == input.size() || IsPathBoundary(input[end])) {
        out.push_back('~');
        pos = end;
        continue;
      }
    }
    out.push_back(input[pos]);
    ++pos;
  }
  return out;
}

std::string ScrubHomePath(std::string_view input) {
  return ScrubHomePath(input, CachedHomeDir());
}

std::string ScrubModulePath(std::string_view path) {
  if (path.empty()) return {};
  const std::string home_scrubbed = ScrubHomePath(path);
  const bool under_home = (home_scrubbed != path);
  const bool in_mercury_cache =
      path.find("/.mercury/") != std::string_view::npos ||
      path.find("\\.mercury\\") != std::string_view::npos;
  if (!under_home && !in_mercury_cache) {
    return std::string(path);
  }
  const size_t sep = path.find_last_of("/\\");
  if (sep != std::string_view::npos && sep + 1 < path.size()) {
    return std::string(path.substr(sep + 1));
  }
  return home_scrubbed;
}

fs::path GameDatabasePath(const fs::path& base_dir,
                          std::string_view game_identifier,
                          std::string_view effective_dsn) {
  std::string slug;
  slug.reserve(48);
  bool prev_dash = false;
  for (unsigned char c : game_identifier) {
    if (std::isalnum(c) || c == '_' || c == '-') {
      if (c == '-') {
        if (!slug.empty() && !prev_dash) {
          slug.push_back('-');
          prev_dash = true;
        }
      } else {
        slug.push_back(static_cast<char>(std::tolower(c)));
        prev_dash = false;
      }
    } else if (!slug.empty() && !prev_dash) {
      slug.push_back('-');
      prev_dash = true;
    }
    if (slug.size() >= 48) break;
  }
  while (!slug.empty() && slug.back() == '-') slug.pop_back();
  if (slug.empty()) slug = "game";

  const std::string dsn_hash = std::format("{:016x}", Fnv1a64(effective_dsn));
  return base_dir / (slug + "-" + dsn_hash);
}

std::string ResolveGameDsn(bool enabled, std::string_view custom_dsn) {
  if (!enabled) return {};
  const std::string trimmed = Trim(custom_dsn);
  if (!trimmed.empty()) {
    return IsValidDsn(trimmed) ? trimmed : std::string();
  }
  if (IsTruthyEnv("MERCURY_NO_DEFAULT_SENTRY")) return {};
  return std::string(kGamesDefaultDsn);
}

bool Init(const Config& config) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  std::lock_guard lock(StateMutex());
  if (InitializedFlag().load(std::memory_order_acquire)) {
    return true;
  }

  UpdateHomeCache();

  if (IsDisabledByEnv()) {
    ConsentFlag().store(false, std::memory_order_release);
    State().has_config = false;
    return false;
  }

  std::string effective_dsn = Trim(config.dsn);
  if (const char* env_dsn = std::getenv("MERCURY_SENTRY_DSN")) {
    const std::string trimmed = Trim(env_dsn);
    if (!trimmed.empty()) effective_dsn = trimmed;
  }
  if (effective_dsn.empty() || !IsValidDsn(effective_dsn)) {
    ConsentFlag().store(false, std::memory_order_release);
    State().has_config = false;
    return false;
  }

  State().config = config;
  State().has_config = true;

  if (!config.consent_given) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  return StartSdkLocked();
#else
  (void)config;
  return false;
#endif
}

void SetConsent(bool allowed) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  std::lock_guard lock(StateMutex());
  if (allowed) {
    if (IsDisabledByEnv()) {
      ConsentFlag().store(false, std::memory_order_release);
      return;
    }
    if (!InitializedFlag().load(std::memory_order_acquire)) {
      (void)StartSdkLocked();
      return;
    }
    sentry_user_consent_give();
    ConsentFlag().store(true, std::memory_order_release);
    if (!SessionActiveFlag().exchange(true, std::memory_order_acq_rel)) {
      sentry_start_session();
    }
  } else {
    ConsentFlag().store(false, std::memory_order_release);
    if (InitializedFlag().load(std::memory_order_acquire)) {
      sentry_user_consent_revoke();
      ShutdownSdkLocked(/*end_session=*/false);
    }
  }
#else
  (void)allowed;
#endif
}

bool HasConsent() { return ConsentFlag().load(std::memory_order_acquire); }

bool IsInitialized() {
  return InitializedFlag().load(std::memory_order_acquire);
}

void SetTag(std::string_view key, std::string_view value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (key.empty()) return;
  const std::string scrubbed = ScrubHomePath(value);
  std::lock_guard lock(StateMutex());
  State().pending_tags[std::string(key)] = scrubbed;
  if (!InitializedFlag().load(std::memory_order_acquire)) return;
  sentry_set_tag_n(key.data(), key.size(), scrubbed.data(), scrubbed.size());
#else
  (void)key;
  (void)value;
#endif
}

void AddBreadcrumb(std::string_view category, std::string_view message) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ConsentFlag().load(std::memory_order_acquire) || message.empty()) {
    return;
  }
  const std::string scrubbed = ScrubHomePath(message);
  sentry_value_t crumb = sentry_value_new_breadcrumb_n(
      "default", 7, scrubbed.data(), scrubbed.size());
  if (!category.empty()) {
    sentry_value_set_by_key(
        crumb, "category",
        sentry_value_new_string_n(category.data(), category.size()));
  }
  sentry_add_breadcrumb(crumb);
#else
  (void)category;
  (void)message;
#endif
}

bool CaptureError(std::string_view logger, std::string_view message) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ConsentFlag().load(std::memory_order_acquire) || message.empty()) {
    return false;
  }
  const std::string scrubbed = ScrubHomePath(message);
  sentry_value_t event = sentry_value_new_message_event_n(
      SENTRY_LEVEL_ERROR, logger.data(), logger.size(), scrubbed.data(),
      scrubbed.size());
  sentry_event_value_add_stacktrace(event, nullptr, 0);
  const sentry_uuid_t id = sentry_capture_event(event);
  return !sentry_uuid_is_nil(&id);
#else
  (void)logger;
  (void)message;
  return false;
#endif
}

void EndSessionCrashed() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ConsentFlag().load(std::memory_order_acquire)) {
    return;
  }
  if (SessionActiveFlag().exchange(false, std::memory_order_acq_rel)) {
    sentry_end_session_with_status(SENTRY_SESSION_STATUS_CRASHED);
  }
#endif
}

void SuppressNextSignalCrash() {
  SuppressNextCrashFlag().store(true, std::memory_order_release);
}

bool Flush(uint64_t timeout_ms) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ConsentFlag().load(std::memory_order_acquire)) {
    return true;
  }
  if (timeout_ms == 0) timeout_ms = kDefaultFlushTimeoutMs;
  return sentry_flush(timeout_ms) == 0;
#else
  (void)timeout_ms;
  return true;
#endif
}

void Shutdown() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  std::lock_guard lock(StateMutex());
  const bool consented = ConsentFlag().load(std::memory_order_acquire);
  ShutdownSdkLocked(/*end_session=*/consented);
  State().has_config = false;
  State().config = Config{};
  State().pending_tags.clear();
#endif
}

}  // namespace Mercury::Sentry
