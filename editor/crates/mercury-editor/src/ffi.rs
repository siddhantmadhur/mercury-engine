// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust Mercury Editor engine facade (`MercuryEngine`) and UI snapshot
//! models with zero C++ engine FFI.

#![allow(dead_code)]

use std::sync::{Arc, Mutex};

use glam::{Vec2, Vec3};
use mercury_mtext::Value;
use mercury_runtime_ipc::SurfaceKind;
use mercury_scene::scene_view::{
    OVERLAY_CIRCLE, OVERLAY_CIRCLE_FILLED, OVERLAY_LINE, OVERLAY_QUAD, OVERLAY_QUAD_FILLED,
    OVERLAY_RECT, OVERLAY_RECT_FILLED, OVERLAY_TEXT, OVERLAY_TRIANGLE_FILLED,
};
use mercury_scene::ui_builder::UiBuilderSelection;
use serde::{Deserialize, Serialize};

use crate::backend::engine::{
    EngineCore, anim_cond_mode_from_id, anim_param_type_from_id, input_action_type_from_id,
    mtext_color_from_rgba, parse_ui_path, ui_selection_element,
};
use crate::backend::rpc_bridge::RpcRuntime;

pub type MeOverlayCmd = mercury_scene::scene_view::OverlayCmd;
pub type OverlayBatch = mercury_scene::scene_view::OverlayBatch;

pub const ME_OVERLAY_LINE: u32 = OVERLAY_LINE;
pub const ME_OVERLAY_CIRCLE: u32 = OVERLAY_CIRCLE;
pub const ME_OVERLAY_CIRCLE_FILLED: u32 = OVERLAY_CIRCLE_FILLED;
pub const ME_OVERLAY_RECT: u32 = OVERLAY_RECT;
pub const ME_OVERLAY_RECT_FILLED: u32 = OVERLAY_RECT_FILLED;
pub const ME_OVERLAY_QUAD: u32 = OVERLAY_QUAD;
pub const ME_OVERLAY_QUAD_FILLED: u32 = OVERLAY_QUAD_FILLED;
pub const ME_OVERLAY_TRIANGLE_FILLED: u32 = OVERLAY_TRIANGLE_FILLED;
pub const ME_OVERLAY_TEXT: u32 = OVERLAY_TEXT;

#[derive(Clone, Copy, Debug, Default)]
pub struct MeFastTickState {
    pub hierarchy_revision: u64,
    pub map_revision: u64,
    pub selection_revision: u64,
    pub view_revision: u64,
    pub console_version: u64,
    pub selected_uid: u64,
    pub ui_builder_rev: u64,
    pub input_actions_rev: u64,
    pub animator_rev: u64,
    pub vcs_rev: u64,
    pub activity_rev: u64,
    pub agent_edit_count: u64,
    pub consent_rev: u64,
    pub scene_frame_id: u64,
    pub preview_frame_id: u64,
    pub ui_frame_id: u64,
    pub asset_preview_rev: u64,
    pub fps: f32,
    pub tool: i32,
    pub handle_space: i32,
    pub play_state: i32,
    pub flags: u32,
}

pub const ME_TICK_FLAG_HAS_PROJECT: u32 = 1 << 0;
pub const ME_TICK_FLAG_DIRTY: u32 = 1 << 1;
pub const ME_TICK_FLAG_HAS_UNSAVED: u32 = 1 << 2;
pub const ME_TICK_FLAG_CAN_UNDO: u32 = 1 << 3;
pub const ME_TICK_FLAG_CAN_REDO: u32 = 1 << 4;
pub const ME_TICK_FLAG_IS_PLAYING: u32 = 1 << 5;
pub const ME_TICK_FLAG_VIEW_2D: u32 = 1 << 6;
pub const ME_TICK_FLAG_RELEASE_BUSY: u32 = 1 << 7;
pub const ME_TICK_FLAG_MODEL_PRELOADING: u32 = 1 << 8;
pub const ME_TICK_FLAG_FOCUS_UI: u32 = 1 << 9;
pub const ME_TICK_FLAG_FOCUS_INPUT: u32 = 1 << 10;
pub const ME_TICK_FLAG_FOCUS_ANIM: u32 = 1 << 11;
pub const ME_TICK_FLAG_SHOW_METAL_HUD: u32 = 1 << 12;
pub const ME_TICK_FLAG_RENDER_ACTIVE: u32 = 1 << 13;
pub const ME_TICK_FLAG_GPU_BUSY: u32 = 1 << 14;

// --- UI Snapshot DTOs ---

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ProjectEntry {
    pub name: String,
    pub path: String,
    pub exists: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct EditorStateSnapshot {
    pub version: String,
    #[serde(default)]
    pub version_tag: String,
    #[serde(default)]
    pub git_commit: String,
    #[serde(default)]
    pub build_type: String,
    pub has_project: bool,
    pub project_name: String,
    pub project_root: String,
    pub map_display_name: String,
    pub map_path: String,
    pub window_title: String,
    pub dirty: bool,
    #[serde(default)]
    pub has_unsaved_changes: bool,
    #[serde(default)]
    pub release_busy: bool,
    #[serde(default)]
    pub show_metal_hud: bool,
    #[serde(default)]
    pub needs_privacy_consent: bool,
    #[serde(default)]
    pub has_unread_crashes: bool,
    #[serde(default)]
    pub needs_layout_migration: bool,
    #[serde(default)]
    pub project_trusted: bool,
    #[serde(default)]
    pub has_trust_decision: bool,
    #[serde(default)]
    pub model_preloading: bool,
    #[serde(default)]
    pub pending_import_path: String,
    #[serde(default = "default_console_scale")]
    pub console_text_scale: i32,
    pub can_undo: bool,
    pub can_redo: bool,
    pub is_playing: bool,
    pub play_state: String,
    pub tool: String,
    pub handle_space: String,
    #[serde(default)]
    pub view_2d: bool,
    pub hint_text: String,
    pub hierarchy_revision: u64,
    pub map_revision: u64,
    pub selection_revision: u64,
    pub view_revision: u64,
    pub console_version: usize,
    pub selected_uid: u64,
    #[serde(default)]
    pub selected_asset: String,
    #[serde(default)]
    pub ui_builder_rev: u64,
    #[serde(default)]
    pub input_actions_rev: u64,
    #[serde(default)]
    pub animator_rev: u64,
    #[serde(default)]
    pub vcs_rev: u64,
    #[serde(default)]
    pub focus_ui_builder: bool,
    #[serde(default)]
    pub focus_input_actions: bool,
    #[serde(default)]
    pub focus_animator: bool,
    pub fps: f32,
    pub recent_projects: Vec<ProjectEntry>,
    pub example_projects: Vec<ProjectEntry>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct HierarchyNode {
    pub uid: u64,
    pub parent_uid: u64,
    pub depth: usize,
    pub name: String,
    pub path: String,
    pub active: bool,
    pub has_children: bool,
    pub component_count: usize,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct PropertyInfo {
    pub name: String,
    pub kind: String,
    pub value: serde_json::Value,
    #[serde(default)]
    pub enum_values: Vec<String>,
    #[serde(default)]
    pub asset_type: String,
    #[serde(default)]
    pub tooltip: String,
    #[serde(default)]
    pub overridden: bool,
}

fn default_console_scale() -> i32 {
    100
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ComponentInfo {
    pub index: usize,
    #[serde(rename = "type")]
    pub comp_type: String,
    #[serde(default = "default_true")]
    pub removable: bool,
    pub properties: Vec<PropertyInfo>,
}

fn default_true() -> bool {
    true
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct InspectorNode {
    pub uid: u64,
    pub name: String,
    pub path: String,
    pub tag: String,
    pub layer: i32,
    pub active: bool,
    pub is_root: bool,
    pub has_transform: bool,
    pub position: [f32; 3],
    pub rotation: [f32; 3],
    pub scale: [f32; 3],
    pub components: Vec<ComponentInfo>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AssetInspector {
    pub path: String,
    #[serde(default)]
    pub rel_path: String,
    #[serde(default)]
    pub abs_path: String,
    pub name: String,
    #[serde(default)]
    pub ext: String,
    #[serde(default)]
    pub kind: String,
    #[serde(rename = "type")]
    pub asset_type: String,
    #[serde(default)]
    pub is_dir: bool,
    #[serde(default)]
    pub error: String,
    #[serde(default)]
    pub is_audio: bool,
    #[serde(default)]
    pub audio_length: f32,
    #[serde(default)]
    pub size_bytes: u64,
    #[serde(default)]
    pub modified: String,
    #[serde(default)]
    pub modified_unix: i64,
    #[serde(default)]
    pub has_preview: bool,
    #[serde(default)]
    pub preview_is_3d: bool,
    #[serde(default)]
    pub preview_loading: bool,
    #[serde(default)]
    pub preview_progress: f32,
    #[serde(default)]
    pub dir_item_count: i32,
    #[serde(default)]
    pub dir_file_count: i32,
    #[serde(default)]
    pub dir_folder_count: i32,
    #[serde(default)]
    pub image_width: i32,
    #[serde(default)]
    pub image_height: i32,
    #[serde(default)]
    pub image_channels: i32,
    #[serde(default)]
    pub image_format: String,
    #[serde(default)]
    pub image_is_hdr: bool,
    #[serde(default)]
    pub image_has_alpha: bool,
    #[serde(default)]
    pub model_meshes: i32,
    #[serde(default)]
    pub model_vertices: u64,
    #[serde(default)]
    pub model_triangles: u64,
    #[serde(default)]
    pub model_preview_triangles: u64,
    #[serde(default)]
    pub model_simplified: bool,
    #[serde(default)]
    pub model_materials: i32,
    #[serde(default)]
    pub model_nodes: i32,
    #[serde(default)]
    pub model_animations: i32,
    #[serde(default)]
    pub model_skinned: bool,
    #[serde(default)]
    pub model_bounds_min: [f32; 3],
    #[serde(default)]
    pub model_bounds_max: [f32; 3],
    #[serde(default)]
    pub model_dimensions: [f32; 3],
    #[serde(default)]
    pub model_material_names: Vec<String>,
    #[serde(default)]
    pub model_animation_names: Vec<String>,
    #[serde(default)]
    pub line_count: i32,
    #[serde(default)]
    pub properties: Vec<PropertyInfo>,
}

#[derive(Clone, Debug)]
pub struct AssetPreviewImage {
    pub width: u32,
    pub height: u32,
    pub bgra: Vec<u8>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AvailableComponent {
    pub name: String,
    pub category: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub is_script: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ConsoleEntry {
    pub level: String,
    pub source: String,
    pub text: String,
}

#[derive(Clone, Debug, Default, Deserialize, PartialEq, Eq)]
pub struct ProjectDirEntry {
    pub name: String,
    pub rel_path: String,
    pub res_path: String,
    pub ext: String,
    pub is_dir: bool,
}

// --- UI Builder models ---

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiLibraryItem {
    pub name: String,
    pub category: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiRule {
    pub index: usize,
    pub selector: String,
    pub decl_count: usize,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiSheet {
    pub index: usize,
    pub src: String,
    pub res_path: String,
    pub dirty: bool,
    #[serde(default)]
    pub code: String,
    #[serde(default)]
    pub rules: Vec<UiRule>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiHierarchyNode {
    pub path: String,
    pub depth: usize,
    #[serde(rename = "type")]
    pub node_type: String,
    pub label: String,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub classes: String,
    #[serde(default)]
    pub has_children: bool,
    #[serde(default)]
    pub child_count: usize,
    #[serde(default)]
    pub is_container: bool,
    #[serde(default)]
    pub is_absolute: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiSelection {
    pub kind: String,
    #[serde(default)]
    pub element_path: String,
    #[serde(default)]
    pub sheet: i32,
    #[serde(default)]
    pub rule: i32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiAttr {
    pub name: String,
    pub value: String,
    #[serde(default)]
    pub default_value: String,
    #[serde(default)]
    pub is_set: bool,
    #[serde(default)]
    pub r#type: String,
    #[serde(default)]
    pub tooltip: String,
    #[serde(default)]
    pub enum_values: Vec<String>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiMatchingRule {
    pub selector: String,
    #[serde(default)]
    pub sheet_file: String,
    #[serde(default)]
    pub sheet_index: i32,
    #[serde(default)]
    pub rule_order: i32,
    #[serde(default)]
    pub tooltip: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiStyleProp {
    pub name: String,
    pub value: String,
    #[serde(default)]
    pub is_set: bool,
    #[serde(default)]
    pub kind: String,
    #[serde(default)]
    pub keywords: Vec<String>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiStyleGroup {
    pub name: String,
    #[serde(default)]
    pub properties: Vec<UiStyleProp>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UiBuilderState {
    pub open: bool,
    #[serde(default)]
    pub path: String,
    #[serde(default)]
    pub dirty: bool,
    #[serde(default)]
    pub can_undo: bool,
    #[serde(default)]
    pub can_redo: bool,
    #[serde(default)]
    pub preview_mode: bool,
    #[serde(default)]
    pub canvas_w: i32,
    #[serde(default)]
    pub canvas_h: i32,
    #[serde(default)]
    pub zoom: f32,
    #[serde(default)]
    pub pan_x: f32,
    #[serde(default)]
    pub pan_y: f32,
    #[serde(default)]
    pub bg_r: f32,
    #[serde(default)]
    pub bg_g: f32,
    #[serde(default)]
    pub bg_b: f32,
    #[serde(default)]
    pub bg_a: f32,
    #[serde(default)]
    pub theme: String,
    #[serde(default)]
    pub active_sheet: i32,
    #[serde(default)]
    pub uxml_code: String,
    #[serde(default)]
    pub uxml_files: Vec<String>,
    #[serde(default)]
    pub uss_files: Vec<String>,
    #[serde(default)]
    pub library: Vec<UiLibraryItem>,
    #[serde(default)]
    pub sheets: Vec<UiSheet>,
    #[serde(default)]
    pub hierarchy: Vec<UiHierarchyNode>,
    #[serde(default)]
    pub selection: UiSelection,
    #[serde(default)]
    pub selected_type: String,
    #[serde(default)]
    pub selected_name: String,
    #[serde(default)]
    pub selected_classes: String,
    #[serde(default)]
    pub selected_selector: String,
    #[serde(default)]
    pub selected_inline_count: usize,
    #[serde(default)]
    pub can_wrap: bool,
    #[serde(default)]
    pub can_unwrap: bool,
    #[serde(default)]
    pub can_duplicate: bool,
    #[serde(default)]
    pub can_delete: bool,
    #[serde(default)]
    pub matching_rules: Vec<UiMatchingRule>,
    #[serde(default)]
    pub attributes: Vec<UiAttr>,
    #[serde(default)]
    pub style_groups: Vec<UiStyleGroup>,
}

// --- Input Actions models ---

#[derive(Clone, Debug, Default, Deserialize)]
pub struct InputComposite2D {
    #[serde(default)]
    pub up: Vec<String>,
    #[serde(default)]
    pub down: Vec<String>,
    #[serde(default)]
    pub left: Vec<String>,
    #[serde(default)]
    pub right: Vec<String>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct InputActionItem {
    pub index: usize,
    pub map: String,
    pub name: String,
    #[serde(rename = "type")]
    pub action_type: String,
    pub vector2: bool,
    #[serde(default)]
    pub bindings: Vec<String>,
    #[serde(default)]
    pub composites: Vec<InputComposite2D>,
    #[serde(default)]
    pub usage: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct InputSelection {
    pub kind: String,
    #[serde(default)]
    pub action: i32,
    #[serde(default)]
    pub index: i32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct InputActionsState {
    pub open: bool,
    #[serde(default)]
    pub path: String,
    #[serde(default)]
    pub dirty: bool,
    #[serde(default)]
    pub can_undo: bool,
    #[serde(default)]
    pub can_redo: bool,
    #[serde(default)]
    pub is_project_actions: bool,
    #[serde(default)]
    pub header: String,
    #[serde(default)]
    pub class_name: String,
    #[serde(default)]
    pub header_errors: Vec<String>,
    #[serde(default)]
    pub maps: Vec<String>,
    #[serde(default)]
    pub selected_map: i32,
    #[serde(default)]
    pub actions: Vec<InputActionItem>,
    #[serde(default)]
    pub selection: InputSelection,
    #[serde(default)]
    pub known_controls: Vec<String>,
    #[serde(default)]
    pub files: Vec<String>,
}

// --- Animator models ---

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimParam {
    pub index: usize,
    pub name: String,
    #[serde(rename = "type")]
    pub param_type: String,
    #[serde(default)]
    pub default: f32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimLayer {
    pub index: usize,
    pub name: String,
    pub weight: f32,
    pub additive: bool,
    pub default_state: i32,
    pub state_count: usize,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimNodeState {
    pub index: usize,
    pub name: String,
    pub clip: String,
    pub speed: f32,
    pub blend: String,
    pub is_default: bool,
    pub x: f32,
    pub y: f32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimCondition {
    pub index: usize,
    pub parameter: String,
    pub mode: String,
    pub threshold: f32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimTransition {
    pub index: usize,
    pub from: i32,
    pub to: i32,
    pub duration: f32,
    pub fixed_duration: bool,
    pub offset: f32,
    pub has_exit_time: bool,
    pub exit_time: f32,
    #[serde(default)]
    pub conditions: Vec<AnimCondition>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimSelection {
    pub kind: String,
    #[serde(default)]
    pub index: i32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AnimatorState {
    pub open: bool,
    #[serde(default)]
    pub path: String,
    #[serde(default)]
    pub dirty: bool,
    #[serde(default)]
    pub can_undo: bool,
    #[serde(default)]
    pub can_redo: bool,
    #[serde(default)]
    pub model: String,
    #[serde(default)]
    pub root_motion_node: String,
    #[serde(default)]
    pub loop_all: bool,
    #[serde(default)]
    pub available_clips: Vec<String>,
    #[serde(default)]
    pub warnings: Vec<String>,
    #[serde(default)]
    pub parameters: Vec<AnimParam>,
    #[serde(default)]
    pub layers: Vec<AnimLayer>,
    #[serde(default)]
    pub selected_layer: i32,
    #[serde(default)]
    pub default_state: i32,
    #[serde(default)]
    pub entry_pos: [f32; 2],
    #[serde(default)]
    pub any_state_pos: [f32; 2],
    #[serde(default)]
    pub states: Vec<AnimNodeState>,
    #[serde(default)]
    pub transitions: Vec<AnimTransition>,
    #[serde(default)]
    pub selection: AnimSelection,
    #[serde(default)]
    pub files: Vec<String>,
    #[serde(default)]
    pub models: Vec<String>,
    #[serde(default)]
    pub available_nodes: Vec<String>,
}

// --- VCS models ---

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsChange {
    pub code: String,
    pub path: String,
    pub section: String,
    pub section_id: i32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsBranch {
    pub name: String,
    pub is_current: bool,
    pub is_remote: bool,
    #[serde(default)]
    pub short_id: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsRevision {
    pub id: String,
    pub short_id: String,
    pub author: String,
    pub date: String,
    pub message: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsBackendItem {
    pub id: String,
    pub name: String,
    pub active: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsTagItem {
    pub name: String,
    #[serde(default)]
    pub short_id: String,
    #[serde(default)]
    pub date: String,
    #[serde(default)]
    pub message: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsStashItem {
    #[serde(rename = "ref")]
    pub ref_name: String,
    #[serde(default)]
    pub date: String,
    #[serde(default)]
    pub message: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsLfsRuleItem {
    pub pattern: String,
    pub lfs: bool,
    pub lockable: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsLockItem {
    pub path: String,
    pub owner: String,
    pub ours: bool,
    #[serde(default)]
    pub locked_at: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct VcsState {
    #[serde(default)]
    pub has_project: bool,
    #[serde(default)]
    pub trusted: bool,
    #[serde(default)]
    pub is_repo: bool,
    #[serde(default)]
    pub backend_id: String,
    #[serde(default)]
    pub backend: String,
    #[serde(default)]
    pub backends: Vec<VcsBackendItem>,
    #[serde(default)]
    pub busy: bool,
    #[serde(default)]
    pub operation: String,
    #[serde(default)]
    pub op_state: String,
    #[serde(default)]
    pub error: String,
    #[serde(default)]
    pub branch: String,
    #[serde(default)]
    pub sync_summary: String,
    #[serde(default)]
    pub ahead: i32,
    #[serde(default)]
    pub behind: i32,
    #[serde(default)]
    pub can_push: bool,
    #[serde(default)]
    pub cap_fetch: bool,
    #[serde(default)]
    pub cap_pull: bool,
    #[serde(default)]
    pub cap_sync: bool,
    #[serde(default)]
    pub cap_amend: bool,
    #[serde(default)]
    pub cap_branches: bool,
    #[serde(default)]
    pub cap_stashes: bool,
    #[serde(default)]
    pub cap_lfs: bool,
    #[serde(default)]
    pub cap_locks: bool,
    #[serde(default)]
    pub cap_conflicts: bool,
    #[serde(default)]
    pub cap_history_ops: bool,
    #[serde(default)]
    pub all_branches: bool,
    #[serde(default)]
    pub lfs_available: bool,
    #[serde(default)]
    pub changes: Vec<VcsChange>,
    #[serde(default)]
    pub branches: Vec<VcsBranch>,
    #[serde(default)]
    pub tags: Vec<VcsTagItem>,
    #[serde(default)]
    pub stashes: Vec<VcsStashItem>,
    #[serde(default)]
    pub lfs_rules: Vec<VcsLfsRuleItem>,
    #[serde(default)]
    pub locks: Vec<VcsLockItem>,
    #[serde(default)]
    pub history: Vec<VcsRevision>,
    #[serde(default)]
    pub selected_path: String,
    #[serde(default)]
    pub diff_lines: Vec<String>,
    #[serde(default)]
    pub selected_rev_id: String,
    #[serde(default)]
    pub revision_lines: Vec<String>,
}

// --- Dialog & Settings models ---

#[derive(Clone, Debug, Default, Deserialize, Serialize)]
pub struct PreferencesData {
    #[serde(default)]
    pub external_editor: String,
    #[serde(default = "default_console_scale")]
    pub console_text_scale: i32,
    #[serde(default = "default_true")]
    pub open_script_after_create: bool,
    #[serde(default)]
    pub show_metal_hud: bool,
    #[serde(default)]
    pub git_executable: String,
    #[serde(default)]
    pub git_pull_rebase: bool,
    #[serde(default)]
    pub lore_executable: String,
    #[serde(default)]
    pub lore_server: String,
    #[serde(default)]
    pub vcs_backend: String,
    #[serde(default = "default_true")]
    pub rpc_enabled: bool,
    #[serde(default)]
    pub rpc_port: i32,
    #[serde(default = "default_true")]
    pub rpc_ephemeral: bool,
    #[serde(default = "default_true")]
    pub rpc_allow_edits: bool,
    #[serde(default = "default_true")]
    pub rpc_require_client_approval: bool,
    #[serde(default)]
    pub rpc_review_edits: bool,
    #[serde(default)]
    pub rpc_review_timeout_secs: i32,
    #[serde(default)]
    pub rpc_running: bool,
    #[serde(default)]
    pub rpc_url: String,
    #[serde(default)]
    pub rpc_error: String,
    #[serde(default = "default_true")]
    pub auto_check_updates: bool,
    #[serde(default)]
    pub update_channel: String,
    #[serde(default)]
    pub update_check_interval_hours: i32,
    #[serde(default)]
    pub update_last_checked: String,
    #[serde(default)]
    pub update_latest: String,
    #[serde(default)]
    pub update_available: bool,
    #[serde(default)]
    pub telemetry_crash_reports: bool,
    #[serde(default)]
    pub telemetry_session_health: bool,
    #[serde(default)]
    pub telemetry_performance_traces: bool,
    #[serde(default)]
    pub telemetry_product_usage: bool,
    #[serde(default)]
    pub privacy_policy_version: i32,
    #[serde(default)]
    pub current_privacy_policy_version: i32,
    #[serde(default)]
    pub privacy_policy_url: String,
    #[serde(default)]
    pub sentry_disabled_by_env: bool,
    #[serde(default)]
    pub has_project: bool,
    #[serde(default)]
    pub game_crash_reporting: bool,
    #[serde(default)]
    pub game_sentry_dsn: String,
    #[serde(default)]
    pub accept_privacy_policy: bool,
}

#[derive(Clone, Debug, Default, Deserialize, Serialize)]
pub struct BuildConfigData {
    #[serde(default)]
    pub has_project: bool,
    #[serde(default)]
    pub target: String,
    #[serde(default)]
    pub output_dir: String,
    #[serde(default)]
    pub pack_size_mb: i32,
    #[serde(default)]
    pub pack_compression: String,
    #[serde(default)]
    pub pack_all_files: bool,
    #[serde(default)]
    pub create_archive: bool,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub publisher: String,
    #[serde(default)]
    pub version: String,
    #[serde(default)]
    pub bundle_id: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub icon_path: String,
    #[serde(default)]
    pub render_pipeline: String,
    #[serde(default)]
    pub web_supported: bool,
    #[serde(default)]
    pub render_aa: String,
    #[serde(default)]
    pub render_fsr: bool,
    #[serde(default)]
    pub render_fsr_quality: String,
    #[serde(default)]
    pub render_scale: f32,
    #[serde(default)]
    pub render_fsr_sharpness: f32,
    #[serde(default)]
    pub render_gi: bool,
    #[serde(default)]
    pub render_sky: bool,
    #[serde(default)]
    pub render_ao_bent_normals: bool,
    #[serde(default)]
    pub render_contact_shadows: bool,
    #[serde(default)]
    pub render_ssct: bool,
    #[serde(default)]
    pub render_hq_ao: bool,
    #[serde(default)]
    pub game_crash_reporting: bool,
    #[serde(default)]
    pub game_sentry_dsn: String,
    #[serde(default)]
    pub busy: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ThirdPartyCreditItem {
    pub name: String,
    pub license: String,
    pub notice: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct AboutData {
    pub version: String,
    #[serde(default)]
    pub tag: String,
    #[serde(default)]
    pub commit: String,
    #[serde(default)]
    pub build_type: String,
    #[serde(default)]
    pub display: String,
    #[serde(default)]
    pub clipboard: String,
    #[serde(default)]
    pub license: String,
    #[serde(default)]
    pub credits: Vec<ThirdPartyCreditItem>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct UpdaterStateData {
    #[serde(default)]
    pub loaded: bool,
    #[serde(default)]
    pub has_cli: bool,
    #[serde(default)]
    pub channel: String,
    #[serde(default)]
    pub current_version: String,
    #[serde(default)]
    pub latest_version: String,
    #[serde(default)]
    pub latest_tag: String,
    #[serde(default)]
    pub last_checked_at: String,
    #[serde(default)]
    pub release_url: String,
    #[serde(default)]
    pub release_notes: String,
    #[serde(default)]
    pub editor_update_available: bool,
    #[serde(default)]
    pub last_error: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct CrashReportItem {
    pub filename: String,
    pub timestamp: String,
    pub reason: String,
    pub full_text: String,
    #[serde(default)]
    pub unread: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct CrashReportsData {
    #[serde(default)]
    pub dir: String,
    #[serde(default)]
    pub reports: Vec<CrashReportItem>,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ProjectTrustData {
    #[serde(default)]
    pub has_project: bool,
    #[serde(default)]
    pub project_name: String,
    #[serde(default)]
    pub project_root: String,
    #[serde(default)]
    pub has_decision: bool,
    #[serde(default)]
    pub trusted: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct MigrationMoveItem {
    pub from: String,
    pub to: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct MigrationRewriteItem {
    pub path: String,
    pub count: i32,
    pub is_cpp: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct MigrationPlanData {
    #[serde(default)]
    pub has_project: bool,
    #[serde(default)]
    pub from_version: i32,
    #[serde(default)]
    pub to_version: i32,
    #[serde(default)]
    pub already_up_to_date: bool,
    #[serde(default)]
    pub can_apply: bool,
    #[serde(default)]
    pub steps: Vec<String>,
    #[serde(default)]
    pub folder_moves: Vec<MigrationMoveItem>,
    #[serde(default)]
    pub file_rewrites: Vec<MigrationRewriteItem>,
    #[serde(default)]
    pub conflicts: Vec<String>,
    #[serde(default)]
    pub warnings: Vec<String>,
}

// --- Profiler models ---

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ProfFrameSummary {
    pub index: u64,
    pub total_ms: f64,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ProfSpan {
    pub name: String,
    pub category: String,
    pub start_ms: f64,
    pub duration_ms: f64,
    pub depth: i32,
}

#[derive(Clone, Debug, Default, Deserialize)]
pub struct ProfilerState {
    #[serde(default)]
    pub recording: bool,
    #[serde(default)]
    pub selected_frame: u64,
    #[serde(default)]
    pub selected_ms: f64,
    #[serde(default)]
    pub frames: Vec<ProfFrameSummary>,
    #[serde(default)]
    pub spans: Vec<ProfSpan>,
}

pub struct FramePixels {
    pub width: u32,
    pub height: u32,
    pub frame_id: u64,
    pub bgra: Vec<u8>,
    pub label: String,
}

#[cfg(target_os = "macos")]
pub struct MacosSurfaceFrame {
    pub width: u32,
    pub height: u32,
    pub frame_id: u64,
    pub pixel_buffer: core_video::pixel_buffer::CVPixelBuffer,
}

// --- Consent / Activity / Checkpoint models ---

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct PendingApprovalItem {
    pub id: u64,
    pub client: String,
    pub first_tool: String,
    pub project_root: String,
    pub created_at: String,
    pub waiting_calls: usize,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct PendingReviewItem {
    pub id: u64,
    pub client: String,
    pub tool: String,
    pub summary: String,
    pub diff_json: String,
    pub created_at: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct ClientGrantItem {
    pub client: String,
    pub scope: String,
    pub review_edits: Option<bool>,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct ConsentState {
    pub revision: u64,
    pub require_approval: bool,
    pub review_edits: bool,
    pub review_timeout_secs: i32,
    pub pending_approvals: Vec<PendingApprovalItem>,
    pub pending_reviews: Vec<PendingReviewItem>,
    pub grants: Vec<ClientGrantItem>,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct ActivityEntry {
    pub seq: u64,
    pub time: String,
    pub client: String,
    pub tool: String,
    pub args_summary: String,
    pub ok: bool,
    pub mutating: bool,
    pub undo_depth_before: usize,
    pub undo_depth_after: usize,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct ActivityState {
    pub revision: u64,
    pub agent_edit_count: u64,
    pub undo_depth: usize,
    pub last_undo_source: String,
    pub checkpoints_supported: bool,
    pub vcs_backend: String,
    pub entries: Vec<ActivityEntry>,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct RevertSessionResult {
    pub ok: bool,
    pub steps_reverted: usize,
    pub client: String,
    pub error: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct CheckpointItem {
    pub name: String,
    #[serde(rename = "ref")]
    pub ref_name: String,
    pub commit: String,
    pub date: String,
    pub message: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct CheckpointListState {
    pub ok: bool,
    pub supported: bool,
    pub backend: String,
    pub checkpoints: Vec<CheckpointItem>,
    pub error: String,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
pub struct CheckpointOpResult {
    pub ok: bool,
    pub checkpoint: Option<CheckpointItem>,
    #[serde(rename = "ref")]
    pub ref_name: String,
    pub reloaded_map: bool,
    pub error: String,
}

// --- Pure-Rust MercuryEngine Facade ---

pub struct MercuryEngine {
    core: Arc<Mutex<EngineCore>>,
    rpc: RpcRuntime,
}

impl Drop for MercuryEngine {
    fn drop(&mut self) {
        crate::platform::set_cursor_locked(false);
        self.rpc.stop();
        if let Ok(mut g) = self.core.lock() {
            g.shutdown();
        }
    }
}

impl MercuryEngine {
    pub fn new(initial_project: Option<&str>, initial_map: Option<&str>) -> Option<Self> {
        let core = Arc::new(Mutex::new(EngineCore::new(initial_project, initial_map)));
        let rpc = RpcRuntime::new(core.clone());
        Some(Self { core, rpc })
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, EngineCore> {
        self.core.lock().unwrap_or_else(|e| e.into_inner())
    }

    pub fn step_frame(&mut self) {
        self.rpc.poll_restart_if_needed();
        self.lock().step_frame();
    }

    pub fn poll_tick_state(&mut self) -> Option<MeFastTickState> {
        Some(self.lock().poll_tick_state())
    }

    pub fn set_modal_dialog(&self, title: Option<&str>) {
        self.rpc.set_modal_dialog(title);
    }

    pub fn has_project(&self) -> bool {
        self.lock().has_project()
    }

    pub fn state_snapshot(&mut self) -> EditorStateSnapshot {
        self.lock().state_snapshot()
    }

    pub fn open_project(&mut self, path: &str) -> bool {
        let ok = self.lock().open_project(path);
        if ok {
            self.rpc.update_metadata();
        }
        ok
    }

    pub fn create_project(
        &mut self,
        parent_folder: &str,
        name: &str,
        is_3d: bool,
    ) -> Result<String, String> {
        let res = self.lock().create_project(parent_folder, name, is_3d);
        if res.is_ok() {
            self.rpc.update_metadata();
        }
        res
    }

    pub fn close_project(&mut self) {
        self.lock().close_project();
        self.rpc.update_metadata();
    }

    pub fn save_map(&mut self) -> bool {
        self.lock().save_map()
    }

    pub fn save_map_as(&mut self, res_path: &str) -> bool {
        self.lock().save_map_as(res_path)
    }

    pub fn new_map(&mut self, res_path: &str) {
        self.lock().new_map(res_path);
    }

    pub fn set_main_map(&mut self) -> bool {
        self.lock().set_main_map()
    }

    pub fn open_map_res(&mut self, res_path: &str) -> bool {
        self.lock().open_map_res(res_path)
    }

    pub fn undo(&mut self) {
        self.lock().undo();
    }

    pub fn redo(&mut self) {
        self.lock().redo();
    }

    pub fn toggle_play(&mut self) {
        self.lock().toggle_play();
    }

    pub fn build_scripts(&mut self) {
        self.lock().build_scripts();
    }

    pub fn build_game(&mut self, output_dir: &str) -> bool {
        self.lock().build_game(output_dir)
    }

    pub fn open_project_in_ide(&mut self) -> bool {
        self.lock().open_project_in_ide()
    }

    pub fn open_in_external_editor(&mut self, path: &str) {
        self.lock().open_in_external_editor(path);
    }

    pub fn import_model(&mut self, res_path: &str) {
        self.lock().import_model(res_path);
    }

    pub fn frame_selected(&mut self) {
        self.lock().frame_selected();
    }

    pub fn frame_map(&mut self) {
        self.lock().frame_map();
    }

    pub fn set_tool(&mut self, tool: i32) {
        self.lock().set_tool(tool);
    }

    pub fn toggle_handle_space(&mut self) {
        self.lock().toggle_handle_space();
    }

    pub fn toggle_view_2d(&mut self) {
        self.lock().toggle_view_2d();
    }

    pub fn open_in_ui_builder(&mut self, res_path: &str) {
        let mut g = self.lock();
        if g.ui_builder.open(res_path) {
            g.ui_synced_rev = 0;
            g.ui_render_requested = true;
        }
        g.focus_ui_builder = true;
    }

    pub fn open_in_input_actions(&mut self, res_path: &str) {
        let mut g = self.lock();
        let _ = g.input_actions.open(res_path);
        g.focus_input_actions = true;
    }

    pub fn open_in_animator(&mut self, res_path: &str) {
        let mut g = self.lock();
        let _ = g.animator.open(res_path);
        g.focus_animator = true;
    }

    pub fn create_folder(&mut self, rel_dir: &str, name: &str) -> bool {
        self.lock().create_folder(rel_dir, name)
    }

    pub fn create_asset(&mut self, rel_dir: &str, asset_type: &str) {
        self.lock().create_asset_in_dir(rel_dir, asset_type);
    }

    pub fn create_ui_file(&mut self, rel_dir: &str, kind: &str) {
        self.lock().create_ui_file_in_dir(rel_dir, kind);
    }

    pub fn create_input_actions_file(&mut self, rel_dir: &str) {
        self.lock().create_input_actions_in_dir(rel_dir);
    }

    pub fn create_animator_file(&mut self, rel_dir: &str) {
        self.lock().create_animator_in_dir(rel_dir);
    }

    pub fn create_script(&mut self, kind: i32, class_name: &str) -> bool {
        self.lock().create_script(kind, class_name)
    }

    pub fn delete_project_path(&mut self, rel_path: &str) -> bool {
        self.lock().delete_project_path(rel_path)
    }

    pub fn list_project_files(&mut self, asset_type: &str) -> Vec<String> {
        self.lock().list_project_files(asset_type)
    }

    pub fn hierarchy(&mut self) -> Vec<HierarchyNode> {
        self.lock().hierarchy()
    }

    pub fn select_uid(&mut self, uid: u64) {
        self.lock().select_uid(uid);
    }

    pub fn select_asset(&mut self, res_path: &str) {
        self.lock().select_asset(res_path);
    }

    pub fn create_preset(&mut self, preset_id: i32) -> u64 {
        self.lock().create_preset(preset_id)
    }

    pub fn reparent_node(&mut self, uid: u64, new_parent_uid: u64, index: i32) -> bool {
        self.lock().reparent_node(uid, new_parent_uid, index)
    }

    pub fn delete_selected(&mut self) {
        self.lock().delete_selected();
    }

    pub fn duplicate_selected(&mut self) {
        self.lock().duplicate_selected();
    }

    pub fn inspector(&mut self) -> Option<InspectorNode> {
        self.lock().inspector()
    }

    pub fn asset_inspector(&mut self) -> Option<AssetInspector> {
        self.lock().asset_inspector()
    }

    pub fn asset_preview_bgra(
        &mut self,
        res_path: &str,
        max_w: i32,
        max_h: i32,
        yaw_deg: f32,
        pitch_deg: f32,
        zoom: f32,
    ) -> Option<AssetPreviewImage> {
        self.lock()
            .asset_preview_bgra(res_path, max_w, max_h, yaw_deg, pitch_deg, zoom)
    }

    pub fn set_asset_prop(&mut self, prop_name: &str, kind: &str, value_json: &str) -> bool {
        self.lock().set_asset_prop(prop_name, kind, value_json)
    }

    pub fn available_components(&mut self) -> Vec<AvailableComponent> {
        self.lock().available_components()
    }

    pub fn set_selected_name(&mut self, name: &str) {
        self.lock().set_selected_name(name);
    }

    pub fn set_selected_tag(&mut self, tag: &str) {
        self.lock().set_selected_tag(tag);
    }

    pub fn set_selected_layer(&mut self, layer: i32) {
        self.lock().set_selected_layer(layer);
    }

    pub fn set_selected_active(&mut self, active: bool) {
        self.lock().set_selected_active(active);
    }

    pub fn set_selected_transform(
        &mut self,
        pos: [f32; 3],
        rot: [f32; 3],
        scale: [f32; 3],
        coalesced: bool,
    ) {
        self.lock()
            .set_selected_transform(pos, rot, scale, coalesced);
    }

    pub fn commit_edit(&mut self) {
        self.lock().commit_edit();
    }

    pub fn set_component_bool(&mut self, comp_index: usize, prop_name: &str, val: bool) {
        self.lock()
            .set_component_value(comp_index, prop_name, Value::Bool(val), false);
    }

    pub fn set_component_float(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: f64,
        coalesced: bool,
    ) {
        self.lock()
            .set_component_value(comp_index, prop_name, Value::Float(val), coalesced);
    }

    pub fn set_component_int(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: i64,
        coalesced: bool,
    ) {
        self.lock()
            .set_component_value(comp_index, prop_name, Value::Int(val), coalesced);
    }

    pub fn set_component_string(&mut self, comp_index: usize, prop_name: &str, val: &str) {
        self.lock().set_component_value(
            comp_index,
            prop_name,
            Value::String(val.to_string()),
            false,
        );
    }

    pub fn set_component_vec2(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        v: [f32; 2],
        coalesced: bool,
    ) {
        self.lock().set_component_value(
            comp_index,
            prop_name,
            Value::Vec2(Vec2::from_array(v)),
            coalesced,
        );
    }

    pub fn set_component_vec3(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        v: [f32; 3],
        coalesced: bool,
    ) {
        self.lock().set_component_value(
            comp_index,
            prop_name,
            Value::Vec3(Vec3::from_array(v)),
            coalesced,
        );
    }

    pub fn set_component_color(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        rgba: [f32; 4],
        coalesced: bool,
    ) {
        self.lock().set_component_value(
            comp_index,
            prop_name,
            mtext_color_from_rgba(rgba),
            coalesced,
        );
    }

    pub fn set_component_resource(&mut self, comp_index: usize, prop_name: &str, res_path: &str) {
        let val = if res_path.is_empty() {
            Value::Nil
        } else {
            Value::ResourceRef(res_path.to_string())
        };
        self.lock()
            .set_component_value(comp_index, prop_name, val, false);
    }

    pub fn set_component_node_path(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        node_path: &str,
    ) {
        self.lock().set_component_value(
            comp_index,
            prop_name,
            Value::NodePath(node_path.to_string()),
            false,
        );
    }

    pub fn add_component(&mut self, comp_type: &str) -> bool {
        self.lock().add_component(comp_type)
    }

    pub fn remove_component(&mut self, comp_index: usize) -> bool {
        self.lock().remove_component(comp_index)
    }

    pub fn move_component(&mut self, from_index: usize, to_index: usize) -> bool {
        self.lock().move_component(from_index, to_index)
    }

    pub fn reset_component(&mut self, comp_index: usize) -> bool {
        self.lock().reset_component(comp_index)
    }

    pub fn console_lines(&mut self) -> Vec<ConsoleEntry> {
        self.lock().console_lines()
    }

    pub fn console_clear(&mut self) {
        self.lock().console.clear();
    }

    pub fn list_project_dir(&mut self, rel_dir: &str) -> Vec<ProjectDirEntry> {
        self.lock().list_project_dir(rel_dir)
    }

    // --- Viewport & Camera Preview ---

    pub fn viewport_set_size(&mut self, width: i32, height: i32) {
        self.lock().viewport_set_size(width, height);
    }

    #[cfg(target_os = "macos")]
    pub fn viewport_acquire_macos_surface(
        &mut self,
        last_frame_id: u64,
    ) -> Option<MacosSurfaceFrame> {
        self.lock()
            .acquire_macos_surface(SurfaceKind::MainViewport, last_frame_id)
    }

    pub fn viewport_copy_bgra(&mut self, last_frame_id: u64) -> Option<FramePixels> {
        self.lock()
            .copy_surface_bgra(SurfaceKind::MainViewport, last_frame_id, String::new())
    }

    #[cfg(target_os = "macos")]
    pub fn preview_acquire_macos_surface(
        &mut self,
        req_w: i32,
        req_h: i32,
        last_frame_id: u64,
    ) -> (Option<MacosSurfaceFrame>, String) {
        let mut g = self.lock();
        let label = g.ensure_preview_surface(req_w, req_h);
        let surf = g.acquire_macos_surface(SurfaceKind::CameraPreview, last_frame_id);
        (surf, label)
    }

    pub fn preview_copy_bgra(
        &mut self,
        req_w: i32,
        req_h: i32,
        last_frame_id: u64,
    ) -> Option<FramePixels> {
        let mut g = self.lock();
        let label = g.ensure_preview_surface(req_w, req_h);
        g.copy_surface_bgra(SurfaceKind::CameraPreview, last_frame_id, label)
    }

    pub fn viewport_mouse_down(&mut self, x: f32, y: f32, button: i32, alt_down: bool) {
        self.lock().viewport_mouse_down(x, y, button, alt_down);
    }

    pub fn viewport_mouse_drag(&mut self, x: f32, y: f32, ctrl_snap: bool) {
        self.lock().viewport_mouse_drag(x, y, ctrl_snap);
    }

    pub fn viewport_mouse_up(&mut self) {
        self.lock().viewport_mouse_up();
    }

    pub fn viewport_mouse_hover(
        &mut self,
        x: f32,
        y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) {
        self.lock()
            .viewport_mouse_hover(x, y, hovered, alt_down, right_down);
    }

    pub fn viewport_wheel(&mut self, wheel_steps: f32, x: f32, y: f32) {
        self.lock().viewport_wheel(wheel_steps, x, y);
    }

    #[allow(clippy::too_many_arguments)]
    pub fn viewport_navigate(
        &mut self,
        dx: f32,
        dy: f32,
        left_down: bool,
        right_down: bool,
        middle_down: bool,
        wasdqe_mask: i32,
        shift_down: bool,
        dt: f32,
    ) {
        self.lock().viewport_navigate(
            dx,
            dy,
            left_down,
            right_down,
            middle_down,
            wasdqe_mask,
            shift_down,
            dt,
        );
    }

    pub fn viewport_overlays(
        &mut self,
        mouse_x: f32,
        mouse_y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) -> OverlayBatch {
        self.lock()
            .viewport_overlays(mouse_x, mouse_y, hovered, alt_down, right_down)
    }

    // --- UI Builder ---

    pub fn ui_state(&mut self) -> UiBuilderState {
        self.lock().ui_state()
    }

    pub fn ui_open(&mut self, res_path: &str) -> bool {
        let mut g = self.lock();
        let ok = g.ui_builder.open(res_path);
        if ok {
            g.ui_synced_rev = 0;
            g.ui_render_requested = true;
        }
        ok
    }

    pub fn ui_close(&mut self) {
        self.lock().ui_builder.close();
    }

    pub fn ui_save(&mut self) -> bool {
        let mut g = self.lock();
        let ok = g.ui_builder.save();
        if ok {
            g.start_background_cook(true);
        }
        ok
    }

    pub fn ui_revert(&mut self) -> bool {
        let mut g = self.lock();
        let ok = g.ui_builder.revert();
        if ok {
            g.ui_synced_rev = 0;
            g.ui_render_requested = true;
        }
        ok
    }

    pub fn ui_undo(&mut self) {
        let mut g = self.lock();
        g.ui_builder.undo();
        g.ui_render_requested = true;
    }

    pub fn ui_redo(&mut self) {
        let mut g = self.lock();
        g.ui_builder.redo();
        g.ui_render_requested = true;
    }

    pub fn ui_duplicate(&mut self) {
        let mut g = self.lock();
        g.ui_builder.duplicate_selected();
        g.ui_render_requested = true;
    }

    pub fn ui_delete(&mut self) {
        let mut g = self.lock();
        g.ui_builder.delete_selected();
        g.ui_render_requested = true;
    }

    pub fn ui_set_preview_mode(&mut self, enabled: bool) {
        let mut g = self.lock();
        g.ui_builder.set_preview_mode(enabled);
        g.ui_render_requested = true;
    }

    pub fn ui_set_canvas_size(&mut self, w: i32, h: i32, fit: bool) {
        let mut g = self.lock();
        g.ui_builder.set_canvas_size([w, h], fit);
        g.ui_synced_rev = 0;
        g.ui_render_requested = true;
    }

    pub fn ui_fit(&mut self, vw: f32, vh: f32) {
        self.lock().ui_builder.fit_to_viewport([vw, vh]);
    }

    pub fn ui_reset_zoom(&mut self) {
        self.lock().ui_builder.reset_zoom_1_to_1();
    }

    pub fn ui_set_theme(&mut self, theme: &str) {
        let mut g = self.lock();
        g.ui_builder.set_theme(theme);
        g.ui_synced_rev = 0;
        g.ui_render_requested = true;
    }

    pub fn ui_select_document(&mut self) {
        self.lock()
            .ui_builder
            .select(UiBuilderSelection::document());
    }

    pub fn ui_select_element(&mut self, path_csv: &str) {
        self.lock()
            .ui_builder
            .select(ui_selection_element(path_csv));
    }

    pub fn ui_select_selector(&mut self, sheet: i32, rule: i32) {
        self.lock()
            .ui_builder
            .select(UiBuilderSelection::selector(sheet, rule));
    }

    pub fn ui_add_element(&mut self, type_name: &str, parent_path_csv: &str) {
        let mut g = self.lock();
        g.ui_builder.add_element_smart(type_name, parent_path_csv);
        g.ui_render_requested = true;
    }

    pub fn ui_wrap_element(&mut self, path_csv: &str) {
        let mut g = self.lock();
        let path = parse_ui_path(path_csv);
        g.ui_builder.wrap_in_visual_element(&path);
        g.ui_render_requested = true;
    }

    pub fn ui_unwrap_element(&mut self, path_csv: &str) {
        let mut g = self.lock();
        let path = parse_ui_path(path_csv);
        g.ui_builder.unwrap_element(&path);
        g.ui_render_requested = true;
    }

    pub fn ui_set_attribute(&mut self, name: &str, value: &str) {
        let mut g = self.lock();
        g.ui_builder.set_attribute_selected(name, value);
        g.ui_render_requested = true;
    }

    pub fn ui_set_classes(&mut self, classes_ws: &str) {
        let mut g = self.lock();
        g.ui_builder.set_classes_selected(classes_ws);
        g.ui_render_requested = true;
    }

    pub fn ui_set_style(&mut self, property: &str, value: &str) {
        let mut g = self.lock();
        g.ui_builder.set_style_selected(property, value, false);
        g.ui_render_requested = true;
    }

    pub fn ui_unset_style(&mut self, property: &str) {
        let mut g = self.lock();
        g.ui_builder.unset_style_selected(property);
        g.ui_render_requested = true;
    }

    pub fn ui_add_sheet(&mut self, src: &str) -> i32 {
        let mut g = self.lock();
        let idx = g.ui_builder.add_sheet(src) as i32;
        g.ui_render_requested = true;
        idx
    }

    pub fn ui_create_sheet(&mut self) -> i32 {
        let mut g = self.lock();
        let idx = g.ui_builder.create_new_sheet_next_to_doc() as i32;
        g.ui_render_requested = true;
        idx
    }

    pub fn ui_remove_sheet(&mut self, sheet_idx: i32) {
        if sheet_idx >= 0 {
            let mut g = self.lock();
            g.ui_builder.remove_sheet(sheet_idx as usize);
            g.ui_render_requested = true;
        }
    }

    pub fn ui_add_rule(&mut self, selector: &str) -> bool {
        let mut g = self.lock();
        let ok = g.ui_builder.add_rule_to_active_sheet(selector).is_ok();
        if ok {
            g.ui_render_requested = true;
        }
        ok
    }

    pub fn ui_delete_rule(&mut self, sheet_idx: i32, rule_idx: i32) {
        if sheet_idx >= 0 && rule_idx >= 0 {
            let mut g = self.lock();
            g.ui_builder
                .delete_rule(sheet_idx as usize, rule_idx as usize);
            g.ui_render_requested = true;
        }
    }

    pub fn ui_update_preview(&mut self, _dt: f32) {
        let mut g = self.lock();
        g.sync_ui_to_runtime();
    }

    #[cfg(target_os = "macos")]
    pub fn ui_acquire_macos_surface(&mut self, last_frame_id: u64) -> Option<MacosSurfaceFrame> {
        self.lock()
            .acquire_macos_surface(SurfaceKind::UiBuilder, last_frame_id)
    }

    pub fn ui_copy_bgra(&mut self, last_frame_id: u64) -> Option<FramePixels> {
        self.lock()
            .copy_surface_bgra(SurfaceKind::UiBuilder, last_frame_id, String::new())
    }

    pub fn ui_overlays(&mut self, vw: f32, vh: f32) -> OverlayBatch {
        self.lock().ui_overlays(vw, vh)
    }

    pub fn ui_canvas_mouse_down(
        &mut self,
        lx: f32,
        ly: f32,
        vw: f32,
        vh: f32,
        button: i32,
        alt_down: bool,
    ) {
        let mut g = self.lock();
        let origin = g.ui_builder.compute_canvas_origin([vw, vh]);
        g.ui_builder
            .on_canvas_mouse_down([lx, ly], origin, button, alt_down);
    }

    pub fn ui_canvas_mouse_drag(&mut self, lx: f32, ly: f32, dx: f32, dy: f32) {
        let mut g = self.lock();
        g.ui_builder.on_canvas_mouse_drag([lx, ly], [dx, dy]);
        g.ui_render_requested = true;
    }

    pub fn ui_canvas_mouse_up(&mut self) {
        let mut g = self.lock();
        g.ui_builder.on_canvas_mouse_up();
        g.ui_render_requested = true;
    }

    pub fn ui_canvas_mouse_move(&mut self, lx: f32, ly: f32, vw: f32, vh: f32) -> bool {
        let mut g = self.lock();
        let origin = g.ui_builder.compute_canvas_origin([vw, vh]);
        g.ui_builder.update_hovered_element([lx, ly], origin)
    }

    pub fn ui_canvas_wheel(&mut self, delta: f32, ctrl_down: bool) {
        let mut g = self.lock();
        g.ui_builder
            .on_canvas_wheel(delta, 0.0, ctrl_down, None, None);
    }

    #[allow(clippy::too_many_arguments)]
    pub fn ui_canvas_wheel_ex(
        &mut self,
        delta_y: f32,
        delta_x: f32,
        lx: f32,
        ly: f32,
        vw: f32,
        vh: f32,
        ctrl_down: bool,
    ) {
        let mut g = self.lock();
        g.ui_builder
            .on_canvas_wheel(delta_y, delta_x, ctrl_down, Some([lx, ly]), Some([vw, vh]));
    }

    pub fn ui_canvas_zoom_by(&mut self, factor: f32, lx: f32, ly: f32, vw: f32, vh: f32) {
        let mut g = self.lock();
        g.ui_builder
            .zoom_by(factor, Some([lx, ly]), Some([vw, vh]));
    }

    pub fn ui_canvas_double_click(&mut self, lx: f32, ly: f32, vw: f32, vh: f32) {
        let mut g = self.lock();
        let origin = g.ui_builder.compute_canvas_origin([vw, vh]);
        g.ui_builder.on_canvas_double_click([lx, ly], origin);
    }

    pub fn ui_canvas_layout(&mut self, vw: f32, vh: f32) -> (f32, f32, f32, f32, f32, f32, f32) {
        self.lock().ui_builder.canvas_layout(vw, vh)
    }

    pub fn ui_set_background(&mut self, r: f32, g_col: f32, b: f32, a: f32) {
        let mut g = self.lock();
        g.ui_builder.set_background([r, g_col, b, a]);
        g.ui_synced_rev = 0;
        g.ui_render_requested = true;
    }

    pub fn ui_move_element(&mut self, from_csv: &str, parent_csv: &str, index: i32) {
        let mut g = self.lock();
        let from = parse_ui_path(from_csv);
        let parent = parse_ui_path(parent_csv);
        g.ui_builder
            .move_node(&from, &parent, index.max(0) as usize);
        g.ui_render_requested = true;
    }

    pub fn ui_move_sibling(&mut self, path_csv: &str, delta: i32) {
        let mut g = self.lock();
        let path = parse_ui_path(path_csv);
        g.ui_builder.move_sibling(&path, delta);
        g.ui_render_requested = true;
    }

    pub fn ui_select_parent(&mut self) {
        self.lock().ui_builder.select_parent();
    }

    pub fn ui_set_hovered_element(&mut self, path_csv: &str) {
        let mut g = self.lock();
        if path_csv.trim().is_empty() {
            g.ui_builder.set_hovered_path(None);
        } else {
            g.ui_builder.set_hovered_path(Some(parse_ui_path(path_csv)));
        }
    }

    pub fn ui_duplicate_rule(&mut self, sheet_idx: i32, rule_idx: i32) {
        if sheet_idx >= 0 && rule_idx >= 0 {
            let mut g = self.lock();
            g.ui_builder
                .duplicate_rule(sheet_idx as usize, rule_idx as usize);
            g.ui_render_requested = true;
        }
    }

    pub fn ui_rename_rule(&mut self, sheet_idx: i32, rule_idx: i32, selector: &str) -> bool {
        if sheet_idx < 0 || rule_idx < 0 {
            return false;
        }
        let mut g = self.lock();
        let ok = g
            .ui_builder
            .rename_rule(sheet_idx as usize, rule_idx as usize, selector);
        if ok {
            g.ui_render_requested = true;
        }
        ok
    }

    pub fn ui_add_rule_checked(&mut self, selector: &str) -> Result<(), String> {
        let mut g = self.lock();
        let res = g.ui_builder.add_rule_to_active_sheet(selector);
        if res.is_ok() {
            g.ui_render_requested = true;
        }
        res
    }

    pub fn ui_extract_to_class(&mut self, class_name: &str) {
        let mut g = self.lock();
        if g.ui_builder.extract_selected_to_class(class_name) {
            g.ui_render_requested = true;
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn ui_preview_pointer(
        &mut self,
        lx: f32,
        ly: f32,
        vw: f32,
        vh: f32,
        button: i32,
        action: i32,
        wheel_y: f32,
        wheel_x: f32,
    ) {
        self.lock()
            .ui_preview_pointer(lx, ly, vw, vh, button, action, wheel_y, wheel_x);
    }

    pub fn ui_preview_key(&mut self, key_code: i32, down: bool, mods: i32, ch: u32) {
        self.lock().ui_preview_key(key_code, down, mods, ch);
    }

    // --- Input Actions ---

    pub fn input_state(&mut self) -> InputActionsState {
        self.lock().input_state()
    }

    pub fn input_open(&mut self, res_path: &str) -> bool {
        self.lock().input_actions.open(res_path).is_ok()
    }

    pub fn input_close(&mut self) {
        self.lock().input_actions.close();
    }

    pub fn input_save(&mut self) -> bool {
        let mut g = self.lock();
        let ok = g.input_actions.save().is_ok();
        if ok {
            g.start_background_cook(true);
        }
        ok
    }

    pub fn input_undo(&mut self) {
        self.lock().input_actions.undo();
    }

    pub fn input_redo(&mut self) {
        self.lock().input_actions.redo();
    }

    pub fn input_set_as_project(&mut self) {
        self.lock().input_set_as_project();
    }

    pub fn input_write_header(&mut self) -> bool {
        self.lock().input_actions.write_header().written
    }

    pub fn input_select_map(&mut self, index: i32) {
        self.lock().input_actions.select_map(index);
    }

    pub fn input_add_map(&mut self, name: &str) -> i32 {
        self.lock().input_actions.add_map(name)
    }

    pub fn input_delete_map(&mut self, name: &str) {
        self.lock().input_actions.delete_map(name);
    }

    pub fn input_select(&mut self, kind: i32, action: i32, index: i32) {
        self.lock().input_actions.select_by_id(kind, action, index);
    }

    pub fn input_add_action(&mut self, map_name: &str) -> i32 {
        self.lock().input_actions.add_action(map_name)
    }

    pub fn input_add_binding(&mut self, action_idx: i32) -> i32 {
        self.lock().input_actions.add_binding(action_idx)
    }

    pub fn input_add_composite(&mut self, action_idx: i32) -> i32 {
        self.lock().input_actions.add_composite(action_idx)
    }

    pub fn input_delete_selected(&mut self) {
        self.lock().input_actions.delete_selected();
    }

    pub fn input_duplicate_selected(&mut self) {
        self.lock().input_actions.duplicate_selected();
    }

    pub fn input_set_action_name(&mut self, action_idx: i32, name: &str) {
        let _ = self
            .lock()
            .input_actions
            .set_action_name(action_idx, name, true);
    }

    pub fn input_set_action_type(&mut self, action_idx: i32, type_id: i32) {
        self.lock()
            .input_actions
            .set_action_type(action_idx, input_action_type_from_id(type_id));
    }

    pub fn input_set_action_vector2(&mut self, action_idx: i32, vector2: bool) {
        self.lock()
            .input_actions
            .set_action_vector2(action_idx, vector2);
    }

    pub fn input_set_binding_path(&mut self, action_idx: i32, binding_idx: i32, path: &str) {
        self.lock()
            .input_actions
            .set_binding_path(action_idx, binding_idx, path, false);
    }

    pub fn input_set_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
        idx: i32,
        path: &str,
    ) {
        self.lock().input_actions.set_composite_part_path(
            action_idx,
            composite_idx,
            part,
            idx,
            path,
            false,
        );
    }

    pub fn input_add_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
    ) {
        self.lock()
            .input_actions
            .add_composite_part_path(action_idx, composite_idx, part);
    }

    pub fn input_remove_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
        idx: i32,
    ) {
        self.lock()
            .input_actions
            .remove_composite_part_path(action_idx, composite_idx, part, idx);
    }

    pub fn input_set_generate_header(&mut self, enabled: bool) {
        self.lock().input_actions.set_generate_header(enabled);
    }

    pub fn input_set_class_name(&mut self, class_name: &str) {
        self.lock()
            .input_actions
            .set_class_name(class_name, false);
    }

    pub fn input_set_header_path(&mut self, header_path: &str) {
        self.lock()
            .input_actions
            .set_header_path(header_path, false);
    }

    // --- Animator ---

    pub fn anim_state(&mut self) -> AnimatorState {
        self.lock().anim_state()
    }

    pub fn anim_open(&mut self, res_path: &str) -> bool {
        self.lock().animator.open(res_path).is_ok()
    }

    pub fn anim_close(&mut self) {
        self.lock().animator.close();
    }

    pub fn anim_save(&mut self) -> bool {
        let mut g = self.lock();
        let ok = g.animator.save().is_ok();
        if ok {
            g.start_background_cook(true);
        }
        ok
    }

    pub fn anim_undo(&mut self) {
        self.lock().animator.undo();
    }

    pub fn anim_redo(&mut self) {
        self.lock().animator.redo();
    }

    pub fn anim_auto_layout(&mut self) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.auto_layout(layer);
    }

    pub fn anim_set_model(&mut self, model_res: &str) {
        self.lock().animator.set_model(model_res);
    }

    pub fn anim_set_loop_all(&mut self, loop_all: bool) {
        self.lock().animator.set_loop_all(loop_all);
    }

    pub fn anim_select_layer(&mut self, layer_idx: i32) {
        self.lock().animator.select_layer(layer_idx);
    }

    pub fn anim_add_layer(&mut self, name: &str) -> i32 {
        self.lock().animator.add_layer(name)
    }

    pub fn anim_remove_layer(&mut self, layer_idx: i32) {
        self.lock().animator.remove_layer(layer_idx);
    }

    pub fn anim_set_layer_weight(&mut self, layer_idx: i32, weight: f32) {
        self.lock()
            .animator
            .set_layer_weight(layer_idx, weight, false);
    }

    pub fn anim_set_layer_additive(&mut self, layer_idx: i32, additive: bool) {
        self.lock()
            .animator
            .set_layer_additive(layer_idx, additive);
    }

    pub fn anim_add_param(&mut self, type_id: i32, name: &str) -> i32 {
        self.lock()
            .animator
            .add_parameter(anim_param_type_from_id(type_id), name)
    }

    pub fn anim_remove_param(&mut self, param_idx: i32) {
        self.lock().animator.remove_parameter(param_idx);
    }

    pub fn anim_set_param_default(&mut self, param_idx: i32, value: f32) {
        self.lock()
            .animator
            .set_parameter_default(param_idx, value, false);
    }

    pub fn anim_rename_param(&mut self, param_idx: i32, name: &str) {
        let _ = self.lock().animator.rename_parameter(param_idx, name);
    }

    pub fn anim_select(&mut self, kind: i32, index: i32) {
        self.lock().animator.select_by_id(kind, index);
    }

    pub fn anim_add_state(&mut self, name: &str, x: f32, y: f32) -> i32 {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.add_state(
            layer,
            name,
            Vec2::new(x, y),
            mercury_scene::animator::AnimatorBlend::Clip,
        )
    }

    pub fn anim_delete_selected(&mut self) {
        self.lock().animator.delete_selected();
    }

    pub fn anim_duplicate_selected(&mut self) {
        self.lock().animator.duplicate_selected();
    }

    pub fn anim_set_default_state(&mut self, state_idx: i32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.set_default_state(layer, state_idx);
    }

    pub fn anim_set_state_pos(&mut self, state_idx: i32, x: f32, y: f32, coalesced: bool) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_state_pos(layer, state_idx, Vec2::new(x, y), coalesced);
    }

    pub fn anim_set_state_clip(&mut self, state_idx: i32, clip: &str) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.set_state_clip(layer, state_idx, clip);
    }

    pub fn anim_set_state_speed(&mut self, state_idx: i32, speed: f32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.set_state_speed(layer, state_idx, speed, false);
    }

    pub fn anim_rename_state(&mut self, state_idx: i32, name: &str) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        let _ = g.animator.rename_state(layer, state_idx, name);
    }

    pub fn anim_add_transition(&mut self, from_idx: i32, to_idx: i32) -> i32 {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.add_transition(layer, from_idx, to_idx)
    }

    pub fn anim_set_transition_duration(&mut self, trans_idx: i32, duration: f32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_transition_duration(layer, trans_idx, duration, false);
    }

    pub fn anim_set_transition_exit_time(
        &mut self,
        trans_idx: i32,
        has_exit_time: bool,
        exit_time: f32,
    ) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_transition_exit_time_combined(layer, trans_idx, has_exit_time, exit_time);
    }

    pub fn anim_add_condition(&mut self, trans_idx: i32) -> i32 {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.add_condition(layer, trans_idx)
    }

    pub fn anim_remove_condition(&mut self, trans_idx: i32, cond_idx: i32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.remove_condition(layer, trans_idx, cond_idx);
    }

    pub fn anim_set_condition(
        &mut self,
        trans_idx: i32,
        cond_idx: i32,
        param: &str,
        mode_id: i32,
        threshold: f32,
    ) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.set_condition(
            layer,
            trans_idx,
            cond_idx,
            param,
            anim_cond_mode_from_id(mode_id),
            threshold,
        );
    }

    pub fn anim_begin_edit(&mut self) {
        self.lock().animator.begin_edit();
    }

    pub fn anim_commit_edit(&mut self) {
        self.lock().animator.commit_edit();
    }

    pub fn anim_set_entry_pos(&mut self, x: f32, y: f32, coalesced: bool) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_entry_pos(layer, Vec2::new(x, y), coalesced);
    }

    pub fn anim_set_any_state_pos(&mut self, x: f32, y: f32, coalesced: bool) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_any_state_pos(layer, Vec2::new(x, y), coalesced);
    }

    pub fn anim_move_param(&mut self, param_idx: i32, delta: i32) {
        self.lock().animator.move_parameter(param_idx, delta);
    }

    pub fn anim_set_param_type(&mut self, param_idx: i32, type_id: i32) {
        self.lock()
            .animator
            .set_parameter_type(param_idx, anim_param_type_from_id(type_id));
    }

    pub fn anim_move_layer(&mut self, layer_idx: i32, delta: i32) {
        self.lock().animator.move_layer(layer_idx, delta);
    }

    pub fn anim_remove_state(&mut self, state_idx: i32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.remove_state(layer, state_idx);
    }

    pub fn anim_duplicate_state(&mut self, state_idx: i32) -> i32 {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.duplicate_state(layer, state_idx)
    }

    pub fn anim_remove_transition(&mut self, trans_idx: i32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.remove_transition(layer, trans_idx);
    }

    pub fn anim_move_transition(&mut self, trans_idx: i32, delta: i32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator.move_transition(layer, trans_idx, delta);
    }

    pub fn anim_set_transition_fixed_duration(&mut self, trans_idx: i32, fixed: bool) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_transition_fixed_duration(layer, trans_idx, fixed);
    }

    pub fn anim_set_transition_offset(&mut self, trans_idx: i32, offset: f32) {
        let mut g = self.lock();
        let layer = g.animator.selected_layer_index();
        g.animator
            .set_transition_offset(layer, trans_idx, offset, false);
    }

    pub fn anim_set_root_motion_node(&mut self, node_name: &str) {
        self.lock().animator.set_root_motion_node(node_name);
    }

    pub fn anim_set_clip_looping(&mut self, clip_name: &str, loop_on: bool) {
        self.lock().animator.set_clip_looping(clip_name, loop_on);
    }

    pub fn anim_rename_layer(&mut self, layer_idx: i32, name: &str) {
        let _ = self.lock().animator.rename_layer(layer_idx, name);
    }

    // --- VCS ---

    pub fn vcs_state(&mut self) -> VcsState {
        self.lock().vcs_state()
    }

    pub fn vcs_trust(&mut self) {
        let _ = self.lock().set_project_trust(true);
    }

    pub fn vcs_refresh(&mut self, include_network: bool) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.refresh(include_network);
        }
    }

    pub fn vcs_fetch(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.fetch();
        }
    }

    pub fn vcs_pull(&mut self) {
        let (vcs, rebase) = {
            let g = self.lock();
            (g.vcs.clone(), g.settings.git_pull_rebase)
        };
        if let Ok(mut v) = vcs.lock() {
            v.pull(rebase);
        }
    }

    pub fn vcs_sync(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.sync("");
        }
    }

    pub fn vcs_push(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.push();
        }
    }

    pub fn vcs_stage(&mut self, path: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.stage(path);
        }
    }

    pub fn vcs_stage_all(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.stage_all();
        }
    }

    pub fn vcs_unstage(&mut self, path: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.unstage(path);
        }
    }

    pub fn vcs_unstage_all(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.unstage_all();
        }
    }

    pub fn vcs_discard(&mut self, section: i32, path: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.discard_by_section(section, path);
        }
    }

    pub fn vcs_commit(&mut self, message: &str, amend: bool, then_push: bool) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.commit(message, amend, then_push);
        }
    }

    pub fn vcs_switch_branch(&mut self, name: &str, is_remote: bool) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.switch_branch(name, is_remote);
        }
    }

    pub fn vcs_select_diff(&mut self, section: i32, path: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.select_diff(section, path);
        }
    }

    pub fn vcs_set_backend(&mut self, backend_id: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.set_active_backend(backend_id, true);
        }
    }

    pub fn vcs_init_git(&mut self, opts_json: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.initialize_git_json(opts_json);
        }
    }

    pub fn vcs_init_lore(&mut self, server_url: &str, repo_name: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.initialize_lore(server_url, repo_name);
        }
    }

    pub fn vcs_cancel(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.cancel_current();
        }
    }

    pub fn vcs_clear_error(&mut self) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.clear_error();
        }
    }

    pub fn vcs_op_action(&mut self, action: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.op_action(action);
        }
    }

    pub fn vcs_resolve_conflict(&mut self, path: &str, mode: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.resolve_conflict(path, mode);
        }
    }

    pub fn vcs_branch_action(&mut self, action: &str, name: &str, extra: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.branch_action(action, name, extra);
        }
    }

    pub fn vcs_tag_action(&mut self, action: &str, name: &str, target: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.tag_action(action, name, target);
        }
    }

    pub fn vcs_stash_action(&mut self, action: &str, arg: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.stash_action(action, arg);
        }
    }

    pub fn vcs_lfs_action(&mut self, action: &str, arg: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.lfs_action(action, arg);
        }
    }

    pub fn vcs_add_to_gitignore(&mut self, path: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            let _ = v.add_to_gitignore(path);
        }
    }

    pub fn vcs_show_revision(&mut self, rev_id: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.show_revision_by_id(rev_id);
        }
    }

    pub fn vcs_set_all_branches(&mut self, show_all: bool) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.set_show_all_branches(show_all);
        }
    }

    pub fn vcs_history_action(&mut self, action: &str, rev_id: &str) {
        let vcs = self.lock().vcs.clone();
        if let Ok(mut v) = vcs.lock() {
            v.history_action(action, rev_id);
        }
    }

    // --- Profiler ---

    pub fn prof_state(&mut self, selected_frame: u64) -> ProfilerState {
        self.lock().prof_state(selected_frame)
    }

    pub fn prof_set_recording(&mut self, enabled: bool) {
        self.lock().profiler_recording = enabled;
    }

    pub fn prof_clear(&mut self) {
        self.lock().profiler_frames.clear();
    }

    // --- Parity additions ---

    pub fn remove_recent_project(&mut self, path: &str) {
        let mut g = self.lock();
        g.settings.remove_recent_project(path);
        let _ = g.settings.save();
    }

    pub fn save_all_dirty(&mut self) -> bool {
        self.lock().save_all_dirty()
    }

    pub fn discard_all_changes(&mut self) {
        self.lock().discard_all_changes();
    }

    pub fn reset_component_prop(&mut self, comp_index: usize, prop_name: &str) -> bool {
        self.lock().reset_component_prop(comp_index, prop_name)
    }

    pub fn set_component_raw_value(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        raw_text: &str,
    ) -> bool {
        self.lock()
            .set_component_raw_value(comp_index, prop_name, raw_text)
    }

    pub fn preview_audio_clip(&mut self, res_path: &str) {
        self.lock().preview_audio_clip(res_path);
    }

    pub fn stop_audio_preview(&mut self) {
        self.lock().stop_audio_preview();
    }

    pub fn console_open_script_location(&mut self, line_text: &str) -> bool {
        self.lock().console_open_script_location(line_text)
    }

    pub fn search_project_files(&mut self, query: &str) -> Vec<ProjectDirEntry> {
        self.lock().search_project_files(query)
    }

    pub fn reveal_in_os(&mut self, rel_path: &str) {
        self.lock().reveal_in_os(rel_path);
    }

    pub fn set_metal_hud(&mut self, enabled: bool) {
        let mut g = self.lock();
        g.settings.show_metal_hud = enabled;
        let _ = g.settings.save();
    }

    pub fn bake_scene_gi(&mut self) -> Result<String, String> {
        self.lock().bake_scene_gi()
    }

    pub fn get_preferences(&mut self) -> PreferencesData {
        self.lock().get_preferences()
    }

    pub fn save_preferences(&mut self, prefs: &PreferencesData) -> Result<(), String> {
        let res = self.lock().save_preferences(prefs);
        if res.is_ok() {
            self.rpc.poll_restart_if_needed();
            self.rpc.update_metadata();
        }
        res
    }

    pub fn get_build_config(&mut self) -> BuildConfigData {
        self.lock().get_build_config()
    }

    pub fn build_game_config(&mut self, cfg: &BuildConfigData) -> Result<(), String> {
        self.lock().build_game_config(cfg)
    }

    pub fn get_about(&mut self) -> AboutData {
        self.lock().get_about()
    }

    pub fn get_updater_state(&mut self) -> UpdaterStateData {
        self.lock().get_updater_state()
    }

    pub fn launch_update_check(&mut self) -> Result<(), String> {
        self.lock().launch_update_check()
    }

    pub fn launch_update_and_relaunch(&mut self) -> Result<(), String> {
        self.lock().launch_update_and_relaunch()
    }

    pub fn get_crash_reports(&mut self) -> CrashReportsData {
        self.lock().get_crash_reports()
    }

    pub fn mark_crashes_read(&mut self) {
        let _ = self.lock().crashes.mark_all_read();
    }

    pub fn clear_crash_reports(&mut self) {
        let _ = self.lock().crashes.clear_reports();
    }

    pub fn open_crash_folder(&mut self) {
        let dir = self.lock().crashes.crash_dir().to_string_lossy().into_owned();
        self.lock().reveal_in_os(&dir);
    }

    pub fn get_project_trust(&mut self) -> ProjectTrustData {
        self.lock().get_project_trust()
    }

    pub fn set_project_trust(&mut self, trusted: bool) -> Result<(), String> {
        self.lock().set_project_trust(trusted)
    }

    pub fn get_migration_plan(
        &mut self,
        rewrite_cpp: bool,
        create_backup: bool,
    ) -> MigrationPlanData {
        self.lock().get_migration_plan(rewrite_cpp, create_backup)
    }

    pub fn apply_migration(
        &mut self,
        rewrite_cpp: bool,
        create_backup: bool,
    ) -> Result<String, String> {
        self.lock().apply_migration(rewrite_cpp, create_backup)
    }

    pub fn dismiss_migration(&mut self) {
        self.lock().dismiss_migration();
    }

    // --- Agent Activity & Checkpoints ---

    pub fn activity_state(&mut self) -> ActivityState {
        self.lock().activity_state()
    }

    pub fn clear_activity(&mut self) {
        if let Some(ref act) = self.lock().rpc_activity {
            act.clear();
        }
    }

    pub fn revert_agent_session(&mut self, client: Option<&str>) -> RevertSessionResult {
        self.lock().revert_agent_session(client)
    }

    pub fn list_checkpoints(&mut self) -> CheckpointListState {
        self.lock().list_checkpoints()
    }

    pub fn create_checkpoint(&mut self, label: &str) -> CheckpointOpResult {
        self.lock().create_checkpoint(label)
    }

    pub fn restore_checkpoint(&mut self, ref_name: &str) -> CheckpointOpResult {
        self.lock().restore_checkpoint(ref_name)
    }

    // --- Per-Client Consent & Edit Review ---

    pub fn consent_state(&mut self) -> ConsentState {
        self.lock().consent_state()
    }

    pub fn resolve_client_approval(&mut self, client: &str, scope: &str) -> bool {
        self.lock().resolve_client_approval(client, scope)
    }

    pub fn resolve_edit_review(&mut self, review_id: u64, accepted: bool, note: &str) -> bool {
        self.lock().resolve_edit_review(review_id, accepted, note)
    }

    pub fn remove_client_grant(&mut self, client: &str) {
        self.lock().remove_client_grant(client);
    }

    pub fn set_review_edits(&mut self, enabled: bool) {
        self.lock().set_review_edits(enabled);
    }

    pub fn record_panel_opened(&self, panel: &str, mode: &str) {
        self.lock().record_panel_opened(panel, mode);
    }

    pub fn record_tool_opened(&self, tool: &str) {
        self.lock().record_tool_opened(tool);
    }
}
