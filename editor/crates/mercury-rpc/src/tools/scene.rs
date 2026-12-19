// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Scene, spatial, UI preview, and asset-authoring tools wired cleanly through
//! [`SceneRuntimeHost`] with pure-Rust fallbacks (`get_component_schema`,
//! `inspect_asset`, `get_editor_state`) and optional [`LegacyToolFallback`].

use serde_json::{Value as JsonValue, json};

use crate::backend::{
    CallContext, CoreUiHost, LegacyToolFallback, SceneRuntimeHost, ToolOutput,
};
use crate::tools::assets::inspect_asset_local;
use crate::util::{did_you_mean, suggest_one};

/// Returns `true` if `tool` belongs to the Scene/Spatial/UI domain.
pub fn is_scene_tool(tool: &str) -> bool {
    matches!(
        tool,
        "get_editor_state"
            | "get_component_schema"
            | "find_nodes"
            | "get_node"
            | "apply_scene_operations"
            | "select_node"
            | "save_map"
            | "undo"
            | "redo"
            | "create_or_update_asset"
            | "wire_event_callback"
            | "create_prefab_from_node"
            | "preview_ui_document"
            | "render_asset_preview"
            | "inspect_asset"
            | "query_scene_spatial"
            | "capture_viewport"
            | "bake_light_probes"
    )
}

fn handle_get_component_schema_local(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let registry = core.schema_registry();
    if let Some(ty) = args.get("type").and_then(JsonValue::as_str)
        && !ty.is_empty()
    {
        if let Some(comp) = registry.find_component(ty) {
            return ToolOutput::ok(json!({
                "kind": "component",
                "name": comp.name,
                "category": comp.category,
                "is_script": comp.is_script,
                "fields": comp.fields,
                "methods": comp.methods,
            }));
        }
        if let Some(asset) = registry.find_asset_type(ty) {
            return ToolOutput::ok(json!({
                "kind": "asset_type",
                "name": asset.name,
                "description": asset.description,
                "fields": asset.fields,
            }));
        }
        let mut names: Vec<&str> = registry
            .components()
            .iter()
            .map(|c| c.name.as_str())
            .collect();
        names.extend(registry.asset_types().iter().map(|a| a.name.as_str()));
        let best = suggest_one(ty, &names);
        return ToolOutput::err_with_suggestion(
            format!("unknown type \"{ty}\"{}", did_you_mean(best.as_deref())),
            best.unwrap_or_default(),
        );
    }

    let components: Vec<JsonValue> = registry
        .components()
        .iter()
        .map(|c| {
            json!({
                "name": c.name,
                "category": c.category,
                "is_script": c.is_script,
            })
        })
        .collect();
    let asset_types: Vec<JsonValue> = registry
        .asset_types()
        .iter()
        .map(|a| {
            json!({
                "name": a.name,
                "description": a.description,
            })
        })
        .collect();
    ToolOutput::ok(json!({
        "components": components,
        "asset_types": asset_types,
    }))
}

fn handle_get_editor_state_local(ctx: &CallContext, core: &dyn CoreUiHost) -> ToolOutput {
    let project_json = match core.project() {
        Some(p) => json!({
            "name": p.name,
            "root": p.root.to_string_lossy(),
            "main_map": p.main_map,
        }),
        None => JsonValue::Null,
    };
    let (open_map_path, open_map_dirty) = core
        .project()
        .map(|p| (p.open_map, p.map_dirty))
        .unwrap_or_default();
    ToolOutput::ok(json!({
        "project": project_json,
        "open_map": {
            "path": open_map_path,
            "dirty": open_map_dirty,
        },
        "selection": {
            "node": JsonValue::Null,
            "asset": "",
        },
        "camera": {
            "target": [0.0, 0.0, 0.0],
            "position": [0.0, 5.0, 10.0],
            "yaw": 0.0,
            "pitch": -20.0,
            "distance": 11.18,
            "view_2d": false,
        },
        "play_session_running": false,
        "rpc": {
            "read_only": ctx.read_only,
        },
        "console": {
            "errors": 0,
            "warnings": 0,
            "latest_cursor": core.console_latest_cursor(),
        },
    }))
}

pub async fn dispatch_scene(
    ctx: &CallContext,
    core: &dyn CoreUiHost,
    scene: Option<&dyn SceneRuntimeHost>,
    fallback: Option<&LegacyToolFallback>,
    tool: &str,
    args: &JsonValue,
    args_json: &str,
) -> ToolOutput {
    if let Some(host) = scene {
        return host.invoke_scene(tool, args).await;
    }

    if let Some(fb) = fallback {
        return match fb(tool, args_json) {
            Ok(out) => out,
            Err(e) => ToolOutput::err(e),
        };
    }

    // Pure-Rust fallbacks for read-only scene/schema tools when no SceneRuntimeHost is plugged in.
    match tool {
        "get_component_schema" => handle_get_component_schema_local(core, args),
        "get_editor_state" => handle_get_editor_state_local(ctx, core),
        "inspect_asset" => {
            let Some(proj) = core.project() else {
                return ToolOutput::err("no project is open");
            };
            let Some(res_path) = args.get("res_path").and_then(JsonValue::as_str) else {
                return ToolOutput::err("res_path is required and must be a string");
            };
            match inspect_asset_local(&proj.root, res_path) {
                Ok(val) => ToolOutput::ok(val),
                Err(err) => ToolOutput::err(err),
            }
        }
        _ => ToolOutput::err(format!("no SceneRuntimeHost configured for tool '{tool}'")),
    }
}
