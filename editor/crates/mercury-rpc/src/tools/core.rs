// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Core & diagnostics RPC tools: `ping`, `read_console`, `get_crash_reports`,
//! `get_editor_flamegraph`, and `capture_editor_panel`.

use std::fs;
use std::path::Path;

use serde_json::{Value as JsonValue, json};

use crate::backend::{CallContext, ConsoleLevel, CoreUiHost, ToolOutput};
use crate::util::{did_you_mean, suggest_one};

const DEFAULT_CONSOLE_LIMIT: usize = 200;
const MAX_CONSOLE_LIMIT: usize = 1000;

/// Known editor panel IDs returned by `capture_editor_panel` with `panel: "list"`.
pub const KNOWN_EDITOR_PANELS: &[&str] = &[
    "editor",
    "scene",
    "hierarchy",
    "inspector",
    "project",
    "console",
    "lore",
    "ui_builder",
    "input_actions",
    "flamegraph",
    "toolbar",
    "camera_preview",
];

pub fn handle_ping(ctx: &CallContext) -> ToolOutput {
    let version = if ctx.editor_version.is_empty() {
        env!("CARGO_PKG_VERSION")
    } else {
        ctx.editor_version.as_str()
    };
    ToolOutput::ok(json!({
        "pong": true,
        "editor_version": version,
    }))
}

pub fn parse_console_limit(
    args: &JsonValue,
    default_limit: usize,
    max_limit: usize,
) -> Result<usize, String> {
    let Some(val) = args.get("limit") else {
        return Ok(default_limit);
    };
    if val.is_null() {
        return Ok(default_limit);
    }
    let Some(n) = val.as_i64() else {
        return Err(format!("\"limit\" must be an integer from 1 to {max_limit}"));
    };
    if n < 1 {
        return Err(format!("\"limit\" must be an integer from 1 to {max_limit}"));
    }
    Ok((n as usize).min(max_limit))
}

pub fn parse_console_cursor(args: &JsonValue, latest_cursor: u64) -> Result<Option<u64>, String> {
    let Some(val) = args.get("cursor") else {
        return Ok(None);
    };
    if val.is_null() {
        return Ok(None);
    }
    let Some(n) = val.as_u64() else {
        return Err(
            "\"cursor\" must be a non-negative integer: the next_cursor of a previous console-reading tool call"
                .to_owned(),
        );
    };
    if n > latest_cursor {
        return Err(format!(
            "cursor {n} is ahead of the console (its latest cursor is {latest_cursor}); it probably came from an earlier editor session. Omit \"cursor\" to read the most recent entries"
        ));
    }
    Ok(Some(n))
}

pub fn handle_read_console(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let limit = match parse_console_limit(args, DEFAULT_CONSOLE_LIMIT, MAX_CONSOLE_LIMIT) {
        Ok(l) => l,
        Err(e) => return ToolOutput::err(e),
    };

    let min_level = match args.get("min_level") {
        None | Some(JsonValue::Null) => ConsoleLevel::Info,
        Some(v) => match v.as_str() {
            Some(s) => match ConsoleLevel::parse_str(s) {
                Some(lvl) => lvl,
                None => {
                    let best = suggest_one(s, &["info", "warning", "error"]);
                    return ToolOutput::err_with_suggestion(
                        format!(
                            "\"min_level\" must be \"info\", \"warning\" or \"error\", not \"{s}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    );
                }
            },
            None => return ToolOutput::err("\"min_level\" must be a string"),
        },
    };

    let cursor = match parse_console_cursor(args, core.console_latest_cursor()) {
        Ok(c) => c,
        Err(e) => return ToolOutput::err(e),
    };

    let page = core.read_console(cursor, min_level, None, None, limit);
    ToolOutput::ok(page.to_json())
}

pub fn handle_get_crash_reports(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let action = args
        .get("action")
        .and_then(JsonValue::as_str)
        .unwrap_or("list");
    let crash_dir = core.crash_reports_dir().unwrap_or_else(|| {
        crate::instances::config_dir()
            .map(|c| c.join("crashes"))
            .unwrap_or_else(|_| Path::new(".mercury/crashes").to_path_buf())
    });

    match action {
        "mark_read" => {
            if let Ok(entries) = fs::read_dir(&crash_dir) {
                for entry in entries.flatten() {
                    let path = entry.path();
                    if path.extension().and_then(|s| s.to_str()) == Some("unread") {
                        let _ = fs::remove_file(&path);
                    }
                }
            }
            ToolOutput::ok(json!({"action": "mark_read", "ok": true}))
        }
        "clear" => {
            if let Ok(entries) = fs::read_dir(&crash_dir) {
                for entry in entries.flatten() {
                    let _ = fs::remove_file(entry.path());
                }
            }
            ToolOutput::ok(json!({"action": "clear", "ok": true}))
        }
        "list" => {
            let limit = args
                .get("limit")
                .and_then(JsonValue::as_i64)
                .unwrap_or(10)
                .clamp(1, 50) as usize;
            let include_text = args
                .get("include_text")
                .and_then(JsonValue::as_bool)
                .unwrap_or(true);

            let mut files: Vec<_> = fs::read_dir(&crash_dir)
                .ok()
                .into_iter()
                .flatten()
                .flatten()
                .map(|e| e.path())
                .filter(|p| {
                    p.is_file()
                        && matches!(
                            p.extension().and_then(|s| s.to_str()),
                            Some("txt" | "log" | "crash")
                        )
                })
                .collect();
            // Sort newest filename first (crash filenames are timestamped).
            files.sort();
            files.reverse();
            files.truncate(limit);

            let mut reports = Vec::with_capacity(files.len());
            let mut has_unread = false;
            for path in files {
                let filename = path
                    .file_name()
                    .map(|n| n.to_string_lossy().into_owned())
                    .unwrap_or_default();
                let unread = path.with_extension("unread").exists();
                if unread {
                    has_unread = true;
                }
                let text = fs::read_to_string(&path).unwrap_or_default();
                let mut timestamp = String::new();
                let mut reason = String::new();
                for line in text.lines().take(20) {
                    if let Some(rest) = line.strip_prefix("Timestamp:") {
                        timestamp = rest.trim().to_owned();
                    } else if let Some(rest) = line.strip_prefix("Reason:") {
                        reason = rest.trim().to_owned();
                    }
                }
                let mut item = json!({
                    "filename": filename,
                    "path": path.to_string_lossy(),
                    "timestamp": timestamp,
                    "reason": reason,
                    "unread": unread,
                });
                if include_text {
                    item["report"] = JsonValue::String(text);
                }
                reports.push(item);
            }

            ToolOutput::ok(json!({
                "crash_dir": crash_dir.to_string_lossy(),
                "count": reports.len(),
                "has_unread": has_unread,
                "reports": reports,
            }))
        }
        other => {
            let best = suggest_one(other, &["list", "mark_read", "clear"]);
            ToolOutput::err_with_suggestion(
                format!(
                    "unknown action \"{other}\"{}",
                    did_you_mean(best.as_deref())
                ),
                best.unwrap_or_default(),
            )
        }
    }
}

pub fn handle_get_editor_flamegraph(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    if let Some(custom) = core.get_editor_flamegraph(args) {
        return custom;
    }
    let action = args
        .get("action")
        .and_then(JsonValue::as_str)
        .unwrap_or("summary");
    match action {
        "reset" => ToolOutput::ok(json!({"action": "reset", "recording": true})),
        "pause" => ToolOutput::ok(json!({"action": "pause", "recording": false})),
        "resume" => ToolOutput::ok(json!({"action": "resume", "recording": true})),
        "summary" | "frame" => ToolOutput::ok(json!({
            "recording": true,
            "frame_count": 0,
            "avg_ms": 0.0,
            "fps": 0.0,
            "p50_ms": 0.0,
            "p95_ms": 0.0,
            "p99_ms": 0.0,
            "max_ms": 0.0,
            "slowest_frame_index": 0,
            "hotspots": [],
        })),
        other => {
            let best = suggest_one(other, &["summary", "frame", "reset", "pause", "resume"]);
            ToolOutput::err_with_suggestion(
                format!(
                    "unknown action \"{other}\"{}",
                    did_you_mean(best.as_deref())
                ),
                best.unwrap_or_default(),
            )
        }
    }
}

pub fn handle_capture_editor_panel(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    if let Some(custom) = core.capture_editor_panel(args) {
        return custom;
    }
    let panel = args
        .get("panel")
        .and_then(JsonValue::as_str)
        .unwrap_or("editor");
    if panel == "list" {
        return ToolOutput::ok(json!({
            "panels": KNOWN_EDITOR_PANELS,
        }));
    }
    if !KNOWN_EDITOR_PANELS.contains(&panel) {
        let best = suggest_one(panel, KNOWN_EDITOR_PANELS);
        return ToolOutput::err_with_suggestion(
            format!(
                "unknown panel \"{panel}\"{}",
                did_you_mean(best.as_deref())
            ),
            best.unwrap_or_default(),
        );
    }
    ToolOutput::err(format!(
        "editor panel capture for '{panel}' is unavailable in headless mode"
    ))
}
