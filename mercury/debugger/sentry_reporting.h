// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * sentry_reporting.h
 *
 * Opt-in Sentry Native telemetry for Mercury Editor and Mercury Player / games:
 *   1. Crash & error reports (signals, std::terminate, errors, breadcrumbs)
 *   2. Session & release health (anonymous session status & platform metadata)
 *   3. Performance traces (Sentry transactions & child spans)
 *   4. Product usage analytics (anonymous Sentry metrics without PII/paths)
 *
 * Disabled until the user explicitly opts in and agrees to the current Privacy
 * Policy version, and always respects MERCURY_DISABLE_SENTRY=1, DO_NOT_TRACK=1,
 * or an explicit empty MERCURY_SENTRY_DSN.
 */
#ifndef MERCURY_DEBUGGER_SENTRY_REPORTING_H
#define MERCURY_DEBUGGER_SENTRY_REPORTING_H

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>

namespace Mercury::Sentry {

// Current Privacy Policy version (matches PRIVACY.md). Increment whenever
// PRIVACY.md materially changes what telemetry is collected so users are
// prompted once to review and re-agree to the updated policy.
inline constexpr int kCurrentPrivacyPolicyVersion = 5;

// Public URL to Mercury's Privacy Policy document.
inline constexpr std::string_view kPrivacyPolicyUrl =
    "https://github.com/siddhantmadhur/mercury-engine/blob/main/PRIVACY.md";

// Default Sentry DSN for Mercury Editor crash, trace & telemetry reports.
inline constexpr std::string_view kEditorDefaultDsn =
    "https://dbea1f225d8ad562e8251277e8ece18b@o4512579225845760.ingest.us."
    "sentry.io/4512579385491456";

// Default Sentry DSN for games built with Mercury Engine unless the game
// developer configures their own Sentry DSN or disables error reporting.
inline constexpr std::string_view kGamesDefaultDsn =
    "https://4be7aba72324fa16ab67364432d679ba@o4512579225845760.ingest.us."
    "sentry.io/4512579385556992";

inline constexpr uint64_t kDefaultFlushTimeoutMs = 2000;
inline constexpr uint64_t kShutdownTimeoutMs = 500;
inline constexpr double kDefaultTracesSampleRate = 1.0;

struct TelemetryPreferences {
  bool crash_reports = false;
  bool session_health = false;
  bool performance_traces = false;
  bool product_usage = false;

  constexpr bool AnyEnabled() const {
    return crash_reports || session_health || performance_traces ||
           product_usage;
  }

  constexpr bool operator==(const TelemetryPreferences&) const = default;
};

struct Config {
  std::string dsn;
  std::string release;
  std::string environment;
  std::string app_name;
  std::string component;
  // Optional opaque hashed installation ID (used ONLY for mercury-editor /
  // runtime_host when opted in; always ignored/empty for mercury-games so games
  // remain strictly anonymous).
  std::string user_id;
  std::filesystem::path database_path;
  // Granular opt-in preferences: all false until explicitly granted.
  TelemetryPreferences preferences{};
  // Legacy single-boolean consent (used by mercury_player and older callers):
  // when true and preferences.AnyEnabled() is false, enables crash_reports and
  // session_health only.
  bool consent_given = false;
  // Sample rate for performance traces in [0.0, 1.0] (overridable via
  // MERCURY_SENTRY_TRACES_SAMPLE_RATE).
  double traces_sample_rate = kDefaultTracesSampleRate;
  bool debug = false;
};

// Validates a Sentry DSN string. Empty is accepted (meaning "use Mercury
// default" in project settings). Non-empty values must match
// http(s)://<public_key>[:<secret>]@<host>[:<port>]/[<prefix>/]<numeric_id>
// with no whitespace, control characters, query, or fragment.
bool IsValidDsn(std::string_view dsn);

// True when error reporting is disabled by environment variables
// (MERCURY_DISABLE_SENTRY, DO_NOT_TRACK, or an explicitly empty
// MERCURY_SENTRY_DSN).
bool IsDisabledByEnv();

// Resolves the Sentry environment ("development" for dev builds, "production"
// otherwise, unless overridden explicitly or via MERCURY_SENTRY_ENVIRONMENT).
std::string ResolveEnvironment(std::string_view explicit_env,
                               std::string_view version);

// Resolves the traces sample rate in [0.0, 1.0], honoring
// MERCURY_SENTRY_TRACES_SAMPLE_RATE when set to a valid finite number.
double ResolveTracesSampleRate(
    double configured_rate = kDefaultTracesSampleRate);

// Refreshes the cached home directory path used by ScrubHomePath().
void RefreshHomeDirCache();

// Normalized platform ("darwin/arm64", "linux/amd64", "windows/amd64", etc.),
// OS name ("macOS", "Linux", "Windows"), and device architecture ("arm64",
// "amd64") matching Mercury Editor & CLI telemetry.
std::string_view NormalizedPlatform();
std::string_view NormalizedOsName();
std::string_view NormalizedArchName();

// Replaces the current user's home directory ($HOME / %USERPROFILE%) with "~"
// so local usernames and personal paths are not sent in tags, breadcrumbs,
// traces, or metrics.
std::string ScrubHomePath(std::string_view input);

// Testable overload that scrubs `home_override` instead of the cached home dir.
std::string ScrubHomePath(std::string_view input,
                          std::string_view home_override);

// Scrubs $HOME / %USERPROFILE%, /private/tmp, /tmp, and sensitive tokens or
// URL credentials from error messages, structured Sentry Logs, and attributes.
std::string ScrubTelemetryText(std::string_view input);

// Testable overload of ScrubTelemetryText with an explicit home directory.
std::string ScrubTelemetryText(std::string_view input,
                               std::string_view home_override);

// Scrubs a loaded module or debug file path (debug_meta.images[].code_file /
// debug_file): reduces paths under the user's home directory or a project
// .mercury directory to their basename while leaving system library paths
// intact.
std::string ScrubModulePath(std::string_view path);

// Builds an isolated per-game/per-DSN Sentry database directory under
// `base_dir` (e.g. `<base_dir>/<sanitized_slug>-<fnv1a64_hex>`) so queued
// crash envelopes from one game or DSN can never be uploaded to another.
std::filesystem::path GameDatabasePath(const std::filesystem::path& base_dir,
                                       std::string_view game_identifier,
                                       std::string_view effective_dsn);

// Resolves the effective Sentry DSN for a game project: empty when disabled,
// custom_dsn when provided by the developer, else kGamesDefaultDsn (unless
// MERCURY_NO_DEFAULT_SENTRY is set).
std::string ResolveGameDsn(bool enabled, std::string_view custom_dsn);

// Configures Sentry Native with strict opt-in consent enforcement. When no
// telemetry categories are enabled, the config is stored and sentry-native is
// NOT started until SetPreferences() or SetConsent(true) enables at least one
// category (avoiding background threads, installation_id creation, and
// pre-revocation uploads). Returns true if sentry-native was initialized
// immediately.
bool Init(const Config& config);

// Dynamically updates the 4 granular telemetry toggles. Enabling at least one
// category lazily initializes sentry-native (unless disabled by env); disabling
// all 4 revokes consent and shuts down sentry-native cleanly.
void SetPreferences(const TelemetryPreferences& prefs);
TelemetryPreferences GetPreferences();

bool CrashReportsEnabled();
bool SessionHealthEnabled();
bool PerformanceTracesEnabled();
bool ProductUsageEnabled();

// Legacy convenience toggle: SetConsent(true) enables crash_reports and
// session_health; SetConsent(false) disables all 4 categories.
void SetConsent(bool allowed);
bool HasConsent();
bool IsInitialized();

// Attaches a key/value tag to the active Sentry scope (replayed on lazy init).
void SetTag(std::string_view key, std::string_view value);

// Records a breadcrumb on the active Sentry scope (no-op unless initialized and
// crash_reports is enabled).
void AddBreadcrumb(std::string_view category, std::string_view message);

struct MetricAttr {
  std::string_view key;
  std::string_view value;
};

// Severity for opt-in structured Sentry Logs (only warn/error are forwarded,
// strictly gated on crash_reports consent and env opt-outs).
enum class LogLevel {
  kWarn,
  kError,
};

// Captures an error event with a native stack trace when initialized and
// crash_reports is enabled. Returns true if an event was submitted.
bool CaptureError(std::string_view logger, std::string_view message);

// Forwards a scrubbed warn/error structured log via sentry-native's Logs API
// when initialized, crash_reports is enabled, and env opt-outs are absent.
bool CaptureLog(LogLevel level, std::string_view logger,
                std::string_view message,
                std::initializer_list<MetricAttr> attrs = {});

// Marks the active release-health session as crashed (used by std::terminate
// before suppressing the follow-up SIGABRT signal crash).
void EndSessionCrashed();

// Suppresses the next signal crash event captured by the inproc handler (used
// right before std::abort() in std::terminate after CaptureError already sent
// the exception details, preventing duplicate events). Async-signal-safe.
void SuppressNextSignalCrash();

// ---- Performance Tracing (guarded by performance_traces) ----

enum class SpanStatus {
  kOk,
  kError,
  kCancelled,
  kUnknown,
};

class ScopedTransaction;

class ScopedSpan {
 public:
  ScopedSpan() = default;
  ~ScopedSpan();
  ScopedSpan(ScopedSpan&& other) noexcept;
  ScopedSpan& operator=(ScopedSpan&& other) noexcept;
  ScopedSpan(const ScopedSpan&) = delete;
  ScopedSpan& operator=(const ScopedSpan&) = delete;

  explicit operator bool() const { return handle_ != nullptr; }

  void SetTag(std::string_view key, std::string_view value);
  void SetData(std::string_view key, std::string_view value);
  void SetData(std::string_view key, int64_t value);
  void SetData(std::string_view key, double value);
  void SetData(std::string_view key, bool value);
  void SetStatus(SpanStatus status);

  ScopedSpan StartChild(std::string_view op, std::string_view description = {});
  void Finish();
  void Discard();

 private:
  friend class ScopedTransaction;
  explicit ScopedSpan(void* handle) : handle_(handle) {}
  void* handle_ = nullptr;
};

class ScopedTransaction {
 public:
  ScopedTransaction() = default;
  ScopedTransaction(std::string_view name, std::string_view op);
  ~ScopedTransaction();
  ScopedTransaction(ScopedTransaction&& other) noexcept;
  ScopedTransaction& operator=(ScopedTransaction&& other) noexcept;
  ScopedTransaction(const ScopedTransaction&) = delete;
  ScopedTransaction& operator=(const ScopedTransaction&) = delete;

  explicit operator bool() const { return handle_ != nullptr; }

  void SetTag(std::string_view key, std::string_view value);
  void SetData(std::string_view key, std::string_view value);
  void SetData(std::string_view key, int64_t value);
  void SetData(std::string_view key, double value);
  void SetData(std::string_view key, bool value);
  void SetStatus(SpanStatus status);

  ScopedSpan StartChild(std::string_view op, std::string_view description = {});
  void Finish();
  void Discard();

 private:
  void* handle_ = nullptr;
};

// ---- Product Usage Analytics via Sentry Metrics (guarded by product_usage) --

bool RecordUsageCount(std::string_view name, int64_t value = 1,
                      std::initializer_list<MetricAttr> attrs = {});
bool RecordUsageDistribution(std::string_view name, double value,
                             std::string_view unit = {},
                             std::initializer_list<MetricAttr> attrs = {});
bool RecordUsageGauge(std::string_view name, double value,
                      std::string_view unit = {},
                      std::initializer_list<MetricAttr> attrs = {});

// Flushes buffered events, traces, and metrics up to timeout_ms milliseconds.
bool Flush(uint64_t timeout_ms = kDefaultFlushTimeoutMs);

// Flushes and shuts down the Sentry SDK cleanly.
void Shutdown();

// RAII guard that guarantees Shutdown() runs when a scope exits.
class ScopedSession {
 public:
  ScopedSession() = default;
  ~ScopedSession() { Shutdown(); }
  ScopedSession(const ScopedSession&) = delete;
  ScopedSession& operator=(const ScopedSession&) = delete;
};

}  // namespace Mercury::Sentry

#endif  // MERCURY_DEBUGGER_SENTRY_REPORTING_H
