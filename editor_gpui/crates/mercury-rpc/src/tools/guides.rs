// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Agent guides (`get_agent_guides`) and project structure classification shared
//! with `mercury://guides/*` and `mercury://project/structure` resources
//! (mirrors `editor/rpc/tools/guides.cc`).

use std::collections::BTreeMap;
use std::fs;
use std::path::Path;

use mercury_scene::input_actions::{InputActionType, parse_input_actions};
use serde_json::{Map, Value as JsonValue, json};

use crate::backend::{CallContext, CoreUiHost, ProjectSnapshot, ToolOutput};
use crate::catalogue::{ToolMode, all_tools};
use crate::util::{resolve_res_path, suggest_one, to_res_path, truncate_utf8, walk_files};

const GUIDE_AGENTS: &str = include_str!("../../../../../editor/rpc/guides/agents.md");
const GUIDE_CLAUDE: &str = include_str!("../../../../../editor/rpc/guides/claude.md");
const GUIDE_GEMINI: &str = include_str!("../../../../../editor/rpc/guides/gemini.md");
const GUIDE_COMMON: &str = include_str!("../../../../../editor/rpc/guides/common.md");
const GUIDE_CPP: &str = include_str!("../../../../../editor/rpc/guides/cpp.md");

/// Guide document names exposed by `get_agent_guides` and `mercury://guides/*`.
pub const GUIDE_NAMES: &[&str] = &["AGENTS.md", "CLAUDE.md", "GEMINI.md", "cpp"];

/// Default cap for `mercury://project/structure`.
pub const DEFAULT_STRUCTURE_CAP: usize = 2000;

const SAMPLE_ASSETS_PER_KIND: usize = 8;

/// Canonical structure categories in display order.
pub const STRUCTURE_KINDS: &[&str] = &[
    "project",
    "maps",
    "prefabs",
    "scripts",
    "ui",
    "input",
    "animators",
    "data_assets",
    "models",
    "textures",
    "audio",
];

fn lower_extension(path: &str) -> String {
    let fname = path.rsplit('/').next().unwrap_or(path);
    match fname.rfind('.') {
        Some(idx) => fname[idx..].to_ascii_lowercase(),
        None => String::new(),
    }
}

/// Maps a `res://` path to its project structure category, or `None` if ignored.
pub fn structure_kind_of(res_path: &str) -> Option<&'static str> {
    let ext = lower_extension(res_path);
    if ext.is_empty() {
        return None;
    }
    match ext.as_str() {
        ".mproj" => Some("project"),
        ".mmap" => Some("maps"),
        ".mprefab" => Some("prefabs"),
        ".h" | ".hpp" | ".cc" | ".cpp"
            if res_path.starts_with("res://Source/") || res_path.starts_with("res://src/") =>
        {
            Some("scripts")
        }
        ".uxml" | ".uss" => Some("ui"),
        ".minput" => Some("input"),
        ".manim" => Some("animators"),
        ".masset" => Some("data_assets"),
        ".glb" | ".gltf" | ".fbx" | ".obj" => Some("models"),
        ".png" | ".jpg" | ".jpeg" | ".bmp" | ".tga" | ".hdr" | ".exr" | ".webp" | ".ktx2"
        | ".dds" => Some("textures"),
        ".wav" | ".ogg" | ".mp3" | ".flac" | ".maudio" => Some("audio"),
        _ => None,
    }
}

/// Walks `project_root` collecting all project files that belong to any
/// [`STRUCTURE_KINDS`] category, sorted by `res://` path.
pub fn list_structure_files(project_root: &Path) -> Vec<String> {
    let mut out = Vec::new();
    for path in walk_files(project_root, true, &|name| {
        name.starts_with('.') || name == "build"
    }) {
        let Some(res_path) = to_res_path(project_root, &path) else {
            continue;
        };
        if structure_kind_of(&res_path).is_some() {
            out.push(res_path);
        }
    }
    out.sort();
    out
}

/// Classifies `res_paths` into the `mercury://project/structure` JSON payload.
pub fn classify_project_files(res_paths: &[String], cap: Option<usize>) -> JsonValue {
    let mut by_kind: BTreeMap<&'static str, Vec<&str>> = BTreeMap::new();
    let mut total: usize = 0;
    for path in res_paths {
        if let Some(kind) = structure_kind_of(path) {
            by_kind.entry(kind).or_default().push(path.as_str());
            total += 1;
        }
    }

    let limit = cap.unwrap_or(usize::MAX);
    let mut kinds = Map::new();
    let mut counts = Map::new();
    let mut returned: usize = 0;

    for &kind in STRUCTURE_KINDS {
        let mut list = Vec::new();
        let count = if let Some(paths) = by_kind.get(kind) {
            for &p in paths {
                if returned >= limit {
                    break;
                }
                list.push(JsonValue::String(p.to_owned()));
                returned += 1;
            }
            paths.len()
        } else {
            0
        };
        kinds.insert(kind.to_owned(), JsonValue::Array(list));
        counts.insert(kind.to_owned(), json!(count));
    }

    json!({
        "kinds": kinds,
        "counts": counts,
        "total": total,
        "returned": returned,
        "truncated": returned < total,
        "cap": cap,
    })
}

/// Builds the full `mercury://project/structure` JSON object for `project`.
pub fn project_structure_json(project: &ProjectSnapshot, cap: Option<usize>) -> JsonValue {
    let files = list_structure_files(&project.root);
    let mut structure = classify_project_files(&files, cap);
    if let Some(obj) = structure.as_object_mut() {
        obj.insert("name".to_owned(), json!(project.name));
        obj.insert("main_map".to_owned(), json!(project.main_map));
    }
    structure
}

fn inline_code(text: &str, max: usize) -> String {
    let mut out = String::new();
    let mut cut = false;
    for ch in text.chars() {
        let next_ch = if ch == '`' {
            '\''
        } else if (ch as u32) < 0x20 || (ch as u32) == 0x7f {
            ' '
        } else {
            ch
        };
        if out.len() + next_ch.len_utf8() > max {
            cut = true;
            break;
        }
        out.push(next_ch);
    }
    if cut {
        let trimmed = truncate_utf8(&out, max);
        return format!("`{trimmed}...`");
    }
    format!("`{out}`")
}

fn join_inline(items: &[String]) -> String {
    items
        .iter()
        .map(|s| inline_code(s, 200))
        .collect::<Vec<_>>()
        .join(", ")
}

fn mode_label(mode: ToolMode) -> &'static str {
    match mode {
        ToolMode::Read => "Read",
        ToolMode::Write => "Write",
        ToolMode::Exec => "Exec",
    }
}

fn tools_section() -> String {
    let mut rows: Vec<(&str, ToolMode)> = all_tools().iter().map(|t| (t.name, t.mode)).collect();
    rows.sort_by_key(|(name, _)| *name);

    let mut out = format!(
        "{} tools. Read tools only look; Write tools change the project, the map or the editor; Exec tools run user code or processes. Each tool's description and argument schema are in the RPC tool list.\n\n| Tool | Mode |\n|---|---|\n",
        rows.len()
    );
    for (name, mode) in rows {
        out.push_str(&format!("| `{name}` | {} |\n", mode_label(mode)));
    }
    out
}

fn append_input_actions(project: &ProjectSnapshot, out: &mut String) {
    if project.input_actions_path.is_empty() {
        out.push_str("- Input actions: none (no `[input] actions` in the project file).\n");
        return;
    }
    out.push_str(&format!(
        "- Input actions asset: {}\n",
        inline_code(&project.input_actions_path, 200)
    ));
    let Some(file) = resolve_res_path(&project.root, &project.input_actions_path) else {
        out.push_str("  - The file could not be read.\n");
        return;
    };
    let Ok(source) = fs::read_to_string(&file) else {
        out.push_str("  - The file could not be read.\n");
        return;
    };
    let (desc, _warnings) = match parse_input_actions(&source) {
        Ok(d) => d,
        Err(err) => {
            out.push_str(&format!(
                "  - The file could not be parsed: {}\n",
                inline_code(&err.to_string(), 200)
            ));
            return;
        }
    };
    out.push_str(&format!(
        "  - Action maps: {}\n",
        if desc.maps.is_empty() {
            "none".to_owned()
        } else {
            join_inline(&desc.maps)
        }
    ));
    if desc.actions.is_empty() {
        out.push_str("  - Actions: none\n");
        return;
    }
    out.push_str("  - Actions (name, type):\n");
    for action in &desc.actions {
        let type_name = match action.action_type {
            InputActionType::Value => "value",
            InputActionType::PassThrough => "passthrough",
            InputActionType::Button => "button",
        };
        let suffix = if action.vector2 { ", vector2" } else { "" };
        out.push_str(&format!(
            "    - {} ({type_name}{suffix})\n",
            inline_code(&action.full_name(), 200)
        ));
    }
}

fn project_section(project: Option<&ProjectSnapshot>) -> String {
    let Some(proj) = project else {
        return "No project is open in the editor.\n".to_owned();
    };
    let mut out = String::new();
    out.push_str(&format!("- Name: {}\n", inline_code(&proj.name, 200)));
    let proj_res = to_res_path(&proj.root, &proj.project_file)
        .unwrap_or_else(|| proj.project_file.to_string_lossy().into_owned());
    out.push_str(&format!("- Project file: {}\n", inline_code(&proj_res, 200)));
    out.push_str(&format!(
        "- Main map: {}\n",
        if proj.main_map.is_empty() {
            "none set".to_owned()
        } else {
            inline_code(&proj.main_map, 200)
        }
    ));
    out.push_str(&format!(
        "- Window: {} x {}\n",
        proj.window_width, proj.window_height
    ));
    out.push_str(&format!(
        "- Physics: gravity ({}, {}, {}) units per second squared, {} fixed ticks per second\n",
        proj.gravity[0], proj.gravity[1], proj.gravity[2], proj.tick_rate
    ));
    if !proj.build_target.is_empty() {
        out.push_str(&format!(
            "- C++ build target: {}\n",
            inline_code(&proj.build_target, 200)
        ));
    }

    let layers: Vec<String> = proj
        .layer_names
        .iter()
        .enumerate()
        .filter(|(_, name)| !name.is_empty())
        .map(|(i, name)| format!("{i} {}", inline_code(name, 200)))
        .collect();
    out.push_str(&format!(
        "- Layers (index name): {}\n",
        if layers.is_empty() {
            "none".to_owned()
        } else {
            layers.join(", ")
        }
    ));
    out.push_str(&format!("- Tags: {}\n", join_inline(&proj.tags)));
    append_input_actions(proj, &mut out);

    let structure = classify_project_files(&list_structure_files(&proj.root), None);
    out.push_str(&format!(
        "\nSample files (up to {SAMPLE_ASSETS_PER_KIND} per kind; the mercury://project/structure resource lists them all):\n\n"
    ));
    for &kind in STRUCTURE_KINDS {
        let count = structure["counts"][kind].as_u64().unwrap_or(0) as usize;
        if count == 0 {
            continue;
        }
        let files = structure["kinds"][kind]
            .as_array()
            .map(Vec::as_slice)
            .unwrap_or(&[]);
        let names: Vec<String> = files
            .iter()
            .take(SAMPLE_ASSETS_PER_KIND)
            .filter_map(JsonValue::as_str)
            .map(|s| inline_code(s, 200))
            .collect();
        out.push_str(&format!("- {kind} ({count}): {}", names.join(", ")));
        if count > SAMPLE_ASSETS_PER_KIND {
            out.push_str(", ...");
        }
        out.push('\n');
    }
    out
}

fn expand_placeholders(text: &str, values: &[(&str, &str)]) -> String {
    let mut out = String::with_capacity(text.len());
    let mut pos = 0;
    while pos < text.len() {
        let Some(rel_open) = text[pos..].find("{{") else {
            break;
        };
        let open = pos + rel_open;
        let Some(rel_close) = text[open + 2..].find("}}") else {
            break;
        };
        let close = open + 2 + rel_close;
        out.push_str(&text[pos..open]);
        let key = &text[open + 2..close];
        if let Some((_, val)) = values.iter().find(|(k, _)| *k == key) {
            out.push_str(val);
        } else {
            out.push_str(&text[open..close + 2]);
        }
        pos = close + 2;
    }
    out.push_str(&text[pos..]);
    out
}

/// Renders one guide by exact name (`AGENTS.md`, `CLAUDE.md`, `GEMINI.md`, or `cpp`).
pub fn build_guide(ctx: &CallContext, core: &dyn CoreUiHost, name: &str) -> Option<String> {
    let header = match name {
        "AGENTS.md" => GUIDE_AGENTS,
        "CLAUDE.md" => GUIDE_CLAUDE,
        "GEMINI.md" => GUIDE_GEMINI,
        "cpp" => return Some(GUIDE_CPP.to_owned()),
        _ => return None,
    };
    let mut text = String::with_capacity(header.len() + GUIDE_COMMON.len());
    text.push_str(header);
    text.push_str(GUIDE_COMMON);

    let url = if ctx.server_endpoint.is_empty() {
        "http://127.0.0.1:<chosen when the server starts>".to_owned()
    } else {
        ctx.server_endpoint.clone()
    };
    let edits = if !ctx.read_only {
        "enabled (Access Mode: Allow Scene Edits), so Write and Exec tools work."
    } else {
        "disabled (Access Mode: Read-Only): Write and Exec tools are refused. Ask the user to switch the Access Mode in **File > Preferences > CLI / gRPC** if you need to change the project."
    };
    let tools = tools_section();
    let project_snap = core.project();
    let project_md = project_section(project_snap.as_ref());

    Some(expand_placeholders(
        &text,
        &[
            ("url", &url),
            ("edits", edits),
            ("tools", &tools),
            ("project", &project_md),
        ],
    ))
}

pub fn handle_get_agent_guides(
    ctx: &CallContext,
    core: &dyn CoreUiHost,
    args: &JsonValue,
) -> ToolOutput {
    let mut names: Vec<String> = Vec::new();
    if let Some(files) = args.get("files")
        && !files.is_null()
    {
        let Some(arr) = files.as_array() else {
            return ToolOutput::err("files must be an array of guide names");
        };
        for item in arr {
            let Some(name) = item.as_str() else {
                return ToolOutput::err("files must be an array of guide names (strings)");
            };
            if !GUIDE_NAMES.contains(&name) {
                let best = suggest_one(name, GUIDE_NAMES).unwrap_or_default();
                return ToolOutput::err_with_suggestion(
                    format!(
                        "unknown guide \"{name}\"; the guides are AGENTS.md, CLAUDE.md, GEMINI.md and cpp"
                    ),
                    best,
                );
            }
            if !names.iter().any(|n| n == name) {
                names.push(name.to_owned());
            }
        }
    }
    if names.is_empty() {
        names = GUIDE_NAMES.iter().map(|s| (*s).to_owned()).collect();
    }

    let list: Vec<JsonValue> = names
        .into_iter()
        .filter_map(|name| {
            build_guide(ctx, core, &name).map(|content| {
                json!({
                    "name": name,
                    "content": content,
                })
            })
        })
        .collect();
    ToolOutput::ok(json!({"files": list}))
}
