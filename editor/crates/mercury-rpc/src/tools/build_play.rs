// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Build, script scaffolding, packaging, Play session, hot-reload, and
//! simulation/testing tools wired cleanly through [`BuildPlayHost`] with schema
//! validation and optional [`LegacyToolFallback`].

use serde_json::{Value as JsonValue, json};

use crate::backend::{
    BuildPlayHost, ConsoleLevel, ConsoleSource, CoreUiHost, LegacyToolFallback, ToolOutput,
};
use crate::tools::core::{parse_console_cursor, parse_console_limit};
use crate::util::{did_you_mean, suggest_one};

const DEFAULT_PLAY_LOGS_LIMIT: usize = 200;
const MAX_PLAY_LOGS_LIMIT: usize = 1000;

/// Returns `true` if `tool` belongs to the Build/Play/Hot-Reload/Sim domain.
pub fn is_build_play_tool(tool: &str) -> bool {
    matches!(
        tool,
        "build_scripts"
            | "scaffold_script"
            | "package_project"
            | "play_start"
            | "play_stop"
            | "play_status"
            | "play_logs"
            | "play_input"
            | "play_pause"
            | "play_resume"
            | "play_step"
            | "play_dump"
            | "play_capture"
            | "play_record"
            | "inspect_runtime_entity"
            | "hot_reload_status"
            | "hot_reload_asset"
            | "hot_reload_script"
            | "live_get_property"
            | "live_set_property"
            | "live_set_material"
            | "live_overrides"
            | "test_gameplay"
            | "profile_simulation_frame"
    )
}

/// Validates tool arguments against the Build/Play tool contract before
/// dispatching to [`BuildPlayHost`].
fn validate_build_play_args(tool: &str, args: &JsonValue) -> Result<(), ToolOutput> {
    let Some(obj) = args.as_object() else {
        return Err(ToolOutput::err("arguments must be an object"));
    };

    match tool {
        "build_scripts" => {
            if let Some(v) = obj.get("skip_pre_build")
                && !v.is_null()
                && !v.is_boolean()
            {
                return Err(ToolOutput::err("skip_pre_build must be a boolean"));
            }
        }
        "play_start" => {
            if let Some(v) = obj.get("wait")
                && !v.is_null()
                && !v.is_boolean()
            {
                return Err(ToolOutput::err("wait must be a boolean"));
            }
            if let Some(v) = obj.get("timeout_s")
                && !v.is_null()
            {
                let Some(secs) = v.as_i64() else {
                    return Err(ToolOutput::err("timeout_s must be an integer between 1 and 600"));
                };
                if !(1..=600).contains(&secs) {
                    return Err(ToolOutput::err("timeout_s must be between 1 and 600"));
                }
            }
            if let Some(v) = obj.get("skip_pre_build")
                && !v.is_null()
                && !v.is_boolean()
            {
                return Err(ToolOutput::err("skip_pre_build must be a boolean"));
            }
        }
        "scaffold_script" => {
            let name = obj
                .get("name")
                .and_then(JsonValue::as_str)
                .unwrap_or("");
            if name.is_empty() {
                return Err(ToolOutput::err("name is required and must be a non-empty string"));
            }
            let kind = obj
                .get("kind")
                .and_then(JsonValue::as_str)
                .unwrap_or("");
            const KINDS: &[&str] = &["cpp_behaviour", "cpp_system", "cpp_editor_system"];
            if !KINDS.contains(&kind) {
                let best = suggest_one(kind, KINDS);
                return Err(ToolOutput::err_with_suggestion(
                    format!(
                        "kind must be one of cpp_behaviour, cpp_system, or cpp_editor_system{}",
                        did_you_mean(best.as_deref())
                    ),
                    best.unwrap_or_default(),
                ));
            }
        }
        "play_input" => {
            let Some(lines) = obj.get("lines").and_then(JsonValue::as_array) else {
                return Err(ToolOutput::err("lines is required and must be an array of strings"));
            };
            if !lines.iter().all(JsonValue::is_string) {
                return Err(ToolOutput::err("lines must contain only strings"));
            }
        }
        "play_step" => {
            if let Some(frames) = obj.get("frames").and_then(JsonValue::as_i64)
                && !(0..=1800).contains(&frames)
            {
                return Err(ToolOutput::err("frames must be between 0 and 1800"));
            }
            if let Some(dur) = obj.get("duration").and_then(JsonValue::as_f64)
                && (!(0.0..=30.0).contains(&dur) || !dur.is_finite())
            {
                return Err(ToolOutput::err("duration must be between 0 and 30"));
            }
            if let Some(fps) = obj.get("fixed_fps").and_then(JsonValue::as_i64)
                && !(10..=240).contains(&fps)
            {
                return Err(ToolOutput::err("fixed_fps must be between 10 and 240"));
            }
        }
        "play_record" => {
            if let Some(fps) = obj.get("fps").and_then(JsonValue::as_i64)
                && !(1..=60).contains(&fps)
            {
                return Err(ToolOutput::err("fps must be between 1 and 60"));
            }
            if let Some(frames) = obj.get("frames").and_then(JsonValue::as_i64)
                && !(1..=1800).contains(&frames)
            {
                return Err(ToolOutput::err("frames must be between 1 and 1800"));
            }
        }
        "live_get_property" => {
            for field in ["node", "component", "field"] {
                if obj
                    .get(field)
                    .and_then(JsonValue::as_str)
                    .map(str::is_empty)
                    .unwrap_or(true)
                {
                    return Err(ToolOutput::err(format!("{field} is required")));
                }
            }
        }
        "live_set_property" => {
            for field in ["node", "component", "field"] {
                if obj
                    .get(field)
                    .and_then(JsonValue::as_str)
                    .map(str::is_empty)
                    .unwrap_or(true)
                {
                    return Err(ToolOutput::err(format!("{field} is required")));
                }
            }
            if !obj.contains_key("value") {
                return Err(ToolOutput::err("value is required"));
            }
        }
        "live_set_material" => {
            for field in ["path", "field"] {
                if obj
                    .get(field)
                    .and_then(JsonValue::as_str)
                    .map(str::is_empty)
                    .unwrap_or(true)
                {
                    return Err(ToolOutput::err(format!("{field} is required")));
                }
            }
            if !obj.contains_key("value") {
                return Err(ToolOutput::err("value is required"));
            }
        }
        "live_overrides" => {
            if let Some(action) = obj.get("action").and_then(JsonValue::as_str) {
                const ACTIONS: &[&str] = &["list", "revert", "revert_all", "commit"];
                if !ACTIONS.contains(&action) {
                    let best = suggest_one(action, ACTIONS);
                    return Err(ToolOutput::err_with_suggestion(
                        format!(
                            "unknown live_overrides action \"{action}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    ));
                }
            }
        }
        "package_project" => {
            if let Some(target) = obj.get("target").and_then(JsonValue::as_str) {
                const TARGETS: &[&str] = &["macos", "player", "linux", "web"];
                if !TARGETS.contains(&target) {
                    let best = suggest_one(target, TARGETS);
                    return Err(ToolOutput::err_with_suggestion(
                        format!(
                            "unknown package target \"{target}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    ));
                }
            }
            if let Some(comp) = obj.get("compression").and_then(JsonValue::as_str) {
                const COMPS: &[&str] = &["none", "fast", "balanced", "max"];
                if !COMPS.contains(&comp) {
                    let best = suggest_one(comp, COMPS);
                    return Err(ToolOutput::err_with_suggestion(
                        format!(
                            "unknown compression preset \"{comp}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    ));
                }
            }
        }
        _ => {}
    }

    Ok(())
}

/// Built-in `play_logs` backed by `CoreUiHost::read_console` (sources `build` + `game`).
pub fn handle_play_logs_from_console(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let limit = match parse_console_limit(args, DEFAULT_PLAY_LOGS_LIMIT, MAX_PLAY_LOGS_LIMIT) {
        Ok(l) => l,
        Err(e) => return ToolOutput::err(e),
    };
    let cursor = match parse_console_cursor(args, core.console_latest_cursor()) {
        Ok(c) => c,
        Err(e) => return ToolOutput::err(e),
    };
    let levels: Option<Vec<ConsoleLevel>> = match args.get("levels") {
        None | Some(JsonValue::Null) => None,
        Some(v) => {
            let Some(arr) = v.as_array() else {
                return ToolOutput::err("\"levels\" must be an array of \"info\", \"warning\", or \"error\"");
            };
            let mut out = Vec::with_capacity(arr.len());
            for item in arr {
                let Some(s) = item.as_str() else {
                    return ToolOutput::err("\"levels\" must contain only strings");
                };
                let Some(lvl) = ConsoleLevel::parse_str(s) else {
                    let best = suggest_one(s, &["info", "warning", "error"]);
                    return ToolOutput::err_with_suggestion(
                        format!(
                            "unknown log level \"{s}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    );
                };
                out.push(lvl);
            }
            Some(out)
        }
    };
    let page = core.read_console(
        cursor,
        ConsoleLevel::Info,
        Some(&[ConsoleSource::Build, ConsoleSource::Game]),
        levels.as_deref(),
        limit,
    );
    ToolOutput::ok(page.to_json())
}

pub async fn dispatch_build_play(
    core: &dyn CoreUiHost,
    build_play: Option<&dyn BuildPlayHost>,
    fallback: Option<&LegacyToolFallback>,
    tool: &str,
    args: &JsonValue,
    args_json: &str,
) -> ToolOutput {
    if let Err(err) = validate_build_play_args(tool, args) {
        return err;
    }

    if let Some(host) = build_play {
        return host.invoke_build_play(tool, args).await;
    }

    if tool == "play_logs" {
        return handle_play_logs_from_console(core, args);
    }

    if let Some(fb) = fallback {
        return match fb(tool, args_json) {
            Ok(out) => out,
            Err(e) => ToolOutput::err(e),
        };
    }

    // Sensible read-only status fallback when no Play session host is attached.
    if tool == "play_status" {
        return ToolOutput::ok(json!({
            "state": "idle",
            "last_build_succeeded": false,
            "map": "",
            "target": "",
            "executable": "",
            "frames": 0,
            "sim_frames": 0,
            "sim_time": 0.0,
            "fps": 0.0,
            "map_loading": false,
            "paused": false,
            "user_input_ignored": false,
            "window_width": 0,
            "window_height": 0,
            "held_keys": [],
            "held_mouse": [],
            "cursor": core.console_latest_cursor(),
        }));
    }
    if tool == "hot_reload_status" {
        return ToolOutput::ok(json!({
            "running": false,
            "watcher_active": false,
            "reload_count": 0,
            "failure_count": 0,
            "script_generation": 0,
            "override_count": 0,
        }));
    }

    ToolOutput::err(format!("no BuildPlayHost configured for tool '{tool}'"))
}
