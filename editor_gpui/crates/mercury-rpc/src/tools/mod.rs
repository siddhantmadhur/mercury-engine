// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Trait-backed RPC tool router dispatching all 61 Mercury editor RPC tools and
//! reserved `__resources/list` / `__resources/read` handlers with zero FFI.

pub mod assets;
pub mod build_play;
pub mod core;
pub mod guides;
pub mod project;
pub mod resources;
pub mod scene;

use std::path::PathBuf;
use std::sync::Arc;

use serde_json::Value as JsonValue;

use crate::backend::{
    BuildPlayHost, CallContext, CoreUiHost, LegacyToolFallback, RpcHost, SceneRuntimeHost,
    ToolFuture, ToolOutput,
};

/// Reserved internal tool name used by `EditorService::ListResources`.
pub const RESOURCES_LIST_TOOL: &str = "__resources/list";
/// Reserved internal tool name used by `EditorService::ReadResource`.
pub const RESOURCES_READ_TOOL: &str = "__resources/read";

/// Pure-Rust RPC tool router implementing [`RpcHost`].
///
/// Combines:
/// - [`CoreUiHost`]: always present (guides, resources, console, project info,
///   validation, checkpoints, maps/settings, input actions, animator)
/// - optional [`BuildPlayHost`]: build/play/hot-reload/sim tools
/// - optional [`SceneRuntimeHost`]: scene/spatial/UI/viewport tools
/// - optional [`LegacyToolFallback`]: transition bridge for unmigrated tools
pub struct RpcToolRouter {
    core: Arc<dyn CoreUiHost>,
    build_play: Option<Arc<dyn BuildPlayHost>>,
    scene: Option<Arc<dyn SceneRuntimeHost>>,
    fallback: Option<LegacyToolFallback>,
}

impl RpcToolRouter {
    pub fn new(core: Arc<dyn CoreUiHost>) -> Self {
        Self {
            core,
            build_play: None,
            scene: None,
            fallback: None,
        }
    }

    pub fn with_build_play(mut self, host: Arc<dyn BuildPlayHost>) -> Self {
        self.build_play = Some(host);
        self
    }

    pub fn with_scene(mut self, host: Arc<dyn SceneRuntimeHost>) -> Self {
        self.scene = Some(host);
        self
    }

    pub fn with_fallback(mut self, fallback: LegacyToolFallback) -> Self {
        self.fallback = Some(fallback);
        self
    }

    pub fn core(&self) -> &Arc<dyn CoreUiHost> {
        &self.core
    }
}

impl RpcHost for RpcToolRouter {
    fn invoke<'a>(
        &'a self,
        ctx: CallContext,
        tool: &'a str,
        args_json: &'a str,
    ) -> ToolFuture<'a> {
        Box::pin(async move {
            let trimmed = args_json.trim();
            let parsed: JsonValue = if trimmed.is_empty() {
                JsonValue::Object(serde_json::Map::new())
            } else {
                match serde_json::from_str::<JsonValue>(trimmed) {
                    Ok(v) if v.is_object() || v.is_null() => {
                        if v.is_null() {
                            JsonValue::Object(serde_json::Map::new())
                        } else {
                            v
                        }
                    }
                    _ => return ToolOutput::err("the tool arguments are not a JSON object"),
                }
            };

            match tool {
                // Core / Diagnostics
                "ping" => core::handle_ping(&ctx),
                "read_console" => core::handle_read_console(self.core.as_ref(), &parsed),
                "get_crash_reports" => core::handle_get_crash_reports(self.core.as_ref(), &parsed),
                "get_editor_flamegraph" => {
                    core::handle_get_editor_flamegraph(self.core.as_ref(), &parsed)
                }
                "capture_editor_panel" => {
                    core::handle_capture_editor_panel(self.core.as_ref(), &parsed)
                }

                // Guides & Resources & Search
                "get_agent_guides" => {
                    guides::handle_get_agent_guides(&ctx, self.core.as_ref(), &parsed)
                }
                RESOURCES_LIST_TOOL => resources::handle_list_resources(),
                RESOURCES_READ_TOOL => {
                    resources::handle_read_resource(
                        &ctx,
                        self.core.as_ref(),
                        self.scene.as_deref(),
                        &parsed,
                    )
                    .await
                }
                "search_api" => resources::handle_search_api(self.core.as_ref(), &parsed),
                "search_examples" => resources::handle_search_examples(self.core.as_ref(), &parsed),

                // Assets / Validation / VCS / Maps & Settings / InputActions / Animator
                "list_project_assets" => {
                    assets::handle_list_project_assets(self.core.as_ref(), &parsed)
                }
                "validate_project" => assets::handle_validate_project(self.core.as_ref()),
                "manage_checkpoints" => {
                    project::handle_manage_checkpoints(self.core.as_ref(), &parsed)
                }
                "manage_maps_and_settings" => {
                    project::handle_manage_maps_and_settings(self.core.as_ref(), &parsed)
                }
                "manage_input_actions" => {
                    project::handle_manage_input_actions(self.core.as_ref(), &parsed)
                }
                "inspect_or_edit_animator" => {
                    project::handle_inspect_or_edit_animator(self.core.as_ref(), &parsed)
                }

                // Build / Play / Hot-Reload / Sim
                t if build_play::is_build_play_tool(t) => {
                    build_play::dispatch_build_play(
                        self.core.as_ref(),
                        self.build_play.as_deref(),
                        self.fallback.as_ref(),
                        t,
                        &parsed,
                        trimmed,
                    )
                    .await
                }

                // Scene / Spatial / UI / Asset Preview
                t if scene::is_scene_tool(t) => {
                    scene::dispatch_scene(
                        &ctx,
                        self.core.as_ref(),
                        self.scene.as_deref(),
                        self.fallback.as_ref(),
                        t,
                        &parsed,
                        trimmed,
                    )
                    .await
                }

                // Unknown tool (or custom test tool handled by fallback)
                other => {
                    if let Some(fb) = &self.fallback {
                        match fb(other, trimmed) {
                            Ok(out) => out,
                            Err(e) => ToolOutput::err(e),
                        }
                    } else {
                        ToolOutput::err(format!("unknown tool {other}"))
                    }
                }
            }
        })
    }

    fn undo_depth(&self) -> usize {
        self.core.undo_depth()
    }

    fn project_root(&self) -> Option<PathBuf> {
        self.core.project().map(|p| p.root)
    }
}
