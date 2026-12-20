// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust leaf backend services for Mercury Editor.
//!
//! Migrated from C++ `editor/editor_settings.{h,cc}`, `editor/console.{h,cc}`,
//! `editor/updater.{h,cc}`, `mercury/debugger/crash_reporter.{h,cc}`, and
//! `mercury/debugger/sentry_reporting.{h,cc}`.

#![allow(dead_code)]

pub mod console;
pub mod engine;
pub mod rpc_bridge;
pub mod runtime_bridge;
pub mod runtime_worker;
pub mod settings;
pub mod telemetry;

pub use console::{
    Console, ConsoleCounts, ConsoleCursorStream, ConsoleEntry, ConsoleFilter, ConsoleLevel,
    ConsoleLine, ConsolePage, ConsoleSource, ConsoleSubscriber, ConsoleUiEntry, ScriptLocation,
};
pub use settings::{
    DEFAULT_LORE_SERVER, DEFAULT_RPC_PORT, EditorSettings, MAX_CONSOLE_TEXT_SCALE,
    MAX_RECENT_PROJECTS, MIN_CONSOLE_TEXT_SCALE, PreferencesSnapshotContext, RpcClientGrant,
    RpcClientScope, ScriptKind, UpdaterState, WindowGeometry, default_updater_state_path,
    load_updater_state, parse_iso8601_utc, should_auto_check,
};
pub use telemetry::{
    CURRENT_PRIVACY_POLICY_VERSION, CrashReportInfo, CrashReportKind, CrashReportStore,
    DEFAULT_FLUSH_TIMEOUT_MS, DEFAULT_TRACES_SAMPLE_RATE, EDITOR_DEFAULT_DSN, GAMES_DEFAULT_DSN,
    NoopTelemetryBackend, PRIVACY_POLICY_URL, RecordingTelemetryBackend, ResolvedTelemetryConfig,
    SHUTDOWN_TIMEOUT_MS, SentryTelemetryBackend, SpanStatus, TelemetryBackend, TelemetryConfig,
    TelemetryManager, TelemetryPreferences, TelemetrySpanHandle, is_valid_dsn,
};
