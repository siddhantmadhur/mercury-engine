// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "debugger/sentry_reporting.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <string>

#include "player/player.h"
#include "project/project.h"
#include "test_cook_helper.h"
#include "test_env.h"

namespace Mercury {
namespace {

namespace fs = std::filesystem;
using EnvGuard = Mercury::test::ScopedEnvVar;

TEST(SentryReportingTest, ValidatesDsnStrings) {
  EXPECT_TRUE(Sentry::IsValidDsn(""));
  EXPECT_TRUE(Sentry::IsValidDsn(Sentry::kEditorDefaultDsn));
  EXPECT_TRUE(Sentry::IsValidDsn(Sentry::kGamesDefaultDsn));
  EXPECT_TRUE(Sentry::IsValidDsn("http://abc123@localhost:9000/1"));
  EXPECT_TRUE(
      Sentry::IsValidDsn("https://key:secret@sentry.example.com/sub/42"));
  EXPECT_TRUE(Sentry::IsValidDsn("http://abc123@[::1]:9000/7"));

  EXPECT_FALSE(Sentry::IsValidDsn("not-a-url"));
  EXPECT_FALSE(Sentry::IsValidDsn("ftp://key@sentry.io/123"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://sentry.io/123"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://@sentry.io/123"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/123 extra"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/123\n"));
  // Tightened validation (#586): reject malformed DSNs sentry-native drops.
  EXPECT_FALSE(Sentry::IsValidDsn("https://sentry.io/path/@foo"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://:secret@sentry.io/1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key:@sentry.io/1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/?a=1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/1?a=1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/1#frag"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io/notanumber"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@@sentry.io/1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@/1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io:0/1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io:99999/1"));
  EXPECT_FALSE(Sentry::IsValidDsn("https://key@sentry.io:abc/1"));
}

TEST(SentryReportingTest, ResolvesGameDsnWithMercuryDefaultAndOptOut) {
  EnvGuard no_default("MERCURY_NO_DEFAULT_SENTRY", std::nullopt);
  EXPECT_EQ(Sentry::ResolveGameDsn(true, ""),
            std::string(Sentry::kGamesDefaultDsn));
  EXPECT_EQ(Sentry::ResolveGameDsn(false, ""), "");
  EXPECT_EQ(Sentry::ResolveGameDsn(false, "https://dev@example.com/42"), "");
  EXPECT_EQ(Sentry::ResolveGameDsn(true, "  https://dev@example.com/42  "),
            "https://dev@example.com/42");
  EXPECT_EQ(Sentry::ResolveGameDsn(true, "invalid-dsn"), "");

  // MERCURY_NO_DEFAULT_SENTRY=1 blocks fallback to Mercury's default games DSN
  // while still letting a developer test their own custom sentry_dsn.
  EnvGuard block_default("MERCURY_NO_DEFAULT_SENTRY", std::string("1"));
  EXPECT_EQ(Sentry::ResolveGameDsn(true, ""), "");
  EXPECT_EQ(Sentry::ResolveGameDsn(true, "https://dev@example.com/42"),
            "https://dev@example.com/42");
}

TEST(SentryReportingTest, ResolvesEnvironment) {
  EnvGuard g1("MERCURY_SENTRY_ENVIRONMENT", std::nullopt);
  EnvGuard g2("SENTRY_ENVIRONMENT", std::string("foreign-app"));

  EXPECT_EQ(Sentry::ResolveEnvironment("staging", "1.0.1"), "staging");
  EXPECT_EQ(Sentry::ResolveEnvironment("", "1.0.1-dev.abc"), "development");
  EXPECT_EQ(Sentry::ResolveEnvironment("", "dev"), "development");
  // Generic SENTRY_ENVIRONMENT must be ignored so host env vars don't leak.
  EXPECT_EQ(Sentry::ResolveEnvironment("", "1.0.1"), "production");

  EnvGuard g3("MERCURY_SENTRY_ENVIRONMENT", std::string("qa"));
  EXPECT_EQ(Sentry::ResolveEnvironment("", "1.0.1"), "qa");
}

TEST(SentryReportingTest, ScrubsHomeDirectoryFromPaths) {
#if defined(_WIN32)
  {
    EnvGuard home_guard("USERPROFILE", std::string("C:\\Users\\alice"));
    Sentry::RefreshHomeDirCache();
    EXPECT_EQ(Sentry::ScrubHomePath("failed at C:\\Users\\alice\\proj\\a.mmap"),
              "failed at ~\\proj\\a.mmap");
    EXPECT_EQ(Sentry::ScrubHomePath("failed at C:/Users/Alice/proj/a.mmap"),
              "failed at ~/proj/a.mmap");
  }
#else
  {
    EnvGuard home_guard("HOME", std::string("/Users/alice"));
    Sentry::RefreshHomeDirCache();
    EXPECT_EQ(Sentry::ScrubHomePath("failed at /Users/alice/proj/a.mmap"),
              "failed at ~/proj/a.mmap");
  }
  {
    // Root-only HOME="/" must never corrupt path slashes (#586).
    EnvGuard home_guard("HOME", std::string("/"));
    Sentry::RefreshHomeDirCache();
    EXPECT_EQ(Sentry::ScrubHomePath("res://Content/Maps/main.mmap"),
              "res://Content/Maps/main.mmap");
  }
#endif
  Sentry::RefreshHomeDirCache();

  // Path-separator boundary checks: /Users/al must not match /Users/alice.
  EXPECT_EQ(Sentry::ScrubHomePath("/Users/alice/proj/a.mmap", "/Users/al"),
            "/Users/alice/proj/a.mmap");
  EXPECT_EQ(Sentry::ScrubHomePath("/Users/al/proj/a.mmap", "/Users/al"),
            "~/proj/a.mmap");
  EXPECT_EQ(Sentry::ScrubHomePath("/Users/al", "/Users/al"), "~");
  EXPECT_EQ(Sentry::ScrubHomePath("(/Users/al)", "/Users/al"), "(~)");
  EXPECT_EQ(Sentry::ScrubHomePath("dir=/Users/al, next", "/Users/al"),
            "dir=~, next");

  // Root-only paths (POSIX & Windows drive root) are ignored.
  EXPECT_EQ(Sentry::ScrubHomePath("res://Content/Maps/main.mmap", "/"),
            "res://Content/Maps/main.mmap");
  EXPECT_EQ(Sentry::ScrubHomePath("C:\\foo\\bar", "C:\\"), "C:\\foo\\bar");

  // Windows paths match both '/' and '\\' case-insensitively with boundaries.
  EXPECT_EQ(Sentry::ScrubHomePath("at C:/Users/Alice/proj/a.mmap",
                                  "C:\\Users\\Alice"),
            "at ~/proj/a.mmap");
  EXPECT_EQ(Sentry::ScrubHomePath("at c:\\users\\alice\\proj\\a.mmap",
                                  "C:\\Users\\Alice"),
            "at ~\\proj\\a.mmap");
  EXPECT_EQ(Sentry::ScrubHomePath("at C:\\Users\\AliceSmith\\proj",
                                  "C:\\Users\\Alice"),
            "at C:\\Users\\AliceSmith\\proj");
}

TEST(SentryReportingTest, ScrubsModulePaths) {
#if !defined(_WIN32)
  {
    EnvGuard home_guard("HOME", std::string("/Users/alice"));
    Sentry::RefreshHomeDirCache();
    EXPECT_EQ(Sentry::ScrubModulePath(
                  "/Users/alice/projects/secret/.mercury/systems/libext.dylib"),
              "libext.dylib");
    EXPECT_EQ(Sentry::ScrubModulePath(
                  "/Volumes/Work/secret/.mercury/systems/libext.dylib"),
              "libext.dylib");
    EXPECT_EQ(Sentry::ScrubModulePath("/usr/lib/system/libsystem_c.dylib"),
              "/usr/lib/system/libsystem_c.dylib");
  }
#endif
  Sentry::RefreshHomeDirCache();
}

TEST(SentryReportingTest, NamespacesGameDatabasePathPerGameAndDsn) {
  const fs::path base = fs::path("/tmp/sentry/player");
  const fs::path a1 = Sentry::GameDatabasePath(base, "com.studio.gameA",
                                               "https://key1@sentry.io/111");
  const fs::path a2 = Sentry::GameDatabasePath(base, "com.studio.gameA",
                                               "https://key2@sentry.io/222");
  const fs::path b1 = Sentry::GameDatabasePath(base, "com.studio.gameB",
                                               "https://key1@sentry.io/111");
  const fs::path a1_again = Sentry::GameDatabasePath(
      base, "com.studio.gameA", "https://key1@sentry.io/111");

  EXPECT_EQ(a1, a1_again);
  EXPECT_NE(a1, a2);
  EXPECT_NE(a1, b1);
  EXPECT_EQ(a1.parent_path(), base);

  // Path traversal characters must be sanitized within base_dir.
  const fs::path escaped = Sentry::GameDatabasePath(
      base, "../../Evil Game!!", "https://key1@sentry.io/111");
  EXPECT_EQ(escaped.parent_path(), base);
  EXPECT_EQ(escaped.filename().string().find(".."), std::string::npos);
  EXPECT_EQ(escaped.filename().string().find('/'), std::string::npos);
}

TEST(SentryReportingTest, RespectsOptOutEnvironmentVariables) {
  {
    EnvGuard g1("MERCURY_DISABLE_SENTRY", std::string("1"));
    EnvGuard g2("DO_NOT_TRACK", std::nullopt);
    EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);
    EXPECT_TRUE(Sentry::IsDisabledByEnv());
  }
  {
    EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
    EnvGuard g2("DO_NOT_TRACK", std::string("true"));
    EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);
    EXPECT_TRUE(Sentry::IsDisabledByEnv());
  }
  {
    EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
    EnvGuard g2("DO_NOT_TRACK", std::nullopt);
    EnvGuard g3("MERCURY_SENTRY_DSN", std::string(""));
    EXPECT_TRUE(Sentry::IsDisabledByEnv());
  }
  {
    EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
    EnvGuard g2("DO_NOT_TRACK", std::nullopt);
    EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);
    EXPECT_FALSE(Sentry::IsDisabledByEnv());
  }
}

TEST(SentryReportingTest, LazyInitAndConsentRevocationLifecycle) {
  EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
  EnvGuard g2("DO_NOT_TRACK", std::nullopt);
  EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);

  const Mercury::test::ScopedTempDir temp("mercury_sentry_unit_test");
  const fs::path db_dir = temp.Path() / "db";
  std::error_code ec;

  Sentry::Config cfg;
  // Opt-in by default: consent_given must default to false.
  EXPECT_FALSE(cfg.consent_given);
  // Local loopback placeholder DSN; consent is false so nothing is uploaded.
  cfg.dsn = "http://testkey@127.0.0.1:9/1";
  cfg.release = "mercury-test@1.0.1-dev";
  cfg.environment = "test";
  cfg.app_name = "mercury_test";
  cfg.component = "test";
  cfg.database_path = db_dir;

  // Lazy init (#586): Init() with consent_given == false must NOT start
  // sentry-native or touch the database directory / installation_id on disk.
  EXPECT_FALSE(Sentry::Init(cfg));
  EXPECT_FALSE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::HasConsent());
  EXPECT_FALSE(fs::exists(db_dir, ec));
  EXPECT_FALSE(Sentry::CaptureError("test", "should not send without consent"));

  // Granting consent lazily initializes sentry-native.
  Sentry::SetConsent(true);
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  EXPECT_TRUE(Sentry::IsInitialized());
  EXPECT_TRUE(Sentry::HasConsent());
#endif

  // Revoking consent shuts down sentry-native cleanly while keeping stored
  // config so the user can opt back in during the same session.
  Sentry::SetConsent(false);
  EXPECT_FALSE(Sentry::HasConsent());
  EXPECT_FALSE(Sentry::IsInitialized());

#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  Sentry::SetConsent(true);
  EXPECT_TRUE(Sentry::IsInitialized());
  EXPECT_TRUE(Sentry::HasConsent());
#endif

  Sentry::Shutdown();
  EXPECT_FALSE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::HasConsent());
}

TEST(SentryReportingTest, SetConsentRespectsDoNotTrack) {
  EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
  EnvGuard g2("DO_NOT_TRACK", std::string("1"));
  EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);

  const Mercury::test::ScopedTempDir temp("mercury_sentry_dnt_test");
  const fs::path db_dir = temp.Path() / "db";
  std::error_code ec;

  Sentry::Config cfg;
  cfg.dsn = "http://testkey@127.0.0.1:9/1";
  cfg.release = "mercury-test@1.0.1-dev";
  cfg.environment = "test";
  cfg.database_path = db_dir;
  cfg.consent_given = true;

  EXPECT_FALSE(Sentry::Init(cfg));
  EXPECT_FALSE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::HasConsent());

  // Calling SetConsent(true) while DO_NOT_TRACK=1 must keep HasConsent() false.
  Sentry::SetConsent(true);
  EXPECT_FALSE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::HasConsent());
  EXPECT_FALSE(fs::exists(db_dir, ec));

  Sentry::Shutdown();
}

TEST(SentryReportingTest, ProjectPersistsCrashReportingSettings) {
  const Mercury::test::ScopedTempDir temp("mercury_proj_sentry_test");
  const fs::path mproj = temp.Path() / "demo.mproj";

  auto created = Project::Create(mproj, "Demo");
  ASSERT_NE(created, nullptr);
  // Opt-in by default: enabled = false, custom DSN empty.
  EXPECT_FALSE(created->GetCrashReportingEnabled());
  EXPECT_TRUE(created->GetCrashReportingSentryDsn().empty());

  EXPECT_FALSE(created->SetCrashReportingSentryDsn("not-a-valid-dsn"));
  EXPECT_TRUE(created->GetCrashReportingSentryDsn().empty());

  const std::string custom =
      "https://abcdef123456@o999999.ingest.us.sentry.io/123456";
  EXPECT_TRUE(created->SetCrashReportingSentryDsn("  " + custom + "  "));
  created->SetCrashReportingEnabled(true);
  ASSERT_TRUE(created->Save());

  std::string err;
  ASSERT_TRUE(Mercury::test::CookProject(temp.Path(), &err, true)) << err;
  auto loaded = Project::Load(mproj, &err);
  ASSERT_NE(loaded, nullptr) << err;
  EXPECT_TRUE(loaded->GetCrashReportingEnabled());
  EXPECT_EQ(loaded->GetCrashReportingSentryDsn(), custom);

  // Disabling must persist even if an invalid DSN update is rejected (#579).
  loaded->SetCrashReportingEnabled(false);
  EXPECT_FALSE(loaded->SetCrashReportingSentryDsn("not-valid"));
  ASSERT_TRUE(loaded->Save());
  ASSERT_TRUE(Mercury::test::CookProject(temp.Path(), &err, true)) << err;
  auto reloaded = Project::Load(mproj, &err);
  ASSERT_NE(reloaded, nullptr) << err;
  EXPECT_FALSE(reloaded->GetCrashReportingEnabled());
}

TEST(SentryReportingTest, PlayerArgsParsesNoCrashReportingFlag) {
  char arg0[] = "mercury_player";
  char arg1[] = "--no-crash-reporting";
  char* argv[] = {arg0, arg1};
  const PlayerArgs parsed = ParsePlayerArgs(2, argv, false);
  EXPECT_TRUE(parsed.no_crash_reporting);
  EXPECT_TRUE(parsed.unknown_option.empty());
  EXPECT_TRUE(parsed.option_error.empty());
}

TEST(SentryReportingTest, ResolvesTracesSampleRateAndClamps) {
  {
    EnvGuard g("MERCURY_SENTRY_TRACES_SAMPLE_RATE", std::nullopt);
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(1.0), 1.0);
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(0.25), 0.25);
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(-0.5), 0.0);
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(2.5), 1.0);
  }
  {
    EnvGuard g("MERCURY_SENTRY_TRACES_SAMPLE_RATE", std::string("0.4"));
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(1.0), 0.4);
  }
  {
    EnvGuard g("MERCURY_SENTRY_TRACES_SAMPLE_RATE", std::string("invalid"));
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(0.75), 0.75);
  }
  {
    EnvGuard g("MERCURY_SENTRY_TRACES_SAMPLE_RATE", std::string("99.0"));
    EXPECT_DOUBLE_EQ(Sentry::ResolveTracesSampleRate(0.5), 1.0);
  }
}

TEST(SentryReportingTest, GranularTelemetryCategoriesGateIndependently) {
  EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
  EnvGuard g2("DO_NOT_TRACK", std::nullopt);
  EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);

  EXPECT_GE(Sentry::kCurrentPrivacyPolicyVersion, 2);

  const Mercury::test::ScopedTempDir temp("mercury_sentry_granular_test");
  const fs::path db_dir = temp.Path() / "db";
  std::error_code ec;

  Sentry::Config cfg;
  cfg.dsn = "http://testkey@127.0.0.1:9/1";
  cfg.release = "mercury-test@1.0.2-dev";
  cfg.environment = "test";
  cfg.app_name = "mercury_test";
  cfg.component = "editor";
  cfg.database_path = db_dir;
  EXPECT_FALSE(cfg.preferences.AnyEnabled());

  // All 4 off -> SDK does not initialize.
  EXPECT_FALSE(Sentry::Init(cfg));
  EXPECT_FALSE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::HasConsent());
  EXPECT_FALSE(Sentry::CrashReportsEnabled());
  EXPECT_FALSE(Sentry::SessionHealthEnabled());
  EXPECT_FALSE(Sentry::PerformanceTracesEnabled());
  EXPECT_FALSE(Sentry::ProductUsageEnabled());

  // Enable ONLY performance_traces: traces work, crashes/usage stay blocked.
  Sentry::TelemetryPreferences traces_only;
  traces_only.performance_traces = true;
  Sentry::SetPreferences(traces_only);
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  EXPECT_TRUE(Sentry::IsInitialized());
  EXPECT_TRUE(Sentry::HasConsent());
  EXPECT_FALSE(Sentry::CrashReportsEnabled());
  EXPECT_FALSE(Sentry::SessionHealthEnabled());
  EXPECT_TRUE(Sentry::PerformanceTracesEnabled());
  EXPECT_FALSE(Sentry::ProductUsageEnabled());
  EXPECT_FALSE(
      Sentry::CaptureError("test", "blocked when crash_reports=false"));
  EXPECT_FALSE(Sentry::RecordUsageCount("mercury.test.count", 1));
  {
    Sentry::ScopedTransaction tx("test.tx", "test.op");
    EXPECT_TRUE(static_cast<bool>(tx));
    tx.SetTag("key", "value");
    tx.SetData("count", static_cast<int64_t>(42));
    auto child = tx.StartChild("test.child", "child span");
    EXPECT_TRUE(static_cast<bool>(child));
    child.SetStatus(Sentry::SpanStatus::kOk);
    child.Finish();
    tx.SetStatus(Sentry::SpanStatus::kOk);
    tx.Finish();
  }
#endif

  // Switch to ONLY product_usage: metrics succeed, traces become no-ops.
  Sentry::TelemetryPreferences usage_only;
  usage_only.product_usage = true;
  Sentry::SetPreferences(usage_only);
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  EXPECT_TRUE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::CrashReportsEnabled());
  EXPECT_FALSE(Sentry::PerformanceTracesEnabled());
  EXPECT_TRUE(Sentry::ProductUsageEnabled());
  {
    Sentry::ScopedTransaction tx("test.tx", "test.op");
    EXPECT_FALSE(static_cast<bool>(tx));
  }
  EXPECT_TRUE(Sentry::RecordUsageCount("mercury.test.feature", 1,
                                       {{"panel", "ui_builder"}}));
  EXPECT_TRUE(
      Sentry::RecordUsageDistribution("mercury.test.ms", 12.5, "millisecond"));
  EXPECT_TRUE(Sentry::RecordUsageGauge("mercury.test.gauge", 3.0));
#endif

  // Disabling all 4 shuts down the SDK cleanly.
  Sentry::SetPreferences({});
  EXPECT_FALSE(Sentry::IsInitialized());
  EXPECT_FALSE(Sentry::HasConsent());

  Sentry::Shutdown();
}

TEST(SentryReportingTest, PrivacyV5ScrubsTmpAndTokensAndGatesStructuredLogs) {
  EnvGuard g1("MERCURY_DISABLE_SENTRY", std::nullopt);
  EnvGuard g2("DO_NOT_TRACK", std::nullopt);
  EnvGuard g3("MERCURY_SENTRY_DSN", std::nullopt);

  EXPECT_EQ(Sentry::kCurrentPrivacyPolicyVersion, 5);
  EXPECT_FALSE(Sentry::NormalizedPlatform().empty());
  EXPECT_NE(Sentry::NormalizedPlatform().find('/'), std::string_view::npos);
  EXPECT_FALSE(Sentry::NormalizedOsName().empty());
  EXPECT_FALSE(Sentry::NormalizedArchName().empty());

  const std::string scrubbed = Sentry::ScrubTelemetryText(
      "err /Users/alice/p /private/tmp/run/a.txt /tmp/b.txt /tmpfoo "
      "Bearer abc.def MERCURY_TOKEN=secret1 --token secret2 --token=secret3 "
      "https://user:pass@example.com/p?token=secret4&ok=1",
      "/Users/alice");
  EXPECT_NE(scrubbed.find("~/p"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("<tmp>/run/a.txt"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("<tmp>/b.txt"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("/tmpfoo"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("Bearer [REDACTED]"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("MERCURY_TOKEN=[REDACTED]"), std::string::npos)
      << scrubbed;
  EXPECT_NE(scrubbed.find("--token [REDACTED]"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("--token=[REDACTED]"), std::string::npos) << scrubbed;
  EXPECT_NE(scrubbed.find("https://[REDACTED]@example.com/p?token=[REDACTED]"),
            std::string::npos)
      << scrubbed;
  for (const char* secret : {"alice", "abc.def", "secret1", "secret2",
                             "secret3", "secret4", "user:pass"}) {
    EXPECT_EQ(scrubbed.find(secret), std::string::npos)
        << "leaked " << secret << " in " << scrubbed;
  }

  const Mercury::test::ScopedTempDir temp("mercury_sentry_logs_test");
  Sentry::Config cfg;
  cfg.dsn = "http://testkey@127.0.0.1:9/1";
  cfg.release = "mercury-editor@1.0.2-dev";
  cfg.environment = "test";
  cfg.app_name = "mercury_runtime_host";
  cfg.component = "runtime_host";
  cfg.database_path = temp.Path() / "db";

  // Before consent: CaptureLog is blocked.
  EXPECT_FALSE(Sentry::Init(cfg));
  EXPECT_FALSE(Sentry::CaptureLog(Sentry::LogLevel::kWarn, "runtime_host",
                                  "blocked before consent"));

  // Product usage only: CaptureLog remains blocked (requires crash_reports).
  Sentry::TelemetryPreferences usage_only;
  usage_only.product_usage = true;
  Sentry::SetPreferences(usage_only);
  EXPECT_FALSE(Sentry::CaptureLog(Sentry::LogLevel::kError, "runtime_host",
                                  "blocked without crash_reports"));

  // Crash reports enabled: CaptureLog succeeds (when built with sentry-native).
  Sentry::TelemetryPreferences crashes_only;
  crashes_only.crash_reports = true;
  Sentry::SetPreferences(crashes_only);
#if defined(MERCURY_HAS_SENTRY) && MERCURY_HAS_SENTRY
  EXPECT_TRUE(Sentry::CaptureLog(Sentry::LogLevel::kWarn, "runtime_host",
                                 "warn at /private/tmp/x Bearer tok123",
                                 {{"render_backend", "metal"}}));
  EXPECT_TRUE(Sentry::CaptureLog(Sentry::LogLevel::kError, "runtime_host",
                                 "error with %s literal percent"));
#endif

  // Env opt-outs immediately block CaptureLog even while initialized.
  {
    EnvGuard dnt("DO_NOT_TRACK", std::string("1"));
    EXPECT_FALSE(Sentry::CaptureLog(Sentry::LogLevel::kError, "runtime_host",
                                    "blocked by DO_NOT_TRACK"));
  }
  {
    EnvGuard dis("MERCURY_DISABLE_SENTRY", std::string("1"));
    EXPECT_FALSE(Sentry::CaptureLog(Sentry::LogLevel::kError, "runtime_host",
                                    "blocked by MERCURY_DISABLE_SENTRY"));
  }

  Sentry::Shutdown();
}

}  // namespace
}  // namespace Mercury
