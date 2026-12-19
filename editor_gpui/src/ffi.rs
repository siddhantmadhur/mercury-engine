// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Safe Rust wrappers around the C ABI exposed by `libmercury_editor_ffi`.

#![allow(dead_code)]

use serde::{Deserialize, Serialize};
use std::ffi::{CStr, CString, c_char, c_double, c_float, c_int, c_void};
use std::ptr;

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MeOverlayCmd {
    pub kind: u32,
    pub rgba: u32,
    pub p: [f32; 8],
    pub thickness: f32,
    pub rounding: f32,
    pub text_offset: u32,
    pub text_len: u32,
}

pub const ME_OVERLAY_LINE: u32 = 0;
pub const ME_OVERLAY_CIRCLE: u32 = 1;
pub const ME_OVERLAY_CIRCLE_FILLED: u32 = 2;
pub const ME_OVERLAY_RECT: u32 = 3;
pub const ME_OVERLAY_RECT_FILLED: u32 = 4;
pub const ME_OVERLAY_QUAD: u32 = 5;
pub const ME_OVERLAY_QUAD_FILLED: u32 = 6;
pub const ME_OVERLAY_TRIANGLE_FILLED: u32 = 7;
pub const ME_OVERLAY_TEXT: u32 = 8;

#[repr(C)]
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

#[repr(C)]
struct MercuryEditorContext {
    _opaque: [u8; 0],
}

unsafe extern "C" {
    fn me_create(initial_project: *const c_char, initial_map: *const c_char) -> *mut MercuryEditorContext;
    fn me_destroy(ctx: *mut MercuryEditorContext);
    fn me_step_frame(ctx: *mut MercuryEditorContext);
    fn me_poll_tick_state(ctx: *mut MercuryEditorContext, out: *mut MeFastTickState) -> c_int;
    fn me_free_string(s: *mut c_char);
    fn me_set_modal_dialog(ctx: *mut MercuryEditorContext, title: *const c_char);
    fn me_install_macos_gpui_drag_fix();
    fn me_set_cursor_locked(locked: c_int);
    fn me_consume_cursor_delta(out_dx: *mut c_float, out_dy: *mut c_float) -> c_int;
    fn me_macos_sync_window_menu(checked_titles_pipe: *const c_char);
    fn me_macos_show_about_panel();

    fn me_has_project(ctx: *const MercuryEditorContext) -> c_int;
    fn me_get_state_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_open_project(ctx: *mut MercuryEditorContext, path: *const c_char) -> c_int;
    fn me_create_project_json(
        ctx: *mut MercuryEditorContext,
        parent_folder: *const c_char,
        name: *const c_char,
        is_3d: c_int,
    ) -> *mut c_char;
    fn me_close_project(ctx: *mut MercuryEditorContext);
    fn me_save_map(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_save_map_as(ctx: *mut MercuryEditorContext, res_path: *const c_char) -> c_int;
    fn me_new_map(ctx: *mut MercuryEditorContext, res_path: *const c_char);
    fn me_set_main_map(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_open_map_res(ctx: *mut MercuryEditorContext, res_path: *const c_char) -> c_int;
    fn me_undo(ctx: *mut MercuryEditorContext);
    fn me_redo(ctx: *mut MercuryEditorContext);
    fn me_toggle_play(ctx: *mut MercuryEditorContext);
    fn me_build_scripts(ctx: *mut MercuryEditorContext);
    fn me_build_game(ctx: *mut MercuryEditorContext, output_dir: *const c_char) -> c_int;
    fn me_open_project_in_ide(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_open_in_external_editor(ctx: *mut MercuryEditorContext, rel_or_abs_path: *const c_char);
    fn me_import_model(ctx: *mut MercuryEditorContext, res_path: *const c_char);
    fn me_frame_selected(ctx: *mut MercuryEditorContext);
    fn me_frame_map(ctx: *mut MercuryEditorContext);
    fn me_set_tool(ctx: *mut MercuryEditorContext, tool: c_int);
    fn me_toggle_handle_space(ctx: *mut MercuryEditorContext);
    fn me_toggle_view_2d(ctx: *mut MercuryEditorContext);

    fn me_open_in_ui_builder(ctx: *mut MercuryEditorContext, res_path: *const c_char);
    fn me_open_in_input_actions(ctx: *mut MercuryEditorContext, res_path: *const c_char);
    fn me_open_in_animator(ctx: *mut MercuryEditorContext, res_path: *const c_char);

    fn me_create_folder(ctx: *mut MercuryEditorContext, rel_dir: *const c_char, name: *const c_char) -> c_int;
    fn me_create_asset(ctx: *mut MercuryEditorContext, rel_dir: *const c_char, asset_type: *const c_char);
    fn me_create_ui_file(ctx: *mut MercuryEditorContext, rel_dir: *const c_char, kind: *const c_char);
    fn me_create_input_actions_file(ctx: *mut MercuryEditorContext, rel_dir: *const c_char);
    fn me_create_animator_file(ctx: *mut MercuryEditorContext, rel_dir: *const c_char);
    fn me_create_script(ctx: *mut MercuryEditorContext, kind: c_int, class_name: *const c_char) -> c_int;
    fn me_delete_project_path(ctx: *mut MercuryEditorContext, rel_path: *const c_char) -> c_int;
    fn me_list_project_files_json(ctx: *mut MercuryEditorContext, asset_type: *const c_char) -> *mut c_char;

    fn me_get_hierarchy_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_select_uid(ctx: *mut MercuryEditorContext, uid: u64);
    fn me_select_asset(ctx: *mut MercuryEditorContext, res_path: *const c_char);
    fn me_create_preset(ctx: *mut MercuryEditorContext, preset_id: c_int) -> u64;
    fn me_reparent_node(ctx: *mut MercuryEditorContext, uid: u64, new_parent_uid: u64, index: c_int) -> c_int;
    fn me_delete_selected(ctx: *mut MercuryEditorContext);
    fn me_duplicate_selected(ctx: *mut MercuryEditorContext);

    fn me_get_inspector_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_get_asset_inspector_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_asset_preview_copy_pixels(
        ctx: *mut MercuryEditorContext,
        res_path: *const c_char,
        max_width: c_int,
        max_height: c_int,
        yaw_deg: c_float,
        pitch_deg: c_float,
        zoom: c_float,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;
    fn me_set_asset_prop(
        ctx: *mut MercuryEditorContext,
        prop_name: *const c_char,
        kind: *const c_char,
        value_json: *const c_char,
    ) -> c_int;
    fn me_get_available_components_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_set_selected_name(ctx: *mut MercuryEditorContext, name: *const c_char);
    fn me_set_selected_tag(ctx: *mut MercuryEditorContext, tag: *const c_char);
    fn me_set_selected_layer(ctx: *mut MercuryEditorContext, layer: c_int);
    fn me_set_selected_active(ctx: *mut MercuryEditorContext, active: c_int);
    fn me_set_selected_transform(
        ctx: *mut MercuryEditorContext,
        pos: *const f32,
        rot: *const f32,
        scale: *const f32,
        coalesced: c_int,
    );
    fn me_commit_edit(ctx: *mut MercuryEditorContext);
    fn me_set_component_bool(ctx: *mut MercuryEditorContext, comp_index: usize, prop_name: *const c_char, val: c_int);
    fn me_set_component_float(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
        val: c_double,
        coalesced: c_int,
    );
    fn me_set_component_int(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
        val: i64,
        coalesced: c_int,
    );
    fn me_set_component_string(ctx: *mut MercuryEditorContext, comp_index: usize, prop_name: *const c_char, val: *const c_char);
    fn me_set_component_vec2(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
        v: *const f32,
        coalesced: c_int,
    );
    fn me_set_component_vec3(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
        v: *const f32,
        coalesced: c_int,
    );
    fn me_set_component_color(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
        rgba: *const f32,
        coalesced: c_int,
    );
    fn me_set_component_resource(ctx: *mut MercuryEditorContext, comp_index: usize, prop_name: *const c_char, res_path: *const c_char);
    fn me_set_component_node_path(ctx: *mut MercuryEditorContext, comp_index: usize, prop_name: *const c_char, node_path: *const c_char);
    fn me_add_component(ctx: *mut MercuryEditorContext, comp_type: *const c_char) -> c_int;
    fn me_remove_component(ctx: *mut MercuryEditorContext, comp_index: usize) -> c_int;
    fn me_move_component(ctx: *mut MercuryEditorContext, from_index: usize, to_index: usize) -> c_int;
    fn me_reset_component(ctx: *mut MercuryEditorContext, comp_index: usize) -> c_int;

    fn me_get_console_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_console_clear(ctx: *mut MercuryEditorContext);
    fn me_list_project_dir_json(ctx: *mut MercuryEditorContext, rel_dir: *const c_char) -> *mut c_char;

    fn me_viewport_set_size(ctx: *mut MercuryEditorContext, width: c_int, height: c_int);
    fn me_viewport_copy_pixels(
        ctx: *mut MercuryEditorContext,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;
    fn me_viewport_copy_pixels_direct(
        ctx: *mut MercuryEditorContext,
        last_frame_id: u64,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;
    fn me_viewport_acquire_macos_surface(
        ctx: *mut MercuryEditorContext,
        last_frame_id: u64,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
    ) -> *mut c_void;
    fn me_preview_copy_pixels(
        ctx: *mut MercuryEditorContext,
        req_w: c_int,
        req_h: c_int,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
        label_buf: *mut c_char,
        label_cap: usize,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;
    fn me_preview_copy_pixels_direct(
        ctx: *mut MercuryEditorContext,
        req_w: c_int,
        req_h: c_int,
        last_frame_id: u64,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
        label_buf: *mut c_char,
        label_cap: usize,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;
    fn me_ui_copy_pixels_direct(
        ctx: *mut MercuryEditorContext,
        last_frame_id: u64,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;

    fn me_viewport_mouse_down(ctx: *mut MercuryEditorContext, x: c_float, y: c_float, button: c_int, alt_down: c_int);
    fn me_viewport_mouse_drag(ctx: *mut MercuryEditorContext, x: c_float, y: c_float, ctrl_snap: c_int);
    fn me_viewport_mouse_up(ctx: *mut MercuryEditorContext);
    fn me_viewport_mouse_hover(ctx: *mut MercuryEditorContext, x: c_float, y: c_float, hovered: c_int, alt_down: c_int, right_down: c_int);
    fn me_viewport_wheel(ctx: *mut MercuryEditorContext, wheel_steps: c_float, x: c_float, y: c_float);
    fn me_viewport_navigate(
        ctx: *mut MercuryEditorContext,
        dx: c_float,
        dy: c_float,
        left_down: c_int,
        right_down: c_int,
        middle_down: c_int,
        wasdqe_mask: c_int,
        shift_down: c_int,
        dt: c_float,
    );
    fn me_viewport_build_overlays(
        ctx: *mut MercuryEditorContext,
        mouse_x: c_float,
        mouse_y: c_float,
        hovered: c_int,
        alt_down: c_int,
        right_down: c_int,
        out_cmds: *mut *const MeOverlayCmd,
        out_text_buf: *mut *const c_char,
        out_text_len: *mut usize,
    ) -> usize;

    // UI Builder
    fn me_ui_get_state_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_ui_open(ctx: *mut MercuryEditorContext, res_path: *const c_char) -> c_int;
    fn me_ui_close(ctx: *mut MercuryEditorContext);
    fn me_ui_save(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_ui_revert(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_ui_undo(ctx: *mut MercuryEditorContext);
    fn me_ui_redo(ctx: *mut MercuryEditorContext);
    fn me_ui_duplicate(ctx: *mut MercuryEditorContext);
    fn me_ui_delete(ctx: *mut MercuryEditorContext);
    fn me_ui_set_preview_mode(ctx: *mut MercuryEditorContext, enabled: c_int);
    fn me_ui_set_canvas_size(ctx: *mut MercuryEditorContext, w: c_int, h: c_int, fit: c_int);
    fn me_ui_fit(ctx: *mut MercuryEditorContext, vw: c_float, vh: c_float);
    fn me_ui_reset_zoom(ctx: *mut MercuryEditorContext);
    fn me_ui_set_theme(ctx: *mut MercuryEditorContext, theme_res_path: *const c_char);
    fn me_ui_select_document(ctx: *mut MercuryEditorContext);
    fn me_ui_select_element(ctx: *mut MercuryEditorContext, path_csv: *const c_char);
    fn me_ui_select_selector(ctx: *mut MercuryEditorContext, sheet_idx: c_int, rule_idx: c_int);
    fn me_ui_add_element(ctx: *mut MercuryEditorContext, type_name: *const c_char, parent_path_csv: *const c_char);
    fn me_ui_wrap_element(ctx: *mut MercuryEditorContext, path_csv: *const c_char);
    fn me_ui_unwrap_element(ctx: *mut MercuryEditorContext, path_csv: *const c_char);
    fn me_ui_set_attribute(ctx: *mut MercuryEditorContext, name: *const c_char, value: *const c_char);
    fn me_ui_set_classes(ctx: *mut MercuryEditorContext, classes_ws: *const c_char);
    fn me_ui_set_style(ctx: *mut MercuryEditorContext, property: *const c_char, value: *const c_char);
    fn me_ui_unset_style(ctx: *mut MercuryEditorContext, property: *const c_char);
    fn me_ui_add_sheet(ctx: *mut MercuryEditorContext, src: *const c_char) -> c_int;
    fn me_ui_create_sheet(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_ui_remove_sheet(ctx: *mut MercuryEditorContext, sheet_idx: c_int);
    fn me_ui_add_rule(ctx: *mut MercuryEditorContext, selector_text: *const c_char) -> c_int;
    fn me_ui_delete_rule(ctx: *mut MercuryEditorContext, sheet_idx: c_int, rule_idx: c_int);
    fn me_ui_update_preview(ctx: *mut MercuryEditorContext, dt: c_float);
    fn me_ui_copy_pixels(
        ctx: *mut MercuryEditorContext,
        swap_rb: c_int,
        out_w: *mut c_int,
        out_h: *mut c_int,
        out_frame_id: *mut u64,
        dst: *mut u8,
        dst_cap: usize,
    ) -> usize;
    fn me_ui_build_overlays(
        ctx: *mut MercuryEditorContext,
        vw: c_float,
        vh: c_float,
        out_cmds: *mut *const MeOverlayCmd,
        out_text_buf: *mut *const c_char,
        out_text_len: *mut usize,
    ) -> usize;
    fn me_ui_canvas_mouse_down(
        ctx: *mut MercuryEditorContext,
        lx: c_float,
        ly: c_float,
        vw: c_float,
        vh: c_float,
        button: c_int,
        alt_down: c_int,
    );
    fn me_ui_canvas_mouse_drag(ctx: *mut MercuryEditorContext, lx: c_float, ly: c_float, dx: c_float, dy: c_float);
    fn me_ui_canvas_mouse_up(ctx: *mut MercuryEditorContext);
    fn me_ui_canvas_mouse_move(
        ctx: *mut MercuryEditorContext,
        lx: c_float,
        ly: c_float,
        vw: c_float,
        vh: c_float,
    ) -> c_int;
    fn me_ui_canvas_wheel(ctx: *mut MercuryEditorContext, delta: c_float, ctrl_down: c_int);
    // UI Builder UX additions
    fn me_ui_canvas_wheel_ex(
        ctx: *mut MercuryEditorContext,
        delta_y: c_float,
        delta_x: c_float,
        lx: c_float,
        ly: c_float,
        vw: c_float,
        vh: c_float,
        ctrl_down: c_int,
    );
    fn me_ui_canvas_zoom_by(
        ctx: *mut MercuryEditorContext,
        factor: c_float,
        lx: c_float,
        ly: c_float,
        vw: c_float,
        vh: c_float,
    );
    fn me_ui_canvas_double_click(
        ctx: *mut MercuryEditorContext,
        lx: c_float,
        ly: c_float,
        vw: c_float,
        vh: c_float,
    );
    fn me_ui_canvas_layout(
        ctx: *mut MercuryEditorContext,
        vw: c_float,
        vh: c_float,
        out_ox: *mut c_float,
        out_oy: *mut c_float,
        out_draw_w: *mut c_float,
        out_draw_h: *mut c_float,
        out_zoom: *mut c_float,
        out_pan_x: *mut c_float,
        out_pan_y: *mut c_float,
    );
    fn me_ui_set_background(
        ctx: *mut MercuryEditorContext,
        r: c_float,
        g: c_float,
        b: c_float,
        a: c_float,
    );
    fn me_ui_move_element(
        ctx: *mut MercuryEditorContext,
        from_csv: *const c_char,
        parent_csv: *const c_char,
        index: c_int,
    );
    fn me_ui_move_sibling(ctx: *mut MercuryEditorContext, path_csv: *const c_char, delta: c_int);
    fn me_ui_select_parent(ctx: *mut MercuryEditorContext);
    fn me_ui_set_hovered_element(ctx: *mut MercuryEditorContext, path_csv: *const c_char);
    fn me_ui_duplicate_rule(ctx: *mut MercuryEditorContext, sheet_idx: c_int, rule_idx: c_int);
    fn me_ui_rename_rule(
        ctx: *mut MercuryEditorContext,
        sheet_idx: c_int,
        rule_idx: c_int,
        selector_text: *const c_char,
    ) -> c_int;
    fn me_ui_add_rule_checked(
        ctx: *mut MercuryEditorContext,
        selector_text: *const c_char,
    ) -> *mut c_char;
    fn me_ui_extract_to_class(ctx: *mut MercuryEditorContext, class_name: *const c_char);
    fn me_ui_preview_pointer(
        ctx: *mut MercuryEditorContext,
        lx: c_float,
        ly: c_float,
        vw: c_float,
        vh: c_float,
        button: c_int,
        action: c_int,
        wheel_y: c_float,
        wheel_x: c_float,
    );
    fn me_ui_preview_key(
        ctx: *mut MercuryEditorContext,
        key_code: c_int,
        down: c_int,
        mods: c_int,
        character: u32,
    );
    // End UI Builder UX additions

    // Input Actions
    fn me_input_get_state_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_input_open(ctx: *mut MercuryEditorContext, res_path: *const c_char) -> c_int;
    fn me_input_close(ctx: *mut MercuryEditorContext);
    fn me_input_save(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_input_undo(ctx: *mut MercuryEditorContext);
    fn me_input_redo(ctx: *mut MercuryEditorContext);
    fn me_input_set_as_project(ctx: *mut MercuryEditorContext);
    fn me_input_write_header(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_input_select_map(ctx: *mut MercuryEditorContext, index: c_int);
    fn me_input_add_map(ctx: *mut MercuryEditorContext, name: *const c_char) -> c_int;
    fn me_input_delete_map(ctx: *mut MercuryEditorContext, name: *const c_char);
    fn me_input_select(ctx: *mut MercuryEditorContext, kind: c_int, action_idx: c_int, sub_idx: c_int);
    fn me_input_add_action(ctx: *mut MercuryEditorContext, map_name: *const c_char) -> c_int;
    fn me_input_add_binding(ctx: *mut MercuryEditorContext, action_idx: c_int) -> c_int;
    fn me_input_add_composite(ctx: *mut MercuryEditorContext, action_idx: c_int) -> c_int;
    fn me_input_delete_selected(ctx: *mut MercuryEditorContext);
    fn me_input_duplicate_selected(ctx: *mut MercuryEditorContext);
    fn me_input_set_action_name(ctx: *mut MercuryEditorContext, action_idx: c_int, name: *const c_char);
    fn me_input_set_action_type(ctx: *mut MercuryEditorContext, action_idx: c_int, type_id: c_int);
    fn me_input_set_action_vector2(ctx: *mut MercuryEditorContext, action_idx: c_int, vector2: c_int);
    fn me_input_set_binding_path(ctx: *mut MercuryEditorContext, action_idx: c_int, binding_idx: c_int, path: *const c_char);
    fn me_input_set_composite_part_path(
        ctx: *mut MercuryEditorContext,
        action_idx: c_int,
        composite_idx: c_int,
        part: c_int,
        idx: c_int,
        path: *const c_char,
    );
    fn me_input_add_composite_part_path(ctx: *mut MercuryEditorContext, action_idx: c_int, composite_idx: c_int, part: c_int);
    fn me_input_remove_composite_part_path(ctx: *mut MercuryEditorContext, action_idx: c_int, composite_idx: c_int, part: c_int, idx: c_int);
    fn me_input_set_generate_header(ctx: *mut MercuryEditorContext, enabled: c_int);
    fn me_input_set_class_name(ctx: *mut MercuryEditorContext, class_name: *const c_char);
    fn me_input_set_header_path(ctx: *mut MercuryEditorContext, header_path: *const c_char);

    // Animator
    fn me_anim_get_state_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_anim_open(ctx: *mut MercuryEditorContext, res_path: *const c_char) -> c_int;
    fn me_anim_close(ctx: *mut MercuryEditorContext);
    fn me_anim_save(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_anim_undo(ctx: *mut MercuryEditorContext);
    fn me_anim_redo(ctx: *mut MercuryEditorContext);
    fn me_anim_auto_layout(ctx: *mut MercuryEditorContext);
    fn me_anim_set_model(ctx: *mut MercuryEditorContext, model_res: *const c_char);
    fn me_anim_set_loop_all(ctx: *mut MercuryEditorContext, loop_all: c_int);
    fn me_anim_select_layer(ctx: *mut MercuryEditorContext, layer_idx: c_int);
    fn me_anim_add_layer(ctx: *mut MercuryEditorContext, name: *const c_char) -> c_int;
    fn me_anim_remove_layer(ctx: *mut MercuryEditorContext, layer_idx: c_int);
    fn me_anim_set_layer_weight(ctx: *mut MercuryEditorContext, layer_idx: c_int, weight: c_float);
    fn me_anim_set_layer_additive(ctx: *mut MercuryEditorContext, layer_idx: c_int, additive: c_int);
    fn me_anim_add_param(ctx: *mut MercuryEditorContext, type_id: c_int, name: *const c_char) -> c_int;
    fn me_anim_remove_param(ctx: *mut MercuryEditorContext, param_idx: c_int);
    fn me_anim_set_param_default(ctx: *mut MercuryEditorContext, param_idx: c_int, value: c_float);
    fn me_anim_rename_param(ctx: *mut MercuryEditorContext, param_idx: c_int, name: *const c_char);
    fn me_anim_select(ctx: *mut MercuryEditorContext, kind: c_int, index: c_int);
    fn me_anim_add_state(ctx: *mut MercuryEditorContext, name: *const c_char, x: c_float, y: c_float) -> c_int;
    fn me_anim_delete_selected(ctx: *mut MercuryEditorContext);
    fn me_anim_duplicate_selected(ctx: *mut MercuryEditorContext);
    fn me_anim_set_default_state(ctx: *mut MercuryEditorContext, state_idx: c_int);
    fn me_anim_set_state_pos(ctx: *mut MercuryEditorContext, state_idx: c_int, x: c_float, y: c_float, coalesced: c_int);
    fn me_anim_set_state_clip(ctx: *mut MercuryEditorContext, state_idx: c_int, clip: *const c_char);
    fn me_anim_set_state_speed(ctx: *mut MercuryEditorContext, state_idx: c_int, speed: c_float);
    fn me_anim_rename_state(ctx: *mut MercuryEditorContext, state_idx: c_int, name: *const c_char);
    fn me_anim_add_transition(ctx: *mut MercuryEditorContext, from_idx: c_int, to_idx: c_int) -> c_int;
    fn me_anim_set_transition_duration(ctx: *mut MercuryEditorContext, trans_idx: c_int, duration: c_float);
    fn me_anim_set_transition_exit_time(ctx: *mut MercuryEditorContext, trans_idx: c_int, has_exit_time: c_int, exit_time: c_float);
    fn me_anim_add_condition(ctx: *mut MercuryEditorContext, trans_idx: c_int) -> c_int;
    fn me_anim_remove_condition(ctx: *mut MercuryEditorContext, trans_idx: c_int, cond_idx: c_int);
    fn me_anim_set_condition(
        ctx: *mut MercuryEditorContext,
        trans_idx: c_int,
        cond_idx: c_int,
        param: *const c_char,
        mode_id: c_int,
        threshold: c_float,
    );
    // Animator UX helpers
    fn me_anim_begin_edit(ctx: *mut MercuryEditorContext);
    fn me_anim_commit_edit(ctx: *mut MercuryEditorContext);
    fn me_anim_set_entry_pos(
        ctx: *mut MercuryEditorContext,
        x: c_float,
        y: c_float,
        coalesced: c_int,
    );
    fn me_anim_set_any_state_pos(
        ctx: *mut MercuryEditorContext,
        x: c_float,
        y: c_float,
        coalesced: c_int,
    );
    fn me_anim_move_param(ctx: *mut MercuryEditorContext, param_idx: c_int, delta: c_int);
    fn me_anim_set_param_type(ctx: *mut MercuryEditorContext, param_idx: c_int, type_id: c_int);
    fn me_anim_move_layer(ctx: *mut MercuryEditorContext, layer_idx: c_int, delta: c_int);
    fn me_anim_remove_state(ctx: *mut MercuryEditorContext, state_idx: c_int);
    fn me_anim_duplicate_state(ctx: *mut MercuryEditorContext, state_idx: c_int) -> c_int;
    fn me_anim_remove_transition(ctx: *mut MercuryEditorContext, trans_idx: c_int);
    fn me_anim_move_transition(ctx: *mut MercuryEditorContext, trans_idx: c_int, delta: c_int);
    fn me_anim_set_transition_fixed_duration(
        ctx: *mut MercuryEditorContext,
        trans_idx: c_int,
        fixed: c_int,
    );
    fn me_anim_set_transition_offset(
        ctx: *mut MercuryEditorContext,
        trans_idx: c_int,
        offset: c_float,
    );

    // VCS
    fn me_vcs_get_state_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_vcs_trust(ctx: *mut MercuryEditorContext);
    fn me_vcs_refresh(ctx: *mut MercuryEditorContext, include_network: c_int);
    fn me_vcs_fetch(ctx: *mut MercuryEditorContext);
    fn me_vcs_pull(ctx: *mut MercuryEditorContext);
    fn me_vcs_sync(ctx: *mut MercuryEditorContext);
    fn me_vcs_push(ctx: *mut MercuryEditorContext);
    fn me_vcs_stage(ctx: *mut MercuryEditorContext, path: *const c_char);
    fn me_vcs_stage_all(ctx: *mut MercuryEditorContext);
    fn me_vcs_unstage(ctx: *mut MercuryEditorContext, path: *const c_char);
    fn me_vcs_unstage_all(ctx: *mut MercuryEditorContext);
    fn me_vcs_discard(ctx: *mut MercuryEditorContext, section: c_int, path: *const c_char);
    fn me_vcs_commit(ctx: *mut MercuryEditorContext, message: *const c_char, amend: c_int, then_push: c_int);
    fn me_vcs_switch_branch(ctx: *mut MercuryEditorContext, name: *const c_char, is_remote: c_int);
    fn me_vcs_select_diff(ctx: *mut MercuryEditorContext, section: c_int, path: *const c_char);

    // Profiler
    fn me_prof_get_state_json(ctx: *mut MercuryEditorContext, selected_frame: u64) -> *mut c_char;
    fn me_prof_set_recording(ctx: *mut MercuryEditorContext, enabled: c_int);
    fn me_prof_clear(ctx: *mut MercuryEditorContext);

    // Parity additions: launcher, save, inspector, audio, console, project browser
    fn me_remove_recent_project(ctx: *mut MercuryEditorContext, path: *const c_char);
    fn me_save_all_dirty(ctx: *mut MercuryEditorContext) -> c_int;
    fn me_discard_all_changes(ctx: *mut MercuryEditorContext);
    fn me_reset_component_prop(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
    ) -> c_int;
    fn me_set_component_raw_value(
        ctx: *mut MercuryEditorContext,
        comp_index: usize,
        prop_name: *const c_char,
        raw_text: *const c_char,
    ) -> c_int;
    fn me_preview_audio_clip(ctx: *mut MercuryEditorContext, res_path: *const c_char);
    fn me_stop_audio_preview(ctx: *mut MercuryEditorContext);
    fn me_console_open_script_location(
        ctx: *mut MercuryEditorContext,
        line_text: *const c_char,
    ) -> c_int;
    fn me_search_project_files_json(
        ctx: *mut MercuryEditorContext,
        query: *const c_char,
    ) -> *mut c_char;
    fn me_reveal_in_os(ctx: *mut MercuryEditorContext, rel_path: *const c_char);

    // Preferences, Build & Package, GI, Trust, Migration, Updates, Crashes, About
    fn me_set_metal_hud(ctx: *mut MercuryEditorContext, enabled: c_int);
    fn me_bake_scene_gi_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_get_preferences_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_save_preferences_json(
        ctx: *mut MercuryEditorContext,
        prefs_json: *const c_char,
    ) -> *mut c_char;
    fn me_get_build_config_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_build_game_config_json(
        ctx: *mut MercuryEditorContext,
        config_json: *const c_char,
    ) -> *mut c_char;
    fn me_get_about_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_get_updater_state_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_launch_update_check_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_launch_update_and_relaunch_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_get_crash_reports_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_mark_crashes_read(ctx: *mut MercuryEditorContext);
    fn me_clear_crash_reports(ctx: *mut MercuryEditorContext);
    fn me_open_crash_folder(ctx: *mut MercuryEditorContext);
    fn me_get_project_trust_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_set_project_trust_json(
        ctx: *mut MercuryEditorContext,
        trusted: c_int,
    ) -> *mut c_char;
    fn me_get_migration_plan_json(
        ctx: *mut MercuryEditorContext,
        rewrite_cpp: c_int,
        create_backup: c_int,
    ) -> *mut c_char;
    fn me_apply_migration_json(
        ctx: *mut MercuryEditorContext,
        rewrite_cpp: c_int,
        create_backup: c_int,
    ) -> *mut c_char;
    fn me_dismiss_migration(ctx: *mut MercuryEditorContext);

    // Extended VCS & Animator
    fn me_vcs_set_backend(ctx: *mut MercuryEditorContext, backend_id: *const c_char);
    fn me_vcs_init_git_json(ctx: *mut MercuryEditorContext, opts_json: *const c_char);
    fn me_vcs_init_lore(
        ctx: *mut MercuryEditorContext,
        server_url: *const c_char,
        repo_name: *const c_char,
    );
    fn me_vcs_cancel(ctx: *mut MercuryEditorContext);
    fn me_vcs_clear_error(ctx: *mut MercuryEditorContext);
    fn me_vcs_op_action(ctx: *mut MercuryEditorContext, action: *const c_char);
    fn me_vcs_resolve_conflict(
        ctx: *mut MercuryEditorContext,
        path: *const c_char,
        mode: *const c_char,
    );
    fn me_vcs_branch_action(
        ctx: *mut MercuryEditorContext,
        action: *const c_char,
        name: *const c_char,
        extra: *const c_char,
    );
    fn me_vcs_tag_action(
        ctx: *mut MercuryEditorContext,
        action: *const c_char,
        name: *const c_char,
        target: *const c_char,
    );
    fn me_vcs_stash_action(
        ctx: *mut MercuryEditorContext,
        action: *const c_char,
        arg: *const c_char,
    );
    fn me_vcs_lfs_action(
        ctx: *mut MercuryEditorContext,
        action: *const c_char,
        arg: *const c_char,
    );
    fn me_vcs_add_to_gitignore(ctx: *mut MercuryEditorContext, path: *const c_char);
    fn me_vcs_show_revision(ctx: *mut MercuryEditorContext, rev_id: *const c_char);
    fn me_vcs_set_all_branches(ctx: *mut MercuryEditorContext, show_all: c_int);
    fn me_vcs_history_action(
        ctx: *mut MercuryEditorContext,
        action: *const c_char,
        rev_id: *const c_char,
    );
    fn me_anim_set_root_motion_node(ctx: *mut MercuryEditorContext, node_name: *const c_char);
    fn me_anim_set_clip_looping(
        ctx: *mut MercuryEditorContext,
        clip_name: *const c_char,
        loop_on: c_int,
    );
    fn me_anim_rename_layer(
        ctx: *mut MercuryEditorContext,
        layer_idx: c_int,
        name: *const c_char,
    );

    fn me_get_activity_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_clear_activity(ctx: *mut MercuryEditorContext);
    fn me_revert_agent_session_json(
        ctx: *mut MercuryEditorContext,
        client: *const c_char,
    ) -> *mut c_char;
    fn me_list_checkpoints_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_create_checkpoint_json(
        ctx: *mut MercuryEditorContext,
        label: *const c_char,
    ) -> *mut c_char;
    fn me_restore_checkpoint_json(
        ctx: *mut MercuryEditorContext,
        ref_name: *const c_char,
    ) -> *mut c_char;

    fn me_get_consent_json(ctx: *mut MercuryEditorContext) -> *mut c_char;
    fn me_resolve_client_approval(
        ctx: *mut MercuryEditorContext,
        client: *const c_char,
        scope: *const c_char,
    ) -> c_int;
    fn me_resolve_edit_review(
        ctx: *mut MercuryEditorContext,
        review_id: u64,
        accepted: c_int,
        note: *const c_char,
    ) -> c_int;
    fn me_remove_client_grant(ctx: *mut MercuryEditorContext, client: *const c_char);
    fn me_set_review_edits(ctx: *mut MercuryEditorContext, enabled: c_int);
}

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
    #[serde(default)]
    pub theme: String,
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
    #[serde(default)]
    pub theme: String,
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

#[derive(Clone, Default)]
pub struct OverlayBatch {
    pub cmds: Vec<MeOverlayCmd>,
    pub text: String,
}

impl OverlayBatch {
    pub fn text_for(&self, cmd: &MeOverlayCmd) -> &str {
        let start = cmd.text_offset as usize;
        let end = start.saturating_add(cmd.text_len as usize);
        self.text.get(start..end).unwrap_or("")
    }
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

fn take_c_string(ptr: *mut c_char) -> String {
    if ptr.is_null() {
        return String::new();
    }
    let s = unsafe { CStr::from_ptr(ptr) }
        .to_string_lossy()
        .into_owned();
    unsafe { me_free_string(ptr) };
    s
}

pub fn install_macos_gpui_drag_fix() {
    unsafe { me_install_macos_gpui_drag_fix() };
}

pub fn set_cursor_locked(locked: bool) {
    unsafe { me_set_cursor_locked(i32::from(locked)) };
}

pub fn consume_cursor_delta() -> Option<(f32, f32)> {
    let mut dx: c_float = 0.0;
    let mut dy: c_float = 0.0;
    let ok = unsafe { me_consume_cursor_delta(&mut dx, &mut dy) };
    if ok != 0 { Some((dx, dy)) } else { None }
}

pub fn macos_sync_window_menu(checked_titles: &[&str]) {
    let joined = checked_titles.join("|");
    let c_str = CString::new(joined).unwrap_or_default();
    unsafe { me_macos_sync_window_menu(c_str.as_ptr()) };
}

pub fn macos_show_about_panel() {
    unsafe { me_macos_show_about_panel() };
}

pub struct MercuryEngine {
    raw: *mut MercuryEditorContext,
    last_scene_bytes: usize,
    last_preview_bytes: usize,
    last_ui_bytes: usize,
}

impl Drop for MercuryEngine {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            unsafe { me_destroy(self.raw) };
            self.raw = ptr::null_mut();
        }
    }
}

impl MercuryEngine {
    pub fn new(initial_project: Option<&str>, initial_map: Option<&str>) -> Option<Self> {
        let proj_c = initial_project.and_then(|s| CString::new(s).ok());
        let map_c = initial_map.and_then(|s| CString::new(s).ok());
        let raw = unsafe {
            me_create(
                proj_c.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
                map_c.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
            )
        };
        if raw.is_null() {
            None
        } else {
            Some(Self {
                raw,
                last_scene_bytes: 0,
                last_preview_bytes: 0,
                last_ui_bytes: 0,
            })
        }
    }

    pub fn raw_ptr(&self) -> *mut c_void {
        self.raw as *mut c_void
    }

    pub fn step_frame(&mut self) {
        unsafe { me_step_frame(self.raw) };
    }

    pub fn poll_tick_state(&mut self) -> Option<MeFastTickState> {
        let mut out = MeFastTickState::default();
        let ok = unsafe { me_poll_tick_state(self.raw, &mut out) };
        if ok != 0 { Some(out) } else { None }
    }

    pub fn set_modal_dialog(&self, title: Option<&str>) {
        let c = title.and_then(|s| CString::new(s).ok());
        unsafe {
            me_set_modal_dialog(self.raw, c.as_ref().map_or(ptr::null(), |s| s.as_ptr()));
        }
    }

    pub fn has_project(&self) -> bool {
        unsafe { me_has_project(self.raw) != 0 }
    }

    pub fn state_snapshot(&mut self) -> EditorStateSnapshot {
        let raw = unsafe { me_get_state_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn open_project(&mut self, path: &str) -> bool {
        let Ok(c) = CString::new(path) else {
            return false;
        };
        unsafe { me_open_project(self.raw, c.as_ptr()) != 0 }
    }

    pub fn create_project(
        &mut self,
        parent_folder: &str,
        name: &str,
        is_3d: bool,
    ) -> Result<String, String> {
        let cf = CString::new(parent_folder).unwrap_or_default();
        let cn = CString::new(name).unwrap_or_default();
        let raw = unsafe {
            me_create_project_json(
                self.raw,
                cf.as_ptr(),
                cn.as_ptr(),
                if is_3d { 1 } else { 0 },
            )
        };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(v.get("path")
                .and_then(|x| x.as_str())
                .unwrap_or_default()
                .to_string())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Failed to create project.")
                .to_string())
        }
    }

    pub fn close_project(&mut self) {
        unsafe { me_close_project(self.raw) };
    }

    pub fn save_map(&mut self) -> bool {
        unsafe { me_save_map(self.raw) != 0 }
    }

    pub fn save_map_as(&mut self, res_path: &str) -> bool {
        let Ok(c) = CString::new(res_path) else {
            return false;
        };
        unsafe { me_save_map_as(self.raw, c.as_ptr()) != 0 }
    }

    pub fn new_map(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_new_map(self.raw, c.as_ptr()) };
        }
    }

    pub fn set_main_map(&mut self) -> bool {
        unsafe { me_set_main_map(self.raw) != 0 }
    }

    pub fn open_map_res(&mut self, res_path: &str) -> bool {
        let Ok(c) = CString::new(res_path) else {
            return false;
        };
        unsafe { me_open_map_res(self.raw, c.as_ptr()) != 0 }
    }

    pub fn undo(&mut self) {
        unsafe { me_undo(self.raw) };
    }

    pub fn redo(&mut self) {
        unsafe { me_redo(self.raw) };
    }

    pub fn toggle_play(&mut self) {
        unsafe { me_toggle_play(self.raw) };
    }

    pub fn build_scripts(&mut self) {
        unsafe { me_build_scripts(self.raw) };
    }

    pub fn build_game(&mut self, output_dir: &str) -> bool {
        let Ok(c) = CString::new(output_dir) else {
            return false;
        };
        unsafe { me_build_game(self.raw, c.as_ptr()) != 0 }
    }

    pub fn open_project_in_ide(&mut self) -> bool {
        unsafe { me_open_project_in_ide(self.raw) != 0 }
    }

    pub fn open_in_external_editor(&mut self, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_open_in_external_editor(self.raw, c.as_ptr()) };
        }
    }

    pub fn import_model(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_import_model(self.raw, c.as_ptr()) };
        }
    }

    pub fn frame_selected(&mut self) {
        unsafe { me_frame_selected(self.raw) };
    }

    pub fn frame_map(&mut self) {
        unsafe { me_frame_map(self.raw) };
    }

    pub fn set_tool(&mut self, tool: i32) {
        unsafe { me_set_tool(self.raw, tool) };
    }

    pub fn toggle_handle_space(&mut self) {
        unsafe { me_toggle_handle_space(self.raw) };
    }

    pub fn toggle_view_2d(&mut self) {
        unsafe { me_toggle_view_2d(self.raw) };
    }

    pub fn open_in_ui_builder(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_open_in_ui_builder(self.raw, c.as_ptr()) };
        }
    }

    pub fn open_in_input_actions(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_open_in_input_actions(self.raw, c.as_ptr()) };
        }
    }

    pub fn open_in_animator(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_open_in_animator(self.raw, c.as_ptr()) };
        }
    }

    pub fn create_folder(&mut self, rel_dir: &str, name: &str) -> bool {
        let (Ok(d), Ok(n)) = (CString::new(rel_dir), CString::new(name)) else {
            return false;
        };
        unsafe { me_create_folder(self.raw, d.as_ptr(), n.as_ptr()) != 0 }
    }

    pub fn create_asset(&mut self, rel_dir: &str, asset_type: &str) {
        if let (Ok(d), Ok(t)) = (CString::new(rel_dir), CString::new(asset_type)) {
            unsafe { me_create_asset(self.raw, d.as_ptr(), t.as_ptr()) };
        }
    }

    pub fn create_ui_file(&mut self, rel_dir: &str, kind: &str) {
        if let (Ok(d), Ok(k)) = (CString::new(rel_dir), CString::new(kind)) {
            unsafe { me_create_ui_file(self.raw, d.as_ptr(), k.as_ptr()) };
        }
    }

    pub fn create_input_actions_file(&mut self, rel_dir: &str) {
        if let Ok(d) = CString::new(rel_dir) {
            unsafe { me_create_input_actions_file(self.raw, d.as_ptr()) };
        }
    }

    pub fn create_animator_file(&mut self, rel_dir: &str) {
        if let Ok(d) = CString::new(rel_dir) {
            unsafe { me_create_animator_file(self.raw, d.as_ptr()) };
        }
    }

    pub fn create_script(&mut self, kind: i32, class_name: &str) -> bool {
        let Ok(c) = CString::new(class_name) else {
            return false;
        };
        unsafe { me_create_script(self.raw, kind, c.as_ptr()) != 0 }
    }

    pub fn delete_project_path(&mut self, rel_path: &str) -> bool {
        let Ok(c) = CString::new(rel_path) else {
            return false;
        };
        unsafe { me_delete_project_path(self.raw, c.as_ptr()) != 0 }
    }

    pub fn list_project_files(&mut self, asset_type: &str) -> Vec<String> {
        let Ok(c) = CString::new(asset_type) else {
            return Vec::new();
        };
        let raw = unsafe { me_list_project_files_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn hierarchy(&mut self) -> Vec<HierarchyNode> {
        let raw = unsafe { me_get_hierarchy_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn select_uid(&mut self, uid: u64) {
        unsafe { me_select_uid(self.raw, uid) };
    }

    pub fn select_asset(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_select_asset(self.raw, c.as_ptr()) };
        }
    }

    pub fn create_preset(&mut self, preset_id: i32) -> u64 {
        unsafe { me_create_preset(self.raw, preset_id) }
    }

    pub fn reparent_node(&mut self, uid: u64, new_parent_uid: u64, index: i32) -> bool {
        unsafe { me_reparent_node(self.raw, uid, new_parent_uid, index) != 0 }
    }

    pub fn delete_selected(&mut self) {
        unsafe { me_delete_selected(self.raw) };
    }

    pub fn duplicate_selected(&mut self) {
        unsafe { me_duplicate_selected(self.raw) };
    }

    pub fn inspector(&mut self) -> Option<InspectorNode> {
        let raw = unsafe { me_get_inspector_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).ok().flatten()
    }

    pub fn asset_inspector(&mut self) -> Option<AssetInspector> {
        let raw = unsafe { me_get_asset_inspector_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).ok().flatten()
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
        let c_path = CString::new(res_path).ok()?;
        let mut w: c_int = 0;
        let mut h: c_int = 0;
        let needed = unsafe {
            me_asset_preview_copy_pixels(
                self.raw,
                c_path.as_ptr(),
                max_w,
                max_h,
                yaw_deg,
                pitch_deg,
                zoom,
                1,
                &mut w,
                &mut h,
                ptr::null_mut(),
                0,
            )
        };
        if needed == 0 || w <= 0 || h <= 0 {
            return None;
        }
        let mut buf: Vec<u8> = Vec::with_capacity(needed);
        let copied = unsafe {
            me_asset_preview_copy_pixels(
                self.raw,
                c_path.as_ptr(),
                max_w,
                max_h,
                yaw_deg,
                pitch_deg,
                zoom,
                1,
                &mut w,
                &mut h,
                buf.as_mut_ptr(),
                needed,
            )
        };
        if copied != needed {
            return None;
        }
        unsafe { buf.set_len(copied) };
        Some(AssetPreviewImage {
            width: w as u32,
            height: h as u32,
            bgra: buf,
        })
    }

    pub fn set_asset_prop(&mut self, prop_name: &str, kind: &str, value_json: &str) -> bool {
        let (Ok(p), Ok(k), Ok(v)) = (
            CString::new(prop_name),
            CString::new(kind),
            CString::new(value_json),
        ) else {
            return false;
        };
        unsafe { me_set_asset_prop(self.raw, p.as_ptr(), k.as_ptr(), v.as_ptr()) != 0 }
    }

    pub fn available_components(&mut self) -> Vec<AvailableComponent> {
        let raw = unsafe { me_get_available_components_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn set_selected_name(&mut self, name: &str) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_set_selected_name(self.raw, c.as_ptr()) };
        }
    }

    pub fn set_selected_tag(&mut self, tag: &str) {
        if let Ok(c) = CString::new(tag) {
            unsafe { me_set_selected_tag(self.raw, c.as_ptr()) };
        }
    }

    pub fn set_selected_layer(&mut self, layer: i32) {
        unsafe { me_set_selected_layer(self.raw, layer) };
    }

    pub fn set_selected_active(&mut self, active: bool) {
        unsafe { me_set_selected_active(self.raw, i32::from(active)) };
    }

    pub fn set_selected_transform(
        &mut self,
        pos: [f32; 3],
        rot: [f32; 3],
        scale: [f32; 3],
        coalesced: bool,
    ) {
        unsafe {
            me_set_selected_transform(
                self.raw,
                pos.as_ptr(),
                rot.as_ptr(),
                scale.as_ptr(),
                i32::from(coalesced),
            );
        }
    }

    pub fn commit_edit(&mut self) {
        unsafe { me_commit_edit(self.raw) };
    }

    pub fn set_component_bool(&mut self, comp_index: usize, prop_name: &str, val: bool) {
        if let Ok(c) = CString::new(prop_name) {
            unsafe { me_set_component_bool(self.raw, comp_index, c.as_ptr(), i32::from(val)) };
        }
    }

    pub fn set_component_float(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: f64,
        coalesced: bool,
    ) {
        if let Ok(c) = CString::new(prop_name) {
            unsafe {
                me_set_component_float(self.raw, comp_index, c.as_ptr(), val, i32::from(coalesced))
            };
        }
    }

    pub fn set_component_int(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        val: i64,
        coalesced: bool,
    ) {
        if let Ok(c) = CString::new(prop_name) {
            unsafe {
                me_set_component_int(self.raw, comp_index, c.as_ptr(), val, i32::from(coalesced))
            };
        }
    }

    pub fn set_component_string(&mut self, comp_index: usize, prop_name: &str, val: &str) {
        if let (Ok(p), Ok(v)) = (CString::new(prop_name), CString::new(val)) {
            unsafe { me_set_component_string(self.raw, comp_index, p.as_ptr(), v.as_ptr()) };
        }
    }

    pub fn set_component_vec2(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        v: [f32; 2],
        coalesced: bool,
    ) {
        if let Ok(p) = CString::new(prop_name) {
            unsafe {
                me_set_component_vec2(
                    self.raw,
                    comp_index,
                    p.as_ptr(),
                    v.as_ptr(),
                    i32::from(coalesced),
                )
            };
        }
    }

    pub fn set_component_vec3(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        v: [f32; 3],
        coalesced: bool,
    ) {
        if let Ok(p) = CString::new(prop_name) {
            unsafe {
                me_set_component_vec3(
                    self.raw,
                    comp_index,
                    p.as_ptr(),
                    v.as_ptr(),
                    i32::from(coalesced),
                )
            };
        }
    }

    pub fn set_component_color(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        rgba: [f32; 4],
        coalesced: bool,
    ) {
        if let Ok(p) = CString::new(prop_name) {
            unsafe {
                me_set_component_color(
                    self.raw,
                    comp_index,
                    p.as_ptr(),
                    rgba.as_ptr(),
                    i32::from(coalesced),
                )
            };
        }
    }

    pub fn set_component_resource(&mut self, comp_index: usize, prop_name: &str, res_path: &str) {
        if let (Ok(p), Ok(r)) = (CString::new(prop_name), CString::new(res_path)) {
            unsafe { me_set_component_resource(self.raw, comp_index, p.as_ptr(), r.as_ptr()) };
        }
    }

    pub fn set_component_node_path(&mut self, comp_index: usize, prop_name: &str, node_path: &str) {
        if let (Ok(p), Ok(n)) = (CString::new(prop_name), CString::new(node_path)) {
            unsafe { me_set_component_node_path(self.raw, comp_index, p.as_ptr(), n.as_ptr()) };
        }
    }

    pub fn add_component(&mut self, comp_type: &str) -> bool {
        let Ok(c) = CString::new(comp_type) else {
            return false;
        };
        unsafe { me_add_component(self.raw, c.as_ptr()) != 0 }
    }

    pub fn remove_component(&mut self, comp_index: usize) -> bool {
        unsafe { me_remove_component(self.raw, comp_index) != 0 }
    }

    pub fn move_component(&mut self, from_index: usize, to_index: usize) -> bool {
        unsafe { me_move_component(self.raw, from_index, to_index) != 0 }
    }

    pub fn reset_component(&mut self, comp_index: usize) -> bool {
        unsafe { me_reset_component(self.raw, comp_index) != 0 }
    }

    pub fn console_lines(&mut self) -> Vec<ConsoleEntry> {
        let raw = unsafe { me_get_console_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn console_clear(&mut self) {
        unsafe { me_console_clear(self.raw) };
    }

    pub fn list_project_dir(&mut self, rel_dir: &str) -> Vec<ProjectDirEntry> {
        let Ok(c) = CString::new(rel_dir) else {
            return Vec::new();
        };
        let raw = unsafe { me_list_project_dir_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    // --- Viewport & Camera Preview ---

    pub fn viewport_set_size(&mut self, width: i32, height: i32) {
        unsafe { me_viewport_set_size(self.raw, width, height) };
    }

    #[cfg(target_os = "macos")]
    pub fn viewport_acquire_macos_surface(
        &mut self,
        last_frame_id: u64,
    ) -> Option<MacosSurfaceFrame> {
        use core_foundation::base::TCFType;
        use core_video::pixel_buffer::{CVPixelBuffer, CVPixelBufferRef};

        let mut w: c_int = 0;
        let mut h: c_int = 0;
        let mut fid: u64 = 0;
        let raw = unsafe {
            me_viewport_acquire_macos_surface(
                self.raw,
                last_frame_id,
                &mut w,
                &mut h,
                &mut fid,
            )
        };
        if raw.is_null() || w <= 0 || h <= 0 || fid == 0 || fid == last_frame_id {
            if !raw.is_null() {
                unsafe {
                    let _ = CVPixelBuffer::wrap_under_create_rule(raw as CVPixelBufferRef);
                }
            }
            return None;
        }
        let pixel_buffer =
            unsafe { CVPixelBuffer::wrap_under_create_rule(raw as CVPixelBufferRef) };
        Some(MacosSurfaceFrame {
            width: w as u32,
            height: h as u32,
            frame_id: fid,
            pixel_buffer,
        })
    }

    pub fn viewport_copy_bgra(&mut self, last_frame_id: u64) -> Option<FramePixels> {
        let mut w: c_int = 0;
        let mut h: c_int = 0;
        let mut fid: u64 = 0;
        if self.last_scene_bytes > 0 {
            let cap = self.last_scene_bytes;
            let mut buf: Vec<u8> = Vec::with_capacity(cap);
            let copied = unsafe {
                me_viewport_copy_pixels_direct(
                    self.raw,
                    last_frame_id,
                    1,
                    &mut w,
                    &mut h,
                    &mut fid,
                    buf.as_mut_ptr(),
                    cap,
                )
            };
            if copied == 0 || w <= 0 || h <= 0 || fid == last_frame_id {
                return None;
            }
            if copied <= cap {
                unsafe { buf.set_len(copied) };
                self.last_scene_bytes = copied;
                return Some(FramePixels {
                    width: w as u32,
                    height: h as u32,
                    frame_id: fid,
                    bgra: buf,
                    label: String::new(),
                });
            }
            self.last_scene_bytes = copied;
        }
        let needed = unsafe {
            me_viewport_copy_pixels_direct(
                self.raw,
                last_frame_id,
                1,
                &mut w,
                &mut h,
                &mut fid,
                ptr::null_mut(),
                0,
            )
        };
        if needed == 0 || w <= 0 || h <= 0 || fid == last_frame_id {
            return None;
        }
        self.last_scene_bytes = needed;
        let mut buf: Vec<u8> = Vec::with_capacity(needed);
        let copied = unsafe {
            me_viewport_copy_pixels_direct(
                self.raw,
                last_frame_id,
                1,
                &mut w,
                &mut h,
                &mut fid,
                buf.as_mut_ptr(),
                needed,
            )
        };
        if copied != needed {
            return None;
        }
        unsafe { buf.set_len(copied) };
        Some(FramePixels {
            width: w as u32,
            height: h as u32,
            frame_id: fid,
            bgra: buf,
            label: String::new(),
        })
    }

    pub fn preview_copy_bgra(
        &mut self,
        req_w: i32,
        req_h: i32,
        last_frame_id: u64,
    ) -> Option<FramePixels> {
        let mut w: c_int = 0;
        let mut h: c_int = 0;
        let mut fid: u64 = 0;
        let mut label_buf = [0 as c_char; 128];
        if self.last_preview_bytes > 0 {
            let cap = self.last_preview_bytes;
            let mut buf: Vec<u8> = Vec::with_capacity(cap);
            let copied = unsafe {
                me_preview_copy_pixels_direct(
                    self.raw,
                    req_w,
                    req_h,
                    last_frame_id,
                    1,
                    &mut w,
                    &mut h,
                    &mut fid,
                    label_buf.as_mut_ptr(),
                    label_buf.len(),
                    buf.as_mut_ptr(),
                    cap,
                )
            };
            if copied == 0 || w <= 0 || h <= 0 || fid == last_frame_id {
                return None;
            }
            if copied <= cap {
                unsafe { buf.set_len(copied) };
                self.last_preview_bytes = copied;
                let label = unsafe { CStr::from_ptr(label_buf.as_ptr()) }
                    .to_string_lossy()
                    .into_owned();
                return Some(FramePixels {
                    width: w as u32,
                    height: h as u32,
                    frame_id: fid,
                    bgra: buf,
                    label,
                });
            }
            self.last_preview_bytes = copied;
        }
        let needed = unsafe {
            me_preview_copy_pixels_direct(
                self.raw,
                req_w,
                req_h,
                last_frame_id,
                1,
                &mut w,
                &mut h,
                &mut fid,
                label_buf.as_mut_ptr(),
                label_buf.len(),
                ptr::null_mut(),
                0,
            )
        };
        if needed == 0 || w <= 0 || h <= 0 || fid == last_frame_id {
            return None;
        }
        self.last_preview_bytes = needed;
        let mut buf: Vec<u8> = Vec::with_capacity(needed);
        let copied = unsafe {
            me_preview_copy_pixels_direct(
                self.raw,
                req_w,
                req_h,
                last_frame_id,
                1,
                &mut w,
                &mut h,
                &mut fid,
                label_buf.as_mut_ptr(),
                label_buf.len(),
                buf.as_mut_ptr(),
                needed,
            )
        };
        if copied != needed {
            return None;
        }
        unsafe { buf.set_len(copied) };
        let label = unsafe { CStr::from_ptr(label_buf.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        Some(FramePixels {
            width: w as u32,
            height: h as u32,
            frame_id: fid,
            bgra: buf,
            label,
        })
    }

    pub fn viewport_mouse_down(&mut self, x: f32, y: f32, button: i32, alt_down: bool) {
        unsafe { me_viewport_mouse_down(self.raw, x, y, button, i32::from(alt_down)) };
    }

    pub fn viewport_mouse_drag(&mut self, x: f32, y: f32, ctrl_snap: bool) {
        unsafe { me_viewport_mouse_drag(self.raw, x, y, i32::from(ctrl_snap)) };
    }

    pub fn viewport_mouse_up(&mut self) {
        unsafe { me_viewport_mouse_up(self.raw) };
    }

    pub fn viewport_mouse_hover(
        &mut self,
        x: f32,
        y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) {
        unsafe {
            me_viewport_mouse_hover(
                self.raw,
                x,
                y,
                i32::from(hovered),
                i32::from(alt_down),
                i32::from(right_down),
            );
        }
    }

    pub fn viewport_wheel(&mut self, wheel_steps: f32, x: f32, y: f32) {
        unsafe { me_viewport_wheel(self.raw, wheel_steps, x, y) };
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
        unsafe {
            me_viewport_navigate(
                self.raw,
                dx,
                dy,
                i32::from(left_down),
                i32::from(right_down),
                i32::from(middle_down),
                wasdqe_mask,
                i32::from(shift_down),
                dt,
            );
        }
    }

    pub fn viewport_overlays(
        &mut self,
        mouse_x: f32,
        mouse_y: f32,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) -> OverlayBatch {
        let mut cmds_ptr: *const MeOverlayCmd = ptr::null();
        let mut text_ptr: *const c_char = ptr::null();
        let mut text_len: usize = 0;
        let count = unsafe {
            me_viewport_build_overlays(
                self.raw,
                mouse_x,
                mouse_y,
                i32::from(hovered),
                i32::from(alt_down),
                i32::from(right_down),
                &mut cmds_ptr,
                &mut text_ptr,
                &mut text_len,
            )
        };
        let cmds = if count > 0 && !cmds_ptr.is_null() {
            unsafe { std::slice::from_raw_parts(cmds_ptr, count) }.to_vec()
        } else {
            Vec::new()
        };
        let text = if text_len > 0 && !text_ptr.is_null() {
            let bytes = unsafe { std::slice::from_raw_parts(text_ptr as *const u8, text_len) };
            String::from_utf8_lossy(bytes).into_owned()
        } else {
            String::new()
        };
        OverlayBatch { cmds, text }
    }

    // --- UI Builder ---

    pub fn ui_state(&mut self) -> UiBuilderState {
        let raw = unsafe { me_ui_get_state_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn ui_open(&mut self, res_path: &str) -> bool {
        let Ok(c) = CString::new(res_path) else {
            return false;
        };
        unsafe { me_ui_open(self.raw, c.as_ptr()) != 0 }
    }

    pub fn ui_close(&mut self) {
        unsafe { me_ui_close(self.raw) };
    }

    pub fn ui_save(&mut self) -> bool {
        unsafe { me_ui_save(self.raw) != 0 }
    }

    pub fn ui_revert(&mut self) -> bool {
        unsafe { me_ui_revert(self.raw) != 0 }
    }

    pub fn ui_undo(&mut self) {
        unsafe { me_ui_undo(self.raw) };
    }

    pub fn ui_redo(&mut self) {
        unsafe { me_ui_redo(self.raw) };
    }

    pub fn ui_duplicate(&mut self) {
        unsafe { me_ui_duplicate(self.raw) };
    }

    pub fn ui_delete(&mut self) {
        unsafe { me_ui_delete(self.raw) };
    }

    pub fn ui_set_preview_mode(&mut self, enabled: bool) {
        unsafe { me_ui_set_preview_mode(self.raw, i32::from(enabled)) };
    }

    pub fn ui_set_canvas_size(&mut self, w: i32, h: i32, fit: bool) {
        unsafe { me_ui_set_canvas_size(self.raw, w, h, i32::from(fit)) };
    }

    pub fn ui_fit(&mut self, vw: f32, vh: f32) {
        unsafe { me_ui_fit(self.raw, vw, vh) };
    }

    pub fn ui_reset_zoom(&mut self) {
        unsafe { me_ui_reset_zoom(self.raw) };
    }

    pub fn ui_set_theme(&mut self, theme: &str) {
        if let Ok(c) = CString::new(theme) {
            unsafe { me_ui_set_theme(self.raw, c.as_ptr()) };
        }
    }

    pub fn ui_select_document(&mut self) {
        unsafe { me_ui_select_document(self.raw) };
    }

    pub fn ui_select_element(&mut self, path_csv: &str) {
        if let Ok(c) = CString::new(path_csv) {
            unsafe { me_ui_select_element(self.raw, c.as_ptr()) };
        }
    }

    pub fn ui_select_selector(&mut self, sheet: i32, rule: i32) {
        unsafe { me_ui_select_selector(self.raw, sheet, rule) };
    }

    pub fn ui_add_element(&mut self, type_name: &str, parent_path_csv: &str) {
        if let (Ok(t), Ok(p)) = (CString::new(type_name), CString::new(parent_path_csv)) {
            unsafe { me_ui_add_element(self.raw, t.as_ptr(), p.as_ptr()) };
        }
    }

    pub fn ui_wrap_element(&mut self, path_csv: &str) {
        if let Ok(c) = CString::new(path_csv) {
            unsafe { me_ui_wrap_element(self.raw, c.as_ptr()) };
        }
    }

    pub fn ui_unwrap_element(&mut self, path_csv: &str) {
        if let Ok(c) = CString::new(path_csv) {
            unsafe { me_ui_unwrap_element(self.raw, c.as_ptr()) };
        }
    }

    pub fn ui_set_attribute(&mut self, name: &str, value: &str) {
        if let (Ok(n), Ok(v)) = (CString::new(name), CString::new(value)) {
            unsafe { me_ui_set_attribute(self.raw, n.as_ptr(), v.as_ptr()) };
        }
    }

    pub fn ui_set_classes(&mut self, classes_ws: &str) {
        if let Ok(c) = CString::new(classes_ws) {
            unsafe { me_ui_set_classes(self.raw, c.as_ptr()) };
        }
    }

    pub fn ui_set_style(&mut self, property: &str, value: &str) {
        if let (Ok(p), Ok(v)) = (CString::new(property), CString::new(value)) {
            unsafe { me_ui_set_style(self.raw, p.as_ptr(), v.as_ptr()) };
        }
    }

    pub fn ui_unset_style(&mut self, property: &str) {
        if let Ok(p) = CString::new(property) {
            unsafe { me_ui_unset_style(self.raw, p.as_ptr()) };
        }
    }

    pub fn ui_add_sheet(&mut self, src: &str) -> i32 {
        let Ok(c) = CString::new(src) else {
            return -1;
        };
        unsafe { me_ui_add_sheet(self.raw, c.as_ptr()) }
    }

    pub fn ui_create_sheet(&mut self) -> i32 {
        unsafe { me_ui_create_sheet(self.raw) }
    }

    pub fn ui_remove_sheet(&mut self, sheet_idx: i32) {
        unsafe { me_ui_remove_sheet(self.raw, sheet_idx) };
    }

    pub fn ui_add_rule(&mut self, selector: &str) -> bool {
        let Ok(c) = CString::new(selector) else {
            return false;
        };
        unsafe { me_ui_add_rule(self.raw, c.as_ptr()) != 0 }
    }

    pub fn ui_delete_rule(&mut self, sheet_idx: i32, rule_idx: i32) {
        unsafe { me_ui_delete_rule(self.raw, sheet_idx, rule_idx) };
    }

    pub fn ui_update_preview(&mut self, dt: f32) {
        unsafe { me_ui_update_preview(self.raw, dt) };
    }

    pub fn ui_copy_bgra(&mut self, last_frame_id: u64) -> Option<FramePixels> {
        let mut w: c_int = 0;
        let mut h: c_int = 0;
        let mut fid: u64 = 0;
        if self.last_ui_bytes > 0 {
            let cap = self.last_ui_bytes;
            let mut buf: Vec<u8> = Vec::with_capacity(cap);
            let copied = unsafe {
                me_ui_copy_pixels_direct(
                    self.raw,
                    last_frame_id,
                    1,
                    &mut w,
                    &mut h,
                    &mut fid,
                    buf.as_mut_ptr(),
                    cap,
                )
            };
            if copied == 0 || w <= 0 || h <= 0 || fid == last_frame_id {
                return None;
            }
            if copied <= cap {
                unsafe { buf.set_len(copied) };
                self.last_ui_bytes = copied;
                return Some(FramePixels {
                    width: w as u32,
                    height: h as u32,
                    frame_id: fid,
                    bgra: buf,
                    label: String::new(),
                });
            }
            self.last_ui_bytes = copied;
        }
        let needed = unsafe {
            me_ui_copy_pixels_direct(
                self.raw,
                last_frame_id,
                1,
                &mut w,
                &mut h,
                &mut fid,
                ptr::null_mut(),
                0,
            )
        };
        if needed == 0 || w <= 0 || h <= 0 || fid == last_frame_id {
            return None;
        }
        self.last_ui_bytes = needed;
        let mut buf: Vec<u8> = Vec::with_capacity(needed);
        let copied = unsafe {
            me_ui_copy_pixels_direct(
                self.raw,
                last_frame_id,
                1,
                &mut w,
                &mut h,
                &mut fid,
                buf.as_mut_ptr(),
                needed,
            )
        };
        if copied != needed {
            return None;
        }
        unsafe { buf.set_len(copied) };
        Some(FramePixels {
            width: w as u32,
            height: h as u32,
            frame_id: fid,
            bgra: buf,
            label: String::new(),
        })
    }

    pub fn ui_overlays(&mut self, vw: f32, vh: f32) -> OverlayBatch {
        let mut cmds_ptr: *const MeOverlayCmd = ptr::null();
        let mut text_ptr: *const c_char = ptr::null();
        let mut text_len: usize = 0;
        let count = unsafe {
            me_ui_build_overlays(
                self.raw,
                vw,
                vh,
                &mut cmds_ptr,
                &mut text_ptr,
                &mut text_len,
            )
        };
        let cmds = if count > 0 && !cmds_ptr.is_null() {
            unsafe { std::slice::from_raw_parts(cmds_ptr, count) }.to_vec()
        } else {
            Vec::new()
        };
        let text = if text_len > 0 && !text_ptr.is_null() {
            let bytes = unsafe { std::slice::from_raw_parts(text_ptr as *const u8, text_len) };
            String::from_utf8_lossy(bytes).into_owned()
        } else {
            String::new()
        };
        OverlayBatch { cmds, text }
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
        unsafe {
            me_ui_canvas_mouse_down(self.raw, lx, ly, vw, vh, button, i32::from(alt_down));
        }
    }

    pub fn ui_canvas_mouse_drag(&mut self, lx: f32, ly: f32, dx: f32, dy: f32) {
        unsafe { me_ui_canvas_mouse_drag(self.raw, lx, ly, dx, dy) };
    }

    pub fn ui_canvas_mouse_up(&mut self) {
        unsafe { me_ui_canvas_mouse_up(self.raw) };
    }

    pub fn ui_canvas_mouse_move(&mut self, lx: f32, ly: f32, vw: f32, vh: f32) -> bool {
        unsafe { me_ui_canvas_mouse_move(self.raw, lx, ly, vw, vh) != 0 }
    }

    pub fn ui_canvas_wheel(&mut self, delta: f32, ctrl_down: bool) {
        unsafe { me_ui_canvas_wheel(self.raw, delta, i32::from(ctrl_down)) };
    }

    // UI Builder UX additions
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
        unsafe {
            me_ui_canvas_wheel_ex(
                self.raw,
                delta_y,
                delta_x,
                lx,
                ly,
                vw,
                vh,
                i32::from(ctrl_down),
            );
        }
    }

    pub fn ui_canvas_zoom_by(&mut self, factor: f32, lx: f32, ly: f32, vw: f32, vh: f32) {
        unsafe { me_ui_canvas_zoom_by(self.raw, factor, lx, ly, vw, vh) };
    }

    pub fn ui_canvas_double_click(&mut self, lx: f32, ly: f32, vw: f32, vh: f32) {
        unsafe { me_ui_canvas_double_click(self.raw, lx, ly, vw, vh) };
    }

    pub fn ui_canvas_layout(&mut self, vw: f32, vh: f32) -> (f32, f32, f32, f32, f32, f32, f32) {
        let (mut ox, mut oy, mut dw, mut dh, mut zoom, mut px, mut py) =
            (0.0f32, 0.0f32, 0.0f32, 0.0f32, 1.0f32, 0.0f32, 0.0f32);
        unsafe {
            me_ui_canvas_layout(
                self.raw, vw, vh, &mut ox, &mut oy, &mut dw, &mut dh, &mut zoom, &mut px, &mut py,
            );
        }
        (ox, oy, dw, dh, zoom, px, py)
    }

    pub fn ui_set_background(&mut self, r: f32, g: f32, b: f32, a: f32) {
        unsafe { me_ui_set_background(self.raw, r, g, b, a) };
    }

    pub fn ui_move_element(&mut self, from_csv: &str, parent_csv: &str, index: i32) {
        if let (Ok(f), Ok(p)) = (CString::new(from_csv), CString::new(parent_csv)) {
            unsafe { me_ui_move_element(self.raw, f.as_ptr(), p.as_ptr(), index) };
        }
    }

    pub fn ui_move_sibling(&mut self, path_csv: &str, delta: i32) {
        if let Ok(p) = CString::new(path_csv) {
            unsafe { me_ui_move_sibling(self.raw, p.as_ptr(), delta) };
        }
    }

    pub fn ui_select_parent(&mut self) {
        unsafe { me_ui_select_parent(self.raw) };
    }

    pub fn ui_set_hovered_element(&mut self, path_csv: &str) {
        if let Ok(p) = CString::new(path_csv) {
            unsafe { me_ui_set_hovered_element(self.raw, p.as_ptr()) };
        }
    }

    pub fn ui_duplicate_rule(&mut self, sheet_idx: i32, rule_idx: i32) {
        unsafe { me_ui_duplicate_rule(self.raw, sheet_idx, rule_idx) };
    }

    pub fn ui_rename_rule(&mut self, sheet_idx: i32, rule_idx: i32, selector: &str) -> bool {
        let Ok(c) = CString::new(selector) else {
            return false;
        };
        unsafe { me_ui_rename_rule(self.raw, sheet_idx, rule_idx, c.as_ptr()) != 0 }
    }

    pub fn ui_add_rule_checked(&mut self, selector: &str) -> Result<(), String> {
        let Ok(c) = CString::new(selector) else {
            return Err("Invalid selector".into());
        };
        let raw = unsafe { me_ui_add_rule_checked(self.raw, c.as_ptr()) };
        let err = take_c_string(raw);
        if err.is_empty() {
            Ok(())
        } else {
            Err(err)
        }
    }

    pub fn ui_extract_to_class(&mut self, class_name: &str) {
        if let Ok(c) = CString::new(class_name) {
            unsafe { me_ui_extract_to_class(self.raw, c.as_ptr()) };
        }
    }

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
        unsafe {
            me_ui_preview_pointer(self.raw, lx, ly, vw, vh, button, action, wheel_y, wheel_x);
        }
    }

    pub fn ui_preview_key(&mut self, key_code: i32, down: bool, mods: i32, ch: u32) {
        unsafe { me_ui_preview_key(self.raw, key_code, i32::from(down), mods, ch) };
    }
    // End UI Builder UX additions

    // --- Input Actions ---

    pub fn input_state(&mut self) -> InputActionsState {
        let raw = unsafe { me_input_get_state_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn input_open(&mut self, res_path: &str) -> bool {
        let Ok(c) = CString::new(res_path) else {
            return false;
        };
        unsafe { me_input_open(self.raw, c.as_ptr()) != 0 }
    }

    pub fn input_close(&mut self) {
        unsafe { me_input_close(self.raw) };
    }

    pub fn input_save(&mut self) -> bool {
        unsafe { me_input_save(self.raw) != 0 }
    }

    pub fn input_undo(&mut self) {
        unsafe { me_input_undo(self.raw) };
    }

    pub fn input_redo(&mut self) {
        unsafe { me_input_redo(self.raw) };
    }

    pub fn input_set_as_project(&mut self) {
        unsafe { me_input_set_as_project(self.raw) };
    }

    pub fn input_write_header(&mut self) -> bool {
        unsafe { me_input_write_header(self.raw) != 0 }
    }

    pub fn input_select_map(&mut self, index: i32) {
        unsafe { me_input_select_map(self.raw, index) };
    }

    pub fn input_add_map(&mut self, name: &str) -> i32 {
        let Ok(c) = CString::new(name) else {
            return -1;
        };
        unsafe { me_input_add_map(self.raw, c.as_ptr()) }
    }

    pub fn input_delete_map(&mut self, name: &str) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_input_delete_map(self.raw, c.as_ptr()) };
        }
    }

    pub fn input_select(&mut self, kind: i32, action: i32, index: i32) {
        unsafe { me_input_select(self.raw, kind, action, index) };
    }

    pub fn input_add_action(&mut self, map_name: &str) -> i32 {
        let Ok(c) = CString::new(map_name) else {
            return -1;
        };
        unsafe { me_input_add_action(self.raw, c.as_ptr()) }
    }

    pub fn input_add_binding(&mut self, action_idx: i32) -> i32 {
        unsafe { me_input_add_binding(self.raw, action_idx) }
    }

    pub fn input_add_composite(&mut self, action_idx: i32) -> i32 {
        unsafe { me_input_add_composite(self.raw, action_idx) }
    }

    pub fn input_delete_selected(&mut self) {
        unsafe { me_input_delete_selected(self.raw) };
    }

    pub fn input_duplicate_selected(&mut self) {
        unsafe { me_input_duplicate_selected(self.raw) };
    }

    pub fn input_set_action_name(&mut self, action_idx: i32, name: &str) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_input_set_action_name(self.raw, action_idx, c.as_ptr()) };
        }
    }

    pub fn input_set_action_type(&mut self, action_idx: i32, type_id: i32) {
        unsafe { me_input_set_action_type(self.raw, action_idx, type_id) };
    }

    pub fn input_set_action_vector2(&mut self, action_idx: i32, vector2: bool) {
        unsafe { me_input_set_action_vector2(self.raw, action_idx, i32::from(vector2)) };
    }

    pub fn input_set_binding_path(&mut self, action_idx: i32, binding_idx: i32, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_input_set_binding_path(self.raw, action_idx, binding_idx, c.as_ptr()) };
        }
    }

    pub fn input_set_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
        idx: i32,
        path: &str,
    ) {
        if let Ok(c) = CString::new(path) {
            unsafe {
                me_input_set_composite_part_path(
                    self.raw,
                    action_idx,
                    composite_idx,
                    part,
                    idx,
                    c.as_ptr(),
                );
            }
        }
    }

    pub fn input_add_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
    ) {
        unsafe { me_input_add_composite_part_path(self.raw, action_idx, composite_idx, part) };
    }

    pub fn input_remove_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
        idx: i32,
    ) {
        unsafe {
            me_input_remove_composite_part_path(self.raw, action_idx, composite_idx, part, idx)
        };
    }

    pub fn input_set_generate_header(&mut self, enabled: bool) {
        unsafe { me_input_set_generate_header(self.raw, i32::from(enabled)) };
    }

    pub fn input_set_class_name(&mut self, class_name: &str) {
        if let Ok(c) = CString::new(class_name) {
            unsafe { me_input_set_class_name(self.raw, c.as_ptr()) };
        }
    }

    pub fn input_set_header_path(&mut self, header_path: &str) {
        if let Ok(c) = CString::new(header_path) {
            unsafe { me_input_set_header_path(self.raw, c.as_ptr()) };
        }
    }

    // --- Animator ---

    pub fn anim_state(&mut self) -> AnimatorState {
        let raw = unsafe { me_anim_get_state_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn anim_open(&mut self, res_path: &str) -> bool {
        let Ok(c) = CString::new(res_path) else {
            return false;
        };
        unsafe { me_anim_open(self.raw, c.as_ptr()) != 0 }
    }

    pub fn anim_close(&mut self) {
        unsafe { me_anim_close(self.raw) };
    }

    pub fn anim_save(&mut self) -> bool {
        unsafe { me_anim_save(self.raw) != 0 }
    }

    pub fn anim_undo(&mut self) {
        unsafe { me_anim_undo(self.raw) };
    }

    pub fn anim_redo(&mut self) {
        unsafe { me_anim_redo(self.raw) };
    }

    pub fn anim_auto_layout(&mut self) {
        unsafe { me_anim_auto_layout(self.raw) };
    }

    pub fn anim_set_model(&mut self, model_res: &str) {
        if let Ok(c) = CString::new(model_res) {
            unsafe { me_anim_set_model(self.raw, c.as_ptr()) };
        }
    }

    pub fn anim_set_loop_all(&mut self, loop_all: bool) {
        unsafe { me_anim_set_loop_all(self.raw, i32::from(loop_all)) };
    }

    pub fn anim_select_layer(&mut self, layer_idx: i32) {
        unsafe { me_anim_select_layer(self.raw, layer_idx) };
    }

    pub fn anim_add_layer(&mut self, name: &str) -> i32 {
        let Ok(c) = CString::new(name) else {
            return -1;
        };
        unsafe { me_anim_add_layer(self.raw, c.as_ptr()) }
    }

    pub fn anim_remove_layer(&mut self, layer_idx: i32) {
        unsafe { me_anim_remove_layer(self.raw, layer_idx) };
    }

    pub fn anim_set_layer_weight(&mut self, layer_idx: i32, weight: f32) {
        unsafe { me_anim_set_layer_weight(self.raw, layer_idx, weight) };
    }

    pub fn anim_set_layer_additive(&mut self, layer_idx: i32, additive: bool) {
        unsafe { me_anim_set_layer_additive(self.raw, layer_idx, i32::from(additive)) };
    }

    pub fn anim_add_param(&mut self, type_id: i32, name: &str) -> i32 {
        let Ok(c) = CString::new(name) else {
            return -1;
        };
        unsafe { me_anim_add_param(self.raw, type_id, c.as_ptr()) }
    }

    pub fn anim_remove_param(&mut self, param_idx: i32) {
        unsafe { me_anim_remove_param(self.raw, param_idx) };
    }

    pub fn anim_set_param_default(&mut self, param_idx: i32, value: f32) {
        unsafe { me_anim_set_param_default(self.raw, param_idx, value) };
    }

    pub fn anim_rename_param(&mut self, param_idx: i32, name: &str) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_anim_rename_param(self.raw, param_idx, c.as_ptr()) };
        }
    }

    pub fn anim_select(&mut self, kind: i32, index: i32) {
        unsafe { me_anim_select(self.raw, kind, index) };
    }

    pub fn anim_add_state(&mut self, name: &str, x: f32, y: f32) -> i32 {
        let Ok(c) = CString::new(name) else {
            return -1;
        };
        unsafe { me_anim_add_state(self.raw, c.as_ptr(), x, y) }
    }

    pub fn anim_delete_selected(&mut self) {
        unsafe { me_anim_delete_selected(self.raw) };
    }

    pub fn anim_duplicate_selected(&mut self) {
        unsafe { me_anim_duplicate_selected(self.raw) };
    }

    pub fn anim_set_default_state(&mut self, state_idx: i32) {
        unsafe { me_anim_set_default_state(self.raw, state_idx) };
    }

    pub fn anim_set_state_pos(&mut self, state_idx: i32, x: f32, y: f32, coalesced: bool) {
        unsafe { me_anim_set_state_pos(self.raw, state_idx, x, y, i32::from(coalesced)) };
    }

    pub fn anim_set_state_clip(&mut self, state_idx: i32, clip: &str) {
        if let Ok(c) = CString::new(clip) {
            unsafe { me_anim_set_state_clip(self.raw, state_idx, c.as_ptr()) };
        }
    }

    pub fn anim_set_state_speed(&mut self, state_idx: i32, speed: f32) {
        unsafe { me_anim_set_state_speed(self.raw, state_idx, speed) };
    }

    pub fn anim_rename_state(&mut self, state_idx: i32, name: &str) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_anim_rename_state(self.raw, state_idx, c.as_ptr()) };
        }
    }

    pub fn anim_add_transition(&mut self, from_idx: i32, to_idx: i32) -> i32 {
        unsafe { me_anim_add_transition(self.raw, from_idx, to_idx) }
    }

    pub fn anim_set_transition_duration(&mut self, trans_idx: i32, duration: f32) {
        unsafe { me_anim_set_transition_duration(self.raw, trans_idx, duration) };
    }

    pub fn anim_set_transition_exit_time(
        &mut self,
        trans_idx: i32,
        has_exit_time: bool,
        exit_time: f32,
    ) {
        unsafe {
            me_anim_set_transition_exit_time(
                self.raw,
                trans_idx,
                i32::from(has_exit_time),
                exit_time,
            );
        }
    }

    pub fn anim_add_condition(&mut self, trans_idx: i32) -> i32 {
        unsafe { me_anim_add_condition(self.raw, trans_idx) }
    }

    pub fn anim_remove_condition(&mut self, trans_idx: i32, cond_idx: i32) {
        unsafe { me_anim_remove_condition(self.raw, trans_idx, cond_idx) };
    }

    pub fn anim_set_condition(
        &mut self,
        trans_idx: i32,
        cond_idx: i32,
        param: &str,
        mode_id: i32,
        threshold: f32,
    ) {
        if let Ok(c) = CString::new(param) {
            unsafe {
                me_anim_set_condition(self.raw, trans_idx, cond_idx, c.as_ptr(), mode_id, threshold);
            }
        }
    }

    // Animator UX helpers
    pub fn anim_begin_edit(&mut self) {
        unsafe { me_anim_begin_edit(self.raw) };
    }

    pub fn anim_commit_edit(&mut self) {
        unsafe { me_anim_commit_edit(self.raw) };
    }

    pub fn anim_set_entry_pos(&mut self, x: f32, y: f32, coalesced: bool) {
        unsafe { me_anim_set_entry_pos(self.raw, x, y, i32::from(coalesced)) };
    }

    pub fn anim_set_any_state_pos(&mut self, x: f32, y: f32, coalesced: bool) {
        unsafe { me_anim_set_any_state_pos(self.raw, x, y, i32::from(coalesced)) };
    }

    pub fn anim_move_param(&mut self, param_idx: i32, delta: i32) {
        unsafe { me_anim_move_param(self.raw, param_idx, delta) };
    }

    pub fn anim_set_param_type(&mut self, param_idx: i32, type_id: i32) {
        unsafe { me_anim_set_param_type(self.raw, param_idx, type_id) };
    }

    pub fn anim_move_layer(&mut self, layer_idx: i32, delta: i32) {
        unsafe { me_anim_move_layer(self.raw, layer_idx, delta) };
    }

    pub fn anim_remove_state(&mut self, state_idx: i32) {
        unsafe { me_anim_remove_state(self.raw, state_idx) };
    }

    pub fn anim_duplicate_state(&mut self, state_idx: i32) -> i32 {
        unsafe { me_anim_duplicate_state(self.raw, state_idx) }
    }

    pub fn anim_remove_transition(&mut self, trans_idx: i32) {
        unsafe { me_anim_remove_transition(self.raw, trans_idx) };
    }

    pub fn anim_move_transition(&mut self, trans_idx: i32, delta: i32) {
        unsafe { me_anim_move_transition(self.raw, trans_idx, delta) };
    }

    pub fn anim_set_transition_fixed_duration(&mut self, trans_idx: i32, fixed: bool) {
        unsafe { me_anim_set_transition_fixed_duration(self.raw, trans_idx, i32::from(fixed)) };
    }

    pub fn anim_set_transition_offset(&mut self, trans_idx: i32, offset: f32) {
        unsafe { me_anim_set_transition_offset(self.raw, trans_idx, offset) };
    }

    // --- VCS ---

    pub fn vcs_state(&mut self) -> VcsState {
        let raw = unsafe { me_vcs_get_state_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn vcs_trust(&mut self) {
        unsafe { me_vcs_trust(self.raw) };
    }

    pub fn vcs_refresh(&mut self, include_network: bool) {
        unsafe { me_vcs_refresh(self.raw, i32::from(include_network)) };
    }

    pub fn vcs_fetch(&mut self) {
        unsafe { me_vcs_fetch(self.raw) };
    }

    pub fn vcs_pull(&mut self) {
        unsafe { me_vcs_pull(self.raw) };
    }

    pub fn vcs_sync(&mut self) {
        unsafe { me_vcs_sync(self.raw) };
    }

    pub fn vcs_push(&mut self) {
        unsafe { me_vcs_push(self.raw) };
    }

    pub fn vcs_stage(&mut self, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_vcs_stage(self.raw, c.as_ptr()) };
        }
    }

    pub fn vcs_stage_all(&mut self) {
        unsafe { me_vcs_stage_all(self.raw) };
    }

    pub fn vcs_unstage(&mut self, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_vcs_unstage(self.raw, c.as_ptr()) };
        }
    }

    pub fn vcs_unstage_all(&mut self) {
        unsafe { me_vcs_unstage_all(self.raw) };
    }

    pub fn vcs_discard(&mut self, section: i32, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_vcs_discard(self.raw, section, c.as_ptr()) };
        }
    }

    pub fn vcs_commit(&mut self, message: &str, amend: bool, then_push: bool) {
        if let Ok(c) = CString::new(message) {
            unsafe {
                me_vcs_commit(self.raw, c.as_ptr(), i32::from(amend), i32::from(then_push))
            };
        }
    }

    pub fn vcs_switch_branch(&mut self, name: &str, is_remote: bool) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_vcs_switch_branch(self.raw, c.as_ptr(), i32::from(is_remote)) };
        }
    }

    pub fn vcs_select_diff(&mut self, section: i32, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_vcs_select_diff(self.raw, section, c.as_ptr()) };
        }
    }

    // --- Profiler ---

    pub fn prof_state(&mut self, selected_frame: u64) -> ProfilerState {
        let raw = unsafe { me_prof_get_state_json(self.raw, selected_frame) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn prof_set_recording(&mut self, enabled: bool) {
        unsafe { me_prof_set_recording(self.raw, i32::from(enabled)) };
    }

    pub fn prof_clear(&mut self) {
        unsafe { me_prof_clear(self.raw) };
    }

    // --- Parity additions ---

    pub fn remove_recent_project(&mut self, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_remove_recent_project(self.raw, c.as_ptr()) };
        }
    }

    pub fn save_all_dirty(&mut self) -> bool {
        unsafe { me_save_all_dirty(self.raw) != 0 }
    }

    pub fn discard_all_changes(&mut self) {
        unsafe { me_discard_all_changes(self.raw) };
    }

    pub fn reset_component_prop(&mut self, comp_index: usize, prop_name: &str) -> bool {
        let Ok(c) = CString::new(prop_name) else {
            return false;
        };
        unsafe { me_reset_component_prop(self.raw, comp_index, c.as_ptr()) != 0 }
    }

    pub fn set_component_raw_value(
        &mut self,
        comp_index: usize,
        prop_name: &str,
        raw_text: &str,
    ) -> bool {
        let (Ok(cp), Ok(cv)) = (CString::new(prop_name), CString::new(raw_text)) else {
            return false;
        };
        unsafe { me_set_component_raw_value(self.raw, comp_index, cp.as_ptr(), cv.as_ptr()) != 0 }
    }

    pub fn preview_audio_clip(&mut self, res_path: &str) {
        if let Ok(c) = CString::new(res_path) {
            unsafe { me_preview_audio_clip(self.raw, c.as_ptr()) };
        }
    }

    pub fn stop_audio_preview(&mut self) {
        unsafe { me_stop_audio_preview(self.raw) };
    }

    pub fn console_open_script_location(&mut self, line_text: &str) -> bool {
        let Ok(c) = CString::new(line_text) else {
            return false;
        };
        unsafe { me_console_open_script_location(self.raw, c.as_ptr()) != 0 }
    }

    pub fn search_project_files(&mut self, query: &str) -> Vec<ProjectDirEntry> {
        let Ok(c) = CString::new(query) else {
            return Vec::new();
        };
        let raw = unsafe { me_search_project_files_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn reveal_in_os(&mut self, rel_path: &str) {
        if let Ok(c) = CString::new(rel_path) {
            unsafe { me_reveal_in_os(self.raw, c.as_ptr()) };
        }
    }

    pub fn set_metal_hud(&mut self, enabled: bool) {
        unsafe { me_set_metal_hud(self.raw, i32::from(enabled)) };
    }

    pub fn bake_scene_gi(&mut self) -> Result<String, String> {
        let raw = unsafe { me_bake_scene_gi_json(self.raw) };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(v.get("path")
                .and_then(|x| x.as_str())
                .unwrap_or_default()
                .to_string())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("GI bake failed.")
                .to_string())
        }
    }

    pub fn get_preferences(&mut self) -> PreferencesData {
        let raw = unsafe { me_get_preferences_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn save_preferences(&mut self, prefs: &PreferencesData) -> Result<(), String> {
        let json_str = serde_json::to_string(prefs).unwrap_or_default();
        self.save_preferences_raw(&json_str)
    }

    pub fn set_theme(&mut self, theme_id: &str) -> Result<(), String> {
        let json_str = serde_json::json!({ "theme": theme_id }).to_string();
        self.save_preferences_raw(&json_str)
    }

    fn save_preferences_raw(&mut self, json_str: &str) -> Result<(), String> {
        let Ok(c) = CString::new(json_str) else {
            return Err("Invalid preferences payload.".into());
        };
        let raw = unsafe { me_save_preferences_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Failed to save preferences.")
                .to_string())
        }
    }

    pub fn get_build_config(&mut self) -> BuildConfigData {
        let raw = unsafe { me_get_build_config_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn build_game_config(&mut self, cfg: &BuildConfigData) -> Result<(), String> {
        let json_str = serde_json::to_string(cfg).unwrap_or_default();
        let Ok(c) = CString::new(json_str) else {
            return Err("Invalid build config.".into());
        };
        let raw = unsafe { me_build_game_config_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Failed to start build.")
                .to_string())
        }
    }

    pub fn get_about(&mut self) -> AboutData {
        let raw = unsafe { me_get_about_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn get_updater_state(&mut self) -> UpdaterStateData {
        let raw = unsafe { me_get_updater_state_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn launch_update_check(&mut self) -> Result<(), String> {
        let raw = unsafe { me_launch_update_check_json(self.raw) };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Update check failed.")
                .to_string())
        }
    }

    pub fn launch_update_and_relaunch(&mut self) -> Result<(), String> {
        let raw = unsafe { me_launch_update_and_relaunch_json(self.raw) };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Update launch failed.")
                .to_string())
        }
    }

    pub fn get_crash_reports(&mut self) -> CrashReportsData {
        let raw = unsafe { me_get_crash_reports_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn mark_crashes_read(&mut self) {
        unsafe { me_mark_crashes_read(self.raw) };
    }

    pub fn clear_crash_reports(&mut self) {
        unsafe { me_clear_crash_reports(self.raw) };
    }

    pub fn open_crash_folder(&mut self) {
        unsafe { me_open_crash_folder(self.raw) };
    }

    pub fn get_project_trust(&mut self) -> ProjectTrustData {
        let raw = unsafe { me_get_project_trust_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn set_project_trust(&mut self, trusted: bool) -> Result<(), String> {
        let raw = unsafe { me_set_project_trust_json(self.raw, i32::from(trusted)) };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            Ok(())
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Trust update failed.")
                .to_string())
        }
    }

    pub fn get_migration_plan(&mut self, rewrite_cpp: bool, create_backup: bool) -> MigrationPlanData {
        let raw = unsafe {
            me_get_migration_plan_json(
                self.raw,
                i32::from(rewrite_cpp),
                i32::from(create_backup),
            )
        };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn apply_migration(&mut self, rewrite_cpp: bool, create_backup: bool) -> Result<String, String> {
        let raw = unsafe {
            me_apply_migration_json(
                self.raw,
                i32::from(rewrite_cpp),
                i32::from(create_backup),
            )
        };
        let s = take_c_string(raw);
        let v: serde_json::Value = serde_json::from_str(&s).unwrap_or_default();
        if v.get("ok").and_then(|x| x.as_bool()).unwrap_or(false) {
            let moved = v.get("folders_moved").and_then(|x| x.as_i64()).unwrap_or(0);
            let files = v.get("files_rewritten").and_then(|x| x.as_i64()).unwrap_or(0);
            Ok(format!("Migrated cleanly ({moved} folders moved, {files} files updated)."))
        } else {
            Err(v
                .get("error")
                .and_then(|x| x.as_str())
                .unwrap_or("Migration failed.")
                .to_string())
        }
    }

    pub fn dismiss_migration(&mut self) {
        unsafe { me_dismiss_migration(self.raw) };
    }

    // Extended VCS
    pub fn vcs_set_backend(&mut self, backend_id: &str) {
        if let Ok(c) = CString::new(backend_id) {
            unsafe { me_vcs_set_backend(self.raw, c.as_ptr()) };
        }
    }
    pub fn vcs_init_git(&mut self, opts_json: &str) {
        if let Ok(c) = CString::new(opts_json) {
            unsafe { me_vcs_init_git_json(self.raw, c.as_ptr()) };
        }
    }
    pub fn vcs_init_lore(&mut self, server_url: &str, repo_name: &str) {
        if let (Ok(cs), Ok(cr)) = (CString::new(server_url), CString::new(repo_name)) {
            unsafe { me_vcs_init_lore(self.raw, cs.as_ptr(), cr.as_ptr()) };
        }
    }
    pub fn vcs_cancel(&mut self) {
        unsafe { me_vcs_cancel(self.raw) };
    }
    pub fn vcs_clear_error(&mut self) {
        unsafe { me_vcs_clear_error(self.raw) };
    }
    pub fn vcs_op_action(&mut self, action: &str) {
        if let Ok(c) = CString::new(action) {
            unsafe { me_vcs_op_action(self.raw, c.as_ptr()) };
        }
    }
    pub fn vcs_resolve_conflict(&mut self, path: &str, mode: &str) {
        if let (Ok(cp), Ok(cm)) = (CString::new(path), CString::new(mode)) {
            unsafe { me_vcs_resolve_conflict(self.raw, cp.as_ptr(), cm.as_ptr()) };
        }
    }
    pub fn vcs_branch_action(&mut self, action: &str, name: &str, extra: &str) {
        if let (Ok(ca), Ok(cn), Ok(ce)) = (
            CString::new(action),
            CString::new(name),
            CString::new(extra),
        ) {
            unsafe { me_vcs_branch_action(self.raw, ca.as_ptr(), cn.as_ptr(), ce.as_ptr()) };
        }
    }
    pub fn vcs_tag_action(&mut self, action: &str, name: &str, target: &str) {
        if let (Ok(ca), Ok(cn), Ok(ct)) = (
            CString::new(action),
            CString::new(name),
            CString::new(target),
        ) {
            unsafe { me_vcs_tag_action(self.raw, ca.as_ptr(), cn.as_ptr(), ct.as_ptr()) };
        }
    }
    pub fn vcs_stash_action(&mut self, action: &str, arg: &str) {
        if let (Ok(ca), Ok(cg)) = (CString::new(action), CString::new(arg)) {
            unsafe { me_vcs_stash_action(self.raw, ca.as_ptr(), cg.as_ptr()) };
        }
    }
    pub fn vcs_lfs_action(&mut self, action: &str, arg: &str) {
        if let (Ok(ca), Ok(cg)) = (CString::new(action), CString::new(arg)) {
            unsafe { me_vcs_lfs_action(self.raw, ca.as_ptr(), cg.as_ptr()) };
        }
    }
    pub fn vcs_add_to_gitignore(&mut self, path: &str) {
        if let Ok(c) = CString::new(path) {
            unsafe { me_vcs_add_to_gitignore(self.raw, c.as_ptr()) };
        }
    }
    pub fn vcs_show_revision(&mut self, rev_id: &str) {
        if let Ok(c) = CString::new(rev_id) {
            unsafe { me_vcs_show_revision(self.raw, c.as_ptr()) };
        }
    }
    pub fn vcs_set_all_branches(&mut self, show_all: bool) {
        unsafe { me_vcs_set_all_branches(self.raw, i32::from(show_all)) };
    }
    pub fn vcs_history_action(&mut self, action: &str, rev_id: &str) {
        if let (Ok(ca), Ok(cr)) = (CString::new(action), CString::new(rev_id)) {
            unsafe { me_vcs_history_action(self.raw, ca.as_ptr(), cr.as_ptr()) };
        }
    }

    // Extended Animator
    pub fn anim_set_root_motion_node(&mut self, node_name: &str) {
        if let Ok(c) = CString::new(node_name) {
            unsafe { me_anim_set_root_motion_node(self.raw, c.as_ptr()) };
        }
    }
    pub fn anim_set_clip_looping(&mut self, clip_name: &str, loop_on: bool) {
        if let Ok(c) = CString::new(clip_name) {
            unsafe { me_anim_set_clip_looping(self.raw, c.as_ptr(), i32::from(loop_on)) };
        }
    }
    pub fn anim_rename_layer(&mut self, layer_idx: i32, name: &str) {
        if let Ok(c) = CString::new(name) {
            unsafe { me_anim_rename_layer(self.raw, layer_idx, c.as_ptr()) };
        }
    }

    // Agent Activity & Checkpoints
    pub fn activity_state(&mut self) -> ActivityState {
        let raw = unsafe { me_get_activity_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn clear_activity(&mut self) {
        unsafe { me_clear_activity(self.raw) };
    }

    pub fn revert_agent_session(&mut self, client: Option<&str>) -> RevertSessionResult {
        let c = client.and_then(|s| CString::new(s).ok());
        let raw = unsafe {
            me_revert_agent_session_json(self.raw, c.as_ref().map_or(ptr::null(), |s| s.as_ptr()))
        };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn list_checkpoints(&mut self) -> CheckpointListState {
        let raw = unsafe { me_list_checkpoints_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn create_checkpoint(&mut self, label: &str) -> CheckpointOpResult {
        let c = CString::new(label).unwrap_or_default();
        let raw = unsafe { me_create_checkpoint_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn restore_checkpoint(&mut self, ref_name: &str) -> CheckpointOpResult {
        let c = CString::new(ref_name).unwrap_or_default();
        let raw = unsafe { me_restore_checkpoint_json(self.raw, c.as_ptr()) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    // Per-Client Consent & Edit Review
    pub fn consent_state(&mut self) -> ConsentState {
        let raw = unsafe { me_get_consent_json(self.raw) };
        let s = take_c_string(raw);
        serde_json::from_str(&s).unwrap_or_default()
    }

    pub fn resolve_client_approval(&mut self, client: &str, scope: &str) -> bool {
        let (Ok(cc), Ok(cs)) = (CString::new(client), CString::new(scope)) else {
            return false;
        };
        unsafe { me_resolve_client_approval(self.raw, cc.as_ptr(), cs.as_ptr()) != 0 }
    }

    pub fn resolve_edit_review(&mut self, review_id: u64, accepted: bool, note: &str) -> bool {
        let c_note = CString::new(note).unwrap_or_default();
        unsafe {
            me_resolve_edit_review(self.raw, review_id, i32::from(accepted), c_note.as_ptr()) != 0
        }
    }

    pub fn remove_client_grant(&mut self, client: &str) {
        if let Ok(c) = CString::new(client) {
            unsafe { me_remove_client_grant(self.raw, c.as_ptr()) };
        }
    }

    pub fn set_review_edits(&mut self, enabled: bool) {
        unsafe { me_set_review_edits(self.raw, i32::from(enabled)) };
    }
}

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
