// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Project authoring tools directly implemented in Rust:
//! - `manage_checkpoints` (via `mercury-vcs`)
//! - `manage_maps_and_settings` (via `mercury-mtext`)
//! - `manage_input_actions` (via `mercury-scene::input_actions`)
//! - `inspect_or_edit_animator` (via `mercury-scene::animator`)

use std::path::Path;

use mercury_mtext::{Document, Value as MtextValue, Vec3};
use mercury_scene::animator::inspect_or_edit_animator_rpc;
use mercury_scene::input_actions::{InputProjectContext, manage_input_actions_rpc};
use mercury_vcs::{SharedVcsSettings, VcsBackend, VcsCheckpoint, VcsLogSink, VcsManager};
use serde_json::{Map, Value as JsonValue, json};

use crate::backend::{CoreUiHost, ProjectSnapshot, ToolOutput};
use crate::util::{did_you_mean, is_res_path, resolve_res_path, suggest_one, write_file_atomic};

const MAP_EXTENSION: &str = ".mmap";
const INPUT_ACTIONS_EXTENSION: &str = ".minput";

const MAP_ACTIONS: &[&str] = &["create_map", "open_map", "set_main_map", "update_settings"];

const SUPPORTED_SETTING_KEYS: &[&str] = &[
    "name",
    "build.target",
    "physics.gravity",
    "physics.tick_rate",
    "physics.queries_hit_triggers",
    "layers.names",
    "tags.names",
    "render.renderer",
    "render.anti_aliasing",
    "render.fsr",
    "render.fsr_quality",
    "render.scale",
    "render.fsr_sharpness",
    "input_actions",
];

// ------------------------------------------------------ manage_checkpoints ---

fn checkpoint_to_json(cp: &VcsCheckpoint) -> JsonValue {
    json!({
        "name": cp.name,
        "ref": cp.ref_name,
        "commit": cp.commit,
        "date": cp.date,
        "message": cp.message,
    })
}

fn run_checkpoints_on_backend(
    backend: &mut dyn VcsBackend,
    core: &dyn CoreUiHost,
    project: &ProjectSnapshot,
    args: &JsonValue,
    action: &str,
) -> ToolOutput {
    let backend_id = backend.id().to_owned();
    match action {
        "list" => match backend.list_checkpoints() {
            Ok(cps) => {
                let arr: Vec<JsonValue> = cps.iter().map(checkpoint_to_json).collect();
                ToolOutput::ok(json!({
                    "backend": backend_id,
                    "supported": backend.supports_checkpoints(),
                    "checkpoints": arr,
                }))
            }
            Err(err) => ToolOutput::err(if err.is_empty() {
                "failed to list checkpoints".to_owned()
            } else {
                err
            }),
        },
        "create" => {
            let label = args.get("label").and_then(JsonValue::as_str).unwrap_or("");
            let res = backend.create_checkpoint(label);
            if !res.ok {
                return ToolOutput::err(if res.error.is_empty() {
                    "failed to create checkpoint".to_owned()
                } else {
                    res.error
                });
            }
            let cp = res.checkpoint.unwrap_or_default();
            ToolOutput::ok(json!({
                "backend": backend_id,
                "checkpoint": checkpoint_to_json(&cp),
            }))
        }
        "restore" => {
            let ref_name = args.get("ref").and_then(JsonValue::as_str).unwrap_or("");
            if ref_name.is_empty() {
                return ToolOutput::err("ref is required for checkpoint restore");
            }
            if args.get("confirm").and_then(JsonValue::as_bool) != Some(true) {
                return ToolOutput::err(
                    "checkpoint restore overwrites working files and requires confirm: true",
                );
            }
            if let Err(err) = backend.restore_checkpoint(ref_name) {
                return ToolOutput::err(if err.is_empty() {
                    "failed to restore checkpoint".to_owned()
                } else {
                    err
                });
            }
            let reloaded_map = if !project.open_map.is_empty() {
                core.open_map(&project.open_map).is_ok()
            } else {
                false
            };
            ToolOutput::ok(json!({
                "backend": backend_id,
                "restored": true,
                "ref": ref_name,
                "reloaded_map": reloaded_map,
            }))
        }
        _ => ToolOutput::err("action must be one of \"create\", \"list\", or \"restore\""),
    }
}

pub fn handle_manage_checkpoints(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(project) = core.project() else {
        return ToolOutput::err("no project is open");
    };
    let action = args.get("action").and_then(JsonValue::as_str).unwrap_or("");
    if !matches!(action, "create" | "list" | "restore") {
        return ToolOutput::err("action must be one of \"create\", \"list\", or \"restore\"");
    }

    if let Some(vcs_arc) = core.vcs_manager() {
        let mut mgr = vcs_arc.lock().unwrap_or_else(|e| e.into_inner());
        let Some(backend) = mgr.active_mut() else {
            return ToolOutput::err("no VCS backend is available");
        };
        return run_checkpoints_on_backend(backend, core, &project, args, action);
    }

    // Auto-detect VCS in project.root when host did not supply a VcsManager.
    let mut mgr =
        VcsManager::with_default_backends(VcsLogSink::new(), SharedVcsSettings::default());
    mgr.set_project(Some(project.root.clone()));
    let Some(backend) = mgr.active_mut() else {
        return ToolOutput::err("no VCS backend is available");
    };
    run_checkpoints_on_backend(backend, core, &project, args, action)
}

// -------------------------------------------------- manage_input_actions -----

pub fn handle_manage_input_actions(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(project) = core.project() else {
        return ToolOutput::err("no project is open");
    };
    let mut ctx = InputProjectContext::v2(&project.root, &project.input_actions_path);
    ctx.open_window_path = core.open_input_actions_window_path();

    let prev_path = ctx.input_actions_path.clone();
    let resp = manage_input_actions_rpc(&mut ctx, args);

    // If create_file created a new .minput path, persist [input] actions into .mproj.
    if resp.ok
        && ctx.input_actions_path != prev_path
        && !ctx.input_actions_path.is_empty()
        && let Ok(mut doc) = mercury_mtext::load_file(&project.project_file)
    {
        set_mproj_prop(
            &mut doc,
            "input",
            "actions",
            MtextValue::String(ctx.input_actions_path.clone()),
        );
        let _ = mercury_mtext::save_file(&project.project_file, &doc);
        core.reload_project_metadata();
    }

    ToolOutput {
        ok: resp.ok,
        result: resp.result,
        images: Vec::new(),
    }
}

// ------------------------------------------------ inspect_or_edit_animator ---

pub fn handle_inspect_or_edit_animator(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(project) = core.project() else {
        return ToolOutput::err("no project is open");
    };
    let resp = inspect_or_edit_animator_rpc(&project.root, args);
    ToolOutput {
        ok: resp.ok,
        result: resp.result,
        images: Vec::new(),
    }
}

// ----------------------------------------------- manage_maps_and_settings ----

fn check_keys(obj: &Map<String, JsonValue>, allowed: &[&str], what: &str) -> Result<(), ToolOutput> {
    for key in obj.keys() {
        if allowed.contains(&key.as_str()) {
            continue;
        }
        let best = suggest_one(key, allowed);
        let list = allowed.join(", ");
        return Err(ToolOutput::err_with_suggestion(
            format!(
                "unknown field \"{key}\" in {what}{}; the fields are: {list}",
                did_you_mean(best.as_deref())
            ),
            best.unwrap_or_default(),
        ));
    }
    Ok(())
}

fn string_field(obj: &Map<String, JsonValue>, key: &str) -> Result<String, ToolOutput> {
    let Some(val) = obj.get(key) else {
        return Err(ToolOutput::err(format!("missing \"{key}\"")));
    };
    let Some(s) = val.as_str() else {
        return Err(ToolOutput::err(format!("\"{key}\" must be a string")));
    };
    if s.is_empty() {
        return Err(ToolOutput::err(format!("\"{key}\" must not be empty")));
    }
    Ok(s.to_owned())
}

fn optional_bool_field(
    obj: &Map<String, JsonValue>,
    key: &str,
    fallback: bool,
) -> Result<bool, ToolOutput> {
    match obj.get(key) {
        None | Some(JsonValue::Null) => Ok(fallback),
        Some(v) => v
            .as_bool()
            .ok_or_else(|| ToolOutput::err(format!("\"{key}\" must be true or false"))),
    }
}

fn is_res_file(project_root: &Path, path: &str, extension: &str) -> bool {
    is_res_path(path) && path.ends_with(extension) && resolve_res_path(project_root, path).is_some()
}

fn validate_map_path(
    project: &ProjectSnapshot,
    obj: &Map<String, JsonValue>,
) -> Result<String, ToolOutput> {
    let path = string_field(obj, "path")?;
    if !is_res_file(&project.root, &path, MAP_EXTENSION) {
        return Err(ToolOutput::err(
            "path must be a res:// path ending in .mmap inside the project",
        ));
    }
    Ok(path)
}

fn is_valid_target_name(name: &str) -> bool {
    if name.is_empty() || name.starts_with('-') {
        return false;
    }
    name.bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b'+' | b'-'))
}

fn new_map_text(root_name: &str, is_3d: bool) -> String {
    let mut doc = Document::new();
    let header = doc.add("map");
    header.attributes.set("format", mercury_mtext::CURRENT_FORMAT);
    header
        .attributes
        .set("editor_version", mercury_mtext::DEFAULT_EDITOR_VERSION);

    let root = doc.add("node");
    root.attributes.set("name", root_name);

    let cam = doc.add("node");
    cam.attributes.set("name", "Camera");
    cam.attributes.set("parent", ".");
    if is_3d {
        cam.properties
            .set("position", MtextValue::Vec3(Vec3::new(0.0, 2.0, 6.0)));
    } else {
        cam.properties
            .set("position", MtextValue::Vec3(Vec3::new(0.0, 0.0, 10.0)));
    }

    let cam_comp = doc.add("component");
    cam_comp.attributes.set("node", "Camera");
    cam_comp.attributes.set("type", "Camera");
    cam_comp.properties.set("active", true);
    if !is_3d {
        cam_comp.properties.set("orthographic", true);
    }

    if is_3d {
        let sun = doc.add("node");
        sun.attributes.set("name", "DirectionalLight");
        sun.attributes.set("parent", ".");
        sun.properties
            .set("rotation", MtextValue::Vec3(Vec3::new(-45.0, 30.0, 0.0)));

        let sun_comp = doc.add("component");
        sun_comp.attributes.set("node", "DirectionalLight");
        sun_comp.attributes.set("type", "DirectionalLight");
    }

    mercury_mtext::write(&doc)
}

fn set_mproj_prop(doc: &mut Document, section_tag: &str, key: &str, value: MtextValue) {
    if let Some(sec) = doc.find_mut(section_tag) {
        sec.properties.set(key, value);
    } else {
        let sec = doc.add(section_tag);
        sec.properties.set(key, value);
    }
}

fn stored_setting(doc: &Document, key: &str) -> Option<JsonValue> {
    let prop = |sec: &str, k: &str| doc.find(sec).and_then(|s| mercury_mtext::find_key(s, k));
    match key {
        "name" => Some(json!(
            doc.find("project")
                .map(|s| mercury_mtext::get_string_key(s, "name", ""))
                .unwrap_or_default()
        )),
        "build.target" => Some(json!(
            doc.find("build")
                .map(|s| mercury_mtext::get_string_key(s, "target", ""))
                .unwrap_or_default()
        )),
        "input_actions" => Some(json!(
            doc.find("input")
                .map(|s| mercury_mtext::get_string_key(s, "actions", ""))
                .unwrap_or_default()
        )),
        "layers.names" => {
            let names: Vec<String> = match prop("layers", "names") {
                Some(MtextValue::Array(arr)) => arr
                    .iter()
                    .map(|v| match v {
                        MtextValue::String(s) => s.clone(),
                        _ => String::new(),
                    })
                    .collect(),
                _ => Vec::new(),
            };
            Some(json!(names))
        }
        "tags.names" => {
            let names: Vec<String> = match prop("tags", "names") {
                Some(MtextValue::Array(arr)) => arr
                    .iter()
                    .filter_map(|v| match v {
                        MtextValue::String(s) if !s.is_empty() => Some(s.clone()),
                        _ => None,
                    })
                    .collect(),
                _ => Vec::new(),
            };
            Some(json!(names))
        }
        "physics.tick_rate" => Some(json!(
            doc.find("physics")
                .map(|s| mercury_mtext::get_int_key(s, "tick_rate", 60))
                .unwrap_or(60)
        )),
        "physics.queries_hit_triggers" => Some(json!(
            doc.find("physics")
                .map(|s| mercury_mtext::get_bool_key(s, "queries_hit_triggers", true))
                .unwrap_or(true)
        )),
        "physics.gravity" => {
            let g = match prop("physics", "gravity") {
                Some(MtextValue::Vec3(v)) => [v.x, v.y, v.z],
                _ => [0.0f32, -9.81, 0.0],
            };
            Some(json!(g))
        }
        "render.renderer" => Some(json!(
            doc.find("render")
                .map(|s| mercury_mtext::get_string_key(s, "renderer", "forward_plus"))
                .unwrap_or_else(|| "forward_plus".to_owned())
        )),
        "render.anti_aliasing" => Some(json!(
            doc.find("render")
                .map(|s| mercury_mtext::get_string_key(s, "anti_aliasing", "fxaa"))
                .unwrap_or_else(|| "fxaa".to_owned())
        )),
        "render.fsr" => Some(json!(
            doc.find("render")
                .map(|s| mercury_mtext::get_bool_key(s, "fsr", false))
                .unwrap_or(false)
        )),
        "render.fsr_quality" => Some(json!(
            doc.find("render")
                .map(|s| mercury_mtext::get_string_key(s, "fsr_quality", "high"))
                .unwrap_or_else(|| "high".to_owned())
        )),
        "render.fsr_sharpness" => Some(json!(
            doc.find("render")
                .map(|s| mercury_mtext::get_float_key(s, "fsr_sharpness", 0.5) as f32)
                .unwrap_or(0.5f32)
        )),
        "render.scale" => Some(json!(
            doc.find("render")
                .map(|s| mercury_mtext::get_float_key(s, "scale", 1.0) as f32)
                .unwrap_or(1.0f32)
        )),
        _ => None,
    }
}

fn handle_create_map(
    core: &dyn CoreUiHost,
    project: &ProjectSnapshot,
    obj: &Map<String, JsonValue>,
) -> ToolOutput {
    if let Err(err) = check_keys(
        obj,
        &["action", "path", "template", "open", "discard"],
        "create_map arguments",
    ) {
        return err;
    }
    let res_path = match validate_map_path(project, obj) {
        Ok(p) => p,
        Err(e) => return e,
    };
    let kind = match string_field(obj, "template") {
        Ok(k) => k,
        Err(e) => return e,
    };
    if kind != "2d" && kind != "3d" {
        let best = suggest_one(&kind, &["2d", "3d"]);
        return ToolOutput::err_with_suggestion(
            format!(
                "template must be \"2d\" or \"3d\"{}",
                did_you_mean(best.as_deref())
            ),
            best.unwrap_or_default(),
        );
    }
    let open = match optional_bool_field(obj, "open", false) {
        Ok(b) => b,
        Err(e) => return e,
    };
    let discard = match optional_bool_field(obj, "discard", false) {
        Ok(b) => b,
        Err(e) => return e,
    };

    let Some(file) = resolve_res_path(&project.root, &res_path) else {
        return ToolOutput::err(format!("path escapes the project root: {res_path}"));
    };
    if file.exists() {
        return ToolOutput::err(format!("{res_path} already exists; refusing to overwrite it"));
    }
    if open && project.map_dirty && !discard {
        return ToolOutput::err_with_suggestion(
            "unsaved changes; call save_map first",
            "call save_map first or pass \"discard\": true",
        );
    }

    let root_name = file
        .file_stem()
        .map(|s| s.to_string_lossy().into_owned())
        .unwrap_or_else(|| "Root".to_owned());
    let text = new_map_text(&root_name, kind == "3d");
    if let Err(e) = mercury_mtext::parse(&text) {
        return ToolOutput::err(format!("the new map template is invalid: {e}"));
    }
    if write_file_atomic(&file, &text).is_err() {
        return ToolOutput::err(format!("could not write {res_path}"));
    }

    let mut result = json!({
        "path": res_path,
        "template": kind,
        "root": root_name,
        "opened": false,
    });
    if open {
        if core.open_map(&res_path).is_err() {
            result["error"] = json!("the map was created but could not be opened");
            return ToolOutput {
                ok: false,
                result,
                images: Vec::new(),
            };
        }
        result["opened"] = json!(true);
    }
    ToolOutput::ok(result)
}

fn handle_open_map(
    core: &dyn CoreUiHost,
    project: &ProjectSnapshot,
    obj: &Map<String, JsonValue>,
) -> ToolOutput {
    if let Err(err) = check_keys(obj, &["action", "path", "discard"], "open_map arguments") {
        return err;
    }
    let res_path = match validate_map_path(project, obj) {
        Ok(p) => p,
        Err(e) => return e,
    };
    let discard = match optional_bool_field(obj, "discard", false) {
        Ok(b) => b,
        Err(e) => return e,
    };
    if project.map_dirty && !discard {
        return ToolOutput::err_with_suggestion(
            "unsaved changes; call save_map first",
            "call save_map first or pass \"discard\": true",
        );
    }
    let was_dirty = project.map_dirty;
    if core.open_map(&res_path).is_err() {
        return ToolOutput::err(format!("could not open {res_path}"));
    }
    ToolOutput::ok(json!({"path": res_path, "discarded": was_dirty}))
}

fn handle_set_main_map(
    core: &dyn CoreUiHost,
    project: &ProjectSnapshot,
    obj: &Map<String, JsonValue>,
) -> ToolOutput {
    if let Err(err) = check_keys(obj, &["action", "path"], "set_main_map arguments") {
        return err;
    }
    let res_path = match validate_map_path(project, obj) {
        Ok(p) => p,
        Err(e) => return e,
    };
    let Some(abs) = resolve_res_path(&project.root, &res_path) else {
        return ToolOutput::err(format!("path escapes the project root: {res_path}"));
    };
    if !abs.exists() {
        return ToolOutput::err(format!("{res_path} does not exist"));
    }

    let previous = project.main_map.clone();
    let mut doc = match mercury_mtext::load_file(&project.project_file) {
        Ok(d) => d,
        Err(e) => return ToolOutput::err(format!("could not load project file: {e}")),
    };
    set_mproj_prop(
        &mut doc,
        "project",
        "main_map",
        MtextValue::String(res_path.clone()),
    );
    if mercury_mtext::save_file(&project.project_file, &doc).is_err() {
        return ToolOutput::err("could not save the project file");
    }
    core.reload_project_metadata();
    ToolOutput::ok(json!({"path": res_path, "previous": previous}))
}

fn handle_update_settings(
    core: &dyn CoreUiHost,
    project: &ProjectSnapshot,
    obj: &Map<String, JsonValue>,
) -> ToolOutput {
    if let Err(err) = check_keys(
        obj,
        &["action", "settings"],
        "update_settings arguments",
    ) {
        return err;
    }
    let Some(settings_obj) = obj.get("settings").and_then(JsonValue::as_object) else {
        return ToolOutput::err("\"settings\" must be an object");
    };

    let mut pairs: Vec<(String, &JsonValue)> = Vec::new();
    for (key, value) in settings_obj {
        if matches!(
            key.as_str(),
            "render" | "build" | "physics" | "layers" | "tags"
        ) && let Some(nested) = value.as_object()
        {
            for (child, child_val) in nested {
                pairs.push((format!("{key}.{child}"), child_val));
            }
        } else {
            pairs.push((key.clone(), value));
        }
    }

    enum Mutation {
        Prop(&'static str, &'static str, MtextValue),
    }

    let mut pending: Vec<(String, Mutation)> = Vec::new();
    for (key, value) in pairs {
        if !SUPPORTED_SETTING_KEYS.contains(&key.as_str()) {
            let best = suggest_one(&key, SUPPORTED_SETTING_KEYS);
            return ToolOutput::err_with_suggestion(
                format!(
                    "unknown setting \"{key}\"{}",
                    did_you_mean(best.as_deref())
                ),
                best.unwrap_or_default(),
            );
        }
        let what = format!("\"{key}\"");
        match key.as_str() {
            "name" => {
                let Some(s) = value.as_str().filter(|s| !s.is_empty()) else {
                    return ToolOutput::err(format!("{what} must be a non-empty string"));
                };
                pending.push((key, Mutation::Prop("project", "name", MtextValue::String(s.to_owned()))));
            }
            "build.target" => {
                let Some(target) = value.as_str() else {
                    return ToolOutput::err(format!(
                        "{what} must be a CMake target name (or \"\" to clear)"
                    ));
                };
                if !target.is_empty() && !is_valid_target_name(target) {
                    return ToolOutput::err(format!(
                        "{what} must contain only letters, digits, '_', '.', '+' or '-', and must not start with '-'"
                    ));
                }
                pending.push((
                    key,
                    Mutation::Prop("build", "target", MtextValue::String(target.to_owned())),
                ));
            }
            "physics.gravity" => {
                let Some(arr) = value.as_array().filter(|a| a.len() == 3) else {
                    return ToolOutput::err(format!("{what} must be [x, y, z] numbers"));
                };
                let (Some(x), Some(y), Some(z)) =
                    (arr[0].as_f64(), arr[1].as_f64(), arr[2].as_f64())
                else {
                    return ToolOutput::err(format!("{what} must be [x, y, z] numbers"));
                };
                if !(x.is_finite() && y.is_finite() && z.is_finite()) {
                    return ToolOutput::err(format!("{what} must contain finite numbers"));
                }
                pending.push((
                    key,
                    Mutation::Prop(
                        "physics",
                        "gravity",
                        MtextValue::Vec3(Vec3::new(x as f32, y as f32, z as f32)),
                    ),
                ));
            }
            "physics.tick_rate" => {
                let Some(rate) = value.as_i64().filter(|&n| (1..=1000).contains(&n)) else {
                    return ToolOutput::err(format!("{what} must be an integer from 1 to 1000"));
                };
                pending.push((key, Mutation::Prop("physics", "tick_rate", MtextValue::Int(rate))));
            }
            "physics.queries_hit_triggers" => {
                let Some(b) = value.as_bool() else {
                    return ToolOutput::err(format!("{what} must be true or false"));
                };
                pending.push((
                    key,
                    Mutation::Prop("physics", "queries_hit_triggers", MtextValue::Bool(b)),
                ));
            }
            "layers.names" => {
                let Some(arr) = value.as_array().filter(|a| a.len() <= 32) else {
                    return ToolOutput::err(format!(
                        "{what} must be an array of at most 32 layer names (index = layer number)"
                    ));
                };
                let mut names = Vec::with_capacity(arr.len());
                for item in arr {
                    let Some(s) = item.as_str() else {
                        return ToolOutput::err(format!("{what} must contain only strings"));
                    };
                    names.push(MtextValue::String(s.to_owned()));
                }
                pending.push((key, Mutation::Prop("layers", "names", MtextValue::Array(names))));
            }
            "tags.names" => {
                let Some(arr) = value.as_array() else {
                    return ToolOutput::err(format!("{what} must be an array of tag names"));
                };
                let mut names = Vec::with_capacity(arr.len());
                for item in arr {
                    let Some(s) = item.as_str().filter(|s| !s.is_empty()) else {
                        return ToolOutput::err(format!(
                            "{what} must contain only non-empty strings"
                        ));
                    };
                    names.push(MtextValue::String(s.to_owned()));
                }
                pending.push((key, Mutation::Prop("tags", "names", MtextValue::Array(names))));
            }
            "render.renderer" => {
                let Some(mode) = value.as_str() else {
                    return ToolOutput::err(format!(
                        "{what} must be \"deferred\" or \"forward_plus\""
                    ));
                };
                if mode != "deferred" && mode != "forward_plus" {
                    let best = suggest_one(mode, &["deferred", "forward_plus"]);
                    return ToolOutput::err_with_suggestion(
                        format!("unknown renderer \"{mode}\"{}", did_you_mean(best.as_deref())),
                        best.unwrap_or_default(),
                    );
                }
                pending.push((
                    key,
                    Mutation::Prop("render", "renderer", MtextValue::String(mode.to_owned())),
                ));
            }
            "render.anti_aliasing" => {
                let Some(mode) = value.as_str() else {
                    return ToolOutput::err(format!("{what} must be \"none\", \"fxaa\" or \"taa\""));
                };
                if !matches!(mode, "none" | "fxaa" | "taa") {
                    let best = suggest_one(mode, &["none", "fxaa", "taa"]);
                    return ToolOutput::err_with_suggestion(
                        format!(
                            "unknown anti_aliasing mode \"{mode}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    );
                }
                pending.push((
                    key,
                    Mutation::Prop(
                        "render",
                        "anti_aliasing",
                        MtextValue::String(mode.to_owned()),
                    ),
                ));
            }
            "render.fsr_quality" => {
                let Some(quality) = value.as_str() else {
                    return ToolOutput::err(format!("{what} must be \"high\" or \"ultra\""));
                };
                if !matches!(quality, "high" | "ultra") {
                    let best = suggest_one(quality, &["high", "ultra"]);
                    return ToolOutput::err_with_suggestion(
                        format!(
                            "unknown fsr_quality \"{quality}\"{}",
                            did_you_mean(best.as_deref())
                        ),
                        best.unwrap_or_default(),
                    );
                }
                pending.push((
                    key,
                    Mutation::Prop(
                        "render",
                        "fsr_quality",
                        MtextValue::String(quality.to_owned()),
                    ),
                ));
            }
            "render.fsr" => {
                let Some(enabled) = value.as_bool() else {
                    return ToolOutput::err(format!("{what} must be true or false"));
                };
                pending.push((key, Mutation::Prop("render", "fsr", MtextValue::Bool(enabled))));
            }
            "render.scale" | "render.fsr_sharpness" => {
                let is_scale = key == "render.scale";
                let (min, max) = if is_scale { (0.5, 1.0) } else { (0.0, 1.0) };
                let Some(n) = value.as_f64() else {
                    return ToolOutput::err(format!("{what} must be a number"));
                };
                if !n.is_finite() || n < min || n > max {
                    return ToolOutput::err(format!("{what} must be between {min} and {max}"));
                }
                let field = if is_scale { "scale" } else { "fsr_sharpness" };
                pending.push((key, Mutation::Prop("render", field, MtextValue::Float(n))));
            }
            "input_actions" => {
                let Some(path) = value.as_str() else {
                    return ToolOutput::err(format!("{what} must be a res:// path to a .minput file"));
                };
                if !is_res_file(&project.root, path, INPUT_ACTIONS_EXTENSION) {
                    return ToolOutput::err(format!(
                        "{what} must be a res:// path ending in .minput inside the project"
                    ));
                }
                pending.push((
                    key,
                    Mutation::Prop("input", "actions", MtextValue::String(path.to_owned())),
                ));
            }
            _ => unreachable!(),
        }
    }

    if pending.is_empty() {
        return ToolOutput::err("no settings were given");
    }

    let mut doc = match mercury_mtext::load_file(&project.project_file) {
        Ok(d) => d,
        Err(e) => return ToolOutput::err(format!("could not load project file: {e}")),
    };
    let mut written = Vec::with_capacity(pending.len());
    for (key, mutation) in &pending {
        match mutation {
            Mutation::Prop(sec, field, val) => set_mproj_prop(&mut doc, sec, field, val.clone()),
        }
        written.push(key.clone());
    }
    if mercury_mtext::save_file(&project.project_file, &doc).is_err() {
        return ToolOutput::err("could not save the project file");
    }

    let reloaded = match mercury_mtext::load_file(&project.project_file) {
        Ok(d) => d,
        Err(e) => {
            return ToolOutput::err(format!(
                "saved the project file but it does not load again: {e}"
            ));
        }
    };
    core.reload_project_metadata();

    let mut stored = Map::new();
    for key in &written {
        if let Some(val) = stored_setting(&reloaded, key) {
            stored.insert(key.clone(), val);
        }
    }
    ToolOutput::ok(json!({
        "settings_written": written,
        "stored": stored,
    }))
}

pub fn handle_manage_maps_and_settings(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(obj) = args.as_object() else {
        return ToolOutput::err("arguments must be an object");
    };
    let Some(project) = core.project() else {
        return ToolOutput::err("no project is open");
    };
    let action = match string_field(obj, "action") {
        Ok(a) => a,
        Err(e) => return e,
    };
    if !MAP_ACTIONS.contains(&action.as_str()) {
        let best = suggest_one(&action, MAP_ACTIONS);
        return ToolOutput::err_with_suggestion(
            format!(
                "unknown action \"{action}\"{}",
                did_you_mean(best.as_deref())
            ),
            best.unwrap_or_default(),
        );
    }
    match action.as_str() {
        "create_map" => handle_create_map(core, &project, obj),
        "open_map" => handle_open_map(core, &project, obj),
        "set_main_map" => handle_set_main_map(core, &project, obj),
        _ => handle_update_settings(core, &project, obj),
    }
}
