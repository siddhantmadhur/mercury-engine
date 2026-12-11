// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "debugger/sentry_reporting.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string>
#include <system_error>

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

std::string HomeDirString() {
#if defined(_WIN32)
  const char* home = std::getenv("USERPROFILE");
#else
  const char* home = std::getenv("HOME");
#endif
  if (!home || !*home) return {};
  std::string h(home);
  while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) {
    h.pop_back();
  }
  return h;
}

#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
sentry_value_t OnCrashHook(const sentry_ucontext_t* /*uctx*/,
                           sentry_value_t event, sentry_hint_t* /*hint*/,
                           void* /*user_data*/) {
  if (SuppressNextCrashFlag().exchange(false, std::memory_order_acq_rel)) {
    sentry_value_decref(event);
    return sentry_value_new_null();
  }
  return event;
}

sentry_value_t BeforeSendHook(sentry_value_t event, sentry_hint_t* /*hint*/,
                              void* /*user_data*/) {
  if (sentry_value_get_type(event) != SENTRY_VALUE_TYPE_OBJECT) return event;
  sentry_value_t msg = sentry_value_get_by_key(event, "message");
  if (sentry_value_get_type(msg) == SENTRY_VALUE_TYPE_OBJECT) {
    sentry_value_t formatted = sentry_value_get_by_key(msg, "formatted");
    if (sentry_value_get_type(formatted) == SENTRY_VALUE_TYPE_STRING) {
      const char* raw = sentry_value_as_string(formatted);
      if (raw && *raw) {
        const std::string scrubbed = ScrubHomePath(raw);
        if (scrubbed != raw) {
          sentry_value_set_by_key(
              msg, "formatted",
              sentry_value_new_string_n(scrubbed.data(), scrubbed.size()));
        }
      }
    }
  }
  return event;
}
#endif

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

  const size_t at_pos = rest.find('@');
  if (at_pos == std::string_view::npos || at_pos == 0) return false;

  const std::string_view host_and_path = rest.substr(at_pos + 1);
  const size_t slash_pos = host_and_path.find('/');
  if (slash_pos == std::string_view::npos || slash_pos == 0) return false;

  const std::string_view project_path = host_and_path.substr(slash_pos + 1);
  if (project_path.empty()) return false;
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

std::string ScrubHomePath(std::string_view input) {
  const std::string home = HomeDirString();
  if (home.empty() || input.empty()) return std::string(input);
  std::string out(input);
  size_t pos = 0;
  while ((pos = out.find(home, pos)) != std::string::npos) {
    out.replace(pos, home.size(), "~");
    pos += 1;
  }
  return out;
}

std::string ResolveGameDsn(bool enabled, std::string_view custom_dsn) {
  if (!enabled) return {};
  const std::string trimmed = Trim(custom_dsn);
  if (!trimmed.empty()) {
    return IsValidDsn(trimmed) ? trimmed : std::string();
  }
  return std::string(kGamesDefaultDsn);
}

bool Init(const Config& config) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  std::lock_guard lock(StateMutex());
  if (InitializedFlag().load(std::memory_order_acquire)) {
    return true;
  }
  if (IsDisabledByEnv()) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  std::string effective_dsn = Trim(config.dsn);
  if (const char* env_dsn = std::getenv("MERCURY_SENTRY_DSN")) {
    const std::string trimmed = Trim(env_dsn);
    if (!trimmed.empty()) effective_dsn = trimmed;
  }
  if (effective_dsn.empty() || !IsValidDsn(effective_dsn)) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  sentry_options_t* options = sentry_options_new();
  if (!options) return false;

  sentry_options_set_dsn(options, effective_dsn.c_str());
  if (!config.release.empty()) {
    sentry_options_set_release(options, config.release.c_str());
  }
  const std::string env =
      ResolveEnvironment(config.environment, config.release);
  sentry_options_set_environment(options, env.c_str());

  if (!config.database_path.empty()) {
    std::error_code ec;
    fs::create_directories(config.database_path, ec);
    sentry_options_set_database_path(options,
                                     config.database_path.string().c_str());
  }

  // Strictly opt-in error reporting and basic anonymous telemetry:
  // - Require explicit user consent (default false; grantable/revocable live).
  // - Start a release-health session only once consent is granted.
  // - Keep performance tracing disabled.
  sentry_options_set_require_user_consent(options, 1);
  sentry_options_set_auto_session_tracking(options, 0);
  sentry_options_set_traces_sample_rate(options, 0.0);
  sentry_options_set_attach_stacktrace(options, 1);
  sentry_options_set_shutdown_timeout(options, kDefaultFlushTimeoutMs);
  sentry_options_set_before_send(options, &BeforeSendHook, nullptr);
  sentry_options_set_on_crash(options, &OnCrashHook, nullptr);
  SuppressNextCrashFlag().store(false, std::memory_order_release);

  const bool debug = config.debug || IsTruthyEnv("MERCURY_SENTRY_DEBUG");
  sentry_options_set_debug(options, debug ? 1 : 0);

  if (sentry_init(options) != 0) {
    ConsentFlag().store(false, std::memory_order_release);
    return false;
  }

  InitializedFlag().store(true, std::memory_order_release);
  if (config.consent_given) {
    sentry_user_consent_give();
    ConsentFlag().store(true, std::memory_order_release);
    if (!SessionActiveFlag().exchange(true, std::memory_order_acq_rel)) {
      sentry_start_session();
    }
  } else {
    sentry_user_consent_revoke();
    ConsentFlag().store(false, std::memory_order_release);
  }

  if (!config.component.empty()) {
    sentry_set_tag("component", config.component.c_str());
  }
  if (!config.app_name.empty()) {
    sentry_set_tag("app_name", config.app_name.c_str());
  }
  sentry_set_tag("os_name", PlatformName());
  sentry_set_tag("arch", ArchName());
  return true;
#else
  (void)config;
  return false;
#endif
}

void SetConsent(bool allowed) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  std::lock_guard lock(StateMutex());
  ConsentFlag().store(allowed, std::memory_order_release);
  if (!InitializedFlag().load(std::memory_order_acquire)) return;
  if (allowed) {
    sentry_user_consent_give();
    if (!SessionActiveFlag().exchange(true, std::memory_order_acq_rel)) {
      sentry_start_session();
    }
  } else {
    if (SessionActiveFlag().exchange(false, std::memory_order_acq_rel)) {
      sentry_end_session();
    }
    sentry_user_consent_revoke();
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
  if (!InitializedFlag().load(std::memory_order_acquire) || key.empty()) return;
  const std::string scrubbed = ScrubHomePath(value);
  sentry_set_tag_n(key.data(), key.size(), scrubbed.data(), scrubbed.size());
#else
  (void)key;
  (void)value;
#endif
}

void AddBreadcrumb(std::string_view category, std::string_view message) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire) || message.empty()) {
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

void SuppressNextSignalCrash() {
  SuppressNextCrashFlag().store(true, std::memory_order_release);
}

bool Flush(uint64_t timeout_ms) {
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  if (!InitializedFlag().load(std::memory_order_acquire)) return true;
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
  if (!InitializedFlag().exchange(false, std::memory_order_acq_rel)) return;
  if (SessionActiveFlag().exchange(false, std::memory_order_acq_rel)) {
    sentry_end_session();
  }
  ConsentFlag().store(false, std::memory_order_release);
  sentry_close();
#endif
}

}  // namespace Mercury::Sentry
