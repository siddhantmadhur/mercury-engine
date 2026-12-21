// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "debugger/sentry_reporting.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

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

std::atomic<bool>& CrashReportsFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& SessionHealthFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& PerformanceTracesFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& ProductUsageFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<double>& TracesSampleRateAtomic() {
  static std::atomic<double> rate{kDefaultTracesSampleRate};
  return rate;
}

std::atomic<bool>& SessionActiveFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

std::atomic<bool>& SuppressNextCrashFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

void StorePreferenceFlags(const TelemetryPreferences& prefs) {
  CrashReportsFlag().store(prefs.crash_reports, std::memory_order_release);
  SessionHealthFlag().store(prefs.session_health, std::memory_order_release);
  PerformanceTracesFlag().store(prefs.performance_traces,
                                std::memory_order_release);
  ProductUsageFlag().store(prefs.product_usage, std::memory_order_release);
  ConsentFlag().store(prefs.AnyEnabled(), std::memory_order_release);
}

TelemetryPreferences LoadPreferenceFlags() {
  TelemetryPreferences prefs;
  prefs.crash_reports = CrashReportsFlag().load(std::memory_order_acquire);
  prefs.session_health = SessionHealthFlag().load(std::memory_order_acquire);
  prefs.performance_traces =
      PerformanceTracesFlag().load(std::memory_order_acquire);
  prefs.product_usage = ProductUsageFlag().load(std::memory_order_acquire);
  return prefs;
}

TelemetryPreferences EffectiveConfigPreferences(const Config& config) {
  if (config.preferences.AnyEnabled()) {
    return config.preferences;
  }
  if (config.consent_given) {
    TelemetryPreferences legacy;
    legacy.crash_reports = true;
    legacy.session_health = true;
    return legacy;
  }
  return {};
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

const char* NormalizedArchNameImpl() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "amd64";
#else
  return "unknown";
#endif
}

const char* NormalizedPlatformImpl() {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(_M_ARM64))
  return "darwin/arm64";
#elif defined(__APPLE__) && (defined(__x86_64__) || defined(_M_X64))
  return "darwin/amd64";
#elif defined(__linux__) && (defined(__aarch64__) || defined(_M_ARM64))
  return "linux/arm64";
#elif defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
  return "linux/amd64";
#elif defined(_WIN32) && (defined(__aarch64__) || defined(_M_ARM64))
  return "windows/arm64";
#elif defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
  return "windows/amd64";
#else
  return "unknown/unknown";
#endif
}

bool IsTokenDelim(char c) {
  return std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\'' ||
         c == '&' || c == ';' || c == ',' || c == ')' || c == ']' || c == '}' ||
         c == '>';
}

bool StartsWithAsciiIgnoreCase(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(text[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

std::string ScrubPrefixAtBoundary(std::string_view input,
                                  std::string_view prefix,
                                  std::string_view replacement) {
  if (input.empty() || prefix.empty() ||
      input.find(prefix) == std::string_view::npos) {
    return std::string(input);
  }
  std::string out;
  out.reserve(input.size());
  size_t pos = 0;
  while (pos < input.size()) {
    if (pos + prefix.size() <= input.size() &&
        input.compare(pos, prefix.size(), prefix) == 0) {
      const bool start_ok =
          pos == 0 || IsPathBoundary(input[pos - 1]) || input[pos - 1] == '=';
      const size_t end = pos + prefix.size();
      const bool end_ok = end == input.size() || IsPathBoundary(input[end]);
      if (start_ok && end_ok) {
        out.append(replacement);
        pos = end;
        continue;
      }
    }
    out.push_back(input[pos]);
    ++pos;
  }
  return out;
}

std::string ScrubTokenPatterns(std::string_view input) {
  std::string s(input);

  // 1. Redact URL credentials (`scheme://userinfo@host`).
  if (s.find("://") != std::string::npos && s.find('@') != std::string::npos) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
      const size_t pos = s.find("://", i);
      if (pos == std::string::npos) {
        out.append(s, i, s.size() - i);
        break;
      }
      const size_t scheme_end = pos + 3;
      out.append(s, i, scheme_end - i);
      size_t auth_end = scheme_end;
      while (auth_end < s.size() && s[auth_end] != '/' && s[auth_end] != '?' &&
             s[auth_end] != '#' &&
             !std::isspace(static_cast<unsigned char>(s[auth_end]))) {
        ++auth_end;
      }
      const std::string_view authority(s.data() + scheme_end,
                                       auth_end - scheme_end);
      const size_t at = authority.rfind('@');
      if (at != std::string_view::npos) {
        out.append("[REDACTED]@");
        out.append(authority.substr(at + 1));
      } else {
        out.append(authority);
      }
      i = auth_end;
    }
    s = std::move(out);
  }

  // 2. Redact Bearer, MERCURY_TOKEN, --token, and ?token= / &token=.
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    const std::string_view rest(s.data() + i, s.size() - i);
    size_t plen = 0;
    if (StartsWithAsciiIgnoreCase(rest, "bearer ") &&
        (i == 0 || !std::isalnum(static_cast<unsigned char>(s[i - 1])))) {
      plen = 7;
    } else if (StartsWithAsciiIgnoreCase(rest, "mercury_token=") ||
               StartsWithAsciiIgnoreCase(rest, "mercury_token ")) {
      plen = 14;
    } else if (rest.starts_with("--token=") || rest.starts_with("--token ")) {
      plen = 8;
    } else if (rest.size() >= 7 && (rest[0] == '?' || rest[0] == '&') &&
               StartsWithAsciiIgnoreCase(rest.substr(1), "token=")) {
      plen = 7;
    }

    if (plen > 0) {
      out.append(s, i, plen);
      size_t val_start = i + plen;
      while (val_start < s.size() && s[val_start] == ' ') {
        out.push_back(' ');
        ++val_start;
      }
      if (val_start < s.size() &&
          (s[val_start] == '"' || s[val_start] == '\'')) {
        const char quote = s[val_start];
        size_t j = val_start + 1;
        while (j < s.size() && s[j] != quote) ++j;
        if (j < s.size()) ++j;
        out.append("[REDACTED]");
        i = j;
      } else {
        size_t j = val_start;
        while (j < s.size() && !IsTokenDelim(s[j])) ++j;
        if (j > val_start) {
          out.append("[REDACTED]");
          i = j;
        } else {
          i = val_start;
        }
      }
      continue;
    }
    out.push_back(s[i]);
    ++i;
  }
  return out;
}

#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY

bool ShouldAttachUserId(const Config& cfg, std::string_view effective_dsn) {
  if (cfg.user_id.empty()) return false;
  if (effective_dsn == kGamesDefaultDsn) return false;
  const std::string comp = ToLower(cfg.component);
  const std::string app = ToLower(cfg.app_name);
  if (comp == "player" || comp == "game" || app == "mercury_player") {
    return false;
  }
  return true;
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
  const std::string scrubbed = ScrubTelemetryText(raw);
  if (scrubbed != raw) {
    sentry_value_set_by_key(
        obj, key, sentry_value_new_string_n(scrubbed.data(), scrubbed.size()));
  }
}

int CollectStringKeysCallback(const char* key, sentry_value_t value, void* ud) {
  if (!key) return 0;
  if (sentry_value_get_type(value) == SENTRY_VALUE_TYPE_STRING) {
    auto* keys = static_cast<std::vector<std::string>*>(ud);
    keys->emplace_back(key);
  }
  return 0;
}

void ScrubObjectStringValues(sentry_value_t obj) {
  if (sentry_value_get_type(obj) != SENTRY_VALUE_TYPE_OBJECT ||
      sentry_value_is_frozen(obj)) {
    return;
  }
  std::vector<std::string> keys;
  sentry_value_foreach_key_value(obj, &CollectStringKeysCallback, &keys);
  for (const std::string& key : keys) {
    ScrubStringField(obj, key.c_str());
  }
}

int CollectObjectKeysCallback(const char* key, sentry_value_t value, void* ud) {
  if (!key) return 0;
  if (sentry_value_get_type(value) == SENTRY_VALUE_TYPE_OBJECT) {
    auto* keys = static_cast<std::vector<std::string>*>(ud);
    keys->emplace_back(key);
  }
  return 0;
}

void ScrubMetricAttributes(sentry_value_t attrs) {
  if (sentry_value_get_type(attrs) != SENTRY_VALUE_TYPE_OBJECT ||
      sentry_value_is_frozen(attrs)) {
    return;
  }
  std::vector<std::string> keys;
  sentry_value_foreach_key_value(attrs, &CollectObjectKeysCallback, &keys);
  for (const std::string& key : keys) {
    sentry_value_t entry = sentry_value_get_by_key(attrs, key.c_str());
    ScrubStringField(entry, "value");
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
  if (!CrashReportsFlag().load(std::memory_order_acquire)) {
    sentry_value_decref(event);
    return sentry_value_new_null();
  }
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

double TracesSamplerHook(const sentry_transaction_context_t* /*tx_ctx*/,
                         sentry_value_t /*custom_sampling_ctx*/,
                         const int* /*parent_sampled*/, void* /*user_data*/) {
  if (!PerformanceTracesFlag().load(std::memory_order_acquire)) {
    return 0.0;
  }
  return TracesSampleRateAtomic().load(std::memory_order_acquire);
}

sentry_value_t BeforeTransactionHook(sentry_value_t tx, void* /*user_data*/) {
  if (!PerformanceTracesFlag().load(std::memory_order_acquire)) {
    sentry_value_decref(tx);
    return sentry_value_new_null();
  }
  if (sentry_value_get_type(tx) != SENTRY_VALUE_TYPE_OBJECT) return tx;

  ScrubStringField(tx, "transaction");
  ScrubObjectStringValues(sentry_value_get_by_key(tx, "tags"));

  sentry_value_t spans = sentry_value_get_by_key(tx, "spans");
  if (sentry_value_get_type(spans) == SENTRY_VALUE_TYPE_LIST) {
    const size_t count = sentry_value_get_length(spans);
    for (size_t i = 0; i < count; ++i) {
      sentry_value_t span = sentry_value_get_by_index(spans, i);
      if (sentry_value_get_type(span) != SENTRY_VALUE_TYPE_OBJECT) continue;
      ScrubStringField(span, "description");
      ScrubObjectStringValues(sentry_value_get_by_key(span, "tags"));
      ScrubObjectStringValues(sentry_value_get_by_key(span, "data"));
    }
  }
  return tx;
}

sentry_value_t BeforeSendMetricHook(sentry_value_t metric,
                                    void* /*user_data*/) {
  if (!ProductUsageFlag().load(std::memory_order_acquire)) {
    sentry_value_decref(metric);
    return sentry_value_new_null();
  }
  if (sentry_value_get_type(metric) != SENTRY_VALUE_TYPE_OBJECT) return metric;

  ScrubMetricAttributes(sentry_value_get_by_key(metric, "attributes"));
  return metric;
}

sentry_value_t BeforeSendLogHook(sentry_value_t log, void* /*user_data*/) {
  if (!CrashReportsFlag().load(std::memory_order_acquire) ||
      IsDisabledByEnv()) {
    sentry_value_decref(log);
    return sentry_value_new_null();
  }
  if (sentry_value_get_type(log) != SENTRY_VALUE_TYPE_OBJECT) return log;

  ScrubStringField(log, "body");
  ScrubMetricAttributes(sentry_value_get_by_key(log, "attributes"));
  return log;
}

sentry_span_status_t ToSentrySpanStatus(SpanStatus status) {
  switch (status) {
    case SpanStatus::kOk:
      return SENTRY_SPAN_STATUS_OK;
    case SpanStatus::kError:
      return SENTRY_SPAN_STATUS_INTERNAL_ERROR;
    case SpanStatus::kCancelled:
      return SENTRY_SPAN_STATUS_CANCELLED;
    case SpanStatus::kUnknown:
      return SENTRY_SPAN_STATUS_UNKNOWN;
  }
  return SENTRY_SPAN_STATUS_UNKNOWN;
}

sentry_value_t BuildMetricAttributes(std::initializer_list<MetricAttr> attrs) {
  sentry_value_t obj = sentry_value_new_object();
  bool has_platform = false;
  bool has_os_name = false;
  bool has_device_arch = false;
  for (const MetricAttr& attr : attrs) {
    if (attr.key.empty()) continue;
    if (attr.key == "platform") has_platform = true;
    if (attr.key == "os.name") has_os_name = true;
    if (attr.key == "device.arch") has_device_arch = true;
    const std::string key(attr.key);
    const std::string scrubbed = ScrubTelemetryText(attr.value);
    sentry_value_set_by_key(
        obj, key.c_str(),
        sentry_value_new_attribute(
            sentry_value_new_string_n(scrubbed.data(), scrubbed.size()),
            nullptr));
  }
  if (!has_platform) {
    const std::string_view p = NormalizedPlatform();
    sentry_value_set_by_key(
        obj, "platform",
        sentry_value_new_attribute(
            sentry_value_new_string_n(p.data(), p.size()), nullptr));
  }
  if (!has_os_name) {
    const std::string_view os = NormalizedOsName();
    sentry_value_set_by_key(
        obj, "os.name",
        sentry_value_new_attribute(
            sentry_value_new_string_n(os.data(), os.size()), nullptr));
  }
  if (!has_device_arch) {
    const std::string_view arch = NormalizedArchName();
    sentry_value_set_by_key(
        obj, "device.arch",
        sentry_value_new_attribute(
            sentry_value_new_string_n(arch.data(), arch.size()), nullptr));
  }
  return obj;
}

bool StartSdkLocked(const TelemetryPreferences& prefs) {
  if (InitializedFlag().load(std::memory_order_acquire)) {
    return true;
  }
  auto& st = State();
  if (!st.has_config || IsDisabledByEnv() || !prefs.AnyEnabled()) {
    StorePreferenceFlags({});
    return false;
  }

  std::string effective_dsn = Trim(st.config.dsn);
  if (const char* env_dsn = std::getenv("MERCURY_SENTRY_DSN")) {
    const std::string trimmed = Trim(env_dsn);
    if (!trimmed.empty()) effective_dsn = trimmed;
  }
  if (effective_dsn.empty() || !IsValidDsn(effective_dsn)) {
    StorePreferenceFlags({});
    return false;
  }

  UpdateHomeCache();
  TracesSampleRateAtomic().store(
      ResolveTracesSampleRate(st.config.traces_sample_rate),
      std::memory_order_release);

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

  // Strictly opt-in granular telemetry:
  // - Require explicit user consent (never call sentry_init until at least one
  //   category is enabled, preventing background threads and uploads).
  // - Register BeforeSendHook (without OnCrashHook so inproc crashes also go
  //   through BeforeSendHook and honor crash_reports), TracesSamplerHook +
  //   BeforeTransactionHook (honoring performance_traces), and
  //   BeforeSendMetricHook (honoring product_usage).
  sentry_options_set_require_user_consent(options, 1);
  sentry_options_set_auto_session_tracking(options, 0);
  sentry_options_set_traces_sampler(options, &TracesSamplerHook, nullptr);
  sentry_options_set_attach_stacktrace(options, 1);
  sentry_options_set_shutdown_timeout(options, kShutdownTimeoutMs);
  sentry_options_set_before_send(options, &BeforeSendHook, nullptr);
  sentry_options_set_before_transaction(options, &BeforeTransactionHook,
                                        nullptr);
  sentry_options_set_before_send_metric(options, &BeforeSendMetricHook,
                                        nullptr);
  sentry_options_set_before_send_log(options, &BeforeSendLogHook, nullptr);
  SuppressNextCrashFlag().store(false, std::memory_order_release);

  const bool debug = st.config.debug || IsTruthyEnv("MERCURY_SENTRY_DEBUG");
  sentry_options_set_debug(options, debug ? 1 : 0);

  StorePreferenceFlags(prefs);

  if (sentry_init(options) != 0) {
    StorePreferenceFlags({});
    return false;
  }

  // Keep mercury-games strictly anonymous (user = null). Only attach an opaque
  // hashed installation ID when explicitly supplied for mercury-editor /
  // runtime_host.
  if (ShouldAttachUserId(st.config, effective_dsn)) {
    sentry_value_t user = sentry_value_new_object();
    sentry_value_set_by_key(
        user, "id",
        sentry_value_new_string_n(st.config.user_id.data(),
                                  st.config.user_id.size()));
    sentry_set_user(user);
  } else {
    sentry_set_user(sentry_value_new_null());
  }

  InitializedFlag().store(true, std::memory_order_release);
  sentry_user_consent_give();
  if (prefs.session_health &&
      !SessionActiveFlag().exchange(true, std::memory_order_acq_rel)) {
    sentry_start_session();
  }

  if (!st.config.component.empty()) {
    sentry_set_tag("component", st.config.component.c_str());
  }
  if (!st.config.app_name.empty()) {
    sentry_set_tag("app_name", st.config.app_name.c_str());
  }
  sentry_set_tag("platform", NormalizedPlatformImpl());
  sentry_set_tag("os.name", PlatformName());
  sentry_set_tag("device.arch", NormalizedArchNameImpl());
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
  StorePreferenceFlags({});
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

double ResolveTracesSampleRate(double configured_rate) {
  double rate = std::isfinite(configured_rate) ? configured_rate
                                               : kDefaultTracesSampleRate;
  if (const char* raw = std::getenv("MERCURY_SENTRY_TRACES_SAMPLE_RATE")) {
    const std::string trimmed = Trim(raw);
    if (!trimmed.empty()) {
      char* end = nullptr;
      const double parsed = std::strtod(trimmed.c_str(), &end);
      if (end != trimmed.c_str() && *end == '\0' && std::isfinite(parsed)) {
        rate = parsed;
      }
    }
  }
  return std::clamp(rate, 0.0, 1.0);
}

void RefreshHomeDirCache() { UpdateHomeCache(); }

std::string_view NormalizedPlatform() { return NormalizedPlatformImpl(); }

std::string_view NormalizedOsName() { return PlatformName(); }

std::string_view NormalizedArchName() { return NormalizedArchNameImpl(); }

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

std::string ScrubTelemetryText(std::string_view input,
                               std::string_view home_override) {
  if (input.empty()) return {};
  std::string s = ScrubHomePath(input, home_override);
  s = ScrubPrefixAtBoundary(s, "/private/tmp", "<tmp>");
  s = ScrubPrefixAtBoundary(s, "/tmp", "<tmp>");
  return ScrubTokenPatterns(s);
}

std::string ScrubTelemetryText(std::string_view input) {
  return ScrubTelemetryText(input, CachedHomeDir());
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
    StorePreferenceFlags({});
    State().has_config = false;
    return false;
  }

  std::string effective_dsn = Trim(config.dsn);
  if (const char* env_dsn = std::getenv("MERCURY_SENTRY_DSN")) {
    const std::string trimmed = Trim(env_dsn);
    if (!trimmed.empty()) effective_dsn = trimmed;
  }
  if (effective_dsn.empty() || !IsValidDsn(effective_dsn)) {
    StorePreferenceFlags({});
    State().has_config = false;
    return false;
  }

  State().config = config;
  State().has_config = true;

  const TelemetryPreferences prefs = EffectiveConfigPreferences(config);
  if (!prefs.AnyEnabled()) {
    StorePreferenceFlags({});
    return false;
  }

  return StartSdkLocked(prefs);
#else
  (void)config;
  return false;
#endif
}

void SetPreferences(const TelemetryPreferences& prefs) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  std::lock_guard lock(StateMutex());
  if (!prefs.AnyEnabled() || IsDisabledByEnv()) {
    StorePreferenceFlags({});
    if (InitializedFlag().load(std::memory_order_acquire)) {
      sentry_user_consent_revoke();
      ShutdownSdkLocked(/*end_session=*/false);
    }
    return;
  }

  if (!InitializedFlag().load(std::memory_order_acquire)) {
    (void)StartSdkLocked(prefs);
    return;
  }

  StorePreferenceFlags(prefs);
  sentry_user_consent_give();
  if (prefs.session_health) {
    if (!SessionActiveFlag().exchange(true, std::memory_order_acq_rel)) {
      sentry_start_session();
    }
  } else {
    if (SessionActiveFlag().exchange(false, std::memory_order_acq_rel)) {
      sentry_end_session();
    }
  }
#else
  (void)prefs;
#endif
}

TelemetryPreferences GetPreferences() { return LoadPreferenceFlags(); }

bool CrashReportsEnabled() {
  return CrashReportsFlag().load(std::memory_order_acquire);
}

bool SessionHealthEnabled() {
  return SessionHealthFlag().load(std::memory_order_acquire);
}

bool PerformanceTracesEnabled() {
  return PerformanceTracesFlag().load(std::memory_order_acquire);
}

bool ProductUsageEnabled() {
  return ProductUsageFlag().load(std::memory_order_acquire);
}

void SetConsent(bool allowed) {
  TelemetryPreferences prefs;
  if (allowed) {
    prefs.crash_reports = true;
    prefs.session_health = true;
  }
  SetPreferences(prefs);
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
      !CrashReportsFlag().load(std::memory_order_acquire) || message.empty()) {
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
      !CrashReportsFlag().load(std::memory_order_acquire) || message.empty()) {
    return false;
  }
  const std::string scrubbed = ScrubTelemetryText(message);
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

bool CaptureLog(LogLevel level, std::string_view logger,
                std::string_view message,
                std::initializer_list<MetricAttr> attrs) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !CrashReportsFlag().load(std::memory_order_acquire) ||
      IsDisabledByEnv() || message.empty()) {
    return false;
  }
  thread_local bool in_capture_log = false;
  if (in_capture_log) return false;
  struct ReentrancyGuard {
    bool& flag;
    ~ReentrancyGuard() { flag = false; }
  } guard{in_capture_log};
  in_capture_log = true;

  const sentry_level_t sentry_level =
      (level == LogLevel::kError) ? SENTRY_LEVEL_ERROR : SENTRY_LEVEL_WARNING;
  const std::string scrubbed = ScrubTelemetryText(message);
  sentry_value_t log_attrs = BuildMetricAttributes(attrs);
  if (!logger.empty()) {
    const std::string scrubbed_logger = ScrubTelemetryText(logger);
    sentry_value_set_by_key(
        log_attrs, "log.source",
        sentry_value_new_attribute(
            sentry_value_new_string_n(scrubbed_logger.data(),
                                      scrubbed_logger.size()),
            nullptr));
  }
  return sentry_log(sentry_level, scrubbed.c_str(), log_attrs) ==
         SENTRY_LOG_RETURN_SUCCESS;
#else
  (void)level;
  (void)logger;
  (void)message;
  (void)attrs;
  return false;
#endif
}

void EndSessionCrashed() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !SessionHealthFlag().load(std::memory_order_acquire)) {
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

// ---- ScopedSpan ----

ScopedSpan::~ScopedSpan() { Finish(); }

ScopedSpan::ScopedSpan(ScopedSpan&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)) {}

ScopedSpan& ScopedSpan::operator=(ScopedSpan&& other) noexcept {
  if (this != &other) {
    Finish();
    handle_ = std::exchange(other.handle_, nullptr);
  }
  return *this;
}

void ScopedSpan::SetTag(std::string_view key, std::string_view value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  const std::string scrubbed = ScrubHomePath(value);
  sentry_span_set_tag_n(static_cast<sentry_span_t*>(handle_), key.data(),
                        key.size(), scrubbed.data(), scrubbed.size());
#else
  (void)key;
  (void)value;
#endif
}

void ScopedSpan::SetData(std::string_view key, std::string_view value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  const std::string scrubbed = ScrubHomePath(value);
  sentry_span_set_data_n(
      static_cast<sentry_span_t*>(handle_), key.data(), key.size(),
      sentry_value_new_string_n(scrubbed.data(), scrubbed.size()));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedSpan::SetData(std::string_view key, int64_t value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  sentry_span_set_data_n(static_cast<sentry_span_t*>(handle_), key.data(),
                         key.size(), sentry_value_new_int64(value));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedSpan::SetData(std::string_view key, double value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  sentry_span_set_data_n(static_cast<sentry_span_t*>(handle_), key.data(),
                         key.size(), sentry_value_new_double(value));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedSpan::SetData(std::string_view key, bool value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  sentry_span_set_data_n(static_cast<sentry_span_t*>(handle_), key.data(),
                         key.size(), sentry_value_new_bool(value ? 1 : 0));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedSpan::SetStatus(SpanStatus status) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_) return;
  sentry_span_set_status(static_cast<sentry_span_t*>(handle_),
                         ToSentrySpanStatus(status));
#else
  (void)status;
#endif
}

ScopedSpan ScopedSpan::StartChild(std::string_view op,
                                  std::string_view description) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || !InitializedFlag().load(std::memory_order_acquire) ||
      !PerformanceTracesFlag().load(std::memory_order_acquire)) {
    return {};
  }
  const std::string scrubbed = ScrubHomePath(description);
  sentry_span_t* child = sentry_span_start_child_n(
      static_cast<sentry_span_t*>(handle_), op.data(), op.size(),
      scrubbed.empty() ? nullptr : scrubbed.data(), scrubbed.size());
  return ScopedSpan(child);
#else
  (void)op;
  (void)description;
  return {};
#endif
}

void ScopedSpan::Finish() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_) return;
  auto* span = static_cast<sentry_span_t*>(std::exchange(handle_, nullptr));
  if (InitializedFlag().load(std::memory_order_acquire) &&
      PerformanceTracesFlag().load(std::memory_order_acquire)) {
    sentry_span_finish(span);
  } else {
    sentry_span_discard(span);
  }
#else
  handle_ = nullptr;
#endif
}

void ScopedSpan::Discard() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_) return;
  auto* span = static_cast<sentry_span_t*>(std::exchange(handle_, nullptr));
  sentry_span_discard(span);
#else
  handle_ = nullptr;
#endif
}

// ---- ScopedTransaction ----

ScopedTransaction::ScopedTransaction(std::string_view name,
                                     std::string_view op) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !PerformanceTracesFlag().load(std::memory_order_acquire) ||
      name.empty() || op.empty()) {
    return;
  }
  const std::string scrubbed = ScrubTelemetryText(name);
  sentry_transaction_context_t* tx_ctx = sentry_transaction_context_new_n(
      scrubbed.data(), scrubbed.size(), op.data(), op.size());
  if (!tx_ctx) return;
  handle_ = sentry_transaction_start(tx_ctx, sentry_value_new_null());
  if (handle_) {
    SetTag("platform", NormalizedPlatform());
    SetTag("os.name", NormalizedOsName());
    SetTag("device.arch", NormalizedArchName());
  }
#else
  (void)name;
  (void)op;
#endif
}

ScopedTransaction::~ScopedTransaction() { Finish(); }

ScopedTransaction::ScopedTransaction(ScopedTransaction&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)) {}

ScopedTransaction& ScopedTransaction::operator=(
    ScopedTransaction&& other) noexcept {
  if (this != &other) {
    Finish();
    handle_ = std::exchange(other.handle_, nullptr);
  }
  return *this;
}

void ScopedTransaction::SetTag(std::string_view key, std::string_view value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  const std::string scrubbed = ScrubHomePath(value);
  sentry_transaction_set_tag_n(static_cast<sentry_transaction_t*>(handle_),
                               key.data(), key.size(), scrubbed.data(),
                               scrubbed.size());
#else
  (void)key;
  (void)value;
#endif
}

void ScopedTransaction::SetData(std::string_view key, std::string_view value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  const std::string scrubbed = ScrubHomePath(value);
  sentry_transaction_set_data_n(
      static_cast<sentry_transaction_t*>(handle_), key.data(), key.size(),
      sentry_value_new_string_n(scrubbed.data(), scrubbed.size()));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedTransaction::SetData(std::string_view key, int64_t value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  sentry_transaction_set_data_n(static_cast<sentry_transaction_t*>(handle_),
                                key.data(), key.size(),
                                sentry_value_new_int64(value));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedTransaction::SetData(std::string_view key, double value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  sentry_transaction_set_data_n(static_cast<sentry_transaction_t*>(handle_),
                                key.data(), key.size(),
                                sentry_value_new_double(value));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedTransaction::SetData(std::string_view key, bool value) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || key.empty()) return;
  sentry_transaction_set_data_n(static_cast<sentry_transaction_t*>(handle_),
                                key.data(), key.size(),
                                sentry_value_new_bool(value ? 1 : 0));
#else
  (void)key;
  (void)value;
#endif
}

void ScopedTransaction::SetStatus(SpanStatus status) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_) return;
  sentry_transaction_set_status(static_cast<sentry_transaction_t*>(handle_),
                                ToSentrySpanStatus(status));
#else
  (void)status;
#endif
}

ScopedSpan ScopedTransaction::StartChild(std::string_view op,
                                         std::string_view description) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_ || !InitializedFlag().load(std::memory_order_acquire) ||
      !PerformanceTracesFlag().load(std::memory_order_acquire)) {
    return {};
  }
  const std::string scrubbed = ScrubHomePath(description);
  sentry_span_t* child = sentry_transaction_start_child_n(
      static_cast<sentry_transaction_t*>(handle_), op.data(), op.size(),
      scrubbed.empty() ? nullptr : scrubbed.data(), scrubbed.size());
  return ScopedSpan(child);
#else
  (void)op;
  (void)description;
  return {};
#endif
}

void ScopedTransaction::Finish() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_) return;
  auto* tx =
      static_cast<sentry_transaction_t*>(std::exchange(handle_, nullptr));
  if (InitializedFlag().load(std::memory_order_acquire) &&
      PerformanceTracesFlag().load(std::memory_order_acquire)) {
    (void)sentry_transaction_finish(tx);
  } else {
    sentry_transaction_discard(tx);
  }
#else
  handle_ = nullptr;
#endif
}

void ScopedTransaction::Discard() {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!handle_) return;
  auto* tx =
      static_cast<sentry_transaction_t*>(std::exchange(handle_, nullptr));
  sentry_transaction_discard(tx);
#else
  handle_ = nullptr;
#endif
}

// ---- Product Usage Analytics (Sentry Metrics) ----

bool RecordUsageCount(std::string_view name, int64_t value,
                      std::initializer_list<MetricAttr> attrs) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ProductUsageFlag().load(std::memory_order_acquire) || name.empty()) {
    return false;
  }
  const std::string metric_name(name);
  return sentry_metrics_count(metric_name.c_str(), value,
                              BuildMetricAttributes(attrs)) ==
         SENTRY_METRICS_RESULT_SUCCESS;
#else
  (void)name;
  (void)value;
  (void)attrs;
  return false;
#endif
}

bool RecordUsageDistribution(std::string_view name, double value,
                             std::string_view unit,
                             std::initializer_list<MetricAttr> attrs) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ProductUsageFlag().load(std::memory_order_acquire) || name.empty() ||
      !std::isfinite(value)) {
    return false;
  }
  const std::string metric_name(name);
  const std::string unit_str(unit);
  return sentry_metrics_distribution(
             metric_name.c_str(), value,
             unit_str.empty() ? nullptr : unit_str.c_str(),
             BuildMetricAttributes(attrs)) == SENTRY_METRICS_RESULT_SUCCESS;
#else
  (void)name;
  (void)value;
  (void)unit;
  (void)attrs;
  return false;
#endif
}

bool RecordUsageGauge(std::string_view name, double value,
                      std::string_view unit,
                      std::initializer_list<MetricAttr> attrs) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) ||
      !ProductUsageFlag().load(std::memory_order_acquire) || name.empty() ||
      !std::isfinite(value)) {
    return false;
  }
  const std::string metric_name(name);
  const std::string unit_str(unit);
  return sentry_metrics_gauge(metric_name.c_str(), value,
                              unit_str.empty() ? nullptr : unit_str.c_str(),
                              BuildMetricAttributes(attrs)) ==
         SENTRY_METRICS_RESULT_SUCCESS;
#else
  (void)name;
  (void)value;
  (void)unit;
  (void)attrs;
  return false;
#endif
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
  const bool end_session = SessionHealthFlag().load(std::memory_order_acquire);
  ShutdownSdkLocked(/*end_session=*/end_session);
  State().has_config = false;
  State().config = Config{};
  State().pending_tags.clear();
#endif
}

}  // namespace Mercury::Sentry
