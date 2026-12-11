// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * sentry_reporting.h
 *
 * Opt-in Sentry Native error reporting and basic anonymous telemetry (OS,
 * architecture, version, and release-health sessions) for Mercury Editor and
 * Mercury Player / games. Disabled until the user explicitly opts in, and
 * always respects MERCURY_DISABLE_SENTRY=1, DO_NOT_TRACK=1, or an explicit
 * empty MERCURY_SENTRY_DSN.
 */
#ifndef MERCURY_DEBUGGER_SENTRY_REPORTING_H
#define MERCURY_DEBUGGER_SENTRY_REPORTING_H

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Mercury::Sentry {

// Default Sentry DSN for Mercury Editor crash & error reports.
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

struct Config {
  std::string dsn;
  std::string release;
  std::string environment;
  std::string app_name;
  std::string component;
  std::filesystem::path database_path;
  // Opt-in consent: disabled (false) until explicitly granted by the user.
  bool consent_given = false;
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

// Refreshes the cached home directory path used by ScrubHomePath().
void RefreshHomeDirCache();

// Replaces the current user's home directory ($HOME / %USERPROFILE%) with "~"
// so local usernames and personal paths are not sent in tags or breadcrumbs.
std::string ScrubHomePath(std::string_view input);

// Testable overload that scrubs `home_override` instead of the cached home dir.
std::string ScrubHomePath(std::string_view input,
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

// Configures Sentry Native with strict opt-in consent enforcement. When
// config.consent_given is false, the config is stored and sentry-native is NOT
// started until SetConsent(true) is called (avoiding background threads,
// installation_id creation, and pre-revocation uploads). Returns true if
// sentry-native was initialized immediately.
bool Init(const Config& config);

// Dynamically grants or revokes user consent for uploading error/crash reports.
// Granting consent lazily initializes sentry-native if configured and not
// disabled by environment variables; revoking shuts down sentry-native cleanly.
void SetConsent(bool allowed);
bool HasConsent();
bool IsInitialized();

// Attaches a key/value tag to the active Sentry scope (replayed on lazy init).
void SetTag(std::string_view key, std::string_view value);

// Records a breadcrumb on the active Sentry scope (no-op if uninitialized or
// consent has not been granted).
void AddBreadcrumb(std::string_view category, std::string_view message);

// Captures an error event with a native stack trace when initialized and
// consent has been granted. Returns true if an event was submitted.
bool CaptureError(std::string_view logger, std::string_view message);

// Marks the active release-health session as crashed (used by std::terminate
// before suppressing the follow-up SIGABRT signal crash).
void EndSessionCrashed();

// Suppresses the next signal crash event captured by the inproc handler (used
// right before std::abort() in std::terminate after CaptureError already sent
// the exception details, preventing duplicate events). Async-signal-safe.
void SuppressNextSignalCrash();

// Flushes buffered events up to timeout_ms milliseconds.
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
