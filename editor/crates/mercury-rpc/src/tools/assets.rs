// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Asset listing (`list_project_assets`), project validation (`validate_project`
//! via `mercury-schema`), and local pure-Rust asset inspection (`inspect_asset_local`).

use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

use mercury_schema::{mtext_value_to_json, validate_project};
use serde_json::{Map, Value as JsonValue, json};

use crate::backend::{CoreUiHost, ToolOutput};
use crate::util::{
    RES_PREFIX, did_you_mean, glob_match, is_res_path, resolve_res_path, suggest_one, to_res_path,
    walk_files,
};

const DEFAULT_LIMIT: usize = 100;
const MAX_LIMIT: usize = 1000;
const MAX_GLOB_LENGTH: usize = 256;

const BUILTIN_IMPORTER_TYPES: &[&str] = &[
    "Map",
    "Prefab",
    "Model",
    "Texture",
    "AudioClip",
    "Font",
    "UXML",
    "StyleSheet",
    "AnimatorController",
    "InputActions",
    "Script",
    "Material",
];

struct ProjectFile {
    res_path: String,
    file: PathBuf,
}

fn walk_project(project_root: &Path) -> Vec<ProjectFile> {
    let mut files = Vec::new();
    for path in walk_files(project_root, true, &|name| {
        name.starts_with('.') || name == "build"
    }) {
        let Some(res_path) = to_res_path(project_root, &path) else {
            continue;
        };
        files.push(ProjectFile {
            res_path,
            file: path,
        });
    }
    files.sort_by(|a, b| a.res_path.cmp(&b.res_path));
    files
}

fn asset_type_of(entry: &ProjectFile) -> Option<String> {
    let ext = entry
        .file
        .extension()
        .and_then(|s| s.to_str())
        .map(|s| format!(".{}", s.to_ascii_lowercase()))
        .unwrap_or_default();

    if ext == ".masset" {
        if let Ok(doc) = mercury_mtext::load_file(&entry.file)
            && let Some(sec) = doc.find("asset")
        {
            let ty = mercury_mtext::get_string_key(sec, "type", "");
            if !ty.is_empty() {
                return Some(ty);
            }
        }
        return Some("Unknown".to_owned());
    }

    if matches!(ext.as_str(), ".h" | ".hpp" | ".cc" | ".cpp")
        && (entry.res_path.starts_with("res://Source/")
            || entry.res_path.starts_with("res://Extensions/")
            || entry.res_path.starts_with("res://src/")
            || entry.res_path.starts_with("res://system/"))
    {
        return Some("Script".to_owned());
    }

    let ty = match ext.as_str() {
        ".mmap" => "Map",
        ".mprefab" => "Prefab",
        ".glb" | ".gltf" | ".fbx" | ".obj" => "Model",
        ".png" | ".jpg" | ".jpeg" | ".bmp" | ".tga" | ".hdr" | ".exr" | ".webp" | ".ktx2"
        | ".dds" => "Texture",
        ".wav" | ".ogg" | ".mp3" | ".flac" | ".maudio" => "AudioClip",
        ".ttf" | ".otf" => "Font",
        ".uxml" => "UXML",
        ".uss" => "StyleSheet",
        ".manim" => "AnimatorController",
        ".minput" => "InputActions",
        _ => return None,
    };
    Some(ty.to_owned())
}

/// Pure-Rust fallback inspector for project assets (`.masset`, `.mmap`, `.mprefab`,
/// `.manim`, `.minput`, and generic file metadata for binary assets).
pub fn inspect_asset_local(project_root: &Path, res_path: &str) -> Result<JsonValue, String> {
    if !is_res_path(res_path) {
        return Err(format!("not a res:// path: {res_path}"));
    }
    let Some(file) = resolve_res_path(project_root, res_path) else {
        return Err(format!("path escapes project root: {res_path}"));
    };
    if !file.is_file() {
        return Err(format!("asset not found: {res_path}"));
    }
    let bytes = fs::metadata(&file).map(|m| m.len()).unwrap_or(0);
    let ext = file
        .extension()
        .and_then(|s| s.to_str())
        .map(|s| format!(".{}", s.to_ascii_lowercase()))
        .unwrap_or_default();

    if ext == ".masset" {
        let doc = mercury_mtext::load_file(&file)
            .map_err(|e| format!("failed to parse {res_path}: {e}"))?;
        let asset_type = doc
            .find("asset")
            .map(|s| mercury_mtext::get_string_key(s, "type", "Unknown"))
            .unwrap_or_else(|| "Unknown".to_owned());
        let mut fields = Map::new();
        if let Some(asset_sec) = doc.find("asset") {
            for prop in asset_sec.properties.iter() {
                fields.insert(prop.key.clone(), mtext_value_to_json(&prop.value));
            }
        }
        if let Some(props_sec) = doc.find("properties") {
            for prop in props_sec.properties.iter() {
                fields.insert(prop.key.clone(), mtext_value_to_json(&prop.value));
            }
        }
        return Ok(json!({
            "res_path": res_path,
            "type": asset_type,
            "bytes": bytes,
            "fields": fields,
        }));
    }

    if ext == ".manim" {
        let (ctrl, warnings) = mercury_scene::animator::AnimatorController::load(&file)
            .map_err(|e| format!("failed to load {res_path}: {e}"))?;
        return Ok(mercury_scene::animator::animator_to_rpc_json(
            &ctrl, res_path, &warnings,
        ));
    }

    if ext == ".minput" {
        let text = fs::read_to_string(&file)
            .map_err(|e| format!("failed to read {res_path}: {e}"))?;
        let (desc, _warnings) = mercury_scene::input_actions::parse_input_actions(&text)
            .map_err(|e| format!("failed to parse {res_path}: {e}"))?;
        return Ok(json!({
            "res_path": res_path,
            "type": "InputActions",
            "bytes": bytes,
            "maps": desc.maps,
            "action_count": desc.actions.len(),
            "header": desc.header,
            "class_name": desc.class_name,
        }));
    }

    let pf = ProjectFile {
        res_path: res_path.to_owned(),
        file: file.clone(),
    };
    let ty = asset_type_of(&pf).unwrap_or_else(|| "File".to_owned());
    Ok(json!({
        "res_path": res_path,
        "type": ty,
        "bytes": bytes,
    }))
}

pub fn handle_list_project_assets(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(project) = core.project() else {
        return ToolOutput::err("no project is open");
    };

    let type_filter = match args.get("type") {
        None | Some(JsonValue::Null) => None,
        Some(v) => match v.as_str() {
            Some(s) if !s.is_empty() => Some(s.to_owned()),
            Some(_) => None,
            None => return ToolOutput::err("type must be a string"),
        },
    };

    let glob = match args.get("path_glob") {
        None | Some(JsonValue::Null) => None,
        Some(v) => match v.as_str() {
            Some(s) => {
                if s.len() > MAX_GLOB_LENGTH {
                    return ToolOutput::err(format!(
                        "path_glob is longer than {MAX_GLOB_LENGTH} characters"
                    ));
                }
                if s.is_empty() {
                    None
                } else if is_res_path(s) {
                    Some(s.to_owned())
                } else {
                    Some(format!("{RES_PREFIX}{s}"))
                }
            }
            None => return ToolOutput::err("path_glob must be a string"),
        },
    };

    let include_details = match args.get("include_details") {
        None | Some(JsonValue::Null) => false,
        Some(v) => match v.as_bool() {
            Some(b) => b,
            None => return ToolOutput::err("include_details must be true or false"),
        },
    };

    let limit = match args.get("limit") {
        None | Some(JsonValue::Null) => DEFAULT_LIMIT,
        Some(v) => match v.as_i64() {
            Some(n) if n >= 1 => (n as usize).min(MAX_LIMIT),
            _ => {
                return ToolOutput::err(format!(
                    "limit must be a whole number from 1 to {MAX_LIMIT}"
                ));
            }
        },
    };

    let files = walk_project(&project.root);
    let mut assets: Vec<(&ProjectFile, String)> = Vec::new();
    let mut observed_types: BTreeSet<String> = BTreeSet::new();

    for entry in &files {
        if let Some(ref pattern) = glob
            && !glob_match(pattern, &entry.res_path)
        {
            continue;
        }
        let Some(ty) = asset_type_of(entry) else {
            continue;
        };
        observed_types.insert(ty.clone());
        assets.push((entry, ty));
    }

    if let Some(ref wanted_raw) = type_filter {
        let mut known_set: BTreeSet<String> = BUILTIN_IMPORTER_TYPES
            .iter()
            .map(|s| (*s).to_owned())
            .collect();
        for at in core.schema_registry().asset_types() {
            known_set.insert(at.name.clone());
        }
        known_set.extend(observed_types.iter().cloned());
        let known: Vec<String> = known_set.into_iter().collect();

        let wanted = wanted_raw.to_ascii_lowercase();
        let exists = known.iter().any(|k| k.to_ascii_lowercase() == wanted);
        if !exists {
            let refs: Vec<&str> = known.iter().map(String::as_str).collect();
            let best = suggest_one(wanted_raw, &refs);
            let mut err = ToolOutput::err_with_suggestion(
                format!(
                    "unknown asset type '{wanted_raw}'{}",
                    did_you_mean(best.as_deref())
                ),
                best.unwrap_or_default(),
            );
            err.result["known_types"] = json!(known);
            return err;
        }
        assets.retain(|(_, ty)| ty.to_ascii_lowercase() == wanted);
    }

    let truncated = assets.len() > limit;
    if truncated {
        assets.truncate(limit);
    }

    let mut list = Vec::with_capacity(assets.len());
    for (pf, ty) in assets {
        let bytes = fs::metadata(&pf.file).map(|m| m.len()).unwrap_or(0);
        let mut item = json!({
            "res_path": pf.res_path,
            "type": ty,
            "bytes": bytes,
        });
        if include_details {
            match inspect_asset_local(&project.root, &pf.res_path) {
                Ok(details) => item["details"] = details,
                Err(err) => item["details"] = json!({"error": err}),
            }
        }
        list.push(item);
    }

    ToolOutput::ok(json!({
        "assets": list,
        "truncated": truncated,
    }))
}

pub fn handle_validate_project(core: &dyn CoreUiHost) -> ToolOutput {
    let Some(project) = core.project() else {
        return ToolOutput::err("no project is open");
    };
    let registry = core.schema_registry();
    let report = validate_project(&project.root, &registry);
    match serde_json::from_str::<JsonValue>(&report.to_json()) {
        Ok(val) => ToolOutput::ok(val),
        Err(_) => ToolOutput::err("the validation report is not JSON"),
    }
}
